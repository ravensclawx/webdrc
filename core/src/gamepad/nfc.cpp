// See nfc.h.
#include "debug/switches.h"
#include "gamepad/nfc.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace gamepad {

struct Nfc::Impl {
    Services& soc;
    explicit Impl(Services& soc) : soc(soc) {}

    int lg = -1;                     // pad.nfc: log every NCI message
    uint8_t tx[1024] = {};
    int ntx = 0;
    int rd_pos = -1;                 // in a read transfer: bytes given so far (-1: not a read)

    static constexpr int kQueueSize = 16;
    struct Message { uint8_t d[300]; int n; };
    Message q[kQueueSize] = {};
    int qh = 0, qt = 0;

    std::shared_ptr<NfcDevice> device;
    bool discovering = false;
    bool active = false;
    NfcTagInfo activeTag{};
    uint64_t nextPollCycle = 0;

    void Say(const char* dir, const uint8_t* d, int n) {
        if (lg < 0) lg = debug::Value("pad.nfc") != nullptr;
        if (!lg) return;
        std::fprintf(stderr, "[nfc] t=%.3f %s", soc.Now() / 108e6, dir);
        for (int i = 0; i < n && i < 80; i++) std::fprintf(stderr, " %02x", d[i]);
        std::fprintf(stderr, "\n");
    }

    void Put(const uint8_t* d, int n) {
        if ((qt + 1) % kQueueSize == qh || n > int(sizeof q[0].d)) return;
        std::memcpy(q[qt].d, d, size_t(n));
        q[qt].n = n;
        qt = (qt + 1) % kQueueSize;
        Say("chip:", d, n);
    }

    bool InterruptLow() const { return qh != qt; }

    // An NCI packet: type byte 0x10, header (MT|GID, OID, payload len), then payload.
    void Nci(uint8_t b0, uint8_t oid, const uint8_t* p, int n) {
        uint8_t m[300] = { 0x10, b0, oid, uint8_t(n) };
        if (n > 0) std::memcpy(m + 4, p, size_t(n));
        Put(m, n + 4);
    }

    void Activate(const NfcTagInfo& tag) {
        uint8_t p[64] = {};
        int n = 0;
        if (tag.tech == NfcTech::NfcA_Type2 && tag.uidLen > 0 && tag.uidLen <= 10) {
            // NCI 1.0 RF_INTF_ACTIVATED_NTF — Frame RF, Protocol T2T (0x02), NFC_A_PASSIVE_POLL_MODE (0x00)
            p[n++] = 0x01; // RF Discovery ID
            p[n++] = 0x01; // RF Interface: Frame RF
            p[n++] = 0x02; // RF Protocol: T2T (Type 2)
            p[n++] = 0x00; // Activation RF Tech & Mode: NFC_A_PASSIVE_POLL_MODE
            p[n++] = 0xff; // Max Data Packet Payload Size
            p[n++] = 0x01; // Initial Number of Credits
            const uint8_t techLen = uint8_t(2 + 1 + tag.uidLen + 2);
            p[n++] = techLen;
            p[n++] = tag.sensRes[0];
            p[n++] = tag.sensRes[1];
            p[n++] = tag.uidLen;
            std::memcpy(p + n, tag.uid, tag.uidLen);
            n += tag.uidLen;
            p[n++] = 1;    // SEL_RES length
            p[n++] = tag.selRes;
            p[n++] = 0x00; // Data Exchange RF Tech & Mode: NFC_A_PASSIVE_POLL_MODE
            p[n++] = 0x00; // Data Exchange TX Bit Rate: 106 kbps
            p[n++] = 0x00; // Data Exchange RX Bit Rate: 106 kbps
            p[n++] = 0x00; // Activation Parameters Length
        } else if (tag.tech == NfcTech::NfcF_FeliCa) {
            // NCI 1.0 RF_INTF_ACTIVATED_NTF — Frame RF, Protocol T3T (0x03), NFC_F_PASSIVE_POLL_MODE (0x02)
            p[n++] = 0x01; // RF Discovery ID
            p[n++] = 0x01; // RF Interface: Frame RF
            p[n++] = 0x03; // RF Protocol: T3T (Type 3 / FeliCa)
            p[n++] = 0x02; // Activation RF Tech & Mode: NFC_F_PASSIVE_POLL_MODE
            p[n++] = 0xff; // Max Data Packet Payload Size
            p[n++] = 0x01; // Initial Number of Credits
            const bool hasSys = (tag.systemCode != 0);
            const uint8_t sensfLen = hasSys ? 18u : 16u;
            p[n++] = uint8_t(2 + sensfLen); // RF Tech Specific Parameters Length
            p[n++] = tag.bitRate ? tag.bitRate : 0x01; // 0x01 = 212 kbps, 0x02 = 424 kbps
            p[n++] = sensfLen;                         // SENSF_RES Response Length (IDm[8] + PMm[8] [+ RD[2]])
            std::memcpy(p + n, tag.idm, 8);
            n += 8;
            std::memcpy(p + n, tag.pmm, 8);
            n += 8;
            if (hasSys) {
                p[n++] = uint8_t(tag.systemCode >> 8);
                p[n++] = uint8_t(tag.systemCode & 0xffu);
            }
            p[n++] = 0x02; // Data Exchange RF Tech & Mode: NFC_F_PASSIVE_POLL_MODE
            p[n++] = tag.bitRate ? tag.bitRate : 0x01;
            p[n++] = tag.bitRate ? tag.bitRate : 0x01;
            p[n++] = 0x00; // Activation Parameters Length
        } else {
            return;
        }
        Nci(0x61, 0x05, p, n);
        activeTag = tag;
        discovering = false;
        active = true;
    }

