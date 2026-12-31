#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
// See uart.h.
#include "debug/switches.h"
#include "gamepad/gamepad.h"
#include "gamepad/ir_device.h"
#include "gamepad/uart.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "host/posix.h"
#if !defined(_WIN32)
#include <termios.h>
#endif
#include <vector>

namespace gamepad {

namespace {

std::mutex g_irDeviceMu;
std::shared_ptr<IrDevice> g_irDevice;

} // namespace

void SetIrDevice(std::shared_ptr<IrDevice> device) {
    std::lock_guard<std::mutex> lk(g_irDeviceMu);
    g_irDevice = std::move(device);
}

std::shared_ptr<IrDevice> GetIrDevice() {
    std::lock_guard<std::mutex> lk(g_irDeviceMu);
    return g_irDevice;
}

struct Uart::Impl {
    Services& soc;

    uint32_t regs[3][0x40 / 4] = {};
    int pty = -1, pty_slave = -1;     /* pad.uart.pty: UART1 on a pseudo-terminal of the host */
#define RXQ (1 << 20)
    std::vector<uint8_t> rxq = std::vector<uint8_t>(RXQ); uint32_t rx_head = 0, rx_n = 0;
    uint64_t tx_count = 0, rx_count = 0;

    void ReceivePoll(void) {
        if (pty < 0 || rx_n > RXQ - 4096) return;
        uint8_t buf[4096];
        ssize_t n = read(pty, buf, sizeof buf);
        for (ssize_t i = 0; i < n; i++) { rxq[(rx_head + rx_n) % RXQ] = buf[i]; rx_n++; }
        rx_count += n > 0 ? uint64_t(n) : 0;
    }

    uint8_t txbuf[4096] = {}; int tx_n = 0;
    void SendFlush(void) {
        int o = 0;
        while (o < tx_n) {
            ssize_t w = write(pty, txbuf + o, tx_n - o);
            if (w > 0) o += (int)w; else if (errno == EAGAIN || errno == EINTR) std::this_thread::sleep_for(std::chrono::microseconds(100)); else break;
        }
        tx_n = 0;
    }

    IrDevice* ActiveIrDevice(std::shared_ptr<IrDevice>& hold) {
        hold = GetIrDevice();
        return hold.get();
    }

    void SendByte(int ch, uint8_t b) {
        tx_count++;
        if (ch == kIr) {
            ir_sent.push_back(b); ir_total++; ir_quiet = 0;
            if (ir_sent.size() >= (1u << 16)) IrFlush();
            std::shared_ptr<IrDevice> hold;
            if (ActiveIrDevice(hold)) {
                ir_pio_tx.push_back(b);
                if (ir_pio_tx.size() >= 1024) IrQueuePeerTx(std::move(ir_pio_tx));
            }
        }
        if (ch == 1 && pty >= 0) { txbuf[tx_n++] = b; if (tx_n == (int)sizeof txbuf) SendFlush(); }
        else if (debug::Value("pad.uart")) fputc(b, stderr);
    }
    void SendBytes(int ch, const uint8_t* data, uint32_t length) {
        if (ch == kIr && length > 0) {
            std::shared_ptr<IrDevice> hold;
            if (ActiveIrDevice(hold)) {
                for (uint32_t i = 0; i < length; i++) {
                    tx_count++;
                    ir_sent.push_back(data[i]); ir_total++; ir_quiet = 0;
                    if (ir_sent.size() >= (1u << 16)) IrFlush();
                    if (debug::Value("pad.uart")) fputc(data[i], stderr);
                }
                IrQueuePeerTx(std::vector<uint8_t>(data, data + length));
                return;
            }
        }
        for (uint32_t i = 0; i < length; i++) SendByte(ch, data[i]);
    }

