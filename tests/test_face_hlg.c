/* SPDX-License-Identifier: GPL-3.0-only
 * Exercise production DCF, center, overview and ROI paths against local
 * camera files. No media is bundled. Invoke with one or more native photos. */
#define PFR_TEST 1
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "z8_p0_dcf_cap.h"
Z8P0DcfCapMbox z8_p0_dcf_cap_host_mbox;
static const char *sample;
static char name[]="A:\\DCIM\\100NCZ_8\\DSC_0001.HIF";
static int pfr_path(uint32_t id,char *out){(void)id;strcpy(out,name);return 0;}
static int pfr_open(const char *p,unsigned mode,unsigned flags){
    (void)mode;(void)flags;
    assert(!strcmp(p,name));
    return open(sample,O_RDONLY);
}
static int pfr_seek(int fd,int64_t delta,unsigned whence,uint64_t *pos){
    off_t at=lseek(fd,delta,whence);
    if(at<0)return 0;
    *pos=(uint64_t)at;
    return 1;
}
static int pfr_read(int fd,void *dst,unsigned n,uint32_t *got){
    ssize_t len=read(fd,dst,n);
    if(len<0)return 1;
    *got=(uint32_t)len;
    return 0;
}
#define pfr_paused() 0
#define pfr_alloc(sz,flags) malloc(sz)
#define pfr_free free
#define pfr_close close
#include "../modules/face-priority/ui/z8_ai_bluebox.c"

Z8NfControlState z8_nf_host_ctrl;
Z8EnrollSharedBlock z8_enroll_shared_host_block;
Z8FaceVaultCtrl z8_face_vault_host_ctrl;

static void check_latch(void){
    static Z8Pbf p;
    static uint8_t pixels[270*270*3/2];
    for(unsigned i=0;i<270*270;i++)pixels[i]=(uint8_t)(32+((i%270)*7)%160);
    memset(pixels+270*270,128,270*270/2);
    p.view.image=(Z8PbfImage){pixels,pixels+270*270,270,270,270};
    p.view.fixed=1;
    p.request_seq=z8_enroll_shared_host_block.pb_req_seq=7;
    Z8P0DcfCapMbox *dc=&z8_p0_dcf_cap_host_mbox;
    dc->c0.magic=Z8_P0_DCF_CAP_MAGIC;
    dc->c2.npu_latch_meta=Z8_P0_NPU_LATCH_VALID|Z8_P0_NPU_LATCH_HAS_EYES;
    dc->c2.npu_latch_req=7;
    dc->c2.npu_face_xy=100u|(120u<<16);
    dc->c2.npu_face_wh=320u|(300u<<16);
    dc->c2.npu_leye_xy=180u|(220u<<16);
    dc->c2.npu_reye_xy=320u|(220u<<16);
    dc->c2.dec_orient=1;
    z8_p0_grid_host_state.dir_c2.direct_phase=Z8_P0_DIR_EXTRACTING;
    z8_p0_direct_on_decoded(&p,1,0,3,10,NULL,100);
    assert(p.job==PBJ_LOAD);
    assert(p.view.boxes[0].x==50&&p.view.boxes[0].y==60&&p.view.boxes[0].w==160);
    assert((z8_p0_ux_host_mbox.c2.reserved[0]&1023u)==90);
    assert(p.view.boxes[0].h==150);
    p.job=PBJ_IDLE;
    dc->c2.dec_orient=6;
    z8_p0_direct_on_decoded(&p,1,0,3,10,NULL,101);
    assert(p.job==PBJ_LOAD);
    assert(p.view.boxes[0].x==60&&p.view.boxes[0].y==50&&p.view.boxes[0].w==150);
    p.job=PBJ_IDLE;
    dc->c2.npu_latch_req=6;
    z8_p0_direct_on_decoded(&p,1,0,3,10,NULL,101);
    assert(p.job==PBJ_IDLE&&z8_p0_grid_host_state.dir_c2.direct_err==PBF_NOFACE);
}

int main(int argc,char **argv){
    check_latch();
    puts("PASS HLG shutter latch rotation and stale request rejection");
    assert(pfr_name(name)==3);
    assert(!pfr_name("A:\\DCIM\\100NCZ_8\\DSC_0001.MOV"));
    assert(!pfr_name("B:\\DCIM\\100NCZ_8\\DSC_0001.HIFX"));
    static uint8_t buf[460800];
    for(int i=1;i<argc;i++){
        sample=argv[i];
        const char *ext=strrchr(sample,'.');
        assert(ext && strlen(ext)==4);
        memcpy(name+25,ext,5);
        Z8PbfImage im;
        uint8_t tier=0;
        int ok=z8_pbface_read_center_path(name,buf,sizeof buf,&im,&tier);
        if(getenv("EXPECT_REJECT")){
            assert(!ok&&!im.y&&!tier);
            assert(!z8_pbface_read(1,buf,sizeof buf,&im));
            continue;
        }
        if(!ok){fprintf(stderr,"center failed: %s\n",sample);return 1;}
        assert(im.w==im.h&&im.w>=160);
        if(!strcmp(ext,".HIF")||getenv("EXPECT_HLG"))assert(tier==3);
        if(tier==3){
            assert(im.w==270);
            assert(!z8_pbface_read_center_path(name,buf,1024,&im,0));
        }
        assert(z8_pbface_read(1,buf,sizeof buf,&im));
        unsigned w=im.w,h=im.h;
        if(tier==3)assert((w==640&&h==424)||(w==424&&h==640));
        Z8PbfBox r={(int)w/2-100,(int)h/2-100,200,200};
        assert(z8_pbface_roi(1,buf,sizeof buf,&im,r,w,h));
        assert(im.w==im.h);
        printf("PASS %s tier=%u overview=%ux%u roi=%u\n",sample,tier,w,h,im.w);
    }
}
