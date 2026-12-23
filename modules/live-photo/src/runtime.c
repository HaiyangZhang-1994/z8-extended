/* SPDX-License-Identifier: GPL-3.0-only */
/* QEMU-only best-effort integration. Snapshot group A is an assumption on
 * hardware and an emulator-defined observable in this private QEMU build. */
#include <string.h>
#include "runtime.h"
#include "ui/live_ui.h"
#include "capture/native_capture.h"
#include "codec/live_transaction.h"
#include "codec/native_files.h"
#include "codec/pair_journal.h"
#include "codec/preview_writer.h"
#include "filmsim_runtime.h"
#include "z8_p0_dcf_cap.h"
#include "z8_diag_d1.h"
#include "z8_nf_shared.h"
#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST)
#define LIVE_EXT_SEC __attribute__((section(".ext_menu"),noinline,minsize))
#else
#define LIVE_EXT_SEC __attribute__((noinline))
#endif
/* Frozen V70/V71 Wave5 EV_DIAG3 & close-diag telemetry hooks. */
void live_encoder_diag_timings(const live_encoder *e,
 uint16_t *avg_in_us,uint16_t *avg_wait_us,uint16_t *avg_out_us,uint16_t *avg_parse_us,
 uint32_t *direct_cnt,uint32_t *retrig_cnt);
uint32_t live_encoder_diag_close(const live_encoder *e);
#define FN(a,t) ((t)(uintptr_t)(a))
#define LOAD(p) __atomic_load_n((p),__ATOMIC_ACQUIRE)
#define STORE(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)
static __attribute__((noinline,minsize)) struct live_runtime *state(void) {
 struct live_runtime *r=live_ui_engine_get();
 return r && r->magic==LIVE_RUNTIME_MAGIC && r->size==sizeof(*r)?r:0;
}
__attribute__((minsize))
struct live_cont_state *la_stream_cont(struct live_stream *s) {
 if(!s)return 0;
 struct live_runtime *r=(struct live_runtime *)((uint8_t *)s-offsetof(struct live_runtime,stream));
 return LOAD(&r->cont);
}
static __attribute__((noinline,minsize)) struct live_cont_state *cont_enabled(const struct live_runtime *r) {
 struct live_cont_state *cs=LOAD(&r->cont);
 return live_cont_enabled(cs)?cs:0;
}
static __attribute__((noinline,minsize)) uint64_t now_us(void) {
 uint64_t n,f;__asm__ volatile("isb; mrs %0,cntpct_el0; mrs %1,cntfrq_el0":"=r"(n),"=r"(f)::"memory");
 return f?n/f*1000000+(n%f)*1000000/f:0;
}
static __attribute__((noinline,minsize)) void rt_log(struct live_stream *s,uint64_t t,uint32_t type,uint32_t a,uint64_t b) {
 live_log(s,t,type,a,b);
}
/* V71.7-r9: Load irq_timestamp BEFORE sampling now_us() (with isb) and treat
 * t <= lv as fresh (0 us age). Reading now_us() before LOAD(irq_timestamp)
 * allowed a concurrent C0 IRQ or CPU0 preemption to make lv > t, falsely
 * evaluating lv_on=0 and tearing down/restarting the warm audio ring. */
static __attribute__((noinline,minsize)) int live_lv_active(const struct live_runtime *r,uint64_t *now_out) {
 uint64_t lv=LOAD(&r->capture.irq_timestamp);
 uint64_t t=now_us();
 if(now_out)*now_out=t;
 return lv!=0u && (t<=lv || t-lv<UINT64_C(1500000));
}
__attribute__((minsize))
void live_requested_set(uint32_t on) {
 struct live_runtime *r=state();if(!r)return;
 STORE(&r->requested,!!on);la_request(&r->capture,!!on);
 if(on && r->stream.tune.audio)STORE(&r->audio_warm,1u);
}
/* V71.7-r8/r13: 1 from full shutter press through active Live post-roll(s).
 * Model 2A drops review_gate==2u delay while still deferring FilmSim photo0
 * across all overlapping active post-rolls and queued presses. */
__attribute__((minsize))
int live_runtime_post_roll_active(void) {
 struct live_runtime *r=state();
 if(!r)return 0;
 struct live_cont_state *cs=cont_enabled(r);
 if(cs) {
  return live_cont_post_rolls(cs)>0u ||
         LOAD(&cs->press_head)!=LOAD(&cs->press_tail) ||
         LOAD(&r->review_gate)==1u;
 }
 return LOAD(&r->stream.job)==1u ||
        LOAD(&r->capture.press_mailbox)!=0u ||
        LOAD(&r->review_gate)!=0u;
}
static __attribute__((noinline,minsize)) int live_bg_copy_active(void) {
 return (LIVE_TWIN->magic==LIVE_TWIN_MAGIC && LOAD(&LIVE_TWIN->state)==2u) ||
        (LIVE_PAIR_Q->magic==LIVE_PAIR_Q_MAGIC && LOAD(&LIVE_PAIR_Q->active)!=0u);
}
static int live_storage_primary_100live(void) {
 return live_storage_target_get()!=2u;
}
/* Z8 C3.11 DCF directory filter hook at 0x4086bd9c (DcfDirInfo::parseFromFatEnt).
 * Rejects NNNLIVE_ (e.g. DCIM/100LIVE_) from Nikon DCF Playback/Delete All while
 * keeping raw FAT intact for iPhone/Mac card readers. */
