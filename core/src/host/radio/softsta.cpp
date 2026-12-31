#include "host/radio/softsta.h"
#include "host/platform.h"
#include "host/radio/wifi_crypto.h"
#ifdef __EMSCRIPTEN__
#include <sys/random.h>
#else
#include <openssl/rand.h>
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace host::radio {

namespace {

constexpr uint8_t kBcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
constexpr uint8_t kLlcSnap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
constexpr uint8_t kRates5g[8] = { 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };

// WMM Information Element (STA -> AP, OUI 00:50:F2:02:00:01:00)
constexpr uint8_t kWmmInfoIe[9] = {
    0xDD, 0x07, 0x00, 0x50, 0xF2, 0x02, 0x00, 0x01, 0x00
};

// Nintendo WPS AssocReq IE (OUI A4:C0:E1:F4, Version 1.0 + Request Type = Enrollee Info Only)
constexpr uint8_t kWpsAssocReqIe[16] = {
    0xDD, 0x0E,
    0xA4, 0xC0, 0xE1, 0xF4,
    0x10, 0x4A, 0x00, 0x01, 0x10, // Version: 1.0
    0x10, 0x3A, 0x00, 0x01, 0x00  // Request Type: Enrollee, Info Only
};

// Standard 5 GHz channels: non-DFS first (fast active probe), then DFS (passive listen).
constexpr uint8_t kNonDfs5g[] = { 36, 40, 44, 48, 149, 153, 157, 161, 165 };
constexpr uint8_t kDfs5g[]    = { 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144 };

bool IsDfsChannel(uint8_t ch) {
    return (ch >= 52 && ch <= 144);
}

void AppendLe16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x & 0xFFu));
    v.push_back(uint8_t((x >> 8) & 0xFFu));
}

void AppendBe16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t((x >> 8) & 0xFFu));
    v.push_back(uint8_t(x & 0xFFu));
}

void AppendBe64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 7; i >= 0; i--) v.push_back(uint8_t((x >> (8 * i)) & 0xFFu));
}

uint16_t ReadLe16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint16_t ReadBe16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint64_t ReadLe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
uint64_t ReadBe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

void AppendStaHtCapIe(std::vector<uint8_t>& out, uint8_t bwMhz) {
    const uint16_t htCap = (bwMhz == 40) ? 0x016Eu : 0x012Cu; // 20/40MHz or 20MHz, SGI, RxSTBC 1SS
    out.push_back(0x2D);
    out.push_back(26);
    AppendLe16(out, htCap);
    out.push_back(0x17); // AMPDU max 64K, density 4us
    out.push_back(0xFF); // MCS 0..7
    out.push_back(0xFF); // MCS 8..15
    for (int i = 0; i < 14; i++) out.push_back(0x00);
    for (int i = 0; i < 7; i++) out.push_back(0x00);
}

int64_t SteadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

bool SoftSta::ReplayWindow::Accept(uint64_t pn) {
    if (!initialized) {
        initialized = true;
        maxPn = pn;
        bitmap = 1ull;
        return true;
    }
    if (pn > maxPn) {
        const uint64_t shift = pn - maxPn;
        bitmap = (shift >= 64) ? 1ull : ((bitmap << shift) | 1ull);
        maxPn = pn;
        return true;
    }
    const uint64_t diff = maxPn - pn;
    if (diff >= 64) return false;
    const uint64_t bit = 1ull << diff;
    if (bitmap & bit) return false;
    bitmap |= bit;
    return true;
}

SoftSta::SoftSta() = default;
SoftSta::~SoftSta() { Stop(); }

uint16_t SoftSta::NextSeq() {
    const uint16_t s = seqCounter_;
    seqCounter_ = uint16_t((seqCounter_ + 1u) & 0x0FFFu);
    return uint16_t(s << 4);
}

uint16_t SoftSta::NextTidSeq(uint8_t tid) {
    uint16_t& ctr = txSeq_[tid & 0x0Fu];
    const uint16_t s = ctr;
    ctr = uint16_t((ctr + 1u) & 0x0FFFu);
    return uint16_t(s << 4);
}

bool SoftSta::Start(RadioDevice* radio, SoftStaCallbacks callbacks) {
    Stop();
    if (!radio || !radio->IsOpen()) return false;
    radio_ = radio;
    cb_ = std::move(callbacks);
    radio_->SetRxCallback([this](const uint8_t* frame, size_t len, const RadioRxMeta& meta) {
        HandleRxFrame(frame, len, meta);
    });
    running_.store(true, std::memory_order_release);
    maintThread_ = std::thread([this] { MaintenanceLoop(); });
    return true;
}

void SoftSta::StopWakeTx() {
    wakeTxStop_.store(true, std::memory_order_release);
    if (wakeTxThread_.joinable()) wakeTxThread_.join();
    wakeTxActive_.store(false, std::memory_order_release);
}

void SoftSta::Stop() {
    running_.store(false, std::memory_order_release);
    scanAbort_.store(true, std::memory_order_release);
    wakeListen_.store(false, std::memory_order_release);
    StopWakeTx();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_ == State::Authorized && radio_ && radio_->IsOpen()) {
            SendDeauthLocked(3);
        }
        state_ = State::Idle;
    }
    stateCv_.notify_all();
    if (maintThread_.joinable()) maintThread_.join();
    if (radio_) {
        radio_->SetRxCallback(nullptr);
        radio_ = nullptr;
    }
    tsfSynced_.store(false, std::memory_order_release);
}

bool SoftSta::IsLinked() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return state_ == State::Authorized;
}

std::string SoftSta::ConnectedSsid() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return (state_ == State::Authorized) ? ssid_ : std::string();
}

void SoftSta::GetBssid(uint8_t out[6]) const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::memcpy(out, bssid_, 6);
}

uint64_t SoftSta::EstimatedApTsfUs() const {
    if (!tsfSynced_.load(std::memory_order_acquire)) return 0;
    const int64_t raw = SteadyNowUs() + tsfOffsetUs_.load(std::memory_order_acquire);
    uint64_t est = raw > 0 ? uint64_t(raw) : 0ull;
    uint64_t prev = lastEstTsfUs_.load(std::memory_order_relaxed);
    if (est < prev) est = prev;
    lastEstTsfUs_.store(est, std::memory_order_relaxed);
    return est;
}

void SoftSta::UpdateTsfLocked(uint64_t beaconTsfUs) {
    if (beaconTsfUs == 0) return;
    const int64_t sampleOff = int64_t(beaconTsfUs) - SteadyNowUs();
    if (!tsfSynced_.load(std::memory_order_acquire)) {
        tsfOffsetUs_.store(sampleOff, std::memory_order_release);
        lastEstTsfUs_.store(beaconTsfUs, std::memory_order_relaxed);
        lateBeaconStreak_ = 0;
        tsfSynced_.store(true, std::memory_order_release);
        return;
    }

    const int64_t curOff = tsfOffsetUs_.load(std::memory_order_relaxed);
    const int64_t diff = sampleOff - curOff;

    // Minimum-delay TSF clock filter:
    // A beacon stamped by the Wii U AP at air TX can only arrive LATE (queued behind 60 fps video
    // bursts on air or USB), never early. Snapping backwards on a late beacon freezes
    // EstimatedApTsfUs() for 10-20 ms and stalls KeepPace() + LVC_'s LCD scan phase loop!
    // Track upward (less queuing delay) promptly, and slew downward gently (at most -40 us per
    // 102.4 ms beacon = ~390 ppm, well above real crystal skew). Only hard-resync backwards if
    // 20 consecutive beacons (~2 s) are >50 ms behind (AP reboot / TSF reset).
    int64_t nextOff = curOff;
    if (diff > 50000) {
        nextOff = sampleOff;
        lateBeaconStreak_ = 0;
    } else if (diff >= 0) {
        nextOff = curOff + std::min<int64_t>(diff, 2000) / 2;
        lateBeaconStreak_ = 0;
    } else if (diff < -50000) {
        if (++lateBeaconStreak_ >= 20) {
            nextOff = sampleOff;
            lateBeaconStreak_ = 0;
        }
    } else {
        lateBeaconStreak_ = 0;
        const int64_t step = std::max<int64_t>(diff / 32, -40);
        nextOff = curOff + step;
    }
    tsfOffsetUs_.store(nextOff, std::memory_order_release);
}

