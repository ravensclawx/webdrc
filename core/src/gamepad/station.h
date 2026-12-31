#pragma once
// The GamePad's Wi-Fi chip as a station: bridges to a real Wii U console over a 5 GHz USB Wi-Fi
// adapter (host::radio::UsbStaBridge) when active, or falls back to the UDP/loopback air (air/air.h).
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gamepad {

class Station {
public:
    struct Network {
        uint8_t bssid[6] = {};
        char ssid[33] = {};
        int ssid_len = 0;
        uint32_t wsec = 0, wpa = 0;
        uint8_t channel = 36;
        int16_t rssi = -40;
        uint8_t ie[512] = {};
        int ie_len = 0;
    };

    struct Chip {
        virtual ~Chip() = default;
        virtual void FrameIn(const uint8_t* eth, int len) = 0;
        virtual void LinkLost() = 0;
        virtual int Room() const = 0;
    };

    explicit Station(Chip& chip);
    ~Station();

    // Non-blocking scan lifecycle for real 5 GHz USB Wi-Fi (falls back to synchronous air scan otherwise).
    void StartScan(const uint8_t ownMac[6], const std::vector<uint8_t>& channels = {},
                   const std::string& targetSsid = {});
    bool ScanInProgress() const;
    bool TakeScanFinished();
    std::vector<Network> ScanResults();

    // Non-blocking join lifecycle for real 5 GHz USB Wi-Fi (Auth + Assoc + Nintendo WPA2 4-way handshake).
    void StartJoin(const uint8_t mac[6], const char* ssid, int ssidLen,
                   const uint8_t* key, int keyLen);
    bool TakeJoinResult(int& outWhy, uint8_t outBssid[6], uint8_t* outChannel = nullptr);

    void Send(const uint8_t* eth, int len);
    void Leave();
    // A wake packet for a sleeping console (wowl_pkt + optional 16-byte wake key for real radio).
    void Wake(const uint8_t from[6], const uint8_t to[6], const uint8_t* contents, int len,
              const uint8_t* wakeKey = nullptr, uint8_t channelHint = 0);
    void Poll();
    void Horizon(uint64_t t);
    bool Time(uint64_t& t, double& hostUs) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
