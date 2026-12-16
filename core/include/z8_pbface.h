/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef Z8_PBF_HEADER
#define Z8_PBF_HEADER
#include <stdint.h>
typedef struct {
    void *work;
    uint8_t *param;
    void *request;
    uint32_t done;
} PbPeopleJob;

typedef struct {const uint8_t *y,*uv; uint32_t w,h,stride;} Z8PbfImage;
typedef struct {int32_t x,y,w,h;} Z8PbfBox;
typedef struct {int32_t x0,y0,side; uint32_t valid;} Z8PbfCropGeom;
typedef struct {
    Z8PbfImage image;
    Z8PbfBox boxes[8];
    uint32_t count,sel,phase,error,person;
    Z8PbfBox rect; uint32_t zoom,detail;
    const uint16_t *preview;
    uint16_t preview_w,preview_h;
    uint8_t hi_res,auto_tried,target,pose,fixed,auto_supp,auto_core_cnt,batch_cont;
} Z8PbfView;
enum {PBF_LOADING=1,PBF_SELECT,PBF_CONFIRM,PBF_SAVING,PBF_DONE,PBF_ERROR,PBF_MOVE,PBF_READING,PBF_ANALYZE};
#define Z8_PBF_HAS_PHOTO_ENROLL_ERRS 1
enum {
    PBF_SOURCE=1,PBF_NOFACE,PBF_QUALITY,PBF_DUP,PBF_FULL,PBF_MODEL,PBF_SAVE,PBF_CHANGED,PBF_BUSY,
    PBF_Q_BLUR=10,PBF_Q_POSE=11,PBF_Q_EYE=12,PBF_Q_LM=13,PBF_Q_VERIFY=14,PBF_Q_SMALL=15,PBF_Q_CROP=16,
    PBF_WRONG_VIP=17,PBF_NO_SLOT=18,PBF_UNTRUSTED=19,PBF_MULTI_FACE=20,PBF_DUP_CONFLICT=21
};
#define PBF_IS_QUALITY_ERR(e) ((e)==PBF_QUALITY || ((e)>=PBF_Q_BLUR && (e)<=PBF_Q_CROP))
typedef struct {
    uint32_t seq;
    uint16_t sharp;
    uint16_t iod_q8;
    int16_t  yaw_q8;
    int16_t  roll_q8;
    int16_t  mouth_yaw_q8;
    int16_t  ver_cl;
    int16_t  ver_norm;
    int16_t  v_le;
    int16_t  v_re;
    int16_t  v_no;
    int16_t  v_lip;
    uint16_t em_v_q8;
    uint16_t nv_q8;
    uint16_t mw_u_q8;
    uint8_t  fail_code;
    uint8_t  fail_stage;
    uint8_t  flip_err_q8;
    uint8_t  eye_detail;
    uint8_t  eye_std_min;
    uint8_t  mouth_std_min;
    uint8_t  face_std;
    uint8_t  mean_y;
    uint8_t  pos_cnt;
    uint8_t  src_detail;
    uint16_t face_px;
    uint32_t lm_pack;
} Z8PbfDiag;
_Static_assert(sizeof(Z8PbfDiag) == 48u, "Z8PbfDiag must be 48 B");
void z8_pbface_draw(uint8_t *rgba,const Z8PbfView *v);
int z8_pbface_detect(const Z8PbfImage *image,Z8PbfBox *boxes,uint32_t max);
int z8_pbface_read(uint32_t id,uint8_t *dst,uint32_t cap,Z8PbfImage *image);
int z8_pbface_read_center_path(const char *path,uint8_t *dst,uint32_t cap,Z8PbfImage *image,uint8_t *out_tier);
int z8_pbface_refine(const Z8PbfImage *,Z8PbfBox *,uint32_t);
int z8_pbface_roi(uint32_t,uint8_t *,uint32_t,Z8PbfImage *,Z8PbfBox,uint32_t,uint32_t);
int z8_pbface_verify(const uint8_t *tile,const int32_t *lm);
/* The retained PB task owns the image and view. CPU1 can only see a copied
 * 96x96 tile. A request is never recycled until the consumer has replied. */
enum {PBK_OPEN=1, PBK_LEFT, PBK_RIGHT, PBK_OK, PBK_BACK,PBK_UP,PBK_DOWN,PBK_IN,PBK_OUT};
enum {PBJ_IDLE,PBJ_LOAD,PBJ_QUEUE,PBJ_RUN,PBJ_READY,PBJ_COMMIT,PBJ_WRITING,PBJ_REPLY,PBJ_ABORT};
typedef struct {
    Z8PbfView view,overview; const volatile uint32_t *media;
    uint32_t available,visible,event,held,id,epoch,dirty,seen,job,cancel,result;
    uint32_t face_px,drive,guard,guard_epoch,existing,person,gen,vgen,armed,rendered,source_key;
    uint64_t started,repeat_at,reading_at;
    uint64_t session_at,lease_us;
    uint32_t auto_roi,auto_fallback_done;
    Z8PbfBox auto_box;
    Z8PbfCropGeom crop_geom;
    uint32_t target,request_gen,request_vgen,request_seq,pose,opened_seq;
    Z8PbfDiag diag;
    uint16_t preview_w,preview_h;
    uint8_t preview_valid,sn_fallback_tried,fast_tier,replace_pose_1based;
    uint8_t batch_active,batch_count,_pad_b[2];
    uint32_t batch_req_seq,batch_target,batch_gen,batch_vgen,batch_done_req;
    uint8_t tile[96*144];
    uint16_t preview_rgb565[96*96];
    /* PB owns the list. Worker sees only one copied tile per request. */
    uint8_t screening,passed;
    PbPeopleJob people;
} Z8Pbf;
#define PBF_GET(x) __atomic_load_n(&(x),__ATOMIC_ACQUIRE)
#define PBF_SET(x,v) __atomic_store_n(&(x),(v),__ATOMIC_RELEASE)
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST)
#define PBF_ZOOM __attribute__((section(".ai_ext.zoom"),minsize,noinline))
#define PBF_UI __attribute__((section(".enroll_ux.r111.pb"),minsize,noinline))
#define PBF_CORE __attribute__((section(".ai_core.r111.pb"),minsize,noinline))
#define PBF_462 __attribute__((section(".pbf462"),minsize,noinline))
#else
#define PBF_ZOOM
#define PBF_UI
#define PBF_CORE
#define PBF_462
#endif
int z8_pbf_bind(Z8Pbf *);
int z8_pbf_try_auto_open(Z8Pbf *, uint32_t, uint32_t);
int z8_pbf_advance(Z8Pbf *,uint32_t,uint32_t,uint32_t,uint64_t);
void z8_pbf_finish(Z8Pbf *,int,int);
int z8_pbf_interrupted(void);
void z8_fp_album_tick(void);
int z8_p0_direct_is_active(void);
int z8_p0_direct_poll(Z8Pbf *p,uint64_t now_us,int paused,char out_path[32]);
void z8_p0_direct_on_decoded(Z8Pbf *p,int ok,int n,uint8_t tier,uint16_t decode_ms,uint8_t *portrait_buf_51200,uint64_t now_us);
Z8PbfCropGeom z8_pbf_compute_crop_geom(uint32_t img_w,uint32_t img_h,Z8PbfBox face_box,
    int has_head,Z8PbfBox head_box,int has_eyes,int32_t elx,int32_t ely,int32_t erx,int32_t ery,
    int use_npu_face_bias,int full_override);
int z8_pbf_cas_job(Z8Pbf *p,uint32_t expected,uint32_t desired);
void z8_pbf_kick_face_start(void);

#endif
