/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.67 Live-Like True Asynchronous Background HDF/Grain Engine ('HDA1').
 *
 * Replaces C 4.65/4.66's blocking 30-second Lane 5 thumbnail wait and 2.5-second
 * Playback pool-suspend stall with a decoupled asynchronous pipeline:
 *
 *   1. Independent Dedicated SDRAM Pool (Z8HdfAsyncPool):
 *      - Lazily pre-carves up to Z8_HDF_POOL_SLOTS (3) fixed reusable 87.375 MiB
 *        image slots + 1 shared 32.77 MiB HW-JPEG/workspace slab strictly inside
 *        Class 0x24 (0x84338B000..0x8A8EE7000, XM6 Core 0 IOMMU windows 0x2c..0x2f),
 *        ONLY after proving via stock 0x40cdad30(0x24, slab + 768 MiB) that >= 768 MiB
 *        contiguous headroom remains for Playback's 646.80 MiB (0x5a..0x5f) subpool carve.
 *      - ZERO per-shot Class 0x24 alloc/free churn -> zero fragmentation, zero Playback
 *        buffer contention, and 0 B allocated while dormant/OFF.
 *   2. Bounded Async FIFO Task Queue (Z8_HDF_QUEUE_CAP = 8):
 *      - z8_np_hook_thumbnail() performs a fast bounded NV16 snapshot into an owned
 *        pool slot, enqueues in strict capture order (monotonic shot_seq), and returns
 *        IMMEDIATELY without ever waiting on XM6/NEON HDF.
 *      - Stock PhotoDevelop (Lane 6 HW JPEG -> Lane 7/8 DCF write -> 0x40ea44d0 cleanup)
 *        saves DSC_xxxx.JPG + DSC_xxxx.NEF + thumbnails and frees all stock pools in ~40 ms.
 *   3. Playback Priority & Zero-Freeze Handoff:
 *      - Pressing Playback (Layout 0, subflag 0 -> 1) calls z8_hdf_async_set_playback_priority(1):
 *        O(1) non-blocking atomic store (0 ms wait!). Does NOT tear down the async HDF pool.
 *      - Background XM6/NEON yields cooperatively to Playback priority and defers card
 *        DCF .JPG commits while Playback is active so Playback UI/decoder NEVER blocks or
 *        races file replacement.
 *      - Hard layout switch (Photo -> Movie, new_layout != 0) or power-off safely drains
 *        any active XM6/commit job without force-freeing and returns all slabs to Class 0x24.
 *   4. Resource Isolation:
 *      - Active XM6 DMA / HW JPEG / atomic commit slots are strictly pinned and NEVER
 *        freed or reused mid-operation; hung XM6 DMA triggers permanent slot quarantine.
 *   5. Queue Backpressure and content-checked JPEG replacement:
 *      - When all pool slots or FIFO slots are full, new burst shots trigger instant 0 ms
 *        clean backpressure (stock saves ungraded .JPG/.NEF/DSC_xxxx untouched).
 *      - Completed shots re-encode graded Main JPEG + optional 160x120 Thumbnail via stock
 *        mutex-protected HW JPEG engine 0x40e82090, splice preserving 100% EXIF/APP1/MakerNote/
 *        ICC and updating APP2 MPF offsets + in-place IFD1 thumbnail length, and commit via
 *        two FAT renames. Recovery failure retains a per-photo .HBK and halts commits.
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only), zero FP, zero SIMD,
 * zero writable .data/.bss, ZERO LL/SC on uncached 0x0A... DRAM telemetry.
 */
#ifndef Z8_HDF_ASYNC_H
#define Z8_HDF_ASYNC_H

#include <stddef.h>
#include <stdint.h>
#include "z8_filmsim_abi.h"
#include "z8_filmsim_pipeline.h"
#include "z8_native_filmsim_photo.h"
#include "z8_photo_source.h"

#define Z8_HDA_MAGIC                  UINT32_C(0x31414448) /* 'HDA1' */
#define Z8_HDA_TELEM_VERSION          1u
#define Z8_HDA_TELEM_VA               UINT64_C(0xA1171F400) /* Verified free in 0xA1171B000..2B000 */

/* Pool & Queue Sizing (verified against Z8 C3.11 Class 0x24 = 1,627.36 MiB = 149 x 0xAEC000) */
#define Z8_HDF_POOL_SLOTS             3u
#define Z8_HDF_QUEUE_CAP              8u
#define Z8_HDF_DEFER_CAP              32u
#define Z8_HDF_TRACK_SLOTS            8u
#define Z8_HDF_DCF_RING_CAP           64u
#define Z8_HDF_PATH_MAX               48u

/* Each slot holds worst-case 45.7MP Z8 NV16 (8256x5504 Y + UV = 90,882,048 B)
 * + 160x120 Thumbnail NV16 (38,400 B) + 512 B alignments inside exact 8 x 0xAEC000 granules. */
#define Z8_HDF_GRANULE_BYTES          UINT32_C(0x00AEC000) /* 11,452,416 B */
#define Z8_HDF_SLOT_BYTES             UINT32_C(0x05760000) /* 8 x 0xAEC000 = 91,619,328 B (87.375 MiB) */
/* Shared worker slab: 48.0 MiB HW JPEG out + 4.0 MiB LUT cache + 512 KiB HDF WS + 256 KiB IO + 64 KiB thumb
 * (48 MiB handles worst-case 45.7MP JPEG Fine* + Strong Nikon Zf Grain without Z8_HDA_ERR_HW_JPEG). */
