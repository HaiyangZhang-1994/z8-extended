#ifndef ICON32_LAYOUT_H
#define ICON32_LAYOUT_H
#include <stdint.h>

/* The screen may rotate in the native compositor. Invalidate retained draws on
 * either the raw pose or Nikon's effective UI policy changing. Neither value
 * alone supplies the rotation of this particular graphics surface. */
static inline uint32_t icon32_orientation(void) {
    uint32_t pose=*(volatile uint32_t *)(uintptr_t)UINT64_C(0xa03bc8004);
    uint32_t ui=((uint32_t (*)(void))(uintptr_t)UINT64_C(0x4038d59c))();
    return (pose&0xffu)|((ui&0xffu)<<8);
}

typedef struct { uint16_t x,y,w,h; } Icon32Rect;

/* Same normalized half-short-edge as the upright photo crop. */
static inline Icon32Rect guide_rect(uint32_t w,uint32_t h) {
    uint32_t side=((w<h?w:h)/2u)&~1u;
    return (Icon32Rect){(uint16_t)((w-side)/2u),(uint16_t)((h-side)/2u),(uint16_t)side,(uint16_t)side};
}
static inline void guide_pixels(uint8_t *pixels,uint32_t ready){
    for(unsigned y=0u;y<64u;y++)for(unsigned x=0u;x<64u;x++){
        unsigned ix=x<32u?x:63u-x,iy=y<32u?y:63u-y;
        unsigned edge=ix<iy?ix:iy;
        uint8_t *p=pixels+4u*(64u*y+x);
        p[0]=(uint8_t)(edge==0u?(ready?40u:255u):0u);
        p[1]=(uint8_t)(edge==0u?255u:0u);
        p[2]=(uint8_t)(edge==0u?(ready?110u:255u):0u);
        p[3]=(uint8_t)(edge==0u?255u:edge==1u?92u:0u);
    }
}

/* Anchor fractions refer to the old scene. Destination extents are backing
 * pixels. The image renderer uses the same viewport for scene and target,
 * so both edges land on integers even on letterboxed/transposed outputs. */
static inline Icon32Rect icon32_rect(uint32_t vw,uint32_t vh,uint32_t sw,uint32_t sh,
                                     uint32_t x,uint32_t y,uint32_t w,uint32_t h) {
    if(!vw||!vh)return (Icon32Rect){0};
    if(w>vw||h>vh) {
        if(vw*h<=vh*w){h=h*vw/w;w=vw;}
        else{w=w*vh/h;h=vh;}
        if(!w)w=1u;
        if(!h)h=1u;
    }
    x=x*vw/sw;y=y*vh/sh;
    if(x>vw-w)x=vw-w;
    if(y>vh-h)y=vh-h;
    return (Icon32Rect){(uint16_t)x,(uint16_t)y,(uint16_t)w,(uint16_t)h};
}

/* Landscape video, 720 x 480 reference. Leave the native left column
 * through x=68 and the clock starting at x=180 clear. Keep the 5:2
 * badge centred on row 120 and avoid upscaling the 110 x 44 source. */
static inline Icon32Rect icon32_sq_landscape(uint32_t vw,uint32_t vh) {
    uint32_t units=vw*19u/720u;
    if(units>22u)units=22u;
    if(!units)units=1u;
    return icon32_rect(vw,vh,720u,480u,76u,101u,5u*units,2u*units);
}

/* With the default SVG viewBox the visible badge (circle AND wordmark)
 * is centred at x=49 in the 112-unit artwork. The native reference's A and
 * VIEW+camera rows have ink-box centres 44 and 54 on a 1024-wide viewport.
 * An explicit left anchor retains the previous --shoot-x behaviour. */
static inline Icon32Rect icon32_shoot_rect(uint32_t vw,uint32_t vh,
                                          uint32_t x,uint32_t y,uint32_t w,uint32_t h,
                                          uint32_t center_at_1024,uint32_t ink_mid2,
                                          uint32_t source_width) {
    Icon32Rect rect=icon32_rect(vw,vh,720u,480u,x,y,w,h);
    if(center_at_1024!=UINT32_MAX && rect.w && source_width) {
        uint32_t axis=(center_at_1024*vw+512u)/1024u;
        /* ink_mid2 is the sum of the measured half-open ink bounds of the
         * selected asset, so odd source widths and custom artwork still fit. */
        uint32_t ink_center=(ink_mid2*rect.w+source_width)/(2u*source_width);
        uint32_t left=axis>ink_center?axis-ink_center:0u;
        rect.x=(uint16_t)(left>vw-rect.w?vw-rect.w:left);
    }
    return rect;
}
/* Fit the 600 x 380 registration panel without stretching portraits. */
static inline Icon32Rect icon32_face_panel(uint32_t vw,uint32_t vh) {
    uint32_t unit=vw/36u;
    if(unit>vh/24u)unit=vh/24u;
    return (Icon32Rect){(vw-30u*unit)/2u,(vh-19u*unit)/2u,30u*unit,19u*unit};
}
/* Persistent 60 x 60 Face Priority indicator matched to native Nikon icon size.
 * - Portrait (480 x 720 ref): x=48, y=94 — level with WB/PicCtrl/ADL, below REC,
 *   clear of pillarbox bars, clock, and bottom touch controls (1:1 60x60 on 682x1024 / 960x1280).
 * - EVF 4:3 (1280 x 960): x=136, y=68 in 720 x 480 ref — aligned directly under [S],
 *   clear of both Photo (y<=60) and Video 16:9 (y<=120) top bars and LIVE (y>=237) (1:1 60x60).
 * - Landscape LCD/HDMI (720 x 480 ref): x=118, y=96 — aligned directly under [S] and
 *   level with LIVE / 2160 / FX, clear of left column (0..68), LIVE (0..105), clock (x>=180),
 *   center horizon circle (x>=195), and headphone indicator (y>=175) (1:1 60x60 on 1024x682 / 1920x1080). */
static inline Icon32Rect icon32_face_badge(uint32_t vw,uint32_t vh) {
    if(!vw||!vh)return (Icon32Rect){0};
    if(vh>vw) {
        uint32_t side=vw*43u/480u;
        if(side>60u)side=60u;
        if(!side)side=1u;
        return icon32_rect(vw,vh,480u,720u,48u,94u,side,side);
    }
    if(vw*3u==vh*4u&&vw>=960u) {
        uint32_t side=vh*32u/480u;
        if(side>60u)side=60u;
        if(!side)side=1u;
        return icon32_rect(vw,vh,720u,480u,136u,68u,side,side);
    }
    uint32_t side=vh*43u/480u;
    if(side>60u)side=60u;
    if(!side)side=1u;
    return icon32_rect(vw,vh,720u,480u,118u,96u,side,side);
}
#endif
