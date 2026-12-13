/* SPDX-License-Identifier: GPL-2.0-or-later
 * Apple note payload matches live_hook.c; unlike its NCVW writer this only
 * replaces the native JPEG or ISO-BMFF HEIF (.HIF) Exif item's existing note
 * in-place (0 bytes added/removed), preserving all MPO / iloc / tile offsets. */
#include "live_codec.h"
#include <string.h>

static const uint8_t k_exif_hdr[6] LIVE_HEIF_RODATA = { 'E', 'x', 'i', 'f', 0, 0 };
static const uint8_t k_apple_ios[14] LIVE_HEIF_RODATA = {
 'A', 'p', 'p', 'l', 'e', ' ', 'i', 'O', 'S', 0, 0, 1, 'M', 'M'
};

static LIVE_HEIF_SEC unsigned r16(const uint8_t *p, int le) {
 return le ? ((unsigned)p[0] | ((unsigned)p[1] << 8))
           : (((unsigned)p[0] << 8) | (unsigned)p[1]);
}
static LIVE_HEIF_SEC uint32_t r32(const uint8_t *p, int le) {
 return le ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24))
           : (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}
static LIVE_HEIF_SEC uint64_t r64_be(const uint8_t *p) {
 return ((uint64_t)r32(p, 0) << 32) | (uint64_t)r32(p + 4, 0);
}
static LIVE_HEIF_SEC void w32(uint8_t *p, uint32_t v, int le) {
 for (unsigned i = 0; i < 4u; i++) p[le ? i : 3u - i] = (uint8_t)(v >> (i * 8u));
}
static inline int add64(uint64_t a, uint64_t b, uint64_t *out) {
 if (b > UINT64_MAX - a) return -1;
 *out = a + b;
 return 0;
}
static inline int valid_iloc_sz(unsigned sz) {
 return sz == 0u || sz == 4u || sz == 8u;
}
static LIVE_HEIF_SEC uint64_t r_isz(const uint8_t *p, unsigned sz) {
 if (sz == 4u) return (uint64_t)r32(p, 0);
 if (sz == 8u) return r64_be(p);
 return 0u;
}

static LIVE_HEIF_SEC uint8_t *entry(uint8_t *t, size_t n, uint32_t at, unsigned tag, int le) {
 if (at > n || n - at < 2u) return 0;
 unsigned count = r16(t + at, le);
 if (count > (n - at - 2u) / 12u) return 0;
 for (unsigned i = 0; i < count; i++) {
  uint8_t *p = t + at + 2u + 12u * i;
  if (r16(p, le) == tag) return p;
 }
 return 0;
}

static LIVE_HEIF_SEC unsigned tiff_orient(const uint8_t *t, size_t tn) {
 if (tn < 8u) return 1u;
 int le = (t[0] == 'I' && t[1] == 'I');
 if (!le && !(t[0] == 'M' && t[1] == 'M')) return 1u;
 if (r16(t + 2, le) != 42u) return 1u;
 const uint8_t *e = entry((uint8_t *)t, tn, r32(t + 4, le), 0x0112u, le);
 if (!e || r16(e + 2, le) != 3u || r32(e + 4, le) != 1u) return 1u;
 unsigned o = r16(e + 8, le);
 return (o >= 1u && o <= 8u) ? o : 1u;
}

LIVE_HEIF_SEC
int live_tiff_pair_makernote(uint8_t *t, size_t tn, const char uuid[36]) {
 if (!t || !uuid || tn < 8u) return -1;
 int le = (t[0] == 'I' && t[1] == 'I');
 if (!le && !(t[0] == 'M' && t[1] == 'M')) return -1;
 if (r16(t + 2, le) != 42u) return -1;
 uint8_t *e = entry(t, tn, r32(t + 4, le), 0x8769u, le);
 if (!e || r16(e + 2, le) != 4u || r32(e + 4, le) != 1u) return -1;
 e = entry(t, tn, r32(e + 8, le), 0x927cu, le);
 if (!e || r16(e + 2, le) != 7u) return -1;
 uint32_t size = r32(e + 4, le), off = r32(e + 8, le);
 if (size < 69u || off > tn || size > tn - off) return -1;
 uint8_t *note = t + off;
 memset(note, 0, size);
 memcpy(note, k_apple_ios, 14u);
 note[15] = 1u; note[17] = 17u; note[19] = 2u;
 w32(note + 20, 37u, 0);
 w32(note + 24, 32u, 0);
 memcpy(note + 32, uuid, 36u);
 w32(e + 4, 69u, le);
 return 0;
}

