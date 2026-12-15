// SPDX-License-Identifier: MIT
#include <assert.h>
#include "icon32_layout.h"

int main(void) {
    const unsigned sizes[][2]={{640,480},{720,480},{960,540},{1024,682},{1280,960},{1920,1080}};
    for(unsigned i=0;i<sizeof sizes/sizeof sizes[0];++i) {
        unsigned w=sizes[i][0],h=sizes[i][1];
        for(unsigned rot=0;rot<2;rot++) {
            unsigned vw=rot?h:w,vh=rot?w:h;
            Icon32Rect panel=icon32_face_panel(vw,vh);
            assert(panel.w && panel.w*19u==panel.h*30u);
            assert(panel.x*2u+panel.w<=vw && panel.y*2u+panel.h<=vh);
            Icon32Rect fb=icon32_face_badge(vw,vh);
            assert(fb.w && fb.w==fb.h && fb.w<=60u);
            assert(fb.x+fb.w<=vw && fb.y+fb.h<=vh);
            if(vh>vw) {
                /* Portrait (480x720 ref): clear of left pillarbox, top REC, clock & bottom touch */
                assert(fb.x>=44u*vw/480u && fb.x+fb.w<=175u*vw/480u);
                assert(fb.y>=88u*vh/720u && fb.y+fb.h<=160u*vh/720u);
            } else if(vw*3u==vh*4u && vw>=960u) {
                /* 4:3 EVF (1280x960): 1:1 60x60 clear of Photo/Video top bars and LIVE */
                assert(fb.w==60u);
                assert(fb.x>=130u*vw/720u && fb.x+fb.w<=176u*vw/720u);
                assert(fb.y>=124u && fb.y+fb.h<=232u);
            } else {
                /* Landscape LCD/HDMI (720x480 ref): clear of left column, LIVE, clock & center circle */
                assert(fb.x>=104u*vw/720u && fb.x+fb.w<=176u*vw/720u);
                assert(fb.y>=90u*vh/480u && fb.y+fb.h<=150u*vh/480u);
            }
        }
        Icon32Rect b=icon32_sq_landscape(w,h);
        assert(b.x>=72*w/720 && b.x+b.w<=176*w/720);
        assert(b.y>=90*h/480 && b.y+b.h<=150*h/480);
        assert(b.w && b.w<=110 && b.w*2==b.h*5);
    }
    /* Native 1:1 60x60 pixel-perfect check on real Z8 LCD/Portrait/EVF/HDMI viewports */
    assert(icon32_face_badge(1024,682).w==60u);
    assert(icon32_face_badge(682,1024).w==60u);
    assert(icon32_face_badge(1280,960).w==60u);
    assert(icon32_face_badge(960,1280).w==60u);
    assert(icon32_face_badge(1920,1080).w==60u);
    assert(!icon32_face_badge(0,480).w);
    assert(!icon32_face_badge(720,0).h);
    assert(!icon32_sq_landscape(0,480).w);
    assert(!icon32_sq_landscape(720,0).h);
    return 0;
}
