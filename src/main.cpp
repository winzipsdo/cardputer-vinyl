#include <Arduino.h>
#include <Preferences.h>
#include <SPI.h>
#include <SD.h>
#include <M5Cardputer.h>
#include <math.h>
#include <vector>
#include <algorithm>

#include "color_utils.h"
#include "sprite_stacker.h"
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
static constexpr float HERO_SHELF_YAW = -0.14f;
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
static bool screenSleeping = false;
static int cachedBatPct = 100;
static uint32_t lastBatPollMs = 0;

// 3D Vinyl Stack-Pull Random Album Draw state ("从一摞黑胶里抽出一张")
static constexpr int MAX_DRAW_STACK = 6;
static bool drawActive = false;
static float drawT = 0.0f;
static int drawChosenIdx = 0;
static int drawChosenSlot = 0;
static int drawStackCount = 0;
static int drawStackIdx[MAX_DRAW_STACK] = {0};
static float drawStartCx[MAX_DRAW_STACK] = {0};
static float drawStartCy[MAX_DRAW_STACK] = {0};
static float drawStartScale[MAX_DRAW_STACK] = {1.0f};
static float drawStartYaw[MAX_DRAW_STACK] = {0};
static float drawStartAlpha[MAX_DRAW_STACK] = {1.0f};
static float drawJitterX[MAX_DRAW_STACK] = {0};
static float drawJitterYaw[MAX_DRAW_STACK] = {0};
static bool drawRevealDone = false;
static bool drawPoppedDone = false;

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

    float breath = sinf(nowMs * 0.0018f) * 0.032f * p.focus * (1.0f - clamp01f(t * 4.0f));
    p.yaw = tanhf(p.dist * 1.35f) * 0.30f +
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

static void finishRandomDrawImmediate() {
    if (!drawActive) return;
    drawActive = false;
    drawT = 0.0f;
    targetScroll = drawChosenIdx;
    scrollPos = (float)drawChosenIdx;
    scrollVel = 0.0f;
}

