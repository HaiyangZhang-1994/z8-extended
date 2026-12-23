/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 still HEVC screen nail. Never submit a primary grid,
 * an arbitrary file header or a JPEG thumbnail to the still decoder. */
#if defined(__aarch64__) && !defined(PFR_TEST)
#define PFR_HLG     __attribute__((section(".hil_ctrl.pfr"),noinline,minsize))
#define PFR_HLG_C24 __attribute__((section(".face_ux_p0"),noinline,minsize))
#else
#define PFR_HLG
#define PFR_HLG_C24
#endif

typedef struct {
    uint32_t off,bytes,orient;
    uint8_t headers[78]; /* Annex B VPS/SPS/PPS for the 1620 x 1080 item */
} PfrNail;

static inline uint32_t pfr_be32(const uint8_t *p){
    return (pfr_be(p)<<16)|pfr_be(p+2);
}

/* Match the Nikon screen nail property pair, distinct from the 320-wide
 * thumbnail and primary tiles. Each array carries a single parameter set. */
static PFR_HLG int pfr_hvcc(const uint8_t *b,uint32_t size,PfrNail *s){
    if(size<16||memcmp(b+8,"ipco",4))return 0;
    uint32_t end=pfr_be32(b+4);
    if(end<8||end>size-4)return 0;
    end+=4;
    for(uint32_t i=12;i+8<=end;){
        uint32_t n=pfr_be32(b+i);
        if(n<8||n>end-i)return 0;
        if(n==112&&end-i>=132&&!memcmp(b+i+4,"hvcC",4)&&
           pfr_be32(b+i+112)==20&&!memcmp(b+i+116,"ispe",4)&&
           pfr_be32(b+i+124)==1620&&pfr_be32(b+i+128)==1080){
            if(b[i+8]!=1||(b[i+29]&3)!=3||b[i+30]!=3)return 0;
            unsigned src=i+31,dst=0;
            for(unsigned k=0;k<3;k++){
                unsigned len=k==0?22:k==1?36:8;
                if((b[src]&63)!=32+k||pfr_be(b+src+1)!=1||pfr_be(b+src+3)!=len)return 0;
                s->headers[dst+3]=1;
                memcpy(s->headers+dst+4,b+src+5,len);
                dst+=len+4;src+=len+5;
            }
            return 1;
        }
        i+=n;
    }
    return 0;
}

/* heix, meta v0, iinf v0, infe v2, iloc v1. Reject non-file extents. */
static PFR_HLG int pfr_hif(PfrFile *f,PfrNail *s){
    uint8_t *b=f->buf;
    if(!pfr_get(f,0,4096)||memcmp(b+4,"ftypheix",8))return 0;
    uint32_t m=pfr_be32(b);
    if(m<16||m>4084||memcmp(b+m+4,"meta",4)||b[m+8])return 0;
    uint32_t size=pfr_be32(b+m);
    if(size<12||size>4096-m)return 0;
    uint32_t end=m+size,loc=0,exif=0,hd=0,config=0;
    for(uint32_t pos=m+12;pos<end;){
        if(end-pos<8)return 0;
        uint32_t len=pfr_be32(b+pos);
        if(len<8||len>end-pos)return 0;
        if(!memcmp(b+pos+4,"iinf",4)){
            if(len<14||b[pos+8])return 0;
            uint32_t at=pos+14;
            for(unsigned count=pfr_be(b+pos+12);count;--count){
                if(pos+len-at<20)return 0;
                uint32_t n=pfr_be32(b+at);
                if(n<20||n>pos+len-at||memcmp(b+at+4,"infe",4)||b[at+8]!=2)return 0;
                uint32_t id=pfr_be(b+at+12);
                if(id==0x2001&&!memcmp(b+at+16,"hvc1",4)){if(hd)return 0;hd=id;}
                if(!memcmp(b+at+16,"Exif",4)){if(exif)return 0;exif=id;}
                at+=n;
            }
        }else if(!memcmp(b+pos+4,"iloc",4)){
            if(loc||len<16||b[pos+8]!=1||pfr_be(b+pos+12)!=0x4400||
               len!=16u+16u*pfr_be(b+pos+14))return 0;
            loc=pos+16;
        }else if(!memcmp(b+pos+4,"iprp",4)){
            if(config||!pfr_hvcc(b+pos+4,len-4,s))return 0;
            config=1;
        }
        pos+=len;
    }
    if(!config||!loc||!exif||!hd||exif==hd)return 0;
    uint32_t tiff=0;
    for(unsigned count=pfr_be(b+loc-2);count;--count,loc+=16){
        uint32_t id=pfr_be(b+loc);
        if(id!=hd&&id!=exif)continue;
        uint32_t p=pfr_be32(b+loc+8),sz=pfr_be32(b+loc+12);
        if(pfr_be32(b+loc+2)||pfr_be(b+loc+6)!=1||p<end||p>f->size||sz>f->size-p)return 0;
        if(id==hd){if(s->off)return 0;s->off=p;s->bytes=sz;}
        else {if(tiff||sz<2048)return 0;tiff=p;}
    }
    if(!s->off||!tiff||!pfr_get(f,tiff,2048)||pfr_be32(b)!=6||
       memcmp(b+4,"Exif\0\0",6)||!pfr_tiff(b+10))return 0;
    s->orient=pfr_tag(b+18,2030,0x112,3);
    return 1;
}

