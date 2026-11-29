#pragma once

enum class InputMode { NORMAL = 0, MUTED = 1, TOUCH_ONLY = 2 };

// Main-loop only. The persisted setting is loaded before microphone startup.
bool initBoothMode();
bool isBoothMode();
bool isBoothModePersisted();
bool setBoothMode(bool enabled);
bool isMicrophoneMuted();
bool isTouchOnlyMode();
const char* getInputModeName();
bool setInputMode(InputMode mode);
