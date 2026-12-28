/*
 * mmaldecode (tools/mmaldecode) against a fake VCHIQ module and a fake
 * MMAL video decoder. The fake "stream" is frame records (a start code and
 * a value); the fake decoder turns each into a picture (Y, U, V filled
 * from the value) laid out as MMAL's I420 (pitch 32-aligned, rows 16-
 * aligned), and the expected list is Adler-32 from 0 of the packed
 * visible picture, as FFmpeg's framecrc. The real callback stub runs (in
 * executable memory) when the fake completes a bulk receive.
 *   - the normal path: several 64 KB pieces by bulk, a short last piece in
 *     the message, EOS, an EFCH that needs no change, every picture right;
 *   - an EFCH to a bigger size: disable, reformat, re-enable, buffers again;
 *   - as the Pi, the fake answers nothing while data it's sending waits for
 *     a receive; and an output buffer numbered 0 is swallowed (a 44 byte
 *     cmd 0 "event", no data), its picture lost, and a disable of the
 *     output never answers (0.6-0.10 on the Pi);
 *   - a decoder that wants buffers before its format change: handed over
 *     after 200 cs anyway;
 *   - a wrong picture: stops there (and with -n goes on and counts);
 *   - a decoder that goes quiet: gives up; an error event: stops;
 *   - every run: component disabled and destroyed, ports disabled,
 *     use/release balanced, service closed, disconnected, stub freed.
 * MP4 input (0.13): a small MP4 written here (two closed GOPs of I P B B
 * P B, a first sample over 64 KB, SPS and PPS only in the avcC). The fake
 * decoder takes each access unit (FRAME_START to FRAME_END) with the pts
 * on its first buffer, wants SPS and PPS before every IDR, keeps a DPB of
 * two and gives pictures out in pts order with their pts (as FFmpeg's
 * mmaldec relies on; as the Pi since 0.14). A FLUSH or a disable of the
 * input drops what it holds and returns the buffers before the reply;
 * after it, nothing until an IDR. Checked: pts and display order, a
 * decoder that returns pts in decode order (caught) or none (matched in
 * order), flush or disable then seek, -t.
 * vcdec (tests/host/vcdec_test.c) includes this file with FAKE_ONLY (no
 * main): a component destroyed and created again is a fresh decoder (as
 * the Pi: VCDecTest 0.1's SeekEnd kept every picture after it), and with
 * rx_late the bulk receives finish a few SWIs after they're queued.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "kernel.h"

int probe_main(int argc, char **argv);
static void pci_open(int rw);
/* SVC mode: PCI_RAMAlloc memory is reachable only here (and by the "VideoCore") */
void probe_svc_copy(void *dst, const void *src, size_t n) { pci_open(1); memcpy(dst, src, n & ~(size_t)3); pci_open(0); }
static int ldm_copies;
void probe_svc_copy_ldm(void *dst, const void *src, size_t n) { ldm_copies++; probe_svc_copy(dst, src, n); }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* (vcdec 0.4.16) MWC (interface level 9) is loaded: MWC_CurrentCore says a worker core while fake_worker; there
   OS_EnterOS isn't entered (it's forwarded to core 0), so the library's SVC copies would fault */
static int fake_worker, fake_mwc_asks;
#define MWC_CURRENTCORE 0x5B159
#define FAKE_ENTER_OS() do { CHECK(!fake_worker, "OS_EnterOS on an MWC worker (faults on the hardware)"); pci_open(1); } while (0)

/* multi: the big per-decoder buffers, a set for each decoder (instance) */
typedef struct {
    uint32_t slowq[32][128];
    uint8_t txq[32][65536];
    uint8_t cur_frame[1 << 16];
    uint8_t au_data[1 << 18];
    uint32_t outq[64][128];
    uint32_t deferred[8][128];
} fake_big;
static fake_big fake_big0, *big = &fake_big0;
#define slowq (big->slowq)
#define txq (big->txq)
#define cur_frame (big->cur_frame)
#define au_data (big->au_data)
#define outq (big->outq)
#define deferred (big->deferred)

#define MAGIC 0x6C616D6Du
#define W 70
#define H 38
#define NFRAMES 9
static _kernel_oserror err = { 1, "fake error" }, empty = { 2, "none" };
static int fake_no_vchiq;                    /* (hwvideo_test) OS_Module 18 finds no VCHIQ: not a Pi */

/* scenario */
static int hijacked, vc_stuck, efch_late, swap_frames, hold_inputs;
/* early_out_ok: output buffers before the first format change accepted (as
   VCDecTest 0.3.8's Start found on a Pi 4; MMALDecode's lost picture was
   buffer 0). The default since vcdec 0.4.9; 0 holds to the old rule 2 */
static int early_out_ok;
/* multi: this decoder doesn't fit in the VideoCore's memory: as one 1080p
   decoder with gpu_mem=64 on the Pi (MMALDecode 0.12): it keeps every
   input buffer, and sends no format change and no picture */
static int vc_full;
#define MAXI 8
static int multi, cur_inst, inst_pictures[MAXI];   /* (multi: below) */
static uint32_t inst_first[MAXI], inst_last[MAXI];   /* (each decoder's first and last picture: the time) */
static int multi_full_way, multi_room = 99;
/* zero copy (tools/smemprobe): the decoder writes its pictures straight into
   memory imported through the SMEM service (as Linux's vc-sm-cma), given by
   handle in each output buffer's data field, and says so (is_zero_copy):
   no bulk transfer. zc_refuse: MMAL_PARAMETER_ZERO_COPY refused */
static int zc_out, zc_refuse, bb_zc;
/* (vcdec 0.4.12) zero copy on the input as well (as Linux: the decoder reads
   each buffer straight from its imported memory, given by handle, and no
   bulk transmit comes); zc_in_refuse: refused there. vt_off: the output's
   VIDEO_VALIDATE_TIMESTAMPS set 0; par_stop: the control port's
   STOP_ON_PAR_COLOUR_CHANGE set 1 (vt_refuse, par_refuse: an older firmware
   that doesn't know them, ENOSYS) */
static int zc_in, zc_in_refuse, zc_in_reads, vt_off, vt_refuse, par_stop, par_refuse, params_other;
static int colour_tagged;                    /* (vcdec 0.4.15) the stream's SPS gives its colours (BT.709): with par_stop,
                                                as the Pi 4, nothing after the first format change until the port is set up again */
static void zc_read(uint32_t handle, void *dst, uint32_t n);
static int zc_bulk_every;                    /* (vcdec 0.4.5) every n'th picture by bulk all the same */
static int zc_this;                          /* the picture being sent comes zero copy */
static int zc_eos_early;
/* (vcdec 0.4.11) zc_stale_after_flush: after an output flush with zero copy,
   the first buffer given back is filled with the last picture made before
   it, at its pts (VCDecTest 0.3.10's Reverse on a Pi 4) */
static int zc_stale_after_flush, stale_due;
static uint64_t stale_pts;                     /* (vcdec 0.4.7) zero copy: the empty EOS back before the last picture */
static uint32_t zc_last_due;                 /* (the last picture then sent on its own, 15 cs later: this time) */
static uint32_t out_data[64];              /* each output buffer's data field, by client_context */
static void zc_write(uint32_t handle, const void *src, uint32_t n);
static int in_pci(uint32_t a, uint32_t n);
static unsigned fake_gpu_mb = 76;          /* gpu_mem, as the firmware says it */
static int inst_decoding_others(void);
static uint32_t held[32]; static int nheld;
static int big_efch, corrupt_at = -1, go_quiet, error_event, long_event, awaiting_reformat;
static int go_quiet_at_close;
static int mp4_mode, pts_fifo, no_pts_back, efch_after_flush, rx_late, recreated, big_efch_at, efch_ever;
static uint32_t first_in_cs;
/* vcdec: a disable that fails; a format change during a flush; ... */
static int fail_out_disable, efch_on_flush, disable_refused, ports_on_at_destroy, crop_too_wide;
/* in_slow: a decoder slower than the host. Input buffers (with their data)
   wait, and one is taken every in_slow dequeues, so the input fills */
static int in_slow, nslow, slow_ticks, slow_max, slow_running;
static uint32_t slowq_len[32];
/* counters */
static int uses, releases, opens, closes, connects, disconnects, freed, created, destroyed, comp_enabled,
           port_on[4], shorts, bulks_tx, bulks_rx, efch_sent, disables_out, flushes, aus, au_pieces_max, idr_dropped;
static uint32_t stub, time_cs;

/* the fake decoder's state */
static uint8_t got_stream[1 << 20];
static uint32_t got_len, pending_tx, pending_tx_ctx;
static uint32_t txq_len[32];
static int ntxq, pending_tx_now;
static uint32_t out_w, out_h, out_size_set;
static uint32_t out_crop_w, out_crop_h;     /* (vcdec 0.4.18) the crop the output port was last set to */
static int open_size_any;                   /* (vcdec 0.4.18) the decoder may be opened at another size than the stream's */
static int out_nv12;                        /* (vcdec 0.4.17) the output port set to NV12: UV interleaved, as the Pi's decoder */
#define ENC_OUT() (out_nv12 ? 0x3231564Eu : 0x30323449u)
static int out_bufs[16], nout, nout_max, frames_made, eos_in, eos_out_sent, need_rx;
static uint32_t rx_len_expected;
#define UNKNOWN 0x8000000000000000ull

static void buffer_back(uint32_t port, uint32_t ctx, uint32_t length, uint32_t flags, uint64_t pts);

/* MP4 mode: access units as they arrive, the DPB, the pictures ready */
typedef struct { uint64_t pts; uint8_t val, idr; } pic_t;
static uint32_t au_n, au_pieces;
static uint64_t au_pts, pending_pts, au_pts_seen[64];
static uint32_t pending_flags;
static int in_au, need_idr, aus_decoded, n_au_pts;
static pic_t dpb[8], ready[64];
static int ndpb, nready, flushed;          /* (flushed: since the start) */
static uint64_t last_out_pts = UNKNOWN;
static int eos_with_data, eos_lost;
static uint64_t max_ready_pts;              /* (the latest picture decoded and not lost) */
static int disc_fixes, disc_seen, comp_cycles, flush_while_off;   /* -D, -C, -M */
static int eos_then_flush;                   /* a flush after EOS had reached the decoder */     /* (the Pi's EOS buffer: the last pts plus a picture's time) */
static uint64_t fifo_pts[64];               /* pts_fifo: the input's pts, in decode order */
static int nfifo;

static void to_ready(int all)
{
    while (ndpb > (all ? 0 : 2)) {          /* the smallest pts first: display order */
        int m = 0;
        for (int i = 1; i < ndpb; i++) if (dpb[i].pts < dpb[m].pts) m = i;
        ready[nready++] = dpb[m];
        if (max_ready_pts == UNKNOWN || dpb[m].pts > max_ready_pts) max_ready_pts = dpb[m].pts;
        dpb[m] = dpb[--ndpb];
    }
}

/* an access unit, whole: Annex B, SPS and PPS before an IDR */
static void decode_au(void)
{
    int sps = 0, pps = 0, idr = 0, slice = 0;
    uint8_t val = 0;
    aus++;
    if (au_pieces > (uint32_t)au_pieces_max) au_pieces_max = (int)au_pieces;
    CHECK(au_n >= 5 && !au_data[0] && !au_data[1] && !au_data[2] && au_data[3] == 1, "an access unit that isn't Annex B");
    for (uint32_t i = 0; i + 4 < au_n; i++) {
        if (au_data[i] || au_data[i + 1] || au_data[i + 2] != 1) continue;
        uint8_t t = au_data[i + 3] & 31;
        if (t == 7) sps = 1;
        if (t == 8) pps = 1;
        if ((t == 1 || t == 5) && !slice) {
            slice = 1;
            idr = t == 5;
            val = au_data[i + 4];
            CHECK(!idr || (sps && pps), "an IDR without SPS and PPS before it");
        }
        i += 2;
    }
    CHECK(slice, "an access unit with no slice");
    if (n_au_pts < 64) au_pts_seen[n_au_pts++] = au_pts;
    if (need_idr && !idr) { idr_dropped++; return; }   /* after a flush: nothing until an IDR */
    need_idr = 0;
    aus_decoded++;
    if (nfifo < 64) fifo_pts[nfifo++] = au_pts;
    dpb[ndpb].pts = au_pts;
    dpb[ndpb].idr = (uint8_t)idr;
    dpb[ndpb++].val = val;
    if (au_pts + 40000 > last_out_pts || last_out_pts == UNKNOWN) last_out_pts = au_pts + 40000;
    to_ready(0);
}

/* a flush (or a disable) of the input: the decoder starts again */
static void slow_return_all(void);

static void decoder_reset(void)
{
    if (eos_in) eos_then_flush = 1;
    in_au = 0; au_n = 0; ndpb = nready = 0; need_idr = 1; eos_in = eos_out_sent = 0; nfifo = 0; flushed = 1;
    while (nheld) buffer_back(1, held[--nheld], 0, 0, UNKNOWN);
    slow_return_all();
    if (efch_after_flush) efch_sent = 0;
}

/* EOS reached the decoder: the DPB is emptied in order - except, as the
   Pi (0.14 to 0.16), after a flush (or disable/enable, or a component
   restart, or DISCONTINUITY) that followed an earlier EOS: then at the
   second EOS the pictures still waiting (its reorder delay, two here) are
   lost, whether EOS came on the last access unit's buffer or on an empty
   one, and the EOS buffer comes back with the last picture's pts plus a
   picture's time. A flush before any EOS drains at the end as normal
   (0.17 on the Pi: Seek and SeekD, EOS held back, 60 of 60; SeekE, EOS
   before the flush, lost two).
   disc_fixes: a decoder for which DISCONTINUITY on the first buffer after
   the flush avoids it (not seen on the Pi yet: to test -D's report). */