static PFR_HLG int pfr_hlg_nef(PfrFile *f,PfrNail *s){
    uint8_t *b=f->buf;
    if(!pfr_get(f,0,2048)||!pfr_tiff(b))return -1;
    uint32_t list=pfr_tag(b+8,2040,0x14a,4);
    s->orient=pfr_tag(b+8,2040,0x112,3);
    if(list<8||!pfr_get(f,list,24))return -1;
    uint32_t sub=pfr_le32(b+8);
    if(sub<list+24||!pfr_get(f,sub,2048)||pfr_tag(b,2048,0x103,3)!=34713)return -1;
    if(pfr_tag(b,2048,0x100,4)!=1620||pfr_tag(b,2048,0x101,4)!=1080)return 0;
    s->off=pfr_tag(b,2048,0x111,4);
    s->bytes=pfr_tag(b,2048,0x117,4);
    return s->off>sub&&s->off<f->size&&s->bytes<=f->size-s->off;
}

enum { PFR_STRIDE=2176, PFR_PLANE=PFR_STRIDE*1088, PFR_OUTPUT=PFR_PLANE*3/2 };
typedef struct {
    uint32_t format,packing;
    uint16_t stride,uv_stride,padded_w,padded_h,w,h,x,y;
    uint64_t luma,chroma;
} PfrSurface;
typedef struct { uint64_t data; uint32_t size,pad; } PfrStream;
typedef struct {
    uint32_t timeout,priority;
    uint64_t reserved[9];
    PfrStream *stream;
    uint64_t options;
    PfrSurface *surface;
    uint32_t status,pad;
} PfrDecode;
_Static_assert(sizeof(PfrSurface)==40 && offsetof(PfrDecode,stream)==0x50 &&
               offsetof(PfrDecode,surface)==0x60 && sizeof(PfrDecode)==112,"HEVC ABI");

#ifdef PFR_TEST
extern int pfr_test_hevc(PfrDecode *);
#else
static PFR_HLG void pfr_dma_sync(uint8_t *p,uint32_t bytes,int after){
    /* The caller owns every cache line of both aligned allocations. */
    for(uint32_t i=0;i<bytes;i+=64){
        if(after)__asm__ volatile("dc ivac, %0"::"r"(p+i):"memory");
        else __asm__ volatile("dc civac, %0"::"r"(p+i):"memory");
    }
    __asm__ volatile("dsb sy":::"memory");
}

/* Temporary Class 0x24 media-pool allocator for the ~3.9 MiB HEVC decode buffer.
 * General heap Pool 0 (10 MiB) has < 3 MiB contiguous free during active UI/PB,
 * so Pool 0 allocation OOMs in ~1 ms on real hardware. Reserve >= 32 MiB headroom
 * and clean the cached 0xC... alias before releasing back to Class 0x24. */
