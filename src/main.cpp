#include <Arduino.h>
#include <Preferences.h>
#include <SPI.h>
#include <SD.h>
#include <M5Cardputer.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>
#include <math.h>
#include <vector>
#include <algorithm>

#include "color_utils.h"
#include "sprite_stacker.h"
#include "cover_flow.h"
#include "album_library.h"
#include "audio_engine.h"
#include "visualizers.h"

// Cardputer-Adv MicroSD SPI Pins
static constexpr int SD_SPI_SCK  = 40;
static constexpr int SD_SPI_MISO = 39;
static constexpr int SD_SPI_MOSI = 14;
static constexpr int SD_SPI_CS   = 12;

static M5Canvas canvas(&M5Cardputer.Display);
static SpriteStacker stacker;
static AlbumLibrary library;
static AudioEngine audio;
static LivelyVisualizers viz;

// Scene & animation state (1:1 matched to our approved 3D web preview!)
static constexpr float HERO_SHELF_YAW = -0.05f;
static constexpr float HERO_DECK_YAW  = -0.26f;

enum AppMode { MODE_SHELF = 0, MODE_PLAYER = 1 };

static AppMode targetMode = MODE_SHELF;
static float transT = 0.0f;          // 0 = shelf, 1 = player
static int targetScroll = 0;         // Unbounded cyclic scroll target
static float scrollPos = 0.0f;       // Critically-damped smooth position
static float scrollVel = 0.0f;
static float discPulls[AlbumLibrary::MAX_ALBUMS] = {0};

static float curBgTop[3] = {74, 16, 20};
static float curBgBot[3] = {11, 10, 15};

static int currentQueuePos = 0;      // Index into playOrder[]
static std::vector<int> playOrder;   // Shuffled or sequential track indices for current album
static bool shuffleMode = true;      // Default to Shuffle inside each album!
static bool wantPlaying = true;
static bool audioStartedForSession = false;
static float demoTrackTime = 0.0f;

static float platterSpin = 0.0f;
static float armSwing = 0.0f;
static float userYawOffset = 0.0f;
static const float PITCH = 0.62f;

// DJ Scratch state (J=Baby, K=Chirp, L=Brake, H=BMI270 Gyro Hand-Scratch)
enum DjMode : uint8_t { DJ_NONE = 0, DJ_BABY, DJ_CHIRP, DJ_BRAKE, DJ_GYRO, DJ_RECOVER };
static DjMode djMode = DJ_NONE;
static float djVel = 1.0f;       // Current platter speed multiplier (1.0 = normal 33RPM)
static float djPhase = 0.0f;     // Oscillator phase for rhythmic key scratching
static float djGyroSmooth = 0.0f;

struct StylusSpark {
    bool active = false;
    float x = 0.0f, y = 0.0f, vx = 0.0f, vy = 0.0f, life = 0.0f;
};
static constexpr int MAX_SPARKS = 8;
static StylusSpark sparks[MAX_SPARKS];
static float sparkTimer = 0.0f;

static int volumePct = 10; // Default 10% (safe for headphones), persisted in NVS
static Preferences prefs;
static bool volDirty = false;
static uint32_t volLastChangeMs = 0;
static int volLastDir = 0; // +1 or -1 for velocity-sensitive stepping
static int savedAlbumIdx = 0;
static int savedTrackIdx = -1;
static float volToastTimer = 0.0f;
static float vizToastTimer = 0.0f;
static float modeToastTimer = 0.0f;
static float drawToastTimer = 0.0f;
static float flowToastTimer = 0.0f;
static bool menuOpen = false;
static int menuPage = 0; // 0: 选碟与播放, 1: DJ打碟与系统
static bool screenSleeping = false;
static int cachedBatPct = 100;
static uint32_t lastBatPollMs = 0;

// 4-Stage Idle Power Manager (active ONLY when NOT playing audio!)
static constexpr uint32_t IDLE_STAGE1_MS = 30000;   // 30s: CPU 80MHz + low-FPS cruise
static constexpr uint32_t IDLE_STAGE2_MS = 60000;   // 60s: Dim backlight (180 -> 40)
static constexpr uint32_t IDLE_STAGE3_MS = 120000;  // 120s: Auto screen sleep (Display.sleep)
static constexpr uint32_t IDLE_STAGE4_MS = 300000;  // 5min: Auto deep sleep (wake via any key or BTN 0)
static constexpr uint8_t BRIGHT_NORMAL = 180;
static constexpr uint8_t BRIGHT_DIM    = 40;
static uint32_t lastActivityMs = 0;

// Milliseconds from `since` to `now`, or 0 when `since` is the later one. loop() takes its
// timestamp before the keyboard is read, and a key press stamps millis() a moment after that,
// so the stamp can be 1 ms "in the future". A plain unsigned subtraction then wraps to ~49 days:
// the idle timer saw five minutes of inactivity and sent the device into deep sleep on the spot
// (Esc on the shelf did this, since it starts no animation that would reset the timer).
static inline uint32_t elapsedMs(uint32_t now, uint32_t since) {
    const int32_t d = (int32_t)(now - since);
    return d > 0 ? (uint32_t)d : 0;
}
static bool cpuLowPower = false;
static uint8_t currentBrightness = BRIGHT_NORMAL;

static void setCpuLowPower(bool low) {
    if (low == cpuLowPower) return;
    setCpuFrequencyMhz(low ? 80 : 240);
    cpuLowPower = low;
}

static void setDisplayBright(uint8_t b) {
    if (b == currentBrightness) return;
    M5Cardputer.Display.setBrightness(b);
    currentBrightness = b;
}

// Set whenever the picture may have changed; the Cover Flow shelf skips redraws while it is clear
static bool frameDirty = true;
static uint32_t lastRenderMs = 0;

static void wakeDisplayAndCpu(uint32_t nowMs) {
    lastActivityMs = nowMs;
    frameDirty = true;
    setCpuLowPower(false);
    if (screenSleeping) {
        screenSleeping = false;
        M5Cardputer.Display.wakeup();
    }
    setDisplayBright(BRIGHT_NORMAL);
}

static void enterAutoDeepSleep() {
    if (volDirty) {
        prefs.putInt("vol", volumePct);
        volDirty = false;
    }
    if (!library.demoMode && !library.albums.empty()) {
        int selIdx = wrapMod(targetScroll, (int)library.albums.size());
        const AlbumInfo& alb = library.albums[selIdx];
        prefs.putString("alb", alb.dirPath.length() ? alb.dirPath : alb.title);
        prefs.putBool("play", false);
    }
    audio.stop();
    M5Cardputer.Speaker.end();
    M5Cardputer.Display.setBrightness(0);
    M5Cardputer.Display.sleep();
    currentBrightness = 0;
    screenSleeping = true;

    // Drain any residual keyboard interrupt before arming RTC wakeup
    M5Cardputer.update();
    delay(40);
    M5Cardputer.update();

    // Wake source 1: Top orange BTN 0 (GPIO 0, active LOW)
    rtc_gpio_pullup_en(GPIO_NUM_0);
    rtc_gpio_pulldown_dis(GPIO_NUM_0);
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0);

    // Wake source 2: Any keyboard key via TCA8418 INT (GPIO 11, active LOW)
    if (digitalRead(11) == HIGH) {
        rtc_gpio_pullup_en(GPIO_NUM_11);
        rtc_gpio_pulldown_dis(GPIO_NUM_11);
        esp_sleep_enable_ext1_wakeup(1ULL << GPIO_NUM_11, ESP_EXT1_WAKEUP_ANY_LOW);
    }

    esp_deep_sleep_start();
}

// 3D Walnut Record Crate-Digging Random Album Draw state ("翻胡桃木唱片箱盲抽")
// The whole crate scene sits this many px lower, so the pulled-up sleeve clears the top bar
static constexpr float CRATE_DROP = 6.0f;
static constexpr int CRATE_SLOTS = 6; // s=0 backmost, s=1 CHOSEN, s=2..5 flip forward!
static bool drawActive = false;
static float drawT = 0.0f;
static int drawChosenIdx = 0;
static int drawCrateIdx[CRATE_SLOTS] = {0};
static bool drawRevealDone = false;
static bool drawPoppedDone = false;

static void drawCratePixel(uint16_t* fb, int x, int y, uint16_t colSwapped, uint8_t alpha255) {
    if (x < 0 || x >= LCD_W || y < 14 || y >= LCD_H) return;
    if (alpha255 >= 250) {
        fb[y * LCD_W + x] = colSwapped;
    } else if (alpha255 > 4) {
        uint16_t& dst = fb[y * LCD_W + x];
        dst = blendSwapped565(dst, colSwapped, alpha255);
    }
}

static void drawCrateHLine(uint16_t* fb, int x0, int x1, int y, uint16_t colSwapped, uint8_t alpha255) {
    if (y < 14 || y >= LCD_H || alpha255 <= 4) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= LCD_W) x1 = LCD_W - 1;
    uint16_t* row = fb + y * LCD_W;
    if (alpha255 >= 250) {
        for (int x = x0; x <= x1; ++x) row[x] = colSwapped;
    } else {
        for (int x = x0; x <= x1; ++x) row[x] = blendSwapped565(row[x], colSwapped, alpha255);
    }
}

// Draw the back wall & angled walnut side walls of the compact snug 3D wooden vinyl crate
static void drawWoodenCrateBack(uint16_t* fb, float yOff, uint8_t alpha) {
    if (alpha <= 4) return;
    int backTop = (int)roundf(48.0f + yOff);
    int frontTop = (int)roundf(68.0f + yOff);
    int backLeft = 94, backRight = 146;
    int frontLeft = 84, frontRight = 156;

    // Ground shadow under crate
    SpriteStacker::drawShadowEllipse(fb, 120.0f, 90.0f + yOff, 42.0f, 5.0f, (uint8_t)(108 * alpha / 255));

    uint16_t backDark  = swap565(34, 18, 10);
    uint16_t backMid   = swap565(48, 26, 14);
    uint16_t backRim   = swap565(128, 74, 38);
    uint16_t sideWood  = swap565(102, 56, 26);
    uint16_t sideGrain = swap565(84, 45, 20);
    uint16_t sideBevel = swap565(164, 102, 54);
    uint16_t outline   = swap565(22, 12, 8);

    // Back wooden interior board
    drawCrateHLine(fb, backLeft, backRight, backTop, outline, alpha);
    drawCrateHLine(fb, backLeft, backRight, backTop + 1, backRim, alpha);
    for (int y = backTop + 2; y <= frontTop + 4; ++y) {
        uint16_t c = ((y - backTop) % 7 == 0) ? backDark : backMid;
        drawCrateHLine(fb, backLeft, backRight, y, c, alpha);
    }

    // Left & Right angled perspective walnut side walls
    for (int y = backTop; y < frontTop; ++y) {
        float u = clamp01f((float)(y - backTop) / (float)max(1, frontTop - backTop));
        int lxOuter = (int)roundf(lerpf((float)backLeft, (float)frontLeft, u));
        int rxOuter = (int)roundf(lerpf((float)backRight, (float)frontRight, u));
        uint16_t sc = ((y - backTop) % 6 == 0) ? sideGrain : sideWood;
        drawCrateHLine(fb, lxOuter, backLeft, y, sc, alpha);
        drawCrateHLine(fb, backRight, rxOuter, y, sc, alpha);
        // Warm top rail bevel along angled side edge
        drawCratePixel(fb, lxOuter, y, outline, alpha);
        drawCratePixel(fb, lxOuter + 1, y, sideBevel, alpha);
        drawCratePixel(fb, lxOuter + 2, y, sideBevel, alpha);
        drawCratePixel(fb, rxOuter, y, outline, alpha);
        drawCratePixel(fb, rxOuter - 1, y, sideBevel, alpha);
        drawCratePixel(fb, rxOuter - 2, y, sideBevel, alpha);
    }
}

// Draw the compact slatted front walnut panel + brass nameplate (occludes bottoms of records inside crate!)
static void drawWoodenCrateFront(uint16_t* fb, float yOff, uint8_t alpha) {
    if (alpha <= 4) return;
    int yTop = (int)roundf(68.0f + yOff);
    int yBot = (int)roundf(89.0f + yOff);
    int xL = 84, xR = 156;

    uint16_t outline    = swap565(20, 10, 6);
    uint16_t lipHi      = swap565(184, 120, 66);
    uint16_t plankA     = swap565(126, 72, 34);
    uint16_t plankB     = swap565(112, 62, 28);
    uint16_t groove     = swap565(56, 30, 14);
    uint16_t postWood   = swap565(88, 48, 22);
    uint16_t brassHi    = swap565(245, 200, 72);
    uint16_t brassDark  = swap565(146, 102, 26);
    uint16_t plateBg    = swap565(42, 26, 14);

    drawCrateHLine(fb, xL, xR, yTop, outline, alpha);
    drawCrateHLine(fb, xL + 1, xR - 1, yTop + 1, lipHi, alpha);
    for (int y = yTop + 2; y < yBot; ++y) {
        int dy = y - yTop;
        bool isGroove = (dy == 10);
        bool isHiEdge = (dy == 11);
        uint16_t rowCol = isGroove ? groove : (isHiEdge ? lipHi : (dy < 10 ? plankA : plankB));
        drawCrateHLine(fb, xL + 1, xR - 1, y, rowCol, alpha);
        // Left & right vertical walnut corner posts
        drawCrateHLine(fb, xL + 1, xL + 4, y, postWood, alpha);
        drawCrateHLine(fb, xR - 4, xR - 1, y, postWood, alpha);
        drawCratePixel(fb, xL, y, outline, alpha);
        drawCratePixel(fb, xR, y, outline, alpha);
    }
    drawCrateHLine(fb, xL, xR, yBot, outline, alpha);

    // Corner brass rivets
    int rYs[2] = {yTop + 4, yBot - 4};
    for (int i = 0; i < 2; ++i) {
        drawCratePixel(fb, xL + 2, rYs[i], brassHi, alpha);
        drawCratePixel(fb, xR - 2, rYs[i], brassHi, alpha);
    }

    // Center vintage brass nameplate
    int px0 = 108, px1 = 132, py0 = yTop + 7, py1 = yTop + 14;
    drawCrateHLine(fb, px0, px1, py0, brassHi, alpha);
    drawCrateHLine(fb, px0, px1, py1, brassDark, alpha);
    for (int y = py0 + 1; y < py1; ++y) {
        drawCrateHLine(fb, px0 + 1, px1 - 1, y, plateBg, alpha);
        drawCratePixel(fb, px0, y, brassHi, alpha);
        drawCratePixel(fb, px1, y, brassDark, alpha);
    }
    drawCratePixel(fb, px0 + 2, (py0 + py1) / 2, brassHi, alpha);
    drawCratePixel(fb, px1 - 2, (py0 + py1) / 2, brassHi, alpha);
    drawCrateHLine(fb, px0 + 6, px1 - 6, py0 + 3, brassDark, alpha);
    drawCrateHLine(fb, px0 + 8, px1 - 8, py0 + 5, brassHi, alpha);
}

