/* SPDX-License-Identifier: GPL-3.0-only
 * Scalar outline rasterizer. The builder verifies each HIF record against
 * the exact stock image and optional supplemental font before linking.
 * No heap, GUI calls, shared cache or floating point on the drawing thread.
 */
#ifdef Z8_FACE_HIF
#include "face_hif.h"
#if defined(__ELF__) && defined(__aarch64__)
#define FACE_DRAW __attribute__((section(".face_ux_font.draw"),noinline,minsize))
#endif
#endif
#ifndef FACE_DRAW
#define FACE_DRAW
#endif

typedef struct { int16_t area[32][32]; } FaceMask;
#ifdef Z8_FACE_HIF
typedef struct { int x,y; } FacePoint;
static FacePoint face_mid(FacePoint a, FacePoint b) {
    return (FacePoint){(a.x+b.x)/2,(a.y+b.y)/2};
}

/* Signed scanline differences. Four vertical samples per pixel with
 * fractional horizontal coverage. Horizontal edges do not contribute. */
static FACE_DRAW void face_edge(FaceMask *m, FacePoint a, FacePoint b) {
    int sign=1;
    if(a.y>b.y) { FacePoint t=a; a=b; b=t; sign=-1; }
    int dy=b.y-a.y;
    if(!dy) return;
    for(int y=((a.y+1)&~3)+2;y<b.y;y+=4) {
        if((unsigned)y>=512) continue;
        int x=a.x+(b.x-a.x)*(y-a.y)/dy;
        if(x<0) x=0;
        if(x>=512) continue;
        int16_t *row=m->area[y>>4];
        row[x>>4]+=sign*(16-(x&15));
        if(x<496) row[(x>>4)+1]+=sign*(x&15);
    }
}

static int face_delta(const uint8_t **p,int small) {
    int v=*(*p)++;
    return small ? (int8_t)v : (int16_t)(v+(*(*p)++ << 8));
}

static FACE_DRAW void face_trace(FaceMask *m,const uint8_t *data,unsigned count,int size) {
    unsigned n=data[0],start=0,kind=0,left=0;
    const uint8_t *ends=data+2,*on=ends+count-1,*runs=on+(n+7)/8;
    const uint8_t *p=runs+2+runs[0]+256*runs[1];
    runs+=2;
    int x=0,y=0;
    for(unsigned c=0;c<count;c++) {
        unsigned end=c+1<count ? ends[c]+1u : n;
        FacePoint first={0,0},last=first,ctrl=first;
        int pending=0;
        for(unsigned i=start;i<=end;i++) {
            FacePoint q=first;
            int curve=0;
            if(i<end) {
                if(!left) { kind=*runs++; left=(kind&63)+1; }
                --left;
                x+=face_delta(&p,kind&128);
                y+=face_delta(&p,kind&64);
                q.x=(x*size+64)/128;
                q.y=((1680-y)*size+64)/128;
                curve=!(on[i>>3]&(1u<<(i&7)));
            }
            if(i==start) { first=last=q; continue; }
            FacePoint dest=curve ? face_mid(ctrl,q) : q;
            if(pending) {
                FacePoint a=last;
                for(int k=1;k<=4;k++) {
                    int u=4-k;
                    FacePoint b={(last.x*u*u+2*ctrl.x*u*k+dest.x*k*k)/16,
                                 (last.y*u*u+2*ctrl.y*u*k+dest.y*k*k)/16};
                    face_edge(m,a,b);
                    a=b;
                }
                last=dest;
            } else if(!curve) {
                face_edge(m,last,q);
                last=q;
            }
            pending=curve;
            ctrl=q;
        }
        start=end;
    }
}
#endif

static FACE_DRAW void face_glyph(FaceMask *m,const Z8EnrollGlyph20 *g,int size) {
    memset(m,0,sizeof(*m));
#ifdef Z8_FACE_HIF
    unsigned idx=(unsigned)(g-k_z8_enroll_font20_table);
    unsigned count=face_index[idx].count;
    if(count) {
        face_trace(m,FACE_RECORD(face_index[idx].at),count,size);
        for(int y=0;y<size;y++) {
            int sum=0;
            for(int x=0;x<size;x++) {
                sum+=m->area[y][x];
                int a=sum<0?-sum:sum;
                m->area[y][x]=a>=64 ? 255 : (a*4+(a*(64-a))/32);
            }
        }
        return;
    }
#endif
    if(!g->bw || !g->bh) return;
    if(g->codepoint==0x2713u) {
        /* Procedural clean-room checkmark (no third-party glyph data). */
        int x0=(size*2)/10, y0=(size*55)/100;
        int x1=(size*42)/100, y1=(size*78)/100;
        int x2=(size*85)/100, y2=(size*22)/100;
        for(int t=0;t<=16;t++) {
            int px=x0+((x1-x0)*t)/16, py=y0+((y1-y0)*t)/16;
            if(px>=0 && px<size && py>=0 && py<size) m->area[py][px]=255;
            if(px>=0 && px<size && py+1<size) m->area[py+1][px]=255;
        }
        for(int t=0;t<=24;t++) {
            int px=x1+((x2-x1)*t)/24, py=y1+((y2-y1)*t)/24;
            if(px>=0 && px<size && py>=0 && py<size) m->area[py][px]=255;
            if(px>=0 && px<size && py+1<size) m->area[py+1][px]=255;
        }
        return;
    }
    /* Minimal .notdef hollow box fallback (only used in --skip-fontzh or non-HIF host builds). */
    int x0=(g->xoff*size)/20, y0=(g->yoff*size)/20;
    int x1=((g->xoff+g->bw)*size+19)/20 - 1;
    int y1=((g->yoff+g->bh)*size+19)/20 - 1;
    if(x1>=size) x1=size-1;
    if(y1>=size) y1=size-1;
    for(int y=y0;y<=y1;y++) for(int x=x0;x<=x1;x++) {
        if(x==x0 || x==x1 || y==y0 || y==y1) m->area[y][x]=255;
    }
}

