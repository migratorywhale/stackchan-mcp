#include <unity.h>

#include "../../src/touch_service.cpp"

static bool booth = false;
static bool touchOnly = false;
static bool playing = false;
static bool recordingAccepted = true;
static unsigned recordingRequests = 0;
static unsigned faceCommands = 0;
static unsigned shakes = 0;
static WhaleFace currentFace = WHALE_CALM;

bool isBoothMode() { return booth; }
bool isMicrophoneMuted() { return booth && !touchOnly; }
bool isPlaybackActive() { return playing; }
bool isPcmStreamActive() { return false; }
const char* getMicStateName() { return "idle"; }
bool requestTouchRecording() { ++recordingRequests; return recordingAccepted; }
const char* getCurrentFaceName() { return whaleFaceName(currentFace); }
uint32_t getFaceCommandRevision() { return faceCommands; }
void setWhaleFace(WhaleFace face) { currentFace = face; ++faceCommands; }
bool isServoReady() { return true; }
bool servoShake() { ++shakes; return true; }

void setUp() {
    status = {};
    pettingOwnsFace = false;
    M5StackChan = {};
    booth = false;
    touchOnly = false;
    playing = false;
    recordingAccepted = true;
    recordingRequests = 0;
    faceCommands = 0;
    shakes = 0;
    currentFace = WHALE_CALM;
    testMillis += 10000;
    TEST_ASSERT_TRUE(initTouchService());
}
void tearDown() {}

static void test_normal_click_still_requests_recording() {
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(1, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(0, faceCommands);
}

static void test_touch_only_tap_and_hold_release_request_recording() {
    booth = true;
    touchOnly = true;
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, recordingRequests);
    M5StackChan.TouchSensor.clicked = false;
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(2, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(0, status.petCount);
    TEST_ASSERT_EQUAL_UINT(0, shakes);
}

static void test_booth_click_only_animates_locally() {
    booth = true;
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(0, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(0, status.petCount);
    TEST_ASSERT_EQUAL_UINT(1, faceCommands);
    TEST_ASSERT_EQUAL_UINT(1, shakes);
    TEST_ASSERT_TRUE(currentFace == WHALE_HAPPY);
}

static void test_booth_hold_never_requests_recording() {
    booth = true;
    M5StackChan.TouchSensor.hold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(0, status.petCount);
}

static void test_hold_records_once_on_release_not_while_held() {
    M5StackChan.TouchSensor.intensities = {0, 3, 0};
    M5StackChan.TouchSensor.hold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_STRING("hold", status.lastEvent);
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
    M5StackChan.TouchSensor.hold = false;
    testMillis += 1000;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);

    M5StackChan.TouchSensor.intensities = {0, 0, 0};
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(1, status.recordRequestCount);
    TEST_ASSERT_EQUAL_STRING("recording_started", status.lastEvent);
    M5StackChan.TouchSensor.releasedAfterHold = false;
    testMillis += 1000;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, recordingRequests);
}

static void test_booth_hold_release_only_animates_locally() {
    booth = true;
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(0, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(0, status.petCount);
    TEST_ASSERT_EQUAL_UINT(1, shakes);
    TEST_ASSERT_EQUAL_STRING("booth_feedback", status.lastEvent);
}

static void test_swipe_then_hold_release_does_not_record() {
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
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
}

static void test_hold_release_respects_recent_swipe_guard() {
    handleSwipe(TouchSwipeDirection::FORWARD, testMillis);
    testMillis += 100;
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
}

static void test_hold_release_respects_suspension() {
    suspendTouchService();
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
}

static void test_hold_release_uses_existing_recording_admission() {
    recordingAccepted = false;
    M5StackChan.TouchSensor.releasedAfterHold = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(1, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(1, status.recordRequestCount);
    TEST_ASSERT_EQUAL_UINT(1, status.recordStartFailureCount);
    TEST_ASSERT_EQUAL_STRING("recording_rejected", status.lastEvent);
}

static void test_booth_feedback_does_not_interrupt_speech() {
    booth = true;
    playing = true;
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(0, faceCommands);
    TEST_ASSERT_EQUAL_UINT(0, shakes);
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
    TEST_ASSERT_EQUAL_UINT(0, status.petCount);
}

static void test_booth_swipe_does_not_emit_host_pet_notification() {
    booth = true;
    handleSwipe(TouchSwipeDirection::FORWARD, testMillis);
    handleSwipe(TouchSwipeDirection::BACKWARD, testMillis + 200);
    TEST_ASSERT_EQUAL_UINT(0, status.petCount);
    TEST_ASSERT_EQUAL_UINT(1, faceCommands);
    TEST_ASSERT_EQUAL_UINT(0, recordingRequests);
}

static void test_normal_swipe_still_notifies_host() {
    handleSwipe(TouchSwipeDirection::FORWARD, testMillis);
    handleSwipe(TouchSwipeDirection::BACKWARD, testMillis + 200);
    TEST_ASSERT_EQUAL_UINT(1, status.petCount);
    TEST_ASSERT_EQUAL_UINT(1, faceCommands);
}

static void test_feedback_does_not_restore_over_newer_face() {
    booth = true;
    M5StackChan.TouchSensor.clicked = true;
    updateTouchService();
    M5StackChan.TouchSensor.clicked = false;
    setWhaleFace(WHALE_CALM);
    const auto commands = faceCommands;
    testMillis += PETTING_DURATION_MS + 1;
    updateTouchService();
    TEST_ASSERT_EQUAL_UINT(commands, faceCommands);
    TEST_ASSERT_TRUE(currentFace == WHALE_CALM);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_normal_click_still_requests_recording);
    RUN_TEST(test_touch_only_tap_and_hold_release_request_recording);
    RUN_TEST(test_booth_click_only_animates_locally);
    RUN_TEST(test_booth_hold_never_requests_recording);
    RUN_TEST(test_hold_records_once_on_release_not_while_held);
    RUN_TEST(test_booth_hold_release_only_animates_locally);
    RUN_TEST(test_swipe_then_hold_release_does_not_record);
    RUN_TEST(test_hold_release_respects_recent_swipe_guard);
    RUN_TEST(test_hold_release_respects_suspension);
    RUN_TEST(test_hold_release_uses_existing_recording_admission);
    RUN_TEST(test_booth_feedback_does_not_interrupt_speech);
    RUN_TEST(test_booth_swipe_does_not_emit_host_pet_notification);
    RUN_TEST(test_normal_swipe_still_notifies_host);
    RUN_TEST(test_feedback_does_not_restore_over_newer_face);
    return UNITY_END();
}
