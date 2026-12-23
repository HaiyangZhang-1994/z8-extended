/* SPDX-License-Identifier: GPL-3.0-only */
/* C3.11 emulation layer. No writable code/RX state; all state is Nikon heap.
 * Native GUI callbacks only see cached scenes. Card reads happen here on CPU2. */
#include "z8_pbface.h"
#include "runtime.h"
#include "ui.h"
#include "icon32_layout.h"
#include "z8_display_mem.h"
#include "fx_registry.h"
#include "z8_nf_shared.h"
#include "z8_diag_d1.h"
#define FN(a,t) ((t)(uintptr_t)(a))
#define LOAD(p) atomic_load_explicit((p),memory_order_acquire)
#define STORE(p,v) atomic_store_explicit((p),(v),memory_order_release)
/* V71.7-r18: Shared standby quiesce, in-flight I/O & Live mux seq in boot-cleared 0xa1171b000 tail. */
#define PB_STANDBY_QUIESCE ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b050))
#define PB_IO_INFLIGHT     ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b058))
#define PB_MUX_SEQ         ((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b060))
static int pb_standby_paused(const PbRuntime *r){
 return LOAD(&r->standby_pause)!=0u || __atomic_load_n(PB_STANDBY_QUIESCE,__ATOMIC_ACQUIRE)!=0u;
}
static int pb_io_enter(const PbRuntime *r){
 if(pb_standby_paused(r))return 0;
 __atomic_fetch_add(PB_IO_INFLIGHT,1u,__ATOMIC_ACQ_REL);
 __atomic_thread_fence(__ATOMIC_SEQ_CST);
 if(pb_standby_paused(r)){
  __atomic_fetch_sub(PB_IO_INFLIGHT,1u,__ATOMIC_RELEASE);
  return 0;
 }
 return 1;
}
static void pb_io_leave(void){
 __atomic_fetch_sub(PB_IO_INFLIGHT,1u,__ATOMIC_RELEASE);
}
extern uint32_t pb_delete_original(uint32_t,uint32_t);
extern uint32_t pb_protect_original(void *,uint32_t);
extern void pb_settings_poll(PbRuntime *);
extern uint32_t pb_ui_old_poll(void *);
extern uint32_t pb_ui_old_wait(void);
extern uint64_t pb_key_original(const uint8_t *,uintptr_t,uintptr_t);
static int ram(uintptr_t p,size_t n){return !(p&7)&&p>=UINT64_C(0xa00000000)&&p<=UINT64_C(0xa40000000)-n;}
/* Pure-EL1: Lock-free dormant gate via Z8NfControlState (0xA1171B090).
 * Returns 0 before boot probe, under No-Card / SAFE.FLAG bypass, or when disabled. */
static int pb_livephoto_loaded(void){
 return z8_nf_mod_enabled(Z8_NF_MOD_LIVEPHOTO);
}
/* Cross-bank IPC offset guards shared with live_ui.c (LP_OP_GET_STATE / LP_OP_SET_CFG). */
_Static_assert(sizeof(PbRuntime)==9848u,"PbRuntime ABI size");
_Static_assert(offsetof(PbRuntime,key)==8u&&offsetof(PbRuntime,key_epoch)==20u&&offsetof(PbRuntime,gate)==32u,"PbRuntime key/gate ABI");
_Static_assert(offsetof(PbRuntime,error)==44u&&offsetof(PbRuntime,frames)==72u&&offsetof(PbRuntime,consumed_rec)==8224u&&
               offsetof(PbRuntime,nb_starts)==9368u&&offsetof(PbRuntime,nb_fail)==9404u,"PbRuntime IPC counters ABI");
/* Pure-EL1: Shared registry root lives directly at boot-cleared DRAM 0xA1171B080. */
static uintptr_t *slot_create(int create){
 FxRegistry *g=fx_registry((uintptr_t *)(uintptr_t)Z8_NF_REGISTRY_ROOT_VA,create);
 return g?&g->playback:0;
}
static uintptr_t *slot(void){return slot_create(0);}
FxRegistry *pb_registry(void){
 return fx_registry((uintptr_t *)(uintptr_t)Z8_NF_REGISTRY_ROOT_VA,0);
}
PbRuntime *pb_runtime_get(void){uintptr_t *p=slot();if(!p)return 0;uintptr_t s=__atomic_load_n(p,__ATOMIC_ACQUIRE);if(!ram(s,sizeof(PbRuntime)+sizeof(Z8Pbf)))return 0;PbRuntime*r=(void*)s;return r->magic==PB_MAGIC&&r->bytes==sizeof(*r)&&((Z8Pbf *)(r+1))->media==(const volatile uint32_t *)&r->media_epoch?r:0;}
uint32_t pb_get_key(void){PbRuntime*r=pb_runtime_get();return r?LOAD(&r->key):9;}
/* Every cancellation changes the generation, even when the producer already
 * closed the gate. Only the holder of that generation can publish a scene. */
