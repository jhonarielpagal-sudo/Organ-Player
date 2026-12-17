// OrganPlayer v0.1 - step 7a: low-latency sampler engine (Oboe) + native MIDI input (AMidi).
//
// Rules for the audio callback: no malloc, no locks, no logging, no JNI.
// Everything it needs (samples, stop tables, voice storage) is prepared before the stream starts.
// Events reach it through lock-free single-producer queues.
#include <jni.h>
#include <oboe/Oboe.h>
#include <amidi/AMidi.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__SSE__)
#include <xmmintrin.h>
#endif

#define LOG_TAG "OrganV01"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static inline int64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000LL + (int64_t) ts.tv_nsec;
}

// Denormal numbers make the CPU many times slower. Flush them to zero on the audio thread.
static inline void flushDenormals() {
#if defined(__aarch64__)
    uint64_t fpcr;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (!(fpcr & (1ull << 24))) {
        fpcr |= (1ull << 24);
        asm volatile("msr fpcr, %0" : : "r"(fpcr));
    }
#elif defined(__SSE__)
    _mm_setcsr(_mm_getcsr() | 0x8040);
#endif
}

// ---------------------------------------------------------------------------
// WAV loading: PCM16/24/32 and float32, mixed down to mono int16; 'smpl' loop and pitch
// ---------------------------------------------------------------------------
struct Sample {
    std::vector<int16_t> data;
    int rate = 44100;
    int loopStart = -1;
    int loopEnd = -1;          // exclusive
    float pitchCorr = 0.0f;    // cents: corrects the sample's own detune to the nearest equal-tempered note
    bool hasLoop() const { return loopStart >= 0 && loopEnd > loopStart + 1; }
};

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}
static uint16_t rd16(const uint8_t* p) { return (uint16_t) (p[0] | (p[1] << 8)); }

static std::unique_ptr<Sample> parseWav(const uint8_t* b, size_t n, std::string& err) {
    char msg[128];
    if (n < 44 || memcmp(b, "RIFF", 4) != 0 || memcmp(b + 8, "WAVE", 4) != 0) {
        snprintf(msg, sizeof(msg), "Not a RIFF/WAVE file (%zu bytes)", n);
        err = msg;
        return nullptr;
    }
    uint16_t fmtTag = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    const uint8_t* pcm = nullptr;
    size_t pcmBytes = 0;
    int64_t loopS = -1, loopE = -1;
    uint32_t unity = 0, fraction = 0;

    size_t p = 12;
    while (p + 8 <= n) {
        const uint8_t* c = b + p;
        const uint32_t sz = rd32(c + 4);
        const size_t body = p + 8;
        const size_t avail = n - body;
        const size_t len = sz > avail ? avail : sz;
        if (memcmp(c, "fmt ", 4) == 0 && len >= 16) {
            fmtTag = rd16(c + 8);
            channels = rd16(c + 10);
            rate = rd32(c + 12);
            bits = rd16(c + 22);
            if (fmtTag == 0xFFFE && len >= 26) fmtTag = rd16(c + 8 + 24);
        } else if (memcmp(c, "data", 4) == 0) {
            pcm = c + 8;
            pcmBytes = len;
        } else if (memcmp(c, "smpl", 4) == 0 && len >= 36) {
            unity = rd32(c + 8 + 12);
            fraction = rd32(c + 8 + 16);
            if (len >= 60 && rd32(c + 8 + 28) > 0) {
                loopS = rd32(c + 8 + 44);
                loopE = (int64_t) rd32(c + 8 + 48) + 1;
            }
        }
        p = body + len + (sz & 1);
    }
    if (!pcm || channels < 1 || rate == 0) { err = "Corrupt WAV: missing fmt/data chunk"; return nullptr; }
    const bool isPcm = fmtTag == 1 && (bits == 16 || bits == 24 || bits == 32);
    const bool isFloat = fmtTag == 3 && bits == 32;
    if (!isPcm && !isFloat) {
        snprintf(msg, sizeof(msg), "Unsupported WAV format: tag=%u bits=%u ch=%u", fmtTag, bits, channels);
        err = msg;
        return nullptr;
    }
    const size_t bytesPer = bits / 8;
    const size_t frameBytes = bytesPer * channels;
    const size_t frames = pcmBytes / frameBytes;
    if (frames < 2) { err = "WAV is too short"; return nullptr; }

    auto s = std::make_unique<Sample>();
    s->data.resize(frames);
    s->rate = (int) rate;
    int16_t* dst = s->data.data();
    if (isPcm && channels == 1 && (bits == 16 || bits == 24)) {
        if (bits == 16) for (size_t f = 0; f < frames; ++f) dst[f] = (int16_t) rd16(pcm + f * 2);
        else            for (size_t f = 0; f < frames; ++f) dst[f] = (int16_t) rd16(pcm + f * 3 + 1);
    } else if (isPcm && channels == 2 && (bits == 16 || bits == 24)) {
        if (bits == 16) {
            for (size_t f = 0; f < frames; ++f) {
                const int l = (int16_t) rd16(pcm + f * 4), r = (int16_t) rd16(pcm + f * 4 + 2);
                dst[f] = (int16_t) ((l + r) / 2);
            }
        } else {
            for (size_t f = 0; f < frames; ++f) {
                const int l = (int16_t) rd16(pcm + f * 6 + 1), r = (int16_t) rd16(pcm + f * 6 + 4);
                dst[f] = (int16_t) ((l + r) / 2);
            }
        }
    } else {
        for (size_t f = 0; f < frames; ++f) {
            int sum = 0;
            for (uint16_t ch = 0; ch < channels; ++ch) {
                const uint8_t* q = pcm + f * frameBytes + ch * bytesPer;
                int v;
                if (isFloat) {
                    float x;
                    memcpy(&x, q, 4);
                    v = (int) std::lround(std::max(-1.0f, std::min(1.0f, x)) * 32767.0f);
                } else if (bits == 16) v = (int16_t) rd16(q);
                else if (bits == 24)   v = (int16_t) rd16(q + 1);
                else                   v = (int16_t) rd16(q + 2);
                sum += v;
            }
            dst[f] = (int16_t) (sum / channels);
        }
    }
    if (loopS >= 0 && loopE > loopS + 1 && loopS < (int64_t) frames) {
        s->loopStart = (int) loopS;
        s->loopEnd = (int) std::min<int64_t>(loopE, (int64_t) frames);
    }
    if (unity > 0 || fraction > 0) {
        const double semis = (double) unity + (double) fraction / 4294967296.0;
        const double dev = (semis - std::round(semis)) * 100.0;   // cents (+ = sample is too high)
        s->pitchCorr = (float) -dev;
    }
    return s;
}

