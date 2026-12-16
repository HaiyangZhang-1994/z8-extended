/* SPDX-License-Identifier: GPL-3.0-only */
/* C3.11 People service. Only the playback worker owns this request. Never
 * borrow the live detector's frame, completion flag, or work buffer. */
#ifndef PB_ALBUM700_H
#define PB_ALBUM700_H
#include "z8_pbface.h"

typedef struct { int x,y,w,h; } PbFit;
typedef struct { int16_t x,y,w,h; uint16_t score,cls; } PbPeopleHit;
_Static_assert(sizeof(PbPeopleHit)==12,"700 decoded record");

static PbFit people_fit(int w,int h){
    int dw=384,dh=256;
    if(w*2>h*3)dh=(384*h+w/2)/w;
    else dw=(256*w+h/2)/h;
    return (PbFit){(384-dw)/2,(256-dh)/2,dw,dh};
}

static uint8_t people_rgb(int v){return v<0?0:v>65535?255:(uint8_t)(v>>8);}
static void people_pack(const Z8PbfImage *im,PbFit d,uint8_t *out){
    memset(out,0,384*256*3);
    for(int j=0;j<d.h;j++){
        unsigned y=(2*j+1)*im->h/(2*d.h);
        const uint8_t *row=im->y+y*im->stride,*uv=im->uv+(y>>1)*im->stride;
        for(int i=0;i<d.w;i++){
            unsigned x=(2*i+1)*im->w/(2*d.w);
            int a=(row[x]-16)*298+128,u=uv[x&~1u]-128,v=uv[x|1]-128;
            uint8_t *p=out+(d.y+j)*384+d.x+i;
            p[0]=people_rgb(a+409*v);
            p[384*256]=people_rgb(a-100*u-208*v);
            p[2*384*256]=people_rgb(a+516*u);
        }
    }
}

static int people_merge(Z8PbfBox *out,int n,Z8PbfBox b){
    for(int i=0;i<n;i++){
        int dx=2*(b.x-out[i].x)+b.w-out[i].w;
        int dy=2*(b.y-out[i].y)+b.h-out[i].h;
        int r=(out[i].w+b.w)/3;
        if(dx*dx+dy*dy<r*r)return n;
    }
    if(n<8)out[n++]=b;
    return n;
}

static int people_boxes(const Z8PbfImage *im,PbFit d,const PbPeopleHit *hits,
                        unsigned count,Z8PbfBox *out){
    int w=im->w,h=im->h,n=0;
    if(count>10 || !d.w || !d.h)return 0;
    for(unsigned i=0;i<count;i++){
        PbPeopleHit b=hits[i];
        int x=b.x-d.x,y=b.y-d.y;
        if(b.cls!=1 || !b.score || b.score>1000 || x<0 || x>=d.w || y<0 || y>=d.h ||
           b.w<8 || b.h<8 || b.w>d.w || b.h>d.h)continue;
        int bw=b.w*w/d.w,bh=b.h*h/d.h;
        int side=bw>bh?bw:bh;
        if(side<20)continue;
        if(side>w)side=w;
        if(side>h)side=h;
        x=x*w/d.w-side/2;y=y*h/d.h-side/2;
        if(x<0)x=0;
        if(y<0)y=0;
        if(x>w-side)x=w-side;
        if(y>h-side)y=h-side;
        n=people_merge(out,n,(Z8PbfBox){x,y,side,side});
    }
    return n;
}

static void people_params(uint8_t *p,unsigned index){
    /* Match the native parameter layout. RGB follows the private scratch. */
    memset(p,0,0xa8);
    uint32_t *v=(uint32_t *)p;
    v[0]=3; v[4]=384; v[5]=256; v[6]=3; v[7]=index;
    *(uintptr_t *)(p+8)=(uintptr_t)(p+0x762c0);
    static const uint32_t regions[]={0xc0,0x50c0,0x650c0,0x660c0,0x661c0,0x662c0,0x762c0};
    for(unsigned i=0;i<6;i++){
        *(uintptr_t *)(p+0x48+16*i)=(uintptr_t)(p+regions[i]);
        v[20+4*i]=regions[i+1]-regions[i];
    }
}

#ifndef PB700_HOST
static void people_done(unsigned status,PbPeopleJob *j){
    PBF_SET(j->done,status?2u:1u);
}
static void people_free(PbPeopleJob *j){
    FN(0x40c9a5a0,void(*)(void*))(j->work);
    j->work=0;
}
/* Reap only after the service callback. A timeout retains all DMA storage
 * and blocks a second submission until the late completion is drained. */
static int people_reap(PbPeopleJob *j){
    if(!PBF_GET(j->done))return 0;
    void *q=FN(0x40c99e98,void*(*)(void*))(j->param);
    if(!q || q!=j->request)return 0;
    FN(0x40c99d7c,void(*)(void*))(q);
    return 1;
}
static __attribute__((noinline)) int people_run(PbPeopleJob *j,const Z8PbfImage *im,Z8PbfBox *out){
    if(!im->y || !im->uv || im->w<48 || im->h<48 || im->w>640 || im->h>640 ||
       im->stride<im->w || im->stride>640 || im->stride*im->h>307200u ||
       ((im->w|im->h|im->stride)&1u))return 0;
    if(j->work || !FN(0x40c9a05c,int(*)(void))() ||
       !FN(0x40c9a074,int(*)(int,int))(2,700))return 0;
    unsigned index=FN(0x40c9b434,unsigned(*)(unsigned,unsigned))(700,0);
    if(index!=0)return 0;
    j->work=FN(0x40c9a38c,void*(*)(unsigned,unsigned))(0xbe2c0,1);
    if(!j->work)return 0;
    uint8_t *p=j->param=*(uint8_t **)((uint8_t *)j->work+0x18);
    if(!p){people_free(j);return 0;}
    PbFit fit=people_fit(im->w,im->h);
    people_params(p,index);
    people_pack(im,fit,p+0x762c0);
    memset(p+0x660c0,0,0x100);
    FN(0x40d2b9c8,void(*)(void*,unsigned))(p,0x762c0);
    FN(0x40d2b9c8,void(*)(void*,unsigned))(p+0x762c0,0x48000);
    if(!FN(0x40c9a05c,int(*)(void))()){people_free(j);return 0;}
    uint8_t *q=j->request=FN(0x40c99d2c,void*(*)(void))();
    if(!q){people_free(j);return 0;}
    PBF_SET(j->done,0u);
    *(uint32_t *)(q+0x18)=700;
    *(uint8_t **)(q+0x20)=p;
    *(uint32_t *)(q+0x28)=0xa8;
    *(uintptr_t *)(q+0x30)=(uintptr_t)people_done;
    *(PbPeopleJob **)(q+0x38)=j;
    FN(0x40c99dd0,void(*)(void*))(q);
    for(int i=0;i<60 && !PBF_GET(j->done);i++)yield();
    if(!people_reap(j))return 0;
    FN(0x40d2b8b8,void(*)(void*,unsigned))(p,0xa8);
    FN(0x40d2b8b8,void(*)(void*,unsigned))(p+0x660c0,0x100);
    int n=PBF_GET(j->done)==1?people_boxes(im,fit,(const PbPeopleHit *)(p+0x660c0),
                                            *(uint32_t *)(p+0x40),out):0;
    people_free(j);
    return n;
}
#endif
#endif
