// See video_decoder.h.
#include "debug/switches.h"
#include "gamepad/video_decoder.h"
#include "host/platform.h"
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "host/video/ffmpeg_h264.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define VDEC_IRQ 18
#define PIC_W 854
#define PIC_H 480
#define DECODE_CYCLES 108000            /* 1 ms at 108 MHz */

namespace gamepad {

struct VideoDecoder::Impl {
    Services& soc;

    uint32_t vr[0x40 / 4] = {}, er[0x100 / 4] = {};
    uint32_t rp = 0; bool rp_arm = false;
    uint32_t queue[8] = {}; int qn = 0;
    bool running = false, first_pic = false;
    uint32_t events = 0;
    int64_t busy = 0;
    unsigned frame_num = 0, idr_id = 0;
    int trace = 0;                 /* pad.vdec */

    std::vector<uint32_t> decoded = std::vector<uint32_t>(PIC_W * PIC_H);
    std::vector<uint32_t> shown   = std::vector<uint32_t>(PIC_W * PIC_H);
    std::vector<uint32_t> workBuf = std::vector<uint32_t>(PIC_W * PIC_H);
    bool have_decoded = false, have_shown = false;
    unsigned long n_pictures = 0, n_errors = 0;

    // Dedicated hardware VDEC worker thread: decodes H.264 + NEON YUV->BGRA in parallel with the
    // ARM926 CPU (matching the real GamePad's independent VDEC silicon block) so complex frames
    // never stall ARM926 execution, 48 kHz audio ticking, or LCD scan pacing.
    std::mutex decMu;
    std::condition_variable decCv;
    std::thread decThread;
    bool decStop = false;
    bool decBusy = false;
    bool decHasJob = false;
    bool decResultOk = false;
    std::vector<uint8_t> jobBytes;
    bool jobIdr = false;
    unsigned jobFrameNum = 0, jobIdrId = 0;

    void EnsureDecThread() {
        if (decThread.joinable()) return;
        decStop = false;
        decThread = std::thread([this] {
            host::SetThreadName("GamePad-VDEC");
            host::SetThreadPerformance();
            std::unique_lock<std::mutex> lk(decMu);
            for (;;) {
                decCv.wait(lk, [&] { return decStop || decBusy; });
                if (decStop) break;
                const bool idr = jobIdr;
                const unsigned fn = jobFrameNum;
                const unsigned id = jobIdrId;
                const size_t len = jobBytes.size();
                lk.unlock();
                const bool ok = (len > 0) && DecodeInto(jobBytes.data(), len, idr, fn, id, workBuf);
                lk.lock();
                decResultOk = ok;
                decBusy = false;
                decCv.notify_all();
            }
        });
    }

    void WaitDecIdle() {
        if (!decThread.joinable()) return;
        std::unique_lock<std::mutex> lk(decMu);
        decCv.wait(lk, [&] { return !decBusy; });
    }

    void StopDecThread() {
        if (!decThread.joinable()) return;
        {
            std::lock_guard<std::mutex> lk(decMu);
            decStop = true;
        }
        decCv.notify_all();
        decThread.join();
    }

    /* ------------------------------------------------------------ the host's decoder */
    struct Bits { uint8_t *p; size_t n, cap; uint32_t acc; int bits; };
    static void PutByte(Bits *b, uint8_t v) {
        if (b->n == b->cap) { b->cap = b->cap ? b->cap * 2 : 256; b->p = (uint8_t *)realloc(b->p, b->cap); }
        b->p[b->n++] = v;
    }
    static void PutBits(Bits *b, uint32_t v, int n) {
        for (int i = n - 1; i >= 0; i--) {
            b->acc = b->acc << 1 | ((v >> i) & 1);
            if (++b->bits == 8) { PutByte(b, (uint8_t)b->acc); b->acc = 0; b->bits = 0; }
        }
    }
    static void PutUe(Bits *b, uint32_t v) {
        int len = 0; for (uint32_t t = v + 1; t > 1; t >>= 1) len++;
        PutBits(b, 0, len); PutBits(b, v + 1, len + 1);
    }
    static void PutSe(Bits *b, int v) { PutUe(b, v > 0 ? (uint32_t)(2 * v - 1) : (uint32_t)(-2 * v)); }
    static void PutTrailing(Bits *b) { PutBits(b, 1, 1); while (b->bits) PutBits(b, 0, 1); }