#define Z8_HDF_WORK_SLAB_BYTES        UINT32_C(0x0369C000) /* 5 x 0xAEC000 = 57,262,080 B (54.61 MiB) */
#define Z8_HDF_WORK_JPEG_CAP          UINT32_C(0x03000000) /* 48.00 MiB main JPEG output staging */
#define Z8_HDF_WORK_LUT_OFF           UINT32_C(0x03000000)
#define Z8_HDF_WORK_LUT_BYTES         UINT32_C(0x00400000) /* 4.00 MiB LUT cache */
#define Z8_HDF_WORK_WS_OFF            UINT32_C(0x03400000)
#define Z8_HDF_WORK_WS_BYTES          UINT32_C(0x00080000) /* 512 KiB HDF/Grain workspace */
#define Z8_HDF_WORK_IO_OFF            UINT32_C(0x03480000)
#define Z8_HDF_WORK_IO_BYTES          UINT32_C(0x00040000) /* 256 KiB EXIF/file I/O staging */
#define Z8_HDF_WORK_THUMB_OFF         UINT32_C(0x034C0000)
#define Z8_HDF_WORK_THUMB_CAP         UINT32_C(0x00010000) /* 64 KiB thumbnail JPEG staging */
#define Z8_HDF_WORK_PREVIEW_OFF       UINT32_C(0x034D0000)
#define Z8_HDF_WORK_PREVIEW_CAP       UINT32_C(0x00180000) /* 1.50 MiB MPF[2] 1620x1080 preview JPEG staging */
#define Z8_HDF_WORK_SMALL_OFF         UINT32_C(0x03650000)
#define Z8_HDF_WORK_SMALL_CAP         UINT32_C(0x0004C000) /* 304 KiB MPF[1] 640x424 small preview JPEG staging */
/* Guaranteed contiguous Class 0x24 headroom reserved strictly for Playback 0x5a..0x5f (646.80 MiB + 121 MiB margin) */
#define Z8_HDF_PLAYBACK_RESERVE_BYTES UINT32_C(0x30000000) /* 768 MiB */

_Static_assert(Z8_HDF_WORK_THUMB_OFF + Z8_HDF_WORK_THUMB_CAP <= Z8_HDF_WORK_PREVIEW_OFF, "work slab thumb/preview layout");
_Static_assert(Z8_HDF_WORK_PREVIEW_OFF + Z8_HDF_WORK_PREVIEW_CAP <= Z8_HDF_WORK_SMALL_OFF, "work slab preview/small layout");
_Static_assert(Z8_HDF_WORK_SMALL_OFF + Z8_HDF_WORK_SMALL_CAP <= Z8_HDF_WORK_SLAB_BYTES, "work slab layout");

/* Pool slot lifecycle states */
enum z8_hda_slot_state {
    Z8_HDA_SLOT_UNALLOC     = 0u,
    Z8_HDA_SLOT_FREE        = 1u,
    Z8_HDA_SLOT_CAPTURING   = 2u,
    Z8_HDA_SLOT_QUEUED      = 3u,
    Z8_HDA_SLOT_XM6_RUNNING = 4u,
    Z8_HDA_SLOT_GRADED      = 5u,
    Z8_HDA_SLOT_COMMITTING  = 6u,
    Z8_HDA_SLOT_QUARANTINED = 7u
};

/* FIFO job lifecycle states */
enum z8_hda_job_state {
    Z8_HDA_JOB_EMPTY             = 0u,
    Z8_HDA_JOB_WAIT_META         = 1u, /* Snapshot copied; waiting for Job 1 engine params / cleanup */
    Z8_HDA_JOB_QUEUED            = 2u, /* Ready for CPU2 XM6/NEON grading */
    Z8_HDA_JOB_GRADING           = 3u, /* Actively running XM6 Core 0 or ARM NEON */
    Z8_HDA_JOB_GRADED_WAIT_DCF   = 4u, /* Graded; waiting for stock DCF .JPG close & !playback */
    Z8_HDA_JOB_COMMITTING        = 5u, /* Running HW JPEG 0x40e82090 + atomic EXIF/MPF commit */
    Z8_HDA_JOB_DONE              = 6u,
    Z8_HDA_JOB_GRADED_WAIT_META  = 7u, /* Graded early via review_priority; waiting for Job 1 meta */
    Z8_HDA_JOB_REVIEW_PINNED     = 8u  /* Commit finished while Auto Review scaler holds review_pin */
};

/* Overflow burst Flag Queue lifecycle states (0 B Class 0x24 RAM while queued!) */
enum z8_hda_defer_state {
    Z8_HDA_DEFER_EMPTY           = 0u,
    Z8_HDA_DEFER_WAIT_META       = 1u, /* Flagged at thumbnail; waiting for Job 1 engine params */
    Z8_HDA_DEFER_READY           = 2u, /* Flagged with stock_digest + caps; awaiting free slot & DCF */
    Z8_HDA_DEFER_RUNNING         = 3u  /* Actively decoding via z8_jdec -> grading -> committing */
};