// Perspective-foreshortened upright vinyl sleeve hinged at its bottom edge inside the crate!
static void blitUprightSleeve(uint16_t* fb, const AlbumInfo& alb,
                              float cx, float bottomY, float size,
                              float tiltDeg, float shade, uint8_t alpha,
                              int clipMaxY, float vinylPeekRight = 0.0f) {
    if (alpha <= 4) return;
    float rad = tiltDeg * 0.0174532925f;
    float cosA = cosf(rad);
    float sinA = sinf(rad);
    int drawH = max(5, (int)roundf(size * fabsf(cosA)));
    int yBot = (int)roundf(bottomY);
    int yTop = yBot - drawH;

    // Perspective trapezoid: leaning forward (+tilt) widens top toward viewer; leaning back narrows top
    float botW = size;
    float topW = size * (1.0f + sinA * 0.23f);

    uint8_t sh255 = (uint8_t)constrain((int)(shade * 255.0f), 30, 255);
    uint16_t outlineCol = swap565(14, 11, 14);
    uint16_t rimLight = swap565(
        (uint8_t)min(255, (int)alb.spineRgb[0] + 68),
        (uint8_t)min(255, (int)alb.spineRgb[1] + 68),
        (uint8_t)min(255, (int)alb.spineRgb[2] + 68)
    );
    uint16_t rimMid = swap565(
        (uint8_t)min(255, (int)alb.spineRgb[0] + 24),
        (uint8_t)min(255, (int)alb.spineRgb[1] + 24),
        (uint8_t)min(255, (int)alb.spineRgb[2] + 24)
    );
    uint16_t vinylSlotCol = swap565(18, 18, 22);

    // Optional black vinyl disc peeking slightly out the right edge as the record is pulled up!
    if (vinylPeekRight > 0.02f) {
        float discR = size * 0.44f;
        float discCx = cx + botW * 0.42f + vinylPeekRight * size * 0.24f;
        float discCy = (yTop + yBot) * 0.5f;
        uint16_t vBlk = swap565(22, 24, 30);
        uint16_t vGrv = swap565(46, 50, 62);
        int dy0 = max(14, (int)floorf(discCy - discR));
        int dy1 = min(clipMaxY, (int)ceilf(discCy + discR));
        for (int py = dy0; py <= dy1; ++py) {
            float fy = (float)py - discCy;
            float span = sqrtf(fmaxf(0.0f, discR * discR - fy * fy));
            int px0 = max((int)roundf(cx), (int)floorf(discCx - span));
            int px1 = min(LCD_W - 1, (int)ceilf(discCx + span));
            for (int px = px0; px <= px1; ++px) {
                float r2 = ((float)px - discCx) * ((float)px - discCx) + fy * fy;
                bool groove = (r2 > discR * discR * 0.52f && r2 < discR * discR * 0.62f);
                drawCratePixel(fb, px, py, groove ? vGrv : vBlk, alpha);
            }
        }
    }

    // 3px cardboard sleeve top edge (outer rim + black vinyl opening slit + inner rim)
    int topHalf = (int)roundf(topW * 0.5f);
    int tx0 = (int)roundf(cx) - topHalf;
    int tx1 = (int)roundf(cx) + topHalf;
    if (yTop - 3 <= clipMaxY) drawCrateHLine(fb, tx0, tx1, yTop - 3, outlineCol, alpha);
    if (yTop - 2 <= clipMaxY) drawCrateHLine(fb, tx0, tx1, yTop - 2, shadeSwapped565(rimLight, sh255), alpha);
    if (yTop - 1 <= clipMaxY) {
        drawCrateHLine(fb, tx0, tx1, yTop - 1, shadeSwapped565(rimMid, sh255), alpha);
        // Dark slit along middle 76% of top edge showing the black vinyl tucked inside the sleeve!
        drawCrateHLine(fb, tx0 + max(2, topHalf / 4), tx1 - max(2, topHalf / 4), yTop - 1, vinylSlotCol, alpha);
    }

    // Scanline trapezoid texture mapping of 36x36 album cover
    int startY = max(14, yTop);
    int endY = min(clipMaxY, yBot);
    const uint16_t* cov = alb.cover.data;
    if (!cov) return;
    for (int py = startY; py <= endY; ++py) {
        float v = (float)(py - yTop) / (float)drawH;
        float rowW = lerpf(topW, botW, v);
        int x0 = (int)roundf(cx - rowW * 0.5f);
        int x1 = (int)roundf(cx + rowW * 0.5f);
        int span = max(1, x1 - x0);
        int sy = min(35, max(0, (int)(v * 35.99f)));
        const uint16_t* srcRow = cov + sy * 36;

        // Subtle ambient shadow toward bottom of crate
        uint8_t rowSh = (uint8_t)max(28, (int)(sh255 * (1.0f - v * 0.14f)));

        int cx0 = max(0, x0);
        int cx1 = min(LCD_W - 1, x1);
        uint16_t* dstRow = fb + py * LCD_W;
        for (int px = cx0; px <= cx1; ++px) {
            if (px == x0 || px == x1 || py == yBot) {
                dstRow[px] = (alpha >= 250) ? outlineCol : blendSwapped565(dstRow[px], outlineCol, alpha);
                continue;
            }
            int sx = min(35, max(0, ((px - x0) * 36) / span));
            uint16_t c = srcRow[sx];
            if (c == 0) c = rimMid;
            uint16_t shaded = shadeSwapped565(c, rowSh);
            dstRow[px] = (alpha >= 250) ? shaded : blendSwapped565(dstRow[px], shaded, alpha);
        }
    }
}

static float cyclicDist(int i, float pos, int n) {
    if (n <= 1) return 0.0f;
    float p = fmodf(pos, (float)n);
    if (p < 0.0f) p += (float)n;
    float d = (float)i - p;
    if (d > n * 0.5f) d -= (float)n;
    if (d < -n * 0.5f) d += (float)n;
    return d;
}

struct ShelfPose {
    int idx;
    float dist, absD, focus, smoothFocus, pull, scale, yaw, cx, cy, shade;
};

// Fixed-capacity pose list: the render loop sorts shelf poses every frame, so keep it off the heap
struct ShelfPoseList {
    ShelfPose items[AlbumLibrary::MAX_ALBUMS];
    int n = 0;
    void push_back(const ShelfPose& p) { if (n < AlbumLibrary::MAX_ALBUMS) items[n++] = p; }
    ShelfPose* begin() { return items; }
    ShelfPose* end() { return items + n; }
};

static ShelfPose computeShelfPoseAt(int i, float refScroll, uint32_t nowMs, float t) {
    int n = (int)library.albums.size();
    ShelfPose p;
    p.idx = i;
    p.dist = cyclicDist(i, refScroll, n);
    p.absD = fabsf(p.dist);
    p.focus = clamp01f(1.0f - p.absD);
    p.smoothFocus = easeInOutCubic(p.focus);
    p.pull = discPulls[i];
    // Larger hero centerpiece (1.92x) framed by smaller side sleeves (0.86x)
    p.scale = lerpf(0.86f, 1.92f, p.smoothFocus);

    float breath = sinf(nowMs * 0.0018f) * 0.012f * p.focus * (1.0f - clamp01f(t * 4.0f));
    p.yaw = tanhf(p.dist * 1.15f) * 0.09f +
            (HERO_SHELF_YAW + breath) * p.smoothFocus +
            userYawOffset * p.smoothFocus * (1.0f - t);

    p.cx = LCD_W * 0.5f + p.dist * 98.0f - p.pull * 14.0f * p.smoothFocus;
    p.cy = 60.0f + (1.0f - p.smoothFocus) * 8.0f +
           sinf(nowMs * 0.0024f + i * 0.6f) * 0.9f * p.smoothFocus * (1.0f - clamp01f(t * 3.0f));
    p.shade = 0.46f + p.smoothFocus * 0.54f;
    return p;
}

static ShelfPose computeShelfPose(int i, uint32_t nowMs, float t) {
    return computeShelfPoseAt(i, scrollPos, nowMs, t);
}

// ============================================================================
// Cover Flow album picker (rasteriser lives in cover_flow.h)
// ============================================================================
static bool coverFlowMode = true;  // C toggles Cover Flow <-> classic 3D shelf (persisted)
static uint32_t bootInitMs = 0, bootSdMs = 0, bootModelsMs = 0, bootScanMs = 0, bootTotalMs = 0; // boot timing
static uint32_t bootPreMs = 0, bootM5Ms = 0, bootSpkMs = 0, bootSplashMs = 0;  // what "init" is made of

// Also on page 2 of the Esc help menu. millis() starts when the app does, so the ROM /
// second-stage bootloader time before that is not included.
static void printBootTiming() {
    Serial.printf("[boot] init %lu ms (pre %lu, m5 %lu, speaker %lu, splash %lu), sd mount %lu ms, models %lu ms, "
                  "library scan %lu ms, total %lu ms, albums %d\n",
                  (unsigned long)bootInitMs, (unsigned long)bootPreMs, (unsigned long)bootM5Ms,
                  (unsigned long)bootSpkMs, (unsigned long)bootSplashMs, (unsigned long)bootSdMs,
                  (unsigned long)bootModelsMs, (unsigned long)bootScanMs, (unsigned long)bootTotalMs,
                  (int)library.albums.size());
}

static FlowPose flowPoseAt(int i, float refScroll) {
    return flowPoseFromDist(i, cyclicDist(i, refScroll, (int)library.albums.size()));
}

static void drawFlowCover(uint16_t* fb, int albIdx, const FlowPose& pose,
                          float ox, float oy, float zAdd, uint8_t alpha, float tiltScale = 1.0f) {
    const AlbumInfo& alb = library.albums[albIdx];
    FlowCoverArt art;
    art.tex = alb.cover.data;
    art.tw = alb.cover.w;
    art.th = alb.cover.h;
    art.spineCol = swap565(alb.spineRgb[0], alb.spineRgb[1], alb.spineRgb[2]);
    drawFlowCover(fb, art, pose, ox, oy, zAdd, alpha, tiltScale);
}

struct FlowVinyl {
    bool show = false;
    float x = 0, y = 0, yaw = 0, pitch = 1.0f, scale = 1.0f, zStep = 1.25f;
};

// Whole cover-flow row, back to front. selIdx (if >= 0) retreats into depth on Enter.
static void drawFlowScene(uint16_t* fb, float refScroll, int selIdx, float alphaF,
                          float sideSpread, float sideAlphaF, float retreatP,
                          int skipIdx, const FlowVinyl& vinyl) {
    // Each album can appear twice: itself, plus its wrapped-around copy (see FLOW_WRAP_D)
    static constexpr int MAX_POSES = AlbumLibrary::MAX_ALBUMS * 2;
    FlowPose poses[MAX_POSES];
    int n = 0;
    const int nAlb = (int)library.albums.size();
    for (int i = 0; i < nAlb; ++i) {
        if (i == skipIdx) continue;
        FlowPose p = flowPoseAt(i, refScroll);
        if (p.absD < FLOW_VIEW_D && n < MAX_POSES) poses[n++] = p;
        // The row is a loop. With few albums the far end of the loop is still on screen, so
        // also draw the wrapped copy: a cover leaving one edge slides out while its copy
        // slides in at the other edge, instead of popping across.
        if (nAlb >= FLOW_WRAP_MIN_N && i != selIdx) {
            float dw = p.d - p.s * (float)nAlb;
            float aw = fabsf(dw);
            if (aw > FLOW_WRAP_D && aw < FLOW_VIEW_D && n < MAX_POSES) poses[n++] = flowPoseFromDist(i, dw);
        }
    }
    std::sort(poses, poses + n, [](const FlowPose& a, const FlowPose& b) { return a.absD > b.absD; });
    for (int k = 0; k < n; ++k) {
        const FlowPose& p = poses[k];
        if (p.idx == selIdx) {
            if (vinyl.show) {
                stacker.setDynamicAlbumColors(library.albums[p.idx].labelRgb, library.albums[p.idx].spineRgb);
                stacker.blitIndexed(fb, stacker.vinylEdge, vinyl.x, vinyl.y, vinyl.yaw, vinyl.pitch, vinyl.scale, 219, 255);
                stacker.blitIndexed(fb, stacker.vinylTop, vinyl.x, vinyl.y - vinyl.zStep * 0.95f, vinyl.yaw, vinyl.pitch, vinyl.scale, 255, 255);
            }
            drawFlowCover(fb, p.idx, p, 0.0f, -retreatP * 4.0f, retreatP * 1.07f,
                          (uint8_t)(clamp01f(alphaF * (1.0f - retreatP)) * 255.0f));
        } else {
            float a = alphaF * sideAlphaF;
            if (a <= 0.02f) continue;
            drawFlowCover(fb, p.idx, p, p.s * sideSpread, 0.0f, 0.0f, (uint8_t)(clamp01f(a) * 255.0f));
        }
    }
}

static void finishRandomDrawImmediate() {
    if (!drawActive) return;
    drawActive = false;
    drawT = 0.0f;
    targetScroll = drawChosenIdx;
    scrollPos = (float)drawChosenIdx;
    scrollVel = 0.0f;
}

