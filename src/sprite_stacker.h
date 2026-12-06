#pragma once
#include <Arduino.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "color_utils.h"

struct IndexedSlice {
    int w = 0;
    int h = 0;
    uint8_t* data = nullptr;

    void alloc(int width, int height) {
        w = width;
        h = height;
        data = (uint8_t*)calloc(w * h, 1);
    }
    void setPx(int x, int y, uint8_t idx) {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        data[y * w + x] = idx;
    }
    void fillRect(int x, int y, int rw, int rh, uint8_t idx) {
        for (int j = y; j < y + rh; ++j)
            for (int i = x; i < x + rw; ++i) setPx(i, j, idx);
    }
    void fillCircle(float cx, float cy, float r, uint8_t idx) {
        float r2 = r * r;
        int y0 = (int)floorf(cy - r), y1 = (int)ceilf(cy + r);
        int x0 = (int)floorf(cx - r), x1 = (int)ceilf(cx + r);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                float dx = x - cx, dy = y - cy;
                if (dx * dx + dy * dy <= r2) setPx(x, y, idx);
            }
        }
    }
    void strokeCircle(float cx, float cy, float r, uint8_t idx, float tol = 1.0f) {
        int y0 = (int)floorf(cy - r - 1), y1 = (int)ceilf(cy + r + 1);
        int x0 = (int)floorf(cx - r - 1), x1 = (int)ceilf(cx + r + 1);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                float d = sqrtf((x - cx) * (x - cx) + (y - cy) * (y - cy));
                if (fabsf(d - r) <= tol * 0.6f) setPx(x, y, idx);
            }
        }
    }
    void drawLine(float x0, float y0, float x1, float y1, uint8_t idx, float thick = 1.0f) {
        int steps = (int)(fmaxf(fabsf(x1 - x0), fabsf(y1 - y0)) * 2.0f) + 1;
        for (int i = 0; i <= steps; ++i) {
            float t = (float)i / (float)steps;
            float x = x0 + (x1 - x0) * t;
            float y = y0 + (y1 - y0) * t;
            if (thick <= 1.0f) setPx((int)roundf(x), (int)roundf(y), idx);
            else fillCircle(x, y, thick * 0.5f, idx);
        }
    }
    void addOutline(uint8_t outlineIdx) {
        uint8_t* copy = (uint8_t*)malloc(w * h);
        if (!copy) return;
        memcpy(copy, data, w * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (copy[y * w + x] != 0) continue;
                if ((x > 0 && copy[y * w + x - 1] != 0) ||
                    (x < w - 1 && copy[y * w + x + 1] != 0) ||
                    (y > 0 && copy[(y - 1) * w + x] != 0) ||
                    (y < h - 1 && copy[(y + 1) * w + x] != 0)) {
                    data[y * w + x] = outlineIdx;
                }
            }
        }
        free(copy);
    }
};

struct Rgb565Slice {
    int w = 0;
    int h = 0;
    uint16_t* data = nullptr; // 0 = transparent, non-zero = swapped RGB565