static void eos_drain(void)
{
    if (eos_then_flush && !(disc_fixes && disc_seen)) {
        eos_lost += ndpb;
        ndpb = 0;
        last_out_pts = max_ready_pts + 40000;
        return;
    }
    to_ready(1);
}

/* a buffer's data (MP4 mode): to the access unit; FRAME_END: decoded */
static void mp4_piece(const uint8_t *d, uint32_t n)
{
    if (!in_au) return;
    CHECK(au_n + n <= sizeof au_data, "access unit too big");
    if (n) memcpy(au_data + au_n, d, n);
    au_n += n;
    au_pieces++;
    if (pending_flags & 4) { in_au = 0; decode_au(); }
}
static uint32_t outq_len[64];
static int noutq;

static void post(uint32_t type, const void *payload, uint32_t len, uint32_t status)
{
    if (getenv("FAKEDBG")) fprintf(stderr, "post type %u len %u\n", type, len);
    uint32_t *m = outq[noutq];
    memset(m, 0, 512);
    m[0] = MAGIC; m[1] = type; m[4] = status;
    memcpy(m + 6, payload, len);
    outq_len[noutq++] = 24 + len;
}

static void reply(const uint32_t *req, const void *payload, uint32_t len) { post(req[1], payload, len, 0); }

typedef struct { uint32_t magic, comp, port, ctx; } drv_t;

static void buffer_back(uint32_t port, uint32_t ctx, uint32_t length, uint32_t flags, uint64_t pts)
{
    uint32_t b[68];                          /* 272 bytes */
    if (port == 1 && ctx == 0) {             /* as the Pi: a stray cmd 0 event before input buffer 0 */
        uint32_t e0[5] = { 1, 2, 0, 0, 0 };
        post(16, e0, sizeof e0, 0);
    }
    memset(b, 0, sizeof b);
    b[0] = MAGIC; b[1] = 0xC0DE; b[2] = port; b[3] = ctx;
    b[4 + 4 + 4] = 0;                        /* (buffer header) */
    b[8 + 5] = length;                       /* length at buffer header +20 */
    b[8 + 7] = flags;
    b[16] = (uint32_t)pts; b[17] = (uint32_t)(pts >> 32);   /* pts at buffer header +32 (byte 64) */
    if (bb_zc) b[32] = 1;                    /* is_zero_copy (byte 128) */
    post(12, b, sizeof b, 0);
}

/* frames: the value after each 00 00 00 01 */
static int frame_values(uint8_t *v)
{
    int n = 0;
    for (uint32_t i = 0; i + 4 < got_len; i++)
        if (!got_stream[i] && !got_stream[i + 1] && !got_stream[i + 2] && got_stream[i + 3] == 1) v[n++] = got_stream[i + 4];
    return n;
}

static void render(uint8_t val, uint8_t *dst)
{
    uint32_t pw = (out_w + 31) & ~31u, ph = (out_h + 15) & ~15u;
    memset(dst, 0x55, pw * ph * 3 / 2);      /* padding: must not be checksummed */
    for (uint32_t y = 0; y < H; y++) memset(dst + y * pw, val, W);
    if (out_nv12) {                          /* (NV12: U and V side by side, a full pitch a row) */
        for (uint32_t y = 0; y < (H + 1) / 2; y++)
            for (uint32_t x = 0; x < (W + 1) / 2; x++) { dst[pw * ph + y * pw + 2 * x] = val + 1; dst[pw * ph + y * pw + 2 * x + 1] = val + 2; }
        return;
    }
    for (uint32_t y = 0; y < (H + 1) / 2; y++) {
        memset(dst + pw * ph + y * (pw / 2), val + 1, (W + 1) / 2);
        memset(dst + pw * ph + (pw / 2) * (ph / 2) + y * (pw / 2), val + 2, (W + 1) / 2);
    }
}

/* hands out the next picture if there's an output buffer */
static void produce(void)
{
    uint8_t vals[64];
    int n;
    if (need_rx || go_quiet || awaiting_reformat || vc_stuck || vc_full) return;
    /* multi (way 0): a decoder's memory is taken as its stream starts (its
       format change); with none left it waits, keeping its input, until a
       decoder that has it is destroyed (VCDecTest 0.3.3's Multi on the Pi) */
    if (multi && !multi_full_way && !efch_ever && inst_decoding_others() >= multi_room) { if (getenv("MULTIDBG")) fprintf(stderr, "wait %d at %u\n", cur_inst, time_cs); vc_full = 1; return; }
    if (mp4_mode) {                          /* pictures as access units are decoded */
        if (!aus_decoded) return;
        n = frames_made + nready;
    } else {                                 /* the whole stream first */
        if (!eos_in) return;
        n = frame_values(vals);
    }
    if ((!efch_sent && (!efch_late || nout)) ||
        (big_efch_at && frames_made == big_efch_at && efch_sent == 1)) {
        /* the first thing out: a format change (no buffers needed); with
           big_efch_at, a second one part way, to a bigger size */
        uint32_t ev[5 + 256 / 4 + 1];
        uint32_t *fc;
        int midway = efch_sent == 1;
        memset(ev, 0, sizeof ev);
        ev[1] = 3; ev[2] = 0; ev[3] = 0x48434645u; ev[4] = 232;
        fc = &ev[5];
        if (big_efch || midway) { out_w = 200; out_h = 100; }
        fc[0] = ((out_w + 31) & ~31u) * ((out_h + 15) & ~15u) * 3 / 2;   /* size min */
        fc[1] = 1; fc[2] = fc[0]; fc[3] = 3;
        fc[5 + 0] = 3; fc[5 + 1] = ENC_OUT();                            /* format: video, I420 (or as set) */
        fc[13 + 0] = (out_w + 31) & ~31u; fc[13 + 1] = (out_h + 15) & ~15u; /* video width/height */
        fc[13 + 4] = W; fc[13 + 5] = H;                                   /* crop w/h */
        if (crop_too_wide) fc[13 + 4] = fc[13 + 0] + 8;                   /* (wider than a row) */
        post(16, ev, sizeof ev, 0);
        efch_sent = midway ? 2 : 1;
        efch_ever = 1;
        if (big_efch || midway) { awaiting_reformat = 1; return; }   /* nothing more until the port is re-enabled */
        if (colour_tagged && par_stop && !midway) { awaiting_reformat = 1; return; }   /* (the Pi 4, Reel's clip) */
        /* (vcdec 0.4.18) as the Pi 4: a format change to a crop the output port wasn't set to (opened at 1088 for
           1080) gives nothing until the port is set again */
        if (!midway && out_crop_w && (out_crop_w != fc[13 + 4] || out_crop_h != fc[13 + 5])) { awaiting_reformat = 1; return; }
    }
    if (!nout) return;
    if (long_event == 1) {                   /* an event whose data comes by bulk transfer */
        uint32_t ev[5 + 64 + 1];
        memset(ev, 0, sizeof ev);
        ev[1] = 2; ev[3] = 0x48435045u; ev[4] = 300;
        post(16, ev, sizeof ev, 0);
        need_rx = 3; rx_len_expected = 300;  /* its data follows by bulk */
        long_event = 2;
        return;
    }
    if (error_event && frames_made == 2) {
        uint32_t ev[5 + 64 + 1];
        memset(ev, 0, sizeof ev);
        ev[1] = 3; ev[3] = 0x4F525245u;
        post(16, ev, sizeof ev, 0);
        error_event = 0;
        return;
    }
    if (zc_eos_early && zc_out && mp4_mode && eos_in && !eos_out_sent && frames_made == n - 1 && nout >= 2) {
        bb_zc = 1;                           /* (the last picture follows on the next turn) */
        buffer_back(2, (uint32_t)out_bufs[--nout], 0, 1, last_out_pts);
        bb_zc = 0;
        eos_out_sent = 1;
        zc_last_due = time_cs + 15;
        return;
    }
    if (frames_made < n) {
        uint32_t pw = (out_w + 31) & ~31u, ph = (out_h + 15) & ~15u, size = pw * ph * 3 / 2;
        if (out_bufs[nout - 1] == 0 && !hijacked) {
            /* as the Pi (0.6-0.10): a buffer numbered 0 (no buffer, to the
               firmware) becomes a 44 byte cmd 0 "event" with a picture's
               length and no data, the picture is lost with it, and the
               buffer is held: a disable of the output never answers */
            uint32_t e0[5] = { 1, 3, 0, 0, size };
            post(16, e0, sizeof e0, 0);
            nout--;
            hijacked = 1;
            if (mp4_mode) memmove(ready, ready + 1, sizeof ready[0] * (size_t)--nready);
            frames_made++;
            return;
        }
        if (mp4_mode) {
            uint64_t pts = no_pts_back ? UNKNOWN : ready[0].pts;
            uint32_t fl = 4 | (ready[0].idr ? 8 : 0);   /* as the Pi: FRAME_END, and KEYFRAME on an IDR's picture */
            if (pts_fifo) {                  /* the input's pts in the order they came, not the pictures' */
                pts = fifo_pts[0];
                memmove(fifo_pts, fifo_pts + 1, sizeof fifo_pts[0] * (size_t)--nfifo);
            }
            render(ready[0].val, cur_frame);
            memmove(ready, ready + 1, sizeof ready[0] * (size_t)--nready);
            if (frames_made == corrupt_at) cur_frame[5] ^= 1;
            {
                uint32_t ctx = (uint32_t)out_bufs[--nout];
                zc_this = zc_out && !(zc_bulk_every && frames_made % zc_bulk_every == zc_bulk_every - 1);
                if (zc_this) zc_write(ctx < 64 ? out_data[ctx] : 0, cur_frame, size);   /* (straight into its memory) */
                bb_zc = zc_this;
                stale_pts = pts;
                buffer_back(2, ctx, size, fl, pts);
                bb_zc = 0;
            }
            if (multi) {
                if (!inst_pictures[cur_inst]++) inst_first[cur_inst] = time_cs;
                inst_last[cur_inst] = time_cs;
            }
        } else {
            zc_this = 0;
            render(vals[swap_frames && frames_made == 1 ? 2 : swap_frames && frames_made == 2 ? 1 : frames_made], cur_frame);
            if (frames_made == corrupt_at) cur_frame[5] ^= 1;
            buffer_back(2, (uint32_t)out_bufs[--nout], size, 0, UNKNOWN);
        }
        if (!zc_this) { need_rx = 1; rx_len_expected = size; }
        frames_made++;

    } else if (eos_in && !eos_out_sent) {
        bb_zc = zc_out;
        buffer_back(2, (uint32_t)out_bufs[--nout], 0, 1, mp4_mode ? last_out_pts : UNKNOWN);
        bb_zc = 0;
        if (!zc_out) { need_rx = 2; rx_len_expected = 8; }
        eos_out_sent = 1;
    }
}

/* As the Pi: while the VideoCore is sending data by bulk transfer (an
   event's or a picture's) and the host hasn't queued the receive, it
   answers nothing else. Messages wait here until the receive (0.8 sent a
   port disable at such a time, waited for the reply, and never got one). */
static uint32_t deferred_len[8];
static int ndeferred, deferred_ever;

static void take_tx(void);
static void in_data(const uint8_t *src, uint32_t n);
static void in_taken(void);