// ---------------------------------------------------------------------------
// Lock-free single-producer / single-consumer event queue
// ---------------------------------------------------------------------------
enum EventType { EV_NOTE_ON = 1, EV_NOTE_OFF = 2, EV_ALL_OFF = 3, EV_STOP_ON = 4, EV_STOP_OFF = 5 };

struct Event {
    int type = 0;
    int div = 0;         // division: 0 = Pedal, 1 = Great, 2 = Swell
    int note = 0;        // MIDI note, or the stop index for EV_STOP_*
    int64_t tNs = 0;     // when it was queued
};

template <size_t N>
class SpscQueue {
public:
    bool push(const Event& e) {
        const size_t h = mHead.load(std::memory_order_relaxed);
        const size_t n = (h + 1) % N;
        if (n == mTail.load(std::memory_order_acquire)) return false;
        mBuf[h] = e;
        mHead.store(n, std::memory_order_release);
        return true;
    }
    bool pop(Event& e) {
        const size_t t = mTail.load(std::memory_order_relaxed);
        if (t == mHead.load(std::memory_order_acquire)) return false;
        e = mBuf[t];
        mTail.store((t + 1) % N, std::memory_order_release);
        return true;
    }
private:
    std::array<Event, N> mBuf;
    std::atomic<size_t> mHead{0};
    std::atomic<size_t> mTail{0};
};

