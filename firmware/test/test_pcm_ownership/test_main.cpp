#include <unity.h>
#include <vector>

// Exercise the real playback implementation with hardware/network stubs. Its
// file-local queues are visible here for ownership and failure-path assertions.
#include "../../src/playback_service.cpp"

static bool cameraActive = false;
static int streamChecks = 0;
static int streamBecomesActiveAt = 0;
static uint32_t currentOutboundGeneration = 0;
static std::vector<int16_t> expectedLongPcm;
static size_t deferredReadSamples = 0;
static unsigned deferredEndReads = 0;

bool isOutboundGenerationCurrent(uint32_t generation) { return generation == currentOutboundGeneration; }

bool isCameraSessionActive() { return cameraActive; }
bool isPcmStreamActive() {
    ++streamChecks;
    return streamBecomesActiveAt && streamChecks >= streamBecomesActiveAt;
}
bool audioGateEnter(const char*, uint32_t) { return true; }
void audioGateLeave(const char*) {}
void logAudioMemory(const char*) {}
void setFaceExpression(FaceExpression) {}
void setMouthOpen(float) {}
bool downloadVoice(const String&, uint8_t**, size_t*) { return false; }

static uint8_t* pcm() {
    uint8_t* data = static_cast<uint8_t*>(malloc(2));
    data[0] = 0;
    data[1] = 0;
    return data;
}

void setUp() {
    M5.Speaker.endHook = nullptr;
    M5.Speaker.end();
    releaseCurrentPlaybackBuffer();
    clearQueuedPcmPlayback();
    s_playbackState = {};
    s_isPlaying = false;
    s_speakerCheck = {};
    s_speakerRejectedStarts = 0;
    s_playbackDiagnostics = pd::Ring({true, 1234});
    s_completionReason = pd::CompletionReason::Completed;
    s_audioQueue = {};
    s_downloadInFlight = false;
    s_downloadCompleteQueue = nullptr;
    M5 = {};
    cameraActive = false;
    streamChecks = 0;
    streamBecomesActiveAt = 0;
    currentOutboundGeneration = 0;
    testDelayHook = nullptr;
    expectedLongPcm.clear();
    deferredReadSamples = 0;
    deferredEndReads = 0;
}

void tearDown() {
    M5.Speaker.endHook = nullptr;
    M5.Speaker.end();
    releaseCurrentPlaybackBuffer();
    clearQueuedPcmPlayback();
    expectedLongPcm.clear();
}

static void test_cleanup_preserves_direct_queue_with_same_session() {
    enqueuePcmBuffer(pcm(), 2, "same", false, PcmOrigin::DIRECT);
    enqueuePcmBuffer(pcm(), 2, "same", false, PcmOrigin::OUTBOUND);
    enqueuePcmBuffer(pcm(), 2, "other", false, PcmOrigin::OUTBOUND);
    clearQueuedPcmSession("same", PcmOrigin::OUTBOUND);
    TEST_ASSERT_EQUAL_UINT(2, s_pcmQueue.size());
    TEST_ASSERT_EQUAL_UINT(4, s_pcmQueuedBytes);
    TEST_ASSERT_TRUE(s_pcmQueue.front().origin == PcmOrigin::DIRECT);
}

static void test_cleanup_preserves_direct_staging() {
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_QUEUED, stagePcmPlayback(pcm(), 2, "same", 0, false));
    clearQueuedPcmSession("same", PcmOrigin::OUTBOUND);
    TEST_ASSERT_EQUAL_UINT(2, s_stagedPcmSize);
    TEST_ASSERT_NOT_NULL(s_stagedPcmData);
}

static void test_outbound_staging_cannot_replace_direct_staging() {
    stagePcmPlayback(pcm(), 2, "same", 0, false, PcmOrigin::DIRECT);
    uint8_t* input = pcm();
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_BUSY, stagePcmPlayback(input, 2, "same", 0, false, PcmOrigin::OUTBOUND));
    free(input);
    TEST_ASSERT_TRUE(s_stagedPcmOrigin == PcmOrigin::DIRECT);
    TEST_ASSERT_EQUAL_UINT(2, s_stagedPcmSize);
}