static void startRandomDraw(uint32_t nowMs) {
    (void)nowMs;
    int nAlb = (int)library.albums.size();
    if (nAlb <= 1) return;

    int curIdx = drawActive ? drawChosenIdx : wrapMod(targetScroll, nAlb);
    int randOff = 1 + (int)(esp_random() % (uint32_t)(nAlb - 1));
    int chosen = (curIdx + randOff) % nAlb;

    // Populate the 6 upright vinyl sleeves inside the wooden crate:
    // s=5 (frontmost) = current album; s=4,3,2 = other albums flipped forward;
    // s=1 = CHOSEN random album; s=0 = backing album behind it!
    drawCrateIdx[5] = curIdx;
    drawCrateIdx[1] = chosen;

    // Gather shuffled pool of other albums (avoiding chosen so chosen only appears at s=1!)
    int others[AlbumLibrary::MAX_ALBUMS];
    int oCount = 0;
    for (int i = 0; i < nAlb; ++i) {
        if (i != chosen && i != curIdx) others[oCount++] = i;
    }
    for (int i = oCount - 1; i > 0; --i) {
        int j = (int)(esp_random() % (uint32_t)(i + 1));
        std::swap(others[i], others[j]);
    }

    int fillSlots[4] = {4, 3, 2, 0};
    for (int k = 0; k < 4; ++k) {
        if (oCount > 0) {
            drawCrateIdx[fillSlots[k]] = others[k % oCount];
        } else {
            // Only 2 albums total in library
            drawCrateIdx[fillSlots[k]] = (k % 2 == 0) ? curIdx : chosen;
        }
    }

    drawChosenIdx = chosen;
    drawT = 0.0f;
    drawActive = true;
    drawRevealDone = false;
    drawPoppedDone = false;
    savedTrackIdx = -1; // Fresh shuffle when entering randomly drawn album
    userYawOffset = 0.0f;
}

static void buildPlayOrder(int trackCount, int keepTrackIdx = -1) {
    playOrder.clear();
    if (trackCount <= 0) return;
    playOrder.reserve(trackCount);
    for (int i = 0; i < trackCount; ++i) playOrder.push_back(i);

    if (shuffleMode && trackCount > 1) {
        // Fisher-Yates shuffle using ESP32-S3 hardware TRNG
        for (int i = trackCount - 1; i > 0; --i) {
            int j = (int)(esp_random() % (uint32_t)(i + 1));
            std::swap(playOrder[i], playOrder[j]);
        }
        // If toggling mode mid-track, keep currently playing track at pos 0
        if (keepTrackIdx >= 0) {
            for (int i = 0; i < trackCount; ++i) {
                if (playOrder[i] == keepTrackIdx) {
                    std::swap(playOrder[0], playOrder[i]);
                    break;
                }
            }
            currentQueuePos = 0;
        }
    } else if (keepTrackIdx >= 0) {
        currentQueuePos = wrapMod(keepTrackIdx, trackCount);
    }
}

static int getTrackIdxAtQueuePos(int qPos, int trackCount) {
    if (trackCount <= 0) return 0;
    // Never rebuild here: this is also called while browsing other albums, and rebuilding
    // would throw away the shuffle round of the album that is actually playing.
    if ((int)playOrder.size() != trackCount) return wrapMod(qPos, trackCount);
    return playOrder[wrapMod(qPos, trackCount)];
}

// ---------------------------------------------------------------------------
// Shuffle "bag": every track of an album plays exactly once per round. The round
// survives leaving/re-entering the album and reboots (NVS), and a new round never
// opens with the tracks that just closed the previous one.
// ---------------------------------------------------------------------------
static int queueAlbumIdx = -1;  // album whose playOrder is live in RAM

static String albumKey(const AlbumInfo& a) {
    return a.dirPath.length() ? a.dirPath : a.title;
}

static void saveQueue(const AlbumInfo& a) {
    if (library.demoMode || playOrder.empty()) return;
    uint8_t buf[AlbumLibrary::MAX_TRACKS];
    int n = min((int)playOrder.size(), AlbumLibrary::MAX_TRACKS);
    for (int i = 0; i < n; ++i) buf[i] = (uint8_t)playOrder[i];
    prefs.putString("qalb", albumKey(a));
    prefs.putBytes("qord", buf, n);
    prefs.putBool("qshf", shuffleMode);
    prefs.putInt("qpos", currentQueuePos);
}

// Resume the album's current round (RAM first, then NVS). Returns false if there is none.
static bool restoreQueue(int albIdx) {
    const AlbumInfo& a = library.albums[albIdx];
    int tc = (int)a.tracks.size();
    if (tc <= 0) return false;
    if (queueAlbumIdx == albIdx && (int)playOrder.size() == tc) {
        currentQueuePos = wrapMod(currentQueuePos, tc);
        return true;
    }
    if (library.demoMode || tc > AlbumLibrary::MAX_TRACKS) return false;
    if (prefs.getString("qalb", "") != albumKey(a)) return false;
    if (prefs.getBool("qshf", !shuffleMode) != shuffleMode) return false;
    if ((int)prefs.getBytesLength("qord") != tc) return false;
    uint8_t buf[AlbumLibrary::MAX_TRACKS];
    prefs.getBytes("qord", buf, tc);
    bool seen[AlbumLibrary::MAX_TRACKS] = {false};
    for (int i = 0; i < tc; ++i) {
        if (buf[i] >= tc || seen[buf[i]]) return false;  // stale / corrupt -> start fresh
        seen[buf[i]] = true;
    }
    playOrder.assign(buf, buf + tc);
    currentQueuePos = constrain(prefs.getInt("qpos", 0), 0, tc - 1);
    queueAlbumIdx = albIdx;
    return true;
}

// Round finished: deal a fresh shuffle, keeping the last few tracks of the old round
// out of the first few slots so nothing repeats back-to-back across the boundary.
static void startNextShuffleRound(int tc) {
    std::vector<int> prev = playOrder;
    buildPlayOrder(tc);
    int k = min(3, tc / 2);
    if (k <= 0 || (int)prev.size() != tc) return;
    auto recent = [&](int trk) {
        for (int i = tc - k; i < tc; ++i)
            if (prev[i] == trk) return true;
        return false;
    };
    for (int pos = 0; pos < k; ++pos) {
        if (!recent(playOrder[pos])) continue;
        int span = tc - k;
        int start = (int)(esp_random() % (uint32_t)span);
        for (int m = 0; m < span; ++m) {
            int q = k + (start + m) % span;
            if (!recent(playOrder[q])) {
                std::swap(playOrder[pos], playOrder[q]);
                break;
            }
        }
    }
}

static void startCurrentTrack() {
    int selIdx = wrapMod(targetScroll, (int)library.albums.size());
    const AlbumInfo& alb = library.albums[selIdx];
    if (alb.tracks.empty()) return;
    int tc = (int)alb.tracks.size();
    if ((int)playOrder.size() != tc) buildPlayOrder(tc);
    currentQueuePos = wrapMod(currentQueuePos, tc);
    int realTrackIdx = playOrder[currentQueuePos];
    demoTrackTime = 0.0f;
    if (!library.demoMode) {
        // Durations are no longer read for every track at boot: read this one now
        AlbumLibrary::ensureDuration(library.albums[selIdx].tracks[realTrackIdx]);
        const TrackInfo& tr = alb.tracks[realTrackIdx];
        audio.playFile(tr.path, tr.format);
        // Remember last played album & track in NVS
        prefs.putString("alb", alb.dirPath.length() ? alb.dirPath : alb.title);
        prefs.putString("trk", tr.path.length() ? tr.path : tr.title);
        prefs.putBool("play", true);
        prefs.putInt("qpos", currentQueuePos);
        savedAlbumIdx = selIdx;
        savedTrackIdx = realTrackIdx;
    }
    audioStartedForSession = true;
}

static void formatTimeStr(uint32_t sec, char* out, size_t len) {
    uint32_t m = sec / 60;
    uint32_t s = sec % 60;
    snprintf(out, len, "%02lu:%02lu", (unsigned long)m, (unsigned long)s);
}

static void drawDarkOverlayRect(uint16_t* fb, int x, int y, int w, int h, uint8_t keep255) {
    int x0 = max(0, x), x1 = min(LCD_W - 1, x + w - 1);
    int y0 = max(0, y), y1 = min(LCD_H - 1, y + h - 1);
    for (int py = y0; py <= y1; ++py) {
        uint16_t* row = fb + py * LCD_W;
        for (int px = x0; px <= x1; ++px) {
            row[px] = shadeSwapped565(row[px], keep255);
        }
    }
}

static void handleInput() {
    M5Cardputer.update();

    // Continuous hold detection for DJ Scratch keys in Player mode (runs every frame!)
    if (!screenSleeping && targetMode == MODE_PLAYER && transT > 0.82f && wantPlaying) {
        bool holdJ = M5Cardputer.Keyboard.isKeyPressed('j') || M5Cardputer.Keyboard.isKeyPressed('J');
        bool holdK = M5Cardputer.Keyboard.isKeyPressed('k') || M5Cardputer.Keyboard.isKeyPressed('K');
        bool holdL = M5Cardputer.Keyboard.isKeyPressed('l') || M5Cardputer.Keyboard.isKeyPressed('L');
        bool holdH = M5Cardputer.Keyboard.isKeyPressed('h') || M5Cardputer.Keyboard.isKeyPressed('H');

        if (holdJ) {
            if (djMode != DJ_BABY) djPhase = 0.0f;
            djMode = DJ_BABY;
        } else if (holdK) {
            if (djMode != DJ_CHIRP) djPhase = 0.0f;
            djMode = DJ_CHIRP;
        } else if (holdL) {
            djMode = DJ_BRAKE;
        } else if (holdH) {
            djMode = DJ_GYRO;
        } else if (djMode != DJ_NONE && djMode != DJ_RECOVER) {
            // Released scratch key -> smooth turntable motor spin-up recovery!
            djMode = DJ_RECOVER;
        }
    } else if (djMode != DJ_NONE) {
        djMode = DJ_NONE;
        djVel = 1.0f;
        audio.scratchActive = false;
        audio.scratchVel = 1.0f;
        audio.scratchGain = 1.0f;
    }

    if (M5Cardputer.BtnA.wasPressed()) {
        if (screenSleeping) {
            wakeDisplayAndCpu(millis());
            return;
        }
        lastActivityMs = millis();
        setCpuLowPower(false);
        setDisplayBright(BRIGHT_NORMAL);
    }

    if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) return;

    uint32_t pressNow = millis();
    if (screenSleeping) {
        wakeDisplayAndCpu(pressNow);
        return;
    }
    lastActivityMs = pressNow;
    frameDirty = true;
    setCpuLowPower(false);
    setDisplayBright(BRIGHT_NORMAL);

    auto ks = M5Cardputer.Keyboard.keysState();
    int nAlb = (int)library.albums.size();
    int selIdx = wrapMod(targetScroll, nAlb);
    const AlbumInfo& alb = library.albums[selIdx];
#ifdef VINYL_SERIAL_DEBUG
    {
        Serial.printf("[key] word=");
        for (auto c : ks.word) Serial.printf("%02x ", (unsigned)(uint8_t)c);
        Serial.printf("del=%d enter=%d fn=%d shift=%d ctrl=%d opt=%d tab=%d | mode=%d menu=%d transT=%.2f\n",
                      (int)ks.del, (int)ks.enter, (int)ks.fn, (int)ks.shift, (int)ks.ctrl, (int)ks.opt,
                      (int)ks.tab, (int)targetMode, (int)menuOpen, transT);
    }
#endif

    bool leftPressed = false, rightPressed = false, upPressed = false, downPressed = false;
    bool enterPressed = ks.enter;
    bool escPressed = ks.del;
    bool spacePressed = false;
    bool randomPressed = false;

    for (auto c : ks.word) {
        if (c == ',' || c == 'a' || c == 'A') leftPressed = true;
        else if (c == '/' || c == 'd' || c == 'D') rightPressed = true;
        else if (c == ';' || c == 'w' || c == 'W') upPressed = true;
        else if (c == '.' || c == 's' || c == 'S') downPressed = true;
        else if (c == ' ') spacePressed = true;
        else if (c == '`' || c == 27) escPressed = true;
        else if (c == 'v' || c == 'V') {
            viz.nextMode();
            vizToastTimer = 1.4f;
        } else if (c == 'm' || c == 'M') {
            int tc = (int)alb.tracks.size();
            int curReal = getTrackIdxAtQueuePos(currentQueuePos, tc);
            shuffleMode = !shuffleMode;
            buildPlayOrder(tc, curReal);
            queueAlbumIdx = selIdx;
            saveQueue(alb);
            modeToastTimer = 1.4f;
        } else if (c == '=' || c == '+' || c == '-' || c == '_') {
            int dir = (c == '=' || c == '+') ? 1 : -1;
            uint32_t now = millis();
            uint32_t dtPress = now - volLastChangeMs;
            int step = 2; // Slow tap or direction change: fine 2% step
            if (volLastDir == dir && volLastChangeMs > 0) {
                if (dtPress < 280) step = 10;      // Fast tap: 10% jump
                else if (dtPress < 650) step = 5;  // Medium tap: 5% step
            }
            volumePct = constrain(volumePct + dir * step, 0, 100);
            audio.setVolume((uint8_t)(volumePct * 255 / 100));
            volToastTimer = 1.4f;
            volDirty = true;
            volLastChangeMs = now;
            volLastDir = dir;
        } else if (c == 'q' || c == 'Q') {
            userYawOffset -= 0.22f;
        } else if (c == 'e' || c == 'E') {
            userYawOffset += 0.22f;
        } else if (c == 'r' || c == 'R') {
            randomPressed = true;
        } else if ((c == 'c' || c == 'C') && targetMode == MODE_SHELF && !menuOpen) {
            coverFlowMode = !coverFlowMode;
            prefs.putBool("flow", coverFlowMode);
            flowToastTimer = 1.4f;
        } else if (c == 'b' || c == 'B') {
            screenSleeping = true;
            setDisplayBright(0);
            M5Cardputer.Display.sleep();
            return;
        }
    }

    if (targetMode == MODE_SHELF) {
        if (menuOpen) {
            if (escPressed || enterPressed || spacePressed) {
                menuOpen = false;
            } else if (leftPressed || rightPressed || upPressed || downPressed) {
                menuPage = 1 - menuPage;
            }
            return;
        }
        if (escPressed) {
            finishRandomDrawImmediate();
            menuOpen = true;
            menuPage = 0;
        } else if (randomPressed && nAlb > 1) {
            startRandomDraw(millis());
        } else if (leftPressed && nAlb > 1) {
            finishRandomDrawImmediate();
            targetScroll -= 1;
        } else if (rightPressed && nAlb > 1) {
            finishRandomDrawImmediate();
            targetScroll += 1;
        } else if (enterPressed || spacePressed) {
            finishRandomDrawImmediate();
            selIdx = wrapMod(targetScroll, nAlb);
            const AlbumInfo& playAlb = library.albums[selIdx];
            targetMode = MODE_PLAYER;
            if (!restoreQueue(selIdx)) {
                currentQueuePos = 0;
                // No round in progress: start from the remembered track once (if any)
                int keepTrk = (selIdx == savedAlbumIdx && savedTrackIdx >= 0 && savedTrackIdx < (int)playAlb.tracks.size())
                                  ? savedTrackIdx
                                  : -1;
                buildPlayOrder((int)playAlb.tracks.size(), keepTrk);
                queueAlbumIdx = selIdx;
                saveQueue(playAlb);
            }
            savedTrackIdx = -1;
            wantPlaying = true;
            audioStartedForSession = false;
            userYawOffset = 0.0f;
        }
    } else {
        if (randomPressed) {
            userYawOffset = 0.0f;
        }
        if (escPressed) {
            targetMode = MODE_SHELF;
            userYawOffset = 0.0f;
            audio.stop();
            audioStartedForSession = false;
            if (!library.demoMode) {
                prefs.putString("alb", alb.dirPath.length() ? alb.dirPath : alb.title);
                prefs.putBool("play", false);
            }
        } else if (spacePressed || enterPressed) {
            wantPlaying = !wantPlaying;
            if (!library.demoMode) {
                if (wantPlaying) audio.resume();
                else audio.pause();
            }
        } else if (upPressed && !alb.tracks.empty()) {
            currentQueuePos = wrapMod(currentQueuePos - 1, (int)alb.tracks.size());
            wantPlaying = true;
            startCurrentTrack();
        } else if (downPressed && !alb.tracks.empty()) {
            int tcN = (int)alb.tracks.size();
            if (shuffleMode && currentQueuePos + 1 >= tcN) {
                startNextShuffleRound(tcN);
                saveQueue(alb);
            }
            currentQueuePos = wrapMod(currentQueuePos + 1, tcN);
            wantPlaying = true;
            startCurrentTrack();
        } else if (leftPressed) {
            userYawOffset -= 0.25f;
        } else if (rightPressed) {
            userYawOffset += 0.25f;
        }
    }
}