static void firmware(const uint32_t *m, uint32_t len)
{
    const uint32_t *p = m + 6;
    CHECK(m[0] == MAGIC && len <= 512, "bad message");
    if (vc_stuck) return;                    /* (until the machine is restarted) */
    /* go_quiet_at_close n: once n decoders have been created, an input
       disable, a component disable and a destroy go unanswered (as Reel
       Edit's close after a dozen re-creates, devkit 0.2.18) */
    if (go_quiet_at_close && created >= go_quiet_at_close && (m[1] == 5 || m[1] == 7 || (m[1] == 10 && p[1] == 1 && p[2] == 2)))
        return;
    if (m[1] == 10 && p[1] == 2 && p[2] == 2 && hijacked) { vc_stuck = 1; return; }
    if (in_slow && !slow_running && m[1] == 11 && p[2] == 1 && !need_rx) {   /* an input buffer: waits */
        CHECK(nslow < 32, "too many input buffers waiting");
        memcpy(slowq[nslow], m, len);
        slowq_len[nslow++] = len;
        if (nslow > slow_max) slow_max = nslow;
        return;
    }
    if (need_rx) {
        CHECK(ndeferred < 8, "too many messages while sending");
        if (ndeferred < 8) { memcpy(deferred[ndeferred], m, len); deferred_len[ndeferred++] = len; deferred_ever++; }
        return;
    }
    switch (m[1]) {
    case 4: {
        uint32_t r[5] = { 0, 0xC0DE, 1, 1, 1 };
        if (vc_full == 2) { r[0] = 1; reply(m, r, sizeof r); break; }   /* MMAL_ENOMEM */
        if (created) {                       /* created again: a new decoder, nothing of the old one's */
            in_au = 0; au_n = 0; ndpb = nready = 0; need_idr = 1; eos_in = eos_out_sent = 0; nfifo = 0;
            eos_then_flush = 0; efch_sent = 0; aus_decoded = 0; last_out_pts = max_ready_pts = UNKNOWN;
            efch_ever = 0; first_in_cs = 0;
            zc_out = zc_in = vt_off = par_stop = 0; stale_due = 0;   /* (the old component's: set again, or none) */
            recreated++;
        }
        created++;
        reply(m, r, sizeof r);
        break;
    }
    case 8: {                                /* PORT_INFO_GET */
        uint32_t r[6 + 16 + 8 + 13 + 32];
        memset(r, 0, sizeof r);
        r[1] = 0xC0DE; r[2] = p[1]; r[5] = p[1] - 1;          /* input handle 1, output 2 */
        r[6 + 6] = 1; r[6 + 7] = 2048; r[6 + 9] = 20; r[6 + 10] = 81920;
        reply(m, r, sizeof r);
        break;
    }
    case 9: {                                /* PORT_INFO_SET */
        uint32_t r[6 + 16 + 8 + 13 + 32];
        const uint32_t *port = p + 3, *fmt = p + 3 + 16, *vid = p + 3 + 16 + 8;
        memset(r, 0, sizeof r);
        r[1] = 0xC0DE; r[2] = p[0]; r[5] = p[1] - 1;
        memcpy(&r[6], port, 64); memcpy(&r[6 + 16], fmt, 32); memcpy(&r[6 + 16 + 8], vid, 44);
        if (p[1] == 2) {
            CHECK(fmt[1] == 0x34363248u && ((vid[0] == W && vid[1] == H) || open_size_any) && port[11] == 20 && port[12] == 65536,
                  "input format %08X %ux%u, %u x %u", fmt[1], vid[0], vid[1], port[11], port[12]);
        } else if (p[1] == 3) {
            CHECK((fmt[1] == 0x30323449u || fmt[1] == 0x3231564Eu) && vid[0] % 32 == 0 && vid[1] % 16 == 0, "output format %08X %ux%u", fmt[1], vid[0], vid[1]);
            out_nv12 = fmt[1] == 0x3231564Eu;
            out_crop_w = vid[4]; out_crop_h = vid[5];
            r[6 + 10] = vid[0] * vid[1] * 3 / 2;               /* size recommended */
            out_size_set = port[12];
        }
        reply(m, r, sizeof r);
        break;
    }
    case 6: if (port_on[1] || port_on[2]) comp_cycles++; comp_enabled = 1; { uint32_t r = 0; reply(m, &r, 4); } break;
    case 7: comp_enabled = 0; { uint32_t r = 0; reply(m, &r, 4); } break;
    case 5:
        CHECK((!nout && !port_on[1] && !port_on[2] && !comp_enabled) || disable_refused,
              "destroyed with ports on or holding %d buffers", nout);
        ports_on_at_destroy = port_on[1] | port_on[2] << 1;
        port_on[1] = port_on[2] = comp_enabled = 0;   /* (gone, whatever was on) */
        nout = 0;
        destroyed++; { uint32_t r = 0; reply(m, &r, 4); } break;
    case 10: {                               /* PORT_ACTION */
        uint32_t r = 0, port = p[1];
        CHECK(port == 1 || port == 2, "port action on %u", port);
        CHECK(p[2] >= 1 && p[2] <= 3, "port action %u", p[2]);
        if (p[2] == 1) { port_on[port] = 1; if (port == 2) awaiting_reformat = 0; }
        else if (p[2] == 2 && port == 2 && fail_out_disable) {
            fail_out_disable = 0;
            disable_refused = 1;
            r = 7;                           /* EIO, and the port stays on */
        } else {                               /* 2 disable, 3 flush: the port's buffers back before the reply */
            if (p[2] == 2) port_on[port] = 0;
            else { flushes++; if (!port_on[port]) flush_while_off++; if (port == 2 && zc_out && zc_stale_after_flush && frames_made) stale_due = 1; }
            if (port == 2) {
                if (p[2] == 2) disables_out++;
                while (nout) buffer_back(2, (uint32_t)out_bufs[--nout], 0, 0, UNKNOWN);
                if (p[2] == 3 && efch_on_flush) {   /* a format change (bigger) before the reply */
                    uint32_t ev[5 + 256 / 4 + 1], *fc = &ev[5];
                    memset(ev, 0, sizeof ev);
                    ev[1] = 3; ev[3] = 0x48434645u; ev[4] = 232;
                    out_w = 200; out_h = 100;
                    fc[0] = 224 * 112 * 3 / 2; fc[1] = 1; fc[2] = fc[0]; fc[3] = 3;
                    fc[5 + 0] = 3; fc[5 + 1] = ENC_OUT();
                    fc[13 + 0] = 224; fc[13 + 1] = 112; fc[13 + 4] = W; fc[13 + 5] = H;
                    post(16, ev, sizeof ev, 0);
                    awaiting_reformat = 1;
                    efch_on_flush = 0;
                }
            } else {
                decoder_reset();
            }
        }
        reply(m, &r, 4);
        produce();
        break;
    }
    case 14: {                               /* PORT_PARAMETER_SET: zero copy; (0.4.12) two of Linux's */
        uint32_t r = 0;
        CHECK(p[3] == 12, "parameter &%X: %u bytes", p[2], p[3]);
        if (p[2] == 4 && (p[1] == 1 || p[1] == 2)) {
            CHECK(p[4] == 1, "zero copy %u", p[4]);
            if (p[1] == 2 ? zc_refuse : zc_in_refuse) r = 4;   /* (ENOSYS) */
            else if (p[1] == 2) zc_out = p[4] != 0;
            else zc_in = p[4] != 0;
        } else if (p[2] == 0x20037u && p[1] == 2) {   /* VIDEO_VALIDATE_TIMESTAMPS, on the output */
            CHECK(p[4] == 0, "validate timestamps %u", p[4]);
            if (vt_refuse) r = 4; else vt_off = p[4] == 0;
        } else if (p[2] == 0x20038u && p[1] == 0) {   /* VIDEO_STOP_ON_PAR_COLOUR_CHANGE, on the control port */
            CHECK(p[4] == 1, "stop on par/colour change %u", p[4]);
            if (par_refuse) r = 4; else par_stop = p[4] == 1;
        } else {
            CHECK(0, "parameter &%X on port %u", p[2], p[1]);
            params_other++;
            r = 3;                           /* (EINVAL) */
        }
        CHECK(!port_on[1] && !port_on[2], "parameter &%X set with a port on", p[2]);
        reply(m, &r, 4);
        break;
    }
    case 11: {                               /* BUFFER_FROM_HOST */
        const drv_t *d = (const drv_t *)p;
        uint32_t length = p[8 + 5], flags = p[8 + 7], pim = p[8 + 14 + 10 + 2];
        CHECK(d->magic == MAGIC && d->comp == 0xC0DE, "drvbuf");
        if (d->port == 1) {
            CHECK(port_on[1], "input buffer with the port off");
            if (!first_in_cs) first_in_cs = time_cs;
            if (pim) {
                CHECK(pim == length && length <= 128, "short data %u/%u", pim, length);
                memcpy(got_stream + got_len, (const uint8_t *)&p[8 + 14 + 10 + 3], pim);
                got_len += pim;
                shorts++;
                if (vc_full && nheld < 32) held[nheld++] = d->ctx;
                else buffer_back(1, d->ctx, 0, 0, UNKNOWN);
            } else if (length && zc_in) {    /* (0.4.12) straight from the imported memory (below) */
                pending_tx = length; pending_tx_ctx = d->ctx;
                pending_tx_now = 2;
            } else if (length) {
                pending_tx = length; pending_tx_ctx = d->ctx;
                pending_tx_now = 1;
            } else {
                buffer_back(1, d->ctx, 0, 0, UNKNOWN);
            }
            pending_flags = flags;
            pending_pts = (uint64_t)p[16] | (uint64_t)p[17] << 32;
            if (mp4_mode) {
                CHECK(flags & (2 | 4) || in_au || (flags == 1 && !length), "a buffer outside an access unit (flags &%X)", flags);
                if ((flags & 0x10) && flushed) disc_seen++;   /* -D */
                if (flags & 2) {             /* FRAME_START: the pts is on this one */
                    CHECK(!in_au, "FRAME_START inside an access unit");
                    in_au = 1; au_n = 0; au_pieces = 0; au_pts = pending_pts;
                    CHECK(pending_pts != UNKNOWN, "an access unit with no pts");
                } else {
                    CHECK(pending_pts == UNKNOWN, "a pts on a buffer that doesn't start an access unit");
                }
                if (!length) mp4_piece(NULL, 0);
            }
            if (flags & 1) {
                eos_in = 1;
                eos_with_data = length != 0;
                if (mp4_mode && !pending_tx) eos_drain();
            }
            if (pending_tx_now == 2) {
                static uint8_t zbuf[1 << 16];
                CHECK(length <= sizeof zbuf, "input %u bytes", length);
                if (length > sizeof zbuf) length = sizeof zbuf;
                pending_tx_now = 0;
                zc_read(p[8 + 3], zbuf, length);
                zc_in_reads++;
                in_data(zbuf, length);
                in_taken();
                return;
            }
            if (pending_tx_now && ntxq) { pending_tx_now = 0; take_tx(); return; }
            pending_tx_now = 0;
        } else {
            CHECK(d->port == 2 && port_on[2], "output buffer for port %u (on %d)", d->port, port_on[2]);
            CHECK(p[8 + 4] >= out_size_set, "output alloc_size %u < %u", p[8 + 4], out_size_set);
            /* rule 2: only after the decoder's format change (or 200 cs) */
            CHECK(early_out_ok || efch_ever || (first_in_cs && time_cs - first_in_cs >= 200),
                  "an output buffer before the format change");
            CHECK(nout < 16, "more than 16 output buffers with the decoder");
            if (nout < 16) out_bufs[nout++] = (int)d->ctx;
            if (d->ctx < 64) out_data[d->ctx] = p[8 + 3];   /* (zero copy: the VideoCore handle) */
            CHECK(zc_out || !mp4_mode || in_pci(p[8 + 3], 4), "output buffer %u's data &%X: not memory, without zero copy",
                  d->ctx, p[8 + 3]);
            if (nout > nout_max) nout_max = nout;
            if (stale_due && zc_out && mp4_mode) {   /* (a picture from before the flush, after it) */
                uint32_t size = ((out_w + 31) & ~31u) * ((out_h + 15) & ~15u) * 3 / 2;
                stale_due = 0;
                nout--;
                zc_write(d->ctx < 64 ? out_data[d->ctx] : 0, cur_frame, size);
                bb_zc = 1;
                buffer_back(2, d->ctx, size, 4, stale_pts);
                bb_zc = 0;
            }
        }
        produce();
        break;
    }
    default:
        CHECK(0, "message type %u", m[1]);
    }
}

typedef void stub_fn(uint32_t param, uint32_t reason, uint32_t h);

/* the data for the input buffer whose message has been taken (by bulk
   transmit, or (0.4.12) read from its imported memory) */
static void in_data(const uint8_t *src, uint32_t n)
{
    memcpy(got_stream + got_len, src, n);
    if (mp4_mode) mp4_piece(src, n);
    got_len += n;
}

static void in_taken(void)
{
    if (vc_full) {                           /* (kept: given back by a flush or a disable) */
        CHECK(nheld < 32, "the full decoder's held inputs");
        if (nheld < 32) held[nheld++] = pending_tx_ctx;
    } else if (hold_inputs) {                /* as the Pi with 1080p: input kept until there's enough */
        held[nheld++] = pending_tx_ctx;
        if (nheld >= hold_inputs || eos_in) { while (nheld) buffer_back(1, held[--nheld], 0, 0, UNKNOWN); }
    } else {
        buffer_back(1, pending_tx_ctx, 0, 0, UNKNOWN);
    }
    pending_tx = 0;
    if (mp4_mode && eos_in) eos_drain();
    produce();
}

static void take_tx(void)
{
    uint32_t n = txq_len[0];
    CHECK(pending_tx && n == pending_tx, "transmit %u (expected %u)", n, pending_tx);
    in_data(txq[0], n);
    bulks_tx++;
    memmove(txq[0], txq[1], sizeof txq[0] * (size_t)(ntxq - 1));
    memmove(txq_len, txq_len + 1, sizeof txq_len[0] * (size_t)(ntxq - 1));
    ntxq--;
    in_taken();
}

/* PCI_RAMAlloc: the only memory VCHIQ's bulk transfers handle (it assumes
   physically contiguous); every bulk range must lie inside one block */
#define NBLOCKS 160
static uint32_t pci_lo[NBLOCKS], pci_hi[NBLOCKS];
static int npci_blocks, pci_live, no_pci_mem;
/* each block's physical address (OS_Memory 0), from &20000000 up, a whole
   number of MB each, so every one is below 1 GB (vcdec 0.4.5 imports its
   output buffers by bus address: SMEM; before, 16 MB apart, blocks after
   the 32nd were above it) */
static uint32_t pci_phys[NBLOCKS], pci_phys_next;
static int pci_high, pci_allocs;            /* (vcdec 0.4.14) from the pci_high'th PCI_RAMAlloc on, memory above 1 GB (as a Pi with more might give) */
static void block_made(int b)
{
    if (!b) pci_phys_next = 0x20000000u;
    pci_phys[b] = pci_phys_next;
    pci_phys_next += (pci_hi[b] - pci_lo[b] + 0xFFFFFu) & ~0xFFFFFu;
    CHECK(pci_phys_next <= 0x40000000u, "the fake's blocks reach above 1 GB");
}
/* vcdec's Physical Memory Pools (VCDEC_OUT_PMP): blocks in the same table,
   user readable (never closed). A cached one has a shadow: the "RAM" the
   VideoCore writes; the program sees it only after a cache clean and
   invalidate over the range (as with a real cache that may hold old lines) */
