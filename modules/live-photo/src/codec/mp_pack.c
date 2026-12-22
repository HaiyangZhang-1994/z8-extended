/* SPDX-License-Identifier: GPL-3.0-only */
/* Portable Android Motion Photo (MP02) packer.
 * Freestanding C11, zero fixed addresses, zero dynamic allocation, no SIMD. */
#include "mp_pack.h"
#include <string.h>

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST)
#define MP_PACK_A_SEC __attribute__((section(".reserve_slot_a"), noinline, minsize))
#define MP_PACK_B_SEC __attribute__((section(".reserve_slot_b"), noinline, minsize))
#define MP_PACK_C_SEC __attribute__((section(".reserve_slot_c"), noinline, minsize))
#else
#define MP_PACK_A_SEC
#define MP_PACK_B_SEC
#define MP_PACK_C_SEC
#endif

typedef uint8_t B;
typedef uint64_t U;
typedef live_file_ops Ops;

static int mp_stopped(const Ops *f) {
    return f->cancelled && f->cancelled(f->opaque);
}

static int mp_get(const Ops *f, int fd, B *p, size_t n) {
    size_t got = 0;
    return f->read(f->opaque, fd, p, n, &got) || got != n;
}

static int mp_put(const Ops *f, int fd, const B *p, size_t n) {
    size_t got = 0;
    return f->write(f->opaque, fd, p, n, &got) || got != n;
}

static int mp_at(const Ops *f, int fd, U pos) {
    U actual = ~pos;
    return f->seek(f->opaque, fd, pos, &actual) || actual != pos;
}

static MP_PACK_A_SEC int mp_pump(const Ops *f, int in, int out, B *p, size_t cap, size_t n) {
    while (n) {
        if (mp_stopped(f)) return -2;
        size_t k = n < cap ? n : cap;
        if (mp_get(f, in, p, k) || mp_put(f, out, p, k)) return -1;
        if (f->yield) f->yield(f->opaque);
        n -= k;
    }
    return 0;
}

static unsigned mp_be32(const B *p) {
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3];
}

static unsigned mp_le32(const B *p) {
    return ((unsigned)p[3] << 24) | ((unsigned)p[2] << 16) | ((unsigned)p[1] << 8) | p[0];
}

static int mp_finish(const Ops *f, int *fd) {
    int n = *fd;
    *fd = -1;
    return n >= 0 && f->close(f->opaque, n);
}

static B *mp_decimal(B *p, unsigned x) {
    B d[10];
    unsigned i = 0;
    do {
        d[i++] = (B)('0' + x % 10u);
        x /= 10u;
    } while (x);
    while (i) *p++ = d[--i];
    return p;
}

/* The Nikon XMP packet has space between </x:xmpmeta> and the packet trailer PI.
 * Insert the GCamera/Container rdf:Description first while keeping APP1 length
 * and all MPF preview offsets strictly unchanged. */
static MP_PACK_B_SEC unsigned mp_packet(B *p, unsigned n, unsigned ts) {
    B *start = p;
#define MP_APP(t) do { memcpy(p, (t), sizeof(t) - 1u); p += sizeof(t) - 1u; } while (0)
    MP_APP("<rdf:Description rdf:about=\"\" xmlns:GCamera=\"http://ns.google.com/photos/1.0/camera/\" "
           "xmlns:Container=\"http://ns.google.com/photos/1.0/container/\" "
           "xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\" "
           "GCamera:MotionPhoto=\"1\" GCamera:MotionPhotoVersion=\"1\" GCamera:MotionPhotoPresentationTimestampUs=\"");
    p = mp_decimal(p, ts);
    MP_APP("\"><Container:Directory><rdf:Seq><rdf:li rdf:parseType=\"Resource\"><Container:Item "
           "Item:Mime=\"image/jpeg\" Item:Semantic=\"Primary\"/></rdf:li><rdf:li rdf:parseType=\"Resource\">"
           "<Container:Item Item:Mime=\"video/quicktime\" Item:Semantic=\"MotionPhoto\" Item:Length=\"");
    p = mp_decimal(p, n);
    MP_APP("\"/></rdf:li></rdf:Seq></Container:Directory></rdf:Description>");
#undef MP_APP
    return (unsigned)(p - start);
}

static unsigned mp_find(const B *b, unsigned n, const char *s, unsigned k) {
    for (unsigned i = 0; i + k <= n; i++) {
        if (b[i] == (B)s[0] && !memcmp(b + i, s, k)) return i;
    }
    return n;
}
#define MP_FIND(b, n, t) mp_find((b), (n), (t), (unsigned)(sizeof(t) - 1u))

