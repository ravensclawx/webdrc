#include "host/radio/usb_sta_bridge.h"
#include "host/platform.h"
#include "host/radio/rtw8822bu.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace host::radio {

UsbStaBridge& UsbStaBridge::Instance() {
    static UsbStaBridge inst;
    return inst;
}

void UsbStaBridge::RegisterAllDrivers() {
    static std::once_flag once;
    std::call_once(once, [] {
        RegisterRtw8822buDriver();
    });
}

std::string UsbStaBridge::DefaultFirmwareDir() {
    namespace fs = std::filesystem;
    std::error_code ec;

    if (const std::string exePath = host::ExecutablePath(); !exePath.empty()) {
        fs::path p = fs::weakly_canonical(fs::path(exePath), ec);
        if (!ec) {
            const auto packaged = p.parent_path() / "firmware";
            if (fs::is_regular_file(packaged / "rtw8822b_fw.bin", ec)) return packaged.string();

            const auto bundleFw = p.parent_path().parent_path() / "Resources" / "firmware";
            if (fs::exists(bundleFw / "rtw8822b_fw.bin", ec)) return bundleFw.string();

            const auto devFw = p.parent_path().parent_path() / "resources" / "firmware";
            if (fs::exists(devFw / "rtw8822b_fw.bin", ec)) return devFw.string();
        }
    }

    for (const char* rel : { "resources/firmware", "../resources/firmware" }) {
        fs::path p(rel);
        if (fs::exists(p / "rtw8822b_fw.bin", ec)) return fs::weakly_canonical(p, ec).string();
    }
    return "resources/firmware";
}

std::vector<RadioAdapterInfo> UsbStaBridge::ListAdapters() {
    RegisterAllDrivers();
    return ProbeConnectedRadios();
}

bool UsbStaBridge::Start(uint32_t locationId, std::string& error, const std::string& firmwareDir) {
    Stop();
    RegisterAllDrivers();

    const std::string fwDir = firmwareDir.empty() ? DefaultFirmwareDir() : firmwareDir;
    std::unique_ptr<RadioDevice> dev;
    if (locationId != 0) {
        auto list = ProbeConnectedRadios();
        for (const auto& info : list) {
            if (info.locationId == locationId) {
                dev = OpenRadio(info, fwDir, error);
                break;
            }
        }
        if (!dev && error.empty()) {
            dev = OpenFirstRadio(fwDir, error);
        }
    } else {
        dev = OpenFirstRadio(fwDir, error);
    }

    if (!dev) {
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            lastError_ = error;
        }
        std::fprintf(stderr, "[USB-WIFI] Failed to open USB Wi-Fi adapter: %s\n", error.c_str());
        return false;
    }

    auto sta = std::make_unique<SoftSta>();
    sta->SetLastKnownChannel(savedChannel_);
    SoftStaCallbacks cbs;
    cbs.onEthernetRx = [this](const uint8_t* ethFrame, size_t len) {
        UsbStaEvent ev;
        ev.type = UsbStaEvent::Type::EthernetRx;
        ev.ethFrame.assign(ethFrame, ethFrame + len);
        std::lock_guard<std::mutex> lk(rxMutex_);
        if (rxQueue_.size() < 1024) rxQueue_.push_back(std::move(ev));
    };
    cbs.onLinkLost = [this]() {
        UsbStaEvent ev;
        ev.type = UsbStaEvent::Type::LinkLost;
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.push_back(std::move(ev));
    };

    if (!sta->Start(dev.get(), std::move(cbs))) {
        error = "Failed to start 5 GHz Station on USB Wi-Fi adapter";
        dev->Close();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        adapterName_ = dev->Info().displayName;
        lastError_.clear();
        radio_ = std::move(dev);
        sta_ = std::move(sta);
    }
    {
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        hiTxQueue_.clear();
        loTxQueue_.clear();
        txStop_ = false;
    }

    SoftSta* staRaw = sta_.get();
    active_.store(true, std::memory_order_release);
    txThread_ = std::thread([this, staRaw] {
        host::SetThreadName("USB-WiFi-TX");
        host::SetThreadInteractive();
        for (;;) {
            std::vector<uint8_t> pkt;
            {
                std::unique_lock<std::mutex> lk(txMutex_);
                txCv_.wait(lk, [this] { return txStop_ || !hiTxQueue_.empty() || !loTxQueue_.empty(); });
                if (txStop_) break;
                if (!hiTxQueue_.empty()) {
                    pkt = std::move(hiTxQueue_.front());
                    hiTxQueue_.pop_front();
                } else {
                    pkt = std::move(loTxQueue_.front());
                    loTxQueue_.pop_front();
                }
            }
            if (!pkt.empty()) staRaw->SendEthernet(pkt.data(), pkt.size());
        }
    });

    std::printf("[USB-WIFI] Started 5 GHz GamePad Station on %s (fw=%s)\n", adapterName_.c_str(), fwDir.c_str());
    return true;
}

void UsbStaBridge::Stop() {
    active_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        txStop_ = true;
    }
    txCv_.notify_all();
    if (txThread_.joinable()) txThread_.join();
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        hiTxQueue_.clear();
        loTxQueue_.clear();
    }
    std::unique_ptr<SoftSta> sta;
    std::unique_ptr<RadioDevice> dev;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        if (sta_) savedChannel_ = sta_->LastKnownChannel();
        sta = std::move(sta_);
        dev = std::move(radio_);
        adapterName_.clear();
    }
    if (sta) sta->Stop();
    if (dev) dev->Close();
    {
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.clear();
    }
}

