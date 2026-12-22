/* SPDX-License-Identifier: GPL-3.0-only */
/* Host ASan+UBSan tests for Android Motion Photo (MP02):
 *  1. LIVE-Z8.0/.1 byte-40 format persistence (Apple / Android / Dual + legacy compat)
 *  2. mp_pack_keep_sources & mp_pack_from_tail (XMP padding, MPF invariants, readback, errors)
 *  3. live_pair_copy_jpg_buf & live_write_twin_io across Apple / Android single-file / Dual modes */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext_menu.h"
#include "live_transaction.h"
#include "mp_pack.h"

extern void live_mp_set_host_format(unsigned fmt);

/* Unused video encoder stubs so host test doesn't pull in minih264e.h */
int live_encoder_init(live_encoder *e, void *p, void *s, unsigned w, unsigned h) {
    (void)e; (void)p; (void)s; (void)w; (void)h; return -1;
}
int live_encoder_frame(live_encoder *e, const uint8_t *i420, const uint8_t **au, size_t *n) {
    (void)e; (void)i420; (void)au; (void)n; return -1;
}
int live_encoder_codec(void) { return 0; }

/* ---------- Minimal in-memory VFS for live_file_ops ---------- */
#define VFS_MAX_FILES 32
#define VFS_MAX_FDS   16

typedef struct {
    int used;
    char path[128];
    uint8_t *data;
    size_t len;
    size_t cap;
} VfsFile;

typedef struct {
    int open;
    int file_idx;
    uint64_t pos;
} VfsFd;

typedef struct {
    VfsFile files[VFS_MAX_FILES];
    VfsFd fds[VFS_MAX_FDS];
    int cancel_after_writes;
    int write_calls;
    const char *fail_remove_path;
} Vfs;

static int vfs_find(Vfs *v, const char *p) {
    for (int i = 0; i < VFS_MAX_FILES; ++i)
        if (v->files[i].used && strcmp(v->files[i].path, p) == 0) return i;
    return -1;
}

static void vfs_reset(Vfs *v) {
    for (int i = 0; i < VFS_MAX_FILES; ++i) free(v->files[i].data);
    memset(v, 0, sizeof(*v));
    v->cancel_after_writes = -1;
}

static void vfs_put(Vfs *v, const char *path, const uint8_t *data, size_t len) {
    int idx = vfs_find(v, path);
    if (idx < 0) {
        for (int i = 0; i < VFS_MAX_FILES; ++i)
            if (!v->files[i].used) { idx = i; break; }
    }
    assert(idx >= 0);
    free(v->files[idx].data);
    v->files[idx].used = 1;
    strncpy(v->files[idx].path, path, sizeof(v->files[idx].path) - 1);
    v->files[idx].path[sizeof(v->files[idx].path) - 1] = 0;
    v->files[idx].data = malloc(len ? len : 1);
    assert(v->files[idx].data);
    if (len) memcpy(v->files[idx].data, data, len);
    v->files[idx].len = len;
    v->files[idx].cap = len ? len : 1;
}

static int vfs_open_read(void *op, const char *p, int *fd_out) {
    Vfs *v = op;
    int idx = vfs_find(v, p);
    if (idx < 0) return -1;
    for (int i = 0; i < VFS_MAX_FDS; ++i) {
        if (!v->fds[i].open) {
            v->fds[i].open = 1;
            v->fds[i].file_idx = idx;
            v->fds[i].pos = 0;
            *fd_out = i;
            return 0;
        }
    }
    return -1;
}