    /* The stream's parameter sets, which the GamePad's decoder holds in itself: the encoder sends slices alone. */
    static void BuildParameterSets(Bits *sps, Bits *pps) {
        PutBits(sps, 0x67, 8); PutBits(sps, 77, 8); PutBits(sps, 0, 8); PutBits(sps, 31, 8);   /* main profile, level 3.1 */
        PutUe(sps, 0);                   /* id */
        PutUe(sps, 0);                   /* frame numbers of 4 bits */
        PutUe(sps, 2);                   /* picture order: as decoded */
        PutUe(sps, 1);                   /* one reference picture */
        PutBits(sps, 0, 1);
        PutUe(sps, 864 / 16 - 1); PutUe(sps, 480 / 16 - 1);
        PutBits(sps, 1, 1);                   /* frames only */
        PutBits(sps, 1, 1);
        PutBits(sps, 1, 1); PutUe(sps, 0); PutUe(sps, (864 - PIC_W) / 2); PutUe(sps, 0); PutUe(sps, 0);   /* shown 854 wide */
        /* VUI parameters: declare 0 reorder frames and 1 DPB buffer so every H.264 decoder
           (Android MediaCodec / libavc, Qualcomm hardware, FFmpeg) outputs each frame immediately
           with zero reorder-buffer delay instead of buffering 16 frames (~267 ms). */
        PutBits(sps, 1, 1);              /* vui_parameters_present_flag = 1 */
        PutBits(sps, 0, 1);              /* aspect_ratio_info_present_flag = 0 */
        PutBits(sps, 0, 1);              /* overscan_info_present_flag = 0 */
        PutBits(sps, 0, 1);              /* video_signal_type_present_flag = 0 */
        PutBits(sps, 0, 1);              /* chroma_loc_info_present_flag = 0 */
        PutBits(sps, 0, 1);              /* timing_info_present_flag = 0 */
        PutBits(sps, 0, 1);              /* nal_hrd_parameters_present_flag = 0 */
        PutBits(sps, 0, 1);              /* vcl_hrd_parameters_present_flag = 0 */
        PutBits(sps, 0, 1);              /* pic_struct_present_flag = 0 */
        PutBits(sps, 1, 1);              /* bitstream_restriction_flag = 1 */
        PutBits(sps, 1, 1);              /* motion_vectors_over_pic_boundaries_flag = 1 */
        PutUe(sps, 0);                   /* max_bytes_per_pic_denom = 0 */
        PutUe(sps, 0);                   /* max_bits_per_mb_denom = 0 */
        PutUe(sps, 16);                  /* log2_max_mv_length_horizontal = 16 */
        PutUe(sps, 16);                  /* log2_max_mv_length_vertical = 16 */
        PutUe(sps, 0);                   /* max_num_reorder_frames = 0 */
        PutUe(sps, 1);                   /* max_dec_frame_buffering = 1 */
        PutTrailing(sps);
        PutBits(pps, 0x68, 8);
        PutUe(pps, 0); PutUe(pps, 0);
        PutBits(pps, 1, 1);                   /* CABAC */
        PutBits(pps, 0, 1);
        PutUe(pps, 0);
        PutUe(pps, 0); PutUe(pps, 0);
        PutBits(pps, 0, 1); PutBits(pps, 0, 2);
        PutSe(pps, 32 - 26);             /* QP 32 */
        PutSe(pps, 0);
        PutSe(pps, 0);
        PutBits(pps, 1, 1);                   /* the slice header says how the in-loop filter runs */
        PutBits(pps, 1, 1);                   /* constrained intra prediction */
        PutBits(pps, 0, 1);
        PutTrailing(pps);
    }