static void renderFrame(uint32_t nowMs) {
    uint16_t* fb = (uint16_t*)canvas.getBuffer();
    int nAlb = (int)library.albums.size();
    int selIdx = wrapMod(targetScroll, nAlb);
    const AlbumInfo& alb = library.albums[selIdx];
    int tc = (int)alb.tracks.size();
    int curTrackIdx = getTrackIdxAtQueuePos(currentQueuePos, tc);
    const TrackInfo& tr = alb.tracks[curTrackIdx];

    const float t = transT;
    const float shelfPitch = 0.74f;
    const float deckPitch = PITCH;
    const float zStep = 1.25f;
    const float shelfZStep = 1.48f;

    // 1) Background gradient
    SpriteStacker::fillBgGradient(fb, curBgTop, curBgBot);

    const bool flowMode = coverFlowMode;

    // Subtle studio floor grid on shelf (classic shelf only)
    if (t < 0.7f && !flowMode) {
        float gf = 1.0f - clamp01f(t / 0.7f);
        uint16_t gridCol = swap565(
            (uint8_t)min(255, (int)(curBgBot[0] + 18 * gf)),
            (uint8_t)min(255, (int)(curBgBot[1] + 18 * gf)),
            (uint8_t)min(255, (int)(curBgBot[2] + 24 * gf))
        );
        for (int y = 76; y < LCD_H; y += 12) {
            uint16_t* row = fb + y * LCD_W;
            for (int x = 0; x < LCD_W; x += 2) row[x] = gridCol;
        }
    }

    // Shared Hero Vinyl continuous coordinates (Shelf -> Air Arc -> Platter)
    ShelfPose selPose = computeShelfPose(selIdx, nowMs, t);
    float extraPull = easeOutCubic(clamp01f(t / 0.24f)) * 14.0f;
    float vinylStartDist = (selPose.pull * 20.0f + extraPull) * selPose.scale;
    float vinylStartX = selPose.cx + cosf(selPose.yaw) * vinylStartDist;
    float vinylStartY = selPose.cy - shelfZStep * 1.5f + sinf(selPose.yaw) * vinylStartDist * shelfPitch;
    float vinylStartScale = selPose.scale * 0.94f;
    float vinylStartPitch = shelfPitch;
    float vinylStartYaw = selPose.yaw;
    if (flowMode) {
        // Cover Flow: the disc slides out of the front-facing centre cover (pitch 1 = facing viewer)
        FlowPose fp = flowPoseAt(selIdx, scrollPos);
        float coverPx = FLOW_F / fp.z;
        // Slide the record fully clear of its sleeve before it lifts off, so it never has to jump
        // from behind the cover to in front of it mid-flight.
        float pullPx = easeInOutCubic(clamp01f(t / 0.22f)) * coverPx * 0.98f;
        vinylStartX = LCD_W * 0.5f + FLOW_F * fp.x / fp.z + pullPx;
        vinylStartY = FLOW_CY + zStep * 0.95f;
        vinylStartScale = coverPx * 0.9f / 34.0f;
        vinylStartPitch = 1.0f;
        vinylStartYaw = 0.0f;
    }

    // Turntable cabinet entrance (t = 0.20 -> 0.66)
    float cabP = easeOutCubic(clamp01f((t - 0.20f) / 0.46f));
    float cabX = lerpf(-46.0f, 64.0f, cabP);
    float cabY = lerpf(118.0f, 89.0f, cabP);
    const float cabScale = 1.48f;
    float cabYaw = lerpf(HERO_DECK_YAW - 0.34f, HERO_DECK_YAW, cabP) + userYawOffset * t;
    float cosCab = cosf(cabYaw), sinCab = sinf(cabYaw);

    float plx = -6.0f * cabScale;
    float platterX = cabX + plx * cosCab;
    float platterY = cabY + plx * sinCab * deckPitch;

    float flyP = easeInOutCubic(clamp01f((t - 0.20f) / 0.44f));
    float vinylLiftPx = 0.0f;
    if (t > 0.16f && t < 0.82f) {
        if (t < 0.56f) vinylLiftPx = easeOutCubic(clamp01f((t - 0.16f) / 0.40f)) * 19.0f;
        else vinylLiftPx = (1.0f - easeInCubic(clamp01f((t - 0.56f) / 0.24f))) * 19.0f;
    }
    float vinylTargetY = platterY - 11.0f * zStep;
    float heroVinylX = lerpf(vinylStartX, platterX, flyP);
    float heroVinylY = lerpf(vinylStartY, vinylTargetY, flyP) - vinylLiftPx * (flowMode ? 0.5f : 1.0f);
    float heroVinylScale = lerpf(vinylStartScale, cabScale, flyP);
    float heroVinylPitch = lerpf(vinylStartPitch, deckPitch, flyP);
    float heroVinylYaw = lerpf(vinylStartYaw, cabYaw, flyP) + platterSpin;
    bool vinylClearedSleeve = (t >= 0.22f);

    // A) Shelf Albums (Normal continuous shelf OR Snug Walnut Crate-Digging Blind Draw!)
    if (t < 0.52f && drawActive) {
        float enterP    = easeOutCubic(clamp01f(drawT / 0.14f));
        float pullP     = easeInOutCubic(clamp01f((drawT - 0.62f) / 0.16f));
        float settleP   = easeInOutCubic(clamp01f((drawT - 0.78f) / 0.22f));
        // Cover Flow: clear the crate out quickly so it doesn't linger under the settling cover
        float crateOutP = flowMode ? easeOutCubic(clamp01f((drawT - 0.78f) / 0.12f))
                                   : easeInCubic(clamp01f((drawT - 0.78f) / 0.15f));

        // 1) Old shelf smoothly parts & fades out during crate entry (0.00 -> 0.14)
        if (drawT < 0.14f && flowMode) {
            drawFlowScene(fb, scrollPos, -1, 1.0f - enterP, enterP * 32.0f, 1.0f, 0.0f, -1, FlowVinyl());
        } else if (drawT < 0.14f) {
            float oldA = 1.0f - enterP;
            if (oldA > 0.02f) {
                ShelfPoseList poses;
                for (int i = 0; i < nAlb; ++i) poses.push_back(computeShelfPose(i, nowMs, 0.0f));
                std::sort(poses.begin(), poses.end(),
                          [](const ShelfPose& a, const ShelfPose& b) { return a.absD > b.absD; });
                for (const ShelfPose& p : poses) {
                    if (p.absD > 2.2f) continue;
                    const AlbumInfo& curA = library.albums[p.idx];
                    stacker.setDynamicAlbumColors(curA.labelRgb, curA.spineRgb);
                    uint8_t a = (uint8_t)(oldA * clamp01f((2.15f - p.absD) / 0.55f) * 255.0f);
                    if (a <= 5) continue;
                    float sidePush = (p.idx == selIdx) ? 0.0f : (p.dist >= 0.0f ? 1.0f : -1.0f) * enterP * 32.0f;
                    float dy = (p.idx == selIdx) ? enterP * 10.0f : 0.0f;
                    float sc = (p.idx == selIdx) ? lerpf(p.scale, 1.24f, enterP) : p.scale;
                    float yaw = p.yaw * (1.0f - enterP);
                    float pit = lerpf(shelfPitch, 0.92f, enterP);
                    stacker.blitIndexed(fb, stacker.sleeveBottom, p.cx + sidePush, p.cy + dy, yaw, pit, sc, (uint8_t)(p.shade * 199), a);
                    stacker.blitIndexed(fb, stacker.sleeveMid, p.cx + sidePush, p.cy + dy - shelfZStep, yaw, pit, sc, (uint8_t)(p.shade * 219), a);
                    stacker.blitIndexed(fb, stacker.sleeveMid, p.cx + sidePush, p.cy + dy - shelfZStep * 2.0f, yaw, pit, sc, (uint8_t)(p.shade * 237), a);
                    stacker.blitRgb565(fb, curA.cover, p.cx + sidePush, p.cy + dy - shelfZStep * 3.0f, yaw, pit, sc, (uint8_t)(p.shade * 255), a);
                }
            }
        }

        // 2) Snug compact walnut wooden record crate & upright sleeves inside
        float crateYOff = CRATE_DROP + (1.0f - enterP) * 32.0f + pullP * 5.0f + crateOutP * 40.0f;
        float crateAlphaF = enterP * (1.0f - crateOutP);
        uint8_t crateA = (uint8_t)(crateAlphaF * 255.0f);
        int frontWallTopY = (int)roundf(68.0f + crateYOff);

        if (crateA > 5) {
            drawWoodenCrateBack(fb, crateYOff, crateA);

            static const float kBaseBotY[CRATE_SLOTS] = {75.0f, 77.5f, 80.0f, 82.5f, 85.0f, 87.5f};
            static const float kBaseSize[CRATE_SLOTS] = {39.0f, 40.0f, 41.0f, 42.0f, 43.0f, 44.0f};
            static const float kRestTilt[CRATE_SLOTS] = {-21.0f, -19.0f, -18.0f, -17.0f, -16.0f, -15.0f};
            static const float kSlotOffX[CRATE_SLOTS] = {-1.0f, 0.0f, 1.0f, -0.8f, 0.7f, -0.5f};
            static const float kFlipStart[CRATE_SLOTS] = {2.0f, 2.0f, 0.43f, 0.32f, 0.22f, 0.14f};
            static const float kFlipEnd[CRATE_SLOTS]   = {2.0f, 2.0f, 0.57f, 0.44f, 0.33f, 0.24f};

            auto drawCrateSleeve = [&](int s) {
                const AlbumInfo& sAlb = library.albums[drawCrateIdx[s]];
                float cx = 120.0f + kSlotOffX[s];
                float botY = kBaseBotY[s] + crateYOff;
                float sz = kBaseSize[s];
                float tilt = kRestTilt[s];
                float shade = 0.68f + ((float)s / (float)(CRATE_SLOTS - 1)) * 0.28f;

                if (s >= 2) {
                    float fp = easeInOutCubic(clamp01f((drawT - kFlipStart[s]) / (kFlipEnd[s] - kFlipStart[s])));
                    if (fp > 0.0f) {
                        float targetFwdTilt = 56.0f + (float)(5 - s) * 1.8f;
                        tilt = lerpf(kRestTilt[s], targetFwdTilt, fp);
                        botY -= sinf(fp * 3.14159265f) * 4.0f;
                        shade = (fp < 0.45f) ? lerpf(0.92f, 1.0f, fp / 0.45f) : lerpf(1.0f, 0.64f, (fp - 0.45f) / 0.55f);
                    }
                } else if (s == 1) {
                    float revealBoost = easeOutCubic(clamp01f((drawT - 0.47f) / 0.13f));
                    float pinchP = easeOutCubic(clamp01f((drawT - 0.57f) / 0.06f));
                    tilt = lerpf(-19.0f, -4.0f, pinchP);
                    tilt = lerpf(tilt, 0.0f, pullP);
                    botY -= pinchP * 2.0f + pullP * 16.5f;
                    sz = lerpf(kBaseSize[1], 46.8f, pullP);
                    shade = lerpf(0.76f, 1.0f, revealBoost);
                }

                blitUprightSleeve(fb, sAlb, cx, botY, sz, tilt, shade, crateA, frontWallTopY, 0.0f);
            };

            drawCrateSleeve(0);
            if (drawT < 0.78f) drawCrateSleeve(1);
            for (int s = 2; s < CRATE_SLOTS; ++s) drawCrateSleeve(s);
            drawWoodenCrateFront(fb, crateYOff, crateA);
        }

        // 3) Seamless Single-Object 3D Hero Settle (ZERO cross-fade / ZERO double image!)
        if (drawT >= 0.78f && flowMode) {
            // Cover Flow hand-off: neighbours glide in, the lifted sleeve becomes the centre cover
            float sideIn = easeOutCubic(clamp01f(settleP / 0.8f));
            float k = 1.0f - settleP;
            drawFlowScene(fb, (float)drawChosenIdx, -1, 1.0f, (1.0f - sideIn) * 38.0f, sideIn, 0.0f, drawChosenIdx, FlowVinyl());
            FlowPose hp = flowPoseAt(drawChosenIdx, (float)drawChosenIdx);
            // The lifted sleeve is upright and square: ease the Apple-style lean in as it settles
            drawFlowCover(fb, drawChosenIdx, hp, 0.0f, (40.6f + CRATE_DROP - FLOW_CY) * k, (FLOW_F / 46.8f - hp.z) * k, 255, settleP);
        } else if (drawT >= 0.78f) {
            // 3a) Neighbor side sleeves glide smoothly inward from left & right edges behind hero
            float sideIn = easeOutCubic(clamp01f((settleP - 0.15f) / 0.85f));
            if (sideIn > 0.02f) {
                ShelfPoseList poses;
                for (int i = 0; i < nAlb; ++i) poses.push_back(computeShelfPoseAt(i, (float)drawChosenIdx, nowMs, 0.0f));
                std::sort(poses.begin(), poses.end(),
                          [](const ShelfPose& a, const ShelfPose& b) { return a.absD > b.absD; });

                for (const ShelfPose& pose : poses) {
                    if (pose.idx == drawChosenIdx || pose.absD > 2.2f) continue;
                    const AlbumInfo& curA = library.albums[pose.idx];
                    stacker.setDynamicAlbumColors(curA.labelRgb, curA.spineRgb);
                    float edgeFade = clamp01f((2.15f - pose.absD) / 0.55f);
                    float aF = sideIn * edgeFade;
                    uint8_t a = (uint8_t)(aF * 255.0f);
                    if (a <= 5) continue;

                    float dir = pose.dist >= 0.0f ? 1.0f : -1.0f;
                    float sx = pose.cx + dir * (1.0f - sideIn) * 38.0f;
                    float sy = pose.cy;
                    SpriteStacker::drawShadowEllipse(fb, sx, sy + 14.0f * pose.scale, 20.0f * pose.scale, 11.0f * pose.scale, (uint8_t)(62 * aF));
                    stacker.blitIndexed(fb, stacker.sleeveBottom, sx, sy, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 199), a);
                    stacker.blitIndexed(fb, stacker.sleeveMid, sx, sy - shelfZStep, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 219), a);
                    stacker.blitIndexed(fb, stacker.sleeveMid, sx, sy - shelfZStep * 2.0f, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 237), a);
                    stacker.blitRgb565(fb, curA.cover, sx, sy - shelfZStep * 3.0f, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 255), a);
                }
            }

            // 3b) THE SINGLE CHOSEN RECORD smoothly tilts from lifted upright pose -> 3D Hero Shelf pose!
            ShelfPose endPose = computeShelfPoseAt(drawChosenIdx, (float)drawChosenIdx, nowMs, 0.0f);
            const AlbumInfo& chosenA = library.albums[drawChosenIdx];
            stacker.setDynamicAlbumColors(chosenA.labelRgb, chosenA.spineRgb);

            float hx = lerpf(120.0f, endPose.cx, settleP);
            float hy = lerpf(45.0f + CRATE_DROP, endPose.cy, settleP);
            float hScale = lerpf(1.30f, endPose.scale, settleP);
            float hYaw = lerpf(0.0f, endPose.yaw, settleP);
            float hPitch = lerpf(0.96f, shelfPitch, settleP);
            float hZ = lerpf(0.35f, shelfZStep, settleP);

            if (settleP > 0.15f) {
                SpriteStacker::drawShadowEllipse(fb, hx + 8.0f * settleP, hy + 14.0f * hScale, 22.0f * hScale, 12.0f * hScale, (uint8_t)(92 * settleP));
            }
            stacker.blitIndexed(fb, stacker.sleeveBottom, hx, hy, hYaw, hPitch, hScale, 199, 255);
            stacker.blitIndexed(fb, stacker.sleeveMid, hx, hy - hZ, hYaw, hPitch, hScale, 219, 255);
            if (endPose.pull > 0.02f) {
                float vDist = endPose.pull * 20.0f * hScale;
                float vx = hx + cosf(hYaw) * vDist;
                float vy = hy - hZ * 1.5f + sinf(hYaw) * vDist * hPitch;
                float vScale = hScale * 0.94f;
                stacker.blitIndexed(fb, stacker.vinylEdge, vx, vy, hYaw + platterSpin, hPitch, vScale, 219, 255);
                stacker.blitIndexed(fb, stacker.vinylTop, vx, vy - hZ * 0.8f, hYaw + platterSpin, hPitch, vScale, 255, 255);
            }
            stacker.blitIndexed(fb, stacker.sleeveMid, hx, hy - hZ * 2.0f, hYaw, hPitch, hScale, 237, 255);
            stacker.blitRgb565(fb, chosenA.cover, hx, hy - hZ * 3.0f, hYaw, hPitch, hScale, 255, 255);
        }
    } else if (t < 0.52f && flowMode) {
        FlowVinyl fv;
        fv.show = !vinylClearedSleeve && t > 0.002f;
        fv.x = heroVinylX;
        fv.y = heroVinylY;
        fv.yaw = heroVinylYaw;
        fv.pitch = heroVinylPitch;
        fv.scale = heroVinylScale;
        fv.zStep = zStep;
        drawFlowScene(fb, scrollPos, selIdx, 1.0f,
                      easeInOutCubic(clamp01f(t / 0.34f)) * 90.0f,
                      1.0f - clamp01f(t / 0.28f),
                      easeInOutCubic(clamp01f((t - 0.16f) / 0.30f)),
                      -1, fv);
    } else if (t < 0.52f) {
        float sideSpread = easeInOutCubic(clamp01f(t / 0.34f)) * 78.0f;
        float sideAlpha = 1.0f - clamp01f(t / 0.28f);
        float sleeveRetreatP = easeInCubic(clamp01f((t - 0.18f) / 0.34f));
        float sleeveAlpha = 1.0f - sleeveRetreatP;

        ShelfPoseList poses;
        for (int i = 0; i < nAlb; ++i) poses.push_back(computeShelfPose(i, nowMs, t));
        std::sort(poses.begin(), poses.end(),
                  [](const ShelfPose& a, const ShelfPose& b) { return a.absD > b.absD; });

        for (const ShelfPose& pose : poses) {
            if (pose.absD > 2.2f) continue;
            const AlbumInfo& curA = library.albums[pose.idx];
            stacker.setDynamicAlbumColors(curA.labelRgb, curA.spineRgb);

            if (pose.idx != selIdx) {
                if (sideAlpha <= 0.02f) continue;
                float edgeFade = clamp01f((2.15f - pose.absD) / 0.55f);
                float aF = sideAlpha * edgeFade;
                uint8_t a = (uint8_t)(aF * 255.0f);
                if (a <= 5) continue;

                float dir = pose.dist >= 0.0f ? 1.0f : -1.0f;
                float sx = pose.cx + dir * sideSpread;
                float sy = pose.cy;

                SpriteStacker::drawShadowEllipse(fb, sx, sy + 14.0f * pose.scale, 20.0f * pose.scale, 11.0f * pose.scale, (uint8_t)(62 * aF));
                stacker.blitIndexed(fb, stacker.sleeveBottom, sx, sy, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 199), a);
                stacker.blitIndexed(fb, stacker.sleeveMid, sx, sy - shelfZStep, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 219), a);

                if (pose.pull > 0.02f) {
                    float vDist = pose.pull * 20.0f * pose.scale;
                    float vx = sx + cosf(pose.yaw) * vDist;
                    float vy = sy - shelfZStep * 1.5f + sinf(pose.yaw) * vDist * shelfPitch;
                    float vScale = pose.scale * 0.94f;
                    stacker.blitIndexed(fb, stacker.vinylEdge, vx, vy, pose.yaw + platterSpin, shelfPitch, vScale, (uint8_t)(pose.shade * 219), a);
                    stacker.blitIndexed(fb, stacker.vinylTop, vx, vy - shelfZStep * 0.8f, pose.yaw + platterSpin, shelfPitch, vScale, (uint8_t)(pose.shade * 255), a);
                }

                stacker.blitIndexed(fb, stacker.sleeveMid, sx, sy - shelfZStep * 2.0f, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 237), a);
                stacker.blitRgb565(fb, curA.cover, sx, sy - shelfZStep * 3.0f, pose.yaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 255), a);
            } else {
                float sx = pose.cx - sleeveRetreatP * 58.0f;
                float sy = pose.cy + sleeveRetreatP * 24.0f;
                float syaw = pose.yaw - sleeveRetreatP * 0.28f;
                uint8_t sa = (uint8_t)(sleeveAlpha * 255.0f);

                if (sa > 5) {
                    SpriteStacker::drawShadowEllipse(fb, sx + (1.0f - sleeveRetreatP) * 8.0f, sy + 14.0f * pose.scale, 22.0f * pose.scale, 12.0f * pose.scale, (uint8_t)(92 * sleeveAlpha));
                    stacker.blitIndexed(fb, stacker.sleeveBottom, sx, sy, syaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 199), sa);
                    stacker.blitIndexed(fb, stacker.sleeveMid, sx, sy - shelfZStep, syaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 219), sa);
                }

                if (!vinylClearedSleeve && pose.pull > 0.02f) {
                    stacker.blitIndexed(fb, stacker.vinylEdge, heroVinylX, heroVinylY, heroVinylYaw, heroVinylPitch, heroVinylScale, (uint8_t)(pose.shade * 219), 255);
                    stacker.blitIndexed(fb, stacker.vinylTop, heroVinylX, heroVinylY - shelfZStep * 0.8f, heroVinylYaw, heroVinylPitch, heroVinylScale, (uint8_t)(pose.shade * 255), 255);
                }

                if (sa > 5) {
                    stacker.blitIndexed(fb, stacker.sleeveMid, sx, sy - shelfZStep * 2.0f, syaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 237), sa);
                    stacker.blitRgb565(fb, curA.cover, sx, sy - shelfZStep * 3.0f, syaw, shelfPitch, pose.scale, (uint8_t)(pose.shade * 255), sa);
                }
            }
        }
    }

    // Set active album colors for turntable vinyl
    stacker.setDynamicAlbumColors(alb.labelRgb, alb.spineRgb);

    // B) 3D Walnut Turntable Cabinet + Platter Rim
    if (t >= 0.20f) {
        float cabAlphaF = clamp01f((t - 0.20f) / 0.16f);
        uint8_t cabA = (uint8_t)(cabAlphaF * 255.0f);
        SpriteStacker::drawShadowEllipse(fb, cabX, cabY + 6.0f, 46.0f, 25.0f, (uint8_t)(112 * cabAlphaF));

        for (int z = 0; z < SpriteStacker::CAB_LAYERS; ++z) {
            uint8_t sh = (uint8_t)((0.74f + ((float)z / SpriteStacker::CAB_LAYERS) * 0.26f) * 255.0f);
            stacker.blitIndexed(fb, stacker.cabinet[z], cabX, cabY - z * zStep, cabYaw, deckPitch, cabScale, sh, cabA);
        }
        stacker.blitIndexed(fb, stacker.platterRim, platterX, platterY - 10.0f * zStep, cabYaw + platterSpin, deckPitch, cabScale, 235, cabA);
    }

    // C) Hero Airborne / Seated 3D Vinyl
    if (vinylClearedSleeve) {
        if (vinylLiftPx > 1.5f && t > 0.42f) {
            float shA = clamp01f((t - 0.42f) / 0.18f) * 0.32f * (vinylLiftPx / 19.0f);
            SpriteStacker::drawShadowEllipse(fb, platterX, platterY - 11.0f * zStep, 22.0f, 12.0f, (uint8_t)(shA * 255.0f));
        }
        stacker.blitIndexed(fb, stacker.vinylEdge, heroVinylX, heroVinylY, heroVinylYaw, heroVinylPitch, heroVinylScale, 225, 255);
        stacker.blitIndexed(fb, stacker.vinylTop, heroVinylX, heroVinylY - zStep * 0.95f, heroVinylYaw, heroVinylPitch, heroVinylScale, 255, 255);
    }

    // D) 3D Tonearm
    if (t >= 0.20f) {
        uint8_t cabA = (uint8_t)(clamp01f((t - 0.20f) / 0.16f) * 255.0f);
        float alx = 17.0f * cabScale, aly = -11.0f * cabScale;
        float armBaseX = cabX + (alx * cosCab - aly * sinCab);
        float armBaseY = cabY + (alx * sinCab + aly * cosCab) * deckPitch;

        float armRot = cabYaw + 0.05f + armSwing * 0.44f;
        // Subtle tactile stylus jitter during fast DJ scratching
        if (djMode != DJ_NONE && fabsf(djVel - 1.0f) > 0.3f) {
            armRot += sinf(nowMs * 0.045f) * 0.018f * fminf(1.5f, fabsf(djVel));
        }
        float armOffY = 10.0f * cabScale;
        float armCenterX = armBaseX - sinf(armRot) * armOffY;
        float armCenterY = armBaseY + cosf(armRot) * armOffY * deckPitch;
        float liftZ = (1.0f - armSwing) * 1.5f;

        stacker.blitIndexed(fb, stacker.tonearm[0], armCenterX, armCenterY - (12.5f + liftZ) * zStep, armRot, deckPitch, cabScale, 230, cabA);
        stacker.blitIndexed(fb, stacker.tonearm[1], armCenterX, armCenterY - (13.6f + liftZ) * zStep, armRot, deckPitch, cabScale, 255, cabA);
    }

    // D2) Stylus Scratch Sparks (pixel sparks flying from the needle during active scratching!)
    for (int i = 0; i < MAX_SPARKS; ++i) {
        if (!sparks[i].active) continue;
        int sx = (int)roundf(sparks[i].x);
        int sy = (int)roundf(sparks[i].y);
        if (sx >= 1 && sx < LCD_W - 1 && sy >= 15 && sy < LCD_H - 1) {
            uint16_t scol = (sparks[i].life > 0.5f) ? TFT_WHITE : alb.soft565();
            canvas.fillRect(sx, sy, (sparks[i].life > 0.65f) ? 2 : 1, 1, scol);
        }
    }

    // E) Crisp 2D Pixel HUD Overlays (with Chinese efontCN_12!)
    drawDarkOverlayRect(fb, 0, 0, LCD_W, 14, 145);
    canvas.setFont(&fonts::Font0);
    canvas.setTextSize(1);
    canvas.setTextDatum(middle_left);
    if (t >= 0.5f && djMode != DJ_NONE && djMode != DJ_RECOVER) {
        canvas.setTextColor(rgb565Normal(251, 191, 36));
        const char* djLbl = (djMode == DJ_BABY)  ? "* DJ BABY SCRATCH"
                          : (djMode == DJ_CHIRP) ? "* DJ CHIRP CUT"
                          : (djMode == DJ_BRAKE) ? "* VINYL BRAKE"
                                                 : "* GYRO HAND-DJ";
        canvas.drawString(djLbl, 5, 7);
    } else if (t < 0.5f && menuOpen) {
        canvas.setTextColor(rgb565Normal(251, 191, 36));
        canvas.drawString("* MENU / HELP", 5, 7);
    } else if (t < 0.5f && drawActive) {
        canvas.setTextColor(rgb565Normal(251, 191, 36));
        canvas.drawString("* RANDOM DRAW", 5, 7);
    } else {
        canvas.setTextColor(alb.soft565());
        canvas.drawString(t < 0.5f ? "* CARDPUTER VINYL" : "* 3D TURNTABLE", 5, 7);
    }

    canvas.setTextDatum(middle_right);
    canvas.setTextColor(rgb565Normal(203, 213, 225));
    if (nowMs - lastBatPollMs >= 5000 || lastBatPollMs == 0) {
        int rawBat = M5Cardputer.Power.getBatteryLevel();
        if (lastBatPollMs == 0 || abs(rawBat - cachedBatPct) >= 2 || rawBat == 100 || rawBat <= 15) {
            cachedBatPct = rawBat;
        }
        lastBatPollMs = nowMs;
    }
    char topRight[24];
    if (t < 0.5f) {
        snprintf(topRight, sizeof(topRight), "%s %d%%", library.demoMode ? "DEMO" : "SD", cachedBatPct);
    } else if (djMode != DJ_NONE) {
        snprintf(topRight, sizeof(topRight), "%+.1fx %d%%", djVel, cachedBatPct);
    } else {
        snprintf(topRight, sizeof(topRight), "%s %d%%", (wantPlaying && t > 0.85f) ? "33RPM" : "PAUSE", cachedBatPct);
    }
    canvas.drawString(topRight, LCD_W - 5, 7);

    // Shelf Bottom HUD
    if (t < 0.28f && flowMode) {
        // Apple-Music-style caption: title, grey subtitle and a play glyph, no panel
        int dispIdx = drawActive ? drawChosenIdx : wrapMod((int)roundf(scrollPos), nAlb);
        const AlbumInfo& dAlb = library.albums[dispIdx];
        canvas.setFont(&fonts::efontCN_12);
        canvas.setTextDatum(top_center);
        canvas.setTextColor(TFT_WHITE);
        // While the crate is on screen the caption slides down to stay clear of it
        int cap = 0;
        if (drawActive) {
            cap = (int)roundf(6.0f * easeOutCubic(clamp01f(drawT / 0.14f)) *
                              (1.0f - easeOutCubic(clamp01f((drawT - 0.78f) / 0.12f))));
        }
        if (drawActive && drawT < 0.58f) {
            canvas.drawString("正在翻唱片箱...", LCD_W / 2, 102 + cap);
            canvas.setFont(&fonts::Font0);
            canvas.setTextColor(rgb565Normal(156, 163, 175));
            canvas.drawString("CRATE DIGGING...", LCD_W / 2, 118 + cap);
        } else {
            canvas.drawString(dAlb.title, LCD_W / 2, 102 + cap);
            canvas.setFont(&fonts::Font0);
            canvas.setTextColor(rgb565Normal(156, 163, 175));
            char sub[36];
            snprintf(sub, sizeof(sub), "%s . %d TRACKS%s",
                     dAlb.year.length() ? dAlb.year.c_str() : "ALBUM",
                     (int)dAlb.tracks.size(), library.demoMode ? " (DEMO)" : "");
            canvas.drawString(sub, LCD_W / 2, 118 + cap);
        }
    } else if (t < 0.28f) {
        int dispIdx = drawActive ? drawChosenIdx : wrapMod((int)roundf(scrollPos), nAlb);
        const AlbumInfo& dAlb = library.albums[dispIdx];
        drawDarkOverlayRect(fb, 0, 96, LCD_W, 39, 82);

        canvas.setFont(&fonts::efontCN_12);
        canvas.setTextDatum(top_center);
        canvas.setTextColor(TFT_WHITE);
        if (drawActive && drawT < 0.58f) {
            canvas.drawString("《正在翻唱片箱...》", LCD_W / 2, 99);
            canvas.setFont(&fonts::Font0);
            canvas.setTextColor(rgb565Normal(253, 230, 138));
            canvas.drawString("CRATE DIGGING...", LCD_W / 2, 116);
        } else {
            String heading = "《" + dAlb.title + "》";
            canvas.drawString(heading, LCD_W / 2, 99);

            canvas.setFont(&fonts::Font0);
            canvas.setTextColor(dAlb.soft565());
            char sub[36];
            if (library.demoMode) {
                snprintf(sub, sizeof(sub), "%s . %d TRACKS (DEMO)", dAlb.year.c_str(), (int)dAlb.tracks.size());
            } else {
                snprintf(sub, sizeof(sub), "%s . %d TRACKS",
                         dAlb.year.length() ? dAlb.year.c_str() : "ALBUM",
                         (int)dAlb.tracks.size());
            }
            canvas.drawString(sub, LCD_W / 2, 116);
        }

        int gap = 7;
        int sx = LCD_W / 2 - ((nAlb - 1) * gap) / 2;
        for (int i = 0; i < nAlb; ++i) {
            bool activeDot = (!drawActive || drawT >= 0.58f) && (i == dispIdx);
            uint16_t dc = activeDot ? dAlb.accent565() : rgb565Normal(90, 96, 108);
            canvas.fillRect(sx + i * gap - (activeDot ? 2 : 1), 129, (activeDot ? 4 : 2), 2, dc);
        }
    }

    // Player Right HUD Panel (slides in t = 0.58 -> 0.95)
    float panelP = easeOutCubic(clamp01f((t - 0.58f) / 0.37f));
    if (panelP > 0.05f) {
        int rx = (int)roundf(lerpf((float)(LCD_W + 14), 128.0f, panelP));
        int rw = LCD_W - 128 - 5;

        drawDarkOverlayRect(fb, rx - 4, 18, rw + 7, 112, 92);

        // Album pill + Chinese album name
        canvas.fillRect(rx, 21, 2, 11, alb.accent565());
        canvas.setFont(&fonts::efontCN_12);
        canvas.setTextDatum(top_left);
        canvas.setTextColor(alb.soft565());
        String albHeader = alb.title;
        if (alb.year.length()) albHeader += " " + alb.year;
        canvas.drawString(albHeader, rx + 5, 20);

        // Track Title (Chinese)
        canvas.setTextColor(TFT_WHITE);
        canvas.drawString(tr.title, rx, 36);

        // Track index & state + Shuffle/Seq badge (or error status if decode failed)
        canvas.setFont(&fonts::Font0);
        bool hasErr = (!library.demoMode && strncmp(audio.statusTag, "ERR", 3) == 0);
        canvas.setTextColor(hasErr ? rgb565Normal(248, 113, 113) : rgb565Normal(148, 163, 184));
        char idxLine[36];
        if (hasErr) {
            snprintf(idxLine, sizeof(idxLine), "%02d/%02d %s", currentQueuePos + 1, tc, audio.statusTag);
        } else {
            snprintf(idxLine, sizeof(idxLine), "%02d/%02d %s %s",
                     currentQueuePos + 1, tc,
                     wantPlaying ? "PLAY" : "PAUSE",
                     shuffleMode ? "SHF" : "SEQ");
        }
        canvas.drawString(idxLine, rx, 53);

        // 3 Switchable Lively Visualizers (Default: Silk Wave + Floating Notes!)
        viz.draw(canvas, rx, 64, rw, 26, alb.accent565(), alb.soft565(), nowMs);

        // Progress bar
        uint32_t elapsedSec = library.demoMode ? (uint32_t)demoTrackTime : (audio.elapsedMs / 1000);
        uint32_t durSec = tr.durationSec > 0 ? tr.durationSec : 240;
        float pct = clamp01f((float)elapsedSec / (float)durSec);
        canvas.fillRect(rx, 96, rw, 3, rgb565Normal(48, 54, 66));
        canvas.fillRect(rx, 96, max(3, (int)roundf(rw * pct)), 3, alb.accent565());

        char tCur[12], tTot[12];
        formatTimeStr(elapsedSec, tCur, sizeof(tCur));
        formatTimeStr(durSec, tTot, sizeof(tTot));
        canvas.setFont(&fonts::Font0);
        canvas.setTextColor(rgb565Normal(226, 232, 240));
        canvas.setTextDatum(top_left);
        canvas.drawString(tCur, rx, 102);
        canvas.setTextDatum(top_right);
        canvas.drawString(tTot, rx + rw, 102);

        // Next track (Chinese, respecting Shuffle queue!)
        const TrackInfo& nextTr = alb.tracks[getTrackIdxAtQueuePos(currentQueuePos + 1, tc)];
        canvas.setFont(&fonts::efontCN_12);
        canvas.setTextDatum(top_left);
        canvas.setTextColor(rgb565Normal(148, 163, 184));
        canvas.drawString("下:" + nextTr.title, rx, 114);

        // Bottom-left key hints
        canvas.setFont(&fonts::Font0);
        canvas.setTextColor(rgb565Normal(180, 190, 205));
        canvas.drawString("J/K/L/H:DJ V M", 4, 125);
    }

    // Volume / Viz / Shuffle / Random Toast
    if (volToastTimer > 0.0f || vizToastTimer > 0.0f || modeToastTimer > 0.0f || drawToastTimer > 0.0f || flowToastTimer > 0.0f) {
        canvas.fillRoundRect(LCD_W - 76, 18, 70, 15, 3, rgb565Normal(15, 23, 42));
        canvas.drawRoundRect(LCD_W - 76, 18, 70, 15, 3, alb.accent565());
        canvas.setFont(&fonts::Font0);
        canvas.setTextDatum(middle_center);
        canvas.setTextColor(TFT_WHITE);
        char toast[20];
        if (volToastTimer > 0.0f) snprintf(toast, sizeof(toast), "VOL %d%%", volumePct);
        else if (drawToastTimer > 0.0f) snprintf(toast, sizeof(toast), "RANDOM!");
        else if (flowToastTimer > 0.0f) snprintf(toast, sizeof(toast), "%s", coverFlowMode ? "COVER FLOW" : "3D SHELF");
        else if (modeToastTimer > 0.0f) snprintf(toast, sizeof(toast), "%s", shuffleMode ? "SHUFFLE" : "IN ORDER");
        else snprintf(toast, sizeof(toast), "VIZ %d/3", viz.mode + 1);
        canvas.drawString(toast, LCD_W - 41, 25);
    }

    // Home Menu / Controls Guide Overlay (Esc on Shelf)
    if (menuOpen && t < 0.25f) {
        drawDarkOverlayRect(fb, 0, 14, LCD_W, LCD_H - 14, 64);

        const int cx0 = 8, cy0 = 17, cw = 224, ch = 112;
        canvas.fillRoundRect(cx0, cy0, cw, ch, 4, rgb565Normal(14, 18, 28));
        canvas.drawRoundRect(cx0, cy0, cw, ch, 4, alb.accent565());

        // Header
        canvas.setFont(&fonts::efontCN_12);
        canvas.setTextDatum(top_left);
        canvas.setTextColor(TFT_WHITE);
        canvas.drawString(menuPage == 0 ? "操作说明 · 选碟与播放" : "操作说明 · DJ打碟与系统", cx0 + 7, cy0 + 4);

        canvas.setFont(&fonts::Font0);
        canvas.setTextDatum(top_right);
        canvas.setTextColor(alb.soft565());
        canvas.drawString(menuPage == 0 ? "1/2 <>" : "2/2 <>", cx0 + cw - 7, cy0 + 6);

        canvas.drawFastHLine(cx0 + 6, cy0 + 19, cw - 12, rgb565Normal(52, 62, 82));

        struct GuideRow { const char* key; const char* desc; };
        static const GuideRow kPage0[5] = {
            {"A/D <>", "切换专辑 / 旋转视角"},
            {"R / C",  "随机抽碟 / 封面流视图"},
            {"Enter",  "抽碟落针 / 播放暂停"},
            {"W/S ^v", "切换上一首 / 下一首"},
            {"= / -",  "调节音量 (快按加速)"},
        };
        static const GuideRow kPage1[5] = {
            {"Hold J/K", "Baby搓盘 / Chirp快搓"},
            {"Hold L",   "黑胶刹停 & 电机回转"},
            {"Hold H",   "六轴陀螺仪 体感手搓"},
            {"V/M/B",    "切动效 / 切随机 / 息屏"},
            {"Q/E Esc",  "检查视角 / 收碟与菜单"},
        };
        const GuideRow* rows = (menuPage == 0) ? kPage0 : kPage1;

        for (int i = 0; i < 5; ++i) {
            int ry = cy0 + 24 + i * 14;
            canvas.setFont(&fonts::Font0);
            canvas.setTextDatum(top_left);
            canvas.setTextColor(alb.soft565());
            canvas.drawString(rows[i].key, cx0 + 8, ry + 2);

            canvas.setFont(&fonts::efontCN_12);
            canvas.setTextColor(rgb565Normal(226, 232, 240));
            canvas.drawString(rows[i].desc, cx0 + 64, ry);
        }

        // Footer
        canvas.drawFastHLine(cx0 + 6, cy0 + ch - 15, cw - 12, rgb565Normal(42, 50, 66));
        canvas.setFont(&fonts::Font0);
        canvas.setTextDatum(top_left);
        canvas.setTextColor(rgb565Normal(148, 163, 184));
        char footL[20], footR[28];
        if (menuPage == 0) {
            snprintf(footL, sizeof(footL), "</> PAGE");
            snprintf(footR, sizeof(footR), "ESC CLOSE");
        } else {
            // Page 2 doubles as a boot-time readout: total and library scan (seconds). Kept short
            // so neither side reaches the page dots in the middle.
            snprintf(footL, sizeof(footL), "BOOT %.2fs", bootTotalMs / 1000.0f);
            snprintf(footR, sizeof(footR), "SCAN %.2fs", bootScanMs / 1000.0f);
        }
        canvas.drawString(footL, cx0 + 8, cy0 + ch - 11);
        canvas.setTextDatum(top_right);
        canvas.setTextColor(alb.soft565());
        canvas.drawString(footR, cx0 + cw - 8, cy0 + ch - 11);

        // Page indicator dots
        for (int p = 0; p < 2; ++p) {
            bool act = (p == menuPage);
            uint16_t dc = act ? alb.accent565() : rgb565Normal(90, 96, 108);
            canvas.fillRect(LCD_W / 2 + (p == 0 ? -6 : 2), cy0 + ch - 8, act ? 6 : 3, 2, dc);
        }
    }

    canvas.pushSprite(0, 0);
}

