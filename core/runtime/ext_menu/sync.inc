/* Included by the HIL TU. Allocation/CRC/cache clean only in the USB handler. */
#include "z8_sync462.h"
#ifdef V71R7_HOST_TEST
#include <time.h>
#endif
typedef uint64_t SyWide __attribute__((may_alias));
typedef uint32_t SyWord __attribute__((may_alias));
static uint64_t sy_now(void) {
#ifdef V71R7_HOST_TEST
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000u+t.tv_nsec/1000u;
#else
    return hil_now_us();
#endif
}
__attribute__((noinline,section(".af_r113.r116.afy1"))) static int sy_range(const volatile void *p,unsigned n) {
    uintptr_t v=(uintptr_t)p;
#ifdef V71R7_HOST_TEST
    (void)n;
    return v && !(v&3u);
#else
    return !(v&3u) && ((v>>32)==10 || (v>>32)==14) && (uint32_t)v<=0x40000000u-n;
#endif
}
__attribute__((noinline,section(".af_r113.r116.afy1"))) static void sy_copy(void *to,const volatile void *from,unsigned n) {
    SyWord *d=to; const volatile SyWord *p=from;
    if(!(((uintptr_t)d|(uintptr_t)p)&7u)){
        SyWide *a=to;const volatile SyWide *b=from;
        while(n>=32){
            SyWide x=b[0],y=b[1],z=b[2],w=b[3];
            a[0]=x;a[1]=y;a[2]=z;a[3]=w;
            a+=4;b+=4;n-=32;
        }
        d=(SyWord *)a;p=(const volatile SyWord *)b;
    }
    for(unsigned i=0;i<n/4;i++) d[i]=p[i];
}
__attribute__((noinline,section(".af_r113.r116.afy1"))) static int sy_equal(const void *to,const volatile void *from,unsigned n) {
    const SyWord *d=to; const volatile SyWord *p=from;
    if(!(((uintptr_t)d|(uintptr_t)p)&7u)){
        const SyWide *a=to;const volatile SyWide *b=from;
        while(n>=32){
            SyWide x=b[0],y=b[1],z=b[2],w=b[3];
            if(((x^a[0])|(y^a[1])|(z^a[2])|(w^a[3]))!=0)return 0;
            a+=4;b+=4;n-=32;
        }
        d=(const SyWord *)a;p=(const volatile SyWord *)b;
    }
    for(unsigned i=0;i<n/4;i++) if(d[i]!=p[i])return 0;
    return 1;
}
/* One producer per hook, one serialized HIL control task. No exclusive
 * instructions. Stop publishes inactive before polling the two hazard bytes.
 * A producer publishes busy before rechecking the token and touching storage. */
