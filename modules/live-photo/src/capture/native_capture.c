/* SPDX-License-Identifier: GPL-3.0-only */
#include "native_capture.h"
#include <stddef.h>
#ifdef LIVE_HOST_TEST
#include <string.h>
#endif
#include "../runtime.h"
#ifndef LIVE_HOST_TEST
#include "../../../../core/layer0/v71r7_lut_abi.h"
#endif
#define FN(a,t) ((t)(uintptr_t)(a))
static uint32_t read32(uintptr_t address){return *(volatile uint32_t *)address;}
int la_native_geometry(struct la_native_geometry *g) {return la_native_geometry_k(g,1);}
int la_native_geometry_k(struct la_native_geometry *g,unsigned k) {
    if(!g||k>3)return 0;uintptr_t o=(uintptr_t)k*0x100u;
    /* B1 stride/format and matching F1 geometry, from actual runtime regs.
     * These are configuration, NOT evidence of completed frame ownership. */
    g->width=read32(0x1542302c+o);g->height=read32(0x15423030+o);
    g->y_stride=read32(0x15422038+o);g->uv_stride=read32(0x1542203c+o);
    g->nv12=!(read32(0x1542200c+o)&0x10) && read32(0x15422010+o)==1;
    return g->nv12 && g->width>0 && g->height>0 &&
        !((g->width|g->height|g->y_stride|g->uv_stride)&1) &&
        g->width<=4096 && g->height<=4096 && g->y_stride>=g->width &&
        g->uv_stride>=g->width && g->y_stride<=8192 && g->uv_stride<=8192;
}
int la_native_allocate(void *context,uint32_t bytes,void **descriptor,uint8_t **data,uint32_t *actual) {
    (void)context;
    if(!descriptor || !data || !actual || !bytes)return 0;
    *descriptor=0;*data=0;*actual=0;
    /* Ordinary selector only. Eligibility must additionally prohibit HSFC,
     * pre-release and unsupported release modes before calling this. */
    if(read32(UINT64_C(0xa03f31a68))!=0)return 0;
    void *d=FN(UINT64_C(0x4104d2dc),void *(*)(uint32_t,uint32_t,uint32_t))(0x4c41,0x60,bytes);
    if(!d)return 0;
    uintptr_t r=*(const uintptr_t *)((const uint8_t *)d+8);
    uint32_t cls=*(const uint32_t *)((const uint8_t *)d+0x10);
    if(!r || cls!=0x24 || read32(UINT64_C(0xa03f31a68))!=0) {
        la_native_release(0,d);return 0;
    }
    uintptr_t p=*(const uintptr_t *)r;
    uint32_t size=*(const uint32_t *)(r+8);
    if(!p || size<bytes || p>UINTPTR_MAX-size){la_native_release(0,d);return 0;}
    *descriptor=d;*data=(uint8_t *)p;*actual=size;return 1;
}
void la_native_release(void *context,void *descriptor) {
    (void)context;
    if(descriptor)FN(UINT64_C(0x4104d600),void (*)(void *))(descriptor);
}
uint64_t la_native_time_us(void) {
    uint64_t stamp=0;
    FN(UINT64_C(0x40c7c778),void (*)(uint64_t *))(&stamp);
    /* Firmware CNTPCT/24 time units. Existing QEMU 24 MHz uses 41 ns/tick;
     * converts native timestamp to its virtual microseconds, not wall time. */
    return stamp/125*123+(stamp%125)*123/125;
}
struct task_record {
    uint32_t attributes,reserved;uintptr_t context,entry;
    uint32_t priority,reserved2;uint64_t stack_bytes;uintptr_t stack;
    uint32_t processor,affinity;
};
_Static_assert(sizeof(struct task_record)==56,"C3.11 task ABI");
_Static_assert(offsetof(struct task_record,processor)==48,"processor ABI");
int la_native_task_start(struct la_native_task *s,void (*entry)(void *),void *context,
        void *stack,uint32_t bytes,uint32_t priority,uint32_t processor,uint32_t affinity) {
    if(!s || s->phase || !entry || ((uintptr_t)entry&3) || !stack ||
       ((uintptr_t)stack&15) || (bytes&15) || bytes<4096 ||
       (uintptr_t)stack>UINTPTR_MAX-bytes || processor<1 || processor>3 ||
       !(affinity&(1u<<(processor-1))))return 0;
    struct task_record r={0,0,(uintptr_t)context,(uintptr_t)entry,priority,0,
                          bytes,(uintptr_t)stack,processor,affinity};
    s->id=FN(UINT64_C(0x40185064),int32_t (*)(const struct task_record *))(&r);
    if(s->id<1){s->native_error=s->id;s->phase=3;return 0;}
    s->phase=1;
    s->native_error=FN(UINT64_C(0x401855e0),int32_t (*)(int32_t))(s->id);
    if(s->native_error){s->phase=3;return 0;}
    s->phase=2;return 1;
}
int la_native_cpu2_start(struct la_native_task *s,void (*entry)(void *),void *context,
                        void *stack,uint32_t bytes,uint32_t priority) {
    return la_native_task_start(s,entry,context,stack,bytes,priority,3,4);
}
void la_native_yield(void) {FN(UINT64_C(0x40187b00),int32_t (*)(uint32_t))(0);}

