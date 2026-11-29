#include <unity.h>
#include <vector>

#ifndef STACKCHAN_USE_PUBLIC_CONFIG
#define STACKCHAN_USE_PUBLIC_CONFIG
#endif

// Exercise the real lifecycle and release gesture with native hardware stubs.
#include "../../src/mic_service.cpp"
#include "../../src/recording_store.cpp"
#include "../../src/booth_mode.cpp"
#include "../../src/touch_service.cpp"

static_assert(static_cast<unsigned>(InputMode::NORMAL) == 0, "NVS normal value changed");
static_assert(static_cast<unsigned>(InputMode::MUTED) == 1, "NVS muted value changed");
static_assert(static_cast<unsigned>(InputMode::TOUCH_ONLY) == 2, "NVS touch-only value changed");

static bool gateAvailable = true;
static bool shutdownGateAvailable = true;
static const char* gateEnterHookOwner = nullptr;
static void (*gateEnterHook)(uint32_t) = nullptr;
static bool playbackActive = false;
static bool streamActive = false;
static bool resumeRequested = false;
static unsigned gateAttempts = 0;
static unsigned faceCommands = 0;
static unsigned shakes = 0;
static WhaleFace currentFace = WHALE_CALM;

bool audioGateEnter(const char* owner, uint32_t timeoutMs) {
    ++gateAttempts;
    if (gateEnterHook && gateEnterHookOwner && strcmp(owner, gateEnterHookOwner) == 0) {
        const auto hook = gateEnterHook;
        // Consume before calling: the interleaved operation may acquire a gate too.
        gateEnterHook = nullptr;
        gateEnterHookOwner = nullptr;
        hook(timeoutMs);
    }
    return gateAvailable && (shutdownGateAvailable || strcmp(owner, "mic-suspend") != 0);
}
void audioGateLeave(const char*) {}
void logAudioMemory(const char*) {}
bool isPlaybackActive() { return playbackActive; }
bool isPcmStreamActive() { return streamActive; }
void requestMicResume() { resumeRequested = true; }
void clearMicResumeRequest() { resumeRequested = false; }
bool shouldResumeMic() { return resumeRequested && !playbackActive && !streamActive; }
void setFaceExpression(FaceExpression) { ++faceCommands; }
void setWhaleFace(WhaleFace face) { currentFace = face; ++faceCommands; }
const char* getCurrentFaceName() { return whaleFaceName(currentFace); }
uint32_t getFaceCommandRevision() { return faceCommands; }
bool isServoReady() { return true; }
bool servoShake() { ++shakes; return true; }

void setUp() {
    gateEnterHook = nullptr;
    gateEnterHookOwner = nullptr;
    gateAvailable = true;
    shutdownGateAvailable = true;
    playbackActive = false;
    streamActive = false;
    testDelayHook = nullptr;
    // Also reset any private deferred-shutdown bookkeeping via the public API.
    TEST_ASSERT_TRUE(suspendMicrophoneCapture());
    clearLastRecording();
    free(record_buffer);
    record_buffer = nullptr;
    max_samples = MIC_SAMPLE_RATE * MIC_MAX_RECORD_SECONDS;
    recorded_samples = 0;
    mic_state = MIC_IDLE;
    trigger_start_ms = 0;
    silence_start_ms = 0;
    last_rms = 0.0f;
    recent_peak_rms = 0.0f;
    peak_window_start_ms = 0;
    last_frame_ms = 0;
    frame_count = 0;
    record_failure_count = 0;
    trigger_count = 0;
    touch_trigger_count = 0;
    stored_recording_count = 0;
    recording_started_ms = 0;
    recording_has_voice = false;
    recording_source = RecordingSource::NONE;
    last_finish_reason = "none";
    last_recording_duration_ms = 0;
    last_recording_stored = false;
    capture_stop_pending = false;
    pre_buf_write = 0;
    pre_buf_full = false;
    memset(pre_trigger_buf, 0, sizeof(pre_trigger_buf));
    memset(capture_frame, 0, sizeof(capture_frame));
    M5 = {};
    M5StackChan = {};
    testNvs = {};
    resumeRequested = false;
    gateAttempts = 0;
    faceCommands = 0;
    shakes = 0;
    currentFace = WHALE_CALM;
    status = {};
    trajectoryDetector.reset();
    pettingDetector.reset();
    touchSensorExpected = false;
    resumeRetryPending = false;
    pettingOwnsFace = false;
    pettingStartedMs = 0;
    pettingFaceRevision = 0;
    lastResumeAttemptMs = 0;
    lastSwipeMs = 0;
    faceBeforePetting = WHALE_CALM;
    inputMode = InputMode::MUTED;
    persisted = false;
    // Expire the microphone's function-local resume throttle between tests.
    testMillis += 60000;
    TEST_ASSERT_TRUE(initBoothMode());
    TEST_ASSERT_TRUE(initTouchService());
}

void tearDown() {
    gateEnterHook = nullptr;
    gateEnterHookOwner = nullptr;
    gateAvailable = true;
    shutdownGateAvailable = true;
    playbackActive = false;
    streamActive = false;
    testDelayHook = nullptr;
    suspendMicrophoneCapture();
    clearLastRecording();
    free(record_buffer);
    record_buffer = nullptr;
}

static void assertTouchOnly() {
    TEST_ASSERT_EQUAL_STRING("touch_only", getInputModeName());
    TEST_ASSERT_TRUE(isTouchOnlyMode());
    TEST_ASSERT_TRUE(isBoothMode());
    TEST_ASSERT_FALSE(isMicrophoneMuted());
}

static void assertFullyMuted() {
    TEST_ASSERT_EQUAL_STRING("muted", getInputModeName());
    TEST_ASSERT_TRUE(isMicrophoneMuted());
    TEST_ASSERT_TRUE(isBoothMode());
    TEST_ASSERT_FALSE(isTouchOnlyMode());
    TEST_ASSERT_FALSE(requestTouchRecording());
}

static void assertCapturePurged() {
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
    TEST_ASSERT_EQUAL_UINT(0, recording_started_ms);
    TEST_ASSERT_EQUAL_UINT(0, trigger_start_ms);
    TEST_ASSERT_EQUAL_UINT(0, silence_start_ms);
    TEST_ASSERT_FALSE(recording_has_voice);
    TEST_ASSERT_TRUE(recording_source == RecordingSource::NONE);
    TEST_ASSERT_EQUAL_UINT(0, pre_buf_write);
    TEST_ASSERT_FALSE(pre_buf_full);
    for (const int16_t sample : pre_trigger_buf) TEST_ASSERT_EQUAL_INT16(0, sample);
    if (record_buffer) {
        for (size_t i = 0; i < max_samples; ++i) TEST_ASSERT_EQUAL_INT16(0, record_buffer[i]);
    }
}