static unsigned mp_seg(const B *b) {
    return (unsigned)b[2] * 256u + (unsigned)b[3] + 2u;
}

static MP_PACK_B_SEC int mp_patch_xmp(B *b, unsigned n, unsigned file, unsigned m, unsigned ts) {
    if (n < 131072u || memcmp(b, "\xff\xd8\xff\xe1", 4) || memcmp(b + 6, "Exif\0\0", 6)) return -1;
    unsigned a = 2u + mp_seg(b + 2);
    B *x = b + a;
    if (a > 66000u || memcmp(x, "\xff\xe1", 2) || memcmp(x + 4, "http://ns.adobe.com/xap/1.0/\0", 29)) return -1;
    unsigned z = mp_seg(x);
    if (z < 1200u || a + z + 108u > n - 1024u) return -1;
    unsigned i = MP_FIND(x, z, "<rdf:Description");
    unsigned j = MP_FIND(x, z, "</x:xmpmeta>");
    if (i >= 800u || j <= i || j + 1024u > z || MP_FIND(x, z, "GCamera:MotionPhoto=") != z) return -1;
    j += 12u;
    unsigned k = mp_packet(b + n - 1024u, m, ts);
    for (unsigned t = 0; t < k; t++) {
        if (x[j + t] != ' ') return -1;
    }
    memmove(x + i + k, x + i, j - i);
    memcpy(x + i, b + n - 1024u, k);
    B *v = x + z + 4u;
    if (memcmp(v - 4, "\xff\xe2", 2) || memcmp(v, "MPF\0II*\0", 8) ||
        mp_le32(v + 46) != 50u || mp_le32(v + 34) != 3u) return -1;
    unsigned end = mp_le32(v + 58);
    unsigned base = (unsigned)(v + 4u - b);
    if (end < base || end >= file ||
        mp_le32(v + 78) < end - base || mp_le32(v + 78) > file - base ||
        mp_le32(v + 74) > file - base - mp_le32(v + 78) ||
        mp_le32(v + 94) < mp_le32(v + 78) + mp_le32(v + 74) ||
        mp_le32(v + 94) > file - base ||
        mp_le32(v + 90) > file - base - mp_le32(v + 94)) return -1;
    return 0;
}

MP_PACK_C_SEC int mp_check_mov_slice(const Ops *f, int fd, B *b, const char id[36],
                                   U off, U len, unsigned *ts) {
    if (!f || !b || !id || !ts) return -1;
    if (len < 1024u || len > 0x10000000u || mp_at(f, fd, off) || mp_get(f, fd, b, 32) ||
        mp_be32(b) != 24u || memcmp(b + 4, "ftypqt  ", 8) || memcmp(b + 28, "mdat", 4)) return -1;
    U q = 24ull + mp_be32(b + 24);
    if (q <= 32u || q + 1024u > len || mp_at(f, fd, off + q) || mp_get(f, fd, b, 8) ||
        mp_be32(b) != len - q || memcmp(b + 4, "moov", 4)) return -1;
    unsigned nikon = 0, w = 0, h = 0;
    q += 8u;
    for (unsigned j = 0; j < 48u && q + 16u <= len; j++) {
        if (mp_at(f, fd, off + q) || mp_get(f, fd, b, 16)) return -1;
        unsigned n = mp_be32(b);
        if (n < 8u || n > len - q) return -1;
        if (mp_be32(b + 4) == 0x7472616bu && !w) {
            unsigned tk = mp_be32(b + 8);
            if (tk < 92u || tk > n - 8u || mp_be32(b + 12) != 0x746b6864u ||
                mp_at(f, fd, off + q + tk) || mp_get(f, fd, b, 8)) return -1;
            w = mp_be32(b) >> 16;
            h = mp_be32(b + 4) >> 16;
        }
        if (mp_be32(b + 4) == 0x75647461u && n >= 4096u &&
            mp_be32(b + 12) == 0x4e434454u && mp_be32(b + 8) <= n - 8u) nikon = 1u;
        q += n;
    }
    if (q != len || !nikon || !w || !h || w > 1920u || h > 1088u ||
        mp_at(f, fd, off + len - 1024u) || mp_get(f, fd, b, 1024)) return -1;
    unsigned i = MP_FIND(b, 1024u, "com.apple.quicktime.content.identifier");
    if (i + 106u > 1024u || memcmp(b + i + 70u, id, 36)) return -1;
    for (i += 106u; i + 36u <= 1024u; i++) {
        if (mp_be32(b + i) == 0x656c7374u && mp_be32(b + i - 4) == 40u &&
            mp_be32(b + i + 4) == 0u && mp_be32(b + i + 8) == 2u &&
            mp_be32(b + i + 16) == 0xffffffffu) {
            *ts = mp_be32(b + i + 12);
            return (*ts > 60000000u ||
                    MP_FIND(b + i, 1024u - i, "com.apple.quicktime.still-image-time") == 1024u - i)
                   ? -1 : 0;
        }
    }
    return -1;
}