void SoftSta::SendProbeReq(const uint8_t ownMac[6], const std::string& ssid) {
    if (!radio_ || !radio_->IsOpen()) return;
    std::vector<uint8_t> f;
    f.reserve(96);
    AppendLe16(f, 0x0040u); // Probe Request
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), kBcast, kBcast + 6);
    f.insert(f.end(), ownMac, ownMac + 6);
    f.insert(f.end(), kBcast, kBcast + 6);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        AppendLe16(f, NextSeq());
    }
    // SSID IE (wildcard if empty, or specific target)
    const size_t sl = std::min<size_t>(ssid.size(), 32);
    f.push_back(0x00);
    f.push_back(uint8_t(sl));
    if (sl) f.insert(f.end(), ssid.begin(), ssid.begin() + long(sl));
    // Supported Rates IE (5 GHz OFDM)
    f.push_back(0x01);
    f.push_back(sizeof(kRates5g));
    f.insert(f.end(), std::begin(kRates5g), std::end(kRates5g));
    // HT Capabilities (20 MHz)
    AppendStaHtCapIe(f, 20);
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, true, false);
}

std::vector<ScannedNetwork> SoftSta::LastScanResults() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return scanResults_;
}

std::vector<ScannedNetwork> SoftSta::Scan(const uint8_t ownMac[6],
                                          const std::vector<uint8_t>& channels,
                                          const std::string& targetSsid) {
    if (!radio_ || !radio_->IsOpen()) return {};
    // Never interrupt an active WoWL wake burst (LVC_ fires WLC_SCAN right before wowl_pkt,
    // and SUBACTIVE polls Join() in the background while the wake burst is going out).
    if (wakeTxActive_.load(std::memory_order_acquire)) {
        return {};
    }
    std::lock_guard<std::mutex> opLk(radioOpMutex_);
    if (wakeTxActive_.load(std::memory_order_acquire)) {
        return {};
    }
    scanAbort_.store(false, std::memory_order_release);
    StopWakeListen();

    // Build deduplicated 5 GHz channel list, prioritizing last known channel first.
    std::vector<uint8_t> chList;
    auto pushCh = [&](uint8_t ch) {
        if (ch < 36 || ch > 177) return;
        if (std::find(chList.begin(), chList.end(), ch) == chList.end()) chList.push_back(ch);
    };
    const uint8_t lastCh = lastKnownChannel_.load(std::memory_order_relaxed);
    if (channels.empty()) {
        pushCh(lastCh);
        for (uint8_t c : kNonDfs5g) pushCh(c);
        for (uint8_t c : kDfs5g) pushCh(c);
    } else {
        if (std::find(channels.begin(), channels.end(), lastCh) != channels.end()) pushCh(lastCh);
        for (uint8_t c : channels) pushCh(c);
        if (chList.empty()) {
            pushCh(lastCh);
            for (uint8_t c : kNonDfs5g) pushCh(c);
        }
    }

    State prevState = State::Idle;
    uint8_t prevCh = 36, prevBw = 20;
    int8_t prevSec = 0;
    uint8_t prevBssid[6] = {};
    {
        std::lock_guard<std::mutex> lk(mutex_);
        prevState = state_;
        prevCh = curChannel_.load(std::memory_order_relaxed);
        prevBw = bwMhz_;
        prevSec = secOffset_;
        std::memcpy(prevBssid, bssid_, 6);
        std::memcpy(ownMac_, ownMac, 6);
        scanTargetSsid_ = targetSsid;
        scanResults_.clear();
        state_ = State::Scanning;
    }

    // Program our own MAC so hardware ACKs unicast Probe Responses from Wii U APs.
    radio_->SetStationMode(kBcast, ownMac, false);

    const int activeDwellMs = fastTestTimings_ ? 8 : 75;
    const int passiveDwellMs = fastTestTimings_ ? 10 : 120;

    std::printf("[SoftSTA] Scanning %zu 5 GHz channels (target=\"%s\")...\n",
                chList.size(), targetSsid.c_str());
    bool foundTarget = false;
    for (uint8_t ch : chList) {
        if (!running_.load(std::memory_order_acquire) || scanAbort_.load(std::memory_order_acquire)) break;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            scanChannel_ = ch;
        }
        curChannel_.store(ch, std::memory_order_relaxed);
        radio_->SetChannel(ch, 20, 0, /*skipIqk=*/true);

        const bool dfs = IsDfsChannel(ch);
        if (!dfs) {
            SendProbeReq(ownMac, targetSsid);
        }
        const int totalMs = dfs ? passiveDwellMs : activeDwellMs;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(totalMs);
        bool sentSecondProbe = false;
        bool extendedForBeacon = false;

        while (running_.load(std::memory_order_acquire) &&
               !scanAbort_.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(fastTestTimings_ ? 2 : 10));
            if (scanAbort_.load(std::memory_order_acquire)) break;
            if (!dfs && !sentSecondProbe &&
                std::chrono::steady_clock::now() >= deadline - std::chrono::milliseconds(totalMs / 2)) {
                SendProbeReq(ownMac, targetSsid);
                sentSecondProbe = true;
            }
            if (!dfs && !extendedForBeacon && !fastTestTimings_) {
                std::lock_guard<std::mutex> lk(mutex_);
                for (const auto& net : scanResults_) {
                    if (net.channel == ch) {
                        // Ensure dwell covers >1 full 102.4 ms beacon interval so we capture BOTH Beacon + ProbeResp IEs!
                        deadline = std::max(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(115));
                        extendedForBeacon = true;
                        break;
                    }
                }
            }
            if (!targetSsid.empty()) {
                std::lock_guard<std::mutex> lk(mutex_);
                for (const auto& net : scanResults_) {
                    if (net.ssid == targetSsid) { foundTarget = true; break; }
                }
                if (foundTarget) break;
            }
        }
        if (foundTarget) break;
    }

    std::vector<ScannedNetwork> out;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_ == State::Scanning) state_ = (prevState == State::Authorized) ? State::Authorized : State::Idle;
        out = scanResults_;
    }

    if (prevState == State::Authorized && radio_ && radio_->IsOpen()) {
        radio_->SetChannel(prevCh, prevBw, prevSec, /*skipIqk=*/true);
        radio_->SetStationMode(prevBssid, ownMac, true);
        curChannel_.store(prevCh, std::memory_order_relaxed);
    }

    if (!out.empty()) {
        std::printf("[SoftSTA] Scan found %zu Wii U network(s): \"%s\" ch=%u (%u MHz) rssi=%d wsec=%u\n",
                    out.size(), out[0].ssid.c_str(), out[0].channel, out[0].bwMhz, out[0].rssi, out[0].wsec);
    }
    return out;
}

void SoftSta::SendAuthReqLocked() {
    if (!radio_ || !radio_->IsOpen()) return;
    std::vector<uint8_t> f;
    f.reserve(32);
    AppendLe16(f, 0x00B0u); // Authentication
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), bssid_, bssid_ + 6);
    f.insert(f.end(), ownMac_, ownMac_ + 6);
    f.insert(f.end(), bssid_, bssid_ + 6);
    AppendLe16(f, NextSeq());
    AppendLe16(f, 0x0000u); // Open System
    AppendLe16(f, 0x0001u); // Auth Seq 1
    AppendLe16(f, 0x0000u); // Status 0
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, false, false);
}

void SoftSta::SendAssocReqLocked() {
    if (!radio_ || !radio_->IsOpen()) return;
    std::vector<uint8_t> f;
    f.reserve(160);
    AppendLe16(f, 0x0000u); // Association Request
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), bssid_, bssid_ + 6);
    f.insert(f.end(), ownMac_, ownMac_ + 6);
    f.insert(f.end(), bssid_, bssid_ + 6);
    AppendLe16(f, NextSeq());

    uint16_t cap = 0x0001u | 0x0400u; // ESS | Short Slot Time
    if (secured_) cap |= 0x0010u;     // Privacy
    AppendLe16(f, cap);
    AppendLe16(f, 10); // Listen Interval

    // SSID IE
    const size_t sl = std::min<size_t>(ssid_.size(), 32);
    f.push_back(0x00);
    f.push_back(uint8_t(sl));
    f.insert(f.end(), ssid_.begin(), ssid_.begin() + long(sl));

    // Supported Rates IE (5 GHz OFDM)
    f.push_back(0x01);
    f.push_back(sizeof(kRates5g));
    f.insert(f.end(), std::begin(kRates5g), std::end(kRates5g));

    // Nintendo RSN IE if secured, else WPS Enrollee IE for Open/WPS pairing
    if (secured_) {
        f.insert(f.end(), std::begin(crypto::kNintendoRsnIe), std::end(crypto::kNintendoRsnIe));
    } else {
        f.insert(f.end(), std::begin(kWpsAssocReqIe), std::end(kWpsAssocReqIe));
    }

    // 802.11n HT Capabilities & WMM Info IE
    AppendStaHtCapIe(f, bwMhz_);
    f.insert(f.end(), std::begin(kWmmInfoIe), std::end(kWmmInfoIe));

    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, false, false);
}