static const char* perfText(oboe::PerformanceMode m) {
    switch (m) {
        case oboe::PerformanceMode::LowLatency: return "LowLatency";
        case oboe::PerformanceMode::PowerSaving: return "PowerSaving";
        default: return "None";
    }
}
static const char* shareText(oboe::SharingMode m) {
    return m == oboe::SharingMode::Exclusive ? "Exclusive" : "Shared";
}

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------
class Engine : public oboe::AudioStreamDataCallback,
               public oboe::AudioStreamErrorCallback,
               public std::enable_shared_from_this<Engine> {
public:
    Engine() {
        // MIDI channel 1 = Great, channel 2 = Swell, channel 3 = Pedal, anything else = Great
        for (int i = 0; i < 16; ++i) mChanDiv[(size_t) i].store(i == 1 ? 2 : (i == 2 ? 0 : 1));
    }
    ~Engine() { joinWorkers(); }

    // ===== audio stream =====
    bool start() {
        std::lock_guard<std::mutex> lock(mLock);
        if (mStream) { mStream->close(); mStream.reset(); }

        oboe::AudioStreamBuilder b;
        b.setDirection(oboe::Direction::Output)
         ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
         ->setSharingMode(oboe::SharingMode::Exclusive)
         ->setFormat(oboe::AudioFormat::Float)
         ->setChannelCount(oboe::ChannelCount::Mono)
         ->setUsage(oboe::Usage::Media)
         ->setContentType(oboe::ContentType::Music)
         ->setDataCallback(shared_from_this())
         ->setErrorCallback(shared_from_this());

        oboe::Result r = b.openStream(mStream);
        if (r != oboe::Result::OK) {
            LOGE("openStream failed: %s", oboe::convertToText(r));
            mStream.reset();
            return false;
        }
        mRate = (float) mStream->getSampleRate();
        mAttackStep = 1.0f / (0.003f * mRate);                                   // 3 ms fade-in
        mReleaseStep = 1.0f / (mReleaseMs.load() * 0.001f * mRate);              // fade-out
        mXrunBase = 0;
        finalizeOrgan();                                                         // audio thread is not running yet

        mStream->setBufferSizeInFrames(mStream->getFramesPerBurst() * mBursts.load());
        r = mStream->requestStart();
        if (r != oboe::Result::OK) {
            LOGE("requestStart failed: %s", oboe::convertToText(r));
            return false;
        }
        mRunning.store(true);
        LOGI("Audio started: burst %d, buffer %d, rate %d", mStream->getFramesPerBurst(),
             mStream->getBufferSizeInFrames(), mStream->getSampleRate());
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mLock);
        mRunning.store(false);
        if (mStream) {
            mStream->stop();
            mStream->close();
            mStream.reset();
        }
    }

    bool running() const { return mRunning.load(); }

    int setBursts(int n) {
        n = std::max(1, std::min(8, n));
        mBursts.store(n);
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStream) return 0;
        mStream->setBufferSizeInFrames(mStream->getFramesPerBurst() * n);
        return mStream->getBufferSizeInFrames();
    }

    // ===== organ definition (call only while the audio stream is stopped) =====
    struct PipeRef {
        int sample = -1;
        float gain = 1.0f;       // linear: organ x stop x pipe levels
        float cents = 0.0f;      // pipe tuning from the ODF
        uint64_t inc = 0;        // playback step, 32.32 fixed point (set in finalizeOrgan)
    };
    struct StopDef {
        int division = 0;
        bool trem = false;
        bool on = false;         // audio-thread state
        std::vector<PipeRef> pipes;   // pipe i = MIDI note kBase + i
    };

    void clearOrgan() {
        joinWorkers();
        std::lock_guard<std::mutex> lock(mLock);
        mStaging.clear();
        mStops.clear();
        mSampleRaw.clear();
        mSamples.clear();
        mLoadTotal = 0; mLoadDone = 0; mLoadFailed = 0; mLoadedBytes = 0; mLoadFinished.store(false);
    }

    bool setStop(int index, int division, bool trem, const std::vector<int>& ids,
                 const std::vector<float>& gains, const std::vector<float>& cents) {
        if (mRunning.load() || index < 0 || index > 255) return false;
        std::lock_guard<std::mutex> lock(mLock);
        if ((int) mStaging.size() <= index) mStaging.resize((size_t) index + 1);
        StopDef& s = mStaging[(size_t) index];
        s.division = std::max(0, std::min(kDivs - 1, division));
        s.trem = trem;
        s.pipes.assign(ids.size(), PipeRef());
        for (size_t i = 0; i < ids.size(); ++i) {
            s.pipes[i].sample = ids[i];
            s.pipes[i].gain = i < gains.size() ? gains[i] : 1.0f;
            s.pipes[i].cents = i < cents.size() ? cents[i] : 0.0f;
        }
        return true;
    }

    // ===== sample loading (worker threads read straight from the APK assets) =====
    void loadSamples(AAssetManager* am, std::vector<std::string> paths) {
        joinWorkers();
        mPaths = std::move(paths);
        const int n = (int) mPaths.size();
        mSamples.clear();
        mSamples.resize((size_t) n);
        mLoadTotal = n; mLoadDone = 0; mLoadFailed = 0; mLoadedBytes = 0; mLoadNext = 0;
        { std::lock_guard<std::mutex> el(mErrLock); mErrors.clear(); }
        if (n == 0) { mLoadFinished.store(true); return; }
        mLoadFinished.store(false);
        const unsigned hw = std::thread::hardware_concurrency();
        const int nt = (int) std::max(2u, std::min(4u, hw ? hw : 2u));
        mWorkersLeft = nt;
        for (int t = 0; t < nt; ++t) mWorkers.emplace_back([this, am] { workerLoop(am); });
    }

    int loadDone() const { return mLoadDone.load(); }
    int loadTotal() const { return mLoadTotal.load(); }
    int loadFailed() const { return mLoadFailed.load(); }
    bool loadFinished() const { return mLoadFinished.load(); }
    long long loadedKb() const { return mLoadedBytes.load() / 1024; }
    std::string loadError() {
        std::lock_guard<std::mutex> el(mErrLock);
        std::string out;
        for (auto& e : mErrors) { out += e; out += "\n"; }
        return out;
    }

    // ===== live control =====
    void uiEvent(int type, int div, int note) {
        Event e; e.type = type; e.div = div; e.note = note; e.tNs = nowNs();
        mUiQ.push(e);
        if (type == EV_NOTE_ON) mUiNotes.fetch_add(1);
    }
    void setMaster(float v) { mMaster.store(std::max(0.0f, std::min(2.0f, v))); }
    void setTremulant(bool on) { mTremOn.store(on); }
    void setTremParams(float periodMs, float depthPct) {
        mTremPeriodMs.store(std::max(20.0f, periodMs));
        mTremDepth.store(std::max(0.0f, std::min(100.0f, depthPct)) / 100.0f);
    }
    void setChannelDivision(int ch, int div) {
        if (ch >= 0 && ch < 16) mChanDiv[ch].store(std::max(0, std::min(kDivs - 1, div)));
    }

    // Called from the MIDI thread. Single producer for mMidiQ.
    void midiEvent(int type, int channel, int note, int64_t tsNs) {
        const int64_t now = nowNs();
        if (tsNs > 0 && now >= tsNs) {
            const int64_t us = (now - tsNs) / 1000;
            mUsbLastUs.store(us);
            if (us > mUsbMaxUs.load()) mUsbMaxUs.store(us);
        }
        Event e; e.type = type; e.div = mChanDiv[channel & 15].load(); e.note = note; e.tNs = now;
        mMidiQ.push(e);
        if (type == EV_NOTE_ON) mMidiNotes.fetch_add(1);
    }

    void resetStats() {
        mQLastUs.store(0); mQMaxUs.store(0);
        mUsbLastUs.store(0); mUsbMaxUs.store(0);
        mLoadAvg.store(0.0f); mLoadMax.store(0.0f);
        mMidiNotes.store(0); mUiNotes.store(0);
        mVoicePeak.store(0); mDropped.store(0);
        std::lock_guard<std::mutex> lock(mLock);
        if (mStream) {
            const auto xr = mStream->getXRunCount();
            mXrunBase = xr ? xr.value() : 0;
        }
    }

    std::string stats() {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStream) return "Audio stopped";
        const auto xr = mStream->getXRunCount();
        const int xruns = xr ? (xr.value() - mXrunBase) : -1;
        const auto lat = mStream->calculateLatencyMillis();
        const double qLast = mQLastUs.load() / 1000.0;
        const double qMax = mQMaxUs.load() / 1000.0;
        char latBuf[48];
        char totBuf[48];
        if (lat) {
            snprintf(latBuf, sizeof(latBuf), "%.1f ms", lat.value());
            snprintf(totBuf, sizeof(totBuf), "~%.0f ms", qLast + lat.value());
        } else {
            snprintf(latBuf, sizeof(latBuf), "not available");
            snprintf(totBuf, sizeof(totBuf), "n/a");
        }
        char buf[1100];
        snprintf(buf, sizeof(buf),
                 "Audio: %s | %s | %s | %d Hz | mono float\n"
                 "Burst %d | Buffer %d frames = %.1f ms | xruns %d\n"
                 "Output latency (device-reported): %s | rough key-to-sound: %s\n"
                 "MIDI waits for audio callback: last %.1f ms, peak %.1f ms | USB lag: last %.2f ms, peak %.2f ms\n"
                 "DSP load: avg %.0f%% | peak %.0f%% (100%% = glitch)\n"
                 "Voices: %d now, %d peak (max %d) | dropped %d\n"
                 "Samples in RAM: %d (%.0f MB) | stops %d | notes: MIDI %d, touch %d",
                 oboe::convertToText(mStream->getAudioApi()),
                 perfText(mStream->getPerformanceMode()), shareText(mStream->getSharingMode()),
                 mStream->getSampleRate(),
                 mStream->getFramesPerBurst(), mStream->getBufferSizeInFrames(),
                 mStream->getBufferSizeInFrames() * 1000.0 / mStream->getSampleRate(), xruns,
                 latBuf, totBuf, qLast, qMax,
                 mUsbLastUs.load() / 1000.0, mUsbMaxUs.load() / 1000.0,
                 (double) (mLoadAvg.load() * 100.0f), (double) (mLoadMax.load() * 100.0f),
                 mVoiceNow.load(), mVoicePeak.load(), (int) kMaxVoices, mDropped.load(),
                 mLoadDone.load() - mLoadFailed.load(), mLoadedBytes.load() / 1048576.0,
                 (int) mStops.size(), mMidiNotes.load(), mUiNotes.load());
        return buf;
    }

    // ===== audio callback =====
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream*, void* audioData,
                                          int32_t numFrames) override {
        const int64_t t0 = nowNs();
        flushDenormals();
        float* out = static_cast<float*>(audioData);
        std::fill(out, out + numFrames, 0.0f);

        drain(mMidiQ, t0, true);
        drain(mUiQ, t0, false);

        // tremulant: one LFO value at the start and one at the end of this block
        const float blockSec = (float) numFrames / mRate;
        const float period = std::max(0.02f, mTremPeriodMs.load(std::memory_order_relaxed) * 0.001f);
        const float depth = mTremDepth.load(std::memory_order_relaxed);
        const float amt0 = mTremAmt;
        const float target = mTremOn.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
        mTremAmt += (target - mTremAmt) * (1.0f - std::exp(-blockSec / 0.35f));
        const float ph0 = mTremPhase;
        mTremPhase += blockSec / period;
        mTremPhase -= std::floor(mTremPhase);
        const float ph1 = mTremPhase < ph0 ? mTremPhase + 1.0f : mTremPhase;
        const float tg0 = 1.0f - amt0 * depth * 0.5f * (1.0f - std::cos(6.2831853f * ph0));
        const float tg1 = 1.0f - mTremAmt * depth * 0.5f * (1.0f - std::cos(6.2831853f * ph1));

        renderVoices(out, numFrames, mMaster.load(std::memory_order_relaxed), tg0, tg1);

        for (int i = 0; i < numFrames; ++i) out[i] = std::tanh(out[i]);       // soft limiter

        const int nv = (int) mVoices.size();
        mVoiceNow.store(nv, std::memory_order_relaxed);
        if (nv > mVoicePeak.load(std::memory_order_relaxed)) mVoicePeak.store(nv, std::memory_order_relaxed);

        const int64_t t1 = nowNs();
        const float load = (float) ((double) (t1 - t0) * 1e-9 * (double) mRate / (double) std::max(1, (int) numFrames));
        mLoadAvg.store(mLoadAvg.load(std::memory_order_relaxed) * 0.99f + load * 0.01f, std::memory_order_relaxed);
        if (load > mLoadMax.load(std::memory_order_relaxed)) mLoadMax.store(load, std::memory_order_relaxed);
        return oboe::DataCallbackResult::Continue;
    }

    void onErrorAfterClose(oboe::AudioStream*, oboe::Result error) override {
        LOGE("Stream error: %s - restarting", oboe::convertToText(error));
        start();
    }