static MP_PACK_A_SEC int mp_compare_data(const Ops *f, int fd, int in, U len, B *b, size_t cap) {
    size_t half = (cap >> 1) & ~(size_t)63u;
    while (len) {
        size_t n = len < half ? (size_t)len : half;
        if (mp_stopped(f)) return -2;
        if (mp_get(f, in, b, n) || mp_get(f, fd, b + half, n) || memcmp(b, b + half, n)) return -1;
        len -= n;
        if (f->yield) f->yield(f->opaque);
    }
    return 0;
}

static MP_PACK_A_SEC int mp_verify_tail(const Ops *f, int fd, int in, U offset,
                                      U base, U len, B *b, size_t cap,
                                      const char id[36], unsigned ts) {
    U z = 0;
    unsigned stamp = 0;
    if (f->file_size(f->opaque, fd, &z) || z != base + len ||
        mp_check_mov_slice(f, fd, b, id, base, len, &stamp) || ts != stamp ||
        mp_at(f, fd, base - 2u) || mp_get(f, fd, b, 2) || b[0] != 255u || b[1] != 217u ||
        mp_at(f, in, offset)) return -1;
    return mp_compare_data(f, fd, in, len, b, cap);
}

MP_PACK_A_SEC int mp_pack_from_tail(const Ops *f, const char *src, U len,
                                  const char *mov_src, U mov_tail_bytes,
                                  const char *dst, const char id[36],
                                  B *b, size_t cap, unsigned *rm) {
    if (rm) *rm = 0;
    if (!f || !src || !mov_src || !dst || !id || !f->open_read || !f->create_exclusive ||
        !f->seek || !f->read || !f->write || !f->close || !f->remove_owned || !f->file_size) return -1;
    if (cap < 262144u || !b || ((uintptr_t)b & 7u) || len < 131072u || len > 0x20000000u) return -1;
    int in = -1, out = -1, video = -1, rc = -1, own = 0;
    U m = 0, total = 0, off = 0, s = 0;
    unsigned ts = 0;
    if (mp_stopped(f)) return -2;
    if (f->open_read(f->opaque, mov_src, &video) || f->file_size(f->opaque, video, &total) ||
        total < mov_tail_bytes) goto done;
    m = mov_tail_bytes ? mov_tail_bytes : total;
    off = total - m;
    if (mp_check_mov_slice(f, video, b, id, off, m, &ts) || mp_at(f, video, off)) goto done;
    if (f->open_read(f->opaque, src, &in) || f->file_size(f->opaque, in, &s) || s != len ||
        mp_at(f, in, len - 2u) || mp_get(f, in, b, 2) || b[0] != 255u || b[1] != 217u ||
        mp_at(f, in, 0) || mp_get(f, in, b, 131072u) ||
        mp_patch_xmp(b, 131072u, (unsigned)len, (unsigned)m, ts)) goto done;
    /* Last 1 KiB of the 128 KiB window was scratch; stream from 130048 onward. */
    if (mp_stopped(f)) { rc = -2; goto done; }
    if (mp_at(f, in, 130048u) || f->create_exclusive(f->opaque, dst, &out)) goto done;
    own = 1;
    if (mp_put(f, out, b, 130048u)) goto done;
    rc = mp_pump(f, in, out, b, cap, (size_t)(len - 130048u));
    if (rc) goto done;
    rc = mp_pump(f, video, out, b, cap, (size_t)m);
    if (rc) goto done;
    rc = -1;
    if (mp_finish(f, &in) || mp_finish(f, &out) || f->open_read(f->opaque, dst, &out)) goto done;
    /* Byte-by-byte readback verification: modified header + full JPEG body + MOV tail. */
    if (f->open_read(f->opaque, src, &in) || mp_at(f, in, 0) || mp_at(f, out, 0) ||
        mp_get(f, in, b, 131072u) || mp_patch_xmp(b, 131072u, (unsigned)len, (unsigned)m, ts) ||
        mp_get(f, out, b + 131072u, 130048u) || memcmp(b, b + 131072u, 130048u) ||
        mp_at(f, in, 130048u)) goto done;
    rc = mp_compare_data(f, out, in, len - 130048u, b, cap);
    if (rc) goto done;
    if (mp_finish(f, &in)) { rc = -1; goto done; }
    rc = mp_verify_tail(f, out, video, off, len, m, b, cap, id, ts);
    if (!rc && mp_stopped(f)) rc = -2;
done:
    if (mp_finish(f, &video)) rc = -1;
    if (mp_finish(f, &in)) rc = -1;
    if (mp_finish(f, &out)) rc = -1;
    if (rc && own && f->remove_owned(f->opaque, dst) && rm) *rm = 1u;
    return rc;
}

