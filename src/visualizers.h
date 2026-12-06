#pragma once
#include <Arduino.h>
#include <M5GFX.h>
#include <math.h>
#include "color_utils.h"

struct FloatingNote {
    bool active = false;
    float u = 0.5f;
    float y = 12.0f;
    float vy = 8.0f;
    float life = 0.0f;
    float phase = 0.0f;
    bool isNote = true;
    bool bright = false;
};

class LivelyVisualizers {
public:
    static constexpr int MODE_COUNT = 3;
    static constexpr int FINE_BANDS = 25;
    static constexpr int MAX_NOTES = 10;

    int mode = 0; // 0: 灵动波形 (default), 1: 复古VU表, 2: 对称光点
    float amp = 0.06f;
    float vuVal = 0.04f;
    float vuVel = 0.0f;
    float fineBars[FINE_BANDS] = {0};
    float finePeaks[FINE_BANDS] = {0};
    FloatingNote notes[MAX_NOTES];
    float noteTimer = 0.0f;

    const char* modeName() const {
        switch (mode) {
            case 0: return "波形";
            case 1: return "VU表";
            default: return "光点";
        }
    }

    void nextMode() {
        mode = (mode + 1) % MODE_COUNT;
    }

    void update(float dt, uint32_t nowMs, bool active, float realEnergy, const float realBands[8], bool hasRealAudio) {
        float targetAmp = 0.06f;
        if (active) {
            if (hasRealAudio) {
                targetAmp = clamp01f(0.28f + realEnergy * 1.45f);
            } else {
                targetAmp = 0.92f;
            }
        }
        amp += (targetAmp - amp) * fminf(1.0f, dt * 8.0f);

        // Mode 0: Floating pixel notes & sparkles
        if (active && mode == 0) {
            noteTimer -= dt;
            if (noteTimer <= 0.0f) {
                noteTimer = 0.30f + (float)(esp_random() % 40) * 0.01f;
                for (int i = 0; i < MAX_NOTES; ++i) {
                    if (!notes[i].active) {
                        notes[i].active = true;
                        notes[i].u = 0.12f + (float)(esp_random() % 76) * 0.01f;
                        notes[i].y = 12.0f + ((float)(esp_random() % 40) * 0.1f - 2.0f);
                        notes[i].vy = 6.5f + (float)(esp_random() % 55) * 0.1f;
                        notes[i].life = 1.0f;
                        notes[i].phase = (float)(esp_random() % 628) * 0.01f;
                        notes[i].isNote = (esp_random() % 100) > 40;
                        notes[i].bright = (esp_random() % 100) > 50;
                        break;
                    }
                }
            }
        }
        for (int i = 0; i < MAX_NOTES; ++i) {
            if (!notes[i].active) continue;
            notes[i].y -= notes[i].vy * dt;
            notes[i].life -= dt * 0.72f;
            if (notes[i].life <= 0.0f || notes[i].y < -3.0f) notes[i].active = false;
        }

        // Mode 1: Spring-damped vintage VU meter needle
        float vuTarget = 0.04f;
        if (active) {
            if (hasRealAudio) {
                vuTarget = clamp01f(0.12f + realEnergy * 1.35f);
            } else {
                float s1 = fabsf(sinf(nowMs * 0.0046f));
                vuTarget = clamp01f(0.42f + 0.36f * powf(s1, 1.6f) + 0.18f * sinf(nowMs * 0.0117f));
            }
        }
        float vuForce = (vuTarget - vuVal) * 95.0f;
        vuVel += (vuForce - vuVel * 11.5f) * dt;
        vuVal = clamp01f(vuVal + vuVel * dt);

        // Mode 2: Fine 25-band symmetric spectrum with gravity peak hold
        for (int i = 0; i < FINE_BANDS; ++i) {
            float u = (float)i / (float)(FINE_BANDS - 1);
            float bell = 0.35f + 0.65f * sinf(u * 3.1415926f);
            float tVal = 0.0f;
            if (active) {
                if (hasRealAudio) {
                    int bIdx = (i * 8) / FINE_BANDS;
                    float bandE = realBands[bIdx];
                    float ripple = 0.75f + 0.25f * sinf(nowMs * 0.009f + i * 0.7f);
                    tVal = clamp01f(bell * (0.14f + bandE * 1.45f) * ripple);
                } else {
                    tVal = bell * (0.20f + 0.78f * fabsf(sinf(nowMs * 0.0062f + i * 0.52f) * cosf(nowMs * 0.0037f + i * 0.88f)));
                }
            }
            fineBars[i] += (tVal - fineBars[i]) * fminf(1.0f, dt * 15.0f);
            if (fineBars[i] > finePeaks[i]) {
                finePeaks[i] = fineBars[i];
            } else {
                finePeaks[i] = fmaxf(0.0f, finePeaks[i] - dt * 0.85f);
            }
        }
    }