private:
    static constexpr int kDivs = 3;                    // Pedal, Great, Swell
    static constexpr int kBase = 36;                   // MIDI note of pipe 0 (C2)
    static constexpr size_t kMaxVoices = 384;

    struct Voice {
        const int16_t* d = nullptr;
        uint32_t size = 0, loopStart = 0, loopEnd = 0;
        bool loop = false;
        bool releasing = false;
        bool trem = false;
        uint64_t pos = 0;          // read position, 32.32 fixed point
        uint64_t inc = 0;
        float gain = 1.0f;
        float env = 0.0f;
        int16_t stop = 0;
        uint8_t div = 0;
        uint8_t note = 0;
    };

    // ----- organ finalize (audio stopped) -----
    void finalizeOrgan() {
        mStops = mStaging;
        mSampleRaw.assign(mSamples.size(), nullptr);
        for (size_t i = 0; i < mSamples.size(); ++i) mSampleRaw[i] = mSamples[i].get();
        for (auto& sd : mStops) {
            sd.on = false;
            for (auto& p : sd.pipes) {
                if (p.sample < 0 || p.sample >= (int) mSampleRaw.size() || !mSampleRaw[(size_t) p.sample]) {
                    p.sample = -1;
                    continue;
                }
                const Sample* s = mSampleRaw[(size_t) p.sample];
                const double ratio = (double) s->rate / (double) mRate
                                   * std::exp2(((double) p.cents + (double) s->pitchCorr) / 1200.0);
                p.inc = (uint64_t) (ratio * 4294967296.0);
            }
        }
        for (auto& row : mHeld) row.fill(false);
        mVoices.clear();
        mVoices.reserve(kMaxVoices);               // never grows on the audio thread
        mTremAmt = 0.0f; mTremPhase = 0.0f;
    }

    // ----- loader -----
    void joinWorkers() {
        for (auto& t : mWorkers) if (t.joinable()) t.join();
        mWorkers.clear();
    }

    void workerLoop(AAssetManager* am) {
        for (;;) {
            const int i = mLoadNext.fetch_add(1);
            if (i >= (int) mPaths.size()) break;
            loadOne(am, i);
            mLoadDone.fetch_add(1);
        }
        if (mWorkersLeft.fetch_sub(1) == 1) mLoadFinished.store(true);
    }

    void loadOne(AAssetManager* am, int i) {
        const std::string& path = mPaths[(size_t) i];
        AAsset* a = AAssetManager_open(am, path.c_str(), AASSET_MODE_BUFFER);
        if (!a) { fail(path, "cannot open asset"); return; }
        const void* buf = AAsset_getBuffer(a);
        const off_t len = AAsset_getLength(a);
        std::string err;
        std::unique_ptr<Sample> s;
        if (buf && len > 0) s = parseWav(static_cast<const uint8_t*>(buf), (size_t) len, err);
        else err = "empty asset";
        AAsset_close(a);
        if (!s) { fail(path, err); return; }
        mLoadedBytes.fetch_add((long long) s->data.size() * 2);
        mSamples[(size_t) i] = std::move(s);
    }

    void fail(const std::string& path, const std::string& why) {
        mLoadFailed.fetch_add(1);
        std::lock_guard<std::mutex> el(mErrLock);
        if (mErrors.size() < 6) mErrors.push_back(path + ": " + why);
        LOGE("sample failed: %s: %s", path.c_str(), why.c_str());
    }

    // ----- events (audio thread) -----
    void drain(SpscQueue<1024>& q, int64_t now, bool isMidi) {
        Event e;
        while (q.pop(e)) {
            switch (e.type) {
                case EV_NOTE_ON:
                    noteOn(e.div, e.note);
                    if (isMidi) {
                        const int64_t us = (now - e.tNs) / 1000;
                        mQLastUs.store(us, std::memory_order_relaxed);
                        if (us > mQMaxUs.load(std::memory_order_relaxed)) mQMaxUs.store(us, std::memory_order_relaxed);
                    }
                    break;
                case EV_NOTE_OFF: noteOff(e.div, e.note); break;
                case EV_ALL_OFF:  allOff(); break;
                case EV_STOP_ON:  stopSet(e.note, true); break;
                case EV_STOP_OFF: stopSet(e.note, false); break;
                default: break;
            }
        }
    }

    void noteOn(int div, int note) {
        if (div < 0 || div >= kDivs || note < 0 || note > 127) return;
        if (mHeld[(size_t) div][(size_t) note]) return;
        mHeld[(size_t) div][(size_t) note] = true;
        for (size_t s = 0; s < mStops.size(); ++s)
            if (mStops[s].on && mStops[s].division == div) startVoice((int) s, div, note);
    }

    void noteOff(int div, int note) {
        if (div < 0 || div >= kDivs || note < 0 || note > 127) return;
        mHeld[(size_t) div][(size_t) note] = false;
        for (auto& v : mVoices)
            if (v.div == div && v.note == note) v.releasing = true;
    }

    void allOff() {
        for (auto& row : mHeld) row.fill(false);
        for (auto& v : mVoices) v.releasing = true;
    }

    void stopSet(int idx, bool on) {
        if (idx < 0 || idx >= (int) mStops.size()) return;
        StopDef& sd = mStops[(size_t) idx];
        if (sd.on == on) return;
        sd.on = on;
        if (on) {
            for (int n = 0; n < 128; ++n)
                if (mHeld[(size_t) sd.division][(size_t) n]) startVoice(idx, sd.division, n);
        } else {
            for (auto& v : mVoices) if (v.stop == idx) v.releasing = true;
        }
    }

    void startVoice(int stopIdx, int div, int note) {
        const StopDef& sd = mStops[(size_t) stopIdx];
        const int pi = note - kBase;
        if (pi < 0 || pi >= (int) sd.pipes.size()) return;
        const PipeRef& p = sd.pipes[(size_t) pi];
        if (p.sample < 0) return;
        const Sample* s = mSampleRaw[(size_t) p.sample];
        if (!s) return;

        if (mVoices.size() >= kMaxVoices) {                 // steal: quietest releasing voice, else quietest voice
            size_t best = 0; float bestEnv = 1e9f; bool bestRel = false;
            for (size_t i = 0; i < mVoices.size(); ++i) {
                const Voice& v = mVoices[i];
                if ((v.releasing && !bestRel) || (v.releasing == bestRel && v.env < bestEnv)) {
                    best = i; bestEnv = v.env; bestRel = v.releasing;
                }
            }
            mVoices[best] = mVoices.back();
            mVoices.pop_back();
            mDropped.fetch_add(1, std::memory_order_relaxed);
        }
        Voice v;
        v.d = s->data.data();
        v.size = (uint32_t) s->data.size();
        v.loop = s->hasLoop();
        v.loopStart = v.loop ? (uint32_t) s->loopStart : 0;
        v.loopEnd = v.loop ? (uint32_t) s->loopEnd : 0;
        v.inc = p.inc;
        v.gain = p.gain;
        v.trem = sd.trem;
        v.stop = (int16_t) stopIdx;
        v.div = (uint8_t) div;
        v.note = (uint8_t) note;
        mVoices.push_back(v);
    }

    // ----- rendering -----
    template <bool LOOP>
    static bool renderKernel(Voice& v, float* __restrict out, int numFrames, float gTot,
                             float tg, const float tgStep, float attackStep, float relStep) {
        const int16_t* __restrict d = v.d;
        uint64_t pos = v.pos;
        const uint64_t inc = v.inc;
        float env = v.env;
        const bool rel = v.releasing;
        const uint32_t endIdx = v.size - 1;
        const uint32_t loopEnd = v.loopEnd, loopStart = v.loopStart;
        const uint64_t loopEndFx = (uint64_t) loopEnd << 32;
        const uint64_t loopLenFx = (uint64_t) (loopEnd - loopStart) << 32;
        bool done = false;
        for (int i = 0; i < numFrames; ++i) {
            if (rel) {
                env -= relStep;
                if (env <= 0.0f) { done = true; break; }
            } else if (env < 1.0f) {
                env += attackStep;
                if (env > 1.0f) env = 1.0f;
            }
            const uint32_t idx = (uint32_t) (pos >> 32);
            uint32_t n1 = idx + 1;
            if (LOOP) {
                if (n1 >= loopEnd) n1 = loopStart;
            } else if (idx >= endIdx) {
                done = true;
                break;
            }
            const float fr = (float) (uint32_t) pos * (1.0f / 4294967296.0f);
            const float a = (float) d[idx], b = (float) d[n1];
            out[i] += (a + (b - a) * fr) * gTot * env * tg;
            tg += tgStep;
            pos += inc;
            if (LOOP) { while (pos >= loopEndFx) pos -= loopLenFx; }
        }
        v.pos = pos;
        v.env = env;
        return done;
    }

    void renderVoices(float* out, int numFrames, float master, float tg0, float tg1) {
        const float relStep = mReleaseStep;
        const float step = (tg1 - tg0) / (float) std::max(1, numFrames);
        for (size_t vi = 0; vi < mVoices.size();) {
            Voice& v = mVoices[vi];
            const float gTot = v.gain * master * (1.0f / 32768.0f);
            const float g0 = v.trem ? tg0 : 1.0f;
            const float gs = v.trem ? step : 0.0f;
            const bool done = v.loop ? renderKernel<true>(v, out, numFrames, gTot, g0, gs, mAttackStep, relStep)
                                     : renderKernel<false>(v, out, numFrames, gTot, g0, gs, mAttackStep, relStep);
            if (done) {
                mVoices[vi] = mVoices.back();
                mVoices.pop_back();
            } else {
                ++vi;
            }
        }
    }

    // ----- state -----
    std::mutex mLock;                          // never taken on the audio thread
    std::shared_ptr<oboe::AudioStream> mStream;
    std::atomic<bool> mRunning{false};
    float mRate = 48000.0f;
    float mAttackStep = 0.01f;
    float mReleaseStep = 0.001f;
    int mXrunBase = 0;
    std::atomic<int> mBursts{2};
    std::atomic<float> mReleaseMs{120.0f};

    // organ
    std::vector<StopDef> mStaging;             // what Kotlin sent
    std::vector<StopDef> mStops;               // what the audio thread uses
    std::vector<std::unique_ptr<Sample>> mSamples;
    std::vector<const Sample*> mSampleRaw;
    std::array<std::array<bool, 128>, kDivs> mHeld{};
    std::vector<Voice> mVoices;

    // loader
    std::vector<std::string> mPaths;
    std::vector<std::thread> mWorkers;
    std::atomic<int> mLoadNext{0}, mLoadDone{0}, mLoadFailed{0}, mLoadTotal{0}, mWorkersLeft{0};
    std::atomic<long long> mLoadedBytes{0};
    std::atomic<bool> mLoadFinished{false};
    std::mutex mErrLock;
    std::vector<std::string> mErrors;

    // control
    SpscQueue<1024> mMidiQ;
    SpscQueue<1024> mUiQ;
    std::atomic<float> mMaster{0.35f};
    std::atomic<bool> mTremOn{false};
    std::atomic<float> mTremPeriodMs{180.0f};
    std::atomic<float> mTremDepth{0.15f};
    float mTremAmt = 0.0f;
    float mTremPhase = 0.0f;
    std::array<std::atomic<int>, 16> mChanDiv;       // MIDI channel -> division (set in the constructor)

    // stats
    std::atomic<int64_t> mQLastUs{0}, mQMaxUs{0}, mUsbLastUs{0}, mUsbMaxUs{0};
    std::atomic<float> mLoadAvg{0.0f}, mLoadMax{0.0f};
    std::atomic<int> mMidiNotes{0}, mUiNotes{0};
    std::atomic<int> mVoiceNow{0}, mVoicePeak{0}, mDropped{0};
};