static void assertHardwareStopped() {
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(isMicrophoneCaptureStopped());
    TEST_ASSERT_FALSE(capture_stop_pending);
    for (const int16_t sample : capture_frame) TEST_ASSERT_EQUAL_INT16(0, sample);
}

static void enterTouchOnly() {
    TEST_ASSERT_TRUE(setInputMode(InputMode::TOUCH_ONLY));
    assertTouchOnly();
    TEST_ASSERT_TRUE(isBoothModePersisted());
    assertHardwareStopped();
}

static void startTouchRecording() {
    enterTouchOnly();
    TEST_ASSERT_TRUE(requestTouchRecording());
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_NOT_NULL(record_buffer);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_TRUE(recording_source == RecordingSource::TOUCH);
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
}

static void sampleFrame(int16_t amplitude, uint32_t elapsedMs = 100) {
    testMillis += elapsedMs;
    // deferRecordFill leaves this deterministic input in the real capture frame.
    M5.Mic.deferRecordFill = true;
    for (size_t i = 0; i < MIC_FRAME_SAMPLES; ++i) {
        capture_frame[i] = i % 2 == 0 ? amplitude : -amplitude;
    }
    updateMicrophone();
}

static void recordValidVoice() {
    sampleFrame(1024, TOUCH_INPUT_SETTLE_MS);
    const size_t frames = (MIC_MIN_VALID_SAMPLES + MIC_FRAME_SAMPLES - 1) / MIC_FRAME_SAMPLES;
    for (size_t i = 1; i < frames; ++i) {
        TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
        sampleFrame(1024);
    }
    TEST_ASSERT_TRUE(recorded_samples >= MIC_MIN_VALID_SAMPLES);
    TEST_ASSERT_TRUE(recording_has_voice);
}

static void endWithSilence() {
    sampleFrame(0);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    sampleFrame(0, MIC_SILENCE_HOLD_MS);
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
}

static std::vector<uint8_t> completedWav() {
    TEST_ASSERT_TRUE(hasLastRecording());
    TEST_ASSERT_TRUE(getLastRecordingSource() == RecordingSource::TOUCH);
    const RecordingSnapshot snapshot = getLastRecording();
    TEST_ASSERT_NOT_NULL(snapshot.data);
    TEST_ASSERT_TRUE(snapshot.size >= sizeof(WAVHeader) + MIC_MIN_VALID_SAMPLES * sizeof(int16_t));
    WAVHeader header;
    memcpy(&header, snapshot.data, sizeof(header));
    TEST_ASSERT_EQUAL_MEMORY("RIFF", header.riff, 4);
    TEST_ASSERT_EQUAL_MEMORY("WAVE", header.wave, 4);
    TEST_ASSERT_EQUAL_MEMORY("data", header.data_, 4);
    TEST_ASSERT_EQUAL_UINT(MIC_SAMPLE_RATE, header.sample_rate);
    TEST_ASSERT_EQUAL_UINT(1, header.channels);
    TEST_ASSERT_EQUAL_UINT(16, header.bits_per_sample);
    TEST_ASSERT_EQUAL_UINT(snapshot.size - 8, header.file_size);
    TEST_ASSERT_EQUAL_UINT(snapshot.size - sizeof(WAVHeader), header.data_size);
    TEST_ASSERT_TRUE(header.data_size <= max_samples * sizeof(int16_t));
    int16_t firstSample = 0;
    memcpy(&firstSample, snapshot.data + sizeof(WAVHeader), sizeof(firstSample));
    TEST_ASSERT_EQUAL_INT16(1024, firstSample);
    return {snapshot.data, snapshot.data + snapshot.size};
}

static void assertWavUnchanged(const std::vector<uint8_t>& expected) {
    TEST_ASSERT_TRUE(hasLastRecording());
    const RecordingSnapshot snapshot = getLastRecording();
    TEST_ASSERT_EQUAL_UINT(expected.size(), snapshot.size);
    TEST_ASSERT_NOT_NULL(snapshot.data);
    TEST_ASSERT_EQUAL_MEMORY(expected.data(), snapshot.data, expected.size());
    TEST_ASSERT_TRUE(getLastRecordingSource() == RecordingSource::TOUCH);
}

static void seedPrivateAudio() {
    TEST_ASSERT_NOT_NULL(record_buffer);
    record_buffer[0] = 1234;
    record_buffer[max_samples - 1] = 2345;
    recorded_samples = 1;
    pre_trigger_buf[0] = 3456;
    pre_trigger_buf[PRE_TRIGGER_BUFFER_SAMPLES - 1] = 4567;
    pre_buf_write = 1;
    pre_buf_full = true;
    capture_frame[0] = 5678;
    const uint8_t wav[] = {1, 2, 3, 4};
    TEST_ASSERT_TRUE(storeLastRecording(wav, sizeof(wav), RecordingSource::VOICE));
}

static void test_default_and_legacy_boolean_modes() {
    TEST_ASSERT_EQUAL_STRING("normal", getInputModeName());
    TEST_ASSERT_FALSE(isBoothMode());
    TEST_ASSERT_FALSE(isMicrophoneMuted());
    TEST_ASSERT_FALSE(isTouchOnlyMode());
    TEST_ASSERT_TRUE(isBoothModePersisted());
    TEST_ASSERT_TRUE(initMicrophone());
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_TRUE(setBoothMode(true));
    assertFullyMuted();
    TEST_ASSERT_EQUAL_UINT8(1, testNvs.value);
    assertHardwareStopped();
    TEST_ASSERT_TRUE(setBoothMode(false));
    TEST_ASSERT_EQUAL_STRING("normal", getInputModeName());
    TEST_ASSERT_FALSE(isBoothMode());
    TEST_ASSERT_EQUAL_UINT8(0, testNvs.value);
    serviceMicrophoneResume();
    TEST_ASSERT_TRUE(M5.Mic.running);
}

static void test_nvs_two_survives_reboot_before_microphone_startup() {
    enterTouchOnly();
    TEST_ASSERT_TRUE(testNvs.exists);
    TEST_ASSERT_EQUAL_UINT8(2, testNvs.value);
    const uint8_t saved = testNvs.value;
    TEST_ASSERT_TRUE(setInputMode(InputMode::NORMAL));
    serviceMicrophoneResume();
    TEST_ASSERT_TRUE(M5.Mic.running);
    testNvs.value = saved;
    const unsigned writes = testNvs.writes;
    TEST_ASSERT_TRUE(initBoothMode());
    assertTouchOnly();
    TEST_ASSERT_EQUAL_UINT(writes, testNvs.writes);
    assertHardwareStopped();
    const unsigned starts = M5.Mic.beginCount;
    initMicrophone();
    updateMicrophone();
    serviceMicrophoneResume();
    TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.recordCount);
}

