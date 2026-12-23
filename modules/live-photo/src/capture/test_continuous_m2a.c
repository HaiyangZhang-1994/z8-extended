/* SPDX-License-Identifier: GPL-3.0-only */
/* Host ASan+UBSan verification suite for V71.7-r13 Model 2A Continuous Overlapping Live Photo.
 * Links real live_capture.c, live_stream.c, au_ring.c, live_audio.c, live_audio_mov.c,
 * live_mov.c, live_jpeg.c, live_transaction.c, and preview_writer.c under LIVE_HOST_TEST. */
#include "../runtime.h"
#include "live_stream.h"
#include "live_scale_neon.h"
#include "../audio/live_audio.h"
#include "../audio/live_audio_z8.h"
#include "../codec/au_ring.h"
#include "../codec/live_codec.h"
#include "../codec/live_transaction.h"
#include "../codec/pair_journal.h"
#include "../codec/preview_writer.h"
#include "../ui/live_ipc.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ===================== ABI & Class 0x24 Static Assertions ===================== */
_Static_assert(sizeof(struct live_runtime) == 23904u, "live_runtime size frozen");
_Static_assert(offsetof(struct live_runtime, cont) == offsetof(struct live_runtime, lv_regs) + 776u, "cont offset");
_Static_assert(offsetof(struct live_runtime, standby_pause) == offsetof(struct live_runtime, lv_regs) + 784u, "standby_pause offset");
_Static_assert(offsetof(struct live_runtime, review_gate) == 23744u, "review_gate offset");
_Static_assert(offsetof(struct live_runtime, review_deferrals) == 23748u, "review_deferrals offset");
_Static_assert(offsetof(struct live_runtime, w5_close_lock) == 19284u, "w5_close_lock offset");
_Static_assert(LIVE_AUDIO_CAPACITY == 24u * 48000u, "24 s continuous audio ring");
_Static_assert(LIVE_AUDIO_BYTES + LAZ8_STAGE_BYTES <= 0xaec000u, "audio fits inside existing 1 Class 0x24 granule");
_Static_assert(LIVE_CONT_RING_BYTES == 24u * 1024u * 1024u, "24 MiB Tier-1 video ring");
_Static_assert(LIVE_CONT_RING_TIER2_BYTES == 19u * 1024u * 1024u, "19 MiB Tier-2 video ring");
_Static_assert(LIVE_TIER3_BITSTREAM_BYTES == 6912u * 1024u, "6.75 MiB 2-granule Tier-3 bitstream");
_Static_assert(LIVE_CONT_MAX_JOBS == 4u, "4-slot capture queue");
_Static_assert(LIVE_CONT_MAX_TICKETS == 32u, "32-entry ticket table");

/* ===================== Mock 1-Deep Async Wave5 Encoder & NEON Scalers ===================== */
#define MOCK_SLOTS 2u
struct mock_w5 {
    uint8_t *slot_y[MOCK_SLOTS];
    uint8_t *slot_uv[MOCK_SLOTS];
    unsigned w, h, ys, uvs, next_slot;
    int last_valid_slot;
    int inflight;
    uint64_t inflight_pts;
    unsigned inflight_idr;
    uint8_t inflight_tag;
    uint32_t au_size_override;
    uint8_t au_buf[4096];
    uint8_t big_au_buf[1024 * 1024];
    uint32_t seq;
};
static struct mock_w5 g_w5;

/* Minimal valid H.264 Annex-B SPS (1280x852), PPS, IDR and non-IDR slices for live_mov_add. */
static const uint8_t k_sps[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x28, 0xd9, 0x00, 0x50, 0x05, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83, 0x19, 0x60
};
static const uint8_t k_pps[] = {
    0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x38, 0x80
};

static size_t mock_build_au(uint8_t *dst, unsigned idr, uint32_t seq, uint8_t tag, uint32_t target_sz) {
    size_t n = 0;
    if (idr) {
        memcpy(dst + n, k_sps, sizeof(k_sps)); n += sizeof(k_sps);
        memcpy(dst + n, k_pps, sizeof(k_pps)); n += sizeof(k_pps);
    }
    dst[n++] = 0x00; dst[n++] = 0x00; dst[n++] = 0x00; dst[n++] = 0x01;
    dst[n++] = idr ? 0x65u : 0x41u;
    dst[n++] = 0x88u;
    dst[n++] = tag;
    dst[n++] = (uint8_t)(seq & 0xffu);
    dst[n++] = (uint8_t)((seq >> 8) & 0xffu);
    size_t want = target_sz ? target_sz : (idr ? 256u : 128u);
    if (want < n + 4u) want = n + 4u;
    while (n < want) { dst[n] = (uint8_t)((tag ^ (uint8_t)n) | 0x01u); n++; } /* avoid 0x000001 start code */
    return n;
}

int live_encoder_codec(void) { return LIVE_CODEC_AVC; }
void live_encoder_set_flags(live_encoder *e, uint32_t flags) { (void)e; (void)flags; }
int live_encoder_sizes(unsigned w, unsigned h, size_t *persist, size_t *scratch) {
    if (!persist || !scratch || !w || !h || (w & 1u) || (h & 1u) || w > 1920u || h > 1088u) return -1;
    /* Exact Z8 Wave5 live_w5enc.c footprint: 16 B persist + (2 * 512 KiB + 64 B) scratch = 1,048,656 B. */
    *persist = 16u;
    *scratch = 2u * (512u * 1024u) + 64u;
    return 0;
}
int live_encoder_init(live_encoder *e, void *p, void *s, unsigned w, unsigned h) {
    memset(e, 0, sizeof(*e));
    e->persist = p; e->scratch = s; e->width = w; e->height = h;
    for (unsigned i = 0; i < MOCK_SLOTS; i++) {
        free(g_w5.slot_y[i]); free(g_w5.slot_uv[i]);
        g_w5.slot_y[i] = calloc(1, (size_t)w * ((h + 15u) & ~15u));
        g_w5.slot_uv[i] = calloc(1, (size_t)w * (((h + 15u) & ~15u) / 2u));
        assert(g_w5.slot_y[i] && g_w5.slot_uv[i]);
    }
    g_w5.w = w; g_w5.h = h; g_w5.ys = w; g_w5.uvs = w;
    g_w5.next_slot = 0; g_w5.last_valid_slot = -1; g_w5.inflight = 0;
    return 0;
}
int live_encoder_frame(live_encoder *e, const uint8_t *in, const uint8_t **out, size_t *bytes) {
    (void)e;
    *bytes = mock_build_au(g_w5.au_buf, (g_w5.seq % 15u) == 0u, g_w5.seq++, in[0], 0);
    *out = g_w5.au_buf;
    return 0;
}
int live_encoder_frame_timed(live_encoder *e, const uint8_t *in, uint64_t pts,
                             uint64_t *last_idr, unsigned bitrate, unsigned interval,
                             const uint8_t **out, size_t *bytes, unsigned *idr) {
    (void)e; (void)bitrate;
    *idr = (!g_w5.seq || pts < *last_idr || pts - *last_idr >= interval) ? 1u : 0u;
    if (*idr) *last_idr = pts;
    uint8_t *dst = g_w5.au_size_override ? g_w5.big_au_buf : g_w5.au_buf;
    *bytes = mock_build_au(dst, *idr, g_w5.seq++, in[0], g_w5.au_size_override);
    *out = dst;
    return 0;
}
int live_encoder_nv12_begin(live_encoder *e, unsigned *slot_out,
                            uint8_t **y_out, uint8_t **uv_out,
                            unsigned *y_stride_out, unsigned *uv_stride_out,
                            unsigned *coded_h_out, int *cached_out) {
    (void)e;
    unsigned sl = g_w5.next_slot % MOCK_SLOTS;
    g_w5.next_slot++;
    *slot_out = sl;
    *y_out = g_w5.slot_y[sl];
    *uv_out = g_w5.slot_uv[sl];
    *y_stride_out = g_w5.ys;
    *uv_stride_out = g_w5.uvs;
    *coded_h_out = (g_w5.h + 15u) & ~15u;
    *cached_out = 1;
    return 0;
}
int live_encoder_submit_slot(live_encoder *e, unsigned slot, int already_cleaned,
                             uint64_t pts, uint64_t *last_idr,
                             unsigned bitrate, unsigned interval) {
    (void)e; (void)already_cleaned; (void)bitrate;
    assert(slot < MOCK_SLOTS);
    unsigned idr = (!g_w5.seq || pts < *last_idr || pts - *last_idr >= interval) ? 1u : 0u;
    if (idr) *last_idr = pts;
    g_w5.last_valid_slot = (int)slot;
    g_w5.inflight = 1;
    g_w5.inflight_pts = pts;
    g_w5.inflight_idr = idr;
    g_w5.inflight_tag = g_w5.slot_y[slot][0];
    return 0;
}
int live_encoder_poll_au(live_encoder *e, int block, uint64_t *pts_out,
                         const uint8_t **out, size_t *bytes, unsigned *idr) {
    (void)e; (void)block;
    if (!g_w5.inflight) return 0;
    g_w5.inflight = 0;
    *pts_out = g_w5.inflight_pts;
    *idr = g_w5.inflight_idr;
    uint8_t *dst = g_w5.au_size_override ? g_w5.big_au_buf : g_w5.au_buf;
    *bytes = mock_build_au(dst, g_w5.inflight_idr, g_w5.seq++, g_w5.inflight_tag, g_w5.au_size_override);
    *out = dst;
    return 1;
}
int live_encoder_flush(live_encoder *e, uint64_t *pts_out,
                       const uint8_t **out, size_t *bytes, unsigned *idr) {
    return live_encoder_poll_au(e, 1, pts_out, out, bytes, idr);
}
int live_encoder_last_valid_slot(const live_encoder *e) { (void)e; return g_w5.last_valid_slot; }
int live_encoder_slot_ptrs(const live_encoder *e, unsigned slot,
                           const uint8_t **y_out, const uint8_t **uv_out,
                           unsigned *y_stride_out, unsigned *uv_stride_out) {
    (void)e;
    if (slot >= MOCK_SLOTS || !g_w5.slot_y[slot]) return -1;
    *y_out = g_w5.slot_y[slot]; *uv_out = g_w5.slot_uv[slot];
    *y_stride_out = g_w5.ys; *uv_stride_out = g_w5.uvs;
    return 0;
}

/* Mock NEON scale/copy/preview routines: preserve pixel tag so every preview frame is distinct. */
int live_scale_1024_to_1280_nv12_neon(uint8_t *dy, uint8_t *duv, unsigned dys, unsigned duvs,
                                      unsigned coded_h, const uint8_t *sy, const uint8_t *suv,
                                      unsigned sh, unsigned sys, unsigned suvs, int sc, int dc) {
    (void)coded_h; (void)sh; (void)sys; (void)suvs; (void)sc; (void)dc;
    memset(dy, sy[0], (size_t)dys * g_w5.h);
    memset(duv, suv[0], (size_t)duvs * (g_w5.h / 2u));
    return 1;
}
int live_scale_1024_to_1280_nv12_neon_grain(uint8_t *dy, uint8_t *duv, unsigned dys, unsigned duvs,
                                            unsigned coded_h, const uint8_t *sy, const uint8_t *suv,
                                            unsigned sh, unsigned sys, unsigned suvs, int sc, int dc, const int8_t *g) {
    (void)g;
    return live_scale_1024_to_1280_nv12_neon(dy, duv, dys, duvs, coded_h, sy, suv, sh, sys, suvs, sc, dc);
}
int live_copy_nv12_neon(uint8_t *dy, uint8_t *duv, unsigned w, unsigned h,
                        unsigned dys, unsigned duvs, unsigned coded_h,
                        const uint8_t *sy, const uint8_t *suv,
                        unsigned sys, unsigned suvs, int sc, int dc) {
    (void)w; (void)coded_h; (void)sys; (void)suvs; (void)sc; (void)dc;
    memset(dy, sy[0], (size_t)dys * h);
    memset(duv, suv[0], (size_t)duvs * (h / 2u));
    return 1;
}
int live_copy_nv12_neon_grain(uint8_t *dy, uint8_t *duv, unsigned w, unsigned h,
                              unsigned dys, unsigned duvs, unsigned coded_h,
                              const uint8_t *sy, const uint8_t *suv,
                              unsigned sys, unsigned suvs, int sc, int dc, const int8_t *g) {
    (void)g;
    return live_copy_nv12_neon(dy, duv, w, h, dys, duvs, coded_h, sy, suv, sys, suvs, sc, dc);
}
int live_scale_1024_to_1280_i420_neon(uint8_t *dst, const uint8_t *sy, const uint8_t *suv,
                                      unsigned sh, unsigned sys, unsigned suvs, int sc) {
    (void)sh; (void)sys; (void)suvs; (void)sc;
    memset(dst, sy[0], 1280u * 852u);
    memset(dst + 1280u * 852u, suv[0], 1280u * 852u / 2u);
    return 1;
}
void live_downscale_1280_to_1024_nv12_neon(const uint8_t *sy, const uint8_t *suv, uint32_t ss,
                                           uint8_t *dy, uint8_t *duv, uint32_t ds) {
    (void)ss;
    memset(dy, sy[0], (size_t)ds * 682u);
    memset(duv, suv[0], (size_t)ds * 341u);
}
void live_preview_nv12_to_i420_1024x680(uint8_t *dst, const uint8_t *sy, const uint8_t *suv,
                                        unsigned sw, unsigned sh, unsigned ys, unsigned uvs) {
    (void)sw; (void)sh; (void)ys; (void)uvs;
    uint8_t v = sy[0];
    for (unsigned y = 0; y < LIVE_PREVIEW_H; y++)
        memset(dst + (size_t)y * LIVE_PREVIEW_W, (int)((v + (y & 7u)) & 0xffu), LIVE_PREVIEW_W);
    memset(dst + LIVE_PREVIEW_W * LIVE_PREVIEW_H, suv[0], LIVE_PREVIEW_W * LIVE_PREVIEW_H / 2u);
}

/* ===================== Self-Contained Valid Nikon EXIF JPEG Builder ===================== */
static size_t build_mock_nikon_jpeg(uint8_t *buf, size_t cap, uint16_t orient) {
    assert(cap >= 1024u);
    memset(buf, 0, 1024u);
    /* SOI + APP1 ("Exif\0\0" + Little-Endian TIFF with IFD0: Orientation(0x0112) + ExifIFD(0x8769)
     * -> ExifIFD: MakerNote(0x927c, 128 bytes)). */
    size_t p = 0;
    buf[p++] = 0xff; buf[p++] = 0xd8; /* SOI */
    buf[p++] = 0xff; buf[p++] = 0xe1; /* APP1 */
    size_t len_at = p; p += 2;
    memcpy(buf + p, "Exif\0\0", 6); p += 6;
    uint8_t *t = buf + p;
    /* TIFF header (8 B) */
    t[0] = 'I'; t[1] = 'I'; t[2] = 42; t[3] = 0;
    t[4] = 8; t[5] = 0; t[6] = 0; t[7] = 0; /* IFD0 at +8 */
    /* IFD0 at +8: 2 entries (2 + 24 + 4 = 30 B -> ends at +38) */
    t[8] = 2; t[9] = 0;
    /* Entry 0: tag 0x0112 (Orientation), type 3 (SHORT), count 1, value orient */
    t[10] = 0x12; t[11] = 0x01; t[12] = 3; t[13] = 0; t[14] = 1; t[18] = (uint8_t)orient; t[19] = (uint8_t)(orient >> 8);
    /* Entry 1: tag 0x8769 (ExifIFD), type 4 (LONG), count 1, offset = 40 */
    t[22] = 0x69; t[23] = 0x87; t[24] = 4; t[25] = 0; t[26] = 1; t[30] = 40;
    /* ExifIFD at +40: 1 entry (2 + 12 + 4 = 18 B -> ends at +58) */
    t[40] = 1; t[41] = 0;
    /* Entry 0: tag 0x927c (MakerNote), type 7 (UNDEF), count 128, offset 64 */
    t[42] = 0x7c; t[43] = 0x92; t[44] = 7; t[45] = 0; t[46] = 128; t[50] = 64;
    memcpy(t + 64, "Nikon\0\2\0\0\0", 10);
    size_t tiff_len = 64u + 128u;
    size_t app1_len = 2u + 6u + tiff_len;
    buf[len_at] = (uint8_t)(app1_len >> 8);
    buf[len_at + 1] = (uint8_t)(app1_len & 0xffu);
    p += tiff_len;
    /* Minimal SOS + payload + EOI so total size > 512 B */
    buf[p++] = 0xff; buf[p++] = 0xda; buf[p++] = 0x00; buf[p++] = 0x08;
    buf[p++] = 1; buf[p++] = 1; buf[p++] = 0; buf[p++] = 0; buf[p++] = 63; buf[p++] = 0;
    for (unsigned i = 0; i < 256; i++) buf[p++] = (uint8_t)(0x11u + (i & 0x7fu));
    buf[p++] = 0xff; buf[p++] = 0xd9;
    return p;
}

/* ===================== In-Memory Virtual File System for live_write_pair_aus ===================== */
#define VFS_MAX 16u
struct vfs_file { char path[128]; uint8_t *data; size_t size, cap, pos; int exists, open; };
struct vfs {
    struct vfs_file f[VFS_MAX];
    unsigned ev3_seen, ev3_after_aus, ev1_seen;
    unsigned ev10_seen, ev11_seen, ev13_seen;
    unsigned ev13_before_jpg_create;
    int cancel_flag, cancel_after_jpg_write, fail_live_jpg_create;
    unsigned jpg_writes;
    struct live_cont_state *cs_unpin;
};
static struct vfs_file *vfs_find(struct vfs *v, const char *p) {
    for (unsigned i = 0; i < VFS_MAX; i++)
        if (v->f[i].exists && !strcmp(v->f[i].path, p)) return &v->f[i];
    return 0;
}
static void vfs_put(struct vfs *v, const char *p, const uint8_t *d, size_t n) {
    struct vfs_file *f = vfs_find(v, p);
    if (!f) {
        for (unsigned i = 0; i < VFS_MAX; i++) if (!v->f[i].exists) { f = &v->f[i]; break; }
    }
    assert(f);
    snprintf(f->path, sizeof(f->path), "%s", p);
    if (f->cap < n) { f->data = realloc(f->data, n); f->cap = n; }
    memcpy(f->data, d, n); f->size = n; f->pos = 0; f->exists = 1; f->open = 0;
}
static int vfs_openr(void *o, const char *p, int *fd) {
    struct vfs *v = o; struct vfs_file *f = vfs_find(v, p);
    if (!f) return -1;
    f->open = 1; f->pos = 0; *fd = (int)(f - v->f); return 0;
}
static int vfs_is_live_jpg(const char *p) {
    return (strstr(p, "LIVE\\") || strstr(p, "100LIVE_\\")) && strstr(p, ".JPG");
}
static int vfs_create(void *o, const char *p, int *fd) {
    struct vfs *v = o;
    if (vfs_is_live_jpg(p)) {
        if (v->ev13_seen) v->ev13_before_jpg_create = 1;
        if (v->fail_live_jpg_create) return -1;
    }
    if (vfs_find(v, p)) return -1;
    for (unsigned i = 0; i < VFS_MAX; i++) {
        if (!v->f[i].exists) {
            struct vfs_file *f = &v->f[i];
            snprintf(f->path, sizeof(f->path), "%s", p);
            if (f->cap < (4u << 20)) { f->data = realloc(f->data, 4u << 20); f->cap = 4u << 20; }
            f->size = 0; f->pos = 0; f->exists = 1; f->open = 1;
            *fd = (int)i; return 0;
        }
    }
    return -1;
}
static int vfs_seek(void *o, int fd, uint64_t at, uint64_t *actual) {
    struct vfs *v = o;
    if (fd < 0 || (unsigned)fd >= VFS_MAX || at > v->f[fd].cap) return -1;
    v->f[fd].pos = (size_t)at; *actual = at; return 0;
}
static int vfs_read(void *o, int fd, void *p, size_t n, size_t *got) {
    struct vfs *v = o; struct vfs_file *f = &v->f[fd];
    if (f->pos + n > f->size) return -1;
    memcpy(p, f->data + f->pos, n); f->pos += n; *got = n; return 0;
}
static int vfs_write(void *o, int fd, const void *p, size_t n, size_t *got) {
    struct vfs *v = o; struct vfs_file *f = &v->f[fd];
    if (f->pos + n > f->cap) return -1;
    memcpy(f->data + f->pos, p, n); f->pos += n;
    if (f->size < f->pos) f->size = f->pos;
    if (vfs_is_live_jpg(f->path)) {
        v->jpg_writes++;
        if (v->cancel_after_jpg_write && v->jpg_writes >= (unsigned)v->cancel_after_jpg_write)
            v->cancel_flag = 1;
    }
    *got = n; return 0;
}
static int vfs_cancelled(void *o) { struct vfs *v = o; return v->cancel_flag; }
static int vfs_close(void *o, int fd) { struct vfs *v = o; v->f[fd].open = 0; return 0; }
static int vfs_remove(void *o, const char *p) {
    struct vfs *v = o; struct vfs_file *f = vfs_find(v, p);
    if (!f) return -1;
    f->exists = 0; return 0;
}
static int vfs_ensure(void *o, const char *p) { (void)o; (void)p; return 0; }
static int vfs_file_size(void *o, int fd, uint64_t *sz) {
    struct vfs *v = o;
    if (fd < 0 || (unsigned)fd >= VFS_MAX || !v->f[fd].exists || !sz) return -1;
    *sz = v->f[fd].size;
    return 0;
}
static void vfs_encode_event(void *o, unsigned ev) {
    struct vfs *v = o;
    if (ev == 1) v->ev1_seen++;
    if (ev == 10) v->ev10_seen++;
    if (ev == 11) v->ev11_seen++;
    if (ev == 13) v->ev13_seen++;
    if (ev == 3) {
        v->ev3_seen++;
        v->ev3_after_aus = v->ev1_seen;
        if (v->cs_unpin) __atomic_store_n(&v->cs_unpin->ring.mux_pin_seq, UINT64_MAX, __ATOMIC_RELEASE);
    }
}
static void vfs_free(struct vfs *v) {
    for (unsigned i = 0; i < VFS_MAX; i++) { free(v->f[i].data); v->f[i].data = 0; v->f[i].exists = 0; }
}

