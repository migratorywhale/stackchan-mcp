#pragma once

#include <stdint.h>
#include <initializer_list>
#include "face_names.h"

// Draw on an 80 x 60 grid, with no sprite, font, or framebuffer.
template<class Canvas>
void drawProceduralFace(Canvas& canvas, WhaleFace face) {
    const int sx = canvas.width() / 80, sy = canvas.height() / 60;
    const int scale = sx < sy ? sx : sy;
    canvas.fillScreen(0);
    if (scale < 1) return;
    const int x0 = (canvas.width() - 80 * scale) / 2;
    const int y0 = (canvas.height() - 60 * scale) / 2;
    constexpr uint16_t eye = 0x67be, mouth = 0xff9b, accent = 0xfbcf;
    const auto rect = [&](int x, int y, int w, int h, uint16_t color) {
        canvas.fillRect(x0 + x * scale, y0 + y * scale, w * scale, h * scale, color);
    };
    const auto stroke = [&](int x, int y, int dx, int dy, int steps, uint16_t color) {
        for (int i = 0; i < steps; ++i) rect(x + i * dx, y + i * dy, 2, 2, color);
    };
    switch (face) {
        case WHALE_THINKING:
            rect(24, 18, 5, 9, eye); rect(52, 18, 5, 9, eye);
            rect(38, 37, 8, 2, mouth);
            rect(59, 14, 2, 2, accent); rect(63, 10, 3, 3, accent);
            break;
        case WHALE_HAPPY:
            for (int x : {19, 47}) {
                stroke(x, 26, 1, -1, 6, eye); stroke(x + 6, 21, 1, 1, 6, eye);
            }
            stroke(31, 35, 1, 1, 5, mouth); rect(36, 40, 8, 2, mouth);
            stroke(44, 39, 1, -1, 5, mouth);
            break;
        case WHALE_SLEEPY:
            rect(19, 26, 11, 2, eye); rect(48, 26, 11, 2, eye);
            rect(37, 38, 5, 4, mouth);
            break;
        case WHALE_SHY:
            rect(25, 24, 4, 6, eye); rect(48, 24, 4, 6, eye);
            for (int x : {17, 21, 55, 59}) stroke(x, 33, 1, -1, 3, accent);
            rect(37, 38, 6, 2, mouth);
            break;
        case WHALE_SMUG:
            rect(20, 25, 11, 2, eye); rect(50, 20, 5, 9, eye);
            rect(37, 38, 7, 2, mouth); stroke(44, 37, 1, -1, 5, mouth);
            break;
        case WHALE_POUTY:
            stroke(20, 20, 1, 1, 7, eye); stroke(50, 26, 1, -1, 7, eye);
            stroke(34, 40, 1, -1, 4, mouth); rect(38, 36, 4, 2, mouth);
            stroke(42, 37, 1, 1, 4, mouth);
            break;
        default:  // Calm
            rect(22, 20, 6, 10, eye); rect(51, 20, 6, 10, eye);
            rect(34, 37, 2, 2, mouth); rect(36, 39, 8, 2, mouth);
            rect(44, 37, 2, 2, mouth);
            break;
    }
}
