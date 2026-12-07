#pragma once
#include <Arduino.h>
#include <M5Cardputer.h>
#include <AudioFileSourceSD.h>
#include <AudioFileSourceBuffer.h>
#include <AudioGeneratorFLAC.h>
#include <AudioGeneratorMP3.h>
#include <AudioGeneratorWAV.h>
#include <AudioOutput.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <math.h>

class AudioOutputM5CardputerSpeaker : public AudioOutput {
public:
    static constexpr size_t SCRATCH_RING_LEN = 8192; // 16 KB @ 22.05kHz mono (~0.37s real song audio)
    static constexpr size_t SCRATCH_RING_MASK = SCRATCH_RING_LEN - 1;
    static constexpr size_t SCOPE_LEN = 256;         // 256 samples @ 22.05kHz (~11.6ms) for real scope & FFT

    volatile float liveEnergy = 0.0f;
    volatile float liveBands[8] = {0};

    // Lock-free double-buffered 256-sample real PCM snapshot for Core 1 scope & FFT
    int16_t scopeBuf[2][SCOPE_LEN];
    volatile uint8_t scopeReadyIdx = 0;
    volatile uint32_t scopeSeq = 0;

    // Ring buffer storing recent real decoded audio for genuine live vinyl scratching
    int16_t scratchRing[SCRATCH_RING_LEN];
    volatile size_t ringWritePos = 0;
    volatile size_t ringFilled = 0;

    AudioOutputM5CardputerSpeaker(m5::Speaker_Class* m5sound, uint8_t ch = 0)
        : _m5sound(m5sound), _ch(ch) {
        memset(scratchRing, 0, sizeof(scratchRing));
        memset(scopeBuf, 0, sizeof(scopeBuf));
    }

    bool begin() override {
        _triIndexPos = 0;
        _triIdx = 0;
        return true;
    }

    bool SetRate(int hz) override {
        hertz = hz;
        return true;
    }

    int getRate() const { return hertz > 0 ? hertz : 44100; }

    void resetScratchRing() {
        ringWritePos = 0;
        ringFilled = 0;
        _decimToggle = 0;
        _scopeWritePos = 0;
        memset(scratchRing, 0, sizeof(scratchRing));
        memset(scopeBuf, 0, sizeof(scopeBuf));
    }

    bool ConsumeSample(int16_t sample[2]) override {
        if (_triIndexPos >= TRI_BUF_SIZE) {
            if (_m5sound->isPlaying(_ch) >= 2) {
                return false; // Both DMA slots full, let AudioTask yield
            }
            flush();
        }
        int16_t l = sample[0];
        int16_t r = sample[1];
        _triBuf[_triIdx][_triIndexPos]     = l;
        _triBuf[_triIdx][_triIndexPos + 1] = r;
        _triIndexPos += 2;

        // Lightweight real-time amplitude capture + 2:1 mono capture (22.05kHz) for scratch ring & real FFT/scope
        int32_t mono = ((int32_t)l + (int32_t)r) >> 1;
        if ((_decimToggle++ & 1) == 0) {
            size_t wp = ringWritePos;
            scratchRing[wp] = (int16_t)mono;
            ringWritePos = (wp + 1) & SCRATCH_RING_MASK;
            if (ringFilled < SCRATCH_RING_LEN) ringFilled++;
            pushScopeSample((int16_t)mono);
        }

        int32_t absM = mono < 0 ? -mono : mono;
        _energyAcc += (float)absM;
        int32_t diff = mono - _prevSample;
        int32_t absD = diff < 0 ? -diff : diff;
        _highAcc += (float)absD;
        _prevSample = mono;
        _sampleCnt++;
        return true;
    }