static void test_cleanup_discards_only_queued_outbound_audio() {
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_OK, startPcmPlayback(pcm(), 2, "same", false, PcmOrigin::OUTBOUND));
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_QUEUED, startPcmPlayback(pcm(), 2, "same", true, PcmOrigin::OUTBOUND));
    uint8_t* active = s_currentAudioData;
    clearQueuedPcmSession("same", PcmOrigin::OUTBOUND);
    TEST_ASSERT_TRUE(s_isPlaying);
    TEST_ASSERT_EQUAL_PTR(active, s_currentAudioData);
    TEST_ASSERT_EQUAL_UINT(0, s_pcmQueue.size());
}

static void test_staged_failure_after_consumption_has_consumed_result() {
    streamBecomesActiveAt = 2;
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_SPEAKER_FAILED,
        stagePcmPlayback(pcm(), 2, "outbound", 0, true, PcmOrigin::OUTBOUND));
    TEST_ASSERT_NULL(s_stagedPcmData);
    TEST_ASSERT_NULL(s_currentAudioData);
    TEST_ASSERT_FALSE(s_isPlaying);
}

static void test_camera_busy_keeps_input_caller_owned() {
    cameraActive = true;
    uint8_t* input = pcm();
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_BUSY, stagePcmPlayback(input, 2, "outbound", 0, true, PcmOrigin::OUTBOUND));
    free(input);
    TEST_ASSERT_NULL(s_stagedPcmData);
}

static void test_advancing_pcm_keeps_later_segments() {
    enqueuePcmBuffer(pcm(), 2, "same", false, PcmOrigin::DIRECT);
    enqueuePcmBuffer(pcm(), 2, "same", true, PcmOrigin::DIRECT);
    processAudioQueue();
    TEST_ASSERT_TRUE(s_isPlaying);
    TEST_ASSERT_EQUAL_UINT(1, s_pcmQueue.size());
    TEST_ASSERT_EQUAL_UINT(2, s_pcmQueuedBytes);
}

static void test_same_session_different_owner_cannot_join_playback() {
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_OK, startPcmPlayback(pcm(), 2, "same", false));
    uint8_t* input = pcm();
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_BUSY, startPcmPlayback(input, 2, "same", true, PcmOrigin::OUTBOUND));
    free(input);
    TEST_ASSERT_EQUAL_UINT(0, s_pcmQueue.size());
}

static void invalidateDuringWait(uint32_t) { ++currentOutboundGeneration; }

static void test_disconnect_during_completion_wait_drops_queued_pcm() {
    enqueuePcmBuffer(pcm(), 2, "queued", true, PcmOrigin::OUTBOUND, 0);
    M5.Speaker.running = true;
    s_isPlaying = true;
    testDelayHook = invalidateDuringWait;
    TEST_ASSERT_TRUE(notifyPlaybackFinished());
    TEST_ASSERT_FALSE(s_isPlaying);
    TEST_ASSERT_FALSE(M5.Speaker.playing);
    TEST_ASSERT_EQUAL_UINT(0, s_pcmQueue.size());
}

static void test_disconnect_during_speaker_setup_does_not_start_audio() {
    M5.Mic.running = true;
    testDelayHook = invalidateDuringWait;
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_SPEAKER_FAILED,
        startPcmPlayback(pcm(), 2, "outbound", true, PcmOrigin::OUTBOUND, 0));
    TEST_ASSERT_FALSE(M5.Speaker.playing);
    TEST_ASSERT_FALSE(s_isPlaying);
    TEST_ASSERT_NULL(s_currentAudioData);
    TEST_ASSERT_TRUE(s_micResumeRequested);
}

static void test_cleanup_covers_staging_from_an_earlier_session() {
    stagePcmPlayback(pcm(), 2, "S1", 0, false, PcmOrigin::OUTBOUND, 0);
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_OK,
        startPcmPlayback(pcm(), 2, "S2", true, PcmOrigin::OUTBOUND, 0));
    TEST_ASSERT_NOT_NULL(s_stagedPcmData);
    ++currentOutboundGeneration;
    clearStaleOutboundPcm();
    TEST_ASSERT_NULL(s_stagedPcmData);
    TEST_ASSERT_EQUAL_UINT(0, s_stagedPcmSize);
    notifyPlaybackFinished();
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_QUEUED, stagePcmPlayback(pcm(), 2, "direct", 0, false));
}

