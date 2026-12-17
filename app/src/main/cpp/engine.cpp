// OrganPlayer v0.1 - step 4: low-latency audio + native MIDI test engine.
// No samples yet: a simple additive "organ-ish" tone is synthesized per MIDI note,
// so we can measure the real MIDI -> sound path on the tablet.
//
// Rules for the audio callback: no malloc, no locks, no logging, no JNI.
// Events reach it through lock-free single-producer queues.
#include <jni.h>
#include <oboe/Oboe.h>
#include <amidi/AMidi.h>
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

#define LOG_TAG "OrganV01"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static inline int64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000LL + (int64_t) ts.tv_nsec;
}

// ---------------------------------------------------------------------------
// Lock-free single-producer / single-consumer event queue
// ---------------------------------------------------------------------------
struct Event {
    int type = 0;        // 1 = note on, 2 = note off, 3 = all notes off
    int note = 0;
    int vel = 0;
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
// Audio engine
// ---------------------------------------------------------------------------
class Engine : public oboe::AudioStreamDataCallback,
               public oboe::AudioStreamErrorCallback,
               public std::enable_shared_from_this<Engine> {
public:
    bool start() {
        std::lock_guard<std::mutex> lock(mLock);
        if (mStream) { mStream->close(); mStream.reset(); }
        if (mTable.empty()) buildTable();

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
        mAttackStep = 1.0f / (0.004f * mRate);     // 4 ms attack
        mReleaseStep = 1.0f / (0.060f * mRate);    // 60 ms fade-out
        mXrunBase = 0;
        for (auto& v : mVoices) v.active = false;

        mStream->setBufferSizeInFrames(mStream->getFramesPerBurst() * mBursts.load());

        r = mStream->requestStart();
        if (r != oboe::Result::OK) {
            LOGE("requestStart failed: %s", oboe::convertToText(r));
            return false;
        }
        LOGI("Audio started: burst %d, buffer %d, rate %d", mStream->getFramesPerBurst(),
             mStream->getBufferSizeInFrames(), mStream->getSampleRate());
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mLock);
        if (mStream) {
            mStream->stop();
            mStream->close();
            mStream.reset();
        }
    }