static uint64_t pb_close_gate(PbRuntime *r,uint64_t *before) {
    uint64_t old=LOAD(&r->gate),next;
    do {next=(old&~UINT64_C(1))+2u;}
    while(!atomic_compare_exchange_weak_explicit(&r->gate,&old,next,memory_order_seq_cst,memory_order_relaxed));
    if(before)*before=old;
    return next;
}
static void pb_clear_pending(PbRuntime *r) {
    uint32_t pending=LOAD(&r->render_request);
    while((pending==1u||pending==2u)&&!atomic_compare_exchange_weak_explicit(
          &r->render_request,&pending,0u,memory_order_acq_rel,memory_order_relaxed)){}
}
void pb_set_key(uint32_t key){PbRuntime*r=pb_runtime_get();if(r&&(key==0||key==9)){FxRegistry*g=pb_registry();if(g)__atomic_store_n(&g->spare[1],key?2u:1u,__ATOMIC_RELEASE);STORE(&r->key,key);atomic_fetch_add_explicit(&r->key_epoch,1,memory_order_relaxed);pb_close_gate(r,0);}}
static uint64_t now_us(void){uint64_t n,f;__asm__ volatile("mrs %0,cntpct_el0; mrs %1,cntfrq_el0":"=r"(n),"=r"(f));return f?n/f*1000000+(n%f)*1000000/f:0;}
static void yield(void){FN(0x40187b00,int32_t(*)(uint32_t))(5);}
#include "album700.h"
static int lock(PbRuntime*r){uint32_t z=0;return atomic_compare_exchange_strong_explicit(&r->journal_lock,&z,1,memory_order_acquire,memory_order_relaxed);}
static void unlock(PbRuntime*r){STORE(&r->journal_lock,0);}
static int readfile(const char *path,void *out,uint32_t cap,uint32_t *got,uint64_t *size){
 int32_t fd=FN(0x402dd4f8,int32_t(*)(const char*,uint32_t,uint32_t))(path,0,0x20);
 if(fd<0||(uint32_t)fd==0x7fff0000)return -1;
 uint64_t n=0,pos=0;uint32_t count=0;
 int good=FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,0,2,&n)!=0;
 if(good&&out)good=n<=cap&&FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,0,0,&pos)&&!pos&&!FN(0x402dd6c8,uint32_t(*)(int32_t,void*,uint32_t,uint32_t*))(fd,out,(uint32_t)n,&count)&&count==n;
 uint32_t c=FN(0x402dd558,uint32_t(*)(int32_t))(fd);
 if(got)*got=count;if(size)*size=n;return good&&!c?0:-1;
}
static int current(uint32_t *id){
 void*v=*(void *volatile *)(uintptr_t)UINT64_C(0xa032280c8);
 if((uintptr_t)v!=UINT64_C(0xa0284a0e0)||FN(0x40393f6c,uint32_t(*)(void*))(v)!=2||FN(0x40393f28,uint32_t(*)(void*))(v)!=1)return 0;
 /* Native 4061b310 maps setting491a=1..3 to grid pages567..569. */
 if(FN(0x403ec398,uint32_t(*)(uint32_t))(0x491a)!=0)return 0;
 uint32_t *p=FN(0x407b4e78,uint32_t*(*)(void))();
 if(!ram((uintptr_t)p,4)||!*p)return 0;*id=*p;return 1;
}
static void hide(PbRuntime*r){
 if(r->audio_stage)r->audio_stop=1;   /* the worker's audio_step winds the service down */
 pb_close_gate(r,0);
 /* Worker never invokes GUI APIs. An in-flight UI present sees gate=0 and
  * unlinks before acknowledging; otherwise queue removal on the owner. */
 uint32_t request=LOAD(&r->render_request);
 while(request!=3u&&!atomic_compare_exchange_weak_explicit(&r->render_request,&request,
  r->display.display.attached?2u:0u,memory_order_acq_rel,memory_order_relaxed)){}
 if(r->preview_fd>=0){FN(0x402dd558,uint32_t(*)(int32_t))(r->preview_fd);r->preview_fd=-1;}
 if(r->playing)r->restores++;
 r->playing=0;
}
static int ready_to_write(PbRuntime *r,uint32_t key) {
    uint32_t idle=0;
    if(LOAD(&r->ui_leaving)||!atomic_compare_exchange_strong_explicit(
       &r->render_request,&idle,4u,memory_order_acq_rel,memory_order_relaxed))return 0;
    uint64_t before;
    r->compose_epoch=pb_close_gate(r,&before);
    if(LOAD(&r->shutdown)||LOAD(&r->ui_leaving)||key!=LOAD(&r->key_epoch)) {
        STORE(&r->render_request,0);return 0;
    }
    if(atomic_load_explicit(&r->display.display.readers,memory_order_seq_cst)) {
        /* No bytes changed. Restore the old frame only if no cancellation
         * intervened; publish it under a new epoch, never by reusing a ticket. */
        uint64_t expected=r->compose_epoch;
        if(before&1u)atomic_compare_exchange_strong_explicit(&r->gate,&expected,
                     expected|1u,memory_order_seq_cst,memory_order_relaxed);
        STORE(&r->render_request,0);return 0;
    }
    return 1;
}
static int present(PbRuntime *r,uint32_t key) {
    uint32_t id=0;
    uint64_t expected=r->compose_epoch;
    if(LOAD(&r->ui_leaving)||LOAD(&r->shutdown)||key!=LOAD(&r->key_epoch)||
       !current(&id)||id!=r->current_id||!atomic_compare_exchange_strong_explicit(
       &r->gate,&expected,expected|1u,memory_order_seq_cst,memory_order_relaxed)) {
        STORE(&r->render_request,0);return 0;
    }
    STORE(&r->render_request,1);return 1;
}
static int playback_owner(void){
 FxNativeView view=pb_native_current_view();
 return view.address==UINT64_C(0xa0284a0e0)&&view.id==2&&view.state==1;
}
/* Pair publication and UI bridge setup never wait on each other. */
static int pair_lock(PbRuntime*r){uint32_t z=0;return atomic_compare_exchange_strong_explicit(&r->pair_lock,&z,1,memory_order_acquire,memory_order_relaxed);}
/* ---- one-MOV & Android Motion Photo (MP02) tail-view bridge ---- */
__attribute__((noinline)) void pb_nb_observe(const void*state,uint32_t where){__asm__ volatile(""::"r"(state),"r"(where):"memory");}
static int nb_match(PbRuntime*r,const char*path){return r&&LOAD(&r->nb_stage)>=2u&&r->nb_epoch==LOAD(&r->media_epoch)&&path&&!memcmp(path,r->nb_from,30);}
static int mp_pb_good(int32_t fd){return fd>=0&&(uint32_t)fd!=0x7fff0000u;}
static int mp_pb_target(PbRuntime*r,const char*path){return nb_match(r,path)&&r->mp_clip.len!=0u&&!memcmp(r->nb_to+25,".JPG",5);}
static int mp_pb_active_idx(int32_t fd,PbRuntime**out_r){
 PbRuntime*r;
 if(!mp_pb_good(fd)||!(r=pb_runtime_get()))return -1;
 uint32_t want=(uint32_t)fd+1u;
 for(int i=0;i<8;i++){
  if(LOAD(&r->mp_handles[i].key)==want){*out_r=r;return i;}
 }
 return -1;
}
extern int32_t z8_mp_pb_open_tail(void*handles,const volatile uint32_t*media_epoch,uint32_t base,uint32_t len,const char*nb_to,uint32_t b);
extern uint32_t z8_mp_pb_read(void*handle,const volatile uint32_t*media_epoch,int32_t fd,void*p,uint32_t n,uint32_t*got);
extern uint32_t z8_mp_pb_seek(void*handle,const volatile uint32_t*media_epoch,int32_t fd,int64_t d,uint32_t origin,void*out,int narrow);
int32_t pb_open_wrap(const char*path,uint32_t a,uint32_t b){
 PbRuntime*r=pb_runtime_get();
 if(mp_pb_target(r,path)){
  if(a!=0u)return -1;
  int32_t fd=z8_mp_pb_open_tail(r->mp_handles,(const volatile uint32_t*)&r->media_epoch,r->mp_clip.base,r->mp_clip.len,r->nb_to,b);
  if(mp_pb_good(fd))r->nb_redirects++;
  return fd;
 }
 if(nb_match(r,path)){r->nb_redirects++;path=r->nb_to;}
 return FN(0x402dd4f8,int32_t(*)(const char*,uint32_t,uint32_t))(path,a,b);
}
uint32_t pb_stat_wrap(const char*path,void*out){
 PbRuntime*r=pb_runtime_get();
 if(mp_pb_target(r,path)){
  uint32_t res=FN(0x402dadf4,uint32_t(*)(const char*,void*))(r->nb_to,out);
  if(res)return res;
  uint8_t*s=(uint8_t*)out;
  uint64_t sz=0u;
  memcpy(&sz,s+0x218u,sizeof(sz));
  if(sz!=(uint64_t)r->mp_clip.base+r->mp_clip.len)return (uint32_t)-1;
  uint64_t mlen=r->mp_clip.len;
  memcpy(s+0x218u,&mlen,sizeof(mlen));
  if(!memcmp(s+8,".JPG",5))memcpy(s+8,".MOV",5);
  if(!memcmp(s,r->nb_to,30))memcpy(s,path,30);
  r->nb_stats++;
  return 0u;
 }
 if(nb_match(r,path)){r->nb_stats++;path=r->nb_to;}
 return FN(0x402dadf4,uint32_t(*)(const char*,void*))(path,out);
}
uint32_t pb_close_wrap(int32_t fd){
 PbRuntime*r=0;int idx=mp_pb_active_idx(fd,&r);
 if(idx>=0)STORE(&r->mp_handles[idx].key,0u);
 return FN(0x402dd558,uint32_t(*)(int32_t))(fd);
}
uint32_t pb_read_wrap(int32_t fd,void*p,uint32_t n,uint32_t*got){
 PbRuntime*r=0;int idx=mp_pb_active_idx(fd,&r);
 if(idx<0)return FN(0x402dd6c8,uint32_t(*)(int32_t,void*,uint32_t,uint32_t*))(fd,p,n,got);
 return z8_mp_pb_read(&r->mp_handles[idx],(const volatile uint32_t*)&r->media_epoch,fd,p,n,got);
}
uint32_t pb_seek32_wrap(int32_t fd,int32_t d,uint32_t origin,uint32_t*out){
 PbRuntime*r=0;int idx=mp_pb_active_idx(fd,&r);
 if(idx<0)return FN(0x402dd87c,uint32_t(*)(int32_t,int32_t,uint32_t,uint32_t*))(fd,d,origin,out);
 return z8_mp_pb_seek(&r->mp_handles[idx],(const volatile uint32_t*)&r->media_epoch,fd,(int64_t)d,origin,out,1);
}
uint32_t pb_seek64_wrap(int32_t fd,int64_t d,uint32_t origin,uint64_t*out){
 PbRuntime*r=0;int idx=mp_pb_active_idx(fd,&r);
 if(idx<0)return FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,d,origin,out);
 return z8_mp_pb_seek(&r->mp_handles[idx],(const volatile uint32_t*)&r->media_epoch,fd,d,origin,out,0);
}
/* 40711308 fills the playback UI's clip facts from the DCF record of the ref.
 * Inside a JPG group that record describes the photo. Hand it a copy carrying
 * the clip's facts: 29.97p code 3 (-> 4,2), movie flag, sound class 1, real size. */
void *pb_info_record(void*ref){
 uint8_t*o=FN(0x406bc37c,void*(*)(void*))(ref);PbRuntime*r=pb_runtime_get();
 if(!o||!r||LOAD(&r->nb_stage)<2u||r->nb_epoch!=LOAD(&r->media_epoch))return o;
 uint8_t*c=r->nb_info;memcpy(c,o,sizeof(r->nb_info));
 c[4]=3u;c[5]|=4u;c[0xb]=(uint8_t)((c[0xb]&~3u)|1u);
 c[0xc]=(uint8_t)r->nb_w;c[0xd]=(uint8_t)(r->nb_w>>8);c[0xe]=(uint8_t)r->nb_h;c[0xf]=(uint8_t)(r->nb_h>>8);
 return c;
}
/* The photo's node in the stock DCF index: the lookup 4085fa38 falls back to
 * (directory 4085e91c, then node 4086c378). Member formats are the u16 at +0x24.
 * Called with the DCF lock held; takes the slot lock the stock readback takes. */