static int vfs_create_excl(void *op, const char *p, int *fd_out) {
    Vfs *v = op;
    if (vfs_find(v, p) >= 0) return -1;
    int idx = -1;
    for (int i = 0; i < VFS_MAX_FILES; ++i)
        if (!v->files[i].used) { idx = i; break; }
    if (idx < 0) return -1;
    for (int i = 0; i < VFS_MAX_FDS; ++i) {
        if (!v->fds[i].open) {
            v->files[idx].used = 1;
            strncpy(v->files[idx].path, p, sizeof(v->files[idx].path) - 1);
            v->files[idx].path[sizeof(v->files[idx].path) - 1] = 0;
            v->files[idx].data = NULL;
            v->files[idx].len = 0;
            v->files[idx].cap = 0;
            v->fds[i].open = 1;
            v->fds[i].file_idx = idx;
            v->fds[i].pos = 0;
            *fd_out = i;
            return 0;
        }
    }
    return -1;
}

static int vfs_seek(void *op, int fd, uint64_t pos, uint64_t *actual) {
    Vfs *v = op;
    if (fd < 0 || fd >= VFS_MAX_FDS || !v->fds[fd].open) return -1;
    v->fds[fd].pos = pos;
    if (actual) *actual = pos;
    return 0;
}

static int vfs_read(void *op, int fd, void *buf, size_t n, size_t *got) {
    Vfs *v = op;
    if (fd < 0 || fd >= VFS_MAX_FDS || !v->fds[fd].open) return -1;
    VfsFile *f = &v->files[v->fds[fd].file_idx];
    if (v->fds[fd].pos > f->len) return -1;
    size_t avail = f->len - (size_t)v->fds[fd].pos;
    size_t k = n < avail ? n : avail;
    if (k) memcpy(buf, f->data + v->fds[fd].pos, k);
    v->fds[fd].pos += k;
    *got = k;
    return 0;
}

static int vfs_write(void *op, int fd, const void *buf, size_t n, size_t *got) {
    Vfs *v = op;
    if (fd < 0 || fd >= VFS_MAX_FDS || !v->fds[fd].open) return -1;
    v->write_calls++;
    VfsFile *f = &v->files[v->fds[fd].file_idx];
    size_t end = (size_t)v->fds[fd].pos + n;
    if (end > f->cap) {
        size_t ncap = f->cap ? f->cap : 4096;
        while (ncap < end) ncap *= 2;
        uint8_t *nd = realloc(f->data, ncap);
        assert(nd);
        if (ncap > f->cap) memset(nd + f->cap, 0, ncap - f->cap);
        f->data = nd;
        f->cap = ncap;
    }
    if (n) memcpy(f->data + v->fds[fd].pos, buf, n);
    v->fds[fd].pos += n;
    if (end > f->len) f->len = end;
    *got = n;
    return 0;
}

static int vfs_close(void *op, int fd) {
    Vfs *v = op;
    if (fd < 0 || fd >= VFS_MAX_FDS || !v->fds[fd].open) return -1;
    v->fds[fd].open = 0;
    return 0;
}

static int vfs_remove(void *op, const char *p) {
    Vfs *v = op;
    if (v->fail_remove_path && strcmp(v->fail_remove_path, p) == 0) return -1;
    int idx = vfs_find(v, p);
    if (idx < 0) return -1;
    free(v->files[idx].data);
    memset(&v->files[idx], 0, sizeof(v->files[idx]));
    return 0;
}

static int vfs_cancelled(void *op) {
    Vfs *v = op;
    return (v->cancel_after_writes >= 0 && v->write_calls >= v->cancel_after_writes);
}

static int vfs_ensure_dir(void *op, const char *p) { (void)op; (void)p; return 0; }

static int vfs_file_size(void *op, int fd, uint64_t *sz) {
    Vfs *v = op;
    if (fd < 0 || fd >= VFS_MAX_FDS || !v->fds[fd].open) return -1;
    *sz = v->files[v->fds[fd].file_idx].len;
    return 0;
}

static live_file_ops vfs_ops(Vfs *v) {
    live_file_ops o = {0};
    o.opaque = v;
    o.open_read = vfs_open_read;
    o.create_exclusive = vfs_create_excl;
    o.seek = vfs_seek;
    o.read = vfs_read;
    o.write = vfs_write;
    o.close = vfs_close;
    o.remove_owned = vfs_remove;
    o.cancelled = vfs_cancelled;
    o.ensure_dir = vfs_ensure_dir;
    o.file_size = vfs_file_size;
    return o;
}

