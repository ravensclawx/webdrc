// Emscripten WASM C API for WebDRC.
// Bridges the exact C++20 GamePad core, TVcode IR database builder, and
// Realtek RTL8822BU 5 GHz SoftSta stack to TypeScript.
#include "gamepad/gamepad.h"
#include "host/radio/usb_sta_bridge.h"
#include "provision/gamepad_builder.h"
#include "provision/keys.h"
#include "provision/tvcode_builder.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace web_peripherals {
bool OpenPasoriNfc(uint32_t locationId, std::string& outName, std::string& error);
void CloseNfc();
bool OpenIrAdapter(int backendType, uint32_t locationId, std::string& outName, std::string& error);
void CloseIr();
} // namespace web_peripherals

namespace {
std::string g_lastError;
std::string g_statusJson;
std::string g_usbStatusJson;
std::string g_nfcStatusJson;
std::string g_irStatusJson;
uint8_t g_screenBuf[gamepad::kScreenWidth * gamepad::kScreenHeight * 4];
int16_t g_speakerBuf[4096 * 2];

// Dedicated worker thread for all USB/Serial Open/Close calls (Wi-Fi, NFC, IR) so Chrome's
// main thread NEVER blocks in WebUSB/WebSerial atomic_wait32 RPCs.
struct PeriphTask {
    enum Kind { WifiStart, WifiStop, NfcStart, NfcStop, IrStart, IrStop } kind;
    uint32_t loc = 0;
    int backend = 0;
    std::string fwDir;
};
std::mutex g_usbCmdMu;
std::condition_variable g_usbCmdCv;
std::thread g_usbCtrlThread;
std::vector<PeriphTask> g_periphQueue;
std::atomic<bool> g_usbBusy{false};
std::string g_usbCtrlErr;

std::atomic<bool> g_nfcActive{false};
std::atomic<bool> g_nfcBusy{false};
std::string g_nfcName;
std::string g_nfcErr;

std::atomic<bool> g_irActive{false};
std::atomic<bool> g_irBusy{false};
std::string g_irName;
std::string g_irErr;

void EnsureUsbCtrlThread() {
    if (g_usbCtrlThread.joinable()) return;
    g_usbCtrlThread = std::thread([] {
        for (;;) {
            PeriphTask task{};
            {
                std::unique_lock<std::mutex> lk(g_usbCmdMu);
                g_usbCmdCv.wait(lk, [] { return !g_periphQueue.empty(); });
                task = std::move(g_periphQueue.front());
                g_periphQueue.erase(g_periphQueue.begin());
            }
            switch (task.kind) {
            case PeriphTask::WifiStart: {
                std::string err;
                const bool ok = host::radio::UsbStaBridge::Instance().Start(task.loc, err, task.fwDir);
                std::lock_guard<std::mutex> lk(g_usbCmdMu);
                g_usbCtrlErr = ok ? std::string() : err;
                g_usbBusy.store(false, std::memory_order_release);
                break;
            }
            case PeriphTask::WifiStop: {
                host::radio::UsbStaBridge::Instance().Stop();
                std::lock_guard<std::mutex> lk(g_usbCmdMu);
                g_usbCtrlErr.clear();
                g_usbBusy.store(false, std::memory_order_release);
                break;
            }
            case PeriphTask::NfcStart: {
                web_peripherals::CloseNfc();
                std::string name, err;
                const bool ok = web_peripherals::OpenPasoriNfc(task.loc, name, err);
                std::lock_guard<std::mutex> lk(g_usbCmdMu);
                g_nfcName = ok ? name : std::string();
                g_nfcErr = ok ? std::string() : err;
                g_nfcActive.store(ok, std::memory_order_release);
                g_nfcBusy.store(false, std::memory_order_release);
                break;
            }
            case PeriphTask::NfcStop: {
                web_peripherals::CloseNfc();
                std::lock_guard<std::mutex> lk(g_usbCmdMu);
                g_nfcName.clear();
                g_nfcErr.clear();
                g_nfcActive.store(false, std::memory_order_release);
                g_nfcBusy.store(false, std::memory_order_release);
                break;
            }
            case PeriphTask::IrStart: {
                web_peripherals::CloseIr();
                std::string name, err;
                const bool ok = web_peripherals::OpenIrAdapter(task.backend, task.loc, name, err);
                std::lock_guard<std::mutex> lk(g_usbCmdMu);
                g_irName = ok ? name : std::string();
                g_irErr = ok ? std::string() : err;
                g_irActive.store(ok, std::memory_order_release);
                g_irBusy.store(false, std::memory_order_release);
                break;
            }
            case PeriphTask::IrStop: {
                web_peripherals::CloseIr();
                std::lock_guard<std::mutex> lk(g_usbCmdMu);
                g_irName.clear();
                g_irErr.clear();
                g_irActive.store(false, std::memory_order_release);
                g_irBusy.store(false, std::memory_order_release);
                break;
            }
            }
        }
    });
}

std::string EscapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
    }
    return out;
}
} // namespace

