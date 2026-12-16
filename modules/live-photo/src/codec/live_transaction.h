/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LIVE_TRANSACTION_H
#define LIVE_TRANSACTION_H
#include "live_codec.h"
/* File callbacks return 0 on success. create_exclusive MUST atomically refuse
   existing paths; unsupported native semantics must return failure, not emulate
   with an existence check + truncating open. All handles use one API family. */
typedef struct {
 void *opaque;
 int (*open_read)(void *,const char *,int *);
 int (*create_exclusive)(void *,const char *,int *);
 int (*seek)(void *,int,uint64_t,uint64_t *actual);
 int (*read)(void *,int,void *,size_t,size_t *actual);
 int (*write)(void *,int,const void *,size_t,size_t *actual);
 int (*close)(void *,int);
 int (*remove_owned)(void *,const char *);
 int (*cancelled)(void *);
 void (*yield)(void *);
 /* 0=start, 1=frame committed, 2=end; optional diagnostic callback. */
 void (*encode_event)(void *,unsigned);
 int (*ensure_dir)(void *,const char *);
 int (*file_size)(void *,int,uint64_t *);
} live_file_ops;
typedef struct {
 const char *native_path; /* Final path from THIS still's writer ticket. */
 uint64_t native_size,press_us;
 unsigned volume_generation;
 unsigned closed_and_registered; /* Required producer evidence, not a guess. */
 unsigned has_jpeg; /* NEF-only => MOV only. */
 char uuid[36];
 /* Optional in-camera playback preview, stored inside the MOV; null skips it. */
 int (*preview_frame)(void *ctx,uint32_t index,void *i420,size_t bytes);
 void *preview_ctx,*preview_scratch;
 /* Optional audio track; null or zero frames skips it. get fills s16 stereo
  * (frames, not samples); trak emits the soun trak for PCM at pcm_offset.
  * Audio failure drops only the audio track, never the clip. */
 int (*audio_get)(void *ctx,uint32_t frame_offset,int16_t *out,uint32_t cap_frames,uint32_t *got);
 size_t (*audio_trak)(void *ctx,uint8_t *out,size_t cap,uint64_t pcm_offset);
 void *audio_ctx;uint32_t audio_frames;
 uint32_t *orient_out; /* v13: receives the still's EXIF orientation before the preview */
 uint64_t *mov_bytes_out; /* card-slot: final MOV size, for a second-card copy */
 /* V71.3: optional 64B-aligned cluster-multiple staging buffer (e.g. 512 KiB from idle i420);
  * NULL falls back to exact 256 KiB aligned slice of workspace->io. */
 uint8_t *io_buf; size_t io_bytes;
 /* V71.7-r13/r24: optional pre-encoded udta/NCDT box cached during post-roll (patched in-place). */
 uint8_t *pre_udta; size_t pre_udta_bytes; uint16_t pre_udta_orient; uint8_t pre_udta_audio;
 uint8_t use_100live;     /* 1: write pair to DCIM/100LIVE_ and append mov= line in .MAN */
 uint8_t defer_pair_copy; /* 1: skip synchronous Phase 4 JPG copy (handled silently by LIVE_PAIR_Q + journal) */
} live_still_ticket;
typedef struct { const uint8_t *i420; uint64_t pts_us; } live_input_frame;
/* Flat same-volume layout: LIVE/folder/stem.JPG|.MOV (importable pair) and
   LIVEDATA/folder/stem.MAN|.LVP (camera-only), stem = native DCF stem.
   live_paths_100live maps to DCIM/100LIVE_/stem.JPG|.MOV (hidden from stock DCF). */
int live_paths(const char *source, char jpg[128], char mov[128]);
int live_paths_100live(const char *source, char jpg[128], char mov[128]);
int live_data_paths(const char *source, char man[128], char lvp[128]);
typedef struct { live_encoder encoder;live_mov movie;uint8_t io[262152]; } live_transaction_workspace;
/* persistent/scratch supplied from live_encoder_sizes and 16-byte aligned.
   Return 0 success, -1 I/O/encoding/contract error, -2 cancelled.
   cleanup_failed bit1 JPEG / bit2 MOV / bit4 manifest means own orphan could not be removed.
   v37: the preview is part of the MOV (no LVP file), so it has no cleanup bit of its own.
   NEVER edits native_path, never allocates, caller owns all lifetime/locks. */
int live_write_pair(live_transaction_workspace *,const live_file_ops *,
 const live_still_ticket *,const live_input_frame *,unsigned count,
 uint32_t last_duration_us,void *persist,void *scratch,unsigned *cleanup_failed);
/* Second copy of a finished Live set for the same still on the other card (backup /
   JPEG+JPEG slot roles). Paths must differ only in the volume. Same return/cleanup
   convention as live_write_pair; the first card's set is only read. */
int live_write_twin(live_transaction_workspace *,const live_file_ops *,const char *source_native,uint64_t mov_bytes,
 const char *twin_native,uint64_t twin_size,const char uuid[36],unsigned volume_generation,unsigned *cleanup_failed);
/* V71.5: live_write_twin with optional 64B-aligned external staging buffer (e.g. 512 KiB
 * from idle frozen_bytes); NULL or < 64 KiB falls back to 256 KiB w->io. */
int live_write_twin_io(live_transaction_workspace *,const live_file_ops *,const char *source_native,uint64_t mov_bytes,
 const char *twin_native,uint64_t twin_size,const char uuid[36],unsigned volume_generation,
 uint8_t *io_buf,size_t io_bytes,unsigned *cleanup_failed);
typedef struct { const uint8_t *annexb; size_t bytes; uint64_t pts_us; } live_input_au;
int live_write_pair_aus(live_transaction_workspace *,const live_file_ops *,
 const live_still_ticket *,const live_input_au *,unsigned count,unsigned width,
 unsigned height,uint32_t last_duration_us,unsigned *cleanup_failed);
/* Deferred pairing JPEG copy (e.g. B:\DCIM\...\DSC_xxxx.JPG -> A:\DCIM\100LIVE_\DSC_xxxx.JPG)
 * with 69 B Apple MakerNote UUID injection. Returns 0 ok, -2 cancelled, -1 error/collision.
 * Deletes partial dst_jpg on error/cancel; never removes pre-existing dst_jpg on collision. */
int live_pair_copy_jpg(live_transaction_workspace *w,const live_file_ops *f,
 const char *src_jpg,uint64_t src_size,const char *dst_jpg,const char uuid[36],
 uint8_t *io_buf,size_t io_bytes);
/* Workspace-independent variant (no Class 0x24 workspace required; caller supplies >=64 KiB io_buf). */
int live_pair_copy_jpg_buf(const live_file_ops *f,
 const char *src_jpg,uint64_t src_size,const char *dst_jpg,const char uuid[36],
 uint8_t *io_buf,size_t io_bytes);
#endif