/* 1-slot high-priority Auto Image Review post-develop state (FUN_40eade18 output *(ctx+0x6560)) */
enum z8_hda_rev_state {
    Z8_HDA_REV_IDLE              = 0u,
    Z8_HDA_REV_PENDING           = 1u,
    Z8_HDA_REV_RUNNING           = 2u,
    Z8_HDA_REV_DONE              = 3u
};

typedef struct {
    uint32_t state;              /* enum z8_hda_rev_state */
    uint32_t result;             /* 1 = graded OK, 0 = skipped/failed */
    uint32_t want_hdf;
    uint32_t want_grain;
    uint64_t shot_id;
    Z8FilmSimConfig cfg;
    struct z8_photo_descriptor desc;
} Z8HdfReviewFastReq;

/* Error codes recorded in telemetry */
enum z8_hda_err {
    Z8_HDA_ERR_NONE              = 0u,
    Z8_HDA_ERR_POOL_OOM          = 1u,
    Z8_HDA_ERR_BACKPRESSURE      = 2u,
    Z8_HDA_ERR_SNAPSHOT          = 3u,
    Z8_HDA_ERR_COPY              = 4u,
    Z8_HDA_ERR_NO_JPEG           = 5u,
    Z8_HDA_ERR_GRADE_FAIL        = 6u,
    Z8_HDA_ERR_XM6_HUNG          = 7u,
    Z8_HDA_ERR_HW_JPEG           = 8u,
    Z8_HDA_ERR_DCF_TIMEOUT       = 9u,
    Z8_HDA_ERR_SPLICE            = 10u,
    Z8_HDA_ERR_FILE_IO           = 11u,
    Z8_HDA_ERR_RENAME            = 12u,
    Z8_HDA_ERR_SUSPENDED         = 13u,
    Z8_HDA_ERR_RECOVERY          = 14u,
    Z8_HDA_ERR_IDENTITY          = 15u,
    Z8_HDA_ERR_IDENTITY_RETRY    = 16u,
    Z8_HDA_ERR_HW_JDEC           = 17u
};

/* Read-only DRAM telemetry block @ 0xA1171F400 ('HDA1', exact 256 B).
 * Published strictly with plain aligned stores from cached engine->telem_shadow
 * (ZERO LL/SC / CAS / fetch_add on uncached 0x0A... DRAM). */
typedef struct {
    uint32_t magic;                  /* +0x00: Z8_HDA_MAGIC ('HDA1') */
    uint32_t version;                /* +0x04: Z8_HDA_TELEM_VERSION (1) */
    uint32_t struct_bytes;           /* +0x08: 256 */
    uint32_t seq;                    /* +0x0C: monotonic publish counter */

    uint32_t pool_slots_total;       /* +0x10: allocated reusable image slots (0..3) */
    uint32_t pool_slots_active;      /* +0x14: currently occupied image slots */
    uint32_t pool_slots_peak;        /* +0x18: high-water active slots */
    uint32_t pool_work_allocated;    /* +0x1C: 1 if shared 32.77 MiB work slab resident */
    uint64_t pool_bytes_allocated;   /* +0x20: total Class 0x24 bytes currently held by async pool */

    uint32_t queue_depth;            /* +0x28: current pending + active FIFO jobs */
    uint32_t queue_depth_peak;       /* +0x2C: high-water FIFO depth */
    uint32_t queue_cap;              /* +0x30: Z8_HDF_QUEUE_CAP */
    uint32_t pool_cap;               /* +0x34: Z8_HDF_POOL_SLOTS */

    uint32_t enqueued_total;         /* +0x38: burst/single shots enqueued into async FIFO */
    uint32_t completed_total;        /* +0x3C: shots graded (XM6/NEON) */
    uint32_t committed_total;        /* +0x40: DCF .JPG files atomically updated with HDF/Grain */
    uint32_t backpressure_drops;     /* +0x44: instant 0ms backpressure bypasses (pool/queue full) */
    uint32_t bypass_dormant;         /* +0x48: bypassed because FilmSim dormant/OFF/RAW-only */
    uint32_t commit_errors;          /* +0x4C: failed encode/splice/commit (stock .JPG kept intact) */

    uint32_t playback_priority;      /* +0x50: 1 while Playback active (0ms handoff, commits deferred) */
    uint32_t playback_yields;        /* +0x54: playback priority assertions observed */
    uint32_t playback_defer_commits; /* +0x58: graded shots cleanly deferred until Playback exit */
    uint32_t hard_suspends;          /* +0x5C: Movie/standby hard pool releases */

    uint32_t xm6_in_flight;          /* +0x60: 1 while XM6 Core 0 owns a pool slot */
    uint32_t xm6_completed;          /* +0x64: planes/shots graded via XM6 */
    uint32_t xm6_hung_quarantines;   /* +0x68: slots quarantined after hung XM6 DMA (never force-freed) */
    uint32_t commit_in_flight;       /* +0x6C: 1 while HW JPEG / atomic file commit is running */

    uint32_t hw_jpeg_encoded;        /* +0x70: successful background HW JPEG 0x40e82090 encodes */
    uint32_t hw_jpeg_errors;         /* +0x74: failed HW JPEG encodes (stock .JPG preserved) */
    uint32_t last_shot_seq;          /* +0x78: most recent enqueued monotonic shot_seq */
    uint32_t last_committed_seq;     /* +0x7C: most recent committed shot_seq */

    uint32_t last_error;             /* +0x80: enum z8_hda_err */
    uint32_t dcf_notifies;           /* +0x84: closed DCF .JPG events received from runtime.c */
    uint32_t dcf_matched;            /* +0x88: FIFO jobs bound to exact DSC_xxxx.JPG */
    uint32_t dcf_timeouts;           /* +0x8C: jobs expired waiting for closed .JPG */

    uint64_t last_grade_us;          /* +0x90: last background grade duration */
    uint64_t last_commit_us;         /* +0x98: last HW JPEG + atomic splice commit duration */
    uint64_t max_hook_us;            /* +0xA0: worst-case thumbnail hook latency */
    uint64_t work_slab_dma;          /* +0xA8: Class 0x24 DMA base of shared work slab */

    uint64_t pool_slot_dma[4];       /* +0xB0..+0xCF: Class 0x24 DMA base per slot */
    uint32_t slot_states[4];         /* +0xD0..+0xDF: live enum z8_hda_slot_state per slot */
    /* +0xE0..+0xFF: Burst Flag Queue, Auto Review Priority & Candidate-Retry telemetry (exact 256 B ABI!) */
    uint32_t deferred_depth;         /* +0xE0: active flagged overflow burst jobs awaiting decode/grade */
    uint32_t deferred_enqueued;      /* +0xE4: total overflow burst shots saved in Flag Queue (0 drops) */
    uint32_t deferred_completed;     /* +0xE8: total Flag Queue shots decoded (z8_jdec) & committed */
    uint32_t hw_jdec_errors;         /* +0xEC: HW JPEG decode (0x40c9bb44) errors */
    uint32_t review_prio_hits;       /* +0xF0: Auto Image Review priority boosts matched to HDA1 */
    uint32_t review_swaps_ok;        /* +0xF4: Auto Image Review scaler swaps served from graded HDA1 */
    uint32_t identity_retries;       /* +0xF8: DCF candidate mismatches cleanly recovered via retry */
    uint32_t deferred_peak;          /* +0xFC: high-water Flag Queue depth */
} Z8HdfAsyncTelem;