static uint16_t *nb_mask(PbRuntime*r,uint32_t id,int set){
 uint32_t card=id>>29&3u;if(card>1u)return 0;
 uintptr_t slot=((volatile uintptr_t*)(uintptr_t)UINT64_C(0xa04822af8))[card];
 if(slot<UINT64_C(0x800000000)||slot>=UINT64_C(0x1000000000)||(slot&7u))return 0;   /* e149e6dc0 on C3.11 */
 FN(0x40875834,void(*)(uintptr_t,uint32_t,uint32_t))(slot+0x222138u,0x64,0x64);
 uintptr_t dir=FN(0x4085e91c,uintptr_t(*)(uintptr_t,uint32_t))(slot,id>>19&0x3ffu);
 uintptr_t node=dir?FN(0x4086c378,uintptr_t(*)(uintptr_t,uint32_t,void*))(dir,id,0):0;
 uint16_t*m=node>=slot&&node<=slot+0x222188u-0x26u?(uint16_t*)(node+0x24u):0;
 /* Never borrow a real MOV member; clear only the node we actually changed. */
 if(m){if(set){if(*m&0x20u)m=0;else *m|=0x20u;}
  else if((uintptr_t)m==r->nb_node&&r->nb_card_epoch==LOAD(&r->card_epoch[card]))*m&=(uint16_t)~0x20u;}
 FN(0x408758b4,void(*)(uintptr_t))(slot+0x222138u);
 return m;
}
static void nb_end(PbRuntime*r){
 if(LOAD(&r->nb_stage)<2u)return;
 FN(0x4085d348,void(*)(void))();
 if(LOAD(&r->nb_stage)>=2u){if(r->nb_bit)nb_mask(r,r->nb_photo,0);r->nb_bit=0;STORE(&r->nb_stage,0);}
 FN(0x4085d364,void(*)(void))();
 pb_nb_observe(&r->nb_request,3);
}
static void nb_return_finish(PbRuntime*r,int mark){
 uint32_t selected=FN(0x403ec398,uint32_t(*)(uint32_t))(0x4910);
 if(r->nb_card_epoch==LOAD(&r->card_epoch[r->nb_photo>>29&1u])&&selected!=r->nb_photo&&(selected&~15u)==(r->nb_photo&~15u))
  FN(0x403ec3a0,void(*)(uint32_t,uint32_t))(0x4910,r->nb_photo);
 if(mark){r->nb_idle_us=now_us();STORE(&r->nb_stage,3u);r->nb_returns++;pb_nb_observe(&r->nb_request,4);}
}
uint32_t pb_native_return(uint32_t kind,uint32_t page){
 PbRuntime*r=pb_runtime_get();
 int returning=r&&kind==3u&&((page>=0x552u&&page<=0x563u)||page==0x573u)&&LOAD(&r->nb_stage)==2u;
 if(returning)nb_return_finish(r,0);
 uint32_t res=FN(0x403ad6a4,uint32_t(*)(uint32_t,uint32_t))(kind,page);
 if(returning&&LOAD(&r->nb_stage)==2u)nb_return_finish(r,1);
 return res;
}
static void nb_start(PbRuntime*r){
 uint32_t id=0;char to[64]={0};
 if(LOAD(&r->nb_stage)||!pair_lock(r))return;
 if(!playback_owner()||!current(&id)||(id>>29&3u)>1u||id!=r->current_id||id!=r->cached_id||!r->cache_valid||!r->nb_w||LOAD(&r->shutdown)||
    r->lookup_epoch!=LOAD(&r->media_epoch)||live_manifest_file(to,&r->manifest,r->mp_clip.len?LIVE_FILE_JPG:LIVE_FILE_MOV)){STORE(&r->pair_lock,0);r->nb_fail=1;r->nb_cur=id;pb_nb_observe(&r->nb_request,1);return;}
 memcpy(r->nb_from,r->native_path,64);memcpy(r->nb_from+25,".MOV",5);memcpy(r->nb_to,to,64);
 FN(0x4085d348,void(*)(void))();
 r->nb_epoch=r->lookup_epoch;r->nb_card_epoch=LOAD(&r->card_epoch[id>>29&1u]);
 uint16_t*m=r->nb_epoch==LOAD(&r->media_epoch)?nb_mask(r,id,1):0;r->nb_node=(uintptr_t)m;r->nb_bit=m!=0;
 r->nb_photo=id;r->nb_movie=(id&~15u)|5u;r->nb_idle_us=0;
 STORE(&r->nb_stage,m?2u:0u);STORE(&r->pair_lock,0);
 FN(0x4085d364,void(*)(void))();
 if(!m){r->nb_fail=2;pb_nb_observe(&r->nb_request,1);return;}
 r->nb_starts++;r->nb_fail=0;
 pb_ui_leave();
 FN(0x403ec3a0,void(*)(uint32_t,uint32_t))(0x4910,r->nb_movie);
 pb_nb_observe(&r->nb_request,2);
 FN(0x406364d0,void(*)(void))();
 FN(0x403fb660,void(*)(uint32_t))(1);
 FN(0x403ad6a4,void(*)(uint32_t,uint32_t))(3,0x56c);
 FN(0x403fb660,void(*)(uint32_t))(0);
}
uint32_t pb_ui_poll_wrap(void *flags){
 uint32_t native_result=pb_ui_old_poll(flags);PbRuntime*r=pb_runtime_get();
 if(!r && z8_pbf_bind(0)){pb_boot();r=pb_runtime_get();}
 if(!r)return native_result;
 r->ui_polls++;
 if(atomic_exchange_explicit(&r->nb_request,0,memory_order_acq_rel)){nb_start(r);if(LOAD(&r->nb_stage)==2u)return native_result;}
 if(LOAD(&r->nb_stage)==2u&&playback_owner()){
  void*pg=FN(0x403dbdb4,void*(*)(void))();
  if(ram((uintptr_t)pg,4u)){
   uint32_t hdr=*(const uint32_t*)pg,p=hdr>>16;
   if((hdr&0xffffu)==3u&&p>=0x552u&&p<=0x569u)nb_return_finish(r,1);
  }
 }
 uint32_t request=LOAD(&r->render_request);
 uint32_t pose=0u;
 if(r->display.display.attached||request==1)pose=icon32_orientation();
 /* MCU cancellation precedes native key dispatch, whereas the worker may
  * not yet have run. Do not wait for a queued hide to unlink a closed gate. */
 if(request==0&&r->display.display.attached&&playback_owner()) {
  uint32_t idle=0;
  if(!atomic_compare_exchange_strong_explicit(&r->render_request,&idle,3u,memory_order_acq_rel,memory_order_relaxed))return native_result;
  if(!(LOAD(&r->gate)&1)||!pb_display_is_current(&r->display))request=2;
  else if(r->display.display.scene==&r->badge_scene&&(pose!=r->badge_pose||LOAD(&r->badge_blocked)))request=1;
  /* v37: repaint the badge every 0.5 s; a native redraw of the page may have covered it. */
  else if(r->display.display.scene==&r->badge_scene&&now_us()-r->badge_present_us>500000u){r->badge_heals++;request=1;}
  else {STORE(&r->render_request,0);return native_result;}
 } else if((request!=1&&request!=2)||!atomic_compare_exchange_strong_explicit(&r->render_request,&request,3,memory_order_acq_rel,memory_order_relaxed))return native_result;
 if(!playback_owner()){
  r->after_leave_requests++;pb_close_gate(r,0);
  STORE(&r->render_request,0);return native_result;
 }
 if(request==1&&(LOAD(&r->gate)&1)&&!LOAD(&r->ui_leaving)){
  FxResult result=FX_OK;
  if(!r->display.display.attached)result=pb_display_attach(&r->display,&r->scene,&r->gate);
  if(result==FX_OK)result=pb_display_present(&r->display,&r->scene);
  r->badge_present_us=now_us();
  if(result==FX_OK){r->badge_pose=pose;__atomic_add_fetch(&r->ui_presented,1,__ATOMIC_RELEASE);if(r->scene.data&&r->display.display.scene!=&r->badge_scene)r->rendered_frames++;}
  else {r->ui_render_error=(uint32_t)result;pb_close_gate(r,0);}
 }
 if(request==2||!(LOAD(&r->gate)&1)||LOAD(&r->ui_leaving)){
  pb_close_gate(r,0);
  pb_display_detach(&r->display);r->ui_detached++;
 }
 STORE(&r->render_request,0);return native_result;
}
uint32_t pb_ui_wait_wrap(void){
 uint32_t wait=pb_ui_old_wait();PbRuntime*r=pb_runtime_get();
 return r&&playback_owner()&&wait>16?16:wait;
}
void pb_ui_leave(void){
 /* Called on the native owner BEFORE playback teardown/state transfer. */
 PbRuntime*r=pb_runtime_get();if(!r)return;
 PBF_SET(((Z8Pbf *)(r+1))->cancel,1);
 STORE(&r->ui_leaving,1);pb_close_gate(r,0);
 if(playback_owner()&&r->display.display.attached){pb_display_detach(&r->display);r->ui_detached++;}
 pb_clear_pending(r);
}
void pb_ui_state_notify(void){
 /* Native view2/state1 owner, before its business callback handles a key.
  * Normal Play exits without calling the separate event1 teardown handler. */
 PbRuntime*r=pb_runtime_get();
 if(!r && z8_pbf_bind(0)){pb_boot();r=pb_runtime_get();}
 if(!r||!playback_owner())return;
 r->ui_state_calls++;
 if(r->display.display.attached&&(LOAD(&r->ui_leaving)||(!(LOAD(&r->gate)&1)&&LOAD(&r->render_request)!=4u))){
  pb_display_detach(&r->display);r->ui_detached++;r->ui_state_detached++;
  pb_clear_pending(r);
 }
}
static uint32_t be32(const uint8_t*p){return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];}
extern int z8_mp_pb_probe_clip(int32_t fd,const char*native_path,const char uuid[36],uint32_t out_clip[4],int changed);
static void mov_size(PbRuntime*r){
 char p[64];uint8_t h[16];uint64_t at=0,lim=0,pos=0;uint32_t got=0,w=0,hh=0,nikon=0;r->nb_w=r->nb_h=0;
 if(r->mp_clip.len){r->nb_w=r->mp_clip.w;r->nb_h=r->mp_clip.h;return;}
 if(live_manifest_file(p,&r->manifest,LIVE_FILE_MOV))return;
 int32_t fd=FN(0x402dd4f8,int32_t(*)(const char*,uint32_t,uint32_t))(p,0,0x20);
 if(fd<0||(uint32_t)fd==0x7fff0000)return;
 if(FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,0,2,&lim))
 for(unsigned i=0;i<48u&&at+16u<=lim;i++){
  if(!FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,(int64_t)at,0,&pos)||pos!=at||
     FN(0x402dd6c8,uint32_t(*)(int32_t,void*,uint32_t,uint32_t*))(fd,h,16u,&got)||got!=16u)break;
  uint64_t n=be32(h);uint32_t t=be32(h+4),head=8;
  if(n==1u){n=(uint64_t)be32(h+8)<<32|be32(h+12);head=16;}
  if(n<head||n>lim-at)break;
  if(!at&&t!=0x66747970u)break;
  if(t==0x6d6f6f76u){lim=at+n;at+=head;continue;}              /* moov: walk its children */
  if(t==0x75647461u&&n>=4096u)nikon=1;                        /* udta with the stock NCDT block */
  if(t==0x7472616bu&&n>=head+92u&&!w){                               /* trak: tkhd is its first child */
   uint8_t k[24];uint64_t q=at+head;
   if(FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,(int64_t)q,0,&pos)&&pos==q&&
      !FN(0x402dd6c8,uint32_t(*)(int32_t,void*,uint32_t,uint32_t*))(fd,k,8u,&got)&&got==8u&&be32(k+4)==0x746b6864u){
    uint64_t e=q+be32(k)-8u;
    if(be32(k)>=92u&&e+8u<=at+n&&FN(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))(fd,(int64_t)e,0,&pos)&&pos==e&&
       !FN(0x402dd6c8,uint32_t(*)(int32_t,void*,uint32_t,uint32_t*))(fd,k,8u,&got)&&got==8u){
     w=be32(k)>>16;hh=be32(k+4)>>16;if(!hh)w=0;
    }
   }
  }
  at+=n;
 }
 FN(0x402dd558,uint32_t(*)(int32_t))(fd);
 if(nikon&&w&&w<=1920u&&hh<=1088u){r->nb_w=w;r->nb_h=hh;}
}
/* The displayed photo remains native_path/current_id. The validated Live
 * owner is manifest.native_path and may be a .JPG or .NEF on the same or peer
 * card. Pure read-only lookup: NEVER call CPU0 UI RPC 0x403fb59c / 0x403fa1b8
 * from CPU2 pb_worker (clearing 0xa032b5120 bit 0x400000 deadlocks CPU0 UI!). */