MP_PACK_A_SEC int mp_pack_keep_sources(const Ops *f, const char *jpg, U jpg_bytes,
                                     const char *mov, const char *new_jpg, const char uuid[36],
                                     B *io, size_t cap, unsigned *cleanup_failed) {
    return mp_pack_from_tail(f, jpg, jpg_bytes, mov, 0u, new_jpg, uuid, io, cap, cleanup_failed);
}

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST)
/* Offloaded from pb-fix37 into Stage 1 (.af_r113 / .face_ux_p0) to preserve .pb headroom. */
#define MP_PB_PROBE_SEC __attribute__((section(".af_r113.r116.mp"), noinline, minsize))
#define MP_PB_IO_SEC    __attribute__((section(".face_ux_p0"), noinline, minsize))
#define MP_PB_FN(a, t) ((t)(uintptr_t)(a))

typedef struct {
    uint32_t key;
    uint32_t epoch;
    uint32_t base;
    uint32_t len;
    uint32_t pos;
} MpPbHandle;

MP_PB_IO_SEC int32_t z8_mp_pb_open_tail(void *handles_void, const volatile uint32_t *media_epoch,
                                        uint32_t base, uint32_t len, const char *nb_to, uint32_t b) {
    MpPbHandle *handles = (MpPbHandle *)handles_void;
    uint32_t epoch = __atomic_load_n(media_epoch, __ATOMIC_ACQUIRE);
    int32_t fd = MP_PB_FN(0x402dd4f8, int32_t(*)(const char *, uint32_t, uint32_t))(nb_to, 0u, b);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) return fd;
    U end = 0u, pos = 0u;
    if (MP_PB_FN(0x402dd8e8, uint32_t(*)(int32_t, int64_t, uint32_t, U *))(fd, 0, 2u, &end) &&
        end == (U)base + len &&
        MP_PB_FN(0x402dd8e8, uint32_t(*)(int32_t, int64_t, uint32_t, U *))(fd, (int64_t)base, 0u, &pos) &&
        pos == (U)base && epoch == __atomic_load_n(media_epoch, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < 8; i++) {
            if (!__atomic_load_n(&handles[i].key, __ATOMIC_ACQUIRE)) {
                handles[i].base = base;
                handles[i].len = len;
                handles[i].pos = 0u;
                handles[i].epoch = epoch;
                __atomic_store_n(&handles[i].key, (uint32_t)fd + 1u, __ATOMIC_RELEASE);
                return fd;
            }
        }
    }
    MP_PB_FN(0x402dd558, uint32_t(*)(int32_t))(fd);
    return -1;
}

MP_PB_IO_SEC uint32_t z8_mp_pb_read(void *handle_void, const volatile uint32_t *media_epoch,
                                    int32_t fd, void *p, uint32_t n, uint32_t *got) {
    MpPbHandle *h = (MpPbHandle *)handle_void;
    uint32_t done = 0u;
    if (got) *got = 0u;
    uint32_t ep = h->epoch, pos = h->pos, len = h->len;
    if (ep != __atomic_load_n(media_epoch, __ATOMIC_ACQUIRE) || pos > len) return (uint32_t)-1;
    if (n > len - pos) n = len - pos;
    if (!n) return 0u;
    uint32_t rc = MP_PB_FN(0x402dd6c8, uint32_t(*)(int32_t, void *, uint32_t, uint32_t *))(fd, p, n, &done);
    if (rc || done > n) {
        h->pos = 0xffffffffu;
        return rc ? rc : (uint32_t)-1;
    }
    h->pos = pos + done;
    if (got) *got = done;
    return 0u;
}