static void test_stale_queue_cleanup_preserves_current_generation_and_direct() {
    enqueuePcmBuffer(pcm(), 2, "same", false, PcmOrigin::OUTBOUND, 0);
    enqueuePcmBuffer(pcm(), 2, "same", false, PcmOrigin::OUTBOUND, 1);
    enqueuePcmBuffer(pcm(), 2, "same", false, PcmOrigin::DIRECT, 0);
    currentOutboundGeneration = 1;
    clearStaleOutboundPcm();
    TEST_ASSERT_EQUAL_UINT(2, s_pcmQueue.size());
    TEST_ASSERT_EQUAL_UINT(4, s_pcmQueuedBytes);
    TEST_ASSERT_EQUAL_UINT(1, s_pcmQueue.front().generation);
}

static void assertLongPcmHeld(const TestSpeaker& speaker) {
    TEST_ASSERT_NOT_NULL(speaker.rawData);
    TEST_ASSERT_EQUAL_PTR(s_currentAudioData, speaker.rawData);
    TEST_ASSERT_EQUAL_UINT(expectedLongPcm.size(), speaker.rawSamples);
    TEST_ASSERT_EQUAL_UINT(expectedLongPcm.size() * sizeof(int16_t), s_currentAudioSize);
    TEST_ASSERT_EQUAL_UINT(24000, speaker.rawSampleRate);
    TEST_ASSERT_FALSE(speaker.rawStereo);
    TEST_ASSERT_NULL(s_stagedPcmData);
    TEST_ASSERT_EQUAL_UINT(0, s_stagedPcmSize);
    TEST_ASSERT_TRUE(s_isPlaying);
}

static void readLongPcmThrough(size_t sampleCount) {
    assertLongPcmHeld(M5.Speaker);
    TEST_ASSERT_TRUE(sampleCount <= M5.Speaker.rawSamples);
    TEST_ASSERT_TRUE(sampleCount >= deferredReadSamples);
    for (; deferredReadSamples < sampleCount; ++deferredReadSamples) {
        TEST_ASSERT_EQUAL_INT16(expectedLongPcm[deferredReadSamples],
                                M5.Speaker.rawData[deferredReadSamples]);
    }
}

static void readLongPcmBeforeSpeakerEnd(const TestSpeaker& speaker) {
    TEST_ASSERT_FALSE(speaker.running);
    assertLongPcmHeld(speaker);
    // Retain and read even after isPlaying/running become false, until end returns.
    readLongPcmThrough(expectedLongPcm.size());
    TEST_ASSERT_EQUAL_MEMORY(expectedLongPcm.data(), speaker.rawData, s_currentAudioSize);
    ++deferredEndReads;
}

static void stageLongPcm() {
    constexpr size_t pcmBytes = 9 * 24000 * sizeof(int16_t);
    expectedLongPcm.resize(pcmBytes / sizeof(int16_t));
    for (size_t i = 0; i < expectedLongPcm.size(); ++i) {
        // Include high index bits so a 64K/128K-sample wrap cannot match the pattern.
        const uint32_t value = (i * 257U + (i >> 8) * 31U + (i >> 16) * 17U) & 0xffffU;
        expectedLongPcm[i] = static_cast<int16_t>(static_cast<int32_t>(value) - 32768);
    }
    // Land exactly on each capacity boundary, then force growth with one sample.
    constexpr size_t chunk = 128 * 1024;
    const size_t segments[] = {chunk, 2, chunk - 2, 2, chunk, pcmBytes - 3 * chunk - 2};
    size_t offset = 0;
    long seq = 0;
    const auto* expectedBytes = reinterpret_cast<const uint8_t*>(expectedLongPcm.data());
    M5.Mic.running = true;
    for (const size_t bytes : segments) {
        TEST_ASSERT_TRUE(offset + bytes <= pcmBytes);
        auto* input = static_cast<uint8_t*>(malloc(bytes));
        TEST_ASSERT_NOT_NULL(input);
        memcpy(input, expectedBytes + offset, bytes);
        offset += bytes;
        const bool final = offset == pcmBytes;
        TEST_ASSERT_EQUAL(final ? PCM_PLAYBACK_OK : PCM_PLAYBACK_QUEUED,
            stagePcmPlayback(input, bytes, "long-staged", seq++, final, PcmOrigin::OUTBOUND, 0));
        if (!final) {
            TEST_ASSERT_EQUAL_UINT(0, M5.Speaker.playRawCount);
            TEST_ASSERT_NULL(s_currentAudioData);
            TEST_ASSERT_EQUAL_UINT(offset, s_stagedPcmSize);
            const size_t capacity = offset <= 131072 ? 131072 : (offset <= 262144 ? 262144 : 524288);
            TEST_ASSERT_EQUAL_UINT(capacity, s_stagedPcmCapacity);
            TEST_ASSERT_EQUAL_MEMORY(expectedBytes, s_stagedPcmData, offset);
        }
    }
    TEST_ASSERT_EQUAL_UINT(pcmBytes, offset);
    TEST_ASSERT_EQUAL_UINT(1, M5.Speaker.playRawCount);
    TEST_ASSERT_EQUAL_UINT(pcmBytes / sizeof(int16_t), M5.Speaker.rawSamples);
    TEST_ASSERT_FALSE(M5.Mic.running);
    TEST_ASSERT_TRUE(s_pcmQueue.empty());
    assertLongPcmHeld(M5.Speaker);
    M5.Speaker.endHook = readLongPcmBeforeSpeakerEnd;
}