void SoftSta::SendDeauthLocked(uint16_t reason) {
    if (!radio_ || !radio_->IsOpen()) return;
    std::vector<uint8_t> f;
    f.reserve(28);
    AppendLe16(f, 0x00C0u); // Deauthentication
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), bssid_, bssid_ + 6);
    f.insert(f.end(), ownMac_, ownMac_ + 6);
    f.insert(f.end(), bssid_, bssid_ + 6);
    AppendLe16(f, NextSeq());
    AppendLe16(f, reason);
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, true, false);
}

void SoftSta::SendAddbaRespLocked(uint8_t dialogToken, uint8_t tid, uint16_t paramSet) {
    if (!radio_ || !radio_->IsOpen()) return;
    std::vector<uint8_t> f;
    f.reserve(36);
    AppendLe16(f, 0x00D0u); // Action
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), bssid_, bssid_ + 6);
    f.insert(f.end(), ownMac_, ownMac_ + 6);
    f.insert(f.end(), bssid_, bssid_ + 6);
    AppendLe16(f, NextSeq());

    f.push_back(0x03); // Block Ack
    f.push_back(0x01); // ADDBA Response
    f.push_back(dialogToken);
    AppendLe16(f, 0x0000u); // Status: Success
    const uint16_t reqBuf = (paramSet >> 6) & 0x3FFu;
    const uint16_t bufSz = (reqBuf > 0 && reqBuf <= 64) ? reqBuf : 64u;
    const uint16_t respParam = uint16_t((1u << 1) | ((tid & 0x0Fu) << 2) | (bufSz << 6));
    AppendLe16(f, respParam);
    AppendLe16(f, 0x0000u); // BA Timeout = 0
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, false, false);
}

bool SoftSta::SendEapolFrameLocked(const uint8_t* eapol, size_t len) {
    if (!radio_ || !radio_->IsOpen()) return false;
    std::vector<uint8_t> f;
    f.reserve(26 + 8 + len);
    // QoS Data, ToDS=1, Protected=0
    AppendLe16(f, 0x0188u);
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), bssid_, bssid_ + 6);  // A1 = BSSID
    f.insert(f.end(), ownMac_, ownMac_ + 6); // A2 = SA (STA)
    f.insert(f.end(), bssid_, bssid_ + 6);  // A3 = DA (AP)
    AppendLe16(f, NextTidSeq(6));
    AppendLe16(f, 0x0006u); // TID 6 (VO)
    f.insert(f.end(), std::begin(kLlcSnap), std::end(kLlcSnap));
    f.push_back(0x88);
    f.push_back(0x8E);
    f.insert(f.end(), eapol, eapol + len);
    return radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Vo, false, false);
}

void SoftSta::SendEapolM2Locked(uint64_t replayCounter) {
    std::vector<uint8_t> m2;
    m2.reserve(99 + 22);
    m2.push_back(0x02);        // 802.1X-2004
    m2.push_back(0x03);        // EAPOL-Key
    AppendBe16(m2, uint16_t(95 + sizeof(crypto::kNintendoRsnIe)));
    m2.push_back(0x02);        // RSN Descriptor
    AppendBe16(m2, 0x010Au);   // Ver=2 | Pairwise | MIC
    AppendBe16(m2, 16);        // Key Length: 16
    AppendBe64(m2, replayCounter);
    m2.insert(m2.end(), snonce_, snonce_ + 32);
    m2.insert(m2.end(), 16, 0x00); // Key IV
    m2.insert(m2.end(), 8, 0x00);  // Key RSC
    m2.insert(m2.end(), 8, 0x00);  // Reserved
    m2.insert(m2.end(), 16, 0x00); // MIC placeholder
    AppendBe16(m2, uint16_t(sizeof(crypto::kNintendoRsnIe)));
    m2.insert(m2.end(), std::begin(crypto::kNintendoRsnIe), std::end(crypto::kNintendoRsnIe));

    uint8_t mic[16];
    if (!crypto::ComputeEapolMic(ptk_, m2.data(), m2.size(), mic)) return;
    std::memcpy(m2.data() + 81, mic, 16);
    SendEapolFrameLocked(m2.data(), m2.size());
}

void SoftSta::SendEapolM4Locked(uint64_t replayCounter) {
    std::vector<uint8_t> m4;
    m4.reserve(99);
    m4.push_back(0x02);
    m4.push_back(0x03);
    AppendBe16(m4, 95);
    m4.push_back(0x02);
    AppendBe16(m4, 0x030Au);   // Ver=2 | Pairwise | MIC | Secure
    AppendBe16(m4, 0);         // Key Length: 0 in M4
    AppendBe64(m4, replayCounter);
    m4.insert(m4.end(), 32, 0x00); // Nonce = 0
    m4.insert(m4.end(), 16, 0x00); // Key IV
    m4.insert(m4.end(), 8, 0x00);  // Key RSC
    m4.insert(m4.end(), 8, 0x00);  // Reserved
    m4.insert(m4.end(), 16, 0x00); // MIC placeholder
    AppendBe16(m4, 0);

    uint8_t mic[16];
    if (!crypto::ComputeEapolMic(ptk_, m4.data(), m4.size(), mic)) return;
    std::memcpy(m4.data() + 81, mic, 16);
    SendEapolFrameLocked(m4.data(), m4.size());
}

void SoftSta::SendGroupM2Locked(uint64_t replayCounter, uint16_t rxKeyInfo) {
    std::vector<uint8_t> g2;
    g2.reserve(99);
    g2.push_back(0x02);
    g2.push_back(0x03);
    AppendBe16(g2, 95);
    g2.push_back(0x02);
    // Ver=2 | MIC | Secure (keep Key Index bits from M1 if set, Pairwise=0, Ack=0)
    const uint16_t ki = uint16_t(0x0302u | (rxKeyInfo & 0x0030u));
    AppendBe16(g2, ki);
    AppendBe16(g2, 0);
    AppendBe64(g2, replayCounter);
    g2.insert(g2.end(), 32, 0x00);
    g2.insert(g2.end(), 16, 0x00);
    g2.insert(g2.end(), 8, 0x00);
    g2.insert(g2.end(), 8, 0x00);
    g2.insert(g2.end(), 16, 0x00);
    AppendBe16(g2, 0);

    uint8_t mic[16];
    if (!crypto::ComputeEapolMic(ptk_, g2.data(), g2.size(), mic)) return;
    std::memcpy(g2.data() + 81, mic, 16);

    // Group Key M2 is sent encrypted with the established PTK when already authorized.
    if (state_ == State::Authorized) {
        std::vector<uint8_t> plain(8 + g2.size());
        std::memcpy(plain.data(), kLlcSnap, 6);
        plain[6] = 0x88; plain[7] = 0x8E;
        std::memcpy(plain.data() + 8, g2.data(), g2.size());
        uint8_t hdr[26] = {};
        hdr[0] = 0x88u;
        hdr[1] = 0x01u; // ToDS=1
        std::memcpy(hdr + 4, bssid_, 6);
        std::memcpy(hdr + 10, ownMac_, 6);
        std::memcpy(hdr + 16, bssid_, 6);
        const uint16_t seq = NextTidSeq(6);
        hdr[22] = uint8_t(seq & 0xFFu);
        hdr[23] = uint8_t((seq >> 8) & 0xFFu);
        hdr[24] = 6;
        std::vector<uint8_t> enc;
        if (crypto::CcmpEncrypt(ptk_ + 32, 0u, txPn_++, hdr, sizeof(hdr), plain.data(), plain.size(), enc)) {
            radio_->TxFrame(enc.data(), enc.size(), RadioTxQueue::Vo, false, false);
        }
    } else {
        SendEapolFrameLocked(g2.data(), g2.size());
    }
}