static void test_legacy_nvs_zero_and_one_still_load() {
    testNvs.exists = true;
    testNvs.value = 1;
    TEST_ASSERT_TRUE(initBoothMode());
    assertFullyMuted();
    testNvs.value = 0;
    TEST_ASSERT_TRUE(initBoothMode());
    TEST_ASSERT_EQUAL_STRING("normal", getInputModeName());
    TEST_ASSERT_FALSE(isBoothMode());
}

static void test_invalid_nvs_values_fail_closed() {
    for (const uint8_t value : {uint8_t(3), uint8_t(127), uint8_t(255)}) {
        testNvs.exists = true;
        testNvs.value = value;
        TEST_ASSERT_FALSE(initBoothMode());
        assertFullyMuted();
        TEST_ASSERT_FALSE(isBoothModePersisted());
        assertHardwareStopped();
    }
}

static void test_nvs_open_read_and_type_failures_fail_closed() {
    const auto failures = {&TestNvs::beginFails, &TestNvs::readFails, &TestNvs::invalidType};
    for (const auto failure : failures) {
        testNvs = {};
        testNvs.exists = true;
        testNvs.value = 2;
        testNvs.*failure = true;
        TEST_ASSERT_FALSE(initBoothMode());
        assertFullyMuted();
        TEST_ASSERT_FALSE(isBoothModePersisted());
        initMicrophone();
        updateMicrophone();
        TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
        TEST_ASSERT_EQUAL_UINT(0, M5.Mic.recordCount);
    }
}

static void test_missing_key_read_error_is_not_factory_default() {
    testNvs.readFails = true;
    TEST_ASSERT_FALSE(initBoothMode());
    assertFullyMuted();
    TEST_ASSERT_FALSE(isBoothModePersisted());
}

static void test_idle_init_update_and_resume_never_start_or_sample() {
    enterTouchOnly();
    M5.Speaker.running = true;
    M5.Speaker.playing = true;
    for (unsigned i = 0; i < 10; ++i) {
        testMillis += 1000;
        initMicrophone();
        requestMicResume();
        serviceMicrophoneResume();
        sampleFrame(16000);
        TEST_ASSERT_FALSE(resumeRequested);
        TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    }
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.recordCount);
    TEST_ASSERT_EQUAL_UINT(0, frame_count);
    TEST_ASSERT_EQUAL_UINT(0, trigger_count);
    TEST_ASSERT_EQUAL_UINT(0, pre_buf_write);
    TEST_ASSERT_FALSE(pre_buf_full);
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(M5.Speaker.running);
    TEST_ASSERT_TRUE(M5.Speaker.playing);
}

static void test_explicit_touch_starts_cold_without_pretrigger_or_settle_audio() {
    enterTouchOnly();
    for (int16_t& sample : pre_trigger_buf) sample = -12345;
    pre_buf_write = 17;
    pre_buf_full = true;
    TEST_ASSERT_TRUE(requestTouchRecording());
    TEST_ASSERT_EQUAL_UINT(1, M5.Mic.beginCount);
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_EQUAL_UINT(1, touch_trigger_count);
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
    TEST_ASSERT_EQUAL_UINT(0, pre_buf_write);
    TEST_ASSERT_FALSE(pre_buf_full);
    sampleFrame(16000, TOUCH_INPUT_SETTLE_MS - 1);
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
    TEST_ASSERT_FALSE(recording_has_voice);
    sampleFrame(1024, 1);
    TEST_ASSERT_EQUAL_UINT(MIC_FRAME_SAMPLES, recorded_samples);
    TEST_ASSERT_EQUAL_INT16(1024, record_buffer[0]);
    const uint32_t started = recording_started_ms;
    TEST_ASSERT_FALSE(requestTouchRecording());
    TEST_ASSERT_EQUAL_UINT(started, recording_started_ms);
    TEST_ASSERT_EQUAL_UINT(1, touch_trigger_count);
}

static void test_tap_release_starts_real_touch_only_capture() {
    enterTouchOnly();
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    M5StackChan.TouchSensor.clicked = false;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(0, status.recordStartFailureCount);
    TEST_ASSERT_EQUAL_UINT(1, touch_trigger_count);
    TEST_ASSERT_EQUAL_STRING("recording_started", status.lastEvent);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_TRUE(M5.Mic.running);
}

static void test_hold_stays_off_until_release_and_starts_only_once() {
    enterTouchOnly();
    M5StackChan.TouchSensor.intensities = {0, 3, 0};
    M5StackChan.TouchSensor.hold = true;
    updateTouchService();
    M5StackChan.TouchSensor.hold = false;
    testMillis += 1500;
    updateTouchService();
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.recordCount);
    TEST_ASSERT_EQUAL_UINT(0, status.recordRequestCount);
    M5StackChan.TouchSensor.intensities = {0, 0, 0};
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    M5StackChan.TouchSensor.releasedAfterHold = false;
    testMillis += 1000;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(1, touch_trigger_count);
    TEST_ASSERT_EQUAL_UINT(1, M5.Mic.beginCount);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
}

static void test_swipe_hold_release_does_not_open_microphone() {
    enterTouchOnly();
    M5StackChan.TouchSensor.intensities = {3, 0, 0};
    updateTouchService();
    M5StackChan.TouchSensor.intensities = {0, 3, 0};
    testMillis += 100;
    updateTouchService();
    testMillis += CLICK_AFTER_SWIPE_GUARD_MS + 100;
    M5StackChan.TouchSensor.hold = true;
    updateTouchService();
    M5StackChan.TouchSensor.hold = false;
    M5StackChan.TouchSensor.intensities = {0, 0, 0};
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
    assertHardwareStopped();
}

static void test_microphone_start_failure_requires_another_explicit_touch() {
    enterTouchOnly();
    M5.Mic.fail = true;
    TEST_ASSERT_FALSE(requestTouchRecording());
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    TEST_ASSERT_EQUAL_UINT(0, touch_trigger_count);
    M5.Mic.fail = false;
    const unsigned starts = M5.Mic.beginCount;
    testMillis += 2000;
    requestMicResume();
    serviceMicrophoneResume();
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(requestTouchRecording());
    TEST_ASSERT_TRUE(M5.Mic.running);
}

static void test_gate_denial_does_not_arm_background_touch_capture() {
    enterTouchOnly();
    gateAvailable = false;
    TEST_ASSERT_FALSE(requestTouchRecording());
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    TEST_ASSERT_EQUAL_UINT(0, touch_trigger_count);
    gateAvailable = true;
    testMillis += 2000;
    serviceMicrophoneResume();
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(requestTouchRecording());
}