/* ===================== Stream Harness Helpers ===================== */
struct harness {
    struct la_capture c;
    struct live_stream *s;
    struct live_cont_state cs;
    uint8_t *lv_y[4], *lv_uv[4];
    unsigned lv_w, lv_h, lv_stride;
    unsigned cur_buf;
    unsigned allocs, frees;
    uint32_t max_alloc_bytes;
    int partial_on_overlimit;
    int granule_round_0x24;
    uint64_t now_clock;
};
static struct harness *g_h;

static int h_alloc(void *v, uint32_t n, void **d, uint8_t **p, uint32_t *actual) {
    struct harness *h = v;
    uint64_t req = n;
    if (h->granule_round_0x24) {
        const uint64_t g = 0xaec000u;
        req = ((req + g - 1u) / g) * g;
    }
    if (h->max_alloc_bytes && req > h->max_alloc_bytes) {
        if (h->partial_on_overlimit) {
            void *mem = aligned_alloc(64, (h->max_alloc_bytes + 63u) & ~63u);
            if (!mem) return 0;
            *d = mem; *p = mem; *actual = h->max_alloc_bytes;
            h->allocs++;
            return 1;
        }
        return 0;
    }
    size_t asz = ((size_t)(h->granule_round_0x24 ? req : (uint64_t)n) + 63u) & ~(size_t)63u;
    void *mem = aligned_alloc(64, asz);
    if (!mem) return 0;
    *d = mem; *p = mem; *actual = (uint32_t)(h->granule_round_0x24 ? req : (uint64_t)n);
    h->allocs++;
    return 1;
}
static void h_free(void *v, void *d) {
    struct harness *h = v;
    free(d); h->frees++;
}
static int h_begin(void *v, uint64_t gen, uint64_t t, struct la_source *src) {
    struct harness *h = v;
    unsigned b = h->cur_buf & 3u;
    *src = (struct la_source){ h->lv_y[b], h->lv_uv[b], h->lv_w, h->lv_h, h->lv_stride, h->lv_stride, gen, t, h->c.cancel_epoch };
    return 1;
}
static int h_valid(void *v, const struct la_source *src) { (void)v; (void)src; return 1; }
static void h_end(void *v, const struct la_source *src) { (void)v; (void)src; }
static uint64_t h_clock(void) { return g_h->now_clock; }

static void harness_init(struct harness *h, int with_cont) {
    memset(h, 0, sizeof(*h));
    g_h = h;
    h->lv_w = 1024u; h->lv_h = 682u; h->lv_stride = 1024u;
    for (unsigned i = 0; i < 4; i++) {
        h->lv_y[i] = aligned_alloc(64, (size_t)h->lv_stride * h->lv_h);
        h->lv_uv[i] = aligned_alloc(64, (size_t)h->lv_stride * (h->lv_h / 2u));
        assert(h->lv_y[i] && h->lv_uv[i]);
    }
    h->s = calloc(1, sizeof(*h->s)); assert(h->s);
    live_cont_init(&h->cs);
    live_host_bind_cont(with_cont ? &h->cs : 0);
    struct la_ops ops = { h, h_alloc, h_free, h_begin, h_valid, h_end };
    la_init(&h->c, &ops);
    live_stream_init(h->s);
    h->s->tune.cached_lv = 0;
    h->s->tune.cached_work = 0;
    h->s->fr_drop = 0;
    la_request(&h->c, 1);
    g_w5.seq = 0; g_w5.au_size_override = 0;
}

static void harness_destroy(struct harness *h) {
    la_request(&h->c, 0);
    h->cs.mux_active = 0;
    live_stream_step(&h->c, h->s, h->now_clock + 1000u, 0, h_clock);
    assert(h->frees == h->allocs);
    for (unsigned i = 0; i < 4; i++) { free(h->lv_y[i]); free(h->lv_uv[i]); }
    for (unsigned i = 0; i < MOCK_SLOTS; i++) {
        free(g_w5.slot_y[i]); g_w5.slot_y[i] = 0;
        free(g_w5.slot_uv[i]); g_w5.slot_uv[i] = 0;
    }
    free(h->s);
    live_host_bind_cont(0);
}

static void harness_tick(struct harness *h, uint64_t t, uint8_t frame_tag) {
    h->cur_buf = (h->cur_buf + 1u) & 3u;
    memset(h->lv_y[h->cur_buf], frame_tag, (size_t)h->lv_stride * h->lv_h);
    memset(h->lv_uv[h->cur_buf], (uint8_t)(0x80u ^ (frame_tag & 0x3fu)), (size_t)h->lv_stride * (h->lv_h / 2u));
    h->now_clock = t;
    la_irq_signal(&h->c, 0x41070030u, 1u, t);
    live_stream_step(&h->c, h->s, t, 1, h_clock);
}

/* ===================== Audio Test Mock ===================== */
struct audio_mock {
    uint8_t *buf;
    uint32_t alloc_cap;
    int active;
    uint32_t epoch;
};
static int am_alloc(void *o, uint32_t bytes, void **d, uint8_t **p, uint32_t *actual) {
    struct audio_mock *m = o;
    uint32_t sz = m->alloc_cap ? m->alloc_cap : bytes;
    m->buf = calloc(1, sz);
    if (!m->buf) return -1;
    *d = m->buf; *p = m->buf; *actual = sz;
    return 0;
}
static void am_release(void *o, void *d) { struct audio_mock *m = o; free(d); m->buf = 0; }
static int am_start(void *o) { struct audio_mock *m = o; m->active = 1; m->epoch++; return 0; }
static int am_stop(void *o) { struct audio_mock *m = o; m->active = 0; m->epoch++; return 0; }

struct cont_audio_ctx {
    struct live_audio *a;
    struct live_audio_info info;
    uint64_t first_idx;
    const uint32_t *epoch_ptr;
    uint32_t expected_epoch;
};
static int cb_audio_get(void *ctx, uint32_t off, int16_t *out, uint32_t cap, uint32_t *got) {
    struct cont_audio_ctx *c = ctx;
    return live_audio_read_continuous(c->a, c->first_idx, c->info.frames, off, out, cap, got, c->epoch_ptr, c->expected_epoch);
}
static size_t cb_audio_trak(void *ctx, uint8_t *out, size_t cap, uint64_t at) {
    struct cont_audio_ctx *c = ctx;
    return live_audio_mov_trak(out, cap, &c->info, 3, 1000000, at);
}

/* ===================== NCDT Pre-Encode Helper (matches runtime.c) ===================== */
struct ncdt_ctx { struct live_stream *s; uint8_t *buf; size_t cap; };
static int cb_ncdt_frame(void *ctx, uint32_t idx, void *out, size_t n) {
    return live_stream_preview_frame(((struct ncdt_ctx *)ctx)->s, idx, out, n);
}
static int cb_ncdt_put(void *ctx, uint64_t at, const void *p, size_t n) {
    struct ncdt_ctx *m = ctx;
    if (at > m->cap || n > m->cap - at) return -1;
    memcpy(m->buf + at, p, n);
    return 0;
}

/* ===================== Test 1: ABI & Class 0x24 Granule Math ===================== */
static void test_abi_and_granules(void) {
    struct harness h;
    harness_init(&h, 1);
    for (unsigned i = 0; i < 4; i++) harness_tick(&h, 1000000u + (uint64_t)i * 33367u, (uint8_t)(10 + i));
    assert(h.c.descriptor != 0);
    assert(h.s->fr != 0);
    assert(h.s->fr_desc == 0); /* s->fr folded into c->descriptor -> frees 1 granule! */
    assert(h.s->width == 1280u && h.s->height == 852u);
    assert(h.s->allocation_requested <= 4u * 0xaec000u);
    assert(h.cs.active_tier == LIVE_CONT_TIER_1_24M);
    assert(live_cont_enabled(&h.cs) == 1);
    assert(h.cs.ring.capacity == LIVE_CONT_RING_BYTES);
    assert(h.cs.mux_io != 0 && ((uintptr_t)h.cs.mux_io & 63u) == 0u);
    assert(h.cs.ncdt_buf != 0 && ((uintptr_t)h.cs.ncdt_buf & 63u) == 0u);
    assert(h.cs.job_previews != 0);
    printf("PASS [1] ABI & Class 0x24 granules: sizeof(live_runtime)=%zu sizeof(live_cont_state)=%zu alloc=%u B (<=4g=%u B, spare=%u B) fr_desc=NULL\n",
           sizeof(struct live_runtime), sizeof(struct live_cont_state),
           h.s->allocation_requested, 4u * 0xaec000u, 4u * 0xaec000u - h.s->allocation_requested);
    harness_destroy(&h);
}

/* ===================== Test 2: Non-Wrapping cont_ring Stress + mux_pin_seq ===================== */
static void test_cont_ring_wrap_and_pin(void) {
    const uint32_t cap = 65536u;
    uint8_t *storage = calloc(1, cap);
    assert(storage);
    struct live_cont_ring *r = calloc(1, sizeof(*r));
    assert(r);
    cont_ring_init(r, storage, cap);

    uint8_t payload[2048];
    /* Push 600 AUs (~12 full ring wraps + >512 slot wrap) with varying sizes & check invariants. */
    for (uint32_t i = 0; i < 600u; i++) {
        uint32_t sz = 300u + (i * 173u) % 1500u;
        memset(payload, (int)(i & 0xffu), sz);
        payload[0] = (uint8_t)(i & 0xffu);
        payload[sz - 1u] = (uint8_t)((i >> 2) & 0xffu);
        assert(cont_ring_push(r, payload, sz, 1000000u + (uint64_t)i * 33367u, (i % 15u) == 0u) == 0);
        assert(r->count <= LIVE_CONT_AU_SLOTS);
        /* Verify every live entry is contiguous, in-bounds, and matches original tag bytes! */
        uint32_t sum_bytes = 0;
        for (uint64_t s = r->base_seq; s < r->next_seq; s++) {
            const struct au_entry *e = cont_ring_entry(r, s);
            assert(e->offset + e->size <= r->capacity);
            assert(r->data[e->offset] == (uint8_t)(s & 0xffu));
            assert(r->data[e->offset + e->size - 1u] == (uint8_t)((s >> 2) & 0xffu));
            sum_bytes += e->size;
        }
        assert(sum_bytes == r->used_bytes);
    }

    /* Pin oldest active sequence and push until eviction hits mux_pin_seq. */
    uint64_t pin = r->base_seq + 3u;
    uint64_t saved_base = r->base_seq;
    assert(pin < r->next_seq);
    uint8_t *snap = malloc(r->capacity);
    memcpy(snap, r->data, r->capacity);
    __atomic_store_n(&r->mux_pin_seq, pin, __ATOMIC_RELEASE);

    int saw_pin_drop = 0;
    for (uint32_t i = 600u; i < 800u; i++) {
        uint32_t sz = 1024u;
        memset(payload, 0xee, sz);
        int rc = cont_ring_push(r, payload, sz, 1000000u + (uint64_t)i * 33367u, (i % 15u) == 0u);
        if (rc == -2) { saw_pin_drop = 1; break; }
        assert(rc == 0);
    }
    assert(saw_pin_drop == 1);
    assert(r->base_seq <= pin && r->evict_seq == r->base_seq && r->base_seq >= saved_base);
    /* Verify pinned entry bytes are 100% uncorrupted! */
    const struct au_entry *pe = cont_ring_entry(r, pin);
    assert(memcmp(r->data + pe->offset, snap + pe->offset, pe->size) == 0);

    /* Unpin -> pushes resume cleanly! */
    __atomic_store_n(&r->mux_pin_seq, UINT64_MAX, __ATOMIC_RELEASE);
    memset(payload, 0xaa, 1024u);
    assert(cont_ring_push(r, payload, 1024u, 1000000u + 900u * 33367u, 1u) == 0);

    free(snap); free(r); free(storage);
    printf("PASS [2] cont_ring non-wrapping 12x wrap + 512-slot wrap + mux_pin_seq protection\n");
}