static int pmp_block[NBLOCKS], pmp_area[NBLOCKS], pmp_pages[NBLOCKS], pmp_claimed[NBLOCKS], pmp_mapped[NBLOCKS], pmp_cached[NBLOCKS];
static uint8_t *pmp_shadow[NBLOCKS], *pmp_synced[NBLOCKS];   /* (synced: the program's view at the last clean) */
static int pmp_live, pmp_invalidates, no_pmp, pmp_scattered, pmp_privileged;
static int no_armop;
static int pmp_made;                         /* pools created since the reset */                         /* OS_MMUControl 2 unknown (a RISC OS before 5.23) */
static int recommended;                      /* OS_Memory 12 answered; the claim must come next (PRM) */
static int pmp_top;                          /* a pool's last page at &3FFFF000 (the top page the VideoCore reaches) */
static int rx_abort;                         /* this receive (counting from 1) is aborted */
static uint32_t pmp_next_page = 0x8000;
/* The program's page at &8000, as RISC OS: OS_Memory 12 may recommend it
   (it's only an application page), and claiming it makes the kernel copy
   the program to another page (Service_PagesSafe), which ARMEABISupport
   never hears of. Physical addresses are page numbers * 4096 + 1 MB here,
   so a page number used as an address (or the other way) shows. */
#define FAKE_PHYS(pn) (((uint32_t)(pn) << 12) + 0x100000u)
static uint32_t app_pn = 0x100;              /* (default: low, below the pools) */
static uint32_t rec_first;                   /* OS_Memory 12's last recommendation */
static int app_moves;                        /* claims that took the program's page */
static int old_os_12;                        /* OS_Memory 12 ignores R4-R7 (before RISC OS 5.29) */
static int rec_calls;                        /* OS_Memory 12 calls since the reset */
static int move_on_claim;                    /* every claim moves the program's page anyway */
static void pci_open(int rw)
{
    for (int i = 0; i < npci_blocks; i++)
        if (pci_lo[i] && (!pmp_block[i] || pmp_privileged))
            mprotect((void *)(uintptr_t)pci_lo[i], (pci_hi[i] - pci_lo[i] + 4095) & ~4095u, rw ? PROT_READ | PROT_WRITE : PROT_NONE);
}
static int block_of(uint32_t a)
{
    for (int i = 0; i < npci_blocks; i++)
        if (pci_lo[i] && a >= pci_lo[i] && a < pci_hi[i]) return i;
    return -1;
}
/* the VideoCore writing n bytes at a (a bulk receive) */
static void dma_write(uint32_t a, const void *src, uint32_t n)
{
    int b = block_of(a);
    if (b >= 0 && pmp_block[b]) {
        CHECK(pmp_mapped[b] == pmp_pages[b], "a receive into a pool not all mapped in");
        if (pmp_cached[b]) { memcpy(pmp_shadow[b] + (a - pci_lo[b]), src, n); return; }
        pci_open(1);
        memcpy((void *)(uintptr_t)a, src, n);
        pci_open(0);
        return;
    }
    pci_open(1);
    memcpy((void *)(uintptr_t)a, src, n);
    pci_open(0);
}
/* the kernel's Cache_CleanInvalidateRange (ARMop 21), called in SVC mode:
   what the program wrote since the last clean (dirty) goes out to the
   "RAM" first, then the program sees the RAM (for vcenc's input, which the
   VideoCore reads from RAM; vcdec only reads, so for it only the second) */
static void fake_cci(uint32_t start, uint32_t end)
{
    int b = block_of(start);
    uint32_t o;
    pmp_invalidates++;
    CHECK(b >= 0 && pmp_block[b] && pmp_cached[b] && end <= pci_hi[b] + 63 && end > start, "cache maintenance on &%X..&%X", start, end);
    if (b < 0 || !pmp_block[b]) return;
    if (end > pci_hi[b]) end = pci_hi[b];
    o = start - pci_lo[b];
    pci_open(1);
    for (uint32_t i = 0; i < end - start; i++) {
        uint8_t now = ((uint8_t *)(uintptr_t)start)[i];
        if (now != pmp_synced[b][o + i]) pmp_shadow[b][o + i] = now;   /* (dirty: cleaned) */
    }
    memcpy((void *)(uintptr_t)start, pmp_shadow[b] + o, end - start);
    memcpy(pmp_synced[b] + o, pmp_shadow[b] + o, end - start);
    pci_open(0);
}
/* the VideoCore reading n bytes at a (a bulk transmit): a cached pool's RAM */
static void dma_read(void *dst, uint32_t a, uint32_t n)
{
    int b = block_of(a);
    if (b >= 0 && pmp_block[b] && pmp_cached[b]) { memcpy(dst, pmp_shadow[b] + (a - pci_lo[b]), n); return; }
    pci_open(1);
    memcpy(dst, (const void *)(uintptr_t)a, n);
    pci_open(0);
}
static int in_pci(uint32_t a, uint32_t n)
{
    for (int i = 0; i < npci_blocks; i++)
        if (pci_lo[i] && a >= pci_lo[i] && a + n <= pci_hi[i]) return 1;
    return 0;
}

static void slow_return_all(void)
{
    for (int i = 0; i < nslow; i++) {        /* back unread; their data dropped */
        const uint32_t *p = slowq[i] + 6;
        if (p[8 + 5] && !zc_in) {             /* ((0.4.12) zero copy: no data came) */
            CHECK(ntxq > 0, "a waiting input buffer's data missing");
            if (ntxq > 0) memmove(txq[0], txq[1], sizeof txq[0] * (size_t)(ntxq - 1));
            if (ntxq > 0) memmove(txq_len, txq_len + 1, sizeof txq_len[0] * (size_t)(ntxq - 1));
            if (ntxq > 0) ntxq--;
        }
        buffer_back(1, p[3], 0, 0, UNKNOWN);
    }
    nslow = 0;
}

static void firmware(const uint32_t *m, uint32_t len);

/* in_slow: the next waiting input buffer taken, every in_slow dequeues */
static void slow_tick(void)
{
    uint32_t m[128], l;
    if (!nslow || need_rx || pending_tx || ++slow_ticks < in_slow) return;
    slow_ticks = 0;
    l = slowq_len[0];
    memcpy(m, slowq[0], l);
    memmove(slowq[0], slowq[1], sizeof slowq[0] * (size_t)(nslow - 1));
    memmove(slowq_len, slowq_len + 1, sizeof slowq_len[0] * (size_t)(nslow - 1));
    nslow--;
    slow_running = 1;
    firmware(m, l);
    slow_running = 0;
}

/* rx_late: a receive's data and callback come a few SWIs after it's queued */
static struct { uint32_t addr, len; int kind; uint8_t data[1 << 16]; } lateq[4];
static int nlate, late_ticks;
static void late_rx_finish(void)
{
    if (!nlate || ++late_ticks < 3) return;
    late_ticks = 0;
    if (lateq[0].kind == 1) dma_write(lateq[0].addr, lateq[0].data, lateq[0].len);
    memmove(&lateq[0], &lateq[1], sizeof lateq[0] * (size_t)(nlate - 1));
    nlate--;
    ((void (*)(uint32_t, uint32_t, uint32_t))(uintptr_t)stub)(stub + 64, 4, 0);
}

/* ---- several decoders at once (multi) ----
   Each vcdec has its own RMA stub, VCHIQ service and component. With multi
   set, the fake keeps a decoder's state for each (an instance, made when
   its stub is claimed), and the SWIs naming a service handle (or a stub)
   switch to that decoder's. The memory, the PCI blocks and the pools are
   shared, as on the machine. As the Pi (VCDecTest 0.3.3's Multi,
   gpu_mem=128): every decoder opens, but each takes its memory as its
   stream starts, and multi_room of them have it; one that starts with
   none left keeps its input and sends nothing until one of those is
   destroyed (multi_full_way 0). multi_full_way 1: the decoders from the
   multi_room'th on have their create refused (MMAL_ENOMEM), as the Pi's
   5th 1080p decoder had its output enable refused. */
#define INST_VARS X(hijacked) X(held) X(nheld) X(hold_inputs) X(vc_full) X(awaiting_reformat) X(recreated) \
    X(efch_ever) X(first_in_cs) X(disable_refused) X(ports_on_at_destroy) X(nslow) X(slow_ticks) X(slow_running) \
    X(slowq_len) X(created) X(destroyed) X(comp_enabled) X(port_on) X(efch_sent) X(disables_out) X(stub) X(freed) \
    X(pending_tx) X(pending_tx_ctx) X(txq_len) X(ntxq) X(pending_tx_now) X(out_w) X(out_h) X(out_size_set) \
    X(out_bufs) X(nout) X(nout_max) X(frames_made) X(eos_in) X(eos_out_sent) X(need_rx) X(rx_len_expected) \
    X(au_n) X(au_pieces) X(au_pts) X(pending_pts) X(au_pts_seen) X(pending_flags) X(in_au) X(need_idr) \
    X(aus_decoded) X(n_au_pts) X(dpb) X(ready) X(ndpb) X(nready) X(flushed) X(last_out_pts) X(eos_with_data) \
    X(eos_lost) X(max_ready_pts) X(disc_seen) X(comp_cycles) X(flush_while_off) X(eos_then_flush) X(fifo_pts) \
    X(nfifo) X(outq_len) X(noutq) X(deferred_len) X(ndeferred) X(deferred_ever) X(zc_out) X(out_data) X(zc_last_due) X(zc_in) X(vt_off) X(par_stop)
typedef struct {
#define X(v) __typeof__(v) v;
    INST_VARS
#undef X
} fake_inst;
static fake_inst inst_saved[MAXI], inst_fresh;
static fake_big *inst_big[MAXI];
static int ninst, pmp_owner[NBLOCKS];

static void inst_save(fake_inst *t)
{
#define X(v) memcpy(&t->v, &v, sizeof v);
    INST_VARS
#undef X
}
static void inst_load(const fake_inst *t)
{
#define X(v) memcpy(&v, &t->v, sizeof v);
    INST_VARS
#undef X
}
static void inst_switch(int k)
{
    if (k == cur_inst) return;
    inst_save(&inst_saved[cur_inst]);
    inst_load(&inst_saved[k]);
    big = inst_big[k];
    cur_inst = k;
}
/* a stub claimed: the first decoder is the state there is; each after it a fresh one */
static void inst_new(void)
{
    int k;
    if (!ninst) { inst_save(&inst_fresh); inst_big[0] = &fake_big0; ninst = 1; cur_inst = 0; return; }
    CHECK(ninst < MAXI, "more than %d decoders", MAXI);
    if (ninst >= MAXI) return;
    k = ninst++;
    if (!inst_big[k] && !(inst_big[k] = calloc(1, sizeof *inst_big[k]))) { CHECK(0, "no memory"); return; }
    inst_save(&inst_saved[cur_inst]);
    inst_load(&inst_fresh);
    big = inst_big[k];
    cur_inst = k;
    if (k >= multi_room && multi_full_way) vc_full = 2;   /* (way 1: its create refused) */
}
static int inst_by_stub(uint32_t a)
{
    for (int k = 0; k < ninst; k++)
        if ((k == cur_inst ? stub : inst_saved[k].stub) == a) return k;
    return -1;
}
static int inst_freed(int k) { return k == cur_inst ? freed : inst_saved[k].freed; }
/* the other decoders that have their memory (started, and not destroyed since) */
static int inst_decoding_others(void)
{
    int n = 0;
    for (int k = 0; k < ninst; k++)
        if (k != cur_inst && inst_saved[k].efch_ever && inst_saved[k].created > inst_saved[k].destroyed) n++;
    return n;
}
/* a waiting decoder: on, once there's room (its kept input back) */
static void inst_wake(void)
{
    if (vc_full != 1 || multi_full_way || inst_decoding_others() >= multi_room || !created || created == destroyed) return;
    vc_full = 0;
    if (getenv("MULTIDBG")) fprintf(stderr, "wake %d at %u\n", cur_inst, time_cs);
    while (nheld) buffer_back(1, held[--nheld], 0, 0, UNKNOWN);
    produce();
}
static void inst_reset(void)
{
    if (ninst) inst_switch(0);
    ninst = 0; cur_inst = 0; big = &fake_big0;
    memset(inst_pictures, 0, sizeof inst_pictures);
}
/* multi: every decoder closed and everything freed */
__attribute__((unused)) static void multi_cleaned(const char *what)
{
    CHECK(uses == releases, "%s: use/release %d/%d", what, uses, releases);
    CHECK(opens == closes && connects == disconnects, "%s: open/close %d/%d, connect %d/%d", what, opens, closes, connects,
          disconnects);
    CHECK(pci_live == 0 && pmp_live == 0, "%s: %d PCI blocks, %d pools left", what, pci_live, pmp_live);
    for (int k = 0; k < ninst; k++) {
        inst_switch(k);
        CHECK(freed == 1 && !comp_enabled && !port_on[1] && !port_on[2] && created == destroyed,
              "%s: decoder %d: freed %d, left enabled (%d %d %d), created %d destroyed %d", what, k, freed, comp_enabled,
              port_on[1], port_on[2], created, destroyed);
    }
    npci_blocks = 0;
    memset(pmp_block, 0, sizeof pmp_block);
}

/* ---- the SMEM service (Linux's vc-sm-cma): memory imported by bus
   address (the uncached alias &C0000000 + physical), a handle back ----
   Each decoder (vcdec 0.4.5) opens its own: handle 0x5ED | slot << 16.
   smem_present 0: no such service; smem_refuse_import: handle 0 back;
   smem_chatty: a reply to each FREE, and messages of the VideoCore's own
   (top bit of the transaction set) after it and before each import's
   reply, as the real one may send.
   smem_is_open: services open now */