static void test_completed_wav_survives_idle_cleanup_and_is_consumable() {
    startTouchRecording();
    recordValidVoice();
    endWithSilence();
    const auto wav = completedWav();
    TEST_ASSERT_EQUAL_UINT(1, stored_recording_count);
    assertCapturePurged();
    assertHardwareStopped();
    const unsigned frames = M5.Mic.recordCount;
    const unsigned starts = M5.Mic.beginCount;
    for (unsigned i = 0; i < 3; ++i) {
        testMillis += 2000;
        initMicrophone();
        requestMicResume();
        serviceMicrophoneResume();
        updateMicrophone();
        assertWavUnchanged(wav);
    }
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
    // These are the store operations used by GET /audio, without a live endpoint.
    markLastRecordingConsumed();
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_NULL(getLastRecording().data);
    TEST_ASSERT_EQUAL_UINT(0, getLastRecording().size);
    TEST_ASSERT_TRUE(getLastRecordingSource() == RecordingSource::NONE);
}

static void test_sample_limit_stops_hardware_and_keeps_bounded_wav() {
    startTouchRecording();
    sampleFrame(1024, TOUCH_INPUT_SETTLE_MS);
    const size_t frameLimit = (max_samples + MIC_FRAME_SAMPLES - 1) / MIC_FRAME_SAMPLES;
    for (size_t i = 1; i < frameLimit && mic_state == MIC_RECORDING; ++i) sampleFrame(1024);
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    const auto wav = completedWav();
    TEST_ASSERT_EQUAL_UINT(sizeof(WAVHeader) + max_samples * sizeof(int16_t), wav.size());
    assertCapturePurged();
    assertHardwareStopped();
}

constexpr uint32_t recordMs = MIC_MAX_RECORD_SECONDS * 1000U;
constexpr size_t recordFrames = MIC_MAX_RECORD_SECONDS * MIC_SAMPLE_RATE / MIC_FRAME_SAMPLES;
constexpr size_t wavBytes = MIC_MAX_RECORD_SECONDS * MIC_SAMPLE_RATE * sizeof(int16_t) + sizeof(WAVHeader);

static void test_configured_touch_wav_survives_settle_and_frame_alignment() {
    TEST_ASSERT_EQUAL_UINT(recordMs + 350, TOUCH_CAPTURE_LIMIT_MS);
    startTouchRecording();
    const uint32_t started = recording_started_ms;
    sampleFrame(16000);
    sampleFrame(16000);
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
    // Half-frame scheduling delay must not make the hardware lease win the cap.
    sampleFrame(1024, 150);
    for (size_t i = 1; i < recordFrames; ++i) {
        TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
        serviceTouchCaptureLease();
        sampleFrame(1024);
    }
    TEST_ASSERT_EQUAL_UINT(recordMs + 250, testMillis - started);
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    assertHardwareStopped();
    const auto wav = completedWav();
    TEST_ASSERT_EQUAL_UINT(wavBytes, wav.size());
    TEST_ASSERT_TRUE(wav.size() <= outbound::MAX_WAV_RESPONSE_BYTES);
    const auto mic = getMicRuntimeStatus();
    TEST_ASSERT_EQUAL_STRING("max", mic.lastFinishReason);
    TEST_ASSERT_EQUAL_UINT(recordMs, mic.lastRecordingDurationMs);
    TEST_ASSERT_TRUE(mic.lastRecordingStored);
    TEST_ASSERT_EQUAL_UINT(1, mic.storedRecordingCount);
    serviceTouchCaptureLease();
    serviceMicrophoneResume();
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(1, getMicRuntimeStatus().storedRecordingCount);
    TEST_ASSERT_EQUAL_UINT(recordMs, getMicRuntimeStatus().lastRecordingDurationMs);
    assertWavUnchanged(wav);
}

static void test_pause_continues_then_finishes_at_configured_silence_limit() {
    startTouchRecording();
    recordValidVoice();
    sampleFrame(0);
    for (unsigned ms = 100; ms < MIC_SILENCE_HOLD_MS; ms += 100) sampleFrame(0);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    sampleFrame(1024);
    TEST_ASSERT_EQUAL_UINT(0, silence_start_ms);
    sampleFrame(0);
    for (unsigned ms = 100; ms < MIC_SILENCE_HOLD_MS; ms += 100) sampleFrame(0);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    const uint32_t durationMs = (recorded_samples + MIC_FRAME_SAMPLES) * 1000 / MIC_SAMPLE_RATE;
    sampleFrame(0);
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    assertHardwareStopped();
    const auto mic = getMicRuntimeStatus();
    TEST_ASSERT_EQUAL_STRING("silence", mic.lastFinishReason);
    TEST_ASSERT_EQUAL_UINT(durationMs, mic.lastRecordingDurationMs);
    TEST_ASSERT_TRUE(mic.lastRecordingStored);
    completedWav();
}

static void test_voice_pretrigger_is_inside_configured_wav_cap() {
    TEST_ASSERT_TRUE(initMicrophone());
    for (unsigned i = 0; i < 4; ++i) sampleFrame(1024);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_TRUE(recording_source == RecordingSource::VOICE);
    TEST_ASSERT_EQUAL_UINT(PRE_TRIGGER_BUFFER_SAMPLES, recorded_samples);
    for (size_t i = 0; i < recordFrames && mic_state == MIC_RECORDING; ++i) sampleFrame(1024);
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    TEST_ASSERT_TRUE(getLastRecordingSource() == RecordingSource::VOICE);
    const auto wav = getLastRecording();
    TEST_ASSERT_EQUAL_UINT(wavBytes, wav.size);
    WAVHeader header;
    memcpy(&header, wav.data, sizeof(header));
    TEST_ASSERT_EQUAL_UINT(wavBytes - sizeof(WAVHeader), header.data_size);
    TEST_ASSERT_EQUAL_UINT(recordMs, getMicRuntimeStatus().lastRecordingDurationMs);
    TEST_ASSERT_EQUAL_STRING("max", getMicRuntimeStatus().lastFinishReason);
}

static void test_final_frame_is_trimmed_to_remaining_sample_budget() {
    startTouchRecording();
    max_samples -= 23;
    for (size_t i = 0; i < recordFrames + 3 && mic_state == MIC_RECORDING; ++i) sampleFrame(1024);
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    assertHardwareStopped();
    TEST_ASSERT_EQUAL_UINT(wavBytes - 23 * sizeof(int16_t), completedWav().size());
    TEST_ASSERT_EQUAL_STRING("max", getMicRuntimeStatus().lastFinishReason);
}

