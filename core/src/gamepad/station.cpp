#include "debug/switches.h"
#include "gamepad/station.h"
#include "air/air.h"
#include "host/radio/usb_sta_bridge.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

namespace gamepad {

namespace {

double NowHostUs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

// Convert Broadcom wowl_pkt payload into an 802.3 Ethernet frame (same layout as DRH SendWakeOverRadio).
std::vector<uint8_t> BuildWakeEthernet(const uint8_t own[6], const uint8_t to[6],
                                       const uint8_t* p, size_t n) {
    if (!p || n < 10) return {};
    const uint16_t len = uint16_t(p[0] | (p[1] << 8));
    const uint16_t kind = uint16_t(p[8] | (p[9] << 8));
    std::vector<uint8_t> e(14, 0);
    std::memcpy(e.data(), p + 2, 6);
    if (e[0] == 0 && e[1] == 0 && e[2] == 0 && e[3] == 0 && e[4] == 0 && e[5] == 0) {
        std::memcpy(e.data(), to, 6);
    }
    std::memcpy(e.data() + 6, own, 6);
    if (kind & 2) {
        if (n < 10 + 20) return {};
        auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, p + 10 + at, 4); return v; };
        const uint32_t offset = u32(4), patternAt = u32(8), size = u32(12);
        const uint32_t extra = (patternAt >= 24 && n >= 10 + 24) ? u32(20) : u32(16);
        e.resize(14 + size_t(len), 0);
        const size_t total = size_t(size) + size_t(extra);
        if (10 + size_t(patternAt) + size > n) return {};
        const size_t copyLen = (10 + size_t(patternAt) + total <= n) ? total : size_t(size);
        if (offset >= 14 && offset + copyLen <= e.size()) {
            std::memcpy(e.data() + offset, p + 10 + patternAt, copyLen);
        }
        e[12] = uint8_t(len >> 8);
        e[13] = uint8_t(len);
        return e;
    }
    if (kind & 1) {
        e[12] = 0x08; e[13] = 0x42;
        e.insert(e.end(), 6, 0xFF);
        for (int i = 0; i < 16; i++) e.insert(e.end(), e.begin(), e.begin() + 6);
        return e;
    }
    return {};
}

} // namespace

struct Station::Impl {
    Chip& chip;
    explicit Impl(Chip& chip) : chip(chip) {}
    ~Impl() {
        stopping_.store(true, std::memory_order_release);
        if (scanThread_.joinable()) scanThread_.join();
        if (joinThread_.joinable()) joinThread_.join();
    }

    std::atomic<bool> stopping_{false};
    uint8_t joined_mac[6] = {};
    bool joined = false;
    bool joinedOverUsb = false;
    uint64_t sta_rx = 0, sta_tx = 0;
    bool time_have = false;
    uint64_t time_last = 0;
    double time_host = 0;
    uint64_t horizon = UINT64_MAX;

    // Async USB scan state
    mutable std::mutex scanMu_;
    std::thread scanThread_;
    std::atomic<bool> scanRunning_{false};
    std::atomic<bool> scanFinished_{false};
    std::vector<Network> cachedScan_;

    // Async USB join state
    mutable std::mutex joinMu_;
    std::thread joinThread_;
    std::atomic<bool> joinRunning_{false};
    std::atomic<bool> joinReady_{false};
    int joinWhy_ = 1;
    uint8_t joinBssid_[6] = {};
    uint8_t joinChannel_ = 36;
    uint8_t pendingMac_[6] = {};

    void Dropped() {
        joined = false;
        joinedOverUsb = false;
        time_have = false;
        std::fprintf(stderr, "[air] the console's network went down\n");
        chip.LinkLost();
    }

    int Ask(const uint8_t* msg, int n, const char* want, uint8_t* out, int max) {
        for (int tries = 0; tries < 3; tries++) {
            air_put(AIR_ACCESS_POINT, msg, n);
            for (int waits = 0; waits < 20; waits++) {
                if (!air_wait(AIR_STATION, 5)) continue;
                uint8_t d[2048];
                int r = air_get(AIR_STATION, d, sizeof d);
                if (r <= 0) continue;
                if (d[0] == 'D') { if (joined && r > 15) { sta_rx++; chip.FrameIn(d + 1, r - 1); } continue; }
                if (d[0] == 'X') { if (joined && r >= 7 && !std::memcmp(d + 1, joined_mac, 6)) Dropped(); continue; }
                if (std::strchr(want, d[0])) { if (r > max) r = max; std::memcpy(out, d, size_t(r)); return r; }
            }
        }
        return 0;
    }

