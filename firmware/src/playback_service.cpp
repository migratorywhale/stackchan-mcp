#include <M5Unified.h>
#include <math.h>
#include <queue>
#include <strings.h>
#include "playback_service.h"
#include "audio_download.h"
#include "config_loader.h"
#include "face_service.h"
#include "wav_parser.h"
#include "audio_gate.h"
#include "camera_service.h"
#include "pcm_stream_service.h"
#include "outbound_service.h"
#include "speaker_guard.h"
#if defined(CONFIG_IDF_TARGET_ESP32S3)
#include <esp_system.h>
#include <rom/crc.h>
#include <soc/i2s_struct.h>
#endif

namespace pd = playback_diagnostics;
static pd::Ring s_playbackDiagnostics;
static uint64_t s_diagnosticsBootId = 0;
static char s_downloadCorrelation[pd::kCorrelationIdCapacity] = {};
static pd::CompletionReason s_completionReason = pd::CompletionReason::Completed;

// Same CRC-32/ISO-HDLC as zlib on the host, over PCM bytes (not the WAV header).
static uint32_t playbackPcmCrc(const uint8_t* data, size_t size) {
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    return crc32_le(0, data, size);
#else
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
#endif
}

static void rememberDownloadCorrelation(const char* url) {
    s_downloadCorrelation[0] = 0;
    const size_t prefix = strncasecmp(url, "https://", 8) == 0 ? 8 :
                          strncasecmp(url, "http://", 7) == 0 ? 7 : 0;
    if (!prefix) return;
    const char* authority = url + prefix;
    const char* path = authority + strcspn(authority, "/?#");
    if (path == authority || *path != '/') return;
    const char* start = path + 1;
    const char* end = start + strcspn(start, "?#");
    for (const char* p = start; p < end; ++p) if (*p == '/') start = p + 1;
    pd::copyCorrelation(s_downloadCorrelation, pd::Kind::Wav, start, end - start);
}

static pd::Reading<uint16_t> readAmplifierRegister(uint8_t reg) {
    uint8_t bytes[2] = {};
    const bool valid = M5.In_I2C.readRegister(0x36, reg, bytes, sizeof(bytes), 400000);
    return {valid, valid ? static_cast<uint16_t>((static_cast<uint16_t>(bytes[0]) << 8) | bytes[1])
                         : static_cast<uint16_t>(0)};
}

// Caller already owns the audio gate. SYSINT is read-clear: only these bounded
// lifecycle samples read it, never an HTTP status request.
static void capturePlaybackSample(pd::Phase phase, uint32_t timestamp = millis()) {
    if (!s_playbackDiagnostics.active()) return;
    const uint32_t before = micros();
    pd::Readings readings;
    if (M5.Speaker.isRunning() && !isCameraSessionActive()) {
        readings.sysst = readAmplifierRegister(0x01);
        readings.sysint = readAmplifierRegister(0x02);
        readings.vdd = readAmplifierRegister(0x12);
        readings.temperature = readAmplifierRegister(0x13);
        readings.pvdd = readAmplifierRegister(0x14);
#if defined(CONFIG_IDF_TARGET_ESP32S3)
        readings.tx.txConf = {true, I2S1.tx_conf.val};
        readings.tx.txConf1 = {true, I2S1.tx_conf1.val};
        readings.tx.txClkmConf = {true, I2S1.tx_clkm_conf.val};
        readings.tx.txClkmDivConf = {true, I2S1.tx_clkm_div_conf.val};
        readings.tx.txTdmCtrl = {true, I2S1.tx_tdm_ctrl.val};
#endif
    }
    s_playbackDiagnostics.addSample(phase, timestamp, readings, micros() - before);
}

struct PlaybackRuntimeState {
    size_t lipSyncOffset = 0;
    unsigned long lastLipMs = 0;
    size_t pcmOffset = 0;
    size_t pcmSize = 0;
    uint32_t sampleRate = 24000;
    uint16_t bytesPerFrame = 2;
    bool currentIsPcm = false;
    String pcmSessionId = "";
    bool pcmFinalSegment = false;
    PcmOrigin pcmOrigin = PcmOrigin::DIRECT;
    uint32_t pcmGeneration = 0;
};

static PlaybackRuntimeState s_playbackState;
static std::priority_queue<AudioTask> s_audioQueue;
static bool s_isPlaying = false;
static uint8_t* s_currentAudioData = nullptr;
static size_t s_currentAudioSize = 0;
static unsigned long s_playbackDeadlineMs = 0;
static unsigned long s_playbackStartMs = 0;
static bool s_micResumeRequested = false;
static String s_lastPlayedVoiceId = "";
static uint32_t s_nextAudioSequence = 0;
static SpeakerRegisterCheck s_speakerCheck;
static uint32_t s_speakerRejectedStarts = 0;

#define LIPSYNC_INTERVAL_MS   50
#define LIPSYNC_CHUNK_SAMPLES 1024
#define PCM_SAMPLE_RATE       24000
#define PCM_BYTES_PER_SAMPLE  2
#define MAX_PCM_BYTES         (2 * 1024 * 1024)
#define MAX_QUEUED_PCM_BYTES  (2 * 1024 * 1024)
#define SPEAKER_PLAYBACK_CHANNEL 0
#define MAX_AUDIO_QUEUE_DEPTH 16
#define DOWNLOAD_WATCHDOG_MS 60000

