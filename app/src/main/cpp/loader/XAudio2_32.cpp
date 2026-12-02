// XAudio2.7 (DirectX SDK June 2010) para invitados de 32 bits sobre DirectAAudioEngine.
// Proporciona IXAudio2, IXAudio2MasteringVoice, IXAudio2SubmixVoice e IXAudio2SourceVoice con vtables
// COM en memoria baja (< 4 GB) para habilitar audio en Bink Video y motores que usen XAudio2.

#include "XAudio2_32.h"

#include <android/log.h>
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "../audio/DirectAAudioEngine.h"
#include "FramePacing.h"
#include "LowMem.h"
#include "NativeDllInterceptor.h"
#include "Win32Arity.h"

#define LOG_TAG "HyperPlay.XAudio2_32"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace hyperplay {
namespace w32alias {
uintptr_t lowFor(void* host, const std::string& name);  // NativeDllInterceptor.cpp
}
namespace sehimpl {
uint64_t callGuest(uint64_t fn, const uint64_t* args, size_t argc);  // NativeDllInterceptor.cpp
}

namespace xaudio2_32 {
namespace {

using u32 = uint32_t;
using u64 = uint64_t;

constexpr u32 kOk = 0;
constexpr u32 kNoInterface = 0x80004002u;
constexpr u32 kPointer = 0x80004003u;
constexpr u32 kInvalidArg = 0x80070057u;
constexpr u32 kOutOfMemory = 0x8007000Eu;

template <typename T = uint8_t>
T* G(u32 a) { return reinterpret_cast<T*>(static_cast<uintptr_t>(a)); }
u32 L(const void* p) { return static_cast<u32>(reinterpret_cast<uintptr_t>(p)); }
void put32(u32 addr, u32 v) { if (addr != 0) std::memcpy(G<void>(addr), &v, 4); }
u32 rd32(u32 addr) { u32 v = 0; if (addr != 0) std::memcpy(&v, G<void>(addr), 4); return v; }

void* lowAlloc(size_t n) {
    static std::mutex m;
    static uint8_t* cur = nullptr;
    static size_t left = 0;
    std::lock_guard<std::mutex> lk(m);
    n = (n + 15) & ~size_t{15};
    if (n > 0x8000) {
        void* p = lowmem::mmapBelow4G((n + 0xFFF) & ~size_t{0xFFF});
        return p == MAP_FAILED ? nullptr : p;
    }
    if (cur == nullptr || left < n) {
        void* p = lowmem::mmapBelow4G(0x10000);
        if (p == MAP_FAILED) return nullptr;
        cur = static_cast<uint8_t*>(p);
        left = 0x10000;
    }
    uint8_t* r = cur;
    cur += n;
    left -= n;
    return r;
}

struct Format {
    u32 rate = 48000;
    u32 channels = 2;
    u32 bits = 16;
    u32 blockAlign = 4;
    bool isFloat = false;
};

bool readFormat(u32 addr, Format& f) {
    if (addr == 0) return false;
    const uint8_t* p = G(addr);
    uint16_t tag = 0, ch = 0, align = 0, bits = 0, cb = 0;
    u32 rate = 0;
    std::memcpy(&tag, p, 2);
    std::memcpy(&ch, p + 2, 2);
    std::memcpy(&rate, p + 4, 4);
    std::memcpy(&align, p + 12, 2);
    std::memcpy(&bits, p + 14, 2);
    std::memcpy(&cb, p + 16, 2);
    bool isFloat = tag == 3;
    if (tag == 0xFFFE && cb >= 22) {
        u32 sub = 0;
        std::memcpy(&sub, p + 24, 4);
        isFloat = sub == 3;
        if (sub != 1 && sub != 3) return false;
    } else if (tag != 1 && tag != 3) {
        return false;
    }
    if (ch == 0 || ch > 8 || rate < 4000 || rate > 192000) return false;
    if (isFloat ? bits != 32 : (bits != 8 && bits != 16 && bits != 24 && bits != 32)) return false;
    f.rate = rate;
    f.channels = ch;
    f.bits = bits;
    f.blockAlign = align != 0 ? align : ch * (bits / 8);
    f.isFloat = isFloat;
    return true;
}

float sampleAt(const Format& f, const uint8_t* frame, u32 ch) {
    const uint8_t* s = frame + ch * (f.bits / 8);
    if (f.isFloat) { float v; std::memcpy(&v, s, 4); return v; }
    switch (f.bits) {
        case 8: return (static_cast<float>(*s) - 128.0f) / 128.0f;
        case 16: { int16_t v; std::memcpy(&v, s, 2); return static_cast<float>(v) / 32768.0f; }
        case 24: {
            const int32_t v = (static_cast<int32_t>(s[0]) << 8 | static_cast<int32_t>(s[1]) << 16 |
                               static_cast<int32_t>(s[2]) << 24) >> 8;
            return static_cast<float>(v) / 8388608.0f;
        }
        default: { int32_t v; std::memcpy(&v, s, 4); return static_cast<float>(v) / 2147483648.0f; }
    }
}

int16_t to16(float v) {
    v *= 32767.0f;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return static_cast<int16_t>(v);
}

struct QueuedBuf {
    std::vector<uint8_t> data;
    u32 offset = 0;  // bytes consumidos
    u32 context = 0;
    u32 flags = 0;         // XAUDIO2_BUFFER.Flags (XAUDIO2_END_OF_STREAM = 0x40)
    bool started = false;  // ya se notificó OnBufferStart
};

struct Voice {
    u32 vtbl = 0;
    bool isSource = false;
    Format fmt;
    std::atomic<float> volume{1.0f};
    std::atomic<bool> playing{false};
    std::atomic<bool> quit{false};
    std::atomic<u64> samplesPlayed{0};
    std::atomic<u32> currentCtx{0};
    std::mutex mtx;
    std::deque<QueuedBuf> queue;
    std::thread pump;
    u32 callback = 0;                       // IXAudio2VoiceCallback* del invitado (0 = sin callbacks)
    std::atomic<bool> passPending{false};   // evita encolar varios OnVoiceProcessingPassStart
};

struct Engine {
    u32 vtbl = 0;
    std::atomic<u32> refs{1};
};

u32 g_vtEngine = 0;
u32 g_vtMasterVoice = 0;
u32 g_vtSourceVoice = 0;

Voice* V(u32 self) { return G<Voice>(self); }
Engine* E(u32 self) { return G<Engine>(self); }

// IXAudio2VoiceCallback (stdcall, `this` en la pila): 0 OnVoiceProcessingPassStart(bytes), 1 PassEnd,
// 2 OnStreamEnd, 3 OnBufferStart(ctx), 4 OnBufferEnd(ctx), 5 OnLoopEnd(ctx), 6 OnVoiceError(ctx, hr).
enum : u32 { kCbPassStart = 0, kCbPassEnd = 1, kCbStreamEnd = 2, kCbBufferStart = 3, kCbBufferEnd = 4 };
struct CbEvent { Voice* v; u32 slot; u32 arg; };
std::mutex g_cbMtx;
std::condition_variable g_cbCv;
std::deque<CbEvent> g_cbQueue;
void postCb(Voice* v, u32 slot, u32 arg) {
    if (v == nullptr || v->callback == 0) return;
    { std::lock_guard<std::mutex> lk(g_cbMtx); g_cbQueue.push_back({v, slot, arg}); }
    g_cbCv.notify_one();
}
// Cuerpo del hilo INVITADO de callbacks (entra por un thunk desde CreateThread): aquí hay backend JIT,
// así que sehimpl::callGuest puede ejecutar los métodos del callback del juego. No retorna.
u32 CbThreadMain(u32) {
    LOGI("Hilo de callbacks XAudio2 activo");
    for (;;) {
        CbEvent e{};
        {
            std::unique_lock<std::mutex> lk(g_cbMtx);
            g_cbCv.wait(lk, [] { return !g_cbQueue.empty(); });
            e = g_cbQueue.front();
            g_cbQueue.pop_front();
        }
        if (e.slot == kCbPassStart) e.v->passPending.store(false, std::memory_order_release);
        if (e.v->quit.load(std::memory_order_acquire)) continue;
        const u32 cb = e.v->callback;
        const u32 vt = rd32(cb);
        const u32 fn = vt != 0 ? rd32(vt + 4 * e.slot) : 0;
        if (fn == 0) continue;
        const bool hasArg = e.slot == kCbPassStart || e.slot == kCbBufferStart || e.slot == kCbBufferEnd;
        const uint64_t args[2] = {cb, e.arg};
        sehimpl::callGuest(fn, args, hasArg ? 2 : 1);
    }
    return 0;
}
void ensureCbThread() {
    static std::once_flag once;
    std::call_once(once, [] {
        const uintptr_t start = w32alias::lowFor(w32arity::hpFn(&CbThreadMain), "xaudio2_7.dll!CallbackThread");
        void* h = NativeDllInterceptor::win_CreateThread(nullptr, 0, reinterpret_cast<void*>(start), nullptr, 0, nullptr);
        if (h == nullptr) LOGW("No se pudo crear el hilo de callbacks XAudio2");
    });
}

void pumpLoop(Voice* v) {
    DirectAAudioEngine engine;
    bool haveEngine = engine.start(static_cast<int32_t>(v->fmt.rate), 2, 40);
    const u32 periodFrames = std::max<u32>(1, v->fmt.rate / 100);  // 10 ms
    std::vector<int16_t> out(static_cast<size_t>(periodFrames) * 2);
    LOGI("SourceVoice %u Hz %u ch %s%u, AAudio=%d", v->fmt.rate, v->fmt.channels,
         v->fmt.isFloat ? "float" : "pcm", v->fmt.bits, haveEngine ? 1 : 0);
    auto next = std::chrono::steady_clock::now();
    bool pausedStop = false;
    while (!v->quit.load(std::memory_order_acquire)) {
        if (pacing::paused()) {
            if (haveEngine) { engine.stop(); haveEngine = false; pausedStop = true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            next = std::chrono::steady_clock::now();
            continue;
        }
        if (pausedStop) { pausedStop = false; haveEngine = engine.start(static_cast<int32_t>(v->fmt.rate), 2, 40); }
        if (!v->playing.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            next = std::chrono::steady_clock::now();
            continue;
        }

        const u32 periodBytes = periodFrames * v->fmt.blockAlign;
        if (v->callback != 0) {
            u32 queuedBytes = 0;
            {
                std::lock_guard<std::mutex> lk(v->mtx);
                for (const auto& q : v->queue) queuedBytes += static_cast<u32>(q.data.size()) - q.offset;
            }
            if (!v->passPending.exchange(true, std::memory_order_acq_rel))
                postCb(v, kCbPassStart, queuedBytes >= periodBytes ? 0u : periodBytes - queuedBytes);
        }

        u32 filled = 0;
        const float g = v->volume.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(v->mtx);
            while (filled < periodFrames && !v->queue.empty()) {
                QueuedBuf& qb = v->queue.front();
                if (!qb.started) {
                    qb.started = true;
                    postCb(v, kCbBufferStart, qb.context);
                }
                v->currentCtx.store(qb.context, std::memory_order_relaxed);
                while (filled < periodFrames && qb.offset + v->fmt.blockAlign <= qb.data.size()) {
                    const uint8_t* frame = qb.data.data() + qb.offset;
                    const float l = sampleAt(v->fmt, frame, 0) * g;
                    const float r = (v->fmt.channels >= 2 ? sampleAt(v->fmt, frame, 1) : sampleAt(v->fmt, frame, 0)) * g;
                    out[filled * 2] = to16(l);
                    out[filled * 2 + 1] = to16(r);
                    qb.offset += v->fmt.blockAlign;
                    ++filled;
                }
                if (qb.offset + v->fmt.blockAlign > qb.data.size()) {
                    const u32 ctxDone = qb.context;
                    const bool eos = (qb.flags & 0x40u) != 0;
                    v->queue.pop_front();
                    postCb(v, kCbBufferEnd, ctxDone);
                    if (eos) postCb(v, kCbStreamEnd, 0);
                }
            }
            if (v->queue.empty()) v->currentCtx.store(0, std::memory_order_relaxed);
        }
        if (v->callback != 0 && filled > 0) postCb(v, kCbPassEnd, 0);
        if (filled == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            next = std::chrono::steady_clock::now();
            continue;
        }
        for (u32 i = filled; i < periodFrames; ++i) out[i * 2] = out[i * 2 + 1] = 0;

        bool wrote = false;
        if (haveEngine && engine.isRunning()) {
            u32 done = 0;
            for (int tries = 0; tries < 30 && done < periodFrames && !v->quit.load(); ++tries) {
                const int32_t n = engine.writePcm(out.data() + done * 2, static_cast<int32_t>(periodFrames - done));
                if (n > 0) done += static_cast<u32>(n);
            }
            wrote = done > 0;
        }
        if (!wrote) {
            next += std::chrono::microseconds(10000);
            std::this_thread::sleep_until(next);
        }
        v->samplesPlayed.fetch_add(filled, std::memory_order_relaxed);
    }
    engine.stop();
}

// --- IXAudio2Voice (base de Mastering/Submix/Source) ---
void V_GetVoiceDetails(u32 t, u32 pDetails) {
    if (pDetails == 0) return;
    Voice* v = V(t);
    put32(pDetails, 0);
    put32(pDetails + 4, v->fmt.channels);
    put32(pDetails + 8, v->fmt.rate);
}
u32 V_Ok1(u32) { return kOk; }
u32 V_Ok2(u32, u32) { return kOk; }
u32 V_Ok3(u32, u32, u32) { return kOk; }
u32 V_Ok4(u32, u32, u32, u32) { return kOk; }
u32 V_Ok5(u32, u32, u32, u32, u32) { return kOk; }
u32 V_Ok6(u32, u32, u32, u32, u32, u32) { return kOk; }
u32 V_GetEffectState(u32, u32, u32 pEnabled) { put32(pEnabled, 0); return kOk; }
void V_GetFilter(u32, u32 pParams) { if (pParams != 0) std::memset(G<void>(pParams), 0, 8); }
void V_GetOutFilter(u32, u32, u32 pParams) { if (pParams != 0) std::memset(G<void>(pParams), 0, 8); }
u32 V_SetVolume(u32 t, u32 volBits, u32) {
    float vol = 1.0f;
    std::memcpy(&vol, &volBits, 4);
    V(t)->volume.store(std::clamp(vol, 0.0f, 4.0f), std::memory_order_relaxed);
    return kOk;
}
void V_GetVolume(u32 t, u32 pVol) {
    if (pVol == 0) return;
    const float vol = V(t)->volume.load(std::memory_order_relaxed);
    std::memcpy(G<void>(pVol), &vol, 4);
}
void V_GetChannelVolumes(u32, u32 ch, u32 pVols) {
    if (pVols == 0) return;
    const float one = 1.0f;
    for (u32 i = 0; i < ch; ++i) std::memcpy(G<void>(pVols + i * 4), &one, 4);
}
void V_DestroyVoice(u32 t) {
    Voice* v = V(t);
    if (v == nullptr) return;
    v->playing.store(false);
    v->quit.store(true, std::memory_order_release);
    if (v->pump.joinable()) v->pump.detach();
}
u32 M_GetChannelMask(u32, u32 pMask) { put32(pMask, 0x3); return kOk; }

// --- IXAudio2SourceVoice ---
u32 S_Start(u32 t, u32, u32) {
    Voice* v = V(t);
    v->playing.store(true, std::memory_order_release);
    if (!v->pump.joinable()) v->pump = std::thread(pumpLoop, v);
    return kOk;
}
u32 S_Stop(u32 t, u32, u32) {
    V(t)->playing.store(false, std::memory_order_release);
    return kOk;
}
u32 S_SubmitSourceBuffer(u32 t, u32 pBuffer, u32) {
    Voice* v = V(t);
    if (pBuffer == 0) return kPointer;
    const u32 bytes = rd32(pBuffer + 4);
    const u32 dataAddr = rd32(pBuffer + 8);
    const u32 flags = rd32(pBuffer + 0);
    const u32 ctx = rd32(pBuffer + 32);
    // Se encola aunque no tenga datos para que OnBufferEnd/OnStreamEnd se disparen igualmente.
    QueuedBuf qb;
    if (bytes > 0 && dataAddr != 0) {
        qb.data.resize(bytes);
        std::memcpy(qb.data.data(), G<void>(dataAddr), bytes);
    }
    qb.context = ctx;
    qb.flags = flags;
    std::lock_guard<std::mutex> lk(v->mtx);
    v->queue.push_back(std::move(qb));
    return kOk;
}
u32 S_FlushSourceBuffers(u32 t) {
    Voice* v = V(t);
    std::vector<u32> removed;
    {
        std::lock_guard<std::mutex> lk(v->mtx);
        // El búfer en curso (ya iniciado) permanece en la cola; el resto se descarta.
        const size_t keep = (!v->queue.empty() && v->queue.front().started) ? 1 : 0;
        for (size_t i = keep; i < v->queue.size(); ++i) removed.push_back(v->queue[i].context);
        v->queue.erase(v->queue.begin() + static_cast<std::ptrdiff_t>(keep), v->queue.end());
        if (v->queue.empty()) v->currentCtx.store(0, std::memory_order_relaxed);
    }
    for (const u32 c : removed) postCb(v, kCbBufferEnd, c);
    return kOk;
}
void S_GetState(u32 t, u32 pState) {
    if (pState == 0) return;
    Voice* v = V(t);
    u32 queued = 0;
    {
        std::lock_guard<std::mutex> lk(v->mtx);
        queued = static_cast<u32>(v->queue.size());
    }
    const u32 ctx = v->currentCtx.load(std::memory_order_relaxed);
    const u64 samples = v->samplesPlayed.load(std::memory_order_relaxed);
    put32(pState, ctx);
    put32(pState + 4, queued);
    std::memcpy(G<void>(pState + 8), &samples, 8);
}
void S_GetFreqRatio(u32, u32 pRatio) {
    if (pRatio == 0) return;
    const float one = 1.0f;
    std::memcpy(G<void>(pRatio), &one, 4);
}

// --- IXAudio2 ---
u32 E_QI(u32 t, u32 riid, u32 ppv) {
    const u32 iid = rd32(riid);
    if (iid == 0x00000000u || iid == 0x8BCF1F58u) {
        E(t)->refs.fetch_add(1);
        put32(ppv, t);
        return kOk;
    }
    put32(ppv, 0);
    return kNoInterface;
}
u32 E_AddRef(u32 t) { return E(t)->refs.fetch_add(1) + 1; }
u32 E_Release(u32 t) { return E(t)->refs.fetch_sub(1) - 1; }
u32 E_GetDeviceCount(u32, u32 pCount) { put32(pCount, 1); return kOk; }
u32 E_GetDeviceDetails(u32, u32 index, u32 pDetails) {
    LOGI("GetDeviceDetails(%u, 0x%x)", index, pDetails);
    if (pDetails == 0) return kPointer;
    if (index != 0) return kInvalidArg;
    std::memset(G<void>(pDetails), 0, 1068);
    // DeviceID / DisplayName (UTF-16LE)
    const uint16_t id[] = {'D','e','f','a','u','l','t',0};
    const uint16_t name[] = {'H','y','p','e','r','P','l','a','y',' ','A','u','d','i','o',0};
    std::memcpy(G<void>(pDetails), id, sizeof(id));
    std::memcpy(G<void>(pDetails + 512), name, sizeof(name));
    put32(pDetails + 1024, 0xF);  // GlobalDefaultDevice
    // WAVEFORMATEX en offset 1028
    uint8_t* wf = G<uint8_t>(pDetails + 1028);
    const uint16_t tag = 1, ch = 2, align = 4, bits = 16;
    const u32 rate = 48000, avg = 192000;
    std::memcpy(wf, &tag, 2);
    std::memcpy(wf + 2, &ch, 2);
    std::memcpy(wf + 4, &rate, 4);
    std::memcpy(wf + 8, &avg, 4);
    std::memcpy(wf + 12, &align, 2);
    std::memcpy(wf + 14, &bits, 2);
    return kOk;
}
u32 E_Initialize(u32, u32, u32) { return kOk; }
u32 E_RegCb(u32, u32) { return kOk; }
void E_UnregCb(u32, u32) {}
u32 E_CreateSourceVoice(u32, u32 ppVoice, u32 pSourceFmt, u32 flags, u32, u32 pCallback, u32, u32) {
    if (ppVoice == 0) return kPointer;
    Format f;
    if (!readFormat(pSourceFmt, f)) {
        // Diagnóstico: formato rechazado (tag/canales/Hz/bits tal como los pasa el juego).
        uint16_t tag = 0, ch = 0, bits = 0;
        u32 rate = 0;
        if (pSourceFmt != 0) {
            std::memcpy(&tag, G(pSourceFmt), 2);
            std::memcpy(&ch, G(pSourceFmt) + 2, 2);
            std::memcpy(&rate, G(pSourceFmt) + 4, 4);
            std::memcpy(&bits, G(pSourceFmt) + 14, 2);
        }
        LOGW("CreateSourceVoice RECHAZADO: tag=0x%x ch=%u %u Hz bits=%u flags=0x%x", tag, ch, rate, bits, flags);
        put32(ppVoice, 0);
        return kInvalidArg;
    }
    void* mem = lowAlloc(sizeof(Voice));
    if (mem == nullptr) { put32(ppVoice, 0); return kOutOfMemory; }
    auto* v = new (mem) Voice();
    v->vtbl = g_vtSourceVoice;
    v->isSource = true;
    v->fmt = f;
    v->callback = pCallback;
    if (pCallback != 0) ensureCbThread();
    put32(ppVoice, L(v));
    LOGI("CreateSourceVoice(%u Hz %u ch %s%u, cb=0x%x) -> 0x%x", f.rate, f.channels, f.isFloat ? "float" : "pcm",
         f.bits, pCallback, L(v));
    return kOk;
}
u32 E_CreateSubmixVoice(u32, u32 ppVoice, u32 ch, u32 rate, u32, u32, u32, u32) {
    if (ppVoice == 0) return kPointer;
    void* mem = lowAlloc(sizeof(Voice));
    if (mem == nullptr) { put32(ppVoice, 0); return kOutOfMemory; }
    auto* v = new (mem) Voice();
    v->vtbl = g_vtMasterVoice;
    v->fmt.channels = ch != 0 ? ch : 2;
    v->fmt.rate = rate != 0 ? rate : 48000;
    put32(ppVoice, L(v));
    return kOk;
}
u32 E_CreateMasteringVoice(u32, u32 ppVoice, u32 ch, u32 rate, u32, u32, u32) {
    if (ppVoice == 0) return kPointer;
    void* mem = lowAlloc(sizeof(Voice));
    if (mem == nullptr) { put32(ppVoice, 0); return kOutOfMemory; }
    auto* v = new (mem) Voice();
    v->vtbl = g_vtMasterVoice;
    v->fmt.channels = ch != 0 ? ch : 2;
    v->fmt.rate = rate != 0 ? rate : 48000;
    put32(ppVoice, L(v));
    LOGI("CreateMasteringVoice(%u ch, %u Hz) -> 0x%x", v->fmt.channels, v->fmt.rate, L(v));
    return kOk;
}
u32 E_StartEngine(u32) { return kOk; }
void E_StopEngine(u32) {}
u32 E_CommitChanges(u32, u32) { return kOk; }
void E_GetPerfData(u32, u32 pPerf) { if (pPerf != 0) std::memset(G<void>(pPerf), 0, 64); }
void E_SetDebugConfig(u32, u32, u32) {}

u32 makeVtable(const std::vector<void*>& m, const char* name) {
    auto* vt = static_cast<u32*>(lowAlloc(4 * m.size()));
    if (vt == nullptr) return 0;
    for (size_t i = 0; i < m.size(); ++i)
        vt[i] = static_cast<u32>(w32alias::lowFor(m[i], std::string("xaudio2_7.dll!") + name + "#" + std::to_string(i)));
    return L(vt);
}

void ensureVtables() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::vector<void*> baseVoice = {
            w32arity::hpFn(&V_GetVoiceDetails),  // 0
            w32arity::hpFn(&V_Ok2),              // 1 SetOutputVoices
            w32arity::hpFn(&V_Ok2),              // 2 SetEffectChain
            w32arity::hpFn(&V_Ok3),              // 3 EnableEffect
            w32arity::hpFn(&V_Ok3),              // 4 DisableEffect
            w32arity::hpFn(&V_GetEffectState),   // 5
            w32arity::hpFn(&V_Ok5),              // 6 SetEffectParameters
            w32arity::hpFn(&V_Ok4),              // 7 GetEffectParameters
            w32arity::hpFn(&V_Ok3),              // 8 SetFilterParameters
            w32arity::hpFn(&V_GetFilter),        // 9
            w32arity::hpFn(&V_Ok4),              // 10 SetOutputFilterParameters
            w32arity::hpFn(&V_GetOutFilter),     // 11
            w32arity::hpFn(&V_SetVolume),        // 12
            w32arity::hpFn(&V_GetVolume),        // 13
            w32arity::hpFn(&V_Ok4),              // 14 SetChannelVolumes
            w32arity::hpFn(&V_GetChannelVolumes),// 15
            w32arity::hpFn(&V_Ok6),              // 16 SetOutputMatrix
            w32arity::hpFn(&V_Ok5),              // 17 GetOutputMatrix
            w32arity::hpFn(&V_DestroyVoice),     // 18
        };
        auto masterMethods = baseVoice;
        masterMethods.push_back(w32arity::hpFn(&M_GetChannelMask));  // 19 (opcional en 2.8)
        g_vtMasterVoice = makeVtable(masterMethods, "IXAudio2Voice");

