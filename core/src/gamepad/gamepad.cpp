// See gamepad.h. The GamePad inside the emulator's process: its thread, its power, and the hand-over of screen,
// sound and input.
#include "debug/switches.h"
#include "host/platform.h"
#include "gamepad/gamepad.h"
#include "air/air.h"
#include "air/world_clock.h"
#include "chips/serial_flash.h"
#include "gamepad/flash.h"
#include "gamepad/lcd.h"
#include "gamepad/nfc.h"
#include "gamepad/soc.h"
#include "gamepad/sound.h"
#include "gamepad/uic.h"
#include "gamepad/wifi.h"
#include "host/radio/usb_sta_bridge.h"
#include "provision/tvcode_builder.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace gamepad {
namespace {

constexpr long long kClock = 108000000;
constexpr int kSlice = 100000;          // under a millisecond at a time, so the two ends of the air stay close

// ---- what outlives a restart of the system chip
FlashImage g_flash;                     // the flash chip's contents
std::string g_dir;                      // the folder of the GamePad's system files
std::shared_ptr<NfcDevice> g_nfcDevice; // physical USB NFC reader held across chip restarts
bool g_paced = true;
double g_onAfter = 0;
int g_startMode = 0;
bool g_startOff = false;

std::thread g_thread; bool g_started = false;
std::atomic<bool> g_stop{ false }, g_nfcChanged{ false };
std::atomic<int> g_special{ -1 };
std::atomic<unsigned long long> g_cycles{ 0 };
std::mutex g_lock;                      // guards: g_want, g_nfcDevice, g_status
std::mutex g_screenLock;                // guards: g_screen, g_screenPowered (decoupled from input/status)
std::condition_variable g_screenCv;
UicInput g_want;
Status g_status;
int g_activeBootMode = 0;
std::atomic<uint64_t> g_screenGeneration{0};
bool g_screenPowered = false; // Published with g_screen under g_screenLock.
std::vector<uint8_t> g_screen(kScreenWidth * kScreenHeight * 4);

// the loudspeaker: one writer (the GamePad's thread), one reader (the host's audio callback)
constexpr unsigned kSpeakerFrames = 16384;
int16_t g_speaker[kSpeakerFrames * 2];
std::atomic<unsigned> g_speakerW{ 0 }, g_speakerR{ 0 };

// ---- the device with its power on: every chip, built when the power comes and gone when it goes. Taking the
// power away and giving it back starts them from nothing, as on the real device (the UIC restarts the system
// chip this way when SYNC, TV or POWER is pressed, or when the console wakes the GamePad). The UIC itself keeps
// its power on the real device: what it holds across a restart is in g_uicKeep. What a person holds (buttons,
// the tag) and the flash's contents stay as well.
UicKeep g_uicKeep;
struct Powered {
    Soc soc{ nullptr };
    chips::SerialFlash flash{ g_flash.data, g_flash.dirty, 0xc2, 0x20, 0x19, "gamepad" };
    Uic uic;
    Nfc nfc{ soc.Bus() };

    explicit Powered(int mode) : uic(soc.Bus(), g_dir, g_flash.data.data(), mode, g_uicKeep) {
        soc.Connect(flash, uic, nfc);
        soc.Radio().SetWakeMemory(g_dir + "/gamepad_wifi_memory.bin");
        if (!soc.BootFromFlash(g_flash.data.data(), g_flash.data.size()))
            std::fprintf(stderr, "[gamepad] failed to locate LVC_ firmware in flash.bin\n");
        if (debug::Value("pad.flash")) flash.onRead = [this](uint32_t address, uint32_t count) {     // debug only: every read, and who asked
            Services& s = soc.Bus();
            std::fprintf(stderr, "[flash] read %08x +%x (pc %08x lr %08x", address, count, s.Pc(), s.Lr());
            if (debug::Value("pad.flash.stack")) {
                std::fprintf(stderr, "; stack");
                for (int i = 0; i < 40; i++) { const uint32_t v = s.Peek32(s.Sp() + i * 4); if ((v & 1) && v > 0x10000 && v < 0xc0000) std::fprintf(stderr, " %08x", v); }
            }
            std::fprintf(stderr, ")\n");
        };
        std::lock_guard<std::mutex> hold(g_lock);
        nfc.SetDevice(g_nfcDevice);
    }
    ~Powered() { air_clear(AIR_STATION); }
};
std::unique_ptr<Powered> g_on;

struct Pace { double wallOff = 0, airOff = 0, worldOff = 0, reported = 0; bool wallHave = false, airHave = false, worldHave = false; };
Pace g_pace;
bool g_powerReleased = false;

// A sleep of about this long (std::this_thread::sleep_for: on Windows usleep below a millisecond does not sleep).
void NapMicroseconds(double us) { std::this_thread::sleep_for(std::chrono::microseconds(static_cast<long long>(us))); }
double HostMicroseconds() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3; }