    // Push a synthesized scratch stereo block directly to ES8311 & update live visualizer meters
    void playScratchBlock(const int16_t* stereoSamples, size_t sampleCount, int sampleRate) {
        size_t n = sampleCount > TRI_BUF_SIZE ? TRI_BUF_SIZE : sampleCount;
        memcpy(_triBuf[_triIdx], stereoSamples, n * sizeof(int16_t));
        _m5sound->playRaw(_triBuf[_triIdx], n, sampleRate, true, 1, _ch);
        _triIdx = (_triIdx < 2) ? (_triIdx + 1) : 0;

        float eAcc = 0.0f, hAcc = 0.0f;
        int32_t prev = _prevSample;
        size_t frames = n >> 1;
        for (size_t i = 0; i < n; i += 2) {
            int32_t m = stereoSamples[i];
            if ((i & 2) == 0) pushScopeSample((int16_t)m); // 2:1 decimate -> 22.05kHz live scope/FFT during scratching!
            eAcc += (float)(m < 0 ? -m : m);
            int32_t d = m - prev;
            hAcc += (float)(d < 0 ? -d : d);
            prev = m;
        }
        _prevSample = prev;
        if (frames > 0) updateMeters(eAcc / (float)frames, hAcc / (float)frames);
    }

    void flush() override {
        if (_triIndexPos > 0) {
            _m5sound->playRaw(_triBuf[_triIdx], _triIndexPos, hertz, true, 1, _ch);
            _triIdx = (_triIdx < 2) ? (_triIdx + 1) : 0;
            _triIndexPos = 0;

            if (_sampleCnt > 0) {
                updateMeters(_energyAcc / (float)_sampleCnt, _highAcc / (float)_sampleCnt);
                _energyAcc = 0.0f;
                _highAcc = 0.0f;
                _sampleCnt = 0;
            }
        }
    }

    bool stop() override {
        _triIndexPos = 0;
        _m5sound->stop(_ch);
        for (int i = 0; i < 3; ++i) {
            memset(_triBuf[i], 0, sizeof(_triBuf[i]));
        }
        memset(scopeBuf, 0, sizeof(scopeBuf));
        _scopeWritePos = 0;
        scopeSeq++;
        liveEnergy = 0.0f;
        for (int i = 0; i < 8; ++i) liveBands[i] = 0.0f;
        return true;
    }

    bool isQueueFull() const {
        return _m5sound->isPlaying(_ch) >= 2;
    }

private:
    m5::Speaker_Class* _m5sound;
    uint8_t _ch;
    static constexpr size_t TRI_BUF_SIZE = 1536; // ~17.4ms per buffer @ 44.1kHz stereo
    int16_t _triBuf[3][TRI_BUF_SIZE];
    size_t _triIndexPos = 0;
    size_t _triIdx = 0;

    uint8_t _decimToggle = 0;
    uint8_t _scopeWriteIdx = 1;
    size_t _scopeWritePos = 0;
    float _energyAcc = 0.0f;
    float _highAcc = 0.0f;
    int32_t _prevSample = 0;
    uint32_t _sampleCnt = 0;

    inline void pushScopeSample(int16_t s) {
        scopeBuf[_scopeWriteIdx][_scopeWritePos++] = s;
        if (_scopeWritePos >= SCOPE_LEN) {
            _scopeWritePos = 0;
            scopeReadyIdx = _scopeWriteIdx;
            _scopeWriteIdx ^= 1;
            scopeSeq++;
        }
    }

    void updateMeters(float meanAbs, float meanHi) {
        float avg = meanAbs / 14000.0f;
        float hi  = meanHi  / 11000.0f;
        if (avg > 1.0f) avg = 1.0f;
        if (hi > 1.0f) hi = 1.0f;
        liveEnergy = liveEnergy * 0.50f + avg * 0.50f;

        const float weights[8] = {0.95f, 1.05f, 1.00f, 0.90f, 0.85f, 0.78f, 0.72f, 0.65f};
        uint32_t ms = millis();
        for (int i = 0; i < 8; ++i) {
            float mix = (i < 4) ? (avg * 0.8f + hi * 0.2f) : (avg * 0.45f + hi * 0.55f);
            float mod = 0.78f + 0.22f * sinf(ms * 0.011f + i * 1.15f);
            float v = mix * weights[i] * mod;
            if (v > 1.0f) v = 1.0f;
            liveBands[i] = liveBands[i] * 0.45f + v * 0.55f;
        }
    }
};