void SoftSta::HandleEapolKeyLocked(const uint8_t* eapol, size_t len) {
    if (len < 99 || eapol[1] != 0x03 || eapol[4] != 0x02) return;
    const uint16_t bodyLen = ReadBe16(eapol + 2);
    if (size_t(4 + bodyLen) > len) return;
    const size_t eapolLen = 4 + bodyLen;

    const uint16_t keyInfo = ReadBe16(eapol + 5);
    const uint64_t rc = ReadBe64(eapol + 9);
    const uint8_t* nonce = eapol + 17;
    const uint8_t* rsc = eapol + 57;
    const uint8_t* rxMic = eapol + 81;
    const uint16_t kdLen = ReadBe16(eapol + 97);
    if (99u + kdLen > eapolLen) return;
    const uint8_t* kd = eapol + 99;

    const bool pairwise = (keyInfo & 0x0008u) != 0;
    const bool ack      = (keyInfo & 0x0080u) != 0;
    const bool micSet   = (keyInfo & 0x0100u) != 0;
    const bool secure   = (keyInfo & 0x0200u) != 0;
    const bool encKd    = (keyInfo & 0x1000u) != 0;

    if (!ack) return; // STA only handles AP -> STA messages (Ack=1)

    // M1: Pairwise=1, Ack=1, MIC=0
    if (pairwise && !micSet && (state_ == State::WaitM1 || state_ == State::WaitM3)) {
        if (!hasPmk_) return;
        std::memcpy(anonce_, nonce, 32);
        if (state_ == State::WaitM1) {
#ifdef __EMSCRIPTEN__
            getentropy(snonce_, sizeof(snonce_));
#else
            RAND_bytes(snonce_, sizeof(snonce_));
#endif
        }
        crypto::DeriveNintendoPtk(pmk_, bssid_, ownMac_, anonce_, snonce_, ptk_);
        lastReplayCounter_ = rc;
        hasReplayCounter_ = true;
        state_ = State::WaitM3;
        SendEapolM2Locked(rc);
        return;
    }

    // M3: Pairwise=1, Ack=1, MIC=1, Secure=1
    if (pairwise && micSet && secure && (state_ == State::WaitM3 || state_ == State::Authorized)) {
        if (hasReplayCounter_ && rc < lastReplayCounter_) return;
        if (std::memcmp(anonce_, nonce, 32) != 0) return;

        uint8_t calcMic[16];
        if (!crypto::ComputeEapolMic(ptk_, eapol, eapolLen, calcMic)) return;
        if (std::memcmp(calcMic, rxMic, 16) != 0) {
            std::printf("[SoftSTA] M3 MIC mismatch (wrong PMK?)\n");
            handshakeFailed_ = true;
            stateCv_.notify_all();
            return;
        }

        // Unwrap Key Data to extract Nintendo (A4:C0:E1) or standard (00:0F:AC) GTK KDE
        if (encKd && kdLen >= 24) {
            std::vector<uint8_t> plainKd;
            if (crypto::AesKeyUnwrap(ptk_ + 16, kd, kdLen, plainKd)) {
                for (size_t p = 0; p + 2 <= plainKd.size(); ) {
                    const uint8_t id = plainKd[p];
                    const uint8_t el = plainKd[p + 1];
                    if (id == 0xDD && el == 0) break; // padding
                    if (p + 2 + el > plainKd.size()) break;
                    if (id == 0xDD && el >= 22) {
                        const uint8_t* v = &plainKd[p + 2];
                        const bool nintOui = (std::memcmp(v, crypto::kNintendoOui, 3) == 0);
                        const bool ieeeOui = (v[0] == 0x00 && v[1] == 0x0F && v[2] == 0xAC);
                        if ((nintOui || ieeeOui) && v[3] == 0x01) {
                            gtkKeyId_ = uint8_t(v[4] & 0x03u);
                            std::memcpy(gtk_, v + 6, 16);
                            hasGtk_ = true;
                            groupRxWin_.Reset();
                            uint64_t groupRsc = 0;
                            for (int i = 0; i < 6; i++) groupRsc |= uint64_t(rsc[i]) << (8 * i);
                            if (groupRsc > 0) groupRxWin_.Accept(groupRsc);
                        }
                    }
                    p += 2 + el;
                }
            }
        }

        lastReplayCounter_ = rc;
        hasReplayCounter_ = true;
        SendEapolM4Locked(rc);

        if (state_ != State::Authorized) {
            txPn_ = 1;
            std::memset(txSeq_, 0, sizeof(txSeq_));
            for (auto& w : rxWin_) w.Reset();
            state_ = State::Authorized;
            lastRxTime_ = std::chrono::steady_clock::now();
            lastBeaconTime_ = lastRxTime_;
            std::printf("[SoftSTA] Nintendo WPA2-CCMP 4-way handshake complete with %02x:%02x:%02x:%02x:%02x:%02x!\n",
                        bssid_[0], bssid_[1], bssid_[2], bssid_[3], bssid_[4], bssid_[5]);
            stateCv_.notify_all();
        }
        return;
    }

    // Group Key M1 (Pairwise=0, Ack=1, MIC=1, Secure=1, EncryptedKeyData=1)
    if (!pairwise && micSet && secure && encKd && state_ == State::Authorized) {
        uint8_t calcMic[16];
        if (!crypto::ComputeEapolMic(ptk_, eapol, eapolLen, calcMic)) return;
        if (std::memcmp(calcMic, rxMic, 16) != 0) return;

        std::vector<uint8_t> plainKd;
        if (kdLen >= 24 && crypto::AesKeyUnwrap(ptk_ + 16, kd, kdLen, plainKd)) {
            for (size_t p = 0; p + 2 <= plainKd.size(); ) {
                const uint8_t id = plainKd[p], el = plainKd[p + 1];
                if (id == 0xDD && el == 0) break;
                if (p + 2 + el > plainKd.size()) break;
                if (id == 0xDD && el >= 22 && plainKd[p + 5] == 0x01) {
                    gtkKeyId_ = uint8_t(plainKd[p + 6] & 0x03u);
                    std::memcpy(gtk_, &plainKd[p + 8], 16);
                    hasGtk_ = true;
                    groupRxWin_.Reset();
                }
                p += 2 + el;
            }
        }
        SendGroupM2Locked(rc, keyInfo);
    }
}

int SoftSta::Join(const uint8_t ownMac[6], const std::string& ssid, const std::string& key,
                  uint8_t outBssid[6], uint8_t* outChannel) {
    if (!radio_ || !radio_->IsOpen() || ssid.empty()) return 1;
    // If a WoWL wake burst is actively transmitting, let it finish before scanning/joining!
    if (wakeTxActive_.load(std::memory_order_acquire)) {
        return 1;
    }
    StopWakeListen();

    const bool wantSecured = !key.empty();
    uint8_t parsedPmk[32] = {};
    if (wantSecured && !crypto::ParsePmk(key, ssid, parsedPmk)) {
        std::printf("[SoftSTA] Join: invalid PMK/passphrase for \"%s\"\n", ssid.c_str());
        return 3;
    }

    // 1. Find AP in recent scan results; if absent (or if a cached entry fails Auth/Assoc), run a fresh targeted scan.
    auto findInScan = [&](ScannedNetwork& out) -> bool {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto now = std::chrono::steady_clock::now();
        for (const auto& net : scanResults_) {
            if (net.ssid == ssid && (now - net.seenAt) < std::chrono::seconds(15)) {
                out = net;
                return true;
            }
        }
        return false;
    };

    for (int attempt = 0; attempt < 2; attempt++) {
        ScannedNetwork target;
        const bool usedCached = (attempt == 0) && findInScan(target);
        if (!usedCached) {
            auto fresh = Scan(ownMac, {}, ssid);
            bool ok = false;
            for (const auto& net : fresh) {
                if (net.ssid == ssid) { target = net; ok = true; break; }
            }
            if (!ok) {
                std::printf("[SoftSTA] Join: network \"%s\" not found on 5 GHz\n", ssid.c_str());
                return 1;
            }
        }

        {
            std::lock_guard<std::mutex> lk(mutex_);
            std::memcpy(ownMac_, ownMac, 6);
            std::memcpy(bssid_, target.bssid, 6);
            ssid_ = ssid;
            bwMhz_ = target.bwMhz;
            secOffset_ = target.secOffset;
            secured_ = wantSecured;
            hasPmk_ = wantSecured;
            if (wantSecured) std::memcpy(pmk_, parsedPmk, 32);
            hasGtk_ = false;
            hasReplayCounter_ = false;
            aid_ = 0;
            txPn_ = 1;
            std::memset(txSeq_, 0, sizeof(txSeq_));
            for (auto& w : rxWin_) w.Reset();
            groupRxWin_.Reset();
            authFailed_ = assocFailed_ = handshakeFailed_ = false;
            state_ = State::Authenticating;
            if (target.beaconTsfUs) UpdateTsfLocked(target.beaconTsfUs);
        }

        lastKnownChannel_.store(target.channel, std::memory_order_relaxed);
        curChannel_.store(target.channel, std::memory_order_relaxed);

        // Tune radio to target AP channel & bandwidth (run IQK on operating channel) and set INFRA mode.
        radio_->SetChannel(target.channel, target.bwMhz, target.secOffset, /*skipIqk=*/false);
        radio_->SetStationMode(target.bssid, ownMac, /*linked=*/true);

        std::printf("[SoftSTA] Joining \"%s\" (%02x:%02x:%02x:%02x:%02x:%02x) ch=%u (%u MHz) %s...\n",
                    ssid.c_str(), target.bssid[0], target.bssid[1], target.bssid[2],
                    target.bssid[3], target.bssid[4], target.bssid[5],
                    target.channel, target.bwMhz, wantSecured ? "WPA2-CCMP" : "Open/WPS");

        const int retryMs = fastTestTimings_ ? 10 : 120;
        const int maxAuthTries = 10;
        const int maxAssocTries = 10;
        const int wpaTimeoutMs = fastTestTimings_ ? 300 : 3500;

        // 2. Authentication phase
        bool retryFreshScan = false;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            for (int tries = 0; tries < maxAuthTries && state_ == State::Authenticating && !authFailed_; tries++) {
                SendAuthReqLocked();
                stateCv_.wait_for(lk, std::chrono::milliseconds(retryMs), [&] {
                    return state_ != State::Authenticating || authFailed_ || !running_.load();
                });
            }
            if (state_ != State::Associating) {
                state_ = State::Idle;
                scanResults_.erase(std::remove_if(scanResults_.begin(), scanResults_.end(),
                                                  [&](const ScannedNetwork& n) { return n.ssid == ssid; }),
                                   scanResults_.end());
                std::printf("[SoftSTA] Authentication failed for \"%s\"%s\n",
                            ssid.c_str(), usedCached ? " (cached channel stale, rescanning)" : "");
                if (usedCached) { retryFreshScan = true; }
                else return 2;
            }

            // 3. Association phase
            if (!retryFreshScan) {
                for (int tries = 0; tries < maxAssocTries && state_ == State::Associating && !assocFailed_; tries++) {
                    SendAssocReqLocked();
                    stateCv_.wait_for(lk, std::chrono::milliseconds(retryMs), [&] {
                        return state_ != State::Associating || assocFailed_ || !running_.load();
                    });
                }
                if (state_ != State::Authorized && state_ != State::WaitM1 && state_ != State::WaitM3) {
                    state_ = State::Idle;
                    scanResults_.erase(std::remove_if(scanResults_.begin(), scanResults_.end(),
                                                      [&](const ScannedNetwork& n) { return n.ssid == ssid; }),
                                       scanResults_.end());
                    std::printf("[SoftSTA] Association failed for \"%s\"%s\n",
                                ssid.c_str(), usedCached ? " (cached channel stale, rescanning)" : "");
                    if (usedCached) { retryFreshScan = true; }
                    else return 2;
                }
            }

            // 4. Wait for Nintendo WPA2-PSK 4-way handshake if secured
            if (!retryFreshScan && wantSecured && state_ != State::Authorized) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wpaTimeoutMs);
                stateCv_.wait_until(lk, deadline, [&] {
                    return state_ == State::Authorized || handshakeFailed_ || state_ == State::Idle || !running_.load();
                });
                if (state_ != State::Authorized) {
                    SendDeauthLocked(15);
                    state_ = State::Idle;
                    std::printf("[SoftSTA] WPA2 4-way handshake timed out or failed for \"%s\"\n", ssid.c_str());
                    return 3;
                }
            }
        }
        if (retryFreshScan) continue;

        if (outBssid) std::memcpy(outBssid, target.bssid, 6);
        if (outChannel) *outChannel = target.channel;
        return 0;
    }
    return 2;
}