// ============================================================================
// Boot splash: a record whose outer ring fills as the albums load. Drawn straight
// to the display, and only the ring segment and caption change per album, so it
// adds a few milliseconds to a boot that takes under a second.
// ============================================================================
static constexpr int SPLASH_CX = LCD_W / 2, SPLASH_CY = 50;
static float splashProgress = 0.0f;
static uint32_t splashCaptionMs = 0;

static void drawBootSplash() {
    auto& d = M5Cardputer.Display;
    const uint16_t bg = rgb565Normal(14, 10, 8);
    d.fillScreen(bg);
    // Progress ring track
    d.drawCircle(SPLASH_CX, SPLASH_CY, 37, rgb565Normal(52, 34, 18));
    d.drawCircle(SPLASH_CX, SPLASH_CY, 38, rgb565Normal(52, 34, 18));
    // Record: body, grooves, two sheen wedges, label, spindle hole
    d.fillCircle(SPLASH_CX, SPLASH_CY, 32, rgb565Normal(20, 20, 24));
    d.drawCircle(SPLASH_CX, SPLASH_CY, 32, rgb565Normal(46, 46, 54));
    for (int r = 28; r >= 16; r -= 4) d.drawCircle(SPLASH_CX, SPLASH_CY, r, rgb565Normal(32, 32, 38));
    d.fillArc(SPLASH_CX, SPLASH_CY, 14, 31, 300.0f, 316.0f, rgb565Normal(40, 40, 48));
    d.fillArc(SPLASH_CX, SPLASH_CY, 14, 31, 120.0f, 136.0f, rgb565Normal(40, 40, 48));
    d.fillCircle(SPLASH_CX, SPLASH_CY, 11, rgb565Normal(217, 119, 6));
    d.drawCircle(SPLASH_CX, SPLASH_CY, 7, rgb565Normal(253, 230, 138));
    d.fillCircle(SPLASH_CX, SPLASH_CY, 2, bg);
    // Letter-spaced wordmark
    d.setFont(&fonts::Font0);
    d.setTextDatum(top_left);
    d.setTextColor(rgb565Normal(253, 230, 138));
    const char* word = "CARDPUTER VINYL";
    const int n = (int)strlen(word);
    int x = (LCD_W - (n * 9 - 3)) / 2;
    for (int i = 0; i < n; ++i, x += 9) {
        const char ch[2] = {word[i], 0};
        d.drawString(ch, x, 98);
    }
}