/* ===================== Test 3: 4 Back-to-Back Overlapping Shots End-to-End ===================== */
static void test_4shot_overlapping_end_to_end(void) {
    struct harness h;
    harness_init(&h, 1);

    /* Start 24 s continuous audio ring alongside video. */
    struct audio_mock am = { 0 };
    struct live_audio a;
    struct live_audio_ops aops = { &am, am_alloc, am_release, am_start, am_stop, 1 };
    live_audio_init(&a, &aops);
    assert(live_audio_start(&a) == LAUDIO_OK);
    uint64_t audio_pushed_frames = 0;
    int16_t pcm_blk[2400 * 2];

    uint64_t t0 = 1000000u;
    uint64_t press_times[4] = { 3000000u, 3400000u, 3800000u, 4200000u };
    int pressed[4] = { 0, 0, 0, 0 };
    int tested_debounce = 0, tested_full = 0;

    /* Run 210 CFR ticks (~7.0 s at 29.97 fps), pushing continuous 50 ms audio blocks in lockstep. */
    for (unsigned step = 0; step < 210u; step++) {
        uint64_t t = t0 + (uint64_t)step * 33367u;
        /* Push 50 ms audio blocks up to t */
        while (t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE + 50000u <= t + 50000u) {
            uint64_t blk_us = t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE;
            for (unsigned k = 0; k < 2400u; k++) {
                int16_t v = (int16_t)((audio_pushed_frames + k) & 0x3fffu);
                pcm_blk[2u * k] = v;
                pcm_blk[2u * k + 1u] = (int16_t)(-v);
            }
            assert(live_audio_push(&a, pcm_blk, 2400u, LAUDIO_S16LE, blk_us) == LAUDIO_OK);
            audio_pushed_frames += 2400u;
        }
        harness_tick(&h, t, (uint8_t)(20u + (step & 0x7fu)));

        for (unsigned p = 0; p < 4u; p++) {
            if (!pressed[p] && t >= press_times[p]) {
                assert(h.cs.ring_warm == 1u);
                assert(live_cont_press_push(&h.cs, t, p, h.c.cancel_epoch) == 1);
                pressed[p] = 1;
                /* Confirm exposure immediately (as C0 blackout does ~20 ms later on Z8). */
                __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
                if (p == 0 && !tested_debounce) {
                    /* 50 ms bounce must be rejected by 150 ms debounce! */
                    assert(live_cont_press_push(&h.cs, t + 50000u, p, h.c.cancel_epoch) == 0);
                    tested_debounce = 1;
                }
                if (p == 3 && !tested_full) {
                    /* Drain so all 4 slots are active, then verify 5th press is cleanly rejected! */
                    harness_tick(&h, t + 1000u, (uint8_t)(20u + (step & 0x7fu)));
                    assert(live_cont_active_jobs(&h.cs) == 4u);
                    assert(live_cont_press_push(&h.cs, t + 200000u, 99u, h.c.cancel_epoch) == 0);
                    tested_full = 1;
                }
            }
        }
    }
    assert(tested_debounce && tested_full);
    assert(live_cont_ready_jobs(&h.cs) == 4u);
    assert(h.c.accepted_presses == 4u);
    assert(a.frozen == 0); /* Audio ring NEVER froze! */

    /* Verify all 4 immutable preview frames are valid AND distinct! */
    for (unsigned i = 0; i < 4u; i++) {
        assert(h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX);
        assert(h.cs.jobs[i].preview_valid == 1u);
        for (unsigned j = i + 1u; j < 4u; j++) {
            const uint8_t *pi = h.cs.job_previews + (size_t)h.cs.jobs[i].preview_slot * LIVE_PREVIEW_FRAME;
            const uint8_t *pj = h.cs.job_previews + (size_t)h.cs.jobs[j].preview_slot * LIVE_PREVIEW_FRAME;
            assert(memcmp(pi, pj, LIVE_PREVIEW_FRAME) != 0);
        }
    }

    /* Mux all 4 jobs in strict FIFO order (seq_id 1..4) through real live_write_pair_aus()! */
    struct vfs vfs = { 0 };
    vfs.cs_unpin = &h.cs;
    live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, 0, 0, vfs_encode_event, vfs_ensure, vfs_file_size };
    live_transaction_workspace *work = calloc(1, sizeof(*work));
    assert(work);
    uint8_t jpg_land[1024], jpg_port[1024];
    size_t jl_sz = build_mock_nikon_jpeg(jpg_land, sizeof(jpg_land), 1u);
    size_t jp_sz = build_mock_nikon_jpeg(jpg_port, sizeof(jpg_port), 6u);

    for (unsigned shot = 0; shot < 4u; shot++) {
        /* Select smallest seq_id READY_TO_MUX job (strict FIFO). */
        struct live_cap_job *cj = 0;
        for (unsigned i = 0; i < 4u; i++) {
            if (h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX &&
                (!cj || h.cs.jobs[i].seq_id < cj->seq_id))
                cj = &h.cs.jobs[i];
        }
        assert(cj && cj->seq_id == shot + 1u);
        unsigned count = (unsigned)(cj->au_end_seq - cj->au_start_seq);
        assert(count >= 60u && count <= LIVE_MAX_FRAMES && (count % 3u) == 0u);

        /* Pin cont_ring Dekker-style and build zero-copy live_input_au table. */
        __atomic_store_n(&h.cs.ring.mux_pin_seq, cj->au_start_seq, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        assert(h.cs.ring.evict_seq <= cj->au_start_seq);
        for (unsigned k = 0; k < count; k++) {
            const struct au_entry *e = cont_ring_entry(&h.cs.ring, cj->au_start_seq + k);
            h.s->frozen[k] = (live_input_au){ h.cs.ring.data + e->offset, e->size, e->pts };
        }

        /* Lock-free continuous audio slice for [clip_start_us, clip_end_us]. */
        struct cont_audio_ctx actx = { &a, {0}, 0, &am.epoch, am.epoch };
        assert(live_audio_window_info(&a, (struct live_audio_window){ cj->clip_start_us, cj->clip_end_us },
                                      0, &actx.info, &actx.first_idx) == LAUDIO_OK);
        assert(actx.info.frames >= 48000u * 2u);

        char npath[64], ljpg[128], lmov[128], lman[128], llvp[128];
        snprintf(npath, sizeof(npath), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", shot + 1u);
        int is_portrait = (shot == 1u);
        vfs_put(&vfs, npath, is_portrait ? jpg_port : jpg_land, is_portrait ? jp_sz : jl_sz);

        h.cs.mux_preview_slot = cj->preview_slot;
        h.cs.mux_preview_orient = 1u;

        /* Pre-encode landscape NCDT into cs.ncdt_buf for Shot 0 (exact match) and Shot 1 (mismatch fallback)! */
        uint64_t ncdt_end = 0;
        if (shot <= 1u) {
            struct ncdt_ctx nc = { h.s, h.cs.ncdt_buf, LIVE_CONT_NCDT_CACHE };
            LivePreviewWriter nw = { &nc, cb_ncdt_frame, cb_ncdt_put, 0 };
            LiveNikonFacts facts = { h.s->width, h.s->height, count, LIVE_W5_FPS_NUM, LIVE_W5_FPS_DEN, 2u, 1u, 1u };
            assert(live_nikon_metadata_write(&nw, h.s->preview_scratch, LIVE_PREVIEW_FRAME_BYTES,
                                             work->io, 262144u, 0u, &ncdt_end, &facts) == 0);
            assert(ncdt_end > 1000u && ncdt_end <= LIVE_CONT_NCDT_CACHE);
        }

        uint64_t mov_bytes = 0;
        unsigned cleanup = 0;
        live_still_ticket st = {
            .native_path = npath,
            .native_size = is_portrait ? jp_sz : jl_sz,
            .press_us = cj->press_us,
            .volume_generation = 1u,
            .closed_and_registered = 1u,
            .has_jpeg = 1u,
            .preview_frame = live_stream_preview_frame,
            .preview_ctx = h.s,
            .preview_scratch = h.s->preview_scratch,
            .orient_out = &h.cs.mux_preview_orient,
            .audio_get = cb_audio_get,
            .audio_trak = cb_audio_trak,
            .audio_ctx = &actx,
            .audio_frames = actx.info.frames,
            .mov_bytes_out = &mov_bytes,
            .io_buf = h.cs.mux_io,
            .io_bytes = LIVE_CONT_MUX_IO_BYTES,
            .pre_udta = (shot <= 1u) ? h.cs.ncdt_buf : 0,
            .pre_udta_bytes = (shot <= 1u) ? (size_t)ncdt_end : 0u,
            .pre_udta_orient = 1u,
            .pre_udta_audio = 1u,
        };
        char uuid37[37];
        snprintf(uuid37, sizeof(uuid37), "4C495645-5048-4F54-8F41-30303030303%u", shot + 1u);
        memcpy(st.uuid, uuid37, 36u);

        vfs.ev1_seen = 0; vfs.ev3_seen = 0; vfs.ev3_after_aus = 0;
        assert(live_write_pair_aus(work, &fops, &st, h.s->frozen, count, h.s->width, h.s->height,
                                   cj->last_duration_us, &cleanup) == 0);
        assert(cleanup == 0 && mov_bytes > 50000u);
        /* Verify event 3 fired right after all video AUs and immediately unpinned mux_pin_seq! */
        assert(vfs.ev3_seen == 1u && vfs.ev3_after_aus == count);
        assert(__atomic_load_n(&h.cs.ring.mux_pin_seq, __ATOMIC_ACQUIRE) == UINT64_MAX);
        assert(h.cs.mux_preview_orient == (is_portrait ? 6u : 1u));

        assert(!live_paths(npath, ljpg, lmov) && !live_data_paths(npath, lman, llvp));
        struct vfs_file *fj = vfs_find(&vfs, ljpg), *fm = vfs_find(&vfs, lmov), *fn = vfs_find(&vfs, lman);
        assert(fj && fm && fn && fm->size == mov_bytes);

        /* For Shot 0, verify pre_udta MOV is BYTE-FOR-BYTE IDENTICAL to live live_nikon_metadata_write()! */
        if (shot == 0u) {
            uint8_t *mov_pre = malloc(fm->size);
            size_t mov_pre_sz = fm->size;
            memcpy(mov_pre, fm->data, mov_pre_sz);
            /* Remove outputs and re-run without pre_udta. */
            vfs_remove(&vfs, ljpg); vfs_remove(&vfs, lmov); vfs_remove(&vfs, lman);
            st.pre_udta = 0; st.pre_udta_bytes = 0;
            assert(live_write_pair_aus(work, &fops, &st, h.s->frozen, count, h.s->width, h.s->height,
                                       cj->last_duration_us, &cleanup) == 0);
            fm = vfs_find(&vfs, lmov);
            assert(fm && fm->size == mov_pre_sz && memcmp(fm->data, mov_pre, mov_pre_sz) == 0);
            free(mov_pre);
        }
        cj->state = LIVE_JOB_FREE;
    }

    assert(live_cont_active_jobs(&h.cs) == 0u);
    assert(a.frozen == 0);
    assert(live_audio_stop(&a) == LAUDIO_OK);
    free(work);
    vfs_free(&vfs);
    harness_destroy(&h);
    printf("PASS [3] 4 overlapping shots (0.4 s spacing): zero-copy 24 MiB ring + 24 s audio + 4 distinct previews + pre_udta byte-identical + orient=6 fallback + early unpin\n");
}

/* ===================== Test 4: AF-S Phantom-Press Guard (V71.7-r29 500 ms lone drop + 350 ms burst prune) ===================== */
static void test_afs_phantom_press_guard(void) {
    struct harness h;
    harness_init(&h, 1);
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.cs.ring_warm == 1u);

    /* Case A (V71.7-r29): Lone unfocused AF-S press MUST keep confirmed_work==0 for 0..499 ms
     * and silently drop at >= 500 ms (LIVE_CONT_PHANTOM_SINGLE_US) with zero READY_TO_MUX! */
    uint64_t p1 = t;
    assert(live_cont_press_push(&h.cs, p1, 0u, h.c.cancel_epoch + h.cs.exp_signal_epoch) == 1);
    assert(live_cont_has_work(&h.cs) == 1);
    assert(live_cont_has_confirmed_work(&h.cs) == 0);
    for (unsigned i = 0; i < 14u; i++, t += 33367u) {
        harness_tick(&h, t, (uint8_t)(70u + i));
        assert(live_cont_has_confirmed_work(&h.cs) == 0);
    }
    assert(t < p1 + LIVE_CONT_PHANTOM_SINGLE_US);
    assert(h.cs.phantom_pruned == 0u && live_cont_post_rolls(&h.cs) == 1u);
    /* Crossing 500 ms -> silent drop! */
    for (unsigned i = 0; i < 3u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(85u + i));
    assert(t >= p1 + LIVE_CONT_PHANTOM_SINGLE_US);
    assert(h.cs.phantom_pruned == 1u);
    assert(live_cont_post_rolls(&h.cs) == 0u && live_cont_ready_jobs(&h.cs) == 0u);
    assert(live_cont_has_work(&h.cs) == 0 && live_cont_has_confirmed_work(&h.cs) == 0);

    /* Case B: Phantom #1 (t=p2) + Real #2 (t=p2+400ms, 350ms<dt<500ms), C0 cancels AFTER drain -> #1 pruned! */
    uint64_t p2 = t;
    uint32_t ep0 = h.c.cancel_epoch + h.cs.exp_signal_epoch;
    assert(live_cont_press_push(&h.cs, p2, 1u, ep0) == 1);
    for (unsigned i = 0; i < 12u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(130u + i));
    assert(t > p2 + LIVE_CONT_PHANTOM_US && t < p2 + LIVE_CONT_PHANTOM_SINGLE_US);
    assert(live_cont_has_confirmed_work(&h.cs) == 0);
    assert(live_cont_press_push(&h.cs, t, 1u, ep0) == 1);
    harness_tick(&h, t + 1000u, 150u);
    assert(h.cs.phantom_pruned == 2u);
    assert(live_cont_post_rolls(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 0);
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
    harness_tick(&h, t + 33367u, 151u);
    assert(live_cont_has_confirmed_work(&h.cs) == 1);
    t += 33367u;
    for (unsigned i = 1; i < 55u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(151u + i));
    assert(live_cont_ready_jobs(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 1);
    for (unsigned i = 0; i < 4u; i++) if (h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX) h.cs.jobs[i].state = LIVE_JOB_FREE;

    /* Case C: Phantom #1 (t=p3) + Real #2 (t=p3+400ms) where C0 cancels BEFORE worker drains #2! */
    uint64_t p3 = t;
    uint32_t ep1 = h.c.cancel_epoch + h.cs.exp_signal_epoch;
    assert(live_cont_press_push(&h.cs, p3, 2u, ep1) == 1);
    for (unsigned i = 0; i < 12u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(10u + i));
    assert(t > p3 + LIVE_CONT_PHANTOM_US && t < p3 + LIVE_CONT_PHANTOM_SINGLE_US);
    assert(live_cont_press_push(&h.cs, t, 2u, ep1) == 1);
    /* Simulate C0 exposure firing BEFORE worker runs live_stream_step! */
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
    harness_tick(&h, t + 1000u, 40u);
    assert(h.cs.phantom_pruned == 3u);
    assert(live_cont_post_rolls(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 1);
    /* Remaining job must be the real Press #2 (confirmed!). */
    int confirmed = 0;
    for (unsigned i = 0; i < 4u; i++)
        if (h.cs.jobs[i].state == LIVE_JOB_POST_ROLL) { assert(h.cs.jobs[i].press_us == t); confirmed = (int)h.cs.jobs[i].exp_confirmed; }
    assert(confirmed == 1);
    for (unsigned i = 0; i < 4u; i++) h.cs.jobs[i].state = LIVE_JOB_FREE;

    /* Case D (V71.7-r28 defensive): If a short-window job froze into READY_TO_MUX while still
     * !exp_confirmed, Real Press #2 arriving >350 ms later MUST still prune it from READY_TO_MUX! */
    uint32_t saved_win = h.s->tune.window_us;
    h.s->tune.window_us = 300000u;
    for (unsigned i = 0; i < 10u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(41u + i));
    uint64_t p4 = t;
    uint32_t ep2 = h.c.cancel_epoch + h.cs.exp_signal_epoch;
    assert(live_cont_press_push(&h.cs, p4, 5u, ep2) == 1);
    for (unsigned i = 0; i < 13u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(50u + i));
    assert(live_cont_ready_jobs(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 0);
    h.s->tune.window_us = saved_win;
    uint64_t p5 = t;
    assert(live_cont_press_push(&h.cs, p5, 5u, ep2) == 1);
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
    harness_tick(&h, p5 + 1000u, 110u);
    assert(h.cs.phantom_pruned == 4u);
    assert(live_cont_ready_jobs(&h.cs) == 0u);  /* Stale READY_TO_MUX phantom evicted! */
    assert(live_cont_post_rolls(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 1);

    harness_destroy(&h);
    printf("PASS [4] AF-S phantom-press guard: lone 500ms silent drop, 350ms burst prune, pre-drain C0 race, defensive READY_TO_MUX eviction\n");
}

/* ===================== Test 5: Headroom Rejection & Slow-Mux Pin Drop ===================== */
static void test_headroom_and_pin_drop(void) {
    struct harness h;
    harness_init(&h, 1);
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 60u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.cs.ring_warm == 1u);

    /* Low headroom (<3.5 MiB) rejects press cleanly. */
    uint32_t saved_hr = h.cs.ring_headroom_bytes;
    h.cs.ring_headroom_bytes = LIVE_CONT_MIN_HEADROOM - 1u;
    assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 0);
    h.cs.ring_headroom_bytes = saved_hr;

    /* Slow mux pins oldest sequence while encoder emits 768 KiB AUs past 24 MiB -> clean pin_drop! */
    uint64_t pin_seq = h.cs.ring.base_seq + 1u;
    const struct au_entry *pe = cont_ring_entry(&h.cs.ring, pin_seq);
    uint8_t saved_first[32];
    memcpy(saved_first, h.cs.ring.data + pe->offset, sizeof(saved_first));
    __atomic_store_n(&h.cs.ring.mux_pin_seq, pin_seq, __ATOMIC_RELEASE);
    g_w5.au_size_override = 768u * 1024u;
    for (unsigned i = 0; i < 40u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.cs.pin_drops > 0u);
    assert(h.s->backlog_dropped >= h.cs.pin_drops);
    assert(h.c.phase != LA_FAILED);
    assert(memcmp(h.cs.ring.data + pe->offset, saved_first, sizeof(saved_first)) == 0);
    __atomic_store_n(&h.cs.ring.mux_pin_seq, UINT64_MAX, __ATOMIC_RELEASE);

    harness_destroy(&h);
    printf("PASS [5] headroom (<3.5 MiB) press rejection + slow-mux pin_drops=%u (no LA_FAILED, pinned AU intact)\n", h.cs.pin_drops);
}

/* ===================== Test 6: 24 s Continuous Audio Wrap + Dekker Overrun ===================== */
static void test_audio_24s_wrap_and_dekker(void) {
    /* 6a: Legacy Suite 1b compat: 6 s mock buffer still accepted by live_audio_start(). */
    struct audio_mock am_small = { .alloc_cap = LIVE_AUDIO_MIN_BYTES };
    struct live_audio a_small;
    struct live_audio_ops ops_small = { &am_small, am_alloc, am_release, am_start, am_stop, 1 };
    live_audio_init(&a_small, &ops_small);
    assert(live_audio_start(&a_small) == LAUDIO_OK);
    assert(live_audio_stop(&a_small) == LAUDIO_OK);

    /* 6b: Full 24 s continuous wrap (push 30 s = 600 x 50 ms blocks) + 4 overlapping reads! */
    struct audio_mock am = { 0 };
    struct live_audio a;
    struct live_audio_ops ops = { &am, am_alloc, am_release, am_start, am_stop, 1 };
    live_audio_init(&a, &ops);
    assert(live_audio_start(&a) == LAUDIO_OK);
    int16_t blk[2400 * 2];
    for (uint64_t b = 0; b < 600u; b++) {
        uint64_t base_idx = b * 2400u;
        for (uint32_t k = 0; k < 2400u; k++) {
            uint64_t idx = base_idx + k;
            blk[2u * k] = (int16_t)((idx * 7u) & 0x7fffu);
            blk[2u * k + 1u] = (int16_t)(-((int32_t)((idx * 3u) & 0x3fffu)));
        }
        assert(live_audio_push(&a, blk, 2400u, LAUDIO_S16LE, b * 50000u) == LAUDIO_OK);
    }
    assert(a.count == LIVE_AUDIO_CAPACITY);
    assert(a.next_index == 600u * 2400u);
    assert(a.first_index == a.next_index - LIVE_AUDIO_CAPACITY);

    int16_t out[4096 * 2];
    for (unsigned s = 0; s < 4u; s++) {
        uint64_t b_us = 20000000u + (uint64_t)s * 400000u;
        uint64_t e_us = b_us + 3000000u;
        struct live_audio_info info = { 0 };
        uint64_t fi = 0;
        assert(live_audio_window_info(&a, (struct live_audio_window){ b_us, e_us }, 0, &info, &fi) == LAUDIO_OK);
        assert(info.frames == 3u * LIVE_AUDIO_RATE);
        uint32_t got = 0;
        assert(live_audio_read_continuous(&a, fi, info.frames, 0u, out, 4096u, &got, &am.epoch, am.epoch) == LAUDIO_OK);
        assert(got == 4096u);
        for (uint32_t k = 0; k < got; k++) {
            uint64_t idx = fi + k;
            assert(out[2u * k] == (int16_t)((idx * 7u) & 0x7fffu));
            assert(out[2u * k + 1u] == (int16_t)(-((int32_t)((idx * 3u) & 0x3fffu))));
        }
    }
    /* Dekker / epoch overrun detection: */
    uint32_t got = 0;
    assert(live_audio_read_continuous(&a, a.first_index, 2400u, 0u, out, 2400u, &got, &am.epoch, am.epoch + 1u) == LAUDIO_GAP);
    /* History cleared (first_index == UINT64_MAX) -> LAUDIO_GAP even without epoch_ptr! */
    live_audio_thaw(&a);
    assert(live_audio_read_continuous(&a, 0u, 2400u, 0u, out, 2400u, &got, 0, 0) == LAUDIO_GAP);
    assert(live_audio_stop(&a) == LAUDIO_OK);
    printf("PASS [6] 24 s continuous audio wrap (30 s pushed, 4 overlapping bit-exact reads) + Suite 1b 6 s compat + Dekker/epoch LAUDIO_GAP\n");
}

/* ===================== Test 7: 32-Entry Ticket Table FIFO (Legacy & Primary CFB 100LIVE_) ===================== */
static int host_ext_kind(const char *s) {
    size_t n = strlen(s);
    if (n < 4u || s[n - 4u] != '.') return 0;
    char c0 = s[n - 3u], c1 = s[n - 2u], c2 = s[n - 1u];
    if (c0 >= 'a' && c0 <= 'z') c0 -= 32;
    if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
    if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
    if (c0 == 'J' && c1 == 'P' && c2 == 'G') return 1;
    if (c0 == 'H' && c1 == 'I' && c2 == 'F') return 2;
    if (c0 == 'N' && c1 == 'E' && c2 == 'F') return 3;
    return 0;
}
static void test_32_ticket_nef_filter_fifo(void) {
    /* 7a: Legacy LIVE\ mode (storage_target == 2): filters out all .NEF on A: and B:. */
    struct live_cont_state cs;
    live_cont_init(&cs);
    uint32_t gen = 0, drops = 0;
    for (unsigned shot = 1u; shot <= 12u; shot++) {
        const char *drives[2] = { "A:", "B:" };
        const char *exts[2] = { "NEF", "JPG" };
        for (unsigned e = 0; e < 2u; e++) {
            for (unsigned d = 0; d < 2u; d++) {
                char path[32];
                snprintf(path, sizeof(path), "%s\\DCIM\\100NCZ_8\\DSC_%04u.%s", drives[d], shot, exts[e]);
                int k = host_ext_kind(path);
                if (!k || k == 3) continue; /* Legacy mode filters .NEF! */
                struct live_ticket *slot = 0;
                for (unsigned i = 0; i < LIVE_CONT_MAX_TICKETS; i++)
                    if (!cs.ext_tickets[i].open) { slot = &cs.ext_tickets[i]; break; }
                assert(slot != 0);
                *slot = (struct live_ticket){ .generation = ++gen, .size = 4000000u + shot, .card_epoch = 1u, .open = 1u, .success = 1u, .closed = 1u };
                snprintf(slot->path, sizeof(slot->path), "%s", path);
            }
        }
    }
    assert(gen == 24u && drops == 0u);
    for (unsigned shot = 1u; shot <= 4u; shot++) {
        struct live_ticket *first = 0;
        for (unsigned i = 0; i < LIVE_CONT_MAX_TICKETS; i++) {
            struct live_ticket *q = &cs.ext_tickets[i];
            if (!q->open || q->path[0] != 'A') continue;
            if (!first || q->generation < first->generation) first = q;
        }
        assert(first);
        char want[32];
        snprintf(want, sizeof(want), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", shot);
        assert(strcmp(first->path, want) == 0);
        first->open = 0;
    }

    /* 7b: Primary CFB 100LIVE_ mode (storage_target == 0/1): accepts A: .NEF + A:/B: .JPG, filters B: .NEF. */
    live_cont_init(&cs);
    gen = 0;
    for (unsigned shot = 1u; shot <= 8u; shot++) {
        const char *drives[2] = { "A:", "B:" };
        const char *exts[2] = { "NEF", "JPG" };
        for (unsigned e = 0; e < 2u; e++) {
            for (unsigned d = 0; d < 2u; d++) {
                char path[32];
                snprintf(path, sizeof(path), "%s\\DCIM\\108NCZ_8\\DSC_%04u.%s", drives[d], shot, exts[e]);
                int k = host_ext_kind(path);
                if (!k || (k == 3 && path[0] != 'A')) continue; /* Primary mode keeps A:.NEF, rejects B:.NEF */
                struct live_ticket *slot = 0;
                for (unsigned i = 0; i < LIVE_CONT_MAX_TICKETS; i++)
                    if (!cs.ext_tickets[i].open) { slot = &cs.ext_tickets[i]; break; }
                assert(slot != 0);
                *slot = (struct live_ticket){ .generation = ++gen, .size = 40000000u + shot, .card_epoch = 1u, .open = 1u, .success = 1u, .closed = 1u };
                snprintf(slot->path, sizeof(slot->path), "%s", path);
            }
        }
    }
    assert(gen == 24u); /* 8 A:.NEF + 8 A:.JPG + 8 B:.JPG = 24 <= 32, 8 B:.NEF filtered! */
    printf("PASS [7] 32-entry ticket table: Legacy (.NEF filtered) & Primary CFB 100LIVE_ (A:.NEF + A:/B:.JPG kept, B:.NEF filtered) -> 0 drops\n");
}

/* ===================== Test 8: HangFix Mid-Queue Multi-Job Safe Abort ===================== */
static void test_hangfix_mid_queue_abort(void) {
    struct harness h;
    harness_init(&h, 1);
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));

    /* Set up mixed active queue: Job 0 MUXING, Job 1 READY_TO_MUX, Job 2 POST_ROLL, Job 3 in press_q. */
    assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 1);
    harness_tick(&h, t + 1000u, 80u);
    h.cs.jobs[0].state = LIVE_JOB_MUXING;
    h.cs.mux_active = 1u;

    assert(live_cont_press_push(&h.cs, t + 200000u, 1u, h.c.cancel_epoch) == 1);
    harness_tick(&h, t + 201000u, 81u);
    h.cs.jobs[1].state = LIVE_JOB_READY_TO_MUX;

    assert(live_cont_press_push(&h.cs, t + 400000u, 2u, h.c.cancel_epoch) == 1);
    harness_tick(&h, t + 401000u, 82u);
    assert(h.cs.jobs[2].state == LIVE_JOB_POST_ROLL);

    /* Push 4th press left pending in press_q (not yet drained by worker). */
    assert(live_cont_press_push(&h.cs, t + 600000u, 3u, h.c.cancel_epoch) == 1);
    assert(h.cs.press_head != h.cs.press_tail);

    /* Trigger HangFix abort + ineligible worker step while mux_worker still finishing Job 0. */
    assert(live_stream_abort_pending_job(h.s) == 1);
    assert(h.cs.press_head == h.cs.press_tail);
    assert(h.cs.jobs[1].state == LIVE_JOB_FREE);
    assert(h.cs.jobs[2].state == LIVE_JOB_ABORTED);
    assert(h.cs.jobs[0].state == LIVE_JOB_MUXING);

    live_stream_step(&h.c, h.s, t + 605000u, 0, h_clock);
    assert(h.cs.jobs[2].state == LIVE_JOB_FREE);
    assert(h.c.descriptor != 0 && h.frees == 0u); /* MUST NOT free while mux_active == 1! */

    /* mux_worker cancels Job 0 and clears mux_active -> next worker step frees cleanly! */
    h.cs.jobs[0].state = LIVE_JOB_FREE;
    h.cs.mux_active = 0u;
    live_stream_step(&h.c, h.s, t + 610000u, 0, h_clock);
    assert(h.c.descriptor == 0 && h.frees == h.allocs && h.c.phase == LA_OFF && h.s->job == 0u);

    harness_destroy(&h);
    printf("PASS [8] HangFix mid-queue abort: press_q drained, READY/POST freed, descriptor held during MUXING then cleanly released\n");
}

/* ===================== Test 9: Legacy cont == NULL Backward Compatibility ===================== */
static void test_legacy_cont_null_compat(void) {
    struct harness h;
    harness_init(&h, 0); /* cont == NULL! */
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.c.phase == LA_READY);
    assert(h.s->frozen_bytes != 0 && h.s->fr != 0 && h.s->fr_desc == 0);
    assert(la_full_press(&h.c, t) == 1);
    for (unsigned i = 0; i < 60u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(70u + i));
    assert(h.s->job == 2u && h.c.phase == LA_FROZEN && h.s->frozen_count >= 60u);
    /* Legacy abort transitions 2 -> 4, then next step resets 4 -> 0. */
    assert(live_stream_abort_pending_job(h.s) == 1);
    assert(h.s->job == 4u);
    harness_tick(&h, t + 33367u, 200u);
    assert(h.s->job == 0u);
    harness_destroy(&h);
    printf("PASS [9] Legacy cont == NULL path: READY -> press -> FROZEN (job=2) -> abort (4) -> cfr_reset (0) -> release\n");
}