    /* A unit's bytes with a 3 after two zeros where a start code could be read. */
    static std::vector<uint8_t> Escape(const uint8_t *p, size_t n) {
        std::vector<uint8_t> out; out.reserve(n + n / 2 + 4); int zeros = 0;
        for (size_t i = 0; i < n; i++) {
            if (zeros >= 2 && p[i] <= 3) { out.push_back(3); zeros = 0; }
            out.push_back(p[i]);
            zeros = p[i] ? 0 : zeros + 1;
        }
        return out;
    }

    /* One picture's slice unit (escaped): the header the GamePad's decoder puts in front, then `data`, the slice's
       CABAC data. */
    static std::vector<uint8_t> BuildSlice(const uint8_t *data, size_t n, bool idr, unsigned fnum, unsigned iid) {
        Bits b = {};
        PutBits(&b, idr ? 0x65 : 0x41, 8);
        PutUe(&b, 0);                             /* first macroblock */
        PutUe(&b, idr ? 7 : 5);                   /* I or P, the same for the whole picture */
        PutUe(&b, 0);
        PutBits(&b, fnum & 15, 4);
        if (idr) PutUe(&b, iid & 0xffff);
        else { PutBits(&b, 0, 1); PutBits(&b, 0, 1); }     /* the default single reference, list as it is */
        if (idr) { PutBits(&b, 0, 1); PutBits(&b, 0, 1); } else PutBits(&b, 0, 1);
        if (!idr) PutUe(&b, 0);                   /* CABAC start tables 0 */
        PutSe(&b, 0);                             /* QP 32 */
        PutUe(&b, 0); PutSe(&b, 0); PutSe(&b, 0);   /* in-loop filter on, no offsets */
        while (b.bits) PutBits(&b, 1, 1);              /* fill to a whole byte with ones */
        for (size_t i = 0; i < n; i++) PutByte(&b, data[i]);
        std::vector<uint8_t> out = Escape(b.p, b.n);
        free(b.p);
        return out;
    }

    /* FFmpeg's decoder; its 4:2:0 picture is made BGRA here with the BT.601 video-range matrix (the stream says
       nothing of its colours; BT.601 is what a decoder assumes for standard-definition video). */
    host::FfH264 dec;
    std::vector<uint8_t> paramSets;          /* Annex B, sent before every picture */
    std::vector<uint8_t> streamBuf;          /* reused per frame */

    bool SessionOpen(void) {
        if (!paramSets.empty()) return true;
        Bits sps = {}, pps = {};
        BuildParameterSets(&sps, &pps);
        const std::vector<uint8_t> s = Escape(sps.p, sps.n), p = Escape(pps.p, pps.n);
        free(sps.p); free(pps.p);
        host::FfH264::Append(paramSets, s.data(), s.size());
        host::FfH264::Append(paramSets, p.data(), p.size());
        return true;
    }

    static uint8_t Clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