static void assertLongPcmReleased() {
    TEST_ASSERT_EQUAL_UINT(1, deferredEndReads);
    TEST_ASSERT_EQUAL_UINT(1, M5.Speaker.endCount);
    TEST_ASSERT_EQUAL_UINT(expectedLongPcm.size(), deferredReadSamples);
    TEST_ASSERT_NULL(M5.Speaker.rawData);
    TEST_ASSERT_EQUAL_UINT(0, M5.Speaker.rawSamples);
    TEST_ASSERT_NULL(s_currentAudioData);
    TEST_ASSERT_EQUAL_UINT(0, s_currentAudioSize);
    TEST_ASSERT_FALSE(s_isPlaying);
    TEST_ASSERT_FALSE(M5.Speaker.running);
    TEST_ASSERT_TRUE(shouldResumeMic());
}

static void test_long_staged_pcm_survives_growth_and_deferred_completion() {
    stageLongPcm();
    const size_t checkpoints[] = {65536, 131071, 131072, 131073, 200000};
    for (const size_t samples : checkpoints) {
        testMillis = s_playbackStartMs + samples * 1000U / 24000U;
        updatePlayback();
        TEST_ASSERT_EQUAL_UINT(0, M5.Speaker.endCount);
        readLongPcmThrough(samples);
    }
    clearQueuedPcmPlayback();
    assertLongPcmHeld(M5.Speaker);
    M5.Speaker.playing = false;
    testMillis = s_playbackStartMs + expectedLongPcm.size() * 1000U / M5.Speaker.rawSampleRate;
    updatePlayback();
    assertLongPcmReleased();
}

static void test_long_staged_pcm_timeout_joins_reader_before_release() {
    stageLongPcm();
    readLongPcmThrough(131073);
    testMillis = s_playbackDeadlineMs + 1;
    updatePlayback();
    assertLongPcmReleased();
}

static void test_speaker_begin_failure_ends_amplifier_without_playing() {
    M5.Speaker.fail = true;
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_SPEAKER_FAILED,
        startPcmPlayback(pcm(), 2, "begin-failure", true));
    TEST_ASSERT_EQUAL_UINT(1, M5.Speaker.endCount);
    TEST_ASSERT_EQUAL_UINT(0, M5.Speaker.playRawCount);
    TEST_ASSERT_NULL(s_currentAudioData);
    TEST_ASSERT_TRUE(shouldResumeMic());
    TEST_ASSERT_EQUAL_STRING("speaker_begin", getPlaybackStatus().speakerCheckError);
}

static void test_speaker_config_mismatch_rejects_audio_before_playraw() {
    M5.In_I2C.badRegister = 0x06;
    M5.In_I2C.badValue = 0xc814;
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_SPEAKER_FAILED,
        startPcmPlayback(pcm(), 2, "bad-format", true));
    TEST_ASSERT_EQUAL_UINT(0, M5.Speaker.playRawCount);
    TEST_ASSERT_EQUAL_UINT(1, M5.Speaker.endCount);
    TEST_ASSERT_FALSE(M5.Speaker.running);
    TEST_ASSERT_NULL(s_currentAudioData);
    const auto status = getPlaybackStatus();
    TEST_ASSERT_EQUAL_UINT(1, status.speakerRejectedStarts);
    TEST_ASSERT_EQUAL_HEX16(0x14c8, status.speakerCheckExpected);
    TEST_ASSERT_EQUAL_HEX16(0xc814, status.speakerCheckActual);
    TEST_ASSERT_FALSE(status.speakerVerified);
}

