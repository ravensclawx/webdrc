#include "provision/tvcode_builder.h"
#include "provision/tvcode_catalog.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace provision {

namespace {

// Wii U GamePad TV Remote key indices (0..60, verified from LVC_ 0x5ee70..0x5f190)
enum TvKey : int {
    kKeyPower  = 0x00,
    kKeyChUp   = 0x01,
    kKeyChDn   = 0x02,
    kKeyVolUp  = 0x03,
    kKeyVolDn  = 0x04,
    kKeyMute   = 0x05,
    kKeyPrevCh = 0x06,
    kKey0      = 0x0A,
    kKey1      = 0x0B,
    kKey2      = 0x0C,
    kKey3      = 0x0D,
    kKey4      = 0x0E,
    kKey5      = 0x0F,
    kKey6      = 0x10,
    kKey7      = 0x11,
    kKey8      = 0x12,
    kKey9      = 0x13,
    kKeyInput  = 0x34,
    kKeyMenu   = 0x35,
    kKeyBack   = 0x36,
    kKeyGuide  = 0x37,
    kKeyUp     = 0x38,
    kKeyDown   = 0x39,
    kKeyLeft   = 0x3A,
    kKeyRight  = 0x3B,
    kKeyOk     = 0x3C,
};

constexpr int kNumKeys = 61; // 0x3D

class BitWriter {
public:
    void Put(uint32_t val, int nbits) {
        for (int i = nbits - 1; i >= 0; i--) {
            bits_.push_back(uint8_t((val >> i) & 1u));
        }
    }

    std::vector<uint8_t> Finish() const {
        const size_t nbytes = (bits_.size() + 7) / 8;
        std::vector<uint8_t> out(nbytes, 0);
        for (size_t i = 0; i < bits_.size(); i++) {
            if (bits_[i]) out[i / 8] |= uint8_t(0x80u >> (i & 7));
        }
        return out;
    }

private:
    std::vector<uint8_t> bits_;
};

int BitLen(uint32_t maxIndex) {
    if (maxIndex <= 1) return 1;
    int bits = 0;
    while (maxIndex > 0) {
        bits++;
        maxIndex >>= 1;
    }
    return bits;
}

void AppendBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(uint8_t((v >> 8) & 0xFFu));
    out.push_back(uint8_t(v & 0xFFu));
}

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t((v >> 24) & 0xFFu));
    out.push_back(uint8_t((v >> 16) & 0xFFu));
    out.push_back(uint8_t((v >> 8) & 0xFFu));
    out.push_back(uint8_t(v & 0xFFu));
}

struct DeviceBlob {
    std::vector<uint8_t> timing;
    std::vector<uint8_t> keymap;
};

struct KeyBinding {
    int key;
    uint32_t cmd;
};

// Generic helper that packs a carrier frequency, timing table, burst dictionary, sequences,
// and key->(onceSeq, repeatSeq) map into LVC_'s exact TVcode v3 format.
DeviceBlob PackTvCodeDevice(uint32_t carrierHz,
                            int repeatDelayTens,
                            const std::vector<uint32_t>& longTimingsUs,
                            const std::vector<uint32_t>& shortTimingsUs,
                            const std::vector<std::vector<uint32_t>>& bursts,
                            const std::vector<std::vector<uint32_t>>& seqs,
                            const std::map<int, std::pair<int, int>>& keySeqs) {
    const uint32_t N = uint32_t(longTimingsUs.size() + shortTimingsUs.size());
    const uint32_t L = uint32_t(longTimingsUs.size());
    const int tBits = BitLen(N - 1);

    const uint32_t B = uint32_t(bursts.size());
    const int bBits = BitLen(B - 1);
    uint32_t maxBurstLen = 1;
    for (const auto& b : bursts) maxBurstLen = std::max(maxBurstLen, uint32_t(b.size()));
    const int bLenBits = std::clamp(BitLen(maxBurstLen - 1), 3, 6);

    const uint32_t S = uint32_t(seqs.size());
    const int sBits = BitLen(S - 1);
    uint32_t maxSeqLen = 1;
    for (const auto& s : seqs) maxSeqLen = std::max(maxSeqLen, uint32_t(s.size()));
    const int sLenBits = std::clamp(BitLen(maxSeqLen - 1), 3, 10);

    // Carrier period parameter in 10 ns units: freqHz = 100,000,000 / carrierParam
    const uint32_t carrierParam = std::clamp<uint32_t>(uint32_t(std::lround(100000000.0 / double(carrierHz))), 1000, 4095);

    BitWriter tb;
    tb.Put(0, 4);                                       // version = 0
    tb.Put(0, 4);                                       // mode = 0 (standard timing)
    tb.Put(carrierParam, 12);
    tb.Put(uint32_t(std::clamp(repeatDelayTens, 1, 15)), 4);
    tb.Put(N - 1, 6);
    tb.Put(L, 4);
    for (uint32_t us : longTimingsUs)  tb.Put(std::min<uint32_t>(0xFFFFu, uint32_t(std::lround(us / 8.0))), 16);
    for (uint32_t us : shortTimingsUs) tb.Put(std::min<uint32_t>(0x0FFFu, uint32_t(std::lround(us / 4.0))), 12);

    tb.Put(B - 1, 6);
    tb.Put(uint32_t(bLenBits - 3), 2);
    for (const auto& b : bursts) tb.Put(uint32_t(b.size() - 1), bLenBits);
    for (const auto& b : bursts) {
        for (uint32_t ti : b) tb.Put(ti, tBits);
    }

    tb.Put(S - 1, 10);
    tb.Put(uint32_t(sLenBits - 3), 3);
    for (const auto& s : seqs) tb.Put(uint32_t(s.size() - 1), sLenBits);
    for (const auto& s : seqs) {
        for (uint32_t bi : s) tb.Put(bi, bBits);
    }

    BitWriter kb;
    kb.Put(uint32_t(sBits), 4);
    kb.Put(0, 4); // 1 toggle state
    for (int k = 0; k < kNumKeys; k++) {
        auto it = keySeqs.find(k);
        if (it == keySeqs.end()) {
            kb.Put(0, 3);
        } else if (it->second.second >= 0) {
            kb.Put(0b110, 3); // once + repeat
            kb.Put(uint32_t(it->second.first), sBits);
            kb.Put(uint32_t(it->second.second), sBits);
        } else {
            kb.Put(0b100, 3); // once only
            kb.Put(uint32_t(it->second.first), sBits);
        }
    }

    return { tb.Finish(), kb.Finish() };
}

// Helper for bi-phase Manchester protocols (RC5 / RC6): converts a sequence of half-bit levels
// (1 = mark, 0 = space; leading zeros stripped) into alternating (markT, spaceT) tick pairs.
std::vector<std::pair<uint32_t, uint32_t>> LevelsToTickPairs(const std::vector<uint8_t>& levels) {
    std::vector<uint32_t> runs;
    size_t i = 0;
    while (i < levels.size() && levels[i] == 0) i++;
    while (i < levels.size()) {
        const uint8_t cur = levels[i];
        uint32_t count = 0;
        while (i < levels.size() && levels[i] == cur) {
            count++;
            i++;
        }
        runs.push_back(count);
    }
    if (runs.size() % 2 == 1) runs.push_back(0); // trailing mark ends with inter-frame gap
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    pairs.reserve(runs.size() / 2);
    for (size_t k = 0; k + 1 < runs.size(); k += 2) {
        pairs.emplace_back(runs[k], runs[k + 1]);
    }
    return pairs;
}

