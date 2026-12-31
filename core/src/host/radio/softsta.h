#pragma once
// IEEE 802.11n 5 GHz Station (Client) + Nintendo WPA2-PSK Supplicant (AES-128-CCMP) + WPS Open Mode
// Runs in userspace on top of any host::radio::RadioDevice (e.g. RTL8822BU over libusb) so the
// emulated Wii U GamePad firmware can pair with and connect directly to a real Wii U console.
#include "host/radio/radio_device.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace host::radio {

struct ScannedNetwork {
    uint8_t bssid[6] = {};
    std::string ssid;
    uint8_t channel = 36;
    uint8_t bwMhz = 20;
    int8_t secOffset = 0;        // 0=20MHz, +1=40MHz secondary above, -1=40MHz secondary below
    int8_t rssi = -50;
    uint16_t capability = 0;
    uint32_t wsec = 0;           // 0=Open (WPS), 4=Nintendo WPA2-CCMP
    uint32_t wpa = 0;            // 0x80 for Nintendo RSN
    uint64_t beaconTsfUs = 0;
    std::vector<uint8_t> ies;    // Selected Beacon/ProbeResp IEs (RSN, HT, Vendor/WPS) for firmware
    std::chrono::steady_clock::time_point seenAt;
};

struct SoftStaCallbacks {
    std::function<void(const uint8_t* ethFrame, size_t len)> onEthernetRx;
    std::function<void()> onLinkLost;
    std::function<void(uint64_t apTsfUs)> onBeaconTsf;
};

class SoftSta {
public:
    SoftSta();
    ~SoftSta();

    SoftSta(const SoftSta&) = delete;
    SoftSta& operator=(const SoftSta&) = delete;

    // Attach to an open RadioDevice and register the RX callback.
    bool Start(RadioDevice* radio, SoftStaCallbacks callbacks);
    void Stop();

    // Scan 5 GHz channels for Wii U DRH access points ("WiiU*" or matching targetSsid).
    // If `channels` is empty, scans all standard 5 GHz channels (preferring last known channel and non-DFS first).
    std::vector<ScannedNetwork> Scan(const uint8_t ownMac[6],
                                     const std::vector<uint8_t>& channels = {},
                                     const std::string& targetSsid = {});

    // Return cached scan results from the last scan without touching the radio.
    std::vector<ScannedNetwork> LastScanResults() const;

    // Associate (and complete Nintendo WPA2-PSK 4-way handshake when `key` is non-empty) with a Wii U AP.
    // Returns: 0=joined, 1=network not found, 2=auth/assoc refused, 3=WPA2 handshake failed/wrong key.
    int Join(const uint8_t ownMac[6], const std::string& ssid, const std::string& key,
             uint8_t outBssid[6] = nullptr, uint8_t* outChannel = nullptr);

    // Send Deauth and disconnect from the current AP.
    void Leave();

    // Transmit an Ethernet frame (DA[6] SA[6] EtherType[2] payload) to the associated Wii U AP.
    bool SendEthernet(const uint8_t* ethFrame, size_t len);

    // Feed a raw 802.11 RX frame directly (used by RadioDevice RX callback and unit tests).
    void HandleRxFrame(const uint8_t* frame, size_t len, const RadioRxMeta& meta);

    bool IsLinked() const;
    int8_t Rssi() const { return rssi_.load(std::memory_order_relaxed); }
    uint8_t CurrentChannel() const { return curChannel_.load(std::memory_order_relaxed); }
    std::string ConnectedSsid() const;
    void GetBssid(uint8_t out[6]) const;

    // Smoothly interpolated real Wii U AP TSF clock in microseconds (0 if not yet synced from beacons).
    uint64_t EstimatedApTsfUs() const;

    // Wake-on-wireless: send CCMP wake burst to wake a sleeping Wii U, or listen for Wii U's wake burst.
    bool SendWakePacket(const uint8_t* ethFrame, size_t len, const uint8_t key[16], uint8_t channelHint = 0);
    void ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16], uint8_t channelHint = 0);
    void StopWakeListen() { wakeListen_.store(false, std::memory_order_release); }
    bool IsWakeListening() const { return wakeListen_.load(std::memory_order_acquire); }
    uint8_t WakeChannel() const { return wakeChannel_.load(std::memory_order_relaxed); }
    bool TakeWakeHeard() { return wakeHeard_.exchange(false, std::memory_order_acq_rel); }

    // Set/get last known Wii U channel (persisted by caller across restarts for instant reconnect/WoWL).
    void SetLastKnownChannel(uint8_t ch) { if (ch >= 36 && ch <= 177) lastKnownChannel_.store(ch, std::memory_order_relaxed); }
    uint8_t LastKnownChannel() const { return lastKnownChannel_.load(std::memory_order_relaxed); }

    // Test hook: shorten scan dwell & handshake retry intervals for fast in-memory unit tests.
    void SetFastTimingsForTest(bool fast) { fastTestTimings_ = fast; }

