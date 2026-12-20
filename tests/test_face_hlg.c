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
#include <sys/wait.h>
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

/* Replace only the hardware call. Feed exactly the generated Annex B stream
 * to an independent decoder, then emulate Nikon's padded 3-in-4 output. */
static uint8_t center[540*540];
int pfr_test_hevc(PfrDecode *req){
    PfrSurface *d=req->surface;
    assert(req->timeout==1000&&req->priority==20&&d->format==2&&d->packing==1);
    assert(d->w==1620&&d->h==1080&&!d->stride&&!d->chroma);
    unsigned ring=4096;
    while(ring<req->stream->size+4096)ring*=2;
    assert(req->stream->data+ring==d->luma&&!(d->luma&63));
    if(getenv("FAIL_HEVC"))return 4;
    FILE *in=tmpfile(),*out=tmpfile();
    assert(in&&out);
    assert(fwrite((void*)(uintptr_t)req->stream->data,1,req->stream->size,in)==req->stream->size);
    rewind(in);
    pid_t pid=fork();
    assert(pid>=0);
    if(!pid){
        if(dup2(fileno(in),0)<0||dup2(fileno(out),1)<0)_exit(1);
        execlp("ffmpeg","ffmpeg","-loglevel","error","-xerror","-f","hevc",
               "-i","pipe:0","-frames:v","1","-pix_fmt","yuv420p10le","-f","rawvideo","pipe:1",(char*)0);
        _exit(127);
    }
    int status;
    assert(waitpid(pid,&status,0)==pid);
    fclose(in);
    if(!WIFEXITED(status)||WEXITSTATUS(status)){fclose(out);return 1;}
    rewind(out);
    d->stride=d->uv_stride=PFR_STRIDE;
    d->chroma=d->luma+PFR_PLANE;
    memset((void*)(uintptr_t)d->luma,0,PFR_OUTPUT);
    for(unsigned plane=0;plane<3;plane++){
        unsigned width=plane?810:1620,height=plane?540:1080;
        uint32_t *words=(uint32_t*)(uintptr_t)(plane?d->chroma:d->luma);
        for(unsigned y=0;y<height;y++){
            uint16_t row[1620];
            assert(fread(row,2,width,out)==width);
            for(unsigned x=0;x<width;x++){
                if(!plane&&x>=540&&x<1080&&y>=270&&y<810)
                    center[(y-270)*540+x-540]=(uint8_t)(16+(219*row[x]+511)/1023);
                unsigned i=plane?2*x+plane-1:x;
                words[i/3]|=(uint32_t)row[x]<<(10*(i%3));
            }
            words+=PFR_STRIDE/4;
        }
    }
    assert(fgetc(out)==EOF);
    fclose(out);
    return 0;
}

static void check_latch(void){
    static Z8Pbf p;
    static uint8_t pixels[540*540*3/2];
    for(unsigned i=0;i<540*540;i++)pixels[i]=(uint8_t)(32+((i%540)*7)%160);
    memset(pixels+540*540,128,540*540/2);
    p.view.image=(Z8PbfImage){pixels,pixels+540*540,540,540,540};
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
    assert(p.view.boxes[0].x==100&&p.view.boxes[0].y==120&&p.view.boxes[0].w==320);
    assert((z8_p0_ux_host_mbox.c2.reserved[0]&1023u)==180);
    assert(p.view.boxes[0].h==300);
    p.job=PBJ_IDLE;
    dc->c2.dec_orient=6;
    z8_p0_direct_on_decoded(&p,1,0,3,10,NULL,101);
    assert(p.job==PBJ_LOAD);
    assert(p.view.boxes[0].x==120&&p.view.boxes[0].y==100&&p.view.boxes[0].w==300);
    p.job=PBJ_IDLE;
    dc->c2.dec_orient=1;
    dc->c2.npu_face_xy=0;
    dc->c2.npu_face_wh=108u|(108u<<16);
    p.view.boxes[0]=(Z8PbfBox){125,125,290,290};
    z8_p0_direct_on_decoded(&p,1,1,3,10,NULL,101);
    assert(p.job==PBJ_IDLE && z8_p0_grid_host_state.dir_c2.direct_err==PBF_Q_CROP);
    dc->c2.npu_latch_meta|=1u<<Z8_P0_NPU_LATCH_MISS_SH;
    z8_p0_grid_host_state.dir_c2.direct_phase=Z8_P0_DIR_EXTRACTING;
    p.view.boxes[1]=(Z8PbfBox){0,0,108,108};
    z8_p0_direct_on_decoded(&p,1,2,3,10,NULL,101);
    assert(p.job==PBJ_IDLE && z8_p0_grid_host_state.dir_c2.direct_err==PBF_MULTI_FACE);
    z8_p0_grid_host_state.dir_c2.direct_phase=Z8_P0_DIR_EXTRACTING;
    z8_p0_direct_on_decoded(&p,1,1,3,10,NULL,101);
    assert(p.job==PBJ_LOAD && p.view.boxes[0].x==125 && p.view.boxes[0].w==290);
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
        if(getenv("EXPECT_PREFIX"))assert(tier==4&&im.w==320);
        if(tier==3){
            assert(im.w==540);
            unsigned o=z8_p0_dcf_cap_host_mbox.c2.dec_orient;
            for(unsigned y=0;y<540;y++)for(unsigned x=0;x<540;x++){
                unsigned sx=o==6?y:o==8?539-y:o==3?539-x:x;
                unsigned sy=o==6?539-x:o==8?x:o==3?539-y:y;
                assert(im.y[y*540+x]==center[sy*540+sx]);
            }
            assert(!z8_pbface_read_center_path(name,buf,1024,&im,0));
        }
        assert(z8_pbface_read(1,buf,sizeof buf,&im));
        unsigned w=im.w,h=im.h;
        if(tier==3)assert((w==540&&h==360)||(w==360&&h==540));
        Z8PbfBox r={(int)w/2-100,(int)h/2-100,200,200};
        assert(z8_pbface_roi(1,buf,sizeof buf,&im,r,w,h));
        assert(im.w==im.h);
        printf("PASS %s tier=%u overview=%ux%u roi=%u\n",sample,tier,w,h,im.w);
    }
}
