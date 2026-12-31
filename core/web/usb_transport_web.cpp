// Multi-device Browser WebUSB + Web Serial transport for WASM.
// Supports concurrent open USB devices (e.g., RTL8822BU 5 GHz Wi-Fi + Sony PaSoRi RC-S380 NFC
// + SigmaTel STIr4200 IR) via per-device handles, plus Web Serial TX for Irdroid / USB IR Toy.
#include "host/radio/usb_transport.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace web_usb {

constexpr uint32_t kMaxRpcData   = 16384;
constexpr uint32_t kMaxPipes     = 16;
constexpr uint32_t kMaxDevices   = 16;
constexpr uint32_t kRxRingSlots  = 128;
constexpr uint32_t kRxSlotBytes  = 16384;

enum RpcOp : int32_t {
    OP_NONE          = 0,
    OP_ENUMERATE     = 1,
    OP_OPEN          = 2,
    OP_CLOSE         = 3,
    OP_CONTROL_READ  = 4,
    OP_CONTROL_WRITE = 5,
    OP_BULK_READ     = 6,
    OP_BULK_WRITE    = 7,
    OP_CLEAR_HALT    = 8,
    OP_START_RX_LOOP = 9,
    OP_STOP_RX_LOOP  = 10,
    OP_SERIAL_OPEN   = 11,
    OP_SERIAL_CLOSE  = 12,
    OP_SERIAL_WRITE  = 13,
};

struct alignas(4) DeviceSlot {
    uint16_t vid;
    uint16_t pid;
    uint32_t locationId;
    uint32_t speed; // UsbSpeed
    char product[64];
    char vendor[64];
};

struct alignas(4) PipeSlot {
    uint8_t pipeRef;
    uint8_t epAddr;
    uint8_t isIn;
    uint8_t xferType;
    uint16_t maxPacket;
    uint8_t interval;
    uint8_t _pad;
};

struct alignas(8) UsbBridge {
    // Monotonic RPC sequence header
    int32_t reqSeq;     // +0:  incremented & notified by C++
    int32_t respSeq;    // +4:  set to reqSeq & notified by JS
    int32_t rpcOp;      // +8:  RpcOp
    int32_t rpcResult;  // +12: >=0 success/bytes/handle, <0 error
    uint32_t jsReady;   // +16: 1 when JS WebUSB bridge is listening

    // RPC arguments
    uint32_t devHandle; // +20: target open device handle (1..N), 0 for enumerate/open
    uint32_t arg0;      // +24: vid / reqType / epNum
    uint32_t arg1;      // +28: pid / req / numTransfers / isIn
    uint32_t arg2;      // +32: locationId / value / bufSize
    uint32_t arg3;      // +36: index / timeoutMs
    uint32_t dataLen;   // +40: payload byte count
    uint32_t openSpeed; // +44: UsbSpeed of opened device
    uint32_t pipeCount; // +48: discovered endpoints
    uint32_t devCount;  // +52: enumerated devices

    char errMsg[128];                  // +56
    uint8_t rpcData[kMaxRpcData];      // +184
    DeviceSlot devices[kMaxDevices];   // +16568 (16 * 140 = 2240 bytes)
    PipeSlot pipes[kMaxPipes];         // +18808 (16 * 8 = 128 bytes)

    // Lock-free SPSC Bulk-IN streaming ring (used by RTL8822BU high-rate 5 GHz RX)
    int32_t rxHead;
    int32_t rxTail;
    int32_t rxError;
    int32_t _rxPad;
    uint32_t rxLens[kRxRingSlots];
    uint8_t rxBuf[kRxRingSlots][kRxSlotBytes];
};

static_assert(offsetof(UsbBridge, reqSeq) == 0);
static_assert(offsetof(UsbBridge, respSeq) == 4);
static_assert(offsetof(UsbBridge, rpcOp) == 8);
static_assert(offsetof(UsbBridge, rpcResult) == 12);
static_assert(offsetof(UsbBridge, jsReady) == 16);
static_assert(offsetof(UsbBridge, devHandle) == 20);
static_assert(offsetof(UsbBridge, arg0) == 24);
static_assert(offsetof(UsbBridge, errMsg) == 56);
static_assert(offsetof(UsbBridge, rpcData) == 184);
static_assert(offsetof(UsbBridge, devices) == 16568);
static_assert(offsetof(UsbBridge, pipes) == 18808);