    void PollPhysicalReader() {
        if (!discovering || active || !device) return;
        NfcTagInfo tag;
        if (device->PollTag(tag) && tag.tech != NfcTech::None) {
            Activate(tag);
        }
    }

    void Tick() {
        if (!discovering || active || !device) return;
        const uint64_t now = soc.Now();
        if (now < nextPollCycle) return;
        nextPollCycle = now + 2700000ull; // ~25 ms at 108 MHz
        PollPhysicalReader();
    }

    void SetDevice(std::shared_ptr<NfcDevice> next) {
        if (device == next) return;
        if (device && discovering) device->SetDiscovery(false);
        device = std::move(next);
        if (device) device->SetDiscovery(discovering);
        nextPollCycle = 0;
        if (discovering && !active) PollPhysicalReader();
    }

    void Command(const uint8_t* m, int n) {
        Say("firmware:", m, n);
        if (n >= 4 && m[0] == 0x10 && (m[1] & 0xe0) == 0x00) {
            Data(m + 4, n - 4 < m[3] ? n - 4 : m[3]);
            return;
        }
        if (n >= 4 && m[0] == 0x01) {
            // Vendor command in HCI form (opcode low, high, length): "command complete", status 0
            const uint8_t e[] = { 0x04, 0x0e, 0x04, 0x01, m[1], m[2], 0x00 };
            Put(e, sizeof e);
            return;
        }
        if (n < 4 || m[0] != 0x10 || (m[1] & 0xe0) != 0x20) return;
        const uint8_t gid = m[1] & 0x0f, oid = m[2] & 0x3f, rsp = 0x40 | gid;
        static const uint8_t ok[1] = { 0 };
        if (gid == 0 && oid == 0) {
            const uint8_t r[] = { 0x00, 0x10, 0x01 };
            Nci(rsp, oid, r, sizeof r);
            return;
        }
        if (gid == 0 && oid == 1) {
            const uint8_t r[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x02, 0x01,
                                  0x00, 0x00, 0xff, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00 };
            Nci(rsp, oid, r, sizeof r);
            return;
        }
        if (gid == 0 && oid == 2) {
            const uint8_t r[] = { 0x00, 0x00 };
            Nci(rsp, oid, r, sizeof r);
            return;
        }
        if (gid == 1 && oid == 3) {
            // RF_DISCOVER_CMD
            Nci(rsp, oid, ok, 1);
            discovering = true;
            active = false;
            if (device) device->SetDiscovery(true);
            nextPollCycle = 0;
            PollPhysicalReader();
            return;
        }
        if (gid == 1 && oid == 6) {
            // RF_DEACTIVATE_CMD
            const uint8_t t = n > 4 ? m[4] : 0;
            const uint8_t ntf[] = { t, 0x00 };
            Nci(rsp, oid, ok, 1);
            if (active || discovering) Nci(0x61, 0x06, ntf, sizeof ntf);
            active = false;
            discovering = (t == 3); // 3 = Discovery
            if (device) device->SetDiscovery(discovering);
            if (discovering) {
                nextPollCycle = 0;
                PollPhysicalReader();
            }
            return;
        }
        Nci(rsp, oid, ok, 1);
    }