// ── FreeRTOS: URLをCore 0に渡すキュー
//    StringはFreeRTOSキューに乗せられないのでchar配列で渡す
#define MAX_URL_LEN 256
static QueueHandle_t s_downloadQueue = nullptr;

struct PcmBuffer {
    uint8_t* data;
    size_t size;
    String sessionId;
    bool finalSegment;
    PcmOrigin origin;
    uint32_t generation;
};

struct DownloadedAudio {
    uint8_t* data;
    size_t size;
    bool success;
};

static std::queue<PcmBuffer> s_pcmQueue;
static size_t s_pcmQueuedBytes = 0;
static QueueHandle_t s_downloadCompleteQueue = nullptr;
static TaskHandle_t s_downloadTaskHandle = nullptr;
static bool s_downloadInFlight = false;
static unsigned long s_downloadStartedMs = 0;
static unsigned long s_lastSpeakerEndMs = 0;
static uint8_t* s_stagedPcmData = nullptr;
static size_t s_stagedPcmSize = 0;
static size_t s_stagedPcmCapacity = 0;
static String s_stagedPcmSessionId = "";
static long s_stagedPcmNextSeq = 0;
static PcmOrigin s_stagedPcmOrigin = PcmOrigin::DIRECT;
static uint32_t s_stagedPcmGeneration = 0;

static void processAudioQueue();
static void clearStagedPcmPlayback();

static bool publishDownloadResult(const DownloadedAudio& completed) {
    if (!s_downloadCompleteQueue) {
        return false;
    }
    // A single download is allowed in flight. Preserve its only completion
    // event so the main loop can always clear s_downloadInFlight.
    return xQueueSend(s_downloadCompleteQueue, &completed, portMAX_DELAY) == pdTRUE;
}

static bool hasPendingPlaybackWork() {
    return s_downloadInFlight || !s_audioQueue.empty() || !s_pcmQueue.empty() || isPcmStreamActive();
}

void clearQueuedPcmPlayback() {
    while (!s_pcmQueue.empty()) {
        PcmBuffer dropped = s_pcmQueue.front();
        s_pcmQueue.pop();
        free(dropped.data);
    }
    s_pcmQueuedBytes = 0;
    clearStagedPcmPlayback();
    Serial.println("[PCM] Queue cleared");
}

static void clearStagedPcmPlayback() {
    if (s_stagedPcmData) {
        free(s_stagedPcmData);
    }
    s_stagedPcmData = nullptr;
    s_stagedPcmSize = 0;
    s_stagedPcmCapacity = 0;
    s_stagedPcmSessionId = "";
    s_stagedPcmNextSeq = 0;
    s_stagedPcmGeneration = 0;
}

void clearQueuedPcmSession(const String& sessionId, PcmOrigin origin, uint32_t generation) {
    if (sessionId.isEmpty()) return;
    const size_t count = s_pcmQueue.size();
    for (size_t i = 0; i < count; ++i) {
        PcmBuffer buffer = s_pcmQueue.front();
        s_pcmQueue.pop();
        if (buffer.sessionId == sessionId && buffer.origin == origin && buffer.generation == generation) {
            s_pcmQueuedBytes -= buffer.size;
            free(buffer.data);
        } else {
            s_pcmQueue.push(buffer);
        }
    }
    if (s_stagedPcmSessionId == sessionId && s_stagedPcmOrigin == origin &&
        s_stagedPcmGeneration == generation) clearStagedPcmPlayback();
}

static bool pcmGenerationCurrent(PcmOrigin origin, uint32_t generation) {
    return origin == PcmOrigin::DIRECT || isOutboundGenerationCurrent(generation);
}

void clearStaleOutboundPcm() {
    const size_t count = s_pcmQueue.size();
    for (size_t i = 0; i < count; ++i) {
        PcmBuffer buffer = s_pcmQueue.front();
        s_pcmQueue.pop();
        if (!pcmGenerationCurrent(buffer.origin, buffer.generation)) {
            s_pcmQueuedBytes -= buffer.size;
            free(buffer.data);
        } else {
            s_pcmQueue.push(buffer);
        }
    }
    if (s_stagedPcmData && !pcmGenerationCurrent(s_stagedPcmOrigin, s_stagedPcmGeneration)) {
        clearStagedPcmPlayback();
    }
}

static bool reserveStagedPcm(size_t requiredSize) {
    if (requiredSize <= s_stagedPcmCapacity) {
        return true;
    }

    size_t newCapacity = s_stagedPcmCapacity ? s_stagedPcmCapacity : (128 * 1024);
    while (newCapacity < requiredSize) {
        if (newCapacity > MAX_PCM_BYTES / 2) {
            newCapacity = MAX_PCM_BYTES;
            break;
        }
        newCapacity *= 2;
    }
    if (newCapacity < requiredSize || newCapacity > MAX_PCM_BYTES) {
        return false;
    }

    uint8_t* newData = (uint8_t*)ps_malloc(newCapacity);
    if (!newData) {
        return false;
    }
    if (s_stagedPcmData && s_stagedPcmSize > 0) {
        memcpy(newData, s_stagedPcmData, s_stagedPcmSize);
    }
    if (s_stagedPcmData) {
        free(s_stagedPcmData);
    }
    s_stagedPcmData = newData;
    s_stagedPcmCapacity = newCapacity;
    return true;
}