static UsbBridge* g_bridge = nullptr;
static std::mutex g_rpcMu;

UsbBridge* Bridge() {
    if (!g_bridge) {
        g_bridge = new UsbBridge{};
    }
    return g_bridge;
}

int32_t CallRpcLocked(RpcOp op, uint32_t timeoutMs = 4000) {
    auto* b = Bridge();
    if (!__atomic_load_n(&b->jsReady, __ATOMIC_ACQUIRE)) {
        std::snprintf(b->errMsg, sizeof(b->errMsg), "WebUSB bridge not initialized");
        return -1;
    }
    const int32_t nextSeq = __atomic_load_n(&b->reqSeq, __ATOMIC_RELAXED) + 1;
    b->rpcOp = static_cast<int32_t>(op);
    b->rpcResult = -1;
    __atomic_store_n(&b->reqSeq, nextSeq, __ATOMIC_RELEASE);
#ifdef __EMSCRIPTEN__
    __builtin_wasm_memory_atomic_notify(&b->reqSeq, 1);
    const int64_t waitNs = int64_t(timeoutMs) * 1000000LL;
    for (;;) {
        const int32_t curResp = __atomic_load_n(&b->respSeq, __ATOMIC_ACQUIRE);
        if (curResp == nextSeq) break;
        const int r = __builtin_wasm_memory_atomic_wait32(&b->respSeq, curResp, waitNs);
        if (r == 2 && __atomic_load_n(&b->respSeq, __ATOMIC_ACQUIRE) != nextSeq) {
            std::snprintf(b->errMsg, sizeof(b->errMsg), "WebUSB RPC %d timed out", int(op));
            return -2;
        }
    }
#endif
    return b->rpcResult;
}

// Web Serial helpers for Irdroid / USB Infrared Toy (called from usb_peripherals_web.cpp)
bool SerialOpen(uint32_t locationId, std::string& error) {
    std::lock_guard<std::mutex> lk(g_rpcMu);
    auto* b = Bridge();
    b->devHandle = 0;
    b->arg2 = locationId;
    b->errMsg[0] = '\0';
    if (CallRpcLocked(OP_SERIAL_OPEN, 3000) < 0) {
        error = b->errMsg[0] ? b->errMsg : "Could not open Web Serial IR port";
        return false;
    }
    return true;
}

void SerialClose() {
    std::lock_guard<std::mutex> lk(g_rpcMu);
    auto* b = Bridge();
    b->devHandle = 0;
    CallRpcLocked(OP_SERIAL_CLOSE, 2000);
}

bool SerialWrite(const uint8_t* data, size_t len) {
    if (!data || len == 0 || len > kMaxRpcData) return false;
    std::lock_guard<std::mutex> lk(g_rpcMu);
    auto* b = Bridge();
    b->devHandle = 0;
    b->dataLen = static_cast<uint32_t>(len);
    std::memcpy(b->rpcData, data, len);
    return CallRpcLocked(OP_SERIAL_WRITE, 2000) >= 0;
}

} // namespace web_usb

extern "C" uint32_t vwug_get_usb_bridge_ptr() {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(web_usb::Bridge()));
}

extern "C" uint32_t vwug_get_usb_rx_offset() {
    return static_cast<uint32_t>(offsetof(web_usb::UsbBridge, rxHead));
}

