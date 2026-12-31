#pragma once
// Standalone GamePad-only NUS downloader & flash provisioner.
// Downloads ONLY the Wii U GamePad firmware (00050010-10043X00) and GamePad language pack
// (00050010-10044X00) using only the Wii U Common Key, and builds flash.bin + uic_eeprom.bin.
#include "provision/keys.h"
#include <atomic>
#include <functional>
#include <string>

namespace provision {

struct GamepadProvisionProgress {
    double fraction = 0.0; // 0.0 .. 1.0
    std::string stage;
    std::string detail;
};

struct GamepadProvisionOptions {
    Region region = Region::USA;
    std::string outputRoot;        // Data folder; writes into <outputRoot>/<systemSubdir>/gamepad/
    std::string systemSubdir = "system.staging";
    SystemKeys keys;               // Only keys.hasCommon / keys.commonKey is required!
};

using GamepadProgressCallback = std::function<void(const GamepadProvisionProgress&)>;

// Downloads ONLY the two GamePad NUS titles (~15-20 MB) and generates flash.bin + uic_eeprom.bin.
bool ProvisionGamepadFromNus(const GamepadProvisionOptions& opts, std::string& error,
                             const std::atomic<bool>* cancel = nullptr,
                             const GamepadProgressCallback& onProgress = {});

// Imports existing flash.bin and uic_eeprom.bin (e.g. from a local backup) into dstGamepadDir.
bool ImportExistingGamepadFiles(const std::string& srcDir, const std::string& dstGamepadDir,
                                std::string& error);

} // namespace provision