    bool DecodeInto(const uint8_t *data, size_t n, bool idr, unsigned fnum, unsigned iid, std::vector<uint32_t>& target) {
        if (!SessionOpen()) return false;
        streamBuf = paramSets;
        const std::vector<uint8_t> nal = BuildSlice(data, n, idr, fnum, iid);
        host::FfH264::Append(streamBuf, nal.data(), nal.size());
        host::FfH264::Frame f;
        if (!dec.Decode(streamBuf.data(), streamBuf.size(), f)) {
            if (trace) fprintf(stderr, "[vdec] FFmpeg's decoder: no picture from a%s picture of %zu bytes\n", idr ? " key" : "", n);
            return false;
        }
        const uint32_t w = f.width < PIC_W ? f.width : PIC_W, h = f.height < PIC_H ? f.height : PIC_H;
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *yr = f.y + size_t(y) * f.yStride;
            uint8_t *dst = reinterpret_cast<uint8_t *>(&target[size_t(y) * PIC_W]);
            uint32_t x = 0;
#if defined(__aarch64__)
            const int16x8_t v16 = vdupq_n_s16(16);
            const int16x8_t v128s16 = vdupq_n_s16(128);
            const int32x4_t v128s32 = vdupq_n_s32(128);
            const uint8x8_t v255 = vdup_n_u8(255);
            const uint8_t *uvRow = f.uv ? (f.uv + size_t(y >> 1) * f.uvStride) : nullptr;
            const uint8_t *uRow = f.uv ? nullptr : (f.u + size_t(y >> 1) * f.uStride);
            const uint8_t *vRow = f.uv ? nullptr : (f.v + size_t(y >> 1) * f.vStride);
            for (; x + 8u <= w; x += 8u) {
                const uint8x8_t y8 = vld1_u8(yr + x);
                uint8x8_t cb8, cr8;
                if (uvRow) {
                    const uint8x8_t uv = vld1_u8(uvRow + x);
                    const uint8x8x2_t uz = vuzp_u8(uv, uv);
                    cb8 = vzip_u8(uz.val[0], uz.val[0]).val[0];
                    cr8 = vzip_u8(uz.val[1], uz.val[1]).val[0];
                } else {
                    uint32_t u4, v4;
                    std::memcpy(&u4, uRow + (x >> 1), 4);
                    std::memcpy(&v4, vRow + (x >> 1), 4);
                    const uint8x8_t u8 = vreinterpret_u8_u32(vdup_n_u32(u4));
                    const uint8x8_t v8 = vreinterpret_u8_u32(vdup_n_u32(v4));
                    cb8 = vzip_u8(u8, u8).val[0];
                    cr8 = vzip_u8(v8, v8).val[0];
                }
                const int16x8_t ys = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), v16);
                const int16x8_t ds = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(cb8)), v128s16);
                const int16x8_t es = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(cr8)), v128s16);
                const int16x4_t yLo = vget_low_s16(ys), yHi = vget_high_s16(ys);
                const int16x4_t dLo = vget_low_s16(ds), dHi = vget_high_s16(ds);
                const int16x4_t eLo = vget_low_s16(es), eHi = vget_high_s16(es);
                const int32x4_t cLo = vaddq_s32(vmull_n_s16(yLo, 298), v128s32);
                const int32x4_t cHi = vaddq_s32(vmull_n_s16(yHi, 298), v128s32);
                const int32x4_t bLo = vshrq_n_s32(vmlal_n_s16(cLo, dLo, 516), 8);
                const int32x4_t bHi = vshrq_n_s32(vmlal_n_s16(cHi, dHi, 516), 8);
                const int32x4_t gLo = vshrq_n_s32(vmlal_n_s16(vmlal_n_s16(cLo, dLo, -100), eLo, -208), 8);
                const int32x4_t gHi = vshrq_n_s32(vmlal_n_s16(vmlal_n_s16(cHi, dHi, -100), eHi, -208), 8);
                const int32x4_t rLo = vshrq_n_s32(vmlal_n_s16(cLo, eLo, 409), 8);
                const int32x4_t rHi = vshrq_n_s32(vmlal_n_s16(cHi, eHi, 409), 8);
                uint8x8x4_t out;
                out.val[0] = vqmovun_s16(vcombine_s16(vqmovn_s32(bLo), vqmovn_s32(bHi)));
                out.val[1] = vqmovun_s16(vcombine_s16(vqmovn_s32(gLo), vqmovn_s32(gHi)));
                out.val[2] = vqmovun_s16(vcombine_s16(vqmovn_s32(rLo), vqmovn_s32(rHi)));
                out.val[3] = v255;
                vst4_u8(dst + 4u * x, out);
            }