static void sy_unlock(unsigned k){
    __atomic_store_n(&z8_hil_state()->sync.busy[k],0,__ATOMIC_RELEASE);
}
#ifdef V71R7_HOST_TEST
static SyStore *sy_host;
#endif
static SyStore *sy_ptr(uint32_t v) {
#ifdef V71R7_HOST_TEST
    return v ? sy_host : NULL;
#else
    if(!(v&0x80000000u))return NULL;
    uint64_t hi=(v&0x40000000u)?14u:10u;
    return (SyStore *)(uintptr_t)((hi<<32)|(v&0x3fffffc0u));
#endif
}
__attribute__((noinline,section(".face_vault.afy1"))) static int sy_valid(SyStore *s){
    return sy_range(s,sizeof(*s)) && s->magic==SY_TAG && s->version==1 &&
           s->bank_size>=589824 && s->bank_size<=SY_BANK && !(s->bank_size&63u) && sy_range(s,sizeof(*s)+2*s->bank_size) && ((s->raw+63u)&~SY_MASK)==(uintptr_t)s;
}
__attribute__((noinline,section(".face_vault.afy1"))) static SyStore *sy_claim(unsigned k){
    volatile Z8HilCtrlState *h=z8_hil_state();
    uint32_t v=__atomic_load_n(&h->sync.token,__ATOMIC_ACQUIRE);
    if(!(v&SY_ACTIVE))return NULL;
    if(__atomic_load_n(&h->sync.busy[k],__ATOMIC_ACQUIRE)){
        __atomic_store_n(&h->sync.loss[k],1,__ATOMIC_RELEASE);return NULL;
    }
    __atomic_store_n(&h->sync.busy[k],1,__ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if(v==__atomic_load_n(&h->sync.token,__ATOMIC_ACQUIRE)&&sy_valid(sy_ptr(v)))return sy_ptr(v);
    sy_unlock(k);return NULL;
}
__attribute__((noinline,section(".af_r113.r116.afy1"))) static void sy_opt(SyRecord *r,void *out,const volatile void *src,unsigned bytes,unsigned flag){
    if(sy_range(src,bytes)){sy_copy(out,src,bytes);r->signals.present|=flag;}
}
__attribute__((noinline,section(".face_vault.afy1"))) static unsigned sy_mark(SyRecord *r,const z8_subject_db_t *db,int all){
    uint32_t active=0,n=0;
    for(unsigned g=0;g<26;g++){
        const z8_subject_group_t *grp=&db->groups[g];
        if(grp->state!=Z8_SUBJ_STATE_ACTIVE)continue;
        active++;
        for(unsigned c=0;c<14;c++){
            int i=grp->part_slot[c];
            if(i==-1)continue;
            if((unsigned)i>=26){r->status|=BAD_SLOT;continue;}
            r->mask[c]|=1u<<i;
            const z8_subject_part_t *v=&db->banks[c].parts[i];
            if(v->group_id!=grp->group_id || v->category_id!=(int)c)r->status|=BAD_SLOT;
        }
    }
    if(active!=db->group_count)r->status|=BAD_COUNT;
    for(unsigned c=0;c<14;c++){
        const z8_subject_cat_bank_t *b=&db->banks[c];
        sy_copy(r->bank_tail[c],&b->active_count,8);
        unsigned count=0;
        for(unsigned i=0;i<26;i++){
            int live=b->parts[i].state==Z8_SUBJ_STATE_ACTIVE;
            count+=live;
            if(all||live)r->mask[c]|=1u<<i;
            n+=(r->mask[c]>>i)&1u;
        }
        if(count!=b->active_count)r->status|=BAD_COUNT;
    }
    return n;
}
__attribute__((noinline,section(".face_vault.afy1"))) static void sy_parts(SyRecord *r,const z8_subject_db_t *db,int verify) {
    unsigned char *at=r->payload+r->input_bytes+r->output_bytes+(r->kind?0:sizeof(SyFace));
    for(unsigned c=0;c<14;c++){
        const z8_subject_cat_bank_t *b=&db->banks[c];
        if(verify&&!sy_equal(r->bank_tail[c],&b->active_count,8))r->status|=BAD_DB;
        for(uint32_t mask=r->mask[c];mask;mask&=mask-1){
            unsigned i=(unsigned)__builtin_ctz(mask);
            if(verify){
                if(!sy_equal(at,&b->parts[i],736))r->status|=BAD_DB;
            }else sy_copy(at,&b->parts[i],736);
            at+=736;
        }
    }
}
__attribute__((noinline,section(".pbf462.afy1"))) SyRecord *sy_enter(unsigned k,const SyInput *in,const SySignals *sig) {
    uint64_t t=sy_now();
    if(k>1 || z8_nf_is_safe_bypass() || hil_quiesced())return NULL;
    SyStore *s=sy_claim(k); if(!s)return NULL;
    SyLane *l=&s->lanes[k];
    unsigned n=k?sizeof(z8_af_subject_packet_t):sizeof(z8_selection_list_t);
    const z8_subject_db_t *db=in->db;
    if(l->full || l->count>=l->limit)goto full;
    if(!sy_range(db,sizeof(*db))||!sy_range(in->grid,sizeof(*in->grid))||
       !sy_range(in->pol,sizeof(*in->pol))||!sy_range(in->b1,sizeof(*in->b1))||
       !sy_range(in->input,n)||(!k&&!sy_range(in->ctx,sizeof(*in->ctx)))) {
        l->rejected++; goto skip;
    }
    if(l->used>s->bank_size-sizeof(SyRecord)-2*n-(k?0:sizeof(SyFace)) || (l->used&7))goto full;
    SyRecord *r=(SyRecord *)((s->bytes+k*s->bank_size)+l->used);
    /* Buffer is cleared before arming. No slot reuse in a session. */
    r->kind=k;r->ordinal=l->count;r->start=t;r->fid=in->fid;r->db_fid=db->frame_id;
    r->input_bytes=r->output_bytes=n;r->mode=s->mode;r->session=s->session;
    if(!r->fid||r->fid!=r->db_fid)r->status|=BAD_FID;
    sy_copy(&r->signals,sig,sizeof(*sig));
    if(in->rect)for(unsigned i=0;i<4;i++)r->signals.rect[i]=in->rect[i];
    if(in->xy)for(unsigned i=0;i<2;i++)r->signals.xy[i]=in->xy[i];
    sy_copy(r->nf,z8_nf_ctrl(),sizeof(r->nf));
    sy_copy(&r->policy,in->pol,sizeof(r->policy));
    r->wave_before=__atomic_load_n(&in->b1->wave2_mbox.seq,__ATOMIC_ACQUIRE);
    sy_copy(&r->b1,in->b1,sizeof(r->b1));
    sy_opt(r,&r->fp,in->fp,256,1);sy_opt(r,&r->a0,in->a0,64,2);
    sy_opt(r,&r->dv,in->dv,64,4);sy_opt(r,r->quarantine,in->quarantine,64,8);
    if(!k){
        sy_copy(&r->ctx,in->ctx,sizeof(r->ctx));
        SyFace *face=(SyFace *)(r->payload+2*n);
        if(face->fid==in->fid&&face->valid==SY_TAG)r->af_flags=1;
        else r->status|=BAD_SOURCE;
    }
    sy_copy(r->payload,in->input,n);
    unsigned cnt=k?((const z8_af_subject_packet_t*)in->input)->entry_count:
                   (unsigned)((const z8_selection_list_t*)in->input)->count;
    if(cnt>32)r->status|=BAD_COUNT;
    sy_copy(&r->grid,in->grid,sizeof(r->grid));
    sy_copy(r->db_header,db,sizeof(r->db_header));
    sy_copy(&r->db_time,&db->last_update_ts,8);
    r->nparts=sy_mark(r,db,s->mode&SY_FULL);
    r->bytes=sizeof(*r)+2*n+736*r->nparts+(k?0:sizeof(SyFace));
    if(r->bytes>s->bank_size-l->used)goto full;
    sy_parts(r,db,0);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if(s->mode&SY_CHECK){
        sy_parts(r,db,1);
        if(!sy_equal(&r->grid,in->grid,sizeof(r->grid)))r->status|=BAD_GRID;
        if(!sy_equal(r->payload,in->input,n))r->status|=BAD_INPUT;
        if(!sy_equal(&r->policy,in->pol,sizeof(r->policy))||
           !sy_equal(&r->b1,in->b1,sizeof(r->b1)))r->status|=BAD_HISTORY;
        if((r->signals.present&1)&&!sy_equal(&r->fp,in->fp,256))r->status|=BAD_HISTORY;
        if((r->signals.present&2)&&!sy_equal(&r->a0,in->a0,64))r->status|=BAD_HISTORY;
        if((r->signals.present&4)&&!sy_equal(&r->dv,in->dv,64))r->status|=BAD_HISTORY;
        if((r->signals.present&8)&&!sy_equal(r->quarantine,in->quarantine,64))r->status|=BAD_HISTORY;
    }
    if(!sy_equal(r->db_header,db,sizeof(r->db_header))||
       !sy_equal(&r->db_time,&db->last_update_ts,8))r->status|=BAD_DB;
    r->wave_after=__atomic_load_n(&in->b1->wave2_mbox.seq,__ATOMIC_ACQUIRE);
    if((r->wave_before&1)||r->wave_before!=r->wave_after||r->wave_before!=r->b1.wave2_mbox.seq)
        r->status|=BAD_WAVE;
    r->ready=sy_now();
    return r;
full:
    l->full=1;
skip:
    sy_unlock(k);return NULL;
}
__attribute__((noinline,section(".af_r113.r116.afy1"))) void sy_exit(SyRecord *r,const SyInput *in,int moved) {
    r->returned=sy_now();
    unsigned k=r->kind;
    SyStore *s=sy_ptr(__atomic_load_n(&z8_hil_state()->sync.token,__ATOMIC_ACQUIRE));
    if(!s){sy_unlock(k);return;}
    SyLane *l=&s->lanes[k];
    if(moved)r->status|=BAD_SOURCE;
    if(!sy_equal(&r->grid,in->grid,sizeof(r->grid)))r->status|=BAD_GRID;
    if(!sy_equal(&r->db_fid,&in->db->frame_id,4)||
       !sy_equal(&r->db_time,&in->db->last_update_ts,8))r->status|=BAD_DB;
    sy_copy(r->payload+r->input_bytes,in->input,r->output_bytes);
    if(r->wave_read && r->consumed.seq!=r->wave_before)r->status|=BAD_WAVE;
    if(l->count&&l->last_fid>=r->fid){r->status|=BAD_FID;l->repeat++;}
    l->last_fid=r->fid;
    r->done=sy_now();
    uint64_t elapsed=r->ready-r->start+r->done-r->returned;
    if(!k&&r->af_flags)elapsed+=((SyFace *)(r->payload+2*r->input_bytes))->cost;
    if(elapsed>l->peak_us)l->peak_us=(uint32_t)elapsed;
    if(elapsed>s->budget_us){r->status|=BAD_TIME;l->budget_stops++;l->full=1;}
    if(r->status)l->invalid++;
    __atomic_store_n(&r->magic,SY_TAG,__ATOMIC_RELEASE);
    l->used+=r->bytes;l->count++;
    if(l->count==l->limit)l->full=1;
    sy_unlock(k);
}
/* AFY1 HIL subop 14. Arm, freeze and release are session-scoped.
 * Only sanitized lane ranges are exported. No client-supplied address. */
__attribute__((noinline,section(".ai_core.r111.afy1"))) static uint32_t sy_control(volatile Z8HilCtrlState *h,const uint8_t *p,unsigned n,
                           uint8_t *out,uint32_t *len) {
    *len=0;
    if(n!=16||hil_rd32(p)!=SY_TAG||hil_quiesced())return NF_PTP_ARGUMENT;
    unsigned cmd=p[4], mode=p[5], limit=hil_rd16(p+6),session=hil_rd32(p+8),budget=hil_rd32(p+12);
    if(!session||cmd<1||cmd>3||mode>3||limit>96||budget>2000)return NF_PTP_ARGUMENT;
    volatile uint32_t *token=&h->sync.token;
    uint32_t v=__atomic_load_n(token,__ATOMIC_ACQUIRE);
    SyStore *s=sy_ptr(v);
    if(cmd==1){
        if(v||!limit||!budget)goto fail;
        unsigned capacity=limit*((mode&SY_FULL)?291840u:32768u);
        if(capacity<589824u)capacity=589824u;
        if(capacity>SY_BANK)capacity=SY_BANK;
        unsigned total=sizeof(*s)+2u*capacity;
        void *raw=hil_heap_alloc(total+63u);
        if(!raw)goto fail;
        s=(SyStore *)(((uintptr_t)raw+63u)&~SY_MASK);
        if(!sy_range(s,total)){hil_heap_free(raw);goto fail;}
        memset(s,0,total);
        s->raw=(uintptr_t)raw;s->magic=SY_TAG;s->version=1;s->build=hil_read_build_id();
        s->bank_size=capacity;s->session=session;s->mode=mode;s->budget_us=budget;
        s->lanes[0].limit=s->lanes[1].limit=limit;
        h->sync.loss[0]=h->sync.loss[1]=0;
#ifdef V71R7_HOST_TEST
        sy_host=s; v=0x80000001u;
#else
        v=0x80000001u|((uint32_t)(uintptr_t)s&0x3fffffc0u)|(((uintptr_t)s>>32)==14?0x40000000u:0u);
#endif
    }else{
        if(!sy_valid(s)||s->session!=session)goto fail;
        if(cmd==3&&(v&SY_ACTIVE))goto fail;
        __atomic_store_n(token,v&~SY_ACTIVE,__ATOMIC_RELEASE);
        v&=~SY_ACTIVE;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&h->sync.busy[0],__ATOMIC_ACQUIRE)||
           __atomic_load_n(&h->sync.busy[1],__ATOMIC_ACQUIRE))return NF_PTP_ARGUMENT;
    }
    memset(out,0,96);
    hil_wr32(out,SY_TAG);hil_wr32(out+4,session);hil_wr32(out+8,s->build);
    hil_wr32(out+12,sizeof(SyRecord));hil_wr32(out+16,s->mode);
    if(cmd==2){
        s->loss=h->sync.loss[0]|(h->sync.loss[1]<<1);
        hil_wr32(out+20,s->loss);
        for(unsigned k=0;k<2;k++){
            uint8_t *q=out+24+36*k;
            SyLane *l=&s->lanes[k];
            if(l->used>s->bank_size)goto fail;
            uint64_t va=(uintptr_t)(s->bytes+k*s->bank_size);
            hil_wr32(q,(uint32_t)va);hil_wr32(q+4,(uint32_t)(va>>32));
            hil_wr32(q+8,l->used);hil_wr32(q+12,l->count);
            hil_wr32(q+16,l->invalid);hil_wr32(q+20,l->rejected);
            hil_wr32(q+24,l->peak_us);hil_wr32(q+28,l->full|(l->budget_stops<<1));
#ifndef V71R7_HOST_TEST
            hil_dcache_clean((s->bytes+k*s->bank_size),l->used);
#endif
            hil_wr32(q+32,hil_crc32_step(0,(s->bytes+k*s->bank_size),l->used));
        }
    }
    if(cmd==3){
        void *raw=(void *)(uintptr_t)s->raw;
        s->magic=0;hil_heap_free(raw);v=0;
#ifdef V71R7_HOST_TEST
        sy_host=NULL;
#endif
    }
    __atomic_store_n(token,v,__ATOMIC_RELEASE);
    *len=96;return NF_PTP_OK;