_Static_assert(sizeof(Z8HdfAsyncTelem) == 256u, "Z8HdfAsyncTelem must be 256 B");

/* Injectable file & platform operations (native Z8 bare-metal OR host test harness) */
typedef struct {
    int  (*open_read)(void *ctx, const char *path, int *fd_out);
    int  (*create_exclusive)(void *ctx, const char *path, int *fd_out);
    int  (*read)(void *ctx, int fd, void *buf, size_t len, size_t *got_out);
    int  (*write)(void *ctx, int fd, const void *buf, size_t len, size_t *put_out);
    int  (*seek)(void *ctx, int fd, uint64_t off, uint64_t *actual_out);
    int  (*file_size)(void *ctx, int fd, uint64_t *size_out);
    int  (*close)(void *ctx, int fd);
    int  (*remove_file)(void *ctx, const char *path);
    int  (*rename_file)(void *ctx, const char *old_path, const char *new_path);
} Z8HdfFileOps;

/* Captured stock HW JPEG encoder (0x40e82090) call contract */
typedef struct {
    uint32_t valid;
    uint32_t engine_id;
    uint8_t  params[0x50];
    uint8_t  rc_aux[0x20];
    uint32_t has_rc_aux;
    uint32_t out_cap;
} Z8HdfHwJpegCapture;

/* Plane geometry inside an owned pool slot */
typedef struct {
    uint32_t present;
    uint64_t orig_desc_va;
    uint8_t  orig_descriptor[Z8_PHOTO_DESCRIPTOR_BYTES]; /* untouched stock 40B desc for Auto Review match */
    uint8_t  descriptor[Z8_PHOTO_DESCRIPTOR_BYTES];
    struct z8_photo_descriptor source;
    uint8_t *y_cpu;
    uint8_t *uv_cpu;
    uint64_t y_dma;
    uint64_t uv_dma;
    uint32_t y_bytes;
    uint32_t uv_bytes;
    uint16_t roi_x;
    uint16_t roi_y;
    uint32_t roi_w;
    uint32_t roi_h;
} Z8HdfSlotPlane;

/* Dedicated reusable SDRAM pool slot */
typedef struct {
    struct z8_nfsp_allocation blk;
    uint32_t state;       /* enum z8_hda_slot_state */
    uint32_t owner_job;   /* index in queue[] or 0xFFFFFFFFu */
    uint32_t quarantined; /* 1 if hung XM6 DMA pinned this slot forever */
    uint32_t pad;
} Z8HdfPoolSlot;