static bool enqueuePcmBuffer(uint8_t* pcmData, size_t pcmSize, const String& sessionId, bool finalSegment,
                             PcmOrigin origin, uint32_t generation = 0) {
    if (pcmSize > MAX_QUEUED_PCM_BYTES - s_pcmQueuedBytes) {
        Serial.println("[PCM] Queue full");
        return false;
    }
    s_pcmQueue.push({pcmData, pcmSize, sessionId, finalSegment, origin, generation});
    s_pcmQueuedBytes += pcmSize;
    Serial.printf("[PCM] Queued segment: session=%s bytes=%u queued=%u final=%s\n",
                  sessionId.c_str(), (unsigned)pcmSize,
                  (unsigned)s_pcmQueuedBytes, finalSegment ? "true" : "false");
    return true;
}

static void releaseCurrentPlaybackBuffer() {
    if (!s_currentAudioData) {
        return;
    }
    Serial.printf("[PLAY] Releasing playback buffer: bytes=%u speakerPlaying=%s\n",
                  (unsigned)s_currentAudioSize,
                  M5.Speaker.isPlaying() ? "true" : "false");
    free(s_currentAudioData);
    s_currentAudioData = nullptr;
    s_currentAudioSize = 0;
}

static void beginPlaybackDiagnostic(pd::Kind kind, const char* correlationId) {
    pd::StartInfo info;
    info.kind = kind;
    info.correlationId = correlationId;
    info.expectedPcmBytes = s_playbackState.pcmSize;
    info.sampleRate = s_playbackState.sampleRate;
    const uint64_t bytesPerSecond = static_cast<uint64_t>(info.sampleRate) * s_playbackState.bytesPerFrame;
    info.expectedDurationMs = bytesPerSecond ? static_cast<uint64_t>(info.expectedPcmBytes) * 1000 / bytesPerSecond : 0;
    const uint32_t before = micros();
    info.crcBefore = {true, playbackPcmCrc(s_currentAudioData + s_playbackState.pcmOffset, s_playbackState.pcmSize)};
    info.crcBeforeCostUs = {true, micros() - before};
    s_playbackDiagnostics.begin(info, millis());
    s_completionReason = pd::CompletionReason::Completed;
}

static void finishPlaybackDiagnostic(pd::CompletionReason reason) {
    if (!s_playbackDiagnostics.active()) return;
    pd::Reading<uint32_t> crc;
    const uint32_t before = micros();
    if (s_currentAudioData && s_playbackState.pcmOffset <= s_currentAudioSize &&
        s_playbackState.pcmSize <= s_currentAudioSize - s_playbackState.pcmOffset) {
        crc = {true, playbackPcmCrc(s_currentAudioData + s_playbackState.pcmOffset, s_playbackState.pcmSize)};
    }
    s_playbackDiagnostics.finish(reason, millis(), crc, {crc.valid, micros() - before});
}

static void rejectSpeakerStartup(const char* error) {
    s_speakerCheck.ok = false;
    s_speakerCheck.error = error;
    ++s_speakerRejectedStarts;
    // begin() enables the amplifier before I2S setup, even on a failed start.
    capturePlaybackSample(pd::Phase::BeforeEnd);
    M5.Speaker.end();
    s_lastSpeakerEndMs = millis();
    finishPlaybackDiagnostic(strcmp(error, "speaker_begin") == 0 ? pd::CompletionReason::SpeakerBeginFailed :
        strcmp(error, "play_raw") == 0 ? pd::CompletionReason::PlayRejected : pd::CompletionReason::SpeakerCheckFailed);
}