static void startRandomDraw(uint32_t nowMs) {
    int nAlb = (int)library.albums.size();
    if (nAlb <= 1) return;

    int curIdx = drawActive ? drawChosenIdx : wrapMod(targetScroll, nAlb);
    int randOff = 1 + (int)(esp_random() % (uint32_t)(nAlb - 1));
    int chosen = (curIdx + randOff) % nAlb;

    drawStackCount = min(nAlb, MAX_DRAW_STACK);
    if (drawStackCount == 2) {
        drawChosenSlot = 0; // Underneath top record
    } else if (drawStackCount == 3) {
        drawChosenSlot = 1; // Middle record
    } else {
        drawChosenSlot = 1 + (int)(esp_random() % (uint32_t)(drawStackCount - 2));
    }

    // Build distinct album list for the 3D vinyl stack:
    // top slot = curIdx, chosenSlot = chosen, remaining = neighbors/others
    bool used[AlbumLibrary::MAX_ALBUMS] = {false};
    for (int s = 0; s < drawStackCount; ++s) drawStackIdx[s] = -1;

    drawStackIdx[drawChosenSlot] = chosen;
    used[chosen] = true;

    int topSlot = drawStackCount - 1;
    if (drawStackIdx[topSlot] < 0) {
        drawStackIdx[topSlot] = curIdx;
        used[curIdx] = true;
    }

    // Include both current visible neighbors (smooth gather) AND chosen's final neighbors (zero-pop fan-out!)
    int candOrder[AlbumLibrary::MAX_ALBUMS];
    int candCount = 0;
    auto pushCand = [&](int idx) {
        if (!used[idx]) { candOrder[candCount++] = idx; used[idx] = true; }
    };
    pushCand(wrapMod(curIdx + 1, nAlb));
    pushCand(wrapMod(curIdx - 1, nAlb));
    pushCand(wrapMod(chosen + 1, nAlb));
    pushCand(wrapMod(chosen - 1, nAlb));
    for (int step = 2; step < nAlb; ++step) {
        pushCand(wrapMod(curIdx + step, nAlb));
        pushCand(wrapMod(curIdx - step, nAlb));
    }

    int ci = 0;
    for (int s = 0; s < drawStackCount; ++s) {
        if (drawStackIdx[s] < 0 && ci < candCount) {
            drawStackIdx[s] = candOrder[ci++];
        }
    }

    static const float kJitterX[MAX_DRAW_STACK]   = {-2.6f, 2.2f, -1.8f, 2.6f, -1.4f, 1.8f};
    static const float kJitterYaw[MAX_DRAW_STACK] = {-0.08f, 0.06f, -0.05f, 0.08f, -0.06f, 0.04f};

    for (int s = 0; s < drawStackCount; ++s) {
        ShelfPose sp = computeShelfPose(drawStackIdx[s], nowMs, 0.0f);
        if (sp.absD > 2.0f) {
            // Off-screen album glides gently from near edge of the pile and fades in
            drawStartCx[s] = 104.0f + (sp.dist >= 0.0f ? 52.0f : -52.0f);
            drawStartCy[s] = 66.0f;
            drawStartScale[s] = 0.86f;
            drawStartYaw[s] = (sp.dist >= 0.0f ? 0.25f : -0.25f);
            drawStartAlpha[s] = 0.0f;
        } else {
            drawStartCx[s] = sp.cx;
            drawStartCy[s] = sp.cy;
            drawStartScale[s] = sp.scale;
            drawStartYaw[s] = sp.yaw;
            drawStartAlpha[s] = clamp01f((2.15f - sp.absD) / 0.55f);
        }
        drawJitterX[s] = kJitterX[s];
        drawJitterYaw[s] = kJitterYaw[s];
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
    if ((int)playOrder.size() != trackCount) buildPlayOrder(trackCount);
    return playOrder[wrapMod(qPos, trackCount)];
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
        const TrackInfo& tr = alb.tracks[realTrackIdx];
        audio.playFile(tr.path, tr.format);
        // Remember last played album & track in NVS
        prefs.putString("alb", alb.dirPath.length() ? alb.dirPath : alb.title);
        prefs.putString("trk", tr.path.length() ? tr.path : tr.title);
        prefs.putBool("play", true);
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

    if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) return;

    if (screenSleeping) {
        screenSleeping = false;
        M5Cardputer.Display.wakeup();
        M5Cardputer.Display.setBrightness(180);
        return;
    }

    auto ks = M5Cardputer.Keyboard.keysState();
    int nAlb = (int)library.albums.size();
    int selIdx = wrapMod(targetScroll, nAlb);
    const AlbumInfo& alb = library.albums[selIdx];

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
        } else if (c == 'b' || c == 'B') {
            screenSleeping = true;
            M5Cardputer.Display.setBrightness(0);
            M5Cardputer.Display.sleep();
            return;
        }
    }

    if (targetMode == MODE_SHELF) {
        if (randomPressed && nAlb > 1) {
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
            currentQueuePos = 0;
            // If re-entering the remembered album, start from its remembered track once
            int keepTrk = (selIdx == savedAlbumIdx && savedTrackIdx >= 0 && savedTrackIdx < (int)playAlb.tracks.size())
                              ? savedTrackIdx
                              : -1;
            buildPlayOrder((int)playAlb.tracks.size(), keepTrk);
            savedTrackIdx = -1; // Only force once; subsequent re-entries shuffle fresh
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
            currentQueuePos = wrapMod(currentQueuePos + 1, (int)alb.tracks.size());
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

    // Subtle studio floor grid on shelf
    if (t < 0.7f) {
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
    float heroVinylY = lerpf(vinylStartY, vinylTargetY, flyP) - vinylLiftPx;
    float heroVinylScale = lerpf(vinylStartScale, cabScale, flyP);
    float heroVinylPitch = lerpf(shelfPitch, deckPitch, flyP);
    float heroVinylYaw = lerpf(selPose.yaw, cabYaw, flyP) + platterSpin;
    bool vinylClearedSleeve = (t >= 0.22f);

    // A) Shelf Albums (Normal continuous shelf OR 3D Vinyl Stack-Pull Random Draw!)
    if (t < 0.52f && drawActive) {
        const float pileX = 104.0f;
        const float pileBaseY = 78.0f;
        const float stackScale = 1.38f;
        const float stackPitch = 0.68f;
        const float layerStep = 5.6f;

        float gatherP  = easeInOutCubic(clamp01f(drawT / 0.24f));
        float riffleP  = clamp01f((drawT - 0.24f) / 0.20f);
        float pullOutP = easeInOutCubic(clamp01f((drawT - 0.44f) / 0.26f));
        float presentP = easeInOutCubic(clamp01f((drawT - 0.70f) / 0.30f));
        float upperDrop = easeOutCubic(clamp01f((pullOutP - 0.52f) / 0.48f)) * 4.8f;

        // Ground shadow under the stacked vinyl pile
        float pileShadowAlpha = gatherP * (1.0f - presentP);
        if (pileShadowAlpha > 0.02f) {
            SpriteStacker::drawShadowEllipse(fb, pileX, pileBaseY + 17.0f, 34.0f, 17.0f, (uint8_t)(108.0f * pileShadowAlpha));
        }

        auto drawOneStackSlot = [&](int s) {
            int idx = drawStackIdx[s];
            const AlbumInfo& curA = library.albums[idx];
            stacker.setDynamicAlbumColors(curA.labelRgb, curA.spineRgb);

            float sxStack = pileX + drawJitterX[s];
            float syStack = pileBaseY - s * layerStep;
            float yawStack = -0.22f + drawJitterYaw[s];
            float shadeVal = 0.72f + ((float)s / (float)max(1, drawStackCount - 1)) * 0.28f;

            // Subtle thumb-riffle search wave across the pile (0.24 -> 0.44)
            float riffleDx = 0.0f, riffleYaw = 0.0f;
            if (drawT >= 0.24f && drawT < 0.46f && s != drawChosenSlot) {
                float phase = (float)s / (float)max(1, drawStackCount);
                float local = clamp01f((riffleP - phase * 0.55f) / 0.36f);
                float bump = sinf(local * 3.14159265f);
                riffleDx = bump * 8.5f;
                riffleYaw = bump * 0.07f;
            }

            // Upper records settle down with gravity once chosen sleeve clears the stack
            if (s > drawChosenSlot) {
                syStack += upperDrop;
            }

            float rx, ry, rScale, rYaw, rPitch, rShade;
            uint8_t rAlpha = 255;
            float vinylPeek = 0.0f;

            if (s == drawChosenSlot) {
                // Chosen record: Gather -> Slide horizontally OUT of middle of stack -> Sweep to Hero Center!
                float pulledX = sxStack + 74.0f;
                float pulledY = syStack + 2.0f;
                float pulledYaw = yawStack + 0.22f;

                if (drawT < 0.24f) {
                    rx = lerpf(drawStartCx[s], sxStack, gatherP);
                    ry = lerpf(drawStartCy[s], syStack, gatherP);
                    rScale = lerpf(drawStartScale[s], stackScale, gatherP);
                    rYaw = lerpf(drawStartYaw[s], yawStack, gatherP);
                    rPitch = lerpf(shelfPitch, stackPitch, gatherP);
                    rShade = lerpf(0.75f, shadeVal, gatherP);
                    rAlpha = (uint8_t)(lerpf(drawStartAlpha[s], 1.0f, gatherP) * 255.0f);
                } else if (drawT < 0.70f) {
                    rx = sxStack + pullOutP * 74.0f;
                    ry = syStack - sinf(pullOutP * 3.14159265f) * 4.5f + pullOutP * 2.0f;
                    rScale = stackScale + pullOutP * 0.08f;
                    rYaw = yawStack + pullOutP * 0.22f;
                    rPitch = stackPitch;
                    rShade = lerpf(shadeVal, 1.0f, pullOutP);
                    if (pullOutP > 0.45f) {
                        vinylPeek = ((pullOutP - 0.45f) / 0.55f) * 0.35f;
                    }
                } else {
                    ShelfPose endPose = computeShelfPoseAt(idx, (float)drawChosenIdx, nowMs, 0.0f);
                    float liftArc = sinf(presentP * 3.14159265f) * 14.0f;
                    rx = lerpf(pulledX, endPose.cx, presentP);
                    ry = lerpf(pulledY, endPose.cy, presentP) - liftArc;
                    rScale = lerpf(stackScale + 0.08f, endPose.scale, presentP);
                    rYaw = lerpf(pulledYaw, endPose.yaw, presentP);
                    rPitch = lerpf(stackPitch, shelfPitch, presentP);
                    rShade = 1.0f;
                    vinylPeek = fmaxf(0.35f * (1.0f - presentP), endPose.pull);
                }
            } else {
                // Non-chosen stack sleeves: Gather -> Hold/Riffle -> Fan back out to new shelf positions
                if (drawT < 0.70f) {
                    rx = lerpf(drawStartCx[s], sxStack, gatherP) + riffleDx;
                    ry = lerpf(drawStartCy[s], syStack, gatherP);
                    rScale = lerpf(drawStartScale[s], stackScale, gatherP);
                    rYaw = lerpf(drawStartYaw[s], yawStack, gatherP) + riffleYaw;
                    rPitch = lerpf(shelfPitch, stackPitch, gatherP);
                    rShade = lerpf(0.72f, shadeVal, gatherP);
                    rAlpha = (uint8_t)(lerpf(drawStartAlpha[s], 1.0f, gatherP) * 255.0f);
                } else {
                    ShelfPose endPose = computeShelfPoseAt(idx, (float)drawChosenIdx, nowMs, 0.0f);
                    float edgeFade = clamp01f((2.15f - endPose.absD) / 0.55f);
                    float targetA = (endPose.absD > 2.2f) ? 0.0f : edgeFade;
                    rx = lerpf(sxStack, endPose.cx, presentP);
                    ry = lerpf(syStack, endPose.cy, presentP);
                    rScale = lerpf(stackScale, endPose.scale, presentP);
                    rYaw = lerpf(yawStack, endPose.yaw, presentP);
                    rPitch = lerpf(stackPitch, shelfPitch, presentP);
                    rShade = lerpf(shadeVal, endPose.shade, presentP);
                    rAlpha = (uint8_t)(lerpf(1.0f, targetA, presentP) * 255.0f);
                }
            }

            if (rAlpha <= 5) return;

            // Drop shadow for floating hero sleeve or fanned-out side sleeves
            if (presentP > 0.05f) {
                float shA = (s == drawChosenSlot ? 92.0f : 62.0f) * presentP * (rAlpha / 255.0f);
                SpriteStacker::drawShadowEllipse(fb, rx, ry + 14.0f * rScale, 20.0f * rScale, 11.0f * rScale, (uint8_t)shA);
            }

            stacker.blitIndexed(fb, stacker.sleeveBottom, rx, ry, rYaw, rPitch, rScale, (uint8_t)(rShade * 199), rAlpha);
            stacker.blitIndexed(fb, stacker.sleeveMid, rx, ry - shelfZStep, rYaw, rPitch, rScale, (uint8_t)(rShade * 219), rAlpha);

            if (vinylPeek > 0.02f) {
                float vDist = vinylPeek * 20.0f * rScale;
                float vx = rx + cosf(rYaw) * vDist;
                float vy = ry - shelfZStep * 1.5f + sinf(rYaw) * vDist * rPitch;
                float vScale = rScale * 0.94f;
                stacker.blitIndexed(fb, stacker.vinylEdge, vx, vy, rYaw + platterSpin, rPitch, vScale, (uint8_t)(rShade * 219), rAlpha);
                stacker.blitIndexed(fb, stacker.vinylTop, vx, vy - shelfZStep * 0.8f, rYaw + platterSpin, rPitch, vScale, (uint8_t)(rShade * 255), rAlpha);
            }

            stacker.blitIndexed(fb, stacker.sleeveMid, rx, ry - shelfZStep * 2.0f, rYaw, rPitch, rScale, (uint8_t)(rShade * 237), rAlpha);
            stacker.blitRgb565(fb, curA.cover, rx, ry - shelfZStep * 3.0f, rYaw, rPitch, rScale, (uint8_t)(rShade * 255), rAlpha);
        };

        if (drawT < 0.68f) {
            // Strict bottom-to-top painter's order -> upper records physically occlude the record being pulled out!
            for (int s = 0; s < drawStackCount; ++s) {
                drawOneStackSlot(s);
            }
        } else {
            // Chosen record has cleared the pile -> draw rest of stack first, then hero record soaring on top!
            for (int s = 0; s < drawStackCount; ++s) {
                if (s != drawChosenSlot) drawOneStackSlot(s);
            }
            drawOneStackSlot(drawChosenSlot);
        }
    } else if (t < 0.52f) {
        float sideSpread = easeInOutCubic(clamp01f(t / 0.34f)) * 78.0f;
        float sideAlpha = 1.0f - clamp01f(t / 0.28f);
        float sleeveRetreatP = easeInCubic(clamp01f((t - 0.18f) / 0.34f));
        float sleeveAlpha = 1.0f - sleeveRetreatP;

        std::vector<ShelfPose> poses;
        poses.reserve(nAlb);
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
    } else if (t < 0.5f && drawActive) {
        canvas.setTextColor(rgb565Normal(251, 191, 36));
        canvas.drawString("* RANDOM DRAW", 5, 7);
    } else {
        canvas.setTextColor(alb.soft565());
        canvas.drawString(t < 0.5f ? "* JAY 3D VINYL" : "* 3D TURNTABLE", 5, 7);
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
    if (t < 0.28f) {
        int dispIdx = drawActive ? drawChosenIdx : wrapMod((int)roundf(scrollPos), nAlb);
        const AlbumInfo& dAlb = library.albums[dispIdx];
        drawDarkOverlayRect(fb, 0, 96, LCD_W, 39, 82);

        canvas.setFont(&fonts::efontCN_12);
        canvas.setTextDatum(top_center);
        canvas.setTextColor(TFT_WHITE);
        if (drawActive && drawT < 0.46f) {
            canvas.drawString("《正在翻找黑胶...》", LCD_W / 2, 99);
            canvas.setFont(&fonts::Font0);
            canvas.setTextColor(rgb565Normal(253, 230, 138));
            canvas.drawString("DIGGING THE VINYL STACK...", LCD_W / 2, 116);
        } else {
            String heading = "《" + dAlb.title + "》";
            canvas.drawString(heading, LCD_W / 2, 99);

            canvas.setFont(&fonts::Font0);
            canvas.setTextColor(dAlb.soft565());
            char sub[48];
            if (library.demoMode) {
                snprintf(sub, sizeof(sub), "%s | Enter Demo . R Rand", dAlb.year.c_str());
            } else {
                snprintf(sub, sizeof(sub), "%s . %d Tracks | Enter . R Rand",
                         dAlb.year.length() ? dAlb.year.c_str() : "ALBUM",
                         (int)dAlb.tracks.size());
            }
            canvas.drawString(sub, LCD_W / 2, 116);
        }

        int gap = 7;
        int sx = LCD_W / 2 - ((nAlb - 1) * gap) / 2;
        for (int i = 0; i < nAlb; ++i) {
            bool activeDot = (!drawActive || drawT >= 0.46f) && (i == dispIdx);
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
    if (volToastTimer > 0.0f || vizToastTimer > 0.0f || modeToastTimer > 0.0f || drawToastTimer > 0.0f) {
        canvas.fillRoundRect(LCD_W - 76, 18, 70, 15, 3, rgb565Normal(15, 23, 42));
        canvas.drawRoundRect(LCD_W - 76, 18, 70, 15, 3, alb.accent565());
        canvas.setFont(&fonts::Font0);
        canvas.setTextDatum(middle_center);
        canvas.setTextColor(TFT_WHITE);
        char toast[20];
        if (volToastTimer > 0.0f) snprintf(toast, sizeof(toast), "VOL %d%%", volumePct);
        else if (drawToastTimer > 0.0f) snprintf(toast, sizeof(toast), "RANDOM!");
        else if (modeToastTimer > 0.0f) snprintf(toast, sizeof(toast), "%s", shuffleMode ? "SHUFFLE" : "IN ORDER");
        else snprintf(toast, sizeof(toast), "VIZ %d/3", viz.mode + 1);
        canvas.drawString(toast, LCD_W - 41, 25);
    }

    canvas.pushSprite(0, 0);
}

void setup() {
    Serial.begin(115200);
    auto cfg = M5.config();
    cfg.internal_spk = true;
    cfg.internal_mic = false;
    cfg.internal_imu = true;
    M5Cardputer.begin(cfg, true);

    M5Cardputer.Display.setRotation(0);
    M5Cardputer.Display.setBrightness(180);

    // Load remembered volume from NVS (default 10% on first boot)
    prefs.begin("jayvinyl", false);
    int savedVol = prefs.getInt("vol", 10);
    volumePct = constrain(savedVol, 0, 100);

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

    // Boot splash while mounting SD & building 3D slices
    M5Cardputer.Display.fillScreen(rgb565Normal(14, 10, 8));
    M5Cardputer.Display.setFont(&fonts::efontCN_12);
    M5Cardputer.Display.setTextDatum(middle_center);
    M5Cardputer.Display.setTextColor(rgb565Normal(253, 230, 138));
    M5Cardputer.Display.drawString("正在初始化 3D 黑胶唱机...", LCD_W / 2, LCD_H / 2);

    canvas.setColorDepth(16);
    canvas.createSprite(LCD_W, LCD_H);

    // Mount microSD card
    SPI.begin(SD_SPI_SCK, SD_SPI_MISO, SD_SPI_MOSI, SD_SPI_CS);
    bool sdOk = SD.begin(SD_SPI_CS, SPI, 25000000);

    // Build Sprite-Stacking 3D models & scan albums
    stacker.init();
    library.load(M5Cardputer.Display, sdOk);
    audio.init();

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
        buildPlayOrder((int)startAlb.tracks.size(), savedTrackIdx);
        savedTrackIdx = -1;
        targetMode = MODE_PLAYER;
        wantPlaying = true;
        audioStartedForSession = false;
    }
}

void loop() {
    static uint32_t lastMs = millis();
    uint32_t nowMs = millis();
    float dt = (nowMs - lastMs) * 0.001f;
    if (dt > 0.05f) dt = 0.05f;
    if (dt < 0.001f) dt = 0.001f;
    lastMs = nowMs;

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
            if (shuffleMode) buildPlayOrder(tc);
        }
        startCurrentTrack();
    }

    // Advance 3D Vinyl Stack-Pull Random Album Draw animation
    if (drawActive) {
        drawT += dt / 1.65f;
        if (drawT >= 0.46f && !drawRevealDone) {
            drawRevealDone = true;
            drawToastTimer = 1.5f;
        }
        if (drawT >= 0.68f && !drawPoppedDone) {
            drawPoppedDone = true;
            targetScroll = drawChosenIdx;
            scrollPos = (float)drawChosenIdx;
            scrollVel = 0.0f;
            // Celebratory pixel sparkle burst as the chosen vinyl clears the stack!
            for (int i = 0; i < MAX_SPARKS; ++i) {
                sparks[i].active = true;
                sparks[i].x = 172.0f + ((float)(esp_random() % 17) - 8.0f);
                sparks[i].y = 58.0f + ((float)(esp_random() % 15) - 7.0f);
                float ang = (float)i * (6.28318f / MAX_SPARKS) + 0.3f;
                float spd = 18.0f + (float)(esp_random() % 22);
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
            shouldPull = (i == drawChosenIdx && drawT >= 0.78f);
        } else {
            float d = fabsf(cyclicDist(i, scrollPos, nAlb));
            shouldPull = (i == selIdx) && (d < 0.22f || transT > 0.01f);
        }
        float tp = shouldPull ? 1.0f : 0.0f;
        float rate = shouldPull ? 7.5f : 12.0f;
        discPulls[i] += (tp - discPulls[i]) * fminf(1.0f, dt * rate);
    }

    // Smooth background RGB cross-fade (reveals drawn album's color palette as it pulls out!)
    const AlbumInfo& bgAlb = (drawActive && drawT >= 0.44f) ? library.albums[drawChosenIdx] : targetAlb;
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
                if (shuffleMode) buildPlayOrder(tc);
            }
        }
    }

    // Update lively visualizers using real ES8311 PCM audio energy!
    bool eqActive = isActivelyPlaying && armSwing > 0.55f;
    float bands[8];
    audio.getBands(bands);
    viz.update(dt, nowMs, eqActive, audio.getEnergy(), bands, !library.demoMode && audio.playing);

    if (volToastTimer > 0.0f) volToastTimer = fmaxf(0.0f, volToastTimer - dt);
    if (vizToastTimer > 0.0f) vizToastTimer = fmaxf(0.0f, vizToastTimer - dt);
    if (modeToastTimer > 0.0f) modeToastTimer = fmaxf(0.0f, modeToastTimer - dt);
    if (drawToastTimer > 0.0f) drawToastTimer = fmaxf(0.0f, drawToastTimer - dt);

    // Debounced NVS save (~1.2s after last volume press)
    if (volDirty && (nowMs - volLastChangeMs >= 1200)) {
        prefs.putInt("vol", volumePct);
        volDirty = false;
    }

    if (!screenSleeping) {
        renderFrame(nowMs);
        // Gentle frame pacing (~30 FPS during audio playback) so Core 0 FLAC decode & SPI have full headroom
        if (targetMode == MODE_PLAYER && transT >= 0.98f) {
            delay(18);
        }
    } else {
        delay(25);
    }
}