/* ---------- Synthetic Nikon Z8 JPEG & R32 MOV builders ---------- */
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

/* Build a valid 160 KiB Nikon-style JPEG with real Exif/ExifIFD/MakerNote (so Apple live_jpeg_pair_prefix succeeds!)
 * + APP1(XMP w/ optional 2048 B space pad) + APP2(MPF 3 entries) + scan + 2 previews + EOI */
static uint8_t *build_synthetic_nikon_jpg_ex(size_t *out_len, int with_xmp_pad) {
    const size_t total = 163840;
    uint8_t *b = calloc(1, total);
    assert(b);
    size_t pos = 0;

    /* SOI */
    b[pos++] = 0xFF; b[pos++] = 0xD8;

    /* APP1 Exif (length 512 bytes payload + 2 = 514) with valid IFD0 -> ExifIFD(0x8769) -> MakerNote(0x927C) -> 0x0011/0x0000 */
    b[pos++] = 0xFF; b[pos++] = 0xE1;
    put_be16(b + pos, 514); pos += 2;
    size_t exif_start = pos;
    memcpy(b + pos, "Exif\0\0", 6);
    uint8_t *t = b + pos + 6; /* TIFF header base */
    memcpy(t, "II*\0", 4);
    put_le32(t + 4, 8); /* IFD0 at t + 8 */
    /* IFD0: 1 entry -> 0x8769 ExifIFD pointer = 30 */
    put_le16(t + 8, 1);
    put_le16(t + 10, 0x8769); put_le16(t + 12, 4); put_le32(t + 14, 1); put_le32(t + 18, 30);
    put_le32(t + 22, 0);
    /* ExifIFD at t + 30: 1 entry -> 0x927C MakerNote (type 7, count 200, off 60) */
    put_le16(t + 30, 1);
    put_le16(t + 32, 0x927C); put_le16(t + 34, 7); put_le32(t + 36, 200); put_le32(t + 40, 60);
    put_le32(t + 44, 0);
    /* MakerNote at t + 60: "Nikon\0\x02\x10\0\0" + inner TIFF "II*\0" + off 8 */
    uint8_t *mn = t + 60;
    memcpy(mn, "Nikon\0\x02\x10\0\0", 10);
    uint8_t *mt = mn + 10; /* MakerNote TIFF base */
    memcpy(mt, "II*\0", 4);
    put_le32(mt + 4, 8);
    /* MakerNote IFD at mt + 8: 2 entries -> 0x0001 (version) + 0x009B (unused/overwritable slot) or 0x0000 */
    /* Note: live_jpeg_pair_prefix replaces MakerNote with Apple 17-tag bplist inside the 200-byte MakerNote buffer! */
    put_le16(mt + 8, 1);
    put_le16(mt + 10, 0x0001); put_le16(mt + 12, 7); put_le32(mt + 14, 4); memcpy(mt + 18, "0211", 4);
    put_le32(mt + 22, 0);
    pos = exif_start + 512;

    /* APP1 XMP (length 2500 bytes total segment) */
    b[pos++] = 0xFF; b[pos++] = 0xE1;
    const uint16_t xmp_len = 2500;
    put_be16(b + pos, xmp_len); pos += 2;
    size_t xmp_start = pos;
    memcpy(b + pos, "http://ns.adobe.com/xap/1.0/\0", 29); pos += 29;
    const char *xmp_head = "<?xpacket begin=\"\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>"
                           "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
                           "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                           "<rdf:Description rdf:about=\"\" xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" xmp:CreatorTool=\"NIKON Z 8\"/>"
                           "</rdf:RDF></x:xmpmeta>";
    size_t xhlen = strlen(xmp_head);
    memcpy(b + pos, xmp_head, xhlen); pos += xhlen;
    const char *xmp_tail = "<?xpacket end=\"w\"?>";
    size_t xtlen = strlen(xmp_tail);
    size_t pad_end = xmp_start + xmp_len - 2 - xtlen;
    assert(pad_end > pos + 1024);
    memset(b + pos, with_xmp_pad ? ' ' : 'X', pad_end - pos);
    memcpy(b + pad_end, xmp_tail, xtlen);
    pos = xmp_start + xmp_len - 2;

    /* APP2 MPF (104 bytes payload + 2 = 106) */
    b[pos++] = 0xFF; b[pos++] = 0xE2;
    put_be16(b + pos, 106); pos += 2;
    uint8_t *v = b + pos; /* v is at "MPF\0II*\0" */
    memcpy(v, "MPF\0II*\0", 8);
    put_le32(v + 34, 3);  /* 3 MP entries */
    put_le32(v + 46, 50); /* entry table offset */
    uint32_t mpf_base = (uint32_t)(v + 4 - b);
    uint32_t primary_end = 140000;
    uint32_t prev1_off = 140000 - mpf_base;
    uint32_t prev1_sz  = 10000;
    uint32_t prev2_off = prev1_off + prev1_sz;
    uint32_t prev2_sz  = (uint32_t)(total - mpf_base - prev2_off);
    put_le32(v + 58, primary_end);
    put_le32(v + 74, prev1_sz);
    put_le32(v + 78, prev1_off);
    put_le32(v + 90, prev2_sz);
    put_le32(v + 94, prev2_off);
    pos += 104;

    /* Fill body with deterministic pattern and end with EOI */
    for (size_t i = pos; i < total - 2; ++i) b[i] = (uint8_t)((i * 37u) & 0xFFu);
    b[total - 2] = 0xFF; b[total - 1] = 0xD9;
    *out_len = total;
    return b;
}