/* Read [at .. at+len) either zero-copy from prefix or via read_at into DMA-aligned scratch. */
static LIVE_HEIF_SEC const uint8_t *heif_view(const uint8_t *prefix, size_t prefix_len,
 live_read_at_fn read_at, void *read_ctx, uint8_t *scratch, size_t scratch_cap,
 uint64_t at, size_t len) {
 if (prefix && at <= prefix_len && len <= prefix_len - (size_t)at)
  return prefix + (size_t)at;
 if (!read_at || !scratch || len > scratch_cap)
  return 0;
 if (read_at(read_ctx, at, scratch, len))
  return 0;
 return scratch;
}

static LIVE_HEIF_SEC int next_subbox(const uint8_t *buf, size_t end, size_t *cur,
 uint32_t *typ_out, size_t *pay_off, size_t *pay_len) {
 size_t p = *cur;
 if (p >= end) return 0;
 if (end - p < 8u) return -1;
 uint32_t sz32 = r32(buf + p, 0);
 uint32_t typ = r32(buf + p + 4, 0);
 size_t hlen = 8u, bsz = 0u;
 if (sz32 == 1u) {
  if (end - p < 16u) return -1;
  uint64_t sz64 = r64_be(buf + p + 8);
  if (sz64 < 16u || sz64 > (uint64_t)(end - p)) return -1;
  hlen = 16u;
  bsz = (size_t)sz64;
 } else if (sz32 == 0u) {
  bsz = end - p;
 } else {
  if (sz32 < 8u || (size_t)sz32 > end - p) return -1;
  bsz = (size_t)sz32;
 }
 *cur = p + bsz;
 *typ_out = typ;
 *pay_off = p + hlen;
 *pay_len = bsz - hlen;
 return 1;
}