void SoftSta::Leave() {
    bool wasLinked = false;
    uint8_t own[6] = {};
    {
        std::lock_guard<std::mutex> lk(mutex_);
        wasLinked = (state_ == State::Authorized || state_ == State::WaitM1 || state_ == State::WaitM3);
        if (wasLinked && radio_ && radio_->IsOpen()) SendDeauthLocked(3);
        state_ = State::Idle;
        std::memcpy(own, ownMac_, 6);
    }
    tsfSynced_.store(false, std::memory_order_release);
    if (wasLinked && radio_ && radio_->IsOpen()) {
        radio_->SetStationMode(kBcast, own, false);
    }
    stateCv_.notify_all();
}

void SoftSta::ProcessBeaconOrProbeRespLocked(const uint8_t* frame, size_t len, const RadioRxMeta& meta, uint8_t curScanCh) {
    if (len < 36) return;
    const uint8_t* a3 = frame + 16; // BSSID
    const uint64_t tsf = ReadLe64(frame + 24);
    const uint16_t cap = ReadLe16(frame + 34);

    std::string ssid;
    uint8_t dsCh = 0;
    uint8_t htPriCh = 0;
    int8_t htSecOff = 0;
    bool hasRsn = false;
    bool hasNintendoRsn = false;
    std::vector<uint8_t> keptIes;

    auto keepIe = [&](const uint8_t* p, size_t el) {
        if (keptIes.size() + 2 + el <= 512) {
            keptIes.insert(keptIes.end(), p, p + 2 + el);
        }
    };

    for (size_t p = 36; p + 2 <= len; ) {
        const uint8_t id = frame[p];
        const uint8_t el = frame[p + 1];
        if (p + 2 + el > len) break;
        const uint8_t* v = frame + p + 2;
        if (id == 0x00 && el <= 32) {
            ssid.assign(reinterpret_cast<const char*>(v), el);
        } else if (id == 0x03 && el >= 1) {
            dsCh = v[0];
        } else if (id == 0x3D && el >= 2) {
            htPriCh = v[0];
            const uint8_t sec = v[1] & 0x03u;
            htSecOff = (sec == 1) ? +1 : (sec == 3) ? -1 : 0;
        } else if (id == 0x30) {
            hasRsn = true;
            if (el >= 6 && std::memcmp(v + 2, crypto::kNintendoOui, 3) == 0) hasNintendoRsn = true;
        }
        // Preserve full raw 802.11 IEs (like Broadcom wl_bss_info_t) up to 512 bytes
        keepIe(frame + p, el);
        p += 2 + el;
    }

    if (ssid.empty() || ssid[0] == '\0') return;
    const bool isProbeResp = (((frame[0] >> 4) & 0x0Fu) == 5);
    // Filter for Wii U DRH networks ("WiiU*") or exact target SSID
    const bool isWiiU = (ssid.size() >= 4 && ssid.compare(0, 4, "WiiU") == 0);
    if (!isWiiU && (scanTargetSsid_.empty() || ssid != scanTargetSsid_)) return;

    uint8_t ch = htPriCh ? htPriCh : (dsCh ? dsCh : curScanCh);
    if (ch < 36 || ch > 177) ch = curScanCh;
    const uint8_t bw = (htSecOff != 0) ? 40 : 20;

    auto it = std::find_if(scanResults_.begin(), scanResults_.end(), [&](const ScannedNetwork& n) {
        return std::memcmp(n.bssid, a3, 6) == 0 && n.ssid == ssid;
    });
    if (it == scanResults_.end()) {
        scanResults_.emplace_back();
        it = std::prev(scanResults_.end());
        std::memcpy(it->bssid, a3, 6);
        it->ssid = ssid;
    }
    it->channel = ch;
    it->bwMhz = bw;
    it->secOffset = htSecOff;
    it->rssi = meta.rssi;
    it->capability = cap;
    it->wsec = (hasRsn || (cap & 0x0010u)) ? 4u : 0u;
    it->wpa = (hasNintendoRsn || hasRsn) ? 0x80u : 0u;
    it->beaconTsfUs = tsf;
    // Merge IEs from both Beacons and Probe Responses (like real Broadcom FullMAC scan cache):
    // e.g. Wii U puts 00:90:4C:07 in Beacons and full A4:C0:E1:F4 WPS IE in Probe Responses!
    if (!keptIes.empty()) {
        if (it->ies.empty()) {
            it->ies = std::move(keptIes);
        } else {
            // Start with the base set (prefer ProbeResp as base, or existing if current is Beacon)
            const std::vector<uint8_t>& base = isProbeResp ? keptIes : it->ies;
            const std::vector<uint8_t>& extra = isProbeResp ? it->ies : keptIes;
            std::vector<uint8_t> merged = base;

            // Append any 0xDD vendor IEs from `extra` whose 4-byte OUI+type isn't already in `merged`
            // (or replace if `extra` has a longer payload for the same OUI+type).
            for (size_t ep = 0; ep + 2 <= extra.size(); ) {
                const uint8_t eid = extra[ep], eel = extra[ep + 1];
                if (ep + 2 + eel > extra.size()) break;
                if (eid == 0xDD && eel >= 4) {
                    bool found = false;
                    for (size_t mp = 0; mp + 2 <= merged.size(); ) {
                        const uint8_t mid = merged[mp], mel = merged[mp + 1];
                        if (mp + 2 + mel > merged.size()) break;
                        if (mid == 0xDD && mel >= 4 && std::memcmp(&merged[mp + 2], &extra[ep + 2], 4) == 0) {
                            found = true;
                            if (eel > mel && merged.size() - mel + eel <= 512) {
                                merged.erase(merged.begin() + long(mp), merged.begin() + long(mp + 2 + mel));
                                merged.insert(merged.begin() + long(mp), extra.begin() + long(ep), extra.begin() + long(ep + 2 + eel));
                            }
                            break;
                        }
                        mp += 2 + mel;
                    }
                    if (!found && merged.size() + 2 + eel <= 512) {
                        merged.insert(merged.end(), extra.begin() + long(ep), extra.begin() + long(ep + 2 + eel));
                    }
                }
                ep += 2 + eel;
            }
            it->ies = std::move(merged);
        }
    }
    it->seenAt = std::chrono::steady_clock::now();
}

