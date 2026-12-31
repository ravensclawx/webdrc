// Browser-native USB NFC (Sony PaSoRi RC-S380 over WebUSB) and USB Infrared
// (Irdroid / USB Infrared Toy over Web Serial + SigmaTel STIr4200 over WebUSB) drivers.
#include "gamepad/gamepad.h"
#include "gamepad/ir_device.h"
#include "gamepad/nfc_device.h"
#include "host/platform.h"
#include "host/radio/usb_transport.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace web_usb {
bool SerialOpen(uint32_t locationId, std::string& error);
void SerialClose();
bool SerialWrite(const uint8_t* data, size_t len);
} // namespace web_usb

namespace web_peripherals {

namespace {

constexpr uint16_t kSonyVid = 0x054Cu;
constexpr uint16_t kRcs380Pids[] = { 0x06C1u, 0x06C3u };
constexpr uint16_t kStirVid = 0x066Fu;
constexpr uint16_t kStirPid = 0x4200u;

// ---- Sony PaSoRi RC-S380 / RC-S380/P (NFC-A Type 2 amiibo + NFC-F FeliCa) ----

class WebPasoriNfcDevice final : public gamepad::NfcDevice {
public:
    WebPasoriNfcDevice(std::unique_ptr<host::radio::UsbTransport> usb, uint8_t pipeIn, uint8_t pipeOut)
        : usb_(std::move(usb)), pipeIn_(pipeIn), pipeOut_(pipeOut) {
        InitChip();
        running_.store(true, std::memory_order_release);
        pollThread_ = std::thread([this] { PollLoop(); });
    }

    ~WebPasoriNfcDevice() override {
        running_.store(false, std::memory_order_release);
        if (pollThread_.joinable()) pollThread_.join();
        if (usb_ && usb_->IsOpen()) {
            SwitchRf(false);
            usb_->Close();
        }
    }

    void SetDiscovery(bool active) override {
        discovering_.store(active, std::memory_order_release);
    }

    bool PollTag(gamepad::NfcTagInfo& out) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (!present_ || tag_.tech == gamepad::NfcTech::None) return false;
        out = tag_;
        return true;
    }

    int Transceive(const uint8_t* tx, size_t txLen, uint8_t* rx, size_t rxMax) override {
        if (!tx || txLen == 0 || !rx || rxMax == 0) return -1;
        std::lock_guard<std::mutex> lk(mu_);
        if (!present_) return -1;
        std::vector<uint8_t> resp;
        if (!InCommRf(tx, txLen, 100, resp)) {
            present_ = false;
            tag_ = gamepad::NfcTagInfo{};
            return -1;
        }
        const size_t n = std::min(rxMax, resp.size());
        if (n > 0) std::memcpy(rx, resp.data(), n);
        return int(n);
    }

private:
    bool SendAck() {
        static const uint8_t kAck[] = { 0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00 };
        return usb_->BulkWrite(pipeOut_, kAck, sizeof(kAck), 150) == int(sizeof(kAck));
    }

    bool SendCommand(uint8_t cmd, const uint8_t* payload, size_t payloadLen, std::vector<uint8_t>& out) {
        const uint16_t frameLen = uint16_t(2 + payloadLen);
        const uint8_t lenL = uint8_t(frameLen & 0xFFu);
        const uint8_t lenH = uint8_t((frameLen >> 8) & 0xFFu);
        const uint8_t lcs = uint8_t(-(lenL + lenH));

        uint8_t sum = uint8_t(0xD6u + cmd);
        for (size_t i = 0; i < payloadLen; i++) sum = uint8_t(sum + payload[i]);
        const uint8_t dcs = uint8_t(-sum);

        std::vector<uint8_t> pkt;
        pkt.reserve(12 + payloadLen);
        pkt.insert(pkt.end(), { 0x00, 0x00, 0xFF, 0xFF, 0xFF, lenL, lenH, lcs, 0xD6, cmd });
        if (payloadLen > 0) pkt.insert(pkt.end(), payload, payload + payloadLen);
        pkt.push_back(dcs);
        pkt.push_back(0x00);

        if (usb_->BulkWrite(pipeOut_, pkt.data(), uint32_t(pkt.size()), 250) != int(pkt.size())) return false;

        uint8_t ack[64] = {};
        const int ackLen = usb_->BulkRead(pipeIn_, ack, sizeof(ack), 250);
        if (ackLen < 6) return false;
        if (ack[0] != 0x00 || ack[1] != 0x00 || ack[2] != 0xFF || ack[3] != 0x00 || ack[4] != 0xFF) return false;

        uint8_t rx[512] = {};
        const int rxLen = usb_->BulkRead(pipeIn_, rx, sizeof(rx), 350);
        if (rxLen < 12) return false;
        if (rx[0] != 0x00 || rx[1] != 0x00 || rx[2] != 0xFF || rx[3] != 0xFF || rx[4] != 0xFF) return false;
        const uint16_t rLen = uint16_t(rx[5] | (rx[6] << 8));
        if (rLen < 2 || size_t(8 + rLen + 2) > size_t(rxLen)) return false;
        if (rx[8] != 0xD7 || rx[9] != uint8_t(cmd + 1)) return false;
        out.assign(rx + 10, rx + 8 + rLen);
        return true;
    }