static uint8_t *build_synthetic_nikon_jpg(size_t *out_len) {
    return build_synthetic_nikon_jpg_ex(out_len, 1);
}

/* Build a valid R32 QuickTime MOV matching mp_check_mov_slice requirements */
static uint8_t *build_synthetic_r32_mov(const char uuid[36], uint32_t ts_us, size_t *out_len) {
    const uint32_t ftyp_sz = 24;
    const uint32_t mdat_sz = 2048;
    const uint32_t trak_sz = 128; /* 8 + 120 (tkhd = 100 bytes) */
    const uint32_t udta_sz = 4096;
    const uint32_t meta_sz = 1024;
    const uint32_t moov_sz = 8 + trak_sz + udta_sz + meta_sz;
    const size_t total = ftyp_sz + mdat_sz + moov_sz;
    uint8_t *b = calloc(1, total);
    assert(b);

    /* ftyp */
    put_be32(b + 0, ftyp_sz);
    memcpy(b + 4, "ftypqt  ", 8);

    /* mdat */
    put_be32(b + 24, mdat_sz);
    memcpy(b + 28, "mdat", 4);
    for (uint32_t i = 32; i < ftyp_sz + mdat_sz; ++i) b[i] = (uint8_t)(i ^ 0xA5u);

    /* moov */
    size_t q = ftyp_sz + mdat_sz;
    put_be32(b + q, moov_sz);
    memcpy(b + q + 4, "moov", 4);
    q += 8;

    /* trak with tkhd (size=100, w=1024, h=680 at q+tk) */
    put_be32(b + q, trak_sz);
    memcpy(b + q + 4, "trak", 4);
    put_be32(b + q + 8, 100); /* tk = 100 */
    memcpy(b + q + 12, "tkhd", 4);
    put_be32(b + q + 100, 1024u << 16);
    put_be32(b + q + 104, 680u << 16);
    q += trak_sz;

    /* udta with NCDT */
    put_be32(b + q, udta_sz);
    memcpy(b + q + 4, "udta", 4);
    put_be32(b + q + 8, udta_sz - 8);
    memcpy(b + q + 12, "NCDT", 4);
    q += udta_sz;

    /* trailing 1024-byte meta atom containing content.identifier, elst, still-image-time */
    put_be32(b + q, meta_sz);
    memcpy(b + q + 4, "meta", 4);
    uint8_t *m = b + q;
    size_t off = 64;
    memcpy(m + off, "com.apple.quicktime.content.identifier", 38);
    memcpy(m + off + 70, uuid, 36);
    size_t elst = off + 120;
    put_be32(m + elst - 4, 40);
    memcpy(m + elst, "elst", 4);
    put_be32(m + elst + 4, 0);
    put_be32(m + elst + 8, 2);
    put_be32(m + elst + 12, ts_us);
    put_be32(m + elst + 16, 0xFFFFFFFFu);
    memcpy(m + elst + 48, "com.apple.quicktime.still-image-time", 36);

    *out_len = total;
    return b;
}