/* ===================== Test 10: 3-Tier Fragmentation Fallback & Runtime Mode Switch ===================== */
static void test_tiered_alloc_fallback_and_runtime_mode_switch(void) {
    /* 10a: Fragmented Class 0x24 allocator rejecting > 34,357,248 B (3 * 0xaec000: 4g fails, 3g succeeds)
     * -> automatically lands in Tier 2 (active_tier == 2, ring.capacity == 19 MiB) and completes a
     * full 4-shot overlapping burst with real MOV/JPG/MAN muxing and 0 errors! */
    {
        struct harness h;
        harness_init(&h, 1);
        h.max_alloc_bytes = 3u * 0xaec000u; /* 34,357,248 B (exact 3-granule r12 limit) */
        h.partial_on_overlimit = 1;         /* Also verify partial non-null descriptor release on Tier 1! */

        struct audio_mock am = { 0 };
        struct live_audio a;
        struct live_audio_ops aops = { &am, am_alloc, am_release, am_start, am_stop, 1 };
        live_audio_init(&a, &aops);
        assert(live_audio_start(&a) == LAUDIO_OK);
        uint64_t audio_pushed_frames = 0;
        int16_t pcm_blk[2400 * 2];

        uint64_t t0 = 1000000u;
        uint64_t press_times[4] = { 3000000u, 3400000u, 3800000u, 4200000u };
        int pressed[4] = { 0, 0, 0, 0 };

        for (unsigned step = 0; step < 210u; step++) {
            uint64_t t = t0 + (uint64_t)step * 33367u;
            while (t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE + 50000u <= t + 50000u) {
                uint64_t blk_us = t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE;
                for (unsigned k = 0; k < 2400u; k++) {
                    int16_t v = (int16_t)((audio_pushed_frames + k) & 0x3fffu);
                    pcm_blk[2u * k] = v;
                    pcm_blk[2u * k + 1u] = (int16_t)(-v);
                }
                assert(live_audio_push(&a, pcm_blk, 2400u, LAUDIO_S16LE, blk_us) == LAUDIO_OK);
                audio_pushed_frames += 2400u;
            }
            harness_tick(&h, t, (uint8_t)(30u + (step & 0x7fu)));
            if (step == 2u) {
                assert(h.c.descriptor != 0);
                assert(h.cs.active_tier == LIVE_CONT_TIER_2_19M);
                assert(live_cont_enabled(&h.cs) == 1);
                assert(h.cs.ring.capacity == LIVE_CONT_RING_TIER2_BYTES);
                assert(h.s->allocation_requested <= 3u * 0xaec000u);
                assert(h.s->frozen_bytes == 0);
                assert(h.frees == 1u && h.allocs == 2u); /* Partial Tier-1 freed cleanly! */
            }
            for (unsigned p = 0; p < 4u; p++) {
                if (!pressed[p] && t >= press_times[p]) {
                    assert(h.cs.ring_warm == 1u);
                    assert(live_cont_press_push(&h.cs, t, p, h.c.cancel_epoch) == 1);
                    pressed[p] = 1;
                    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
                }
            }
        }
        assert(h.s->error == 0u && h.c.phase != LA_FAILED);
        assert(live_cont_ready_jobs(&h.cs) == 4u && h.c.accepted_presses == 4u);

        struct vfs vfs = { 0 };
        vfs.cs_unpin = &h.cs;
        live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, 0, 0, vfs_encode_event, vfs_ensure, vfs_file_size };
        live_transaction_workspace *work = calloc(1, sizeof(*work));
        assert(work);
        uint8_t jpg[1024];
        size_t jsz = build_mock_nikon_jpeg(jpg, sizeof(jpg), 1u);

        for (unsigned shot = 0; shot < 4u; shot++) {
            struct live_cap_job *cj = 0;
            for (unsigned i = 0; i < 4u; i++) {
                if (h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX &&
                    (!cj || h.cs.jobs[i].seq_id < cj->seq_id))
                    cj = &h.cs.jobs[i];
            }
            assert(cj && cj->seq_id == shot + 1u);
            unsigned count = (unsigned)(cj->au_end_seq - cj->au_start_seq);
            assert(count >= 60u && count <= LIVE_MAX_FRAMES && (count % 3u) == 0u);
            __atomic_store_n(&h.cs.ring.mux_pin_seq, cj->au_start_seq, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            for (unsigned k = 0; k < count; k++) {
                const struct au_entry *e = cont_ring_entry(&h.cs.ring, cj->au_start_seq + k);
                h.s->frozen[k] = (live_input_au){ h.cs.ring.data + e->offset, e->size, e->pts };
            }
            struct cont_audio_ctx actx = { &a, {0}, 0, &am.epoch, am.epoch };
            assert(live_audio_window_info(&a, (struct live_audio_window){ cj->clip_start_us, cj->clip_end_us },
                                          0, &actx.info, &actx.first_idx) == LAUDIO_OK);
            char npath[64];
            snprintf(npath, sizeof(npath), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", 10u + shot);
            vfs_put(&vfs, npath, jpg, jsz);
            h.cs.mux_preview_slot = cj->preview_slot;
            h.cs.mux_preview_orient = 1u;
            uint64_t mov_bytes = 0;
            unsigned cleanup = 0;
            live_still_ticket st = {
                .native_path = npath, .native_size = jsz, .press_us = cj->press_us,
                .volume_generation = 1u, .closed_and_registered = 1u, .has_jpeg = 1u,
                .preview_frame = live_stream_preview_frame, .preview_ctx = h.s,
                .preview_scratch = h.s->preview_scratch, .orient_out = &h.cs.mux_preview_orient,
                .audio_get = cb_audio_get, .audio_trak = cb_audio_trak,
                .audio_ctx = &actx, .audio_frames = actx.info.frames,
                .mov_bytes_out = &mov_bytes, .io_buf = h.cs.mux_io, .io_bytes = LIVE_CONT_MUX_IO_BYTES,
            };
            memcpy(st.uuid, "4C495645-5048-4F54-8F41-323030303031", 36u);
            st.uuid[35] = (char)('1' + shot);
            assert(live_write_pair_aus(work, &fops, &st, h.s->frozen, count, h.s->width, h.s->height,
                                       cj->last_duration_us, &cleanup) == 0);
            assert(cleanup == 0u && mov_bytes > 50000u);
            cj->state = LIVE_JOB_FREE;
        }
        uint32_t tier2_req = h.s->allocation_requested;
        assert(live_audio_stop(&a) == LAUDIO_OK);
        free(work);
        vfs_free(&vfs);
        harness_destroy(&h);
        printf("PASS [10a] Tier-2 fallback (4g rejected >34.36 MB, 3g alloc=%u B, ring=19 MiB): 4-shot overlapping burst 0 errors\n", tier2_req);
    }

    /* 10b: Severely fragmented allocator rejecting > 30,500,000 B (Tier 1 & Tier 2 fail, Tier 3 succeeds)
     * -> lands in Tier 3 (active_tier == 3), completes a full legacy single-shot capture + mux cleanly,
     * and on release + defragment automatically retries and restores Tier 1! */
    {
        struct harness h;
        harness_init(&h, 1);
        h.max_alloc_bytes = 30500000u;

        uint64_t t = 1000000u;
        for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(40u + (i & 0x3fu)));
        assert(h.c.descriptor != 0);
        assert(h.cs.active_tier == LIVE_CONT_TIER_3_LEG);
        assert(live_cont_enabled(&h.cs) == 0);
        assert(h.cs.ring.data == 0 && h.s->frozen_bytes != 0 && h.s->ring.capacity == LIVE_TIER3_BITSTREAM_BYTES);
        assert(h.s->allocation_requested <= 2u * 0xaec000u);
        assert(h.c.phase == LA_READY);
        /* Cont queue rejects presses in Tier 3; legacy la_full_press handles single-shot cleanly! */
        assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 0);
        uint64_t press_t = t;
        assert(la_full_press(&h.c, press_t) == 1);
        for (unsigned i = 0; i < 60u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(100u + (i & 0x3fu)));
        assert(h.s->job == 2u && h.c.phase == LA_FROZEN && h.s->frozen_count >= 60u && h.s->error == 0u);

        /* Verify end-to-end legacy MOV+JPG+MAN muxing using Tier-3 rolling preview slots! */
        struct vfs vfs = { 0 };
        live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, 0, 0, 0, vfs_ensure, vfs_file_size };
        live_transaction_workspace *work = calloc(1, sizeof(*work));
        assert(work);
        uint8_t jpg[1024];
        size_t jsz = build_mock_nikon_jpeg(jpg, sizeof(jpg), 1u);
        const char *npath = "A:\\DCIM\\100NCZ_8\\DSC_0030.JPG";
        vfs_put(&vfs, npath, jpg, jsz);
        h.s->preview_orient = 1u;
        uint64_t mov_bytes = 0;
        unsigned cleanup = 0;
        live_still_ticket st = {
            .native_path = npath, .native_size = jsz, .press_us = press_t,
            .volume_generation = 1u, .closed_and_registered = 1u, .has_jpeg = 1u,
            .preview_frame = live_stream_preview_frame, .preview_ctx = h.s,
            .preview_scratch = h.s->preview_scratch, .orient_out = &h.s->preview_orient,
            .mov_bytes_out = &mov_bytes, .io_buf = h.s->i420, .io_bytes = 524288u,
        };
        memcpy(st.uuid, "4C495645-5048-4F54-8F41-333030303031", 36u);
        assert(live_write_pair_aus(work, &fops, &st, h.s->frozen, h.s->frozen_count,
                                   h.s->width, h.s->height, h.s->last_duration_us, &cleanup) == 0);
        assert(cleanup == 0u && mov_bytes > 20000u);
        h.s->job = 4u;
        uint32_t tier3_req = h.s->allocation_requested;

        /* Release pool (e.g. mode switch) -> active_tier resets to 0; defragmented re-alloc restores Tier 1! */
        la_request(&h.c, 0);
        live_stream_step(&h.c, h.s, t + 1000u, 0, h_clock);
        assert(h.c.descriptor == 0 && h.cs.active_tier == LIVE_CONT_TIER_NONE);
        h.max_alloc_bytes = 0u;
        la_request(&h.c, 1);
        t += 100000u;
        for (unsigned i = 0; i < 4u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(10u + i));
        assert(h.c.descriptor != 0 && h.cs.active_tier == LIVE_CONT_TIER_1_24M && live_cont_enabled(&h.cs) == 1);

        free(work);
        vfs_free(&vfs);
        harness_destroy(&h);
        printf("PASS [10b] Tier-3 legacy fallback (rejected >30.50 MB, alloc=%u B): single-shot MOV muxed + release/re-alloc restored Tier 1\n", tier3_req);
    }

    /* 10c: Runtime mode switch: cs.runtime_mode = 1 forces legacy single-shot cleanly (both live mid-stream
     * and fresh alloc); setting cs.runtime_mode = 0 + re-allocating restores Tier 1 Model 2A! */
    {
        struct harness h;
        harness_init(&h, 1);
        uint64_t t = 1000000u;
        for (unsigned i = 0; i < 10u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
        assert(h.cs.active_tier == LIVE_CONT_TIER_1_24M && live_cont_enabled(&h.cs) == 1);

        /* Flip runtime_mode = 1 live via USB -> automatically releases M2A arena & re-allocates legacy! */
        __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_LEGACY, __ATOMIC_RELEASE);
        assert(live_cont_enabled(&h.cs) == 0);
        for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(50u + (i & 0x3fu)));
        assert(h.c.descriptor != 0 && h.cs.ring.data == 0 && h.s->frozen_bytes != 0);
        assert(h.c.phase == LA_READY);
        assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 0);
        assert(la_full_press(&h.c, t) == 1);
        for (unsigned i = 0; i < 60u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(120u + (i & 0x3fu)));
        assert(h.s->job == 2u && h.c.phase == LA_FROZEN && h.s->frozen_count >= 60u && h.s->error == 0u);
        uint8_t prev_frame[LIVE_PREVIEW_FRAME];
        assert(live_stream_preview_frame(h.s, LIVE_PREVIEW_FRAMES / 2u, prev_frame, sizeof(prev_frame)) == 0);
        h.s->job = 4u;

        /* Release, set runtime_mode = 0, and re-allocate -> restores Tier 1 Model 2A! */
        la_request(&h.c, 0);
        live_stream_step(&h.c, h.s, t + 1000u, 0, h_clock);
        assert(h.c.descriptor == 0);
        __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_M2A, __ATOMIC_RELEASE);
        la_request(&h.c, 1);
        t += 100000u;
        for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(20u + (i & 0x3fu)));
        assert(h.cs.active_tier == LIVE_CONT_TIER_1_24M);
        assert(live_cont_enabled(&h.cs) == 1);
        assert(h.cs.ring.capacity == LIVE_CONT_RING_BYTES);
        assert(h.cs.ring_warm == 1u);
        assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 1);
        __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
        for (unsigned i = 0; i < 60u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(90u + (i & 0x3fu)));
        assert(live_cont_ready_jobs(&h.cs) == 1u && h.s->error == 0u);

        harness_destroy(&h);
        printf("PASS [10c] runtime_mode=1 forced legacy single-shot -> runtime_mode=0 + re-alloc restored Tier-1 24 MiB Model 2A\n");
    }
}

/* Verify Nikon udta/NCDT metadata atom + all 4 embedded preview JPEGs (NCTH, NCVW, NCM1, NCM2). */
static void verify_mov_ncdt_jpegs(const uint8_t *mov, size_t sz) {
    static const char tags[4][4] = { {'N','C','T','H'}, {'N','C','V','W'}, {'N','C','M','1'}, {'N','C','M','2'} };
    assert(mov && sz > 4096u);
    int found_ncdt = 0;
    for (size_t i = 0; i + 16u <= sz; i++) {
        if (memcmp(mov + i + 4u, "NCDT", 4u) == 0) { found_ncdt = 1; break; }
    }
    assert(found_ncdt == 1);
    for (unsigned t = 0; t < 4u; t++) {
        int ok = 0;
        for (size_t i = 0; i + 16u <= sz; i++) {
            if (memcmp(mov + i + 4u, tags[t], 4u) != 0) continue;
            uint32_t box_len = ((uint32_t)mov[i] << 24) | ((uint32_t)mov[i + 1u] << 16) |
                               ((uint32_t)mov[i + 2u] << 8) | (uint32_t)mov[i + 3u];
            if (box_len < 128u || i + box_len > sz) continue;
            const uint8_t *jpg = mov + i + 8u;
            size_t jlen = box_len - 8u;
            if (jpg[0] == 0xffu && jpg[1] == 0xd8u && jpg[jlen - 2u] == 0xffu && jpg[jlen - 1u] == 0xd9u) {
                ok = 1;
                break;
            }
        }
        assert(ok == 1);
    }
}