MP_PB_IO_SEC uint32_t z8_mp_pb_seek(void *handle_void, const volatile uint32_t *media_epoch,
                                    int32_t fd, int64_t d, uint32_t origin, void *out, int narrow) {
    MpPbHandle *h = (MpPbHandle *)handle_void;
    uint32_t ep = h->epoch, cur = h->pos, len = h->len, base = h->base;
    if (ep != __atomic_load_n(media_epoch, __ATOMIC_ACQUIRE) || origin > 2u || cur > len) return 0u;
    int64_t start = (origin == 2u) ? (int64_t)len : (origin == 1u) ? (int64_t)cur : 0;
    if (d < -start || d > (int64_t)len - start) return 0u;
    U pos = 0u, want = (U)base + (U)(start + d);
    if (!MP_PB_FN(0x402dd8e8, uint32_t(*)(int32_t, int64_t, uint32_t, U *))(fd, (int64_t)want, 0u, &pos) ||
        pos != want) {
        h->pos = 0xffffffffu;
        return 0u;
    }
    uint32_t next = (uint32_t)(start + d);
    h->pos = next;
    if (out) {
        if (narrow) { *(uint32_t *)out = next; }
        else { U v = next; memcpy(out, &v, sizeof(v)); }
    }
    return 1u;
}