namespace host::radio {

std::vector<UsbDeviceInfo> EnumerateUsbDevices() {
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = 0;
    std::vector<UsbDeviceInfo> out;
    if (web_usb::CallRpcLocked(web_usb::OP_ENUMERATE, 2000) < 0) return out;
    const uint32_t n = b->devCount < web_usb::kMaxDevices ? b->devCount : web_usb::kMaxDevices;
    out.reserve(n);
    for (uint32_t i = 0; i < n; i++) {
        UsbDeviceInfo info;
        info.vid = b->devices[i].vid;
        info.pid = b->devices[i].pid;
        info.locationId = b->devices[i].locationId;
        info.speed = static_cast<UsbSpeed>(b->devices[i].speed);
        info.product = b->devices[i].product;
        info.vendor = b->devices[i].vendor;
        out.push_back(std::move(info));
    }
    return out;
}

struct UsbTransport::Impl {
    uint32_t handle = 0;
    UsbSpeed speed = UsbSpeed::High;
    std::vector<UsbPipeInfo> pipes;
};

UsbTransport::UsbTransport() : impl_(std::make_unique<Impl>()) {}
UsbTransport::~UsbTransport() { Close(); }

bool UsbTransport::Open(uint16_t vid, uint16_t pid, uint32_t locationId, std::string& error) {
    Close();
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = 0;
    b->arg0 = vid;
    b->arg1 = pid;
    b->arg2 = locationId;
    b->errMsg[0] = '\0';
    const int32_t handle = web_usb::CallRpcLocked(web_usb::OP_OPEN, 5000);
    if (handle <= 0) {
        error = b->errMsg[0] ? b->errMsg : "WebUSB open failed";
        return false;
    }
    impl_->handle = static_cast<uint32_t>(handle);
    impl_->speed = static_cast<UsbSpeed>(b->openSpeed);
    impl_->pipes.clear();
    const uint32_t n = b->pipeCount < web_usb::kMaxPipes ? b->pipeCount : web_usb::kMaxPipes;
    for (uint32_t i = 0; i < n; i++) {
        UsbPipeInfo p;
        p.pipeRef = b->pipes[i].pipeRef;
        p.epAddr = b->pipes[i].epAddr;
        p.isIn = b->pipes[i].isIn != 0;
        p.xferType = b->pipes[i].xferType;
        p.maxPacket = b->pipes[i].maxPacket;
        p.interval = b->pipes[i].interval;
        impl_->pipes.push_back(p);
    }
    return true;
}

void UsbTransport::Close() {
    if (impl_->handle == 0) return;
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = impl_->handle;
    web_usb::CallRpcLocked(web_usb::OP_CLOSE, 2000);
    impl_->handle = 0;
    impl_->pipes.clear();
}

bool UsbTransport::IsOpen() const { return impl_->handle != 0; }
UsbSpeed UsbTransport::Speed() const { return impl_->speed; }
const std::vector<UsbPipeInfo>& UsbTransport::Pipes() const { return impl_->pipes; }

uint8_t UsbTransport::FindBulkPipe(bool isIn, uint8_t epNum) const {
    for (const auto& p : impl_->pipes) {
        if (p.xferType != 2 || p.isIn != isIn) continue;
        if (epNum == 0 || (p.epAddr & 0x0Fu) == epNum) return p.pipeRef;
    }
    return 0;
}

bool UsbTransport::ControlRead(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                               void* out, uint16_t len, uint32_t timeoutMs) {
    if (impl_->handle == 0 || len > web_usb::kMaxRpcData) return false;
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = impl_->handle;
    b->arg0 = reqType;
    b->arg1 = req;
    b->arg2 = value;
    b->arg3 = index;
    b->dataLen = len;
    const int32_t r = web_usb::CallRpcLocked(web_usb::OP_CONTROL_READ, timeoutMs + 1000);
    if (r < 0) return false;
    const uint32_t got = static_cast<uint32_t>(r) < len ? static_cast<uint32_t>(r) : len;
    if (out && got > 0) std::memcpy(out, b->rpcData, got);
    return got == len;
}

bool UsbTransport::ControlWrite(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                                const void* in, uint16_t len, uint32_t timeoutMs) {
    if (impl_->handle == 0 || len > web_usb::kMaxRpcData) return false;
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = impl_->handle;
    b->arg0 = reqType;
    b->arg1 = req;
    b->arg2 = value;
    b->arg3 = index;
    b->dataLen = len;
    if (in && len > 0) std::memcpy(b->rpcData, in, len);
    return web_usb::CallRpcLocked(web_usb::OP_CONTROL_WRITE, timeoutMs + 1000) >= 0;
}

int UsbTransport::BulkRead(uint8_t pipeRef, void* buf, uint32_t len, uint32_t timeoutMs) {
    if (impl_->handle == 0 || pipeRef == 0 || pipeRef > impl_->pipes.size()) return -1;
    const uint8_t epNum = impl_->pipes[pipeRef - 1].epAddr & 0x0Fu;
    const uint32_t clamped = len > web_usb::kMaxRpcData ? web_usb::kMaxRpcData : len;
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = impl_->handle;
    b->arg0 = epNum;
    b->dataLen = clamped;
    b->arg3 = timeoutMs;
    const int32_t r = web_usb::CallRpcLocked(web_usb::OP_BULK_READ, timeoutMs + 1000);
    if (r > 0 && buf) {
        const uint32_t n = static_cast<uint32_t>(r) < clamped ? static_cast<uint32_t>(r) : clamped;
        std::memcpy(buf, b->rpcData, n);
        return static_cast<int>(n);
    }
    return r;
}

int UsbTransport::BulkWrite(uint8_t pipeRef, const void* buf, uint32_t len, uint32_t timeoutMs) {
    if (impl_->handle == 0 || pipeRef == 0 || pipeRef > impl_->pipes.size() || len > web_usb::kMaxRpcData) return -1;
    const uint8_t epNum = impl_->pipes[pipeRef - 1].epAddr & 0x0Fu;
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = impl_->handle;
    b->arg0 = epNum;
    b->dataLen = len;
    b->arg3 = timeoutMs;
    if (buf && len > 0) std::memcpy(b->rpcData, buf, len);
    return web_usb::CallRpcLocked(web_usb::OP_BULK_WRITE, timeoutMs + 1000);
}

void UsbTransport::RunBulkInLoop(uint8_t pipeRef, int numTransfers, uint32_t bufSize,
                                 const std::atomic<bool>& stopFlag,
                                 const std::function<void(const uint8_t* data, size_t len)>& onPacket) {
    if (impl_->handle == 0 || pipeRef == 0 || pipeRef > impl_->pipes.size()) return;
    const uint8_t epNum = impl_->pipes[pipeRef - 1].epAddr & 0x0Fu;
    auto* b = web_usb::Bridge();
    {
        std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
        __atomic_store_n(&b->rxHead, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&b->rxTail, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&b->rxError, 0, __ATOMIC_RELEASE);
        b->devHandle = impl_->handle;
        b->arg0 = epNum;
        b->arg1 = static_cast<uint32_t>(numTransfers > 0 ? numTransfers : 8);
        b->arg2 = bufSize > web_usb::kRxSlotBytes ? web_usb::kRxSlotBytes : bufSize;
        if (web_usb::CallRpcLocked(web_usb::OP_START_RX_LOOP, 3000) < 0) return;
    }

    int32_t tail = 0;
    while (!stopFlag.load(std::memory_order_relaxed)) {
        const int32_t head = __atomic_load_n(&b->rxHead, __ATOMIC_ACQUIRE);
        if (head == tail) {
            if (__atomic_load_n(&b->rxError, __ATOMIC_ACQUIRE) != 0) break;
#ifdef __EMSCRIPTEN__
            __builtin_wasm_memory_atomic_wait32(&b->rxHead, tail, 15LL * 1000000LL);
#endif
            continue;
        }
        while (tail != head && !stopFlag.load(std::memory_order_relaxed)) {
            const uint32_t slot = static_cast<uint32_t>(tail) & (web_usb::kRxRingSlots - 1);
            const uint32_t len = b->rxLens[slot];
            if (len > 0 && len <= web_usb::kRxSlotBytes && onPacket) {
                onPacket(b->rxBuf[slot], len);
            }
            tail++;
            __atomic_store_n(&b->rxTail, tail, __ATOMIC_RELEASE);
        }
    }

    {
        std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
        b->devHandle = impl_->handle;
        web_usb::CallRpcLocked(web_usb::OP_STOP_RX_LOOP, 2000);
    }
}

bool UsbTransport::ClearPipeStall(uint8_t pipeRef) {
    if (impl_->handle == 0 || pipeRef == 0 || pipeRef > impl_->pipes.size()) return false;
    const auto& p = impl_->pipes[pipeRef - 1];
    std::lock_guard<std::mutex> lk(web_usb::g_rpcMu);
    auto* b = web_usb::Bridge();
    b->devHandle = impl_->handle;
    b->arg0 = p.epAddr & 0x0Fu;
    b->arg1 = p.isIn ? 1u : 0u;
    return web_usb::CallRpcLocked(web_usb::OP_CLEAR_HALT, 2000) >= 0;
}

void UsbTransport::AbortPipe(uint8_t /*pipeRef*/) {}

} // namespace host::radio