extern "C" {

const char* vwug_last_error() {
    return g_lastError.c_str();
}

// Builds 32 MiB flash.bin (with open-source TVcode v3 IR remote database at 0x01900000)
// and 2 KiB uic_eeprom.bin inside `gamepadDir` from decrypted NUS firmware & language blobs.
// `region`: 0=USA, 1=EUR, 2=JPN
int vwug_build_gamepad_flash(const char* gamepadDir, int region,
                             const uint8_t* fwData, uint32_t fwLen,
                             const char* langName, const uint8_t* langData, uint32_t langLen) {
    g_lastError.clear();
    if (!gamepadDir || !fwData || fwLen == 0) {
        g_lastError = "Invalid firmware payload";
        return 0;
    }
    provision::DownloadedTitle fwTitle;
    {
        provision::DecryptedFile f;
        f.path = "content/drc_fw.bin";
        f.data.assign(fwData, fwData + fwLen);
        fwTitle.files.push_back(std::move(f));
    }

    provision::DownloadedTitle langTitle;
    const provision::DownloadedTitle* langPtr = nullptr;
    if (langData && langLen > 0) {
        provision::DecryptedFile f;
        f.path = (langName && langName[0]) ? std::string("content/") + langName : std::string("content/lang_00.bin");
        f.data.assign(langData, langData + langLen);
        langTitle.files.push_back(std::move(f));
        langPtr = &langTitle;
    }

    provision::Region reg = provision::Region::USA;
    if (region == 1) reg = provision::Region::EUR;
    else if (region == 2) reg = provision::Region::JPN;

    std::string err;
    if (!provision::BuildGamepadFiles(gamepadDir, reg, fwTitle, langPtr, err)) {
        g_lastError = err;
        return 0;
    }
    return 1;
}

int vwug_start(const char* gamepadDir, int realtime, int mode, int startOff) {
    g_lastError.clear();
    std::string err;
    if (!gamepad::Start(gamepadDir ? gamepadDir : "/system/gamepad",
                        realtime != 0, 0.0, err, mode, startOff != 0)) {
        g_lastError = err;
        return 0;
    }
    return 1;
}

void vwug_stop() {
    gamepad::Stop();
}

int vwug_running() {
    return gamepad::Running() ? 1 : 0;
}

const char* vwug_get_status_json() {
    const auto st = gamepad::GetStatus();
    const char* pwr = st.power == gamepad::PowerState::Running ? "running"
                    : st.power == gamepad::PowerState::Standby ? "standby"
                                                               : "off";
    char buf[512];
    std::snprintf(buf, sizeof(buf),
        "{\"power\":\"%s\",\"bootMode\":%d,\"subParam0\":%u,\"wakeListening\":%s,"
        "\"wakeChannel\":%u,\"hasWakeMemory\":%s,\"homeLed\":%.3f,\"batteryLed\":%d,\"batteryBrightness\":%.4f,"
        "\"rumbling\":%s,\"sensorBarOn\":%s,\"cameraOn\":%s,\"micOn\":%s,"
        "\"volume\":%d,\"battery\":%d,\"charger\":%s,\"headphones\":%s,\"cycles\":%llu}",
        pwr, st.bootMode, unsigned(st.subParam0),
        st.wakeListening ? "true" : "false",
        unsigned(st.wakeChannel),
        st.hasWakeMemory ? "true" : "false",
        double(st.homeLed), int(st.batteryLed), double(st.batteryBrightness),
        gamepad::Rumbling() ? "true" : "false",
        gamepad::SensorBarOn() ? "true" : "false",
        gamepad::CameraOn() ? "true" : "false",
        gamepad::MicrophoneOn() ? "true" : "false",
        gamepad::VolumeSlider(),
        gamepad::BatteryLevel(),
        gamepad::ChargerIn() ? "true" : "false",
        gamepad::HeadphonesIn() ? "true" : "false",
        static_cast<unsigned long long>(gamepad::Cycles()));
    g_statusJson = buf;
    return g_statusJson.c_str();
}

void vwug_set_input(uint32_t buttons, int l3, int r3, int power,
                    float lx, float ly, float rx, float ry,
                    int touch, int tx, int ty) {
    gamepad::Input in;
    in.buttons = static_cast<uint16_t>(buttons & 0xFFFFu);
    in.l3 = l3 != 0;
    in.r3 = r3 != 0;
    in.power = power != 0;
    in.lx = lx;
    in.ly = ly;
    in.rx = rx;
    in.ry = ry;
    in.touch = touch != 0;
    in.tx = tx;
    in.ty = ty;
    gamepad::SetInput(in);
}

void vwug_press_sync() { gamepad::PressSync(); }
void vwug_press_tv()   { gamepad::PressTv(); }
void vwug_set_volume(int v) { gamepad::SetVolume(v); }
void vwug_set_headphones(int in) { gamepad::Headphones(in != 0); }
void vwug_set_charger(int in, int charging) {
    gamepad::Charger(in != 0);
    gamepad::Charging(charging != 0);
}
void vwug_set_battery(int level) { gamepad::Battery(level); }

void vwug_set_motion(float ax, float ay, float az, float gx, float gy, float gz) {
    const float acc[3] = { ax, ay, az };
    const float rate[3] = { gx, gy, gz };
    gamepad::MotionSensed(acc, rate);
}

void vwug_motion_at_rest() {
    gamepad::MotionAtRest();
}

// Screen access: returns generation counter; vwug_copy_screen copies 854x480 RGBA into static buffer
// and returns 1 if powered, 0 if off.
uint32_t vwug_screen_generation() {
    return static_cast<uint32_t>(gamepad::ScreenGeneration());
}

uint32_t vwug_screen_ptr() {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_screenBuf));
}