static void test_speaker_i2c_read_failure_rejects_audio_before_playraw() {
    M5.In_I2C.failRead = true;
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_SPEAKER_FAILED,
        startPcmPlayback(pcm(), 2, "read-failure", true));
    TEST_ASSERT_EQUAL_UINT(0, M5.Speaker.playRawCount);
    TEST_ASSERT_EQUAL_UINT(1, M5.Speaker.endCount);
    TEST_ASSERT_EQUAL_STRING("i2c_read", getPlaybackStatus().speakerCheckError);
}

static void test_diagnostics_crc_and_url_correlation() {
    const uint8_t reference[] = "123456789";
    TEST_ASSERT_EQUAL_HEX32(0xcbf43926, playbackPcmCrc(reference, 9));
    rememberDownloadCorrelation("https://example.invalid/audio/voice-123.wav?token=secret#private");
    TEST_ASSERT_EQUAL_STRING("", s_downloadCorrelation);
    rememberDownloadCorrelation("https://user:password@example.invalid?redirect=/secret");
    TEST_ASSERT_EQUAL_STRING("", s_downloadCorrelation);
    rememberDownloadCorrelation("https://user:password@example.invalid/#private");
    TEST_ASSERT_EQUAL_STRING("", s_downloadCorrelation);
    rememberDownloadCorrelation("https://user:password@example.invalid/audio/tts_1_0123456789ab4def8123456789abcdef.wav?q=example#fragment");
    TEST_ASSERT_EQUAL_STRING("tts_1_0123456789ab4def8123456789abcdef.wav", s_downloadCorrelation);
}

static void test_url_correlation_requires_http_path_not_an_authority() {
    rememberDownloadCorrelation("HTTP://example.invalid/audio/tts_1_0123456789ab4def8123456789abcdef.wav#fragment");
    TEST_ASSERT_EQUAL_STRING("tts_1_0123456789ab4def8123456789abcdef.wav", s_downloadCorrelation);
    for (const char* url : {"//user:password@example.invalid", "example.invalid",
                            "file:///path/test.wav", "https:///missing-host.wav",
                            "http://example.invalid?next=/test.wav"}) {
        rememberDownloadCorrelation(url);
        TEST_ASSERT_EQUAL_STRING("", s_downloadCorrelation);
    }
}

static void test_diagnostics_boundary_preserves_read_clear_observation() {
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_OK, startPcmPlayback(pcm(), 2, "boundary", true));
    pd::Snapshot snapshot;
    getPlaybackDiagnostics().snapshot(snapshot);
    const uint32_t sampledAt = snapshot.record.startedMs + snapshot.record.samples[1].elapsedMs + 199;
    pd::Phase phase;
    TEST_ASSERT_TRUE(s_playbackDiagnostics.nextSamplePhase(sampledAt, phase));
    TEST_ASSERT_TRUE(phase == pd::Phase::At30Ms);
    M5.In_I2C.sysint = 0x0080;
    testMillis = sampledAt + 1;
    capturePlaybackSample(phase, sampledAt);
    getPlaybackDiagnostics().snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT(3, snapshot.record.sampleCount);
    TEST_ASSERT_EQUAL_HEX16(0x0080, snapshot.record.samples[2].readings.sysint.value);
    TEST_ASSERT_EQUAL_UINT(sampledAt - snapshot.record.startedMs, snapshot.record.samples[2].elapsedMs);
}