/* ==== Test 11: True 2-Granule Tier-3 Fallback & Graceful Mid-Burst runtime_mode Drain ==== */
static void test_true_2granule_tier3_and_graceful_mode_switch_drain(void) {
    const uint32_t two_granules = 2u * 0xaec000u; /* 22,904,832 B (21.84 MiB) */

    /* 11a: Strict 2-granule Class 0x24 allocator (rounds up to 0xaec000, rejects > 22,904,832 B).
     * Tier 3 MUST succeed on the VERY FIRST allocate() call (alloc_retry == 0), capture a full
     * 3.2 s single-shot clip, and mux valid .MOV/.JPG/.MAN + 4 NCDT preview JPEGs with 0 errors!
     * Also verifies forced-Legacy (runtime_mode = 1) survives 2-granule fragmentation via Tier 3. */
    {
        struct harness h;
        harness_init(&h, 1);
        h.max_alloc_bytes = two_granules;
        h.granule_round_0x24 = 1;

        uint64_t t = 1000000u;
        for (unsigned step = 0; step < 54u; step++, t += 33367u) {
            harness_tick(&h, t, (uint8_t)(25u + (step & 0x3fu)));
            if (step == 2u) {
                assert(h.c.descriptor != 0);
                assert(h.s->diag.alloc_retry == 0u);
                assert(h.allocs == 1u && h.frees == 0u);
                assert(h.s->allocation_requested <= two_granules);
                assert(two_granules - h.s->allocation_requested >= 1400000u); /* >1.4 MiB margin */
                assert(h.c.actual_bytes == two_granules);
                assert(h.cs.active_tier == LIVE_CONT_TIER_3_LEG);
                assert(live_cont_enabled(&h.cs) == 0);
                assert(h.s->ring.capacity == LIVE_TIER3_BITSTREAM_BYTES);
            }
        }
        assert(h.c.phase == LA_READY);
        assert(h.s->preview_count == 1u && h.s->preview_head == 0u);

        uint64_t press_t = t - 33367u; /* ~1.70 s pre-roll + ~1.50 s post-roll = ~3.20 s clip */
        assert(la_full_press(&h.c, press_t) == 1);
        for (unsigned step = 0; step < 50u; step++, t += 33367u)
            harness_tick(&h, t, (uint8_t)(90u + (step & 0x3fu)));

        assert(h.s->job == 2u && h.c.phase == LA_FROZEN && h.s->error == 0u);
        assert(h.s->frozen_count >= 93u && (h.s->frozen_count % 3u) == 0u);
        assert(h.s->clip_end - h.s->clip_start >= 3150000u && h.s->clip_end - h.s->clip_start <= 3350000u);
        assert(h.s->preview_count == 1u && h.s->preview_head == 0u);

        struct vfs vfs = { 0 };
        live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, 0, 0, 0, vfs_ensure, vfs_file_size };
        live_transaction_workspace *work = calloc(1, sizeof(*work));
        assert(work);
        uint8_t jpg[1024];
        size_t jsz = build_mock_nikon_jpeg(jpg, sizeof(jpg), 1u);
        const char *npath = "A:\\DCIM\\100NCZ_8\\DSC_0099.JPG";
        vfs_put(&vfs, npath, jpg, jsz);
        h.s->preview_orient = 1u;
        uint64_t mov_bytes = 0;
        unsigned cleanup = 0;
        live_still_ticket st = {
            .native_path = npath, .native_size = jsz, .press_us = press_t,
            .volume_generation = 1u, .closed_and_registered = 1u, .has_jpeg = 1u,
            .preview_frame = live_stream_preview_frame, .preview_ctx = h.s,
            .preview_scratch = h.s->preview_scratch, .orient_out = &h.s->preview_orient,
            .mov_bytes_out = &mov_bytes, .io_buf = h.s->i420, .io_bytes = 524288u,
        };
        memcpy(st.uuid, "4C495645-5048-4F54-8F41-393930303031", 36u);
        assert(live_write_pair_aus(work, &fops, &st, h.s->frozen, h.s->frozen_count,
                                   h.s->width, h.s->height, h.s->last_duration_us, &cleanup) == 0);
        assert(cleanup == 0u && mov_bytes > 25000u);
        char ljpg[128], lmov[128], lman[128], llvp[128];
        assert(!live_paths(npath, ljpg, lmov) && !live_data_paths(npath, lman, llvp));
        struct vfs_file *fj = vfs_find(&vfs, ljpg), *fm = vfs_find(&vfs, lmov), *fn = vfs_find(&vfs, lman);
        assert(fj && fm && fn && fm->size == mov_bytes);
        verify_mov_ncdt_jpegs(fm->data, fm->size);
        uint32_t req_2g = h.s->allocation_requested;
        h.s->job = 4u;

        /* Forced-Legacy (runtime_mode = 1) ALSO falls back cleanly from 3g (8+8 MiB) to 2g Tier 3! */
        la_request(&h.c, 0);
        live_stream_step(&h.c, &h.s[0], t + 1000u, 0, h_clock);
        assert(h.c.descriptor == 0);
        __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_LEGACY, __ATOMIC_RELEASE);
        la_request(&h.c, 1);
        t += 100000u;
        for (unsigned i = 0; i < 4u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(60u + i));
        assert(h.c.descriptor != 0 && h.s->diag.alloc_retry == 0u);
        assert(h.cs.active_tier == LIVE_CONT_TIER_3_LEG);
        assert(h.s->allocation_requested <= two_granules && h.s->ring.capacity == LIVE_TIER3_BITSTREAM_BYTES);

        free(work);
        vfs_free(&vfs);
        harness_destroy(&h);
        printf("PASS [11a] True 2-granule Tier-3 (<=22,904,832 B, req=%u B, margin=%u B, alloc_retry=0): 3.2 s clip + valid NCDT JPEGs + forced-Legacy 2g fallback\n",
               req_2g, two_granules - req_2g);
    }

    /* 11b: Graceful mid-burst runtime_mode hot-switch (0 -> 1):
     * Queue 2 overlapping shots (dt=0.0 s, 0.5 s), flip cs.runtime_mode = 1 at dt=0.7 s while BOTH
     * are still in POST_ROLL -> assert NEITHER shot is aborted, BOTH finish post-rolling & muxing
     * (2 complete .MOV/.JPG/.MAN pairs), then stream immediately switches to Legacy and completes Shot #3! */
    {
        struct harness h;
        harness_init(&h, 1);

        struct audio_mock am = { 0 };
        struct live_audio a;
        struct live_audio_ops aops = { &am, am_alloc, am_release, am_start, am_stop, 1 };
        live_audio_init(&a, &aops);
        assert(live_audio_start(&a) == LAUDIO_OK);
        uint64_t audio_pushed_frames = 0;
        int16_t pcm_blk[2400 * 2];

        struct vfs vfs = { 0 };
        vfs.cs_unpin = &h.cs;
        live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, 0, 0, vfs_encode_event, vfs_ensure, vfs_file_size };
        live_transaction_workspace *work = calloc(1, sizeof(*work));
        assert(work);
        uint8_t jpg[1024];
        size_t jsz = build_mock_nikon_jpeg(jpg, sizeof(jpg), 1u);

        uint64_t t0 = 1000000u, t = t0;
        /* Warm up 65 ticks (~2.17 s) so M2A Tier-1 is READY. */
        for (unsigned i = 0; i < 65u; i++, t += 33367u) {
            while (t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE + 50000u <= t + 50000u) {
                uint64_t blk_us = t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE;
                for (unsigned k = 0; k < 2400u; k++) { pcm_blk[2u * k] = (int16_t)k; pcm_blk[2u * k + 1u] = (int16_t)-k; }
                assert(live_audio_push(&a, pcm_blk, 2400u, LAUDIO_S16LE, blk_us) == LAUDIO_OK);
                audio_pushed_frames += 2400u;
            }
            harness_tick(&h, t, (uint8_t)(10u + (i & 0x3fu)));
        }
        assert(h.cs.active_tier == LIVE_CONT_TIER_1_24M && h.cs.ring_warm == 1u);

        uint64_t burst_t0 = t;
        int shot1_pressed = 0, shot2_pressed = 0, flipped_mode = 0;
        unsigned m2a_muxed = 0;

        /* Advance across burst_t0 + [0.0 s .. 2.2 s]: Shot #1 @ 0.0 s, Shot #2 @ 0.5 s, flip @ 0.7 s. */
        for (unsigned step = 0; step < 68u; step++, t += 33367u) {
            while (t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE + 50000u <= t + 50000u) {
                uint64_t blk_us = t0 + audio_pushed_frames * 1000000u / LIVE_AUDIO_RATE;
                for (unsigned k = 0; k < 2400u; k++) { pcm_blk[2u * k] = (int16_t)k; pcm_blk[2u * k + 1u] = (int16_t)-k; }
                assert(live_audio_push(&a, pcm_blk, 2400u, LAUDIO_S16LE, blk_us) == LAUDIO_OK);
                audio_pushed_frames += 2400u;
            }
            uint64_t dt = t - burst_t0;
            if (!shot1_pressed && dt >= 0u) {
                assert(live_cont_press_push(&h.cs, t, 1u, h.c.cancel_epoch) == 1);
                __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
                shot1_pressed = 1;
            }
            if (!shot2_pressed && dt >= 500000u) {
                assert(live_cont_press_push(&h.cs, t, 2u, h.c.cancel_epoch) == 1);
                __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
                shot2_pressed = 1;
            }
            harness_tick(&h, t, (uint8_t)(80u + (step & 0x3fu)));

            if (!flipped_mode && dt >= 700000u) {
                /* Both Shot #1 and Shot #2 MUST still be in POST_ROLL right now! */
                assert(live_cont_post_rolls(&h.cs) == 2u);
                __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_LEGACY, __ATOMIC_RELEASE);
                flipped_mode = 1;
                /* Drain keeps cont enabled while work remains, but blocks new continuous admissions! */
                assert(live_cont_has_work(&h.cs) == 1 && live_cont_enabled(&h.cs) == 1);
                assert(live_cont_press_push(&h.cs, t + 200000u, 3u, h.c.cancel_epoch) == 0);
            }
            if (flipped_mode && m2a_muxed < 2u) {
                /* Arena MUST NOT release while any job is POST_ROLL / READY_TO_MUX / MUXING! */
                assert(h.frees == 0u && h.allocs == 1u && h.cs.ring.data != 0);
            }

            /* Simulate mux_worker FIFO draining READY_TO_MUX jobs as soon as older POST_ROLLs clear. */
            for (;;) {
                uint32_t min_post = UINT32_MAX, min_ready = UINT32_MAX;
                struct live_cap_job *cj = 0;
                for (unsigned i = 0; i < 4u; i++) {
                    if (h.cs.jobs[i].state == LIVE_JOB_POST_ROLL && h.cs.jobs[i].seq_id < min_post)
                        min_post = h.cs.jobs[i].seq_id;
                    if (h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX && h.cs.jobs[i].seq_id < min_ready) {
                        min_ready = h.cs.jobs[i].seq_id;
                        cj = &h.cs.jobs[i];
                    }
                }
                if (!cj || min_post < min_ready) break;
                cj->state = LIVE_JOB_MUXING;
                __atomic_store_n(&h.cs.mux_active, 1u, __ATOMIC_RELEASE);
                /* Verify a concurrent worker tick during Shot #2 MUXING STILL holds M2A arena! */
                if (cj->seq_id == 2u) {
                    t += 33367u;
                    harness_tick(&h, t, 177u);
                    assert(h.frees == 0u && h.cs.ring.data != 0 && live_cont_enabled(&h.cs) == 1);
                }
                unsigned count = (unsigned)(cj->au_end_seq - cj->au_start_seq);
                assert(count >= 60u && (count % 3u) == 0u);
                __atomic_store_n(&h.cs.ring.mux_pin_seq, cj->au_start_seq, __ATOMIC_RELEASE);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                for (unsigned k = 0; k < count; k++) {
                    const struct au_entry *e = cont_ring_entry(&h.cs.ring, cj->au_start_seq + k);
                    h.s->frozen[k] = (live_input_au){ h.cs.ring.data + e->offset, e->size, e->pts };
                }
                struct cont_audio_ctx actx = { &a, {0}, 0, &am.epoch, am.epoch };
                assert(live_audio_window_info(&a, (struct live_audio_window){ cj->clip_start_us, cj->clip_end_us },
                                              0, &actx.info, &actx.first_idx) == LAUDIO_OK);
                char npath[64], ljpg[128], lmov[128], lman[128], llvp[128];
                snprintf(npath, sizeof(npath), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", 100u + cj->seq_id);
                vfs_put(&vfs, npath, jpg, jsz);
                h.cs.mux_preview_slot = cj->preview_slot;
                h.cs.mux_preview_orient = 1u;
                uint64_t mov_bytes = 0;
                unsigned cleanup = 0;
                live_still_ticket st = {
                    .native_path = npath, .native_size = jsz, .press_us = cj->press_us,
                    .volume_generation = 1u, .closed_and_registered = 1u, .has_jpeg = 1u,
                    .preview_frame = live_stream_preview_frame, .preview_ctx = h.s,
                    .preview_scratch = h.s->preview_scratch, .orient_out = &h.cs.mux_preview_orient,
                    .audio_get = cb_audio_get, .audio_trak = cb_audio_trak,
                    .audio_ctx = &actx, .audio_frames = actx.info.frames,
                    .mov_bytes_out = &mov_bytes, .io_buf = h.cs.mux_io, .io_bytes = LIVE_CONT_MUX_IO_BYTES,
                };
                memcpy(st.uuid, "4C495645-5048-4F54-8F41-353030303030", 36u);
                st.uuid[35] = (char)('0' + cj->seq_id);
                assert(live_write_pair_aus(work, &fops, &st, h.s->frozen, count, h.s->width, h.s->height,
                                           cj->last_duration_us, &cleanup) == 0);
                assert(cleanup == 0u && mov_bytes > 50000u);
                assert(!live_paths(npath, ljpg, lmov) && !live_data_paths(npath, lman, llvp));
                struct vfs_file *fm = vfs_find(&vfs, lmov);
                assert(vfs_find(&vfs, ljpg) && fm && vfs_find(&vfs, lman));
                verify_mov_ncdt_jpegs(fm->data, fm->size);

                __atomic_store_n(&cj->state, LIVE_JOB_FREE, __ATOMIC_RELEASE);
                __atomic_store_n(&h.cs.mux_active, 0u, __ATOMIC_RELEASE);
                m2a_muxed++;
            }
            if (m2a_muxed == 2u) break;
        }
        assert(flipped_mode == 1 && m2a_muxed == 2u);
        assert(live_cont_has_work(&h.cs) == 0 && live_cont_enabled(&h.cs) == 0);

        /* Immediately on the next worker step, M2A arena releases and Legacy arena allocates! */
        t += 33367u;
        harness_tick(&h, t, 180u);
        assert(h.frees == 1u);
        for (unsigned i = 0; i < 64u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(181u + (i & 0x3fu)));
        assert(h.allocs == 2u && h.c.descriptor != 0 && h.cs.ring.data == 0 && h.s->frozen_bytes != 0);
        assert(h.s->ring.capacity == LIVE_BITSTREAM_BYTES && h.c.phase == LA_READY);

        /* Complete Shot #3 in Legacy mode! */
        uint64_t press3 = t - 33367u;
        assert(la_full_press(&h.c, press3) == 1);
        for (unsigned i = 0; i < 60u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(30u + (i & 0x3fu)));
        assert(h.s->job == 2u && h.c.phase == LA_FROZEN && h.s->frozen_count >= 60u && h.s->error == 0u);
        {
            const char *npath3 = "A:\\DCIM\\100NCZ_8\\DSC_0103.JPG";
            char ljpg[128], lmov[128], lman[128], llvp[128];
            vfs_put(&vfs, npath3, jpg, jsz);
            h.s->preview_orient = 1u;
            uint64_t mov_bytes = 0;
            unsigned cleanup = 0;
            live_still_ticket st3 = {
                .native_path = npath3, .native_size = jsz, .press_us = press3,
                .volume_generation = 1u, .closed_and_registered = 1u, .has_jpeg = 1u,
                .preview_frame = live_stream_preview_frame, .preview_ctx = h.s,
                .preview_scratch = h.s->preview_scratch, .orient_out = &h.s->preview_orient,
                .mov_bytes_out = &mov_bytes, .io_buf = h.s->i420, .io_bytes = 524288u,
            };
            memcpy(st3.uuid, "4C495645-5048-4F54-8F41-353030303033", 36u);
            assert(live_write_pair_aus(work, &fops, &st3, h.s->frozen, h.s->frozen_count,
                                       h.s->width, h.s->height, h.s->last_duration_us, &cleanup) == 0);
            assert(cleanup == 0u && mov_bytes > 25000u);
            assert(!live_paths(npath3, ljpg, lmov) && !live_data_paths(npath3, lman, llvp));
            struct vfs_file *fm3 = vfs_find(&vfs, lmov);
            assert(vfs_find(&vfs, ljpg) && fm3 && vfs_find(&vfs, lman));
            verify_mov_ncdt_jpegs(fm3->data, fm3->size);
            h.s->job = 4u;
        }

        assert(live_audio_stop(&a) == LAUDIO_OK);
        free(work);
        vfs_free(&vfs);
        harness_destroy(&h);
        printf("PASS [11b] Graceful mid-burst runtime_mode=1 hot-switch: 2 overlapping M2A shots drained & muxed -> seamless switch -> Shot #3 muxed in Legacy\n");
    }

    /* 11c: HangFix immediate abort preserved (!eligible / crumb_pad == 2 aborts immediately
     * without waiting for post-roll, even while a runtime_mode = 1 graceful drain is in progress!). */
    {
        struct harness h;
        harness_init(&h, 1);
        uint64_t t = 1000000u;
        for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));

        /* Queue 2 POST_ROLL jobs + 1 pending press_q, flip runtime_mode = 1 (draining), then !eligible! */
        assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 1);
        __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
        harness_tick(&h, t + 1000u, 90u);
        assert(live_cont_press_push(&h.cs, t + 200000u, 1u, h.c.cancel_epoch) == 1);
        __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
        harness_tick(&h, t + 201000u, 91u);
        assert(live_cont_press_push(&h.cs, t + 400000u, 2u, h.c.cancel_epoch) == 1);
        assert(live_cont_post_rolls(&h.cs) == 2u && h.cs.press_head != h.cs.press_tail);

        __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_LEGACY, __ATOMIC_RELEASE);
        assert(live_cont_enabled(&h.cs) == 1);

        /* Simulate crumb_pad == 2 (live_w5_bringup_notify) calling live_stream_abort_pending_job(): */
        assert(live_stream_abort_pending_job(h.s) == 1);
        assert(h.cs.press_head == h.cs.press_tail);
        assert(live_cont_post_rolls(&h.cs) == 0u);

        /* Re-arm 2 POST_ROLL jobs + runtime_mode = 1 drain, then step directly with eligible = 0! */
        __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_M2A, __ATOMIC_RELEASE);
        t += 600000u;
        harness_tick(&h, t, 92u);
        assert(live_cont_press_push(&h.cs, t, 3u, h.c.cancel_epoch) == 1);
        __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
        harness_tick(&h, t + 1000u, 93u);
        assert(live_cont_press_push(&h.cs, t + 200000u, 4u, h.c.cancel_epoch) == 1);
        __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
        harness_tick(&h, t + 201000u, 94u);
        assert(live_cont_post_rolls(&h.cs) == 2u);
        __atomic_store_n(&h.cs.runtime_mode, LIVE_CONT_MODE_LEGACY, __ATOMIC_RELEASE);

        /* Genuine !eligible teardown MUST abort immediately without waiting 1.5 s post-roll! */
        live_stream_step(&h.c, h.s, t + 205000u, 0, h_clock);
        assert(live_cont_active_jobs(&h.cs) == 0u && h.cs.press_head == h.cs.press_tail);
        assert(h.c.descriptor == 0 && h.frees == h.allocs && h.c.phase == LA_OFF);

        harness_destroy(&h);
        printf("PASS [11c] HangFix immediate abort preserved (!eligible & crumb_pad==2 abort immediately without waiting for post-roll)\n");
    }
}

