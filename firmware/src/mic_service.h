#pragma once
#include <stdint.h>

struct MicRuntimeStatus {
    bool enabled = false;
    bool running = false;
    float lastRms = 0.0f;
    float recentPeakRms = 0.0f;
    uint32_t lastFrameMs = 0;
    uint32_t frameCount = 0;
    uint32_t recordFailureCount = 0;
    uint32_t triggerCount = 0;
    uint32_t touchTriggerCount = 0;
    uint32_t storedRecordingCount = 0;
    const char* recordingSource = "none";
    const char* lastFinishReason = "none";
    uint32_t lastRecordingDurationMs = 0;
    bool lastRecordingStored = false;
    uint32_t maxRecordingMs = 0;
    uint32_t silenceHoldMs = 0;
};

bool initMicrophone();
bool suspendMicrophoneCapture(bool discardStoredRecording = true);
bool isMicrophoneCaptureStopped();
void serviceMicrophoneResume();
void updateMicrophone();
bool requestTouchRecording();
const char* getMicStateName();
MicRuntimeStatus getMicRuntimeStatus();