#define SMEM_HANDLE 0x5EDu
#define SMEM_SLOTS 8
static int smem_refuse_nth, smem_asked;      /* (vcdec 0.4.12) only the n'th import asked for refused (from 1) */
static int smem_present = 1, smem_refuse_import, smem_chatty, smem_is_open, smem_imports, smem_frees, smem_dropped;
static struct { int open, uses, nq; uint32_t q[8][8], qlen[8]; } smem_slot[SMEM_SLOTS];
static struct { uint32_t bus, size, h; int live; } smem_imp[256];   /* (the fake's own limit; vc-sm-cma has none such: vcdec 0.4.12 imports 20 input buffers each) */
static int nsmem_imp;
static uint32_t smem_next_h;
/* (vcdec 0.4.6) the program's one SMEM service has its own VCHIQ
   connection and a 76-byte RMA block for its callback (a decoder's is 80,
   MMALDecode's 72:
   that's how this tells them apart) */
static uint32_t smem_stub;
static int smem_stubs_claimed, smem_stubs_freed;

/* the program's memory at a bus address (as OS_Memory 0 gave it out), or 0 */
static uint32_t bus_to_logical(uint32_t bus, uint32_t n)
{
    uint32_t phys = bus & 0x3FFFFFFFu;
    if ((bus >> 30) != 3) return 0;
    for (int b = 0; b < npci_blocks; b++) {
        uint32_t base = pmp_block[b] && pmp_top ? 0x40000000u - (pci_hi[b] - pci_lo[b]) : pci_phys[b];   /* (as OS_Memory 0) */
        if (pci_lo[b] && phys >= base && phys + n <= base + (pci_hi[b] - pci_lo[b])) return pci_lo[b] + (phys - base);
    }
    return 0;
}

static void zc_write(uint32_t handle, const void *src, uint32_t n)
{
    for (int i = 0; i < nsmem_imp; i++)
        if (smem_imp[i].live && smem_imp[i].h == handle) {
            uint32_t a = bus_to_logical(smem_imp[i].bus, n);
            CHECK(n <= smem_imp[i].size && a, "zero copy: %u bytes into handle &%X (%u bytes)", n, handle, smem_imp[i].size);
            if (a && n <= smem_imp[i].size) dma_write(a, src, n);
            return;
        }
    CHECK(0, "zero copy into handle &%X, which isn't an imported buffer", handle);
}

static void zc_read(uint32_t handle, void *dst, uint32_t n)
{
    for (int i = 0; i < nsmem_imp; i++)
        if (smem_imp[i].live && smem_imp[i].h == handle) {
            uint32_t a = bus_to_logical(smem_imp[i].bus, n);
            CHECK(n <= smem_imp[i].size && a, "zero copy: %u bytes from handle &%X (%u bytes)", n, handle, smem_imp[i].size);
            if (a && n <= smem_imp[i].size) dma_read(dst, a, n);
            else memset(dst, 0, n);
            return;
        }
    CHECK(0, "zero copy from handle &%X, which isn't an imported buffer", handle);
    memset(dst, 0, n);
}

static void smem_reply(int k, uint32_t w0, uint32_t w1)
{
    CHECK(smem_slot[k].nq < 8, "SMEM reply queue");
    if (smem_slot[k].nq >= 8) return;
    smem_slot[k].q[smem_slot[k].nq][0] = w0; smem_slot[k].q[smem_slot[k].nq][1] = w1;
    smem_slot[k].qlen[smem_slot[k].nq++] = 8;
}

static _kernel_oserror *smem_swi(int n, uint32_t *R)
{
    int k = (int)(R[0] >> 16);
    CHECK(k < SMEM_SLOTS && smem_slot[k].open, "SMEM SWI &%X on handle &%X: not open", n, R[0]);
    if (k >= SMEM_SLOTS || !smem_slot[k].open) return &err;
    switch (n) {
    case 0x5920D: smem_slot[k].uses++; return NULL;
    case 0x5920E: smem_slot[k].uses--; return NULL;
    case 0x59209:
        smem_slot[k].open = 0; smem_is_open--;
        smem_dropped += smem_slot[k].nq;   /* (left unread: fine, as Linux) */
        return NULL;
    case 0x59205: {
        const uint32_t *m = (const uint32_t *)(uintptr_t)R[1];
        CHECK(smem_slot[k].uses > 0, "SMEM: a message while not in use");
        CHECK(!(m[1] & 0x80000000u), "SMEM: transaction &%X has the VideoCore's bit", m[1]);
        if (m[0] == 8) {                     /* IMPORT {type, addr, size, kernel_id, allocator, name[32]} */
            uint32_t h = 0;
            int i;
            CHECK(R[2] == 8 + 20 + 32 && m[2] == 1, "SMEM import: %u bytes, type %u", R[2], m[2]);
            CHECK(bus_to_logical(m[3], m[4]), "SMEM import of bus &%08X (%u bytes): not the program's memory", m[3], m[4]);
            for (i = 0; i < nsmem_imp && smem_imp[i].live; i++) {}
            CHECK(i < 256, "SMEM: more than 256 imports live");
            smem_asked++;
            if (!smem_refuse_import && smem_asked != smem_refuse_nth && i < 256) {
                h = 0x1000u + smem_next_h++;   /* (never the same twice) */
                smem_imp[i].bus = m[3]; smem_imp[i].size = m[4]; smem_imp[i].h = h; smem_imp[i].live = 1;
                if (i == nsmem_imp) nsmem_imp++;
                smem_imports++;
            }
            if (smem_chatty) smem_reply(k, 0x80000000u | m[1], 0x0BAD);   /* (one of its own first) */
            smem_reply(k, m[1], h);
        } else if (m[0] == 4) {              /* FREE {handle, mem}: no reply expected (as Linux) */
            int found = 0;
            for (int i = 0; i < nsmem_imp; i++)
                if (smem_imp[i].live && smem_imp[i].h == m[2]) { smem_imp[i].live = 0; found = 1; smem_frees++; }
            CHECK(found, "SMEM free of &%X: not imported", m[2]);
            if (smem_chatty) { smem_reply(k, m[1], 0); smem_reply(k, 0x80000000u | m[1], m[2]); }
        } else {
            CHECK(0, "SMEM message type %u", m[0]);
        }
        return NULL;
    }
    case 0x59204:
        if (!smem_slot[k].nq) return &empty;
        memcpy((void *)(uintptr_t)R[1], smem_slot[k].q[0], smem_slot[k].qlen[0]);
        R[2] = smem_slot[k].qlen[0];
        memmove(smem_slot[k].q[0], smem_slot[k].q[1], sizeof smem_slot[k].q[0] * (size_t)(smem_slot[k].nq - 1));
        memmove(smem_slot[k].qlen, smem_slot[k].qlen + 1, sizeof smem_slot[k].qlen[0] * (size_t)(smem_slot[k].nq - 1));
        smem_slot[k].nq--;
        return NULL;
    }
    CHECK(0, "SWI &%X on the SMEM service", n);
    return &err;
}

/* (vcdec 0.4.13) a message the VideoCore sends on its own, on the first open SMEM service */
__attribute__((unused)) static int smem_push_own(uint32_t w0, uint32_t w1)
{
    for (int k = 0; k < SMEM_SLOTS; k++)
        if (smem_slot[k].open) { smem_reply(k, w0, w1); return 1; }
    return 0;
}

/* every import freed, the service closed */
__attribute__((unused)) static int smem_live(void)
{
    int n = 0;
    for (int i = 0; i < nsmem_imp; i++) n += smem_imp[i].live;
    return n;
}

/* vcenc_test: its fake encoder takes the messages and bulk transfers (and
   the rest is this file's) */
static int (*swi_hook)(int n, _kernel_swi_regs *r, _kernel_oserror **e);

