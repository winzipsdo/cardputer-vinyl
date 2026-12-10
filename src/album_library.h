#pragma once
#include <Arduino.h>
#include <SD.h>
#include <M5GFX.h>
#include <vector>
#include <algorithm>
#include <sys/stat.h>
#include "color_utils.h"
#include "sprite_stacker.h"

struct TrackInfo {
    String path;
    String title;
    uint32_t durationSec = 240; // 0 = not read yet (SD tracks are probed lazily, see ensureDuration)
    uint8_t format = 0; // 0=unknown, 1=FLAC, 2=MP3, 3=WAV
};

struct AlbumInfo {
    String dirPath;
    String title;
    String year;
    uint8_t accentRgb[3] = {245, 158, 11};
    uint8_t softRgb[3]   = {253, 230, 138};
    uint8_t bgTop[3]     = {72, 39, 14};
    uint8_t bgBot[3]     = {14, 10, 8};
    uint8_t labelRgb[3]  = {217, 119, 6};
    uint8_t spineRgb[3]  = {120, 53, 15};
    Rgb565Slice cover;
    std::vector<TrackInfo> tracks;

    uint16_t accent565() const { return rgb565Normal(accentRgb[0], accentRgb[1], accentRgb[2]); }
    uint16_t soft565()   const { return rgb565Normal(softRgb[0], softRgb[1], softRgb[2]); }
};

class AlbumLibrary {
public:
    static constexpr int MAX_ALBUMS = 16;
    static constexpr int MAX_TRACKS = 32;

    std::vector<AlbumInfo> albums;
    bool sdMounted = false;
    bool demoMode = false;

    // Called as each album folder starts loading (0-based index, folder count, album title),
    // so the boot splash can show progress. Keep it cheap: it runs inside the scan.
    void (*onProgress)(int index, int total, const char* title) = nullptr;

    static void parseAlbumFolderName(const String& raw, String& outYear, String& outTitle) {
        String s = raw;
        s.trim();
        outYear = "";
        outTitle = s;
        // Match "YYYY-MM-DD Title", "YYYY.MM.DD Title", "YYYY_MM_DD Title", or "YYYY Title"
        if (s.length() >= 4 && isDigit(s[0]) && isDigit(s[1]) && isDigit(s[2]) && isDigit(s[3])) {
            outYear = s.substring(0, 4);
            int idx = 4;
            // Optional -MM-DD (or _MM_DD / .MM.DD) immediately after YYYY
            if (idx + 6 <= (int)s.length() &&
                (s[idx] == '-' || s[idx] == '_' || s[idx] == '.') &&
                isDigit(s[idx + 1]) && isDigit(s[idx + 2]) &&
                (s[idx + 3] == '-' || s[idx + 3] == '_' || s[idx + 3] == '.') &&
                isDigit(s[idx + 4]) && isDigit(s[idx + 5])) {
                idx += 6;
            }
            // Skip ONLY separators between date and title (never eat digits like "11月的肖邦"!)
            while (idx < (int)s.length() && (s[idx] == ' ' || s[idx] == '_' || s[idx] == '-' || s[idx] == '.')) {
                idx++;
            }
            if (idx < (int)s.length()) {
                outTitle = s.substring(idx);
                outTitle.trim();
            }
        } else if (s.length() >= 3 && isDigit(s[0]) && isDigit(s[1]) && (s[2] == '_' || s[2] == '-' || s[2] == ' ')) {
            outTitle = s.substring(3);
            outTitle.trim();
        }
        if (outTitle.length() == 0) outTitle = raw;
    }