// Fill the ring from its current position up to fraction `to` (clockwise from 12 o'clock)
static void splashRingTo(float to) {
    if (to > 1.0f) to = 1.0f;
    const float from = splashProgress;
    if (to - from < 0.002f) return;
    splashProgress = to;
    auto& d = M5Cardputer.Display;
    const uint16_t col = rgb565Normal(245, 158, 11);
    if (to - from >= 0.999f) {
        d.drawCircle(SPLASH_CX, SPLASH_CY, 37, col);
        d.drawCircle(SPLASH_CX, SPLASH_CY, 38, col);
    } else {
        d.fillArc(SPLASH_CX, SPLASH_CY, 37, 38, 270.0f + 360.0f * from, 270.0f + 360.0f * to, col);
    }
}

static void onLibraryProgress(int index, int total, const char* title) {
    if (total > 0) splashRingTo((float)index / (float)total);
    // Album names are for the slow boots; on a fast one do not spend the time drawing them all
    const uint32_t now = millis();
    if (now - splashCaptionMs < 40) return;
    splashCaptionMs = now;
    auto& d = M5Cardputer.Display;
    d.fillRect(0, 112, LCD_W, 16, rgb565Normal(14, 10, 8));
    d.setFont(&fonts::efontCN_12);
    d.setTextDatum(top_center);
    d.setTextColor(rgb565Normal(150, 132, 112));
    d.drawString(title, LCD_W / 2, 113);
}

