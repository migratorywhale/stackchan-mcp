#include <nvs.h>

#include "booth_mode.h"
#include "mic_service.h"
#include "playback_service.h"

namespace {
InputMode inputMode = InputMode::MUTED;
bool persisted = false;

bool saveMode(InputMode mode) {
    nvs_handle_t handle;
    if (nvs_open("sc_booth", NVS_READWRITE, &handle) != ESP_OK) return false;
    uint8_t value = 255;
    const uint8_t wanted = static_cast<uint8_t>(mode);
    const bool saved = nvs_set_u8(handle, "enabled", wanted) == ESP_OK &&
                       nvs_commit(handle) == ESP_OK &&
                       nvs_get_u8(handle, "enabled", &value) == ESP_OK &&
                       value == wanted;
    nvs_close(handle);
    return saved;
}
}  // namespace

bool initBoothMode() {
    inputMode = InputMode::MUTED;
    persisted = false;
    nvs_handle_t handle;
    if (nvs_open("sc_booth", NVS_READWRITE, &handle) == ESP_OK) {
        uint8_t saved = 255;
        const esp_err_t result = nvs_get_u8(handle, "enabled", &saved);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            inputMode = InputMode::NORMAL;
            persisted = true;
        } else if (result == ESP_OK && saved <= 2) {
            inputMode = static_cast<InputMode>(saved);
            persisted = true;
        }
        nvs_close(handle);
    }
    // An unreadable setting must not silently turn the microphone back on.
    if (isBoothMode()) suspendMicrophoneCapture();
    return persisted;
}

bool isBoothMode() { return inputMode != InputMode::NORMAL; }
bool isBoothModePersisted() { return persisted; }
bool isMicrophoneMuted() { return inputMode == InputMode::MUTED; }
bool isTouchOnlyMode() { return inputMode == InputMode::TOUCH_ONLY; }

const char* getInputModeName() {
    switch (inputMode) {
        case InputMode::NORMAL: return "normal";
        case InputMode::TOUCH_ONLY: return "touch_only";
        default: return "muted";
    }
}

bool setBoothMode(bool enabled) {
    return setInputMode(enabled ? InputMode::MUTED : InputMode::NORMAL);
}

bool setInputMode(InputMode mode) {
    if (mode != InputMode::NORMAL && mode != InputMode::MUTED &&
        mode != InputMode::TOUCH_ONLY) return false;
    if (mode == InputMode::MUTED) {
        const bool alreadySaved = isMicrophoneMuted() && persisted;
        inputMode = InputMode::MUTED;
        const bool stopped = suspendMicrophoneCapture();
        persisted = alreadySaved || saveMode(mode);
        return stopped && persisted;
    }

    if (inputMode == mode && persisted) return true;
    const bool alreadyMutedAndStopped = isMicrophoneMuted() && persisted &&
                                        isMicrophoneCaptureStopped();
    // Clear audio from the previous policy before granting any new capture.
    inputMode = InputMode::MUTED;
    persisted = false;
    // A confirmed full mute has already purged capture. Playback may now own
    // the gate; normal-mode recovery can wait until that playback finishes.
    if (!(mode == InputMode::NORMAL && alreadyMutedAndStopped) &&
        !suspendMicrophoneCapture()) return false;
    if (!saveMode(mode)) return false;
    inputMode = mode;
    persisted = true;
    // Touch-only is opened by an explicit touch, never by playback recovery.
    if (mode == InputMode::NORMAL) requestMicResume();
    return true;
}