    /* ---- The infrared port (uart.h). What it sends is kept until the port has been quiet for a while and then
       shown (pad.ir). Outgoing bytes are delivered to the active physical IrDevice (gamepad::SetIrDevice)
       after their wire time. */
    static constexpr int kIr = 2, kIrLine = 5;
    static constexpr size_t kIrRxCap = 65536;
    const bool ir_trace = debug::Value("pad.ir") != nullptr;
    std::vector<uint8_t> ir_sent; uint64_t ir_total = 0; int ir_quiet = 0;
    struct PendingIrTx { uint64_t due; uint32_t baud; uint32_t mode; std::vector<uint8_t> data; };
    std::deque<PendingIrTx> ir_tx_queue;
    std::vector<uint8_t> ir_pio_tx;
    std::deque<uint8_t> ir_rxq;
    void IrQueuePeerTx(std::vector<uint8_t> bytes) {
        if (bytes.empty()) return;
        const double bit = IrBitSeconds();
        const uint32_t baud = bit > 0 ? uint32_t(1.0 / bit + 0.5) : 0u;
        const uint32_t mode = regs[kIr][0x3c / 4];
        const uint64_t delay = SendCycles(kIr, uint32_t(bytes.size()));
        ir_tx_queue.push_back({ soc.Now() + delay, baud, mode, std::move(bytes) });
    }
    void IrPeerTxPump(void) {
        if (!ir_pio_tx.empty()) {
            std::vector<uint8_t> b;
            b.swap(ir_pio_tx);
            IrQueuePeerTx(std::move(b));
        }
        if (ir_tx_queue.empty()) return;
        std::shared_ptr<IrDevice> hold;
        IrDevice* dev = ActiveIrDevice(hold);
        const uint64_t now = soc.Now();
        while (!ir_tx_queue.empty() && now >= ir_tx_queue.front().due) {
            const auto& pkt = ir_tx_queue.front();
            if (dev) dev->Send(pkt.data.data(), uint32_t(pkt.data.size()), pkt.baud, pkt.mode);
            ir_tx_queue.pop_front();
        }
    }
    void IrReceivePoll(void) {
        std::shared_ptr<IrDevice> hold;
        IrDevice* dev = ActiveIrDevice(hold);
        if (!dev) return;
        uint8_t buf[2048];
        for (;;) {
            const uint32_t n = dev->Receive(buf, sizeof buf);
            if (n == 0) break;
            if (ir_trace) {
                fprintf(stderr, "[ir] recv %u bytes:", n);
                for (uint32_t i = 0; i < n && i < 64; i++) fprintf(stderr, " %02x", buf[i]);
                fprintf(stderr, "%s\n", n > 64 ? " ..." : "");
            }
            for (uint32_t i = 0; i < n; i++) {
                if (ir_rxq.size() >= kIrRxCap) ir_rxq.pop_front();
                ir_rxq.push_back(buf[i]);
            }
        }
    }
    /* The remote-control set-up (mode bits 1..0 = 3): the bytes are not framed; each bit, most significant
       first, is one period of the carrier, with the light pulsing through it (1) or dark (0). Seen with the TV
       Remote: 223/31290 and +0x24 = 3, a 38.01 kHz carrier; the firmware sends pieces of 512 bytes, 107.8 ms
       each, the frame period of the common remote-control codes. */
    bool IrRemote(void) const { return (regs[kIr][0x3c / 4] & 3) == 3; }
    double IrBitSeconds(void) const {
        const uint32_t *r = regs[kIr];
        if (!r[0x28 / 4] || !r[0x2c / 4]) return 0;
        const double clock = kPortClockHz * r[0x28 / 4] / r[0x2c / 4];
        return (IrRemote() ? (r[0x24 / 4] ? r[0x24 / 4] : 1) : 16) / clock;
    }
    void IrFlush(void) {
        if (ir_trace && !ir_sent.empty()) {
            const uint32_t *r = regs[kIr];
            const double bit = IrBitSeconds();
            if (IrRemote() && bit > 0) {
                /* The light's on and off times, as a remote-control receiver would see them. */
                fprintf(stderr, "[ir] remote-control light, %zu bytes, carrier %.0f Hz; on/off times in microseconds:", ir_sent.size(), 1 / bit);
                bool lit = true; uint32_t run = 0; int shown = 0;
                for (size_t i = 0; i < ir_sent.size() * 8; i++) {
                    const bool b = (ir_sent[i / 8] >> (7 - i % 8)) & 1;
                    if (i == 0 && !b) { fprintf(stderr, " 0"); shown++; lit = false; }
                    if (b == lit) { run++; continue; }
                    if (shown++ < 140) fprintf(stderr, " %.0f", run * bit * 1e6);
                    lit = b; run = 1;
                }
                if (shown++ < 140) fprintf(stderr, " %.0f", run * bit * 1e6);
                fprintf(stderr, "%s\n", shown > 140 ? " ..." : "");
            } else {
                fprintf(stderr, "[ir] sent %zu bytes (mode %x, %.0f bit/s, line control %x):", ir_sent.size(), r[0x3c / 4], bit > 0 ? 1 / bit : 0.0, r[0x14 / 4]);
                for (size_t i = 0; i < ir_sent.size() && i < 64; i++) fprintf(stderr, " %02x", ir_sent[i]);
                fprintf(stderr, "%s\n", ir_sent.size() > 64 ? " ..." : "");
            }
        }
        ir_sent.clear();
    }
    /* The port's interrupt request, as the driver's handler (0xd3a0) reads it: bit 1 = transmitter empty,
       bit 0 = received data available (only when bytes remain undrained by DMA). */
    bool IrTxPending(void) const { return (regs[kIr][0x08 / 4] & 2) != 0; }
    bool IrRxPending(void) const { return (regs[kIr][0x08 / 4] & 1) != 0 && !ir_rxq.empty(); }
    uint32_t Receive(int ch, uint8_t *data, uint32_t length) {
        if (ch == kIr) {
            IrReceivePoll();
            uint32_t n = 0;
            while (n < length && !ir_rxq.empty()) { data[n++] = ir_rxq.front(); ir_rxq.pop_front(); }
            return n;
        }
        if (ch != 1) return 0;                    /* nothing is connected to port 0 */
        if (!rx_n) ReceivePoll();
        uint32_t n = 0;
        while (n < length && rx_n) { data[n++] = rxq[rx_head]; rx_head = (rx_head + 1) % RXQ; rx_n--; }
        return n;
    }

