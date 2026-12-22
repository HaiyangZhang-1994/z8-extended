/* SPDX-License-Identifier: GPL-3.0-only */
/* Portable Android Motion Photo (MP02) packer for Nikon Z8 Live Photo.
 * Injects Google GCamera/Container XMP into existing Nikon JPEG XMP padding
 * (zero shift of APP1 length or MPF preview offsets) and appends the completed
 * QuickTime MOV verbatim after the full Nikon JPEG (including MPF previews). */
#ifndef Z8_LIVE_MP_PACK_H
#define Z8_LIVE_MP_PACK_H

#include "live_transaction.h"

/* Validate a Nikon Z8 Live Photo MOV slice [off, off + len) inside an open fd.
 * Checks ftypqt/mdat/moov/tkhd/udta(NCDT), 36-byte content.identifier == uuid,
 * and still-image-time elst presentation timestamp (us). Returns 0 on success. */
int mp_check_mov_slice(const live_file_ops *ops, int fd, uint8_t *io,
                       const char uuid[36], uint64_t off, uint64_t len,
                       unsigned *ts_out);

/* Pack a Nikon JPEG + MOV (either whole file when mov_tail_bytes == 0, or the
 * last mov_tail_bytes of mov_src when mov_tail_bytes > 0) into a new exclusive
 * Motion Photo JPEG with full byte-by-byte readback verification.
 * Does NOT delete jpg or mov_src.
 * Returns 0 on verified success, -1 on error, -2 on cancellation.
 * Caller provides an 8-byte aligned >= 262144 B buffer. */
int mp_pack_from_tail(const live_file_ops *ops, const char *jpg, uint64_t jpg_bytes,
                      const char *mov_src, uint64_t mov_tail_bytes,
                      const char *new_jpg, const char uuid[36],
                      uint8_t *io, size_t cap, unsigned *cleanup_failed);

/* Convenience wrapper for a standalone MOV file (mov_tail_bytes == 0). */
int mp_pack_keep_sources(const live_file_ops *ops, const char *jpg, uint64_t jpg_bytes,
                         const char *mov, const char *new_jpg, const char uuid[36],
                         uint8_t *io, size_t cap, unsigned *cleanup_failed);

#endif /* Z8_LIVE_MP_PACK_H */