void PowerOff() { g_on.reset(); }
void PowerOn(int mode) {
    g_pace = Pace{};
    g_powerReleased = false;
    g_activeBootMode = mode;
    g_uicKeep.leds.lcdMode = 0;
    g_on = std::make_unique<Powered>(mode);
}

void PublishStatus(double dtMs, bool poweredOff, bool standby, bool wakeListening, uint8_t wakeCh, bool hasWakeMem) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_status.power = poweredOff ? (standby ? PowerState::Standby : PowerState::Off) : PowerState::Running;
    g_status.bootMode = g_activeBootMode;
    g_status.subParam0 = g_uicKeep.subParam[0];
    g_status.wakeListening = poweredOff && standby && wakeListening;
    g_status.wakeChannel = wakeCh;
    g_status.hasWakeMemory = hasWakeMem;
    g_status.homeLed = g_uicKeep.leds.HomeBrightness();
    const auto light = g_uicKeep.leds.UpdateBattery(dtMs, poweredOff, g_want);
    g_status.batteryLed = static_cast<BatteryLed>(light.color);
    g_status.batteryBrightness = light.brightness;
}

// Keeps the GamePad's time (cycles run so far) in step: with the network's clock when it has joined the
// console's network, else with the emulated world's clock (the console's time, however fast the host runs it),
// else, with no console running, with the host's clock. Sleeps when ahead; returns at once when behind.
void KeepPace(long long cycles) {
    Pace& pc = g_pace;
    Station& sta = g_on->soc.Radio().Radio();
    double host = HostMicroseconds(), emu = double(cycles) / (kClock / 1e6);
    uint64_t at; double atHost;
    sta.Poll();
    if (sta.Time(at, atHost) && host - atHost < 500000) {
        // The GamePad's place on the network's clock is its own time less a fixed amount. It never passes the
        // last clock message read: there it waits for the console (20 ms at most, then goes on a slice at a
        // time, so a stopped console slows it to a crawl and does not freeze it).
        bool fresh = !pc.airHave;
        if (!pc.airHave) { pc.airHave = true; pc.airOff = emu - double(at); }
        const double net = emu - pc.airOff;
        sta.Horizon(uint64_t(net)); sta.Poll(); sta.Time(at, atHost);
        // Waited time is read from the host's clock: a sleep can be far longer or shorter than asked
        // (Windows rounds short sleeps to nothing or to its timer tick).
        double waited = 0; const double w0 = HostMicroseconds();
        while (double(at) <= net && waited < 20000 && !g_stop.load()) { NapMicroseconds(200); waited = HostMicroseconds() - w0; sta.Poll(); sta.Time(at, atHost); }
        const double behind = double(at) - net;
        const uint64_t latest = air_latest_time();
        const double trueBehind = latest ? double(latest) - net : behind;
        static const bool log = debug::Value("pad.pace") != nullptr;
        if (log) {                                 // pad.pace: once a second, how far behind the network's clock (us)
            static double lo = 1e18, hi = -1e18, next, trueHi = -1e18; static int lost, waits;
            if (behind < lo) lo = behind;
            if (behind > hi) hi = behind;
            if (trueBehind > trueHi) trueHi = trueBehind;
            if (trueBehind > 200000) lost++;
            if (waited >= 20000) waits++;
            host = HostMicroseconds();
            if (host >= next) {
                std::fprintf(stderr, "[pace] head %.0f..%.0f us | TRUE behind %.1f ms | airQ sta=%u ap=%u | lost=%d waits=%d\n",
                             lo, hi, trueHi / 1000.0, air_depth(AIR_STATION), air_depth(AIR_ACCESS_POINT), lost, waits);
                lo = 1e18; hi = -1e18; trueHi = -1e18; next = host + 1e6;
            }
        }
        // On real USB Wi-Fi (`latest == 0`), keep emulated time locked within 120 ms of the live
        // Wii U AP TSF clock: tight enough to recover from stalls without false-triggering on
        // transient 50-80 ms camera encoder initialization spikes.
        const double maxLagUs = latest ? 200000.0 : 120000.0;
        if (trueBehind > maxLagUs) {
            const uint64_t snap = latest ? latest : at;
            pc.airOff = emu - double(snap);
            sta.Horizon(snap);
            sta.Poll();
            fresh = true;
        } else if (behind > maxLagUs) {
            pc.airOff = emu - double(at);
            fresh = true;
        }
        // The Wi-Fi chip's report of the network's clock to the firmware, every 100 ms (ASSUMPTION: the period):
        // the GamePad's time less a fixed amount, so the firmware's clock and the network's never drift apart.
        if (fresh || emu - pc.reported >= 100000) { g_on->soc.Radio().AirTime(uint64_t(emu - pc.airOff)); pc.reported = emu; }
        pc.wallHave = pc.worldHave = false;
        return;
    }
    pc.airHave = false;
    if (world_clock_us()) {
        if (!pc.worldHave) { pc.worldHave = true; pc.worldOff = emu - double(world_clock_us()); }
        double waited = 0; const double w0 = HostMicroseconds();
        while (emu - pc.worldOff > double(world_clock_us()) && waited < 20000 && !g_stop.load()) { NapMicroseconds(200); waited = HostMicroseconds() - w0; }
        if (double(world_clock_us()) - (emu - pc.worldOff) > 200000) pc.worldOff = emu - double(world_clock_us());
        pc.wallHave = false;
        return;
    }
    pc.worldHave = false;
    if (!g_paced) return;
    if (!pc.wallHave) { pc.wallHave = true; pc.wallOff = emu - host; }
    double ahead = emu - pc.wallOff - host;
    if (ahead < -200000) { pc.wallOff = emu - host; ahead = 0; }
    if (ahead > 500) NapMicroseconds(ahead);
}

