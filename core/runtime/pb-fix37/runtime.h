/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef PB_RUNTIME_H
#define PB_RUNTIME_H
#include <stdint.h>
#include <stdatomic.h>
#include "native_ui.h"
#include "preview.h"
#include "sync.h"
#include "native_sync.h"
#define PB_MAGIC 0x50425549u
typedef struct PbRuntime {
    uint32_t magic,bytes;
    _Atomic uint32_t key,media_epoch,shutdown,key_epoch,start_request;
    _Atomic uint32_t journal_lock;
    _Atomic uint64_t gate;
    uint32_t started,error,polls,current_id;_Atomic uint32_t cache_valid;uint32_t blocked_key_epoch;
    uint32_t lookup_count,lookup_error,frames,playing,last_frame,restores;
    uint32_t key_presses,delete_success,protect_success,journal_drops;
    uint8_t previous_keys[128];
    LiveManifest manifest;
    char native_path[64],directory[64];
    uint64_t photo_size,start_us,preview_size;
    int32_t preview_fd;
    LpPreview preview;
    LiveSyncJournal journal;
    LiveNativeSync sync;
    void *settings;
    PbNativeDisplay display;
    FxDemoScene scene;
    FxSceneCommand commands[8];
    uint8_t *i420,*pixels;   /* PB_PREVIEW_FRAME_BYTES / PB_SCENE_DATA_BYTES, separate heap blocks */
    void *stack;
    uint8_t task[32];
    uint32_t gc_attempted;
    int32_t gc_result;
    uint32_t cached_id;
    _Atomic uint32_t render_request,ui_leaving;
    uint32_t ui_polls,ui_presented,ui_detached,ui_render_error,rendered_frames;
    uint32_t consumed_rec,after_leave_requests;
    uint32_t ui_state_calls,ui_state_detached;
    /* UI-owned projection; prior field offsets stay unchanged. */
    FxDemoScene badge_scene;
    FxSceneCommand badge_commands[6];
    uint32_t badge_pose;_Atomic uint32_t badge_blocked;uintptr_t badge_backing;
    uint64_t compose_epoch;
    /* v37, appended: earlier offsets unchanged. */
    LpClip clip;                 /* preview pictures inside the Live MOV */
    uint8_t *jpeg;LpJpeg *decoder;
    uint32_t clip_mode,decode_errors,badge_heals;
    _Atomic uint32_t standby_pause;
    uint64_t last_key_us,badge_present_us;
    /* preview sound through the stock audio application service */
    struct { uint64_t link[3],callback;uint32_t id,pad;void *payload;uint64_t ctx; } audio_msg;
    _Alignas(8) uint8_t audio_payload[0x20];
    _Atomic uint32_t audio_ack;
    uint32_t audio_stage,audio_stop,audio_bytes,audio_errors,audio_plays;
    uint64_t audio_t;
    /* card-slot (appended): media change resets the delete/protect sync session. */
    _Atomic uint32_t sync_reset;uint32_t sync_resets;
    /* v52 audio admission diagnostics; worker-owned, no GUI/card blocking. */
    uint32_t audio_waits,audio_skipped,audio_reason,audio_source_frames;
    uint32_t audio_pending;
    _Atomic uint32_t audio_gate; /* bit0 native hold, bit1 owns PCM/service */
    uint32_t audio_stop_retries;
    _Atomic uint32_t audio_request_gate;
    /* one-MOV: stock movie player bridge */
    _Atomic uint32_t nb_request,nb_stage;
    uint32_t nb_photo,nb_movie,nb_starts,nb_returns,nb_redirects,nb_view,nb_cur,nb_stats;
    uint32_t nb_w,nb_h,nb_bit,nb_fail;
    uintptr_t nb_node;
    uint64_t nb_idle_us;
    uint32_t nb_cleanups,nb_refused;
    _Alignas(8) uint8_t nb_info[0x48];
    char nb_from[64],nb_to[64];
    /* v61: cached pairing and DCF ownership are scoped to one media epoch. */
    uint32_t lookup_epoch,nb_epoch;
    uint64_t lookup_us;
    _Atomic uint32_t pair_lock;
    uint32_t nb_card_epoch;_Atomic uint32_t card_epoch[2];
    /* v71r5: negative lookup cache scoped to (id, media_epoch). */
    _Atomic uint32_t neg_cached_id,neg_cached_epoch;
    /* MP02: Android Motion Photo embedded MOV tail playback (appended; prior offsets unchanged). */
    struct { uint32_t base,len,w,h; } mp_clip;
    struct { _Atomic uint32_t key; uint32_t epoch,base,len,pos; } mp_handles[8];
} PbRuntime;
PbRuntime *pb_runtime_get(void);
int pb_audio_handoff(void); /* nonblocking close admission + query ownership */
uint32_t pb_get_key(void);
void pb_set_key(uint32_t key);
uint32_t pb_key_notify(const uint8_t *);
uint64_t pb_key_decode_wrap(const uint8_t *,uintptr_t,uintptr_t);
uint32_t pb_ui_poll_wrap(void *);
uint32_t pb_ui_wait_wrap(void);
void pb_ui_leave(void);
void pb_ui_state_notify(void);
void pb_boot(void);
void pb_system_notify(const void *);
uint32_t pb_delete_wrap(uint32_t,uint32_t);
uint32_t pb_protect_wrap(void *,uint32_t);
uint32_t pb_close_wrap(int32_t);
uint32_t pb_read_wrap(int32_t,void *,uint32_t,uint32_t *);
uint32_t pb_seek32_wrap(int32_t,int32_t,uint32_t,uint32_t *);
uint32_t pb_seek64_wrap(int32_t,int64_t,uint32_t,uint64_t *);
#endif