// 1. Standard 38 kHz NEC1 (8-bit address + ~address, or 16-bit extended address)
DeviceBlob BuildNecDevice(uint16_t addr, bool extendedAddr, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 40000, 96000 };
    const std::vector<uint32_t> shortUs = { 9000, 4500, 560, 1690, 2250 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 2, 3 },          // 0: Leader (9000, 4500)
        { 4, 4 },          // 1: Bit 0  (560, 560)
        { 4, 5 },          // 2: Bit 1  (560, 1690)
        { 4, 0 },          // 3: Stop + 40 ms gap
        { 2, 6, 4, 1 },    // 4: NEC1 repeat frame
    };

    std::vector<std::vector<uint32_t>> seqs;
    seqs.push_back({ 4 }); // seq 0 = repeat
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    const uint32_t loAddr = extendedAddr ? (addr & 0xFFFFu) : ((addr & 0xFFu) | (((~addr) & 0xFFu) << 8));
    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t cmd8 = kb.cmd & 0xFFu;
            const uint32_t word = loAddr | (cmd8 << 16) | (((~cmd8) & 0xFFu) << 24);
            std::vector<uint32_t> sq;
            sq.reserve(34);
            sq.push_back(0);
            for (int b = 0; b < 32; b++) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, 0 };
    }
    return PackTvCodeDevice(38000, 10, longUs, shortUs, bursts, seqs, keySeqs);
}

// 2. Samsung32 (38 kHz, 4500/4500 leader, addr, addr, cmd, ~cmd)
DeviceBlob BuildSamsung32Device(uint8_t addr, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 46000 };
    const std::vector<uint32_t> shortUs = { 4500, 560, 1690 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 1 }, // 0: Leader (4500, 4500)
        { 2, 2 }, // 1: Bit 0  (560, 560)
        { 2, 3 }, // 2: Bit 1  (560, 1690)
        { 2, 0 }, // 3: Stop + 46 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t cmd8 = kb.cmd & 0xFFu;
            const uint32_t word = uint32_t(addr) | (uint32_t(addr) << 8) | (cmd8 << 16) | (((~cmd8) & 0xFFu) << 24);
            std::vector<uint32_t> sq;
            sq.reserve(34);
            sq.push_back(0);
            for (int b = 0; b < 32; b++) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(38000, 10, longUs, shortUs, bursts, seqs, keySeqs);
}

// 3. Sony SIRC-12 and SIRC-20 (40 kHz, 2400/600 leader, LSB-first)
DeviceBlob BuildSonySircDevice(uint8_t addr5, int extBits, uint8_t extAddr, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 25000 };
    const std::vector<uint32_t> shortUs = { 2400, 1200, 600 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 3 }, // 0: Leader (2400, 600)
        { 3, 3 }, // 1: Bit 0  (600, 600)
        { 2, 3 }, // 2: Bit 1  (1200, 600)
        { 3, 0 }, // 3: Last bit 0 + 25 ms gap
        { 2, 0 }, // 4: Last bit 1 + 25 ms gap
    };
    const int totalBits = 12 + extBits;
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t word = (kb.cmd & 0x7Fu) | ((uint32_t(addr5) & 0x1Fu) << 7) | (uint32_t(extAddr) << 12);
            std::vector<uint32_t> sq;
            sq.reserve(size_t(totalBits + 1));
            sq.push_back(0);
            for (int b = 0; b < totalBits - 1; b++) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(((word >> (totalBits - 1)) & 1u) ? 4u : 3u);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(40000, 5, longUs, shortUs, bursts, seqs, keySeqs);
}

// 4. Panasonic / Fujitsu Kaseikyo-48 (36.7 kHz, 3500/1750 leader, 6 bytes LSB-first)
DeviceBlob BuildKaseikyoDevice(uint8_t mfg0, uint8_t mfg1, uint8_t dev, uint8_t sub,
                               const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 74000 };
    const std::vector<uint32_t> shortUs = { 3500, 1750, 432, 1300 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 2 }, // 0: Leader (3500, 1750)
        { 3, 3 }, // 1: Bit 0  (432, 432)
        { 3, 4 }, // 2: Bit 1  (432, 1300)
        { 3, 0 }, // 3: Stop + 74 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint8_t cmd8 = uint8_t(kb.cmd & 0xFFu);
            const uint8_t chk = uint8_t(dev ^ sub ^ cmd8);
            const uint8_t bytes[6] = { mfg0, mfg1, dev, sub, cmd8, chk };
            std::vector<uint32_t> sq;
            sq.reserve(50);
            sq.push_back(0);
            for (int bi = 0; bi < 6; bi++) {
                for (int bit = 0; bit < 8; bit++) {
                    sq.push_back(((bytes[bi] >> bit) & 1u) ? 2u : 1u);
                }
            }
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(36700, 13, longUs, shortUs, bursts, seqs, keySeqs);
}

// 5. Philips RC5 (36 kHz Manchester bi-phase, 889 us half-bit, 14-bit MSB-first)
DeviceBlob BuildRc5Device(uint8_t addr5, const std::vector<KeyBinding>& keys) {
    // Long [0]=89000; Short [1]=889 (1T), [2]=1778 (2T)
    const std::vector<uint32_t> longUs  = { 89000 };
    const std::vector<uint32_t> shortUs = { 889, 1778 };
    std::vector<std::vector<uint32_t>> bursts;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> burstIdx;
    auto getBurst = [&](uint32_t mT, uint32_t sT) -> uint32_t {
        const uint32_t mi = (mT == 1) ? 1u : 2u;
        const uint32_t si = (sT == 0) ? 0u : ((sT == 1) ? 1u : 2u);
        auto it = burstIdx.find({ mi, si });
        if (it != burstIdx.end()) return it->second;
        const uint32_t idx = uint32_t(bursts.size());
        bursts.push_back({ mi, si });
        burstIdx[{ mi, si }] = idx;
        return idx;
    };

    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t fieldBit = (kb.cmd & 0x40u) ? 0u : 1u;
            const uint32_t frame = (1u << 13) | (fieldBit << 12) | (0u << 11) |
                                   ((uint32_t(addr5) & 0x1Fu) << 6) | (kb.cmd & 0x3Fu);
            std::vector<uint8_t> levels;
            levels.reserve(28);
            for (int b = 13; b >= 0; b--) {
                if ((frame >> b) & 1u) { levels.push_back(0); levels.push_back(1); }
                else                   { levels.push_back(1); levels.push_back(0); }
            }
            const auto pairs = LevelsToTickPairs(levels);
            std::vector<uint32_t> sq;
            sq.reserve(pairs.size());
            for (size_t pi = 0; pi < pairs.size(); pi++) {
                const uint32_t sT = (pi + 1 == pairs.size()) ? 0u : pairs[pi].second;
                sq.push_back(getBurst(pairs[pi].first, sT));
            }
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(36000, 11, longUs, shortUs, bursts, seqs, keySeqs);
}

// 6. Philips RC6 (Mode 0 16-bit TV/DVD, or Mode 6A 32-bit MCE/Sky; 36 kHz, 444 us unit)
DeviceBlob BuildRc6Device(uint8_t mode3, uint32_t prefixBits, int prefixLen, int cmdBits,
                          const std::vector<KeyBinding>& keys) {
    // Long [0]=80000; Short [1]=444 (1T), [2]=889 (2T), [3]=1333 (3T), [4]=2666 (6T)
    const std::vector<uint32_t> longUs  = { 80000 };
    const std::vector<uint32_t> shortUs = { 444, 889, 1333, 2666 };
    auto tickToIdx = [](uint32_t t) -> uint32_t {
        if (t == 0) return 0u;
        if (t == 1) return 1u;
        if (t == 2) return 2u;
        if (t == 3) return 3u;
        return 4u; // 6T leader mark
    };
    std::vector<std::vector<uint32_t>> bursts;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> burstIdx;
    auto getBurst = [&](uint32_t mT, uint32_t sT) -> uint32_t {
        const uint32_t mi = tickToIdx(mT);
        const uint32_t si = tickToIdx(sT);
        auto it = burstIdx.find({ mi, si });
        if (it != burstIdx.end()) return it->second;
        const uint32_t idx = uint32_t(bursts.size());
        bursts.push_back({ mi, si });
        burstIdx[{ mi, si }] = idx;
        return idx;
    };

    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    auto pushRc6Bit = [](std::vector<uint8_t>& lv, bool bit, int w) {
        for (int i = 0; i < w; i++) lv.push_back(bit ? 1 : 0);
        for (int i = 0; i < w; i++) lv.push_back(bit ? 0 : 1);
    };

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            std::vector<uint8_t> lv;
            // Leader: 6T mark, 2T space
            for (int i = 0; i < 6; i++) lv.push_back(1);
            for (int i = 0; i < 2; i++) lv.push_back(0);
            // Start bit (1), 3 mode bits, double-width trailer bit (0)
            pushRc6Bit(lv, true, 1);
            for (int b = 2; b >= 0; b--) pushRc6Bit(lv, ((mode3 >> b) & 1u) != 0, 1);
            pushRc6Bit(lv, false, 2);
            // Prefix (addr or OEM header) + command MSB-first
            for (int b = prefixLen - 1; b >= 0; b--) pushRc6Bit(lv, ((prefixBits >> b) & 1u) != 0, 1);
            for (int b = cmdBits - 1; b >= 0; b--) pushRc6Bit(lv, ((kb.cmd >> b) & 1u) != 0, 1);

            const auto pairs = LevelsToTickPairs(lv);
            std::vector<uint32_t> sq;
            sq.reserve(pairs.size());
            for (size_t pi = 0; pi < pairs.size(); pi++) {
                const uint32_t sT = (pi + 1 == pairs.size()) ? 0u : pairs[pi].second;
                sq.push_back(getBurst(pairs[pi].first, sT));
            }
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(36000, 11, longUs, shortUs, bursts, seqs, keySeqs);
}