    void Data(const uint8_t* d, int n) {
        static const uint8_t credit[] = { 0x01, 0x00, 0x01 };
        Nci(0x60, 0x06, credit, sizeof credit);

        if (!active || !device || n < 1) {
            const uint8_t e[] = { 0xb2, 0x00 }; // RF timeout
            Nci(0x60, 0x08, e, sizeof e);
            return;
        }
        // ISO 14443-3A HLTA (0x50): silent command with no response
        if (activeTag.tech == NfcTech::NfcA_Type2 && d[0] == 0x50) {
            return;
        }

        uint8_t r[300] = { 0x10, 0x00, 0x00, 0 };
        uint8_t* o = r + 4;
        const int k = device->Transceive(d, size_t(n), o, 250);
        if (k < 0) {
            const uint8_t e[] = { 0xb2, 0x00 }; // RF timeout / tag removed
            Nci(0x60, 0x08, e, sizeof e);
            return;
        }
        o[k] = 0x00; // NCI Frame RF trailing status byte (OK)
        r[3] = uint8_t(k + 1);
        Put(r, k + 5);
    }

    void ChipSelect(bool selected) {
        if (lg < 0) lg = debug::Value("pad.nfc") != nullptr;
        if (selected) { ntx = 0; rd_pos = -1; return; }
        if (ntx >= 4 && ntx <= int(sizeof tx) && tx[0] == 0x01) {
            int n = (tx[2] << 8) | tx[3];
            if (n > ntx - 4) n = ntx - 4;
            Command(tx + 4, n);
        }
        if (rd_pos >= 2 && qh != qt && rd_pos >= 2 + q[qh].n) qh = (qh + 1) % kQueueSize;
    }

    void Send(uint8_t b) {
        if (ntx < int(sizeof tx)) tx[ntx] = b;
        ntx++;
        if (ntx == 2 && tx[0] == 0x02) rd_pos = 0;
    }

    uint8_t Receive() {
        if (rd_pos < 0) return 0;
        const int n = qh != qt ? q[qh].n : 0;
        const int i = rd_pos++;
        if (i == 0) return uint8_t(n >> 8);
        if (i == 1) return uint8_t(n);
        return i - 2 < n ? q[qh].d[i - 2] : 0;
    }
};

Nfc::Nfc(Services& soc) : impl_(new Impl(soc)) {}
Nfc::~Nfc() = default;
void Nfc::Select(bool active) { impl_->ChipSelect(active); }
void Nfc::Send(uint8_t byte) { impl_->Send(byte); }
uint8_t Nfc::Receive() { return impl_->Receive(); }
void Nfc::Tick() { impl_->Tick(); }
bool Nfc::InterruptLow() const { return impl_->InterruptLow(); }
void Nfc::SetDevice(std::shared_ptr<NfcDevice> device) { impl_->SetDevice(std::move(device)); }

} // namespace gamepad
