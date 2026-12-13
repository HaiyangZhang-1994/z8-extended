#include "z8_sync462.h"
static __attribute__((noinline)) void sy_a1_capture(z8_commit_ctx_t *ctx) {
    if(!ctx||!pol_valid_dram_ptr(ctx)||!pol_state()||pol_nf_is_safe_bypass((const z8_subject_policy_state_t*)pol_state())){
        sy_a1_original(ctx);return;
    }
    SyInput i={.ctx=ctx,.fid=ctx->frame_id,.input=ctx->selection_list,.db=ctx->db,.grid=pol_depth_grid(),
        .pol=pol_state(),.b1=pol_afb1_state((const z8_subject_policy_state_t*)pol_state()),.fp=pol_fp_state(),
        .rect=pol_af_area_q12_rect(),.xy=pol_af_grid_xy()};
    SySignals q={.gyro=pol_read_gyro_state(),.manual=pol_read_manual_active(),.override=pol_read_manual_override(),
        .reason=pol_read_manual_reason(),.command=pol_read_switch_cmd(),.area=pol_read_af_area_mode(),
        .photo_area=pol_read_photo_af_area_setdb()};
    pol_read_frame_dims(&q.fw,&q.fh);
    if(pol_ss_selected_gid())q.selected=*pol_ss_selected_gid();
    if(pol_ss_primary_cache_valid())q.cache_valid=*pol_ss_primary_cache_valid();
    if(pol_ss_primary_cache_words()){
        uint32_t *w=(uint32_t *)&q.cache;
        for(unsigned j=0;j<sizeof(q.cache)/4;j++)w[j]=pol_ss_primary_cache_words()[j];
    }
    SyRecord *r=sy_enter(0,&i,&q);
    sy_a1_original(ctx);
    if(r)sy_exit(r,&i,i.grid!=pol_depth_grid()||ctx->db!=i.db||ctx->selection_list!=i.input||ctx->frame_id!=i.fid);
}

void z8_subject_policy_on_commit(z8_commit_ctx_t *ctx) {
    if(!sy_enabled()){sy_a1_original(ctx);return;}
    sy_a1_capture(ctx);
}

/* Called from the original A1 trampoline before FacePrio, with X0 restored
 * before each production function. The policy side commits this extension. */
extern void sy_face_begin(z8_commit_ctx_t *,const volatile z8_faceprio_state_t *);
void sy_save_face(z8_commit_ctx_t *ctx){
    if(sy_enabled()&&ctx&&pol_valid_dram_ptr(ctx))sy_face_begin(ctx,pol_fp_state());
}