// 7. Sharp 15-bit (38 kHz, 320 us mark, 680/1680 us space, paired normal + inverted frame)
DeviceBlob BuildSharp15Device(uint8_t addr5, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 43000 };
    const std::vector<uint32_t> shortUs = { 320, 680, 1680 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 2 }, // 0: Bit 0 (320, 680)
        { 1, 3 }, // 1: Bit 1 (320, 1680)
        { 1, 0 }, // 2: Stop + 43 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t c8 = kb.cmd & 0xFFu;
            const uint32_t f1 = (addr5 & 0x1Fu) | (c8 << 5) | (1u << 13) | (0u << 14);
            const uint32_t f2 = (addr5 & 0x1Fu) | (((~c8) & 0xFFu) << 5) | (0u << 13) | (1u << 14);
            std::vector<uint32_t> sq;
            sq.reserve(32);
            for (int b = 0; b < 15; b++) sq.push_back(((f1 >> b) & 1u) ? 1u : 0u);
            sq.push_back(2);
            for (int b = 0; b < 15; b++) sq.push_back(((f2 >> b) & 1u) ? 1u : 0u);
            sq.push_back(2);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(38000, 9, longUs, shortUs, bursts, seqs, keySeqs);
}

// 8. JVC 16-bit (38 kHz, 8400/4200 leader on first frame only, 526 us mark, 526/1578 space)
DeviceBlob BuildJvc16Device(uint8_t addr8, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 25000 };
    const std::vector<uint32_t> shortUs = { 8400, 4200, 526, 1578 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 2 }, // 0: Leader (8400, 4200)
        { 3, 3 }, // 1: Bit 0  (526, 526)
        { 3, 4 }, // 2: Bit 1  (526, 1578)
        { 3, 0 }, // 3: Stop + 25 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, std::pair<int, int>> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        std::pair<int, int> pairIdx;
        if (it != cmdSeq.end()) {
            pairIdx = it->second;
        } else {
            const uint32_t word = uint32_t(addr8) | ((kb.cmd & 0xFFu) << 8);
            std::vector<uint32_t> onceSq, repSq;
            onceSq.reserve(18);
            repSq.reserve(17);
            onceSq.push_back(0);
            for (int b = 0; b < 16; b++) {
                const uint32_t bi = ((word >> b) & 1u) ? 2u : 1u;
                onceSq.push_back(bi);
                repSq.push_back(bi);
            }
            onceSq.push_back(3);
            repSq.push_back(3);
            const int iOnce = int(seqs.size());
            seqs.push_back(std::move(onceSq));
            const int iRep = int(seqs.size());
            seqs.push_back(std::move(repSq));
            pairIdx = { iOnce, iRep };
            cmdSeq[kb.cmd] = pairIdx;
        }
        keySeqs[kb.key] = pairIdx;
    }
    return PackTvCodeDevice(38000, 5, longUs, shortUs, bursts, seqs, keySeqs);
}

// 9. RCA / Thomson 24-bit (56 kHz, 4000/4000 leader, 500 mark, 1000/2000 space, MSB-first)
DeviceBlob BuildRca24Device(uint8_t dev4, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 16000 };
    const std::vector<uint32_t> shortUs = { 4000, 500, 1000, 2000 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 1 }, // 0: Leader (4000, 4000)
        { 2, 3 }, // 1: Bit 0  (500, 1000)
        { 2, 4 }, // 2: Bit 1  (500, 2000)
        { 2, 0 }, // 3: Stop + 16 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t d = dev4 & 0x0Fu;
            const uint32_t c = kb.cmd & 0xFFu;
            const uint32_t word = (d << 20) | (c << 12) | (((~d) & 0x0Fu) << 8) | ((~c) & 0xFFu);
            std::vector<uint32_t> sq;
            sq.reserve(26);
            sq.push_back(0);
            for (int b = 23; b >= 0; b--) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(56000, 6, longUs, shortUs, bursts, seqs, keySeqs);
}

// 10. Mitsubishi 16-bit (32.6 kHz, 300 us mark, 900/2100 us space, LSB-first)
DeviceBlob BuildMitsubishi16Device(uint8_t addr8, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 30000 };
    const std::vector<uint32_t> shortUs = { 300, 900, 2100 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 2 }, // 0: Bit 0 (300, 900)
        { 1, 3 }, // 1: Bit 1 (300, 2100)
        { 1, 0 }, // 2: Stop + 30 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t word = uint32_t(addr8) | ((kb.cmd & 0xFFu) << 8);
            std::vector<uint32_t> sq;
            sq.reserve(17);
            for (int b = 0; b < 16; b++) sq.push_back(((word >> b) & 1u) ? 1u : 0u);
            sq.push_back(2);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(32600, 6, longUs, shortUs, bursts, seqs, keySeqs);
}

// 11. Pioneer 32-bit (40 kHz, 8500/4250 leader, 530/530, 530/1590, LSB-first)
DeviceBlob BuildPioneerDevice(uint8_t addr8, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 26000 };
    const std::vector<uint32_t> shortUs = { 8500, 4250, 530, 1590 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 2 }, // 0: Leader
        { 3, 3 }, // 1: Bit 0
        { 3, 4 }, // 2: Bit 1
        { 3, 0 }, // 3: Stop + 26 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t c8 = kb.cmd & 0xFFu;
            const uint32_t word = uint32_t(addr8) | ((uint32_t(~addr8) & 0xFFu) << 8) |
                                  (c8 << 16) | (((~c8) & 0xFFu) << 24);
            std::vector<uint32_t> sq;
            sq.reserve(34);
            sq.push_back(0);
            for (int b = 0; b < 32; b++) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(40000, 8, longUs, shortUs, bursts, seqs, keySeqs);
}

// 12. GI Cable / Motorola DCT (38.7 kHz, 9000/4500 leader, 490 mark, 2200/4400 space, 16-bit)
DeviceBlob BuildGiCableDevice(const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 32000, 80000 };
    const std::vector<uint32_t> shortUs = { 9000, 4500, 490, 2200, 4400 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 2, 3 },          // 0: Leader (9000, 4500)
        { 4, 5 },          // 1: Bit 0  (490, 2200)
        { 4, 6 },          // 2: Bit 1  (490, 4400)
        { 4, 0 },          // 3: Stop + 32 ms gap
        { 2, 5, 4, 1 },    // 4: GI repeat (9000, 2200, 490, 80000)
    };
    std::vector<std::vector<uint32_t>> seqs;
    seqs.push_back({ 4 }); // seq 0 = repeat
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t c = kb.cmd & 0xFFu;
            const uint32_t n0 = c & 0x0Fu;
            const uint32_t n1 = (c >> 4) & 0x0Fu;
            const uint32_t chk = (16u - ((n0 + n1) & 0x0Fu)) & 0x0Fu;
            const uint32_t word = c | (chk << 12);
            std::vector<uint32_t> sq;
            sq.reserve(18);
            sq.push_back(0);
            for (int b = 0; b < 16; b++) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, 0 };
    }
    return PackTvCodeDevice(38700, 10, longUs, shortUs, bursts, seqs, keySeqs);
}