/* Bounded FIFO background task entry */
typedef struct {
    uint32_t state;             /* enum z8_hda_job_state */
    uint32_t shot_seq;          /* monotonic capture order */
    uint64_t outer;             /* stock PhotoDevelop outer ptr (for metadata binding ONLY) */
    uint64_t enqueue_us;
    uint32_t card_epoch;
    uint32_t ticket_floor;      /* monotonic DCF ticket generation at shutter resize */
    uint32_t pool_slot;         /* owned slot index 0..Z8_HDF_POOL_SLOTS-1 */
    uint32_t want_lut;
    uint32_t want_hdf;
    uint32_t want_grain;
    uint32_t need_uv;
    uint32_t cleanup_seen;
    uint32_t stages_applied;
    uint32_t used_xm6;
    uint32_t graded_done;       /* 1 once XM6/NEON grading finished on main_plane/thumb_plane */
    uint32_t review_priority;   /* 1 when Auto Image Review requested this shot (preempts queue) */
    uint32_t review_pin;        /* >0 while 0x40e85c54 scaler is reading main_plane DMA */
    uint32_t abandoned;         /* 1 if cleanup saw no Job 1 while review_pin was active */
    Z8FilmSimConfig cfg;
    Z8HdfSlotPlane main_plane;
    Z8HdfSlotPlane thumb_plane;
    Z8HdfSlotPlane preview_meta; /* MPF[2] 1620x1080 NV16 descriptor/ROI (downsampled from graded main) */
    Z8HdfSlotPlane small_meta;   /* MPF[1] 640x424 NV16 descriptor/ROI (downsampled from graded main) */
    Z8HdfHwJpegCapture main_jpeg_cap;
    Z8HdfHwJpegCapture thumb_jpeg_cap;
    Z8HdfHwJpegCapture preview_jpeg_cap;
    Z8HdfHwJpegCapture small_jpeg_cap;
    uint32_t main_jpg_bytes;    /* encoded graded main JPEG length when encoded */
    uint32_t thumb_jpg_bytes;   /* encoded graded thumb JPEG length when encoded */
    uint32_t preview_jpg_bytes; /* encoded graded MPF[2] 1620x1080 JPEG length when encoded */
    uint32_t small_jpg_bytes;   /* encoded graded MPF[1] 640x424 JPEG length when encoded */
    uint32_t ticket_ceiling; /* next capture watermark, if available */
    uint32_t stock_bytes; /* original coding stream from first non-APP marker through EOI */
    uint64_t stock_digest;
    uint32_t playback_deferred_counted;
    uint32_t dcf_bound;
    uint32_t dcf_ticket_gen;
    uint32_t dcf_try_after_gen; /* monotonic lower bound advanced on Z8_HDA_ERR_IDENTITY_RETRY */
    uint32_t dcf_idx;           /* bound index inside dcf_ring[] for safe un-consume on retry */
    uint64_t dcf_orig_size;
    char     dcf_path[Z8_HDF_PATH_MAX];
} Z8HdfAsyncJob;

/* Compact overflow burst Flag Queue job (0 B Class 0x24 RAM while waiting for a free slot!).
 * Decoded back to NV16 via native mutex-protected EXPEED 7 z8_jdec (0x40c9bb44) once a slot frees. */
typedef struct {
    uint32_t state;             /* enum z8_hda_defer_state */
    uint32_t shot_seq;
    uint64_t outer;
    uint64_t enqueue_us;
    uint32_t card_epoch;
    uint32_t ticket_floor;
    uint32_t dcf_try_after_gen;
    uint32_t dcf_idx;
    uint32_t want_lut;
    uint32_t want_hdf;
    uint32_t want_grain;
    uint32_t review_priority;
    uint32_t cleanup_seen;
    Z8FilmSimConfig cfg;
    Z8HdfSlotPlane thumb_meta;
    Z8HdfSlotPlane preview_meta;
    Z8HdfSlotPlane small_meta;
    Z8HdfHwJpegCapture main_jpeg_cap;
    Z8HdfHwJpegCapture thumb_jpeg_cap;
    Z8HdfHwJpegCapture preview_jpeg_cap;
    Z8HdfHwJpegCapture small_jpeg_cap;
    uint32_t stock_bytes;
    uint64_t stock_digest;
    uint32_t dcf_bound;
    uint32_t dcf_ticket_gen;
    uint64_t dcf_orig_size;
    char     dcf_path[Z8_HDF_PATH_MAX];
} Z8HdfDeferredJob;

/* Lightweight in-flight stock PhotoDevelop tracker (resize -> thumbnail -> engine -> cleanup) */
typedef struct {
    uint32_t active;
    uint32_t dormant_only;      /* 1 if bypassed/backpressured; no pending JPEG capture */
    uint32_t shot_seq;
    uint64_t context;
    uint64_t outer;
    uint64_t metadata;
    uint64_t main_desc_va;      /* exact Z8_PHOTO_MAIN descriptor VA for Job 1 matching */
    uint64_t thumb_desc_va;     /* exact Z8_PHOTO_THUMBNAIL descriptor VA for Job 5 matching */
    uint64_t preview_desc_va;   /* exact Z8_PHOTO_PREVIEW (1620x1080) descriptor VA for MPF[2] */
    uint64_t small_desc_va;     /* exact Z8_PHOTO_SMALL (640x424) descriptor VA for MPF[1] */
    uint32_t context_word;
    uint32_t outer_word;
    uint32_t card_epoch;
    uint32_t ticket_floor;
    uint32_t want_lut;
    uint32_t want_hdf;
    uint32_t want_grain;
    uint32_t wait_seen;
    uint32_t wait_failed;
    uint32_t thumb_seen;
    uint32_t thumb_result;
    uint32_t main_engine_seen;  /* prevents double-counting if stock retries Job 1 */
    uint32_t job_idx;           /* bound queue[] index or 0xFFFFFFFFu */
    uint32_t defer_idx;         /* bound defer[] Flag Queue index or 0xFFFFFFFFu */
    Z8FilmSimConfig cfg;
    struct z8_photo_snapshot before_border;
} Z8HdfTrackSlot;