std::mutex g_cameraLock;
std::vector<uint8_t> g_cameraPicture;       // under g_cameraLock
bool g_cameraNew = false, g_cameraDark = true;
std::atomic<bool> g_cameraOn{ false };
std::atomic<bool> g_rumble{ false }, g_sensorBar{ false };

void GiveCamera() {
    const bool on = g_on->soc.CameraOn();
    if (on != g_cameraOn.load()) { g_cameraOn.store(on); std::printf("[gamepad] the camera is switched %s\n", on ? "on" : "off"); }
    // Debug (pad.camera.test): a moving pattern in place of a camera (=noise adds real-webcam-like sensor texture/motion).
    static const char* const testVal = debug::Value("pad.camera.test");
    static const bool test = testVal != nullptr;
    static const bool noisy = test && std::strcmp(testVal, "noise") == 0;
    if (test && on) {
        static std::vector<uint8_t> pic(size_t(kCameraWidth) * kCameraHeight * 4); static uint64_t last;
        const uint64_t n = Cycles() / 3600000u;                      // 30 a second
        if (n != last) {
            last = n;
            uint32_t rng = uint32_t(n * 2654435761u + 1u);
            for (int y = 0; y < kCameraHeight; y++) for (int x = 0; x < kCameraWidth; x++) {
                uint8_t* q = &pic[(size_t(y) * kCameraWidth + x) * 4];
                const bool box = unsigned(x - int(n * 4 % 560)) < 80u && unsigned(y - 200) < 80u;
                int r = box ? 255 : (x * 255 / kCameraWidth);
                int g = box ? 255 : (y * 255 / kCameraHeight);
                int b = box ? 0 : 128;
                if (noisy) {
                    rng = rng * 1664525u + 1013904223u;
                    const int d = int((rng >> 24) & 31) - 16;
                    const int wave = ((x ^ y ^ int(n * 3)) & 31) - 16;
                    r = std::clamp(r + d + wave, 0, 255);
                    g = std::clamp(g + d - wave, 0, 255);
                    b = std::clamp(b + d, 0, 255);
                }
                q[0] = uint8_t(r); q[1] = uint8_t(g); q[2] = uint8_t(b); q[3] = 255;
            }
            g_on->soc.Camera(pic.data());
        }
        return;
    }
    std::lock_guard<std::mutex> lk(g_cameraLock);
    if (!g_cameraNew) return;
    g_cameraNew = false;
    g_on->soc.Camera(g_cameraDark ? nullptr : g_cameraPicture.data());
}

constexpr unsigned kMicSamples = 16384;
int16_t g_mic[kMicSamples];
std::atomic<unsigned> g_micW{ 0 }, g_micR{ 0 };
std::atomic<bool> g_micOn{ false };

void GiveMicrophone() {
    const bool on = g_on->soc.MicrophoneOn();
    g_micOn.store(on);
    unsigned r = g_micR.load(); const unsigned w = g_micW.load();
    int16_t b[256];
    while (r != w) {
        int k = 0;
        for (; k < 256 && r != w; r = (r + 1) % kMicSamples) b[k++] = g_mic[r];
        if (on) g_on->soc.Microphone(b, k);
    }
    g_micR.store(r);
    // Debug (pad.mic.tone): a 440 Hz tone in place of a microphone, in step with the GamePad's own clock.
    static const bool tone = debug::Value("pad.mic.tone") != nullptr;
    static uint64_t given; static bool was;
    if (tone && on) {
        const uint64_t due = Cycles() / 2250u;                      // 48000 a second of 108 MHz
        if (!was || due < given || due - given > 4800u) given = due;
        while (given < due) { int k = 0; for (; k < 256 && given < due; given++) b[k++] = int16_t(8000.0 * std::sin(double(given % 48000u) * 440.0 * 6.283185307179586 / 48000.0)); g_on->soc.Microphone(b, k); }
    }
    was = on;
}

void TakeSound() {
    Sound& sound = g_on->soc.Speaker();
    int16_t b[256 * 2];
    for (int n = sound.Backlog(); n > 0;) {
        const int k = n < 256 ? n : 256;
        sound.Fill(b, k); n -= k;
        unsigned w = g_speakerW.load(); const unsigned r = g_speakerR.load();
        for (int i = 0; i < k; i++) {
            const unsigned nx = (w + 1) % kSpeakerFrames;
            if (nx == r) break;                                     // nobody is listening: lost
            g_speaker[w * 2] = b[i * 2]; g_speaker[w * 2 + 1] = b[i * 2 + 1]; w = nx;
        }
        g_speakerW.store(w);
    }
}