class AudioEngine {
public:
    enum CmdType : uint8_t { CMD_NONE = 0, CMD_PLAY, CMD_PAUSE, CMD_RESUME, CMD_STOP };

    AudioOutputM5CardputerSpeaker out{&M5Cardputer.Speaker, 0};

    volatile bool playing = false;
    volatile bool paused = false;
    volatile bool finishedFlag = false;
    volatile uint32_t elapsedMs = 0;
    char statusTag[20] = "OK";

    // Live DJ Scratch control (written by Core 1 UI/IMU, read lock-free by Core 0 AudioTask)
    volatile bool scratchActive = false;
    volatile float scratchVel = 1.0f;   // Negative = reverse scratch, 0 = brake stop, >1 = fast forward
    volatile float scratchGain = 1.0f;  // Crossfader cut envelope (used by Chirp scratch)

    void init() {
        _mutex = xSemaphoreCreateMutex();
        xTaskCreatePinnedToCore(taskEntry, "AudioTask", 8192, this, 1, &_task, 0);
    }

    void playFile(const String& path, uint8_t fmt) {
        xSemaphoreTake(_mutex, portMAX_DELAY);
        _pendingPath = path;
        _pendingFmt = fmt;
        _pendingCmd = CMD_PLAY;
        finishedFlag = false;
        elapsedMs = 0;
        scratchActive = false;
        scratchVel = 1.0f;
        scratchGain = 1.0f;
        xSemaphoreGive(_mutex);
    }

    void pause() {
        xSemaphoreTake(_mutex, portMAX_DELAY);
        _pendingCmd = CMD_PAUSE;
        xSemaphoreGive(_mutex);
    }

    void resume() {
        xSemaphoreTake(_mutex, portMAX_DELAY);
        _pendingCmd = CMD_RESUME;
        xSemaphoreGive(_mutex);
    }

    void stop() {
        xSemaphoreTake(_mutex, portMAX_DELAY);
        _pendingCmd = CMD_STOP;
        finishedFlag = false;
        scratchActive = false;
        xSemaphoreGive(_mutex);
    }

    void setVolume(uint8_t vol) {
        M5Cardputer.Speaker.setVolume(vol);
    }

    bool consumeFinished() {
        if (finishedFlag) {
            finishedFlag = false;
            return true;
        }
        return false;
    }

    float getEnergy() const { return out.liveEnergy; }
    void getBands(float dst[8]) const {
        for (int i = 0; i < 8; ++i) dst[i] = out.liveBands[i];
    }
    uint32_t copyRealPcm(int16_t dst[AudioOutputM5CardputerSpeaker::SCOPE_LEN]) const {
        uint8_t idx = out.scopeReadyIdx;
        memcpy(dst, out.scopeBuf[idx], sizeof(int16_t) * AudioOutputM5CardputerSpeaker::SCOPE_LEN);
        return out.scopeSeq;
    }

private:
    SemaphoreHandle_t _mutex = nullptr;
    TaskHandle_t _task = nullptr;
    CmdType _pendingCmd = CMD_NONE;
    String _pendingPath;
    uint8_t _pendingFmt = 0;

    AudioFileSourceSD* _file = nullptr;
    AudioFileSourceBuffer* _buff = nullptr;
    AudioGenerator* _gen = nullptr;
    uint32_t _lastTickMs = 0;

    // Scratch playback cursor state (offset behind ringWritePos in [2 .. maxBack])
    bool _wasScratching = false;
    float _scratchBackOffset = 2.0f;
    uint32_t _prng = 0x12345678;
    static constexpr size_t SCRATCH_BLOCK_FRAMES = 512; // ~11.6ms low-latency scratch chunks
    int16_t _scratchOutBuf[SCRATCH_BLOCK_FRAMES * 2];