void SoftSta::HandleRxFrame(const uint8_t* frame, size_t len, const RadioRxMeta& meta) {
    if (len < 24) return;
    const uint16_t fc = ReadLe16(frame);

    // Check Wake-on-Wireless listener when powered off / standby
    if (wakeListen_.load(std::memory_order_acquire) && !std::memcmp(frame + 10, wakeFrom_, 6)) {
        const bool isData = ((fc >> 2) & 3u) == 2u;
        const bool isProt = ((fc >> 14) & 1u) != 0;
        const bool forUs  = !std::memcmp(frame + 4, wakeOwn_, 6);
        if (isData && isProt && forUs) {
            const size_t hdrLen = (fc & 0x0080u) ? 26 : 24;
            uint64_t pn = 0;
            std::vector<uint8_t> plain;
            if (crypto::CcmpDecrypt(wakeKey_, frame, len, hdrLen, pn, plain)) {
                wakeListen_.store(false, std::memory_order_release);
                wakeHeard_.store(true, std::memory_order_release);
                std::printf("[SoftSTA] Received wake packet from real Wii U!\n");
            } else {
                static std::atomic<int> wakeFailLogs{0};
                if (wakeFailLogs.fetch_add(1) < 8) {
                    std::printf("[SoftSTA] Wake RX from Wii U failed CCMP decrypt (fc=0x%04x len=%zu)\n", fc, len);
                }
            }
        } else if (forUs || isData) {
            static std::atomic<int> wakeOtherLogs{0};
            if (wakeOtherLogs.fetch_add(1) < 12) {
                std::printf("[SoftSTA] WakeListen RX from Wii U: fc=0x%04x len=%zu a1=%02x:%02x:%02x:%02x:%02x:%02x (want %02x:%02x:%02x:%02x:%02x:%02x)\n",
                            fc, len, frame[4], frame[5], frame[6], frame[7], frame[8], frame[9],
                            wakeOwn_[0], wakeOwn_[1], wakeOwn_[2], wakeOwn_[3], wakeOwn_[4], wakeOwn_[5]);
            }
        }
    }

    const uint8_t type = uint8_t((fc >> 2) & 0x03u);
    const uint8_t sub  = uint8_t((fc >> 4) & 0x0Fu);
    const bool toDs    = ((fc >> 8) & 1u) != 0;
    const bool fromDs  = ((fc >> 9) & 1u) != 0;
    const bool prot    = ((fc >> 14) & 1u) != 0;

    const uint8_t* a1 = frame + 4;
    const uint8_t* a2 = frame + 10;
    const uint8_t* a3 = frame + 16;

    std::vector<std::vector<uint8_t>> ethFramesOut;
    bool fireLinkLost = false;
    uint64_t beaconTsfOut = 0;
    uint8_t csaNewCh = 0;
    uint8_t csaCount = 0;

    {
        std::unique_lock<std::mutex> lk(mutex_);

        if (state_ == State::Scanning) {
            if (type == 0 && (sub == 8 || sub == 5)) { // Beacon or Probe Response
                ProcessBeaconOrProbeRespLocked(frame, len, meta, scanChannel_);
            }
            return;
        }
        if (state_ == State::Idle) return;

        const bool fromAp = (std::memcmp(a2, bssid_, 6) == 0);
        const bool forUs  = (std::memcmp(a1, ownMac_, 6) == 0);
        const bool isBmc  = (a1[0] & 0x01u) != 0;

        if (!fromAp) return;

        if (type == 0) { // Management from our AP
            if (sub == 8 && len >= 36) { // Beacon from our AP
                const uint64_t tsf = ReadLe64(frame + 24);
                UpdateTsfLocked(tsf);
                rssi_.store(meta.rssi, std::memory_order_relaxed);
                lastBeaconTime_ = std::chrono::steady_clock::now();
                beaconTsfOut = tsf;
                // Parse IEEE 802.11h Channel Switch Announcement (IE 0x25) / Extended CSA (IE 0x3C)
                // so SoftSTA follows Wii U AP dynamic channel hops seamlessly without disconnecting.
                for (size_t p = 36; p + 2 <= len; ) {
                    const uint8_t id = frame[p];
                    const uint8_t el = frame[p + 1];
                    if (p + 2 + el > len) break;
                    if (id == 0x25 && el >= 3) { // CSA: mode(1), newCh(1), count(1)
                        const uint8_t newCh = frame[p + 3];
                        const uint8_t cnt = frame[p + 4];
                        if (newCh >= 36 && newCh <= 177 && newCh != curChannel_.load(std::memory_order_relaxed)) {
                            csaNewCh = newCh;
                            csaCount = cnt;
                        }
                    } else if (id == 0x3C && el >= 4) { // ECSA: mode(1), opClass(1), newCh(1), count(1)
                        const uint8_t newCh = frame[p + 4];
                        const uint8_t cnt = frame[p + 5];
                        if (newCh >= 36 && newCh <= 177 && newCh != curChannel_.load(std::memory_order_relaxed)) {
                            csaNewCh = newCh;
                            csaCount = cnt;
                        }
                    }
                    p += 2 + el;
                }
            } else if (sub == 11 && forUs && len >= 30 && state_ == State::Authenticating) { // Auth Resp
                const uint16_t seq = ReadLe16(frame + 26);
                const uint16_t status = ReadLe16(frame + 28);
                if (seq == 2) {
                    if (status == 0) {
                        state_ = State::Associating;
                    } else {
                        authFailed_ = true;
                    }
                    stateCv_.notify_all();
                }
            } else if ((sub == 1 || sub == 3) && forUs && len >= 30 && state_ == State::Associating) { // Assoc/Reassoc Resp
                const uint16_t status = ReadLe16(frame + 26);
                const uint16_t aid = ReadLe16(frame + 28) & 0x3FFFu;
                if (status == 0) {
                    aid_ = aid;
                    rssi_.store(meta.rssi, std::memory_order_relaxed);
                    lastRxTime_ = std::chrono::steady_clock::now();
                    lastBeaconTime_ = lastRxTime_;
                    if (!secured_) {
                        state_ = State::Authorized;
                        std::printf("[SoftSTA] Associated with \"%s\" (Open/WPS, aid=%u)\n", ssid_.c_str(), aid_);
                    } else {
                        state_ = State::WaitM1;
                        std::printf("[SoftSTA] Associated with \"%s\" (aid=%u) -> waiting for EAPOL M1\n", ssid_.c_str(), aid_);
                    }
                } else {
                    assocFailed_ = true;
                }
                stateCv_.notify_all();
            } else if ((sub == 10 || sub == 12) && (forUs || isBmc)) { // Disassoc / Deauth
                const uint16_t reason = (len >= 26) ? ReadLe16(frame + 24) : 0;
                std::printf("[SoftSTA] %s from Wii U AP (reason=%u)\n", sub == 10 ? "Disassoc" : "Deauth", reason);
                const bool wasAuth = (state_ == State::Authorized);
                state_ = State::Idle;
                scanResults_.erase(std::remove_if(scanResults_.begin(), scanResults_.end(),
                                                  [&](const ScannedNetwork& n) { return n.ssid == ssid_; }),
                                   scanResults_.end());
                tsfSynced_.store(false, std::memory_order_release);
                if (wasAuth) fireLinkLost = true;
                stateCv_.notify_all();
            } else if (sub == 13 && (forUs || isBmc) && len >= 29) { // Action
                const uint8_t cat = frame[24];
                const uint8_t act = frame[25];
                if (cat == 3 && act == 0 && forUs && len >= 33) { // Block Ack ADDBA Request
                    const uint8_t token = frame[26];
                    const uint16_t paramSet = ReadLe16(frame + 27);
                    const uint8_t tid = uint8_t((paramSet >> 2) & 0x0Fu);
                    SendAddbaRespLocked(token, tid, paramSet);
                } else if (cat == 0 && act == 4 && len >= 31 && frame[26] == 0x25 && frame[27] >= 3) {
                    // Spectrum Management: Channel Switch Announcement Action frame
                    const uint8_t newCh = frame[29];
                    const uint8_t cnt = frame[30];
                    if (newCh >= 36 && newCh <= 177 && newCh != curChannel_.load(std::memory_order_relaxed)) {
                        csaNewCh = newCh;
                        csaCount = cnt;
                    }
                } else if (cat == 4 && act == 4 && len >= 30) {
                    // Public Action: Extended Channel Switch Announcement
                    const uint8_t newCh = frame[28];
                    const uint8_t cnt = frame[29];
                    if (newCh >= 36 && newCh <= 177 && newCh != curChannel_.load(std::memory_order_relaxed)) {
                        csaNewCh = newCh;
                        csaCount = cnt;
                    }
                }
            }
        } else if (type == 2 && !toDs && fromDs && (forUs || isBmc)) { // Data (AP -> STA)
            if (sub == 4 || sub == 12) return; // Null / QoS-Null
            if (sub != 0 && sub != 8) return;  // Data or QoS Data

            const bool isQos = (sub == 8);
            const bool hasHtc = isQos && ((fc & 0x8000u) != 0);
            const size_t hdrLen = isQos ? (hasHtc ? 30u : 26u) : 24u;
            if (len < hdrLen) return;
            const uint8_t rxTid = isQos ? uint8_t(frame[24] & 0x0Fu) : 16u;
            const bool isAmsdu = isQos && ((frame[24] & 0x80u) != 0);

            lastRxTime_ = std::chrono::steady_clock::now();
            rssi_.store(meta.rssi, std::memory_order_relaxed);

            uint8_t decKey[16];
            bool needDecrypt = false;
            if (prot) {
                if (state_ != State::Authorized || !secured_) return;
                const uint8_t* key = isBmc ? (hasGtk_ ? gtk_ : nullptr) : (ptk_ + 32);
                if (!key) return;
                std::memcpy(decKey, key, 16);
                needDecrypt = true;
            }

            // Perform AES-128-CCM decryption outside SoftSta::mutex_ so outgoing HID/touch TX frames
            // on USB-WiFi-TX never contend with incoming 1500-byte video packet decryption.
            std::vector<uint8_t> decrypted;
            uint64_t pn = 0;
            if (needDecrypt) {
                lk.unlock();
                const bool decOk = crypto::CcmpDecrypt(decKey, frame, len, hdrLen, pn, decrypted);
                lk.lock();
                if (!decOk) {
                    static std::atomic<int> decFailLogs{0};
                    if (decFailLogs.fetch_add(1) < 12) {
                        std::printf("[SoftSTA] CCMP decrypt FAIL fc=0x%04x tid=%u bmc=%d len=%zu\n",
                                    fc, rxTid, isBmc ? 1 : 0, len);
                    }
                    return;
                }
                if (state_ != State::Authorized || !secured_) return;
                ReplayWindow& win = isBmc ? groupRxWin_ : rxWin_[rxTid];
                if (!win.Accept(pn)) return;
            }

            const uint8_t* payload = needDecrypt ? decrypted.data() : (frame + hdrLen);
            const size_t payloadLen = needDecrypt ? decrypted.size() : (len - hdrLen);

            auto emitLlcPayload = [&](const uint8_t da[6], const uint8_t sa[6], const uint8_t* llc, size_t llcLen) {
                if (llcLen < 8 || std::memcmp(llc, kLlcSnap, 6) != 0) return;
                const uint16_t ethType = ReadBe16(llc + 6);
                const uint8_t* body = llc + 8;
                const size_t bodyLen = llcLen - 8;
                if (ethType == 0x888Eu && secured_) {
                    HandleEapolKeyLocked(body, bodyLen);
                    return;
                }
                if (state_ == State::Authorized && (!secured_ || prot)) {
                    std::vector<uint8_t> eth(14 + bodyLen);
                    std::memcpy(eth.data(), da, 6);
                    std::memcpy(eth.data() + 6, sa, 6);
                    eth[12] = llc[6];
                    eth[13] = llc[7];
                    if (bodyLen) std::memcpy(eth.data() + 14, body, bodyLen);
                    ethFramesOut.push_back(std::move(eth));
                }
            };

            if (isAmsdu) {
                // IEEE 802.11n A-MSDU: sequence of [DA(6) | SA(6) | Len(2 BE) | LLC/SNAP+body | 0..3 pad]
                size_t off = 0;
                while (off + 14 <= payloadLen) {
                    const uint8_t* subDa = payload + off;
                    const uint8_t* subSa = payload + off + 6;
                    const uint16_t subLen = ReadBe16(payload + off + 12);
                    if (off + 14 + subLen > payloadLen) break;
                    emitLlcPayload(subDa, subSa, payload + off + 14, subLen);
                    const size_t step = (14u + subLen + 3u) & ~size_t(3u);
                    if (off + step <= off) break;
                    off += step;
                }
            } else {
                emitLlcPayload(a1, a3, payload, payloadLen);
            }
        }
    }

    if (csaNewCh != 0 && csaCount <= 1) {
        RadioDevice* radio = nullptr;
        uint8_t bw = 20;
        uint8_t oldCh = curChannel_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (state_ == State::Authorized && radio_ && radio_->IsOpen()) {
                radio = radio_;
                bw = bwMhz_;
            }
        }
        if (radio && csaNewCh != oldCh) {
            // Re-run 5 GHz IQK (~40 ms) if crossing between 5 GHz sub-bands (e.g. ch 157 -> ch 40).
            const bool bandChanged = ((oldCh <= 64) != (csaNewCh <= 64)) || ((oldCh >= 149) != (csaNewCh >= 149));
            std::printf("[SoftSTA] CSA: switching 5 GHz channel %u -> %u (%u MHz, count=%u%s)\n",
                        oldCh, csaNewCh, bw, csaCount, bandChanged ? ", re-IQK" : "");
            radio->SetChannel(csaNewCh, bw, 0, /*skipIqk=*/!bandChanged);
            curChannel_.store(csaNewCh, std::memory_order_relaxed);
            lastKnownChannel_.store(csaNewCh, std::memory_order_relaxed);
        }
    }
    if (beaconTsfOut && cb_.onBeaconTsf) cb_.onBeaconTsf(beaconTsfOut);
    for (const auto& eth : ethFramesOut) {
        if (cb_.onEthernetRx) cb_.onEthernetRx(eth.data(), eth.size());
    }
    if (fireLinkLost && cb_.onLinkLost) cb_.onLinkLost();
}