/* Best-effort policy, not a native lease. Groups are hypotheses; 0 is the
 * emulator-defined A group, 1 selects B, 2 guesses from submitted bank/row. */
#ifndef LA_STRICT_LEASE
#define LA_STRICT_LEASE 0
#endif
#ifndef LA_PICKER
#define LA_PICKER 0
#endif
static uintptr_t norm(uintptr_t a){return a>=UINT64_C(0xc00000000)?a-UINT64_C(0x400000000):a;}
static int snapshot_pick_c(struct la_capture *c,int record,uint64_t generation, uintptr_t *y, uintptr_t *uv) {
#ifdef LIVE_HOST_TEST
    (void)c;(void)record;(void)generation;(void)y;(void)uv;
    return 0;
#else
    /* Zero-MMIO completed Pool 0 tap reader: replaces dead stock debug helper 0x40C269CC
     * (which wrote *(u32*)0x1543101C = 1 into live C0 DMA hardware without C0's mutex). */
    const V71r7Pool0Tap *tap=v71r7_pool0_tap();
    if(__atomic_load_n(&tap->magic,__ATOMIC_ACQUIRE)!=V71R7_POOL0_TAP_MAGIC)return 0;
    uint64_t head=__atomic_load_n(&tap->head_seq,__ATOMIC_ACQUIRE);
    if(!head)return 0;
    const V71r7Pool0TapSlot *sl=&tap->slots[(head-1ULL)&(V71R7_POOL0_TAP_SLOTS-1u)];
    uint64_t s1=__atomic_load_n(&sl->seq,__ATOMIC_ACQUIRE);
    if(s1!=head)return 0;
    uintptr_t yn=(uintptr_t)__atomic_load_n(&sl->y_norm,__ATOMIC_RELAXED);
    uintptr_t un=(uintptr_t)__atomic_load_n(&sl->uv_norm,__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if(__atomic_load_n(&sl->seq,__ATOMIC_ACQUIRE)!=s1)return 0;
    yn=norm(yn);un=norm(un);
    if(record && c){
     struct live_runtime *r=(struct live_runtime *)((uint8_t *)c-offsetof(struct live_runtime,capture));
     struct live_stream *st=&r->stream;
     uint32_t i=st->snap_head++%16u;
     st->snap[i].gen=generation;st->snap[i].s4=yn;st->snap[i].s11=un;
     r->lv_snap[1]=yn;
     st->last_y=yn;st->last_gen=generation;
    }
    *y=yn;*uv=un;
    #define LA_RAM(a) (((a)>=UINT64_C(0xa00000000)&&(a)<UINT64_C(0xa40000000))||((a)>=UINT64_C(0x840000000)&&(a)<UINT64_C(0x8fff47400)))
    return LA_RAM(*y) && LA_RAM(*uv);
#endif
}
int la_best_begin(void *ctx,uint64_t generation,uint64_t timestamp,struct la_source *s) {
#if LA_STRICT_LEASE
    (void)ctx;(void)generation;(void)timestamp;(void)s;return 0;
#else
    struct la_capture *c=ctx;struct la_native_geometry g;uintptr_t y,uv;
    uint32_t epoch=__atomic_load_n(&c->cancel_epoch,__ATOMIC_ACQUIRE);
    struct live_runtime *rt=(struct live_runtime *)((uint8_t *)c-offsetof(struct live_runtime,capture));
    unsigned ch=rt->lv_channel<=3?rt->lv_channel:1u;
    if(!la_native_geometry_k(&g,ch)||!snapshot_pick_c(c,1,generation,&y,&uv))return 0;
    size_t yn=(size_t)g.y_stride*g.height,un=(size_t)g.uv_stride*(g.height/2);
    if(y+yn>UINT64_C(0xa40000000)||uv+un>UINT64_C(0xa40000000))return 0;
    *s=(struct la_source){(uint8_t *)y,(uint8_t *)uv,g.width,g.height,g.y_stride,g.uv_stride,generation,timestamp,epoch};
    return 1;
#endif
}
int la_best_valid(void *ctx,const struct la_source *s) {
    struct la_capture *c=ctx;uintptr_t y,uv;
    uint64_t seq=__atomic_load_n(&c->irq_seq,__ATOMIC_ACQUIRE);
    return !(seq&1u) && seq==s->generation*2u &&
        __atomic_load_n(&c->cancel_epoch,__ATOMIC_ACQUIRE)==s->lease &&
        snapshot_pick_c(c,0,s->generation,&y,&uv) &&
        y==(uintptr_t)s->y && uv==(uintptr_t)s->uv;
}
void la_best_end(void *ctx,const struct la_source *s){(void)ctx;(void)s;}

/* Small non-DMA heap allocation for the reduced-rate ring. */
int la_heap_allocate(void *ctx,uint32_t bytes,void **descriptor,uint8_t **data,uint32_t *actual) {
 (void)ctx;if(!descriptor||!data||!actual||!bytes)return 0;
 void *p=FN(UINT64_C(0x40d2c408),void *(*)(uint32_t,uint32_t))(bytes,0);
 if(!p)return 0;*descriptor=p;*data=p;*actual=bytes;return 1;
}
void la_heap_release(void *ctx,void *p) {(void)ctx;if(p)FN(UINT64_C(0x40d2c448),void (*)(void *))(p);}

/* V70 Silky30fps: Flip-observed 6-buffer ring accessor & task-context C0 observer.
 * Placed in .filmsim (78.6 KiB free) so live_primary stays well below PortraitPB 0x401FCD00.
 * STRICT RULE: la_native_observe_flip() runs ONLY in CPU0 worker task context (NEVER in ISR). */
#ifndef LIVE_HOST_TEST
#define LIVE_V70_NC_SEC __attribute__((section(".filmsim"),noinline))
#else
#define LIVE_V70_NC_SEC
#endif
static int la_ram_span(uintptr_t a,size_t n) {
 if(!n || a>UINTPTR_MAX-n)return 0;
 if(a>=UINT64_C(0xa00000000) && a+n<=UINT64_C(0xa40000000))return 1;
 if(a>=UINT64_C(0x840000000) && a+n<=UINT64_C(0x8fff47400))return 1;
 return 0;
}
LIVE_V70_NC_SEC
struct live_flip_obs *la_stream_flip_obs(struct live_stream *s) {
 if(!s)return 0;
 struct live_runtime *r=(struct live_runtime *)((uint8_t *)s-offsetof(struct live_runtime,stream));
 return &r->flip_obs;
}
LIVE_V70_NC_SEC
void la_native_observe_flip(struct la_capture *c,struct live_stream *s,uint64_t now,uint64_t (*clock_us)(void)) {
#if LA_STRICT_LEASE || defined(LIVE_HOST_TEST)
 (void)c;(void)s;(void)now;(void)clock_us;return;
#else
 (void)clock_us;
 if(!c || !s)return;
 struct live_runtime *r=(struct live_runtime *)((uint8_t *)c-offsetof(struct live_runtime,capture));
 struct live_flip_obs *obs=&r->flip_obs;
 /* Consume completed Pool 0 NV12 frames directly from 0x40E9A540's lock-free V71r7Pool0Tap
  * ('P0TP' @ 0xA11640300): ZERO calls to 0x40C269CC, ZERO *(u32*)0x1543101C = 1 MMIO pokes
  * into live C0 DMA hardware, and ZERO 1000 us pending-flip MMIO polling storms! */
 const V71r7Pool0Tap *tap=v71r7_pool0_tap();
 if(__atomic_load_n(&tap->magic,__ATOMIC_ACQUIRE)!=V71R7_POOL0_TAP_MAGIC)return;
 uint64_t head=__atomic_load_n(&tap->head_seq,__ATOMIC_ACQUIRE);
 if(!head)return;

 uint64_t irq_seq=__atomic_load_n(&c->irq_seq,__ATOMIC_ACQUIRE);
 uint64_t irq_stamp=__atomic_load_n(&c->irq_timestamp,__ATOMIC_ACQUIRE);
 unsigned ch=r->lv_channel<=3u?r->lv_channel:1u;
 uint32_t rt_ep=__atomic_load_n(&tap->route_epoch,__ATOMIC_ACQUIRE);
 if(ch!=r->lv_pad || rt_ep!=r->tap_route_epoch){
  s->diag.nbufs=0;s->trans_n=0;s->last_y=0;s->last_gen=0;
  s->last_kept_y=0;s->log_pad=0;s->preview_pad=0;
  live_flip_obs_reset(obs);
  r->lv_pad=ch;
  r->tap_route_epoch=rt_ep;
  r->tap_obs_seq=(head>1ULL)?(head-1ULL):0ULL;
 }else if(obs->flip_seq_head==0u && obs->ring_count==0u && r->tap_obs_seq!=head){
  /* Stream / picker reset since last poll: resync to newest completed frame. */
  r->tap_obs_seq=(head>1ULL)?(head-1ULL):0ULL;
 }

 obs->obs_pending_flip=0u;
 if(head<=r->tap_obs_seq){
  if(!(irq_seq&1u))obs->obs_seq=irq_seq;
  return;
 }

 uint64_t prev_tap=r->tap_obs_seq;
 uint64_t first=(head-prev_tap>V71R7_POOL0_TAP_SLOTS)?(head-(V71R7_POOL0_TAP_SLOTS-1u)):(prev_tap+1ULL);
 if(prev_tap && first>prev_tap+1ULL){
  uint64_t skipped=first-(prev_tap+1ULL);
  c->dropped+=skipped;
  s->backlog_dropped+=skipped;
 }

 uint32_t epoch=__atomic_load_n(&c->cancel_epoch,__ATOMIC_ACQUIRE);
 V71r7PvTelem *pv=v71r7_pv_telem();
 uint64_t last_ingested=prev_tap;
 for(uint64_t q=first;q<=head;++q){
  const V71r7Pool0TapSlot *sl=&tap->slots[(q-1ULL)&(V71R7_POOL0_TAP_SLOTS-1u)];
  uint64_t s1=__atomic_load_n(&sl->seq,__ATOMIC_ACQUIRE);
  if(s1!=q)continue;
  uintptr_t cur_y=norm((uintptr_t)__atomic_load_n(&sl->y_norm,__ATOMIC_RELAXED));
  uintptr_t cur_uv=norm((uintptr_t)__atomic_load_n(&sl->uv_norm,__ATOMIC_RELAXED));
  uint64_t enq_us=__atomic_load_n(&sl->enq_us,__ATOMIC_RELAXED);
  uint32_t w=__atomic_load_n(&sl->width,__ATOMIC_RELAXED);
  uint32_t h=__atomic_load_n(&sl->height,__ATOMIC_RELAXED);
  uint32_t ys=__atomic_load_n(&sl->y_stride,__ATOMIC_RELAXED);
  uint32_t uvs=__atomic_load_n(&sl->uv_stride,__ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  if(__atomic_load_n(&sl->seq,__ATOMIC_ACQUIRE)!=q)continue;

  size_t yn=(size_t)ys*h,un=(size_t)uvs*(h/2u);
  if(!w || !h || ((w|h|ys|uvs)&1u) || ys<w || uvs<w ||
     !la_ram_span(cur_y,yn) || !la_ram_span(cur_uv,un)){
   s->diag.lease_fail++;
   last_ingested=q;
   continue;
  }
  uint64_t flip_ts=(enq_us && enq_us<=now && (now-enq_us)<UINT64_C(100000))
                    ? enq_us
                    : ((irq_stamp && irq_stamp<=now && (now-irq_stamp)<UINT64_C(40000)) ? irq_stamp : now);
  uint32_t si=s->snap_head++%16u;
  s->snap[si].gen=q;s->snap[si].s4=cur_y;s->snap[si].s11=cur_uv;
  r->lv_snap[1]=cur_y;
  live_flip_obs_ingest_completed(c,s,obs,q,last_ingested,flip_ts,now,epoch,
                                 cur_y,cur_uv,w,h,ys,uvs);
  __atomic_fetch_add(&pv->lp_tap_frames,1U,__ATOMIC_RELAXED);
  last_ingested=q;
 }
 r->tap_obs_seq=head;
 if(!(irq_seq&1u)){
  obs->obs_seq=irq_seq;
  c->last_generation=irq_seq;
 }
 obs->last_poll_us=now;
 obs->last_irq_stamp=irq_stamp;
#endif
}
