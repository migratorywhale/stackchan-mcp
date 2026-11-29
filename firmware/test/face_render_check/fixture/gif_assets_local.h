#pragma once
#ifdef STACKCHAN_USE_PUBLIC_CONFIG
#error Public builds must not include the local artwork header
#endif

// Hand-encoded 2x1 synthetic GIF: red + red, then an offset green pixel.
static constexpr uint8_t syntheticFaceGif[] = {
    'G','I','F','8','9','a', 2,0,1,0, 0x80,0,0, 255,0,0, 0,255,0,
    0x21,0xf9,4,4,5,0,0,0, 0x2c,0,0,0,0,2,0,1,0,0, 2,2,0x04,0x0a,0,
    0x21,0xf9,4,4,5,0,0,0, 0x2c,1,0,0,0,1,0,1,0,0, 2,2,0x4c,0x01,0, 0x3b
};
#define SYNTHETIC_FACE(name) \
    static constexpr auto& face_gif_##name = syntheticFaceGif; \
    static constexpr size_t face_gif_##name##_len = sizeof(syntheticFaceGif)
SYNTHETIC_FACE(calm);
SYNTHETIC_FACE(thinking);
SYNTHETIC_FACE(happy);
SYNTHETIC_FACE(sleepy);
SYNTHETIC_FACE(shy);
SYNTHETIC_FACE(smug);
SYNTHETIC_FACE(pouty);
#undef SYNTHETIC_FACE