void TakeScreen() {
    static std::vector<uint32_t> fb(kScreenWidth * kScreenHeight);
    if (g_on->uic.poweredOff) std::fill(fb.begin(), fb.end(), 0u); else g_on->soc.Screen().Render(fb.data());
    // The backlight (the screen driver chip's, i2c.cpp). ASSUMPTION: the light is in proportion to the duty the
    // firmware sets. How bright the brightest setting the firmware uses (Screen Brightness 5, duty 0xB7) is in
    // absolute terms is not known; a choice of ours: it is shown at the host's full brightness, like the
    // television's picture, and a lower duty as its share of that (gamma 2.2).
    const int light = g_on->uic.poweredOff ? 0 : g_on->soc.ScreenLight();
    constexpr int kBrightest = 0xB7;
    const uint32_t k = light >= kBrightest ? 256u : uint32_t(std::pow(light / double(kBrightest), 1 / 2.2) * 256.0);
    // Power-Saving Mode (the driver chip's bit, i2c.cpp): the chip lowers the backlight to suit the picture and
    // lifts the pixels by as much, so only what is brighter than the lowered backlight can show loses light.
    // ASSUMPTION, the chip's rule not being known: the backlight goes down to the level that all but the
    // brightest 2 % of the picture stay under, never below 60 %, and follows a new picture over about a quarter
    // of a second. What is seen is each colour held to that level.
    {
        const bool rumble = !g_on->uic.poweredOff && g_on->soc.Rumbling();
        if (rumble != g_rumble.load()) {
            g_rumble.store(rumble);
            static const bool say = debug::Value("pad.rumble") != nullptr;
            if (say) std::printf("[gamepad] rumble %s\n", rumble ? "on" : "off");
        }
    }
    {
        const bool lights = !g_on->uic.poweredOff && g_on->soc.SensorBarOn();
        if (lights != g_sensorBar.load()) {
            g_sensorBar.store(lights);
            static const bool say = debug::Value("pad.ir") != nullptr;
            if (say) std::printf("[gamepad] Sensor Bar lights %s\n", lights ? "on" : "off");
        }
    }
    static float ceiling = 255.0f;
    float want = 255.0f;
    if (light > 0 && g_on->soc.ScreenSaving()) {
        uint32_t hist[256] = {};
        for (uint32_t c : fb) { const uint32_t r = c >> 16 & 0xff, g = c >> 8 & 0xff, b = c & 0xff; hist[r > g ? (r > b ? r : b) : (g > b ? g : b)]++; }
        uint32_t over = 0; int level = 255;
        while (level > 0 && over + hist[level] <= uint32_t(fb.size() / 50)) over += hist[level--];
        want = float(level) < 0.6f * 255.0f ? 0.6f * 255.0f : float(level);
    }
    ceiling += (want - ceiling) * 0.1f;
    const uint32_t top = uint32_t(ceiling + 0.5f);
    // Convert outside any lock and swap into g_screen in O(1) so SetInput()/Screen() never stall.
    static std::vector<uint8_t> staging(kScreenWidth * kScreenHeight * 4);
    constexpr int kPixels = kScreenWidth * kScreenHeight;
    if (k == 256u && top >= 255u) {
        const uint8_t* src = reinterpret_cast<const uint8_t*>(fb.data());
        uint8_t* dst = staging.data();
        int i = 0;
#if defined(__aarch64__)
        const uint8x16_t v255 = vdupq_n_u8(255);
        for (; i + 16 <= kPixels; i += 16) {
            uint8x16x4_t bgra = vld4q_u8(src + i * 4);
            uint8x16x4_t rgba;
            rgba.val[0] = bgra.val[2]; // R
            rgba.val[1] = bgra.val[1]; // G
            rgba.val[2] = bgra.val[0]; // B
            rgba.val[3] = v255;        // A
            vst4q_u8(dst + i * 4, rgba);
        }
#endif
        for (; i < kPixels; i++) {
            const uint32_t c = fb[i];
            uint8_t* o = dst + i * 4;
            o[0] = uint8_t((c >> 16) & 0xff);
            o[1] = uint8_t((c >> 8) & 0xff);
            o[2] = uint8_t(c & 0xff);
            o[3] = 0xff;
        }
    } else {
        uint8_t* dst = staging.data();
        for (int i = 0; i < kPixels; i++) {         // 0xAARRGGBB -> R G B A
            const uint32_t c = fb[i]; uint8_t* o = dst + i * 4;
            const uint32_t r = std::min(c >> 16 & 0xff, top), g = std::min(c >> 8 & 0xff, top), b = std::min(c & 0xff, top);
            o[0] = uint8_t((r * k) >> 8); o[1] = uint8_t((g * k) >> 8); o[2] = uint8_t((b * k) >> 8); o[3] = 0xff;
        }
    }
    {
        std::lock_guard<std::mutex> hold(g_screenLock);
        g_screen.swap(staging);
        g_screenPowered = !g_on->uic.poweredOff;
        g_screenGeneration.fetch_add(1, std::memory_order_release);
    }
    g_screenCv.notify_all();
}