#endif
            for (; x < w; x++) {
                int cb, cr;
                if (f.uv) { const uint8_t *c = f.uv + size_t(y / 2) * f.uvStride + (x & ~1u); cb = c[0]; cr = c[1]; }
                else { cb = f.u[size_t(y / 2) * f.uStride + x / 2]; cr = f.v[size_t(y / 2) * f.vStride + x / 2]; }
                const int c = 298 * (int(yr[x]) - 16), d = cb - 128, e = cr - 128;
                dst[4 * x + 0] = Clamp8((c + 516 * d + 128) >> 8);             /* B */
                dst[4 * x + 1] = Clamp8((c - 100 * d - 208 * e + 128) >> 8);   /* G */
                dst[4 * x + 2] = Clamp8((c + 409 * e + 128) >> 8);             /* R */
                dst[4 * x + 3] = 255;
            }
        }
        return true;
    }
    void SessionClose(void) { StopDecThread(); dec.Reset(); paramSets.clear(); }

    /* ------------------------------------------------------------ the registers */
    void UpdateInterrupt(void) {
        if (events & ~(vr[0x30 / 4] >> 16) & 0xff) soc.Raise(VDEC_IRQ);
    }

    void Stop(void) {
        WaitDecIdle();
        decHasJob = false;
        running = false; qn = 0; busy = 0;
    }

    uint32_t Read(uint32_t off, int size) {
        switch (off & ~3u) {
        case 0x2c: return rp;
        case 0x30: return (vr[0x30 / 4] & 0x00ff0000) | events;
        case 0x34: return (vr[0x34 / 4] & ~7u) | (uint32_t)(qn > 7 ? 7 : qn);
        }
        return vr[off / 4];
    }
    void Write(uint32_t off, uint32_t val, int size) {
        if (trace > 1 && (off & ~3u) != 0x30) fprintf(stderr, "[vdec] w +%02x <- %08x (rp %06x, %d waiting)\n", off, val, rp, qn);
        switch (off & ~3u) {
        case 0x00:
            if ((val & (1u << 24)) && qn < 8) queue[qn++] = val & 0x00ffffff;
            return;
        case 0x24:
            if (!val) rp_arm = true;
            else if (rp_arm) { rp = val & 0x00ffffff; rp_arm = false; }
            break;
        case 0x30:
            events &= ~((val >> 8) & 0xff);
            vr[0x30 / 4] = val & 0x00ff0000;
            UpdateInterrupt();
            return;
        }
        vr[off / 4] = val;
    }
    std::function<void(uint32_t, uint32_t)> engineSeen;
    // (bit 0 of the control, the encoder's start, reads back 0: gamepad/camera_encoder.h)
    uint32_t EngineRead(uint32_t off, int size) { return off < 4 ? er[0] & ~1u : er[off / 4]; }
    void EngineWrite(uint32_t off, uint32_t val, int size) {
        if (trace > 1) fprintf(stderr, "[vdec] eng w +%02x <- %08x\n", off, val);
        if ((off & ~3u) == 0x00) {
            if (val & (1u << 17)) Stop();
            if (val & (1u << 16)) {
                WaitDecIdle();
                decHasJob = false;
                running = true; first_pic = true; busy = 0;
                if (trace) fprintf(stderr, "[vdec] started, reading from %06x, %d waiting\n", rp, qn);
            }
            val &= ~(3u << 16);
        }
        if ((off & ~3u) == 0x74 && (val & 0x200)) Stop();
        er[off / 4] = val;
        if (engineSeen) engineSeen(off & ~3u, val);
    }

    uint32_t jobEnd = 0;

    void StartPicture(void) {
        // Peek queue[0] and copy slice bytes out of ARM926 RAM without modifying `qn` or `rp` yet:
        // LVC_ reads +0x2C (rp) and +0x34 (qn) while the picture is decoding and expects them to
        // advance only when VDEC finishes the picture and raises VDEC_IRQ.
        const uint32_t end = queue[0], lo = vr[0x24 / 4] & 0x00ffffff, hi = vr[0x28 / 4] & 0x00ffffff;
        uint32_t startRp = rp;
        if (hi > lo && startRp < lo && startRp + (hi - lo) >= lo && startRp + (hi - lo) < hi) startRp += hi - lo;
        uint32_t a = startRp;
        EnsureDecThread();
        WaitDecIdle();
        jobBytes.clear();
        if (hi > lo && a >= lo && a < hi && end >= lo && end <= hi) {
            while (a != end && jobBytes.size() < 0x40000u) {
                uint8_t *p = soc.Memory(a);
                jobBytes.push_back(p ? *p : 0);
                if (++a >= hi && a != end) a = lo;
            }
        }
        jobEnd = end;
        const bool idr = first_pic;
        unsigned fn = frame_num, iid = idr_id;
        if (!jobBytes.empty()) {
            if (idr) { fn = 0; iid++; } else fn++;
        }
        {
            std::lock_guard<std::mutex> lk(decMu);
            jobIdr = idr;
            jobFrameNum = fn;
            jobIdrId = iid;
            decResultOk = false;
            decBusy = true;
        }
        decHasJob = true;
        decCv.notify_one();
    }

    void FinishPicture(void) {
        WaitDecIdle();
        decHasJob = false;
        if (qn > 0) {
            memmove(queue, queue + 1, sizeof queue - sizeof queue[0]);
            qn--;
        }
        rp = jobEnd;
        first_pic = false;
        if (!jobBytes.empty()) {
            frame_num = jobFrameNum;
            idr_id = jobIdrId;
        }
        const bool ok = decResultOk;
        if (ok) {
            decoded.swap(workBuf);
            have_decoded = true;
            n_pictures++;
            events |= 1;
        } else {
            n_errors++;
            events |= 2;
        }
        if (trace && (jobIdr || !ok || n_pictures % 600 == 0)) {
            fprintf(stderr, "[vdec] picture %lu%s, %zu bytes%s\n", n_pictures, jobIdr ? " (key)" : "", jobBytes.size(), ok ? "" : ": not decoded");
        }
        UpdateInterrupt();
    }

    void Tick(int cycles) {
        if (!running) return;
        if (!decHasJob) {
            if (!qn) return;
            StartPicture();
            busy = DECODE_CYCLES;
            return;
        }
        busy -= cycles;
        if (busy <= 0) FinishPicture();
    }

    /* the display takes the newest decoded picture (O(1) swap, zero 1.6 MB memcpy) */
    void Flip(void) {
        if (!have_decoded) return;
        shown.swap(decoded);
        have_decoded = false;
        have_shown = true;
    }
    const uint32_t *Shown(void) const { return have_shown ? shown.data() : NULL; }

    explicit Impl(Services& soc) : soc(soc) {
        trace = debug::Value("pad.vdec") ? atoi(debug::Value("pad.vdec")) > 1 ? 2 : 1 : 0;
        soc.Map(0xf0008480, 0x40, "vdec", [this](uint32_t off, int size) { return Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { Write(off, val, size); });
        soc.Map(0xf0008c00, 0x100, "veng", [this](uint32_t off, int size) { return EngineRead(off, size); }, [this](uint32_t off, uint32_t val, int size) { EngineWrite(off, val, size); });
    }

    /* the system chip loses power: the host's decoder is given back */
    ~Impl() {
        SessionClose();
    }
};

VideoDecoder::VideoDecoder(Services& soc) : impl_(new Impl(soc)) {}
VideoDecoder::~VideoDecoder() = default;
void VideoDecoder::Tick(int cycles) { impl_->Tick(cycles); }
void VideoDecoder::OnEngineWrite(std::function<void(uint32_t, uint32_t)> seen) { impl_->engineSeen = std::move(seen); }
void VideoDecoder::Flip() { impl_->Flip(); }
const uint32_t* VideoDecoder::Shown() const { return impl_->Shown(); }

} // namespace gamepad
