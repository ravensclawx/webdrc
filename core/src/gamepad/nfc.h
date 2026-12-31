#pragma once
// The NFC reader chip (BCM20791 NCI 1.0 controller) on the GamePad's SPI bus.
// Translates the GamePad firmware's SPI/NCI messages to a pluggable physical gamepad::NfcDevice
// (USB NFC reader supporting NFC-A Type 2 / amiibo and NFC-F FeliCa / Japanese IC payment cards).
#include "gamepad/nfc_device.h"
#include "gamepad/services.h"
#include "soc/spi_device.h"
#include <cstdint>
#include <memory>

namespace gamepad {

class Nfc final : public soc::SpiDevice {
public:
    explicit Nfc(Services& soc);
    ~Nfc() override;

    // The SPI side.
    void Select(bool active) override;
    void Send(uint8_t byte) override;
    uint8_t Receive() override;

    // Periodic poll for physical tag arrival while RF discovery is active.
    void Tick();

    // The chip's interrupt line: low while it has something to be read.
    bool InterruptLow() const;

    // Attach or detach a physical NFC reader backend (null disables external tag detection).
    void SetDevice(std::shared_ptr<NfcDevice> device);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
