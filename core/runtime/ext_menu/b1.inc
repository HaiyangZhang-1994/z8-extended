static __attribute__((noinline)) void sy_b1_capture(z8_af_subject_packet_t *pkt) {
    if(!pkt||!b1_state()){
        sy_b1_original(pkt,NULL);return;
    }
    SyInput i={.fid=pkt->frame_id,.input=pkt,.db=b1_subject_db(),.grid=b1_depth_grid(),
        .pol=b1_pol_state_ro(),.b1=b1_state(),.fp=b1_fp_state_ro(),.a0=b1_a0_state_ro(),
        .dv=b1_dv_mbox_ro(),.quarantine=b1_quar_gen_ro(),
        .rect=b1_af_area_q12_rect(),.xy=b1_af_grid_xy()};
    SySignals q={.gyro=b1_read_gyro_state(),.manual=b1_read_manual_active(),.override=b1_read_manual_override(),
        .reason=b1_read_manual_reason(),.command=b1_read_switch_cmd(),.focus=b1_read_af_in_focus(),
        .photo_area=b1_read_photo_af_area_setdb()};
    b1_read_frame_dims(&q.fw,&q.fh);
    SyRecord *r=sy_enter(1,&i,&q);
    sy_b1_original(pkt,r);
    if(r)sy_exit(r,&i,i.grid!=b1_depth_grid()||i.db!=b1_subject_db()||pkt->frame_id!=i.fid);
}

void z8_hook_b1_on_af_packet(z8_af_subject_packet_t *pkt) {
    if(!sy_enabled()){sy_b1_original(pkt,NULL);return;}
    sy_b1_capture(pkt);
}