static void test_no_voice_timeout_stops_hardware_without_a_wav() {
    startTouchRecording();
    sampleFrame(0, TOUCH_VOICE_START_TIMEOUT_MS - 1);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    sampleFrame(0, 1);
    TEST_ASSERT_EQUAL_STRING("touch_start_timeout", getMicRuntimeStatus().lastFinishReason);
    TEST_ASSERT_FALSE(getMicRuntimeStatus().lastRecordingStored);
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_EQUAL_UINT(0, stored_recording_count);
    assertCapturePurged();
    assertHardwareStopped();
    const unsigned frames = M5.Mic.recordCount;
    testMillis += 5000;
    serviceMicrophoneResume();
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    TEST_ASSERT_FALSE(M5.Mic.running);
}

static void test_normal_to_touch_only_cancels_active_prebuffer_and_stored_audio() {
    TEST_ASSERT_TRUE(initMicrophone());
    TEST_ASSERT_TRUE(requestTouchRecording());
    seedPrivateAudio();
    enterTouchOnly();
    assertCapturePurged();
    assertHardwareStopped();
    TEST_ASSERT_FALSE(hasLastRecording());
}

static void test_touch_only_to_normal_cancels_audio_before_resume() {
    startTouchRecording();
    seedPrivateAudio();
    TEST_ASSERT_TRUE(setInputMode(InputMode::NORMAL));
    TEST_ASSERT_EQUAL_STRING("normal", getInputModeName());
    TEST_ASSERT_EQUAL_UINT8(0, testNvs.value);
    TEST_ASSERT_TRUE(isBoothModePersisted());
    TEST_ASSERT_FALSE(hasLastRecording());
    assertCapturePurged();
    serviceMicrophoneResume();
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
}

static void test_full_mute_clears_active_capture_and_blocks_release_gestures() {
    startTouchRecording();
    seedPrivateAudio();
    TEST_ASSERT_TRUE(setBoothMode(true));
    assertFullyMuted();
    assertCapturePurged();
    assertHardwareStopped();
    TEST_ASSERT_FALSE(hasLastRecording());
    const unsigned starts = M5.Mic.beginCount;
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    M5StackChan.TouchSensor.clicked = false;
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
}

static void test_full_mute_clears_already_completed_wav() {
    startTouchRecording();
    recordValidVoice();
    endWithSilence();
    completedWav();
    TEST_ASSERT_TRUE(setInputMode(InputMode::MUTED));
    assertFullyMuted();
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_NULL(getLastRecording().data);
    assertHardwareStopped();
}

static void assertRelaxationFailures(InputMode target) {
    const auto failures = {&TestNvs::beginFails, &TestNvs::writeFails,
                           &TestNvs::commitFails, &TestNvs::readFails, &TestNvs::invalidType};
    for (const auto failure : failures) {
        testNvs = {};
        TEST_ASSERT_TRUE(setInputMode(InputMode::MUTED));
        testNvs.*failure = true;
        TEST_ASSERT_FALSE(setInputMode(target));
        assertFullyMuted();
        TEST_ASSERT_FALSE(isBoothModePersisted());
        TEST_ASSERT_FALSE(resumeRequested);
        serviceMicrophoneResume();
        updateMicrophone();
        assertHardwareStopped();
        TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
        testNvs.*failure = false;
    }
    TEST_ASSERT_TRUE(setInputMode(target));
    TEST_ASSERT_TRUE(isBoothModePersisted());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(target), testNvs.value);
    if (target == InputMode::TOUCH_ONLY) {
        assertTouchOnly();
        serviceMicrophoneResume();
        assertHardwareStopped();
        TEST_ASSERT_TRUE(requestTouchRecording());
    } else {
        serviceMicrophoneResume();
        TEST_ASSERT_TRUE(M5.Mic.running);
    }
}

static void test_full_mute_to_touch_only_requires_verified_persistence() {
    assertRelaxationFailures(InputMode::TOUCH_ONLY);
}

static void test_full_mute_to_normal_requires_verified_persistence() {
    assertRelaxationFailures(InputMode::NORMAL);
}

static void test_failed_touch_only_to_normal_write_cancels_without_enabling_ambient() {
    startTouchRecording();
    seedPrivateAudio();
    testNvs.writeFails = true;
    TEST_ASSERT_FALSE(setInputMode(InputMode::NORMAL));
    TEST_ASSERT_TRUE(isBoothMode());
    TEST_ASSERT_FALSE(isBoothModePersisted());
    TEST_ASSERT_FALSE(hasLastRecording());
    assertCapturePurged();
    serviceMicrophoneResume();
    assertHardwareStopped();
}

static void test_failed_full_mute_write_still_clears_and_blocks_capture() {
    startTouchRecording();
    seedPrivateAudio();
    testNvs.writeFails = true;
    TEST_ASSERT_FALSE(setInputMode(InputMode::MUTED));
    assertFullyMuted();
    TEST_ASSERT_FALSE(isBoothModePersisted());
    TEST_ASSERT_FALSE(hasLastRecording());
    assertCapturePurged();
    assertHardwareStopped();
}

static void test_failed_stop_blocks_relaxation_until_cleanup_retry() {
    TEST_ASSERT_TRUE(initMicrophone());
    TEST_ASSERT_TRUE(requestTouchRecording());
    seedPrivateAudio();
    gateAvailable = false;
    TEST_ASSERT_FALSE(setInputMode(InputMode::MUTED));
    TEST_ASSERT_FALSE(setInputMode(InputMode::TOUCH_ONLY));
    assertFullyMuted();
    const unsigned frames = M5.Mic.recordCount;
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    TEST_ASSERT_FALSE(isMicrophoneCaptureStopped());
    M5.Mic.running = false;
    capture_frame[0] = 9876;
    gateAvailable = true;
    serviceMicrophoneResume();
    assertCapturePurged();
    assertHardwareStopped();
    enterTouchOnly();
    TEST_ASSERT_TRUE(requestTouchRecording());
}

static void test_completed_wav_survives_failed_shutdown_and_cleanup_retry() {
    startTouchRecording();
    recordValidVoice();
    shutdownGateAvailable = false;
    endWithSilence();
    const auto wav = completedWav();
    TEST_ASSERT_TRUE(capture_stop_pending);
    TEST_ASSERT_FALSE(isMicrophoneCaptureStopped());
    assertCapturePurged();
    const unsigned frames = M5.Mic.recordCount;
    TEST_ASSERT_FALSE(requestTouchRecording());
    updateMicrophone();
    serviceMicrophoneResume();
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    assertWavUnchanged(wav);
    // Simulate a final asynchronous write after another audio task called end().
    M5.Mic.running = false;
    capture_frame[0] = 9876;
    shutdownGateAvailable = true;
    serviceMicrophoneResume();
    assertHardwareStopped();
    assertWavUnchanged(wav);
    TEST_ASSERT_FALSE(resumeRequested);
}