        auto srcMethods = baseVoice;
        srcMethods.push_back(w32arity::hpFn(&S_Start));               // 19
        srcMethods.push_back(w32arity::hpFn(&S_Stop));                // 20
        srcMethods.push_back(w32arity::hpFn(&S_SubmitSourceBuffer));  // 21
        srcMethods.push_back(w32arity::hpFn(&S_FlushSourceBuffers));  // 22
        srcMethods.push_back(w32arity::hpFn(&V_Ok1));                 // 23 Discontinuity
        srcMethods.push_back(w32arity::hpFn(&V_Ok2));                 // 24 ExitLoop
        srcMethods.push_back(w32arity::hpFn(&S_GetState));            // 25
        srcMethods.push_back(w32arity::hpFn(&V_Ok3));                 // 26 SetFrequencyRatio
        srcMethods.push_back(w32arity::hpFn(&S_GetFreqRatio));        // 27
        srcMethods.push_back(w32arity::hpFn(&V_Ok2));                 // 28 SetSourceSampleRate
        g_vtSourceVoice = makeVtable(srcMethods, "IXAudio2SourceVoice");

        g_vtEngine = makeVtable({
            w32arity::hpFn(&E_QI),                    // 0
            w32arity::hpFn(&E_AddRef),                // 1
            w32arity::hpFn(&E_Release),               // 2
            w32arity::hpFn(&E_GetDeviceCount),        // 3
            w32arity::hpFn(&E_GetDeviceDetails),      // 4
            w32arity::hpFn(&E_Initialize),            // 5
            w32arity::hpFn(&E_RegCb),                 // 6
            w32arity::hpFn(&E_UnregCb),               // 7
            w32arity::hpFn(&E_CreateSourceVoice),     // 8
            w32arity::hpFn(&E_CreateSubmixVoice),     // 9
            w32arity::hpFn(&E_CreateMasteringVoice),  // 10
            w32arity::hpFn(&E_StartEngine),           // 11
            w32arity::hpFn(&E_StopEngine),            // 12
            w32arity::hpFn(&E_CommitChanges),         // 13
            w32arity::hpFn(&E_GetPerfData),           // 14
            w32arity::hpFn(&E_SetDebugConfig),        // 15
        }, "IXAudio2");
    });
}

}  // namespace

u32 create() {
    ensureVtables();
    void* mem = lowAlloc(sizeof(Engine));
    if (mem == nullptr) return 0;
    auto* e = new (mem) Engine();
    e->vtbl = g_vtEngine;
    LOGI("IXAudio2 creado en 0x%x", L(e));
    return L(e);
}

}  // namespace xaudio2_32
}  // namespace hyperplay