/* Bounded ring of closed DCF .JPG events emitted by src-fix37/runtime.c */
typedef struct {
    uint32_t valid;
    uint32_t consumed;
    uint32_t card_epoch;
    uint32_t ticket_gen;
    uint64_t file_size;
    char     path[Z8_HDF_PATH_MAX];
} Z8HdfDcfEvent;

/* Dependency-injected platform/hardware callbacks for 100% shared bare-metal + host testing */
typedef struct {
    void *ctx;
    /* Source RAM reading & mapping */
    z8_photo_read_fn read_ram;
    const uint8_t *(*map_source)(void *ctx, uint64_t dma, uint32_t bytes);
    int  (*clean_dcache)(void *ctx, uint8_t *cpu, uint32_t bytes);
    /* Independent Class 0x24 slab pool (reserve-guarded against Playback 0x5a..0x5f) */
    int  (*alloc_slab)(void *ctx, uint32_t requested, uint32_t min_reserve,
                       struct z8_nfsp_allocation *out);
    void (*release_slab)(void *ctx, struct z8_nfsp_allocation *blk);
    int  (*pool_valid)(void *ctx);
    /* Timing, yielding & state queries */
    uint64_t (*time_us)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    void (*yield)(void *ctx);
    int  (*playback_view_active)(void *ctx);
    int  (*standby_quiesced)(void *ctx);
    uint32_t (*current_ticket_gen)(void *ctx);
    uint32_t (*current_card_epoch)(void *ctx);
    /* Assets & grading (XM6 Core 0 + ARM NEON/LUT) */
    int  (*acquire_assets)(void *ctx, z8_filmsim_assets *out_assets);
    void (*release_assets)(void *ctx);
    /* Optional custom grade callback (if NULL, uses built-in XM6 + ARM NEON pipeline!)
     * Returns: 0 = OK, -2 = hung XM6 DMA (must quarantine slot!), other < 0 = error. */
    int  (*grade_job)(void *ctx, Z8HdfAsyncJob *job,
                      uint8_t *work_ws, uint32_t work_ws_bytes,
                      uint32_t *lut_cache, uint32_t lut_cache_bytes,
                      const z8_filmsim_assets *assets,
                      int (*should_yield_cb)(void *yctx), void *yctx);
    /* Hardware JPEG encode (native 0x40e82090(engine, params))
     * Returns 1 on success and writes *out_bytes, 0 on error. */
    int  (*hw_jpeg_encode)(void *ctx, uint32_t engine_id,
                           const Z8HdfHwJpegCapture *cap,
                           const uint8_t desc40[Z8_PHOTO_DESCRIPTOR_BYTES],
                           uint64_t out_dma, uint8_t *out_cpu, uint32_t out_cap,
                           uint32_t *out_bytes);
    /* Hardware JPEG decode (native 0x40c9bb44(engine, req152), mutex-protected with encode/PB).
     * Decodes baseline 4:2:2 JPEG at in_dma[0..in_bytes) into NV16 desc40.y_dma/uv_dma.
     * Returns 1 on success (optionally writing decoded *out_w, *out_h), 0 on error. */
    int  (*hw_jpeg_decode)(void *ctx, uint32_t engine_id,
                           uint64_t in_dma, uint32_t in_bytes,
                           const uint8_t desc40[Z8_PHOTO_DESCRIPTOR_BYTES],
                           uint32_t *out_w, uint32_t *out_h);
    /* Fast Auto Image Review post-develop XM6 Core 0 grader for FUN_40eade18 output
     * descriptor *(ctx + 0x6560) (supports NV16, NV12, and 10-bit HIF10).
     * Returns 1 if graded on XM6, 0 if skipped/failed. */
    int  (*grade_review_fast)(void *ctx, const Z8HdfReviewFastReq *req);
    /* Native FAT file ops (0x402dd4f8/6c8/78c/558/8e8/9fc/a4c) */
    Z8HdfFileOps file_ops;
    /* Optional telemetry sink override (NULL -> Z8_HDA_TELEM_VA on bare-metal, no-op on host) */
    volatile Z8HdfAsyncTelem *telem_sink;
    /* Optional custom pool slot geometry for host tests (0 -> default 87.375 MiB / 32.77 MiB) */
    uint32_t slot_bytes_override;
    uint32_t work_slab_bytes_override;
    uint32_t playback_reserve_override;
    uint32_t pool_slot_limit; /* 0 -> Z8_HDF_POOL_SLOTS (3) */
} Z8HdfAsyncOps;

