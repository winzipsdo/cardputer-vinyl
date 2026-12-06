#pragma once
#include <Arduino.h>
#include <stdint.h>
#include <math.h>

static constexpr int LCD_W = 240;
static constexpr int LCD_H = 135;

inline float clamp01f(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

inline float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

inline float easeOutCubic(float t) {
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

inline float easeInCubic(float t) {
    return t * t * t;
}

inline float easeInOutCubic(float t) {
    if (t < 0.5f) return 4.0f * t * t * t;
    float f = -2.0f * t + 2.0f;
    return 1.0f - (f * f * f) * 0.5f;
}

inline int wrapMod(int n, int m) {
    if (m <= 0) return 0;
    int r = n % m;
    return r < 0 ? r + m : r;
}

// Convert 8-bit RGB to byte-swapped RGB565 matching M5Canvas 16-bit buffer layout
inline uint16_t swap565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
    uint16_t swapped = (c >> 8) | (c << 8);
    // Avoid exact 0x0000 which we reserve for transparency in Rgb565Slice
    return swapped == 0 ? 0x0100 : swapped;
}

inline uint16_t rgb565Normal(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
}

inline uint16_t shadeSwapped565(uint16_t swapped, uint8_t scale255) {
    if (scale255 >= 252) return swapped;
    uint16_t c = (swapped >> 8) | (swapped << 8);
    uint16_t r = ((c >> 11) & 0x1F) * scale255 >> 8;
    uint16_t g = ((c >> 5) & 0x3F) * scale255 >> 8;
    uint16_t b = (c & 0x1F) * scale255 >> 8;
    uint16_t out = (r << 11) | (g << 5) | b;
    return (out >> 8) | (out << 8);
}

inline uint16_t blendSwapped565(uint16_t dstSwapped, uint16_t srcSwapped, uint8_t alpha255) {
    if (alpha255 >= 250) return srcSwapped;
    if (alpha255 <= 4) return dstSwapped;
    uint16_t d = (dstSwapped >> 8) | (dstSwapped << 8);
    uint16_t s = (srcSwapped >> 8) | (srcSwapped << 8);
    uint16_t inv = 255 - alpha255;
    uint16_t r = (((d >> 11) & 0x1F) * inv + ((s >> 11) & 0x1F) * alpha255) >> 8;
    uint16_t g = (((d >> 5) & 0x3F) * inv + ((s >> 5) & 0x3F) * alpha255) >> 8;
    uint16_t b = ((d & 0x1F) * inv + (s & 0x1F) * alpha255) >> 8;
    uint16_t out = (r << 11) | (g << 5) | b;
    return (out >> 8) | (out << 8);
}