static void test_full_mute_overrides_pending_wav_preservation() {
    startTouchRecording();
    recordValidVoice();
    shutdownGateAvailable = false;
    endWithSilence();
    completedWav();
    TEST_ASSERT_FALSE(setInputMode(InputMode::MUTED));
    assertFullyMuted();
    TEST_ASSERT_FALSE(hasLastRecording());
    shutdownGateAvailable = true;
    serviceMicrophoneResume();
    assertHardwareStopped();
    TEST_ASSERT_FALSE(hasLastRecording());
}

static void test_default_suspend_discards_stored_wav() {
    startTouchRecording();
    recordValidVoice();
    endWithSilence();
    completedWav();
    TEST_ASSERT_TRUE(suspendMicrophoneCapture());
    TEST_ASSERT_FALSE(hasLastRecording());
    assertHardwareStopped();
}

static void test_playback_and_pcm_reject_touch_without_interrupting_speaker() {
    enterTouchOnly();
    for (unsigned pcm = 0; pcm < 2; ++pcm) {
        playbackActive = pcm == 0;
        streamActive = pcm == 1;
        M5.Speaker.running = true;
        M5.Speaker.playing = true;
        TEST_ASSERT_FALSE(requestTouchRecording());
        requestMicResume();
        serviceMicrophoneResume();
        updateMicrophone();
        TEST_ASSERT_TRUE(M5.Speaker.running);
        TEST_ASSERT_TRUE(M5.Speaker.playing);
        TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
        TEST_ASSERT_EQUAL_UINT(0, M5.Mic.recordCount);
        playbackActive = false;
        streamActive = false;
        M5.Speaker.playing = false;
        testMillis += 2000;
        requestMicResume();
        serviceMicrophoneResume();
        TEST_ASSERT_FALSE(resumeRequested);
        TEST_ASSERT_FALSE(M5.Mic.running);
        TEST_ASSERT_EQUAL_UINT(0, M5.Mic.beginCount);
    }
}

static void assertPlaybackInterruptCancels(bool pcm, bool alreadyStopped) {
    startTouchRecording();
    recordValidVoice();
    playbackActive = !pcm;
    streamActive = pcm;
    M5.Speaker.running = true;
    M5.Speaker.playing = true;
    if (alreadyStopped) M5.Mic.running = false;
    const unsigned frames = M5.Mic.recordCount;
    serviceMicrophoneResume();
    updateMicrophone();
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    assertCapturePurged();
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_TRUE(M5.Speaker.running);
    TEST_ASSERT_TRUE(M5.Speaker.playing);
    playbackActive = false;
    streamActive = false;
    M5.Mic.running = false;
    M5.Speaker.playing = false;
    testMillis += 2000;
    requestMicResume();
    serviceMicrophoneResume();
    updateMicrophone();
    assertHardwareStopped();
    TEST_ASSERT_EQUAL_UINT(1, M5.Mic.beginCount);
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_TRUE(requestTouchRecording());
    TEST_ASSERT_EQUAL_UINT(0, recorded_samples);
}

static void test_playback_interrupt_cancels_active_capture() {
    assertPlaybackInterruptCancels(false, false);
}

static void test_pcm_interrupt_cancels_even_if_hardware_already_stopped() {
    assertPlaybackInterruptCancels(true, true);
}

static void test_playback_recovery_preserves_completed_wav_without_starting_mic() {
    startTouchRecording();
    recordValidVoice();
    endWithSilence();
    const auto wav = completedWav();
    playbackActive = true;
    M5.Speaker.running = true;
    M5.Speaker.playing = true;
    requestMicResume();
    serviceMicrophoneResume();
    updateMicrophone();
    assertWavUnchanged(wav);
    playbackActive = false;
    M5.Speaker.playing = false;
    testMillis += 2000;
    serviceMicrophoneResume();
    updateMicrophone();
    assertWavUnchanged(wav);
    assertHardwareStopped();
    TEST_ASSERT_EQUAL_UINT(1, M5.Mic.beginCount);
}

static void test_normal_resume_still_waits_for_playback() {
    enterTouchOnly();
    playbackActive = true;
    M5.Speaker.running = true;
    M5.Speaker.playing = true;
    TEST_ASSERT_TRUE(setBoothMode(false));
    serviceMicrophoneResume();
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(M5.Speaker.playing);
    playbackActive = false;
    M5.Speaker.playing = false;
    testMillis += 2000;
    serviceMicrophoneResume();
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_FALSE(resumeRequested);
}

static void assertHardElapsedCap(bool denyGate, bool wrapClock) {
    enterTouchOnly();
    if (wrapClock) testMillis = UINT32_MAX - 2000;
    TEST_ASSERT_TRUE(requestTouchRecording());
    const uint32_t started = recording_started_ms;
    recordValidVoice();
    TEST_ASSERT_TRUE(recorded_samples < max_samples);
    const unsigned frames = M5.Mic.recordCount;
    if (denyGate) gateAvailable = false;
    else M5.Mic.fail = true;
    const uint32_t hardLimitMs = MIC_MAX_RECORD_SECONDS * 1000U + 250U +
        (MIC_FRAME_SAMPLES * 1000U + MIC_SAMPLE_RATE - 1) / MIC_SAMPLE_RATE;
    testMillis = started + hardLimitMs - 1;
    updateMicrophone();
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    if (denyGate) TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    else TEST_ASSERT_TRUE(record_failure_count > 0);
    testMillis = started + hardLimitMs;
    updateMicrophone();
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    const auto wav = completedWav();
    TEST_ASSERT_EQUAL_STRING("time_limit", getMicRuntimeStatus().lastFinishReason);
    TEST_ASSERT_TRUE(getMicRuntimeStatus().lastRecordingStored);
    TEST_ASSERT_EQUAL_UINT((wav.size() - sizeof(WAVHeader)) / sizeof(int16_t) * 1000 / MIC_SAMPLE_RATE,
                           getMicRuntimeStatus().lastRecordingDurationMs);
    assertCapturePurged();
    if (denyGate) TEST_ASSERT_TRUE(capture_stop_pending);
    gateAvailable = true;
    M5.Mic.fail = false;
    serviceMicrophoneResume();
    assertHardwareStopped();
    assertWavUnchanged(wav);
    TEST_ASSERT_EQUAL_UINT(1, M5.Mic.beginCount);
}

static void test_elapsed_cap_stops_despite_sampling_failures() {
    assertHardElapsedCap(false, false);
}

static void test_elapsed_cap_stops_despite_gate_starvation() {
    assertHardElapsedCap(true, false);
}

static void test_elapsed_cap_handles_millis_wraparound() {
    assertHardElapsedCap(false, true);
}