static void test_cfg_persistence(void) {
    uint8_t buf[EXT_LP_CFG_BYTES];
    uint64_t g = 0;
    uint32_t r = 0, m = 0, k = 0, st = 0, fmt = 99;

    for (uint32_t f = 0; f < EXT_LP_FMT_COUNT; ++f) {
        ext_lp_cfg_encode_v2(buf, 42u + f, 1u, 1u, 2u, 2u, f);
        assert(buf[40] == f);
        assert(buf[41] == 0 && buf[42] == 0 && buf[43] == 0);
        assert(ext_lp_cfg_decode_v2(buf, sizeof(buf), &g, &r, &m, &k, &st, &fmt));
        assert(g == 42u + f && r == 1u && m == 1u && k == 2u && st == 2u && fmt == f);
        /* Legacy decode_ex must still accept the v2 record cleanly */
        assert(ext_lp_cfg_decode_ex(buf, sizeof(buf), &g, &r, &m, &k, &st));
    }

    /* Out-of-range format clamps to 0 (Apple) */
    ext_lp_cfg_encode_v2(buf, 99u, 1u, 0u, 1u, 0u, 7u);
    assert(buf[40] == EXT_LP_FMT_APPLE);

    /* Bitflip invalidates CRC */
    buf[40] ^= 1u;
    assert(!ext_lp_cfg_decode_v2(buf, sizeof(buf), &g, &r, &m, &k, &st, &fmt));
    printf("PASS [1] LIVE-Z8.0/.1 byte-40 format persistence & legacy compatibility\n");
}