void setup() {
    bootPreMs = millis();
    // Release RTC GPIO holds if waking from 5-min auto deep sleep so BTN 0 & TCA8418 INT work normally
    rtc_gpio_deinit(GPIO_NUM_0);
    rtc_gpio_deinit(GPIO_NUM_11);

    Serial.begin(115200);
    auto cfg = M5.config();
    cfg.internal_spk = true;
    cfg.internal_mic = false;
    cfg.internal_imu = true;
    M5Cardputer.begin(cfg, true);
    const uint32_t tM5 = millis();

    M5Cardputer.Display.setRotation(0);
    M5Cardputer.Display.setBrightness(BRIGHT_NORMAL);
    currentBrightness = BRIGHT_NORMAL;
    lastActivityMs = millis();

    // Load remembered volume from NVS (default 10% on first boot)
    prefs.begin("jayvinyl", false);
    int savedVol = prefs.getInt("vol", 10);
    volumePct = constrain(savedVol, 0, 100);
    coverFlowMode = prefs.getBool("flow", true);

    // Properly reconfigure ES8311 Speaker (end -> config -> begin) with high DMA priority
    M5Cardputer.Speaker.end();
    auto spkCfg = M5Cardputer.Speaker.config();
    spkCfg.sample_rate = 44100;
    spkCfg.task_pinned_core = 0;
    spkCfg.task_priority = 3;
    spkCfg.dma_buf_count = 8;
    spkCfg.dma_buf_len = 256;
    M5Cardputer.Speaker.config(spkCfg);
    M5Cardputer.Speaker.begin();
    M5Cardputer.Speaker.setVolume((uint8_t)(volumePct * 255 / 100));
    const uint32_t tSpk = millis();

    // Boot splash while mounting SD & building 3D slices
    drawBootSplash();

    canvas.setColorDepth(16);
    canvas.createSprite(LCD_W, LCD_H);

    // Mount microSD card
    const uint32_t tInit = millis();
    SPI.begin(SD_SPI_SCK, SD_SPI_MISO, SD_SPI_MOSI, SD_SPI_CS);
    bool sdOk = SD.begin(SD_SPI_CS, SPI, 25000000);
    const uint32_t tSd = millis();

    // Build Sprite-Stacking 3D models & scan albums
    stacker.init();
    const uint32_t tModels = millis();
    library.onProgress = onLibraryProgress;
    library.load(M5Cardputer.Display, sdOk);
    library.onProgress = nullptr;
    splashRingTo(1.0f);
    const uint32_t tScan = millis();
    audio.init();
    bootInitMs = tInit;
    bootM5Ms = tM5 - bootPreMs;
    bootSpkMs = tSpk - tM5;
    bootSplashMs = tInit - tSpk;
    bootSdMs = tSd - tInit;
    bootModelsMs = tModels - tSd;
    bootScanMs = tScan - tModels;

    // Restore remembered album, track & playback state from NVS
    String lastAlbKey = prefs.getString("alb", "");
    String lastTrkKey = prefs.getString("trk", "");
    bool lastWasPlaying = prefs.getBool("play", false);

    savedAlbumIdx = 0;
    savedTrackIdx = -1;
    if (lastAlbKey.length() > 0) {
        for (int i = 0; i < (int)library.albums.size(); ++i) {
            if (library.albums[i].dirPath == lastAlbKey || library.albums[i].title == lastAlbKey) {
                savedAlbumIdx = i;
                break;
            }
        }
        const AlbumInfo& restoredAlb = library.albums[savedAlbumIdx];
        if (lastTrkKey.length() > 0) {
            for (int j = 0; j < (int)restoredAlb.tracks.size(); ++j) {
                if (restoredAlb.tracks[j].path == lastTrkKey || restoredAlb.tracks[j].title == lastTrkKey) {
                    savedTrackIdx = j;
                    break;
                }
            }
        }
    }

    targetScroll = savedAlbumIdx;
    scrollPos = (float)savedAlbumIdx;
    const AlbumInfo& startAlb = library.albums[savedAlbumIdx];
    for (int c = 0; c < 3; ++c) {
        curBgTop[c] = startAlb.bgTop[c];
        curBgBot[c] = startAlb.bgBot[c];
    }
    discPulls[savedAlbumIdx] = 1.0f;

    // If powered off while listening to SD music, smoothly resume into that exact album & song!
    if (!library.demoMode && lastWasPlaying && !startAlb.tracks.empty()) {
        if (!restoreQueue(savedAlbumIdx)) {
            buildPlayOrder((int)startAlb.tracks.size(), savedTrackIdx);
            queueAlbumIdx = savedAlbumIdx;
            saveQueue(startAlb);
        }
        savedTrackIdx = -1;
        targetMode = MODE_PLAYER;
        wantPlaying = true;
        audioStartedForSession = false;
    }

    bootTotalMs = millis();
    printBootTiming();
}

// True when the Cover Flow shelf is showing a completely still picture
static bool flowShelfAtRest(const AlbumInfo& bgAlb) {
    if (!coverFlowMode || targetMode != MODE_SHELF || transT > 0.0f || drawActive) return false;
    if (scrollVel != 0.0f || scrollPos != (float)targetScroll) return false;
    if (flowFloat.amp > 0.0f) return false; // the focused cover is floating
    if (volToastTimer > 0.0f || vizToastTimer > 0.0f || modeToastTimer > 0.0f ||
        drawToastTimer > 0.0f || flowToastTimer > 0.0f) return false;
    for (int i = 0; i < MAX_SPARKS; ++i)
        if (sparks[i].active) return false;
    for (int c = 0; c < 3; ++c) {
        if (fabsf(curBgTop[c] - (float)bgAlb.bgTop[c]) > 0.6f) return false;
        if (fabsf(curBgBot[c] - (float)bgAlb.bgBot[c]) > 0.6f) return false;
    }
    return true;
}

#ifdef VINYL_SERIAL_DEBUG
// ============================================================================
// Serial diagnostics (build with -DVINYL_SERIAL_DEBUG). One-byte commands:
//   ?  print the UI state, free stack/heap and the last reset reason
//   e  do what Esc does on the shelf (open / close the help menu), stamped like a key press
//   p  flip the help menu page
//   s  dump the 240x135 canvas as hex (RGB565, bytes in buffer order), one row per line
//   anything else: print the boot timing line
// handleInput() also logs every key press as a "[key]" line.
// ============================================================================
static void serialDebugState(const char* tag) {
    Serial.printf("[%s] mode=%d menu=%d page=%d transT=%.2f flow=%d scroll=%.2f target=%d sleeping=%d "
                  "stackfree=%u heap=%u reset=%d uptime=%lu\n",
                  tag, (int)targetMode, (int)menuOpen, menuPage, transT, (int)coverFlowMode, scrollPos,
                  targetScroll, (int)screenSleeping, (unsigned)uxTaskGetStackHighWaterMark(nullptr),
                  (unsigned)ESP.getFreeHeap(), (int)esp_reset_reason(), (unsigned long)millis());
}

static void serialDebugPoll() {
    while (Serial.available()) {
        int c = Serial.read();
        if (c == '\r' || c == '\n') continue;
        if (c == '?') {
            serialDebugState("state");
        } else if (c == 'e') {
            if (targetMode == MODE_SHELF) {
                if (menuOpen) {
                    menuOpen = false;
                } else {
                    finishRandomDrawImmediate();
                    menuOpen = true;
                    menuPage = 0;
                }
            }
            // A real key press is stamped up to a millisecond after this frame's nowMs. Stamp
            // it well ahead here, so this path exercises the same "activity in the future" case.
            lastActivityMs = millis() + 5;
            frameDirty = true;
            serialDebugState("esc");
        } else if (c == 'p') {
            menuPage = 1 - menuPage;
            frameDirty = true;
            serialDebugState("page");
        } else if (c == 's') {
            const uint8_t* buf = (const uint8_t*)canvas.getBuffer();
            static char line[LCD_W * 4 + 2];
            static const char HEX_DIGITS[] = "0123456789abcdef";
            Serial.printf("[shot] %d %d\n", LCD_W, LCD_H);
            for (int y = 0; y < LCD_H; ++y) {
                const uint8_t* row = buf + (size_t)y * LCD_W * 2;
                for (int i = 0; i < LCD_W * 2; ++i) {
                    line[i * 2] = HEX_DIGITS[row[i] >> 4];
                    line[i * 2 + 1] = HEX_DIGITS[row[i] & 15];
                }
                line[LCD_W * 4] = '\n';
                Serial.write((const uint8_t*)line, LCD_W * 4 + 1);
                Serial.flush();
            }
            Serial.printf("[shot-end]\n");
        } else {
            printBootTiming();
        }
    }
}
#endif

