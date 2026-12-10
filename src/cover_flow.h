#pragma once
// ============================================================================
// Cover Flow (Apple-Music-style) software rasteriser.
//
// Upright covers on a concave arc. Side covers swing ~57 deg toward the centre
// and show their spine (title + year) on the outer edge; the focused cover
// leans like a propped-up sleeve. Mirrors the "Cover Flow" block of the web
// preview (index.html).
//
// Two inner loops, both free of per-pixel trigonometry and heap use:
//  * Upright planes (side covers, spines): vertical edges stay vertical on
//    screen, so each screen column has one perspective-correct u. All work
//    that depends on u (texture column, shading, spine glyph rows) is done
//    once per column; the pixel loop is a lookup.
//  * Tilted planes (the focused cover): plane -> screen is a homography, so
//    its inverse is three linear terms per pixel and one divide.
//
// No Arduino / M5 dependencies, so it also builds in a host test harness.
// ============================================================================
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "color_utils.h"

static constexpr float FLOW_F       = 300.0f; // focal length (px): short lens, a side cover's near edge is ~1.25x its far edge
static constexpr float FLOW_CY      = 57.0f;  // vertical centre of the cover row
static constexpr float FLOW_Z_SIDE  = 4.2f;   // depth of side covers
static constexpr float FLOW_Z_FOCUS = 4.15f;  // centre cover sits slightly forward
static constexpr float FLOW_THETA   = 1.2f;   // side cover swing (rad, ~69 deg)
static constexpr float FLOW_X1      = 0.83f;  // lateral offset of first side cover
static constexpr float FLOW_STEP    = 0.60f;  // spacing of further side covers
static constexpr float FLOW_DEPTH   = 0.05f;  // sleeve thickness (spine width), ~3 px like the reference
static constexpr bool FLOW_SPINE_TEXT = false; // a 3 px spine cannot hold the title; needs FLOW_DEPTH ~0.15
static constexpr float FLOW_VIEW_D  = 4.6f;   // covers further than this from the focus are off screen
static constexpr float FLOW_WRAP_D  = 2.02f;  // wrapped copies only appear beyond the outermost resting slot
static constexpr int FLOW_WRAP_MIN_N = 5;     // below this the row is not full, so nothing to wrap
static constexpr int FLOW_MASK_H    = 14;     // efontCN_12 glyph row + 1px margin each side
static constexpr int FLOW_MASK_MAXW = 112;
static constexpr int FLOW_TEX_MAX   = 64;     // largest cover texture side the rasteriser accepts

static inline int flowMin(int a, int b) { return a < b ? a : b; }
static inline int flowMax(int a, int b) { return a > b ? a : b; }

// The focused cover's lean: corner offsets (TL, TR, BR, BL; x,y) in units of the cover's
// height, measured from the Apple Music reference, relative to a flat square.
static const float FLOW_TILT[8] = {0.003f, 0.035f, -0.129f, 0.028f, -0.004f, -0.098f, 0.128f, 0.035f};

// Idle float of the focused cover (all amplitudes in cover heights). FLOW_SWAY rocks it about
// its vertical axis: one edge grows while the other shrinks. The app advances the phases and
// sets amp (0 = still, 1 = full float) before drawing.
static const float FLOW_SWAY[8] = {0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f};
static constexpr float FLOAT_LEAN = 0.28f, FLOAT_SWAY = 0.026f, FLOAT_BOB = 0.016f;

struct FlowFloat {
    float amp = 0.0f;
    float phLean = 0.0f, phSway = 1.3f, phBob = 0.5f;

    void advance(float dt) {
        const float tau = 6.2831853f;
        phLean = fmodf(phLean + dt * (tau / 5.2f), tau);
        phSway = fmodf(phSway + dt * (tau / 3.7f), tau);
        phBob = fmodf(phBob + dt * (tau / 4.4f), tau);
    }
};
static FlowFloat flowFloat;

// "title  year" pre-rendered once per album as a 1-bit mask, rotated onto the spine at draw time
struct SpineMask {
    bool built = false;
    int w = 0;
    uint8_t bits[(FLOW_MASK_MAXW * FLOW_MASK_H + 7) / 8];
};

static inline int spineMaskAt(const SpineMask& m, int mx, int my) {
    if ((unsigned)mx >= (unsigned)m.w || (unsigned)my >= (unsigned)FLOW_MASK_H) return 0;
    int bit = my * m.w + mx;
    return (m.bits[bit >> 3] >> (bit & 7)) & 1;
}