    void alloc(int width, int height) {
        w = width;
        h = height;
        data = (uint16_t*)calloc(w * h, sizeof(uint16_t));
    }
    void setPx(int x, int y, uint16_t c) {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        data[y * w + x] = c;
    }
    void fillRect(int x, int y, int rw, int rh, uint16_t c) {
        for (int j = y; j < y + rh; ++j)
            for (int i = x; i < x + rw; ++i) setPx(i, j, c);
    }
    void strokeRect(int x, int y, int rw, int rh, uint16_t c) {
        for (int i = x; i < x + rw; ++i) {
            setPx(i, y, c);
            setPx(i, y + rh - 1, c);
        }
        for (int j = y; j < y + rh; ++j) {
            setPx(x, j, c);
            setPx(x + rw - 1, j, c);
        }
    }
    void fillCircle(float cx, float cy, float r, uint16_t c) {
        float r2 = r * r;
        int y0 = (int)floorf(cy - r), y1 = (int)ceilf(cy + r);
        int x0 = (int)floorf(cx - r), x1 = (int)ceilf(cx + r);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                float dx = x - cx, dy = y - cy;
                if (dx * dx + dy * dy <= r2) setPx(x, y, c);
            }
        }
    }
    void strokeCircle(float cx, float cy, float r, uint16_t c, float tol = 1.2f) {
        int y0 = (int)floorf(cy - r - 1), y1 = (int)ceilf(cy + r + 1);
        int x0 = (int)floorf(cx - r - 1), x1 = (int)ceilf(cx + r + 1);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                float d = sqrtf((x - cx) * (x - cx) + (y - cy) * (y - cy));
                if (fabsf(d - r) <= tol * 0.6f) setPx(x, y, c);
            }
        }
    }
    void drawLine(float x0, float y0, float x1, float y1, uint16_t c) {
        int steps = (int)(fmaxf(fabsf(x1 - x0), fabsf(y1 - y0)) * 2.0f) + 1;
        for (int i = 0; i <= steps; ++i) {
            float t = (float)i / (float)steps;
            setPx((int)roundf(x0 + (x1 - x0) * t), (int)roundf(y0 + (y1 - y0) * t), c);
        }
    }
    void addOutline(uint16_t outlineCol) {
        uint16_t* copy = (uint16_t*)malloc(w * h * sizeof(uint16_t));
        if (!copy) return;
        memcpy(copy, data, w * h * sizeof(uint16_t));
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (copy[y * w + x] != 0) continue;
                if ((x > 0 && copy[y * w + x - 1] != 0) ||
                    (x < w - 1 && copy[y * w + x + 1] != 0) ||
                    (y > 0 && copy[(y - 1) * w + x] != 0) ||
                    (y < h - 1 && copy[(y + 1) * w + x] != 0)) {
                    data[y * w + x] = outlineCol;
                }
            }
        }
        free(copy);
    }
};

class SpriteStacker {
public:
    static constexpr int CAB_LAYERS = 11;
    static constexpr int PAL_SIZE = 32;

    IndexedSlice cabinet[CAB_LAYERS];
    IndexedSlice tonearm[2];
    IndexedSlice platterRim;
    IndexedSlice vinylEdge;
    IndexedSlice vinylTop;
    IndexedSlice sleeveBottom;
    IndexedSlice sleeveMid;

    uint16_t basePalette[PAL_SIZE];

    void init() {
        // Palette indices (0 = transparent)
        memset(basePalette, 0, sizeof(basePalette));
        basePalette[1]  = swap565(12, 10, 14);    // outline
        basePalette[2]  = swap565(24, 26, 32);    // rubber feet
        basePalette[3]  = swap565(84, 45, 22);    // wood dark
        basePalette[4]  = swap565(122, 68, 34);   // wood mid
        basePalette[5]  = swap565(154, 90, 48);   // wood light
        basePalette[6]  = swap565(102, 54, 26);   // wood grain
        basePalette[7]  = swap565(34, 38, 48);    // metal dark
        basePalette[8]  = swap565(71, 85, 105);   // metal mid
        basePalette[9]  = swap565(203, 213, 225); // metal hi
        basePalette[10] = swap565(234, 179, 8);   // brass / gold
        basePalette[11] = swap565(74, 222, 128);  // power LED green
        basePalette[12] = swap565(18, 21, 28);    // recess / vinyl dark
        basePalette[13] = swap565(20, 23, 30);    // slider bay
        // Tonearm & platter extra colors
        basePalette[14] = swap565(148, 163, 184); // platter silver
        basePalette[15] = swap565(51, 65, 85);    // platter inner
        basePalette[16] = swap565(241, 245, 249); // strobe dots / white tick
        basePalette[17] = swap565(22, 26, 36);    // vinyl body
        basePalette[18] = swap565(38, 45, 60);    // vinyl groove highlight
        basePalette[19] = swap565(95, 110, 138);  // vinyl specular bright
        basePalette[20] = swap565(64, 76, 98);    // vinyl specular mid
        basePalette[21] = swap565(226, 232, 240); // spindle / arm tube hi
        basePalette[22] = swap565(30, 41, 59);    // cartridge dark
        basePalette[23] = swap565(251, 191, 36);  // stylus tip gold
        basePalette[24] = swap565(232, 224, 210); // sleeve paper edge
        // Dynamic album slots (updated per album before drawing vinyl/sleeve)
        basePalette[25] = swap565(217, 119, 6);   // dynamic vinyl label main
        basePalette[26] = swap565(253, 230, 138); // dynamic vinyl label ring
        basePalette[27] = swap565(120, 53, 15);   // dynamic sleeve spine

        buildCabinet();
        buildTonearm();
        buildVinyl();
        buildSleeveBase();
    }