int vwug_copy_screen() {
    return gamepad::Screen(g_screenBuf) ? 1 : 0;
}

// Speaker audio pull: returns number of stereo frames copied into g_speakerBuf (max 4096)
uint32_t vwug_speaker_ptr() {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_speakerBuf));
}

int vwug_speaker_pull(int maxFrames) {
    const int cap = maxFrames > 4096 ? 4096 : (maxFrames < 0 ? 0 : maxFrames);
    return gamepad::Speaker(g_speakerBuf, cap);
}

// Microphone push: 48 kHz mono int16 samples
void vwug_mic_push(const int16_t* samples, int count) {
    if (samples && count > 0) gamepad::Microphone(samples, count);
}

// Camera push: 640x480 RGBx (or null for dark)
void vwug_camera_push(const uint8_t* rgbx) {
    gamepad::Camera(rgbx);
}

// USB 5 GHz Wi-Fi (RTL8822BU via WebUSB) — dispatched asynchronously to background pthread!
int vwug_usb_start(uint32_t locationId, const char* firmwareDir) {
    EnsureUsbCtrlThread();
    {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        PeriphTask t;
        t.kind = PeriphTask::WifiStart;
        t.loc = locationId;
        t.fwDir = (firmwareDir && firmwareDir[0]) ? firmwareDir : "/firmware";
        g_periphQueue.push_back(std::move(t));
        g_usbCtrlErr.clear();
        g_usbBusy.store(true, std::memory_order_release);
    }
    g_usbCmdCv.notify_one();
    return 1;
}

void vwug_usb_stop() {
    if (!g_usbCtrlThread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        PeriphTask t;
        t.kind = PeriphTask::WifiStop;
        g_periphQueue.push_back(std::move(t));
    }
    g_usbCmdCv.notify_one();
}