static PFR_HLG_C24 int pfr_c24_pool_ok(void){
    const uintptr_t st=UINT64_C(0xa02f3e2c0)+0x24u*UINT64_C(0x5ec8);
    return *(const volatile uint32_t *)(uintptr_t)UINT64_C(0xa03f31a68)==0u &&
           *(const volatile uint8_t  *)(uintptr_t)UINT64_C(0xa03f31b4c)==0u &&
           (*(const volatile uint8_t *)(uintptr_t)UINT64_C(0xa03f31d08)&1u)==0u &&
           *(const volatile uint64_t *)(uintptr_t)UINT64_C(0xa03f317e0)!=0u &&
           *(const volatile uint8_t  *)(st+0x5ec0u)==0u;
}

static PFR_HLG_C24 uint8_t *pfr_c24_alloc(uint32_t bytes,void **out_handle){
    if(out_handle)*out_handle=(void *)0;
    if(!bytes || (bytes&63u) || !pfr_c24_pool_ok())return (uint8_t *)0;
    const uintptr_t st=UINT64_C(0xa02f3e2c0)+0x24u*UINT64_C(0x5ec8);
    void *mtx=(void *)(uintptr_t)UINT64_C(0xa03f31648);
    if(!PFR_ROM(0x40d2c674,int(*)(void *))(mtx))return (uint8_t *)0;
    void *h=(void *)0;
    uint64_t dma=0u;
    int valid=0;
    if(pfr_c24_pool_ok() &&
       *(const volatile uint8_t  *)(uintptr_t)UINT64_C(0xa02f3e2b8)==0u &&
       *(const volatile uint32_t *)(st+0x5e3cu)!=0u){
        uint64_t owner=*(const volatile uint64_t *)(uintptr_t)UINT64_C(0xa03f317e0);
        uint32_t cap  =*(const volatile uint32_t *)(st+8u);
        uint64_t pol  =*(const volatile uint64_t *)(uintptr_t)UINT64_C(0xa03f316b8);
        uint64_t need =(uint64_t)bytes+(UINT64_C(32)<<20);
        if(owner==*(const volatile uint64_t *)st &&
           owner>=UINT64_C(0x840000000) && owner<UINT64_C(0x8fff47400) &&
           cap>0u && (uint64_t)cap<=UINT64_C(0x8fff47400)-owner && need<=cap &&
           pol>=UINT64_C(0xa00000000) && pol<=UINT64_C(0xa40000000)-0x94u &&
           *(const volatile uint8_t *)(uintptr_t)(pol+0x90u)==1u &&
           *(const volatile uint8_t *)(uintptr_t)(pol+0x92u)==0u &&
           *(const volatile uint8_t *)(uintptr_t)(pol+0x93u)==0u &&
           PFR_ROM(0x40cdad30,uint32_t(*)(uint32_t,uint32_t))(0x24u,(uint32_t)need)>=1u){
            h=PFR_ROM(0x41047478,void*(*)(uint32_t,uint32_t,uint32_t))(0x4653u,0x24u,bytes);
            uintptr_t ha=(uintptr_t)h;
            if(h && !(ha&7u) && ha>=UINT64_C(0xa00000000) && ha<=UINT64_C(0xa40000000)-0x20u &&
               *(const volatile uint32_t *)(ha+0x10u)==0x24u){
                uintptr_t res=(uintptr_t)(*(const volatile uint64_t *)(ha+8u));
                if(!(res&7u) && res>=UINT64_C(0xa00000000) && res<=UINT64_C(0xa40000000)-0x10u){
                    dma=*(const volatile uint64_t *)res;
                    uint32_t actual=*(const volatile uint32_t *)(res+8u);
                    if(actual>=bytes && !(dma&63u) &&
                       dma>=owner && dma-owner<=cap && actual<=cap-(dma-owner))
                        valid=1;
                }
            }
        }
    }
    (void)PFR_ROM(0x40d2c660,int(*)(void *))(mtx);
    if(valid && pfr_c24_pool_ok() &&
       dma>=UINT64_C(0x840000000) && dma<=UINT64_C(0x8fff47400)-bytes){
        uintptr_t cpu=PFR_ROM(0x41186718,uintptr_t(*)(uintptr_t))(dma);
        if((cpu==dma || cpu-dma==UINT64_C(0x400000000)) && !(cpu&63u)){
            if(out_handle)*out_handle=h;
            return (uint8_t *)cpu;
        }
    }
    if(h)PFR_ROM(0x4104d600,void(*)(void *))(h);
    return (uint8_t *)0;
}