// 13. Scientific Atlanta / Cisco Explorer (57.6 kHz, 3333/3333 leader, 833 mark, 833/2500 space)
DeviceBlob BuildSciAtlantaDevice(uint8_t addr5, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 30000 };
    const std::vector<uint32_t> shortUs = { 3333, 833, 2500 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 1 }, // 0: Leader (3333, 3333)
        { 2, 2 }, // 1: Bit 0  (833, 833)
        { 2, 3 }, // 2: Bit 1  (833, 2500)
        { 2, 0 }, // 3: Stop + 30 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t a = addr5 & 0x1Fu;
            const uint32_t c = kb.cmd & 0x3Fu;
            const uint32_t word = (a << 17) | (c << 11) | (((~a) & 0x1Fu) << 6) | ((~c) & 0x3Fu);
            std::vector<uint32_t> sq;
            sq.reserve(24);
            sq.push_back(0);
            for (int b = 21; b >= 0; b--) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(57600, 8, longUs, shortUs, bursts, seqs, keySeqs);
}

// 14. DirecTV (38 kHz, 6000/1200 leader, 2-bit symbols in 600/1200 us, 4-bit checksum)
DeviceBlob BuildDirectvDevice(uint8_t dev4, const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 30000 };
    const std::vector<uint32_t> shortUs = { 6000, 3000, 1200, 600 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 3 }, // 0: First leader  (6000, 1200)
        { 2, 3 }, // 1: Repeat leader (3000, 1200)
        { 4, 4 }, // 2: Sym 00 (600, 600)
        { 4, 3 }, // 3: Sym 01 (600, 1200)
        { 3, 4 }, // 4: Sym 10 (1200, 600)
        { 3, 3 }, // 5: Sym 11 (1200, 1200)
        { 4, 0 }, // 6: Stop + 30 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, std::pair<int, int>> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        std::pair<int, int> pairIdx;
        if (it != cmdSeq.end()) {
            pairIdx = it->second;
        } else {
            const uint32_t d = dev4 & 0x0Fu;
            const uint32_t c = kb.cmd & 0xFFu;
            const uint32_t n0 = (c >> 4) & 0x0Fu;
            const uint32_t n1 = c & 0x0Fu;
            const uint32_t chk = (7u * d + 5u * n0 + 3u * n1) & 0x0Fu;
            const uint32_t word = (d << 12) | (c << 4) | chk;
            std::vector<uint32_t> onceSq, repSq;
            onceSq.reserve(10);
            repSq.reserve(10);
            onceSq.push_back(0);
            repSq.push_back(1);
            for (int shift = 14; shift >= 0; shift -= 2) {
                const uint32_t sym = (word >> shift) & 0x03u;
                onceSq.push_back(2u + sym);
                repSq.push_back(2u + sym);
            }
            onceSq.push_back(6);
            repSq.push_back(6);
            const int iOnce = int(seqs.size());
            seqs.push_back(std::move(onceSq));
            const int iRep = int(seqs.size());
            seqs.push_back(std::move(repSq));
            pairIdx = { iOnce, iRep };
            cmdSeq[kb.cmd] = pairIdx;
        }
        keySeqs[kb.key] = pairIdx;
    }
    return PackTvCodeDevice(38000, 6, longUs, shortUs, bursts, seqs, keySeqs);
}

// 15. Dish Network / EchoStar (57.6 kHz, 500/6100 leader, 400 mark, 2800/1700 space, 16-bit MSB)
DeviceBlob BuildDishDevice(const std::vector<KeyBinding>& keys) {
    const std::vector<uint32_t> longUs  = { 6100 };
    const std::vector<uint32_t> shortUs = { 500, 400, 2800, 1700 };
    const std::vector<std::vector<uint32_t>> bursts = {
        { 1, 0 }, // 0: Leader (500, 6100)
        { 2, 3 }, // 1: Bit 0  (400, 2800)
        { 2, 4 }, // 2: Bit 1  (400, 1700)
        { 2, 0 }, // 3: Stop + 6.1 ms gap
    };
    std::vector<std::vector<uint32_t>> seqs;
    std::map<uint32_t, int> cmdSeq;
    std::map<int, std::pair<int, int>> keySeqs;

    for (const auto& kb : keys) {
        auto it = cmdSeq.find(kb.cmd);
        int idx = 0;
        if (it != cmdSeq.end()) {
            idx = it->second;
        } else {
            const uint32_t word = (kb.cmd & 0x3Fu) << 10; // unit=0, addr=0
            std::vector<uint32_t> sq;
            sq.reserve(18);
            sq.push_back(0);
            for (int b = 15; b >= 0; b--) sq.push_back(((word >> b) & 1u) ? 2u : 1u);
            sq.push_back(3);
            idx = int(seqs.size());
            seqs.push_back(std::move(sq));
            cmdSeq[kb.cmd] = idx;
        }
        keySeqs[kb.key] = { idx, idx };
    }
    return PackTvCodeDevice(57600, 6, longUs, shortUs, bursts, seqs, keySeqs);
}