    static String cleanTrackTitle(const String& filename) {
        String s = filename;
        int dot = s.lastIndexOf('.');
        if (dot > 0) s = s.substring(0, dot);

        // Strip trailing "-周杰伦" or " - 周杰伦"
        int dash = s.lastIndexOf("-周杰伦");
        if (dash > 0) s = s.substring(0, dash);
        dash = s.lastIndexOf(" - 周杰伦");
        if (dash > 0) s = s.substring(0, dash);

        // Strip leading track numbers like "01_" or "01. " or "01 - "
        s.trim();
        if (s.length() >= 3 && isDigit(s[0]) && isDigit(s[1]) &&
            (s[2] == '_' || s[2] == '-' || s[2] == '.' || s[2] == ' ')) {
            int i = 2;
            while (i < (int)s.length() && (s[i] == '_' || s[i] == '-' || s[i] == '.' || s[i] == ' ')) i++;
            if (i < (int)s.length()) s = s.substring(i);
        }
        s.trim();
        return s.length() ? s : filename;
    }

    static uint8_t detectFormat(const String& name) {
        String lower = name;
        lower.toLowerCase();
        if (lower.endsWith(".flac")) return 1;
        if (lower.endsWith(".mp3"))  return 2;
        if (lower.endsWith(".wav"))  return 3;
        return 0;
    }

    static uint32_t probeDuration(const String& path, uint8_t fmt) {
        File f = SD.open(path);
        if (!f) return 240;
        uint32_t dur = 240;
        size_t fsize = f.size();
        if (fmt == 1) {
            // Parse FLAC STREAMINFO header (exact duration!)
            uint8_t hdr[42];
            if (f.read(hdr, sizeof(hdr)) == sizeof(hdr) &&
                hdr[0] == 'f' && hdr[1] == 'L' && hdr[2] == 'a' && hdr[3] == 'C') {
                // STREAMINFO block starts at offset 8
                uint64_t val = 0;
                for (int i = 0; i < 8; ++i) val = (val << 8) | hdr[18 + i];
                uint32_t sr = (uint32_t)((val >> 44) & 0xFFFFF);
                uint64_t samples = val & 0xFFFFFFFFFULL;
                if (sr > 0 && samples > 0) dur = (uint32_t)(samples / sr);
            }
        } else if (fmt == 3) {
            // WAV header
            uint8_t hdr[44];
            if (f.read(hdr, sizeof(hdr)) == sizeof(hdr) && memcmp(hdr, "RIFF", 4) == 0) {
                uint32_t byteRate = hdr[28] | (hdr[29] << 8) | (hdr[30] << 16) | (hdr[31] << 24);
                if (byteRate > 0 && fsize > 44) dur = (fsize - 44) / byteRate;
            }
        } else if (fmt == 2) {
            // Rough MP3 duration estimate assuming ~256kbps
            if (fsize > 16000) dur = fsize / 32000;
        }
        f.close();
        return dur < 5 ? 180 : dur;
    }

    // Reading a duration costs one file open, so it is not done for every track at boot:
    // call this just before a track's duration is needed (when it starts playing).
    static void ensureDuration(TrackInfo& tr) {
        if (tr.durationSec == 0 && tr.path.length()) tr.durationSec = probeDuration(tr.path, tr.format);
    }

