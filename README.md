# Cardputer Vinyl 🎵

A **Sprite-Stacking 3D Pixel-Art Vinyl Record Player** firmware for the **M5Stack Cardputer-Adv** (`ESP32-S3FN8`, no PSRAM, `ES8311` audio codec + 3.5mm headphone jack + `TCA8418` keyboard + 240×135 `ST7789V2` LCD).

一款运行在 **M5Stack Cardputer-Adv** 上的 **伪 3D 像素切片堆叠（Sprite Stacking）黑胶唱片机** 固件，支持本地无损 FLAC / MP3 / WAV 播放、丝滑 3D 抽碟落盘过渡动画、3 款实时响应音频的灵动像素动效以及原生中文歌名显示。

---

## ✨ Features / 特性

* **Apple-Music-Style Cover Flow Album Picker (default, `C` to toggle)**：
  * Upright covers on a concave arc: the centre cover faces you, side covers swing ~69° inward under a short lens (near edge clearly taller than the far edge) with a thin spine in the album's colour, the row wraps around, the focused cover gently floats, and a title / subtitle caption sits underneath.
  * Pure per-column perspective texture mapping (no GPU); on `Enter` the record slides out of the centre sleeve and flies onto the turntable.
* **Sprite Stacking Fake-3D Pixel Art (No GPU / No PSRAM)**：
  * Fixed-point nearest-neighbor slice-stacking engine rendering directly into a 240×135 16-bit RGB565 framebuffer.
  * 3D stacked walnut turntable cabinet, spinning metallic strobe platter, album-colored vinyl disc, and animated 3D tonearm that lifts/drops smoothly on pause/play.
  * Critically-damped infinite cyclic album shelf with per-album smooth vinyl slide-out/tuck-in, **Walnut Record Crate-Digging Blind Draw (`R`)** (flips upright sleeves forward one-by-one inside a wooden record crate and pulls the chosen album straight up out of the V-gap!), and a 4-stage choreographed **Shelf → Turntable** transition (`Pull Vinyl → Deck Enters → Vinyl Drops onto Spindle → Tonearm Lowers`).
* **Lossless & Compressed Audio via ES8311 (Core 0 Dedicated Task)**：
  * Supports **16-bit / 44.1kHz FLAC**, **MP3**, and **WAV** from FAT32 microSD cards (`SCK=40, MISO=39, MOSI=14, CS=12`).
  * Automatically switches between the onboard 1W speaker and 3.5mm headphone jack.
* **3 Switchable Real-Time 256-Point FFT Audio Visualizers (`V` key)**：
  1. **Tri-Band FFT Silk Ribbon + Beat Notes (Default)** — dual-layer glowing silk wave driven in real time by separate Bass (`86–430 Hz`), Mid/Vocal (`430 Hz–3 kHz`), and Treble (`3–10.6 kHz`) FFT bands, with beat-triggered floating pixel notes (`♪`).
  2. **Logarithmic dB Vintage Analog VU Meter** — warm backlit hi-fi VU scale driven by true RMS dB + transient kick ballistics.
  3. **Liquid 25-Band Log-Spaced Real FFT OLED Spectrum** — true `86 Hz → 10.6 kHz` Hann-windowed Radix-2 FFT dot-matrix bars with gravity-falling peak dots.
* **Smart Library & Cover Art**：
  * Native Simplified Chinese rendering via `M5GFX` (`efontCN_12`).
  * Automatically extracts year & title from folder names like `2001-09-14 范特西` and cleans track titles.
  * Auto-scales any square baseline `cover.jpg` / `cover.png` (or pre-baked `cover.raw`) onto the 3D vinyl sleeve; includes 9 handcrafted built-in pixel-art covers & color themes for classic 2000–2008 Jay Chou albums (plus automatic Demo Mode when no SD card is inserted).
* **Live DJ Vinyl Scratching (Key + BMI270 6-Axis Gyro)**：
  * Captures a live 16 KB PCM ring buffer of the currently playing song for genuine forward/reverse pitch-shifted scratching with zero external sound samples.
  * Hold **`J`** (Baby Scratch), **`K`** (Chirp Cut), **`L`** (Vinyl Brake + motor spin-up recovery), or **`H`** (twist/flick Cardputer-Adv using the built-in **BMI270 IMU** to hand-scratch the vinyl!), complete with stylus pixel sparks and live platter speed readout.
* **Thoughtful Everyday UX**：
  * **Default Shuffle Mode** (hardware TRNG Fisher-Yates shuffle per album, toggleable with `M`).
  * **Safe 10% Initial Volume** with **velocity-sensitive stepping** (`±2%` slow fine-tune, `±5%` medium, `±10%` fast rapid tap).
  * **NVS Persistence**: remembers your last volume, last album, and last playing track across reboots.
  * **Screen-Off Background Playback (`B` key)** to save battery while listening.
  * **4-Stage Idle Auto Power-Saving (when not playing)**: 30s CPU `80 MHz` + low-FPS cruise → 60s dim backlight → 120s auto `Display.sleep()` → 5 min ultra-low-power deep sleep (wake instantly with any keyboard key or orange `BTN 0`).