static int live_manifest_card(PbRuntime*r,const char*photo){
 uint8_t text[256];char p[64];uint32_t n=0;uint64_t size=0;
 r->mp_clip.base=r->mp_clip.len=r->mp_clip.w=r->mp_clip.h=0u;
 if(live_sync_file(p,photo,LIVE_FILE_MAN)||readfile(p,text,sizeof(text),&n,0)||
    live_manifest_parse(text,n,&r->manifest)||memcmp(r->manifest.native_path,photo,26)||
    readfile(r->manifest.native_path,0,0,0,&size))return 0;
 int changed=(size!=r->manifest.native_size);
 uint32_t tmp[4]={0,0,0,0};int rc=0;
 if(!live_manifest_file(p,&r->manifest,LIVE_FILE_JPG)&&!memcmp(p+25,".JPG",5)){
  int32_t fd=FN(0x402dd4f8,int32_t(*)(const char*,uint32_t,uint32_t))(p,0u,0x20u);
  if(mp_pb_good(fd)){
   rc=z8_mp_pb_probe_clip(fd,r->manifest.native_path,r->manifest.uuid,tmp,changed);
   if(FN(0x402dd558,uint32_t(*)(int32_t))(fd))return 0;
  }
 }
 if(rc<0||(!rc&&changed))return 0;
 if(rc>0){r->mp_clip.base=tmp[0];r->mp_clip.len=tmp[1];r->mp_clip.w=tmp[2];r->mp_clip.h=tmp[3];}
 r->photo_size=size;return 1;
}
static int other_card_mounted(uint32_t id){
 uint32_t card=id>>29&3u;if(card>1u)return 0;
 uintptr_t slot=((volatile uintptr_t*)(uintptr_t)UINT64_C(0xa04822af8))[card^1u];
 return slot>=UINT64_C(0x800000000)&&slot<UINT64_C(0x1000000000)&&!(slot&7u);
}
static int live_pair_for(PbRuntime*r,uint32_t id){
 int is_jpg=!memcmp(r->native_path+25,".JPG",5);
 int is_hif=!memcmp(r->native_path+25,".HIF",5);
 int is_nef=!memcmp(r->native_path+25,".NEF",5);
 if(!is_jpg&&!is_hif&&!is_nef)return 0;
 /* 1 & 2. Same card: single .MAN read covers .JPG, .HIF, and .NEF manifests. */
 if(live_manifest_card(r,r->native_path))return 1;
 /* 3. Peer card (dual-card RAW(A)+JPG/HIF(B) or Backup): probe mounted peer volume
  * only when the same-card sibling extension does not exist (pure read-only). */
 if(other_card_mounted(id)){
  char sibling[64];uint64_t same_size=0;
  memcpy(sibling,r->native_path,30);
  if(is_jpg||is_hif){
   memcpy(sibling+25,".NEF",5);
   if(readfile(sibling,0,0,0,&same_size)!=0){
    sibling[0]=(sibling[0]=='A')?'B':'A';
    if(live_manifest_card(r,sibling))return 1;
   }
  }else{
   memcpy(sibling+25,".JPG",5);
   if(readfile(sibling,0,0,0,&same_size)!=0){
    memcpy(sibling+25,".HIF",5);
    if(readfile(sibling,0,0,0,&same_size)!=0){
     sibling[0]=(sibling[0]=='A')?'B':'A';
     memcpy(sibling+25,".JPG",5);
     if(live_manifest_card(r,sibling))return 1;
     memcpy(sibling+25,".HIF",5);
     if(live_manifest_card(r,sibling))return 1;
    }
   }
  }
 }
 return 0;
}
static void lookup(PbRuntime*r,uint32_t id){
 uint32_t epoch=LOAD(&r->media_epoch);
 r->lookup_us=now_us();STORE(&r->cache_valid,0);r->lookup_epoch=epoch;r->cached_id=id;r->lookup_count++;
 STORE(&r->neg_cached_id,0);STORE(&r->neg_cached_epoch,0);
 r->nb_w=r->nb_h=0;r->native_path[0]=0;r->directory[0]=0;
 if(FN(0x407b95e4,uint32_t(*)(uint32_t,char*))(id,r->native_path)||
    live_sync_directory(r->directory,r->native_path)){r->lookup_error=1;return;}
 if(!live_pair_for(r,id)){
  r->lookup_error=2;
  if(epoch==LOAD(&r->media_epoch)&&!LOAD(&r->shutdown)){
   STORE(&r->neg_cached_id,id);STORE(&r->neg_cached_epoch,epoch);
  }
  return;
 }
 mov_size(r);
 if(!r->nb_w){
  r->lookup_error=3;
  if(epoch==LOAD(&r->media_epoch)&&!LOAD(&r->shutdown)){
   STORE(&r->neg_cached_id,id);STORE(&r->neg_cached_epoch,epoch);
  }
  return;
 }
 if(epoch!=LOAD(&r->media_epoch)||LOAD(&r->shutdown)){r->lookup_error=4;return;}
 r->lookup_epoch=epoch;r->lookup_error=0;STORE(&r->cache_valid,1);
}

