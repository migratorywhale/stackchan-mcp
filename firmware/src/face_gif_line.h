#pragma once

#include <stdint.h>

// Fit the logical GIF canvas, not the current frame: delta frames retain their
// offsets. Transparent pixels leave earlier opaque runs intact on the LCD.
template<class Canvas, class Line>
void drawFaceGifLine(Canvas& lcd, const Line& line, int canvasW, int canvasH) {
    if (canvasW <= 0 || canvasH <= 0 || line.iWidth <= 0) return;
    const int screenW = lcd.width(), screenH = lcd.height();
    int w = screenW, h = screenW * canvasH / canvasW;
    if (h > screenH) { h = screenH; w = screenH * canvasW / canvasH; }
    uint16_t pixels[320];  // One CoreS3 scanline.
    if (w <= 0 || w > 320 || h <= 0) return;
    const int sourceY = line.iY + line.y;
    if (sourceY < 0 || sourceY >= canvasH) return;
    const int top = (screenH - h) / 2;
    const int y0 = top + sourceY * h / canvasH, y1 = top + (sourceY + 1) * h / canvasH;
    if (y0 == y1) return;
    const int left = (screenW - w) / 2;
    int start = 0, count = 0;
    const auto flush = [&]() {
        if (!count) return;
        for (int y = y0; y < y1; ++y) lcd.pushImage(left + start, y, count, 1, pixels);
        count = 0;
    };
    for (int x = 0; x < w; ++x) {
        const int sx = x * canvasW / w - line.iX;
        if (sx < 0 || sx >= line.iWidth) { flush(); continue; }
        const uint8_t index = line.pPixels[sx];
        if (line.ucHasTransparency && index == line.ucTransparent) {
            if (line.ucDisposalMethod != 2) { flush(); continue; }
            if (!count) start = x;
            pixels[count++] = 0;  // Face canvas has a black background.
        } else {
            if (!count) start = x;
            pixels[count++] = line.pPalette[index];
        }
    }
    flush();
}