static std::shared_ptr<Engine>& engine() {
    static std::shared_ptr<Engine> e = std::make_shared<Engine>();
    return e;
}

// ---------------------------------------------------------------------------
// Native MIDI input (AMidi): one polling thread for all attached USB devices
// ---------------------------------------------------------------------------
class MidiHub {
public:
    ~MidiHub() { shutdown(); }

    bool attach(JNIEnv* env, jobject midiDevice, int id) {
        AMidiDevice* dev = nullptr;
        if (AMidiDevice_fromJava(env, midiDevice, &dev) != AMEDIA_OK || !dev) return false;
        AMidiOutputPort* port = nullptr;                // "output port" = data from the keyboard to the app
        if (AMidiOutputPort_open(dev, 0, &port) != AMEDIA_OK || !port) {
            AMidiDevice_release(dev);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mMu);
            Port p; p.id = id; p.dev = dev; p.port = port;
            mPorts.push_back(p);
        }
        if (!mRun.exchange(true)) mThread = std::thread([this] { loop(); });
        return true;
    }

    void detach(int id) {
        bool empty = false;
        {
            std::lock_guard<std::mutex> lock(mMu);
            for (size_t i = 0; i < mPorts.size(); ++i) {
                if (mPorts[i].id == id) {
                    AMidiOutputPort_close(mPorts[i].port);
                    AMidiDevice_release(mPorts[i].dev);
                    mPorts.erase(mPorts.begin() + (long) i);
                    break;
                }
            }
            empty = mPorts.empty();
        }
        if (empty) stopThread();
    }

    void shutdown() {
        stopThread();
        std::lock_guard<std::mutex> lock(mMu);
        for (auto& p : mPorts) { AMidiOutputPort_close(p.port); AMidiDevice_release(p.dev); }
        mPorts.clear();
    }