    void InitChip() {
        SendAck();
        std::vector<uint8_t> r;
        const uint8_t mode = 0x01;
        SendCommand(0x2A, &mode, 1, r);
        SwitchRf(false);
    }

    bool SwitchRf(bool on) {
        std::vector<uint8_t> r;
        const uint8_t v = on ? 0x01 : 0x00;
        return SendCommand(0x06, &v, 1, r);
    }

    bool InSetRf(uint8_t txMode, uint8_t txSpeed, uint8_t rxMode, uint8_t rxSpeed) {
        std::vector<uint8_t> r;
        const uint8_t p[] = { txMode, txSpeed, rxMode, rxSpeed };
        return SendCommand(0x00, p, sizeof(p), r);
    }

    bool InSetProtocol(const uint8_t* pairs, size_t len) {
        std::vector<uint8_t> r;
        return SendCommand(0x02, pairs, len, r);
    }

    bool InCommRf(const uint8_t* data, size_t len, uint16_t timeoutMs, std::vector<uint8_t>& out) {
        std::vector<uint8_t> p(2 + len);
        const uint16_t t = uint16_t((timeoutMs + 1) * 10);
        p[0] = uint8_t(t & 0xFFu);
        p[1] = uint8_t((t >> 8) & 0xFFu);
        if (len > 0) std::memcpy(p.data() + 2, data, len);
        std::vector<uint8_t> r;
        if (!SendCommand(0x04, p.data(), p.size(), r) || r.size() < 5) return false;
        if (r[0] != 0 || r[1] != 0 || r[2] != 0 || r[3] != 0) return false;
        out.assign(r.begin() + 5, r.end());
        return true;
    }

    bool PollFeliCaLocked(gamepad::NfcTagInfo& info) {
        if (!InSetRf(0x01, 0x01, 0x0F, 0x01)) return false;
        static const uint8_t kProto[] = {
            0x00, 0x18, 0x01, 0x01, 0x02, 0x01, 0x03, 0x00, 0x04, 0x00, 0x05, 0x00,
            0x06, 0x00, 0x07, 0x08, 0x08, 0x00, 0x09, 0x00, 0x0A, 0x00, 0x0B, 0x00,
            0x0C, 0x00, 0x0E, 0x04, 0x0F, 0x00, 0x10, 0x00, 0x11, 0x00, 0x12, 0x00, 0x13, 0x06
        };
        if (!InSetProtocol(kProto, sizeof(kProto))) return false;
        static const uint8_t kSensfReq[] = { 0x06, 0x00, 0xFF, 0xFF, 0x01, 0x00 };
        std::vector<uint8_t> resp;
        if (!InCommRf(kSensfReq, sizeof(kSensfReq), 30, resp) || resp.size() < 18 || resp[1] != 0x01) {
            return false;
        }
        info = gamepad::NfcTagInfo{};
        info.tech = gamepad::NfcTech::NfcF_FeliCa;
        std::memcpy(info.idm, resp.data() + 2, 8);
        std::memcpy(info.pmm, resp.data() + 10, 8);
        if (resp.size() >= 20) info.systemCode = uint16_t((resp[18] << 8) | resp[19]);
        info.bitRate = 0x01;
        return true;
    }

