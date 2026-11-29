#include "face_service.h"
#include "procedural_face.h"
#include <M5Unified.h>
#include <SPIFFS.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#if !defined(STACKCHAN_USE_PUBLIC_CONFIG)
#if __has_include("gif_assets_local.h")
#define STACKCHAN_HAS_LOCAL_FACE_ART
#include "gif_assets_local.h"
#include "face_gif_line.h"
#include <AnimatedGIF.h>
#endif
#endif

namespace {
std::atomic<WhaleFace> currentFace{WHALE_CALM};
std::atomic<bool> redraw{true};
std::atomic<uint32_t> faceCommandRevision{0};
SemaphoreHandle_t displayMutex = nullptr;
// Accessed only while holding displayMutex.
bool previewActive = false;
uint32_t previewUntil = 0;

#ifdef STACKCHAN_HAS_LOCAL_FACE_ART
struct GifAsset { const uint8_t* data; size_t length; };
const GifAsset assets[] = {
    {face_gif_calm, face_gif_calm_len}, {face_gif_thinking, face_gif_thinking_len},
    {face_gif_happy, face_gif_happy_len}, {face_gif_sleepy, face_gif_sleepy_len},
    {face_gif_shy, face_gif_shy_len}, {face_gif_smug, face_gif_smug_len},
    {face_gif_pouty, face_gif_pouty_len},
};
static_assert(sizeof(assets) / sizeof(assets[0]) == WHALE_POUTY + 1, "Missing face asset");

AnimatedGIF gif;
void drawGif(GIFDRAW* line) {
    drawFaceGifLine(M5.Display, *line, gif.getCanvasWidth(), gif.getCanvasHeight());
}
#endif

bool due(uint32_t now, uint32_t deadline) {
    return static_cast<int32_t>(now - deadline) >= 0;
}

void faceTask(void*) {
#ifdef STACKCHAN_HAS_LOCAL_FACE_ART
    bool gifOpen = false;
    uint32_t nextFrame = 0;
    gif.begin(GIF_PALETTE_RGB565_LE);
#endif
    while (true) {
        // Without a mutex this task is the only renderer; previews are disabled.
        if (displayMutex) xSemaphoreTake(displayMutex, portMAX_DELAY);
        const uint32_t now = millis();
        if (previewActive && due(now, previewUntil)) {
            previewActive = false;
            redraw.store(true);
        }
        if (!previewActive) {
            const bool changed = redraw.exchange(false);
            const WhaleFace face = currentFace.load();
            if (changed) {
#ifdef STACKCHAN_HAS_LOCAL_FACE_ART
                if (gifOpen) gif.close();
                const auto& asset = assets[face];
                gifOpen = asset.length && gif.openFLASH(const_cast<uint8_t*>(asset.data), asset.length, drawGif);
                nextFrame = now;
                if (gifOpen) M5.Display.fillScreen(TFT_BLACK);
                else
#endif
                    drawProceduralFace(M5.Display, face);
            }
#ifdef STACKCHAN_HAS_LOCAL_FACE_ART
            if (gifOpen && due(now, nextFrame)) {
                int frameMs = 0;
                const bool swap = M5.Display.getSwapBytes();
                M5.Display.setSwapBytes(true);
                const int result = gif.playFrame(false, &frameMs);
                M5.Display.setSwapBytes(swap);
                if (result < 0) {
                    gif.close();
                    gifOpen = false;
                    drawProceduralFace(M5.Display, face);
                } else {
                    if (result == 0) gif.reset();
                    nextFrame = now + (frameMs > 0 ? frameMs : 20);
                }
            }
#endif
        }
        if (displayMutex) xSemaphoreGive(displayMutex);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
}  // namespace

void initFace() {
    if (!SPIFFS.begin(true)) Serial.println("[FACE] SPIFFS mount failed");
    displayMutex = xSemaphoreCreateMutex();
    if (!displayMutex) Serial.println("[FACE] Camera preview disabled: no display mutex");
    xTaskCreatePinnedToCore(faceTask, "face", 8192, nullptr, 1, nullptr, 1);
}

void setFaceExpression(FaceExpression expr) {
    WhaleFace target = WHALE_CALM;
    switch (expr) {
        case FACE_LISTENING:
        case FACE_THINKING: target = WHALE_THINKING; break;
        case FACE_HAPPY:
        case FACE_PLAYING: target = WHALE_HAPPY; break;
        default: break;
    }
    ++faceCommandRevision;
    if (currentFace.exchange(target) != target) redraw.store(true);
}

void setMouthOpen(float ratio) {
    (void)ratio;  // A face command selects a complete pose or animation.
}

void setWhaleFace(WhaleFace face) {
    if (face < WHALE_CALM || face > WHALE_POUTY) face = WHALE_CALM;
    ++faceCommandRevision;
    currentFace.store(face);
    redraw.store(true);
}

const char* getCurrentFaceName() { return whaleFaceName(currentFace.load()); }
uint32_t getFaceCommandRevision() { return faceCommandRevision.load(); }

bool showCameraPreview(const uint8_t* jpegData, size_t jpegLen, uint32_t durationMs) {
    if (!jpegData || !jpegLen || !displayMutex ||
        xSemaphoreTake(displayMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
    const bool drawn = M5.Display.drawJpg(jpegData, static_cast<uint32_t>(jpegLen),
                                          0, 0, M5.Display.width(), M5.Display.height());
    previewActive = drawn;
    previewUntil = millis() + durationMs;
    redraw.store(true);
    xSemaphoreGive(displayMutex);
    return drawn;
}