__attribute__((section(".live_extra"),noinline,minsize))
uint32_t live_dcf_dir_filter(const char *s,uint32_t len) {
 if(s && len==5u && s[0]=='L' && s[1]=='I' && s[2]=='V' && s[3]=='E' && s[4]=='_')return 0u;
 return FN(0x40873720,uint32_t (*)(const char *,uint32_t))(s,len);
}
static __attribute__((noinline,minsize)) int live_ready_for_shutter(
 const struct live_runtime *r,const struct live_cont_state *raw_cs,
 const struct live_cont_state *cs,uint32_t phase) {
 if(!LOAD(&r->requested) || LOAD(&r->shutdown) || LOAD(&r->standby_pause) ||
    LOAD(&r->crumb_pad) || LOAD(&r->audio_warm) ||
    (phase!=LA_READY && phase!=LA_WARM))
  return 0;
 if(cs)return live_cont_can_accept(cs);
 return LOAD(&r->capture.requested)!=0u &&
        !(raw_cs && (LOAD(&raw_cs->active_tier)-1u)<=1u) &&
        !LOAD(&r->stream.job) && !LOAD(&r->review_gate) &&
        !LOAD(&r->capture.press_mailbox) && !live_bg_copy_active();
}
__attribute__((minsize))
uint32_t live_status(void) {
 struct live_runtime *r=state();if(!r)return LIVE_ERROR;
 uint32_t p=LOAD(&r->capture.phase),v=LOAD(&r->requested)?LIVE_REQUESTED:0;
 struct live_cont_state *raw_cs=LOAD(&r->cont);
 struct live_cont_state *cs=live_cont_enabled(raw_cs)?raw_cs:0;
 if(live_ready_for_shutter(r,raw_cs,cs,p)) {
  if(p==LA_READY)v|=LIVE_READY;
  if(p==LA_WARM)v|=LIVE_WARM;
  v|=(LOAD(&r->ch2_pad)&15u)<<LIVE_PROGRESS_SHIFT;
 } else if(!LOAD(&r->shutdown) && !LOAD(&r->standby_pause) && !LOAD(&r->crumb_pad) &&
           !(cs && LOAD(&cs->power_abort)) &&
           (!LOAD(&r->audio_warm) || (!r->audio_error && r->audio.active))) {
  /* V71.3/V71.7-r17: show filling 0..11 ring when not ready; NEVER 12u so icon never draws Ready. */
  uint32_t prog=LOAD(&r->ch2_pad)&15u;
  if(prog>11u)prog=11u;
  v|=prog<<LIVE_PROGRESS_SHIFT;
 }
 /* V71.7-r29: In Model 2A, spin LIVE only after real exposure confirmation (EV_C0 /
  * shutter / still resize / ticket) or active mux/twin copy so AF-S white-box blocks stay calm. */
 if((cs ? live_cont_has_confirmed_work(cs)
        : (p==LA_POST || (p==LA_FROZEN && LOAD(&r->stream.job)!=4u) || p==LA_ENCODING ||
           LOAD(&r->capture.press_mailbox)!=0u)) ||
    (LIVE_TWIN->magic==LIVE_TWIN_MAGIC && LOAD(&LIVE_TWIN->state)==2u))v|=LIVE_BUSY;
 if(LOAD(&r->task_error) || p==LA_FAILED)v|=LIVE_ERROR;
 return v;
}
__attribute__((minsize))
void live_runtime_event(uint32_t event) {
 struct live_runtime *r=state();if(!r)return;
 struct live_cont_state *cs=LOAD(&r->cont);
 /* v71.7-r13/r17: ev=14 (BSSendPowerDownDone) aborts multi-job backlog cleanly without
  * latching irreversible shutdown; ev=8 is a non-blocking no-op (standby_pause stays set
  * until ev=15 calls live_runtime_standby_resume()). */
 if(event==14u){
  if(cs)STORE(&cs->power_abort,1u);
  if(live_stream_abort_pending_job(&r->stream))
   rt_log(&r->stream,now_us(),EV_MUX_ABORT,14u,0);
  return;
 }
 if(event==8u)return;
 if(event==15u){if(cs)STORE(&cs->power_abort,0u);return;}
 /* v71.6/v71.7 hotfix: ev=16 (BSWaitEnableSuspend) fires during normal cold boot
  * NonReleasePhase (~1.75s on real Z8) — NEVER latch shutdown or stop FilmSim! */
 if(event==24u){
  live_requested_set(0);
  (void)live_stream_abort_pending_job(&r->stream);
  __atomic_add_fetch(&r->card_epoch,1,__ATOMIC_RELAXED);
  la_cancel(&r->capture);filmsim_runtime_on_card_change();
 }
}
__attribute__((minsize))
void live_irq_notify(uint32_t event,uint64_t status) {
 struct live_runtime *r=state();if(r)la_irq_signal(&r->capture,event,status,now_us());
}
__attribute__((minsize))
void live_exposure_confirm_notify(void) {
 struct live_runtime *r=state();if(!r)return;
 struct live_cont_state *cs=LOAD(&r->cont);
 if(cs)__atomic_add_fetch(&cs->exp_signal_epoch,1u,__ATOMIC_ACQ_REL);
}
static __attribute__((noinline,minsize)) void live_press_notify_cont(struct live_runtime *r,struct live_cont_state *cs,uint64_t now) {
 if(!live_ready_for_shutter(r,cs,cs,LOAD(&r->capture.phase))) {
  r->stream.ignored_presses++;return;
 }
 uint32_t prev_rg=__atomic_exchange_n(&r->review_gate,1u,__ATOMIC_ACQ_REL);
 uint32_t floor=LOAD(&r->ticket_generation);
 uint32_t exp_tok=LOAD(&r->capture.cancel_epoch)+LOAD(&cs->exp_signal_epoch);
 if(live_cont_press_push(cs,now,floor,exp_tok)) {
  uint64_t z=0u;
  (void)__atomic_compare_exchange_n(&r->capture.press_mailbox,&z,now,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
  STORE(&r->press_ticket_floor,floor);
  STORE(&r->review_gate,2u);
 } else {
  STORE(&r->review_gate,prev_rg?2u:0u);
  r->stream.ignored_presses++;
 }
}
__attribute__((minsize))
void live_press_notify(void) {
 z8_diag_on_photo_press();
 struct live_runtime *r=state();
 if(!r||!livephoto_is_module_loaded())return;
 live_shutter_diag(0u,0u);
 __atomic_add_fetch(&r->full_presses,1,__ATOMIC_RELAXED);
 uint64_t now=now_us();
 uint32_t phase=LOAD(&r->capture.phase);
 rt_log(&r->stream,now,EV_PRESS,phase,LOAD(&r->stream.job));
 struct live_cont_state *raw_cs=LOAD(&r->cont);
 if(live_cont_enabled(raw_cs)){live_press_notify_cont(r,raw_cs,now);return;}
 if(!live_ready_for_shutter(r,raw_cs,0,phase)){r->stream.ignored_presses++;return;}
 /* Publish the review gate before the press mailbox. ARMING cannot be
  * cleared by the worker, including its exchange(mailbox,0)->job1 gap. */
 uint32_t idle=0;
 if(!__atomic_compare_exchange_n(&r->review_gate,&idle,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
  r->stream.ignored_presses++;return;
 }
 if(la_full_press(&r->capture,now)){
  STORE(&r->press_ticket_floor,LOAD(&r->ticket_generation));
  STORE(&r->review_gate,2u);
 }else{
  STORE(&r->review_gate,0u);
  r->stream.ignored_presses++;
 }
}
/* Only the native auto-review slot1c consumer at 0x40407f84 is redirected here.
 * Leave Nikon's pending flag and payload untouched while our post-roll is
 * still being collected. Manual playback transitions never use this hook. */
__attribute__((minsize))
uint32_t live_review_pop(uint32_t slot,void **payload) {
 if(slot==0x1cu){
  const volatile Z8P0DcfCapMbox *dc=z8_p0_dcf_cap_mbox();
  if(LOAD(&dc->c0.magic)==Z8_P0_DCF_CAP_MAGIC && LOAD(&dc->c0.arm_active)!=0u){
   void *discard=0;
   (void)FN(0x403deca8,uint32_t (*)(uint32_t,void **))(slot,&discard);
   return 0u;
  }
 }
 struct live_runtime *r=state();
 if(slot==0x1cu && r && LOAD(&r->review_gate)){
  uint32_t setting=FN(0x403ec398,uint32_t (*)(uint32_t))(0x02000408u);
  if(setting==1u || setting==2u){r->review_deferrals++;return 0;}
 }
 return FN(0x403deca8,uint32_t (*)(uint32_t,void **))(slot,payload);
}
/* Sole Live worker, after stream_step and clip_audio. A frozen video still
 * awaiting its final PCM must not lose RX to the native picture-review view.
 * Rejected/cancelled/failed clips also release review through this path. */
static __attribute__((noinline,minsize)) void live_review_step(struct live_runtime *r) {
 struct live_cont_state *cs=cont_enabled(r);
 if(cs) {
  if(LOAD(&r->review_gate)!=2u ||
     LOAD(&cs->press_head)!=LOAD(&cs->press_tail) ||
     live_cont_post_rolls(cs)>0u)return;
 } else {
  if(LOAD(&r->review_gate)!=2u || LOAD(&r->capture.press_mailbox) ||
     LOAD(&r->stream.job)==1u || LOAD(&r->audio_phase)==1u)return;
 }
 uint32_t active=2u;
 (void)__atomic_compare_exchange_n(&r->review_gate,&active,0u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static int live_try_encode(struct live_runtime *r);
static void live_twin_step(struct live_runtime *r);
static LIVE_EXT_SEC void live_pair_q_step(struct live_runtime *r);
static LIVE_EXT_SEC void live_pair_journal_rt_step(struct live_runtime *r);
static __attribute__((noinline,minsize)) void crumb(struct live_runtime *r,uint64_t t,uint32_t type,uint32_t a,uint64_t b);
/* Same current-view ABI as the playback module: native getters 40393f6c /
 * 40393f28 read +54 / +d0. View 2 owns both stock playback and REC preview.
 * Do not wait for Wave5 bring-up to stop the microphone: REC never calls it. */
static __attribute__((noinline,minsize)) int live_playback_view(void) {
 uintptr_t p=*(volatile uintptr_t *)(uintptr_t)UINT64_C(0xa032280c8);
 if((p&7u) || p<UINT64_C(0xa00000000) || p>UINT64_C(0xa40000000)-0x110u)return 0;
 return *(volatile uint32_t *)(p+0x54u)==2u;
}
/* Real Photo Playback carves PBPRCMXM subpools 0x5a..0x5f (0xa03f31a6c != 0);
 * transient post-shutter Auto Image Review sets view==2 with 0xa03f31a6c==0. */
static __attribute__((section(".r463_ext.hdf"),noinline,minsize)) int live_real_playback_active(void) {
 return live_playback_view() && *(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31a6c)!=0u;
}
/* Optional FilmSim class-0x24 coordination (enabled when linked with FilmSim). */
#ifndef LIVE_FILMSIM_POOL_HOOKS
#define filmsim_runtime_pool_suspend()    (0u)
#define filmsim_runtime_pool_resume()     ((void)0)
#define filmsim_runtime_playback_enter()  ((void)0)
#define filmsim_runtime_playback_exit()   ((void)0)
#define filmsim_runtime_async_is_busy()   (0)
#define filmsim_hda_path_pending(p)       (0)
#define filmsim_async_notify_dcf_closed(p, s, e, g) ((void)(p), (void)(s), (void)(e), (void)(g))
#else
extern int filmsim_hda_path_pending(const char *path);
#endif

__attribute__((section(".r463_ext.hdf"),noinline,minsize))
uint32_t live_ticket_generation_now(void) {
 struct live_runtime *r=state();
 return r ? LOAD(&r->ticket_generation) : 0u;
}

__attribute__((section(".r463_ext.hdf"),noinline,minsize))
uint32_t live_card_epoch_now(void) {
 struct live_runtime *r=state();
 return r ? LOAD(&r->card_epoch) : 0u;
}
/* Stock Wave5 bring-up hook (0x402f2d58), caller task: give Wave5 back to movie/playback.
 * crumb_pad is a pinned spare word: 0=running, 1=stock hold, 2=handoff pending,
 * 3=worker released its stream block. The worker alone owns capture.descriptor. */
extern uint32_t live_pb_dec_res_stock(uint32_t width, uint32_t height);
LIVE_EXT_SEC
uint32_t live_pb_dec_res_wrap(uint32_t width, uint32_t height) {
 uint32_t r = live_pb_dec_res_stock(width, height);
#if !defined(LIVE_HOST_TEST)
 if (r == 3u && !z8_nf_is_safe_bypass()) return 2u;
#else
 if (r == 3u) return 2u;
#endif
 return r;
}
__attribute__((section(".live_extra"),noinline,minsize))
void live_w5_bringup_notify(uint32_t client) {
 struct live_runtime *r=state();if(!r)return;
 {
  uint32_t dc0=live_encoder_diag_close(&r->stream.encoder);
  uint64_t wb=(uint64_t)(LOAD(&r->stream.job)&0xffffu)
   |((uint64_t)(dc0&0xffffu)<<16)
   |((uint64_t)(dc0&0xffff0000u)<<16);
  crumb(r,now_us(),EV_W5,client,wb);
 }
 if(client==4u)return;
 /* Keep a second stock caller from retaining a pointer into the pool that the
  * first caller is about to free. This lock is cached runtime RAM, not W5 pool RAM. */
 uint32_t unlocked=0u;uint64_t lock_t=now_us();
 while(!__atomic_compare_exchange_n(&r->stock_handoff_lock,&unlocked,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
  unlocked=0u;
  if(now_us()-lock_t>=6000000u){crumb(r,now_us(),EV_MODE,6u,0);return;}
  FN(0x40187b00,int32_t (*)(uint32_t))(2);
 }
 /* Exclude worker resume throughout both slot drains.
  * C 4.67: client==0xf9u is Photo->Playback (carves 0x5a..0x5f without destroying cls 0x24):
  * assert Playback priority on Async HDF (0 ms wait!) instead of hard-suspending HDF! */
 if(client==0xf9u) filmsim_runtime_playback_enter();
 else (void)filmsim_runtime_pool_suspend();
 /* Inhibit the next worker step before preempt drops its release_req handshake.
  * V71.3 Defect 3A: immediately abort any pending pre-mux job (2 -> 4) so
  * mux_worker never opens SD files during handoff and worker frees Class 0x24
  * (< 50 ms) without hitting the timeout.
  * V71.5: widen wait window to 3.0 s; on timeout NEVER overwrite crumb_pad back
  * to 1u (keep 2u persistently until worker drains and live_deferred_dispose
  * completes dispose + 3->1), and still force-dispose encoder if worker already
  * released video buffers. */
 uint64_t loops0=LOAD(&r->stream.diag.loops);
 STORE(&r->crumb_pad,2u);
 if(live_stream_abort_pending_job(&r->stream))
  rt_log(&r->stream,now_us(),EV_MUX_ABORT,client,2u);
 live_encoder_preempt(&r->stream.encoder,client);
 uint64_t t0=now_us();
 while(LOAD(&r->task_started) && LOAD(&r->crumb_pad)==2u && now_us()-t0<3000000u)
  FN(0x40187b00,int32_t (*)(uint32_t))(1);
 /* An initial encoder allocation may have entered before hold=2 and published
  * hw after the first preempt. ACK guarantees that path is now finished. */
 int dispose_rc=-7;
 int acked=(LOAD(&r->crumb_pad)==3u);
 int enc_quiet=acked || (LOAD(&r->stream.diag.loops)>=loops0+2u &&
                         !r->capture.descriptor && !LOAD(&r->stream.job) &&
                         LOAD(&r->capture.phase)==LA_OFF);
 if(enc_quiet){
  live_encoder_preempt(&r->stream.encoder,client);
  /* The worker has stopped touching the encoder and every stream buffer.
   * Only a clean native close permits returning the two persistent pool blocks. */
  dispose_rc=live_encoder_dispose(&r->stream.encoder);
 }
 /* b: low32=pending, bits 32..39=-dispose_rc, bits 40..47=eos_miss, bits 48..55=close_fail_stage. */
 uint32_t pending=LOAD(&r->crumb_pad)|(!!r->audio.active<<8)|
  (!!r->audio.descriptor<<9)|(LOAD(&r->audio_z8.phase)<<16);
 uint32_t dc1=live_encoder_diag_close(&r->stream.encoder);
 uint64_t mb=(uint64_t)pending
  |((uint64_t)((uint32_t)(-dispose_rc)&0xffu)<<32)
  |((uint64_t)(dc1&0xffu)<<40)
  |((uint64_t)((dc1>>24)&0xffu)<<48);
 crumb(r,now_us(),EV_MODE,dispose_rc==0?3u:4u,mb);
 /* Start the resume epoch after the hook wait. Only downgrade 3 -> 1 on clean
  * ACK; on timeout keep crumb_pad==2u so live_encode_cancel() stays latched. */
 STORE(&r->vpad,(uint32_t)(now_us()/1000u));
 if(acked)STORE(&r->crumb_pad,1u);
 STORE(&r->stock_handoff_lock,0u);
}
static __attribute__((section(".r463_ext.handoff"),noinline,minsize)) void live_handoff_if_pool(uint32_t tag) {
 struct live_runtime *r=state();
 if(!r){(void)filmsim_runtime_pool_suspend();return;}
 struct live_cont_state *cs=LOAD(&r->cont);
 if(live_encoder_has_pool(&r->stream.encoder) ||
    r->capture.descriptor || r->stream.fr_desc || LOAD(&r->stream.job) ||
    live_cont_has_work(cs) || live_bg_copy_active()){
  r->w5_mirror.handoffs++;
  live_w5_bringup_notify(tag);
 } else {
  uint32_t free_lock=0u;
  uint64_t start=now_us();
  while(!__atomic_compare_exchange_n(&r->stock_handoff_lock,&free_lock,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
   free_lock=0u;
   if(now_us()-start>=6000000u){crumb(r,now_us(),EV_MODE,6u,tag);return;}
   FN(0x40187b00,int32_t (*)(uint32_t))(2);
  }
  uint32_t prc=filmsim_runtime_pool_suspend();
  if(prc!=0u)crumb(r,now_us(),EV_MODE,6u,((uint64_t)tag<<32)|prc);
  /* Even when Live is OFF / holds no pool, latch hold=1 so worker cannot race
   * BE_LV clearing and call filmsim_runtime_pool_resume() prematurely. */
  uint32_t expected=0u;
  STORE(&r->vpad,(uint32_t)(now_us()/1000u));
  (void)__atomic_compare_exchange_n(&r->crumb_pad,&expected,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
  STORE(&r->stock_handoff_lock,0u);
 }
}
static __attribute__((section(".r463_ext.hdf"),noinline,minsize)) void live_handoff_photo_pb(uint32_t tag) {
 struct live_runtime *r=state();
 if(!r){filmsim_runtime_playback_enter();return;}
 struct live_cont_state *cs=LOAD(&r->cont);
 if(live_encoder_has_pool(&r->stream.encoder) ||
    r->capture.descriptor || r->stream.fr_desc || LOAD(&r->stream.job) ||
    live_cont_has_work(cs) || live_bg_copy_active()){
  r->w5_mirror.handoffs++;
  live_w5_bringup_notify(0xf9u);
 } else {
  /* Zero-freeze Photo -> Playback: assert Playback priority on Async HDF immediately
   * without blocking on stock_handoff_lock or draining the independent HDF pool! */
  filmsim_runtime_playback_enter();
  uint32_t expected=0u;
  STORE(&r->vpad,(uint32_t)(now_us()/1000u));
  (void)__atomic_compare_exchange_n(&r->crumb_pad,&expected,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
  (void)tag;
 }
}
/* v69/v71.3/v71.7-r17/C4.67 HangFix Layer 1 + 1B:
 * - Photo -> Playback (new_layout == 0 && new_sub != 0): ZERO-FREEZE live_handoff_photo_pb()!
 * - Photo -> Movie (new_layout != 0, BE_LV == 0): full hard suspend returning 100% Class 0x24. */
__attribute__((section(".live_extra"),minsize,noinline))
uint32_t live_layout_switch_wrap(const void *req) {
 if(req && *(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03f31a68)==0u) {
  uint32_t new_layout=*(const uint32_t *)req;
  uint8_t new_sub=((const uint8_t *)req)[4];
  uint8_t cur_sub=*(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31a6c);
  if(new_layout==0u && new_sub!=0u && cur_sub==0u)
   live_handoff_photo_pb(0xf9u);
  else if(new_layout!=0u && *(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03b71788)==0u)
   live_handoff_if_pool(0xfeu);
 }
 return FN(0x410463e4,uint32_t (*)(const void *))(req);
}
/* v71.5/v71.7-r17/C4.67 HangFix Layer 1C: 0x40f81680 (BL 0x41046ef8 -> 0x41045e08) carves 647.55 MiB
 * subpools 0x5a..0x5f directly from Class 0x24 while Async HDF holds >= 768 MiB contiguous reserve.
 * Uses zero-freeze live_handoff_photo_pb() so Playback opens immediately after bursts! */
uint32_t live_subpool_carve_wrap(void);
__attribute__((noinline,minsize))
uint32_t live_subpool_carve_wrap(void) {
 if(*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03f31a68)==0u &&
    *(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31a6c)==0u)
  live_handoff_photo_pb(0xfbu);
 return FN(0x41046ef8,uint32_t (*)(void))();
}
/* v71.5 PB Bounce Fix (Mechanism B): while already in Photo Playback (view=2,
 * owner=1) and pb_state0 is still blocked waiting for PhotoDevelop/DCF before
 * any playback page has mounted (0x403dbdb4() == NULL), swallow KEY_PLAYBACK on
 * arbiter slot 0x2b (0x42ac31b8 -> 0x403917e8) so pressing Playback immediately
 * after shutter (Image Review ON or double-press) does not cancel Playback and
 * bounce back to Shooting LV. Half-press shutter uses a separate arbiter slot
 * and remains instant. */
uint32_t live_pb_arbiter_exit_wrap(void *ctx);
__attribute__((noinline,minsize))
uint32_t live_pb_arbiter_exit_wrap(void *ctx) {
 uintptr_t v=*(volatile uintptr_t *)(uintptr_t)UINT64_C(0xa032280c8);
 if(!(v&7u) && v>=UINT64_C(0xa00000000) && v<=UINT64_C(0xa40000000)-0x110u &&
    *(volatile uint32_t *)(v+0x54u)==2u && *(volatile uint32_t *)(v+0xd0u)==1u &&
    !FN(0x403dbdb4,uintptr_t (*)(void))())
  return 0u;
 return FN(0x403917e8,uint32_t (*)(void *))(ctx);
}
/* v69 HangFix Layer 2A: MOVS playback buffer allocator (0x40711da4 -> 0x4104d264,
 * immediately before 0x40711da8 0x41046f84->0x41047014 & 0x40711db8 0x410463e4). */
__attribute__((section(".live_extra"),minsize,noinline))
void live_movs_alloc_wrap(void *out) {
 live_handoff_if_pool(0xfdu);
 FN(0x4104d264,void (*)(void *))(out);
}
/* v69 HangFix Layer 2B: ProRes HW bring-up entry (0x40cb0f34, REC & PB). */
__attribute__((section(".live_extra"),minsize,noinline))
void live_prores_bringup_notify(void) { live_handoff_if_pool(0xfcu); }
/* Both paths release worker-owned capture/audio storage before acknowledgement
 * or resume. The retained Wave5 pool is separate from these descriptors. */
static __attribute__((noinline,minsize)) int live_stock_buffers_quiet(const struct live_runtime *r) {
 const struct live_cont_state *cs=LOAD(&r->cont);
 return !r->capture.descriptor && !r->stream.fr_desc && !LOAD(&r->stream.job) &&
        (!cs || (!live_cont_has_work(cs) && !LOAD(&cs->audio_pin))) &&
        !live_bg_copy_active() &&
        !r->audio.active && !r->audio.descriptor && LOAD(&r->audio_z8.phase)==LAZ8_IDLE &&
        !LOAD(&r->shutter.phase);
}
static __attribute__((minsize)) uint32_t live_stock_hold(struct live_runtime *r,int photo,uint64_t tn) {
 uint32_t hold=LOAD(&r->crumb_pad);
 int playback=live_playback_view();
 if(playback && !hold){
  uint32_t expected=0u;
  STORE(&r->vpad,(uint32_t)(tn/1000u));
  if(__atomic_compare_exchange_n(&r->crumb_pad,&expected,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
   hold=1u;crumb(r,tn,EV_MODE,5u,0);
   if(live_real_playback_active())
    filmsim_play_pressed();
  }else hold=expected;
 }
 if(hold==1u){
  if(playback)STORE(&r->vpad,(uint32_t)(tn/1000u));
  else if(photo && !*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03f31a68) &&
          !*(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31a6c) &&
          !LOAD(&r->shutdown) && !LOAD(&r->standby_pause) && live_stock_buffers_quiet(r)){
   /* This lock also excludes a stock hook disposing the published W5 pool.
    * Ordinary REC uses software preview and retains its existing native W5
    * instance. A native codec caller still requires preempt/dispose (hold=2). */
   uint32_t unlocked=0u;
   if(__atomic_compare_exchange_n(&r->stock_handoff_lock,&unlocked,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
    if(LOAD(&r->crumb_pad)==1u){
     int ready=!*(volatile uint64_t *)(uintptr_t)UINT64_C(0xa02d3d980) ||
               live_encoder_retained(&r->stream.encoder);
     if(!ready)STORE(&r->vpad,(uint32_t)(tn/1000u));
     else {
      uint64_t lvh=LOAD(&r->capture.irq_timestamp);uint32_t epoch=LOAD(&r->vpad);
      int lv_ok=(lvh && (int32_t)((uint32_t)(lvh/1000u)-epoch)>0) ||
                (!livephoto_is_module_loaded() &&
                 *(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03b71788)!=0u);
      if(lv_ok && (uint32_t)(tn/1000u)-epoch>50u){
       uint32_t expected=1u;
       if(__atomic_compare_exchange_n(&r->crumb_pad,&expected,0u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        crumb(r,tn,EV_MODE,2u,0);
      }
     }
    }
    STORE(&r->stock_handoff_lock,0u);
   }
   hold=LOAD(&r->crumb_pad);
  }
 }
 return hold;
}
/* An explicit native codec caller receives ACK only after worker storage and
 * both audio owners are quiet. A photo-only REC hold does not power W5 down. */
extern int live_ui_pb_audio_handoff(void);
__attribute__((section(".live_extra"),noinline,minsize))
static void live_stock_release_ack(struct live_runtime *r) {
 uint32_t expected=2u;
 if(LOAD(&r->crumb_pad)!=2u || !live_ui_pb_audio_handoff() ||
    !live_stock_buffers_quiet(r))return;
 (void)__atomic_compare_exchange_n(&r->crumb_pad,&expected,3u,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
/* DMA callback context (audio-driver task): registry read only. */
struct live_audio_z8 *live_audio_z8_context(void) {
 struct live_runtime *r=state();return r?&r->audio_z8:0;
}
static __attribute__((noinline,minsize)) void rt_copy(void *d,const void *s,size_t n){live_fast_copy(d,s,n);}
static __attribute__((noinline,minsize)) void rt_audio_err(struct live_runtime *r,int e,uint64_t now){
 uint32_t tries=(r->audio_error>>8)+1u;if(tries>255u)tries=255u;
 r->audio_error=((uint32_t)(-e)&0xffu)|(tries<<8);r->audio_retry_us=now+200000u;
}
/* Worker task only. Full-duplex audio follows the video clip without pausing
 * RX during shutter TX: mark at press, freeze [clip_start, clip_end) once
 * video froze, release after mux. Any audio failure leaves the clip video-only. */
static __attribute__((noinline,minsize)) void live_audio_step(struct live_runtime *r,int want,uint64_t now) {
 struct live_audio *a=&r->audio;
 struct live_cont_state *raw_cs=LOAD(&r->cont),*cs=cont_enabled(r);
 uint32_t job=LOAD(&r->stream.job),phase=LOAD(&r->audio_phase);
 if(live_shutter_step(r,want,now))goto clip_audio;
 if(!want || (!r->stream.tune.soft_cancel && la_cancelled(&r->capture)) || (a->active && (LOAD(&a->cancelled) || r->audio_error))) {
  if(raw_cs && LOAD(&raw_cs->audio_pin))return;
  if(cs) {
   live_audio_cancel(a);
   if(a->active)live_audio_stop(a);
   STORE(&r->audio_phase,0);return;
  }
  int hard_cancel=LOAD(&r->shutdown)||LOAD(&r->standby_pause)||(a->active&&(LOAD(&a->cancelled)||r->audio_error))||(!r->stream.tune.soft_cancel&&la_cancelled(&r->capture));
  if(!hard_cancel && job==2u && phase==1u) {
   struct live_audio_window w={r->stream.clip_start,r->stream.clip_end};
   struct live_audio_info info;uint32_t got=0;
   if((!live_audio_freeze(a,w) || !live_audio_freeze_best(a,w)) &&
      !live_audio_get(a,0,0,0,&got,&info) && info.frames) {
    r->audio_info=info;phase=2u;STORE(&r->audio_phase,2u);
   }
  }
  if(phase==2u && (job==2u||job==3u))return; /* preserve readable frozen PCM until mux ends */
  live_audio_cancel(a);
  if(a->active)live_audio_stop(a);
  STORE(&r->audio_phase,0);return;
 }
 if(!a->active) {
  if(now<r->audio_retry_us)return;
  int e=live_audio_start(a);
  if(e){rt_audio_err(r,e,now);return;}
  r->audio_starts++;r->audio_error=0;
 }
 int e=live_audio_z8_poll(a,&r->audio_z8);
 if(e && e!=LAUDIO_GAP){
  rt_audio_err(r,e,now);
  if(!LOAD(&r->shutter.phase) && (!raw_cs || !LOAD(&raw_cs->audio_pin)))live_audio_stop(a);
  return;
 }
 if(r->audio_z8.unmuted)r->audio_error=0;
 clip_audio:
 if(cs){
  if(!job && phase){live_audio_thaw(a);STORE(&r->audio_phase,0);}
  return; /* Model 2A: 24 s ring runs continuously, never freezes or thaws. */
 }
 if(job==1u && !phase)
  STORE(&r->audio_phase,live_audio_mark(a,r->stream.clip_press)?3u:1u);
 else if(job==2u && phase==1u) {
  struct live_audio_window w={r->stream.clip_start,r->stream.clip_end};
  int f=live_audio_freeze(a,w);
  if(f==LAUDIO_GAP){
   uint64_t lo=(w.begin_us/1000000u)*LIVE_AUDIO_RATE+(w.begin_us%1000000u)*LIVE_AUDIO_RATE/1000000u+(w.begin_us%125u!=0u);
   uint64_t hi=(w.end_us/1000000u)*LIVE_AUDIO_RATE+(w.end_us%1000000u)*LIVE_AUDIO_RATE/1000000u+(w.end_us%125u!=0u);
   if((a->first_index>lo && a->next_index>=hi) || now>r->stream.clip_end+400000u)f=live_audio_freeze_best(a,w);
  }
  struct live_audio_info info;uint32_t got=0;
  if(!f && !live_audio_get(a,0,0,0,&got,&info) && info.frames){r->audio_info=info;STORE(&r->audio_phase,2u);}
  else if(f!=LAUDIO_GAP || now>r->stream.clip_end+1500000u){r->audio_skipped++;STORE(&r->audio_phase,3u);}
 }
 else if(job==2u && !phase)STORE(&r->audio_phase,3u);
 else if((job==0u||job==4u) && phase){live_audio_thaw(a);STORE(&r->audio_phase,0);}
}
/* Worker-only, published to the UI/press hook. Duplex TX does not suspend RX
 * readiness/error observation. Keep Preparing during brief startup retries.
 * V71.7-r9/r13: Match live_stream_step's exact clip_start selection (full window_us
 * first; short_start earliest IDR only when video ring is < window_us). */
static __attribute__((noinline,minsize)) void live_audio_ready_step(struct live_runtime *r,uint64_t now) {
 uint32_t warm=0;struct live_audio *a=&r->audio;
 struct live_cont_state *cs=cont_enabled(r);
 if(r->stream.tune.audio && LOAD(&r->requested) && (a->active || (a->ops.verified_photo_backend && (r->audio_error>>8)<15u) || !r->audio_error)) {
  int found=0;uint64_t begin=0u;warm=1;
  uint64_t W=r->stream.tune.window_us;
  if(!r->audio_error && r->audio_z8.unmuted) {
   if(cs) {
    uint64_t seq=0u;
    if(now>=W && !cont_ring_find_start(&cs->ring,now-W,&seq))found=1;
    else if(r->stream.tune.short_start && now>=LIVE_WARM_US &&
            !cont_ring_find_start(&cs->ring,now-LIVE_WARM_US,&seq)) {
     found=!cont_ring_find_earliest_idr(&cs->ring,now,&seq);
    }
    if(found)begin=cont_ring_entry(&cs->ring,seq)->pts;
   } else {
    unsigned start=0;
    if(now>=W && !au_ring_find_start(&r->stream.ring,now-W,&start))found=1;
    else if(r->stream.tune.short_start && now>=LIVE_WARM_US &&
            !au_ring_find_start(&r->stream.ring,now-LIVE_WARM_US,&start)) {
     found=!live_au_ring_earliest_idr(&r->stream.ring,now,&start);
    }
    if(found)begin=r->stream.ring.entries[(r->stream.ring.head+start)%AU_RING_SLOTS].pts;
   }
   if(found)warm=!live_audio_covers(a,begin,now,2u*LAZ8_BLOCK_US);
  }
 }
 STORE(&r->audio_warm,warm);
}
static __attribute__((noinline,minsize)) void live_audio_gain12(int16_t *out,uint32_t frames) {
 for(uint32_t i=0;i<frames*LIVE_AUDIO_CHANNELS;i++){
  int32_t s=(int32_t)out[i]*4;out[i]=(int16_t)(s>32767?32767:s<-32768?-32768:s);
 }
}
static __attribute__((minsize)) int live_audio_ticket_get(void *ctx,uint32_t off,int16_t *out,uint32_t cap,uint32_t *got) {
 struct live_runtime *r=ctx;struct live_audio_info info;
 int e=live_audio_get(&r->audio,off,out,cap,got,&info);
 if(!e&&got)live_audio_gain12(out,*got);
 return e;
}
static __attribute__((minsize)) int live_audio_cont_get(void *ctx,uint32_t off,int16_t *out,uint32_t cap,uint32_t *got) {
 struct live_runtime *r=ctx;struct live_cont_state *cs=LOAD(&r->cont);
 if(!cs)return -1;
 int e=live_audio_read_continuous(&r->audio,cs->mux_audio_first_idx,cs->mux_audio_frames,
                                  off,out,cap,got,&r->audio_z8.resume_bridge,cs->mux_audio_epoch);
 if(!e&&got)live_audio_gain12(out,*got);
 return e;
}
static __attribute__((minsize)) size_t live_audio_ticket_trak(void *ctx,uint8_t *out,size_t cap,uint64_t at) {
 struct live_runtime *r=ctx;
 return live_audio_mov_trak(out,cap,&r->audio_info,3,1000000,at);
}
#define LIVE_FLAG_PATH "A:\\FWEXT\\boot-z8.flag"
/* Diagnostic log on the card the core selected for FWEXT (card-slot word
 * 0xa1171b000: magic 'CSL1', drive 1 = A, 2 = B); A when the word is absent. */
#define CARD_SLOT_MAGIC (*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b000))
#define CARD_SLOT_DRIVE (*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b004))
/* V71.7-r18: Global standby card-I/O quiesce & in-flight counters (boot-cleared 0xa1171b000 tail). */
#define LIVE_STANDBY_QUIESCE ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b050))
#define LIVE_WLM_INFLIGHT    ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b054))
#define LIVE_PB_IO_INFLIGHT  ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b058))
#define LIVE_STANDBY_EPOCH   ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b05c))
#define LIVE_MUX_SEQ         ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b060))
static inline uint32_t live_standby_quiesce(void){return __atomic_load_n(LIVE_STANDBY_QUIESCE,__ATOMIC_ACQUIRE);}
static char log_drive(void){return CARD_SLOT_MAGIC==0x314c5343u&&CARD_SLOT_DRIVE==2u?'B':'A';}
static void on_drive(char *p,const char *s){p[0]=log_drive();unsigned i=1;while(s[i]){p[i]=s[i];i++;}p[i]=0;}
#define LIVE_LOG_PATH_A "A:\\LIVEDATA\\LIVELOG.BIN"
#define LIVE_PREV_PATH_A "A:\\LIVEDATA\\LIVEPREV.BIN"
static __attribute__((noinline,minsize)) void crumb(struct live_runtime *r,uint64_t t,uint32_t type,uint32_t a,uint64_t b){
 rt_log(&r->stream,t,type,a,b);uint32_t i=__atomic_fetch_add(&r->crumb_head,1,__ATOMIC_RELAXED)%32u;r->crumbs[i]=(struct live_ev){t,type,a,b};}

/* Retired v52 passive shutter diagnostic hook; symbol kept for hooks.S callers. */
__attribute__((section(".live_extra"),noinline,minsize))
void live_shutter_diag(uint32_t point,uint32_t incoming){(void)point;(void)incoming;}

__attribute__((minsize))
void live_runtime_ui_event(uint32_t event){struct live_runtime *r=state();if(r)crumb(r,now_us(),EV_UI,event,0);}
/* UI task, event 7 with USB attached: the worker parks the boot flag; wait for it (bounded). */
__attribute__((minsize))
int live_runtime_flag_park(int park){
 struct live_runtime *r=state();if(!r||!LOAD(&r->task_started))return -1;
 STORE(&r->flag_req,park?1u:3u);
 for(unsigned i=0;i<300 && (LOAD(&r->flag_req)==1||LOAD(&r->flag_req)==3);i++)FN(0x40187b00,int32_t (*)(uint32_t))(1);
 return LOAD(&r->flag_req)==2||LOAD(&r->flag_req)==0?0:-1;
}
static __attribute__((noinline,minsize)) void log_step(struct live_runtime *r,uint64_t now,int force);
static __attribute__((noinline,minsize)) void flag_step(struct live_runtime *r,uint64_t now){
 /* Pure-EL1: no legacy boot flag file exists -> zero standby/wake FAT I/O! */
 uint32_t q=LOAD(&r->flag_req);
 (void)now;
 if(q==1u){STORE(&r->flag_req,2u);return;}
 if(q==3u){STORE(&r->flag_req,0u);return;}
}
/* Cached RMW locks in unused picker_time fields (zero ABI change). */
static __attribute__((noinline,minsize)) void twin_lock(struct live_runtime *r){uint32_t z=0;while(!__atomic_compare_exchange_n(&r->picker_time.channel,&z,1u,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)){z=0;FN(0x40187b00,int32_t (*)(uint32_t))(0);}}
static void twin_unlock(struct live_runtime *r){STORE(&r->picker_time.channel,0u);}
/* V71.7-r17/r18: Idempotent standby/power-off drain called from POWER_OFF_SYNC(10) and ev=7.
 * Immediately latches global standby_quiesce=1 (halting all 5 .wlm workers, pb_worker,
 * photo_worker, mux_worker log_step), parks BOOT-Z8.FLAG, and waits bounded <=400 ms
 * for Audio/Live/Twin/WLM/PB/log_step to drain cleanly before BootShutDown. */
__attribute__((section(".live_extra"),noinline,minsize))
void live_runtime_power_off_sync(void) {
 __atomic_store_n(LIVE_STANDBY_QUIESCE,1u,__ATOMIC_RELEASE);
 __atomic_thread_fence(__ATOMIC_SEQ_CST);
 live_ui_set_standby_pause(1u);
 struct live_runtime *r=state();
 if(!r)return;
 int already=(__atomic_exchange_n(&r->standby_pause,1u,__ATOMIC_ACQ_REL)!=0u);
 struct live_cont_state *cs=LOAD(&r->cont);
 if(cs)STORE(&cs->power_abort,1u);
 la_cancel(&r->capture);
 if(cs)(void)live_cont_abort_pending(cs);
 else (void)live_stream_abort_pending_job(&r->stream);
 if(LIVE_TWIN->magic==LIVE_TWIN_MAGIC){
  twin_lock(r);
  if(LOAD(&LIVE_TWIN->state)==1u)STORE(&LIVE_TWIN->state,0u);
  twin_unlock(r);
 }
 if(!already && LOAD(&r->task_started) && LOAD(&r->flag_req)==0u)
  STORE(&r->flag_req,1u);
 for(unsigned i=0u;i<400u;i++){
  if(!LOAD(&r->task_started))break;
  if(LOAD(&r->audio_z8.phase)==LAZ8_IDLE &&
     *(volatile uint32_t *)(uintptr_t)UINT64_C(0xa02d4cb48)<=1u &&
     !r->audio.active && !r->audio.descriptor &&
     live_stock_buffers_quiet(r) &&
     !live_encoder_has_pool(&r->stream.encoder) &&
     LOAD(&r->flag_req)!=1u &&
     LOAD(&r->picker_time.flags)==0u &&
     __atomic_load_n(LIVE_WLM_INFLIGHT,__ATOMIC_ACQUIRE)==0u &&
     __atomic_load_n(LIVE_PB_IO_INFLIGHT,__ATOMIC_ACQUIRE)==0u &&
     (!cs || !LOAD(&cs->mux_active)) &&
     !filmsim_runtime_async_is_busy() &&
     !live_bg_copy_active())
   break;
  FN(0x40187b00,int32_t (*)(uint32_t))(1);
 }
}
/* V71.7-r17/r18: Non-blocking wake resume called on ev=15 (BSSendPowerDownCancelDone). */
__attribute__((section(".live_extra"),noinline,minsize))
void live_runtime_standby_resume(void) {
 struct live_runtime *r=state();
 if(r){
  struct live_cont_state *cs=LOAD(&r->cont);
  if(cs)STORE(&cs->power_abort,0u);
  STORE(&r->standby_pause,0u);
  if(LOAD(&r->flag_req)==2u)STORE(&r->flag_req,r->flag_n?3u:0u);
 }
 live_ui_set_standby_pause(0u);
 filmsim_runtime_pool_resume();
 __atomic_fetch_add(LIVE_STANDBY_EPOCH,1u,__ATOMIC_RELAXED);
 __atomic_store_n(LIVE_STANDBY_QUIESCE,0u,__ATOMIC_RELEASE);
}
/* LIVELOG.BIN: 32-byte header {'LLG2', log head, now_us, parks, restores, flag errors, saves, crumb head}
 * + 32 crumbs (important events) + the 128-event ring, all struct live_ev (24 B). */
static __attribute__((noinline,minsize)) void log_step(struct live_runtime *r,uint64_t now,int force){
 if(!force && (now<20000000u || now-r->log_saved_t<5000000u || LOAD(&r->stream.job) || LOAD(&r->review_gate) || LOAD(&r->flag_req) || LOAD(&r->standby_pause) || live_standby_quiesce() || !LOAD(&r->requested) || r->last_photo!=2))return;
 if(force && (LOAD(&r->standby_pause) || live_standby_quiesce()))return;
 uint64_t lt=force?now_us():0;
 for(uint32_t z=0;!__atomic_compare_exchange_n(&r->picker_time.flags,&z,1u,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);z=0){
  if(!force||now_us()-lt>200000u)return;
  FN(0x40187b00,int32_t (*)(uint32_t))(1);
 }
 live_ui_evf_flush(r);
 uint32_t h=LOAD(&r->stream.log_head),ch=LOAD(&r->crumb_head);
 if(!force && ch==r->log_saved_head){STORE(&r->picker_time.flags,0u);return;}
 r->log_saved_t=now;
 live_native_file_context fc={.user=r};live_file_ops f;live_native_file_ops(&f,&fc);int fd=-1,out=-1;size_t n=0,w=0;
 char LIVE_LOG_PATH[32],LIVE_PREV_PATH[32],dir[16];on_drive(LIVE_LOG_PATH,LIVE_LOG_PATH_A);on_drive(LIVE_PREV_PATH,LIVE_PREV_PATH_A);on_drive(dir,"A:\\LIVEDATA");
 if(!r->log_saves){
  if(f.ensure_dir)f.ensure_dir(f.opaque,dir);
  f.remove_owned(f.opaque,LIVE_PREV_PATH);
  if(!f.open_read(f.opaque,LIVE_LOG_PATH,&fd)){
   if(!f.create_exclusive(f.opaque,LIVE_PREV_PATH,&out)){
    for(unsigned k=0;k<16;k++){if(f.read(f.opaque,fd,r->log_io,sizeof r->log_io,&n)||!n)break;
     if(f.write(f.opaque,out,r->log_io,n,&w)||w!=n)break;if(n<sizeof r->log_io)break;}
    f.close(f.opaque,out);
   }
   f.close(f.opaque,fd);
  }
 }
 f.remove_owned(f.opaque,LIVE_LOG_PATH);
 uint32_t hd[8]={0x32474c4cu,h,(uint32_t)now,(uint32_t)(now>>32),r->flag_parks,r->flag_restores,r->flag_err,LOAD(&r->crumb_head)};
 int ok=0;
 if(!f.create_exclusive(f.opaque,LIVE_LOG_PATH,&out)){
  ok=!f.write(f.opaque,out,hd,sizeof hd,&w)&&w==sizeof hd&&!f.write(f.opaque,out,r->crumbs,sizeof r->crumbs,&w)&&w==sizeof r->crumbs
     &&!f.write(f.opaque,out,r->stream.log,sizeof r->stream.log,&w)&&w==sizeof r->stream.log;
  if(f.close(f.opaque,out))ok=0;
 }
 if(ok){r->log_saves++;r->log_saved_head=ch;}else r->log_err++;
 STORE(&r->picker_time.flags,0u);
}
/* Retired v14-v23 debug MMIO/view probes; struct fields remain ABI-reserved. */
static __attribute__((minsize)) void mux_worker(void *arg) {
 struct live_runtime *r=arg;STORE(&r->stream.mux_started,1);
 for(;;){
  live_ui_poll();__atomic_add_fetch(&r->poll_count,1u,__ATOMIC_RELAXED);
  int lp_loaded=livephoto_is_module_loaded();
  int force_log=__atomic_exchange_n(&r->log_force_req,0u,__ATOMIC_ACQ_REL)!=0u;
  int fast_poll=0;
  if(lp_loaded) {
   fast_poll=live_try_encode(r);
   live_ui_poll();
   live_twin_step(r);live_pair_q_step(r);
   live_pair_journal_rt_step(r);
   log_step(r,now_us(),force_log);
  } else {
   if(live_stream_abort_pending_job(&r->stream))
    rt_log(&r->stream,now_us(),EV_MUX_ABORT,0x444fu,0);
   if(force_log)
    log_step(r,now_us(),1);
  }
  FN(0x40187b00,int32_t (*)(uint32_t))(fast_poll?2u:(LOAD(&r->standby_pause)?20u:5u));
 }
}
static __attribute__((section(".live_extra"),noinline,minsize)) void live_deferred_dispose(struct live_runtime *r,int photo,uint32_t hold) {
 uint32_t gate=*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03f31a68)|
               *(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31a6c);
 int playback=live_playback_view();
 if(photo && !gate && !hold && !playback && !LOAD(&r->standby_pause)){
  uint32_t idle=0u;
  if(*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03b71788) &&
     __atomic_compare_exchange_n(&r->stock_handoff_lock,&idle,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
   if(!LOAD(&r->crumb_pad) && !LOAD(&r->standby_pause) && !live_playback_view()) {
    filmsim_runtime_playback_exit();
    filmsim_runtime_pool_resume();
   }
   STORE(&r->stock_handoff_lock,0u);
  }
  return;
 }
 if(hold!=1u && hold!=3u)return;
 if(hold==1u && ((photo && !gate && !playback) || !r->w5_mirror.magic || r->w5_mirror.close_failed))return;
 uint32_t unlocked=0u;
 if(!__atomic_compare_exchange_n(&r->stock_handoff_lock,&unlocked,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;
 uint32_t cur=LOAD(&r->crumb_pad);
 if((cur==1u || cur==3u) && live_stock_buffers_quiet(r)){
  if(r->w5_mirror.magic && !r->w5_mirror.close_failed){
   if(live_encoder_retained(&r->stream.encoder))
    live_encoder_preempt(&r->stream.encoder,0xfau);
   if(!*(volatile uint64_t *)(uintptr_t)UINT64_C(0xa02d3d980))
    (void)live_encoder_dispose(&r->stream.encoder);
  }
  if(cur==3u){
   STORE(&r->vpad,(uint32_t)(now_us()/1000u));
   STORE(&r->crumb_pad,1u);
  }
 }
 STORE(&r->stock_handoff_lock,0u);
}
static __attribute__((minsize)) void worker(void *arg) {
 struct live_runtime *r=arg;STORE(&r->task_started,1);
 for(;;) {
  struct live_diag *D=&r->stream.diag;uint64_t w0=now_us();
  if(D->loop_t0){D->last_loop_us=w0-D->loop_t0;if(D->last_loop_us>D->max_loop_us)D->max_loop_us=D->last_loop_us;}
  D->loop_t0=w0;D->loops++;
  uint64_t w1=now_us();D->last_ui_us=w1-w0;if(D->last_ui_us>D->max_ui_us)D->max_ui_us=D->last_ui_us;
  /* PHOTO is the only implemented mode gate; other release modes remain
   * unvalidated. Keep the worker outside the native shooting path. */
  int photo=*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03bd062c)==0;
  if((uint32_t)photo+1u!=r->last_photo){r->last_photo=(uint32_t)photo+1u;crumb(r,w1,EV_MODE,(uint32_t)photo,0);}
  /* V71.7-r4/r17: Strict 0 B EL1 dormant gating on livephoto.wlm (0x401ccde4)
   * and cancellable standby_pause drain. Preserves live_stock_hold(),
   * live_deferred_dispose(), and flag_step() unconditionally. */
  int lp_loaded=livephoto_is_module_loaded();
  int paused=LOAD(&r->standby_pause)!=0u;
  if(!lp_loaded){
   if(LOAD(&r->requested))live_requested_set(0u);
   if(live_stream_abort_pending_job(&r->stream))
    rt_log(&r->stream,now_us(),EV_MUX_ABORT,0x444fu,1u);
  }
  uint64_t w2=now_us();
  uint32_t hold=live_stock_hold(r,photo,now_us());
  if(hold==2u && live_stream_abort_pending_job(&r->stream))
   rt_log(&r->stream,now_us(),EV_MUX_ABORT,2u,2u);
  uint64_t at=0;
  int alv_on=(paused && live_stock_buffers_quiet(r))?(at=now_us(),0):live_lv_active(r,&at);
  struct live_cont_state *raw_cs=LOAD(&r->cont);
  struct live_cont_state *cs=live_cont_enabled(raw_cs)?raw_cs:0;
  int cont_busy=(raw_cs && (live_cont_has_work(raw_cs) || LOAD(&raw_cs->audio_pin)));
  int audio_want=lp_loaded && r->stream.tune.audio && photo && !hold && !LOAD(&r->shutdown) && !paused &&
   LOAD(&r->requested) && (alv_on || LOAD(&r->stream.job) || cont_busy);
  /* C0's soft cancellation must first be acknowledged by stream_step, as in
   * v52/v63. On standby_pause, stop audio immediately on the very first tick. */
  int audio_need_step=lp_loaded || r->audio.active || r->audio.descriptor ||
   LOAD(&r->audio_phase) || LOAD(&r->shutter.phase);
  if(audio_need_step && (paused || !la_cancelled(&r->capture)))live_audio_step(r,audio_want,at);
  live_audio_ready_step(r,at);
  int eligible=lp_loaded && photo && !LOAD(&r->shutdown) && !paused && !hold;
  int mode_chg=(r->capture.descriptor && ((raw_cs && raw_cs->ring.data!=0)!=(cs!=0)));
  int may_release=!eligible || !LOAD(&r->requested) || D->geometry_since || mode_chg ||
                  (!r->stream.tune.soft_cancel && LOAD(&r->capture.cancel_epoch)!=r->capture.worker_epoch);
  int twin_busy=0;
  if(may_release){
   twin_lock(r);
   if(LIVE_TWIN->magic==LIVE_TWIN_MAGIC && LOAD(&LIVE_TWIN->state)==1u)STORE(&LIVE_TWIN->state,0u);
   if(live_bg_copy_active())twin_busy=1;
   twin_unlock(r);
  }
  if(!cs && LOAD(&r->stream.job)==1u && live_bg_copy_active())twin_busy=1;
  int skip_stream=twin_busy || hold==3u ||
   (!eligible && !r->capture.descriptor && !LOAD(&r->stream.job) && !cont_busy &&
    !LOAD(&r->capture.press_mailbox) && LOAD(&r->capture.phase)==LA_OFF);
  if(!skip_stream) {
   uint64_t enc0=r->stream.encoded,idx0=r->stream.cfr_index,drop0=r->stream.copy_dropped;
   live_stream_step(&r->capture,&r->stream,now_us(),eligible,now_us);
   cs=cont_enabled(r);
   if(eligible && LOAD(&r->requested)) {
    /* V71.7-r18: cap post-blackout catch-up to 1 extra CFR frame per tick (max 2 encodes)
     * so CPU0 prio 29 never bursts 4 blocking Wave5 encodes back-to-back after shutter. */
    for(unsigned cu=0;cu<1u;cu++) {
     if(r->stream.copy_dropped!=drop0 || (r->stream.cfr_index==idx0 && r->stream.encoded==enc0))break;
     if(!r->stream.cfr_have || (!cs && LOAD(&r->stream.job)>1u))break;
     uint64_t next_tick=r->stream.cfr_epoch+r->stream.cfr_index*1001000u/30u;
     if(now_us()<next_tick)break;
     enc0=r->stream.encoded;idx0=r->stream.cfr_index;drop0=r->stream.copy_dropped;
     live_stream_step(&r->capture,&r->stream,now_us(),1,now_us);
     cs=cont_enabled(r);
    }
   }
  }
  if((hold || !lp_loaded || paused) && !r->capture.descriptor && !LOAD(&r->stream.job))
   live_stream_release_aux(&r->capture,&r->stream);
  live_deferred_dispose(r,photo,hold);
  if((!lp_loaded || paused) && live_encoder_has_pool(&r->stream.encoder) && live_stock_buffers_quiet(r)) {
   uint32_t unlocked=0u;
   if(__atomic_compare_exchange_n(&r->stock_handoff_lock,&unlocked,1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
    if(live_stock_buffers_quiet(r) && live_encoder_has_pool(&r->stream.encoder)) {
     live_encoder_preempt(&r->stream.encoder,paused?0xf8u:0xf9u);
     if(!*(volatile uint64_t *)(uintptr_t)UINT64_C(0xa02d3d980))
      (void)live_encoder_dispose(&r->stream.encoder);
    }
    STORE(&r->stock_handoff_lock,0u);
   }
  }
  STORE(&r->ch2_pad,(lp_loaded && !paused)?live_stream_progress(&r->capture,&r->stream,now_us()):0u); /* v46: spare word, pinned ABI */
  uint64_t w3=now_us();D->last_step_us=w3-w2;if(D->last_step_us>D->max_step_us)D->max_step_us=D->last_step_us;
  uint64_t t=0;
  int lv_on=(paused && live_stock_buffers_quiet(r))?(t=now_us(),0):live_lv_active(r,&t);
  cont_busy=(raw_cs && (live_cont_has_work(raw_cs) || LOAD(&raw_cs->audio_pin)));
  if(!skip_stream && (lp_loaded || r->audio.active || r->audio.descriptor || LOAD(&r->audio_phase) || LOAD(&r->shutter.phase)))
   live_audio_step(r,lp_loaded && r->stream.tune.audio && photo && !hold && !LOAD(&r->shutdown) && !paused && LOAD(&r->requested) && (lv_on || LOAD(&r->stream.job) || cont_busy),t);
  live_review_step(r);
  live_audio_ready_step(r,now_us());
  /* Audio stop is asynchronous; an idle video descriptor alone is not ACK. */
  live_stock_release_ack(r);
  uint64_t w4=now_us();D->last_audio_us=w4-t;if(D->last_audio_us>D->max_audio_us)D->max_audio_us=D->last_audio_us;
  /* Keep flag_step on worker: idle is a single atomic load (<10 ns), while USB
   * shutdown flag_park must never wait behind a multi-second mux/twin save. */
  flag_step(r,now_us());
  uint32_t cur_job=LOAD(&r->stream.job);
  int fast_pace=eligible && LOAD(&r->requested) && (cs ? 1 : (cur_job<=1u && !live_bg_copy_active()));
  /* V71.7-r18: Unconditionally yield CPU0 via dly_tsk(1) whenever next CFR tick is >1.5 ms
   * away — eliminates prio-29 busy-spin starvation of EXMCUSRV/EYEDEV/TPL (30) and
   * mux_worker (31) during post-roll, FilmSim-OFF, and card writes while staying 29.97 fps! */
  int cpu0_yield=0;
  if(fast_pace &&
     r->stream.cfr_have==2u && r->stream.cfr_epoch!=0u && !LOAD(&r->capture.press_mailbox)){
   uint64_t next_tick=r->stream.cfr_epoch+r->stream.cfr_index*UINT64_C(1001000)/30u;
   if(w4+UINT64_C(1500)<next_tick)cpu0_yield=1;
  }
  int buffers_quiet=live_stock_buffers_quiet(r);
  int has_pool=live_encoder_has_pool(&r->stream.encoder);
  int quiet_idle=(!lp_loaded || paused) && buffers_quiet && !has_pool &&
                 LOAD(&r->crumb_pad)!=2u && LOAD(&r->flag_req)!=1u &&
                 LOAD(&r->audio_z8.phase)==LAZ8_IDLE;
  int pause_drain=paused && (!buffers_quiet || LOAD(&r->flag_req)==1u || (has_pool && !r->w5_mirror.close_failed));
  uint32_t sleep_ms=quiet_idle ? 20u
   : (fast_pace ? (cpu0_yield?1u:0u)
                : ((LOAD(&r->crumb_pad)==2u || pause_drain) ? 1u : (paused?20u:5u)));
  FN(0x40187b00,int32_t (*)(uint32_t))(sleep_ms);
  uint64_t w5=now_us();D->last_sleep_us=w5-w4;if(D->last_sleep_us>D->max_sleep_us)D->max_sleep_us=D->last_sleep_us;
 }
}
__attribute__((minsize))
void live_runtime_boot(void) {
 if(state())return;
 struct live_runtime *r=FN(0x40d2c408,void *(*)(uint32_t,uint32_t))(sizeof(*r),0);
 if(!r)return;
 memset(r,0,sizeof(*r));
 r->magic=LIVE_RUNTIME_MAGIC;r->size=sizeof(*r);r->lv_channel=1;
 struct live_cont_state *cs=FN(0x40d2c408,void *(*)(uint32_t,uint32_t))((uint32_t)sizeof(*cs),0);
 if(cs){live_cont_init(cs);STORE(&r->cont,cs);}
 struct la_ops ops={0};
 ops.context=&r->capture;ops.allocate=la_native_allocate;ops.release=la_native_release;
 ops.lease_begin=la_best_begin;ops.lease_valid=la_best_valid;ops.lease_end=la_best_end;
 /* These callbacks are best effort and do not establish a DMA lease. */
 la_init(&r->capture,&ops);live_stream_init(&r->stream);
 live_audio_z8_init(&r->audio_z8,0);
 struct live_audio_ops audio_ops;live_audio_z8_ops(&r->audio_z8,&audio_ops);
 live_audio_init(&r->audio,&audio_ops);
 live_ui_engine_set(r);
 r->stream.mux_stack_raw=FN(0x40d2c408,void *(*)(uint32_t,uint32_t))(65536+16,0);
 if(!r->stream.mux_stack_raw){STORE(&r->task_error,2);return;}
 struct la_native_task *mt=(void *)r->stream.mux_scope;
 /* v67: place both worker (prio 29) and mux_worker (prio 31) on CPU 0 (sel=1):
  * avoids CPU 2 AF-C/CV tasks (24 tasks at prio 2..28, table 0xa029c19e0/2f18)
  * and pb_worker (30), keeps worker below DISPLAY(10)/GUISRV(26)/APPLV(28) and
  * mux_worker below EXMCUSRV/EYEDEV/TPL(30), and shares CPU 0 cache cleanly. */
 if(!la_native_task_start(mt,mux_worker,r,
 (void *)(((uintptr_t)r->stream.mux_stack_raw+15)&~(uintptr_t)15),65536,31,1,1)){
  STORE(&r->task_error,mt->native_error?(uint32_t)mt->native_error:2u);return;}

 r->worker_stack_raw=FN(0x40d2c408,void *(*)(uint32_t,uint32_t))(65536+16,0);
 if(!r->worker_stack_raw){STORE(&r->task_error,1);return;}
 struct la_native_task *task=(struct la_native_task *)r->task_scope;
 if(!la_native_task_start(task,worker,r,
   (void *)(((uintptr_t)r->worker_stack_raw+15)&~(uintptr_t)15),65536,29,1,1))
  STORE(&r->task_error,task->native_error?(uint32_t)task->native_error:1u);
}
static void live_ticket_open(struct live_runtime *,void *);
__attribute__((minsize))
/* r4: Independent Shoot-Photo DCF write-complete observer (0 LL/SC, runs even when
 * Live Photo is OFF and Picture Review is OFF; strictly 1 atomic load when idle). */
#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST) && !defined(V71R7_HOST_TEST)
static LIVE_EXT_SEC int p0_dcf_is_photo_path(const char *s, uint32_t n) {
 if (!s || n != 29u || s[29] != 0) return 0;
 if ((s[0] != 'A' && s[0] != 'B') || s[1] != ':' || s[2] != '\\' ||
     s[3] != 'D' || s[4] != 'C' || s[5] != 'I' || s[6] != 'M' || s[7] != '\\' ||
     s[16] != '\\' || s[25] != '.') return 0;
 if ((s[26] == 'J' && s[27] == 'P' && s[28] == 'G') ||
     (s[26] == 'H' && s[27] == 'I' && s[28] == 'F') ||
     (s[26] == 'N' && s[27] == 'E' && s[28] == 'F')) return 1;
 return 0;
}

static LIVE_EXT_SEC int p0_dcf_same_stem(const volatile char *a, const char *b) {
 for (uint32_t i = 17u; i < 25u; ++i) {
  if (a[i] != b[i]) return 0;
 }
 return 1;
}

static LIVE_EXT_SEC void p0_dcf_cap_publish_done(volatile Z8P0DcfCapMbox *dc, uint32_t req) {
 if (LOAD(&dc->dcf.closed_req_seq) == req) return;
 uint64_t t = now_us();
 dc->dcf.closed_us = t;
 STORE(&dc->dcf.last_activity_us, t);
 dc->dcf.total_closed = dc->dcf.total_closed + 1u;
 __atomic_thread_fence(__ATOMIC_RELEASE);
 STORE(&dc->dcf.closed_req_seq, req);
}

static LIVE_EXT_SEC void p0_dcf_cap_on_open(const void *file) {
 volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
 if (LOAD(&dc->c0.magic) != Z8_P0_DCF_CAP_MAGIC || !LOAD(&dc->c0.arm_active)) return;
 uint32_t req = LOAD(&dc->c0.arm_seq);
 if (!req || !file) return;
 const uint8_t *p = (const uint8_t *)file;
 uint32_t fd = *(const uint32_t *)(p + 12u);
 uint32_t id = *(const uint32_t *)(p + 0x28u);
 uint32_t n  = *(const uint32_t *)(p + 0x94u);
 uint32_t disk = fd >> 16u, slot = fd & 0xffffu;
 const char *fpath = (const char *)(p + 0x74u);
 if (disk > 1u || slot >= 30u || !p0_dcf_is_photo_path(fpath, n)) return;
 STORE(&dc->dcf.last_activity_us, now_us());
 if (LOAD(&dc->dcf.closed_req_seq) == req) {
  if (!p0_dcf_same_stem(dc->dcf.path, fpath)) {
   STORE(&dc->dcf.burst_extra_cnt, dc->dcf.burst_extra_cnt + 1u);
  }
  return;
 }
 /* Same req already open: keep shot 1 intact on burst shot 2+, allow same-shot .JPG/.HIF over .NEF */
 if (dc->dcf.open_req_seq == req) {
  if (!p0_dcf_same_stem(dc->dcf.path, fpath)) {
   STORE(&dc->dcf.burst_extra_cnt, dc->dcf.burst_extra_cnt + 1u);
   return;
  }
  char old_ext = dc->dcf.path[26];
  char new_ext = fpath[26];
  if (old_ext == 'J' || (new_ext != 'J' && !(new_ext == 'H' && old_ext == 'N'))) return;
 } else {
  STORE(&dc->dcf.burst_extra_cnt, 0u);
 }
 dc->dcf.open_fd      = fd;
 dc->dcf.open_file_id = id;
 dc->dcf.open_desc    = UINT64_C(0xa049d55b0) + (uint64_t)disk * 0x3f570u + (uint64_t)slot * 0x21c8u;
 dc->dcf.file_size    = 0u;
 dc->dcf.open_flags   = 0u;
 for (uint32_t i = 0u; i < 30u; ++i) dc->dcf.path[i] = fpath[i];
 dc->dcf.path[30] = 0; dc->dcf.path[31] = 0;
 __atomic_thread_fence(__ATOMIC_RELEASE);
 STORE(&dc->dcf.open_req_seq, req);
}

static LIVE_EXT_SEC void p0_dcf_cap_on_finalize(const void *file, uint64_t size) {
 volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
 if (LOAD(&dc->c0.magic) != Z8_P0_DCF_CAP_MAGIC || !LOAD(&dc->c0.arm_active) || !file) return;
 uint32_t req = LOAD(&dc->c0.arm_seq);
 if (!req) return;
 const uint8_t *p = (const uint8_t *)file;
 if (p0_dcf_is_photo_path((const char *)(p + 0x74u), *(const uint32_t *)(p + 0x94u))) {
  STORE(&dc->dcf.last_activity_us, now_us());
 }
 if (dc->dcf.open_req_seq != req || LOAD(&dc->dcf.closed_req_seq) == req) return;
 uint32_t fd = *(const uint32_t *)(p + 12u);
 uint32_t id = *(const uint32_t *)(p + 0x28u);
 if (fd == dc->dcf.open_fd && id == dc->dcf.open_file_id) {
  dc->dcf.file_size = size;
  dc->dcf.open_flags |= 1u;
  if ((dc->dcf.open_flags & 4u) && size >= 4096u) p0_dcf_cap_publish_done(dc, req);
 }
}

static LIVE_EXT_SEC void p0_dcf_cap_on_event(uint32_t file_id) {
 volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
 if (LOAD(&dc->c0.magic) != Z8_P0_DCF_CAP_MAGIC || !LOAD(&dc->c0.arm_active)) return;
 uint32_t req = LOAD(&dc->c0.arm_seq);
 if (!req) return;
 STORE(&dc->dcf.last_activity_us, now_us());
 if (dc->dcf.open_req_seq != req || LOAD(&dc->dcf.closed_req_seq) == req) return;
 if (file_id == dc->dcf.open_file_id) {
  dc->dcf.open_flags |= 2u;
  if ((dc->dcf.open_flags & 4u) && dc->dcf.file_size >= 4096u) p0_dcf_cap_publish_done(dc, req);
 }
}

static LIVE_EXT_SEC void p0_dcf_cap_on_close(uintptr_t descriptor) {
 volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
 if (LOAD(&dc->c0.magic) != Z8_P0_DCF_CAP_MAGIC || !LOAD(&dc->c0.arm_active)) return;
 uint32_t req = LOAD(&dc->c0.arm_seq);
 if (!req || dc->dcf.open_req_seq != req || LOAD(&dc->dcf.closed_req_seq) == req) return;
 if (descriptor == (uintptr_t)dc->dcf.open_desc) {
  STORE(&dc->dcf.last_activity_us, now_us());
  dc->dcf.open_flags |= 4u;
  if (dc->dcf.file_size >= 4096u) p0_dcf_cap_publish_done(dc, req);
 }
}
#else
static inline void p0_dcf_cap_on_open(const void *file) { (void)file; }
static inline void p0_dcf_cap_on_finalize(const void *file, uint64_t size) { (void)file; (void)size; }
static inline void p0_dcf_cap_on_event(uint32_t file_id) { (void)file_id; }
static inline void p0_dcf_cap_on_close(uintptr_t descriptor) { (void)descriptor; }
#endif

static LIVE_EXT_SEC void dcf_mask_set(uint64_t *p, uint64_t bit) {
 (void)__atomic_fetch_or(p, bit, __ATOMIC_ACQ_REL);
}
static LIVE_EXT_SEC void dcf_mask_clr(uint64_t *p, uint64_t bit) {
 (void)__atomic_fetch_and(p, ~bit, __ATOMIC_ACQ_REL);
}
static LIVE_EXT_SEC void live_dcf_note_open(struct live_runtime *r, const void *file) {
 if (!r || !file) return;
 const uint8_t *p = (const uint8_t *)file;
 uint32_t fd = *(const uint32_t *)(p + 12u);
 uint32_t disk = fd >> 16u, slot = fd & 0xffffu;
 if (disk <= 1u && slot < 30u) {
  dcf_mask_set(&r->dcf_open_mask, UINT64_C(1) << (disk * 30u + slot));
 }
 STORE(&r->dcf_last_act_us, now_us());
}
static LIVE_EXT_SEC void live_dcf_note_close(struct live_runtime *r, uintptr_t descriptor) {
 if (!r) return;
 if (descriptor >= UINT64_C(0xa049d55b0)) {
  uint64_t off = (uint64_t)descriptor - UINT64_C(0xa049d55b0);
  uint32_t disk = (off >= UINT64_C(0x3f570)) ? 1u : 0u;
  if (disk) off -= UINT64_C(0x3f570);
  if (off < UINT64_C(0x3f570)) {
   uint32_t slot = (uint32_t)(off / 0x21c8u);
   if (slot < 30u && (uint64_t)slot * 0x21c8u == off) {
    dcf_mask_clr(&r->dcf_open_mask, UINT64_C(1) << (disk * 30u + slot));
   }
  }
 }
 STORE(&r->dcf_last_act_us, now_us());
}
LIVE_EXT_SEC int live_dcf_burst_active(uint64_t now_us_in, uint32_t quiet_ms) {
 struct live_runtime *r = state();
 if (!r) return 0;
 uint64_t last = LOAD(&r->dcf_last_act_us);
 if (!last) return 0;
 uint64_t now = now_us_in ? now_us_in : now_us();
 if (now <= last || (now - last) < (uint64_t)quiet_ms * UINT64_C(1000)) return 1;
 if (LOAD(&r->dcf_open_mask) != 0u && (now - last) < UINT64_C(8000000)) return 1;
 return 0;
}

uint32_t live_open_wrap(void *file) {
 uint32_t result=FN(0x4085b320,uint32_t (*)(void *))(file);
 struct live_runtime *r=state();
 if(result==0x04320080 && file) { live_dcf_note_open(r,file); p0_dcf_cap_on_open(file); z8_diag_on_photo_file_open(file); }
 if(r && result==0x04320080 && file) live_ticket_open(r,file);
 if(r && LOAD(&r->writer_active)==1 && result==0x04320080 && file) {
  const uint8_t *p=file;uint32_t n=*(const uint32_t *)(p+0x94);
  uint32_t id=*(const uint32_t *)(p+0x28);
  if(n>0 && n<32 && p[0x74+n]==0 && id==r->writer_file_id) {
   rt_copy(r->writer_path,p+0x74,32);
   r->writer_path_valid=1;
  }
 }
 return result;
}
extern uint32_t live_old_writer(uint32_t,uint32_t,const void *);
__attribute__((minsize))
uint32_t live_writer_wrap(uint32_t mode,uint32_t format,const void *record) {
 struct live_runtime *r=state();uint32_t expected=0;int owned=0;
 if(r && mode==0 && format==1 && record &&
    __atomic_compare_exchange_n(&r->writer_active,&expected,2,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
  owned=1;r->writer_file_id=*(const uint32_t *)record;r->writer_path_valid=0;
  STORE(&r->writer_active,1);
 }
 uint32_t result=live_old_writer(mode,format,record);
 if(r){__atomic_add_fetch(&r->writer_returns,1,__ATOMIC_RELAXED);}
 if(owned) {
  r->writer_result=result;rt_log(&r->stream,now_us(),EV_WRITER,result,r->writer_path_valid);
  if(result==0 && r->writer_path_valid) {
   rt_copy(r->last_native_path,r->writer_path,32);
   r->jpeg_returns++;
  }
  STORE(&r->writer_active,0);
 }
 return result;
}
__attribute__((minsize))
void live_epoch_notify(uintptr_t base) {
 struct live_runtime *r=state();if(r && base==0x15431000){la_cancel(&r->capture);rt_log(&r->stream,now_us(),EV_C0,0,0);}
}
__attribute__((minsize))
void live_pool_notify(uintptr_t pool) {
 struct live_runtime *r=state();if(r && pool==UINT64_C(0xa03b6b538)){la_cancel(&r->capture);rt_log(&r->stream,now_us(),EV_POOL,0,0);}
}
/* V71.7-r16: Bounded TTAS spin (<= 30 us / 256 polls) eliminates single-CAS ticket_drops
 * when Nikon's file/event hooks collide with Model 2A's 2 ms mux_worker poll. */
static __attribute__((noinline,minsize)) int ticket_lock(struct live_runtime *r){
 uint32_t z=0u;
 if(__atomic_compare_exchange_n(&r->ticket_lock,&z,1u,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return 1;
 uint64_t t0=now_us();
 for(unsigned k=0u;k<256u;k++){
  if(LOAD(&r->ticket_lock)==0u){
   z=0u;
   if(__atomic_compare_exchange_n(&r->ticket_lock,&z,1u,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return 1;
  }
#ifdef __aarch64__
  __asm__ volatile("yield":::"memory");
#endif
  uint64_t tn=now_us();
  if(tn>=t0 && tn-t0>=30u)break;
 }
 return 0;
}
static void ticket_unlock(struct live_runtime *r){STORE(&r->ticket_lock,0);}
static struct live_ticket *ticket_table(struct live_runtime *r,unsigned *cap_out) {
 struct live_cont_state *cs=cont_enabled(r);
 if(cs){*cap_out=LIVE_CONT_MAX_TICKETS;return cs->ext_tickets;}
 *cap_out=8u;return r->tickets;
}
static __attribute__((noinline,minsize)) int ticket_ext_kind(const char *s,uint32_t n) {
 if(n<4u || s[n-4u]!='.')return 0;
 uint32_t e=((uint32_t)(uint8_t)s[n-3u]&~0x20u)
  |(((uint32_t)(uint8_t)s[n-2u]&~0x20u)<<8)
  |(((uint32_t)(uint8_t)s[n-1u]&~0x20u)<<16);
 return e==0x47504au?1:(e==0x464948u?2:(e==0x46454eu?3:0));
}
static __attribute__((minsize)) uint32_t ticket_evict_floor(const struct live_runtime *r) {
 const struct live_cont_state *cs=cont_enabled(r);
 if(!cs){
  if(!LOAD(&r->capture.requested) ||
     (LOAD(&r->stream.job)==0u && LOAD(&r->capture.press_mailbox)==0u))
   return LOAD(&r->ticket_generation);
  return LOAD(&r->press_ticket_floor);
 }
 uint32_t floor=UINT32_MAX;
 for(unsigned i=0u;i<LIVE_CONT_MAX_JOBS;i++)
  if(LOAD(&cs->jobs[i].state)!=LIVE_JOB_FREE && cs->jobs[i].ticket_floor<floor)
   floor=cs->jobs[i].ticket_floor;
 uint32_t h=LOAD(&cs->press_head),t=LOAD(&cs->press_tail);
 for(uint32_t k=h;k!=t && k-h<LIVE_CONT_MAX_JOBS;k++)
  if(cs->press_q[k%LIVE_CONT_MAX_JOBS].ticket_floor<floor)
   floor=cs->press_q[k%LIVE_CONT_MAX_JOBS].ticket_floor;
 return floor==UINT32_MAX?LOAD(&r->ticket_generation):floor;
}
struct live_async_jpg_note {
 char path[32];
 uint64_t size;
 uint32_t epoch;
 uint32_t gen;
};

static __attribute__((section(".r463_ext.hdf"),noinline,minsize))
void live_async_jpg_collect(const struct live_ticket *q,
                            struct live_async_jpg_note *notes, unsigned *n_notes, unsigned cap) {
 if(!q || !q->size || *n_notes>=cap) return;
 uint32_t plen=0u;
 while(plen<31u && q->path[plen]) plen++;
 if(ticket_ext_kind(q->path,plen)!=1) return;
 struct live_async_jpg_note *dst=&notes[(*n_notes)++];
 rt_copy(dst->path,q->path,32);
 dst->path[31]=0;
 dst->size=q->size;
 dst->epoch=q->card_epoch;
 dst->gen=q->generation;
}

static __attribute__((section(".r463_ext.hdf"),noinline,minsize))
void live_async_jpg_flush(const struct live_async_jpg_note *notes, unsigned n_notes) {
 for(unsigned i=0u;i<n_notes;i++)
  filmsim_async_notify_dcf_closed(notes[i].path,notes[i].size,notes[i].epoch,notes[i].gen);
}

static __attribute__((noinline,minsize)) void ticket_recount(struct live_runtime *r,const struct live_ticket *tab,unsigned cap){
 uint32_t n=0u;
 for(unsigned i=0u;i<cap;i++)if(tab[i].open && !tab[i].closed)n++;
 STORE(&r->ticket_active_cnt,n);
}

static __attribute__((noinline,minsize)) void live_ticket_open(struct live_runtime *r,void *file) {
 const uint8_t *p=file;uint32_t fd=*(const uint32_t *)(p+12),id=*(const uint32_t *)(p+0x28),n=*(const uint32_t *)(p+0x94);
 uint32_t disk=fd>>16,slot=fd&0xffff;
 if(disk>1||slot>=30||!n||n>=32||p[0x74+n])return;
 struct live_cont_state *cs=cont_enabled(r);
 int k=ticket_ext_kind((const char *)(p+0x74),n);
 /* Model 2A: accept .JPG/.HIF, plus primary A: .NEF when Primary CFB 100LIVE_ is active.
  * When Live Photo is OFF and idle, only track .JPG (needed by HDA1 async HDF): skip .NEF/.HIF
  * so 20 fps dual-card NEF bursts incur zero ticket_lock contention inside Nikon's ExFAT mutex! */
 if(cs){
  if(!k || (k==3 && (!live_storage_primary_100live() || p[0x74]!='A')))return;
 } else if(!LOAD(&r->requested) && !LOAD(&r->stream.job)) {
  if(k!=1)return;
 }
 uint64_t d=UINT64_C(0xa049d55b0)+(uint64_t)disk*0x3f570+(uint64_t)slot*0x21c8;
 if(!ticket_lock(r)){__atomic_add_fetch(&r->ticket_drops,1,__ATOMIC_RELAXED);return;}
 unsigned cap=0u;struct live_ticket *tab=ticket_table(r,&cap);
 struct live_ticket *t=0;
 struct live_async_jpg_note notes[2];unsigned n_notes=0u;
 /* Native file slots are recycled: a closed ticket on this descriptor is an
  * earlier file a pending Live may still need, so only an in-flight one is reused.
  * V71.7-r28: If an unclosed slot on this descriptor ALREADY finalized (size && success),
  * Nikon's reuse of descriptor d proves the previous file is closed (burst writer delayed
  * 0x408b7c1c teardown) — mark it closed instead of overwriting & dropping its Live Photo! */
 for(unsigned i=0;i<cap;i++)if(tab[i].open && !tab[i].closed && tab[i].descriptor==d){
  if(tab[i].size && tab[i].success){
   tab[i].closed=1;
   live_async_jpg_collect(&tab[i],notes,&n_notes,2u);
   continue;
  }
  t=&tab[i];break;
 }
 if(!t)for(unsigned i=0;i<cap;i++)if(!tab[i].open){t=&tab[i];break;}
 if(!t){uint32_t efloor=ticket_evict_floor(r);
  for(unsigned i=0;i<cap;i++){struct live_ticket *q=&tab[i];
   if(q->closed && q->generation<=efloor && (!t || q->generation<t->generation))t=q;}
  if(!t)for(unsigned i=0;i<cap;i++){struct live_ticket *q=&tab[i];
   if(q->generation<=efloor && (!t || q->generation<t->generation))t=q;}}
 if(t){*t=(struct live_ticket){0};t->descriptor=d;t->fd=fd;t->file_id=id;t->card_epoch=LOAD(&r->card_epoch);t->generation=++r->ticket_generation;
  struct live_cont_state *raw_cs=LOAD(&r->cont);
  if(raw_cs)STORE(&raw_cs->cur_ticket_gen,r->ticket_generation);
  rt_copy(t->path,p+0x74,32);t->open=1;}
 else r->ticket_drops++;
 ticket_recount(r,tab,cap);
 ticket_unlock(r);
 if(n_notes) live_async_jpg_flush(notes,n_notes);
}
__attribute__((minsize))
uint32_t live_finalize_wrap(void *file,uint64_t size) {
 struct live_runtime *r=state();
 if(file) {
  if(r) STORE(&r->dcf_last_act_us,now_us());
  p0_dcf_cap_on_finalize(file,size);
  z8_diag_on_photo_dcf_activity();
 }
 if(r && file && LOAD(&r->ticket_active_cnt)!=0u) {
  if(!ticket_lock(r)){__atomic_add_fetch(&r->ticket_drops,1,__ATOMIC_RELAXED);}
  else {
   uint32_t fd=*(uint32_t *)((uint8_t *)file+12);
   uint32_t id=*(uint32_t *)((uint8_t *)file+0x28),epoch=LOAD(&r->card_epoch),count=0;
   unsigned cap=0u;struct live_ticket *tab=ticket_table(r,&cap),*match=0;
   for(unsigned i=0;i<cap;i++) {
    struct live_ticket *q=&tab[i];
    if(q->open && !q->closed && q->fd==fd && q->file_id==id && q->card_epoch==epoch){match=q;count++;}
   }
   if(count==1)match->size=size;else if(count>1 || !cont_enabled(r))r->ticket_drops++;
   ticket_unlock(r);
  }
 }
 return FN(0x4085b6d4,uint32_t (*)(void *,uint64_t))(file,size);
}
__attribute__((minsize))
uint32_t live_event_wrap(uint32_t event,void *payload) {
 uint32_t result=FN(0x406bd954,uint32_t (*)(uint32_t,void *))(event,payload);
 if(event==0x04180002 && payload) {
  p0_dcf_cap_on_event(*(const uint32_t *)payload);
  z8_diag_on_photo_dcf_activity();
 }
 struct live_runtime *r=state();if(!r||event!=0x04180002||!payload)return result;
 STORE(&r->dcf_last_act_us,now_us());
 if(!LOAD(&r->requested) && !LOAD(&r->stream.job) &&
    LOAD(&r->ticket_active_cnt)==0u && !filmsim_runtime_async_is_busy())
  return result;
 if(!ticket_lock(r)){__atomic_add_fetch(&r->ticket_drops,1,__ATOMIC_RELAXED);return result;}
 uint32_t id=*(uint32_t *)payload,epoch=LOAD(&r->card_epoch);
 unsigned cap=0u,count=0;struct live_ticket *tab=ticket_table(r,&cap);
 uint64_t ts=now_us();
 struct live_async_jpg_note notes[4];unsigned n_notes=0u;
 /* V71.7-r18: Accept dual-card duplicate file_id (Slot A + Slot B) instead of dropping
  * 0x04180002 when count > 1, eliminating the 1.50 s fallback penalty on dual-card shots! */
 for(unsigned i=0;i<cap;i++)if(tab[i].open && tab[i].file_id==id && tab[i].card_epoch==epoch){
  int newly_ok=!tab[i].success;
  if(newly_ok){tab[i].success_us=ts;tab[i].success=1;}
  if(newly_ok && tab[i].closed && tab[i].size) live_async_jpg_collect(&tab[i],notes,&n_notes,4u);
  count++;
 }
 if(!count && !cont_enabled(r))r->ticket_drops++;
 ticket_unlock(r);
 if(n_notes) live_async_jpg_flush(notes,n_notes);
 return result;
}
__attribute__((minsize))
void live_closed_notify(uintptr_t descriptor) {
 struct live_runtime *r=state();
 live_dcf_note_close(r,descriptor);
 p0_dcf_cap_on_close(descriptor);
 z8_diag_on_photo_dcf_activity();
 if(!r || LOAD(&r->ticket_active_cnt)==0u)return;
 if(!ticket_lock(r)){__atomic_add_fetch(&r->ticket_drops,1,__ATOMIC_RELAXED);return;}
 unsigned cap=0u;struct live_ticket *tab=ticket_table(r,&cap);uint32_t epoch=LOAD(&r->card_epoch);
 uint64_t tclose=now_us();
 struct live_async_jpg_note notes[4];unsigned n_notes=0u;
 for(unsigned i=0;i<cap;i++)if(tab[i].open && !tab[i].closed && tab[i].descriptor==descriptor && tab[i].card_epoch==epoch){
  tab[i].closed=1;
  if(!tab[i].success && !tab[i].success_us)tab[i].success_us=tclose;
  if(tab[i].size) live_async_jpg_collect(&tab[i],notes,&n_notes,4u);
 }
 ticket_recount(r,tab,cap);
 ticket_unlock(r);
 if(n_notes) live_async_jpg_flush(notes,n_notes);
}
static int live_encode_cancel(void *p){
 struct live_runtime *r=p;struct live_cont_state *cs=LOAD(&r->cont);
 return !LOAD(&r->capture.requested)||LOAD(&r->shutdown)||LOAD(&r->standby_pause)||LOAD(&r->crumb_pad)==2u||(cs && LOAD(&cs->power_abort)!=0u);
}
static int live_twin_cancel(void *p){
 struct live_runtime *r=p;struct live_cont_state *cs=cont_enabled(r);
 return live_encode_cancel(p)||LOAD(&r->crumb_pad)>=1u||
        (cs ? live_cont_ready_jobs(cs)>0u : (LOAD(&r->stream.job)!=0u||LOAD(&r->capture.press_mailbox)!=0u));
}
static void live_encode_yield(void *p){
 struct live_runtime *r=p;
 /* V71.7-r28: Rate-limited (>=55 ms) animation-only poll keeps the 16 fps LIVE busy
  * sweep smooth across pre_udta and .MOV writes without GUI-mutex contention! */
 live_ui_poll_anim();
 if(r)__atomic_fetch_add(&r->poll_count,1u,__ATOMIC_RELAXED);
 la_native_yield();
}
static void live_copy_yield(void *p){
 (void)p;
 live_ui_poll_anim();
 la_native_yield();
}
static __attribute__((minsize)) void live_encode_event(void *p,unsigned event) {
 struct live_runtime *r=p;
 if(event>=10){
  /* V71.7-r18: Event 11 (.MOV written) unpins continuous audio ring early before Phase 4 JPG copy;
   * Event 13 (.MAN closed & playback-ready) bumps 0xa1171b060 so pb_worker pops badge within <=10 ms! */
  if(event==11u){struct live_cont_state *cs=LOAD(&r->cont);if(cs)STORE(&cs->audio_pin,0u);}
  else if(event==13u)__atomic_fetch_add(LIVE_MUX_SEQ,1u,__ATOMIC_RELEASE);
  rt_log(&r->stream,now_us(),EV_MUX_STAGE,event-10,now_us()-r->encode_started_us);return;
 }
 if(event==0){r->frame_encode_completed=0;r->frame_encode_finished_us=0;r->frame_encode_started_us=now_us();}
 else if(event==1)r->frame_encode_completed++;
 else if(event==2)r->frame_encode_finished_us=now_us();
 else if(event==3){struct live_cont_state *cs=LOAD(&r->cont);if(cs)STORE(&cs->ring.mux_pin_seq,UINT64_MAX);}
}
static int live_pair_q_cancel(void *p){
 struct live_runtime *r=p;struct live_cont_state *cs=cont_enabled(r);
 return live_encode_cancel(p)||live_standby_quiesce()!=0u||
        LOAD(&r->crumb_pad)>=1u||live_playback_view()||
        (cs ? live_cont_has_work(cs) : (LOAD(&r->stream.job)!=0u||LOAD(&r->capture.press_mailbox)!=0u));
}
static LIVE_EXT_SEC int live_journal_recover_cancel(void *p){
 struct live_runtime *r=p;
 struct live_cont_state *raw_cs=LOAD(&r->cont);
 struct live_cont_state *cs=live_cont_enabled(raw_cs)?raw_cs:0;
 return !livephoto_is_module_loaded()||LOAD(&r->shutdown)||LOAD(&r->standby_pause)||
        live_standby_quiesce()!=0u||(raw_cs && LOAD(&raw_cs->power_abort)!=0u)||
        LOAD(&r->crumb_pad)>=1u||live_playback_view()||
        *(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03bd062c)!=0u||
        *(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03f31a68)!=0u||
        *(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31a6c)!=0u||
        (cs ? live_cont_has_work(cs) : (LOAD(&r->stream.job)!=0u||LOAD(&r->capture.press_mailbox)!=0u));
}
struct live_pair_journal_rt {
 struct live_pair_journal j;
 uint64_t boot_ready_us;
 uint32_t card_epoch_seen;
 uint32_t recovered_copies,pruned_stale,boot_cleanups,journal_errors;
};
static LIVE_EXT_SEC struct live_pair_journal_rt *live_pair_journal_rt_get(struct live_runtime *r,int alloc){
 struct live_cont_state *cs=LOAD(&r->cont);
 if(!cs)return 0;
 struct live_pair_journal_rt *pj=LOAD(&cs->pair_j);
 if(!pj && alloc){
  pj=FN(0x40d2c408,void *(*)(uint32_t,uint32_t))((uint32_t)sizeof(*pj),0u);
  if(pj){
   live_pair_journal_init(&pj->j);
   pj->boot_ready_us=now_us();
   pj->card_epoch_seen=LOAD(&r->card_epoch);
   pj->recovered_copies=0u;pj->pruned_stale=0u;pj->boot_cleanups=0u;pj->journal_errors=0u;
   STORE(&cs->pair_j,pj);
  }
 }
 return pj;
}
static LIVE_EXT_SEC void live_pair_journal_ensure_loaded(
 struct live_runtime *r,struct live_pair_journal_rt *pj,const live_file_ops *ops){
 uint32_t ep=LOAD(&r->card_epoch);
 if(pj->card_epoch_seen!=ep){
  live_pair_journal_init(&pj->j);
  pj->card_epoch_seen=ep;
  pj->boot_ready_us=now_us();
 }
 if(!pj->j.loaded)(void)live_pair_journal_load(&pj->j,ops,log_drive());
}
static LIVE_EXT_SEC int pj_skip_live_slot(void *ctx,const char *dst_jpg){
 struct live_runtime *r=ctx;
 const struct live_pair_queue *pq=LIVE_PAIR_Q;
 if(pq->magic!=LIVE_PAIR_Q_MAGIC)return 0;
 int live_on=(LOAD(&r->capture.requested)!=0u && r->capture.descriptor!=0);
 for(unsigned i=0u;i<LIVE_PAIR_Q_SLOTS;i++){
  uint32_t st=LOAD(&pq->slots[i].state);
  if(!st)continue;
  if(st==2u || (st==1u && live_on)){
   const char *a=pq->slots[i].dst_jpg,*b=dst_jpg;
   while(*a && *a==*b){a++;b++;}
   if(*a==*b)return 1;
  }
 }
 return 0;
}
static LIVE_EXT_SEC void live_pair_journal_rt_step(struct live_runtime *r){
 if(live_journal_recover_cancel(r) || live_bg_copy_active() || filmsim_hda_path_pending(0))return;
 struct live_pair_journal_rt *pj=live_pair_journal_rt_get(r,1);
 if(!pj)return;
 uint64_t tn=now_us();
 uint32_t ep=LOAD(&r->card_epoch);
 if(pj->card_epoch_seen!=ep){
  live_pair_journal_init(&pj->j);
  pj->card_epoch_seen=ep;
  pj->boot_ready_us=tn;
  return;
 }
 /* Wait 2.5 s stable idle after boot/card-swap before first boot scan & recovery. */
 if(!pj->boot_ready_us){pj->boot_ready_us=tn;return;}
 if(tn>=pj->boot_ready_us && tn-pj->boot_ready_us<UINT64_C(2500000))return;
 live_native_file_context fc;memset(&fc,0,sizeof(fc));
 fc.user=r;fc.cancelled=live_journal_recover_cancel;fc.yield=live_copy_yield;
 live_file_ops ops;live_native_file_ops(&ops,&fc);
 if(!pj->j.loaded){
  if(live_pair_journal_load(&pj->j,&ops,log_drive()))return;
 }
 if(!live_pair_journal_has_pending(&pj->j))return;
 /* Quick pre-check whether any pending journal item is eligible (not owned by active LIVE_PAIR_Q). */
 int any=0;
 for(unsigned i=0u;i<LIVE_PAIR_JOURNAL_MAX;i++){
  if(pj->j.disk.entries[i].state==1u && !pj_skip_live_slot(r,pj->j.disk.entries[i].dst_jpg)){any=1;break;}
 }
 if(!any)return;
 /* Allocate independent normal-heap 256 KiB staging buffer (NEVER Class 0x24!). */
 void *raw_io=FN(0x40d2c408,void *(*)(uint32_t,uint32_t))(262144u+64u,0u);
 if(!raw_io)return;
 uint8_t *pio=(uint8_t *)(((uintptr_t)raw_io+63u)&~(uintptr_t)63u);
 struct live_pair_queue *pq=LIVE_PAIR_Q;
 twin_lock(r);
 if(live_journal_recover_cancel(r) || live_bg_copy_active()){
  twin_unlock(r);
  FN(0x40d2c448,void (*)(void *))(raw_io);
  return;
 }
 if(pq->magic!=LIVE_PAIR_Q_MAGIC){memset(pq,0,sizeof(*pq));pq->magic=LIVE_PAIR_Q_MAGIC;}
 STORE(&pq->active,2u);
 twin_unlock(r);
 uint32_t copied=0u,pruned=0u,cleaned=0u,paused=0u,errs=0u;
 int rc=live_pair_journal_process_one(&pj->j,&ops,pio,262144u,pj_skip_live_slot,r,
                                      &copied,&pruned,&cleaned,&paused,&errs);
 pq->copies+=copied;pq->pauses+=paused;pq->errors+=errs;
 pj->recovered_copies+=copied;pj->pruned_stale+=pruned;pj->boot_cleanups+=cleaned;pj->journal_errors+=errs;
 pq->last_rc=(rc<0)?(uint32_t)(-rc):0u;
 STORE(&pq->active,0u);
 FN(0x40d2c448,void (*)(void *))(raw_io);
 if(copied||pruned||errs||rc==-2)
  rt_log(&r->stream,now_us(),EV_MUX_END,0x300u|((rc<0)?(uint32_t)(-rc):0u),
         (uint64_t)copied|((uint64_t)pruned<<16)|((uint64_t)cleaned<<32)|((uint64_t)paused<<48));
}
static __attribute__((noinline,minsize)) void extract_stem(char out[32],const char *path){
 unsigned k=0;while(k<30u && path[k+1u] && path[k+1u]!='.'){out[k]=path[k+1u];k++;}
 out[k]=0;
}
static LIVE_HEIF_SEC void rt_set_dst_ext(char *dst,int kind){
 unsigned dlen=0u;
 while(dlen<128u && dst[dlen])dlen++;
 if(dlen>=4u && dst[dlen-4u]=='.'){
  if(kind==2){dst[dlen-3u]='H';dst[dlen-2u]='I';dst[dlen-1u]='F';}
  else if(kind==1){dst[dlen-3u]='J';dst[dlen-2u]='P';dst[dlen-1u]='G';}
 }
}
static __attribute__((section(".live_extra"),noinline,minsize)) int stem_match(const char *path,const char *stem){
 if(!stem[0])return 0;
 unsigned k=0;while(k<30u && stem[k] && path[k+1u]==stem[k])k++;
 return stem[k]==0 && path[k+1u]=='.';
}
static __attribute__((section(".live_extra"),noinline,minsize)) int ticket_ready(const struct live_ticket *q,uint64_t tn,uint64_t ready_ref){
 if(!q || !q->size)return 0;
 if(q->closed)
  return q->success ||
   (q->success_us && tn>=q->success_us && tn-q->success_us>=UINT64_C(1500000)) ||
   (!q->success_us && ready_ref && tn>=ready_ref && tn-ready_ref>=UINT64_C(1500000));
 /* V71.7-r28: Real-Z8 burst fallback — Nikon finalized size and fired 0x04180002
  * (write complete) but delayed 0x408b7c1c descriptor close during continuous bursts.
  * After 500 ms post-0x04180002 grace, avoid 12 s EV_MUX_ABORT 0x544f timeouts. */
 return q->success && q->success_us && tn>=q->success_us && tn-q->success_us>=UINT64_C(500000);
}
static __attribute__((section(".live_extra"),noinline,minsize)) int pair_q_has_stem(const char *path,uint32_t epoch){
 const struct live_pair_queue *pq=LIVE_PAIR_Q;
 if(pq->magic!=LIVE_PAIR_Q_MAGIC)return 0;
 for(unsigned i=0;i<LIVE_PAIR_Q_SLOTS;i++)
  if(LOAD(&pq->slots[i].state) && pq->slots[i].epoch==epoch && stem_match(path,pq->slots[i].folder_stem))
   return 1;
 return 0;
}
static __attribute__((noinline,minsize)) int bg_mux_idle(struct live_runtime *r,struct live_cont_state *cs){
 return cs ? (!live_cont_ready_jobs(cs) && !LOAD(&cs->mux_active))
           : (!LOAD(&r->stream.job) && !LOAD(&r->capture.press_mailbox));
}
static LIVE_EXT_SEC void live_pair_q_enqueue_ex(
 struct live_runtime *r,const char *stem_path,const char *src_jpg,uint64_t src_size,
 const char *dst_jpg,const char uuid[36],uint32_t epoch,uint32_t floor,uint64_t tn){
 struct live_pair_queue *pq=LIVE_PAIR_Q;
 if(pq->magic!=LIVE_PAIR_Q_MAGIC){memset(pq,0,sizeof(*pq));pq->magic=LIVE_PAIR_Q_MAGIC;}
 struct live_pair_slot *sl=0,*oldest=0;
 for(unsigned i=0;i<LIVE_PAIR_Q_SLOTS;i++){
  struct live_pair_slot *s=&pq->slots[i];
  uint32_t st=LOAD(&s->state);
  if(st==1u && (s->epoch!=epoch || tn>s->deadline_us)){STORE(&s->state,0u);pq->timeouts++;st=0u;}
  if(!st){if(!sl)sl=s;}
  else if(st==1u && (!oldest || s->seq<oldest->seq))oldest=s;
 }
 if(!sl){if(!oldest)goto persist;sl=oldest;pq->timeouts++;}
 extract_stem(sl->folder_stem,stem_path);
 rt_copy(sl->dst_jpg,dst_jpg,32);sl->dst_jpg[31]=0;
 if(src_jpg && src_jpg[0] && src_size){rt_copy(sl->src_jpg,src_jpg,32);sl->src_jpg[31]=0;sl->src_size=src_size;}
 else {sl->src_jpg[0]=0;sl->src_size=0;}
 rt_copy(sl->uuid,uuid,36);
 sl->epoch=epoch;sl->floor=floor;sl->seq=++pq->seq_next;sl->deadline_us=tn+UINT64_C(30000000);
 STORE(&sl->state,1u);
persist:
 {
  struct live_pair_journal_rt *pj=live_pair_journal_rt_get(r,1);
  if(pj){
   char stem[32];extract_stem(stem,stem_path);
   live_native_file_context fc;memset(&fc,0,sizeof(fc));
   fc.user=r;live_file_ops ops;live_native_file_ops(&ops,&fc);
   live_pair_journal_ensure_loaded(r,pj,&ops);
   (void)live_pair_journal_add(&pj->j,&ops,stem,src_jpg,src_size,dst_jpg,uuid);
  }
 }
}
static LIVE_EXT_SEC void live_pair_q_step(struct live_runtime *r){
 struct live_pair_queue *pq=LIVE_PAIR_Q;
 struct live_cont_state *cs=cont_enabled(r);
 if(pq->magic!=LIVE_PAIR_Q_MAGIC || !bg_mux_idle(r,cs))return;
 /* If Live Photo was toggled OFF, drop idle RAM slots so journal recovery completes them with heap I/O. */
 if(!LOAD(&r->capture.requested)){
  for(unsigned i=0;i<LIVE_PAIR_Q_SLOTS;i++)
   if(LOAD(&pq->slots[i].state)==1u)STORE(&pq->slots[i].state,0u);
  return;
 }
 uint64_t tn=now_us();uint32_t cur_epoch=LOAD(&r->card_epoch);
 struct live_pair_slot *best=0,*unmatched=0;
 for(unsigned i=0;i<LIVE_PAIR_Q_SLOTS;i++){
  struct live_pair_slot *s=&pq->slots[i];
  if(LOAD(&s->state)!=1u)continue;
  if(s->src_size && filmsim_hda_path_pending(s->src_jpg)){
   /* Barrier: wait for HDA1 (RAM fast-path or Flag overflow queue) to finish grading
    * & replacing DSC_xxxx.JPG before copying into 100LIVE_/, and keep deadline fresh. */
   if(s->epoch==cur_epoch && tn+UINT64_C(15000000)>s->deadline_us)
    s->deadline_us=tn+UINT64_C(15000000);
   continue;
  }
  if(s->epoch!=cur_epoch || tn>s->deadline_us){STORE(&s->state,0u);pq->timeouts++;continue;}
  if(!s->src_size){if(!unmatched || s->seq<unmatched->seq)unmatched=s;}
  else if(!best || s->seq<best->seq)best=s;
 }
 if(unmatched && ticket_lock(r)){
  unsigned cap=0u;struct live_ticket *tab=ticket_table(r,&cap);
  for(unsigned i=0;i<LIVE_PAIR_Q_SLOTS;i++){
   struct live_pair_slot *s=&pq->slots[i];
   if(LOAD(&s->state)!=1u || s->src_size)continue;
   uint64_t ref=s->deadline_us-UINT64_C(30000000);
   for(unsigned j=0;j<cap;j++){
    struct live_ticket *q=&tab[j];
    if(!q->open||q->generation<=s->floor||q->card_epoch!=s->epoch||(q->path[0]!='A'&&q->path[0]!='B'))continue;
    unsigned n=0;while(n<32 && q->path[n])n++;
    int qk=ticket_ext_kind(q->path,n);
    if((qk!=1 && qk!=2) || !stem_match(q->path,s->folder_stem) || !ticket_ready(q,tn,ref))continue;
    char old_dst[32];rt_copy(old_dst,s->dst_jpg,32);old_dst[31]=0;
    rt_copy(s->src_jpg,q->path,32);s->src_size=q->size;q->open=0;
    rt_set_dst_ext(s->dst_jpg,qk);
    struct live_pair_journal_rt *pj=live_pair_journal_rt_get(r,0);
    if(pj)(void)live_pair_journal_set_src(&pj->j,0,old_dst,s->src_jpg,s->src_size);
    if(!best || s->seq<best->seq)best=s;
    break;
   }
  }
  ticket_unlock(r);
 }
 if(!best || live_pair_q_cancel(r) || filmsim_hda_path_pending(best->src_jpg))return;
 twin_lock(r);
 void *work=LOAD(&r->stream.work);
 uint8_t *fb=cs?LOAD(&cs->mux_io):LOAD(&r->stream.frozen_bytes);
 if(!r->capture.descriptor||!work||!fb||live_pair_q_cancel(r)||live_bg_copy_active()){twin_unlock(r);return;}
 STORE(&best->state,2u);STORE(&pq->active,1u);
 twin_unlock(r);
 live_native_file_context fc;memset(&fc,0,sizeof(fc));
 fc.user=r;fc.cancelled=live_pair_q_cancel;fc.yield=live_copy_yield;
 live_file_ops ops;live_native_file_ops(&ops,&fc);
 uint8_t *pio=(uint8_t *)(((uintptr_t)fb+63u)&~(uintptr_t)63u);
 int rc=live_pair_copy_jpg(work,&ops,best->src_jpg,best->src_size,best->dst_jpg,best->uuid,pio,524288u);
 pq->last_rc=(uint32_t)(-rc);
 if(rc==-2){pq->pauses++;STORE(&best->state,1u);}
 else {
  if(rc)pq->errors++;else pq->copies++;
  struct live_pair_journal_rt *pj=live_pair_journal_rt_get(r,0);
  if(pj){
   live_native_file_context jfc;memset(&jfc,0,sizeof(jfc));
   jfc.user=r;live_file_ops jops;live_native_file_ops(&jops,&jfc);
   (void)live_pair_journal_remove(&pj->j,&jops,best->dst_jpg);
  }
  STORE(&best->state,0u);
 }
 STORE(&pq->active,0u);
 rt_log(&r->stream,now_us(),EV_MUX_END,0x200u|(uint32_t)(-rc),(uint64_t)fc.last_native_error);
}
/* Second card: the twin JPG has the same folder/stem on the other volume and was opened
 * after the same press. Wait (bounded) until the native writer has closed it. */
static __attribute__((noinline,minsize)) void live_twin_step(struct live_runtime *r) {
 struct live_twin *tw=LIVE_TWIN;
 struct live_cont_state *cs=cont_enabled(r);
 if(tw->magic!=LIVE_TWIN_MAGIC||LOAD(&tw->state)!=1||!bg_mux_idle(r,cs))return;
 if(LOAD(&r->card_epoch)!=tw->epoch||LOAD(&r->shutdown)||LOAD(&r->standby_pause)||LOAD(&r->crumb_pad)>=1u||now_us()>tw->deadline_us){
  twin_lock(r);if(LOAD(&tw->state)==1u){STORE(&tw->state,0u);tw->timeouts++;}twin_unlock(r);return;
 }
 if(!ticket_lock(r))return;
 unsigned cap=0u;struct live_ticket *tab=ticket_table(r,&cap);
 struct live_ticket t={0},*hit=0;char other=tw->source[0]=='A'?'B':'A';
 for(unsigned i=0;i<cap;i++){struct live_ticket *q=&tab[i];
  if(!q->open||q->generation<=tw->floor||q->card_epoch!=tw->epoch||q->path[0]!=other)continue;
  unsigned k=1;while(k<32&&q->path[k]==tw->source[k]&&q->path[k])k++;
  if(k<32&&(q->path[k]||tw->source[k]))continue;
  hit=q;break;}
 if(hit&&ticket_ready(hit,now_us(),tw->deadline_us-UINT64_C(20000000))){t=*hit;hit->open=0;}
 ticket_unlock(r);if(!t.open)return;
 twin_lock(r);
 void *work=LOAD(&r->stream.work);
 uint8_t *fb=cs?LOAD(&cs->mux_io):LOAD(&r->stream.frozen_bytes);
 if(LOAD(&tw->state)!=1u||!work||!fb||live_twin_cancel(r)){if(LOAD(&tw->state)==1u)STORE(&tw->state,0u);twin_unlock(r);return;}
 STORE(&tw->state,2u);
 twin_unlock(r);
 live_native_file_context fc={.user=r,.cancelled=live_twin_cancel,.yield=live_encode_yield,.encode_event=live_encode_event};live_file_ops ops;live_native_file_ops(&ops,&fc);
 unsigned cleanup=0;
 uint8_t *twin_io=(uint8_t *)(((uintptr_t)fb+63u)&~(uintptr_t)63u);
 int rc=live_write_twin_io(work,&ops,tw->source,tw->mov_bytes,t.path,t.size,tw->uuid,t.card_epoch,twin_io,524288u,&cleanup);
 rt_copy(tw->path,t.path,32);
 tw->result=(uint32_t)(-rc);tw->cleanup=cleanup;if(rc)tw->errors++;else tw->copies++;
 rt_log(&r->stream,now_us(),EV_MUX_END,0x100u|(uint32_t)(-rc),(uint64_t)fc.last_native_error);
 STORE(&tw->state,0);
}
/* Pre-encode Nikon udta/NCDT into cs->ncdt_buf while waiting for deferred DSC_xxxx.JPG close. */
struct ncdt_mem_ctx { struct live_runtime *r; uint8_t *buf; size_t cap; };
static __attribute__((minsize)) int ncdt_mem_frame(void *ctx,uint32_t idx,void *out,size_t n) {
 struct ncdt_mem_ctx *m=ctx;
 if(live_encode_cancel(m->r))return -1;
 return live_stream_preview_frame(&m->r->stream,idx,out,n);
}
static __attribute__((minsize)) int ncdt_mem_put(void *ctx,uint64_t at,const void *p,size_t n) {
 struct ncdt_mem_ctx *m=ctx;
 if(live_encode_cancel(m->r) || at>m->cap || n>m->cap-at)return -1;
 live_fast_copy(m->buf+at,(const uint8_t *)p,n);
 return 0;
}
static __attribute__((minsize)) void ncdt_mem_yield(void *ctx){struct ncdt_mem_ctx *m=ctx;live_encode_yield(m->r);}
static LIVE_EXT_SEC void live_cont_preencode_ncdt(
 struct live_runtime *r,struct live_cont_state *cs,struct live_cap_job *j) {
 if(!cs->ncdt_buf || !LOAD(&j->preview_valid) || cs->ncdt_job_seq==j->seq_id ||
    !r->stream.preview_scratch || !r->stream.work || live_encode_cancel(r))return;
 /* Guard scratch/ncdt_buf/job_previews against concurrent teardown during POST_ROLL pre-encode. */
 STORE(&cs->mux_active,1u);
 __atomic_thread_fence(__ATOMIC_SEQ_CST);
 uint32_t jst=LOAD(&j->state);
 if(live_encode_cancel(r) || (jst!=LIVE_JOB_POST_ROLL && jst!=LIVE_JOB_READY_TO_MUX) ||
    !cs->ncdt_buf || !r->stream.preview_scratch || !r->stream.work){
  STORE(&cs->mux_active,0u);return;
 }
 uint64_t span=(j->au_end_seq>j->au_start_seq)?(j->au_end_seq-j->au_start_seq):0u;
 uint32_t pred_frames=(span>0u && span<=LIVE_MAX_FRAMES)?(uint32_t)span:90u;
 uint32_t pred_audio=r->stream.tune.audio?1u:0u;
 /* Predict orientation from last shot (defaults to 1); actual frames & audio are patched in-place at mux. */
 uint32_t pred_o=(cs->mux_preview_orient>=1u && cs->mux_preview_orient<=8u)?cs->mux_preview_orient:1u;
 cs->mux_preview_slot=j->preview_slot;cs->mux_preview_orient=pred_o;
 struct ncdt_mem_ctx mc={r,cs->ncdt_buf,LIVE_CONT_NCDT_CACHE};
 LivePreviewWriter nw={&mc,ncdt_mem_frame,ncdt_mem_put,ncdt_mem_yield};
 LiveNikonFacts facts={r->stream.width,r->stream.height,pred_frames,LIVE_W5_FPS_NUM,LIVE_W5_FPS_DEN,
                       live_encoder_codec()==LIVE_CODEC_HEVC?3u:2u,pred_audio,(uint16_t)pred_o};
 uint64_t ne=0u;
 int prc=live_nikon_metadata_write(&nw,r->stream.preview_scratch,LIVE_PREVIEW_FRAME_BYTES,
                                   r->stream.work->io,262144u,0u,&ne,&facts);
 if(!prc && ne>0u && ne<=LIVE_CONT_NCDT_CACHE){
  cs->ncdt_job_seq=j->seq_id;
  cs->ncdt_len=(uint32_t)ne;cs->ncdt_orient=pred_o;cs->ncdt_frames=pred_frames;
  cs->ncdt_has_audio=(uint8_t)pred_audio;j->ncdt_ready=1u;
 } else {
  cs->ncdt_len=0u;
  if(!live_encode_cancel(r))cs->ncdt_job_seq=j->seq_id;
 }
 STORE(&cs->mux_active,0u);
}
static __attribute__((noinline,minsize)) int live_try_encode(struct live_runtime *r) {
 struct live_cont_state *cs=cont_enabled(r);
 struct live_cap_job *cj=0;
 uint32_t floor_at_pair=0u;
 uint64_t job_press_us=0u;
 if(cs) {
  /* Strict FIFO: select oldest READY_TO_MUX job, never overtaking an older POST_ROLL job.
   * While the oldest job is in POST_ROLL and its preview snapshot is ready, pre-encode
   * the 4 udta/NCDT preview JPEGs right inside the 1.50 s post-roll window! */
  uint32_t min_post=UINT32_MAX,min_ready=UINT32_MAX;
  struct live_cap_job *oldest_post=0;
  for(unsigned i=0u;i<LIVE_CONT_MAX_JOBS;i++) {
   uint32_t st=LOAD(&cs->jobs[i].state);
   if(st==LIVE_JOB_POST_ROLL && cs->jobs[i].seq_id<min_post){min_post=cs->jobs[i].seq_id;oldest_post=&cs->jobs[i];}
   if(st==LIVE_JOB_READY_TO_MUX && cs->jobs[i].seq_id<min_ready){min_ready=cs->jobs[i].seq_id;cj=&cs->jobs[i];}
  }
  if(!cj || min_post<min_ready){
   if(oldest_post && LOAD(&oldest_post->exp_confirmed) &&
      LOAD(&oldest_post->preview_valid) && cs->ncdt_job_seq!=oldest_post->seq_id)
    live_cont_preencode_ncdt(r,cs,oldest_post);
   return 0;
  }
  if(live_encode_cancel(r)){
   if(live_cont_abort_pending(cs))rt_log(&r->stream,now_us(),EV_MUX_ABORT,LOAD(&r->crumb_pad),0);
   return 0;
  }
  floor_at_pair=cj->ticket_floor;job_press_us=cj->press_us;
 } else {
  if(LOAD(&r->stream.job)!=2)return 0;
  if(live_encode_cancel(r)){
   if(live_stream_abort_pending_job(&r->stream))
    rt_log(&r->stream,now_us(),EV_MUX_ABORT,LOAD(&r->crumb_pad),0);
   return 0;
  }
  if(LOAD(&r->audio_phase)==1u)return 0;
  floor_at_pair=LOAD(&r->press_ticket_floor);job_press_us=r->capture.press_us;
 }
 if(!ticket_lock(r))return cs?1:0;
 int p100=live_storage_primary_100live();
 unsigned cap=0u;struct live_ticket *tab=ticket_table(r,&cap);
 struct live_ticket t={0},*first=0,*a_nef=0,*b_jpg=0;uint32_t epoch=LOAD(&r->card_epoch);
 for(unsigned i=0;i<cap;i++) {struct live_ticket *q=&tab[i];
  if(!q->open || q->generation<=floor_at_pair || q->card_epoch!=epoch)continue;
  unsigned n=0;while(n<32 && q->path[n])n++;
  int kind=ticket_ext_kind(q->path,n);
  if(p100){
   if(kind==1 || kind==2){
    if(pair_q_has_stem(q->path,epoch))continue;
    if(q->path[0]=='A'){if(!first || q->generation<first->generation)first=q;}
    else if(q->path[0]=='B'){if(!b_jpg || q->generation<b_jpg->generation)b_jpg=q;}
   } else if(kind==3 && q->path[0]=='A'){
    if(!a_nef || q->generation<a_nef->generation)a_nef=q;
   }
  } else if(kind==1 || kind==2){
   if(!first || q->generation<first->generation)first=q;
  }
 }
 uint64_t tn=now_us();
 int timed_out=0,t_is_nef=0,t_want_hif=0;
 if(p100 && a_nef && a_nef->closed && !a_nef->size){a_nef->open=0;a_nef=0;}
 struct live_ticket *cand=first ? first : (a_nef ? a_nef : b_jpg);
 int first_seen=(cand!=0);
 uint64_t ready_ref=cs ? cj->ready_since_us : (r->stream.clip_end ? r->stream.clip_end : job_press_us);
 int nef_stalled=(a_nef && !ticket_ready(a_nef,tn,ready_ref) &&
                  ready_ref && tn>=ready_ref && tn-ready_ref>=UINT64_C(500000));
 if(ticket_ready(first,tn,ready_ref)){
  t=*first;first->open=0;
  if(a_nef){char stem[32];extract_stem(stem,t.path);if(stem_match(a_nef->path,stem))a_nef->open=0;}
 } else if(p100 && ticket_ready(a_nef,tn,ready_ref)){
  t=*a_nef;a_nef->open=0;t_is_nef=1;
  char stem[32];extract_stem(stem,t.path);
  for(unsigned i=0;i<cap;i++){
   struct live_ticket *q=&tab[i];
   if(!q->open || q->generation<=floor_at_pair || q->card_epoch!=epoch)continue;
   unsigned n=0;while(n<32 && q->path[n])n++;
   if(ticket_ext_kind(q->path,n)==2 && stem_match(q->path,stem)){t_want_hif=1;break;}
  }
 } else if(p100 && !first && (!a_nef || nef_stalled) && ticket_ready(b_jpg,tn,ready_ref)){
  if(a_nef)a_nef->open=0;
  t=*b_jpg;b_jpg->open=0;
 } else {
  int first_closed_zero=(cand && cand->closed && !cand->size);
  int wait_grace=(cand && cand->closed && cand->size && cand->success_us &&
                  tn>=cand->success_us && tn-cand->success_us<UINT64_C(1500000));
  uint64_t ref_us=cs ? cj->ready_since_us : job_press_us;
  uint64_t wait_us=cs
   ? (first_seen ? (first_closed_zero ? UINT64_C(2000000) : UINT64_C(12000000))
                 : (cj->exp_confirmed ? UINT64_C(12000000) : UINT64_C(2000000)))
   : (first_seen ? (first_closed_zero ? UINT64_C(4000000) : UINT64_C(15000000))
                 : UINT64_C(20000000));
  if(!wait_grace && ref_us && tn>ref_us && tn-ref_us>wait_us){
   timed_out=1;
   if(cand)cand->open=0;
  }
 }
 ticket_unlock(r);
 if(!t.open){
  if(cs) {
   if(timed_out) {
    uint32_t exp=LIVE_JOB_READY_TO_MUX;
    if(__atomic_compare_exchange_n(&cj->state,&exp,LIVE_JOB_FREE,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
     if(cs->ncdt_job_seq==cj->seq_id){cs->ncdt_job_seq=0;cs->ncdt_len=0;}
     rt_log(&r->stream,tn,EV_MUX_ABORT,0x544fu,cj->seq_id);
    }
    return live_cont_ready_jobs(cs)>0u?1:0;
   }
   /* While waiting for DSC_xxxx.JPG/.HIF to close (e.g. deferred FilmSim photo0), pre-encode NCDT! */
   live_cont_preencode_ncdt(r,cs,cj);
   return first_seen?1:0;
  }
  if(timed_out){
   if(live_stream_abort_pending_job(&r->stream))
    rt_log(&r->stream,tn,EV_MUX_ABORT,0x544fu,0);
  }
  return 0;
 }
 unsigned count=0u;uint32_t last_dur=0u;uint32_t audio=0u;
 if(cs) {
  uint32_t exp=LIVE_JOB_READY_TO_MUX;
  if(!__atomic_compare_exchange_n(&cj->state,&exp,LIVE_JOB_MUXING,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return 0;
  STORE(&cs->mux_active,1u);
  if(live_encode_cancel(r)){
   rt_log(&r->stream,now_us(),EV_MUX_ABORT,LOAD(&r->crumb_pad),3u);
   STORE(&cs->mux_active,0u);STORE(&cj->state,LIVE_JOB_FREE);return 0;
  }
  /* Dekker-safe zero-copy pin on cont_ring before reading entries/bytes. */
  STORE(&cs->ring.mux_pin_seq,cj->au_start_seq);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  uint64_t ev=LOAD(&cs->ring.evict_seq),bs=LOAD(&cs->ring.base_seq),nx=LOAD(&cs->ring.next_seq);
  count=(cj->au_end_seq>cj->au_start_seq)?(unsigned)(cj->au_end_seq-cj->au_start_seq):0u;
  if(!count || count>LIVE_MAX_FRAMES || ev>cj->au_start_seq || bs>cj->au_start_seq || cj->au_end_seq>nx || !cs->ring.data) {
   STORE(&cs->ring.mux_pin_seq,UINT64_MAX);STORE(&cs->mux_active,0u);STORE(&cj->state,LIVE_JOB_FREE);
   rt_log(&r->stream,now_us(),EV_MUX_ABORT,0x50494eu,cj->seq_id);
   return live_cont_ready_jobs(cs)>0u?1:0;
  }
  for(unsigned i=0u;i<count;i++) {
   const struct au_entry *e=cont_ring_entry(&cs->ring,cj->au_start_seq+i);
   r->stream.frozen[i]=(live_input_au){cs->ring.data+e->offset,e->size,e->pts};
  }
  last_dur=cj->last_duration_us;
  /* Lock-free continuous audio slice pin. */
  STORE(&cs->audio_pin,1u);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  uint32_t aep=LOAD(&r->audio_z8.resume_bridge);
  struct live_audio_info ainfo={0};uint64_t afi=0u;
  struct live_audio_window aw={cj->clip_start_us,cj->clip_end_us};
  int arc=live_audio_window_info(&r->audio,aw,0,&ainfo,&afi);
  if(arc==LAUDIO_GAP)arc=live_audio_window_info(&r->audio,aw,1,&ainfo,&afi);
  if(!arc && ainfo.frames){
   r->audio_info=ainfo;cs->mux_audio_epoch=aep;cs->mux_audio_first_idx=afi;cs->mux_audio_frames=ainfo.frames;audio=2u;
  } else { r->audio_skipped++; audio=3u; }
 } else {
  uint32_t pending=2;
  if(!__atomic_compare_exchange_n(&r->stream.job,&pending,3,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return 0;
  if(live_encode_cancel(r)){
   rt_log(&r->stream,now_us(),EV_MUX_ABORT,LOAD(&r->crumb_pad),3u);
   STORE(&r->stream.job,4);return 0;
  }
  count=r->stream.frozen_count;last_dur=r->stream.last_duration_us;audio=LOAD(&r->audio_phase);
 }
 int rc=-1;unsigned cleanup=0;
 live_transaction_workspace *work=r->stream.work;
 r->frame_encode_target=count;r->frame_encode_completed=0;r->frame_encode_started_us=0;r->frame_encode_finished_us=0;
 r->stream.mux_start_encoded=r->stream.encoded;
 live_native_file_context fc={.user=r,.cancelled=live_encode_cancel,.yield=live_encode_yield,.encode_event=live_encode_event};live_file_ops ops;live_native_file_ops(&ops,&fc);
 uint64_t mov_bytes=0;
 size_t i420_sz=(size_t)r->stream.width*r->stream.height*3u/2u;
 live_still_ticket still={.native_path=t.path,.native_size=t.size,.press_us=job_press_us,.closed_and_registered=1,.has_jpeg=(unsigned)(!t_is_nef),.volume_generation=t.card_epoch,
  .preview_scratch=r->stream.preview_scratch,.mov_bytes_out=&mov_bytes,.use_100live=(uint8_t)(p100?1u:0u),
  .defer_pair_copy=(uint8_t)(p100?1u:0u)};
 if(cs) {
  cs->mux_preview_slot=cj->preview_slot;
  if(cs->mux_preview_orient<1u || cs->mux_preview_orient>8u)cs->mux_preview_orient=1u;
  still.preview_frame=cj->preview_valid?live_stream_preview_frame:0;
  still.preview_ctx=&r->stream;still.orient_out=&cs->mux_preview_orient;
  still.io_buf=cs->mux_io;still.io_bytes=cs->mux_io?LIVE_CONT_MUX_IO_BYTES:0u;
  if(cs->ncdt_job_seq==cj->seq_id && cs->ncdt_len) {
   still.pre_udta=cs->ncdt_buf;still.pre_udta_bytes=cs->ncdt_len;
   still.pre_udta_orient=(uint16_t)cs->ncdt_orient;still.pre_udta_audio=cs->ncdt_has_audio;
  }
 } else {
  r->stream.preview_orient=1;
  still.preview_frame=live_stream_preview_frame;still.preview_ctx=&r->stream;
  still.orient_out=&r->stream.preview_orient;
  still.io_buf=(r->stream.i420 && i420_sz>=524288u)?r->stream.i420:0;
  still.io_bytes=(r->stream.i420 && i420_sz>=524288u)?524288u:0u;
 }
 crumb(r,now_us(),31u /* v55 shutter hand-off */,LOAD(&r->shutter.phase)|(r->shutter.captured&255u)<<8|(r->shutter.played&255u)<<16|(r->shutter.completed&255u)<<24,
  (uint64_t)(r->shutter.cancelled&255u)|(uint64_t)(r->shutter.errors&255u)<<8|(uint64_t)(live_shutter_mute_get()&1u)<<16|(uint64_t)*(volatile uint8_t *)(uintptr_t)UINT64_C(0xa03bc7008)<<24|(uint64_t)(*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa02d4cb48)&255u)<<32|(uint64_t)(r->audio_z8.phase&255u)<<40);
 crumb(r,now_us(),30u /* v28 EV_AUDIO */,(uint32_t)audio|(LOAD(&r->audio_phase)<<8)|((r->audio_error&0xffu)<<16),r->audio_starts);
 if(audio==2){still.audio_get=cs?live_audio_cont_get:live_audio_ticket_get;still.audio_trak=live_audio_ticket_trak;
  still.audio_ctx=r;still.audio_frames=r->audio_info.frames;r->audio_tracks++;}
 static const char hex[]="0123456789ABCDEF";uint64_t seed=job_press_us^((uint64_t)t.file_id<<32)^t.generation^(cs?((uint64_t)cj->seq_id<<48):0u);
 for(unsigned i=0,j=0;i<36;i++){if(i==8||i==13||i==18||i==23)still.uuid[i]='-';else{seed^=seed<<13;seed^=seed>>7;seed^=seed<<17;still.uuid[i]=hex[(seed>>(j++&15))&15];}}
 rt_copy(r->debug_ticket_path,t.path,32);
 char checkjpg[128],checkmov[128];
 r->debug_path_result=(uint32_t)(-(p100?live_paths_100live(t.path,checkjpg,checkmov):live_paths(t.path,checkjpg,checkmov)));
 if(t_want_hif)rt_set_dst_ext(checkjpg,2);
 {
  const struct live_diag *D=&r->stream.diag;
  uint64_t avg_c=D->n_convert?D->sum_convert_us/D->n_convert:0;
  uint64_t max_c=D->max_convert_us>65535u?65535u:D->max_convert_us;
  uint64_t avg_e=r->stream.encode_avg_us>65535u?65535u:r->stream.encode_avg_us;
  uint64_t dt=now_us();
  crumb(r,dt,32u,(uint32_t)(D->ok&0xffffu)|((uint32_t)(r->stream.cfr_repeats&0xffffu)<<16),
   (D->seq_changed&0xffffu)|((D->accepted_late&0xffffu)<<16)|((uint64_t)(r->stream.fr_dropped&0xffffu)<<32)|((r->stream.dup_skipped&0xffffu)<<48));
  crumb(r,dt,33u,(D->nbufs&0xffu)|((uint32_t)(D->max_frames_during_copy&0xffu)<<8)|
   ((uint32_t)((D->valid1_fail+D->valid2_fail)&0xffu)<<16)|((uint32_t)((D->stale+D->lease_fail)&0xffu)<<24),
   (avg_c&0xffffu)|(max_c<<16)|(avg_e<<32)|((r->stream.cached_lv_fail&0xffu)<<48)|((uint64_t)(r->review_deferrals&0xffu)<<56));
  uint16_t avg_in=0,avg_wait=0,avg_out=0,avg_parse=0;
  uint32_t direct_cnt=0,retrig_cnt=0;
  live_encoder_diag_timings(&r->stream.encoder,&avg_in,&avg_wait,&avg_out,&avg_parse,&direct_cnt,&retrig_cnt);
  crumb(r,dt,34u,(uint32_t)avg_in|((uint32_t)avg_wait<<16),
   (uint64_t)avg_out|((uint64_t)avg_parse<<16)|((uint64_t)(direct_cnt&0xffffu)<<32)|((uint64_t)(retrig_cnt&0xffffu)<<48));
 }
 rt_log(&r->stream,now_us(),EV_MUX_BEGIN,count,t.generation);
 r->encode_started_us=now_us();rc=live_write_pair_aus(work,&ops,&still,r->stream.frozen,count,r->stream.width,r->stream.height,last_dur,&cleanup);r->encode_finished_us=now_us();
 if(cs){STORE(&cs->ring.mux_pin_seq,UINT64_MAX);STORE(&cs->audio_pin,0u);}
 r->debug_fs_error=fc.last_native_error;r->debug_dir_stage=fc.dir_stage;
 rt_copy(r->debug_dir_path,fc.dir_path,128);
 r->stream.cleanup_failed=cleanup;r->stream.mux_end_encoded=r->stream.encoded;
 r->transaction_error=(uint32_t)(-rc);if(!rc){r->transaction_count++;
#ifndef LIVE_HOST_TEST
  extern uint32_t ext_cfg_get_live_format(void);
  if(ext_cfg_get_live_format())z8_diag_on_photo_mp02_attached(t.file_id,t.path);
#endif
 }
 if(!rc && p100){
  live_pair_q_enqueue_ex(r,t.path,t_is_nef?0:t.path,t_is_nef?0u:t.size,checkjpg,still.uuid,t.card_epoch,floor_at_pair,now_us());
 } else if(!rc && !p100 && !live_encode_cancel(r) && !LOAD(&r->crumb_pad) && mov_bytes && (t.path[0]=='A'||t.path[0]=='B') && t.path[1]==':'){
  struct live_twin *tw=LIVE_TWIN;
  if(tw->magic!=LIVE_TWIN_MAGIC){for(unsigned i=0;i<sizeof(*tw);i++)((volatile uint8_t *)tw)[i]=0;tw->magic=LIVE_TWIN_MAGIC;}
  rt_copy(tw->source,t.path,32);rt_copy(tw->uuid,still.uuid,36);
  tw->epoch=t.card_epoch;tw->floor=floor_at_pair;tw->mov_bytes=mov_bytes;
  tw->deadline_us=now_us()+20000000u;STORE(&tw->state,1);
 }
 rt_log(&r->stream,now_us(),EV_MUX_END,(uint32_t)(-rc),(uint64_t)fc.last_native_error|(uint64_t)fc.dir_stage<<32);
 if(cs){
  if(cs->ncdt_job_seq==cj->seq_id){cs->ncdt_job_seq=0;cs->ncdt_len=0;}
  STORE(&cj->state,LIVE_JOB_FREE);STORE(&cs->mux_active,0u);
  return live_cont_ready_jobs(cs)>0u?1:0;
 }
 STORE(&r->stream.job,4);
 return 0;
}

/* Nonblocking preflight from HIL and USB UI. Do not enter a photo slot lock. */
__attribute__((section(".af_r113.r116.text.hda_guard"),noinline,minsize)) int filmsim_async_storage_busy(void) {
 struct live_runtime *r=state();
 if(r && (LOAD(&r->writer_active) || LOAD(&r->stream.job) ||
          live_cont_has_work(LOAD(&r->cont)))) return 1;
 extern uint32_t filmsim_hda_storage_claim(void);
 extern int filmsim_still_slots_busy(void);
 return filmsim_hda_storage_claim()!=0u || filmsim_still_slots_busy();
}