/* ---- preview sound (protocol and addresses: tools-v37/patch_audio.py) ---- */
#define PB_AUDIO_SERVICE (*(volatile uint32_t*)(uintptr_t)UINT64_C(0xa031f8d28))   /* 0 = playback service idle */
#define PB_AUDIO_DRIVER (*(volatile uint32_t*)(uintptr_t)UINT64_C(0xa02d4cb48))    /* 1 = audio driver idle */
#define PB_AUDIO_RING (*(volatile uint64_t*)(uintptr_t)UINT64_C(0xa031f8bb8))      /* stock fixed audio buffer */
#define PB_AUDIO_CAPACITY (*(volatile uint32_t*)(uintptr_t)UINT64_C(0xa031f8bc0))
/* Native 40d24148 allocates 1,000,000 B and publishes that capacity at +8.
 * Validate it before using 5 seconds: <=4 seconds of PCM + >=1 second of zero
 * tail while the worker completes stop. Never enlarge the native allocation. */
#define PB_AUDIO_BLOCK_BYTES 192000u
#define PB_AUDIO_BLOCKS 5u
#define PB_AUDIO_RING_BYTES (PB_AUDIO_BLOCK_BYTES*PB_AUDIO_BLOCKS)
#define PB_AUDIO_PLAY_BYTES 768000u
int pb_audio_handoff(void){
 PbRuntime*r=pb_runtime_get();if(!r)return 1;
 /* This word also claims the shared PCM before any copy. Observing idle here
  * therefore cannot race a worker that has begun copying but not posted14. */
 uint32_t old=LOAD(&r->audio_gate);
 for(;;){
  if(old&1u)return !(old&2u);
  if(atomic_compare_exchange_weak_explicit(&r->audio_gate,&old,(old+4u)|1u,memory_order_acq_rel,memory_order_acquire))return !(old&2u);
 }
}
static void pb_ensure_buffers(PbRuntime *r){
 if(!r->pixels)r->pixels=FN(0x40d2c408,void*(*)(uint32_t,uint32_t))(PB_SCENE_DATA_BYTES,0);
 if(!r->pixels)r->error=0xe003;   /* text badge fallback keeps working */
 else if(r->error==0xe003)r->error=0;
}
static void pb_release_buffers(PbRuntime *r){
 if(r->display.display.attached||LOAD(&r->render_request)!=0u||
    atomic_load_explicit(&r->display.display.readers,memory_order_acquire)||
    LOAD(&r->nb_stage)!=0u||z8_p0_direct_is_active())return;
 void *p;
 if((p=r->pixels)!=0){r->pixels=0;FN(0x40d2c448,void(*)(void*))(p);}
}
/* After PbRuntime, same retained task lifetime. Not addressable by the GUI.
 * Keep transient source pixels after the RGBA canvas, away from badge scratch. */
_Static_assert(PB_SCENE_DATA_BYTES>=1572864+460800,"PB snapshot capacity");
static int pbf_current(PbRuntime *r,uint32_t *id){
    return !pb_standby_paused(r) && !LOAD(&r->ui_leaving) && !LOAD(&r->shutdown)
        && !LOAD(&r->nb_stage) && !r->playing && !LOAD(&r->nb_request)
        && current(id) && ((*id>>29)&3u)<2u;
}
/* r5 Pillar 3: Zero-Playback Direct Confirm driver running directly in LiveView on CPU2.
 * Heavy FSM logic lives in payload.elf (.face_vault.p0dir) to keep .pb headroom generous! */