void loop() {
    static uint32_t lastMs = millis();
    uint32_t nowMs = millis();
    float dt = (nowMs - lastMs) * 0.001f;
    if (dt > 0.05f) dt = 0.05f;
    if (dt < 0.001f) dt = 0.001f;
    lastMs = nowMs;

    // Diagnostics: any byte on the serial port prints the boot timing again (the line printed
    // during boot is easy to miss, because the USB serial port re-enumerates on reset)
#ifdef VINYL_SERIAL_DEBUG
    serialDebugPoll();
#else
    if (Serial.available()) {
        while (Serial.available()) Serial.read();
        printBootTiming();
    }
#endif

    handleInput();

    int nAlb = (int)library.albums.size();
    int selIdx = wrapMod(targetScroll, nAlb);
    const AlbumInfo& targetAlb = library.albums[selIdx];

    // Advance Shelf <-> Player transition
    float targetT = (targetMode == MODE_PLAYER) ? 1.0f : 0.0f;
    if (transT < targetT) transT = fminf(1.0f, transT + dt / 1.05f);
    else if (transT > targetT) transT = fmaxf(0.0f, transT - dt / 0.80f);

    // Start decoding as soon as vinyl seats on platter (transT >= 0.78)
    if (targetMode == MODE_PLAYER && transT >= 0.78f && !audioStartedForSession) {
        startCurrentTrack();
    }

    // Auto-advance to next track in Shuffle/Sequential queue (re-shuffles after full album)
    if (targetMode == MODE_PLAYER && !library.demoMode && audio.consumeFinished()) {
        int tc = (int)targetAlb.tracks.size();
        currentQueuePos++;
        if (currentQueuePos >= tc) {
            currentQueuePos = 0;
            if (shuffleMode) {
                startNextShuffleRound(tc);
                saveQueue(targetAlb);
            }
        }
        startCurrentTrack();
    }

    // Advance 3D Walnut Crate-Digging Random Album Draw animation
    if (drawActive) {
        drawT += dt / 2.25f;
        if (drawT >= 0.56f && !drawRevealDone) {
            drawRevealDone = true;
            drawToastTimer = 1.5f;
        }
        if (drawT >= 0.78f && !drawPoppedDone) {
            drawPoppedDone = true;
            targetScroll = drawChosenIdx;
            scrollPos = (float)drawChosenIdx;
            scrollVel = 0.0f;
            // Celebratory pixel sparkle burst as the chosen vinyl clears the wooden crate!
            for (int i = 0; i < MAX_SPARKS; ++i) {
                sparks[i].active = true;
                sparks[i].x = 120.0f + ((float)(esp_random() % 41) - 20.0f);
                sparks[i].y = 34.0f + CRATE_DROP + ((float)(esp_random() % 17) - 8.0f);
                float ang = (float)i * (6.28318f / MAX_SPARKS) + 0.3f;
                float spd = 16.0f + (float)(esp_random() % 20);
                sparks[i].vx = cosf(ang) * spd;
                sparks[i].vy = sinf(ang) * spd - 14.0f;
                sparks[i].life = 1.0f;
            }
        }
        if (drawT >= 1.0f) {
            drawActive = false;
            drawT = 0.0f;
        }
    }

    // Critically damped spring for album shelf scroll
    if (!drawActive) {
        const float stiffness = 135.0f;
        const float damping = 2.0f * sqrtf(stiffness);
        float force = ((float)targetScroll - scrollPos) * stiffness;
        scrollVel += (force - scrollVel * damping) * dt;
        scrollPos += scrollVel * dt;
        if (fabsf((float)targetScroll - scrollPos) < 0.001f && fabsf(scrollVel) < 0.005f) {
            scrollPos = (float)targetScroll;
            scrollVel = 0.0f;
        }
    }

    // Smooth per-album vinyl pull / tuck
    for (int i = 0; i < nAlb; ++i) {
        bool shouldPull;
        if (drawActive) {
            shouldPull = (i == drawChosenIdx && drawT >= 0.84f);
        } else {
            float d = fabsf(cyclicDist(i, scrollPos, nAlb));
            shouldPull = (i == selIdx) && (d < 0.22f || transT > 0.01f);
        }
        float tp = shouldPull ? 1.0f : 0.0f;
        float rate = shouldPull ? 7.5f : 12.0f;
        discPulls[i] += (tp - discPulls[i]) * fminf(1.0f, dt * rate);
    }

    // Smooth background RGB cross-fade (reveals drawn album's color palette when stopped in the V-gap!)
    const AlbumInfo& bgAlb = (drawActive && drawT >= 0.55f) ? library.albums[drawChosenIdx] : targetAlb;
    float bgLerp = fminf(1.0f, dt * 6.5f);
    for (int c = 0; c < 3; ++c) {
        curBgTop[c] = lerpf(curBgTop[c], (float)bgAlb.bgTop[c], bgLerp);
        curBgBot[c] = lerpf(curBgBot[c], (float)bgAlb.bgBot[c], bgLerp);
    }

    // Tonearm swings onto groove after vinyl seats
    float armTarget = (targetMode == MODE_PLAYER && wantPlaying && transT > 0.78f) ? 1.0f : 0.0f;
    armSwing += (armTarget - armSwing) * fminf(1.0f, dt * 8.5f);

    // Update DJ Scratch physics + BMI270 Gyro Hand-Scratch + Stylus Sparks
    bool isActivelyPlaying = (transT > 0.80f && wantPlaying);
    float gain = 1.0f;
    if (isActivelyPlaying && djMode != DJ_NONE) {
        if (djMode == DJ_BABY) {
            djPhase += dt * 17.5f;
            djVel = -2.25f * sinf(djPhase) + 0.35f * cosf(djPhase * 2.0f);
            gain = 1.0f;
        } else if (djMode == DJ_CHIRP) {
            djPhase += dt * 24.0f;
            float s = sinf(djPhase);
            djVel = -2.75f * s;
            // Classic DJ crossfader chirp cut envelope
            gain = (fabsf(s) > 0.32f) ? 1.0f : 0.06f;
        } else if (djMode == DJ_BRAKE) {
            djVel *= expf(-dt * 6.5f);
            if (fabsf(djVel) < 0.02f) djVel = 0.0f;
            gain = 1.0f;
        } else if (djMode == DJ_GYRO) {
            float gx = 0.0f, gy = 0.0f, gz = 0.0f;
            if (M5.Imu.isEnabled()) {
                M5.Imu.getGyro(&gx, &gy, &gz);
            }
            // Wrist twist (Z) or lateral tilt flick (Y) controls vinyl speed directly
            float rawSpeed = -(gz + gy * 0.45f) / 80.0f;
            if (fabsf(rawSpeed) < 0.08f) rawSpeed = 0.0f;
            rawSpeed = fmaxf(-3.2f, fminf(3.2f, rawSpeed));
            djGyroSmooth += (rawSpeed - djGyroSmooth) * fminf(1.0f, dt * 16.0f);
            djVel = djGyroSmooth;
            gain = 1.0f;
        } else if (djMode == DJ_RECOVER) {
            // Turntable motor spin-up back to 1.0x normal speed!
            djVel += (1.0f - djVel) * fminf(1.0f, dt * 9.5f);
            gain = 1.0f;
            if (fabsf(1.0f - djVel) < 0.04f) {
                djVel = 1.0f;
                djMode = DJ_NONE;
            }
        }
        audio.scratchVel = djVel;
        audio.scratchGain = gain;
        audio.scratchActive = (djMode != DJ_NONE);
    } else {
        djVel = 1.0f;
        audio.scratchActive = false;
        audio.scratchVel = 1.0f;
        audio.scratchGain = 1.0f;
    }

    // Spawn pixel sparks near the 3D stylus contact point during fast scratching
    if (isActivelyPlaying && djMode != DJ_NONE && djMode != DJ_BRAKE && fabsf(djVel) > 1.05f) {
        sparkTimer -= dt;
        if (sparkTimer <= 0.0f) {
            sparkTimer = 0.045f;
            for (int i = 0; i < MAX_SPARKS; ++i) {
                if (!sparks[i].active) {
                    sparks[i].active = true;
                    sparks[i].x = 77.0f + ((float)(esp_random() % 7) - 3.0f);
                    sparks[i].y = 75.0f + ((float)(esp_random() % 5) - 2.0f);
                    sparks[i].vx = (djVel > 0 ? 1.0f : -1.0f) * (14.0f + (float)(esp_random() % 18));
                    sparks[i].vy = -12.0f - (float)(esp_random() % 16);
                    sparks[i].life = 1.0f;
                    break;
                }
            }
        }
    }
    for (int i = 0; i < MAX_SPARKS; ++i) {
        if (!sparks[i].active) continue;
        sparks[i].x += sparks[i].vx * dt;
        sparks[i].y += sparks[i].vy * dt;
        sparks[i].vy += 45.0f * dt;
        sparks[i].life -= dt * 3.2f;
        if (sparks[i].life <= 0.0f) sparks[i].active = false;
    }

    // Platter spin follows real DJ scratch velocity (reverse, brake, fast spin!)
    float spinSpeed = isActivelyPlaying
        ? (2.4f * djVel)
        : ((transT > 0.05f && transT < 0.80f) ? 1.5f : (transT <= 0.05f ? 0.85f : 0.0f));
    platterSpin += dt * spinSpeed;

    // Demo track clock
    if (library.demoMode && isActivelyPlaying && armSwing > 0.65f) {
        demoTrackTime += dt;
        int tc = (int)targetAlb.tracks.size();
        const TrackInfo& tr = targetAlb.tracks[getTrackIdxAtQueuePos(currentQueuePos, tc)];
        if (demoTrackTime >= (float)tr.durationSec) {
            demoTrackTime = 0.0f;
            currentQueuePos++;
            if (currentQueuePos >= tc) {
                currentQueuePos = 0;
                if (shuffleMode) {
                    startNextShuffleRound(tc);
                    saveQueue(targetAlb);
                }
            }
        }
    }

    // Update visualizers using 100% real ES8311 decoded PCM waveform + 256-pt Radix-2 FFT!
    bool eqActive = isActivelyPlaying && armSwing > 0.55f;
    static int16_t livePcm[AudioOutputM5CardputerSpeaker::SCOPE_LEN];
    uint32_t pcmSeq = 0;
    bool hasReal = !library.demoMode && audio.playing && !audio.paused;
    if (hasReal) {
        pcmSeq = audio.copyRealPcm(livePcm);
    }
    viz.update(dt, nowMs, eqActive, hasReal ? livePcm : nullptr, pcmSeq, hasReal);

    if (volToastTimer > 0.0f) volToastTimer = fmaxf(0.0f, volToastTimer - dt);
    if (vizToastTimer > 0.0f) vizToastTimer = fmaxf(0.0f, vizToastTimer - dt);
    if (modeToastTimer > 0.0f) modeToastTimer = fmaxf(0.0f, modeToastTimer - dt);
    if (drawToastTimer > 0.0f) drawToastTimer = fmaxf(0.0f, drawToastTimer - dt);
    if (flowToastTimer > 0.0f) flowToastTimer = fmaxf(0.0f, flowToastTimer - dt);

    // Debounced NVS save (~1.2s after last volume press)
    if (volDirty && (elapsedMs(nowMs, volLastChangeMs) >= 1200)) {
        prefs.putInt("vol", volumePct);
        volDirty = false;
    }

    // 4-Stage Idle Power Management (ONLY when NOT playing audio!)
    bool activelyPlaying = (targetMode == MODE_PLAYER && wantPlaying);
    bool animBusy = drawActive || (transT > 0.01f && transT < 0.99f) ||
                    (fabsf(scrollVel) > 0.01f) || (djMode != DJ_NONE);
    if (activelyPlaying || animBusy) {
        lastActivityMs = nowMs;
        setCpuLowPower(false);
        if (!screenSleeping) setDisplayBright(BRIGHT_NORMAL);
    }

    uint32_t idleMs = elapsedMs(nowMs, lastActivityMs);
    bool idleLowPower = (!activelyPlaying && !animBusy && idleMs >= IDLE_STAGE1_MS);

    if (!activelyPlaying && !animBusy) {
        if (idleMs >= IDLE_STAGE4_MS) {
            enterAutoDeepSleep(); // 5min idle -> deep sleep (wake via any keyboard key or BTN 0)
        } else if (idleMs >= IDLE_STAGE3_MS) {
            setCpuLowPower(true);
            if (!screenSleeping) {
                screenSleeping = true;
                setDisplayBright(0);
                M5Cardputer.Display.sleep();
            }
        } else if (idleMs >= IDLE_STAGE2_MS) {
            setCpuLowPower(true);
            if (!screenSleeping) setDisplayBright(BRIGHT_DIM);
        } else if (idleMs >= IDLE_STAGE1_MS || screenSleeping) {
            setCpuLowPower(true);
        }
    }

    // The focused cover floats while the device is in use; it settles and holds still once the
    // idle low-power stage starts (so the resting shelf can stop redrawing) and as it hands
    // off to the turntable.
    {
        static float floatEase = 0.0f;
        const float target = (coverFlowMode && !idleLowPower && !screenSleeping) ? 1.0f : 0.0f;
        floatEase += (target - floatEase) * fminf(1.0f, dt * 4.0f);
        if (target == 0.0f && floatEase < 0.004f) floatEase = 0.0f;
        flowFloat.advance(dt);
        flowFloat.amp = floatEase * (1.0f - clamp01f(transT / 0.12f));
    }

    if (!screenSleeping) {
        // A resting Cover Flow shelf redraws the same pixels every frame: skip the render and the
        // 65 KB SPI push, and only refresh 4x a second (battery %, late-settling colours).
        // Key presses and any animation mark the frame dirty and redraw at once.
        const bool atRest = flowShelfAtRest(targetAlb);
        if (!atRest) frameDirty = true;
        if (frameDirty || nowMs - lastRenderMs >= 250) {
            renderFrame(nowMs);
            lastRenderMs = nowMs;
            frameDirty = !atRest;
        }
        if (idleLowPower) {
            // Stage 1/2 low-power cruise: ~7 FPS when static (paused/menu), ~13 FPS on shelf
            bool staticUi = menuOpen || (targetMode == MODE_PLAYER && !wantPlaying);
            delay(staticUi ? 140 : 75);
        } else if (targetMode == MODE_PLAYER && transT >= 0.98f) {
            // Gentle ~30 FPS pacing during active audio playback for Core 0 FLAC headroom
            delay(18);
        } else {
            // Cap active shelf/animations to ~60 FPS instead of unbounded 100%-CPU spin
            delay(14);
        }
    } else {
        delay(activelyPlaying ? 25 : 80);
    }
}