// Everything the rasteriser needs to know about one album
struct FlowCoverArt {
    const uint16_t* tex = nullptr;   // swapped RGB565, 0 = transparent
    int tw = 0, th = 0;
    uint16_t spineCol = 0;           // swapped RGB565
    uint16_t textCol = 0;            // swapped RGB565
    const SpineMask* mask = nullptr;
};

struct FlowPose {
    int idx;
    float d, absD, a, s, yaw, x, z;
};

// Pose of a cover at signed distance d (in albums) from the focused slot
static inline FlowPose flowPoseFromDist(int idx, float d) {
    FlowPose p;
    p.idx = idx;
    p.d = d;
    p.absD = fabsf(d);
    p.a = fminf(1.0f, p.absD);
    p.s = d < 0.0f ? -1.0f : 1.0f;
    float swing = 1.0f - (1.0f - p.a) * (1.0f - p.a);
    p.yaw = -p.s * FLOW_THETA * swing;
    p.x = p.s * (FLOW_X1 * p.a + fmaxf(0.0f, p.absD - 1.0f) * FLOW_STEP);
    p.z = lerpf(FLOW_Z_FOCUS, FLOW_Z_SIDE, easeOutCubic(p.a));
    return p;
}

// ---------------------------------------------------------------------------
// 3x3 projective helpers
// ---------------------------------------------------------------------------

// Heckbert unit-square -> quad map; q = TL, TR, BR, BL as x0,y0,...,x3,y3
static inline void flowSquareToQuad(const float* q, float* m) {
    float x0 = q[0], y0 = q[1], x1 = q[2], y1 = q[3], x2 = q[4], y2 = q[5], x3 = q[6], y3 = q[7];
    float dx1 = x1 - x2, dx2 = x3 - x2, dx3 = x0 - x1 + x2 - x3;
    float dy1 = y1 - y2, dy2 = y3 - y2, dy3 = y0 - y1 + y2 - y3;
    float g = 0.0f, h = 0.0f;
    if (fabsf(dx3) > 1e-6f || fabsf(dy3) > 1e-6f) {
        float det = dx1 * dy2 - dx2 * dy1;
        g = (dx3 * dy2 - dx2 * dy3) / det;
        h = (dx1 * dy3 - dx3 * dy1) / det;
    }
    m[0] = x1 - x0 + g * x1; m[1] = x3 - x0 + h * x3; m[2] = x0;
    m[3] = y1 - y0 + g * y1; m[4] = y3 - y0 + h * y3; m[5] = y0;
    m[6] = g;                m[7] = h;                m[8] = 1.0f;
}

static inline void flowMat3Inv(const float* m, float* r) {
    float a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    float k = 1.0f / (a * A + b * B + c * C);
    r[0] = A * k; r[1] = -(b * i - c * h) * k; r[2] = (b * f - c * e) * k;
    r[3] = B * k; r[4] = (a * i - c * g) * k;  r[5] = -(a * f - c * d) * k;
    r[6] = C * k; r[7] = -(a * h - b * g) * k; r[8] = (a * e - b * d) * k;
}

static inline void flowMat3Mul(const float* m, const float* n, float* r) {
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 3; ++x)
            r[y * 3 + x] = m[y * 3] * n[x] + m[y * 3 + 1] * n[3 + x] + m[y * 3 + 2] * n[6 + x];
}

static inline void flowApplyH(const float* m, float x, float y, float& ox, float& oy) {
    float w = 1.0f / (m[6] * x + m[7] * y + m[8]);
    ox = (m[0] * x + m[1] * y + m[2]) * w;
    oy = (m[3] * x + m[4] * y + m[5]) * w;
}

// Flat screen -> tilted screen map for the focused cover (identity when off)
struct FlowWarp {
    bool on = false;
    float H[9];
};

// ---------------------------------------------------------------------------
// Samplers. setColumn() runs once per screen column on upright planes and
// at() once per pixel; sample() is the one-shot form used on tilted planes.
// All return a swapped RGB565 colour, 0 = transparent.
// ---------------------------------------------------------------------------

struct FlowFaceSampler {
    const uint16_t* tex;
    int tw, th;
    uint8_t shadeLut[FLOW_TEX_MAX];   // per texture column: darker toward the far (inner) edge
    uint16_t colTex[FLOW_TEX_MAX];    // current texture column, already shaded
    int curTx;