    bool PollNfcALocked(gamepad::NfcTagInfo& info) {
        if (!InSetRf(0x02, 0x03, 0x0F, 0x03)) return false;
        static const uint8_t kProtoBase[] = {
            0x00, 0x18, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x01, 0x05, 0x00,
            0x06, 0x00, 0x07, 0x07, 0x08, 0x00, 0x09, 0x00, 0x0A, 0x00, 0x0B, 0x00,
            0x0C, 0x00, 0x0E, 0x04, 0x0F, 0x00, 0x10, 0x00, 0x11, 0x00, 0x12, 0x00, 0x13, 0x06
        };
        if (!InSetProtocol(kProtoBase, sizeof(kProtoBase))) return false;
        static const uint8_t kShortFrame[] = { 0x01, 0x00, 0x02, 0x00, 0x03, 0x01, 0x04, 0x01, 0x06, 0x00 };
        InSetProtocol(kShortFrame, sizeof(kShortFrame));

        const uint8_t reqa = 0x26;
        std::vector<uint8_t> atqa;
        if (!InCommRf(&reqa, 1, 20, atqa) || atqa.size() < 2) return false;

        static const uint8_t kAnticollProto[] = { 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x01, 0x06, 0x01 };
        InSetProtocol(kAnticollProto, sizeof(kAnticollProto));
        const uint8_t cl1[] = { 0x93, 0x20 };
        std::vector<uint8_t> uid1;
        if (!InCommRf(cl1, sizeof(cl1), 20, uid1) || uid1.size() < 5) return false;

        static const uint8_t kCrcProto[] = { 0x01, 0x01, 0x02, 0x01, 0x03, 0x00, 0x04, 0x01, 0x06, 0x00 };
        InSetProtocol(kCrcProto, sizeof(kCrcProto));
        uint8_t sel1[7] = { 0x93, 0x70, uid1[0], uid1[1], uid1[2], uid1[3], uid1[4] };
        std::vector<uint8_t> sak1;
        if (!InCommRf(sel1, sizeof(sel1), 20, sak1) || sak1.empty()) return false;

        info = gamepad::NfcTagInfo{};
        info.tech = gamepad::NfcTech::NfcA_Type2;
        info.sensRes[0] = atqa[0];
        info.sensRes[1] = atqa[1];
        if (uid1[0] == 0x88 && (sak1[0] & 0x04)) {
            InSetProtocol(kAnticollProto, sizeof(kAnticollProto));
            const uint8_t cl2[] = { 0x95, 0x20 };
            std::vector<uint8_t> uid2;
            if (!InCommRf(cl2, sizeof(cl2), 20, uid2) || uid2.size() < 5) return false;
            InSetProtocol(kCrcProto, sizeof(kCrcProto));
            uint8_t sel2[7] = { 0x95, 0x70, uid2[0], uid2[1], uid2[2], uid2[3], uid2[4] };
            std::vector<uint8_t> sak2;
            if (!InCommRf(sel2, sizeof(sel2), 20, sak2) || sak2.empty()) return false;
            info.uidLen = 7;
            info.uid[0] = uid1[1]; info.uid[1] = uid1[2]; info.uid[2] = uid1[3];
            std::memcpy(info.uid + 3, uid2.data(), 4);
            info.selRes = sak2[0];
        } else {
            info.uidLen = 4;
            std::memcpy(info.uid, uid1.data(), 4);
            info.selRes = sak1[0];
        }
        return true;
    }