void Thread() {
    host::SetThreadName("GamePad");
    host::SetThreadPerformance();
    // The person switches the GamePad on a little after the console (g_onAfter, seconds of the console's time).
    // Why not at the same moment: this model of the GamePad is ready to join 0.6 s after its power comes on, far
    // sooner than a real one (flash reads, the Wi-Fi chip's start-up and its joining take no time here), and the
    // console's host chip takes its network down and up again about 1 s after the console starts. A GamePad
    // that joined in between is dropped, and its firmware takes that as a failed connection.
    // NOT MODELLED, and the real cure: how long those steps take on the GamePad.
    if (g_startOff) {
        PowerOn(g_startMode);
        g_on->uic.poweredOff = true;
        g_powerReleased = true;
        if (g_on->soc.Radio().LoadWakeMemory(g_dir + "/gamepad_wifi_memory.bin"))
            g_uicKeep.standby = true;
    } else {
        {
            const double after = g_onAfter * 1e6, t0 = HostMicroseconds();
            while (!g_stop.load() && double(world_clock_us()) < after && !(world_clock_us() == 0 && HostMicroseconds() - t0 > 3e6)) NapMicroseconds(1000);
        }
        PowerOn(g_startMode);
    }
    long long cyc = 0, tvHeldUntil = 0, flashAt = 0;
    double lastLedUs = HostMicroseconds();
    double powerHeldMs = 0.0;
    double powerOffLockoutMs = 0.0;
    bool wasPoweredOff = g_on->uic.poweredOff;
    bool blanked = false;
    bool usbWakeArmed = false;
    while (!g_stop.load()) {
        const double nowLedUs = HostMicroseconds();
        const double dtMs = (nowLedUs - lastLedUs) * 1e-3;
        g_uicKeep.leds.Tick(dtMs);
        lastLedUs = nowLedUs;
        Uic& uic = g_on->uic;
        { std::lock_guard<std::mutex> hold(g_lock); uic.input = g_want; }
        int sp = g_special.exchange(-1);
        // The TV button on a GamePad that is running is a button like the others: a bit in the report, and the
        // firmware puts its TV Remote over the picture. Only a GamePad that is off is started by it, in TV
        // remote mode. (SYNC always restarts it, into pairing.)
        if (sp == Uic::kModeTvRemote && !uic.poweredOff) { tvHeldUntil = cyc + kClock / 5; sp = -1; }
        if (cyc < tvHeldUntil) uic.input.extra_buttons |= 0x20;
        if (sp >= 0) {
            host::radio::UsbStaBridge::Instance().StopWakeListen();
            usbWakeArmed = false;
            uic.PressSpecial(sp);
        }
        if (g_nfcChanged.exchange(false)) {
            std::lock_guard<std::mutex> hold(g_lock);
            g_on->nfc.SetDevice(g_nfcDevice);
        }
        if (uic.poweredOff) {
            if (!wasPoweredOff) {
                // Entering Off/Standby from Running (via LVC_ UIC 0x01 or 4 s force-off):
                // require full release of POWER plus a short debounce before booting again.
                g_powerReleased = false;
                powerOffLockoutMs = 800.0;
            }
            wasPoweredOff = true;
            powerHeldMs = 0.0;
            if (powerOffLockoutMs > 0.0) powerOffLockoutMs = std::max(0.0, powerOffLockoutMs - dtMs);
            // Off: nothing runs until POWER is pressed anew, or, in stand-by, until the Wi-Fi chip's filter lets
            // a wake packet from the console through (uic.h says which mode the UIC then starts).
            auto start = [&](int mode, uint8_t param) {
                uic.rebootRequest = mode;
                std::memset(g_uicKeep.subParam, 0, sizeof g_uicKeep.subParam); g_uicKeep.subParam[0] = param;
                g_uicKeep.standby = false;
                usbWakeArmed = false;
                host::radio::UsbStaBridge::Instance().StopWakeListen();
            };
            const bool standby = g_uicKeep.standby;
            if (!(uic.input.power_status & 0x02)) g_powerReleased = true;
            else if (g_powerReleased && powerOffLockoutMs <= 0.0 && uic.rebootRequest < 0) start(standby ? Uic::kModeStandalone : Uic::kModeNormal, standby ? 1 : 0);
            uint8_t own[6], from[6], wkey[16] = {}, lastCh = 36, m[600];
            const bool hasFilter = g_on->soc.Radio().WakeFilter(own, from, wkey, &lastCh);
            const bool listening = g_uicKeep.standby && uic.rebootRequest < 0 && hasFilter;
            if (listening && host::radio::UsbStaBridge::Instance().Active()) {
                if (!usbWakeArmed) {
                    host::radio::UsbStaBridge::Instance().ListenForWake(own, from, wkey, lastCh);
                    usbWakeArmed = true;
                }
                if (host::radio::UsbStaBridge::Instance().TakeWakeHeard() && uic.rebootRequest < 0) {
                    std::fprintf(stderr, "[gamepad] woken by the real Wii U's wake packet\n");
                    start(Uic::kModeStandalone, 0);
                }
            } else {
                if (usbWakeArmed) {
                    host::radio::UsbStaBridge::Instance().StopWakeListen();
                    usbWakeArmed = false;
                }
            }
            for (int n; (n = air_get(AIR_STATION, m, sizeof m)) > 0; ) {
                if (!(listening && m[0] == 'W' && n >= 13 && !std::memcmp(m + 1, from, 6) && uic.rebootRequest < 0)) continue;
                std::fprintf(stderr, "[gamepad] woken by the console's wake packet\n");
                start(Uic::kModeStandalone, 0);
            }
            PublishStatus(dtMs, true, standby, usbWakeArmed, lastCh, hasFilter);
            NapMicroseconds(2000);
        } else {
            wasPoweredOff = false;
            powerOffLockoutMs = 0.0;
            // Real STM8 UIC hardware cuts power if POWER is held continuously for ~4 s
            // (after being released once since boot), even if LVC_ is disconnected or stuck.
            if (!(uic.input.power_status & 0x02)) {
                g_powerReleased = true;
                powerHeldMs = 0.0;
            } else if (g_powerReleased) {
                powerHeldMs += dtMs;
                if (powerHeldMs >= 4000.0) {
                    std::fprintf(stderr, "[gamepad] UIC 4 s power hold -> force power off\n");
                    uic.poweredOff = true;
                    g_uicKeep.standby = false;
                    g_powerReleased = false;
                    powerOffLockoutMs = 800.0;
                    powerHeldMs = 0.0;
                    continue;
                }
            }
            if (usbWakeArmed) {
                host::radio::UsbStaBridge::Instance().StopWakeListen();
                usbWakeArmed = false;
            }
            uint8_t own[6], from[6], lastCh = 36;
            const bool hasFilter = g_on->soc.Radio().WakeFilter(own, from, nullptr, &lastCh);
            PublishStatus(dtMs, false, false, false, lastCh, hasFilter);
            g_on->soc.Run(kSlice);
            cyc += kSlice; g_cycles.store(static_cast<unsigned long long>(cyc));
            {   // pad.state: once a second of the GamePad's time, what its processor is doing
                static const bool on = debug::Value("pad.state") != nullptr; static long long next;
                if (on && cyc >= next) { next = cyc + kClock; g_on->soc.PrintState(stderr, cyc / 108e6); }
            }
            // What the firmware wrote to its flash goes to flash.bin.overlay within 2 s of the GamePad's time (and
            // when it stops), so that a pairing survives a crash of this program.
            if (!g_flash.dirty) flashAt = cyc + 2 * kClock;
            else if (cyc >= flashAt) { g_flash.Save(); flashAt = cyc + 2 * kClock; }
            TakeSound();
            GiveMicrophone();
            GiveCamera();
            KeepPace(cyc);
        }
        if (uic.rebootRequest >= 0) {            // the UIC restarts the system chip in another mode
            const int mode = uic.rebootRequest;
            usbWakeArmed = false;
            std::fprintf(stderr, "[gamepad] the UIC restarts the SoC in mode %d (subParam=%u)\n", mode, g_uicKeep.subParam[0]);
            PowerOff(); PowerOn(mode);
            cyc = 0; tvHeldUntil = 0; flashAt = 0; g_cycles.store(0);
            continue;
        }
        // Follow the LCD scan, including the firmware's adjustments to its last line.
        // Once powered down the scan stops, so publish one final black frame.
        if (uic.poweredOff ? !blanked : g_on->soc.Screen().TakeRefresh()) TakeScreen();
        blanked = uic.poweredOff;
    }
    g_on->soc.PrintSamples();   // (pad.pc.sample: where the processor's time went)
    PowerOff();
}