/* Master Async Background HDF Engine (allocated in cached kernel heap) */
typedef struct z8_hdf_async_engine {
    uint32_t magic;
    uint32_t lock;
    uint32_t stopped;
    uint32_t recovery_required;
    uint32_t storage_claim; /* nonblocking HIL observer: bit 0 queue, bit 1 commit */
    uint32_t hard_suspend;
    uint32_t playback_priority;
    uint32_t card_epoch_seen;
    uint32_t pool_slot_limit;
    uint32_t slot_bytes;
    uint32_t work_slab_bytes;
    uint32_t playback_reserve_bytes;

    Z8HdfAsyncOps ops;

    /* Independent SDRAM pool */
    Z8HdfPoolSlot slots[Z8_HDF_POOL_SLOTS];
    struct z8_nfsp_allocation work_slab;
    uint32_t work_slab_ready;
    uint32_t pool_growing;

    /* Bounded FIFO task queue */
    Z8HdfAsyncJob queue[Z8_HDF_QUEUE_CAP];
    uint32_t q_head;
    uint32_t q_tail;
    uint32_t q_count;

    /* Zero-RAM overflow burst Flag Queue + reusable staging job descriptor */
    Z8HdfDeferredJob defer[Z8_HDF_DEFER_CAP];
    uint32_t defer_count;
    Z8HdfAsyncJob defer_work_job;

    /* Stock PhotoDevelop tracker */
    Z8HdfTrackSlot track[Z8_HDF_TRACK_SLOTS];

    /* Closed DCF .JPG candidates, validated against the encoder output */
    Z8HdfDcfEvent dcf_ring[Z8_HDF_DCF_RING_CAP];
    uint32_t dcf_write_idx;
    uint32_t playback_yield_events;

    /* Cached telemetry mirror published via plain stores to uncached 0xA1171F400 */
    Z8HdfAsyncTelem telem_shadow;
    uint64_t last_yield_us;
    uint32_t lut_cache_gen;
    uint32_t review_scaler_swap_seq; /* bumped whenever 0x40eae0e4/0x40eae7bc swaps to graded plane */
    Z8HdfReviewFastReq review_fast;
} Z8HdfAsyncEngine;

/* Lifecycle & configuration */
void z8_hdf_async_init(Z8HdfAsyncEngine *eng, const Z8HdfAsyncOps *ops);
void z8_hdf_async_set_playback_priority(Z8HdfAsyncEngine *eng, uint32_t active);
void z8_hdf_async_on_card_change(Z8HdfAsyncEngine *eng, uint32_t new_epoch);
void z8_hdf_async_on_stop(Z8HdfAsyncEngine *eng);

/* Hard pool suspend/resume ONLY for Movie layout switch (new_layout != 0), dormant OFF,
 * or power-off — NEVER called on Photo -> Playback! Returns 0 if 0 B Class 0x24 held,
 * 1 if active draining, 2 if hung-DMA slot remains quarantined. */
uint32_t z8_hdf_async_hard_suspend(Z8HdfAsyncEngine *eng, uint32_t max_wait_ms);
void     z8_hdf_async_hard_resume(Z8HdfAsyncEngine *eng);
void     z8_hdf_async_release_if_dormant(Z8HdfAsyncEngine *eng);
int      z8_hdf_async_is_busy(Z8HdfAsyncEngine *eng);

/* Non-blocking PhotoDevelop hook handlers (ZERO 30-second blocking wait!) */
void z8_hdf_async_on_resize(Z8HdfAsyncEngine *eng, uint64_t ctx,
                            const Z8FilmSimConfig *cfg, uint32_t shot_seq,
                            int want_lut, int want_hdf, int want_grain);
void z8_hdf_async_on_wait(Z8HdfAsyncEngine *eng, uint64_t outer,
                          uint32_t event, uint64_t result);
void z8_hdf_async_on_thumbnail_resize(Z8HdfAsyncEngine *eng, uint64_t outer,
                                      uint64_t result);
/* Returns 1 if enqueued into async FIFO, 0 if cleanly bypassed (backpressure/dormant/error/HIF10). */
int  z8_hdf_async_on_thumbnail(Z8HdfAsyncEngine *eng, uint64_t ctx);
void z8_hdf_async_on_engine_capture(Z8HdfAsyncEngine *eng, uint64_t outer,
                                    uint32_t engine_id, const void *params,
                                    uint32_t engine_slot);
void z8_hdf_async_on_cleanup(Z8HdfAsyncEngine *eng, uint64_t outer);

/* DCF closed .JPG notification from src-fix37/runtime.c */
void z8_hdf_async_notify_dcf_closed(Z8HdfAsyncEngine *eng, const char *path,
                                    uint64_t file_size, uint32_t card_epoch,
                                    uint32_t ticket_gen);

/* Background CPU2 worker step: drains FIFO in capture order, runs XM6/NEON grading,
 * respects Playback priority, encodes HW JPEG & commits atomically to DCF .JPG.
 * Returns 1 if work was performed, 0 if idle or deferred for Playback. */
int  z8_hdf_async_worker_step(Z8HdfAsyncEngine *eng);

/* Auto Image Review priority preemption & safe graded NV16 swap for HDA1 */
int  z8_hdf_async_review_request(Z8HdfAsyncEngine *eng, uint64_t outer);
int  z8_hdf_async_review_should_wait(Z8HdfAsyncEngine *eng, uint64_t outer);
int  z8_hdf_async_review_begin(Z8HdfAsyncEngine *eng, uint64_t outer,
                               const void *original_params, void *local_params,
                               uint32_t *job_idx_out);
void z8_hdf_async_review_end(Z8HdfAsyncEngine *eng, uint32_t job_idx);