static FACE_DRAW void face_text(uint8_t *rgba,uint32_t w,uint32_t h,int x,int y,int limit,
                                const char *s,int track,uint8_t r,uint8_t g,uint8_t b,
                                int size,int rotation) {
    if(!rgba || !s || size<1 || size>32) return;
    FaceMask m;
    while(*s) {
        const Z8EnrollGlyph20 *gl=font20_find(utf8_next_cp(&s));
        int step=((gl?gl->advance:10)*size+10)/20;
        if(x+step>limit) break;
        if(gl && gl->bw) {
            face_glyph(&m,gl,size);
            for(int j=0;j<size;j++) for(int i=0;i<size && x+i<limit;i++) {
                uint8_t a=(uint8_t)m.area[j][i];
                if(!a) continue;
                if(rotation>=0) hud_blend_px(rgba,rotation,x+i,y+j,r,g,b,a);
                else font20_blend_buf_px(rgba,w,h,x+i,y+j,r,g,b,a);
            }
        }
        x+=step+track<4 ? 4 : step+track;
    }
}

FACE_DRAW void z8_face_text_rgb(uint8_t *rgba,uint32_t w,uint32_t h,int x,int y,int limit,
                                const char *s,int size,uint8_t r,uint8_t g,uint8_t b) {
    face_text(rgba,w,h,x,y,limit,s,0,r,g,b,size,-1);
}

FACE_DRAW void z8_face_text(uint8_t *rgba,uint32_t w,uint32_t h,int x,int y,int limit,
                            const char *s,int size,uint8_t ink) {
    face_text(rgba,w,h,x,y,limit,s,0,ink,ink,ink,size,-1);
}

FACE_DRAW int z8_face_width(const char *s,int size) {
    int width=0;
    while(*s) {
        const Z8EnrollGlyph20 *gl=font20_find(utf8_next_cp(&s));
        width+=((gl?gl->advance:10)*size+10)/20;
    }
    return width;
}

FACE_DRAW int z8_face_icon_width(unsigned id) {
#ifdef Z8_FACE_STOCK_ICONS
    if(id < (unsigned)(sizeof(face_icon_meta)/sizeof(*face_icon_meta))) {
        return (int)face_icon_meta[id].w;
    }
#else
    (void)id;
#endif
    return 0;
}

FACE_DRAW int z8_face_icon(uint8_t *rgba,uint32_t w,uint32_t h,int x,int y,unsigned id,
                           uint8_t r,uint8_t g,uint8_t b) {
#ifdef Z8_FACE_STOCK_ICONS
    if(!rgba || id >= (unsigned)(sizeof(face_icon_meta)/sizeof(*face_icon_meta))) return 0;
    unsigned iw=face_icon_meta[id].w, ih=face_icon_meta[id].h;
    const uint8_t *p=face_icon_rle+face_icon_meta[id].off;
    unsigned total=iw*ih, pos=0;
    while(pos<total) {
        uint8_t code=*p++;
        uint8_t a=(uint8_t)((code>>4)*17u);
        unsigned run=(code&15u)+1u;
        if(a) {
            for(unsigned k=0;k<run && pos<total;++k,++pos) {
                font20_blend_buf_px(rgba,w,h,x+(int)(pos%iw),y+(int)(pos/iw),r,g,b,a);
            }
        } else {
            pos+=run;
        }
    }
    return 1;
#else
    (void)rgba; (void)w; (void)h; (void)x; (void)y; (void)id; (void)r; (void)g; (void)b;
    return 0;
#endif
}

/* Replace square corners with an antialiased arc over black or the LV scrim.
 * The straight edges and interior have already been drawn by the caller. */
FACE_DRAW void z8_face_corners(uint8_t *rgba,int w,int h,int x,int y,int bw,int bh,
                               int radius,int border,uint32_t color) {
    if(radius<=border || border<0 || radius>bw/2 || radius>bh/2) return;
    int inner=radius-border;
    for(int j=0;j<radius;j++) for(int i=0;i<radius;i++) {
        int dx=2*i+1,dy=2*j+1;
        int d=dx*dx+dy*dy;
        int outer=128+(4*radius*radius-d)*32/radius;
        int inside=128+(4*inner*inner-d)*32/inner;
        if(inside>=255) continue;
        if(outer>255) outer=255;
        if(outer<0) outer=0;
        if(inside<0) inside=0;
        for(int k=0;k<4;k++) {
            unsigned px=x+(k&1 ? bw-radius+i : radius-1-i);
            unsigned py=y+(k&2 ? bh-radius+j : radius-1-j);
            if(px>=(unsigned)w || py>=(unsigned)h) continue;
            uint8_t *q=rgba+4*(py*w+px);
            for(int c=0;c<4;c++) {
                int bg=c==3 ? (color&255) : 0;
                int fg=c==3 ? 255 : ((color>>(24-8*c))&255);
                q[c]=(q[c]*inside+fg*(outer-inside)+bg*(255-outer)+127)/255;
            }
        }
    }
}
