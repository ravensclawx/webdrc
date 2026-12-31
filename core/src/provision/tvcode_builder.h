#pragma once
// Open-source TVcode SPI flash partition builder (0x01900000..0x01ADFFFF in GamePad flash.bin).
// Encodes standard published IR protocols (NEC1, Samsung32, Sony SIRC-12/20, Kaseikyo-48,
// Philips RC5/RC6, Sharp 15-bit, JVC 16-bit, RCA 24-bit, Mitsubishi 16-bit, Pioneer 40 kHz,
// GI Cable, Scientific Atlanta, DirecTV, Dish Network) in the exact binary format read by
// Nintendo's unmodified GamePad firmware (LVC_), covering all 2,411 setup codes supported by
// Wii U System Settings across NA, EU, and JP (categories C, N, S, T, Y) and no unsupported codes.
#include <cstdint>
#include <string>
#include <vector>

namespace provision {

inline constexpr uint32_t kTvCodeFlashOffset = 0x01900000u;
inline constexpr uint32_t kTvCodeMaxSize     = 0x001E0000u; // 0x01900000..0x01ADFFFF
inline constexpr uint32_t kOpenTvCodeBuildId = 0x4F504502u; // "OPE\x02" (open-source TVcode v2)

// Builds the complete binary TVcode v3 partition covering all 2,411 Wii U-supported IR codes
// (C: 242, N: 47, S: 868, T: 1,189, Y: 65).
std::vector<uint8_t> BuildOpenTvCodePartition();

// If `flashPath` exists and its 0x01900000 TVcode header is erased (0xFF) or an older open-source
// TVcode build, writes the current open-source TVcode partition into `flashPath` in place.
// Real factory GamePad dumps are always left completely untouched.
bool EnsureTvCodePartition(const std::string& flashPath);

} // namespace provision