    static void statusCallback(void* cbData, int code, const char* str) {
        auto* self = static_cast<AudioEngine*>(cbData);
        Serial.printf("[AUDIO] status %d: %s (freeHeap=%lu maxAlloc=%lu)\n",
                      code, str ? str : "",
                      (unsigned long)ESP.getFreeHeap(),
                      (unsigned long)ESP.getMaxAllocHeap());
        if (str && strncmp(str, "MEM", 3) == 0) {
            snprintf(self->statusTag, sizeof(self->statusTag), "ERR:MEM");
        }
    }

    void cleanupDecoder() {
        if (_gen) {
            if (_gen->isRunning()) _gen->stop();
            delete _gen;
            _gen = nullptr;
        }
        if (_buff) {
            _buff->close();
            delete _buff;
            _buff = nullptr;
        }
        if (_file) {
            _file->close();
            delete _file;
            _file = nullptr;
        }
        out.stop();
        out.resetScratchRing();
        playing = false;
        paused = false;
        _wasScratching = false;
    }

    void startDecoder(const String& path, uint8_t fmt) {
        cleanupDecoder();
        if (path.length() == 0) return;

        Serial.printf("[AUDIO] start fmt=%u heap=%lu maxAlloc=%lu path=%s\n",
                      fmt,
                      (unsigned long)ESP.getFreeHeap(),
                      (unsigned long)ESP.getMaxAllocHeap(),
                      path.c_str());

        _file = new AudioFileSourceSD(path.c_str());
        if (!_file || !_file->isOpen()) {
            snprintf(statusTag, sizeof(statusTag), "ERR:OPEN");
            cleanupDecoder();
            return;
        }

        AudioFileSource* src = _file;
        if (fmt != 1) {
            _buff = new AudioFileSourceBuffer(_file, 4096);
            src = _buff;
        }

        if (fmt == 1)      _gen = new AudioGeneratorFLAC();
        else if (fmt == 2) _gen = new AudioGeneratorMP3();
        else if (fmt == 3) _gen = new AudioGeneratorWAV();
        else {
            snprintf(statusTag, sizeof(statusTag), "ERR:FMT");
            cleanupDecoder();
            return;
        }

        _gen->RegisterStatusCB(statusCallback, this);

        if (_gen && _gen->begin(src, &out)) {
            snprintf(statusTag, sizeof(statusTag), "OK");
            playing = true;
            paused = false;
            elapsedMs = 0;
            _lastTickMs = millis();
        } else {
            snprintf(statusTag, sizeof(statusTag), "ERR:INIT");
            cleanupDecoder();
        }
    }