static void test_mp_pack_core(void) {
    const char *uuid = "12345678-1234-4321-8765-abcdef012345";
    const uint32_t ts_us = 1500000u;
    size_t jpg_len = 0, mov_len = 0;
    uint8_t *jpg = build_synthetic_nikon_jpg(&jpg_len);
    uint8_t *mov = build_synthetic_r32_mov(uuid, ts_us, &mov_len);

    Vfs v = {0};
    vfs_reset(&v);
    vfs_put(&v, "A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg, jpg_len);
    vfs_put(&v, "A:\\LIVE\\100NCZ_8\\DSC_0001.MOV", mov, mov_len);
    live_file_ops ops = vfs_ops(&v);

    _Alignas(8) static uint8_t io[524288];
    unsigned rm_fail = 99;
    int rc = mp_pack_keep_sources(&ops, "A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg_len,
                                  "A:\\LIVE\\100NCZ_8\\DSC_0001.MOV",
                                  "A:\\LIVE\\100NCZ_8\\DSC_0001.JPG",
                                  uuid, io, sizeof(io), &rm_fail);
    assert(rc == 0 && rm_fail == 0);

    int out_idx = vfs_find(&v, "A:\\LIVE\\100NCZ_8\\DSC_0001.JPG");
    assert(out_idx >= 0);
    VfsFile *out = &v.files[out_idx];
    assert(out->len == jpg_len + mov_len);
    /* Tail must be byte-for-byte identical to MOV */
    assert(memcmp(out->data + jpg_len, mov, mov_len) == 0);
    /* Primary/preview body after XMP must be untouched */
    assert(memcmp(out->data + 130048, jpg + 130048, jpg_len - 130048) == 0);
    /* XMP XML payload starts at 2 (SOI) + 516 (Exif APP1) + 4 (XMP APP1 hdr) + 29 (namespace+NUL) = 551 */
    assert(strstr((const char *)(out->data + 551), "GCamera:MotionPhoto=\"1\"") != NULL);
    assert(strstr((const char *)(out->data + 551), "GCamera:MotionPhotoPresentationTimestampUs=\"1500000\"") != NULL);
    /* Sources must remain untouched */
    assert(vfs_find(&v, "A:\\LIVE\\100NCZ_8\\DSC_0001.MOV") >= 0);

    /* Reject wrong UUID */
    const char *bad_uuid = "00000000-0000-4000-8000-000000000000";
    assert(mp_pack_keep_sources(&ops, "A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg_len,
                                "A:\\LIVE\\100NCZ_8\\DSC_0001.MOV",
                                "A:\\LIVE\\100NCZ_8\\DSC_0002.JPG",
                                bad_uuid, io, sizeof(io), &rm_fail) == -1);
    assert(vfs_find(&v, "A:\\LIVE\\100NCZ_8\\DSC_0002.JPG") < 0);

    /* Reject buffer < 256 KiB */
    assert(mp_pack_keep_sources(&ops, "A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg_len,
                                "A:\\LIVE\\100NCZ_8\\DSC_0001.MOV",
                                "A:\\LIVE\\100NCZ_8\\DSC_0003.JPG",
                                uuid, io, 131072, &rm_fail) == -1);

    /* Cancel mid-write cleans up partial output */
    v.write_calls = 0;
    v.cancel_after_writes = 1;
    assert(mp_pack_keep_sources(&ops, "A:\\DCIM\\100NCZ_8\\DSC_0001.JPG", jpg_len,
                                "A:\\LIVE\\100NCZ_8\\DSC_0001.MOV",
                                "A:\\LIVE\\100NCZ_8\\DSC_0004.JPG",
                                uuid, io, sizeof(io), &rm_fail) == -2);
    assert(vfs_find(&v, "A:\\LIVE\\100NCZ_8\\DSC_0004.JPG") < 0);

    vfs_reset(&v);
    free(jpg);
    free(mov);
    printf("PASS [2] mp_pack_keep_sources XMP injection, MPF preservation, readback & cancel cleanup\n");
}

static void test_export_and_twin_modes(void) {
    const char *uuid = "abcdef01-2345-4678-9abc-def012345678";
    size_t jpg_len = 0, mov_len = 0;
    uint8_t *jpg = build_synthetic_nikon_jpg(&jpg_len);
    uint8_t *mov = build_synthetic_r32_mov(uuid, 1234567u, &mov_len);
    _Alignas(8) static uint8_t io[524288];
    live_transaction_workspace *w = calloc(1, sizeof(*w));
    assert(w);

    const char *src_a = "A:\\DCIM\\100NCZ_8\\DSC_0010.JPG";
    const char *dst_a = "A:\\LIVE\\100NCZ_8\\DSC_0010.JPG";
    const char *mov_a = "A:\\LIVE\\100NCZ_8\\DSC_0010.MOV";
    const char *man_a = "A:\\LIVEDATA\\100NCZ_8\\DSC_0010.MAN";
    const char *src_b = "B:\\DCIM\\100NCZ_8\\DSC_0010.JPG";
    const char *dst_b = "B:\\LIVE\\100NCZ_8\\DSC_0010.JPG";
    const char *mov_b = "B:\\LIVE\\100NCZ_8\\DSC_0010.MOV";
    const char *man_b = "B:\\LIVEDATA\\100NCZ_8\\DSC_0010.MAN";

    char man_txt[256];
    snprintf(man_txt, sizeof(man_txt),
             "version=1\nnative=%s\nsize=%zu\nuuid=%.36s\ngeneration=1\n",
             src_a, jpg_len, uuid);

    /* Mode 1: Android single-file + Twin-card extraction from baked primary JPG */
    Vfs v = {0};
    vfs_reset(&v);
    vfs_put(&v, src_a, jpg, jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    vfs_put(&v, src_b, jpg, jpg_len);
    live_file_ops ops = vfs_ops(&v);

    live_mp_set_host_format(EXT_LP_FMT_ANDROID);
    int rc = live_pair_copy_jpg_buf(&ops, src_a, jpg_len, dst_a, uuid, io, sizeof(io));
    assert(rc == 0);
    /* Primary: single JPG with embedded MOV, standalone MOV removed */
    int idx_a = vfs_find(&v, dst_a);
    assert(idx_a >= 0 && v.files[idx_a].len == jpg_len + mov_len);
    assert(vfs_find(&v, mov_a) < 0);

    /* Twin card: even if menu switched back to Apple while twin was queued,
     * primary_baked detection extracts MOV tail from dst_a and writes single-file dst_b + man_b! */
    live_mp_set_host_format(EXT_LP_FMT_APPLE);
    unsigned cleanup = 99;
    rc = live_write_twin_io(w, &ops, src_a, mov_len, src_b, jpg_len, uuid, 2u, io, sizeof(io), &cleanup);
    assert(rc == 0 && cleanup == 0);
    int idx_b = vfs_find(&v, dst_b);
    assert(idx_b >= 0 && v.files[idx_b].len == jpg_len + mov_len);
    assert(memcmp(v.files[idx_b].data + jpg_len, mov, mov_len) == 0);
    assert(vfs_find(&v, mov_b) < 0);
    assert(vfs_find(&v, man_b) >= 0);

    /* Mode 2: Dual output succeeds with both _MP.JPG and Apple JPG+MOV */
    vfs_reset(&v);
    vfs_put(&v, src_a, jpg, jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    live_mp_set_host_format(EXT_LP_FMT_DUAL);
    rc = live_pair_copy_jpg_buf(&ops, src_a, jpg_len, dst_a, uuid, io, sizeof(io));
    assert(rc == 0);
    int idx_mp = vfs_find(&v, "A:\\LIVE\\100NCZ_8\\DSC_0010_MP.JPG");
    assert(idx_mp >= 0 && v.files[idx_mp].len == jpg_len + mov_len);
    idx_a = vfs_find(&v, dst_a);
    assert(idx_a >= 0 && v.files[idx_a].len == jpg_len);
    assert(vfs_find(&v, mov_a) >= 0);

    /* Fallback tests: ANY non-cancel failure automatically rolls back to Apple Live Photo! */
    size_t bad_jpg_len = 0;
    uint8_t *bad_xmp_jpg = build_synthetic_nikon_jpg_ex(&bad_jpg_len, 0); /* no XMP space -> mp_pack fails */

    /* (a) Android mode: XMP padding full -> automatically falls back to Apple JPG + MOV */
    vfs_reset(&v);
    vfs_put(&v, src_a, bad_xmp_jpg, bad_jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    live_mp_set_host_format(EXT_LP_FMT_ANDROID);
    rc = live_pair_copy_jpg_buf(&ops, src_a, bad_jpg_len, dst_a, uuid, io, sizeof(io));
    assert(rc == 0);
    idx_a = vfs_find(&v, dst_a);
    assert(idx_a >= 0 && v.files[idx_a].len == bad_jpg_len); /* Apple JPG */
    assert(vfs_find(&v, mov_a) >= 0);                        /* MOV kept! */

    /* (b) Android mode: MOV unlink fails after packing -> removes Android dst & falls back to Apple JPG + MOV */
    vfs_reset(&v);
    vfs_put(&v, src_a, jpg, jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    v.fail_remove_path = mov_a;
    live_mp_set_host_format(EXT_LP_FMT_ANDROID);
    rc = live_pair_copy_jpg_buf(&ops, src_a, jpg_len, dst_a, uuid, io, sizeof(io));
    assert(rc == 0);
    idx_a = vfs_find(&v, dst_a);
    assert(idx_a >= 0 && v.files[idx_a].len == jpg_len); /* Rolled back from jpg+mov to Apple JPG! */
    assert(vfs_find(&v, mov_a) >= 0);

    /* (c) Android mode: buffer < 256 KiB -> falls back to Apple JPG + MOV */
    vfs_reset(&v);
    vfs_put(&v, src_a, jpg, jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    live_mp_set_host_format(EXT_LP_FMT_ANDROID);
    rc = live_pair_copy_jpg_buf(&ops, src_a, jpg_len, dst_a, uuid, io, 131072u);
    assert(rc == 0);
    idx_a = vfs_find(&v, dst_a);
    assert(idx_a >= 0 && v.files[idx_a].len == jpg_len);
    assert(vfs_find(&v, mov_a) >= 0);

    /* (d) Dual mode: _MP.JPG pack fails -> automatically falls back to Apple JPG + MOV (no orphan _MP.JPG) */
    vfs_reset(&v);
    vfs_put(&v, src_a, bad_xmp_jpg, bad_jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    live_mp_set_host_format(EXT_LP_FMT_DUAL);
    rc = live_pair_copy_jpg_buf(&ops, src_a, bad_jpg_len, dst_a, uuid, io, sizeof(io));
    assert(rc == 0);
    assert(vfs_find(&v, "A:\\LIVE\\100NCZ_8\\DSC_0010_MP.JPG") < 0);
    idx_a = vfs_find(&v, dst_a);
    assert(idx_a >= 0 && v.files[idx_a].len == bad_jpg_len);
    assert(vfs_find(&v, mov_a) >= 0);

    /* (e) Twin card with baked primary (no smov on primary) + twin XMP fail -> extracts tail into tmov + Apple tjpg + tman! */
    vfs_reset(&v);
    vfs_put(&v, src_a, jpg, jpg_len);
    vfs_put(&v, mov_a, mov, mov_len);
    vfs_put(&v, man_a, (const uint8_t *)man_txt, strlen(man_txt));
    vfs_put(&v, src_b, bad_xmp_jpg, bad_jpg_len);
    live_mp_set_host_format(EXT_LP_FMT_ANDROID);
    assert(live_pair_copy_jpg_buf(&ops, src_a, jpg_len, dst_a, uuid, io, sizeof(io)) == 0);
    assert(vfs_find(&v, mov_a) < 0); /* primary is single-file baked */
    cleanup = 99;
    rc = live_write_twin_io(w, &ops, src_a, mov_len, src_b, bad_jpg_len, uuid, 2u, io, sizeof(io), &cleanup);
    assert(rc == 0 && cleanup == 0);
    idx_b = vfs_find(&v, dst_b);
    int idx_mov_b = vfs_find(&v, mov_b);
    assert(idx_b >= 0 && v.files[idx_b].len == bad_jpg_len);
    assert(idx_mov_b >= 0 && v.files[idx_mov_b].len == mov_len);
    assert(memcmp(v.files[idx_mov_b].data, mov, mov_len) == 0);
    assert(vfs_find(&v, man_b) >= 0);

    live_mp_set_host_format(EXT_LP_FMT_APPLE);
    vfs_reset(&v);
    free(w);
    free(jpg);
    free(bad_xmp_jpg);
    free(mov);
    printf("PASS [3] Android single-file, Dual, Twin-card & automatic Apple Live Photo rollback on every failure\n");
}

int main(void) {
    test_cfg_persistence();
    test_mp_pack_core();
    test_export_and_twin_modes();
    return 0;
}