LIVE_HEIF_SEC
int live_heif_locate_tiff(const uint8_t *prefix, size_t prefix_len, uint64_t file_size,
 live_read_at_fn read_at, void *read_ctx, uint8_t *scratch, size_t scratch_cap,
 uint64_t *tiff_off_out, size_t *tiff_len_out) {
 if (!tiff_off_out || !tiff_len_out || file_size < 16u) return -1;

 /* 1. Walk top-level ISO-BMFF boxes: verify box 0 is 'ftyp' (>=16 B) and locate 'meta'. */
 uint64_t pos = 0u, meta_pay_off = 0u;
 size_t meta_len = 0u;
 int found_meta = 0;
 while (pos < file_size) {
  uint64_t rem = file_size - pos;
  if (rem < 8u) return -1;
  const uint8_t *h = heif_view(prefix, prefix_len, read_at, read_ctx, scratch, scratch_cap, pos, 8u);
  if (!h) return -1;
  uint32_t sz32 = r32(h, 0);
  uint32_t typ = r32(h + 4, 0);
  uint64_t hlen = 8u, bsz = sz32;
  if (sz32 == 1u) {
   if (rem < 16u) return -1;
   const uint8_t *lh = heif_view(prefix, prefix_len, read_at, read_ctx, scratch, scratch_cap, pos + 8u, 8u);
   if (!lh) return -1;
   bsz = r64_be(lh);
   hlen = 16u;
   if (bsz < 16u) return -1;
  } else if (sz32 == 0u) {
   bsz = rem;
  } else if (bsz < 8u) {
   return -1;
  }
  if (bsz > rem) return -1;
  if (pos == 0u && (typ != 0x66747970u || bsz < 16u)) return -1; /* 'ftyp' */
  if (typ == 0x6d657461u) { /* 'meta' */
   uint64_t plen = bsz - hlen;
   if (plen < 12u || plen > 131072u) return -1;
   meta_pay_off = pos + hlen;
   meta_len = (size_t)plen;
   found_meta = 1;
   break;
  }
  pos += bsz;
 }
 if (!found_meta) return -1;

 const uint8_t *meta = heif_view(prefix, prefix_len, read_at, read_ctx, scratch, scratch_cap,
                                 meta_pay_off, meta_len);
 if (!meta || meta[0] != 0u) return -1; /* 'meta' FullBox version must be 0 */

 /* 2a. Pass 1 over 'meta' children: parse 'iinf' -> 'infe' ('Exif' item_ID) and optional 'idat'. */
 uint32_t exif_item_id = 0u;
 int found_id = 0, has_idat = 0;
 uint64_t idat_abs_off = 0u, idat_len = 0u;
 size_t cur = 4u;
 while (cur < meta_len) {
  uint32_t ctyp = 0u; size_t cpoff = 0u, cplen = 0u;
  int sr = next_subbox(meta, meta_len, &cur, &ctyp, &cpoff, &cplen);
  if (sr < 0) return -1;
  if (!sr) break;
  if (ctyp == 0x69646174u) { /* 'idat' */
   has_idat = 1;
   idat_abs_off = meta_pay_off + (uint64_t)cpoff;
   idat_len = (uint64_t)cplen;
  } else if (ctyp == 0x69696e66u) { /* 'iinf' */
   const uint8_t *b = meta + cpoff;
   if (cplen < 6u) return -1;
   unsigned ver = b[0];
   uint32_t icnt = 0u; size_t icur = 0u;
   if (ver == 0u) {
    icnt = r16(b + 4, 0);
    icur = 6u;
   } else {
    if (cplen < 8u) return -1;
    icnt = r32(b + 4, 0);
    icur = 8u;
   }
   uint32_t seen = 0u;
   while (icur < cplen && seen < icnt) {
    uint32_t ityp = 0u; size_t ipoff = 0u, iplen = 0u;
    int ir = next_subbox(b, cplen, &icur, &ityp, &ipoff, &iplen);
    if (ir < 0) return -1;
    if (!ir) break;
    seen++;
    if (ityp == 0x696e6665u) { /* 'infe' */
     const uint8_t *p = b + ipoff;
     if (iplen < 4u) return -1;
     unsigned iver = p[0];
     uint32_t iid = 0u, itype = 0u;
     if (iver == 2u) {
      if (iplen < 12u) return -1;
      iid = r16(p + 4, 0);
      itype = r32(p + 8, 0);
     } else if (iver == 3u) {
      if (iplen < 14u) return -1;
      iid = r32(p + 4, 0);
      itype = r32(p + 10, 0);
     }
     if (!found_id && itype == 0x45786966u) { /* 'Exif' */
      exif_item_id = iid;
      found_id = 1;
     }
    }
   }
   if (seen < icnt) return -1;
  }
 }
 if (!found_id) return -1;

 /* 2b. Pass 2 over 'meta' children: parse 'iloc' for exif_item_id (handles any box order). */
 int found_loc = 0;
 unsigned loc_cm = 0u;
 uint64_t loc_base = 0u, loc_ext_off = 0u, loc_ext_len = 0u;
 cur = 4u;
 while (cur < meta_len) {
  uint32_t ctyp = 0u; size_t cpoff = 0u, cplen = 0u;
  int sr = next_subbox(meta, meta_len, &cur, &ctyp, &cpoff, &cplen);
  if (sr < 0) return -1;
  if (!sr) break;
  if (ctyp == 0x696c6f63u) { /* 'iloc' */
   const uint8_t *b = meta + cpoff;
   if (cplen < 8u) return -1;
   unsigned ver = b[0];
   if (ver > 2u) return -1;
   unsigned off_sz = (b[4] >> 4) & 0xFu;
   unsigned len_sz = b[4] & 0xFu;
   unsigned base_sz = (b[5] >> 4) & 0xFu;
   unsigned idx_sz = (ver >= 1u) ? (b[5] & 0xFu) : 0u;
   if (!valid_iloc_sz(off_sz) || !valid_iloc_sz(len_sz) ||
       !valid_iloc_sz(base_sz) || !valid_iloc_sz(idx_sz))
    return -1;
   uint32_t item_cnt = 0u; size_t c = 0u;
   if (ver < 2u) {
    item_cnt = r16(b + 6, 0);
    c = 8u;
   } else {
    if (cplen < 10u) return -1;
    item_cnt = r32(b + 6, 0);
    c = 10u;
   }
   size_t id_sz = (ver < 2u) ? 2u : 4u;
   size_t cm_sz = (ver >= 1u) ? 2u : 0u;
   size_t hdr_need = id_sz + cm_sz + 2u + (size_t)base_sz + 2u;
   size_t per_ext = (size_t)idx_sz + (size_t)off_sz + (size_t)len_sz;
   for (uint32_t i = 0u; i < item_cnt; i++) {
    if (cplen - c < hdr_need) return -1;
    uint32_t id = (ver < 2u) ? r16(b + c, 0) : r32(b + c, 0);
    c += id_sz;
    unsigned cm = 0u;
    if (ver >= 1u) {
     cm = b[c + 1] & 0xFu;
     c += 2u;
    }
    unsigned dref = r16(b + c, 0);
    c += 2u;
    uint64_t base_off = r_isz(b + c, base_sz);
    c += base_sz;
    unsigned ext_cnt = r16(b + c, 0);
    c += 2u;
    if (per_ext && ext_cnt > (cplen - c) / per_ext) return -1;
    if (id == exif_item_id) {
     if (ext_cnt != 1u || dref != 0u) return -1;
     const uint8_t *ep = b + c + idx_sz;
     loc_cm = cm;
     loc_base = base_off;
     loc_ext_off = r_isz(ep, off_sz);
     loc_ext_len = r_isz(ep + off_sz, len_sz);
     found_loc = 1;
    }
    c += (size_t)ext_cnt * per_ext;
   }
  }
 }
 if (!found_loc) return -1;

 /* 3. Resolve absolute Exif item payload range and 4-byte ISO 23008-12 A.2.1 tiff_header_offset. */
 uint64_t rel_off = 0u, exif_off = 0u, exif_len = loc_ext_len;
 if (add64(loc_base, loc_ext_off, &rel_off)) return -1;
 if (loc_cm == 0u) {
  exif_off = rel_off;
 } else if (loc_cm == 1u) {
  if (!has_idat || rel_off > idat_len || exif_len > idat_len - rel_off) return -1;
  if (add64(idat_abs_off, rel_off, &exif_off)) return -1;
 } else {
  return -1;
 }
 if (exif_len < 12u || exif_len > 131072u) return -1;
 if (exif_off > file_size || exif_len > file_size - exif_off) return -1;

 const uint8_t *th = heif_view(prefix, prefix_len, read_at, read_ctx, scratch, scratch_cap,
                               exif_off, 4u);
 if (!th) return -1;
 uint32_t toff = r32(th, 0);
 if (4u + (uint64_t)toff + 8u > exif_len) return -1;

 *tiff_off_out = exif_off + 4u + (uint64_t)toff;
 *tiff_len_out = (size_t)(exif_len - 4u - (uint64_t)toff);
 return 0;
}

