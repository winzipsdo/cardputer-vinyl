#pragma once
#include <Arduino.h>
#include <M5GFX.h>
#include <math.h>
#include <string.h>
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
    static constexpr int FFT_N = 256;

    int mode = 0; // 0: 真·三频段FFT丝滑音浪 (default), 1: 真·对数dB复古VU表, 2: 真·25段液态FFT频谱
    float vuVal = 0.04f;
    float vuVel = 0.0f;
    float fineBars[FINE_BANDS] = {0};
    float finePeaks[FINE_BANDS] = {0};
    FloatingNote notes[MAX_NOTES];
    float noteTimer = 0.0f;

    // Smooth real FFT tri-band envelopes driving Mode 0 silk music ribbon (0..1, zero lightning jitter!)
    float lowEnv  = 0.0f; // 86..340 Hz  (Kick & Bass -> deep rolling wave)
    float midEnv  = 0.0f; // 340..2500Hz (Vocals & Guitar -> flowing melody curve)
    float highEnv = 0.0f; // 2.5..10kHz  (Hi-hats & Air -> delicate shimmer ripple)
    float wavePhaseLow = 0.0f;
    float wavePhaseMid = 0.0f;
    float wavePhaseHi  = 0.0f;

    const char* modeName() const {
        switch (mode) {
            case 0: return "音浪";
            case 1: return "VU表";
            default: return "频谱";
        }
    }

    void nextMode() {
        mode = (mode + 1) % MODE_COUNT;
    }

    void update(float dt, uint32_t nowMs, bool active,
                const int16_t* realPcm256, uint32_t pcmSeq, bool hasRealAudio) {
        ensureTables();

        float rmsNorm = 0.0f;
        float vuTarget = 0.02f;
        float targetLow = 0.0f, targetMid = 0.0f, targetHigh = 0.0f;
        float fftBands[FINE_BANDS] = {0};
        bool beatHit = false;

        if (active && hasRealAudio && realPcm256) {
            if (pcmSeq != _lastPcmSeq) {
                _lastPcmSeq = pcmSeq;
                analyzeRealPcm(realPcm256, rmsNorm, vuTarget, targetLow, targetMid, targetHigh, fftBands, beatHit);
                _cachedRms = rmsNorm;
                _cachedVuTarget = vuTarget;
                _cachedLow = targetLow;
                _cachedMid = targetMid;
                _cachedHigh = targetHigh;
                memcpy(_cachedBands, fftBands, sizeof(fftBands));
            } else {
                rmsNorm = _cachedRms;
                vuTarget = _cachedVuTarget;
                targetLow = _cachedLow;
                targetMid = _cachedMid;
                targetHigh = _cachedHigh;
                memcpy(fftBands, _cachedBands, sizeof(fftBands));
            }
        } else if (active) {
            // Demo mode fallback when no SD card is present
            float s1 = fabsf(sinf(nowMs * 0.0046f));
            vuTarget = clamp01f(0.42f + 0.36f * powf(s1, 1.6f) + 0.18f * sinf(nowMs * 0.0117f));
            targetLow  = 0.45f + 0.35f * powf(fabsf(sinf(nowMs * 0.0038f)), 1.8f);
            targetMid  = 0.40f + 0.35f * fabsf(sinf(nowMs * 0.0052f + 0.8f));
            targetHigh = 0.25f + 0.30f * fabsf(sinf(nowMs * 0.0081f + 1.5f));
        } else {
            vuTarget = 0.02f;
            targetLow = targetMid = targetHigh = 0.0f;
        }

        // Musical attack/release smoothing on real Bass / Mid / Treble envelopes -> silky, never twitchy!
        auto smoothBand = [&](float& cur, float tgt, float atk, float rel) {
            float rate = (tgt > cur) ? atk : rel;
            cur += (tgt - cur) * fminf(1.0f, dt * rate);
        };
        smoothBand(lowEnv,  targetLow,  16.0f, 6.2f);
        smoothBand(midEnv,  targetMid,  14.0f, 6.8f);
        smoothBand(highEnv, targetHigh, 18.0f, 8.5f);

        // Phase advances organically with musical energy (slows gently during quiet parts!)
        float energySpeed = 0.55f + (lowEnv * 0.55f + midEnv * 0.65f);
        wavePhaseLow += dt * 4.2f * energySpeed;
        wavePhaseMid += dt * 6.8f * energySpeed;
        wavePhaseHi  += dt * 9.5f * energySpeed;

        // Mode 0: Floating pixel notes — spawned by genuine musical beats & vocal energy
        if (active && mode == 0) {
            noteTimer -= dt;
            bool hasSound = !hasRealAudio || (_cachedRms > 0.016f);
            if (hasSound && (noteTimer <= 0.0f || (beatHit && noteTimer < 0.24f))) {
                noteTimer = hasRealAudio
                    ? (beatHit ? 0.28f : 0.48f + (float)(esp_random() % 35) * 0.01f)
                    : (0.30f + (float)(esp_random() % 40) * 0.01f);
                for (int i = 0; i < MAX_NOTES; ++i) {
                    if (!notes[i].active) {
                        notes[i].active = true;
                        notes[i].u = 0.12f + (float)(esp_random() % 76) * 0.01f;
                        notes[i].y = 12.0f + ((float)(esp_random() % 36) * 0.1f - 1.8f);
                        notes[i].vy = 6.8f + (float)(esp_random() % 48) * 0.1f;
                        notes[i].life = 1.0f;
                        notes[i].phase = (float)(esp_random() % 628) * 0.01f;
                        notes[i].isNote = (esp_random() % 100) > 38;
                        notes[i].bright = beatHit || ((esp_random() % 100) > 55);
                        break;
                    }
                }
            }
        }
        for (int i = 0; i < MAX_NOTES; ++i) {
            if (!notes[i].active) continue;
            notes[i].y -= notes[i].vy * dt;
            notes[i].life -= dt * 0.76f;
            if (notes[i].life <= 0.0f || notes[i].y < -3.0f) notes[i].active = false;
        }

        // Mode 1: Smooth heavy analog Hi-Fi VU needle (true logarithmic dB ballistics)
        float vuForce = (vuTarget - vuVal) * 98.0f;
        vuVel += (vuForce - vuVel * 12.8f) * dt;
        vuVal = clamp01f(vuVal + vuVel * dt);

        // Mode 2: Liquid 25-band real FFT OLED spectrum (3-tap gentle spatial smoothing + silky decay)
        for (int i = 0; i < FINE_BANDS; ++i) {
            float tVal = 0.0f;
            if (active) {
                if (hasRealAudio) {
                    float left  = (i > 0) ? fftBands[i - 1] : fftBands[i];
                    float mid   = fftBands[i];
                    float right = (i < FINE_BANDS - 1) ? fftBands[i + 1] : fftBands[i];
                    tVal = left * 0.16f + mid * 0.68f + right * 0.16f;
                } else {
                    float u = (float)i / (float)(FINE_BANDS - 1);
                    float bell = 0.35f + 0.65f * sinf(u * 3.1415926f);
                    tVal = bell * (0.20f + 0.78f * fabsf(sinf(nowMs * 0.0062f + i * 0.52f) * cosf(nowMs * 0.0037f + i * 0.88f)));
                }
            }
            float rate = (tVal > fineBars[i]) ? 18.0f : 7.5f;
            fineBars[i] += (tVal - fineBars[i]) * fminf(1.0f, dt * rate);
            if (fineBars[i] > finePeaks[i]) {
                finePeaks[i] = fineBars[i];
            } else {
                finePeaks[i] = fmaxf(0.0f, finePeaks[i] - dt * 0.75f);
            }
        }
    }

    void draw(M5Canvas& canvas, int rx, int ry, int rw, int rh,
              uint16_t accentCol, uint16_t softCol, uint32_t nowMs) const {
        int cy = ry + rh / 2;

        if (mode == 0) {
            // === Mode 0 (Default): True Real-FFT Tri-Band Silk Music Ribbon + Floating Notes ===
            uint16_t dimLine = rgb565Normal(55, 62, 74);
            for (int x = 0; x < rw; x += 4) {
                canvas.fillRect(rx + x, cy, 2, 1, dimLine);
            }

            uint16_t echoCol = rgb565Normal(
                ((accentCol >> 11) & 0x1F) * 4,
                ((accentCol >> 5) & 0x3F) * 2,
                (accentCol & 0x1F) * 4
            );
            float halfH = rh * 0.45f;

            // Layer 1 (Back Echo Ribbon): driven by real Bass (lowEnv) & soft Mid phase offset
            int lastPy = cy;
            for (int x = 0; x < rw; ++x) {
                float u = (float)x / (float)(rw - 1);
                float env = sinf(u * 3.1415926f);
                env = env * sqrtf(env); // Smooth tapered ends (pow 1.5)
                float w = sinf(u * 6.28318f * 1.4f - wavePhaseLow * 0.85f + 0.9f) * (lowEnv * 0.75f)
                        + sinf(u * 6.28318f * 2.6f + wavePhaseMid * 0.65f) * (midEnv * 0.35f);
                int py = constrain(cy + (int)roundf(w * env * halfH), ry, ry + rh - 1);
                if (x > 0) {
                    int y0 = min(lastPy, py), y1 = max(lastPy, py);
                    for (int y = y0; y <= y1; ++y) canvas.drawPixel(rx + x, y, echoCol);
                } else {
                    canvas.drawPixel(rx + x, py, echoCol);
                }
                lastPy = py;
            }

            // Layer 2 (Front Glowing Silk Wave): real Bass + real Vocal Mid + delicate Treble shimmer!
            lastPy = cy;
            for (int x = 0; x < rw; ++x) {
                float u = (float)x / (float)(rw - 1);
                float env = sinf(u * 3.1415926f);
                env = env * env * 0.45f + env * 0.55f; // Silky bell window, pinned to center at edges

                float wLow  = sinf(u * 6.28318f * 1.2f - wavePhaseLow) * (lowEnv * 0.68f);
                float wMid  = sinf(u * 6.28318f * 2.3f - wavePhaseMid + 1.1f) * (midEnv * 0.50f);
                float wHigh = sinf(u * 6.28318f * 4.5f + wavePhaseHi) * (highEnv * 0.22f);
                float val = wLow + wMid + wHigh;
                if (val > 1.0f) val = 1.0f;
                else if (val < -1.0f) val = -1.0f;

                float dy = val * env * halfH;
                int py = constrain(cy + (int)roundf(dy), ry, ry + rh - 1);

                // Subtle 1px halo underneath high crests
                if (fabsf(dy) > 4.0f) {
                    int gy = py + (dy > 0 ? -1 : 1);
                    if (gy >= ry && gy < ry + rh) canvas.drawPixel(rx + x, gy, accentCol);
                }
                uint16_t col = (fabsf(dy) > 6.0f) ? TFT_WHITE : ((fabsf(dy) > 2.2f) ? softCol : accentCol);
                if (x > 0) {
                    int y0 = min(lastPy, py), y1 = max(lastPy, py);
                    for (int y = y0; y <= y1; ++y) {
                        canvas.drawPixel(rx + x, y, (y == py) ? col : softCol);
                    }
                } else {
                    canvas.drawPixel(rx + x, py, col);
                }
                lastPy = py;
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
            // === Mode 1: Warm Vintage Analog Hi-Fi VU Meter (True Logarithmic dB Ballistics) ===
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
            // === Mode 2: Liquid 25-Band Log-Spaced Real FFT OLED Spectrum (86Hz Bass -> 10kHz Treble) ===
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

private:
    bool _tablesReady = false;
    uint8_t _bitRev[FFT_N];
    float _hannWin[FFT_N];
    float _cosTab[FFT_N / 2];
    float _sinTab[FFT_N / 2];

    float _fftRe[FFT_N];
    float _fftIm[FFT_N];

    uint32_t _lastPcmSeq = 0;
    float _cachedRms = 0.0f;
    float _cachedVuTarget = 0.02f;
    float _cachedLow = 0.0f;
    float _cachedMid = 0.0f;
    float _cachedHigh = 0.0f;
    float _cachedBands[FINE_BANDS] = {0};

    float _slowRmsDb = -30.0f;
    float _prevRmsDb = -40.0f;

    void ensureTables() {
        if (_tablesReady) return;
        for (int i = 0; i < FFT_N; ++i) {
            uint8_t r = 0;
            int v = i;
            for (int b = 0; b < 8; ++b) {
                r = (uint8_t)((r << 1) | (v & 1));
                v >>= 1;
            }
            _bitRev[i] = r;
            _hannWin[i] = 0.5f * (1.0f - cosf(6.2831853f * (float)i / (float)(FFT_N - 1)));
        }
        for (int k = 0; k < FFT_N / 2; ++k) {
            float ang = -6.2831853f * (float)k / (float)FFT_N;
            _cosTab[k] = cosf(ang);
            _sinTab[k] = sinf(ang);
        }
        _tablesReady = true;
    }

    void analyzeRealPcm(const int16_t* pcm, float& outRms, float& outVu,
                        float& outLow, float& outMid, float& outHigh,
                        float outBands[FINE_BANDS], bool& outBeat) {
        // 1) Remove DC offset, normalize to [-1, 1], compute true RMS
        float mean = 0.0f;
        for (int i = 0; i < FFT_N; ++i) mean += (float)pcm[i];
        mean *= (1.0f / (float)FFT_N);

        float x[FFT_N];
        float sumSq = 0.0f;
        for (int i = 0; i < FFT_N; ++i) {
            float s = ((float)pcm[i] - mean) * (1.0f / 32768.0f);
            x[i] = s;
            sumSq += s * s;
        }
        outRms = sqrtf(sumSq * (1.0f / (float)FFT_N));

        // 2) Logarithmic dB VU meter + beat transient detection
        float rmsDb = 20.0f * log10f(outRms + 1e-5f);
        float kickDelta = fmaxf(0.0f, rmsDb - _prevRmsDb);
        outBeat = (outRms > 0.025f) && ((rmsDb - _slowRmsDb) > 3.0f) && (kickDelta > 1.6f);
        _prevRmsDb = rmsDb;
        _slowRmsDb += (rmsDb - _slowRmsDb) * 0.06f;

        // Map -38 dB .. -4 dB cleanly onto 0..1
        outVu = clamp01f((rmsDb + 38.0f) / 34.0f + kickDelta * 0.028f);

        // 3) True 256-point Hann-windowed Radix-2 Cooley-Tukey FFT (Fs = 22.05kHz -> 86.1 Hz/bin)
        for (int i = 0; i < FFT_N; ++i) {
            uint8_t r = _bitRev[i];
            _fftRe[r] = x[i] * _hannWin[i];
            _fftIm[r] = 0.0f;
        }

        for (int len = 2; len <= FFT_N; len <<= 1) {
            int half = len >> 1;
            int step = FFT_N / len;
            for (int i = 0; i < FFT_N; i += len) {
                int tw = 0;
                for (int j = 0; j < half; ++j) {
                    float wr = _cosTab[tw];
                    float wi = _sinTab[tw];
                    tw += step;
                    int uIdx = i + j;
                    int vIdx = uIdx + half;
                    float tr = wr * _fftRe[vIdx] - wi * _fftIm[vIdx];
                    float ti = wr * _fftIm[vIdx] + wi * _fftRe[vIdx];
                    float ur = _fftRe[uIdx];
                    float ui = _fftIm[uIdx];
                    _fftRe[uIdx] = ur + tr;
                    _fftIm[uIdx] = ui + ti;
                    _fftRe[vIdx] = ur - tr;
                    _fftIm[vIdx] = ui - ti;
                }
            }
        }

        // 4) Map bins 1..124 (86Hz..10.6kHz) into 25 log-spaced musical bands with pink-noise tilt & dB scaling
        static const uint8_t kBinStart[FINE_BANDS] = {
            1, 2, 3, 4, 5, 6, 7, 8, 10, 12,
            14, 17, 20, 24, 28, 33, 39, 45, 52, 60,
            69, 79, 90, 101, 113
        };
        static const uint8_t kBinEnd[FINE_BANDS] = {
            1, 2, 3, 4, 5, 6, 7, 9, 11, 13,
            16, 19, 23, 27, 32, 38, 44, 51, 59, 68,
            78, 89, 100, 112, 124
        };

        float lowSum = 0.0f, midSum = 0.0f, highSum = 0.0f;
        for (int b = 0; b < FINE_BANDS; ++b) {
            float maxMag = 0.0f;
            for (int k = kBinStart[b]; k <= kBinEnd[b]; ++k) {
                float m = sqrtf(_fftRe[k] * _fftRe[k] + _fftIm[k] * _fftIm[k]);
                if (m > maxMag) maxMag = m;
            }
            float normMag = (maxMag * (1.0f / 64.0f)) * (1.0f + (float)b * 0.14f);
            float db = 20.0f * log10f(normMag + 1e-5f);
            float v = clamp01f((db + 44.0f) / 38.0f);
            outBands[b] = v;

            if (b < 5)       lowSum  += v; // 86..430 Hz (Bass & Kick)
            else if (b < 15) midSum  += v; // 430..3000 Hz (Vocals & Instruments)
            else             highSum += v; // 3000..10600 Hz (Hi-Hats & Sparkle)
        }
        // Apply gentle contrast curve so quiet moments stay soft & beats surge dramatically!
        float lRaw = lowSum * (1.0f / 5.0f);
        float mRaw = midSum * (1.0f / 10.0f);
        float hRaw = highSum * (1.0f / 10.0f);
        outLow  = lRaw * lRaw * 0.45f + lRaw * 0.55f;
        outMid  = mRaw * mRaw * 0.40f + mRaw * 0.60f;
        outHigh = hRaw * hRaw * 0.40f + hRaw * 0.60f;
    }
};