private:
    struct Port {
        int id = 0;
        AMidiDevice* dev = nullptr;
        AMidiOutputPort* port = nullptr;
        uint8_t running = 0;
    };

    void stopThread() {
        mRun.store(false);
        if (mThread.joinable() && mThread.get_id() != std::this_thread::get_id()) mThread.join();
    }

    void loop() {
        setpriority(PRIO_PROCESS, (id_t) syscall(SYS_gettid), -19);   // best effort
        uint8_t buf[512];
        while (mRun.load()) {
            bool got = false;
            {
                std::lock_guard<std::mutex> lock(mMu);
                for (auto& p : mPorts) {
                    for (;;) {
                        int32_t opcode = 0;
                        size_t n = 0;
                        int64_t ts = 0;
                        const ssize_t r = AMidiOutputPort_receive(p.port, &opcode, buf, sizeof(buf), &n, &ts);
                        if (r <= 0) break;
                        got = true;
                        if (opcode == AMIDI_OPCODE_DATA) parse(p, buf, n, ts);
                    }
                }
            }
            if (!got) usleep(500);          // poll every 0.5 ms when idle
        }
    }

    void parse(Port& p, const uint8_t* msg, size_t count, int64_t ts) {
        auto& eng = *engine();
        size_t i = 0;
        while (i < count) {
            const uint8_t b = msg[i];
            if (b >= 0xF8) { i++; continue; }                     // realtime (clock...)
            if (b >= 0xF0) { p.running = 0; i++; continue; }      // sysex / system common
            if (b >= 0x80) { p.running = b; i++; }                // new status byte
            if (p.running == 0) { i++; continue; }
            const int type = p.running & 0xF0;
            const int ch = p.running & 0x0F;
            const size_t need = (type == 0xC0 || type == 0xD0) ? 1 : 2;
            if (i + need > count) break;
            const int d1 = msg[i] & 0x7F;
            const int d2 = need == 2 ? (msg[i + 1] & 0x7F) : 0;
            i += need;
            if (type == 0x90) eng.midiEvent(d2 > 0 ? EV_NOTE_ON : EV_NOTE_OFF, ch, d1, ts);   // vel 0 = note off
            else if (type == 0x80) eng.midiEvent(EV_NOTE_OFF, ch, d1, ts);
            else if (type == 0xB0 && (d1 == 123 || d1 == 120)) eng.midiEvent(EV_ALL_OFF, ch, 0, ts);  // all notes / sound off
        }
    }

    std::mutex mMu;
    std::vector<Port> mPorts;
    std::thread mThread;
    std::atomic<bool> mRun{false};
};