    void draw(M5Canvas& canvas, int rx, int ry, int rw, int rh,
              uint16_t accentCol, uint16_t softCol, uint32_t nowMs) const {
        int cy = ry + rh / 2;

        if (mode == 0) {
            // === Mode 0 (Default): Silk Oscilloscope Wave + Floating Pixel Notes ===
            uint16_t dimLine = rgb565Normal(55, 62, 74);
            for (int x = 0; x < rw; x += 4) {
                canvas.fillRect(rx + x, cy, 2, 1, dimLine);
            }

            // Soft echo wave (darkened accent)
            uint16_t echoCol = rgb565Normal(
                ((accentCol >> 11) & 0x1F) * 4,
                ((accentCol >> 5) & 0x3F) * 2,
                (accentCol & 0x1F) * 4
            );
            for (int x = 0; x < rw; ++x) {
                float u = (float)x / (float)(rw - 1);
                float env = powf(sinf(u * 3.1415926f), 1.35f);
                float w1 = sinf(u * 13.0f - nowMs * 0.0065f) * 0.65f +
                           sinf(u * 23.0f + nowMs * 0.0042f) * 0.35f;
                int py = cy + (int)roundf(w1 * env * (rh * 0.42f) * amp);
                if (py >= ry && py < ry + rh) canvas.drawPixel(rx + x, py, echoCol);
            }

            // Primary bright string wave + crest glow
            float beat = 0.74f + 0.26f * sinf(nowMs * 0.0085f);
            for (int x = 0; x < rw; ++x) {
                float u = (float)x / (float)(rw - 1);
                float env = powf(sinf(u * 3.1415926f), 1.45f);
                float wave = sinf(u * 15.0f - nowMs * 0.0095f) * 0.55f +
                             sinf(u * 27.0f - nowMs * 0.0058f + 1.2f) * 0.30f +
                             sinf(u * 7.0f + nowMs * 0.0038f) * 0.15f;
                float dy = wave * env * beat * (rh * 0.44f) * amp;
                int py = cy + (int)roundf(dy);
                if (fabsf(dy) > 3.5f) {
                    int gy = py + (dy > 0 ? -1 : 1);
                    if (gy >= ry && gy < ry + rh) canvas.drawPixel(rx + x, gy, accentCol);
                }
                if (py >= ry && py < ry + rh) {
                    canvas.drawPixel(rx + x, py, fabsf(dy) > 5.0f ? TFT_WHITE : softCol);
                }
            }

            // Floating pixel musical notes & sparkles
            for (int i = 0; i < MAX_NOTES; ++i) {
                const FloatingNote& p = notes[i];
                if (!p.active) continue;
                int px = rx + (int)(p.u * rw + sinf(nowMs * 0.005f + p.phase) * 2.5f);
                int py = ry + (int)p.y;
                uint16_t col = p.bright ? TFT_WHITE : softCol;
                if (p.life < 0.35f) col = accentCol;
                if (p.isNote) {
                    if (py >= ry && py + 4 < ry + rh && px >= rx && px + 3 < rx + rw) {
                        canvas.fillRect(px, py + 3, 2, 2, col);
                        canvas.fillRect(px + 1, py, 1, 4, col);
                        canvas.fillRect(px + 2, py, 2, 1, col);
                    }
                } else {
                    if (py >= ry && py < ry + rh && px >= rx && px < rx + rw) {
                        canvas.drawPixel(px, py, col);
                    }
                }
            }
        } else if (mode == 1) {
            // === Mode 1: Warm Vintage Analog Hi-Fi VU Meter ===
            canvas.fillRect(rx, ry, rw, rh, rgb565Normal(36, 30, 22));
            canvas.drawRect(rx, ry, rw, rh, rgb565Normal(92, 82, 62));

            float pivX = rx + rw * 0.5f;
            float pivY = ry + rh + 6.0f;
            float arcR = 26.0f;

            const int ticks = 15;
            for (int i = 0; i < ticks; ++i) {
                float frac = (float)i / (float)(ticks - 1);
                float a = -1.5707963f + (frac - 0.5f) * 1.55f;
                bool isRed = frac > 0.72f;
                bool isMajor = (i % 3 == 0);
                float r0 = arcR - (isMajor ? 3.0f : 1.5f);
                uint16_t tc = isRed ? rgb565Normal(248, 113, 113)
                                    : (isMajor ? softCol : rgb565Normal(120, 115, 105));
                canvas.drawPixel((int)roundf(pivX + cosf(a) * r0), (int)roundf(pivY + sinf(a) * r0), tc);
                canvas.drawPixel((int)roundf(pivX + cosf(a) * arcR), (int)roundf(pivY + sinf(a) * arcR), tc);
            }

            canvas.setFont(&fonts::Font0);
            canvas.setTextSize(1);
            canvas.setTextDatum(bottom_left);
            canvas.setTextColor(rgb565Normal(165, 152, 125));
            canvas.drawString("VU", rx + 3, ry + rh - 2);
            canvas.setTextDatum(bottom_right);
            canvas.setTextColor(rgb565Normal(248, 113, 113));
            canvas.drawString("+3", rx + rw - 3, ry + rh - 2);

            float needleA = -1.5707963f + (vuVal - 0.5f) * 1.50f;
            for (int s = 5; s <= 22; ++s) {
                int nx = (int)roundf(pivX + cosf(needleA) * (s * 1.15f));
                int ny = (int)roundf(pivY + sinf(needleA) * (s * 1.15f));
                if (ny >= ry + 1 && ny < ry + rh - 1) {
                    canvas.drawPixel(nx, ny, s > 18 ? TFT_WHITE : accentCol);
                }
            }
            canvas.fillRect((int)pivX - 2, ry + rh - 2, 5, 2, softCol);
        } else {
            // === Mode 2: Fine 25-Band Symmetric OLED Dot-Matrix Spectrum ===
            const int gap = 4;
            int startX = rx + (rw - (FINE_BANDS * gap - 2)) / 2;
            int maxHalf = (int)(rh * 0.44f);

            canvas.drawFastHLine(rx, cy, rw, rgb565Normal(48, 54, 66));

            for (int i = 0; i < FINE_BANDS; ++i) {
                int h = (int)roundf(fineBars[i] * maxHalf);
                int pk = (int)roundf(finePeaks[i] * maxHalf);
                int bx = startX + i * gap;
                for (int dy = 1; dy <= h; dy += 2) {
                    canvas.fillRect(bx, cy - dy, 2, 1, accentCol);
                    canvas.fillRect(bx, cy + dy, 2, 1, accentCol);
                }
                if (pk >= 2) {
                    canvas.fillRect(bx, cy - pk - 1, 2, 1, TFT_WHITE);
                    canvas.fillRect(bx, cy + pk + 1, 2, 1, softCol);
                }
            }
        }
    }
};
