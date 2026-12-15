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
            Icon32Rect toast=icon32_face_toast(vw,vh,110,44);
            assert(toast.x*2u+toast.w==vw);
            assert(toast.y>=vh*7/10 && toast.y+toast.h<=vh*5/6);
        }
        Icon32Rect b=icon32_sq_landscape(w,h);
        assert(b.x>=72*w/720 && b.x+b.w<=176*w/720);
        assert(b.y>=90*h/480 && b.y+b.h<=150*h/480);
        assert(b.w && b.w<=110 && b.w*2==b.h*5);
    }
    assert(!icon32_sq_landscape(0,480).w);
    assert(!icon32_sq_landscape(720,0).h);
    return 0;
}