static int mp_pb_good(int32_t fd) { return fd >= 0 && (uint32_t)fd != 0x7fff0000u; }
static uint32_t mp_pb_le16(const B *p) { return (uint32_t)p[1] << 8 | p[0]; }
static int mp_pb_readat(int32_t fd, U pos, void *p, uint32_t n) {
    U out = 0u;
    uint32_t done = 0u;
    return MP_PB_FN(0x402dd8e8, uint32_t(*)(int32_t, int64_t, uint32_t, U *))(fd, (int64_t)pos, 0u, &out) &&
           out == pos &&
           !MP_PB_FN(0x402dd6c8, uint32_t(*)(int32_t, void *, uint32_t, uint32_t *))(fd, p, n, &done) &&
           done == n;
}
static const B *mp_pb_find_after(const B *p, uint32_t n, const char *s, uint32_t k) {
    for (uint32_t i = 0u; i + k <= n; i++) {
        if (p[i] == (B)s[0] && !memcmp(p + i, s, k)) return p + i + k;
    }
    return 0;
}
#define MP_PB_FIND(b, n, t) mp_pb_find_after((b), (n), (t), (uint32_t)(sizeof(t) - 1u))
static const B *mp_pb_tag(const B *t, uint32_t off, uint32_t id) {
    if (off < 8u || off > 1500u) return 0;
    uint32_t count = mp_pb_le16(t + off);
    off += 2u;
    if (count > (1524u - off) / 12u) return 0;
    for (uint32_t j = 0u; j < count; j++, off += 12u) {
        if (mp_pb_le16(t + off) == id) return t + off;
    }
    return 0;
}
static MP_PB_PROBE_SEC int mp_pb_capture_dt(int32_t fd, B *b, B out[21]) {
    if (!mp_pb_readat(fd, 0u, b, 1536u) || memcmp(b, "\xff\xd8\xff\xe1", 4) ||
        memcmp(b + 6, "Exif\0\0II*\0", 10)) return 0;
    const B *t = b + 12u;
    const B *v = mp_pb_tag(t, mp_le32(t + 4u), 0x8769u);
    if (!v || mp_pb_le16(v + 2u) != 4u || mp_le32(v + 4u) != 1u) return 0;
    uint32_t a = mp_le32(v + 8u);
    const B *d = mp_pb_tag(t, a, 0x9003u), *s = mp_pb_tag(t, a, 0x9291u);
    if (!d || !s || mp_pb_le16(d + 2u) != 2u || mp_pb_le16(s + 2u) != 2u ||
        mp_le32(d + 4u) != 20u || mp_le32(d + 8u) > 1504u || mp_le32(s + 4u) != 3u) return 0;
    d = t + mp_le32(d + 8u);
    s += 8u;
    if (d[19] || s[2] || s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') return 0;
    for (uint32_t i = 0u; i < 19u; i++) {
        int c = (i == 10u) ? ' ' : (i == 4u || i == 7u || i == 13u || i == 16u) ? ':' : 0;
        if (c ? (d[i] != c) : (d[i] < '0' || d[i] > '9')) return 0;
    }
    memcpy(out, d, 19u);
    memcpy(out + 19u, s, 2u);
    return 1;
}
MP_PB_PROBE_SEC int z8_mp_pb_probe_clip(int32_t fd, const char *native_path,
                                        const char uuid[36], uint32_t out_clip[4], int changed) {
    B b[1536], t1[21], t2[21];
    U z = 0u;
    if (!MP_PB_FN(0x402dd8e8, uint32_t(*)(int32_t, int64_t, uint32_t, U *))(fd, 0, 2u, &z) ||
        z < 70000u || z > 0x30000000u || !mp_pb_readat(fd, 0u, b, 12u) ||
        memcmp(b, "\xff\xd8\xff\xe1", 4)) return 0;
    uint32_t a = 4u + (uint32_t)b[4] * 256u + b[5];
    if (!mp_pb_readat(fd, a, b, sizeof(b)) || memcmp(b, "\xff\xe1", 2) ||
        memcmp(b + 4, "http://ns.adobe.com/xap/1.0/\0", 29) ||
        !MP_PB_FIND(b, sizeof(b), "GCamera:MotionPhoto=\"1\"")) return 0;
    const B *p = MP_PB_FIND(b, sizeof(b), "Item:Mime=\"video/quicktime\" Item:Semantic=\"MotionPhoto\" Item:Length=\"");
    if (!p || p > b + sizeof(b) - 12u) return -1;
    uint32_t len = 0u;
    while (*p >= '0' && *p <= '9' && len <= 0x10000000u) len = len * 10u + (uint32_t)(*p++ - '0');
    if (*p != '\"' || len < 2048u || len > 0x10000000u || (U)len + a + 700u > z) return -1;
    uint32_t base = (uint32_t)(z - len);
    if (!mp_pb_readat(fd, (U)base - 2u, b, 34u) || memcmp(b, "\xff\xd9", 2) ||
        mp_be32(b + 2) != 24u || memcmp(b + 6, "ftypqt  ", 8) || memcmp(b + 30, "mdat", 4)) return -1;
    U q = 24ull + mp_be32(b + 26);
    if (q <= 32u || q + 1024u > len || !mp_pb_readat(fd, (U)base + q, b, 8u) ||
        mp_be32(b) != len - q || memcmp(b + 4, "moov", 4) || !mp_pb_readat(fd, z - 1024u, b, 1024u)) return -1;
    p = MP_PB_FIND(b, 1024u, "com.apple.quicktime.content.identifier");
    if (!p || p > b + 1024u - 68u || memcmp(p + 32, uuid, 36) ||
        !MP_PB_FIND(b, 1024u, "com.apple.quicktime.still-image-time")) return -1;
    uint32_t w = 0u, h = 0u, nikon = 0u;
    q += 8u;
    for (uint32_t i = 0u; i < 48u && q + 16u <= len; i++) {
        if (!mp_pb_readat(fd, (U)base + q, b, 16u)) return -1;
        uint32_t n = mp_be32(b), k = mp_be32(b + 4);
        if (n < 8u || n > len - q) return -1;
        if (k == 0x7472616bu && !w) {
            uint32_t tk = mp_be32(b + 8);
            if (tk < 92u || tk > n - 8u || mp_be32(b + 12) != 0x746b6864u ||
                !mp_pb_readat(fd, (U)base + q + tk, b, 8u)) return -1;
            w = mp_be32(b) >> 16;
            h = mp_be32(b + 4) >> 16;
        }
        if (k == 0x75647461u && n >= 4096u && mp_be32(b + 12) == 0x4e434454u && mp_be32(b + 8) <= n - 8u) nikon = 1u;
        q += n;
    }
    if (q != len || !w || !h || w > 1920u || h > 1088u || !nikon) return -1;
    if (changed) {
        if (memcmp(native_path + 25, ".JPG", 5) || !mp_pb_capture_dt(fd, b, t1)) return -1;
        int32_t orig = MP_PB_FN(0x402dd4f8, int32_t(*)(const char *, uint32_t, uint32_t))(native_path, 0u, 0x20u);
        if (!mp_pb_good(orig)) return -1;
        int ok = mp_pb_capture_dt(orig, b, t2);
        if (MP_PB_FN(0x402dd558, uint32_t(*)(int32_t))(orig) || !ok || memcmp(t1, t2, 21)) return -1;
    }
    out_clip[0] = base;
    out_clip[1] = len;
    out_clip[2] = w;
    out_clip[3] = h;
    return 1;
}
#endif