    void setDynamicAlbumColors(const uint8_t labelRgb[3], const uint8_t spineRgb[3]) {
        basePalette[25] = swap565(labelRgb[0], labelRgb[1], labelRgb[2]);
        uint8_t br = (uint8_t)min(255, (int)(labelRgb[0] * 1.32f));
        uint8_t bg = (uint8_t)min(255, (int)(labelRgb[1] * 1.32f));
        uint8_t bb = (uint8_t)min(255, (int)(labelRgb[2] * 1.32f));
        basePalette[26] = swap565(br, bg, bb);
        basePalette[27] = swap565((uint8_t)(spineRgb[0] * 0.65f),
                                  (uint8_t)(spineRgb[1] * 0.65f),
                                  (uint8_t)(spineRgb[2] * 0.65f));
    }

    // Fast fixed-point nearest-neighbor inverse affine blitter for IndexedSlice
    void blitIndexed(uint16_t* fb, const IndexedSlice& slice,
                     float cx, float cy, float angle, float pitch,
                     float scale, uint8_t shade255, uint8_t alpha255) const {
        if (alpha255 <= 5 || scale <= 0.05f || !slice.data) return;

        // Pre-shade palette LUT once per slice (super fast!)
        uint16_t shadedPal[PAL_SIZE];
        shadedPal[0] = 0;
        if (shade255 >= 250) {
            memcpy(shadedPal, basePalette, sizeof(shadedPal));
        } else {
            for (int i = 1; i < PAL_SIZE; ++i) {
                shadedPal[i] = shadeSwapped565(basePalette[i], shade255);
            }
        }

        const float cosA = cosf(angle);
        const float sinA = sinf(angle);
        const float hw = slice.w * 0.5f;
        const float hh = slice.h * 0.5f;
        const float invS = 1.0f / scale;
        const float invPitch = 1.0f / pitch;

        const int radX = (int)ceilf((fabsf(hw * cosA) + fabsf(hh * sinA)) * scale) + 1;
        const int radY = (int)ceilf((fabsf(hw * sinA) + fabsf(hh * cosA)) * scale * pitch) + 1;

        int x0 = (int)floorf(cx - radX); if (x0 < 0) x0 = 0;
        int x1 = (int)ceilf(cx + radX);  if (x1 >= LCD_W) x1 = LCD_W - 1;
        int y0 = (int)floorf(cy - radY); if (y0 < 0) y0 = 0;
        int y1 = (int)ceilf(cy + radY);  if (y1 >= LCD_H) y1 = LCD_H - 1;
        if (x0 > x1 || y0 > y1) return;

        // 16.16 fixed-point step increments along X
        const int32_t dSxDx = (int32_t)(cosA * invS * 65536.0f);
        const int32_t dSyDx = (int32_t)(-sinA * invS * 65536.0f);
        const int sw = slice.w, sh = slice.h;
        const uint8_t* src = slice.data;
        const bool opaque = (alpha255 >= 250);

        for (int py = y0; py <= y1; ++py) {
            float dy = (py - cy) * invPitch * invS;
            float dx0 = (x0 - cx) * invS;
            int32_t sxFix = (int32_t)((dx0 * cosA + dy * sinA + hw) * 65536.0f);
            int32_t syFix = (int32_t)((-dx0 * sinA + dy * cosA + hh) * 65536.0f);
            uint16_t* row = fb + py * LCD_W;

            if (opaque) {
                for (int px = x0; px <= x1; ++px) {
                    int sx = sxFix >> 16;
                    int sy = syFix >> 16;
                    if ((unsigned)sx < (unsigned)sw && (unsigned)sy < (unsigned)sh) {
                        uint8_t idx = src[sy * sw + sx];
                        if (idx) row[px] = shadedPal[idx];
                    }
                    sxFix += dSxDx;
                    syFix += dSyDx;
                }
            } else {
                for (int px = x0; px <= x1; ++px) {
                    int sx = sxFix >> 16;
                    int sy = syFix >> 16;
                    if ((unsigned)sx < (unsigned)sw && (unsigned)sy < (unsigned)sh) {
                        uint8_t idx = src[sy * sw + sx];
                        if (idx) row[px] = blendSwapped565(row[px], shadedPal[idx], alpha255);
                    }
                    sxFix += dSxDx;
                    syFix += dSyDx;
                }
            }
        }
    }