/* Auto Image Review post-develop fallback (FUN_40eade18 RAW quick-develop branch) */
uint32_t z8_hdf_async_review_swap_seq(const Z8HdfAsyncEngine *eng);
void     z8_hdf_async_review_note_scaler_swap(Z8HdfAsyncEngine *eng);
int      z8_hdf_async_review_post_grade(Z8HdfAsyncEngine *eng, uint64_t ctx,
                                        const Z8FilmSimConfig *cfg,
                                        int want_hdf, int want_grain);
int      z8_hdf_async_review_fast_step(Z8HdfAsyncEngine *eng);

/* Non-blocking Live Photo PAIRQ barrier: returns 1 if path (or any job if path==NULL)
 * still has an active/queued/flagged HDA1 replacement pending. */
int  z8_hdf_async_path_pending(Z8HdfAsyncEngine *eng, const char *path);

/* Pure-scalar JPEG SOF0 header parser (returns 1 on baseline 8-bit 4:2:2/4:2:0, 0 otherwise). */
int  z8_hdf_parse_sof0(const uint8_t *jpg, size_t len,
                       uint32_t *w_out, uint32_t *h_out, uint32_t *fmt_out);

/* Copy consistent telemetry snapshot (cached, thread-safe) */
void z8_hdf_async_get_telem(Z8HdfAsyncEngine *eng, Z8HdfAsyncTelem *out);

#define Z8_HDF_MPF_MAX_ENTRIES 4u

typedef struct {
    uint32_t attr;              /* MPF entry attribute (bits 0..23 = MP type code) */
    uint32_t orig_size;         /* original MPF[k] byte length in stock .JPG */
    uint64_t orig_abs_off;      /* original MPF[k] absolute file offset in stock .JPG */
    uint32_t orig_prefix_len;   /* caller-probed SOI+APP* prefix bytes in orig MPF[k] */
    uint32_t new_pad_bytes;     /* zero-pad bytes written immediately before MPF[k] */
    uint32_t new_size;          /* final MPF[k] byte length written to staged .HTM */
    uint32_t graded_skip;       /* leading SOI+APP* bytes skipped in graded_data */
    uint32_t graded_len;        /* total byte length of graded_data (0 = copy original verbatim) */
    const uint8_t *graded_data; /* graded secondary JPEG buffer or NULL */
} Z8HdfMpfSubEntry;

typedef struct {
    uint32_t entry_count;       /* total MPF images (0 if no MPF, 1..Z8_HDF_MPF_MAX_ENTRIES) */
    uint32_t sub_count;         /* trailing sub-entries parsed (entry_count - 1 when >= 2) */
    uint32_t replaced_mask;     /* bit s set when sub[s] is replaced with graded_data */
    int      align512;          /* 1 if original MPF[1] used 512-byte alignment after MPF[0] */
    size_t   total_tail_bytes;  /* total bytes emitted after graded_main */
    uint64_t trailing_orig_off; /* any trailing bytes after last MPF sub-entry */
    size_t   trailing_len;
    Z8HdfMpfSubEntry sub[Z8_HDF_MPF_MAX_ENTRIES]; /* sub[0] = MPF[1], sub[1] = MPF[2], ... */
} Z8HdfMpfSplicePlan;

/* Standalone EXIF/MPF/Thumbnail-preserving JPEG container splicer (also directly unit-testable):
 * Reads original JPEG header/APPn markers from orig_hdr[0..orig_hdr_len), updates IFD1
 * thumbnail in-place (if new_thumb fits <= orig_thumb_len), updates APP2 MPF entry 0 size
 * & entry 1 offset (if MPF present and trailing MPF preview exists), and returns the exact
 * header bytes to emit before graded_scan[scan_skip..graded_len).
 * Returns 0 on success, negative on malformed JPEG. */
int  z8_hdf_prepare_spliced_jpeg_header(uint8_t *hdr_buf, size_t hdr_len,
                                        size_t orig_total_size,
                                        const uint8_t *graded_main, size_t graded_main_len,
                                        const uint8_t *graded_thumb, size_t graded_thumb_len,
                                        size_t *out_hdr_prefix_len,
                                        size_t *out_graded_main_skip,
                                        size_t *out_orig_mpf_tail_off,
                                        size_t *out_orig_mpf_tail_len);

/* Extended APP2 MPF splicer supporting graded secondary MPF[1] (640x424) and MPF[2] (1620x1080)
 * replacement while preserving each sub-image's original APP1 header and 512-byte alignment.
 * When mpf_plan is NULL or has no graded_data populated, behaves identically to the base splicer. */
int  z8_hdf_parse_mpf_plan(const uint8_t *hdr_buf, size_t hdr_len,
                           size_t orig_total_size, Z8HdfMpfSplicePlan *plan);

int  z8_hdf_prepare_spliced_jpeg_header_ex(uint8_t *hdr_buf, size_t hdr_len,
                                           size_t orig_total_size,
                                           const uint8_t *graded_main, size_t graded_main_len,
                                           const uint8_t *graded_thumb, size_t graded_thumb_len,
                                           Z8HdfMpfSplicePlan *mpf_plan,
                                           size_t *out_hdr_prefix_len,
                                           size_t *out_graded_main_skip,
                                           size_t *out_orig_mpf_tail_off,
                                           size_t *out_orig_mpf_tail_len);

#endif /* Z8_HDF_ASYNC_H */