static PFR_HLG_C24 void pfr_c24_free(void *h,uint8_t *cpu,uint32_t bytes){
    if(cpu && bytes)pfr_dma_sync(cpu,bytes,0);
    if(h)PFR_ROM(0x4104d600,void(*)(void *))(h);
}
#endif

static PFR_HLG int pfr_native_hevc(uint8_t *mem,uint32_t ring,uint32_t bytes){
    uintptr_t dma=(uintptr_t)mem;
#ifndef PFR_TEST
    if(dma>=UINT64_C(0xc00000000))dma-=UINT64_C(0x400000000);
    if(dma<UINT64_C(0x800000000)||dma>UINT64_C(0xa40000000)-ring-PFR_OUTPUT)return 0;
#endif
    /* Same synchronous, mutex-protected service as playback 0x407c3498,
     * with private request storage instead of the playback global. */
    PfrStream stream={dma,bytes,0};
    PfrSurface surface={.format=2,.packing=1,.w=1620,.h=1080,.luma=dma+ring};
    PfrDecode req={.timeout=1000,.priority=20,.stream=&stream,.surface=&surface};
#ifdef PFR_TEST
    int rc=pfr_test_hevc(&req);
#else
    pfr_dma_sync(mem,ring+PFR_OUTPUT,0);
    int rc=PFR_ROM(0x40c972c8,int(*)(PfrDecode *))(&req);
    pfr_dma_sync(mem+ring,PFR_OUTPUT,1);
#endif
    return !rc&&!req.status&&surface.format==2&&surface.packing==1&&
        surface.stride==PFR_STRIDE&&surface.uv_stride==PFR_STRIDE&&
        surface.w==1620&&surface.h==1080&&!surface.x&&!surface.y&&
        surface.luma==dma+ring&&surface.chroma==dma+ring+PFR_PLANE;
}

static inline unsigned pfr_sample10(const uint8_t *p,unsigned x){
    uint32_t group;
    memcpy(&group,p+(x/3)*4,4);
    return (group>>(10*(x%3)))&1023;
}

/* Work directly on the packed 10-bit 4:2:0 surface. Emit limited-range NV12
 * using the same upright coordinates as the JPEG screen nail. */
static PFR_HLG int pfr_nail_crop(PfrFile *f,const uint8_t *src,uint32_t o,
                                  uint8_t *dst,uint32_t cap,Z8PbfImage *view){
    unsigned x=0,y=0,w=1620,h=1080,step=3;
    if(f->center_50){x=540;y=270;w=h=540;step=1;}
    else if(f->vw){
        if(f->vw!=(o>=6?360u:540u)||f->vh!=(o>=6?540u:360u))return 0;
        x=f->rect.x;y=f->rect.y;w=f->rect.w;
        if(w<8||w>360||x>f->vw-w||y>f->vh-w)return 0;
        if(o==3||o==6)x=f->vw-x-w;
        if(o==3||o==8)y=f->vh-y-w;
        if(o>=6){unsigned t=x;x=y;y=t;}
        x=(x*3)&~1u;y=(y*3)&~1u;w=h=w*3;step=(w+479)/480;
    }
    w=(w/step)&~1u;h=(h/step)&~1u;
    unsigned ow=o>=6?h:w,oh=o>=6?w:h;
    if(cap<w*h*3/2)return 0;
    for(unsigned v=0;v<h;v++){
        if(!(v&63)&&pfr_stop(f))return 0;
        unsigned sy=y+v*step;
        const uint8_t *row=src+sy*PFR_STRIDE,*uv=src+PFR_PLANE+(sy/2)*PFR_STRIDE;
        for(unsigned u=0;u<w;u++){
            unsigned sx=x+u*step;
            unsigned ox=o==6?h-1-v:o==8?v:o==3?w-1-u:u;
            unsigned oy=o==6?u:o==8?w-1-u:o==3?h-1-v:v;
            dst[oy*ow+ox]=(uint8_t)(16+(219*pfr_sample10(row,sx)+511)/1023);
            if(!((u|v)&1)){
                uint8_t *d=dst+w*h+(oy/2)*ow+(ox&~1u);
                for(unsigned c=0;c<2;c++)d[c]=(uint8_t)(16+(224*pfr_sample10(uv,sx+c)+511)/1023);
            }
        }
    }
    *view=(Z8PbfImage){dst,dst+w*h,ow,oh,ow};
    return 1;
}