uint16_t Stick(float v) { const int s = 0x800 + int(v * 0x7ff); return uint16_t(s < 0 ? 0 : s > 0xfff ? 0xfff : s); }

} // namespace

bool Start(const std::string& dir, bool realtime, double onAfter, std::string& error,
           int mode, bool startOff) {
    if (g_started) return true;
    g_startMode = mode;
    g_startOff = startOff;
    g_uicKeep = UicKeep{};
    g_special.store(-1);
    g_dir = dir;
    g_paced = realtime;
    g_onAfter = onAfter;
    provision::EnsureTvCodePartition(dir + "/flash.bin");
    if (!g_flash.Load(dir, error)) return false;
    // Also populate in-memory flash if an existing flash.bin.overlay still has an erased TVcode partition.
    if (g_flash.data.size() >= provision::kTvCodeFlashOffset + 16 &&
        g_flash.data[provision::kTvCodeFlashOffset] == 0xFFu) {
        const auto tvcode = provision::BuildOpenTvCodePartition();
        if (!tvcode.empty() && provision::kTvCodeFlashOffset + tvcode.size() <= g_flash.data.size()) {
            std::memcpy(&g_flash.data[provision::kTvCodeFlashOffset], tvcode.data(), tvcode.size());
            g_flash.dirty = true;
            std::printf("[TVcode] Populated open-source IR code database (%zu bytes) in flash\n", tvcode.size());
        }
    }
    if (const char* b = debug::Value("pad.uic.battery")) Battery(std::atoi(b));
    g_stop.store(false);
    g_thread = std::thread(Thread);
    g_started = true;
    return true;
}