    void PollLoop() {
        host::SetThreadName("NFC-PaSoRi");
        while (running_.load(std::memory_order_acquire)) {
            if (!discovering_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!present_) {
                    gamepad::NfcTagInfo found;
                    if (PollNfcALocked(found) || PollFeliCaLocked(found)) {
                        tag_ = found;
                        present_ = true;
                        std::printf("[NFC-PaSoRi] Tag detected (tech=%d)\n", int(found.tech));
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
        }
    }

    std::unique_ptr<host::radio::UsbTransport> usb_;
    uint8_t pipeIn_ = 0, pipeOut_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<bool> discovering_{false};
    std::thread pollThread_;
    std::mutex mu_;
    bool present_ = false;
    gamepad::NfcTagInfo tag_{};
};

// ---- Irdroid / Dangerous Prototypes USB Infrared Toy (Web Serial) ----

std::vector<uint8_t> EncodeIrToyPulses(const uint8_t* data, uint32_t length, uint32_t carrierHz) {
    std::vector<uint8_t> out;
    if (!data || length == 0) return out;
    const double hz = (carrierHz >= 20000u && carrierHz <= 80000u) ? double(carrierHz) : 38000.0;
    const double bitUs = 1e6 / hz;
    constexpr double kIrToyTickUs = 21.3333333333;

    const size_t totalBits = size_t(length) * 8u;
    size_t bitIdx = 0;
    while (bitIdx < totalBits) {
        const bool b = ((data[bitIdx / 8] >> (7 - (bitIdx % 8))) & 1u) != 0;
        if (b) break;
        bitIdx++;
    }
    if (bitIdx >= totalBits) return out;

    bool cur = true;
    uint32_t run = 0;
    auto emitRun = [&](uint32_t bits) {
        if (bits == 0) return;
        uint32_t ticks = uint32_t(std::lround((double(bits) * bitUs) / kIrToyTickUs));
        if (ticks == 0) ticks = 1;
        if (ticks > 0xFFFEu) ticks = 0xFFFEu;
        out.push_back(uint8_t((ticks >> 8) & 0xFFu));
        out.push_back(uint8_t(ticks & 0xFFu));
    };

    for (; bitIdx < totalBits; bitIdx++) {
        const bool b = ((data[bitIdx / 8] >> (7 - (bitIdx % 8))) & 1u) != 0;
        if (b == cur) run++;
        else { emitRun(run); cur = b; run = 1; }
    }
    if (cur && run > 0) emitRun(run);
    if (!out.empty()) {
        out.push_back(0xFF);
        out.push_back(0xFF);
    }
    return out;
}

class WebIrdroidIrDevice final : public gamepad::IrDevice {
public:
    WebIrdroidIrDevice() {
        const uint8_t reset[5] = { 0, 0, 0, 0, 0 };
        web_usb::SerialWrite(reset, sizeof(reset));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const uint8_t sampling = 'S';
        web_usb::SerialWrite(&sampling, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    ~WebIrdroidIrDevice() override {
        web_usb::SerialClose();
    }

    void Send(const uint8_t* data, uint32_t length, uint32_t baudRate, uint32_t mode) override {
        if (!data || length == 0 || (mode & 3u) != 3u) return;
        auto pulses = EncodeIrToyPulses(data, length, baudRate);
        if (pulses.empty()) return;

        std::lock_guard<std::mutex> lk(mu_);
        const uint32_t hz = (baudRate >= 20000u && baudRate <= 80000u) ? baudRate : 38000u;
        const uint8_t pr2 = uint8_t(std::clamp<int>(int(std::lround(12000000.0 / (4.0 * double(hz)))) - 1, 10, 250));
        const uint8_t setMod[] = { 0x06, pr2, 0x00 };
        web_usb::SerialWrite(setMod, sizeof(setMod));

        const uint8_t txCmd = 0x03;
        web_usb::SerialWrite(&txCmd, 1);
        for (size_t off = 0; off < pulses.size(); ) {
            const size_t chunk = std::min<size_t>(62, pulses.size() - off);
            web_usb::SerialWrite(pulses.data() + off, chunk);
            off += chunk;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    uint32_t Receive(uint8_t*, uint32_t) override { return 0; }

private:
    std::mutex mu_;
};

// ---- SigmaTel STIr4200 USB-IrDA (WebUSB) ----

class WebStir4200IrDevice final : public gamepad::IrDevice {
public:
    WebStir4200IrDevice(std::unique_ptr<host::radio::UsbTransport> usb, uint8_t pipeIn, uint8_t pipeOut)
        : usb_(std::move(usb)), pipeIn_(pipeIn), pipeOut_(pipeOut) {
        SetSirSpeed(9600);
        running_.store(true, std::memory_order_release);
        rxThread_ = std::thread([this] { RxLoop(); });
    }

    ~WebStir4200IrDevice() override {
        running_.store(false, std::memory_order_release);
        if (rxThread_.joinable()) rxThread_.join();
        if (usb_ && usb_->IsOpen()) usb_->Close();
    }

    void Send(const uint8_t* data, uint32_t length, uint32_t baudRate, uint32_t mode) override {
        if (!usb_ || !usb_->IsOpen() || !data || length == 0 || (mode & 3u) == 3u) return;
        std::lock_guard<std::mutex> lk(txMu_);
        if (baudRate > 0 && baudRate != curBaud_) SetSirSpeed(baudRate);
        const uint16_t n = uint16_t(std::min<uint32_t>(length, 4092u));
        std::vector<uint8_t> pkt(4 + n);
        pkt[0] = 0x55; pkt[1] = 0xAA;
        pkt[2] = uint8_t(n & 0xFFu);
        pkt[3] = uint8_t((n >> 8) & 0xFFu);
        std::memcpy(pkt.data() + 4, data, n);
        usb_->BulkWrite(pipeOut_, pkt.data(), uint32_t(pkt.size()), 250);
    }

    uint32_t Receive(uint8_t* dst, uint32_t maxLen) override {
        if (!dst || maxLen == 0) return 0;
        std::lock_guard<std::mutex> lk(rxMu_);
        uint32_t n = 0;
        while (n < maxLen && !rxQ_.empty()) {
            dst[n++] = rxQ_.front();
            rxQ_.pop_front();
        }
        return n;
    }

    void ClearReceive() override {
        std::lock_guard<std::mutex> lk(rxMu_);
        rxQ_.clear();
    }

private:
    void WriteReg(uint8_t reg, uint8_t val) {
        usb_->ControlWrite(0x40, 0x03, val, reg, nullptr, 0, 150);
    }

    void SetSirSpeed(uint32_t baud) {
        uint8_t pdclk = 25;
        if (baud <= 9600) pdclk = 255;
        else if (baud <= 19200) pdclk = 155;
        else if (baud <= 38400) pdclk = 77;
        else if (baud <= 57600) pdclk = 51;
        WriteReg(0x01, 0x09u);
        WriteReg(0x02, pdclk);
        WriteReg(0x03, 0x00u);
        WriteReg(0x04, 0x00u);
        curBaud_ = baud;
    }

    void RxLoop() {
        host::SetThreadName("IR-STIr4200");
        uint8_t buf[2048];
        while (running_.load(std::memory_order_acquire)) {
            const int got = usb_->BulkRead(pipeIn_, buf, sizeof(buf), 80);
            if (got > 0) {
                std::lock_guard<std::mutex> lk(rxMu_);
                for (int i = 0; i < got && rxQ_.size() < 32768; i++) rxQ_.push_back(buf[i]);
            } else if (got < 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

    std::unique_ptr<host::radio::UsbTransport> usb_;
    uint8_t pipeIn_ = 0, pipeOut_ = 0;
    uint32_t curBaud_ = 0;
    std::atomic<bool> running_{false};
    std::thread rxThread_;
    std::mutex txMu_;
    std::mutex rxMu_;
    std::deque<uint8_t> rxQ_;
};

} // namespace

bool OpenPasoriNfc(uint32_t locationId, std::string& outName, std::string& error) {
    const auto devs = host::radio::EnumerateUsbDevices();
    for (const auto& d : devs) {
        if (d.vid != kSonyVid) continue;
        bool matchPid = false;
        for (uint16_t p : kRcs380Pids) if (d.pid == p) matchPid = true;
        if (!matchPid) continue;
        if (locationId != 0 && d.locationId != locationId) continue;

        auto usb = std::make_unique<host::radio::UsbTransport>();
        if (!usb->Open(d.vid, d.pid, d.locationId, error)) return false;
        const uint8_t pIn = usb->FindBulkPipe(true);
        const uint8_t pOut = usb->FindBulkPipe(false);
        if (!pIn || !pOut) {
            error = "Sony PaSoRi missing expected bulk endpoints";
            usb->Close();
            return false;
        }
        outName = (d.pid == 0x06C3u) ? "Sony PaSoRi RC-S380/P" : "Sony PaSoRi RC-S380";
        gamepad::SetNfcDevice(std::make_shared<WebPasoriNfcDevice>(std::move(usb), pIn, pOut));
        std::printf("[NFC-PaSoRi] Opened %s\n", outName.c_str());
        return true;
    }
    error = "No Sony PaSoRi RC-S380 NFC reader detected";
    return false;
}

void CloseNfc() {
    gamepad::SetNfcDevice(nullptr);
}

bool OpenIrAdapter(int backendType, uint32_t locationId, std::string& outName, std::string& error) {
    // backendType: 1 = Irdroid (Web Serial), 2 = STIr4200 (WebUSB)
    if (backendType == 1) {
        if (!web_usb::SerialOpen(locationId, error)) return false;
        outName = "USB Infrared Toy / Irdroid";
        gamepad::SetIrDevice(std::make_shared<WebIrdroidIrDevice>());
        std::printf("[IR-Irdroid] Opened over Web Serial\n");
        return true;
    }
    if (backendType == 2) {
        const auto devs = host::radio::EnumerateUsbDevices();
        for (const auto& d : devs) {
            if (d.vid != kStirVid || d.pid != kStirPid) continue;
            if (locationId != 0 && d.locationId != locationId) continue;
            auto usb = std::make_unique<host::radio::UsbTransport>();
            if (!usb->Open(d.vid, d.pid, d.locationId, error)) return false;
            const uint8_t pIn = usb->FindBulkPipe(true);
            const uint8_t pOut = usb->FindBulkPipe(false);
            if (!pIn || !pOut) {
                error = "SigmaTel STIr4200 missing bulk endpoints";
                usb->Close();
                return false;
            }
            outName = "SigmaTel STIr4200 (IrDA)";
            gamepad::SetIrDevice(std::make_shared<WebStir4200IrDevice>(std::move(usb), pIn, pOut));
            std::printf("[IR-STIr4200] Opened over WebUSB\n");
            return true;
        }
        error = "No SigmaTel STIr4200 IR dongle detected";
        return false;
    }
    error = "Unknown IR backend";
    return false;
}

void CloseIr() {
    gamepad::SetIrDevice(nullptr);
}

} // namespace web_peripherals