static bool prepareSpeakerPlayback() {
    s_speakerCheck = {};
    if (M5.Mic.isRunning()) {
        M5.Mic.end();
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (s_lastSpeakerEndMs != 0) {
        unsigned long elapsed = millis() - s_lastSpeakerEndMs;
        if (elapsed < 100) {
            vTaskDelay(pdMS_TO_TICKS(100 - elapsed));
        }
    }
    if (!M5.Speaker.isRunning()) {
        if (!M5.Speaker.begin()) {
            Serial.println("[PLAY] Speaker.begin failed");
            rejectSpeakerStartup("speaker_begin");
            return false;
        }
    }
    capturePlaybackSample(pd::Phase::AfterBegin);
    M5.Speaker.setVolume(SPEAKER_VOLUME);
    s_speakerCheck = checkSpeakerRegisters(M5.Speaker.config().sample_rate,
        [](uint8_t reg, uint16_t& value) -> bool {
            uint8_t bytes[2] = {};
            if (!M5.In_I2C.readRegister(0x36, reg, bytes, sizeof(bytes), 400000)) return false;
            value = (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1];
            return true;
        });
    if (!s_speakerCheck.ok) {
        Serial.printf("[PLAY] Speaker verification failed: %s reg=0x%02x expected=0x%04x actual=0x%04x\n",
                      s_speakerCheck.error, s_speakerCheck.reg, s_speakerCheck.expected, s_speakerCheck.actual);
        rejectSpeakerStartup(s_speakerCheck.error);
        return false;
    }
    return M5.Speaker.isRunning();
}

static bool endSpeakerPlayback() {
    if (audioGateEnter("speaker-end", 500)) {
        capturePlaybackSample(pd::Phase::BeforeEnd);
        if (M5.Speaker.isRunning()) {
            M5.Speaker.end();
            s_lastSpeakerEndMs = millis();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        finishPlaybackDiagnostic(s_completionReason);
        audioGateLeave("speaker-end");
        return true;
    } else {
        Serial.println("[PLAY] Audio gate busy; skipped speaker end");
        return false;
    }
}

// ════════════════════════════════════════
//  ダウンロードタスク（loop()とは別タスクで動く）
//  loop()をブロックしないための分離
// ════════════════════════════════════════
static void downloadTask(void* arg) {
    char url[MAX_URL_LEN];
    for (;;) {
        if (xQueueReceive(s_downloadQueue, url, portMAX_DELAY) != pdTRUE) continue;

        uint8_t* data = nullptr;
        size_t   size = 0;

        bool success = downloadVoice(String(url), &data, &size);
        DownloadedAudio completed = {data, size, success};
        if (!publishDownloadResult(completed)) {
            Serial.println("[DOWNLOAD] Completion queue unavailable");
            if (data) {
                free(data);
            }
            continue;
        }

        if (success) {
            Serial.printf("[DOWNLOAD] Ready: %u bytes\n", (unsigned)size);
        } else {
            Serial.println("[DOWNLOAD] Failed");
        }
    }
}

// ════════════════════════════════════════
//  初期化（setup()から呼ぶ）
// ════════════════════════════════════════
void initPlayback() {
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    s_diagnosticsBootId = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();
    s_playbackDiagnostics.setBootMarker({true, s_diagnosticsBootId});
#endif
    s_downloadQueue = xQueueCreate(4, sizeof(char) * MAX_URL_LEN);
    s_downloadCompleteQueue = xQueueCreate(1, sizeof(DownloadedAudio));
    if (!s_downloadQueue || !s_downloadCompleteQueue) {
        Serial.println("[PLAY] Failed to create playback queues");
        if (s_downloadQueue) {
            vQueueDelete(s_downloadQueue);
            s_downloadQueue = nullptr;
        }
        if (s_downloadCompleteQueue) {
            vQueueDelete(s_downloadCompleteQueue);
            s_downloadCompleteQueue = nullptr;
        }
        return;
    }
    BaseType_t created = xTaskCreatePinnedToCore(
        downloadTask,
        "downloadTask",
        8192,
        nullptr,
        1,
        &s_downloadTaskHandle,
        1   // Core 1
    );
    if (created != pdPASS) {
        Serial.println("[PLAY] Failed to create download task");
        vQueueDelete(s_downloadQueue);
        vQueueDelete(s_downloadCompleteQueue);
        s_downloadQueue = nullptr;
        s_downloadCompleteQueue = nullptr;
        s_downloadTaskHandle = nullptr;
        return;
    }
    Serial.println("[PLAY] Download task started on Core 1");
    logAudioMemory("play-init");
}

// ════════════════════════════════════════
//  再生リクエスト受付（ノンブロッキング）
//  enqueueAudioTask()から呼ばれる
// ════════════════════════════════════════
static bool startPlayback(const AudioTask& task) {
    if (!s_downloadQueue || !s_downloadCompleteQueue || !s_downloadTaskHandle) {
        Serial.println("[PLAY] Download pipeline not initialized");
        return false;
    }
    if (s_downloadInFlight) {
        Serial.println("[PLAY] Download already in flight");
        return false;
    }
    char url[MAX_URL_LEN];
    task.voice_url.toCharArray(url, MAX_URL_LEN);
    if (xQueueSend(s_downloadQueue, url, 0) != pdTRUE) {
        Serial.println("[PLAY] Download queue full");
        return false;
    }
    s_downloadInFlight = true;
    rememberDownloadCorrelation(task.voice_url.length() < sizeof(url) ? url : "");
    s_downloadStartedMs = millis();
    setFaceExpression(FACE_THINKING);
    Serial.println("[PLAY] Queued for download");
    return true;
}

// ════════════════════════════════════════
//  ダウンロード完了チェック → Speaker起動
//  loop()から毎回呼ぶ（Core 1でSpeaker操作するために分離）
// ════════════════════════════════════════
static bool startDownloadedWavPlayback(uint8_t* wavData, size_t wavSize) {
    WavInfo wavInfo;
    if (!parseWavInfo(wavData, wavSize, &wavInfo)) {
        Serial.println("[PLAY] Refusing invalid WAV");
        free(wavData);
        setFaceExpression(FACE_IDLE);
        return false;
    }

    releaseCurrentPlaybackBuffer();
    s_currentAudioData = wavData;
    s_currentAudioSize = wavSize;
    s_playbackState.pcmOffset = wavInfo.dataOffset;
    s_playbackState.pcmSize = wavInfo.dataSize;
    s_playbackState.sampleRate = wavInfo.sampleRate;
    s_playbackState.bytesPerFrame = (wavInfo.channels * wavInfo.bitsPerSample) / 8;
    beginPlaybackDiagnostic(pd::Kind::Wav, s_downloadCorrelation);

    // 再生時間 + 2秒のデッドライン
    const float bytes_per_sec = (float)s_playbackState.sampleRate * (float)s_playbackState.bytesPerFrame;
    s_playbackDeadlineMs = millis() +
        (unsigned long)((s_playbackState.pcmSize / bytes_per_sec) * 1000.0f) + 2000;

    if (!audioGateEnter("wav-play", 1000)) {
        Serial.println("[PLAY] Audio gate busy; dropped WAV playback");
        finishPlaybackDiagnostic(pd::CompletionReason::Error);
        releaseCurrentPlaybackBuffer();
        setFaceExpression(FACE_IDLE);
        return false;
    }

    // マイク停止 → スピーカー起動
    if (!prepareSpeakerPlayback()) {
        Serial.println("[PLAY] Speaker prepare failed");
        releaseCurrentPlaybackBuffer();
        setFaceExpression(FACE_IDLE);
        audioGateLeave("wav-play");
        return false;
    }
    Serial.println("[PLAY] Mic stopped");
    capturePlaybackSample(pd::Phase::PrePlay);
    bool ok = M5.Speaker.playRaw(
        (const int16_t*)(s_currentAudioData + s_playbackState.pcmOffset),
        s_playbackState.pcmSize / sizeof(int16_t),
        s_playbackState.sampleRate,
        false,
        1,
        SPEAKER_PLAYBACK_CHANNEL,
        true
    );
    if (!ok) {
        Serial.println("[PLAY] Speaker rejected WAV playRaw");
        rejectSpeakerStartup("play_raw");
        releaseCurrentPlaybackBuffer();
        setFaceExpression(FACE_IDLE);
        audioGateLeave("wav-play");
        return false;
    }
    setFaceExpression(FACE_PLAYING);

    s_playbackState.lipSyncOffset = s_playbackState.pcmOffset;
    s_playbackState.lastLipMs     = 0;
    s_isPlaying     = true;
    s_playbackState.currentIsPcm = false;
    s_playbackState.pcmSessionId = "";
    s_playbackState.pcmFinalSegment = false;
    clearQueuedPcmPlayback();
    s_playbackStartMs  = millis();
    Serial.println("[PLAY] Speaker started");
    logAudioMemory("wav-start");
    audioGateLeave("wav-play");
    return true;
}

static void checkPendingPlayback() {
    if (s_isPlaying || isCameraSessionActive() || !s_downloadCompleteQueue) {
        return;
    }

    DownloadedAudio completed = {};
    if (xQueueReceive(s_downloadCompleteQueue, &completed, 0) != pdTRUE) {
        return;
    }
    s_downloadInFlight = false;
    s_downloadStartedMs = 0;
    if (!completed.success || !startDownloadedWavPlayback(completed.data, completed.size)) {
        setFaceExpression(FACE_IDLE);
        processAudioQueue();
        if (!s_isPlaying && !hasPendingPlaybackWork()) {
            s_micResumeRequested = true;
        }
    }
}

PcmPlaybackResult startPcmPlayback(uint8_t* pcmData, size_t pcmSize, const String& sessionId, bool finalSegment,
                                 PcmOrigin origin, uint32_t generation) {
    clearStaleOutboundPcm();
    if (!pcmGenerationCurrent(origin, generation)) return PCM_PLAYBACK_INVALID;
    if (!pcmData || pcmSize == 0) {
        Serial.println("[PCM] Empty body");
        return PCM_PLAYBACK_INVALID;
    }
    if (sessionId.length() == 0) {
        Serial.println("[PCM] Missing session id");
        return PCM_PLAYBACK_INVALID;
    }
    if ((pcmSize % PCM_BYTES_PER_SAMPLE) != 0 || pcmSize > MAX_PCM_BYTES) {
        Serial.printf("[PCM] Invalid size: %u\n", (unsigned)pcmSize);
        return PCM_PLAYBACK_INVALID;
    }
    if (
        s_isPlaying || isPcmStreamActive() || isCameraSessionActive()
        || M5.Speaker.isPlaying()
    ) {
        if (s_playbackState.currentIsPcm && sessionId == s_playbackState.pcmSessionId &&
            origin == s_playbackState.pcmOrigin && generation == s_playbackState.pcmGeneration &&
            enqueuePcmBuffer(pcmData, pcmSize, sessionId, finalSegment, origin, generation)) {
            return PCM_PLAYBACK_QUEUED;
        }
        Serial.printf("[PCM] Busy; refusing segment session=%s current=%s\n",
                      sessionId.c_str(), s_playbackState.pcmSessionId.c_str());
        return PCM_PLAYBACK_BUSY;
    }

    if (!s_pcmQueue.empty() && (s_pcmQueue.front().sessionId != sessionId || s_pcmQueue.front().origin != origin ||
                              s_pcmQueue.front().generation != generation)) {
        clearQueuedPcmPlayback();
    }

    releaseCurrentPlaybackBuffer();

    s_currentAudioData = pcmData;
    s_currentAudioSize = pcmSize;
    s_playbackState.pcmOffset = 0;
    s_playbackState.pcmSize = pcmSize;
    s_playbackState.sampleRate = PCM_SAMPLE_RATE;
    s_playbackState.bytesPerFrame = PCM_BYTES_PER_SAMPLE;
    beginPlaybackDiagnostic(pd::Kind::Pcm, sessionId.c_str());

    const float bytes_per_sec = (float)PCM_SAMPLE_RATE * (float)PCM_BYTES_PER_SAMPLE;
    s_playbackDeadlineMs = millis() +
        (unsigned long)((pcmSize / bytes_per_sec) * 1000.0f) + 2000;

    if (!audioGateEnter("pcm-play", 1000)) {
        Serial.println("[PCM] Audio gate busy; dropped PCM playback");
        finishPlaybackDiagnostic(pd::CompletionReason::Error);
        free(s_currentAudioData);
        s_currentAudioData = nullptr;
        s_currentAudioSize = 0;
        s_playbackState.pcmSize = 0;
        setFaceExpression(FACE_IDLE);
        s_micResumeRequested = true;
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }

    if (!prepareSpeakerPlayback()) {
        Serial.println("[PCM] Speaker prepare failed");
        free(s_currentAudioData);
        s_currentAudioData = nullptr;
        s_currentAudioSize = 0;
        s_playbackState.pcmSize = 0;
        setFaceExpression(FACE_IDLE);
        s_micResumeRequested = true;
        audioGateLeave("pcm-play");
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    // Mic shutdown and speaker setup above can wait. Re-check the lease at the
    // actual start boundary, not only when the segment was accepted/queued.
    if (!pcmGenerationCurrent(origin, generation)) {
        capturePlaybackSample(pd::Phase::BeforeEnd);
        M5.Speaker.end();
        s_lastSpeakerEndMs = millis();
        finishPlaybackDiagnostic(pd::CompletionReason::Cancelled);
        releaseCurrentPlaybackBuffer();
        s_playbackState.pcmSize = 0;
        s_micResumeRequested = true;
        setFaceExpression(FACE_IDLE);
        audioGateLeave("pcm-play");
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    capturePlaybackSample(pd::Phase::PrePlay);
    bool ok = M5.Speaker.playRaw((const int16_t*)s_currentAudioData,
                                 s_currentAudioSize / sizeof(int16_t),
                                 PCM_SAMPLE_RATE,
                                 false,
                                 1,
                                 SPEAKER_PLAYBACK_CHANNEL,
                                 true);
    if (!ok) {
        Serial.println("[PCM] Speaker rejected playRaw");
        rejectSpeakerStartup("play_raw");
        free(s_currentAudioData);
        s_currentAudioData = nullptr;
        s_currentAudioSize = 0;
        s_playbackState.pcmSize = 0;
        setFaceExpression(FACE_IDLE);
        s_micResumeRequested = true;
        audioGateLeave("pcm-play");
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }

    setFaceExpression(FACE_PLAYING);
    s_playbackState.lipSyncOffset = 0;
    s_playbackState.lastLipMs = 0;
    s_isPlaying = true;
    s_playbackState.currentIsPcm = true;
    s_playbackState.pcmSessionId = sessionId;
    s_playbackState.pcmFinalSegment = finalSegment;
    s_playbackState.pcmOrigin = origin;
    s_playbackState.pcmGeneration = generation;
    s_playbackStartMs = millis();
    Serial.printf("[PCM] Speaker started: session=%s bytes=%u final=%s queue=%u @ 24kHz mono s16le\n",
                  sessionId.c_str(), (unsigned)pcmSize,
                  finalSegment ? "true" : "false", (unsigned)s_pcmQueuedBytes);
    logAudioMemory("pcm-start");
    audioGateLeave("pcm-play");
    return PCM_PLAYBACK_OK;
}

PcmPlaybackResult stagePcmPlayback(uint8_t* pcmData, size_t pcmSize, const String& sessionId, long seq, bool finalSegment,
                                 PcmOrigin origin, uint32_t generation) {
    clearStaleOutboundPcm();
    if (!pcmGenerationCurrent(origin, generation)) return PCM_PLAYBACK_INVALID;
    if (!pcmData || pcmSize == 0) {
        Serial.println("[PCM] Empty staged segment");
        return PCM_PLAYBACK_INVALID;
    }
    if (sessionId.length() == 0 || seq < 0) {
        Serial.println("[PCM] Invalid staged metadata");
        return PCM_PLAYBACK_INVALID;
    }
    if ((pcmSize % PCM_BYTES_PER_SAMPLE) != 0 || pcmSize > MAX_PCM_BYTES) {
        Serial.printf("[PCM] Invalid staged size: %u\n", (unsigned)pcmSize);
        return PCM_PLAYBACK_INVALID;
    }
    if (s_isPlaying || isPcmStreamActive() || isCameraSessionActive() || M5.Speaker.isPlaying() || s_downloadInFlight ||
        !s_audioQueue.empty() || !s_pcmQueue.empty() || (s_stagedPcmSize && s_stagedPcmOrigin != origin)) {
        Serial.printf("[PCM] Busy; refusing staged segment session=%s\n", sessionId.c_str());
        return PCM_PLAYBACK_BUSY;
    }

    const bool newSession = sessionId != s_stagedPcmSessionId || generation != s_stagedPcmGeneration;
    if (newSession) {
        if (seq != 0) {
            Serial.printf("[PCM] Staged seq mismatch for new session: got=%ld expected=0\n", seq);
            return PCM_PLAYBACK_SESSION_MISMATCH;
        }
        clearStagedPcmPlayback();
        s_stagedPcmSessionId = sessionId;
        s_stagedPcmOrigin = origin;
        s_stagedPcmGeneration = generation;
    } else if (seq != s_stagedPcmNextSeq) {
        Serial.printf("[PCM] Staged seq mismatch: session=%s got=%ld expected=%ld\n",
                      sessionId.c_str(), seq, s_stagedPcmNextSeq);
        return PCM_PLAYBACK_SESSION_MISMATCH;
    }

    if (pcmSize > MAX_PCM_BYTES - s_stagedPcmSize) {
        Serial.printf("[PCM] Staged payload too large: current=%u segment=%u\n",
                      (unsigned)s_stagedPcmSize, (unsigned)pcmSize);
        clearStagedPcmPlayback();
        return PCM_PLAYBACK_INVALID;
    }
    const size_t newSize = s_stagedPcmSize + pcmSize;
    if (!reserveStagedPcm(newSize)) {
        Serial.printf("[PCM] Staged alloc failed: required=%u\n", (unsigned)newSize);
        clearStagedPcmPlayback();
        free(pcmData);
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }

    memcpy(s_stagedPcmData + s_stagedPcmSize, pcmData, pcmSize);
    s_stagedPcmSize = newSize;
    s_stagedPcmNextSeq = seq + 1;
    free(pcmData);

    Serial.printf("[PCM] Staged segment: session=%s seq=%ld bytes=%u total=%u final=%s\n",
                  sessionId.c_str(), seq, (unsigned)pcmSize, (unsigned)s_stagedPcmSize,
                  finalSegment ? "true" : "false");

    if (!finalSegment) {
        return PCM_PLAYBACK_QUEUED;
    }

    uint8_t* stagedData = s_stagedPcmData;
    size_t stagedSize = s_stagedPcmSize;
    String stagedSession = s_stagedPcmSessionId;
    s_stagedPcmData = nullptr;
    s_stagedPcmSize = 0;
    s_stagedPcmCapacity = 0;
    s_stagedPcmSessionId = "";
    s_stagedPcmNextSeq = 0;

    PcmPlaybackResult result = startPcmPlayback(stagedData, stagedSize, stagedSession, true, origin, generation);
    if (result != PCM_PLAYBACK_OK && result != PCM_PLAYBACK_QUEUED && result != PCM_PLAYBACK_SPEAKER_FAILED) {
        // The input segment was already consumed above, including if a TCP/UDP
        // stream acquired the speaker between staging and this final start.
        free(stagedData);
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    return result;
}

// ════════════════════════════════════════
//  口パク更新（loop()から毎回呼ぶ）
// ════════════════════════════════════════
static void updateLipSync() {
    if (!s_isPlaying || s_currentAudioData == nullptr || s_currentAudioSize == 0) return;

    unsigned long now = millis();
    if (now - s_playbackState.lastLipMs < LIPSYNC_INTERVAL_MS) return;
    s_playbackState.lastLipMs = now;

    if (s_playbackState.lipSyncOffset < s_playbackState.pcmOffset) s_playbackState.lipSyncOffset = s_playbackState.pcmOffset;
    if (s_playbackState.lipSyncOffset >= s_playbackState.pcmOffset + s_playbackState.pcmSize) {
        setMouthOpen(0.0f);
        return;
    }

    int16_t* pcm = (int16_t*)(s_currentAudioData + s_playbackState.lipSyncOffset);
    size_t remainBytes = s_playbackState.pcmOffset + s_playbackState.pcmSize - s_playbackState.lipSyncOffset;
    size_t samples = min((size_t)LIPSYNC_CHUNK_SAMPLES, remainBytes / sizeof(int16_t));
    if (samples == 0) {
        setMouthOpen(0.0f);
        return;
    }

    float sum = 0.0f;
    for (size_t i = 0; i < samples; i++) {
        float v = (float)pcm[i] / 32768.0f;
        sum += v * v;
    }
    setMouthOpen(constrain(sqrtf(sum / samples) * 8.0f, 0.0f, 1.0f));
    s_playbackState.lipSyncOffset += samples * sizeof(int16_t);
}

PlaybackStatus getPlaybackStatus() {
    PlaybackStatus status;
    status.playing = s_isPlaying;
    status.pcm = s_playbackState.currentIsPcm;
    status.pcmFinalSegment = s_playbackState.pcmFinalSegment;
    status.pcmSession = s_playbackState.pcmSessionId.c_str();
    status.currentBytes = s_currentAudioSize;
    status.queuedPcmBytes = s_pcmQueuedBytes;
    status.queuedPcmSegments = s_pcmQueue.size();
    status.audioQueueDepth = s_audioQueue.size();
    status.downloadQueueDepth = s_downloadQueue ? uxQueueMessagesWaiting(s_downloadQueue) : 0;
    status.downloadInFlight = s_downloadInFlight;
    status.downloadAgeMs = s_downloadInFlight ? millis() - s_downloadStartedMs : 0;
    status.downloadWatchdogMs = DOWNLOAD_WATCHDOG_MS;
    status.micResumeRequested = s_micResumeRequested;
    status.startedMs = s_playbackStartMs;
    status.deadlineMs = s_playbackDeadlineMs;
    status.speakerVerified = s_speakerCheck.ok;
    status.speakerCheckError = s_speakerCheck.error;
    status.speakerCheckRegister = s_speakerCheck.reg;
    status.speakerCheckExpected = s_speakerCheck.expected;
    status.speakerCheckActual = s_speakerCheck.actual;
    status.speakerRejectedStarts = s_speakerRejectedStarts;
    return status;
}

const pd::Ring& getPlaybackDiagnostics() { return s_playbackDiagnostics; }
uint64_t getPlaybackDiagnosticsBootId() { return s_diagnosticsBootId; }

// ════════════════════════════════════════
//  再生完了後の次キュー処理
// ════════════════════════════════════════
static void processAudioQueue() {
    if (s_isPlaying) return;

    clearStaleOutboundPcm();
    setMouthOpen(0.0f);

    if (!s_pcmQueue.empty()) {
        PcmBuffer nextPcm = s_pcmQueue.front();
        s_pcmQueue.pop();
        s_pcmQueuedBytes -= nextPcm.size;

        PcmPlaybackResult result = startPcmPlayback(
            nextPcm.data,
            nextPcm.size,
            nextPcm.sessionId,
            nextPcm.finalSegment,
            nextPcm.origin,
            nextPcm.generation
        );
        if (result != PCM_PLAYBACK_OK) {
            if (result != PCM_PLAYBACK_SPEAKER_FAILED) {
                free(nextPcm.data);
            }
            Serial.printf("[PCM] Dropped queued segment: result=%d\n", result);
        }
        if (s_isPlaying) {
            return;
        }
    }

    checkPendingPlayback();
    if (s_isPlaying) {
        return;
    }

    if (s_audioQueue.empty()) {
        if (s_playbackState.currentIsPcm && s_playbackState.pcmFinalSegment) {
            Serial.printf("[PCM] Session complete: %s\n", s_playbackState.pcmSessionId.c_str());
        }
        s_playbackState.currentIsPcm = false;
        s_playbackState.pcmSessionId = "";
        s_playbackState.pcmFinalSegment = false;
        setFaceExpression(FACE_IDLE);
        return;
    }

    AudioTask next = s_audioQueue.top();
    s_audioQueue.pop();
    if (startPlayback(next)) {
        s_lastPlayedVoiceId = next.voice_id;
    } else {
        Serial.println("[PLAY] Dropped queued audio task: download start failed");
        processAudioQueue();
    }
}

bool enqueueAudioTask(const AudioTask& task) {
    AudioTask queuedTask = task;
    queuedTask.sequence = s_nextAudioSequence++;
    if (s_isPlaying || s_downloadInFlight || isPcmStreamActive()) {
        if (s_audioQueue.size() >= MAX_AUDIO_QUEUE_DEPTH) {
            Serial.println("[PLAY] Audio queue full");
            return false;
        }
        s_audioQueue.push(queuedTask);
        return true;
    }
    if (!startPlayback(queuedTask)) {
        return false;
    }
    s_lastPlayedVoiceId = queuedTask.voice_id;
    return true;
}

static bool notifyPlaybackFinished() {
    if (!endSpeakerPlayback()) {
        return false;
    }
    s_isPlaying = false;
    releaseCurrentPlaybackBuffer();
    setMouthOpen(0.0f);
    logAudioMemory("play-finish");
    processAudioQueue();

    if (!s_isPlaying && !hasPendingPlaybackWork()) {
        s_micResumeRequested = true;
    }
    return true;
}

void updatePlayback() {
    checkPendingPlayback();

    if (s_downloadInFlight && millis() - s_downloadStartedMs > DOWNLOAD_WATCHDOG_MS) {
        Serial.printf("[DOWNLOAD] Watchdog expired after %u ms; restarting device\n",
                      (unsigned)(millis() - s_downloadStartedMs));
        Serial.flush();
        delay(100);
        ESP.restart();
    }

    updateLipSync();

    if (s_isPlaying) {
        if (!M5.Speaker.isPlaying()) s_playbackDiagnostics.markSpeakerReportedDone(millis());
        pd::Phase phase;
        const uint32_t sampledAt = millis();
        if (s_playbackDiagnostics.nextSamplePhase(sampledAt, phase) && !isCameraSessionActive() &&
            audioGateEnter("play-diagnostics", 0)) {
            capturePlaybackSample(phase, sampledAt);
            audioGateLeave("play-diagnostics");
        }
    }

    if (s_isPlaying &&
        (millis() - s_playbackStartMs > 1000) &&
        (!M5.Speaker.isPlaying() ||
         (s_playbackDeadlineMs != 0 && millis() > s_playbackDeadlineMs))) {
        if (s_playbackDeadlineMs != 0 && millis() > s_playbackDeadlineMs) {
            s_completionReason = pd::CompletionReason::Timeout;
            Serial.println("[PLAY] Playback timeout -> force stop");
            if (audioGateEnter("play-stop", 200)) {
                M5.Speaker.stop();
                audioGateLeave("play-stop");
            } else {
                Serial.println("[PLAY] Audio gate busy; skipped forced speaker stop");
            }
            clearQueuedPcmPlayback();
        }
        notifyPlaybackFinished();
    }
}

bool isPlaybackActive() {
    return s_isPlaying;
}

bool shouldResumeMic() {
    return s_micResumeRequested && !s_isPlaying && !hasPendingPlaybackWork();
}

void clearMicResumeRequest() {
    s_micResumeRequested = false;
}

void requestMicResume() {
    s_micResumeRequested = true;
}