void Stop() {
    if (!g_started) return;
    g_stop.store(true);
    g_screenCv.notify_all();
    g_thread.join();
    g_started = false;
    g_flash.Save();
    g_flash.data.clear();
}

bool Running() { return g_started; }
Status GetStatus() {
    std::lock_guard<std::mutex> hold(g_lock);
    return g_status;
}
uint64_t Cycles() { return g_cycles.load(); }

void SetInput(const Input& in) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_want.buttons = in.buttons & 0xfffe;
    g_want.extra_buttons = uint8_t((in.l3 ? 0x80 : 0) | (in.r3 ? 0x40 : 0));
    g_want.power_status = uint8_t((g_want.power_status & ~0x02) | (in.power ? 0x02 : 0));
    g_want.lx = Stick(in.lx); g_want.ly = Stick(in.ly); g_want.rx = Stick(in.rx); g_want.ry = Stick(in.ry);
    g_want.touch_down = in.touch;
    // Where the finger is; the button controller's model turns it into the panel's reading (uic.cpp, TouchRaw).
    if (in.touch) {
        g_want.tx = uint16_t(std::clamp(in.tx, 0, kScreenWidth - 1));
        g_want.ty = uint16_t(std::clamp(in.ty, 0, kScreenHeight - 1));
    }
}

void Volume(int step) {
    std::lock_guard<std::mutex> hold(g_lock);
    const int v = g_want.volume + step * 0x10;
    g_want.volume = uint8_t(v < 0 ? 0 : v > 0xff ? 0xff : v);
}

void SetVolume(int position) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_want.volume = uint8_t(position < 0 ? 0 : position > 0xff ? 0xff : position);
}

int VolumeSlider() {
    std::lock_guard<std::mutex> hold(g_lock);
    return g_want.volume;
}

void Motion(const int16_t acc[3], const int32_t gyro[3]) {
    std::lock_guard<std::mutex> hold(g_lock);
    for (int i = 0; i < 3; i++) { g_want.acc[i] = acc[i]; g_want.gyro[i] = gyro[i]; }
}

// Maps standard SDL/GamePad sensor frame ([0]=+right, [1]=+out of screen, [2]=+towards player;
// acc in g where flat face-up = (0, +1, 0), rate in rad/s right-handed) into the real Wii U
// GamePad 128-byte UIC HID report layout (bytes 15..29) matching UIC EEPROM calibration:
// - Accelerometer (bytes 15..20, int16 LE, 8192 = 0x2000 counts/g per 0x121E):
//     acc[0] = +towards (+Z), acc[1] = -right (-X), acc[2] = -out (-Y; flat face-up = -8192).
// - Gyroscope (bytes 21..29, s24 LE, 154000 counts per 6 * 200 deg/s = 128.333 counts/(deg/s) per 0x122C):
//     gyro[0] = +roll (+rate[2]), gyro[1] = +pitch (+rate[0]), gyro[2] = +yaw (+rate[1]).
void MotionSensed(const float acc[3], const float rate[3]) {
    constexpr float kPerG = 8192.0f;
    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
    constexpr float kPerRad = kRadToDeg * (154000.0f / 1200.0f);  // 7352.958 counts / (rad/s)
    const float rawAcc[3] = {
         acc[2] * kPerG,
        -acc[0] * kPerG,
        -acc[1] * kPerG,
    };
    const float rawGyro[3] = {
         rate[2] * kPerRad,
         rate[0] * kPerRad,
         rate[1] * kPerRad,
    };
    std::lock_guard<std::mutex> hold(g_lock);
    for (int i = 0; i < 3; i++) {
        g_want.acc[i] = int16_t(std::clamp(rawAcc[i], -32768.0f, 32767.0f));
        g_want.gyro[i] = int32_t(std::clamp(rawGyro[i], -8388608.0f, 8388607.0f));
    }
}
void MotionAtRest() {
    const int16_t acc[3] = { 0, 0, -0x2000 }; const int32_t gyro[3] = { 0, 0, 0 };
    Motion(acc, gyro);
}

void PressSync() { g_special.store(Uic::kModePairing); }
void PressTv() { g_special.store(Uic::kModeTvRemote); }

