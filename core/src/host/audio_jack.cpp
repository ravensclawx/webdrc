#include "host/audio_jack.h"

#ifdef __APPLE__
#include <CoreAudio/CoreAudio.h>
#include <cstdint>
#elif defined(_WIN32)
#include <windows.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <filesystem>
#include <fstream>
#include <string>
#endif

namespace host {

bool HostHeadphonesConnected() {
#ifdef __APPLE__
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, &dev) != noErr ||
        dev == kAudioObjectUnknown) {
        return false;
    }

    // 1. Bluetooth audio output (AirPods, Bluetooth headphones)
    UInt32 transport = 0;
    size = sizeof(transport);
    AudioObjectPropertyAddress transAddr{
        kAudioDevicePropertyTransportType,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(dev, &transAddr, 0, nullptr, &size, &transport) == noErr) {
        if (transport == kAudioDeviceTransportTypeBluetooth ||
            transport == kAudioDeviceTransportTypeBluetoothLE) {
            return true;
        }
    }

    // 2. Built-in 3.5 mm headphone jack ('hdpn')
    UInt32 source = 0;
    size = sizeof(source);
    AudioObjectPropertyAddress srcAddr{
        kAudioDevicePropertyDataSource,
        kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(dev, &srcAddr, 0, nullptr, &size, &source) == noErr) {
        if (source == 'hdpn') return true;
        if (source == 'ispk') return false;
    }

    // 3. Generic jack-connected property on external/USB headphone DACs
    UInt32 jack = 0;
    size = sizeof(jack);
    AudioObjectPropertyAddress jackAddr{
        kAudioDevicePropertyJackIsConnected,
        kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectHasProperty(dev, &jackAddr) &&
        AudioObjectGetPropertyData(dev, &jackAddr, 0, nullptr, &size, &jack) == noErr) {
        return jack != 0;
    }
#elif defined(_WIN32)
    // Query default render endpoint's WASAPI form factor (Headphones / Headset)
    static const CLSID kClsidMMDeviceEnumerator = {
        0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
    };
    static const IID kIidIMMDeviceEnumerator = {
        0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
    };
    static const PROPERTYKEY kAudioEndpointFormFactor = {
        { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0
    };
    const HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didInit = SUCCEEDED(initHr);
    bool isHeadphones = false;
    IMMDeviceEnumerator* enumerator = nullptr;
    if (SUCCEEDED(CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                   kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator))) &&
        enumerator) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
            IPropertyStore* store = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(store->GetValue(kAudioEndpointFormFactor, &pv)) && pv.vt == VT_UI4) {
                    isHeadphones = (pv.ulVal == Headphones || pv.ulVal == Headset);
                }
                PropVariantClear(&pv);
                store->Release();
            }
            dev->Release();
        }
        enumerator->Release();
    }
    if (didInit) CoUninitialize();
    return isHeadphones;
#elif defined(__linux__) && !defined(__ANDROID__)
    // Lightweight ALSA HDA codec jack check (zero external runtime dependencies)
    std::error_code ec;
    for (const auto& card : std::filesystem::directory_iterator("/proc/asound", ec)) {
        if (card.path().filename().string().rfind("card", 0) != 0 || !card.is_directory(ec)) continue;
        for (const auto& f : std::filesystem::directory_iterator(card.path(), ec)) {
            if (f.path().filename().string().rfind("codec#", 0) != 0) continue;
            std::ifstream in(f.path());
            std::string line;
            bool inHeadphonePin = false;
            while (std::getline(in, line)) {
                if (line.find("Node 0x") != std::string::npos) inHeadphonePin = false;
                if (line.find("Pin Default") != std::string::npos &&
                    (line.find("HP Out") != std::string::npos || line.find("Headphone") != std::string::npos)) {
                    inHeadphonePin = true;
                }
                if (inHeadphonePin && line.find("Pin-ctls:") != std::string::npos &&
                    line.find("OUT") != std::string::npos && line.find("HP") != std::string::npos) {
                    return true;
                }
            }
        }
    }
#endif
    return false;
}

} // namespace host