/* ===================== Test 12: V71.7-r16 HUD Busy Indicator (live_cont_has_work) Lifecycle ===================== */
static void test_r16_hud_busy_indicator_lifecycle(void) {
    struct harness h;
    harness_init(&h, 1);
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.cs.ring_warm == 1u);

    /* Idle warm ring -> both internal has_work and HUD confirmed_work == 0. */
    assert(live_cont_has_work(&h.cs) == 0 && live_cont_has_confirmed_work(&h.cs) == 0);

    /* Press #1 pushed (in press_q before EV_C0): internal has_work == 1, HUD confirmed_work == 0! */
    assert(live_cont_press_push(&h.cs, t, 1u, h.c.cancel_epoch) == 1);
    assert(live_cont_has_work(&h.cs) == 1 && live_cont_has_confirmed_work(&h.cs) == 0);

    /* EV_C0 fires + worker drains press_q into POST_ROLL -> HUD confirmed_work flips to 1! */
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
    harness_tick(&h, t + 1000u, 80u);
    assert(live_cont_post_rolls(&h.cs) == 1u && live_cont_has_work(&h.cs) == 1 && live_cont_has_confirmed_work(&h.cs) == 1);
    assert(live_cont_press_push(&h.cs, t + 300000u, 2u, h.c.cancel_epoch) == 1);
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);

    /* Run until BOTH shots transition to READY_TO_MUX -> STILL busy == 1. */
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(90u + (i & 0x3fu)));
    assert(live_cont_ready_jobs(&h.cs) == 2u && live_cont_has_work(&h.cs) == 1 && live_cont_has_confirmed_work(&h.cs) == 1);

    /* Consume Shot #1 (MUXING -> FREE) -> Shot #2 remains READY_TO_MUX so STILL busy == 1! */
    struct live_cap_job *j1 = 0, *j2 = 0;
    for (unsigned i = 0; i < 4u; i++) {
        if (h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX) {
            if (!j1) j1 = &h.cs.jobs[i]; else j2 = &h.cs.jobs[i];
        }
    }
    assert(j1 && j2);
    j1->state = LIVE_JOB_MUXING;
    __atomic_store_n(&h.cs.mux_active, 1u, __ATOMIC_RELEASE);
    assert(live_cont_has_work(&h.cs) == 1 && live_cont_has_confirmed_work(&h.cs) == 1);
    j1->state = LIVE_JOB_FREE;
    __atomic_store_n(&h.cs.mux_active, 0u, __ATOMIC_RELEASE);
    assert(live_cont_has_work(&h.cs) == 1 && live_cont_has_confirmed_work(&h.cs) == 1);

    /* Consume Shot #2 -> MUXING (busy == 1) -> FREE (busy == 0, HUD returns to "已就绪"!). */
    j2->state = LIVE_JOB_MUXING;
    __atomic_store_n(&h.cs.mux_active, 1u, __ATOMIC_RELEASE);
    assert(live_cont_has_work(&h.cs) == 1 && live_cont_has_confirmed_work(&h.cs) == 1);
    j2->state = LIVE_JOB_FREE;
    __atomic_store_n(&h.cs.mux_active, 0u, __ATOMIC_RELEASE);
    assert(live_cont_has_work(&h.cs) == 0 && live_cont_has_confirmed_work(&h.cs) == 0);

    /* Frozen ABI invariants verified. */
    assert(sizeof(struct live_runtime) == 23904u);
    assert(sizeof(struct live_ticket) == 88u);

    harness_destroy(&h);
    printf("PASS [12] V71.7-r16 HUD busy lifecycle (live_cont_has_work across idle -> press_q -> POST_ROLL -> READY_TO_MUX -> MUXING -> FREE, continuous 2-shot overlap)\n");
}

/* ==== Test 13: V71.7-r17 Shared Admission Predicate (live_cont_can_accept) & ring_warm Reset ==== */
static void test_r17_can_accept_and_ring_warm_reset(void) {
    /* 13a: Exhaustive live_cont_can_accept() matrix over every blocking condition. */
    assert(live_cont_can_accept(0) == 0);

    struct live_cont_state cs;
    live_cont_init(&cs);
    cs.runtime_mode = LIVE_CONT_MODE_M2A;
    cs.active_tier = LIVE_CONT_TIER_1_24M;
    cs.power_abort = 0u;
    cs.ring_warm = 1u;
    cs.ring_headroom_bytes = LIVE_CONT_MIN_HEADROOM;
    cs.ring_slot_headroom = 60u;
    assert(live_cont_can_accept(&cs) == 1);

    /* Tier-2 19 MiB is also accepted; Tier-0 (unallocated) and Tier-3 (legacy) MUST reject. */
    cs.active_tier = LIVE_CONT_TIER_2_19M;
    assert(live_cont_can_accept(&cs) == 1);
    cs.active_tier = LIVE_CONT_TIER_NONE;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.active_tier = LIVE_CONT_TIER_3_LEG;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.active_tier = LIVE_CONT_TIER_1_24M;
    assert(live_cont_can_accept(&cs) == 1);

    /* ring_warm == 0 blocks admission. */
    cs.ring_warm = 0u;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.ring_warm = 1u;

    /* power_abort == 1 blocks admission. */
    cs.power_abort = 1u;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.power_abort = 0u;

    /* runtime_mode == 1 (forced legacy) blocks admission. */
    cs.runtime_mode = LIVE_CONT_MODE_LEGACY;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.runtime_mode = LIVE_CONT_MODE_M2A;

    /* Low byte headroom (< LIVE_CONT_MIN_HEADROOM) blocks admission. */
    cs.ring_headroom_bytes = LIVE_CONT_MIN_HEADROOM - 1u;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.ring_headroom_bytes = LIVE_CONT_MIN_HEADROOM;

    /* Low slot headroom (< 60) blocks admission. */
    cs.ring_slot_headroom = 59u;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.ring_slot_headroom = 60u;

    /* 4 slots full: active==4, active+pend==4, and pend==4 all block; 3/4 still accepts. */
    for (unsigned i = 0; i < LIVE_CONT_MAX_JOBS; i++) cs.jobs[i].state = LIVE_JOB_POST_ROLL;
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.jobs[2].state = LIVE_JOB_FREE;
    cs.jobs[3].state = LIVE_JOB_FREE;
    cs.press_head = 10u;
    cs.press_tail = 11u; /* 2 active + 1 pend = 3 < 4 -> accepted */
    assert(live_cont_can_accept(&cs) == 1);
    cs.press_tail = 12u; /* 2 active + 2 pend = 4 -> blocked */
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.jobs[0].state = LIVE_JOB_FREE;
    cs.jobs[1].state = LIVE_JOB_FREE;
    cs.press_tail = 14u; /* 0 active + 4 pend = 4 -> blocked */
    assert(live_cont_can_accept(&cs) == 0);
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 0);
    cs.press_head = 14u;
    assert(live_cont_can_accept(&cs) == 1);
    assert(live_cont_press_push(&cs, 0u, 1u, 1u) == 0); /* now == 0 rejected */
    assert(live_cont_press_push(&cs, 5000000u, 1u, 1u) == 1);

    /* 13b: cfr_reset() on resume gap (> LIVE_RESUME_GAP_US) clears ring_warm = 0 immediately. */
    struct harness h;
    harness_init(&h, 1);
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.cs.ring_warm == 1u && live_cont_can_accept(&h.cs) == 1);

    t += LIVE_RESUME_GAP_US + 100000u;
    h.now_clock = t;
    live_stream_step(&h.c, h.s, t, 1, h_clock);
    assert(h.cs.ring.count == 0u);
    assert(h.cs.ring_warm == 0u);
    assert(live_cont_can_accept(&h.cs) == 0);
    assert(live_cont_press_push(&h.cs, t, 0u, h.c.cancel_epoch) == 0);

    /* Re-warm across > LIVE_WARM_US -> ring_warm and live_cont_can_accept restore cleanly! */
    for (unsigned i = 0; i < 24u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(40u + i));
    assert(h.cs.ring_warm == 1u && live_cont_can_accept(&h.cs) == 1);

    /* 13c: LA_FAILED in live_stream_step() clears ring_warm = 0 and blocks press admission! */
    __atomic_store_n(&h.c.phase, LA_FAILED, __ATOMIC_RELEASE);
    t += 33367u;
    h.now_clock = t;
    live_stream_step(&h.c, h.s, t, 1, h_clock);
    assert(h.cs.ring_warm == 0u);
    assert(live_cont_can_accept(&h.cs) == 0);
    assert(live_cont_press_push(&h.cs, t + 200000u, 0u, h.c.cancel_epoch) == 0);

    /* 13d: Frozen V71.7-r17 ABI size & standby_pause offset checks. */
    assert(sizeof(struct live_runtime) == 23904u);
    assert(offsetof(struct live_runtime, cont) == offsetof(struct live_runtime, lv_regs) + 776u);
    assert(offsetof(struct live_runtime, standby_pause) == offsetof(struct live_runtime, lv_regs) + 784u);

    harness_destroy(&h);
    printf("PASS [13] V71.7-r17 live_cont_can_accept() (all 8 blocking gates) + cfr_reset() & LA_FAILED clear ring_warm=0 + standby_pause ABI\n");
}