_kernel_oserror *probe_swi(int n, _kernel_swi_regs *r)
{
    uint32_t *R = (uint32_t *)r->r;
    _kernel_oserror *he = NULL;
    if ((n == 0x59204 || n == 0x59205 || n == 0x59209 || n == 0x5920D || n == 0x5920E) && (R[0] & 0xFFFF) == SMEM_HANDLE)
        return smem_swi(n, R);
    if (n == 0x1E && R[0] == 18)             /* (hwvideo) a module looked up: only VCHIQ, unless fake_no_vchiq */
        return (fake_no_vchiq || strcmp((const char *)(uintptr_t)R[1], "VCHIQ")) ? &err : NULL;
    if (n == 0x1E && R[0] == 6 && R[3] == 76) {   /* the SMEM service's RMA block */
        void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(!smem_stub, "a second SMEM RMA block while one is live");
        smem_stub = R[2] = (uint32_t)(uintptr_t)p;
        smem_stubs_claimed++;
        return NULL;
    }
    if (n == 0x1E && R[0] == 7 && smem_stub && R[2] == smem_stub) {
        CHECK(!smem_is_open, "the SMEM RMA block freed with the service open");
        smem_stub = 0;
        smem_stubs_freed++;
        return NULL;
    }
    if (n == 0x6E && smem_stub && R[1] == smem_stub) return NULL;
    if (multi) {                             /* the decoder this SWI is about */
        if (n == 0x59203 || n == 0x59204 || n == 0x59205 || n == 0x59209 || n == 0x5920D || n == 0x5920E || n == 0x5920F) {
            int k = (int)(R[0] >> 16);
            CHECK((R[0] & 0xFFFF) == 0x5E7 && k < ninst, "SWI &%X: handle &%X", n, R[0]);
            if ((R[0] & 0xFFFF) == 0x5E7 && k < ninst) { inst_switch(k); if (n == 0x59204) inst_wake(); }
        } else if (n == 0x1E && R[0] == 7) {
            int k = inst_by_stub(R[2]);
            if (k >= 0) inst_switch(k);
        } else if (n == 0x1E && R[0] == 6) {
            inst_new();
        } else if (n == 0x6E) {
            int k = inst_by_stub(R[1]);
            if (k >= 0) inst_switch(k);
        } else if (n == 0x66 && R[0] == 0) {
            int k = inst_by_stub(R[6] - 72);
            if (k >= 0) inst_switch(k);
        }
        CHECK(!rx_late && !in_slow, "multi with rx_late or in_slow");
    }
    if (n == 0x42 || n == 0x59204) late_rx_finish();
    if (n == 0x59204) slow_tick();
    if (n == 0x59204 && zc_last_due && (int32_t)(time_cs - zc_last_due) >= 0 && (R[0] & 0xFFFF) == 0x5E7) {
        zc_last_due = 0;
        produce();
    }
    if (swi_hook && swi_hook(n, r, &he)) return he;
    switch (n) {
    case 0x42: R[0] = time_cs++; return NULL;
    case 0x29:                                 /* OS_FSControl 37 (hwvideo 0.4.1's coda): Choices: isn't there; the rest as given */
        CHECK(R[0] == 37, "OS_FSControl %u", (unsigned)R[0]);
        if (!strncmp((const char *)(uintptr_t)R[1], "Choices:", 8)) return &err;
        snprintf((char *)(uintptr_t)R[2], (size_t)R[5], "%s", (const char *)(uintptr_t)R[1]);
        R[5] -= strlen((const char *)(uintptr_t)R[1]) + 1;
        return NULL;
    case 0x591C5: {                          /* BCMSupport_SendTempPropertyBuffer: VC memory */
        uint32_t *b = (uint32_t *)(uintptr_t)R[0];
        CHECK(b[2] == 0x00010006, "property tag %08X", b[2]);
        b[1] = 0x80000000u; b[5] = 0x3B400000; b[6] = fake_gpu_mb << 20;
        return NULL;
    }
    case 0x1E:
        if (R[0] == 6) {
            void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            stub = (uint32_t)(uintptr_t)p;
            R[2] = stub;
            if (!multi) freed = 0;           /* (a new block: VCEncTest -A's second encoder after the first's went) */
            return NULL;
        }
        if (R[0] == 7) { freed++; CHECK(R[2] == stub, "freed another block"); return NULL; }
        break;
    case 0x66: {                             /* OS_DynamicArea: vcdec's pools */
        int b = -1;
        if (R[0] == 2 && R[1] == 5) { R[4] = 0x100180; return NULL; }   /* the RAM disc (a PMP) */
        if (R[0] != 0)
            for (int i = 0; i < npci_blocks; i++) if (pci_lo[i] && pmp_block[i] && pmp_area[i] == (int)R[1]) b = i;
        if (R[0] == 0) {
            void *p;
            CHECK(!recommended, "a dynamic area made between OS_Memory 12 and the claim of its pages");
            CHECK((R[4] & 0x100) && (R[4] & (1u << 20)) && !(R[4] & 0x40F) && R[2] == 0 && R[9] && R[5] == R[9] << 12,
                  "pool flags &%X, sizes %u %u %u", R[4], R[2], R[5], R[9]);
            CHECK(R[6] == stub + 72 && ((uint32_t *)(uintptr_t)stub)[18] == 0xe1a0f00eu, "pool handler");
            if (no_pmp) return &err;
            if (npci_blocks >= NBLOCKS) { CHECK(0, "the fake's block table is full"); return &err; }
            p = mmap(NULL, R[5], pmp_privileged ? PROT_NONE : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            b = npci_blocks++;
            pci_lo[b] = (uint32_t)(uintptr_t)p; pci_hi[b] = pci_lo[b] + R[5];
            block_made(b);
            pmp_block[b] = 1; pmp_area[b] = 300 + b; pmp_owner[b] = multi ? cur_inst : 0; pmp_pages[b] = (int)R[9]; pmp_claimed[b] = pmp_mapped[b] = 0;
            pmp_cached[b] = -1; pmp_shadow[b] = malloc(R[5]); pmp_synced[b] = malloc(R[5]);
            memset(pmp_shadow[b], 0xEE, R[5]); memset(pmp_synced[b], 0xEE, R[5]);   /* (RAM as the cache) */
            pci_open(1);
            memset(p, 0xEE, R[5]);           /* ("cache" contents: old) */
            pci_open(0);
            pmp_live++;
            pmp_made++;
            R[1] = (uint32_t)pmp_area[b]; R[3] = pci_lo[b];
            return NULL;
        }
        CHECK(b >= 0, "OS_DynamicArea %u on area %u, not a pool", R[0], R[1]);
        if (b < 0) return &err;
        if (R[0] == 21 || R[0] == 22) {      /* claim/release; map/unmap */
            const uint32_t *l = (const uint32_t *)(uintptr_t)R[2];
            for (uint32_t j = 0; j < R[3]; j++, l += 3) {
                CHECK(l[0] < (uint32_t)pmp_pages[b], "pool page %u", l[0]);
                if (R[0] == 21) {
                    if (l[1] == 0xFFFFFFFFu) { if (pmp_claimed[b]) pmp_claimed[b]--; continue; }
                    CHECK(recommended, "pages claimed that OS_Memory 12 didn't just recommend");
                    if (j + 1 == R[3]) recommended = 0;
                    CHECK(l[1] == rec_first + l[0] && (l[2] & 0x8000), "claimed page %u, flags &%X", l[1], l[2]);
                    if (l[1] == app_pn) { app_moves++; app_pn = 0x200 + (uint32_t)app_moves; }   /* (copied elsewhere) */
                    if (j + 1 == R[3]) pmp_next_page = rec_first + R[3];
                    if (j + 1 == R[3] && move_on_claim) { app_moves++; app_pn = 0x200 + (uint32_t)app_moves; }
                    pmp_claimed[b]++;
                } else {
                    if (l[1] == 0xFFFFFFFFu) { if (pmp_mapped[b]) pmp_mapped[b]--; continue; }
                    CHECK(l[1] == l[0] && pmp_claimed[b] == pmp_pages[b] && !(l[2] & 0xF), "mapped %u to %u, flags &%X",
                          l[1], l[0], l[2]);
                    pmp_cached[b] = !(l[2] & 0x20);   /* (bit 5: not cacheable) */
                    pmp_mapped[b]++;
                }
            }
            R[3] = 0;
            return NULL;
        }
        if (R[0] == 1) {
            CHECK(!pmp_mapped[b] && !pmp_claimed[b], "a pool removed with pages in it (%d mapped, %d claimed)",
                  pmp_mapped[b], pmp_claimed[b]);
            CHECK(!(multi ? inst_freed(pmp_owner[b]) : freed), "a pool removed after its handler's RMA block was freed");
            munmap((void *)(uintptr_t)pci_lo[b], pci_hi[b] - pci_lo[b]);
            free(pmp_shadow[b]);
            free(pmp_synced[b]);
            pci_lo[b] = 0; pmp_block[b] = 0; pmp_live--;
            return NULL;
        }
        CHECK(0, "OS_DynamicArea %u", R[0]);
        return &err;
    }
    case 0x51: R[0] = 4096; R[1] = 0x40000; return NULL;      /* OS_ReadMemMapInfo */
    case 0x68:                               /* OS_Memory */
        if ((R[0] & 0xFF) == 12) {
            uint32_t n = (R[1] + 4095) >> 12, first = pmp_next_page;
            CHECK((R[0] & 0x300) == 0x300 && R[6] < 0x40000000u && R[5] == 0 && R[7] == 0 && R[2] == 12 && R[4] <= R[6],
                  "OS_Memory 12 &%X, &%X-&%X", R[0], R[4], R[6]);
            rec_calls++;
            if (!old_os_12) {                /* the lowest free run within R4-R7 */
                if (FAKE_PHYS(first) < R[4]) first = (R[4] - 0x100000u + 4095) >> 12;
                if (FAKE_PHYS(first + n) - 1 > R[6]) return &err;
            }
            recommended = 1;
            rec_first = first;
            R[3] = first;
            return NULL;
        }
        if (R[0] == 24) {                    /* access: a pool is user read/write (unless pmp_privileged) */
            int b = block_of(R[1]);
            R[1] = b >= 0 && pmp_block[b] ? (pmp_privileged ? 0x10C : 0x10F) : 0x10C;
            return NULL;
        }
        if (R[0] == 0x3100) {                /* page numbers to logical and physical: none of them in use */
            uint32_t *e = (uint32_t *)(uintptr_t)R[1];
            for (uint32_t j = 0; j < R[2]; j++, e += 3) { e[1] = 0xFAFF8000u; e[2] = FAKE_PHYS(e[0]); }
            return NULL;
        }
        if ((R[0] == 0x0A00 || R[0] == 0x2200) && R[2] == 1 && ((uint32_t *)(uintptr_t)R[1])[1] == 0x8000) {
            uint32_t *e = (uint32_t *)(uintptr_t)R[1];   /* the program's page: its number, or its address */
            if (R[0] == 0x0A00) e[0] = app_pn; else e[2] = FAKE_PHYS(app_pn);
            return NULL;
        }
        if (R[0] == 0x2200) {                /* logical to physical, as VCHIQ (and vcdec's check) */
            uint32_t *e = (uint32_t *)(uintptr_t)R[1];
            for (uint32_t j = 0; j < R[2]; j++, e += 3) {
                int b = block_of(e[1]);
                e[2] = b >= 0 ? pci_phys[b] + (e[1] - pci_lo[b]) : 0xFFFFFFFFu;
                if (b >= 0 && pmp_block[b] && pmp_scattered && e[1] - pci_lo[b] >= 4096) e[2] += 0x100000;   /* (not contiguous) */
                if (b >= 0 && pmp_block[b] && pmp_top) e[2] = 0x40000000u - (pci_hi[b] - pci_lo[b]) + (e[1] - pci_lo[b]);
            }
            return NULL;
        }
        CHECK(0, "OS_Memory &%X", R[0]);
        return &err;
    case 0x6B:                               /* OS_MMUControl 2: ARMop 21 */
        CHECK(R[0] == (2 | 21 << 8), "OS_MMUControl &%X", R[0]);
        if (no_armop) return &err;
        R[0] = (uint32_t)(uintptr_t)fake_cci;
        return NULL;
    case 0x6E: CHECK(R[0] == 1 && R[1] == stub, "sync"); __builtin___clear_cache((char *)(uintptr_t)stub, (char *)(uintptr_t)stub + 64); return NULL;
    case 0x59200: R[0] = 0x1A57; return NULL;
    case 0x59201: connects++; return NULL;
    case 0x59202: disconnects++; return NULL;
    case 0x5920A: {
        uint32_t *s = (uint32_t *)(uintptr_t)R[1];
        if (s[2] == 0x534D454Du) {           /* "SMEM" */
            int k;
            if (!smem_present) return &err;
            CHECK(s[0] == 1 && s[1] == 0 && smem_stub && s[6] == smem_stub && s[7] == smem_stub + 64, "SMEM open params");
            CHECK(!smem_is_open, "a second SMEM service in one program");
            for (k = 0; k < SMEM_SLOTS && smem_slot[k].open; k++) {}
            CHECK(k < SMEM_SLOTS, "SMEM: more than %d open", SMEM_SLOTS);
            if (k >= SMEM_SLOTS) return &err;
            memset(&smem_slot[k], 0, sizeof smem_slot[k]);
            smem_slot[k].open = 1; smem_slot[k].uses = 1;
            smem_is_open++;
            R[0] = SMEM_HANDLE | (uint32_t)k << 16;
            return NULL;
        }
        opens++;
        CHECK(s[2] == 0x6D6D616Cu && s[6] == stub && s[7] == stub + 64, "open params");
        uses++;
        R[0] = 0x5E7 | (uint32_t)(multi ? cur_inst : 0) << 16;
        return NULL;
    }
    case 0x59209: closes++; return NULL;
    case 0x5920D: uses++; return NULL;
    case 0x5920E: releases++; return NULL;
    case 0x59205: CHECK(uses > releases, "queue while not in use"); firmware((const uint32_t *)(uintptr_t)R[1], R[2]); return NULL;
    case 0x39: {
        const char *nm = (const char *)(uintptr_t)R[1];
        R[0] = !strcmp(nm, "PCI_RAMAlloc") ? 0x50100 : !strcmp(nm, "PCI_RAMFree") ? 0x50101 :
               !strcmp(nm, "MWC_CurrentCore") ? MWC_CURRENTCORE : 0;
        return R[0] ? NULL : &err;
    }
    case MWC_CURRENTCORE: fake_mwc_asks++; R[0] = fake_worker ? 3 : 0; return NULL;
    case 0x50100: {
        void *p;
        CHECK(R[1] == 4096, "PCI alignment %u", R[1]);
        if (no_pci_mem) return &err;
        if (npci_blocks >= NBLOCKS) { CHECK(0, "the fake's block table is full"); return &err; }
        /* privileged on RISC OS: no access from "USR mode" here (a stray
           access is a SIGSEGV); probe_svc_copy and the fake VideoCore open it */
        p = mmap(NULL, (R[0] + 4095) & ~4095u, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        pci_lo[npci_blocks] = (uint32_t)(uintptr_t)p; pci_hi[npci_blocks] = (uint32_t)(uintptr_t)p + R[0];
        block_made(npci_blocks++);
        if (pci_high && ++pci_allocs >= pci_high) pci_phys[npci_blocks - 1] = 0x48000000u + ((uint32_t)pci_allocs << 20);
        pci_live++;
        R[0] = (uint32_t)(uintptr_t)p; R[1] = pci_phys[npci_blocks - 1];
        return NULL;
    }
    case 0x50101:
        for (int i = 0; i < npci_blocks; i++)
            if (pci_lo[i] == R[0]) {
                munmap((void *)(uintptr_t)R[0], (pci_hi[i] - pci_lo[i] + 4095) & ~4095u);
                pci_lo[i] = 0; pci_live--; return NULL;
            }
        CHECK(0, "PCI_RAMFree of an unknown block");
        return &err;
    case 0x59203:                            /* BulkQueueTransmit */
        CHECK(!zc_in, "a transmit (%u bytes) with zero copy on the input", R[2]);
        CHECK(in_pci(R[1], R[2]), "transmit from memory that isn't PCI_RAMAlloc'd");
        CHECK(uses > releases, "transmit while not in use");
        CHECK(R[3] == 4 && (R[1] & 3) == 0, "transmit flags %u", R[3]);
        /* its message may be waiting (the fake is sending): then so does
           the data, until the message is taken */
        CHECK(ntxq < 32 && R[2] <= sizeof txq[0], "transmit queue");
        pci_open(1);
        memcpy(txq[ntxq], (const void *)(uintptr_t)R[1], R[2]);
        pci_open(0);
        txq_len[ntxq++] = R[2];
        if (pending_tx) take_tx();
        else CHECK(ndeferred || nslow, "a transmit with no buffer message");
        return NULL;
    case 0x5920F: {                          /* BulkQueueReceive */
        if (!need_rx) {                      /* nothing being sent: it waits (for good, here) */
            CHECK(0, "a receive with nothing being sent (%u bytes)", R[2]);
            return NULL;
        }
        CHECK(need_rx && R[2] == ((rx_len_expected + 3) & ~3u) && R[3] == 6, "receive %u (expected %u), flags %u",
              R[2], rx_len_expected, R[3]);
        CHECK((R[1] & 63) == 0, "receive buffer not aligned");
        CHECK(in_pci(R[1], R[2]), "receive into memory that isn't PCI_RAMAlloc'd");
        if (rx_late) {
            CHECK(nlate < 4, "more than 4 receives outstanding");
            lateq[nlate].addr = R[1]; lateq[nlate].len = R[2]; lateq[nlate].kind = need_rx;
            if (need_rx == 1) memcpy(lateq[nlate].data, cur_frame, R[2]);
            nlate++;
        } else {
            if (rx_abort && bulks_rx + 1 == rx_abort) {
                ((stub_fn *)(uintptr_t)stub)(stub + 64, 18, R[4]);   /* BULK_RECEIVE_ABORTED */
            } else {
                if (need_rx == 1) dma_write(R[1], cur_frame, R[2]);
                ((stub_fn *)(uintptr_t)stub)(stub + 64, 4, R[4]);  /* the real callback */
            }
        }
        need_rx = 0;
        bulks_rx++;
        while (!need_rx && ndeferred) {                         /* what waited, in order */
            uint32_t m[128], l = deferred_len[0];
            memcpy(m, deferred[0], l);
            memmove(deferred[0], deferred[1], sizeof deferred[0] * (size_t)(ndeferred - 1));
            memmove(deferred_len, deferred_len + 1, sizeof deferred_len[0] * (size_t)(ndeferred - 1));
            ndeferred--;
            firmware(m, l);
        }
        produce();
        return NULL;
    }
    case 0x59204:
        CHECK(R[2] == 512 && R[3] == 0, "dequeue regs");
        if (!noutq) return &empty;
        memcpy((void *)(uintptr_t)R[1], outq[0], outq_len[0]);
        R[2] = outq_len[0];
        memmove(outq[0], outq[1], sizeof outq[0] * (size_t)(noutq - 1));
        memmove(outq_len, outq_len + 1, sizeof outq_len[0] * (size_t)(noutq - 1));
        noutq--;
        return NULL;
    }
    CHECK(0, "unexpected SWI &%X", n);
    return &err;
}

/* ---- the test stream and its expected list ---- */

static uint32_t adler0(uint32_t a, const uint8_t *p, size_t n)
{
    uint32_t s1 = a & 0xFFFF, s2 = a >> 16;
    while (n--) { s1 = (s1 + *p++) % 65521; s2 = (s2 + s1) % 65521; }
    return s2 << 16 | s1;
}

static void make_files(void)
{
    FILE *f = fopen("/tmp/mmaldecode_test.h264", "wb"), *c = fopen("/tmp/mmaldecode_test.crc", "w");
    FILE *sg = fopen("/tmp/mmaldecode_test.sig", "w");
    uint8_t filler[40000];
#define FILLER 36415
    memset(filler, 0xAA, sizeof filler);
    fprintf(c, "#tb 0: 1/25\n#dimensions 0: %dx%d\n", W, H);
    for (int k = 0; k < NFRAMES; k++) {
        uint8_t v = (uint8_t)(10 + 7 * k), sc[5] = { 0, 0, 0, 1, v };
        uint8_t y[W], u[(W + 1) / 2], vv[(W + 1) / 2];
        uint32_t a = 0;
        fwrite(sc, 1, 5, f);
        fwrite(filler, 1, FILLER, f);        /* 5 whole 64 KB pieces, then 100 bytes (in the message) */
        memset(y, v, W); memset(u, v + 1, sizeof u); memset(vv, v + 2, sizeof vv);
        for (int r = 0; r < H; r++) a = adler0(a, y, W);
        for (int r = 0; r < (H + 1) / 2; r++) a = adler0(a, u, sizeof u);
        for (int r = 0; r < (H + 1) / 2; r++) a = adler0(a, vv, sizeof vv);
        fprintf(c, "0, %10d, %10d, 1, %8d, 0x%08x\n", k, k, W * H * 3 / 2, a);
        for (int q = 0; q < 96; q++) fprintf(sg, "%d.00%c", q < 64 ? v : q < 80 ? v + 1 : v + 2, q == 95 ? '\n' : ' ');
    }
    fclose(f);
    fclose(c);
    fclose(sg);
}

static void reset_fake(void)
{
    inst_reset();
    multi = 0; multi_room = 99; multi_full_way = 0; vc_full = 0; fake_gpu_mb = 76;
    zc_out = zc_refuse = bb_zc = zc_bulk_every = zc_this = zc_eos_early = zc_last_due = 0;
    zc_in = zc_in_refuse = zc_in_reads = vt_off = vt_refuse = par_stop = par_refuse = params_other = colour_tagged = 0;
    zc_stale_after_flush = stale_due = 0; memset(out_data, 0, sizeof out_data);
    smem_refuse_nth = smem_asked = 0; pci_high = pci_allocs = 0;
    smem_present = 1; smem_refuse_import = smem_chatty = smem_is_open = smem_imports = smem_frees = smem_dropped = 0;
    nsmem_imp = 0; smem_next_h = 0; memset(smem_slot, 0, sizeof smem_slot);
    smem_stub = 0; smem_stubs_claimed = smem_stubs_freed = 0;
    uses = releases = opens = closes = connects = disconnects = freed = created = destroyed = comp_enabled = 0;
    memset(port_on, 0, sizeof port_on);
    shorts = bulks_tx = bulks_rx = efch_sent = disables_out = flushes = aus = au_pieces_max = idr_dropped = 0;
    got_len = pending_tx = 0; nheld = 0; awaiting_reformat = 0; hijacked = vc_stuck = 0; out_w = W; out_h = H; out_nv12 = 0; out_crop_w = W; out_crop_h = H; open_size_any = 0; nout = frames_made = eos_in = eos_out_sent = need_rx = 0;
    noutq = 0; ndeferred = deferred_ever = 0; ntxq = pending_tx_now = 0;
    in_au = 0; au_n = 0; need_idr = 0; aus_decoded = 0; n_au_pts = 0; ndpb = nready = 0; nfifo = 0; last_out_pts = UNKNOWN;
    flushed = 0; eos_lost = 0; eos_then_flush = 0; max_ready_pts = UNKNOWN; disc_seen = comp_cycles = flush_while_off = 0;
    early_out_ok = 1;                         /* (vcdec 0.4.9: buffers before the format change are fine on the Pi) */
    recreated = 0; nlate = late_ticks = 0; efch_ever = 0; first_in_cs = 0; disable_refused = 0;
    pmp_invalidates = 0; nout_max = 0; rx_abort = 0; pmp_privileged = 0; recommended = 0; pmp_top = 0; no_armop = 0; pmp_made = 0;
    app_pn = 0x100; app_moves = 0; old_os_12 = 0; rec_calls = 0; move_on_claim = 0;
    in_slow = nslow = slow_ticks = slow_max = 0;
}

/* ---- the MP4: two closed GOPs, decode order I P B B P B, pts in frames ---- */

#define NMP4 12
static const int mp4_pts[NMP4] = { 0, 3, 1, 2, 5, 4, 6, 9, 7, 8, 11, 10 };
static uint8_t mp4buf[1 << 18];
static uint32_t mp4n, boxstack[16];
static int nbox;

static void put8(uint32_t v) { mp4buf[mp4n++] = (uint8_t)v; }
static void put16(uint32_t v) { put8(v >> 8); put8(v); }
static void put32(uint32_t v) { put16(v >> 16); put16(v); }
static void putn(const void *d, uint32_t n) { memcpy(mp4buf + mp4n, d, n); mp4n += n; }
static void open_box(const char *t) { boxstack[nbox++] = mp4n; put32(0); putn(t, 4); }
static void full_box(const char *t, uint32_t vf) { open_box(t); put32(vf); }
static void close_box(void)
{
    uint32_t at = boxstack[--nbox], n = mp4n - at;
    mp4buf[at] = (uint8_t)(n >> 24); mp4buf[at + 1] = (uint8_t)(n >> 16); mp4buf[at + 2] = (uint8_t)(n >> 8); mp4buf[at + 3] = (uint8_t)n;
}

static uint8_t mp4_val(int pts) { return (uint8_t)(10 + 7 * pts); }

static void make_mp4(void)
{
    static const uint8_t sps[] = { 0x67, 0x4D, 0x00, 0x1E, 0xAB }, pps[] = { 0x68, 0xCE, 0x3C, 0x80 };
    static const uint8_t sei[] = { 0x06, 0x05, 0x01, 0x00, 0x80 };
    uint32_t size[NMP4], mdat_data;
    FILE *f = fopen("/tmp/mmaldecode_test.mp4", "wb"), *c = fopen("/tmp/mmaldecode_test4.crc", "w");
    FILE *sg = fopen("/tmp/mmaldecode_test4.sig", "w");
    mp4n = 0; nbox = 0;
    open_box("ftyp"); putn("isom", 4); put32(512); putn("isomavc1", 8); close_box();
    open_box("mdat");
    mdat_data = mp4n;
    for (int k = 0; k < NMP4; k++) {         /* each sample: (SEI,) one slice; the first over 64 KB */
        uint32_t at = mp4n, fill = k == 0 ? 70000 : 40 + 13 * (uint32_t)k;
        int key = k % 6 == 0;
        if (k == 0) { put32(sizeof sei); putn(sei, sizeof sei); }
        put32(2 + fill);
        put8(key ? 0x65 : 0x41);
        put8(mp4_val(mp4_pts[k]));
        memset(mp4buf + mp4n, 0xAA, fill); mp4n += fill;
        size[k] = mp4n - at;
    }
    close_box();
    open_box("moov");
    full_box("mvhd", 0); put32(0); put32(0); put32(1000); put32(NMP4 * 40); put32(0x10000); put16(0x100); put16(0);
    put32(0); put32(0); put32(0x10000); put32(0); put32(0); put32(0); put32(0x10000); put32(0); put32(0); put32(0);
    put32(0x40000000); for (int i = 0; i < 6; i++) put32(0); put32(2); close_box();   /* (for FFmpeg's demuxer) */
    open_box("trak");
    full_box("tkhd", 3); put32(0); put32(0); put32(1); put32(0); put32(NMP4 * 40); put32(0); put32(0); put16(0); put16(0);
    put16(0); put16(0); put32(0x10000); put32(0); put32(0); put32(0); put32(0x10000); put32(0); put32(0); put32(0);
    put32(0x40000000); put32((uint32_t)W << 16); put32((uint32_t)H << 16); close_box();
    open_box("edts"); full_box("elst", 0); put32(1); put32(12 * 512); put32(1024); put32(0x10000); close_box(); close_box();
    open_box("mdia");
    full_box("mdhd", 0); put32(0); put32(0); put32(12800); put32(NMP4 * 512); put32(0); close_box();
    open_box("minf");
    open_box("stbl");
    full_box("stsd", 0); put32(1);
    open_box("avc1");
    for (int i = 0; i < 6; i++) put8(0);
    put16(1); for (int i = 0; i < 16; i++) put8(0);
    put16(W); put16(H); put32(0x480000); put32(0x480000); put32(0); put16(1);
    for (int i = 0; i < 32; i++) put8(0);
    put16(24); put16(0xFFFF);
    open_box("avcC"); put8(1); put8(0x4D); put8(0); put8(0x1E); put8(0xFF); put8(0xE1);
    put16(sizeof sps); putn(sps, sizeof sps); put8(1); put16(sizeof pps); putn(pps, sizeof pps); close_box();
    close_box();
    close_box();
    full_box("stts", 0); put32(1); put32(NMP4); put32(512); close_box();
    full_box("ctts", 0); put32(NMP4);
    for (int k = 0; k < NMP4; k++) { put32(1); put32((uint32_t)(mp4_pts[k] + 2 - k) * 512); }
    close_box();
    full_box("stss", 0); put32(2); put32(1); put32(7); close_box();
    full_box("stsc", 0); put32(1); put32(1); put32(NMP4); put32(1); close_box();
    full_box("stsz", 0); put32(0); put32(NMP4); for (int k = 0; k < NMP4; k++) put32(size[k]); close_box();
    full_box("stco", 0); put32(1); put32(mdat_data); close_box();
    close_box(); close_box(); close_box(); close_box(); close_box();
    fwrite(mp4buf, 1, mp4n, f);
    fclose(f);
    fprintf(c, "#tb 0: 1/25\n#dimensions 0: %dx%d\n", W, H);
    for (int k = 0; k < NMP4; k++) {         /* FFmpeg's list: display order, by pts */
        uint8_t v = mp4_val(k), y[W], u[(W + 1) / 2], vv[(W + 1) / 2];
        uint32_t a = 0;
        memset(y, v, W); memset(u, v + 1, sizeof u); memset(vv, v + 2, sizeof vv);
        for (int r = 0; r < H; r++) a = adler0(a, y, W);
        for (int r = 0; r < (H + 1) / 2; r++) a = adler0(a, u, sizeof u);
        for (int r = 0; r < (H + 1) / 2; r++) a = adler0(a, vv, sizeof vv);
        fprintf(c, "0, %10d, %10d, 1, %8d, 0x%08x\n", k, k, W * H * 3 / 2, a);
        for (int q = 0; q < 96; q++) fprintf(sg, "%d.00%c", q < 64 ? v : q < 80 ? v + 1 : v + 2, q == 95 ? '\n' : ' ');
    }
    fclose(c);
    fclose(sg);
}

static void reset_fake(void);

#ifndef FAKE_ONLY
/* mmaldecode on the MP4, with these options */
static char *run_mp4(int *ret, const char *o1, const char *o2, const char *o3)
{
    static char buf[16384];
    char *argv[12];
    int n = 0;
    FILE *f;
    size_t got;
    argv[n++] = "mmaldecode"; argv[n++] = "-o"; argv[n++] = "/tmp/mmaldecode_test.out";
    if (o1) argv[n++] = (char *)o1;
    if (o2) argv[n++] = (char *)o2;
    if (o3) argv[n++] = (char *)o3;
    argv[n++] = "/tmp/mmaldecode_test.mp4"; argv[n++] = "/tmp/mmaldecode_test4.crc"; argv[n++] = "/tmp/mmaldecode_test4.sig";
    argv[n] = NULL;
    reset_fake();
    mp4_mode = 1;
    remove("/tmp/mmaldecode_test.out");
    *ret = probe_main(n, argv);
    mp4_mode = 0;
    f = fopen("/tmp/mmaldecode_test.out", "r");
    got = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    buf[got] = 0;
    if (f) fclose(f);
    return buf;
}

static int with_sig;
static char *run(int *ret, int keep_going)
{
    static char buf[16384];
    char *argv[] = { "mmaldecode", "-o", "/tmp/mmaldecode_test.out", "-n",
                     "/tmp/mmaldecode_test.h264", "/tmp/mmaldecode_test.crc", NULL };
    char *argv2[] = { "mmaldecode", "-o", "/tmp/mmaldecode_test.out",
                      "/tmp/mmaldecode_test.h264", "/tmp/mmaldecode_test.crc", NULL };
    FILE *f;
    size_t got;
    reset_fake();
    remove("/tmp/mmaldecode_test.out");
    if (with_sig) {
        char *argv3[] = { "mmaldecode", "-o", "/tmp/mmaldecode_test.out", "-n", "/tmp/mmaldecode_test.h264",
                          "/tmp/mmaldecode_test.crc", "/tmp/mmaldecode_test.sig", NULL };
        *ret = probe_main(7, argv3);
    } else {
        *ret = keep_going ? probe_main(6, argv) : probe_main(5, argv2);
    }
    f = fopen("/tmp/mmaldecode_test.out", "r");
    got = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    buf[got] = 0;
    if (f) fclose(f);
    return buf;
}

#endif

static void cleaned(const char *what)
{
    CHECK(uses == releases, "%s: use/release %d/%d", what, uses, releases);
    CHECK(opens == closes && connects == disconnects && freed == 1, "%s: open/close %d/%d, connect %d/%d, freed %d",
          what, opens, closes, connects, disconnects, freed);
    CHECK(pci_live == 0, "%s: %d PCI blocks not freed", what, pci_live);
    CHECK(pmp_live == 0, "%s: %d memory pools not removed", what, pmp_live);
    CHECK(!smem_is_open && !smem_live() && !smem_stub && smem_stubs_claimed == smem_stubs_freed,
          "%s: SMEM left open %d, %d imports live, RMA block %d/%d", what, smem_is_open, smem_live(), smem_stubs_claimed,
          smem_stubs_freed);
    npci_blocks = 0;
    memset(pmp_block, 0, sizeof pmp_block);
    CHECK(!comp_enabled && !port_on[1] && !port_on[2] && created == destroyed, "%s: left enabled (%d %d %d), %d/%d",
          what, comp_enabled, port_on[1], port_on[2], created, destroyed);
}

#ifndef FAKE_ONLY
int main(int argc, char **argv)
{
    int ret;
    char *o;
    if (argc > 1) return probe_main(argc, argv);   /* (run.sh's -x check of real MP4s) */
    make_files();

    o = run(&ret, 0);
    printf("%s", o);
    CHECK(ret == 0 && strstr(o, "9 pictures decoded") && strstr(o, "9 of 9 checked against FFmpeg: 0 wrong") &&
          strstr(o, "Result: OK"), "normal path (%d)", ret);
    CHECK(bulks_tx == 6 && shorts == 0, "pieces: %d by bulk, %d in the message", bulks_tx, shorts);
    CHECK(bulks_rx == 10 && disables_out == 1, "receives %d (9 pictures + EOS), disables %d (only the end: the format was the one set)", bulks_rx, disables_out);
    CHECK(got_len == 9 * (FILLER + 5), "stream arrived whole: %u", got_len);
    CHECK(!hijacked && !vc_stuck, "an output buffer numbered 0 (swallowed, %d)", vc_stuck);
    cleaned("normal");

    CHECK(strstr(o, "The VideoCore has 76 MB of memory"), "VideoCore memory not shown");

    hold_inputs = 4;                          /* keeps 4 input buffers before giving any back (the Pi, 1080p) */
    o = run(&ret, 0);
    CHECK(ret == 0 && strstr(o, "Result: OK"), "a decoder that keeps 4 input buffers (%d):\n%s", ret, o);
    cleaned("held inputs");
    hold_inputs = 0;

    efch_late = 1;                            /* a decoder that waits for buffers before its format change */
    o = run(&ret, 0);
    CHECK(ret == 0 && strstr(o, "handed over anyway") && strstr(o, "Result: OK"), "late format change (%d):\n%s", ret, o);
    cleaned("late EFCH");
    efch_late = 0;

    big_efch = 1;
    o = run(&ret, 0);
    CHECK(ret == 0 && disables_out == 2 && strstr(o, "Format changed: I420 224x112") && strstr(o, "Result: OK"),
          "bigger format (%d, disables %d):\n%s", ret, disables_out, o);
    cleaned("bigger");
    big_efch = 0;

    corrupt_at = 3;
    o = run(&ret, 0);
    CHECK(ret == 1 && strstr(o, "Picture 3: checksum") && strstr(o, "pictures differ"), "wrong picture (%d)", ret);
    cleaned("wrong");
    o = run(&ret, 1);
    CHECK(ret == 1 && strstr(o, "9 of 9 checked against FFmpeg: 1 wrong"), "-n (%d):\n%s", ret, o);
    cleaned("-n");
    corrupt_at = -1;

    go_quiet = 1;
    o = run(&ret, 0);
    CHECK(ret == 1 && strstr(o, "Nothing from the decoder") && strstr(o, "didn't finish"), "quiet (%d)", ret);
    cleaned("quiet");
    go_quiet = 0;

    long_event = 1;
    o = run(&ret, 0);
    CHECK(ret == 0 && long_event == 2 && bulks_rx == 11 && strstr(o, "Event EPCH (&48435045, 300 bytes) on port type 2"),
          "long event (%d, %d receives):\n%s", ret, bulks_rx, o);
    cleaned("long event");
    long_event = 0;

    error_event = 1;
    o = run(&ret, 0);
    CHECK(ret == 1 && strstr(o, "reports an error"), "error event (%d)", ret);
    cleaned("error");

    /* signatures: a picture 1 value off is "close"; one out of order is named */
    with_sig = 1;
    corrupt_at = 3;
    o = run(&ret, 1);
    CHECK(ret == 0 && strstr(o, "close to FFmpeg's (block means within 1): 1; not close: 0") &&
          strstr(o, "some within rounding"), "sig, 1 value off (%d):\n%s", ret, o);
    cleaned("sig close");
    corrupt_at = -1;
    swap_frames = 1;
    o = run(&ret, 1);
    CHECK(ret == 1 && strstr(o, "Picture 1: not close to FFmpeg's picture 1") && strstr(o, "closest is FFmpeg's 2"),
          "sig, swapped (%d):\n%s", ret, o);
    cleaned("sig swapped");
    swap_frames = 0;
    with_sig = 0;

    no_pci_mem = 1;
    o = run(&ret, 0);
    CHECK(ret == 1 && strstr(o, "No physically contiguous memory") && !opens && !pci_live, "no PCI memory (%d)", ret);
    npci_blocks = 0;
    no_pci_mem = 0;

    /* ---- MP4 input (0.13) ---- */
    make_mp4();
    o = run_mp4(&ret, NULL, NULL, NULL);
    printf("%s", o);
    CHECK(ret == 0 && strstr(o, "MP4: 12 samples, 70x38") && strstr(o, "12 pictures decoded") &&
          strstr(o, "12 of 12 checked against FFmpeg: 0 wrong") &&
          strstr(o, "pts: every picture came back with its own pts, in display order") && strstr(o, "Result: OK"),
          "MP4 (%d):\n%s", ret, o);
    CHECK(aus == 12 && au_pieces_max == 2, "access units %d (12), the first in %d buffers (2)", aus, au_pieces_max);
    {
        int ok = n_au_pts == 12;
        for (int k = 0; k < 12 && ok; k++) ok = au_pts_seen[k] == (uint64_t)mp4_pts[k] * 40000;
        CHECK(ok, "the access units' pts aren't the samples' (in microseconds, decode order)");
    }
    cleaned("MP4");

    pts_fifo = 1;                             /* a decoder that hands the pts back in decode order: caught */
    o = run_mp4(&ret, "-n", NULL, NULL);
    CHECK(ret == 1 && strstr(o, "not close to FFmpeg's picture") && strstr(o, "out of display order"),
          "pts in decode order (%d):\n%s", ret, o);
    cleaned("pts FIFO");
    pts_fifo = 0;

    no_pts_back = 1;                          /* no pts back: matched in order, and said so */
    o = run_mp4(&ret, NULL, NULL, NULL);
    CHECK(ret == 0 && strstr(o, "12 pictures came back without a pts") && !strstr(o, "pts: every picture") &&
          strstr(o, "came back without their pts"),
          "no pts back (%d):\n%s", ret, o);
    cleaned("no pts");
    no_pts_back = 0;

    /* run_mp4 takes up to three options */
    o = run_mp4(&ret, "-s", "3", NULL);       /* flush after 3 pictures, on from the keyframe at pts 6; */
    printf("%s", o);                          /* EOS held back until after it: every picture (assumed) */
    CHECK(ret == 0 && !eos_lost && flushes == 2 && strstr(o, "EOS held back") && strstr(o, "both ports flushed") &&
          strstr(o, "sample 6, pts 240000") && strstr(o, "Before the flush: 3 pictures") &&
          strstr(o, "from the keyframe on, 6\n") && strstr(o, "all of them") && strstr(o, "Result: OK"),
          "flush and seek (%d, %d flushes, %d lost):\n%s", ret, flushes, eos_lost, o);
    cleaned("seek");

    o = run_mp4(&ret, "-s", "3", "-E");       /* EOS sent before the flush, as 0.13-0.16: two lost (the Pi) */
    CHECK(ret == 1 && eos_lost == 2 && strstr(o, "EOS already sent") &&
          strstr(o, "picture 10 (pts 400000) never came back") && strstr(o, "picture 11 (pts 440000) never came back") &&
          strstr(o, "some missing"), "flush and seek -E (%d, %d lost):\n%s", ret, eos_lost, o);
    cleaned("seek -E");

    o = run_mp4(&ret, "-s", "3", "-F");       /* disable and enable, EOS held back */
    CHECK(ret == 0 && !eos_lost && flushes == 0 && disables_out == 2 && strstr(o, "disabled and enabled again") &&
          strstr(o, "all of them"), "disable and seek (%d, %d disables):\n%s", ret, disables_out, o);
    cleaned("seek -F");
    {
        char *argv[] = { "mmaldecode", "-o", "/tmp/mmaldecode_test.out", "-s", "3", "-F", "-E",
                         "/tmp/mmaldecode_test.mp4", "/tmp/mmaldecode_test4.crc", NULL };
        reset_fake(); mp4_mode = 1;
        ret = probe_main(9, argv);
        mp4_mode = 0;
        CHECK(ret == 1 && eos_lost == 2, "-F -E: %d lost (the Pi: 2)", eos_lost);
        cleaned("seek -F -E");
    }

    o = run_mp4(&ret, "-s", "3", "-D");       /* DISCONTINUITY on the first buffer after the flush: sent */
    CHECK(disc_seen == 1 && strstr(o, "marked DISCONTINUITY") && ret == 0, "-D (%d, %d marked):\n%s", ret, disc_seen, o);
    cleaned("seek -D");

    o = run_mp4(&ret, "-s", "3", "-C");       /* flush, then the component off and on */
    CHECK(comp_cycles == 1 && flushes == 2 && strstr(o, "component disabled and enabled again") && ret == 0,
          "-C (%d, %d cycles):\n%s", ret, comp_cycles, o);
    cleaned("seek -C");

    o = run_mp4(&ret, "-s", "3", "-M");       /* FFmpeg's mmaldec: ports off, flushed, on */
    CHECK(flush_while_off == 2 && disables_out == 2 && strstr(o, "as FFmpeg's mmaldec") && ret == 0,
          "-M (%d, %d flushes while off):\n%s", ret, flush_while_off, o);
    cleaned("seek -M");

    o = run_mp4(&ret, "-s", "3", "-e");       /* EOS on the last unit's buffer, held back too: drains */
    CHECK(ret == 0 && !eos_lost && strstr(o, "all of them"), "-e seek (%d, %d lost):\n%s", ret, eos_lost, o);
    cleaned("-e seek");

    o = run_mp4(&ret, "-e", NULL, NULL);      /* ... without a seek, it drains (the Pi's Test) */
    CHECK(ret == 0 && !eos_lost && strstr(o, "Result: OK"), "-e (%d):\n%s", ret, o);
    cleaned("-e");

    efch_after_flush = 1;                     /* a decoder that announces its format again after a flush */
    o = run_mp4(&ret, "-s", "3", NULL);
    CHECK(ret == 0 && strstr(o, "all of them") && strstr(o, "Result: OK"), "EFCH after flush (%d):\n%s", ret, o);
    cleaned("seek EFCH");
    efch_after_flush = 0;

    o = run_mp4(&ret, "-s", "50", NULL);      /* a seek that never comes: not OK */
    CHECK(ret == 1 && strstr(o, "never happened") && strstr(o, "the seek wasn't tried"), "seek never tried (%d):\n%s", ret, o);
    cleaned("no seek");

    o = run_mp4(&ret, "-s", "9", NULL);       /* the keyframe already passed: refused, not counted twice */
    CHECK(ret == 1 && strstr(o, "has been passed") && !flushes, "keyframe passed (%d):\n%s", ret, o);
    cleaned("passed");

    corrupt_at = 3;                           /* -t: timed, not checked */
    o = run_mp4(&ret, "-t", NULL, NULL);
    CHECK(ret == 0 && strstr(o, "word by word") && strstr(o, "LDM/STM") && ldm_copies >= 10 && strstr(o, "Receiving:") && strstr(o, "OK - timed") &&
          !strstr(o, "checked against FFmpeg"), "-t (%d):\n%s", ret, o);
    cleaned("-t");
    corrupt_at = -1;

    {                                         /* -s with a raw stream: refused */
        char *argv[] = { "mmaldecode", "-o", "/tmp/mmaldecode_test.out", "-s", "3", "/tmp/mmaldecode_test.h264",
                         "/tmp/mmaldecode_test.crc", NULL };
        FILE *f;
        static char b2[4096];
        size_t got;
        reset_fake();
        remove("/tmp/mmaldecode_test.out");
        ret = probe_main(7, argv);
        f = fopen("/tmp/mmaldecode_test.out", "r");
        got = f ? fread(b2, 1, sizeof b2 - 1, f) : 0;
        b2[got] = 0;
        if (f) fclose(f);
        CHECK(ret == 1 && strstr(b2, "-s needs an MP4") && !opens, "-s with a raw stream (%d)", ret);
        npci_blocks = 0;
    }

    printf(fails ? "mmaldecode_test: %d failures\n" : "mmaldecode_test: all passed\n", fails);
    return fails != 0;
}
#endif