bool SoftSta::SendEthernet(const uint8_t* ethFrame, size_t len) {
    if (!ethFrame || len < 14) return false;
    const uint8_t* dst = ethFrame;
    const uint16_t ethType = ReadBe16(ethFrame + 12);
    const uint8_t* body = ethFrame + 14;
    const size_t bodyLen = len - 14;

    // Classify by UDP stream port (Wii U camera video = port 50020) rather than packet size so
    // short tail packets of a multi-packet camera frame stay on the exact same TID (AC_VI, TID 4)
    // as the preceding 1400-byte chunks and never arrive out of order.
    bool isCameraVideo = false;
    if (ethType == 0x0800u && bodyLen >= 28u && body[9] == 17u) {
        const size_t ihl = size_t(body[0] & 0x0Fu) * 4u;
        if (ihl >= 20u && bodyLen >= ihl + 8u) {
            const uint16_t dstPort = ReadBe16(body + ihl + 2u);
            isCameraVideo = (dstPort == 50020u);
        }
    }
    const bool highRate = isCameraVideo || (ethType != 0x888Eu && ethType != 0x0806u && bodyLen > 512);
    const uint8_t tid = isCameraVideo ? 4 : 6;
    const RadioTxQueue q = isCameraVideo ? RadioTxQueue::Vi : RadioTxQueue::Vo;

    std::vector<uint8_t> plain(8 + bodyLen);
    std::memcpy(plain.data(), kLlcSnap, 6);
    plain[6] = ethFrame[12];
    plain[7] = ethFrame[13];
    if (bodyLen) std::memcpy(plain.data() + 8, body, bodyLen);

    uint8_t hdr[26] = {};
    uint8_t txKey[16] = {};
    uint64_t pn = 0;
    bool secured = false;
    RadioDevice* radio = nullptr;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!radio_ || state_ != State::Authorized) return false;
        radio = radio_;
        secured = secured_;

        hdr[0] = 0x88u; // QoS Data
        hdr[1] = 0x01u; // ToDS = 1
        std::memcpy(hdr + 4, bssid_, 6);   // A1 = BSSID
        std::memcpy(hdr + 10, ownMac_, 6); // A2 = SA (STA)
        std::memcpy(hdr + 16, dst, 6);     // A3 = DA
        const uint16_t seq = NextTidSeq(tid);
        hdr[22] = uint8_t(seq & 0xFFu);
        hdr[23] = uint8_t((seq >> 8) & 0xFFu);
        hdr[24] = tid;

        if (secured) {
            pn = txPn_++;
            std::memcpy(txKey, ptk_ + 32, 16);
        }
    }

    // Encrypt outside SoftSta::mutex_ so TX never blocks RX beacon/video processing.
    std::vector<uint8_t> frame;
    if (secured) {
        if (!crypto::CcmpEncrypt(txKey, 0u, pn, hdr, sizeof(hdr), plain.data(), plain.size(), frame)) {
            return false;
        }
    } else {
        frame.resize(sizeof(hdr) + plain.size());
        std::memcpy(frame.data(), hdr, sizeof(hdr));
        std::memcpy(frame.data() + sizeof(hdr), plain.data(), plain.size());
    }

    return radio->TxFrame(frame.data(), frame.size(), q, false, highRate);
}