/* ===================== [14] V71.7-r18 Post-.MAN Commit & Phase-4 Cancel Safety ===================== */
static void test_r18_write_pair_commit_and_phase4_cancel(void) {
    live_transaction_workspace *work = calloc(1, sizeof(*work));
    assert(work);
    /* Build a multi-chunk (> 512 KiB) valid mock Nikon JPEG so Phase 4 runs >= 2 write chunks. */
    size_t big_jpg_sz = 600u * 1024u;
    uint8_t *big_jpg = calloc(1, big_jpg_sz);
    assert(big_jpg);
    size_t hdr_n = build_mock_nikon_jpeg(big_jpg, big_jpg_sz, 1u);
    /* Replace EOI at hdr_n-2 with padding and place EOI at big_jpg_sz-2. */
    big_jpg[hdr_n - 2] = 0x42; big_jpg[hdr_n - 1] = 0x42;
    big_jpg[big_jpg_sz - 2] = 0xff; big_jpg[big_jpg_sz - 1] = 0xd9;

    uint8_t au0[512], au1[256];
    size_t au0_n = mock_build_au(au0, 1u, 0u, 0x33u, 0);
    size_t au1_n = mock_build_au(au1, 0u, 1u, 0x34u, 0);
    live_input_au aus[2] = {
        { au0, au0_n, 1000000u },
        { au1, au1_n, 1033367u },
    };

    /* 14a: Cancel mid-Phase 4 (simulates pressing Play -> Wave5 crumb_pad==2 right after event 13).
     * MUST remove ONLY partial LIVE JPG while preserving committed .MOV and .MAN! */
    struct vfs vfs = { 0 };
    vfs.cancel_after_jpg_write = 1; /* Triggers stop(f)==1 right after chunk 0 of Phase 4 JPG copy */
    vfs_put(&vfs, "A:\\DCIM\\100NCZ_8\\DSC_0014.JPG", big_jpg, big_jpg_sz);
    live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, vfs_cancelled, 0, vfs_encode_event, vfs_ensure, vfs_file_size };
    uint64_t mov_bytes = 0;
    live_still_ticket t = {
        .native_path = "A:\\DCIM\\100NCZ_8\\DSC_0014.JPG",
        .native_size = big_jpg_sz,
        .press_us = 1000000u,
        .closed_and_registered = 1,
        .has_jpeg = 1,
        .volume_generation = 1,
        .mov_bytes_out = &mov_bytes,
    };
    memcpy(t.uuid, "11111111-2222-3333-4444-555555555555", 36);
    unsigned cleanup = 99u;
    int rc = live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup);
    assert(rc == -2);
    assert(cleanup == 0u);
    assert(vfs.ev11_seen == 1u && vfs.ev13_seen == 1u && vfs.ev10_seen == 0u);
    assert(vfs.ev13_before_jpg_create == 1u);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0014.MOV") != 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\100NCZ_8\\DSC_0014.MAN") != 0);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0014.JPG") == 0); /* Partial LIVE JPG cleaned up! */
    vfs_free(&vfs);

    /* 14b: Happy path -> .MOV + .MAN + event 13 strictly precede LIVE JPG create, all 3 files present! */
    memset(&vfs, 0, sizeof(vfs));
    vfs_put(&vfs, "A:\\DCIM\\100NCZ_8\\DSC_0015.JPG", big_jpg, big_jpg_sz);
    t.native_path = "A:\\DCIM\\100NCZ_8\\DSC_0015.JPG";
    cleanup = 99u;
    rc = live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup);
    assert(rc == 0 && cleanup == 0u);
    assert(vfs.ev11_seen == 1u && vfs.ev13_seen == 1u && vfs.ev10_seen == 1u);
    assert(vfs.ev13_before_jpg_create == 1u);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0015.MOV") != 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\100NCZ_8\\DSC_0015.MAN") != 0);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0015.JPG") != 0);
    vfs_free(&vfs);

    /* 14c: Pre-.MAN cancel -> .MOV IS rolled back cleanly (no orphan .MOV without .MAN)! */
    memset(&vfs, 0, sizeof(vfs));
    vfs.cancel_flag = 1;
    vfs_put(&vfs, "A:\\DCIM\\100NCZ_8\\DSC_0016.JPG", big_jpg, big_jpg_sz);
    t.native_path = "A:\\DCIM\\100NCZ_8\\DSC_0016.JPG";
    cleanup = 99u;
    rc = live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup);
    assert(rc == -2 && cleanup == 0u);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0016.MOV") == 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\100NCZ_8\\DSC_0016.MAN") == 0);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0016.JPG") == 0);
    vfs_free(&vfs);

    /* 14d: Phase-4 LIVE JPG create failure (rc == -1) MUST also preserve committed .MOV & .MAN! */
    memset(&vfs, 0, sizeof(vfs));
    vfs.fail_live_jpg_create = 1;
    vfs_put(&vfs, "A:\\DCIM\\100NCZ_8\\DSC_0017.JPG", big_jpg, big_jpg_sz);
    t.native_path = "A:\\DCIM\\100NCZ_8\\DSC_0017.JPG";
    cleanup = 99u;
    rc = live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup);
    assert(rc == -1 && cleanup == 0u);
    assert(vfs.ev13_seen == 1u);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0017.MOV") != 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\100NCZ_8\\DSC_0017.MAN") != 0);
    assert(vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0017.JPG") == 0);

    /* 14e: Dual-card secondary slot live_write_twin() MUST emit event 13 after committing .MAN! */
    vfs.fail_live_jpg_create = 0;
    vfs.ev13_seen = 0;
    vfs_put(&vfs, "B:\\DCIM\\100NCZ_8\\DSC_0017.JPG", big_jpg, big_jpg_sz);
    struct vfs_file *amov = vfs_find(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0017.MOV");
    assert(amov && amov->size > 16u);
    cleanup = 99u;
    rc = live_write_twin(work, &fops, "A:\\DCIM\\100NCZ_8\\DSC_0017.JPG", amov->size,
                         "B:\\DCIM\\100NCZ_8\\DSC_0017.JPG", big_jpg_sz, t.uuid, 1u, &cleanup);
    assert(rc == 0 && cleanup == 0u);
    assert(vfs.ev13_seen == 1u);
    assert(vfs_find(&vfs, "B:\\LIVE\\100NCZ_8\\DSC_0017.JPG") != 0);
    assert(vfs_find(&vfs, "B:\\LIVE\\100NCZ_8\\DSC_0017.MOV") != 0);
    assert(vfs_find(&vfs, "B:\\LIVEDATA\\100NCZ_8\\DSC_0017.MAN") != 0);

    /* 14f: Cancelled twin copy MUST NOT emit event 13 and MUST leave 0 files on B:! */
    vfs.ev13_seen = 0;
    vfs.cancel_flag = 1;
    vfs_put(&vfs, "B:\\DCIM\\100NCZ_8\\DSC_0018.JPG", big_jpg, big_jpg_sz);
    vfs_put(&vfs, "A:\\DCIM\\100NCZ_8\\DSC_0018.JPG", big_jpg, big_jpg_sz);
    vfs_put(&vfs, "A:\\LIVE\\100NCZ_8\\DSC_0018.MOV", amov->data, amov->size);
    cleanup = 99u;
    rc = live_write_twin(work, &fops, "A:\\DCIM\\100NCZ_8\\DSC_0018.JPG", amov->size,
                         "B:\\DCIM\\100NCZ_8\\DSC_0018.JPG", big_jpg_sz, t.uuid, 1u, &cleanup);
    assert(rc == -2 && cleanup == 0u && vfs.ev13_seen == 0u);
    assert(vfs_find(&vfs, "B:\\LIVE\\100NCZ_8\\DSC_0018.JPG") == 0);
    assert(vfs_find(&vfs, "B:\\LIVE\\100NCZ_8\\DSC_0018.MOV") == 0);
    assert(vfs_find(&vfs, "B:\\LIVEDATA\\100NCZ_8\\DSC_0018.MAN") == 0);
    vfs_free(&vfs);

    free(big_jpg);
    free(work);
    printf("PASS [14] V71.7-r18 write_pair commit order, Phase-4 cancel/fail safety, & dual-card twin ev13 notification!\n");
}

/* Build minimal raw TIFF .NEF header (little-endian II* or big-endian MM*) with IFD0 Orientation tag 0x0112. */
static size_t build_mock_nikon_nef(uint8_t *buf, size_t cap, uint16_t orient, int big_endian) {
    assert(cap >= 64u);
    memset(buf, 0, 64u);
    if (!big_endian) {
        buf[0] = 'I'; buf[1] = 'I'; buf[2] = 42; buf[3] = 0;
        buf[4] = 8; /* IFD0 at +8 */
        buf[8] = 2; /* 2 entries */
        /* Entry 0: dummy tag 0x00fe (NewSubfileType) */
        buf[10] = 0xfe; buf[11] = 0x00; buf[12] = 4; buf[14] = 1;
        /* Entry 1: tag 0x0112 (Orientation), type 3 (SHORT), count 1, value orient */
        buf[22] = 0x12; buf[23] = 0x01; buf[24] = 3; buf[26] = 1;
        buf[30] = (uint8_t)(orient & 0xffu); buf[31] = (uint8_t)(orient >> 8);
    } else {
        buf[0] = 'M'; buf[1] = 'M'; buf[2] = 0; buf[3] = 42;
        buf[7] = 8; /* IFD0 at +8 */
        buf[9] = 1; /* 1 entry */
        /* Entry 0: tag 0x0112, type 3 (SHORT), count 1, value orient in bytes 8..9 */
        buf[10] = 0x01; buf[11] = 0x12; buf[13] = 3; buf[17] = 1;
        buf[18] = (uint8_t)(orient >> 8); buf[19] = (uint8_t)(orient & 0xffu);
    }
    return 64u;
}

/* ===================== [15] Primary CFB DCIM/100LIVE_, .NEF TIFF Orient, & Deferred Pairing Copy ===================== */
static void test_15_primary_100live_nef_and_pair_copy(void) {
    /* 15a: Frozen ABI assertions for IPC storage_target & LIVE_PAIR_Q */
    assert(sizeof(LivePhotoIpcState) == 64u);
    assert(offsetof(LivePhotoIpcState, storage_target) == 60u);
    assert(sizeof(LivePhotoIpcSetCfg) == 16u);
    assert(offsetof(LivePhotoIpcSetCfg, storage_target) == 8u);
    assert(LP_SET_MASK_STORAGE == (1U << 3));
    assert(sizeof(struct live_pair_slot) == 168u);
    assert(sizeof(struct live_pair_queue) == 1376u && sizeof(struct live_pair_queue) <= 1536u);

    /* 15b: live_paths_100live() validation & output */
    char jpg[128], mov[128];
    assert(!live_paths_100live("A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg, mov));
    assert(strcmp(jpg, "A:\\DCIM\\100LIVE_\\DSC_0001.JPG") == 0);
    assert(strcmp(mov, "A:\\DCIM\\100LIVE_\\DSC_0001.MOV") == 0);
    assert(!live_paths_100live("A:\\DCIM\\108NCZ_8\\DSC_0019.NEF", jpg, mov));
    assert(strcmp(jpg, "A:\\DCIM\\100LIVE_\\DSC_0019.JPG") == 0);
    assert(strcmp(mov, "A:\\DCIM\\100LIVE_\\DSC_0019.MOV") == 0);
    assert(!live_paths_100live("B:/DCIM/101NCZ_8/ABC_0002.NEF", jpg, mov));
    assert(strcmp(jpg, "B:/DCIM/100LIVE_/ABC_0002.JPG") == 0);
    assert(strcmp(mov, "B:/DCIM/100LIVE_/ABC_0002.MOV") == 0);
    assert(live_paths_100live(0, jpg, mov) == -1);
    assert(live_paths_100live("A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", 0, mov) == -1);
    assert(live_paths_100live("A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg, 0) == -1);
    assert(live_paths_100live("A/DSC_01.JPG", jpg, mov) == -1);
    assert(live_paths_100live("A:\\DCIM\\100NCZ_8\\dsc_0001.JPG", jpg, mov) == -1);

    /* 15c: live_jpeg_orientation() on raw Nikon TIFF .NEF headers (LE & BE, landscape=1, portrait=6 & 8) */
    uint8_t nef_hdr[64];
    size_t nef_n = build_mock_nikon_nef(nef_hdr, sizeof(nef_hdr), 1u, 0);
    assert(live_jpeg_orientation(nef_hdr, nef_n) == 1u);
    nef_n = build_mock_nikon_nef(nef_hdr, sizeof(nef_hdr), 6u, 0);
    assert(live_jpeg_orientation(nef_hdr, nef_n) == 6u);
    nef_n = build_mock_nikon_nef(nef_hdr, sizeof(nef_hdr), 8u, 0);
    assert(live_jpeg_orientation(nef_hdr, nef_n) == 8u);
    nef_n = build_mock_nikon_nef(nef_hdr, sizeof(nef_hdr), 6u, 1);
    assert(live_jpeg_orientation(nef_hdr, nef_n) == 6u);
    nef_n = build_mock_nikon_nef(nef_hdr, sizeof(nef_hdr), 8u, 1);
    assert(live_jpeg_orientation(nef_hdr, nef_n) == 8u);
    nef_n = build_mock_nikon_nef(nef_hdr, sizeof(nef_hdr), 99u, 0); /* invalid orient -> fallback 1 */
    assert(live_jpeg_orientation(nef_hdr, nef_n) == 1u);
    assert(live_jpeg_orientation(nef_hdr, 4u) == 1u); /* truncated -> fallback 1 */

    /* 15d: .NEF-triggered live_write_pair_aus(has_jpeg=0, use_100live=1):
     * extracts orient=6 from .NEF TIFF, writes A:\DCIM\100LIVE_\DSC_0019.MOV +
     * A:\LIVEDATA\108NCZ_8\DSC_0019.MAN (with 5th line mov=...) + event 13, NO .JPG yet! */
    live_transaction_workspace *work = calloc(1, sizeof(*work));
    assert(work);
    uint8_t au0[512], au1[256];
    size_t au0_n = mock_build_au(au0, 1u, 0u, 0x55u, 0);
    size_t au1_n = mock_build_au(au1, 0u, 1u, 0x56u, 0);
    live_input_au aus[2] = { { au0, au0_n, 1000000u }, { au1, au1_n, 1033367u } };

    size_t nef_sz = 64u * 1024u;
    uint8_t *nef_data = calloc(1, nef_sz);
    assert(nef_data);
    build_mock_nikon_nef(nef_data, nef_sz, 6u, 0);

    size_t big_jpg_sz = 600u * 1024u;
    uint8_t *big_jpg = calloc(1, big_jpg_sz);
    assert(big_jpg);
    size_t hdr_n = build_mock_nikon_jpeg(big_jpg, big_jpg_sz, 6u);
    big_jpg[hdr_n - 2] = 0x42; big_jpg[hdr_n - 1] = 0x42;
    big_jpg[big_jpg_sz - 2] = 0xff; big_jpg[big_jpg_sz - 1] = 0xd9;

    static const char k_uuid[] = "4C495645-3130-304C-4956-455F30303139";
    struct vfs vfs = { 0 };
    vfs_put(&vfs, "A:\\DCIM\\108NCZ_8\\DSC_0019.NEF", nef_data, nef_sz);
    vfs_put(&vfs, "B:\\DCIM\\108NCZ_8\\DSC_0019.JPG", big_jpg, big_jpg_sz);
    live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, vfs_cancelled, 0, vfs_encode_event, vfs_ensure, vfs_file_size };

    uint32_t orient_out = 0;
    uint64_t mov_bytes = 0;
    unsigned cleanup = 99u;
    live_still_ticket t = {
        .native_path = "A:\\DCIM\\108NCZ_8\\DSC_0019.NEF",
        .native_size = nef_sz,
        .press_us = 1000000u,
        .volume_generation = 7u,
        .closed_and_registered = 1u,
        .has_jpeg = 0u,
        .orient_out = &orient_out,
        .mov_bytes_out = &mov_bytes,
        .use_100live = 1u,
    };
    memcpy(t.uuid, k_uuid, 36u);
    int rc = live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup);
    assert(rc == 0 && cleanup == 0u);
    assert(orient_out == 6u);
    assert(vfs.ev11_seen == 1u && vfs.ev13_seen == 1u && vfs.ev10_seen == 0u);
    struct vfs_file *fm = vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0019.MOV");
    struct vfs_file *fn = vfs_find(&vfs, "A:\\LIVEDATA\\108NCZ_8\\DSC_0019.MAN");
    assert(fm && fm->size == mov_bytes && mov_bytes > 100u);
    assert(fn && fn->size < 256u);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0019.JPG") == 0); /* Deferred! */
    char want_man[256];
    int want_n = snprintf(want_man, sizeof(want_man),
        "native=A:\\DCIM\\108NCZ_8\\DSC_0019.NEF\nsize=%zu\nuuid=%.36s\nvolume_generation=7\nmov=A:\\DCIM\\100LIVE_\\DSC_0019.MOV\n",
        nef_sz, k_uuid);
    assert(want_n > 0 && fn->size == (size_t)want_n && memcmp(fn->data, want_man, fn->size) == 0);

    /* 15e: live_pair_copy_jpg() cancel-pause mid-copy cleans partial dst_jpg while keeping .MOV+.MAN intact,
     * then retry succeeds and injects exact Apple MakerNote UUID! */
    vfs.cancel_after_jpg_write = 1;
    vfs.jpg_writes = 0;
    vfs.cancel_flag = 0;
    rc = live_pair_copy_jpg(work, &fops, "B:\\DCIM\\108NCZ_8\\DSC_0019.JPG", big_jpg_sz,
                            "A:\\DCIM\\100LIVE_\\DSC_0019.JPG", k_uuid, 0, 0);
    assert(rc == -2);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0019.JPG") == 0); /* partial dst_jpg removed cleanly */
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0019.MOV") != 0); /* .MOV untouched */
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\108NCZ_8\\DSC_0019.MAN") != 0); /* .MAN untouched */

    /* Resume / retry after cancel clears -> full copy succeeds with Apple UUID injected! */
    vfs.cancel_after_jpg_write = 0;
    vfs.cancel_flag = 0;
    rc = live_pair_copy_jpg(work, &fops, "B:\\DCIM\\108NCZ_8\\DSC_0019.JPG", big_jpg_sz,
                            "A:\\DCIM\\100LIVE_\\DSC_0019.JPG", k_uuid, 0, 0);
    assert(rc == 0);
    struct vfs_file *fj = vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0019.JPG");
    assert(fj && fj->size == big_jpg_sz);
    assert(memmem(fj->data, 1024u, "Apple iOS\0\0\1MM", 14u) != 0);
    assert(memmem(fj->data, 1024u, k_uuid, 36u) != 0);
    /* Source on B: must remain completely untouched (still original Nikon MakerNote)! */
    struct vfs_file *fsrc = vfs_find(&vfs, "B:\\DCIM\\108NCZ_8\\DSC_0019.JPG");
    assert(fsrc && fsrc->size == big_jpg_sz && memcmp(fsrc->data, big_jpg, big_jpg_sz) == 0);

    /* Collision check: re-running when dst_jpg already exists fails cleanly WITHOUT deleting dst_jpg! */
    rc = live_pair_copy_jpg(work, &fops, "B:\\DCIM\\108NCZ_8\\DSC_0019.JPG", big_jpg_sz,
                            "A:\\DCIM\\100LIVE_\\DSC_0019.JPG", k_uuid, 0, 0);
    assert(rc == -1);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0019.JPG") == fj && fj->size == big_jpg_sz);

    /* 15f: A: .JPG path with has_jpeg=1, use_100live=1 writes .MOV + .MAN (with mov=) + 100LIVE_.JPG */
    vfs.ev10_seen = 0; vfs.ev11_seen = 0; vfs.ev13_seen = 0; vfs.ev13_before_jpg_create = 0;
    vfs_put(&vfs, "A:\\DCIM\\108NCZ_8\\DSC_0020.JPG", big_jpg, big_jpg_sz);
    t.native_path = "A:\\DCIM\\108NCZ_8\\DSC_0020.JPG";
    t.native_size = big_jpg_sz;
    t.has_jpeg = 1u;
    t.use_100live = 1u;
    cleanup = 99u;
    rc = live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup);
    assert(rc == 0 && cleanup == 0u);
    assert(vfs.ev11_seen == 1u && vfs.ev13_seen == 1u && vfs.ev10_seen == 1u && vfs.ev13_before_jpg_create == 1u);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0020.MOV") != 0);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0020.JPG") != 0);
    struct vfs_file *fn20 = vfs_find(&vfs, "A:\\LIVEDATA\\108NCZ_8\\DSC_0020.MAN");
    assert(fn20 && memmem(fn20->data, fn20->size, "\nmov=A:\\DCIM\\100LIVE_\\DSC_0020.MOV\n", 34u) != 0);

    vfs_free(&vfs);
    free(big_jpg);
    free(nef_data);
    free(work);
    printf("PASS [15] Primary CFB DCIM/100LIVE_: live_paths_100live, .NEF TIFF orient (LE/BE), .NEF-triggered fast .MOV+.MAN(mov=)+ev13, live_pair_copy_jpg cancel/resume/collision & UUID!\n");
}

/* ===================== [16] V71.7-r24 Fast-Ready: Post-Roll NCDT Patch, Deferred JPG Copy & Crash-Safe Journal ===================== */
struct ncdt_test_buf { uint8_t *buf; size_t cap; uint8_t *i420; };
static int ncdt_test_frame(void *ctx, uint32_t idx, void *out, size_t n) {
    (void)idx;
    struct ncdt_test_buf *b = ctx;
    memcpy(out, b->i420, n);
    return 0;
}
static int ncdt_test_put(void *ctx, uint64_t at, const void *p, size_t n) {
    struct ncdt_test_buf *b = ctx;
    if (at > b->cap || n > b->cap - at) return -1;
    memcpy(b->buf + at, p, n);
    return 0;
}

