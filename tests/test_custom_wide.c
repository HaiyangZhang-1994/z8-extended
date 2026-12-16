/* SPDX-License-Identifier: GPL-3.0-only */
/* Photo custom wide: play the native list through A1, then the AF packet through B1. */
#include "z8_subject_policy_v2_abi.h"
#include <stdio.h>
#include <assert.h>


static void handoff(uint32_t area, int stale) {
    z8_subject_policy_state_t st;
    z8_subject_policy_init_defaults(&st);
    st.flags |= Z8_POL_FLAG_STANDALONE_NO_NF;
    st.enabled = 1;
    st.profile = Z8_POL_PROFILE_BIRD_ANIMAL;
    uint32_t valid = 1;
    int16_t grid[] = {18,12}, rect[] = {0,0,0,0};
    z8_policy_host_env_t env = {.pol_state=&st, .ss_primary_cache_valid=&valid};
    z8_policy_v2_host_ext_t ext = {.photo_af_area_mode=&area, .ss_af_grid_xy=grid, .ss_af_area_q12_rect=rect};
    z8_subject_policy_set_host_env(&env);
    z8_subject_policy_v2_set_host_ext(&ext);
    uint32_t next = area;
    if (stale) area = Z8_SETDB_AF_AREA_3D;
    for (unsigned t=1; t<=32; ++t) {
        if (t == 7) {
            area = next;
            if (stale) {
                rect[0]=900; rect[1]=900; rect[2]=229; rect[3]=229;
                grid[0]=grid[1]=-1;
            }
        }
        z8_selection_list_t sl = {.count=1};
        sl.entries[0] = (z8_selection_entry_t){
            .action_mode=2, .group_id=t<=6 ? 1 : 2, .input_cat=Z8_CAT_ANIMAL_HEAD,
            .selection_rank=Z8_RANK_PRIMARY, .priority_flag=1, .selected_part_cat=Z8_CAT_ANIMAL_HEAD,
            .rect_x=t<=6 ? 187 : 260, .rect_y=123, .rect_w=10, .rect_h=10
        };
        if (t<=6) {
            sl.count=2;
            sl.entries[1]=sl.entries[0];
            sl.entries[1].group_id=2;
            sl.entries[1].selection_rank=Z8_RANK_SECONDARY;
            sl.entries[1].priority_flag=0;
            sl.entries[1].rect_x=260;
        }
        z8_commit_ctx_t ctx = {.selection_list=&sl, .frame_id=t};
        valid=1;
        z8_subject_policy_on_commit(&ctx);
        assert(sl.entries[0].selection_rank==Z8_RANK_PRIMARY && valid==1);
        assert(st.active_gid==sl.entries[0].group_id && !st.coast_active);
    }
    z8_selection_list_t sl = {.count=1};
    sl.entries[0]=(z8_selection_entry_t){.group_id=3, .action_mode=2, .input_cat=Z8_CAT_ANIMAL_HEAD,
        .selection_rank=Z8_RANK_CANDIDATE, .rect_x=187, .rect_y=123, .rect_w=10, .rect_h=10};
    z8_commit_ctx_t ctx = {.selection_list=&sl, .frame_id=33};
    z8_subject_policy_on_commit(&ctx);
    assert(sl.entries[0].selection_rank==Z8_RANK_CANDIDATE && !st.coast_active);
    assert(st.active_gid==-1);
}

static void branch(uint32_t area, int protect) {
    Z8AfB1State st;
    z8_af_b1_init_defaults(&st);
    st.enabled=1;
    st.flags |= Z8_B1_FLAG_STANDALONE_NO_NF;
    st.feature_mask=Z8_B1_FEAT_WAVE2_MBOX;
    uint32_t gyro = Z8_GYRO_STATE_STATIC;
    z8_af_b1_host_env_t env = {.b1_state=&st, .photo_af_area_mode=&area, .cv_gyro_state=&gyro};
    z8_af_b1_set_host_env(&env);
    st.wave2_mbox=(z8_b1_wave2_mbox_t){.seq=2, .frame_id=42, .group_id=7,
        .flags=Z8_B1_W2_FLAG_TWIG_VETO, .twig_score_q15=27000};
    z8_af_subject_packet_t pkt={.frame_id=42, .entry_count=1};
    pkt.entries[0]=(z8_af_subject_entry_t){.group_id=7,.subject_type=2,
        .face={.detect_status=1,.cx=192,.cy=128,.w=32,.h=32}};
    z8_hook_b1_on_af_packet(&pkt);
    assert((pkt.entries[0].priority_inv==0)==protect);
    assert((pkt.entries[0].face.w>0)==protect);
    assert(st.wave2_twig_vetoes==(unsigned)!protect);
    if (!protect) return;

    st.wave2_mbox=(z8_b1_wave2_mbox_t){.seq=4, .frame_id=43, .group_id=7,
        .flags=Z8_B1_W2_FLAG_EYE_VALID, .eye_cx=191, .eye_cy=127, .eye_w=12, .eye_h=12};
    pkt.frame_id=43;
    z8_hook_b1_on_af_packet(&pkt);
    assert(st.wave2_eye_hits==1 && pkt.entries[0].eye_left.cx==191);

    st.feature_mask |= Z8_B1_FEAT_COAST_REFRESH;
    st.pol_coast_active=1;
    st.coast_cache.valid=1;
    st.reserved[7] |= 1u;
    pkt=(z8_af_subject_packet_t){.frame_id=44};
    z8_hook_b1_on_af_packet(&pkt);
    assert(pkt.entry_count==0 && !st.coast_cache.valid);
}

int main(void) {
    branch(Z8_SETDB_AF_AREA_3D,0);
    branch(Z8_SETDB_AF_AREA_WIDE_L,0);
    branch(Z8_SETDB_AF_AREA_AUTO,0);
    for (uint32_t m=12; m<=13; ++m) {
        branch(m,1);
        handoff(m,0);
        handoff(m,1);
    }
    puts("PASS: custom wide primary handoff, stale rectangle, candidate guard, Wave 2");
}