    bool AirScanOne(Network& net) {
        uint8_t d[1024];
        const int n = Ask(reinterpret_cast<const uint8_t*>("S"), 1, "N", d, sizeof d);
        net = Network{};
        if (n < 17 || !d[1]) return false;
        std::memcpy(&net.wsec, d + 2, 4);
        std::memcpy(&net.wpa, d + 6, 4);
        std::memcpy(net.bssid, d + 10, 6);
        net.ssid_len = d[16] > 32 ? 32 : d[16];
        if (17 + net.ssid_len > n) return false;
        std::memcpy(net.ssid, d + 17, size_t(net.ssid_len));
        net.ie_len = n - 17 - net.ssid_len;
        if (net.ie_len > int(sizeof net.ie)) net.ie_len = int(sizeof net.ie);
        std::memcpy(net.ie, d + 17 + net.ssid_len, size_t(net.ie_len));
        net.channel = 36;
        net.rssi = -40;
        return true;
    }

    static std::vector<Network> ConvertUsbScan(const std::vector<host::radio::ScannedNetwork>& src) {
        std::vector<Network> out;
        out.reserve(src.size());
        for (const auto& s : src) {
            Network net{};
            std::memcpy(net.bssid, s.bssid, 6);
            net.ssid_len = int(std::min<size_t>(s.ssid.size(), 32));
            std::memcpy(net.ssid, s.ssid.data(), size_t(net.ssid_len));
            net.wsec = s.wsec;
            net.wpa = s.wpa;
            net.channel = s.channel ? s.channel : 36;
            net.rssi = s.rssi;
            net.ie_len = int(std::min<size_t>(s.ies.size(), sizeof(net.ie)));
            if (net.ie_len > 0) std::memcpy(net.ie, s.ies.data(), size_t(net.ie_len));
            out.push_back(net);
        }
        return out;
    }

    void StartScan(const uint8_t ownMac[6], const std::vector<uint8_t>& channels, const std::string& targetSsid) {
        auto& usb = host::radio::UsbStaBridge::Instance();
        if (!usb.Active()) {
            std::vector<Network> res;
            Network one;
            if (AirScanOne(one)) res.push_back(one);
            {
                std::lock_guard<std::mutex> lk(scanMu_);
                cachedScan_ = std::move(res);
            }
            scanRunning_.store(false, std::memory_order_release);
            scanFinished_.store(true, std::memory_order_release);
            return;
        }
        if (scanRunning_.load(std::memory_order_acquire)) return;
        if (scanThread_.joinable()) scanThread_.join();
        std::array<uint8_t, 6> macCopy{};
        std::memcpy(macCopy.data(), ownMac, 6);
        scanFinished_.store(false, std::memory_order_release);
        scanRunning_.store(true, std::memory_order_release);
        scanThread_ = std::thread([this, macCopy, channels, targetSsid] {
            auto raw = host::radio::UsbStaBridge::Instance().Scan(macCopy.data(), channels, targetSsid);
            auto conv = ConvertUsbScan(raw);
            {
                std::lock_guard<std::mutex> lk(scanMu_);
                cachedScan_ = std::move(conv);
            }
            scanRunning_.store(false, std::memory_order_release);
            scanFinished_.store(true, std::memory_order_release);
        });
    }

    std::vector<Network> ScanResults() {
        auto& usb = host::radio::UsbStaBridge::Instance();
        if (usb.Active()) {
            std::lock_guard<std::mutex> lk(scanMu_);
            if (!cachedScan_.empty()) return cachedScan_;
            return ConvertUsbScan(usb.LastScanResults());
        }
        std::vector<Network> res;
        Network one;
        if (AirScanOne(one)) res.push_back(one);
        return res;
    }