---

## 🖥️ Online Preview / 在线互动预览

![Cover Flow album picker: perspective side covers, record slides out onto the turntable](docs/coverflow.gif)

![Cardputer Vinyl preview: album shelf, crate-digging draw, turntable and visualizers](docs/preview.gif)

👉 **[Try it live in your browser / 点击在线试玩 3D 黑胶唱机](https://winzipsdo.github.io/cardputer-vinyl/)**

You can also open [`index.html`](index.html) locally in any browser (zero build step, zero external dependencies) to preview the exact 240×135 Sprite-Stacking 3D turntable, transitions, and all 3 visualizers.

---

## ⌨️ Controls / 按键说明

| Screen | Key | Action |
| :--- | :--- | :--- |
| **Album Shelf** | `,` (`←`) / `/` (`→`) or `A` / `D` | Switch albums smoothly (infinite cyclic) |
| **Album Shelf** | `R` | **Walnut Crate-Digging Blind Draw** (flip upright vinyls & pull one straight up!) |
| **Album Shelf** | `C` | Toggle **Cover Flow** (default) ↔ classic 3D sprite-stacked shelf (remembered across reboots) |
| **Album Shelf** | `Enter` (`ok ↵`) / `Space` | Start 3D vinyl drop-in transition & play |
| **Album Shelf** | `` ` `` (`esc`) / `del` | Open 2-page **Controls Guide Menu** (`←`/`→` flip page, `Esc` close) |
| **Player** | `Space` / `Enter` | Play / Pause (raises/lowers 3D tonearm) |
| **Player** | `;` (`↑`) / `.` (`↓`) or `W` / `S` | Previous / Next track in queue |
| **Player** | `V` | Cycle visualizers (Silk Wave → VU Meter → Dot Spectrum) |
| **Player** | `M` | Toggle Shuffle (`SHF`) / Sequential (`SEQ`) |
| **Player** | `=` (`+`) / `-` | Volume up / down (adaptive ±2% / ±5% / ±10%) |
| **Player** | `J` / `K` (hold) | Live DJ **Baby Scratch** / **Chirp Cut** on current song |
| **Player** | `L` (hold) | **Vinyl Brake** (slow stop & motor spin-up on release) |
| **Player** | `H` (hold + twist) | **BMI270 Gyro Hand-Scratch** (twist device to spin vinyl) |
| **Player** | `B` | Deep sleep screen (`Display.sleep()`) while playing in background |
| **Player** | `Q` / `E` / `R` | Inspect 3D angle / Reset default angle |
| **Player** | `` ` `` (`esc`) / `del` | Retract tonearm & return to 3D album shelf |

---

## 💾 microSD Card Structure / SD 卡目录结构

Format your microSD card as **FAT32** and place album folders under `/music/` (or directly in `/`):

```text
/music/
  ├── 2001-09-14 范特西/
  │   ├── cover.jpg            # Optional: any square Baseline JPG/PNG (auto-scaled)
  │   ├── 爱在西元前-周杰伦.flac
  │   └── 双截棍-周杰伦.flac
  └── 2004-08-03 七里香/
      ├── cover.jpg            # Optional
      └── 七里香-周杰伦.flac
```

Optional helper script to sync albums and pre-convert high-quality `34×34` RGB565 `cover.raw` + extracted theme colors:

```bash
python3 tools/prepare_sd.py --sd /Volumes/YOUR_SD "/path/to/2001-09-14 范特西"
```

---

## ⚡ Flash from your browser / 网页一键刷机

No toolchain needed: open **[winzipsdo.github.io/cardputer-vinyl/flash](https://winzipsdo.github.io/cardputer-vinyl/flash/)** in desktop Chrome or Edge, plug in the Cardputer-Adv and click **Install**. Prebuilt `.bin` files are also on the [Releases](https://github.com/winzipsdo/cardputer-vinyl/releases) page (`*-factory.bin` goes to `0x0`).

不用装任何工具：用电脑上的 Chrome / Edge 打开 **[网页刷机页](https://winzipsdo.github.io/cardputer-vinyl/flash/)**，插上 Cardputer-Adv，点 **连接并刷机** 即可。也可以到 [Releases](https://github.com/winzipsdo/cardputer-vinyl/releases) 下载编译好的固件（`*-factory.bin` 烧到 `0x0`）。

---

## 🛠️ Build & Flash / 编译与烧录

Requires [PlatformIO](https://platformio.org/):

```bash
# Build firmware
pio run

# Flash to Cardputer-Adv (hold BTN 0 / G0 while plugging USB if port doesn't enumerate)
pio run -t upload
```

> **Cardputer-Adv Charging Tip**: Flip the side power switch to **ON** and use a standard 5V **USB-A to USB-C** cable when charging the internal battery (press `B` to sleep the screen while charging).

---

## 📄 License

[MIT](LICENSE)