    void pumpScratchChunk() {
        if (out.isQueueFull()) {
            vTaskDelay(2);
            return;
        }
        size_t avail = out.ringFilled;
        if (avail < 64) {
            vTaskDelay(2);
            return;
        }
        float maxBack = (float)(avail - 8);
        if (!_wasScratching) {
            _wasScratching = true;
            // Start near the newest real song audio (small cushion so forward/back strokes have room)
            _scratchBackOffset = fminf(1800.0f, maxBack * 0.25f);
        }

        float vel = scratchVel;
        float gain = scratchGain;
        float absVel = fabsf(vel);
        size_t wp = out.ringWritePos;

        // Subtle vinyl friction crackle proportional to fast scratch speed
        float frictionAmp = (absVel > 0.35f) ? fminf(420.0f, absVel * 170.0f) : 0.0f;

        // Ring is 22.05kHz (0.5x of 44.1kHz), so moving backOffset decreases when playing forward!
        float deltaBack = -vel * 0.5f;

        for (size_t i = 0; i < SCRATCH_BLOCK_FRAMES; ++i) {
            _scratchBackOffset += deltaBack;
            // Softly bounce within recorded audio window so continuous scratching stays musical
            if (_scratchBackOffset < 2.0f) {
                _scratchBackOffset = 2.0f;
            } else if (_scratchBackOffset > maxBack) {
                _scratchBackOffset = maxBack;
            }

            float sampleVal = 0.0f;
            if (absVel > 0.025f) {
                float readPosF = (float)wp - _scratchBackOffset;
                while (readPosF < 0.0f) readPosF += (float)AudioOutputM5CardputerSpeaker::SCRATCH_RING_LEN;
                size_t idx0 = ((size_t)readPosF) & AudioOutputM5CardputerSpeaker::SCRATCH_RING_MASK;
                size_t idx1 = (idx0 + 1) & AudioOutputM5CardputerSpeaker::SCRATCH_RING_MASK;
                float frac = readPosF - floorf(readPosF);
                float s0 = (float)out.scratchRing[idx0];
                float s1 = (float)out.scratchRing[idx1];
                sampleVal = (s0 + (s1 - s0) * frac) * gain;

                // Fade cleanly near full brake stop so zero DC click
                if (absVel < 0.12f) sampleVal *= (absVel / 0.12f);

                // Subtle stylus friction noise
                if (frictionAmp > 1.0f) {
                    _prng = _prng * 1664525u + 1013904223u;
                    float rnd = ((int32_t)(_prng >> 16) - 32768) * (1.0f / 32768.0f);
                    sampleVal += rnd * frictionAmp * gain;
                }
            }

            int32_t outI = (int32_t)sampleVal;
            if (outI > 32767) outI = 32767;
            else if (outI < -32768) outI = -32768;
            _scratchOutBuf[i * 2]     = (int16_t)outI;
            _scratchOutBuf[i * 2 + 1] = (int16_t)outI;
        }

        out.playScratchBlock(_scratchOutBuf, SCRATCH_BLOCK_FRAMES * 2, out.getRate());
    }

    static void taskEntry(void* arg) {
        static_cast<AudioEngine*>(arg)->runLoop();
    }

    void runLoop() {
        while (true) {
            CmdType cmd = CMD_NONE;
            String path;
            uint8_t fmt = 0;

            if (xSemaphoreTake(_mutex, 0) == pdTRUE) {
                cmd = _pendingCmd;
                if (cmd != CMD_NONE) {
                    _pendingCmd = CMD_NONE;
                    path = _pendingPath;
                    fmt = _pendingFmt;
                }
                xSemaphoreGive(_mutex);
            }

            if (cmd == CMD_PLAY) {
                startDecoder(path, fmt);
            } else if (cmd == CMD_STOP) {
                cleanupDecoder();
            } else if (cmd == CMD_PAUSE) {
                if (playing && !paused) {
                    paused = true;
                    M5Cardputer.Speaker.stop(0);
                    out.liveEnergy = 0.0f;
                    for (int i = 0; i < 8; ++i) out.liveBands[i] = 0.0f;
                }
            } else if (cmd == CMD_RESUME) {
                if (playing && paused) {
                    paused = false;
                    _lastTickMs = millis();
                }
            }

            if (playing && !paused && _gen) {
                if (scratchActive) {
                    pumpScratchChunk();
                    _lastTickMs = millis(); // Freeze song clock while scratching
                } else {
                    if (_wasScratching) {
                        _wasScratching = false;
                        _lastTickMs = millis();
                    }
                    if (_gen->isRunning()) {
                        if (!_gen->loop()) {
                            bool failedEarly = (elapsedMs < 1500);
                            cleanupDecoder();
                            if (failedEarly) {
                                snprintf(statusTag, sizeof(statusTag), "ERR:DEC");
                            } else {
                                finishedFlag = true;
                            }
                        } else {
                            uint32_t now = millis();
                            elapsedMs += (now - _lastTickMs);
                            _lastTickMs = now;
                            if (out.isQueueFull()) {
                                vTaskDelay(2);
                            } else {
                                taskYIELD();
                            }
                        }
                    } else {
                        cleanupDecoder();
                        finishedFlag = true;
                    }
                }
            } else {
                vTaskDelay(10);
            }
        }
    }
};