static __attribute__((noinline,minsize)) int pb_direct_shoot_work(PbRuntime *r) {
    Z8Pbf *p=(Z8Pbf *)(r+1);
    if (!z8_pbf_bind(p) && !z8_p0_direct_is_active()) return 0;
    int paused=pb_standby_paused(r) || LOAD(&r->shutdown);
    char path[32];
    path[0]='\0';
    int rc=z8_p0_direct_poll(p,now_us(),paused,path);
    if (rc<=0) return 0;
    if (rc==2) {
        pb_ensure_buffers(r);
        int ok=0,n=0,npu_n=0,cpu_n=0,dropped_fp=0;
        uint8_t tier=0u;
        uint64_t t0=now_us();
        z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 1u, p->request_seq);
        if (r->pixels && pb_io_enter(r)) {
            ok=z8_pbface_read_center_path(path,r->pixels+1572864,460800u,&p->view.image,&tier);
            pb_io_leave();
        }
        uint64_t dt=now_us()-t0;
        uint16_t dms=(dt<UINT64_C(65535000))?(uint16_t)(dt/1000u):65535u;
        if (ok && !PBF_GET(p->cancel)) {
            if (!z8_diag_no_heal_req()) {
                /* Phase 1.1 Bug 2 fix: run Nikon NPU 700 + overlap filter identical to Album mode
                 * so disjoint warm-background CPU Haar false positives never trigger PBF_MULTI_FACE! */
                if (pb_io_enter(r)) {
                    npu_n = people_run(&p->people, &p->view.image, p->view.boxes);
                    pb_io_leave();
                }
                Z8PbfBox extra[8];
                cpu_n = z8_pbface_detect(&p->view.image, extra, 8u);
                if (npu_n > 0) {
                    /* Nikon NPU 700 already ran people_merge() on p->view.boxes[0..npu_n-1].
                     * Never append overlapping CPU Haar boxes onto p->view.boxes[n++] — doing so
                     * inflated a single face from n=1 to n=2 and triggered PBF_MULTI_FACE whenever
                     * npu_latch was not active. Keep the loop strictly for disjoint Haar-FP telemetry. */
                    n = npu_n;
                    uint32_t first_fp_box = 0u;
                    for (int i = 0; i < cpu_n; ++i) {
                        Z8PbfBox e = extra[i];
                        int hit = 0;
                        for (int j = 0; j < npu_n; ++j) {
                            Z8PbfBox a = p->view.boxes[j];
                            if (e.x < a.x + a.w && a.x < e.x + e.w && e.y < a.y + a.h && a.y < e.y + e.h) {
                                hit = 1;
                                break;
                            }
                        }
                        if (!hit && e.w >= 108 && e.h >= 108) {
                            if (dropped_fp == 0) {
                                uint32_t bx = (e.x > 0) ? ((uint32_t)e.x >> 2u) : 0u;
                                uint32_t by = (e.y > 0) ? ((uint32_t)e.y >> 2u) : 0u;
                                uint32_t bw = (e.w > 0) ? ((uint32_t)e.w >> 2u) : 0u;
                                uint32_t bh = (e.h > 0) ? ((uint32_t)e.h >> 2u) : 0u;
                                if (bx > 255u) bx = 255u; if (by > 255u) by = 255u;
                                if (bw > 255u) bw = 255u; if (bh > 255u) bh = 255u;
                                first_fp_box = bx | (by << 8u) | (bw << 16u) | (bh << 24u);
                            }
                            dropped_fp++;
                        }
                    }
                    if (dropped_fp > 0) {
                        z8_diag_ev(Z8_DIAG_EV_HEAL_HAAR_FP, (uint16_t)(p->request_seq & 0xFFFFu),
                                   (((uint32_t)npu_n & 0xFFFFu) << 16u) | ((uint32_t)cpu_n & 0xFFFFu),
                                   (uint32_t)dropped_fp, first_fp_box);
                    }
                } else {
                    n = cpu_n;
                    for (int i = 0; i < n && i < 8; ++i) p->view.boxes[i] = extra[i];
                }
            } else {
                cpu_n = z8_pbface_detect(&p->view.image, p->view.boxes, 8u);
                n = cpu_n;
            }
            z8_diag_record_shoot_det(p->request_seq, (uint32_t)(npu_n > 0 ? npu_n : 0),
                                     (uint32_t)(cpu_n > 0 ? cpu_n : 0), (uint32_t)dropped_fp,
                                     (uint32_t)tier, p->view.boxes, (uint32_t)(n > 0 ? n : 0));
        }
        z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 0u, p->request_seq);
        z8_p0_direct_on_decoded(p,ok,n,tier,dms,r->pixels?(r->pixels+1048576):(uint8_t *)0,now_us());
    }
    return 1;
}
static __attribute__((noinline,minsize)) int pb_face_work(PbRuntime *r, uint32_t *diag_tok) {
    if (pb_direct_shoot_work(r)) return 1;
    Z8Pbf *p=(Z8Pbf *)(r+1);
    uint32_t id=0,ep=LOAD(&r->media_epoch),key=LOAD(&r->key_epoch);
    if (!z8_pbf_bind(p) || !pbf_current(r,&id)) id=0;
    if(!p->view.phase && !PBF_GET(p->event) && id) (void)z8_pbf_try_auto_open(p,id,ep);
    if(!p->view.phase && !PBF_GET(p->event)) {PBF_SET(p->available,id);return 0;}
    uint32_t phase=p->view.phase;
    if (phase && !p->dirty) {
        /* UI also takes this ticket to revalidate a retained viewport. */
        uint32_t pending=LOAD(&r->render_request);
        if (pending || LOAD(&r->badge_blocked)) {
            /* Wait for GUI retry on uncover, without regenerating 912k. */
            PBF_SET(p->armed,0);p->seen=phase;
        } else if (p->seen==phase && PBF_GET(r->ui_presented)!=p->rendered) {
            PBF_SET(p->armed,phase);p->seen=0;
        }
        if (!pending && (!LOAD(&r->display.display.attached) || LOAD(&r->gate)!=(r->compose_epoch|1u))) {
            /* Failed upload or detached viewport. Never reuse an earlier OK. */
            PBF_SET(p->armed,0);id=0;
        }
    }
    int action=z8_pbf_advance(p,id,ep,key,now_us());
    PBF_SET(p->available,id);
    if(action<=0) {
        if(action<0){hide(r);p->seen=0;r->current_id=0;STORE(&r->cache_valid,0);}
        return action<0;
    }
    /* Clear the previous LIVE badge before moving to a larger rectangle. */
    if (!phase && (LOAD(&r->display.display.attached) || LOAD(&r->render_request))) {
        hide(r);return 1;
    }
    pb_ensure_buffers(r);
    if(!r->pixels){PBF_SET(p->available,0);z8_pbf_advance(p,0,ep,key,now_us());hide(r);return 1;}
    if(action>=2) {
        PBF_SET(p->armed,0);
        int ok=0,n=0,npu_n=0;
        uint32_t current_id=0;
        uint64_t dec_t0=now_us();
        z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 2u, p->request_seq);
        if(pb_io_enter(r)) {
            ok=action==3 ? z8_pbface_roi(id,r->pixels+1572864,460800,&p->view.image,
                 p->view.rect,p->overview.image.w,p->overview.image.h) : z8_pbface_read(id,r->pixels+1048576,460800,&p->view.image);
            pb_io_leave();
        }
        uint64_t dec_dt=now_us()-dec_t0;
        uint32_t dec_ms=(dec_dt<UINT64_C(65535000))?(uint32_t)(dec_dt/1000u):65535u;
        if(ok && !PBF_GET(p->cancel) && PBF_GET(p->event)!=PBK_BACK) {
            if(p->view.fixed) {
                /* Strict HD square detection: feed exact candidate count n & boxes[0..n-1] to p0_hd_strict_box_precheck. */
                if(action==3)n=z8_pbface_detect(&p->view.image,p->view.boxes,8);
            } else if(p->auto_roi==1u){
                /* The selected identity was already checked. Refine only
                 * inside the projected region, then repeat full HD checks. */
                n=z8_pbface_refine(&p->view.image,p->view.boxes,8);
            } else {
                Z8PbfImage *im=&p->view.image;
                if(pb_io_enter(r)){
                    n=people_run(&p->people,im,p->view.boxes);
                    pb_io_leave();
                }
                npu_n=n;
                /* Rescue missed profiles and offline IPU sessions. Neither
                 * source bypasses the same pre-display landmark check. */
                if(n<8){
                    Z8PbfBox extra[8];
                    int k=action==3?z8_pbface_refine(im,extra,8):z8_pbface_detect(im,extra,8);
                    /* Preserve alternative crop sizes until LAND5 has checked
                     * them. A tight IPU crop can fail where a wider crop passes.
                     * In overview mode when NPU 700 already found faces, only keep
                     * overlapping rescue crops to prevent disjoint Haar false faces. */
                    for(int i=0;i<k && n<8;i++){
                        if(action!=3 && npu_n>0){
                            Z8PbfBox e=extra[i];
                            int hit=0;
                            for(int j=0;j<npu_n;j++){
                                Z8PbfBox a=p->view.boxes[j];
                                if(e.x<a.x+a.w && a.x<e.x+e.w && e.y<a.y+a.h && a.y<e.y+e.h){hit=1;break;}
                            }
                            if(!hit)continue;
                        }
                        p->view.boxes[n++]=extra[i];
                    }
                }
            }
        }
        if (!pbf_current(r,&current_id)||id!=current_id||LOAD(&r->media_epoch)!=ep||
            LOAD(&r->key_epoch)!=key || PBF_GET(p->cancel) || (action==2 && PBF_GET(p->event)==PBK_BACK)){
            z8_pbf_advance(p,0,ep,key,now_us());hide(r);return 1;
        }
        if(PBF_GET(p->event)==PBK_BACK){PBF_SET(p->event,0);ok=-1;}
        z8_diag_ev_enr_detect(0u, p->request_seq, p->view.image.w, p->view.image.h, dec_ms,
                              (uint32_t)(npu_n > 0 ? npu_n : 0),
                              (uint32_t)(n > npu_n ? (n - npu_n) : 0),
                              p->view.boxes, ((uint32_t)(ok > 0 ? 1u : 0u)) | ((uint32_t)action << 8u));
        z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 0u, p->request_seq);
        z8_pbf_finish(p,ok,n);
    }
    if (p->view.phase == PBF_ERROR) {
        uint32_t dtok = z8_diag_ui_refresh_token(now_us());
        if (dtok != *diag_tok) { *diag_tok = dtok; p->dirty = 1u; }
    } else {
        *diag_tok = 0xFFFFFFFFu;
    }
    if(p->dirty && ready_to_write(r,key)){
        r->current_id=id;
        uint8_t *dst=r->pixels;
        FxSceneImage im={600,380,2400,FX_SCENE_RGBA8,sizeof(im),0};
        memcpy(dst,&im,sizeof(im));
        z8_pbface_draw(dst+sizeof(im),&p->view);
        r->commands[0]=(FxSceneCommand){FX_SCENE_CLEAR,FX_SCENE_KEEP,0,0,0,0};
        r->commands[1]=(FxSceneCommand){FX_SCENE_RECT,0,0,1,1,0};
        r->commands[2]=(FxSceneCommand){FX_SCENE_IMAGE,0,0,600,380,0};
        r->scene.width=1280;r->scene.height=800;r->scene.count=3;
        r->scene.capacity=8;r->scene.commands=r->commands;r->scene.data=dst;
        r->scene.data_bytes=r->scene.data_capacity=sizeof(im)+600*380*4;
        p->rendered=PBF_GET(r->ui_presented);
        if(present(r,key)){p->dirty=0;p->seen=p->view.phase;}
    }
    return 1;
}

