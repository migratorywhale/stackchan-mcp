#pragma once
#include "Arduino.h"

struct TestMic {
    bool running = false;
    bool enabled = true;
    bool fail = false;
    unsigned beginCount = 0;
    unsigned recordCount = 0;
    bool deferRecordFill = false;
    struct Config {
        uint32_t sample_rate = 16000;
        bool stereo = false;
        uint8_t magnification = 1;
        uint8_t noise_filter_level = 0;
    };
    Config config() const { return {}; }
    void config(Config) {}
    bool isEnabled() const { return enabled; }
    bool isRunning() const { return running; }
    bool begin() { ++beginCount; running = enabled && !fail; return running; }
    void end() { running = false; }
    bool record(int16_t* data, size_t count, uint32_t) {
        ++recordCount;
        if (!deferRecordFill) memset(data, 0, count * sizeof(int16_t));
        return running && !fail;
    }
};
struct TestSpeaker {
    struct Config { uint32_t sample_rate = 48000; };
    Config config() const { return {}; }
    bool running = false;
    bool playing = false;
    bool fail = false;
    const int16_t* rawData = nullptr;
    size_t rawSamples = 0;
    uint32_t rawSampleRate = 0;
    bool rawStereo = false;
    unsigned playRawCount = 0;
    unsigned endCount = 0;
    void (*endHook)(const TestSpeaker&) = nullptr;
    bool isRunning() const { return running; }
    bool isPlaying() const { return playing; }
    bool begin() { running = !fail; return running; }
    void end() {
        running = false;
        // The real driver clears running before joining its buffer reader.
        if (endHook) endHook(*this);
        playing = false;
        rawData = nullptr;
        rawSamples = 0;
        ++endCount;
    }
    void stop() { playing = false; }
    void setVolume(int) {}
    bool playRaw(const int16_t* data, size_t count, uint32_t rate, bool stereo, int, int, bool) {
        ++playRawCount;
        playing = !fail;
        if (playing) {
            rawData = data;
            rawSamples = count;
            rawSampleRate = rate;
            rawStereo = stereo;
        }
        return playing;
    }
};
struct TestI2C {
    bool failRead = false;
    unsigned readCount = 0;
    unsigned sysintReadCount = 0;
    uint16_t sysint = 0x4000;
    int badRegister = -1;
    uint16_t badValue = 0;
    bool begin() { return true; }
    bool scanID(uint8_t) { return true; }
    bool readRegister(uint8_t addr, uint8_t reg, uint8_t* data, size_t length, uint32_t) {
        ++readCount;
        if (failRead || addr != 0x36 || length != 2) return false;
        uint16_t value = 0;
        switch (reg) {
            case 0x01: value = 0x0111; break;
            case 0x02: value = sysint; sysint = 0; ++sysintReadCount; break;
            case 0x12: value = 700; break;
            case 0x13: value = 25; break;
            case 0x14: value = 800; break;
            case 0x04: value = 0x4040; break;
            case 0x05: value = 0x0008; break;
            case 0x06: value = 0x14c8; break;
            case 0x0c: value = 0x0064; break;
            case 0x61: value = 0x0673; break;
            default: return false;
        }
        if (reg == badRegister) value = badValue;
        data[0] = value >> 8;
        data[1] = value & 0xff;
        return true;
    }
};
struct TestM5 { TestMic Mic; TestSpeaker Speaker; TestI2C In_I2C; };
inline TestM5 M5;