    uint32_t Read(uint32_t off, int size) {
        int ch = off / 0x40; uint32_t r = off & 0x3f;
        if (ch > 2) return 0;
        switch (r) {
        case 0x00:
            if (ch == 1) { if (!rx_n) ReceivePoll(); if (rx_n) { uint8_t b = rxq[rx_head]; rx_head = (rx_head + 1) % RXQ; rx_n--; return b; } }
            if (ch == kIr) { IrReceivePoll(); if (!ir_rxq.empty()) { uint8_t b = ir_rxq.front(); ir_rxq.pop_front(); return b; } }
            return 0;
        case 0x0c:
            if (ch == kIr) {
                if (IrTxPending()) return 2;
                if (IrRxPending()) return 4;
                return 1;
            }
            return 2;                                       /* TX ready, nothing pending */
        case 0x1c:
            if (ch == 1 && !rx_n) ReceivePoll();
            if (ch == kIr) { IrReceivePoll(); return (!ir_rxq.empty() ? 1u : 0u) | 0x60u; }
            return (ch == 1 && rx_n ? 1 : 0) | 0x60;
        case 0x34:
            if (ch == kIr) {
                IrReceivePoll();
                const uint32_t cnt = uint32_t(std::min<size_t>(ir_rxq.size(), 31u));
                return (regs[ch][r / 4] & ~0x1F00u) | (cnt << 8);
            }
            break;
        }
        return regs[ch][r / 4];
    }
    void Write(uint32_t off, uint32_t val, int size) {
        int ch = off / 0x40; uint32_t r = off & 0x3f;
        if (ch > 2) return;
        if (r == 0x04) { SendByte(ch, (uint8_t)val); if (ch == kIr && IrTxPending()) soc.Raise(kIrLine); return; }
        if (ch == kIr && r == 0x10 && (val & 2u)) {
            /* FCR bit 1: reset receive FIFO (driver calls 0xd456 right before starting a receive). */
            std::shared_ptr<IrDevice> hold;
            if (IrDevice* dev = ActiveIrDevice(hold)) dev->ClearReceive();
            ir_rxq.clear();
        }
        if (ch == kIr && ir_trace && regs[ch][r / 4] != val && r != 0x08 && r != 0x10) { IrFlush(); fprintf(stderr, "[ir] +%02x <- %x\n", r, val); }
        const bool was = ch == kIr && IrTxPending();
        regs[ch][r / 4] = val;
        if (ch == kIr && r == 0x08 && !was && IrTxPending()) soc.Raise(kIrLine);
        if (debug::Value("pad.uart.regs")) fprintf(stderr, "[uart%d] +%02x <- %08x pc=%08x\n", ch, r, val, soc.Pc());
    }

