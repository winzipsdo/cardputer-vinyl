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
    volatile float liveEnergy = 0.0f;
    volatile float liveBands[8] = {0};

    AudioOutputM5CardputerSpeaker(m5::Speaker_Class* m5sound, uint8_t ch = 0)
        : _m5sound(m5sound), _ch(ch) {}

    bool begin() override {
        _triIndexPos = 0;
        _triIdx = 0;
        return true;
    }

    bool SetRate(int hz) override {
        hertz = hz;
        return true;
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

        // Lightweight real-time amplitude & pseudo-band extraction
        int32_t mono = ((int32_t)l + (int32_t)r) >> 1;
        int32_t absM = mono < 0 ? -mono : mono;
        _energyAcc += (float)absM;
        int32_t diff = mono - _prevSample;
        int32_t absD = diff < 0 ? -diff : diff;
        _highAcc += (float)absD;
        _prevSample = mono;
        _sampleCnt++;
        return true;
    }

    void flush() override {
        if (_triIndexPos > 0) {
            _m5sound->playRaw(_triBuf[_triIdx], _triIndexPos, hertz, true, 1, _ch);
            _triIdx = (_triIdx < 2) ? (_triIdx + 1) : 0;
            _triIndexPos = 0;

            if (_sampleCnt > 0) {
                float avg = (_energyAcc / (float)_sampleCnt) / 14000.0f;
                float hi  = (_highAcc / (float)_sampleCnt) / 11000.0f;
                if (avg > 1.0f) avg = 1.0f;
                if (hi > 1.0f) hi = 1.0f;
                liveEnergy = liveEnergy * 0.55f + avg * 0.45f;

                const float weights[8] = {0.95f, 1.05f, 1.00f, 0.90f, 0.85f, 0.78f, 0.72f, 0.65f};
                uint32_t ms = millis();
                for (int i = 0; i < 8; ++i) {
                    float mix = (i < 4) ? (avg * 0.8f + hi * 0.2f) : (avg * 0.45f + hi * 0.55f);
                    float mod = 0.78f + 0.22f * sinf(ms * 0.011f + i * 1.15f);
                    float v = mix * weights[i] * mod;
                    if (v > 1.0f) v = 1.0f;
                    liveBands[i] = liveBands[i] * 0.50f + v * 0.50f;
                }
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
    // 1536 int16 samples = 768 stereo frames (~17.4 ms per buffer, ~52 ms triple-buffer)
    static constexpr size_t TRI_BUF_SIZE = 1536;
    int16_t _triBuf[3][TRI_BUF_SIZE];
    size_t _triIndexPos = 0;
    size_t _triIdx = 0;

    float _energyAcc = 0.0f;
    float _highAcc = 0.0f;
    int32_t _prevSample = 0;
    uint32_t _sampleCnt = 0;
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

    void init() {
        _mutex = xSemaphoreCreateMutex();
        // Priority 1 on Core 0 so M5Unified Speaker DMA task (priority 3) never starves
        xTaskCreatePinnedToCore(taskEntry, "AudioTask", 10240, this, 1, &_task, 0);
    }

    void playFile(const String& path, uint8_t fmt) {
        xSemaphoreTake(_mutex, portMAX_DELAY);
        _pendingPath = path;
        _pendingFmt = fmt;
        _pendingCmd = CMD_PLAY;
        finishedFlag = false;
        elapsedMs = 0;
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
        playing = false;
        paused = false;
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
            Serial.println("[AUDIO] failed to open SD file!");
            cleanupDecoder();
            return;
        }

        // For FLAC, libFLAC already manages its own 8KB internal bitreader buffer.
        // Wrapping FLAC in a tiny AudioFileSourceBuffer causes constant underflow thrashing!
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
            Serial.println("[AUDIO] decoder begin() failed!");
            cleanupDecoder();
        }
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
                if (_gen->isRunning()) {
                    if (!_gen->loop()) {
                        Serial.printf("[AUDIO] loop ended! elapsed=%lums freeHeap=%lu\n",
                                      (unsigned long)elapsedMs,
                                      (unsigned long)ESP.getFreeHeap());
                        // Only auto-advance if it actually played > 1.5s, otherwise mark error!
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
                        // Only yield when DMA queue is full so FLAC never starves!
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
            } else {
                vTaskDelay(10);
            }
        }
    }
};