static void test_independent_deadline_stops_hardware_without_main_loop() {
    startTouchRecording();
    recordValidVoice();
    const unsigned frames = frame_count;
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS;
    serviceTouchCaptureLease();
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(touchLeaseExpired.load());
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_EQUAL_UINT(frames, frame_count);
    updateMicrophone();
    TEST_ASSERT_EQUAL(MIC_IDLE, mic_state);
    TEST_ASSERT_TRUE(hasLastRecording());
    assertHardwareStopped();
}

static void test_independent_deadline_retries_gate_and_handles_clock_wrap() {
    enterTouchOnly();
    testMillis = UINT32_MAX - 2000;
    TEST_ASSERT_TRUE(requestTouchRecording());
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS;
    gateAvailable = false;
    serviceTouchCaptureLease();
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_TRUE(touchLeaseArmed.load());
    gateAvailable = true;
    serviceTouchCaptureLease();
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_FALSE(touchLeaseArmed.load());
}

static void assertDeadlineWavStoredOnce(const std::vector<int16_t>& samples) {
    const auto wav = completedWav();
    TEST_ASSERT_EQUAL_UINT(sizeof(WAVHeader) + samples.size() * sizeof(int16_t), wav.size());
    TEST_ASSERT_EQUAL_MEMORY(samples.data(), wav.data() + sizeof(WAVHeader),
                             samples.size() * sizeof(int16_t));
    TEST_ASSERT_EQUAL_UINT(1, stored_recording_count);
    assertCapturePurged();
    assertHardwareStopped();
    const unsigned starts = M5.Mic.beginCount;
    const unsigned frames = M5.Mic.recordCount;
    for (unsigned i = 0; i < 3; ++i) {
        testMillis += 2000;
        serviceTouchCaptureLease();
        updateMicrophone();
        requestMicResume();
        serviceMicrophoneResume();
        assertWavUnchanged(wav);
        TEST_ASSERT_EQUAL_UINT(1, stored_recording_count);
        TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
        TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
        TEST_ASSERT_FALSE(resumeRequested);
        assertHardwareStopped();
    }
}

static void test_deadline_between_running_check_and_record_gate_never_records() {
    startTouchRecording();
    recordValidVoice();
    const std::vector<int16_t> samples(record_buffer, record_buffer + recorded_samples);
    const unsigned frames = M5.Mic.recordCount;
    const unsigned starts = M5.Mic.beginCount;
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS - 1;
    gateEnterHookOwner = "mic-record";
    gateEnterHook = [](uint32_t timeoutMs) {
        TEST_ASSERT_EQUAL_UINT(0, timeoutMs);
        TEST_ASSERT_TRUE(M5.Mic.running);
        TEST_ASSERT_FALSE(touchLeaseExpired.load());
        ++testMillis;
        serviceTouchCaptureLease();
        TEST_ASSERT_FALSE(M5.Mic.running);
        TEST_ASSERT_TRUE(touchLeaseExpired.load());
    };
    updateMicrophone();
    TEST_ASSERT_TRUE(gateEnterHook == nullptr);
    // The native record stub does not auto-begin like the driver; forbid the call itself.
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_EQUAL_UINT(samples.size(), recorded_samples);
    TEST_ASSERT_EQUAL_MEMORY(samples.data(), record_buffer, samples.size() * sizeof(int16_t));
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_FALSE(hasLastRecording());
    serviceMicrophoneResume();
    assertDeadlineWavStoredOnce(samples);
}

static void test_deadline_between_update_and_resume_preserves_wav_once() {
    startTouchRecording();
    recordValidVoice();
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS - 1;
    sampleFrame(1024, 0);
    const std::vector<int16_t> samples(record_buffer, record_buffer + recorded_samples);
    const unsigned frames = M5.Mic.recordCount;
    ++testMillis;
    serviceTouchCaptureLease();
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(touchLeaseExpired.load());
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_FALSE(hasLastRecording());
    // Resume runs before the next update gets a chance to finish this recording.
    serviceMicrophoneResume();
    TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
    assertDeadlineWavStoredOnce(samples);
}

static void test_resume_during_deadline_end_waits_for_gate_without_losing_samples() {
    startTouchRecording();
    recordValidVoice();
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS - 1;
    sampleFrame(1024, 0);
    const std::vector<int16_t> samples(record_buffer, record_buffer + recorded_samples);
    const unsigned frames = M5.Mic.recordCount;
    const unsigned starts = M5.Mic.beginCount;
    gateEnterHookOwner = "mic-touch-status";
    gateEnterHook = [](uint32_t timeoutMs) {
        TEST_ASSERT_EQUAL_UINT(0, timeoutMs);
        ++testMillis;
        // Model Mic.end() in progress: running cleared, result unpublished, gate held.
        M5.Mic.running = false;
        gateAvailable = false;
        TEST_ASSERT_TRUE(touchLeaseArmed.load());
        TEST_ASSERT_FALSE(touchLeaseExpired.load());
    };
    serviceMicrophoneResume();
    TEST_ASSERT_TRUE(gateEnterHook == nullptr);
    for (unsigned i = 0; i < 3; ++i) {
        TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
        TEST_ASSERT_TRUE(recording_source == RecordingSource::TOUCH);
        TEST_ASSERT_TRUE(recording_has_voice);
        TEST_ASSERT_FALSE(capture_stop_pending);
        TEST_ASSERT_FALSE(M5.Mic.running);
        TEST_ASSERT_FALSE(touchLeaseExpired.load());
        TEST_ASSERT_EQUAL_UINT(samples.size(), recorded_samples);
        TEST_ASSERT_EQUAL_MEMORY(samples.data(), record_buffer, samples.size() * sizeof(int16_t));
        TEST_ASSERT_FALSE(hasLastRecording());
        TEST_ASSERT_EQUAL_UINT(0, stored_recording_count);
        TEST_ASSERT_EQUAL_UINT(frames, M5.Mic.recordCount);
        TEST_ASSERT_EQUAL_UINT(starts, M5.Mic.beginCount);
        serviceMicrophoneResume();
    }
    gateAvailable = true;
    serviceTouchCaptureLease();
    TEST_ASSERT_TRUE(touchLeaseExpired.load());
    TEST_ASSERT_FALSE(touchLeaseArmed.load());
    serviceMicrophoneResume();
    assertDeadlineWavStoredOnce(samples);
}

