#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <set>
#include <AnimatedGIF.h>

// Flash is ordinary memory in this native test. Decode the actual GIF bytes.
int AnimatedGIF::openFLASH(uint8_t* data, int size, GIF_DRAW_CALLBACK* draw) {
    return open(data, size, draw);
}

struct Canvas {
    int width() const { return 320; }
    int height() const { return 240; }
    std::array<uint16_t, 320 * 240> pixels{};
    bool swap = false;
    bool getSwapBytes() const { return swap; }
    void setSwapBytes(bool value) { swap = value; }
    void fillScreen(uint16_t c) { pixels.fill(c); }
    void fillRect(int x, int y, int w, int h, uint16_t c) {
        assert(x >= 0 && y >= 0 && x + w <= width() && y + h <= height());
        for (int i = 0; i < h; ++i) std::fill_n(&pixels[(y + i) * width() + x], w, c);
    }
    void pushImage(int x, int y, int w, int h, const uint16_t* data) {
        assert(swap && h == 1 && x >= 0 && x + w <= width() && y >= 0 && y < height());
        std::copy_n(data, w, &pixels[y * width() + x]);
    }
    bool drawJpg(const uint8_t* data, uint32_t, int, int, int, int) {
        fillScreen(0x1234); return *data == 1;
    }
};
struct { Canvas Display; } M5;
struct { void println(const char*) {} } Serial;
struct { bool begin(bool) { return true; } } SPIFFS;
constexpr int TFT_BLACK = 0, portMAX_DELAY = -1, pdTRUE = 1;
using SemaphoreHandle_t = bool*;
uint32_t clockMs = 0;
uint32_t millis() { return clockMs; }
int pdMS_TO_TICKS(int ms) { return ms; }
SemaphoreHandle_t xSemaphoreCreateMutex() { static bool held = false; return &held; }
int xSemaphoreTake(bool* held, int) { assert(!*held); *held = true; return pdTRUE; }
void xSemaphoreGive(bool* held) { assert(*held); *held = false; }
void (*renderTask)(void*);
void xTaskCreatePinnedToCore(void (*f)(void*), const char*, int, void*, int, void*, int) { renderTask = f; }
void vTaskDelay(int ms);
#include "face_service.cpp"

struct Done {};
void vTaskDelay(int ms) {
    static int step = 0;
    static std::set<std::array<uint16_t, 320 * 240>> faces;
    auto& lcd = M5.Display;
    static constexpr uint8_t preview = 1, badPreview = 0;
    assert(!lcd.swap);
    clockMs += ms;
    if (step < 7) {
        assert(std::strcmp(getCurrentFaceName(), whaleFaceName(static_cast<WhaleFace>(step))) == 0);
#ifdef STACKCHAN_USE_PUBLIC_CONFIG
        assert(std::count_if(lcd.pixels.begin(), lcd.pixels.end(), [](auto c){ return c != 0; }) > 100);
        assert(faces.insert(lcd.pixels).second);
#else
        // A 2:1 canvas fits the 320x240 panel with 40 black rows top and bottom.
        assert(lcd.pixels[0] == 0 && lcd.pixels[39 * 320] == 0 && lcd.pixels[200 * 320] == 0);
        assert(lcd.pixels[40 * 320] == 0xf800 && lcd.pixels[199 * 320 + 319] == 0xf800);
#endif
        if (step < 6) setWhaleFace(static_cast<WhaleFace>(step + 1));
        else clockMs += 60;
    } else if (step == 7) {
#ifndef STACKCHAN_USE_PUBLIC_CONFIG
        assert(lcd.pixels[120 * 320 + 159] == 0xf800 && lcd.pixels[120 * 320 + 160] == 0x07e0);
#endif
        assert(showCameraPreview(&preview, 1, 100));
        setWhaleFace(WHALE_SHY);
        setFaceExpression(FACE_LISTENING);
    } else if (step < 13) {
        assert(lcd.pixels.front() == 0x1234 && lcd.pixels.back() == 0x1234);
    } else {
        assert(lcd.pixels.front() == 0 && std::strcmp(getCurrentFaceName(), "thinking") == 0);
#ifdef STACKCHAN_USE_PUBLIC_CONFIG
        Canvas expected;
        drawProceduralFace(expected, WHALE_THINKING);
        assert(lcd.pixels == expected.pixels);
#else
        assert(lcd.pixels[120 * 320 + 160] == 0xf800);
#endif
        if (step == 13) assert(!showCameraPreview(&badPreview, 1, 100));
        else throw Done{};
    }
    ++step;
}

int main() {
    initFace();
    try { renderTask(nullptr); } catch (Done&) { return 0; }
    return 1;
}
