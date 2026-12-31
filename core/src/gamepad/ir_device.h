#pragma once
// Hardware boundary: anything placed in front of the GamePad's top infrared transceiver (UART2,
// 0xF0004C80, IRQ 5, DMA device 6). Receives bytes leaving the IR LED (paced by UART2's bit rate)
// and supplies bytes arriving at the IR photodiode.
//
// Connects physical USB infrared transceivers (Irdroid / USB Infrared Toy for 38 kHz TV Remote
// blasting, SigmaTel STIr4200 for SIR IrDA such as Wii Fit U Fit Meter) straight to UART2.
#include <cstdint>

namespace gamepad {

class IrDevice {
public:
    virtual ~IrDevice() = default;
    // Called when bytes finish leaving UART2's IR LED (`baudRate` in bit/s, `mode` = UART2 +0x3C).
    virtual void Send(const uint8_t* data, uint32_t length, uint32_t baudRate, uint32_t mode) = 0;
    // Pulls up to `maxLen` newly arrived bytes from the IR photodiode into `dst`.
    virtual uint32_t Receive(uint8_t* dst, uint32_t maxLen) = 0;
    // Discards buffered unread bytes when the firmware flushes UART2's RX FIFO (+0x10 bit 1).
    virtual void ClearReceive() {}
};

} // namespace gamepad