std::array<DeviceBlob, size_t(IrProfile::kCount)> BuildAllProfiles() {
    std::array<DeviceBlob, size_t(IrProfile::kCount)> p;
    auto set = [&](IrProfile id, DeviceBlob blob) { p[size_t(id)] = std::move(blob); };

    // --- TV Profiles ---
    set(IrProfile::kProfVizioNec, BuildNecDevice(0x04, false, {
        { kKeyPower, 0x08 }, { kKeyInput, 0x2F }, { kKeyMute, 0x09 }, { kKeyPrevCh, 0x1A },
        { kKeyVolUp, 0x02 }, { kKeyVolDn, 0x03 }, { kKeyChUp, 0x00 }, { kKeyChDn, 0x01 },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x40 }, { kKeyDown, 0x41 }, { kKeyLeft, 0x07 }, { kKeyRight, 0x06 },
        { kKeyOk, 0x44 }, { kKeyMenu, 0x43 }, { kKeyBack, 0x28 }, { kKeyGuide, 0xAB },
    }));

    set(IrProfile::kProfLgNec, BuildNecDevice(0x04, false, {
        { kKeyPower, 0x08 }, { kKeyInput, 0x0B }, { kKeyMute, 0x09 }, { kKeyPrevCh, 0x1A },
        { kKeyVolUp, 0x02 }, { kKeyVolDn, 0x03 }, { kKeyChUp, 0x00 }, { kKeyChDn, 0x01 },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x40 }, { kKeyDown, 0x41 }, { kKeyLeft, 0x07 }, { kKeyRight, 0x06 },
        { kKeyOk, 0x44 }, { kKeyMenu, 0x43 }, { kKeyBack, 0x28 }, { kKeyGuide, 0xAB },
    }));

    set(IrProfile::kProfSamsung32, BuildSamsung32Device(0x07, {
        { kKeyPower, 0x02 }, { kKeyInput, 0x01 }, { kKeyMute, 0x0F }, { kKeyPrevCh, 0x13 },
        { kKeyVolUp, 0x07 }, { kKeyVolDn, 0x0B }, { kKeyChUp, 0x12 }, { kKeyChDn, 0x10 },
        { kKey1, 0x04 }, { kKey2, 0x05 }, { kKey3, 0x06 }, { kKey4, 0x08 }, { kKey5, 0x09 },
        { kKey6, 0x0A }, { kKey7, 0x0C }, { kKey8, 0x0D }, { kKey9, 0x0E }, { kKey0, 0x11 },
        { kKeyUp, 0x60 }, { kKeyDown, 0x61 }, { kKeyLeft, 0x65 }, { kKeyRight, 0x62 },
        { kKeyOk, 0x68 }, { kKeyMenu, 0x1A }, { kKeyBack, 0x58 }, { kKeyGuide, 0x4F },
    }));

    set(IrProfile::kProfSonySirc12, BuildSonySircDevice(0x01, 0, 0, {
        { kKeyPower, 0x15 }, { kKeyInput, 0x25 }, { kKeyMute, 0x14 }, { kKeyPrevCh, 0x3B },
        { kKeyVolUp, 0x12 }, { kKeyVolDn, 0x13 }, { kKeyChUp, 0x10 }, { kKeyChDn, 0x11 },
        { kKey1, 0x00 }, { kKey2, 0x01 }, { kKey3, 0x02 }, { kKey4, 0x03 }, { kKey5, 0x04 },
        { kKey6, 0x05 }, { kKey7, 0x06 }, { kKey8, 0x07 }, { kKey9, 0x08 }, { kKey0, 0x09 },
        { kKeyUp, 0x74 }, { kKeyDown, 0x75 }, { kKeyLeft, 0x34 }, { kKeyRight, 0x33 },
        { kKeyOk, 0x65 }, { kKeyMenu, 0x60 }, { kKeyBack, 0x62 }, { kKeyGuide, 0x6D },
    }));

    set(IrProfile::kProfPanasonic, BuildKaseikyoDevice(0x02, 0x20, 0x80, 0x00, {
        { kKeyPower, 0x3D }, { kKeyInput, 0x05 }, { kKeyMute, 0x32 }, { kKeyPrevCh, 0x37 },
        { kKeyVolUp, 0x20 }, { kKeyVolDn, 0x21 }, { kKeyChUp, 0x34 }, { kKeyChDn, 0x35 },
        { kKey1, 0x10 }, { kKey2, 0x11 }, { kKey3, 0x12 }, { kKey4, 0x13 }, { kKey5, 0x14 },
        { kKey6, 0x15 }, { kKey7, 0x16 }, { kKey8, 0x17 }, { kKey9, 0x18 }, { kKey0, 0x19 },
        { kKeyUp, 0x4A }, { kKeyDown, 0x4B }, { kKeyLeft, 0x4E }, { kKeyRight, 0x4F },
        { kKeyOk, 0x49 }, { kKeyMenu, 0x4C }, { kKeyBack, 0xD4 }, { kKeyGuide, 0x87 },
    }));

    set(IrProfile::kProfToshibaNec, BuildNecDevice(0x40, false, {
        { kKeyPower, 0x12 }, { kKeyInput, 0x0F }, { kKeyMute, 0x10 }, { kKeyPrevCh, 0x17 },
        { kKeyVolUp, 0x1A }, { kKeyVolDn, 0x1E }, { kKeyChUp, 0x1B }, { kKeyChDn, 0x1F },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x19 }, { kKeyDown, 0x1D }, { kKeyLeft, 0x42 }, { kKeyRight, 0x40 },
        { kKeyOk, 0x21 }, { kKeyMenu, 0x5B }, { kKeyBack, 0x43 }, { kKeyGuide, 0x6E },
    }));

    set(IrProfile::kProfSharp15, BuildSharp15Device(0x01, {
        { kKeyPower, 0x16 }, { kKeyInput, 0x13 }, { kKeyMute, 0x17 }, { kKeyPrevCh, 0x27 },
        { kKeyVolUp, 0x14 }, { kKeyVolDn, 0x15 }, { kKeyChUp, 0x11 }, { kKeyChDn, 0x12 },
        { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 }, { kKey5, 0x05 },
        { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 }, { kKey0, 0x0A },
        { kKeyUp, 0x57 }, { kKeyDown, 0x20 }, { kKeyLeft, 0xD7 }, { kKeyRight, 0xD8 },
        { kKeyOk, 0x52 }, { kKeyMenu, 0x5B }, { kKeyBack, 0xE4 },
    }));

    set(IrProfile::kProfPhilipsRc6, BuildRc6Device(0, 0x00, 8, 8, {
        { kKeyPower, 0x0C }, { kKeyInput, 0x38 }, { kKeyMute, 0x0D }, { kKeyPrevCh, 0x0A },
        { kKeyVolUp, 0x10 }, { kKeyVolDn, 0x11 }, { kKeyChUp, 0x20 }, { kKeyChDn, 0x21 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x58 }, { kKeyDown, 0x59 }, { kKeyLeft, 0x5A }, { kKeyRight, 0x5B },
        { kKeyOk, 0x5C }, { kKeyMenu, 0x54 }, { kKeyBack, 0x0A }, { kKeyGuide, 0xCC },
    }));

    set(IrProfile::kProfPhilipsRc5, BuildRc5Device(0x00, {
        { kKeyPower, 0x0C }, { kKeyInput, 0x38 }, { kKeyMute, 0x0D }, { kKeyPrevCh, 0x22 },
        { kKeyVolUp, 0x10 }, { kKeyVolDn, 0x11 }, { kKeyChUp, 0x20 }, { kKeyChDn, 0x21 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x50 }, { kKeyDown, 0x51 }, { kKeyLeft, 0x55 }, { kKeyRight, 0x56 },
        { kKeyOk, 0x57 }, { kKeyMenu, 0x3B }, { kKeyBack, 0x22 },
    }));

    set(IrProfile::kProfInsigniaNec, BuildNecDevice(0x05, false, {
        { kKeyPower, 0x0F }, { kKeyInput, 0x0B }, { kKeyMute, 0x0E }, { kKeyPrevCh, 0x0A },
        { kKeyVolUp, 0x10 }, { kKeyVolDn, 0x11 }, { kKeyChUp, 0x12 }, { kKeyChDn, 0x13 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x40 }, { kKeyDown, 0x41 }, { kKeyLeft, 0x42 }, { kKeyRight, 0x43 },
        { kKeyOk, 0x44 }, { kKeyMenu, 0x16 }, { kKeyBack, 0x17 },
    }));

    set(IrProfile::kProfHisenseNec, BuildNecDevice(0x04, false, {
        { kKeyPower, 0x0D }, { kKeyInput, 0x12 }, { kKeyMute, 0x0E }, { kKeyPrevCh, 0x0A },
        { kKeyVolUp, 0x44 }, { kKeyVolDn, 0x43 }, { kKeyChUp, 0x48 }, { kKeyChDn, 0x49 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x16 }, { kKeyDown, 0x17 }, { kKeyLeft, 0x19 }, { kKeyRight, 0x18 },
        { kKeyOk, 0x15 }, { kKeyMenu, 0x14 }, { kKeyBack, 0x4A },
    }));

    set(IrProfile::kProfSanyoNec, BuildNecDevice(0x38, false, {
        { kKeyPower, 0x12 }, { kKeyInput, 0x13 }, { kKeyMute, 0x17 }, { kKeyPrevCh, 0x15 },
        { kKeyVolUp, 0x0E }, { kKeyVolDn, 0x0F }, { kKeyChUp, 0x0A }, { kKeyChDn, 0x0B },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x1C }, { kKeyDown, 0x1D }, { kKeyLeft, 0x1F }, { kKeyRight, 0x1E },
        { kKeyOk, 0x18 }, { kKeyMenu, 0x14 },
    }));

    set(IrProfile::kProfRca24, BuildRca24Device(0x0F, {
        { kKeyPower, 0x2A }, { kKeyInput, 0x5C }, { kKeyMute, 0x3F }, { kKeyPrevCh, 0x27 },
        { kKeyVolUp, 0x2F }, { kKeyVolDn, 0x2E }, { kKeyChUp, 0x2D }, { kKeyChDn, 0x2C },
        { kKey0, 0x30 }, { kKey1, 0x31 }, { kKey2, 0x32 }, { kKey3, 0x33 }, { kKey4, 0x34 },
        { kKey5, 0x35 }, { kKey6, 0x36 }, { kKey7, 0x37 }, { kKey8, 0x38 }, { kKey9, 0x39 },
        { kKeyUp, 0x59 }, { kKeyDown, 0x58 }, { kKeyLeft, 0x56 }, { kKeyRight, 0x57 },
        { kKeyOk, 0xF4 }, { kKeyMenu, 0xF7 }, { kKeyBack, 0xF9 },
    }));

    set(IrProfile::kProfJvc16, BuildJvc16Device(0x03, {
        { kKeyPower, 0x17 }, { kKeyInput, 0x13 }, { kKeyMute, 0x1C }, { kKeyPrevCh, 0x1A },
        { kKeyVolUp, 0x1E }, { kKeyVolDn, 0x1F }, { kKeyChUp, 0x19 }, { kKeyChDn, 0x18 },
        { kKey0, 0x20 }, { kKey1, 0x21 }, { kKey2, 0x22 }, { kKey3, 0x23 }, { kKey4, 0x24 },
        { kKey5, 0x25 }, { kKey6, 0x26 }, { kKey7, 0x27 }, { kKey8, 0x28 }, { kKey9, 0x29 },
        { kKeyUp, 0x19 }, { kKeyDown, 0x18 }, { kKeyLeft, 0x1F }, { kKeyRight, 0x1E },
        { kKeyOk, 0x1B }, { kKeyMenu, 0x2E },
    }));

    set(IrProfile::kProfMitsubishi16, BuildMitsubishi16Device(0x47, {
        { kKeyPower, 0x40 }, { kKeyInput, 0x44 }, { kKeyMute, 0x45 }, { kKeyPrevCh, 0x46 },
        { kKeyVolUp, 0x42 }, { kKeyVolDn, 0x43 }, { kKeyChUp, 0x48 }, { kKeyChDn, 0x49 },
        { kKey0, 0x50 }, { kKey1, 0x51 }, { kKey2, 0x52 }, { kKey3, 0x53 }, { kKey4, 0x54 },
        { kKey5, 0x55 }, { kKey6, 0x56 }, { kKey7, 0x57 }, { kKey8, 0x58 }, { kKey9, 0x59 },
        { kKeyUp, 0x62 }, { kKeyDown, 0x63 }, { kKeyLeft, 0x64 }, { kKeyRight, 0x65 },
        { kKeyOk, 0x66 }, { kKeyMenu, 0x60 },
    }));

    set(IrProfile::kProfPioneer40k, BuildPioneerDevice(0xAA, {
        { kKeyPower, 0x1C }, { kKeyInput, 0x13 }, { kKeyMute, 0x12 }, { kKeyPrevCh, 0x19 },
        { kKeyVolUp, 0x0A }, { kKeyVolDn, 0x0B }, { kKeyChUp, 0x10 }, { kKeyChDn, 0x11 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x46 }, { kKeyDown, 0x47 }, { kKeyLeft, 0x48 }, { kKeyRight, 0x49 },
        { kKeyOk, 0x4A }, { kKeyMenu, 0x4B },
    }));

    set(IrProfile::kProfHitachiNec, BuildNecDevice(0x50, false, {
        { kKeyPower, 0x17 }, { kKeyInput, 0x10 }, { kKeyMute, 0x1B }, { kKeyPrevCh, 0x19 },
        { kKeyVolUp, 0x12 }, { kKeyVolDn, 0x15 }, { kKeyChUp, 0x18 }, { kKeyChDn, 0x19 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x44 }, { kKeyDown, 0x45 }, { kKeyLeft, 0x46 }, { kKeyRight, 0x47 },
        { kKeyOk, 0x48 }, { kKeyMenu, 0x42 },
    }));

    set(IrProfile::kProfFunaiNec, BuildNecDevice(0x00, false, {
        { kKeyPower, 0x16 }, { kKeyInput, 0x19 }, { kKeyMute, 0x18 }, { kKeyPrevCh, 0x17 },
        { kKeyVolUp, 0x14 }, { kKeyVolDn, 0x15 }, { kKeyChUp, 0x12 }, { kKeyChDn, 0x13 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x52 }, { kKeyDown, 0x53 }, { kKeyLeft, 0x54 }, { kKeyRight, 0x55 },
        { kKeyOk, 0x56 }, { kKeyMenu, 0x51 },
    }));

    set(IrProfile::kProfElementNec, BuildNecDevice(0x00, false, {
        { kKeyPower, 0x08 }, { kKeyInput, 0x0B }, { kKeyMute, 0x09 }, { kKeyPrevCh, 0x1A },
        { kKeyVolUp, 0x02 }, { kKeyVolDn, 0x03 }, { kKeyChUp, 0x00 }, { kKeyChDn, 0x01 },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x40 }, { kKeyDown, 0x41 }, { kKeyLeft, 0x07 }, { kKeyRight, 0x06 },
        { kKeyOk, 0x44 }, { kKeyMenu, 0x43 },
    }));

    set(IrProfile::kProfFujitsuKas, BuildKaseikyoDevice(0x14, 0x63, 0x00, 0x10, {
        { kKeyPower, 0x02 }, { kKeyInput, 0x0A }, { kKeyMute, 0x03 },
        { kKeyVolUp, 0x04 }, { kKeyVolDn, 0x05 }, { kKeyChUp, 0x06 }, { kKeyChDn, 0x07 },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x20 }, { kKeyDown, 0x21 }, { kKeyLeft, 0x22 }, { kKeyRight, 0x23 },
        { kKeyOk, 0x24 }, { kKeyMenu, 0x25 },
    }));

    set(IrProfile::kProfNecGeneric, BuildNecDevice(0x04, false, {
        { kKeyPower, 0x08 }, { kKeyInput, 0x0B }, { kKeyMute, 0x09 }, { kKeyPrevCh, 0x1A },
        { kKeyVolUp, 0x02 }, { kKeyVolDn, 0x03 }, { kKeyChUp, 0x00 }, { kKeyChDn, 0x01 },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x40 }, { kKeyDown, 0x41 }, { kKeyLeft, 0x07 }, { kKeyRight, 0x06 },
        { kKeyOk, 0x44 }, { kKeyMenu, 0x43 },
    }));

    // --- Set-Top Box / Cable / Satellite / Video Acc Profiles ---
    set(IrProfile::kProfGiCable, BuildGiCableDevice({
        { kKeyPower, 0x0A }, { kKeyInput, 0x1B }, { kKeyMute, 0x0E }, { kKeyPrevCh, 0x0F },
        { kKeyVolUp, 0x0D }, { kKeyVolDn, 0x0C }, { kKeyChUp, 0x0B }, { kKeyChDn, 0x13 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x20 }, { kKeyDown, 0x21 }, { kKeyLeft, 0x22 }, { kKeyRight, 0x23 },
        { kKeyOk, 0x19 }, { kKeyMenu, 0x1D }, { kKeyBack, 0x1C }, { kKeyGuide, 0x1A },
    }));

    set(IrProfile::kProfSciAtlanta, BuildSciAtlantaDevice(0x1B, {
        { kKeyPower, 0x0F }, { kKeyInput, 0x1A }, { kKeyMute, 0x0B }, { kKeyPrevCh, 0x1B },
        { kKeyVolUp, 0x0C }, { kKeyVolDn, 0x0D }, { kKeyChUp, 0x09 }, { kKeyChDn, 0x0A },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x10 },
        { kKeyUp, 0x25 }, { kKeyDown, 0x26 }, { kKeyLeft, 0x27 }, { kKeyRight, 0x28 },
        { kKeyOk, 0x29 }, { kKeyMenu, 0x20 }, { kKeyBack, 0x22 }, { kKeyGuide, 0x21 },
    }));

    set(IrProfile::kProfRc6Mce, BuildRc6Device(6, 0x800F04u, 24, 8, {
        { kKeyPower, 0x0C }, { kKeyMute, 0x0E }, { kKeyPrevCh, 0x23 },
        { kKeyVolUp, 0x10 }, { kKeyVolDn, 0x11 }, { kKeyChUp, 0x12 }, { kKeyChDn, 0x13 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x1E }, { kKeyDown, 0x1F }, { kKeyLeft, 0x20 }, { kKeyRight, 0x21 },
        { kKeyOk, 0x22 }, { kKeyMenu, 0x0D }, { kKeyBack, 0x23 }, { kKeyGuide, 0x26 },
    }));

    set(IrProfile::kProfDirectv, BuildDirectvDevice(0x00, {
        { kKeyPower, 0x01 }, { kKeyInput, 0x35 }, { kKeyMute, 0x03 }, { kKeyPrevCh, 0x1F },
        { kKeyVolUp, 0x04 }, { kKeyVolDn, 0x05 }, { kKeyChUp, 0x0D }, { kKeyChDn, 0x0E },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x21 }, { kKeyDown, 0x22 }, { kKeyLeft, 0x23 }, { kKeyRight, 0x24 },
        { kKeyOk, 0x25 }, { kKeyMenu, 0x20 }, { kKeyBack, 0x26 }, { kKeyGuide, 0x28 },
    }));

    set(IrProfile::kProfDish, BuildDishDevice({
        { kKeyPower, 0x02 }, { kKeyInput, 0x07 }, { kKeyMute, 0x1E }, { kKeyPrevCh, 0x1F },
        { kKeyVolUp, 0x1A }, { kKeyVolDn, 0x1B }, { kKeyChUp, 0x0B }, { kKeyChDn, 0x0F },
        { kKey0, 0x11 }, { kKey1, 0x04 }, { kKey2, 0x05 }, { kKey3, 0x06 }, { kKey4, 0x08 },
        { kKey5, 0x09 }, { kKey6, 0x0A }, { kKey7, 0x0C }, { kKey8, 0x0D }, { kKey9, 0x0E },
        { kKeyUp, 0x1A }, { kKeyDown, 0x1E }, { kKeyLeft, 0x1C }, { kKeyRight, 0x18 },
        { kKeyOk, 0x10 }, { kKeyMenu, 0x0B }, { kKeyBack, 0x14 }, { kKeyGuide, 0x14 },
    }));

    set(IrProfile::kProfSkyRc6, BuildRc6Device(6, 0xC00000u, 24, 8, {
        { kKeyPower, 0x0C }, { kKeyInput, 0x38 }, { kKeyMute, 0x0D }, { kKeyPrevCh, 0x83 },
        { kKeyVolUp, 0x10 }, { kKeyVolDn, 0x11 }, { kKeyChUp, 0x20 }, { kKeyChDn, 0x21 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x58 }, { kKeyDown, 0x59 }, { kKeyLeft, 0x5A }, { kKeyRight, 0x5B },
        { kKeyOk, 0x5C }, { kKeyMenu, 0xCC }, { kKeyBack, 0x83 }, { kKeyGuide, 0xCC },
    }));

    set(IrProfile::kProfStbNec, BuildNecDevice(0x00, false, {
        { kKeyPower, 0x00 }, { kKeyInput, 0x0B }, { kKeyMute, 0x01 }, { kKeyPrevCh, 0x1A },
        { kKeyVolUp, 0x1E }, { kKeyVolDn, 0x1F }, { kKeyChUp, 0x11 }, { kKeyChDn, 0x12 },
        { kKey0, 0x0A }, { kKey1, 0x03 }, { kKey2, 0x04 }, { kKey3, 0x05 }, { kKey4, 0x06 },
        { kKey5, 0x07 }, { kKey6, 0x08 }, { kKey7, 0x09 }, { kKey8, 0x0C }, { kKey9, 0x0D },
        { kKeyUp, 0x11 }, { kKeyDown, 0x12 }, { kKeyLeft, 0x13 }, { kKeyRight, 0x14 },
        { kKeyOk, 0x15 }, { kKeyMenu, 0x0E }, { kKeyBack, 0x16 }, { kKeyGuide, 0x1B },
    }));

    set(IrProfile::kProfStbRc5, BuildRc5Device(0x08, {
        { kKeyPower, 0x0C }, { kKeyInput, 0x38 }, { kKeyMute, 0x0D }, { kKeyPrevCh, 0x22 },
        { kKeyVolUp, 0x10 }, { kKeyVolDn, 0x11 }, { kKeyChUp, 0x20 }, { kKeyChDn, 0x21 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x50 }, { kKeyDown, 0x51 }, { kKeyLeft, 0x55 }, { kKeyRight, 0x56 },
        { kKeyOk, 0x57 }, { kKeyMenu, 0x3B }, { kKeyBack, 0x22 }, { kKeyGuide, 0x2E },
    }));

    // --- DVD / DVR Profiles ---
    set(IrProfile::kProfSonyDvd, BuildSonySircDevice(0x1A, 8, 0x49, {
        { kKeyPower, 0x15 }, { kKeyChUp, 0x30 }, { kKeyChDn, 0x31 },
        { kKey1, 0x00 }, { kKey2, 0x01 }, { kKey3, 0x02 }, { kKey4, 0x03 }, { kKey5, 0x04 },
        { kKey6, 0x05 }, { kKey7, 0x06 }, { kKey8, 0x07 }, { kKey9, 0x08 }, { kKey0, 0x09 },
        { kKeyUp, 0x79 }, { kKeyDown, 0x7A }, { kKeyLeft, 0x7B }, { kKeyRight, 0x7C },
        { kKeyOk, 0x0B }, { kKeyMenu, 0x1B }, { kKeyBack, 0x0E },
    }));

    set(IrProfile::kProfPanasonicDvd, BuildKaseikyoDevice(0x02, 0x20, 0xB0, 0x00, {
        { kKeyPower, 0x3D }, { kKeyChUp, 0x4A }, { kKeyChDn, 0x49 },
        { kKey1, 0x10 }, { kKey2, 0x11 }, { kKey3, 0x12 }, { kKey4, 0x13 }, { kKey5, 0x14 },
        { kKey6, 0x15 }, { kKey7, 0x16 }, { kKey8, 0x17 }, { kKey9, 0x18 }, { kKey0, 0x19 },
        { kKeyUp, 0x85 }, { kKeyDown, 0x86 }, { kKeyLeft, 0x87 }, { kKeyRight, 0x88 },
        { kKeyOk, 0x82 }, { kKeyMenu, 0x80 }, { kKeyBack, 0x81 },
    }));

    set(IrProfile::kProfPhilipsDvd, BuildRc6Device(0, 0x04, 8, 8, {
        { kKeyPower, 0x0C }, { kKeyChUp, 0x20 }, { kKeyChDn, 0x21 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x58 }, { kKeyDown, 0x59 }, { kKeyLeft, 0x5A }, { kKeyRight, 0x5B },
        { kKeyOk, 0x5C }, { kKeyMenu, 0x54 }, { kKeyBack, 0x83 },
    }));

    set(IrProfile::kProfSamsungDvd, BuildSamsung32Device(0x16, {
        { kKeyPower, 0x00 }, { kKeyChUp, 0x45 }, { kKeyChDn, 0x44 },
        { kKey1, 0x04 }, { kKey2, 0x05 }, { kKey3, 0x06 }, { kKey4, 0x08 }, { kKey5, 0x09 },
        { kKey6, 0x0A }, { kKey7, 0x0C }, { kKey8, 0x0D }, { kKey9, 0x0E }, { kKey0, 0x11 },
        { kKeyUp, 0x79 }, { kKeyDown, 0x7A }, { kKeyLeft, 0x7B }, { kKeyRight, 0x7C },
        { kKeyOk, 0x7D }, { kKeyMenu, 0x1A }, { kKeyBack, 0x28 },
    }));

    set(IrProfile::kProfPioneerDvd, BuildPioneerDevice(0xA3, {
        { kKeyPower, 0xBC }, { kKeyChUp, 0x99 }, { kKeyChDn, 0x9A },
        { kKey0, 0xA0 }, { kKey1, 0xA1 }, { kKey2, 0xA2 }, { kKey3, 0xA3 }, { kKey4, 0xA4 },
        { kKey5, 0xA5 }, { kKey6, 0xA6 }, { kKey7, 0xA7 }, { kKey8, 0xA8 }, { kKey9, 0xA9 },
        { kKeyUp, 0xF4 }, { kKeyDown, 0xF5 }, { kKeyLeft, 0xF6 }, { kKeyRight, 0xF7 },
        { kKeyOk, 0xEF }, { kKeyMenu, 0xB9 },
    }));

    set(IrProfile::kProfToshibaDvd, BuildNecDevice(0x45, false, {
        { kKeyPower, 0x12 }, { kKeyChUp, 0x13 }, { kKeyChDn, 0x14 },
        { kKey0, 0x00 }, { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 },
        { kKey5, 0x05 }, { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 },
        { kKeyUp, 0x80 }, { kKeyDown, 0x81 }, { kKeyLeft, 0x51 }, { kKeyRight, 0x4D },
        { kKeyOk, 0x21 }, { kKeyMenu, 0x22 }, { kKeyBack, 0x23 },
    }));

    set(IrProfile::kProfSharpDvd, BuildSharp15Device(0x08, {
        { kKeyPower, 0x16 }, { kKeyChUp, 0x11 }, { kKeyChDn, 0x12 },
        { kKey1, 0x01 }, { kKey2, 0x02 }, { kKey3, 0x03 }, { kKey4, 0x04 }, { kKey5, 0x05 },
        { kKey6, 0x06 }, { kKey7, 0x07 }, { kKey8, 0x08 }, { kKey9, 0x09 }, { kKey0, 0x0A },
        { kKeyUp, 0x57 }, { kKeyDown, 0x20 }, { kKeyLeft, 0xD7 }, { kKeyRight, 0xD8 },
        { kKeyOk, 0x52 }, { kKeyMenu, 0x5B },
    }));

    set(IrProfile::kProfJvcDvd, BuildJvc16Device(0xEF, {
        { kKeyPower, 0x00 }, { kKeyChUp, 0x18 }, { kKeyChDn, 0x19 },
        { kKey0, 0x20 }, { kKey1, 0x21 }, { kKey2, 0x22 }, { kKey3, 0x23 }, { kKey4, 0x24 },
        { kKey5, 0x25 }, { kKey6, 0x26 }, { kKey7, 0x27 }, { kKey8, 0x28 }, { kKey9, 0x29 },
        { kKeyUp, 0x41 }, { kKeyDown, 0x42 }, { kKeyLeft, 0x43 }, { kKeyRight, 0x44 },
        { kKeyOk, 0x45 }, { kKeyMenu, 0x46 },
    }));

    set(IrProfile::kProfLgDvd, BuildNecDevice(0x2C, false, {
        { kKeyPower, 0x00 }, { kKeyChUp, 0x02 }, { kKeyChDn, 0x03 },
        { kKey0, 0x10 }, { kKey1, 0x11 }, { kKey2, 0x12 }, { kKey3, 0x13 }, { kKey4, 0x14 },
        { kKey5, 0x15 }, { kKey6, 0x16 }, { kKey7, 0x17 }, { kKey8, 0x18 }, { kKey9, 0x19 },
        { kKeyUp, 0x40 }, { kKeyDown, 0x41 }, { kKeyLeft, 0x07 }, { kKeyRight, 0x06 },
        { kKeyOk, 0x44 }, { kKeyMenu, 0x43 }, { kKeyBack, 0x28 },
    }));

    return p;
}

} // namespace