LIVE_HEIF_SEC
unsigned live_jpeg_orientation(const uint8_t *p, size_t n) {
 if (!p || n < 8u) return 1u;
 if ((p[0] == 'I' && p[1] == 'I' && p[2] == 42u && p[3] == 0u) ||
     (p[0] == 'M' && p[1] == 'M' && p[2] == 0u && p[3] == 42u))
  return tiff_orient(p, n);
 if (n >= 12u && r32(p + 4, 0) == 0x66747970u) {
  uint64_t toff = 0u; size_t tlen = 0u;
  if (!live_heif_locate_tiff(p, n, (uint64_t)n, 0, 0, 0, 0, &toff, &tlen) &&
      toff <= n && tlen <= n - (size_t)toff)
   return tiff_orient(p + (size_t)toff, tlen);
  return 1u;
 }
 if (p[0] != 255u || p[1] != 216u) return 1u;
 for (size_t at = 2u; at + 4u <= n;) {
  if (p[at] != 255u) return 1u;
  unsigned marker = p[at + 1u];
  if (marker == 0xdau || marker == 0xd9u) return 1u;
  unsigned len = r16(p + at + 2u, 0);
  if (len < 2u || len > n - at - 2u) return 1u;
  if (marker == 0xe1u && len >= 16u && !memcmp(p + at + 4u, k_exif_hdr, 6u))
   return tiff_orient(p + at + 10u, len - 8u);
  at += len + 2u;
 }
 return 1u;
}

LIVE_HEIF_SEC
int live_jpeg_pair_prefix(uint8_t *p, size_t n, const char uuid[36]) {
 if (!p || !uuid || n < 4u) return -1;
 if (n >= 12u && r32(p + 4, 0) == 0x66747970u) {
  uint64_t toff = 0u; size_t tlen = 0u;
  if (live_heif_locate_tiff(p, n, (uint64_t)n, 0, 0, 0, 0, &toff, &tlen)) return -1;
  if (toff > n || tlen > n - (size_t)toff) return -1;
  return live_tiff_pair_makernote(p + (size_t)toff, tlen, uuid);
 }
 if (p[0] != 255u || p[1] != 216u) return -1;
 for (size_t at = 2u; at + 4u <= n;) {
  if (p[at] != 255u) return -1;
  unsigned marker = p[at + 1u];
  if (marker == 0xdau || marker == 0xd9u) return -1;
  unsigned len = r16(p + at + 2u, 0);
  if (len < 2u || len > n - at - 2u) return -1;
  if (marker == 0xe1u && len >= 16u && !memcmp(p + at + 4u, k_exif_hdr, 6u))
   return live_tiff_pair_makernote(p + at + 10u, len - 8u, uuid);
  at += len + 2u;
 }
 return -1;
}