static PFR_HLG_C24 int pfr_hlg_preview(PfrFile *f,int type,uint8_t *dst,uint32_t cap,
        Z8PbfImage *view,uint8_t *tier,uint8_t *orient){
    PfrNail s={0};
    int found=type==3?pfr_hif(f,&s):pfr_hlg_nef(f,&s);
    if(found<=0)return found;
    if(s.orient!=1&&s.orient!=3&&s.orient!=6&&s.orient!=8)return 0;
    if(s.bytes<128||s.bytes>2097152-4096-78||pfr_stop(f))return 0;
    unsigned prefix=type==3?sizeof(s.headers):0,bytes=prefix+s.bytes;
    /* 0x40c97798 rounds the supplied length plus 4096 up to a power of two. */
    unsigned ring=4096;
    while(ring<bytes+4096)ring*=2;
    void *raw=(void *)0;
    void *c24=(void *)0;
    uint8_t *mem=(uint8_t *)0;
#ifndef PFR_TEST
    mem=pfr_c24_alloc(ring+PFR_OUTPUT,&c24);
#endif
    if(!mem){
        raw=pfr_alloc(ring+PFR_OUTPUT+63,0);
        if(!raw)return 0;
        mem=(uint8_t *)(((uintptr_t)raw+63)&~(uintptr_t)63);
    }
    int ok=0;
    if(prefix)memcpy(mem,s.headers,prefix);
    for(unsigned at=0;at<s.bytes;){
        unsigned len=s.bytes-at;
        if(len>PFR_MAX)len=PFR_MAX;
        if(!pfr_get(f,s.off+at,len))goto done;
        memcpy(mem+prefix+at,f->buf,len);
        at+=len;
    }
    if(prefix){
        if(pfr_be32(mem+prefix)!=s.bytes-4)goto done;
        mem[prefix]=mem[prefix+1]=mem[prefix+2]=0;mem[prefix+3]=1;
    }
    /* Pin the tested Nikon 1620x1080 HLG and SDR parameter sets before
     * DMA. A larger coded picture must never reach this fixed-size surface. */
    static const uint8_t profile[78]={
        0,0,0,1,0x40,1,0x0c,1,0xff,0xff,2,0x20,0,0,3,0,0xb0,0x10,0,0,3,0,0,0x78,0x70,0x24,
        0,0,0,1,0x42,1,1,2,0x20,0,0,3,0,0xb0,0x10,0,0,3,0,0,0x78,0xa0,3,0x30,0x80,0x11,
        7,0x3c,0xad,0xde,0xec,0x84,0x83,0xd8,0x9b,0x84,0x89,4,0x80,0x40,
        0,0,0,1,0x44,1,0xc0,0x10,0x91,0x81,0xd8,0xc8
    };
    uint32_t vui=pfr_be32(mem+61);
    if(memcmp(mem,profile,61)||memcmp(mem+65,profile+65,13)||
       (vui!=0x84890480u&&vui!=0x80868300u)||
       pfr_be32(mem+78)!=1||pfr_be(mem+82)!=0x2601)goto done;
    for(unsigned k=84;k+2<bytes;k++)
        if(!mem[k]&&!mem[k+1]&&mem[k+2]==1)goto done;
    /* The hardware consumes a power-of-two input ring. Clear the tail and
     * output padding so a short hardware write cannot expose recycled data. */
    memset(mem+bytes,0,ring+PFR_OUTPUT-bytes);
    if(!pfr_stop(f)&&pfr_native_hevc(mem,ring,bytes)&&!pfr_stop(f))
        ok=pfr_nail_crop(f,mem+ring,s.orient,dst,cap,view);
    if(ok){
        if(tier)*tier=3;
        if(orient)*orient=(uint8_t)s.orient;
    }
done:
#ifndef PFR_TEST
    if(c24)pfr_c24_free(c24,mem,ring+PFR_OUTPUT);
    else
#endif
    if(raw)pfr_free(raw);
    return ok;
}
#undef PFR_HLG
#undef PFR_HLG_C24
