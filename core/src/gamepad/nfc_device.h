#pragma once
// Hardware boundary for a physical USB NFC reader placed under the emulated GamePad's BCM20791 NCI chip.
// Supports both NFC-A Type 2 (amiibo / NTAG215) and NFC-F FeliCa (Japanese e-money IC cards: Suica, PASMO, etc.).
#include <cstddef>
#include <cstdint>

namespace gamepad {

enum class NfcTech {
    None,
    NfcA_Type2,   // ISO 14443-3A Type 2 (amiibo / NTAG215)
    NfcF_FeliCa,  // JIS X 6319-4 NFC-F (FeliCa / Suica / PASMO / ICOCA)
};

struct NfcTagInfo {
    NfcTech tech = NfcTech::None;

    // NFC-A (Type 2)
    uint8_t sensRes[2] = { 0x44, 0x00 };
    uint8_t uid[10] = {};
    uint8_t uidLen = 0;
    uint8_t selRes = 0x00;

    // NFC-F (FeliCa)
    uint8_t idm[8] = {};
    uint8_t pmm[8] = {};
    uint16_t systemCode = 0;
    uint8_t bitRate = 0x01; // NCI NFC-F bit rate: 0x01 = 212 kbps, 0x02 = 424 kbps
};

class NfcDevice {
public:
    virtual ~NfcDevice() = default;

    // Notifies the reader whether the GamePad's NCI controller is currently in RF discovery.
    virtual void SetDiscovery(bool active) = 0;

    // Non-blocking check for a physical tag on the reader. Returns true and fills `out` when present.
    virtual bool PollTag(NfcTagInfo& out) = 0;

    // Raw RF frame exchange with the currently activated tag.
    // Returns response length (>= 0) on success, or -1 on timeout/removal/error.
    virtual int Transceive(const uint8_t* tx, size_t txLen, uint8_t* rx, size_t rxMax) = 0;
};

} // namespace gamepad
