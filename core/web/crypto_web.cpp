// Zero-dependency pure C++20 implementation of FIPS-197 AES-128 (ECB, CBC, CCM, RFC 3394 Key Wrap),
// FIPS-180-4 SHA-1, RFC 2104 HMAC-SHA1, PBKDF2-HMAC-SHA1, and Nintendo Wii U GamePad WPA2-PSK crypto
// (host/radio/wifi_crypto.h) for WebAssembly.
#include "crypto_web.h"
#include "host/radio/wifi_crypto.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace web_crypto {

namespace {

// ---- FIPS-180-4 SHA-1 ----
struct Sha1Ctx {
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    uint64_t totalBits = 0;
    uint8_t buf[64]{};
    size_t bufLen = 0;

    static inline uint32_t Rol(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }

    void Compress(const uint8_t block[64]) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16)
                 | (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; i++) {
            w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
            uint32_t t = Rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = Rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }

    void Update(const uint8_t* p, size_t n) {
        totalBits += uint64_t(n) * 8;
        while (n > 0) {
            const size_t take = std::min(n, 64 - bufLen);
            std::memcpy(buf + bufLen, p, take);
            bufLen += take; p += take; n -= take;
            if (bufLen == 64) { Compress(buf); bufLen = 0; }
        }
    }

    void Final(uint8_t out[20]) {
        const uint64_t bits = totalBits;
        const uint8_t pad = 0x80;
        Update(&pad, 1);
        static const uint8_t zeros[64]{};
        if (bufLen > 56) Update(zeros, 64 - bufLen);
        Update(zeros, 56 - bufLen);
        uint8_t lenBe[8];
        for (int i = 0; i < 8; i++) lenBe[i] = uint8_t((bits >> (56 - i * 8)) & 0xFFu);
        Update(lenBe, 8);
        for (int i = 0; i < 5; i++) {
            out[i * 4 + 0] = uint8_t((h[i] >> 24) & 0xFFu);
            out[i * 4 + 1] = uint8_t((h[i] >> 16) & 0xFFu);
            out[i * 4 + 2] = uint8_t((h[i] >> 8) & 0xFFu);
            out[i * 4 + 3] = uint8_t(h[i] & 0xFFu);
        }
    }
};

// ---- FIPS-197 AES-128 ----
constexpr uint8_t kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

constexpr uint8_t kInvSbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

constexpr uint8_t kRcon[10] = { 0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36 };

inline uint8_t Xtime(uint8_t x) { return uint8_t((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
inline uint8_t Gmul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        a = Xtime(a);
        b >>= 1;
    }
    return p;
}

void ExpandKey128(const uint8_t key[16], uint8_t rk[176]) {
    std::memcpy(rk, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        std::memcpy(t, rk + (i - 1) * 4, 4);
        if ((i & 3) == 0) {
            uint8_t tmp = t[0];
            t[0] = kSbox[t[1]] ^ kRcon[i / 4 - 1];
            t[1] = kSbox[t[2]];
            t[2] = kSbox[t[3]];
            t[3] = kSbox[tmp];
        }
        for (int j = 0; j < 4; j++) rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
    }
}

void AesEncRk(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[i];
    for (int r = 1; r <= 10; r++) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) t[i] = kSbox[s[i]];
        // ShiftRows
        s[0]=t[0]; s[1]=t[5];  s[2]=t[10]; s[3]=t[15];
        s[4]=t[4]; s[5]=t[9];  s[6]=t[14]; s[7]=t[3];
        s[8]=t[8]; s[9]=t[13]; s[10]=t[2]; s[11]=t[7];
        s[12]=t[12]; s[13]=t[1]; s[14]=t[6]; s[15]=t[11];
        if (r < 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = s[c*4+0], a1 = s[c*4+1], a2 = s[c*4+2], a3 = s[c*4+3];
                uint8_t x = a0 ^ a1 ^ a2 ^ a3;
                s[c*4+0] ^= x ^ Xtime(a0 ^ a1);
                s[c*4+1] ^= x ^ Xtime(a1 ^ a2);
                s[c*4+2] ^= x ^ Xtime(a2 ^ a3);
                s[c*4+3] ^= x ^ Xtime(a3 ^ a0);
            }
        }
        const uint8_t* k = rk + r * 16;
        for (int i = 0; i < 16; i++) s[i] ^= k[i];
    }
    std::memcpy(out, s, 16);
}