    /* How many processor cycles (108 MHz) the port takes to send n bytes.
       ASSUMPTION: the port counts a 16 MHz clock times (+0x28) / (+0x2C), sixteen counts to a bit and ten bits to
       a byte; in the infrared port's remote-control set-up (+0x24) counts to a bit and eight bits to a byte. It
       rests on two things in the firmware: the infrared driver's table of sixteen settings (0xafdcc), which
       this way gives the serial rates 115200, 96000, 72000, 57600 ... 3000 bit/s exactly, and the remote
       control's setting, which gives 38.01 kHz and makes its 512-byte pieces 107.8 ms long. 0 if not set. */
    static constexpr double kPortClockHz = 16000000.0;
    uint64_t SendCycles(int ch, uint32_t n) {
        if (ch > 2) return 0;
        uint32_t mul = regs[ch][0x28 / 4], div = regs[ch][0x2c / 4];
        if (!mul || !div) return 0;
        const bool remote = ch == kIr && IrRemote();
        const double bit = (remote ? (regs[ch][0x24 / 4] ? regs[ch][0x24 / 4] : 1) : 16) / (kPortClockHz * mul / div);
        return (uint64_t)(n * (remote ? 8 : 10) * bit * kClockHz);
    }
    int ticks = 0;
    void Tick(void) {
        IrPeerTxPump();
        if (++ticks >= 64) {
            ticks = 0;
            ReceivePoll();
            if (tx_n) SendFlush();
            IrReceivePoll();
        }
        if (!ir_sent.empty() && ++ir_quiet >= 4096) IrFlush();
    }

    explicit Impl(Services& soc) : soc(soc) {
        soc.Map(0xf0004c00, 0xc0, "uart", [this](uint32_t off, int size) { return Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { Write(off, val, size); });
        if (!debug::Value("pad.uart.pty")) return;
#if defined(_WIN32)
        fprintf(stderr, "[uart] pad.uart.pty: Windows has no pseudo-terminals; UART1 is not connected (use pad.uart to see what it sends)\n");
#else
        pty = posix_openpt(O_RDWR | O_NOCTTY);
        if (pty < 0 || grantpt(pty) || unlockpt(pty)) { perror("[uart] pty"); pty = -1; return; }
        const char *name = ptsname(pty);
        pty_slave = open(name, O_RDWR | O_NOCTTY);              /* keep one end open; raw mode */
        struct termios t; if (pty_slave >= 0 && !tcgetattr(pty_slave, &t)) { cfmakeraw(&t); tcsetattr(pty_slave, TCSANOW, &t); }
        fcntl(pty, F_SETFL, O_NONBLOCK);
        fprintf(stderr, "[uart] UART1 is on %s\n", name);
        FILE *f = debug::Value("pad.uart.pty.file") ? fopen(debug::Value("pad.uart.pty.file"), "w") : NULL;
        if (f) { fprintf(f, "%s\n", name); fclose(f); }
#endif
    }
    ~Impl() {
        if (pty >= 0) close(pty);
        if (pty_slave >= 0) close(pty_slave);
    }
};

Uart::Uart(Services& soc) : impl_(new Impl(soc)) {}
Uart::~Uart() = default;
void Uart::Tick() { impl_->Tick(); }
void Uart::SendByte(int port, uint8_t byte) { impl_->SendByte(port, byte); }
void Uart::SendBytes(int port, const uint8_t* data, uint32_t length) { impl_->SendBytes(port, data, length); }
uint32_t Uart::Receive(int port, uint8_t* data, uint32_t length) { return impl_->Receive(port, data, length); }
uint64_t Uart::InfraredSent() const { return impl_->ir_total; }
uint64_t Uart::SendCycles(int port, uint32_t bytes) const { return impl_->SendCycles(port, bytes); }

} // namespace gamepad