    void StartJoin(const uint8_t mac[6], const char* ssid, int ssidLen, const uint8_t* key, int keyLen) {
        auto& usb = host::radio::UsbStaBridge::Instance();
        if (!usb.Active()) {
            Network net;
            int why = 1;
            if (AirScanOne(net)) {
                uint8_t m[160], r[8];
                int o = 0;
                m[o++] = 'J'; std::memcpy(m + o, mac, 6); o += 6;
                m[o++] = uint8_t(ssidLen); std::memcpy(m + o, ssid, size_t(ssidLen)); o += ssidLen;
                m[o++] = uint8_t(keyLen); std::memcpy(m + o, key, size_t(keyLen)); o += keyLen;
                const int n = Ask(m, o, "AR", r, sizeof r);
                if (n >= 1 && r[0] == 'A') {
                    why = 0;
                    std::memcpy(joined_mac, mac, 6);
                    joined = true;
                    joinedOverUsb = false;
                } else {
                    why = n >= 2 ? r[1] : 1;
                }
            }
            std::lock_guard<std::mutex> lk(joinMu_);
            joinWhy_ = why;
            std::memcpy(joinBssid_, net.bssid, 6);
            joinChannel_ = net.channel;
            joinReady_.store(true, std::memory_order_release);
            return;
        }

        if (joinRunning_.load(std::memory_order_acquire)) return;
        if (joinThread_.joinable()) joinThread_.join();
        std::array<uint8_t, 6> macCopy{};
        std::memcpy(macCopy.data(), mac, 6);
        std::memcpy(pendingMac_, mac, 6);
        std::string ssidStr(ssid, size_t(std::max(0, ssidLen)));
        std::string keyStr(reinterpret_cast<const char*>(key), size_t(std::max(0, keyLen)));
        joinReady_.store(false, std::memory_order_release);
        joinRunning_.store(true, std::memory_order_release);
        joinThread_ = std::thread([this, macCopy, ssidStr, keyStr] {
            uint8_t bssid[6] = {};
            uint8_t ch = 36;
            const int why = host::radio::UsbStaBridge::Instance().Join(macCopy.data(), ssidStr, keyStr, bssid, &ch);
            {
                std::lock_guard<std::mutex> lk(joinMu_);
                joinWhy_ = why;
                std::memcpy(joinBssid_, bssid, 6);
                joinChannel_ = ch;
            }
            joinRunning_.store(false, std::memory_order_release);
            joinReady_.store(true, std::memory_order_release);
        });
    }

    bool TakeJoinResult(int& outWhy, uint8_t outBssid[6], uint8_t* outChannel) {
        if (!joinReady_.exchange(false, std::memory_order_acq_rel)) return false;
        std::lock_guard<std::mutex> lk(joinMu_);
        outWhy = joinWhy_;
        std::memcpy(outBssid, joinBssid_, 6);
        if (outChannel) *outChannel = joinChannel_;
        if (outWhy == 0 && host::radio::UsbStaBridge::Instance().Active()) {
            std::memcpy(joined_mac, pendingMac_, 6);
            joined = true;
            joinedOverUsb = true;
        }
        return true;
    }

    void Leave() {
        if (!joined) return;
        if (joinedOverUsb) {
            host::radio::UsbStaBridge::Instance().Leave();
        } else {
            uint8_t m[7] = { 'L' };
            std::memcpy(m + 1, joined_mac, 6);
            air_put(AIR_ACCESS_POINT, m, sizeof m);
        }
        joined = false;
        joinedOverUsb = false;
        time_have = false;
    }

    void Send(const uint8_t* eth, int len) {
        if (!joined || len <= 0 || len > 2048) return;
        if (debug::Value("pad.air")) {
            std::fprintf(stderr, "[air] to the console, %d bytes:", len);
            for (int i = 0; i < len && i < 32; i++) std::fprintf(stderr, " %02x", eth[i]);
            std::fprintf(stderr, "\n");
        }
        if (joinedOverUsb) {
            host::radio::UsbStaBridge::Instance().SendEthernet(eth, size_t(len));
            sta_tx++;
            return;
        }
        uint8_t m[2049];
        m[0] = 'D';
        std::memcpy(m + 1, eth, size_t(len));
        air_put(AIR_ACCESS_POINT, m, len + 1);
        sta_tx++;
    }

