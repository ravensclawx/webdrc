#pragma once
// Clean bridge between the emulated GamePad's Wi-Fi station (gamepad::Station / gamepad::Wifi)
// and a real 5 GHz USB Wi-Fi adapter running SoftSta (e.g. Netgear A6150 / RTL8822BU).
// Also exposes status snapshots for the desktop UI (selected adapter, link state, SSID, channel, RSSI).
#include "host/radio/radio_device.h"
#include "host/radio/softsta.h"
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace host::radio {

struct UsbStaEvent {
    enum class Type { EthernetRx, LinkLost };
    Type type = Type::EthernetRx;
    std::vector<uint8_t> ethFrame;
};

struct UsbStaStatus {
    bool active = false;
    bool linked = false;
    bool wakeListening = false;
    uint8_t wakeChannel = 0;
    std::string adapterName;
    std::string ssid;
    uint8_t channel = 0;
    int8_t rssi = 0;
    std::string lastError;
};

class UsbStaBridge {
public:
    static UsbStaBridge& Instance();

    static void RegisterAllDrivers();
    static std::string DefaultFirmwareDir();
    static std::vector<RadioAdapterInfo> ListAdapters();

    // Open USB adapter (locationId == 0 picks first detected supported adapter) and start 5 GHz STA.
    bool Start(uint32_t locationId, std::string& error, const std::string& firmwareDir = {});
    void Stop();

    bool Active() const { return active_.load(std::memory_order_acquire); }
    UsbStaStatus Status() const;

    // Called from gamepad::Station / gamepad::Wifi
    std::vector<ScannedNetwork> Scan(const uint8_t ownMac[6],
                                     const std::vector<uint8_t>& channels = {},
                                     const std::string& targetSsid = {});
    std::vector<ScannedNetwork> LastScanResults() const;

    int Join(const uint8_t ownMac[6], const std::string& ssid, const std::string& key,
             uint8_t outBssid[6] = nullptr, uint8_t* outChannel = nullptr);
    void Leave();

    bool SendEthernet(const uint8_t* ethFrame, size_t len);
    bool PollEvent(UsbStaEvent& out);
    uint64_t EstimatedApTsfUs() const;

    bool SendWakePacket(const uint8_t* ethFrame, size_t len, const uint8_t key[16], uint8_t channelHint = 0);
    void ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16], uint8_t channelHint = 0);
    void StopWakeListen();
    bool TakeWakeHeard();

    void SetLastKnownChannel(uint8_t ch);
    uint8_t LastKnownChannel() const;

private:
    UsbStaBridge() = default;
    ~UsbStaBridge() { Stop(); }

    std::atomic<bool> active_{false};
    mutable std::mutex stateMutex_;
    std::unique_ptr<RadioDevice> radio_;
    std::unique_ptr<SoftSta> sta_;
    std::string adapterName_;
    std::string lastError_;
    uint8_t savedChannel_ = 36;

    std::mutex rxMutex_;
    std::deque<UsbStaEvent> rxQueue_;

    // Dedicated high-priority TX thread so GamePad's ARM926 thread never blocks on USB bulk writes.
    // Small HID/touch/control packets (hiTxQueue_) always preempt large camera video packets (loTxQueue_).
    std::mutex txMutex_;
    std::condition_variable txCv_;
    std::deque<std::vector<uint8_t>> hiTxQueue_;
    std::deque<std::vector<uint8_t>> loTxQueue_;
    bool txStop_ = false;
    std::thread txThread_;
};

} // namespace host::radio