fail:
    __atomic_store_n(token,v,__ATOMIC_RELEASE);
    return NF_PTP_ARGUMENT;
}

__attribute__((noinline,section(".face_vault.afy1")))
void sy_face_begin(z8_commit_ctx_t *ctx,const volatile z8_faceprio_state_t *fp){
    uint64_t start=sy_now();
    if(z8_nf_is_safe_bypass()||hil_quiesced()||!sy_range(fp,sizeof(*fp))||
       !sy_range(ctx->selection_list,sizeof(z8_selection_list_t)))return;
    SyStore *s=sy_claim(0);if(!s)return;
    SyLane *l=s->lanes;
    if(!l->full && !(l->used&7) && l->used<=s->bank_size-sizeof(SyRecord)-5896-sizeof(SyFace)){
        SyRecord *r=(SyRecord *)(s->bytes+l->used);
        SyFace *x=(SyFace *)(r->payload+5896);
        x->ts=start;x->fid=ctx->frame_id;
        sy_copy(&x->selection,ctx->selection_list,sizeof(x->selection));
        sy_copy(&x->fp,fp,sizeof(x->fp));
        x->valid=(x->fid==ctx->frame_id && sy_equal(&x->selection,ctx->selection_list,2948)
              &&sy_equal(&x->fp,fp,sizeof(x->fp)))?SY_TAG:0;
        x->cost=(uint32_t)(sy_now()-start);
    }
    sy_unlock(0);
}