    bool Time(uint64_t* t, double* host_us) const {
        if (!joined) return false;
        if (joinedOverUsb) {
            const uint64_t apTsf = host::radio::UsbStaBridge::Instance().EstimatedApTsfUs();
            if (apTsf == 0) return false;
            *t = apTsf;
            *host_us = NowHostUs();
            return true;
        }
        if (!time_have) return false;
        *t = time_last;
        *host_us = time_host;
        return true;
    }

    void Horizon(uint64_t t) { horizon = t; }

    void Poll() {
        if (joinedOverUsb) {
            auto& usb = host::radio::UsbStaBridge::Instance();
            host::radio::UsbStaEvent ev;
            for (int k = 0; k < 64 && chip.Room() > 8 && usb.PollEvent(ev); k++) {
                if (ev.type == host::radio::UsbStaEvent::Type::EthernetRx) {
                    if (joined && ev.ethFrame.size() >= 14) {
                        sta_rx++;
                        chip.FrameIn(ev.ethFrame.data(), int(ev.ethFrame.size()));
                    }
                } else if (ev.type == host::radio::UsbStaEvent::Type::LinkLost) {
                    if (joined) Dropped();
                    break;
                }
            }
            return;
        }

        uint8_t d[2048];
        for (int k = 0; k < 64 && chip.Room() > 8 && !(time_have && time_last > horizon); k++) {
            const int r = air_get(AIR_STATION, d, sizeof d);
            if (r <= 0) break;
            if (d[0] == 'D' && joined && r > 15) {
                sta_rx++;
                chip.FrameIn(d + 1, r - 1);
            } else if (d[0] == 'X' && joined && r >= 7 && !std::memcmp(d + 1, joined_mac, 6)) {
                Dropped();
            } else if (d[0] == 'T' && joined && r >= 9) {
                uint64_t t = 0;
                for (int i = 0; i < 8; i++) t |= uint64_t(d[1 + i]) << (8 * i);
                time_last = t;
                time_host = NowHostUs();
                time_have = true;
            }
        }
    }
};

Station::Station(Chip& chip) : impl_(new Impl(chip)) {}
Station::~Station() = default;
void Station::StartScan(const uint8_t ownMac[6], const std::vector<uint8_t>& channels, const std::string& targetSsid) {
    impl_->StartScan(ownMac, channels, targetSsid);
}
bool Station::ScanInProgress() const { return impl_->scanRunning_.load(std::memory_order_acquire); }
bool Station::TakeScanFinished() { return impl_->scanFinished_.exchange(false, std::memory_order_acq_rel); }
std::vector<Station::Network> Station::ScanResults() { return impl_->ScanResults(); }
void Station::StartJoin(const uint8_t mac[6], const char* ssid, int ssidLen, const uint8_t* key, int keyLen) {
    impl_->StartJoin(mac, ssid, ssidLen, key, keyLen);
}
bool Station::TakeJoinResult(int& outWhy, uint8_t outBssid[6], uint8_t* outChannel) {
    return impl_->TakeJoinResult(outWhy, outBssid, outChannel);
}
void Station::Send(const uint8_t* eth, int len) { impl_->Send(eth, len); }
void Station::Leave() { impl_->Leave(); }
void Station::Wake(const uint8_t from[6], const uint8_t to[6], const uint8_t* contents, int len,
                   const uint8_t* wakeKey, uint8_t channelHint) {
    if (len < 0 || len > 512) return;
    if (host::radio::UsbStaBridge::Instance().Active()) {
        if (wakeKey) {
            auto eth = BuildWakeEthernet(from, to, contents, size_t(len));
            if (!eth.empty()) {
                host::radio::UsbStaBridge::Instance().SendWakePacket(eth.data(), eth.size(), wakeKey, channelHint);
            }
        }
        return;
    }
    uint8_t m[13 + 512];
    m[0] = 'W';
    std::memcpy(m + 1, from, 6);
    std::memcpy(m + 7, to, 6);
    std::memcpy(m + 13, contents, size_t(len));
    air_put(AIR_ACCESS_POINT, m, 13 + len);
}
void Station::Poll() { impl_->Poll(); }
void Station::Horizon(uint64_t t) { impl_->Horizon(t); }
bool Station::Time(uint64_t& t, double& hostUs) const { return impl_->Time(&t, &hostUs); }

} // namespace gamepad