    void init(const FlowCoverArt& art, float baseShade, float farW, bool leftSide) {
        tex = art.tex;
        tw = art.tw;
        th = art.th;
        curTx = -1;
        for (int tx = 0; tx < tw; ++tx) {
            float u = (tx + 0.5f) / (float)tw;
            float sh = baseShade * (1.0f - farW * (leftSide ? u : 1.0f - u));
            shadeLut[tx] = sh >= 0.985f ? 255 : (uint8_t)(sh * 255.0f);
        }
    }

    static inline uint16_t shadeOpaque(uint16_t c, uint8_t shade) {
        if (shade >= 252) return c;
        uint16_t s = shadeSwapped565(c, shade);
        return s ? s : 0x0100;  // never let a dark texel shade down to "transparent"
    }

    inline void setColumn(float u, float, float) {
        int tx = (int)(u * tw);
        if (tx > tw - 1) tx = tw - 1;
        if (tx == curTx) return;
        curTx = tx;
        const uint8_t shade = shadeLut[tx];
        const uint16_t* src = tex + tx;
        for (int ty = 0; ty < th; ++ty, src += tw) {
            uint16_t c = *src;
            colTex[ty] = c ? shadeOpaque(c, shade) : 0;
        }
    }

    inline uint16_t at(float v, float) const {
        int ty = (int)(v * th);
        if (ty > th - 1) ty = th - 1;
        return colTex[ty];
    }

    inline uint16_t sample(float u, float v, float, float) const {
        int tx = (int)(u * tw);
        if (tx > tw - 1) tx = tw - 1;
        int ty = (int)(v * th);
        if (ty > th - 1) ty = th - 1;
        uint16_t c = tex[ty * tw + tx];
        return c ? shadeOpaque(c, shadeLut[tx]) : 0;
    }
};

struct FlowSpineSampler {
    const SpineMask* mask;
    uint16_t edgeCol;
    uint16_t blendLut[7];   // spine colour -> text colour by glyph coverage (0..6 hits)
    float unitPx;           // mask px per world unit (keeps the glyph aspect ratio)
    int my[3];              // mask rows covered by the current column

    void init(const FlowCoverArt& art, float baseShade) {
        static const SpineMask kEmpty = SpineMask();
        mask = art.mask ? art.mask : &kEmpty;
        const uint16_t spineCol = shadeSwapped565(art.spineCol, (uint8_t)(0.78f * baseShade * 255.0f));
        const uint16_t textCol = shadeSwapped565(art.textCol, (uint8_t)(0.95f * baseShade * 255.0f));
        edgeCol = shadeSwapped565(art.spineCol, (uint8_t)(0.45f * baseShade * 255.0f));
        if (!edgeCol) edgeCol = 0x0100;
        for (int hit = 0; hit <= 6; ++hit) {
            uint16_t c = hit ? blendSwapped565(spineCol, textCol, (uint8_t)(hit * 255 / 6)) : spineCol;
            blendLut[hit] = c ? c : 0x0100;
        }
        unitPx = (float)FLOW_MASK_H / FLOW_DEPTH;
    }

    inline void setColumn(float, float uL, float uR) {
        const float span = uR - uL;
        for (int sx = 0; sx < 3; ++sx) {
            float uu = uL + span * ((sx + 0.5f) / 3.0f);
            my[sx] = (int)floorf((1.0f - uu) * FLOW_MASK_H);
        }
    }

    inline uint16_t at(float v, float dv) const {
        if (v < 0.012f || v > 0.988f) return edgeCol;
        int hit = 0;
        for (int sy = 0; sy < 2; ++sy) {
            int mx = (int)floorf((v + (sy - 0.5f) * dv * 0.5f - 0.06f) * unitPx);
            if ((unsigned)mx >= (unsigned)mask->w) continue;
            hit += spineMaskAt(*mask, mx, my[0]) + spineMaskAt(*mask, mx, my[1]) + spineMaskAt(*mask, mx, my[2]);
        }
        return blendLut[hit];
    }

    inline uint16_t sample(float u, float v, float du, float dv) {
        setColumn(u, u - du * 0.5f, u + du * 0.5f);
        return at(v, dv);
    }
};

