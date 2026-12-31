#include "provision/gamepad_provisioner.h"
#include "provision/gamepad_builder.h"
#include "provision/nus.h"
#include <filesystem>
#include <fstream>

namespace provision {

namespace {

uint64_t GamepadFwTitleId(Region r) {
    switch (r) {
        case Region::JPN: return 0x0005001010043000ull;
        case Region::EUR: return 0x0005001010043200ull;
        case Region::USA:
        default:          return 0x0005001010043100ull;
    }
}

uint64_t GamepadLangTitleId(Region r) {
    switch (r) {
        case Region::JPN: return 0x0005001010044000ull;
        case Region::EUR: return 0x0005001010044200ull;
        case Region::USA:
        default:          return 0x0005001010044100ull;
    }
}

} // namespace

bool ProvisionGamepadFromNus(const GamepadProvisionOptions& opts, std::string& error,
                             const std::atomic<bool>* cancel,
                             const GamepadProgressCallback& onProgress) {
    auto report = [&](double frac, const std::string& stage, const std::string& detail) {
        if (onProgress) onProgress({ frac, stage, detail });
    };

    if (!opts.keys.hasCommon) {
        error = "The 32-hex-digit Wii U Common Key is required to decrypt the GamePad firmware.";
        return false;
    }
    if (opts.outputRoot.empty()) {
        error = "Output directory is empty.";
        return false;
    }

    const std::string sub = opts.systemSubdir.empty() ? "system" : opts.systemSubdir;
    const std::filesystem::path gamepadDir = std::filesystem::path(opts.outputRoot) / sub / "gamepad";
    std::error_code ec;
    std::filesystem::create_directories(gamepadDir, ec);
    if (ec) {
        error = "Could not create folder " + gamepadDir.string() + ": " + ec.message();
        return false;
    }

    for (const char* stale : { "flash.bin.overlay", "uic_eeprom.bin.overlay", "gamepad_wifi_memory.bin" }) {
        std::filesystem::remove(gamepadDir / stale, ec);
    }

    // 1. Download GamePad Firmware (latest version 6412 on NUS)
    report(0.05, "Downloading GamePad Firmware", "Connecting to Nintendo Update Servers…");
    DownloadedTitle fwTitle;
    const uint64_t fwTid = GamepadFwTitleId(opts.region);
    if (!DownloadAndDecryptTitle(fwTid, opts.keys, fwTitle, error, cancel,
                                 [&](const std::string& d) { report(0.30, "Downloading GamePad Firmware", d); },
                                 6412)) {
        if (cancel && cancel->load()) return false;
        // Fallback to latest /tmd if specific version lookup failed
        std::string fallbackErr;
        if (!DownloadAndDecryptTitle(fwTid, opts.keys, fwTitle, fallbackErr, cancel,
                                     [&](const std::string& d) { report(0.35, "Downloading GamePad Firmware", d); },
                                     -1)) {
            if (!fallbackErr.empty()) error = fallbackErr;
            return false;
        }
    }
    if (cancel && cancel->load()) { error = "Cancelled"; return false; }

    // 2. Download GamePad Language Data (latest version 5890 on NUS)
    report(0.55, "Downloading Language Pack", "Fetching GamePad UI text & textures…");
    DownloadedTitle langTitle;
    bool haveLang = false;
    const uint64_t langTid = GamepadLangTitleId(opts.region);
    std::string langErr;
    if (DownloadAndDecryptTitle(langTid, opts.keys, langTitle, langErr, cancel,
                                [&](const std::string& d) { report(0.75, "Downloading Language Pack", d); },
                                5890) ||
        (!(cancel && cancel->load()) &&
         DownloadAndDecryptTitle(langTid, opts.keys, langTitle, langErr, cancel,
                                 [&](const std::string& d) { report(0.80, "Downloading Language Pack", d); },
                                 -1))) {
        haveLang = true;
    }
    if (cancel && cancel->load()) { error = "Cancelled"; return false; }

    // 3. Build flash.bin (32 MiB) + uic_eeprom.bin (2 KiB)
    report(0.90, "Building GamePad Flash", "Writing flash.bin and uic_eeprom.bin…");
    if (!BuildGamepadFiles(gamepadDir.string(), opts.region, fwTitle, haveLang ? &langTitle : nullptr, error)) {
        return false;
    }

    report(1.0, "Complete", "GamePad firmware ready");
    return true;
}

bool ImportExistingGamepadFiles(const std::string& srcDir, const std::string& dstGamepadDir,
                                std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path src(srcDir);
    // Allow picking either the folder containing flash.bin directly or a data root containing system/gamepad/
    if (!fs::is_regular_file(src / "flash.bin", ec)) {
        if (fs::is_regular_file(src / "system" / "gamepad" / "flash.bin", ec)) {
            src = src / "system" / "gamepad";
        } else if (fs::is_regular_file(src / "gamepad" / "flash.bin", ec)) {
            src = src / "gamepad";
        } else {
            error = "No flash.bin found in " + srcDir;
            return false;
        }
    }

    const fs::path dst(dstGamepadDir);
    fs::create_directories(dst, ec);
    if (ec) { error = "Cannot create " + dst.string() + ": " + ec.message(); return false; }

    auto copyFile = [&](const char* name, bool required) -> bool {
        const fs::path from = src / name;
        if (!fs::is_regular_file(from, ec)) {
            if (required) { error = std::string("Missing ") + name + " in " + src.string(); return false; }
            return true;
        }
        fs::copy_file(from, dst / name, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = std::string("Failed to copy ") + name + ": " + ec.message(); return false; }
        return true;
    };

    if (!copyFile("flash.bin", true)) return false;
    if (!copyFile("uic_eeprom.bin", true)) return false;
    // Also copy overlays if present so an already-paired flash stays paired if desired, or skip stale ones
    copyFile("flash.bin.overlay", false);
    copyFile("uic_eeprom.bin.overlay", false);
    copyFile("gamepad_wifi_memory.bin", false);
    return true;
}

} // namespace provision