    // Fast fixed-point blitter for full-color RGB565 album cover slice
    void blitRgb565(uint16_t* fb, const Rgb565Slice& slice,
                    float cx, float cy, float angle, float pitch,
                    float scale, uint8_t shade255, uint8_t alpha255) const {
        if (alpha255 <= 5 || scale <= 0.05f || !slice.data) return;

        const float cosA = cosf(angle);
        const float sinA = sinf(angle);
        const float hw = slice.w * 0.5f;
        const float hh = slice.h * 0.5f;
        const float invS = 1.0f / scale;
        const float invPitch = 1.0f / pitch;

        const int radX = (int)ceilf((fabsf(hw * cosA) + fabsf(hh * sinA)) * scale) + 1;
        const int radY = (int)ceilf((fabsf(hw * sinA) + fabsf(hh * cosA)) * scale * pitch) + 1;

        int x0 = (int)floorf(cx - radX); if (x0 < 0) x0 = 0;
        int x1 = (int)ceilf(cx + radX);  if (x1 >= LCD_W) x1 = LCD_W - 1;
        int y0 = (int)floorf(cy - radY); if (y0 < 0) y0 = 0;
        int y1 = (int)ceilf(cy + radY);  if (y1 >= LCD_H) y1 = LCD_H - 1;
        if (x0 > x1 || y0 > y1) return;

        const int32_t dSxDx = (int32_t)(cosA * invS * 65536.0f);
        const int32_t dSyDx = (int32_t)(-sinA * invS * 65536.0f);
        const int sw = slice.w, sh = slice.h;
        const uint16_t* src = slice.data;
        const bool opaque = (alpha255 >= 250);
        const bool unshaded = (shade255 >= 250);

        for (int py = y0; py <= y1; ++py) {
            float dy = (py - cy) * invPitch * invS;
            float dx0 = (x0 - cx) * invS;
            int32_t sxFix = (int32_t)((dx0 * cosA + dy * sinA + hw) * 65536.0f);
            int32_t syFix = (int32_t)((-dx0 * sinA + dy * cosA + hh) * 65536.0f);
            uint16_t* row = fb + py * LCD_W;

            for (int px = x0; px <= x1; ++px) {
                int sx = sxFix >> 16;
                int sy = syFix >> 16;
                if ((unsigned)sx < (unsigned)sw && (unsigned)sy < (unsigned)sh) {
                    uint16_t col = src[sy * sw + sx];
                    if (col != 0) {
                        if (!unshaded) col = shadeSwapped565(col, shade255);
                        row[px] = opaque ? col : blendSwapped565(row[px], col, alpha255);
                    }
                }
                sxFix += dSxDx;
                syFix += dSyDx;
            }
        }
    }

    static void drawShadowEllipse(uint16_t* fb, float cx, float cy, float rx, float ry, uint8_t alpha255) {
        if (alpha255 <= 4 || rx <= 1.0f || ry <= 1.0f) return;
        int x0 = (int)floorf(cx - rx); if (x0 < 0) x0 = 0;
        int x1 = (int)ceilf(cx + rx);  if (x1 >= LCD_W) x1 = LCD_W - 1;
        int y0 = (int)floorf(cy - ry); if (y0 < 0) y0 = 0;
        int y1 = (int)ceilf(cy + ry);  if (y1 >= LCD_H) y1 = LCD_H - 1;
        const uint8_t keep = 255 - alpha255;
        const float invRx = 1.0f / rx;
        const float invRy = 1.0f / ry;
        for (int y = y0; y <= y1; ++y) {
            float ny = (y - cy) * invRy;
            float ny2 = ny * ny;
            uint16_t* row = fb + y * LCD_W;
            for (int x = x0; x <= x1; ++x) {
                float nx = (x - cx) * invRx;
                if (nx * nx + ny2 <= 1.0f) {
                    row[x] = shadeSwapped565(row[x], keep);
                }
            }
        }
    }