static void test_full_mute_discards_expired_touch_before_resume() {
    startTouchRecording();
    recordValidVoice();
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS;
    serviceTouchCaptureLease();
    TEST_ASSERT_TRUE(touchLeaseExpired.load());
    TEST_ASSERT_EQUAL(MIC_RECORDING, mic_state);
    TEST_ASSERT_TRUE(setInputMode(InputMode::MUTED));
    serviceMicrophoneResume();
    updateMicrophone();
    serviceTouchCaptureLease();
    assertFullyMuted();
    assertCapturePurged();
    assertHardwareStopped();
    TEST_ASSERT_FALSE(touchLeaseArmed.load());
    TEST_ASSERT_FALSE(touchLeaseExpired.load());
    TEST_ASSERT_FALSE(hasLastRecording());
    TEST_ASSERT_EQUAL_UINT(0, stored_recording_count);
    TEST_ASSERT_EQUAL_UINT(1, M5.Mic.beginCount);
}

static void test_old_touch_deadline_cannot_stop_normal_mode() {
    startTouchRecording();
    testMillis = touchLeaseStartedMs + TOUCH_CAPTURE_LIMIT_MS;
    gateEnterHookOwner = "mic-touch-deadline";
    gateEnterHook = [](uint32_t) {
        // The old watchdog already saw armed=true before normal mode takes the gate.
        TEST_ASSERT_TRUE(touchLeaseArmed.load());
        TEST_ASSERT_TRUE(setBoothMode(false));
        testMillis += 2000;
        serviceMicrophoneResume();
        TEST_ASSERT_TRUE(M5.Mic.running);
        TEST_ASSERT_FALSE(touchLeaseArmed.load());
        testMillis += TOUCH_CAPTURE_LIMIT_MS;
    };
    serviceTouchCaptureLease();
    TEST_ASSERT_TRUE(gateEnterHook == nullptr);
    TEST_ASSERT_EQUAL_STRING("normal", getInputModeName());
    TEST_ASSERT_TRUE(M5.Mic.running);
    TEST_ASSERT_FALSE(touchLeaseArmed.load());
    TEST_ASSERT_FALSE(touchLeaseExpired.load());
    TEST_ASSERT_EQUAL_UINT(2, M5.Mic.beginCount);
}

static void test_confirmed_full_mute_can_select_normal_during_pcm_gate_lock() {
    TEST_ASSERT_TRUE(setBoothMode(true));
    gateAvailable = false;
    streamActive = true;
    TEST_ASSERT_TRUE(setBoothMode(false));
    TEST_ASSERT_EQUAL_STRING("normal", getInputModeName());
    TEST_ASSERT_TRUE(isBoothModePersisted());
    TEST_ASSERT_EQUAL_UINT8(0, testNvs.value);
    serviceMicrophoneResume();
    TEST_ASSERT_FALSE(M5.Mic.running);
    gateAvailable = true;
    streamActive = false;
    testMillis += 2000;
    serviceMicrophoneResume();
    TEST_ASSERT_TRUE(M5.Mic.running);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_default_and_legacy_boolean_modes);
    RUN_TEST(test_nvs_two_survives_reboot_before_microphone_startup);
    RUN_TEST(test_legacy_nvs_zero_and_one_still_load);
    RUN_TEST(test_invalid_nvs_values_fail_closed);
    RUN_TEST(test_nvs_open_read_and_type_failures_fail_closed);
    RUN_TEST(test_missing_key_read_error_is_not_factory_default);
    RUN_TEST(test_idle_init_update_and_resume_never_start_or_sample);
    RUN_TEST(test_explicit_touch_starts_cold_without_pretrigger_or_settle_audio);
    RUN_TEST(test_tap_release_starts_real_touch_only_capture);
    RUN_TEST(test_hold_stays_off_until_release_and_starts_only_once);
    RUN_TEST(test_swipe_hold_release_does_not_open_microphone);
    RUN_TEST(test_microphone_start_failure_requires_another_explicit_touch);
    RUN_TEST(test_gate_denial_does_not_arm_background_touch_capture);
    RUN_TEST(test_completed_wav_survives_idle_cleanup_and_is_consumable);
    RUN_TEST(test_sample_limit_stops_hardware_and_keeps_bounded_wav);
    RUN_TEST(test_configured_touch_wav_survives_settle_and_frame_alignment);
    RUN_TEST(test_pause_continues_then_finishes_at_configured_silence_limit);
    RUN_TEST(test_voice_pretrigger_is_inside_configured_wav_cap);
    RUN_TEST(test_final_frame_is_trimmed_to_remaining_sample_budget);
    RUN_TEST(test_no_voice_timeout_stops_hardware_without_a_wav);
    RUN_TEST(test_normal_to_touch_only_cancels_active_prebuffer_and_stored_audio);
    RUN_TEST(test_touch_only_to_normal_cancels_audio_before_resume);
    RUN_TEST(test_full_mute_clears_active_capture_and_blocks_release_gestures);
    RUN_TEST(test_full_mute_clears_already_completed_wav);
    RUN_TEST(test_full_mute_to_touch_only_requires_verified_persistence);
    RUN_TEST(test_full_mute_to_normal_requires_verified_persistence);
    RUN_TEST(test_failed_touch_only_to_normal_write_cancels_without_enabling_ambient);
    RUN_TEST(test_failed_full_mute_write_still_clears_and_blocks_capture);
    RUN_TEST(test_failed_stop_blocks_relaxation_until_cleanup_retry);
    RUN_TEST(test_completed_wav_survives_failed_shutdown_and_cleanup_retry);
    RUN_TEST(test_full_mute_overrides_pending_wav_preservation);
    RUN_TEST(test_default_suspend_discards_stored_wav);
    RUN_TEST(test_playback_and_pcm_reject_touch_without_interrupting_speaker);
    RUN_TEST(test_playback_interrupt_cancels_active_capture);
    RUN_TEST(test_pcm_interrupt_cancels_even_if_hardware_already_stopped);
    RUN_TEST(test_playback_recovery_preserves_completed_wav_without_starting_mic);
    RUN_TEST(test_normal_resume_still_waits_for_playback);
    RUN_TEST(test_elapsed_cap_stops_despite_sampling_failures);
    RUN_TEST(test_elapsed_cap_stops_despite_gate_starvation);
    RUN_TEST(test_elapsed_cap_handles_millis_wraparound);
    RUN_TEST(test_independent_deadline_stops_hardware_without_main_loop);
    RUN_TEST(test_independent_deadline_retries_gate_and_handles_clock_wrap);
    RUN_TEST(test_deadline_between_running_check_and_record_gate_never_records);
    RUN_TEST(test_deadline_between_update_and_resume_preserves_wav_once);
    RUN_TEST(test_resume_during_deadline_end_waits_for_gate_without_losing_samples);
    RUN_TEST(test_full_mute_discards_expired_touch_before_resume);
    RUN_TEST(test_old_touch_deadline_cannot_stop_normal_mode);
    RUN_TEST(test_confirmed_full_mute_can_select_normal_during_pcm_gate_lock);
    return UNITY_END();
}
