/* SPDX-License-Identifier: GPL-3.0-only
 * Native Z8 HIF and HLG NEF store HEVC screen nails. Use the independent
 * 4:2:2 JPEG thumbnail without taking ownership of the movie decoder.
 * All offsets are relative to the open file, never a guessed sibling.
 */
#if defined(__aarch64__) && !defined(PFR_TEST)
#define PFR_HLG __attribute__((section(".hil_ctrl.pfr"),noinline,minsize))
#else
#define PFR_HLG
#endif

static inline uint32_t pfr_be32(const uint8_t *p){
    return (pfr_be(p)<<16)|pfr_be(p+2);
}

/* Z8 heix profile: meta immediately follows ftyp, iinf v0, infe v2,
 * iloc v1, one absolute 32-bit extent per JPEG/Exif item. */
static PFR_HLG int pfr_hif(PfrFile *f,uint32_t *orientation){
    uint8_t *b=f->buf;
    if(!pfr_get(f,0,4096)||memcmp(b+4,"ftypheix",8))return 0;
    uint32_t m=pfr_be32(b);
    if(m<16||m>4084||memcmp(b+m+4,"meta",4)||b[m+8])return 0;
    uint32_t size=pfr_be32(b+m);
    if(size<12||size>4096-m)return 0;
    uint32_t end=m+size,loc=0,exif=0,jpeg=0;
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
                if(!memcmp(b+at+16,"jpeg",4)){if(jpeg)return 0;jpeg=id;}
                if(!memcmp(b+at+16,"Exif",4)){if(exif)return 0;exif=id;}
                at+=n;
            }
        }else if(!memcmp(b+pos+4,"iloc",4)){
            if(loc||len<16||b[pos+8]!=1||pfr_be(b+pos+12)!=0x4400||
               len!=16u+16u*pfr_be(b+pos+14))return 0;
            loc=pos+16;
        }
        pos+=len;
    }
    if(!loc||!exif||!jpeg||exif==jpeg)return 0;
    uint32_t off=0,n=0,tiff=0;
    for(unsigned count=pfr_be(b+loc-2);count;--count,loc+=16){
        uint32_t id=pfr_be(b+loc);
        if(id!=jpeg&&id!=exif)continue;
        uint32_t p=pfr_be32(b+loc+8),sz=pfr_be32(b+loc+12);
        if(pfr_be32(b+loc+2)||pfr_be(b+loc+6)!=1||p<end||p>f->size||sz>f->size-p)return 0;
        if(id==jpeg){if(off)return 0;off=p;n=sz;}
        else {if(tiff||sz<2048)return 0;tiff=p;}
    }
    if(!off||!tiff||!pfr_get(f,tiff,2048)||pfr_be32(b)!=6||
       memcmp(b+4,"Exif\0\0",6)||!pfr_tiff(b+10))return 0;
    *orientation=pfr_tag(b+18,2030,0x112,3);
    return n<=65536&&pfr_get(f,off,n)?(int)n:0;
}

/* Only divert a NEF when the screen nail is Nikon-compressed, not JPEG.
 * Return -1 for ordinary NEF so its original two-tier reader owns decoding. */
static PFR_HLG int pfr_hlg_nef(PfrFile *f,uint32_t *orientation){
    uint8_t *b=f->buf;
    if(!pfr_get(f,0,2048)||!pfr_tiff(b))return -1;
    uint32_t list=pfr_tag(b+8,2040,0x14a,4);
    uint32_t off=pfr_tag(b+8,2040,0x201,4),n=pfr_tag(b+8,2040,0x202,4);
    *orientation=pfr_tag(b+8,2040,0x112,3);
    if(list<8||!pfr_get(f,list,24))return -1;
    uint32_t sub=pfr_le32(b+8);
    if(sub<list+24||!pfr_get(f,sub,2048)||pfr_tag(b,2048,0x103,3)!=34713)return -1;
    return off>=8&&n<=65536&&pfr_get(f,off,n)?(int)n:0;
}

/* Pixel-centred bilinear sampling in the already oriented thumbnail.
 * Use the original JPEG decoder's NV12 range and preserve chroma pairs. */
static PFR_HLG void pfr_scale_plane(uint8_t *dst,const uint8_t *src,unsigned stride,
        unsigned left,unsigned top,unsigned w,unsigned h,unsigned dw,unsigned dh,unsigned channels){
    for(unsigned y=0;y<dh;++y){
        unsigned fy=(2*y+1)*h*128/dh;
        fy=fy>128?fy-128:0;
        unsigned iy=fy>>8;
        const uint8_t *a=src+(top+iy)*stride+left*channels;
        const uint8_t *b=iy+1<h?a+stride:a;
        fy&=255;
        for(unsigned x=0;x<dw;++x){
            unsigned fx=(2*x+1)*w*128/dw;
            fx=fx>128?fx-128:0;
            unsigned ix=fx>>8;
            unsigned i=ix*channels,j=ix+1<w?i+channels:i;
            fx&=255;
            for(unsigned c=0;c<channels;++c){
                unsigned u=a[i+c]*(256-fx)+a[j+c]*fx;
                unsigned v=b[i+c]*(256-fx)+b[j+c]*fx;
                *dst++=(uint8_t)((u*(256-fy)+v*fy+32768)>>16);
            }
        }
    }
}

static PFR_HLG int pfr_hlg_preview(pfr_LpJpeg *j,PfrFile *f,int type,uint8_t *dst,
        uint32_t cap,Z8PbfImage *view,uint8_t *tier,uint8_t *orient){
    uint32_t o=0;
    int n=type==3?pfr_hif(f,&o):pfr_hlg_nef(f,&o);
    if(n<=0)return n;
    if(o!=1&&o!=3&&o!=6&&o!=8)return 0;
    Z8PbfImage src;
    /* Tail of the existing 384 KiB buffer, disjoint from the <=64 KiB JPEG. */
    uint8_t *tmp=f->buf+PFR_MAX-28800;
    f->stream_mode=PFR_STREAM_THUMB;
    f->main=0;
    if(!pfr_decode(j,f,(uint32_t)n,tmp,28800,&src,o))return 0;
    /* Z8 FX thumbnails have seven rows of letterboxing at each end. */
    unsigned x=o>=6?7:0,y=o>=6?0:7,w=o>=6?106:160,h=o>=6?160:106;
    unsigned dw=w*4,dh=h*4;
    if(f->center_50){
        x+=(w-54)/2;y+=(h-54)/2;w=h=54;
        dw=dh=270;
    }else if(f->vw){
        if(f->vw!=dw||f->vh!=dh||f->rect.w<8)return 0;
        x+=(unsigned)f->rect.x/4;y+=(unsigned)f->rect.y/4;
        w=h=(unsigned)f->rect.w/4;
        if(w<16)return 0; /* Do not magnify a few pixels into a face. */
        dw=dh=256;
    }
    if(w<2||h<2||x+w>src.w||y+h>src.h||cap<dw*dh*3/2||pfr_stop(f))return 0;
    pfr_scale_plane(dst,src.y,src.stride,x,y,w,h,dw,dh,1);
    pfr_scale_plane(dst+dw*dh,src.uv,src.stride,x/2,y/2,w/2,h/2,dw/2,dh/2,2);
    *view=(Z8PbfImage){dst,dst+dw*dh,dw,dh,dw};
    if(tier)*tier=3;
    if(orient)*orient=(uint8_t)o;
    return 1;
}
#undef PFR_HLG