    static void setPresetThemeAndCover(AlbumInfo& alb, int fallbackIdx) {
        const uint16_t outline = swap565(12, 10, 14);
        alb.cover.alloc(36, 36);
        Rgb565Slice& s = alb.cover;

        // Exact matching for Jay Chou's 2000-2008 9 classic albums
        // (check 依然范特西 before 范特西!)
        int style = fallbackIdx % 9;
        String tLower = alb.title;
        tLower.toLowerCase();
        if (tLower == "jay" || alb.year == "2000") style = 0;
        else if (alb.title.indexOf("依然") >= 0 || alb.year == "2006") style = 6;
        else if (alb.title.indexOf("范特西") >= 0 || alb.year == "2001") style = 1;
        else if (alb.title.indexOf("八度") >= 0 || alb.year == "2002") style = 2;
        else if (alb.title.indexOf("叶惠美") >= 0 || alb.title.indexOf("葉惠美") >= 0 || alb.year == "2003") style = 3;
        else if (alb.title.indexOf("七里香") >= 0 || alb.year == "2004") style = 4;
        else if (alb.title.indexOf("肖邦") >= 0 || alb.title.indexOf("蕭邦") >= 0 || alb.title.indexOf("萧邦") >= 0 || alb.year == "2005") style = 5;
        else if (alb.title.indexOf("我很忙") >= 0 || alb.year == "2007") style = 7;
        else if (alb.title.indexOf("魔杰座") >= 0 || alb.title.indexOf("魔傑座") >= 0 || alb.year == "2008") style = 8;

        if (style == 0) { // 2000 Jay 同名专辑 (冷冽天蓝 + 鸭舌帽极简剪影)
            uint8_t ac[3] = {56, 189, 248}, sf[3] = {186, 230, 253}, bt[3] = {18, 46, 68}, bb[3] = {8, 13, 20}, lb[3] = {2, 132, 199}, sp[3] = {14, 74, 110};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(28, 76, 112));
            s.fillRect(1, 1, 34, 14, swap565(56, 128, 175));
            // Classic sideways cap + silhouette
            s.fillCircle(17, 15, 7, swap565(18, 32, 48));
            s.fillRect(10, 14, 17, 3, swap565(224, 242, 254)); // cap visor
            s.fillRect(11, 21, 14, 14, swap565(15, 23, 42));
            // Minimalist "JAY" accent pixels
            s.fillRect(5, 5, 10, 2, swap565(186, 230, 253));
            s.strokeRect(1, 1, 34, 34, swap565(125, 211, 252));
        } else if (style == 1) { // 2001 范特西 (经典红卫衣 + 金条)
            uint8_t ac[3] = {239, 68, 68}, sf[3] = {252, 165, 165}, bt[3] = {74, 16, 20}, bb[3] = {11, 10, 15}, lb[3] = {220, 38, 38}, sp[3] = {153, 27, 27};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(145, 22, 26));
            s.fillRect(1, 1, 34, 12, swap565(178, 28, 32));
            s.fillCircle(18, 16, 9, swap565(220, 42, 42));
            s.fillRect(8, 16, 20, 19, swap565(205, 34, 34));
            s.fillCircle(18, 17, 5, swap565(24, 10, 12));
            s.fillRect(5, 4, 26, 2, swap565(253, 224, 71));
            s.strokeRect(1, 1, 34, 34, swap565(248, 113, 113));
        } else if (style == 2) { // 2002 八度空间 (深蓝金属八边形)
            uint8_t ac[3] = {96, 165, 250}, sf[3] = {191, 219, 254}, bt[3] = {20, 38, 66}, bb[3] = {9, 12, 20}, lb[3] = {37, 99, 235}, sp[3] = {30, 58, 138};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(22, 34, 56));
            s.fillRect(1, 1, 34, 16, swap565(30, 48, 78));
            s.strokeCircle(18, 18, 11, swap565(147, 197, 253), 1.4f);
            s.strokeCircle(18, 18, 6, swap565(96, 165, 250), 1.2f);
            s.drawLine(7, 18, 29, 18, swap565(59, 130, 246));
            s.drawLine(18, 7, 18, 29, swap565(59, 130, 246));
            s.fillCircle(18, 18, 3, swap565(224, 242, 254));
            s.strokeRect(1, 1, 34, 34, swap565(147, 197, 253));
        } else if (style == 3) { // 2003 叶惠美 (复古油画金框)
            uint8_t ac[3] = {245, 158, 11}, sf[3] = {253, 230, 138}, bt[3] = {72, 39, 14}, bb[3] = {14, 10, 8}, lb[3] = {217, 119, 6}, sp[3] = {120, 53, 15};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(88, 42, 14));
            s.strokeRect(3, 3, 30, 30, swap565(245, 158, 11));
            s.strokeRect(5, 5, 26, 26, swap565(180, 83, 9));
            s.fillCircle(18, 16, 7, swap565(146, 74, 24));
            s.fillRect(11, 16, 14, 11, swap565(120, 58, 18));
            s.fillCircle(18, 15, 3, swap565(253, 230, 138));
            s.fillRect(14, 19, 8, 8, swap565(45, 22, 10));
            s.strokeRect(1, 1, 34, 34, swap565(251, 191, 36));
        } else if (style == 4) { // 2004 七里香 (夏日青绿 + 暖阳茉莉)
            uint8_t ac[3] = {52, 211, 153}, sf[3] = {167, 243, 208}, bt[3] = {12, 66, 50}, bb[3] = {8, 16, 14}, lb[3] = {16, 185, 129}, sp[3] = {6, 95, 70};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(6, 95, 70));
            s.fillRect(1, 1, 34, 14, swap565(16, 135, 98));
            s.fillCircle(27, 8, 6, swap565(254, 243, 199));
            s.fillRect(7, 17, 10, 4, swap565(52, 211, 153));
            s.fillRect(17, 21, 10, 4, swap565(16, 185, 129));
            s.fillCircle(14, 14, 3, swap565(236, 253, 245));
            s.fillCircle(21, 18, 2.5f, swap565(255, 255, 255));
            s.strokeRect(1, 1, 34, 34, swap565(110, 231, 183));
        } else if (style == 5) { // 2005 11月的肖邦 (威尼斯夜蓝 + 金月琴键)
            uint8_t ac[3] = {234, 179, 8}, sf[3] = {254, 240, 138}, bt[3] = {24, 32, 68}, bb[3] = {9, 10, 18}, lb[3] = {202, 138, 4}, sp[3] = {30, 58, 138};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(23, 37, 84));
            s.fillRect(1, 1, 34, 16, swap565(30, 58, 138));
            s.fillCircle(18, 10, 4, swap565(250, 204, 21));
            s.fillRect(5, 21, 26, 9, swap565(248, 250, 252));
            for (int i = 0; i < 6; ++i) {
                if (i == 2) continue;
                s.fillRect(8 + i * 4, 21, 2, 5, swap565(15, 23, 42));
            }
            s.strokeRect(1, 1, 34, 34, swap565(250, 204, 21));
        } else if (style == 6) { // 2006 依然范特西 (胶片暖橙红 + 复古城市暗影)
            uint8_t ac[3] = {251, 146, 60}, sf[3] = {254, 215, 170}, bt[3] = {68, 28, 18}, bb[3] = {12, 10, 12}, lb[3] = {234, 88, 12}, sp[3] = {124, 45, 18};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(42, 22, 24));
            s.fillRect(1, 1, 34, 16, swap565(194, 65, 12));
            s.fillRect(1, 11, 34, 8, swap565(249, 115, 22));
            // Retro skyline buildings + glowing window pixels
            s.fillRect(3, 18, 7, 16, swap565(24, 16, 20));
            s.fillRect(11, 13, 9, 21, swap565(18, 12, 16));
            s.fillRect(21, 16, 11, 18, swap565(24, 16, 20));
            s.fillRect(13, 16, 2, 2, swap565(254, 240, 138));
            s.fillRect(17, 20, 2, 2, swap565(254, 240, 138));
            s.fillRect(24, 21, 2, 2, swap565(254, 215, 170));
            s.strokeRect(1, 1, 34, 34, swap565(251, 146, 60));
        } else if (style == 7) { // 2007 我很忙 (西部牛仔沙金 + 牛仔帽星章)
            uint8_t ac[3] = {217, 164, 65}, sf[3] = {254, 243, 199}, bt[3] = {74, 52, 22}, bb[3] = {15, 12, 8}, lb[3] = {180, 120, 32}, sp[3] = {113, 75, 26};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(152, 108, 48));
            s.fillRect(1, 1, 34, 14, swap565(214, 168, 86));
            // Cowboy hat silhouette
            s.fillRect(6, 18, 24, 3, swap565(62, 34, 14));
            s.fillRect(11, 11, 14, 7, swap565(78, 44, 18));
            s.fillRect(11, 16, 14, 2, swap565(234, 179, 8)); // gold hatband
            // Sheriff star badge
            s.fillCircle(18, 27, 3, swap565(254, 240, 138));
            s.strokeRect(1, 1, 34, 34, swap565(253, 224, 71));
        } else { // 2008 魔杰座 (奇幻紫金 + 魔术高礼帽 + 红心纸牌)
            uint8_t ac[3] = {192, 132, 252}, sf[3] = {233, 213, 255}, bt[3] = {54, 22, 78}, bb[3] = {12, 8, 20}, lb[3] = {147, 51, 234}, sp[3] = {88, 28, 135};
            memcpy(alb.accentRgb, ac, 3); memcpy(alb.softRgb, sf, 3); memcpy(alb.bgTop, bt, 3);
            memcpy(alb.bgBot, bb, 3); memcpy(alb.labelRgb, lb, 3); memcpy(alb.spineRgb, sp, 3);
            s.fillRect(1, 1, 34, 34, swap565(46, 16, 72));
            s.fillRect(1, 1, 34, 14, swap565(76, 29, 120));
            // Magician top hat
            s.fillRect(8, 18, 20, 2, swap565(18, 14, 26));
            s.fillRect(12, 8, 12, 10, swap565(24, 18, 36));
            s.fillRect(12, 16, 12, 2, swap565(239, 68, 68)); // red hat ribbon
            // Floating playing card + magic sparkles
            s.fillRect(22, 22, 8, 10, swap565(248, 250, 252));
            s.fillRect(25, 25, 2, 3, swap565(220, 38, 38));
            s.setPx(7, 8, swap565(253, 224, 71));
            s.setPx(28, 9, swap565(233, 213, 255));
            s.setPx(9, 26, swap565(253, 224, 71));
            s.strokeRect(1, 1, 34, 34, swap565(192, 132, 252));
        }
        s.addOutline(outline);
    }

    // Copy 34x34 decoded pixels into the 36x36 cover slice and outline it
    static void applyCoverPixels(AlbumInfo& alb, const uint16_t* px34) {
        for (int y = 0; y < 34; ++y) {
            for (int x = 0; x < 34; ++x) {
                uint16_t px = px34[y * 34 + x];
                alb.cover.setPx(x + 1, y + 1, px == 0 ? 0x0100 : px);
            }
        }
        alb.cover.addOutline(swap565(12, 10, 14));
    }

    // ---- Decoded-cover cache -------------------------------------------------------------
    // Decoding a cover.jpg takes about half a second per album at boot. After the first
    // decode the 34x34 result is kept next to the image as a small hidden file and reused
    // until the image's size changes.
    //   bytes 0..3  "VCC1"
    //   bytes 4..7  size of the source image file (little endian)
    //   then        34*34 pixels, as decoded (byte-swapped RGB565)
    static constexpr const char* COVER_CACHE_NAME = ".vinylcover";
    static constexpr size_t COVER_PX_BYTES = 34 * 34 * 2;

    // Size of a file on the card without opening it; 0 if it cannot be read
    static uint32_t fileSizeOnCard(const String& path) {
        struct stat st;
        String full = String("/sd") + path; // SD.begin() mounts the card at /sd
        if (stat(full.c_str(), &st) == 0) return (uint32_t)st.st_size;
        File f = SD.open(path);
        if (!f) return 0;
        uint32_t sz = (uint32_t)f.size();
        f.close();
        return sz;
    }

    // found[]: the album's cover image files, as for tryLoadCoverImage()
    static bool tryLoadCoverCache(AlbumInfo& alb, const String& cachePath, const String found[]) {
        if (!cachePath.length()) return false;
        File f = SD.open(cachePath);
        if (!f) return false;
        uint8_t hdr[8];
        bool ok = f.size() == 8 + COVER_PX_BYTES && f.read(hdr, 8) == 8 && memcmp(hdr, "VCC1", 4) == 0;
        uint16_t* px = ok ? (uint16_t*)malloc(COVER_PX_BYTES) : nullptr;
        ok = px && f.read((uint8_t*)px, COVER_PX_BYTES) == COVER_PX_BYTES;
        f.close();
        if (ok) {
            // Still the same image? (a replaced cover.jpg has a different size)
            const uint32_t srcSize = hdr[4] | (hdr[5] << 8) | (hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
            ok = false;
            for (int ci = 0; ci < COVER_NAME_COUNT && !ok; ++ci) {
                if (found[ci].length()) ok = srcSize != 0 && fileSizeOnCard(found[ci]) == srcSize;
            }
        }
        if (ok) applyCoverPixels(alb, px);
        free(px);
        return ok;
    }

    // Best effort: a read-only or full card just means the cover is decoded again next boot
    static void writeCoverCache(const String& cachePath, const String& srcPath, const uint16_t* px34) {
        const uint32_t srcSize = fileSizeOnCard(srcPath);
        if (!srcSize) return;
        File f = SD.open(cachePath, FILE_WRITE);
        if (!f) return;
        const uint8_t hdr[8] = {'V', 'C', 'C', '1', (uint8_t)srcSize, (uint8_t)(srcSize >> 8),
                                (uint8_t)(srcSize >> 16), (uint8_t)(srcSize >> 24)};
        const bool ok = f.write(hdr, 8) == 8 && f.write((const uint8_t*)px34, COVER_PX_BYTES) == COVER_PX_BYTES;
        f.close();
        if (!ok) SD.remove(cachePath);
    }

    // rawPath: the album's cover.raw as found in its directory listing ("" if it has none)
    static bool tryLoadCoverRaw(AlbumInfo& alb, const String& rawPath) {
        if (!rawPath.length()) return false;
        File f = SD.open(rawPath);
        if (!f) return false;
        const size_t imgBytes = 34 * 34 * 2;
        if (f.size() < imgBytes) { f.close(); return false; }

        uint16_t* tmp = (uint16_t*)malloc(imgBytes);
        if (!tmp) { f.close(); return false; }
        f.read((uint8_t*)tmp, imgBytes);

        // Optional 6-byte theme color footer (accent RGB + bgTop RGB)
        if (f.size() >= imgBytes + 6) {
            uint8_t theme[6];
            if (f.read(theme, 6) == 6) {
                memcpy(alb.accentRgb, theme, 3);
                memcpy(alb.labelRgb, theme, 3);
                alb.softRgb[0] = (uint8_t)min(255, (int)theme[0] + 65);
                alb.softRgb[1] = (uint8_t)min(255, (int)theme[1] + 65);
                alb.softRgb[2] = (uint8_t)min(255, (int)theme[2] + 65);
                memcpy(alb.bgTop, theme + 3, 3);
                memcpy(alb.spineRgb, theme + 3, 3);
            }
        }
        f.close();

        applyCoverPixels(alb, tmp);
        free(tmp);
        return true;
    }

    static bool probeImageSize(const String& path, bool isPng, int& outW, int& outH) {
        File f = SD.open(path);
        if (!f) return false;
        outW = 0; outH = 0;
        if (isPng) {
            uint8_t hdr[24];
            if (f.read(hdr, 24) == 24 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G') {
                outW = (hdr[16] << 24) | (hdr[17] << 16) | (hdr[18] << 8) | hdr[19];
                outH = (hdr[20] << 24) | (hdr[21] << 16) | (hdr[22] << 8) | hdr[23];
            }
        } else {
            // Minimal JPEG SOF0/SOF1/SOF2 marker scanner
            uint8_t b0 = f.read(), b1 = f.read();
            if (b0 == 0xFF && b1 == 0xD8) {
                while (f.available()) {
                    int m = f.read();
                    if (m != 0xFF) continue;
                    while (m == 0xFF && f.available()) m = f.read();
                    if (m == 0xD9 || m == 0xDA) break; // EOI or SOS
                    uint8_t lenBuf[2];
                    if (f.read(lenBuf, 2) != 2) break;
                    uint16_t segLen = (lenBuf[0] << 8) | lenBuf[1];
                    if (segLen < 2) break;
                    if (m == 0xC0 || m == 0xC1 || m == 0xC2) {
                        uint8_t sof[5];
                        if (f.read(sof, 5) == 5) {
                            outH = (sof[1] << 8) | sof[2];
                            outW = (sof[3] << 8) | sof[4];
                        }
                        break;
                    }
                    f.seek(f.position() + segLen - 2);
                }
            }
        }
        f.close();
        return (outW > 0 && outH > 0);
    }

    // Cover image file names, in order of preference
    static constexpr int COVER_NAME_COUNT = 5;
    static const char* coverName(int i) {
        static const char* const kNames[COVER_NAME_COUNT] = {"cover.jpg", "cover.jpeg", "cover.png", "cover.bmp", "folder.jpg"};
        return kNames[i];
    }

    // found[i]: full path of the album's coverName(i) file from its directory listing ("" if absent)
    static bool tryLoadCoverImage(AlbumInfo& alb, M5GFX& display, const String found[COVER_NAME_COUNT]) {
        for (int ci = 0; ci < COVER_NAME_COUNT; ++ci) {
            const String& p = found[ci];
            if (!p.length()) continue;
            M5Canvas tmp(&display);
            tmp.setColorDepth(16);
            if (!tmp.createSprite(34, 34)) continue;
            tmp.fillScreen(TFT_BLACK);
            bool ok = false;
            String lp = p; lp.toLowerCase();
            int imgW = 0, imgH = 0;
            float scale = 1.0f;
            if (lp.endsWith(".png")) {
                if (probeImageSize(p, true, imgW, imgH)) scale = 34.0f / (float)min(imgW, imgH);
                ok = tmp.drawPngFile((fs::FS&)SD, p.c_str(), 0, 0, 34, 34, 0, 0, scale, scale);
            } else if (lp.endsWith(".bmp")) {
                ok = tmp.drawBmpFile((fs::FS&)SD, p.c_str(), 0, 0);
            } else {
                if (probeImageSize(p, false, imgW, imgH)) scale = 34.0f / (float)min(imgW, imgH);
                ok = tmp.drawJpgFile((fs::FS&)SD, p.c_str(), 0, 0, 34, 34, 0, 0, scale, scale);
            }
            if (ok) {
                const uint16_t* buf = (const uint16_t*)tmp.getBuffer();
                applyCoverPixels(alb, buf);
                writeCoverCache(alb.dirPath + "/" + COVER_CACHE_NAME, p, buf);
                tmp.deleteSprite();
                return true;
            }
            tmp.deleteSprite();
        }
        return false;
    }

    void scanFromBaseDir(const String& baseDir, M5GFX& display) {
        File root = SD.open(baseDir);
        if (!root || !root.isDirectory()) return;

        // getNextFileName() only reads the directory; openNextFile() would also stat and open
        // every entry, and each of those walks the path on the card again.
        std::vector<String> subDirs;
        for (;;) {
            bool isDir = false;
            String full = root.getNextFileName(&isDir);
            if (!full.length()) break;
            if (!isDir) continue;
            String baseName = full.substring(full.lastIndexOf('/') + 1);
            if (baseName.startsWith(".") || baseName.equalsIgnoreCase("System Volume Information")) continue;
            subDirs.push_back((baseDir == "/") ? ("/" + baseName) : (baseDir + "/" + baseName));
        }
        root.close();

        std::sort(subDirs.begin(), subDirs.end());

        int dirIdx = 0;
        for (const String& dirPath : subDirs) {
            if ((int)albums.size() >= MAX_ALBUMS) break;
            const int thisIdx = dirIdx++;
            File d = SD.open(dirPath);
            if (!d || !d.isDirectory()) continue;

            AlbumInfo alb;
            alb.dirPath = dirPath;
            int slash = dirPath.lastIndexOf('/');
            String folderName = (slash >= 0) ? dirPath.substring(slash + 1) : dirPath;
            parseAlbumFolderName(folderName, alb.year, alb.title);
            if (onProgress) onProgress(thisIdx, (int)subDirs.size(), alb.title.c_str());

            // One pass over the folder: collect tracks and note which cover files exist.
            // No file is opened here; durations are read when a track starts playing.
            String coverRaw, coverCache;
            String coverImgs[COVER_NAME_COUNT];
            for (;;) {
                bool isDir = false;
                String full = d.getNextFileName(&isDir);
                if (!full.length()) break;
                if (isDir) continue;
                String baseFn = full.substring(full.lastIndexOf('/') + 1);
                if (baseFn == COVER_CACHE_NAME) { coverCache = dirPath + "/" + baseFn; continue; }
                if (baseFn.startsWith(".")) continue;
                uint8_t fmt = detectFormat(baseFn);
                if (fmt != 0) {
                    if ((int)alb.tracks.size() < MAX_TRACKS) {
                        TrackInfo tr;
                        tr.path = dirPath + "/" + baseFn;
                        tr.title = cleanTrackTitle(baseFn);
                        tr.format = fmt;
                        tr.durationSec = 0;
                        alb.tracks.push_back(tr);
                    }
                    continue;
                }
                if (baseFn.equalsIgnoreCase("cover.raw")) {
                    coverRaw = dirPath + "/" + baseFn;
                } else {
                    for (int ci = 0; ci < COVER_NAME_COUNT; ++ci) {
                        if (baseFn.equalsIgnoreCase(coverName(ci))) coverImgs[ci] = dirPath + "/" + baseFn;
                    }
                }
            }
            d.close();

            if (!alb.tracks.empty()) {
                std::sort(alb.tracks.begin(), alb.tracks.end(),
                          [](const TrackInfo& a, const TrackInfo& b) { return a.path < b.path; });
                setPresetThemeAndCover(alb, (int)albums.size());
                if (!tryLoadCoverRaw(alb, coverRaw) && !tryLoadCoverCache(alb, coverCache, coverImgs)) {
                    tryLoadCoverImage(alb, display, coverImgs);
                }
                albums.push_back(std::move(alb));
            }
        }
    }

    void populateDemoAlbums() {
        demoMode = true;
        const char* titles[] = {"Jay", "范特西", "八度空间", "叶惠美", "七里香", "11月的肖邦", "依然范特西", "我很忙", "魔杰座"};
        const char* years[]  = {"2000", "2001", "2002", "2003", "2004", "2005", "2006", "2007", "2008"};
        const char* demoTracks[9][4] = {
            {"可爱女人", "星晴", "龙卷风", "黑色幽默"},
            {"爱在西元前", "简单爱", "双截棍", "上海一九四三"},
            {"半兽人", "半岛铁盒", "暗号", "回到过去"},
            {"以父之名", "晴天", "东风破", "三年二班"},
            {"我的地盘", "七里香", "借口", "搁浅"},
            {"夜曲", "发如雪", "枫", "一路向北"},
            {"夜的第七章", "听妈妈的话", "千里之外", "退后"},
            {"牛仔很忙", "彩虹", "青花瓷", "蒲公英的约定"},
            {"龙战骑士", "给我一首歌的时间", "稻香", "兰亭序"}
        };
        for (int i = 0; i < 9; ++i) {
            AlbumInfo alb;
            alb.title = titles[i];
            alb.year = years[i];
            setPresetThemeAndCover(alb, i);
            for (int t = 0; t < 4; ++t) {
                TrackInfo tr;
                tr.title = demoTracks[i][t];
                tr.durationSec = 240 + t * 25;
                alb.tracks.push_back(tr);
            }
            albums.push_back(std::move(alb));
        }
    }

    void load(M5GFX& display, bool sdOk) {
        sdMounted = sdOk;
        albums.clear();
        if (sdMounted) {
            if (SD.exists("/music")) scanFromBaseDir("/music", display);
            if (albums.empty()) scanFromBaseDir("/", display);
        }
        if (albums.empty()) {
            populateDemoAlbums();
        }
    }
};