std::vector<uint8_t> BuildOpenTvCodePartition() {
    const auto profiles = BuildAllProfiles();

    // Group catalog entries by category char ('C', 'N', 'S', 'T', 'Y') in sorted order
    std::map<char, std::vector<TvCodeEntry>> byCat;
    for (size_t i = 0; i < kWiiUTvCodeCount; i++) {
        byCat[kWiiUTvCodeCatalog[i].category].push_back(kWiiUTvCodeCatalog[i]);
    }
    for (auto& [ch, vec] : byCat) {
        std::sort(vec.begin(), vec.end(),
                  [](const TvCodeEntry& a, const TvCodeEntry& b) { return a.code < b.code; });
    }

    // Assemble TVcode v3 partition:
    //   [0x00] version = 3
    //   [0x01..0x04] build id BE32 (kOpenTvCodeBuildId)
    //   [0x05..0x08] reserved = 0
    //   [0x09] numCategories (5: 'C', 'N', 'S', 'T', 'Y')
    //   [0x0A..] category headers (5 bytes each: char, devCount BE16, firstIndex BE16)
    //   [...] totalDirectorySlots BE16 (totalDevices + 1 trailing sentinel)
    //   [...] directory entries (8 bytes each: devCode BE16, offset BE32, timingLen BE16)
    //   [dataBase..] concatenated (timingBlob + keymapBlob) payloads
    std::vector<uint8_t> out;
    out.reserve(900 * 1024);
    out.push_back(3);
    AppendBe32(out, kOpenTvCodeBuildId);
    AppendBe32(out, 0x00000000u);
    out.push_back(uint8_t(byCat.size()));

    uint16_t firstIdx = 0;
    for (const auto& [ch, vec] : byCat) {
        out.push_back(uint8_t(ch));
        AppendBe16(out, uint16_t(vec.size()));
        AppendBe16(out, firstIdx);
        firstIdx = uint16_t(firstIdx + vec.size());
    }

    AppendBe16(out, uint16_t(firstIdx + 1)); // +1 trailing sentinel
    uint32_t payloadOff = 0;
    std::vector<uint8_t> payloads;
    payloads.reserve(850 * 1024);
    for (const auto& [ch, vec] : byCat) {
        for (const auto& entry : vec) {
            const DeviceBlob& blob = profiles[size_t(entry.profile)];
            AppendBe16(out, entry.code);
            AppendBe32(out, payloadOff);
            AppendBe16(out, uint16_t(blob.timing.size()));
            payloads.insert(payloads.end(), blob.timing.begin(), blob.timing.end());
            payloads.insert(payloads.end(), blob.keymap.begin(), blob.keymap.end());
            payloadOff += uint32_t(blob.timing.size() + blob.keymap.size());
        }
    }
    // Sentinel entry giving end-of-payload offset for last device's keymap length
    AppendBe16(out, 0);
    AppendBe32(out, payloadOff);
    AppendBe16(out, 0);

    out.insert(out.end(), payloads.begin(), payloads.end());
    return out;
}

