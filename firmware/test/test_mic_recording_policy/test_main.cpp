#include <unity.h>

#include "config_defaults.h"
#include "mic_recording_policy.h"

void test_fallback_recording_defaults_remain_conservative() {
    TEST_ASSERT_EQUAL_UINT(8, MIC_MAX_RECORD_SECONDS);
    TEST_ASSERT_EQUAL_UINT(1500, MIC_SILENCE_HOLD_MS);
    TEST_ASSERT_EQUAL_UINT(256044, MIC_SAMPLE_RATE * MIC_MAX_RECORD_SECONDS * 2 + 44);
    TEST_ASSERT_EQUAL_FLOAT(0.0095f, MIC_TRIGGER_RMS);
    TEST_ASSERT_EQUAL_FLOAT(0.0020f, MIC_SILENCE_RMS);
    TEST_ASSERT_EQUAL_FLOAT(0.004f, MIC_VOICE_CONFIRM_RMS);
}

void test_idle_accepts_touch_regardless_of_previous_source() {
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_IDLE, RecordingSource::VOICE));
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_IDLE, RecordingSource::TOUCH));
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_IDLE, RecordingSource::NONE));
}

void test_touch_replaces_ambient_trigger() {
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_TRIGGERING, RecordingSource::VOICE));
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_TRIGGERING, RecordingSource::TOUCH));
}

void test_touch_takes_over_ambient_recording() {
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_RECORDING, RecordingSource::VOICE));
}

void test_second_touch_does_not_truncate_touch_recording() {
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_RECORDING, RecordingSource::TOUCH));
}

void test_unknown_recording_source_is_not_replaced() {
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_RECORDING, RecordingSource::NONE));
}

void test_sending_is_not_interrupted() {
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_SENDING, RecordingSource::VOICE));
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_SENDING, RecordingSource::TOUCH));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_fallback_recording_defaults_remain_conservative);
    RUN_TEST(test_idle_accepts_touch_regardless_of_previous_source);
    RUN_TEST(test_touch_replaces_ambient_trigger);
    RUN_TEST(test_touch_takes_over_ambient_recording);
    RUN_TEST(test_second_touch_does_not_truncate_touch_recording);
    RUN_TEST(test_unknown_recording_source_is_not_replaced);
    RUN_TEST(test_sending_is_not_interrupted);
    return UNITY_END();
}