// ---------------------------------------------------------------------------
// Rasterise a unit-height vertical plane from world edge A (ax,az) to edge B
// (bx,bz). ox/oy shift it on screen. With an active warp it is drawn tilted.
// ---------------------------------------------------------------------------
template <typename Sampler>
static void drawFlowPlane(uint16_t* fb, float ax, float az, float bx, float bz,
                          float ox, float oy, uint8_t alpha, Sampler& sampler,
                          const FlowWarp* warp = nullptr) {
    if (az < 1.0f || bz < 1.0f || alpha <= 5) return;
    const float cx = LCD_W * 0.5f + ox, cy = FLOW_CY + oy;
    const float sxa = cx + FLOW_F * ax / az, sxb = cx + FLOW_F * bx / bz;
    if (sxb - sxa < 0.5f) return;  // back-facing or edge-on
    const bool opaque = alpha >= 250;
    const float ha = FLOW_F * 0.5f / az, hb = FLOW_F * 0.5f / bz;

    if (warp && warp->on) {
        // Tilted plane: (u,v) -> screen is a homography through the four warped corners;
        // walk the bounding box with its inverse (3 adds + 1 divide per covered pixel).
        const float flat[8] = {sxa, cy - ha, sxb, cy - hb, sxb, cy + hb, sxa, cy + ha};
        float quad[8];
        float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
        for (int i = 0; i < 4; ++i) {
            flowApplyH(warp->H, flat[i * 2], flat[i * 2 + 1], quad[i * 2], quad[i * 2 + 1]);
            mnx = fminf(mnx, quad[i * 2]);     mxx = fmaxf(mxx, quad[i * 2]);
            mny = fminf(mny, quad[i * 2 + 1]); mxy = fmaxf(mxy, quad[i * 2 + 1]);
        }
        const int x0 = flowMax(0, (int)floorf(mnx)), x1 = flowMin(LCD_W - 1, (int)ceilf(mxx));
        const int y0 = flowMax(0, (int)floorf(mny)), y1 = flowMin(LCD_H - 1, (int)ceilf(mxy));
        if (x0 > x1 || y0 > y1) return;

        float fwd[9], M[9];
        flowSquareToQuad(quad, fwd);
        flowMat3Inv(fwd, M);
        // Normalise so the homogeneous w is positive across the quad
        const float qcx = (quad[0] + quad[2] + quad[4] + quad[6]) * 0.25f;
        const float qcy = (quad[1] + quad[3] + quad[5] + quad[7]) * 0.25f;
        if (M[6] * qcx + M[7] * qcy + M[8] < 0.0f)
            for (int i = 0; i < 9; ++i) M[i] = -M[i];

        const float du = 1.0f / (sxb - sxa), dv = 1.0f / (ha + hb);
        for (int py = y0; py <= y1; ++py) {
            const float fy = py + 0.5f, fx = x0 + 0.5f;
            float U = M[0] * fx + M[1] * fy + M[2];
            float V = M[3] * fx + M[4] * fy + M[5];
            float Wd = M[6] * fx + M[7] * fy + M[8];
            uint16_t* dst = fb + py * LCD_W + x0;
            for (int px = x0; px <= x1; ++px, ++dst, U += M[0], V += M[3], Wd += M[6]) {
                if (U < 0.0f || V < 0.0f || U >= Wd || V >= Wd) continue;
                const float iw = 1.0f / Wd;
                uint16_t col = sampler.sample(U * iw, V * iw, du, dv);
                if (col == 0) continue;
                *dst = opaque ? col : blendSwapped565(*dst, col, alpha);
            }
        }
        return;
    }

    // Upright plane: one perspective-correct u per screen column
    const int x0 = flowMax(0, (int)ceilf(sxa - 0.5f));
    const int x1 = flowMin(LCD_W - 1, (int)floorf(sxb - 0.5f));
    const float dx = bx - ax, dz = bz - az;
    const float invF = 1.0f / FLOW_F;
    auto uAt = [&](float sx) {
        float X = (sx - cx) * invF;
        float den = X * dz - dx;
        return fabsf(den) < 1e-6f ? 0.0f : clamp01f((ax - X * az) / den);
    };
    float uL = uAt((float)x0);
    for (int px = x0; px <= x1; ++px) {
        const float u = uAt(px + 0.5f), uR = uAt(px + 1.0f);
        sampler.setColumn(u, uL, uR);
        uL = uR;
        const float hh = FLOW_F * 0.5f / (az + u * dz);
        const float yTop = cy - hh;
        const float dv = 1.0f / (2.0f * hh);
        const int y0 = flowMax(0, (int)ceilf(yTop - 0.5f));
        const int y1 = flowMin(LCD_H - 1, (int)floorf(cy + hh - 0.5f));
        uint16_t* dst = fb + y0 * LCD_W + px;
        float v = (y0 + 0.5f - yTop) * dv;
        if (opaque) {
            for (int py = y0; py <= y1; ++py, dst += LCD_W, v += dv) {
                uint16_t col = sampler.at(v, dv);
                if (col) *dst = col;
            }
        } else {
            for (int py = y0; py <= y1; ++py, dst += LCD_W, v += dv) {
                uint16_t col = sampler.at(v, dv);
                if (col) *dst = blendSwapped565(*dst, col, alpha);
            }
        }
    }
}