    // Buffer size = n bursts (1 = lowest latency, more = safer). Returns buffer size in frames.
    int setBursts(int n) {
        n = std::max(1, std::min(8, n));
        mBursts.store(n);
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStream) return 0;
        mStream->setBufferSizeInFrames(mStream->getFramesPerBurst() * n);
        return mStream->getBufferSizeInFrames();
    }

    // Called from the UI thread (touch keys). Single producer for mUiQ.
    void uiEvent(int type, int note, int vel) {
        Event e; e.type = type; e.note = note; e.vel = vel; e.tNs = nowNs();
        mUiQ.push(e);
        if (type == 1) mUiNotes.fetch_add(1);
    }

    // Called from the MIDI thread. Single producer for mMidiQ.
    void midiEvent(int type, int note, int vel, int64_t tsNs) {
        const int64_t now = nowNs();
        if (tsNs > 0 && now >= tsNs) {
            const int64_t us = (now - tsNs) / 1000;
            mUsbLastUs.store(us);
            if (us > mUsbMaxUs.load()) mUsbMaxUs.store(us);
        }
        Event e; e.type = type; e.note = note; e.vel = vel; e.tNs = now;
        mMidiQ.push(e);
        if (type == 1) mMidiNotes.fetch_add(1);
    }

    void resetStats() {
        mQLastUs.store(0); mQMaxUs.store(0);
        mUsbLastUs.store(0); mUsbMaxUs.store(0);
        mLoadAvg.store(0.0f); mLoadMax.store(0.0f);
        mMidiNotes.store(0); mUiNotes.store(0);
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
        char buf[900];
        snprintf(buf, sizeof(buf),
                 "Audio: %s | %s | %s | %d Hz | mono float\n"
                 "Burst %d | Buffer %d frames = %.1f ms | xruns %d\n"
                 "Output latency (device-reported): %s\n"
                 "MIDI waits for the audio callback: last %.1f ms | peak %.1f ms\n"
                 "USB -> app lag (MIDI thread): last %.2f ms | peak %.2f ms\n"
                 "Rough key-to-sound estimate: %s\n"
                 "DSP load: avg %.0f%% | peak %.0f%% (100%% = glitch)\n"
                 "Notes: MIDI %d | touch %d",
                 oboe::convertToText(mStream->getAudioApi()),
                 perfText(mStream->getPerformanceMode()), shareText(mStream->getSharingMode()),
                 mStream->getSampleRate(),
                 mStream->getFramesPerBurst(), mStream->getBufferSizeInFrames(),
                 mStream->getBufferSizeInFrames() * 1000.0 / mStream->getSampleRate(), xruns,
                 latBuf, qLast, qMax,
                 mUsbLastUs.load() / 1000.0, mUsbMaxUs.load() / 1000.0,
                 totBuf,
                 (double) (mLoadAvg.load() * 100.0f), (double) (mLoadMax.load() * 100.0f),
                 mMidiNotes.load(), mUiNotes.load());
        return buf;
    }

    // ---- audio callback ----
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream*, void* audioData,
                                          int32_t numFrames) override {
        const int64_t t0 = nowNs();
        float* out = static_cast<float*>(audioData);

        drain(mMidiQ, t0, true);
        drain(mUiQ, t0, false);

        const float* tab = mTable.data();
        for (int i = 0; i < numFrames; ++i) {
            float acc = 0.0f;
            for (auto& v : mVoices) {
                if (!v.active) continue;
                v.phase += v.inc;
                if (v.phase >= 1.0f) v.phase -= 1.0f;
                const float fi = v.phase * (float) kTableSize;
                const int ix = ((int) fi) & (kTableSize - 1);
                const float fr = fi - std::floor(fi);
                const float s = tab[ix] + (tab[ix + 1] - tab[ix]) * fr;
                if (v.releasing) {
                    v.env -= mReleaseStep;
                    if (v.env <= 0.0f) { v.env = 0.0f; v.active = false; continue; }
                } else if (v.env < 1.0f) {
                    v.env += mAttackStep;
                    if (v.env > 1.0f) v.env = 1.0f;
                }
                acc += s * v.env * v.gain;
            }
            out[i] = std::tanh(acc);
        }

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
    static constexpr int kTableSize = 2048;     // power of two
    static constexpr size_t kVoices = 32;

    struct Voice {
        bool active = false;
        bool releasing = false;
        int note = 0;
        float phase = 0.0f;
        float inc = 0.0f;
        float env = 0.0f;
        float gain = 0.1f;
    };

    void buildTable() {
        mTable.assign((size_t) kTableSize + 1, 0.0f);
        double mx = 1e-9;
        std::vector<double> t((size_t) kTableSize + 1);
        for (int i = 0; i <= kTableSize; ++i) {
            const double x = 2.0 * M_PI * (double) i / (double) kTableSize;
            const double v = std::sin(x) + 0.50 * std::sin(2 * x) + 0.30 * std::sin(3 * x)
                           + 0.20 * std::sin(4 * x) + 0.10 * std::sin(6 * x);
            t[(size_t) i] = v;
            mx = std::max(mx, std::fabs(v));
        }
        for (int i = 0; i <= kTableSize; ++i) mTable[(size_t) i] = (float) (t[(size_t) i] / mx);
    }

    void drain(SpscQueue<1024>& q, int64_t now, bool isMidi) {
        Event e;
        while (q.pop(e)) {
            if (e.type == 1) {
                voiceOn(e.note, e.vel);
                if (isMidi) {
                    const int64_t us = (now - e.tNs) / 1000;
                    mQLastUs.store(us, std::memory_order_relaxed);
                    if (us > mQMaxUs.load(std::memory_order_relaxed)) mQMaxUs.store(us, std::memory_order_relaxed);
                }
            } else if (e.type == 2) {
                voiceOff(e.note);
            } else if (e.type == 3) {
                for (auto& v : mVoices) if (v.active) v.releasing = true;
            }
        }
    }

    void voiceOn(int note, int vel) {
        note = std::max(0, std::min(127, note));
        Voice* v = nullptr;
        bool again = false;
        for (auto& x : mVoices) if (x.active && x.note == note) { v = &x; again = true; break; }
        if (!v) for (auto& x : mVoices) if (!x.active) { v = &x; break; }
        if (!v) {                                   // steal the quietest voice
            float m = 1e9f;
            for (auto& x : mVoices) if (x.env < m) { m = x.env; v = &x; }
        }
        const float freq = 440.0f * std::pow(2.0f, (float) (note - 69) / 12.0f);
        v->note = note;
        v->inc = freq / mRate;
        v->gain = 0.10f * (0.5f + 0.5f * (float) vel / 127.0f);
        v->releasing = false;
        if (!again) { v->phase = 0.0f; v->env = 0.0f; }
        v->active = true;
    }

    void voiceOff(int note) {
        for (auto& x : mVoices) if (x.active && x.note == note) x.releasing = true;
    }

    std::mutex mLock;                          // never taken on the audio thread
    std::shared_ptr<oboe::AudioStream> mStream;
    std::vector<float> mTable;
    std::array<Voice, kVoices> mVoices;
    SpscQueue<1024> mMidiQ;
    SpscQueue<1024> mUiQ;
    float mRate = 48000.0f;
    float mAttackStep = 0.01f;
    float mReleaseStep = 0.001f;
    int mXrunBase = 0;
    std::atomic<int> mBursts{2};
    std::atomic<int64_t> mQLastUs{0}, mQMaxUs{0}, mUsbLastUs{0}, mUsbMaxUs{0};
    std::atomic<float> mLoadAvg{0.0f}, mLoadMax{0.0f};
    std::atomic<int> mMidiNotes{0}, mUiNotes{0};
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
            const size_t need = (type == 0xC0 || type == 0xD0) ? 1 : 2;
            if (i + need > count) break;
            const int d1 = msg[i] & 0x7F;
            const int d2 = need == 2 ? (msg[i + 1] & 0x7F) : 0;
            i += need;
            if (type == 0x90) eng.midiEvent(d2 > 0 ? 1 : 2, d1, d2, ts);   // note on vel 0 = note off
            else if (type == 0x80) eng.midiEvent(2, d1, d2, ts);
            else if (type == 0xB0 && d1 == 123) eng.midiEvent(3, 0, 0, ts); // all notes off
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
Java_com_example_organplayer_Engine_nativeNoteOn(JNIEnv*, jobject, jint note, jint velocity) {
    engine()->uiEvent(1, note, velocity);
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeNoteOff(JNIEnv*, jobject, jint note) {
    engine()->uiEvent(2, note, 0);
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
JNIEXPORT jboolean JNICALL
Java_com_example_organplayer_Engine_nativeMidiAttach(JNIEnv* env, jobject, jobject device, jint id) {
    return hub().attach(env, device, id) ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT void JNICALL
Java_com_example_organplayer_Engine_nativeMidiDetach(JNIEnv*, jobject, jint id) {
    hub().detach(id);
}

}  // extern "C"