    static void fillBgGradient(uint16_t* fb, const float topRgb[3], const float botRgb[3]) {
        for (int y = 0; y < LCD_H; ++y) {
            float t = (float)y / (float)(LCD_H - 1);
            uint8_t r = (uint8_t)(topRgb[0] + (botRgb[0] - topRgb[0]) * t);
            uint8_t g = (uint8_t)(topRgb[1] + (botRgb[1] - topRgb[1]) * t);
            uint8_t b = (uint8_t)(topRgb[2] + (botRgb[2] - topRgb[2]) * t);
            uint16_t col = swap565(r, g, b);
            uint16_t* row = fb + y * LCD_W;
            for (int x = 0; x < LCD_W; ++x) row[x] = col;
        }
    }

private:
    void buildCabinet() {
        const int CW = 60, CH = 48;
        // Deduplicate identical slices to save ~14.4 KB of internal SRAM for FLAC decoding!
        // z=0..1: 4 corner rubber isolator feet (shared)
        cabinet[0].alloc(CW, CH);
        cabinet[0].fillCircle(8, 8, 3.2f, 2);
        cabinet[0].fillCircle(CW - 9, 8, 3.2f, 2);
        cabinet[0].fillCircle(8, CH - 9, 3.2f, 2);
        cabinet[0].fillCircle(CW - 9, CH - 9, 3.2f, 2);
        cabinet[0].addOutline(1);
        cabinet[1] = cabinet[0];

        // z=2: lower bevel
        cabinet[2].alloc(CW, CH);
        cabinet[2].fillRect(4, 4, CW - 8, CH - 8, 3);
        cabinet[2].addOutline(1);

        // z=3: walnut body plain
        cabinet[3].alloc(CW, CH);
        cabinet[3].fillRect(3, 3, CW - 6, CH - 6, 4);
        for (int x = 6; x < CW - 6; x += 6) cabinet[3].fillRect(x, 3, 1, CH - 6, 6);
        cabinet[3].addOutline(1);

        // z=4 & z=6: walnut body + front brass volume knob (shared)
        cabinet[4].alloc(CW, CH);
        cabinet[4].fillRect(3, 3, CW - 6, CH - 6, 4);
        for (int x = 6; x < CW - 6; x += 6) cabinet[4].fillRect(x, 3, 1, CH - 6, 6);
        cabinet[4].fillRect(CW - 14, CH - 3, 5, 2, 10);
        cabinet[4].addOutline(1);
        cabinet[6] = cabinet[4];

        // z=5: walnut body + brass knob + green power LED
        cabinet[5].alloc(CW, CH);
        cabinet[5].fillRect(3, 3, CW - 6, CH - 6, 4);
        for (int x = 6; x < CW - 6; x += 6) cabinet[5].fillRect(x, 3, 1, CH - 6, 6);
        cabinet[5].fillRect(CW - 14, CH - 3, 5, 2, 10);
        cabinet[5].fillRect(9, CH - 3, 3, 1, 11);
        cabinet[5].addOutline(1);

        // z=7..8: lighter upper walnut rim (shared)
        cabinet[7].alloc(CW, CH);
        cabinet[7].fillRect(3, 3, CW - 6, CH - 6, 5);
        for (int x = 6; x < CW - 6; x += 6) cabinet[7].fillRect(x, 3, 1, CH - 6, 6);
        cabinet[7].addOutline(1);
        cabinet[8] = cabinet[7];

        // z=9: top brushed metal inset plate + platter well + gimbal mount + pitch slider
        cabinet[9].alloc(CW, CH);
        cabinet[9].fillRect(3, 3, CW - 6, CH - 6, 5);
        cabinet[9].fillRect(6, 6, CW - 12, CH - 12, 7);
        cabinet[9].fillCircle(24, 24, 18.2f, 12);
        cabinet[9].fillCircle(47, 13, 5.5f, 8);
        cabinet[9].fillRect(44, 30, 8, 9, 13);
        cabinet[9].fillRect(47, 32, 2, 5, 9);
        cabinet[9].addOutline(1);

        // z=10: tonearm gimbal column, brass start button, arm rest clip
        cabinet[10].alloc(CW, CH);
        cabinet[10].fillCircle(47, 13, 4.2f, 8);
        cabinet[10].fillCircle(47, 13, 2.2f, 9);
        cabinet[10].fillRect(44, 33, 4, 4, 10);
        cabinet[10].fillRect(47, 23, 3, 2, 8);
        cabinet[10].addOutline(1);
    }