// Both are bits of the button controller's input report, which the firmware reads (0x11830, 0x11ba0): byte 4
// bit 5 for a plug in the headphone socket, bit 0 for the AC adapter. ASSUMPTIONS: the plug's kind (bits 3
// and 4) is left 0. With the adapter in, the battery level reported is 0 (uic.cpp, BatteryLevel).
void Headphones(bool in) { std::lock_guard<std::mutex> hold(g_lock); g_want.power_status = uint8_t((g_want.power_status & ~0x20) | (in ? 0x20 : 0)); }
bool HeadphonesIn() { std::lock_guard<std::mutex> hold(g_lock); return g_want.power_status & 0x20; }
void Charger(bool in) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_want.power_status = uint8_t((g_want.power_status & ~0x01) | (in ? 0x01 : 0));
    if (!in) g_want.charging = false;
}
bool ChargerIn() { std::lock_guard<std::mutex> hold(g_lock); return g_want.power_status & 0x01; }
void Charging(bool active) { std::lock_guard<std::mutex> hold(g_lock); g_want.charging = active; }

// (uic.cpp says where the level goes and what is assumed about it.)
void Battery(int level) { std::lock_guard<std::mutex> hold(g_lock); g_want.battery_level = uint8_t(std::clamp(level, 1, 6)); }
int BatteryLevel() { std::lock_guard<std::mutex> hold(g_lock); return g_want.battery_level; }

void SetNfcDevice(std::shared_ptr<NfcDevice> device) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_nfcDevice = std::move(device);
    g_nfcChanged.store(true);
}

std::shared_ptr<NfcDevice> GetNfcDevice() {
    std::lock_guard<std::mutex> hold(g_lock);
    return g_nfcDevice;
}

uint64_t ScreenGeneration() { return g_screenGeneration.load(std::memory_order_acquire); }

bool WaitForScreen(uint64_t afterGeneration, int timeoutMs) {
    if (g_screenGeneration.load(std::memory_order_acquire) != afterGeneration) return true;
    std::unique_lock<std::mutex> hold(g_screenLock);
    return g_screenCv.wait_for(hold, std::chrono::milliseconds(timeoutMs), [&] {
        return g_stop.load(std::memory_order_relaxed) ||
               g_screenGeneration.load(std::memory_order_acquire) != afterGeneration;
    }) && g_screenGeneration.load(std::memory_order_acquire) != afterGeneration;
}

bool Screen(uint8_t* rgba) {
    std::lock_guard<std::mutex> hold(g_screenLock);
    std::memcpy(rgba, g_screen.data(), g_screen.size());
    return g_screenPowered;
}

bool CameraOn() { return g_cameraOn.load(std::memory_order_relaxed); }
bool Rumbling() { return g_rumble.load(std::memory_order_relaxed); }
bool SensorBarOn() { return g_sensorBar.load(std::memory_order_relaxed); }
void Camera(const uint8_t* rgbx) {
    std::lock_guard<std::mutex> lk(g_cameraLock);
    g_cameraDark = rgbx == nullptr; g_cameraNew = true;
    if (rgbx) g_cameraPicture.assign(rgbx, rgbx + size_t(kCameraWidth) * kCameraHeight * 4);
}
bool MicrophoneOn() { return g_micOn.load(std::memory_order_relaxed); }
void Microphone(const int16_t* samples, int count) {
    // Gentle 40 Hz DC-blocking high-pass filter + unity gain with a smooth soft-knee limiter above 24000.
    // The host already applies the user's input volume and Wii U Chat (Vidyo AGC + +6 dB DRC mix) applies
    // its own voice gain, so adding extra preamp gain causes normal speech to clip.
    static float hpPrevIn = 0.0f, hpPrevOut = 0.0f;
    constexpr float kKnee = 24000.0f;
    constexpr float kHead = 32400.0f - kKnee;
    unsigned w = g_micW.load(); const unsigned r = g_micR.load();
    for (int i = 0; i < count; i++) {
        const unsigned nx = (w + 1) % kMicSamples;
        if (nx == r) break;
        const float in = float(samples[i]);
        const float hp = in - hpPrevIn + 0.9947f * hpPrevOut;
        hpPrevIn = in; hpPrevOut = hp;
        float v = hp;
        const float av = std::abs(v);
        if (av > kKnee) {
            const float over = av - kKnee;
            const float limited = kKnee + (kHead * over) / (kHead + over);
            v = v >= 0.0f ? limited : -limited;
        }
        g_mic[w] = int16_t(std::clamp(v, -32768.0f, 32767.0f));
        w = nx;
    }
    g_micW.store(w);
}

int Speaker(int16_t* out, int max) {
    unsigned r = g_speakerR.load();
    const unsigned w = g_speakerW.load();
    int n = 0;
    for (; n < max && r != w; n++, r = (r + 1) % kSpeakerFrames) { out[n * 2] = g_speaker[r * 2]; out[n * 2 + 1] = g_speaker[r * 2 + 1]; }
    g_speakerR.store(r);
    return n;
}

} // namespace gamepad
