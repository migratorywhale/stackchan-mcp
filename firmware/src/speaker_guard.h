#pragma once
#include <stddef.h>
#include <stdint.h>

struct SpeakerRegisterCheck {
    bool ok = false;
    const char* error = "not_checked";
    uint8_t reg = 0;
    uint16_t expected = 0;
    uint16_t actual = 0;
};

// Match the CoreS3 AW88298 setup in pinned M5Unified 0.2.15. The reader must
// decode the chip's two-byte, big-endian register values, not native uint16_t.
inline SpeakerRegisterCheck checkSpeakerRegisters(
    uint32_t sampleRate, bool (*readRegister)(uint8_t, uint16_t&)) {
    constexpr uint8_t rates[] = {4, 5, 6, 8, 10, 11, 15, 20, 22, 44};
    if (!sampleRate || sampleRate > 96000) return {false, "sample_rate", 0x06};
    const uint32_t rate = (sampleRate + 1102) / 2205;
    size_t index = 0;
    while (index + 1 < sizeof(rates) && rate > rates[index]) ++index;
    struct Expected { uint8_t reg; uint16_t value; };
    const Expected expected[] = {
        {0x04, 0x4040}, {0x05, 0x0008},
        {0x06, static_cast<uint16_t>(0x14c0 | index)},
        {0x0c, 0x0064}, {0x61, 0x0673},
    };
    for (const auto& item : expected) {
        uint16_t actual = 0;
        if (!readRegister(item.reg, actual))
            return {false, "i2c_read", item.reg, item.value, 0};
        if (actual != item.value)
            return {false, "register_mismatch", item.reg, item.value, actual};
    }
    return {true, "none"};
}