// USB NFC Reader (Sony PaSoRi RC-S380 via WebUSB)
int vwug_nfc_start(uint32_t locationId) {
    EnsureUsbCtrlThread();
    {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        PeriphTask t;
        t.kind = PeriphTask::NfcStart;
        t.loc = locationId;
        g_periphQueue.push_back(std::move(t));
        g_nfcErr.clear();
        g_nfcBusy.store(true, std::memory_order_release);
    }
    g_usbCmdCv.notify_one();
    return 1;
}

void vwug_nfc_stop() {
    if (!g_usbCtrlThread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        PeriphTask t;
        t.kind = PeriphTask::NfcStop;
        g_periphQueue.push_back(std::move(t));
    }
    g_usbCmdCv.notify_one();
}

const char* vwug_nfc_status_json() {
    std::lock_guard<std::mutex> lk(g_usbCmdMu);
    char buf[384];
    std::snprintf(buf, sizeof(buf),
        "{\"active\":%s,\"starting\":%s,\"name\":\"%s\",\"lastError\":\"%s\"}",
        g_nfcActive.load(std::memory_order_acquire) ? "true" : "false",
        (g_nfcBusy.load(std::memory_order_acquire) && !g_nfcActive.load(std::memory_order_acquire)) ? "true" : "false",
        EscapeJson(g_nfcName).c_str(),
        EscapeJson(g_nfcErr).c_str());
    g_nfcStatusJson = buf;
    return g_nfcStatusJson.c_str();
}

// USB Infrared Transceiver (1=Irdroid Web Serial, 2=STIr4200 WebUSB)
int vwug_ir_start(int backendType, uint32_t locationId) {
    EnsureUsbCtrlThread();
    {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        PeriphTask t;
        t.kind = PeriphTask::IrStart;
        t.backend = backendType;
        t.loc = locationId;
        g_periphQueue.push_back(std::move(t));
        g_irErr.clear();
        g_irBusy.store(true, std::memory_order_release);
    }
    g_usbCmdCv.notify_one();
    return 1;
}

void vwug_ir_stop() {
    if (!g_usbCtrlThread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        PeriphTask t;
        t.kind = PeriphTask::IrStop;
        g_periphQueue.push_back(std::move(t));
    }
    g_usbCmdCv.notify_one();
}

const char* vwug_ir_status_json() {
    std::lock_guard<std::mutex> lk(g_usbCmdMu);
    char buf[384];
    std::snprintf(buf, sizeof(buf),
        "{\"active\":%s,\"starting\":%s,\"name\":\"%s\",\"lastError\":\"%s\"}",
        g_irActive.load(std::memory_order_acquire) ? "true" : "false",
        (g_irBusy.load(std::memory_order_acquire) && !g_irActive.load(std::memory_order_acquire)) ? "true" : "false",
        EscapeJson(g_irName).c_str(),
        EscapeJson(g_irErr).c_str());
    g_irStatusJson = buf;
    return g_irStatusJson.c_str();
}

void vwug_usb_set_last_channel(uint32_t ch) {
    host::radio::UsbStaBridge::Instance().SetLastKnownChannel(static_cast<uint8_t>(ch));
}

const char* vwug_usb_status_json() {
    const auto st = host::radio::UsbStaBridge::Instance().Status();
    const bool starting = g_usbBusy.load(std::memory_order_acquire) && !st.active;
    std::string err = st.lastError;
    if (err.empty()) {
        std::lock_guard<std::mutex> lk(g_usbCmdMu);
        err = g_usbCtrlErr;
    }
    char buf[512];
    std::snprintf(buf, sizeof(buf),
        "{\"active\":%s,\"starting\":%s,\"linked\":%s,\"wakeListening\":%s,\"wakeChannel\":%u,"
        "\"adapterName\":\"%s\",\"ssid\":\"%s\",\"channel\":%u,\"rssi\":%d,\"lastError\":\"%s\"}",
        st.active ? "true" : "false",
        starting ? "true" : "false",
        st.linked ? "true" : "false",
        st.wakeListening ? "true" : "false",
        unsigned(st.wakeChannel),
        EscapeJson(st.adapterName).c_str(),
        EscapeJson(st.ssid).c_str(),
        unsigned(st.channel),
        int(st.rssi),
        EscapeJson(err).c_str());
    g_usbStatusJson = buf;
    return g_usbStatusJson.c_str();
}

} // extern "C"