static MidiHub& hub() {
    static MidiHub h;
    return h;
}

// ---------------------------------------------------------------------------
// JNI  (class com.example.organplayer.Engine)
// ---------------------------------------------------------------------------
extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_example_organplayer_Engine_nativeStart(JNIEnv*, jobject) {
    return engine()->start() ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeStop(JNIEnv*, jobject) {
    engine()->stop();
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeKey(JNIEnv*, jobject, jint division, jint note, jboolean on) {
    engine()->uiEvent(on ? EV_NOTE_ON : EV_NOTE_OFF, division, note);
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeAllOff(JNIEnv*, jobject) {
    engine()->uiEvent(EV_ALL_OFF, 0, 0);
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeSetStopOn(JNIEnv*, jobject, jint index, jboolean on) {
    engine()->uiEvent(on ? EV_STOP_ON : EV_STOP_OFF, 0, index);
}
JNIEXPORT jint JNICALL
Java_com_example_organplayer_Engine_nativeSetBursts(JNIEnv*, jobject, jint n) {
    return engine()->setBursts(n);
}
JNIEXPORT jstring JNICALL
Java_com_example_organplayer_Engine_nativeStats(JNIEnv* env, jobject) {
    return env->NewStringUTF(engine()->stats().c_str());
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeResetStats(JNIEnv*, jobject) {
    engine()->resetStats();
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeSetMaster(JNIEnv*, jobject, jfloat v) {
    engine()->setMaster(v);
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeSetTremulant(JNIEnv*, jobject, jboolean on) {
    engine()->setTremulant(on != 0);
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeSetTremParams(JNIEnv*, jobject, jfloat periodMs, jfloat depthPct) {
    engine()->setTremParams(periodMs, depthPct);
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeSetChannelDivision(JNIEnv*, jobject, jint ch, jint div) {
    engine()->setChannelDivision(ch, div);
}

JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeClearOrgan(JNIEnv*, jobject) {
    engine()->clearOrgan();
}
JNIEXPORT jboolean JNICALL
Java_com_example_organplayer_Engine_nativeSetStop(JNIEnv* env, jobject, jint index, jint division, jboolean trem,
                                                  jintArray ids, jfloatArray gains, jfloatArray cents) {
    const jsize n = env->GetArrayLength(ids);
    std::vector<int> vi((size_t) n);
    std::vector<float> vg((size_t) n), vc((size_t) n);
    if (n > 0) {
        env->GetIntArrayRegion(ids, 0, n, reinterpret_cast<jint*>(vi.data()));
        env->GetFloatArrayRegion(gains, 0, std::min(n, env->GetArrayLength(gains)), vg.data());
        env->GetFloatArrayRegion(cents, 0, std::min(n, env->GetArrayLength(cents)), vc.data());
    }
    return engine()->setStop(index, division, trem != 0, vi, vg, vc) ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeLoadSamples(JNIEnv* env, jobject, jobject assetManager, jobjectArray paths) {
    jobject gref = env->NewGlobalRef(assetManager);          // kept for the life of the process
    AAssetManager* am = AAssetManager_fromJava(env, gref);
    const jsize n = env->GetArrayLength(paths);
    std::vector<std::string> list;
    list.reserve((size_t) n);
    for (jsize i = 0; i < n; ++i) {
        jstring js = (jstring) env->GetObjectArrayElement(paths, i);
        const char* c = env->GetStringUTFChars(js, nullptr);
        list.emplace_back(c ? c : "");
        if (c) env->ReleaseStringUTFChars(js, c);
        env->DeleteLocalRef(js);
    }
    engine()->loadSamples(am, std::move(list));
}
JNIEXPORT jint JNICALL
Java_com_example_organplayer_Engine_nativeLoadDone(JNIEnv*, jobject) { return engine()->loadDone(); }
JNIEXPORT jint JNICALL
Java_com_example_organplayer_Engine_nativeLoadTotal(JNIEnv*, jobject) { return engine()->loadTotal(); }
JNIEXPORT jint JNICALL
Java_com_example_organplayer_Engine_nativeLoadFailed(JNIEnv*, jobject) { return engine()->loadFailed(); }
JNIEXPORT jboolean JNICALL
Java_com_example_organplayer_Engine_nativeLoadFinished(JNIEnv*, jobject) { return engine()->loadFinished() ? JNI_TRUE : JNI_FALSE; }
JNIEXPORT jlong JNICALL
Java_com_example_organplayer_Engine_nativeLoadedKb(JNIEnv*, jobject) { return (jlong) engine()->loadedKb(); }
JNIEXPORT jstring JNICALL
Java_com_example_organplayer_Engine_nativeLoadError(JNIEnv* env, jobject) {
    return env->NewStringUTF(engine()->loadError().c_str());
}

JNIEXPORT jboolean JNICALL
Java_com_example_organplayer_Engine_nativeMidiAttach(JNIEnv* env, jobject, jobject device, jint id) {
    return hub().attach(env, device, id) ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeMidiDetach(JNIEnv*, jobject, jint id) {
    hub().detach(id);
}

}  // extern "C"