static void test_diagnostics_separates_read_clear_baseline_and_cached_queries() {
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_OK, startPcmPlayback(pcm(), 2, "diag", true));
    pd::Snapshot snapshot;
    const unsigned readCount = M5.In_I2C.readCount;
    TEST_ASSERT_TRUE(getPlaybackDiagnostics().snapshot(snapshot));
    TEST_ASSERT_EQUAL_UINT(readCount, M5.In_I2C.readCount);
    TEST_ASSERT_EQUAL_UINT(2, snapshot.record.sampleCount);
    TEST_ASSERT_EQUAL_HEX16(0x4000, snapshot.record.samples[0].readings.sysint.value);
    TEST_ASSERT_EQUAL_HEX16(0, snapshot.record.samples[1].readings.sysint.value);
    TEST_ASSERT_TRUE(snapshot.record.samples[0].readings.sysint.valid);
    M5.Speaker.playing = false;
    testMillis = s_playbackStartMs + 50;
    updatePlayback();
    TEST_ASSERT_TRUE(s_isPlaying);  // Existing 1-second teardown floor is unchanged.
    getPlaybackDiagnostics().snapshot(snapshot);
    TEST_ASSERT_TRUE(snapshot.record.speakerReportedDoneMs.valid);
    TEST_ASSERT_EQUAL_UINT(testMillis, snapshot.record.speakerReportedDoneMs.value);
    testMillis = s_playbackStartMs + 1001;
    updatePlayback();
    getPlaybackDiagnostics().snapshot(snapshot);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == pd::CompletionReason::Completed);
    TEST_ASSERT_TRUE(snapshot.record.crcBefore.valid && snapshot.record.crcAfter.valid);
    TEST_ASSERT_EQUAL_HEX32(snapshot.record.crcBefore.value, snapshot.record.crcAfter.value);
    TEST_ASSERT_TRUE(snapshot.record.samples[snapshot.record.sampleCount - 1].phase == pd::Phase::BeforeEnd);
}

static void test_diagnostics_failed_read_is_invalid_not_zero() {
    M5.In_I2C.failRead = true;
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_SPEAKER_FAILED, startPcmPlayback(pcm(), 2, "failure", true));
    pd::Snapshot snapshot;
    getPlaybackDiagnostics().snapshot(snapshot);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == pd::CompletionReason::SpeakerCheckFailed);
    TEST_ASSERT_FALSE(snapshot.record.samples[0].readings.sysst.valid);
    TEST_ASSERT_FALSE(snapshot.record.samples[0].readings.sysint.valid);
    TEST_ASSERT_TRUE(snapshot.record.crcAfter.valid);
}

static void test_diagnostics_timeout_records_crc_before_buffer_release() {
    TEST_ASSERT_EQUAL(PCM_PLAYBACK_OK, startPcmPlayback(pcm(), 2, "timeout", true));
    testMillis = s_playbackDeadlineMs + 1;
    updatePlayback();
    pd::Snapshot snapshot;
    getPlaybackDiagnostics().snapshot(snapshot);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == pd::CompletionReason::Timeout);
    TEST_ASSERT_TRUE(snapshot.record.crcAfter.valid);
    TEST_ASSERT_NULL(s_currentAudioData);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_cleanup_preserves_direct_queue_with_same_session);
    RUN_TEST(test_cleanup_preserves_direct_staging);
    RUN_TEST(test_outbound_staging_cannot_replace_direct_staging);
    RUN_TEST(test_cleanup_discards_only_queued_outbound_audio);
    RUN_TEST(test_staged_failure_after_consumption_has_consumed_result);
    RUN_TEST(test_camera_busy_keeps_input_caller_owned);
    RUN_TEST(test_advancing_pcm_keeps_later_segments);
    RUN_TEST(test_same_session_different_owner_cannot_join_playback);
    RUN_TEST(test_disconnect_during_completion_wait_drops_queued_pcm);
    RUN_TEST(test_disconnect_during_speaker_setup_does_not_start_audio);
    RUN_TEST(test_cleanup_covers_staging_from_an_earlier_session);
    RUN_TEST(test_stale_queue_cleanup_preserves_current_generation_and_direct);
    RUN_TEST(test_long_staged_pcm_survives_growth_and_deferred_completion);
    RUN_TEST(test_long_staged_pcm_timeout_joins_reader_before_release);
    RUN_TEST(test_speaker_begin_failure_ends_amplifier_without_playing);
    RUN_TEST(test_speaker_config_mismatch_rejects_audio_before_playraw);
    RUN_TEST(test_speaker_i2c_read_failure_rejects_audio_before_playraw);
    RUN_TEST(test_diagnostics_crc_and_url_correlation);
    RUN_TEST(test_url_correlation_requires_http_path_not_an_authority);
    RUN_TEST(test_diagnostics_boundary_preserves_read_clear_observation);
    RUN_TEST(test_diagnostics_separates_read_clear_baseline_and_cached_queries);
    RUN_TEST(test_diagnostics_failed_read_is_invalid_not_zero);
    RUN_TEST(test_diagnostics_timeout_records_crc_before_buffer_release);
    return UNITY_END();
}