    void buildTonearm() {
        const int S = 38;
        const int cx = 19, cy = 9;
        tonearm[0].alloc(S, S);
        tonearm[0].fillCircle(cx, cy, 3.0f, 14);
        tonearm[0].fillRect(cx - 5, cy + 20, 4, 5, 22);
        tonearm[0].fillRect(cx - 4, cy + 23, 2, 2, 23);
        tonearm[0].addOutline(1);

        tonearm[1].alloc(S, S);
        tonearm[1].fillRect(cx - 2, cy - 6, 5, 4, 22);
        tonearm[1].fillCircle(cx, cy, 3.2f, 21);
        tonearm[1].drawLine(cx, cy, cx, cy + 16, 21, 2.0f);
        tonearm[1].drawLine(cx, cy + 16, cx - 3, cy + 22, 21, 2.0f);
        tonearm[1].fillRect(cx - 5, cy + 20, 4, 4, 15);
        tonearm[1].addOutline(1);
    }

    void buildVinyl() {
        const int S = 38;
        const float cx = S * 0.5f - 0.5f, cy = S * 0.5f - 0.5f;

        platterRim.alloc(S, S);
        platterRim.fillCircle(cx, cy, 17.5f, 14);
        platterRim.fillCircle(cx, cy, 15.8f, 15);
        for (int i = 0; i < 16; ++i) {
            float a = (float)i / 16.0f * 6.2831853f;
            platterRim.setPx((int)roundf(cx + cosf(a) * 16.7f), (int)roundf(cy + sinf(a) * 16.7f), 16);
        }
        platterRim.addOutline(1);

        vinylEdge.alloc(S, S);
        vinylEdge.fillCircle(cx, cy, 16.2f, 12);
        vinylEdge.addOutline(1);

        vinylTop.alloc(S, S);
        vinylTop.fillCircle(cx, cy, 16.2f, 17);
        vinylTop.strokeCircle(cx, cy, 14.5f, 18, 1.0f);
        vinylTop.strokeCircle(cx, cy, 11.8f, 12, 1.0f);
        vinylTop.strokeCircle(cx, cy, 9.2f, 18, 1.0f);
        for (int r = 7; r <= 15; ++r) {
            vinylTop.setPx((int)roundf(cx + r * 0.72f), (int)roundf(cy - r * 0.68f), 19);
            vinylTop.setPx((int)roundf(cx + r * 0.58f), (int)roundf(cy - r * 0.80f), 20);
            vinylTop.setPx((int)roundf(cx - r * 0.72f), (int)roundf(cy + r * 0.68f), 19);
            vinylTop.setPx((int)roundf(cx - r * 0.58f), (int)roundf(cy + r * 0.80f), 20);
        }
        // Center album-colored label (uses dynamic indices 25 & 26!)
        vinylTop.fillCircle(cx, cy, 6.2f, 25);
        vinylTop.strokeCircle(cx, cy, 4.4f, 26, 0.9f);
        vinylTop.fillRect((int)roundf(cx + 2), (int)roundf(cy - 1), 3, 2, 16);
        vinylTop.fillCircle(cx, cy, 1.5f, 21);
        vinylTop.addOutline(1);
    }

    void buildSleeveBase() {
        const int S = 36;
        sleeveBottom.alloc(S, S);
        sleeveBottom.fillRect(1, 1, 34, 34, 27); // dynamic spine color
        sleeveBottom.addOutline(1);

        sleeveMid.alloc(S, S);
        sleeveMid.fillRect(1, 1, 34, 34, 24); // warm cream paper inner
        sleeveMid.fillRect(33, 3, 2, 30, 12); // vinyl pocket opening
        sleeveMid.addOutline(1);
    }
};