UsbStaStatus UsbStaBridge::Status() const {
    UsbStaStatus st;
    st.active = active_.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(stateMutex_);
    st.adapterName = adapterName_;
    st.lastError = lastError_;
    if (st.active && sta_) {
        st.linked = sta_->IsLinked();
        st.wakeListening = sta_->IsWakeListening();
        st.wakeChannel = sta_->WakeChannel();
        st.ssid = sta_->ConnectedSsid();
        st.channel = sta_->CurrentChannel();
        st.rssi = sta_->Rssi();
    }
    return st;
}

std::vector<ScannedNetwork> UsbStaBridge::Scan(const uint8_t ownMac[6],
                                               const std::vector<uint8_t>& channels,
                                               const std::string& targetSsid) {
    if (!Active()) return {};
    SoftSta* sta = nullptr;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        sta = sta_.get();
    }
    return sta ? sta->Scan(ownMac, channels, targetSsid) : std::vector<ScannedNetwork>{};
}

std::vector<ScannedNetwork> UsbStaBridge::LastScanResults() const {
    if (!Active()) return {};
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sta_ ? sta_->LastScanResults() : std::vector<ScannedNetwork>{};
}

int UsbStaBridge::Join(const uint8_t ownMac[6], const std::string& ssid, const std::string& key,
                       uint8_t outBssid[6], uint8_t* outChannel) {
    if (!Active()) return 1;
    SoftSta* sta = nullptr;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        sta = sta_.get();
    }
    if (!sta) return 1;
    {
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        hiTxQueue_.clear();
        loTxQueue_.clear();
    }
    const int rc = sta->Join(ownMac, ssid, key, outBssid, outChannel);
    if (rc == 0) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        savedChannel_ = sta->LastKnownChannel();
    }
    return rc;
}

void UsbStaBridge::Leave() {
    if (!Active()) return;
    SoftSta* sta = nullptr;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        sta = sta_.get();
    }
    if (sta) sta->Leave();
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        hiTxQueue_.clear();
        loTxQueue_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.clear();
    }
}

namespace {
// Classify by UDP stream port rather than packet length so a short tail packet (<= 512 B) of a
// multi-packet camera H.264 frame can never preempt earlier 1400 B chunks of the same frame
// and trigger out-of-order drops / IDR hitches on the Wii U console.
bool IsWiiUCameraVideoFrame(const uint8_t* eth, size_t len) {
    if (!eth || len < 42) return false;
    if (eth[12] != 0x08u || eth[13] != 0x00u) return false; // IPv4
    const size_t ihl = size_t(eth[14] & 0x0Fu) * 4u;
    if (ihl < 20u || len < 14u + ihl + 8u) return false;
    if (eth[23] != 17u) return false; // UDP
    const uint16_t dstPort = uint16_t((uint16_t(eth[14u + ihl + 2u]) << 8) | eth[14u + ihl + 3u]);
    return dstPort == 50020u;
}
} // namespace

bool UsbStaBridge::SendEthernet(const uint8_t* ethFrame, size_t len) {
    if (!Active() || !ethFrame || len < 14) return false;
    const bool isCamera = IsWiiUCameraVideoFrame(ethFrame, len);
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        if (txStop_) return false;
        // Prioritize HID/touch/audio/control frames over camera video bursts while keeping all
        // packets of the camera UDP stream (port 50020) in strict FIFO order.
        if (!isCamera) {
            if (hiTxQueue_.size() >= 256) return false;
            hiTxQueue_.emplace_back(ethFrame, ethFrame + len);
        } else {
            if (loTxQueue_.size() >= 256) return false;
            loTxQueue_.emplace_back(ethFrame, ethFrame + len);
        }
    }
    txCv_.notify_one();
    return true;
}

bool UsbStaBridge::PollEvent(UsbStaEvent& out) {
    std::lock_guard<std::mutex> lk(rxMutex_);
    if (rxQueue_.empty()) return false;
    out = std::move(rxQueue_.front());
    rxQueue_.pop_front();
    return true;
}

uint64_t UsbStaBridge::EstimatedApTsfUs() const {
    if (!Active()) return 0;
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sta_ ? sta_->EstimatedApTsfUs() : 0;
}

bool UsbStaBridge::SendWakePacket(const uint8_t* ethFrame, size_t len, const uint8_t key[16], uint8_t channelHint) {
    if (!Active()) return false;
    SoftSta* sta = nullptr;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        sta = sta_.get();
    }
    return sta && sta->SendWakePacket(ethFrame, len, key, channelHint);
}

void UsbStaBridge::ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16], uint8_t channelHint) {
    if (!Active()) return;
    SoftSta* sta = nullptr;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        sta = sta_.get();
    }
    if (sta) sta->ListenForWake(own, from, key, channelHint);
}

void UsbStaBridge::StopWakeListen() {
    if (!Active()) return;
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (sta_) sta_->StopWakeListen();
}

bool UsbStaBridge::TakeWakeHeard() {
    if (!Active()) return false;
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sta_ && sta_->TakeWakeHeard();
}

void UsbStaBridge::SetLastKnownChannel(uint8_t ch) {
    if (ch < 36 || ch > 177) return;
    std::lock_guard<std::mutex> lk(stateMutex_);
    savedChannel_ = ch;
    if (sta_) sta_->SetLastKnownChannel(ch);
}

uint8_t UsbStaBridge::LastKnownChannel() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sta_ ? sta_->LastKnownChannel() : savedChannel_;
}

} // namespace host::radio