bool SoftSta::BuildWakeFrame(const uint8_t da[6], const uint8_t sa[6], const uint8_t key[16],
                             const std::vector<uint8_t>& plain, int frameIndex,
                             std::vector<uint8_t>& outFrame) {
    constexpr int kTxPerSeq = 16;
    constexpr uint16_t kSeqStart = 0x02C0u;
    constexpr uint16_t kDuration = 0x003Cu;
    constexpr uint64_t kWakePn = 1u;

    uint8_t hdr[26] = {};
    hdr[0] = 0x88u;
    hdr[1] = uint8_t(0x01u | ((frameIndex % kTxPerSeq) != 0 ? 0x08u : 0x00u));
    hdr[2] = uint8_t(kDuration & 0xFFu);
    hdr[3] = uint8_t(kDuration >> 8);
    std::memcpy(hdr + 4, da, 6);
    std::memcpy(hdr + 10, sa, 6);
    std::memcpy(hdr + 16, da, 6);
    const uint16_t seqCtl = uint16_t(kSeqStart + ((frameIndex / kTxPerSeq) << 4));
    hdr[22] = uint8_t(seqCtl & 0xFFu);
    hdr[23] = uint8_t(seqCtl >> 8);
    hdr[24] = 0x07u; // QoS TID 7
    hdr[25] = 0x00u;

    return crypto::CcmpEncrypt(key, 0u, kWakePn, hdr, sizeof(hdr),
                               plain.data(), plain.size(), outFrame);
}

bool SoftSta::SendWakePacket(const uint8_t* eth, size_t len, const uint8_t key[16], uint8_t channelHint) {
    if (!eth || len < 14 || !key) return false;
    // Preempt any in-flight 25-channel scan immediately so it cannot hop off the wake channel!
    wakeTxActive_.store(true, std::memory_order_release);
    scanAbort_.store(true, std::memory_order_release);
    StopWakeListen();
    StopWakeTx();
    wakeTxActive_.store(true, std::memory_order_release);

    std::vector<uint8_t> plain;
    const uint16_t type = ReadBe16(eth + 12);
    if (type >= 0x0600u) {
        plain.insert(plain.end(), kLlcSnap, kLlcSnap + 6);
        plain.push_back(eth[12]);
        plain.push_back(eth[13]);
    }
    plain.insert(plain.end(), eth + 14, eth + len);

    RadioDevice* radio = nullptr;
    uint8_t tuneCh = channelHint ? channelHint : lastKnownChannel_.load(std::memory_order_relaxed);
    if (tuneCh < 36 || tuneCh > 177) tuneCh = 36;

    // Wait for any aborted Scan() to exit radioOpMutex_ before tuning to the wake channel.
    {
        std::lock_guard<std::mutex> opLk(radioOpMutex_);
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (!radio_ || !radio_->IsOpen()) {
                wakeTxActive_.store(false, std::memory_order_release);
                return false;
            }
            radio = radio_;
        }
        radio->SetChannel(tuneCh, 20, 0, /*skipIqk=*/false);
        radio->SetStationMode(eth, eth + 6, false);
        curChannel_.store(tuneCh, std::memory_order_relaxed);
    }

    std::array<uint8_t, 6> da{}, sa{};
    std::array<uint8_t, 16> k{};
    std::memcpy(da.data(), eth, 6);
    std::memcpy(sa.data(), eth + 6, 6);
    std::memcpy(k.data(), key, 16);

    std::vector<uint8_t> first;
    if (!BuildWakeFrame(da.data(), sa.data(), k.data(), plain, 0, first)) {
        wakeTxActive_.store(false, std::memory_order_release);
        return false;
    }
    const bool ok = radio->TxFrame(first.data(), first.size(), RadioTxQueue::Vo, true, false);
    std::printf("[SoftSTA] Sending wake burst on ch=%u to %02x:%02x:%02x:%02x:%02x:%02x (pat=%02x:%02x:%02x:%02x:%02x:%02x type=0x%02x, %zu B -> %zu on air)%s\n",
                tuneCh, da[0], da[1], da[2], da[3], da[4], da[5],
                plain.size() >= 7 ? plain[1] : 0, plain.size() >= 7 ? plain[2] : 0,
                plain.size() >= 7 ? plain[3] : 0, plain.size() >= 7 ? plain[4] : 0,
                plain.size() >= 7 ? plain[5] : 0, plain.size() >= 7 ? plain[6] : 0,
                plain.size() >= 8 ? plain[7] : 0,
                len, first.size(), ok ? "" : ": FAILED");

    wakeTxStop_.store(false, std::memory_order_release);
    wakeTxThread_ = std::thread([this, radio, da, sa, k, plain = std::move(plain)] {
        host::SetThreadName("USB-WiFi-Wake");
        std::vector<uint8_t> frame;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        int consecFail = 0;
        for (int burst = 0; burst < 6 && !wakeTxStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire); burst++) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            for (int i = (burst == 0 ? 1 : 0); i < 320 && !wakeTxStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire); i++) {
                if (std::chrono::steady_clock::now() >= deadline) break;
                std::this_thread::sleep_for(std::chrono::microseconds(400));
                if (!BuildWakeFrame(da.data(), sa.data(), k.data(), plain, i, frame)) break;
                if (radio->TxFrame(frame.data(), frame.size(), RadioTxQueue::Vo, true, false)) {
                    consecFail = 0;
                } else {
                    if (++consecFail >= 8) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            if (consecFail >= 8) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        wakeTxActive_.store(false, std::memory_order_release);
    });
    return ok;
}

void SoftSta::ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16], uint8_t channelHint) {
    wakeListen_.store(false, std::memory_order_release);
    StopWakeTx();
    RadioDevice* radio = nullptr;
    uint8_t tuneCh = channelHint ? channelHint : lastKnownChannel_.load(std::memory_order_relaxed);
    if (tuneCh < 36 || tuneCh > 177) tuneCh = 36;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        scanResults_.clear();
        std::memcpy(wakeKey_, key, 16);
        std::memcpy(wakeOwn_, own, 6);
        std::memcpy(wakeFrom_, from, 6);
        if (radio_ && radio_->IsOpen()) radio = radio_;
    }
    if (radio) {
        radio->SetChannel(tuneCh, 20, 0, /*skipIqk=*/true);
        radio->SetStationMode(from, own, false);
    }
    wakeChannel_.store(tuneCh, std::memory_order_relaxed);
    curChannel_.store(tuneCh, std::memory_order_relaxed);
    wakeHeard_.store(false, std::memory_order_release);
    wakeListen_.store(true, std::memory_order_release);
    std::printf("[SoftSTA] Listening for Wii U wake packet on ch=%u from %02x:%02x:%02x:%02x:%02x:%02x\n",
                tuneCh, from[0], from[1], from[2], from[3], from[4], from[5]);
}

void SoftSta::MaintenanceLoop() {
    host::SetThreadName("USB-WiFi-STA");
    while (running_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        bool fireLinkLost = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (state_ == State::Authorized) {
                const auto now = std::chrono::steady_clock::now();
                const auto sinceRx = std::min(now - lastRxTime_, now - lastBeaconTime_);
                if (sinceRx > std::chrono::seconds(6)) {
                    std::printf("[SoftSTA] Beacon/link timeout from \"%s\"; declaring link lost\n", ssid_.c_str());
                    state_ = State::Idle;
                    scanResults_.erase(std::remove_if(scanResults_.begin(), scanResults_.end(),
                                                      [&](const ScannedNetwork& n) { return n.ssid == ssid_; }),
                                       scanResults_.end());
                    tsfSynced_.store(false, std::memory_order_release);
                    fireLinkLost = true;
                }
            }
        }
        if (fireLinkLost && cb_.onLinkLost) cb_.onLinkLost();
    }
}

} // namespace host::radio