private:
    enum class State {
        Idle,
        Scanning,
        Authenticating,
        Associating,
        WaitM1,
        WaitM3,
        Authorized,
    };

    struct ReplayWindow {
        bool initialized = false;
        uint64_t maxPn = 0;
        uint64_t bitmap = 0; // bit i corresponds to (maxPn - i), for i in [0..63]

        void Reset() { initialized = false; maxPn = 0; bitmap = 0; }
        bool Accept(uint64_t pn);
    };

    void MaintenanceLoop();
    void StopWakeTx();
    uint16_t NextSeq();
    uint16_t NextTidSeq(uint8_t tid);

    void SendProbeReq(const uint8_t ownMac[6], const std::string& ssid);
    void SendAuthReqLocked();
    void SendAssocReqLocked();
    void SendDeauthLocked(uint16_t reason);
    void SendAddbaRespLocked(uint8_t dialogToken, uint8_t tid, uint16_t paramSet);
    bool SendEapolFrameLocked(const uint8_t* eapol, size_t len);
    void SendEapolM2Locked(uint64_t replayCounter);
    void SendEapolM4Locked(uint64_t replayCounter);
    void SendGroupM2Locked(uint64_t replayCounter, uint16_t rxKeyInfo);
    void HandleEapolKeyLocked(const uint8_t* eapol, size_t len);
    void ProcessBeaconOrProbeRespLocked(const uint8_t* frame, size_t len, const RadioRxMeta& meta, uint8_t curScanCh);
    void UpdateTsfLocked(uint64_t beaconTsfUs);

    static bool BuildWakeFrame(const uint8_t da[6], const uint8_t sa[6], const uint8_t key[16],
                               const std::vector<uint8_t>& plain, int frameIndex,
                               std::vector<uint8_t>& outFrame);

    RadioDevice* radio_ = nullptr;
    SoftStaCallbacks cb_;

    mutable std::mutex mutex_;
    std::condition_variable stateCv_;

    State state_ = State::Idle;
    uint8_t ownMac_[6] = {};
    uint8_t bssid_[6] = {};
    std::string ssid_;
    uint8_t bwMhz_ = 20;
    int8_t secOffset_ = 0;
    bool secured_ = false;
    uint8_t pmk_[32] = {};
    bool hasPmk_ = false;

    uint8_t anonce_[32] = {};
    uint8_t snonce_[32] = {};
    uint8_t ptk_[48] = {};       // KCK[0..15] | KEK[16..31] | TK[32..47]
    uint8_t gtk_[16] = {};
    uint8_t gtkKeyId_ = 1;
    bool hasGtk_ = false;
    uint64_t lastReplayCounter_ = 0;
    bool hasReplayCounter_ = false;
    uint16_t aid_ = 0;
    bool authFailed_ = false;
    bool assocFailed_ = false;
    bool handshakeFailed_ = false;

    uint64_t txPn_ = 1;
    uint16_t seqCounter_ = 0;
    uint16_t txSeq_[16] = {};
    ReplayWindow rxWin_[17];     // 0..15 QoS TIDs + 16 non-QoS
    ReplayWindow groupRxWin_;

    std::chrono::steady_clock::time_point lastRxTime_;
    std::chrono::steady_clock::time_point lastBeaconTime_;

    // Scan state
    uint8_t scanChannel_ = 36;
    std::string scanTargetSsid_;
    std::vector<ScannedNetwork> scanResults_;

    // TSF estimator (minimum-delay PLL from steady_clock to AP TSF)
    mutable std::atomic<bool> tsfSynced_{false};
    std::atomic<int64_t> tsfOffsetUs_{0};
    mutable std::atomic<uint64_t> lastEstTsfUs_{0};
    int lateBeaconStreak_ = 0;
    std::atomic<int8_t> rssi_{-50};
    std::atomic<uint8_t> curChannel_{36};
    std::atomic<uint8_t> lastKnownChannel_{36};

    std::atomic<bool> running_{false};
    std::thread maintThread_;

    // Wake-on-wireless
    std::atomic<bool> wakeListen_{false}, wakeHeard_{false};
    std::atomic<uint8_t> wakeChannel_{0};
    uint8_t wakeOwn_[6] = {}, wakeFrom_[6] = {}, wakeKey_[16] = {};
    std::atomic<bool> wakeTxStop_{false};
    std::atomic<bool> wakeTxActive_{false};
    std::atomic<bool> scanAbort_{false};
    std::mutex radioOpMutex_;    // Serializes Scan() channel hopping vs SendWakePacket()
    std::thread wakeTxThread_;

    bool fastTestTimings_ = false;
};

} // namespace host::radio
