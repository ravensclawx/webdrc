#pragma once
// Nintendo Wii U 802.11i WPA2-PSK (AES-128-CCMP) cryptographic primitives.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace host::radio::crypto {

// Nintendo Wii U RSN IE (22 bytes, OUI A4:C0:E1, CCMP group/pairwise, PSK AKM)
extern const uint8_t kNintendoRsnIe[22];
extern const uint8_t kNintendoOui[3]; // A4:C0:E1

// Convert 64-hex PMK, 32-byte raw PMK, or ASCII passphrase into a 32-byte PMK.
bool ParsePmk(const std::string& key, const std::string& ssid, uint8_t outPmk[32]);

// Derive 48-byte PTK (16B KCK | 16B KEK | 16B TK) using IEEE 802.11i PRF-384
// followed by Nintendo's 3-byte left rotation (verified from Wii U GamePad Wi-Fi firmware).
void DeriveNintendoPtk(const uint8_t pmk[32],
                       const uint8_t aa[6], const uint8_t spa[6],
                       const uint8_t anonce[32], const uint8_t snonce[32],
                       uint8_t outPtk[48]);

// Standard IEEE 802.11i EAPOL-Key HMAC-SHA1-128 MIC (over EAPOL frame with MIC bytes 81..96 zeroed).
bool ComputeEapolMic(const uint8_t kck[16], const uint8_t* eapol, size_t len, uint8_t outMic[16]);

// RFC 3394 AES-128 Key Wrap / Unwrap (used for M3 Key Data encryption with KEK).
bool AesKeyWrap(const uint8_t kek[16], const uint8_t* plain, size_t plainLen, std::vector<uint8_t>& outWrapped);
bool AesKeyUnwrap(const uint8_t kek[16], const uint8_t* wrapped, size_t wrappedLen, std::vector<uint8_t>& outPlain);

// IEEE 802.11i AES-128-CCMP encryption/decryption (8-byte CCMP header + 8-byte MIC).
// dot11Hdr must be the 24-byte (non-QoS) or 26-byte (QoS) 802.11 header; Protected bit is forced on in outFrame.
bool CcmpEncrypt(const uint8_t key[16], uint8_t keyId, uint64_t pn,
                 const uint8_t* dot11Hdr, size_t hdrLen,
                 const uint8_t* plain, size_t plainLen,
                 std::vector<uint8_t>& outFrame);

bool CcmpDecrypt(const uint8_t key[16],
                 const uint8_t* dot11Frame, size_t frameLen, size_t hdrLen,
                 uint64_t& outPn, std::vector<uint8_t>& outPlain);

} // namespace host::radio::crypto