// One album sleeve (front face + spine on its outer edge).
// tiltScale fades the focused-cover lean (0 = upright, 1 = full lean).
static void drawFlowCover(uint16_t* fb, const FlowCoverArt& art, const FlowPose& pose,
                          float ox, float oy, float zAdd, uint8_t alpha, float tiltScale = 1.0f) {
    if (alpha <= 5) return;
    const float c = cosf(pose.yaw), sn = sinf(pose.yaw);
    const float z = pose.z + zAdd;
    const float lx = pose.x - 0.5f * c, lz = z - 0.5f * sn;
    const float rx = pose.x + 0.5f * c, rz = z + 0.5f * sn;
    if (lz < 1.0f || rz < 1.0f) return;
    const float baseShade = 1.0f - 0.30f * pose.a;

    // Lean toward the Apple-Music centre pose as the cover comes into focus
    FlowWarp warp;
    const float focus = 1.0f - pose.a;
    const float tiltK = focus * focus * (3.0f - 2.0f * focus) * tiltScale;
    if (tiltK > 0.01f) {
        const float cxs = LCD_W * 0.5f + ox, cys = FLOW_CY + oy;
        const float sl = cxs + FLOW_F * lx / lz, sr = cxs + FLOW_F * rx / rz;
        const float hl = FLOW_F * 0.5f / lz, hr = FLOW_F * 0.5f / rz;
        const float src[8] = {sl, cys - hl, sr, cys - hr, sr, cys + hr, sl, cys + hl};
        const float k = tiltK * (FLOW_F / z);
        float dst[8];
        // Idle float: the lean breathes, the cover rocks a little and bobs
        const float lean = 1.0f + flowFloat.amp * FLOAT_LEAN * sinf(flowFloat.phLean);
        const float sway = flowFloat.amp * FLOAT_SWAY * sinf(flowFloat.phSway);
        const float bob = flowFloat.amp * FLOAT_BOB * sinf(flowFloat.phBob);
        for (int i = 0; i < 8; ++i) {
            dst[i] = src[i] + (FLOW_TILT[i] * lean + FLOW_SWAY[i] * sway + ((i & 1) ? bob : 0.0f)) * k;
        }
        float S[9], D[9], Si[9];
        flowSquareToQuad(src, S);
        flowSquareToQuad(dst, D);
        flowMat3Inv(S, Si);
        flowMat3Mul(D, Si, warp.H);
        warp.on = true;
    }

    // Spine on the outer edge, text running top -> bottom
    if (pose.a > 0.04f) {
        const float bxOff = -sn * FLOW_DEPTH, bzOff = c * FLOW_DEPTH;
        FlowSpineSampler spine;
        spine.init(art, baseShade);
        if (pose.s < 0.0f) drawFlowPlane(fb, lx + bxOff, lz + bzOff, lx, lz, ox, oy, alpha, spine, &warp);
        else drawFlowPlane(fb, rx, rz, rx + bxOff, rz + bzOff, ox, oy, alpha, spine, &warp);
    }

    // Front face, darker toward the far (inner) edge
    if (!art.tex || art.tw <= 0 || art.th <= 0 || art.tw > FLOW_TEX_MAX || art.th > FLOW_TEX_MAX) return;
    FlowFaceSampler face;
    face.init(art, baseShade, 0.24f * pose.a, pose.s < 0.0f);
    drawFlowPlane(fb, lx, lz, rx, rz, ox, oy, alpha, face, &warp);
}