void AesDecRk(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[160 + i];
    for (int r = 9; r >= 0; r--) {
        uint8_t t[16];
        // InvShiftRows
        t[0]=s[0]; t[1]=s[13]; t[2]=s[10]; t[3]=s[7];
        t[4]=s[4]; t[5]=s[1];  t[6]=s[14]; t[7]=s[11];
        t[8]=s[8]; t[9]=s[5];  t[10]=s[2]; t[11]=s[15];
        t[12]=s[12]; t[13]=s[9]; t[14]=s[6]; t[15]=s[3];
        for (int i = 0; i < 16; i++) s[i] = kInvSbox[t[i]] ^ rk[r * 16 + i];
        if (r > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = s[c*4+0], a1 = s[c*4+1], a2 = s[c*4+2], a3 = s[c*4+3];
                s[c*4+0] = Gmul(a0,14) ^ Gmul(a1,11) ^ Gmul(a2,13) ^ Gmul(a3,9);
                s[c*4+1] = Gmul(a0,9)  ^ Gmul(a1,14) ^ Gmul(a2,11) ^ Gmul(a3,13);
                s[c*4+2] = Gmul(a0,13) ^ Gmul(a1,9)  ^ Gmul(a2,14) ^ Gmul(a3,11);
                s[c*4+3] = Gmul(a0,11) ^ Gmul(a1,13) ^ Gmul(a2,9)  ^ Gmul(a3,14);
            }
        }
    }
    std::memcpy(out, s, 16);
}

} // namespace

void Sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    Sha1Ctx ctx;
    ctx.Update(data, len);
    ctx.Final(out);
}

void HmacSha1(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t msgLen, uint8_t out[20]) {
    uint8_t k[64]{};
    if (keyLen > 64) { Sha1(key, keyLen, k); }
    else if (keyLen > 0) { std::memcpy(k, key, keyLen); }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36u; opad[i] = k[i] ^ 0x5cu; }
    uint8_t inner[20];
    Sha1Ctx ci; ci.Update(ipad, 64); ci.Update(msg, msgLen); ci.Final(inner);
    Sha1Ctx co; co.Update(opad, 64); co.Update(inner, 20); co.Final(out);
}

void Pbkdf2HmacSha1(const uint8_t* pass, size_t passLen,
                    const uint8_t* salt, size_t saltLen,
                    uint32_t iterations, uint8_t* out, size_t outLen) {
    std::vector<uint8_t> saltBlk(saltLen + 4);
    if (saltLen > 0) std::memcpy(saltBlk.data(), salt, saltLen);
    uint32_t blkIdx = 1;
    size_t pos = 0;
    while (pos < outLen) {
        saltBlk[saltLen + 0] = uint8_t((blkIdx >> 24) & 0xFFu);
        saltBlk[saltLen + 1] = uint8_t((blkIdx >> 16) & 0xFFu);
        saltBlk[saltLen + 2] = uint8_t((blkIdx >> 8) & 0xFFu);
        saltBlk[saltLen + 3] = uint8_t(blkIdx & 0xFFu);
        uint8_t u[20], t[20];
        HmacSha1(pass, passLen, saltBlk.data(), saltBlk.size(), u);
        std::memcpy(t, u, 20);
        for (uint32_t i = 1; i < iterations; i++) {
            HmacSha1(pass, passLen, u, 20, u);
            for (int j = 0; j < 20; j++) t[j] ^= u[j];
        }
        const size_t take = std::min<size_t>(20, outLen - pos);
        std::memcpy(out + pos, t, take);
        pos += take;
        blkIdx++;
    }
}

void Aes128EncryptBlock(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t rk[176];
    ExpandKey128(key, rk);
    AesEncRk(rk, in, out);
}

void Aes128DecryptBlock(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t rk[176];
    ExpandKey128(key, rk);
    AesDecRk(rk, in, out);
}

void Aes128CbcDecrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in, uint8_t* out, size_t len) {
    if (len < 16) return;
    uint8_t rk[176];
    ExpandKey128(key, rk);
    uint8_t prev[16];
    std::memcpy(prev, iv, 16);
    for (size_t off = 0; off + 16 <= len; off += 16) {
        uint8_t cur[16], dec[16];
        std::memcpy(cur, in + off, 16);
        AesDecRk(rk, cur, dec);
        for (int i = 0; i < 16; i++) out[off + i] = dec[i] ^ prev[i];
        std::memcpy(prev, cur, 16);
    }
}

} // namespace web_crypto