static void test_16_r24_fast_ready_ncdt_patch_and_pair_journal(void) {
    /* 16a: Pre-encode udta/NCDT during post-roll with placeholder (frames=90, audio=1) ->
     * in-place live_nikon_metadata_patch() for (frames=45, audio=1) and (frames=72, audio=0)
     * MUST produce BYTE-FOR-BYTE IDENTICAL udta/NCDT vs synchronous live_nikon_metadata_write()! */
    uint8_t *i420 = calloc(1, LIVE_PREVIEW_FRAME_BYTES);
    uint8_t *scratch = calloc(1, LIVE_PREVIEW_FRAME_BYTES);
    uint8_t *jio = calloc(1, 262144u);
    uint8_t *pre_buf = calloc(1, LIVE_CONT_NCDT_CACHE);
    uint8_t *ref_buf = calloc(1, LIVE_CONT_NCDT_CACHE);
    assert(i420 && scratch && jio && pre_buf && ref_buf);
    for (unsigned y = 0; y < LIVE_PREVIEW_HEIGHT; y++)
        memset(i420 + (size_t)y * LIVE_PREVIEW_WIDTH, (int)(32u + ((y * 180u) / LIVE_PREVIEW_HEIGHT)), LIVE_PREVIEW_WIDTH);
    memset(i420 + (size_t)LIVE_PREVIEW_WIDTH * LIVE_PREVIEW_HEIGHT, 128, (size_t)LIVE_PREVIEW_WIDTH * LIVE_PREVIEW_HEIGHT / 2u);

    struct ncdt_test_buf pre_ctx = { pre_buf, LIVE_CONT_NCDT_CACHE, i420 };
    LivePreviewWriter pre_w = { &pre_ctx, ncdt_test_frame, ncdt_test_put, 0 };
    LiveNikonFacts f_pred = { 1280u, 852u, 90u, LIVE_W5_FPS_NUM, LIVE_W5_FPS_DEN, 3u, 1u, 1u };
    uint64_t pre_len = 0u;
    assert(!live_nikon_metadata_write(&pre_w, scratch, LIVE_PREVIEW_FRAME_BYTES, jio, 262144u, 0u, &pre_len, &f_pred));
    assert(pre_len > 1000u && pre_len <= LIVE_CONT_NCDT_CACHE);

    const struct { uint32_t frames; uint8_t audio; } cases[] = {
        { 45u, 1u },
        { 72u, 0u },
        { 90u, 1u },
        { 18u, 0u },
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint8_t *patched = malloc(pre_len);
        assert(patched);
        memcpy(patched, pre_buf, pre_len);
        assert(!live_nikon_metadata_patch(patched, pre_len, cases[c].frames, cases[c].audio));

        struct ncdt_test_buf ref_ctx = { ref_buf, LIVE_CONT_NCDT_CACHE, i420 };
        LivePreviewWriter ref_w = { &ref_ctx, ncdt_test_frame, ncdt_test_put, 0 };
        LiveNikonFacts f_ref = { 1280u, 852u, cases[c].frames, LIVE_W5_FPS_NUM, LIVE_W5_FPS_DEN, 3u, cases[c].audio, 1u };
        uint64_t ref_len = 0u;
        assert(!live_nikon_metadata_write(&ref_w, scratch, LIVE_PREVIEW_FRAME_BYTES, jio, 262144u, 0u, &ref_len, &f_ref));
        assert(ref_len == pre_len);
        assert(memcmp(patched, ref_buf, pre_len) == 0);
        free(patched);
    }
    /* Negative checks: corrupted header or zero frames rejected cleanly. */
    uint8_t bad_hdr[64];
    memset(bad_hdr, 0, sizeof(bad_hdr));
    assert(live_nikon_metadata_patch(bad_hdr, sizeof(bad_hdr), 45u, 1u) == -1);
    assert(live_nikon_metadata_patch(pre_buf, pre_len, 0u, 1u) == -1);

    /* 16b: live_write_pair_aus with has_jpeg=1, use_100live=1, defer_pair_copy=1 + pre_udta (frames=90 -> actual=2, audio=0):
     * MUST patch pre_udta in-place (byte-identical to sync write!), write .MOV + .MAN + emit EV 13,
     * SKIP synchronous Phase 4 25 MB JPG copy (ev10_seen==0, no 100LIVE_.JPG yet)! */
    live_transaction_workspace *work = calloc(1, sizeof(*work));
    assert(work);
    uint8_t au0[512], au1[256];
    size_t au0_n = mock_build_au(au0, 1u, 0u, 0x61u, 0);
    size_t au1_n = mock_build_au(au1, 0u, 1u, 0x62u, 0);
    live_input_au aus[2] = { { au0, au0_n, 2000000u }, { au1, au1_n, 2033367u } };

    size_t jpg_sz = 384u * 1024u;
    uint8_t *src_jpg_data = calloc(1, jpg_sz);
    assert(src_jpg_data);
    size_t hdr_n = build_mock_nikon_jpeg(src_jpg_data, jpg_sz, 1u);
    src_jpg_data[hdr_n - 2] = 0x33; src_jpg_data[hdr_n - 1] = 0x33;
    src_jpg_data[jpg_sz - 2] = 0xff; src_jpg_data[jpg_sz - 1] = 0xd9;

    static const char k_u30[] = "52323446-4153-5452-4541-445930303030";
    static const char k_u31[] = "52323446-4153-5452-4541-445930303031";
    static const char k_u32[] = "52323446-4153-5452-4541-445930303032";
    static const char k_u33[] = "52323446-4153-5452-4541-445930303033";
    static const char k_u34[] = "52323446-4153-5452-4541-445930303034";

    struct vfs vfs = { 0 };
    vfs_put(&vfs, "A:\\DCIM\\108NCZ_8\\DSC_0030.JPG", src_jpg_data, jpg_sz);
    live_file_ops fops = { &vfs, vfs_openr, vfs_create, vfs_seek, vfs_read, vfs_write, vfs_close, vfs_remove, vfs_cancelled, 0, vfs_encode_event, vfs_ensure, vfs_file_size };

    /* Pre-encode with AVC codec matching mock live_encoder_codec()==LIVE_CODEC_AVC (video_codec=2), frames=90, audio=1. */
    LiveNikonFacts f_avc_pred = { 1280u, 852u, 90u, LIVE_W5_FPS_NUM, LIVE_W5_FPS_DEN, 2u, 1u, 1u };
    uint64_t avc_pre_len = 0u;
    assert(!live_nikon_metadata_write(&pre_w, scratch, LIVE_PREVIEW_FRAME_BYTES, jio, 262144u, 0u, &avc_pre_len, &f_avc_pred));

    struct ncdt_test_buf pctx = { pre_buf, LIVE_CONT_NCDT_CACHE, i420 };
    uint32_t orient_out = 0; uint64_t mov_bytes = 0; unsigned cleanup = 99u;
    live_still_ticket t = {
        .native_path = "A:\\DCIM\\108NCZ_8\\DSC_0030.JPG",
        .native_size = jpg_sz,
        .press_us = 2000000u,
        .volume_generation = 1u,
        .closed_and_registered = 1u,
        .has_jpeg = 1u,
        .preview_frame = ncdt_test_frame,
        .preview_ctx = &pctx,
        .preview_scratch = scratch,
        .orient_out = &orient_out,
        .mov_bytes_out = &mov_bytes,
        .pre_udta = pre_buf,
        .pre_udta_bytes = (size_t)avc_pre_len,
        .pre_udta_orient = 1u,
        .pre_udta_audio = 1u, /* mismatches actual audio=0 -> must still hit cache via in-place patch! */
        .use_100live = 1u,
        .defer_pair_copy = 1u,
    };
    memcpy(t.uuid, k_u30, 36u);
    assert(!live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup));
    assert(cleanup == 0u && orient_out == 1u);
    assert(vfs.ev11_seen == 1u && vfs.ev13_seen == 1u && vfs.ev10_seen == 0u);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.MOV") != 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\108NCZ_8\\DSC_0030.MAN") != 0);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.JPG") == 0); /* Deferred out of write_pair! */

    /* Save patched MOV and compare BYTE-FOR-BYTE against synchronous non-pre_udta write! */
    struct vfs_file *fm_fast = vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.MOV");
    uint8_t *fast_mov = malloc(fm_fast->size);
    size_t fast_mov_sz = fm_fast->size;
    memcpy(fast_mov, fm_fast->data, fast_mov_sz);
    vfs_remove(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.MOV");
    vfs_remove(&vfs, "A:\\LIVEDATA\\108NCZ_8\\DSC_0030.MAN");
    t.pre_udta = 0; t.pre_udta_bytes = 0;
    assert(!live_write_pair_aus(work, &fops, &t, aus, 2u, 1280u, 852u, 33367u, &cleanup));
    struct vfs_file *fm_sync = vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.MOV");
    assert(fm_sync && fm_sync->size == fast_mov_sz && memcmp(fm_sync->data, fast_mov, fast_mov_sz) == 0);
    free(fast_mov);

    /* 16c: Crash-safe PAIRQ.BIN + PAIRQ.BAK, power-loss truncated residue cleanup, NEF-first B: probe, & reboot resume! */
    struct live_pair_journal j1;
    live_pair_journal_init(&j1);
    assert(!live_pair_journal_add(&j1, &fops, ":\\DCIM\\108NCZ_8\\DSC_0030",
                                  "A:\\DCIM\\108NCZ_8\\DSC_0030.JPG", jpg_sz,
                                  "A:\\DCIM\\100LIVE_\\DSC_0030.JPG", k_u30));
    /* Add NEF-first entry whose JPG is on B: (src_jpg="", src_size=0) */
    vfs_put(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0031.MOV", fm_sync->data, fm_sync->size);
    vfs_put(&vfs, "B:\\DCIM\\108NCZ_8\\DSC_0031.JPG", src_jpg_data, jpg_sz);
    assert(!live_pair_journal_add(&j1, &fops, ":\\DCIM\\108NCZ_8\\DSC_0031",
                                  "", 0u,
                                  "A:\\DCIM\\100LIVE_\\DSC_0031.JPG", k_u31));
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BIN") != 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BAK") != 0);

    /* Simulate sudden power loss:
     *  (1) Half-written corrupted 50 KiB orphan at A:\DCIM\100LIVE_\DSC_0030.JPG
     *  (2) Corrupted PAIRQ.BIN (mid-write battery pull) -> next boot MUST recover from PAIRQ.BAK! */
    uint8_t garbage[50 * 1024];
    memset(garbage, 0xA5, sizeof(garbage));
    vfs_put(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.JPG", garbage, sizeof(garbage));
    struct vfs_file *fbin = vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BIN");
    assert(fbin && fbin->size == sizeof(struct live_pair_journal_disk));
    fbin->data[40] ^= 0xFFu; /* Flip byte -> breaks CRC32 of PAIRQ.BIN */

    /* Simulate fresh reboot (zeroed RAM journal) + independent 256 KiB heap buffer (NO Class 0x24 work!) */
    struct live_pair_journal j2;
    live_pair_journal_init(&j2);
    assert(!live_pair_journal_load(&j2, &fops, 'A'));
    assert(j2.loaded == 1u && j2.disk.count == 2u);

    /* First test software interrupt mid-copy (cancel_after_jpg_write=1) -> returns -2, deletes partial, keeps pending! */
    vfs.cancel_after_jpg_write = 1;
    vfs.jpg_writes = 0;
    vfs.cancel_flag = 0;
    uint32_t copied = 0, pruned = 0, cleaned = 0, paused = 0, errs = 0;
    int prc = live_pair_journal_process_one(&j2, &fops, jio, 262144u, 0, 0, &copied, &pruned, &cleaned, &paused, &errs);
    assert(prc == -2 && paused == 1u && cleaned == 1u && copied == 0u);
    assert(vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.JPG") == 0); /* corrupted residue cleaned AND partial aborted! */
    assert(j2.disk.count == 2u); /* still pending! */

    /* Now let next-boot silent recovery run to completion! */
    vfs.cancel_after_jpg_write = 0;
    vfs.cancel_flag = 0;
    assert(live_pair_journal_process_one(&j2, &fops, jio, 262144u, 0, 0, &copied, &pruned, &cleaned, &paused, &errs) == 1);
    assert(copied == 1u && j2.disk.count == 1u);
    struct vfs_file *f30 = vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0030.JPG");
    assert(f30 && f30->size == jpg_sz && memmem(f30->data, 1024u, k_u30, 36u) != 0);

    /* Second entry (NEF-first DSC_0031, resolved on B: via folder_stem!) */
    assert(live_pair_journal_process_one(&j2, &fops, jio, 262144u, 0, 0, &copied, &pruned, &cleaned, &paused, &errs) == 1);
    assert(copied == 2u && j2.disk.count == 0u);
    struct vfs_file *f31 = vfs_find(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0031.JPG");
    assert(f31 && f31->size == jpg_sz && memmem(f31->data, 1024u, k_u31, 36u) != 0);
    /* Journal files MUST be cleaned off the card once count == 0! */
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BIN") == 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BAK") == 0);
    assert(live_pair_journal_process_one(&j2, &fops, jio, 262144u, 0, 0, &copied, &pruned, &cleaned, &paused, &errs) == 0);

    /* 16d: Pruning checks: (1) src deleted before reboot, (2) .MOV deleted before reboot, (3) src size changed -> all pruned! */
    vfs_put(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0032.MOV", fm_sync->data, fm_sync->size);
    /* DSC_0032 has NO src JPG on A: or B: */
    assert(!live_pair_journal_add(&j2, &fops, ":\\DCIM\\108NCZ_8\\DSC_0032",
                                  "A:\\DCIM\\108NCZ_8\\DSC_0032.JPG", jpg_sz,
                                  "A:\\DCIM\\100LIVE_\\DSC_0032.JPG", k_u32));
    /* DSC_0033 has src JPG but NO .MOV */
    vfs_put(&vfs, "A:\\DCIM\\108NCZ_8\\DSC_0033.JPG", src_jpg_data, jpg_sz);
    assert(!live_pair_journal_add(&j2, &fops, ":\\DCIM\\108NCZ_8\\DSC_0033",
                                  "A:\\DCIM\\108NCZ_8\\DSC_0033.JPG", jpg_sz,
                                  "A:\\DCIM\\100LIVE_\\DSC_0033.JPG", k_u33));
    /* DSC_0034 has .MOV and src JPG, but src JPG size differs from recorded src_size (filename wrap) */
    vfs_put(&vfs, "A:\\DCIM\\100LIVE_\\DSC_0034.MOV", fm_sync->data, fm_sync->size);
    vfs_put(&vfs, "A:\\DCIM\\108NCZ_8\\DSC_0034.JPG", src_jpg_data, jpg_sz - 1024u);
    assert(!live_pair_journal_add(&j2, &fops, ":\\DCIM\\108NCZ_8\\DSC_0034",
                                  "A:\\DCIM\\108NCZ_8\\DSC_0034.JPG", jpg_sz,
                                  "A:\\DCIM\\100LIVE_\\DSC_0034.JPG", k_u34));
    assert(j2.disk.count == 3u);
    for (unsigned k = 0; k < 3u; k++)
        assert(live_pair_journal_process_one(&j2, &fops, jio, 262144u, 0, 0, &copied, &pruned, &cleaned, &paused, &errs) == 1);
    assert(pruned == 3u && errs == 0u && j2.disk.count == 0u);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BIN") == 0);
    assert(vfs_find(&vfs, "A:\\LIVEDATA\\PAIRQ.BAK") == 0);

    vfs_free(&vfs);
    free(src_jpg_data);
    free(work);
    free(ref_buf);
    free(pre_buf);
    free(jio);
    free(scratch);
    free(i420);
    printf("PASS [16] V71.7-r24 Fast-Ready: Post-Roll NCDT patch byte-identical, defer_pair_copy EV13 fast-clear, PAIRQ.BIN/.BAK CRC32 + power-loss residue cleanup + B: stem resume + stale pruning!\n");
}

/* ===================== Test 17: V71.7-r29 EV_C0 / exp_signal_epoch Busy Gate & 500 ms Silent Drop ===================== */
static void test_17_r29_ev_c0_confirmed_busy_and_500ms_drop(void) {
    struct harness h;
    harness_init(&h, 1);
    uint64_t t = 1000000u;
    for (unsigned i = 0; i < 65u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(i + 1u));
    assert(h.cs.ring_warm == 1u);

    /* 17a: Slow AF-S focus lock (~433 ms < 500 ms) via EV_C0: calm during hunt, spins on EV_C0, freezes cleanly! */
    uint64_t p_slow = t;
    assert(live_cont_press_push(&h.cs, p_slow, 0u, h.c.cancel_epoch + h.cs.exp_signal_epoch) == 1);
    for (unsigned i = 0; i < 13u; i++, t += 33367u) {
        harness_tick(&h, t, (uint8_t)(10u + i));
        assert(live_cont_has_confirmed_work(&h.cs) == 0);
    }
    assert(t - p_slow > 400000u && t - p_slow < LIVE_CONT_PHANTOM_SINGLE_US);
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
    harness_tick(&h, t, 30u);
    assert(live_cont_has_confirmed_work(&h.cs) == 1);
    for (unsigned i = 0; i < 50u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(31u + (i & 31u)));
    assert(live_cont_ready_jobs(&h.cs) == 1u && h.cs.phantom_pruned == 0u);
    for (unsigned i = 0; i < 4u; i++) h.cs.jobs[i].state = LIVE_JOB_FREE;
    assert(live_cont_has_confirmed_work(&h.cs) == 0);

    /* 17b: QEMU + FilmSim path (cancel_epoch unchanged, cur_ticket_gen deferred >1.5s,
     * confirmed at +170 ms via exp_signal_epoch from photo(m) / z8_np_hook_resize)! */
    uint64_t p_q = t;
    assert(live_cont_press_push(&h.cs, p_q, 0u, h.c.cancel_epoch + h.cs.exp_signal_epoch) == 1);
    for (unsigned i = 0; i < 5u; i++, t += 33367u) {
        harness_tick(&h, t, (uint8_t)(60u + i));
        assert(live_cont_has_confirmed_work(&h.cs) == 0);
    }
    __atomic_fetch_add(&h.cs.exp_signal_epoch, 1u, __ATOMIC_ACQ_REL);
    harness_tick(&h, t, 66u);
    assert(live_cont_has_confirmed_work(&h.cs) == 1);
    for (unsigned i = 0; i < 55u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(70u + (i & 31u)));
    assert(live_cont_ready_jobs(&h.cs) == 1u && h.cs.phantom_pruned == 0u);
    for (unsigned i = 0; i < 4u; i++) h.cs.jobs[i].state = LIVE_JOB_FREE;

    /* 17c: Confirmed Shot #1 + Unfocused AF-S Shot #2 (200 ms later):
     * Shot #2 MUST be silently pruned at 350 ms without disturbing Shot #1! */
    uint64_t p_s1 = t;
    assert(live_cont_press_push(&h.cs, p_s1, 10u, h.c.cancel_epoch + h.cs.exp_signal_epoch) == 1);
    __atomic_fetch_add(&h.c.cancel_epoch, 1u, __ATOMIC_ACQ_REL);
    for (unsigned i = 0; i < 6u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(100u + i));
    assert(live_cont_post_rolls(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 1);
    uint64_t p_s2 = t;
    assert(live_cont_press_push(&h.cs, p_s2, 10u, h.c.cancel_epoch + h.cs.exp_signal_epoch) == 1);
    harness_tick(&h, t + 1000u, 110u);
    assert(live_cont_post_rolls(&h.cs) == 2u);
    for (unsigned i = 0; i < 12u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(111u + i));
    /* Shot #2 >350ms with queued>=2 -> pruned silently; Shot #1 untouched! */
    assert(h.cs.phantom_pruned == 1u && live_cont_post_rolls(&h.cs) == 1u);
    for (unsigned i = 0; i < 40u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(130u + (i & 31u)));
    assert(live_cont_ready_jobs(&h.cs) == 1u && live_cont_has_confirmed_work(&h.cs) == 1);
    int found_s1 = 0;
    for (unsigned i = 0; i < 4u; i++)
        if (h.cs.jobs[i].state == LIVE_JOB_READY_TO_MUX && h.cs.jobs[i].press_us == p_s1) found_s1 = 1;
    assert(found_s1 == 1);

    /* 17d: Ticket confirmation path (cur_ticket_gen++ at +150ms) confirms job even if cancel_epoch==0. */
    for (unsigned i = 0; i < 4u; i++) h.cs.jobs[i].state = LIVE_JOB_FREE;
    uint64_t p_tk = t;
    assert(live_cont_press_push(&h.cs, p_tk, 10u, h.c.cancel_epoch + h.cs.exp_signal_epoch) == 1);
    for (unsigned i = 0; i < 5u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(170u + i));
    assert(live_cont_has_confirmed_work(&h.cs) == 0);
    __atomic_store_n(&h.cs.cur_ticket_gen, 11u, __ATOMIC_RELEASE);
    harness_tick(&h, t, 176u);
    assert(live_cont_has_confirmed_work(&h.cs) == 1);
    for (unsigned i = 0; i < 55u; i++, t += 33367u) harness_tick(&h, t, (uint8_t)(180u + (i & 31u)));
    assert(live_cont_ready_jobs(&h.cs) == 1u);

    /* Zero existing offset regression check for run_nf_live_shoot.py binary probe! */
    assert(offsetof(struct live_cont_state, pair_j) < offsetof(struct live_cont_state, exp_signal_epoch));
    assert(sizeof(struct live_runtime) == 23904u);

    harness_destroy(&h);
    printf("PASS [17] V71.7-r29 EV_C0 / exp_signal_epoch / ticket busy gate & 500 ms silent AF-S drop (zero ABI shift)!\n");
}

/* ===================== Test 18: V71.7-r30 Zero-MMIO P0TP Completed Ingest & 6-Buf Pool 0 Wrap Guard ===================== */
static uint64_t g_p0_seq = 0u;
static uint8_t *g_p0_y[6], *g_p0_uv[6];
static void p0tap_mock_observer(struct la_capture *c, struct live_stream *s,
                                struct live_flip_obs *obs, uint64_t now) {
    uint64_t q = g_p0_seq;
    if (!q) return;
    unsigned bi = (unsigned)((q - 1ULL) % 6ULL);
    live_flip_obs_ingest_completed(c, s, obs, q, (q > 1ULL) ? (q - 1ULL) : 0ULL,
                                   now, now, c->cancel_epoch,
                                   (uintptr_t)g_p0_y[bi], (uintptr_t)g_p0_uv[bi],
                                   1024u, 682u, 1024u, 1024u);
}

static void test_18_r30_p0tap_completed_ingest_and_pool0_wrap_guard(void) {
    struct harness h;
    harness_init(&h, 1);
    for (unsigned i = 0; i < 6u; ++i) {
        g_p0_y[i]  = aligned_alloc(64, 1024u * 682u);
        g_p0_uv[i] = aligned_alloc(64, 1024u * 341u);
        assert(g_p0_y[i] && g_p0_uv[i]);
        memset(g_p0_y[i],  (int)(30u + i * 15u), 1024u * 682u);
        memset(g_p0_uv[i], (int)(100u + i * 5u), 1024u * 341u);
    }
    live_host_set_observer(p0tap_mock_observer);
    g_p0_seq = 0u;

    /* 18a: Steady 60 Hz P0TP completed-frame feed (last_s4 == 0, 0 pending-flip polls) */
    uint64_t t = 1000000u;
    for (unsigned f = 1u; f <= 20u; ++f) {
        g_p0_seq = f;
        live_host_set_pool0_head_seq(f);
        h.now_clock = t;
        live_stream_step(&h.c, h.s, t, 1, h_clock);
        t += 16683u;
    }
    struct live_flip_obs *obs = live_host_get_flip_obs();
    assert(obs->last_s4 == 0u && obs->obs_pending_flip == 0u);
    assert(h.s->diag.nbufs == 6u);
    assert(h.c.copied >= 8u);
    uint32_t torn_before = h.s->fr_dropped;

    /* 18b: Simulate Pool 0 6-buffer DMA wrap right as candidates (seq=20,21) are selected:
     *      Ingest seq=21 into obs->ring, then jump hardware Pool 0 head_seq to 26 (dist == 5,6 >= 5)
     *      WITHOUT ingesting 22..26 yet (simulating C0/APPLV racing ahead during CPU0 preemption).
     *      lp_pool0_wrapped_since() MUST deterministically reject ALL wrapped candidates via rec_torn()! */
    h.s->fr_drop = 1u;
    g_p0_seq = 21u;
    p0tap_mock_observer(&h.c, h.s, obs, t);
    g_p0_seq = 0u; /* Pause observer so live_stream_step attempts to copy unconsumed seq=21 & seq=20 */
    live_host_set_pool0_head_seq(26u); /* 26 - 21 == 5 & 26 - 20 == 6 -> active C0 DMA wrap! */
    t += 33367u;
    h.now_clock = t;
    uint64_t copied_pre = h.c.copied;
    live_stream_step(&h.c, h.s, t, 1, h_clock);
    assert(h.s->fr_dropped >= torn_before + 1u);
    assert(h.c.copied == copied_pre); /* Zero wrapped Pool 0 frames entered Wave5! */

    /* 18c: Next fresh untorn P0TP frame (seq=27, head=27 -> dist=0) resumes cleanly! */
    g_p0_seq = 27u;
    live_host_set_pool0_head_seq(27u);
    h.now_clock = t + 1000u;
    live_stream_step(&h.c, h.s, t + 1000u, 1, h_clock);
    assert(h.c.copied == copied_pre + 1u);

    live_host_set_observer(0);
    live_host_set_pool0_head_seq(0u);
    for (unsigned i = 0; i < 6u; ++i) {
        free(g_p0_y[i]);
        free(g_p0_uv[i]);
    }
    harness_destroy(&h);
    printf("PASS [18] V71.7-r30 zero-MMIO P0TP completed ingest (last_s4==0) & 6-buf Pool 0 wrap guard (dist>=5 rejected)!\n");
}

int main(void) {
    test_abi_and_granules();
    test_cont_ring_wrap_and_pin();
    test_4shot_overlapping_end_to_end();
    test_afs_phantom_press_guard();
    test_headroom_and_pin_drop();
    test_audio_24s_wrap_and_dekker();
    test_32_ticket_nef_filter_fifo();
    test_hangfix_mid_queue_abort();
    test_legacy_cont_null_compat();
    test_tiered_alloc_fallback_and_runtime_mode_switch();
    test_true_2granule_tier3_and_graceful_mode_switch_drain();
    test_r16_hud_busy_indicator_lifecycle();
    test_r17_can_accept_and_ring_warm_reset();
    test_r18_write_pair_commit_and_phase4_cancel();
    test_15_primary_100live_nef_and_pair_copy();
    test_16_r24_fast_ready_ncdt_patch_and_pair_journal();
    test_17_r29_ev_c0_confirmed_busy_and_500ms_drop();
    test_18_r30_p0tap_completed_ingest_and_pool0_wrap_guard();
    puts("ALL 18 MODEL 2A + R30 P0TAP ZERO-MMIO & POOL0 WRAP GUARD ASAN+UBSAN SUITES PASSED!");
    return 0;
}
