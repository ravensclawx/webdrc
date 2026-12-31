// Browser WebCodecs hardware H.264 decoder bridge for host::FfH264.
// Uses monotonic reqSeq/respSeq WASM atomics (zero ABA / zero spin) to communicate
// asynchronously with the browser's hardware VideoDecoder.
#include "host/video/ffmpeg_h264.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace web_video {

constexpr uint32_t kMaxInBytes = 262144; // 256 KiB per Annex-B picture
constexpr uint32_t kMaxYBytes  = 864 * 480;
constexpr uint32_t kMaxUvBytes = 864 * 240;

struct alignas(8) VideoBridge {
    int32_t reqSeq;    // +0:  incremented & notified by C++
    int32_t respSeq;   // +4:  set to reqSeq & notified by JS
    int32_t cmd;       // +8:  1=decode, 2=reset
    int32_t respCode;  // +12: 1=ok_i420, 2=ok_nv12, -1=err
    uint32_t inLen;    // +16: Annex-B byte count
    uint32_t isKey;    // +20: 1 if IDR keyframe
    uint32_t width;    // +24: decoded width
    uint32_t height;   // +28: decoded height
    uint32_t yStride;  // +32: luma stride
    uint32_t uvStride; // +36: chroma stride
    uint32_t jsReady;  // +40: 1 once JS WebCodecs bridge has attached
    uint32_t _pad;     // +44
    uint8_t inBuf[kMaxInBytes];       // +48
    uint8_t outY[kMaxYBytes];         // +48 + 262144
    uint8_t outUv[kMaxUvBytes];       // +48 + 262144 + 414720
};

static_assert(offsetof(VideoBridge, reqSeq) == 0);
static_assert(offsetof(VideoBridge, respSeq) == 4);
static_assert(offsetof(VideoBridge, cmd) == 8);
static_assert(offsetof(VideoBridge, respCode) == 12);
static_assert(offsetof(VideoBridge, jsReady) == 40);
static_assert(offsetof(VideoBridge, inBuf) == 48);

static VideoBridge* g_bridge = nullptr;
static std::mutex g_mu;

VideoBridge* Bridge() {
    if (!g_bridge) {
        g_bridge = new VideoBridge{};
    }
    return g_bridge;
}

static bool IsKeySlice(const uint8_t* p, size_t n) {
    for (size_t i = 0; i + 4 < n; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) {
            const uint8_t nalType = p[i + 4] & 0x1Fu;
            if (nalType == 5) return true;
        }
    }
    return false;
}

static int32_t CallVideoLocked(int32_t cmd, int64_t timeoutMs) {
    auto* b = Bridge();
    if (!__atomic_load_n(&b->jsReady, __ATOMIC_ACQUIRE)) return -1;
    const int32_t nextSeq = __atomic_load_n(&b->reqSeq, __ATOMIC_RELAXED) + 1;
    b->cmd = cmd;
    b->respCode = -1;
    __atomic_store_n(&b->reqSeq, nextSeq, __ATOMIC_RELEASE);
#ifdef __EMSCRIPTEN__
    __builtin_wasm_memory_atomic_notify(&b->reqSeq, 1);
    const int64_t waitNs = timeoutMs * 1000000LL;
    for (;;) {
        const int32_t cur = __atomic_load_n(&b->respSeq, __ATOMIC_ACQUIRE);
        if (cur == nextSeq) break;
        const int r = __builtin_wasm_memory_atomic_wait32(&b->respSeq, cur, waitNs);
        if (r == 2 && __atomic_load_n(&b->respSeq, __ATOMIC_ACQUIRE) != nextSeq) {
            return -1;
        }
    }
#endif
    return b->respCode;
}

} // namespace web_video

extern "C" uint32_t vwug_get_video_bridge_ptr() {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(web_video::Bridge()));
}

namespace host {

struct FfH264::Impl {
    bool initialized = false;
};

FfH264::FfH264() : impl_(new Impl{}) {}
FfH264::~FfH264() { delete impl_; }

void FfH264::Append(std::vector<uint8_t>& out, const uint8_t* nal, size_t n) {
    static const uint8_t kStart[4] = { 0, 0, 0, 1 };
    out.insert(out.end(), kStart, kStart + 4);
    out.insert(out.end(), nal, nal + n);
}

void FfH264::Reset() {
    std::lock_guard<std::mutex> lk(web_video::g_mu);
    web_video::CallVideoLocked(2, 250);
}

bool FfH264::Decode(const uint8_t* annexB, size_t n, Frame& out) {
    if (!annexB || n == 0 || n > web_video::kMaxInBytes) return false;
    std::lock_guard<std::mutex> lk(web_video::g_mu);
    auto* b = web_video::Bridge();
    if (!__atomic_load_n(&b->jsReady, __ATOMIC_ACQUIRE)) return false;

    std::memcpy(b->inBuf, annexB, n);
    b->inLen = static_cast<uint32_t>(n);
    b->isKey = web_video::IsKeySlice(annexB, n) ? 1u : 0u;
    const int32_t r = web_video::CallVideoLocked(1, 150);
    if (r != 1 && r != 2) return false;

    out.width = b->width;
    out.height = b->height;
    out.y = b->outY;
    out.yStride = static_cast<int>(b->yStride);
    if (r == 2) {
        out.u = nullptr;
        out.v = nullptr;
        out.uStride = 0;
        out.vStride = 0;
        out.uv = b->outUv;
        out.uvStride = static_cast<int>(b->uvStride);
    } else {
        const size_t uBytes = size_t(out.height / 2) * size_t(b->uvStride);
        out.u = b->outUv;
        out.v = b->outUv + uBytes;
        out.uStride = static_cast<int>(b->uvStride);
        out.vStride = static_cast<int>(b->uvStride);
        out.uv = nullptr;
        out.uvStride = 0;
    }
    return out.width > 0 && out.height > 0;
}

} // namespace host