// ---- host::radio::crypto (IEEE 802.11i CCMP + Nintendo Wii U WPA2-PSK) ----
namespace host::radio::crypto {

const uint8_t kNintendoRsnIe[22] = {
    0x30, 0x14,
    0x01, 0x00,
    0xA4, 0xC0, 0xE1, 0x04,
    0x01, 0x00,
    0xA4, 0xC0, 0xE1, 0x04,
    0x01, 0x00,
    0xA4, 0xC0, 0xE1, 0x02,
    0x00, 0x00
};

const uint8_t kNintendoOui[3] = { 0xA4, 0xC0, 0xE1 };

namespace {

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void BuildCcmpAadAndNonce(const uint8_t* hdr, size_t hdrLen, uint64_t pn,
                          uint8_t aad[24], size_t& aadLen, uint8_t nonce[13]) {
    const bool isQos = ((hdr[0] & 0x8C) == 0x88) && hdrLen >= 26;
    aad[0] = uint8_t(hdr[0] & 0x8Fu);
    aad[1] = uint8_t((hdr[1] & (isQos ? 0x47u : 0xC7u)) | 0x40u);
    std::memcpy(aad + 2, hdr + 4, 18);
    aad[20] = uint8_t(hdr[22] & 0x0Fu);
    aad[21] = 0x00;
    if (isQos) {
        aad[22] = uint8_t(hdr[24] & 0x0Fu);
        aad[23] = 0x00;
        aadLen = 24;
    } else {
        aadLen = 22;
    }
    nonce[0] = isQos ? uint8_t(hdr[24] & 0x0Fu) : 0x00;
    std::memcpy(nonce + 1, hdr + 10, 6);
    nonce[7]  = uint8_t((pn >> 40) & 0xFFu);
    nonce[8]  = uint8_t((pn >> 32) & 0xFFu);
    nonce[9]  = uint8_t((pn >> 24) & 0xFFu);
    nonce[10] = uint8_t((pn >> 16) & 0xFFu);
    nonce[11] = uint8_t((pn >> 8)  & 0xFFu);
    nonce[12] = uint8_t(pn & 0xFFu);
}

// RFC 3610 AES-128-CCM (M=8, L=2 -> 13-byte nonce, 8-byte tag)
void CcmCbcMac(const uint8_t rk[176], const uint8_t nonce[13],
               const uint8_t* aad, size_t aadLen,
               const uint8_t* plain, size_t plainLen,
               uint8_t outX[16]) {
    uint8_t b0[16]{};
    // Flags = (aadLen>0 ? 64 : 0) | ((M-2)/2 << 3) | (L-1) = 64 | (3<<3) | 1 = 0x59
    b0[0] = uint8_t((aadLen > 0 ? 0x40u : 0x00u) | 0x18u | 0x01u);
    std::memcpy(b0 + 1, nonce, 13);
    b0[14] = uint8_t((plainLen >> 8) & 0xFFu);
    b0[15] = uint8_t(plainLen & 0xFFu);

    uint8_t x[16];
    web_crypto::Aes128EncryptBlock(rk, b0, x); // note: we pass raw key[16]

    if (aadLen > 0) {
        // 2-byte big-endian length + aad bytes padded with zeros to 16-byte blocks
        uint8_t blk[32]{};
        blk[0] = uint8_t((aadLen >> 8) & 0xFFu);
        blk[1] = uint8_t(aadLen & 0xFFu);
        std::memcpy(blk + 2, aad, std::min<size_t>(aadLen, 30));
        const size_t total = ((2 + aadLen + 15) / 16) * 16;
        for (size_t off = 0; off < total; off += 16) {
            for (int i = 0; i < 16; i++) x[i] ^= blk[off + i];
            web_crypto::Aes128EncryptBlock(rk, x, x);
        }
    }
    for (size_t off = 0; off < plainLen; off += 16) {
        const size_t take = std::min<size_t>(16, plainLen - off);
        for (size_t i = 0; i < take; i++) x[i] ^= plain[off + i];
        web_crypto::Aes128EncryptBlock(rk, x, x);
    }
    std::memcpy(outX, x, 16);
}

void CcmCtrCrypt(const uint8_t key[16], const uint8_t nonce[13],
                 const uint8_t* in, uint8_t* out, size_t len, uint8_t s0[16]) {
    uint8_t ctr[16]{};
    ctr[0] = 0x01; // L - 1 = 1
    std::memcpy(ctr + 1, nonce, 13);
    ctr[14] = 0; ctr[15] = 0;
    web_crypto::Aes128EncryptBlock(key, ctr, s0);

    uint16_t idx = 1;
    for (size_t off = 0; off < len; off += 16, idx++) {
        ctr[14] = uint8_t((idx >> 8) & 0xFFu);
        ctr[15] = uint8_t(idx & 0xFFu);
        uint8_t ks[16];
        web_crypto::Aes128EncryptBlock(key, ctr, ks);
        const size_t take = std::min<size_t>(16, len - off);
        for (size_t i = 0; i < take; i++) out[off + i] = in[off + i] ^ ks[i];
    }
}

} // namespace

bool ParsePmk(const std::string& key, const std::string& ssid, uint8_t outPmk[32]) {
    if (key.empty()) return false;
    if (key.size() == 64) {
        bool allHex = true;
        for (char c : key) if (HexVal(c) < 0) { allHex = false; break; }
        if (allHex) {
            for (int i = 0; i < 32; i++)
                outPmk[i] = uint8_t((HexVal(key[i * 2]) << 4) | HexVal(key[i * 2 + 1]));
            return true;
        }
    }
    if (key.size() == 32) {
        bool anyNonPrint = false;
        for (unsigned char c : key) if (c < 0x20 || c > 0x7E) { anyNonPrint = true; break; }
        if (anyNonPrint) {
            std::memcpy(outPmk, key.data(), 32);
            return true;
        }
    }
    web_crypto::Pbkdf2HmacSha1(
        reinterpret_cast<const uint8_t*>(key.data()), key.size(),
        reinterpret_cast<const uint8_t*>(ssid.data()), ssid.size(),
        4096, outPmk, 32);
    return true;
}

void DeriveNintendoPtk(const uint8_t pmk[32],
                       const uint8_t aa[6], const uint8_t spa[6],
                       const uint8_t anonce[32], const uint8_t snonce[32],
                       uint8_t outPtk[48]) {
    static const char kLabel[] = "Pairwise key expansion";
    constexpr size_t kLabelLen = sizeof(kLabel) - 1;
    uint8_t msg[kLabelLen + 1 + 76 + 1];
    size_t pos = 0;
    std::memcpy(msg + pos, kLabel, kLabelLen); pos += kLabelLen;
    msg[pos++] = 0x00;
    if (std::memcmp(aa, spa, 6) < 0) {
        std::memcpy(msg + pos, aa, 6); pos += 6;
        std::memcpy(msg + pos, spa, 6); pos += 6;
    } else {
        std::memcpy(msg + pos, spa, 6); pos += 6;
        std::memcpy(msg + pos, aa, 6); pos += 6;
    }
    if (std::memcmp(anonce, snonce, 32) < 0) {
        std::memcpy(msg + pos, anonce, 32); pos += 32;
        std::memcpy(msg + pos, snonce, 32); pos += 32;
    } else {
        std::memcpy(msg + pos, snonce, 32); pos += 32;
        std::memcpy(msg + pos, anonce, 32); pos += 32;
    }
    uint8_t raw[60];
    for (uint8_t ctr = 0; ctr < 3; ctr++) {
        msg[pos] = ctr;
        web_crypto::HmacSha1(pmk, 32, msg, pos + 1, raw + ctr * 20);
    }
    // Nintendo Wii U GamePad 3-byte left PTK rotation
    std::memcpy(outPtk, raw + 3, 45);
    std::memcpy(outPtk + 45, raw, 3);
}

bool ComputeEapolMic(const uint8_t kck[16], const uint8_t* eapol, size_t len, uint8_t outMic[16]) {
    if (len < 99) return false;
    std::vector<uint8_t> tmp(eapol, eapol + len);
    std::memset(tmp.data() + 81, 0, 16);
    uint8_t full[20];
    web_crypto::HmacSha1(kck, 16, tmp.data(), tmp.size(), full);
    std::memcpy(outMic, full, 16);
    return true;
}

// RFC 3394 AES-128 Key Wrap
bool AesKeyWrap(const uint8_t kek[16], const uint8_t* plain, size_t plainLen, std::vector<uint8_t>& outWrapped) {
    if (plainLen < 16 || (plainLen % 8) != 0) return false;
    const size_t n = plainLen / 8;
    outWrapped.resize(plainLen + 8);
    uint8_t a[8];
    std::memset(a, 0xA6, 8);
    std::memcpy(outWrapped.data() + 8, plain, plainLen);
    for (uint64_t j = 0; j < 6; j++) {
        for (size_t i = 1; i <= n; i++) {
            uint8_t in[16], b[16];
            std::memcpy(in, a, 8);
            std::memcpy(in + 8, outWrapped.data() + i * 8, 8);
            web_crypto::Aes128EncryptBlock(kek, in, b);
            const uint64_t t = n * j + i;
            for (int k = 0; k < 8; k++) a[k] = b[k] ^ uint8_t((t >> (56 - k * 8)) & 0xFFu);
            std::memcpy(outWrapped.data() + i * 8, b + 8, 8);
        }
    }
    std::memcpy(outWrapped.data(), a, 8);
    return true;
}

bool AesKeyUnwrap(const uint8_t kek[16], const uint8_t* wrapped, size_t wrappedLen, std::vector<uint8_t>& outPlain) {
    if (wrappedLen < 24 || (wrappedLen % 8) != 0) return false;
    const size_t n = (wrappedLen / 8) - 1;
    uint8_t a[8];
    std::memcpy(a, wrapped, 8);
    outPlain.assign(wrapped + 8, wrapped + wrappedLen);
    for (int j = 5; j >= 0; j--) {
        for (size_t i = n; i >= 1; i--) {
            const uint64_t t = n * uint64_t(j) + i;
            uint8_t in[16], b[16];
            for (int k = 0; k < 8; k++) in[k] = a[k] ^ uint8_t((t >> (56 - k * 8)) & 0xFFu);
            std::memcpy(in + 8, outPlain.data() + (i - 1) * 8, 8);
            web_crypto::Aes128DecryptBlock(kek, in, b);
            std::memcpy(a, b, 8);
            std::memcpy(outPlain.data() + (i - 1) * 8, b + 8, 8);
        }
    }
    for (int k = 0; k < 8; k++) if (a[k] != 0xA6u) return false;
    return true;
}

bool CcmpEncrypt(const uint8_t key[16], uint8_t keyId, uint64_t pn,
                 const uint8_t* dot11Hdr, size_t hdrLen,
                 const uint8_t* plain, size_t plainLen,
                 std::vector<uint8_t>& outFrame) {
    if (hdrLen < 24) return false;
    uint8_t aad[24]; size_t aadLen = 0; uint8_t nonce[13];
    BuildCcmpAadAndNonce(dot11Hdr, hdrLen, pn, aad, aadLen, nonce);

    outFrame.resize(hdrLen + 8 + plainLen + 8);
    std::memcpy(outFrame.data(), dot11Hdr, hdrLen);
    outFrame[1] |= 0x40u;
    uint8_t* ccmp = outFrame.data() + hdrLen;
    ccmp[0] = uint8_t(pn & 0xFFu);
    ccmp[1] = uint8_t((pn >> 8) & 0xFFu);
    ccmp[2] = 0x00;
    ccmp[3] = uint8_t(0x20u | ((keyId & 0x03u) << 6));
    ccmp[4] = uint8_t((pn >> 16) & 0xFFu);
    ccmp[5] = uint8_t((pn >> 24) & 0xFFu);
    ccmp[6] = uint8_t((pn >> 32) & 0xFFu);
    ccmp[7] = uint8_t((pn >> 40) & 0xFFu);

    uint8_t mac[16], s0[16];
    CcmCbcMac(key, nonce, aad, aadLen, plain, plainLen, mac);
    CcmCtrCrypt(key, nonce, plain, ccmp + 8, plainLen, s0);
    for (int i = 0; i < 8; i++) ccmp[8 + plainLen + i] = mac[i] ^ s0[i];
    return true;
}

bool CcmpDecrypt(const uint8_t key[16],
                 const uint8_t* dot11Frame, size_t frameLen, size_t hdrLen,
                 uint64_t& outPn, std::vector<uint8_t>& outPlain) {
    if (hdrLen < 24 || frameLen < hdrLen + 16) return false;
    const uint8_t* ccmp = dot11Frame + hdrLen;
    if ((ccmp[3] & 0x20u) == 0) return false;

    outPn = uint64_t(ccmp[0]) | (uint64_t(ccmp[1]) << 8)
          | (uint64_t(ccmp[4]) << 16) | (uint64_t(ccmp[5]) << 24)
          | (uint64_t(ccmp[6]) << 32) | (uint64_t(ccmp[7]) << 40);

    const size_t cipherLen = frameLen - hdrLen - 16;
    const uint8_t* cipher = ccmp + 8;
    const uint8_t* tag = cipher + cipherLen;

    uint8_t aad[24]; size_t aadLen = 0; uint8_t nonce[13];
    BuildCcmpAadAndNonce(dot11Frame, hdrLen, outPn, aad, aadLen, nonce);

    outPlain.resize(cipherLen);
    uint8_t s0[16], mac[16];
    CcmCtrCrypt(key, nonce, cipher, outPlain.data(), cipherLen, s0);
    CcmCbcMac(key, nonce, aad, aadLen, outPlain.data(), cipherLen, mac);
    uint8_t diff = 0;
    for (int i = 0; i < 8; i++) diff |= (mac[i] ^ s0[i] ^ tag[i]);
    return diff == 0;
}

} // namespace host::radio::crypto