static void worker(void *arg){
 PbRuntime*r=arg;r->started=1;uint32_t lastkey=LOAD(&r->key_epoch),lastid=0,last_mux=__atomic_load_n(PB_MUX_SEQ,__ATOMIC_ACQUIRE),diag_tok=0xFFFFFFFFu;uint64_t nb2_idle=0,c2_wd_last=0;int buf_tried=0;
 for(;;){
  r->polls++;
  if (!pb_standby_paused(r) && __atomic_load_n(PB_IO_INFLIGHT, __ATOMIC_ACQUIRE) == 0u) {
   uint64_t wn = now_us();
   if (wn >= c2_wd_last + UINT64_C(1000000)) {
    c2_wd_last = wn;
    z8_diag_pb_check_cpu2_stall(wn);
   }
  }
  PbPeopleJob *people=&((Z8Pbf *)(r+1))->people;
  if(people->work && people_reap(people))people_free(people);
  if(pb_face_work(r,&diag_tok)){lastid=0;lastkey=LOAD(&r->key_epoch);yield();continue;}
  if(!pb_livephoto_loaded()){
   hide(r);r->current_id=0;STORE(&r->cache_valid,0);STORE(&r->start_request,0);
   STORE(&r->ui_leaving,0);STORE(&r->neg_cached_epoch,0);lastid=0;
   uint32_t stg=LOAD(&r->nb_stage);
   if(stg>=2u){
    int w5=*(volatile uint64_t *)(uintptr_t)UINT64_C(0xa02d3d980)!=0;
    if(!nb2_idle)nb2_idle=now_us();
    else if((now_us()-nb2_idle>=250000u&&!w5)||now_us()-nb2_idle>1000000u){nb_end(r);nb2_idle=0;r->nb_cleanups++;}
   }else{
    nb2_idle=0;
    pb_release_buffers(r);
    buf_tried=0;
   }
   FN(0x40187b00,int32_t(*)(uint32_t))(20);
   continue;
  }
  if(!buf_tried){pb_ensure_buffers(r);buf_tried=1;}
  pb_settings_poll(r);
  /* card-slot: a card was mounted/removed. Drop queued follow-ups from the old
   * media session, start a new one and census again (both volumes). */
  if(LOAD(&r->sync_reset)&&lock(r)){
   r->journal=(LiveSyncJournal){0};r->sync.generation=LOAD(&r->media_epoch);
   r->sync.gc_ready=0;r->gc_attempted=0;r->sync_resets++;STORE(&r->sync_reset,0);unlock(r);
  }
  uint32_t id=0,key=LOAD(&r->key_epoch);int active=current(&id)&&!LOAD(&r->shutdown)&&!pb_standby_paused(r);
  if(key!=lastkey){hide(r);r->blocked_key_epoch=key;lastkey=key;}
  /* V71.7-r18: Bring badge back after 250 ms of key quiet (was 700 ms). */
  else if(r->blocked_key_epoch&&!r->playing&&now_us()-r->last_key_us>250000u)r->blocked_key_epoch=0;
  /* V71.7-r18: Invalidate negative cache immediately whenever Live mux finishes a .MAN
   * (zero polling overhead on old non-Live photos; <=10 ms badge pop on fresh shots!). */
  {
   uint32_t mseq=__atomic_load_n(PB_MUX_SEQ,__ATOMIC_ACQUIRE);
   if(mseq!=last_mux){
    last_mux=mseq;
    STORE(&r->neg_cached_epoch,0u);
    if(!LOAD(&r->cache_valid))lastid=0u;
   }
  }
  if(!active){hide(r);r->current_id=0;STORE(&r->start_request,0);STORE(&r->ui_leaving,0);STORE(&r->neg_cached_epoch,0);lastid=0;}
  else if(!LOAD(&r->nb_stage)){
   uint32_t ep=LOAD(&r->media_epoch);
   int neg_hit=!LOAD(&r->cache_valid)&&LOAD(&r->neg_cached_id)==id&&LOAD(&r->neg_cached_epoch)==ep;
   if((id!=lastid||r->lookup_epoch!=ep||(!LOAD(&r->cache_valid)&&!neg_hit&&now_us()-r->lookup_us>=1000000u))&&pair_lock(r)){
    if(!LOAD(&r->nb_stage)&&pb_io_enter(r)){hide(r);STORE(&r->cache_valid,0);r->current_id=id;lastid=id;lookup(r,id);r->blocked_key_epoch=0;pb_io_leave();}
    STORE(&r->pair_lock,0);}

   /* picture and sound start together: hold the first frame while the service opens (bounded) */
   if(LOAD(&r->cache_valid)&&r->lookup_epoch==ep&&!LOAD(&r->nb_stage)&&!r->blocked_key_epoch&&!r->display.display.attached&&ready_to_write(r,key)){
    if(r->pixels&&pb_scene_badge_bitmap(&r->scene,r->commands,r->pixels,PB_SCENE_DATA_BYTES)==FX_OK)present(r,key);
    else if(pb_scene_badge(&r->scene,r->commands)==FX_OK)present(r,key);
    else STORE(&r->render_request,0);
   }
  }
  /* V71.7-r18: Run boot census GC AFTER current displayed photo lookup/badge so first
   * Playback entry never stalls waiting on LIVEDATA enumeration across large cards. */
  if(!r->gc_attempted&&!LOAD(&r->sync_reset)&&!pb_standby_paused(r)&&(!active||id==lastid)){
   if(pb_io_enter(r)){
    r->gc_attempted=1;
    if(lock(r)){r->gc_result=live_native_sync_gc_boot(&r->journal,&r->sync);unlock(r);}
    else r->gc_result=-1;
    pb_io_leave();
   }
  }
  uint32_t stage=LOAD(&r->nb_stage);
  if(stage>=2u){
   int w5=*(volatile uint64_t *)(uintptr_t)UINT64_C(0xa02d3d980)!=0;
   if(stage==2u){
    /* left playback altogether (mode change, power): restore after 0.25 s once Wave5 is idle
     * (1 s ceiling). Still in playback but 4910 no longer names the clip: 5 s safety backstop. */
    int gone=!playback_owner()||LOAD(&r->shutdown)||r->nb_epoch!=LOAD(&r->media_epoch);
    if(!gone&&FN(0x403ec398,uint32_t(*)(uint32_t))(0x4910)==r->nb_movie)nb2_idle=0;
    else if(!nb2_idle)nb2_idle=now_us();
    else {
     uint64_t dt=now_us()-nb2_idle;
     if(gone?((dt>=250000u&&!w5)||dt>1000000u):(dt>5000000u)){
      nb_end(r);nb2_idle=0;r->nb_cleanups++;if(playback_owner()){STORE(&r->ui_leaving,0);r->blocked_key_epoch=0;}
     }
    }
   } else {
    nb2_idle=0;
    uint64_t dt=now_us()-r->nb_idle_us;
    if((dt>=50000u&&!w5)||dt>2500000u){nb_end(r);STORE(&r->ui_leaving,0);r->blocked_key_epoch=0;}
   }
  } else nb2_idle=0;
  if(!pb_standby_paused(r)&&lock(r)){
   if(pb_io_enter(r)){live_native_sync_step(&r->journal,&r->sync);pb_io_leave();}
   unlock(r);
  }
  if(pb_standby_paused(r))FN(0x40187b00,int32_t(*)(uint32_t))(20);
  else yield();
 }
}
void pb_boot(void){
 if(!pb_livephoto_loaded()&&!z8_pbf_bind(0))return;
 uintptr_t*p=slot_create(1);if(!p||__atomic_load_n(p,__ATOMIC_ACQUIRE))return;
 PbRuntime*r=FN(0x40d2c408,void*(*)(uint32_t,uint32_t))(sizeof(*r)+sizeof(Z8Pbf),0);if(!r)return;
 memset(r,0,sizeof(*r)+sizeof(Z8Pbf));((Z8Pbf *)(r+1))->media=(const volatile uint32_t *)&r->media_epoch;r->magic=PB_MAGIC;r->bytes=sizeof(*r);
 FxRegistry*g0=pb_registry();
 r->key=(g0&&__atomic_load_n(&g0->spare[1],__ATOMIC_ACQUIRE)==1u)?0u:9u;
 r->media_epoch=1;r->preview_fd=-1;
 /* Badge pixels buffer deferred to worker() while livephoto.wlm is loaded (legacy i420/jpeg reclaimed). */
 live_native_sync_init(&r->sync,'A',1);
 uintptr_t z=0;if(!__atomic_compare_exchange_n(p,&z,(uintptr_t)r,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED)){FN(0x40d2c448,void(*)(void*))(r);return;}
 FxRegistry*g=pb_registry();if(g){fx_registry_claim(&g->spare[0],(uintptr_t)pb_audio_handoff);fx_registry_claim(&g->spare[3],(uintptr_t)pb_boot);}
 r->stack=FN(0x40d2c408,void*(*)(uint32_t,uint32_t))(65552,0);if(!r->stack){r->error=0xe001;return;}
 struct {uint32_t attributes,reserved;uintptr_t context,entry;uint32_t priority,reserved2;uint64_t stack_bytes;uintptr_t stack;uint32_t processor,affinity;} task={0,0,(uintptr_t)r,(uintptr_t)worker,30,0,65536,((uintptr_t)r->stack+15)&~(uintptr_t)15,3,4};
 int32_t tid=FN(0x40185064,int32_t(*)(const void*))(&task);
 if(tid<1||FN(0x401855e0,int32_t(*)(int32_t))(tid))r->error=0xe002;
}
void pb_system_notify(const void *message){
 FxRegistry *g=pb_registry();
 if(g)fx_registry_claim(&g->spare[3],(uintptr_t)pb_boot);
 PbRuntime*r=pb_runtime_get();if(!r||!message)return;
 uint32_t event=*(const uint32_t*)((const uint8_t*)message+32);
 /* PM lifecycle (C3.11 0x40d67260 / 0x40d6a6a0, aligned with src-fix37):
  *  - ev=7  (BSShutdown) is cancellable (and USB standby may never send ev=8):
  *          soft gate-close, cache clear & standby_pause=1, NEVER permanent shutdown=1!
  *  - ev=8  (BSShutdownCancel) / ev=15 (BSSendPowerDownCancelDone):
  *          clear shutdown & lookup caches; clear standby_pause ONLY on ev=15.
  *  - ev=16 (BSWaitEnableSuspend): fires at end of cold boot (NonReleasePhase
  *          0x40d6a6a0, t~1.75s on real Z8) to signal suspend is now allowed —
  *          NOT a shutdown event! Never latch shutdown=1 on ev=16.
  *  - ev=22..31: native card lifecycle events (including format, slot at +40). */
 if(event==7u||(event>=22u&&event<=31u)){
  PBF_SET(((Z8Pbf *)(r+1))->cancel,1);
  if(event==7u)STORE(&r->standby_pause,1u);
  pb_close_gate(r,0);
  atomic_fetch_add_explicit(&r->key_epoch,1,memory_order_acq_rel);
  STORE(&r->cache_valid,0);
  STORE(&r->neg_cached_epoch,0);
  if(event>=22u){uint32_t card=*(const uint32_t*)((const uint8_t*)message+40);
   /* Invalidate old pairings before publishing a new source-card identity. */
   atomic_fetch_add_explicit(&r->media_epoch,1,memory_order_acq_rel);
   for(uint32_t i=0;i<2u;i++)if(card==i||card>1u)atomic_fetch_add_explicit(&r->card_epoch[i],1,memory_order_acq_rel);
   __atomic_store_n(&r->sync.generation,0,__ATOMIC_RELEASE);STORE(&r->sync_reset,1);}
 }else if(event==8u||event==15u){
  STORE(&r->shutdown,0);
  STORE(&r->cache_valid,0);
  STORE(&r->neg_cached_epoch,0);
  if(event==15u)STORE(&r->standby_pause,0u);
 }
}
uint32_t pb_key_notify(const uint8_t *body){
 if(!pb_livephoto_loaded()&&!z8_pbf_bind(0))return 0;
 pb_boot();PbRuntime*r=pb_runtime_get();if(!r||!body)return 0;
 if(PBF_GET(((Z8Pbf *)(r+1))->visible)||!pb_livephoto_loaded())return 0;
 static const uint8_t offsets[]={0x7,0x8,0x9,0xb,0xc,0xe,0xf,0x10,0x11,0x14,0x15,0x16,0x18,0x19,0x1b,0x1c,0x1e,0x1f,0x20,0x22,0x23,0x24,0x25,0x26,0x27,0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f,0x30,0x31,0x32,0x33,0x36,0x39,0x3b,0x3c,0x3d,0x3e,0x41,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x50,0x51,0x52,0x53,0x54,0x55,0x58,0x5c,0x5d,0x5e,0x5f,0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,0x70,0x71,0x72,0x73,0x74,0x76,0x7a,0x7b};
 unsigned rising=0,rec=0,leaving=0;
 for(unsigned i=0;i<sizeof(offsets);i++){unsigned o=offsets[i];if(body[o]&&!r->previous_keys[o]){rising++;if(o==9)rec=1;if(o==7||o==0x43||o==0x44)leaving=1;}r->previous_keys[o]=body[o];}
 uint32_t id=0;
 int owns_rec=body[9]&&LOAD(&r->key)==9&&r->cache_valid&&!LOAD(&r->nb_stage)&&!LOAD(&r->shutdown)&&r->lookup_epoch==LOAD(&r->media_epoch)&&
  (r->playing||!r->blocked_key_epoch)&&current(&id)&&id==r->current_id&&id==r->cached_id;
 if(!rising)return (uint32_t)owns_rec;
 r->last_key_us=now_us();
 if(leaving&&playback_owner())STORE(&r->ui_leaving,1);
 r->key_presses++;atomic_fetch_add_explicit(&r->key_epoch,1,memory_order_acq_rel);pb_close_gate(r,0);
 if(rec&&owns_rec)STORE(&r->nb_request,1);
 return (uint32_t)owns_rec;
}
uint64_t pb_key_decode_wrap(const uint8_t *body,uintptr_t arg1,uintptr_t arg2){
 if(!pb_key_notify(body))return pb_key_original(body,arg1,arg2);
 /* The external MCU packet remains immutable. Native dispatch receives all
  * other contacts intact; explicit Live key ownership consumes only REC. */
 uint8_t native_body[124];memcpy(native_body,body,sizeof(native_body));native_body[9]=0;
 PbRuntime*r=pb_runtime_get();if(r)r->consumed_rec++;
 return pb_key_original(native_body,arg1,arg2);
}
static void enqueue(PbRuntime*r,unsigned op,uint32_t id,const LiveManifest *m){
 if(!r||!m||!id)return;
 if(lock(r)){if(live_sync_enqueue(&r->journal,op,m))r->journal_drops++;unlock(r);}else r->journal_drops++;
}
uint32_t pb_delete_wrap(uint32_t id,uint32_t flags){
 PbRuntime*r=pb_runtime_get();LiveManifest m={0};int valid=r&&r->cache_valid&&r->cached_id==id&&
  r->lookup_epoch==LOAD(&r->media_epoch)&&!memcmp(r->native_path,r->manifest.native_path,26);
 if(valid)m=r->manifest;
 if(r&&LOAD(&r->nb_stage)==2u&&id==r->nb_movie){r->nb_refused++;return 0x0432008bu;}
 if(r)nb_end(r);
 uint32_t status=pb_delete_original(id,flags);
 if(status==0x04320080&&valid){r->delete_success++;enqueue(r,LIVE_SYNC_DELETE,id,&m);}return status;
}
uint32_t pb_protect_wrap(void *object,uint32_t protect){
 PbRuntime*r=pb_runtime_get();uint32_t id=object?*(uint32_t*)((uint8_t*)object+0x28):0;
 LiveManifest m={0};int valid=r&&r->cache_valid&&r->cached_id==id&&
  r->lookup_epoch==LOAD(&r->media_epoch)&&!memcmp(r->native_path,r->manifest.native_path,26);if(valid)m=r->manifest;
 uint32_t status=pb_protect_original(object,protect);
 if(status==0x04320080&&valid){r->protect_success++;enqueue(r,LIVE_SYNC_PROTECT,id,&m);}return status;
}
/* Versioned read-only diagnostic offsets consumed by the driver. */
const uint32_t pb_runtime_metadata[]={PB_MAGIC,1,sizeof(PbRuntime),2528,
 offsetof(PbRuntime,started),offsetof(PbRuntime,error),offsetof(PbRuntime,polls),
 offsetof(PbRuntime,current_id),offsetof(PbRuntime,cache_valid),offsetof(PbRuntime,lookup_count),
 offsetof(PbRuntime,lookup_error),offsetof(PbRuntime,frames),offsetof(PbRuntime,playing),
 offsetof(PbRuntime,delete_success),offsetof(PbRuntime,protect_success),offsetof(PbRuntime,journal_drops),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,display)+offsetof(FxNativeDisplay,attached),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,display)+offsetof(FxNativeDisplay,error),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,display)+offsetof(FxNativeDisplay,callbacks),
 offsetof(PbRuntime,native_path),offsetof(PbRuntime,manifest),offsetof(PbRuntime,journal),
 offsetof(PbRuntime,sync)+offsetof(LiveNativeSync,last_error),
 offsetof(PbRuntime,sync)+offsetof(LiveNativeSync,steps),
 offsetof(PbRuntime,sync)+offsetof(LiveNativeSync,gc_ready),offsetof(PbRuntime,gc_result),
 offsetof(PbRuntime,render_request),offsetof(PbRuntime,ui_leaving),offsetof(PbRuntime,ui_polls),
 offsetof(PbRuntime,ui_presented),offsetof(PbRuntime,ui_detached),offsetof(PbRuntime,ui_render_error),
 offsetof(PbRuntime,rendered_frames),offsetof(PbRuntime,consumed_rec),offsetof(PbRuntime,after_leave_requests),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,images_created),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,images_destroyed),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,paths_created),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,paths_destroyed),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,paints_created),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,paints_destroyed),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,unlinks),
 offsetof(PbRuntime,display)+offsetof(PbNativeDisplay,skipped_owner),
 offsetof(PbRuntime,ui_state_calls),offsetof(PbRuntime,ui_state_detached)};