bool EnsureTvCodePartition(const std::string& flashPath) {
    FILE* f = std::fopen(flashPath.c_str(), "r+b");
    if (!f) return false;
    if (std::fseek(f, long(kTvCodeFlashOffset), SEEK_SET) != 0) {
        std::fclose(f);
        return false;
    }
    uint8_t hdr[9] = {};
    if (std::fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        std::fclose(f);
        return false;
    }
    const uint32_t buildId = (uint32_t(hdr[1]) << 24) | (uint32_t(hdr[2]) << 16) |
                             (uint32_t(hdr[3]) << 8)  | uint32_t(hdr[4]);
    const uint32_t reserved = (uint32_t(hdr[5]) << 24) | (uint32_t(hdr[6]) << 16) |
                              (uint32_t(hdr[7]) << 8)  | uint32_t(hdr[8]);

    const bool isBlank = (hdr[0] == 0xFFu);
    const bool isLegacyOpenV1 = (hdr[0] == 3u && buildId == 0x00000001u && reserved == 0u);
    const bool isOlderOpen = (hdr[0] == 3u && (buildId & 0xFFFFFF00u) == 0x4F504500u &&
                              buildId != kOpenTvCodeBuildId);

    // Always preserve real factory GamePad TVcode dumps and up-to-date open TVcode partitions
    if (!isBlank && !isLegacyOpenV1 && !isOlderOpen) {
        std::fclose(f);
        return true;
    }

    const auto tvcode = BuildOpenTvCodePartition();
    if (tvcode.empty() || tvcode.size() > kTvCodeMaxSize) {
        std::fclose(f);
        return false;
    }
    bool ok = (std::fseek(f, long(kTvCodeFlashOffset), SEEK_SET) == 0 &&
               std::fwrite(tvcode.data(), 1, tvcode.size(), f) == tvcode.size() &&
               std::fflush(f) == 0);
    std::fclose(f);
    if (ok) {
        std::printf("[TVcode] %s open-source IR database (%zu codes, %zu bytes) at 0x%07x\n",
                    isBlank ? "Installed" : "Upgraded",
                    kWiiUTvCodeCount, tvcode.size(), kTvCodeFlashOffset);
    }
    return ok;
}

} // namespace provision
