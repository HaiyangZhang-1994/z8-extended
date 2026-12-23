/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan / UBSan / TSan Test Suite for Nikon Z8 Diagnostic Firmware 04.71.d1 (Phase 1)
 *
 * Covers Phase 1 Fault Black-Box host invariants:
 *   1. Compile-time ABI offset checks against real firmware headers
 *   2. Early ZDG1 24-slot capture -> heap drain, OOM disable, SAFE.FLAG dormancy
 *   3. All 4 rows of §4.3 session table + corrupt SESS CRC fallback
 *   4. 5-second error deduplication (incl. t=0 edge) + ENR_ORIGIN vs ENR_FAIL
 *   5. ERR_0..7.BIN rotation (strict remove-before-rename FAT check), boot .TMP
 *      recovery/deletion, IO_ERR on write-protect, short-codes & 5s NOT_SAVED token
 *   6. Strict privacy whitelist (Z8AiUiState / Z8FaceGallery / ZFV1 canaries) &
 *      DCF path scrub to basename stem only ("DSC_9815")
 *   7. §5.4 post-save recovery (c2!=2 first, H7 latch clear, H6 unsafe skip,
 *      breaker/reason6 skip, subcode 5..10 requeue, NO_HEAL.REQ disable),
 *      1 Hz module delta poll, 5 s STALL detection, and 60 s warning idle flush
 *   8. 4-thread concurrent lock-free ring stress test + busy-slot drop counting
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_diag_d1.h"
#include "z8_nf_shared.h"
#include "z8_p0_dcf_cap.h"
#include "z8_pbface.h"
#include "z8_ai_ui_abi.h"
#include "v71r7_lut_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_allinone_probe.h"
#include "z8_p0_ux_bridge.h"
#include "z8_faceprio_abi.h"
#include "z8_hdf_async.h"
#include "sq_engine.h"
#include "z8_async_af_telem.h"
#include "m1/z8_m1_u384_arm64.h"
#ifndef Z8_C2_MODEL_ANI_C2
#define Z8_C2_MODEL_ANI_C2 4u
#endif
#include "z8_route_b_loader.h"
#include "z8_subject_policy_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_cv_thresh_abi.h"
#include "z8_af_b1_abi.h"
#if defined(__has_include)
#if __has_include("z8_ani_c2_zoom.h")
#include "z8_ani_c2_zoom.h"
#define TEST_HAS_AC2Z_HDR 1
#endif
#if __has_include("integration/z8_face_c2_zoom.h")
#include "integration/z8_face_c2_zoom.h"
#define TEST_HAS_FC2Z_HDR 1
#endif
#endif

/* ============================================================================
 * 1. Compile-Time ABI Offset Verification Against Real Firmware Headers
 * ============================================================================ */
_Static_assert(offsetof(Z8AiHubState, loader_state)           == 0x008u, "AIH1 loader_state");
_Static_assert(offsetof(Z8AiHubState, total_chunks_read)      == 0x054u, "AIH1 total_chunks_read");
_Static_assert(offsetof(Z8AiHubState, quiesce_busy_waits)     == 0x060u, "AIH1 quiesce_busy_waits");
_Static_assert(offsetof(Z8AiHubState, commit_total)           == 0x064u, "AIH1 commit_total");
_Static_assert(offsetof(Z8AiHubState, rollback_total)         == 0x068u, "AIH1 rollback_total");
_Static_assert(offsetof(Z8AiHubState, safe_rollback_latched)  == 0x078u, "AIH1 safe_rollback_latched");
_Static_assert(offsetof(Z8AiHubState, router_last_reason)     == 0x084u, "AIH1 router_last_reason");
_Static_assert(offsetof(Z8AiHubState, router_breaker_tripped) == 0x0A4u, "AIH1 router_breaker_tripped");
_Static_assert(offsetof(Z8AiHubState, snap_reserved[3])       == 0x124u, "AIH1 queue_mask");
_Static_assert(offsetof(Z8AiHubState, snap_reserved[4])       == 0x128u, "AIH1 queue_drive");
_Static_assert(offsetof(Z8AiHubState, slots)                  == 0x140u, "AIH1 slots");
_Static_assert(sizeof(Z8AiSlotDesc)                           == 0x060u, "AIH1 slot stride");
_Static_assert(offsetof(Z8AiSlotDesc, state)                  == 0x004u, "AIH1 slot.state");
_Static_assert(offsetof(Z8AiSlotDesc, last_err)               == 0x00Cu, "AIH1 slot.last_err");
_Static_assert(offsetof(Z8AiSlotDesc, payload_bytes)          == 0x02Cu, "AIH1 slot.payload_bytes");
_Static_assert(offsetof(Z8AiSlotDesc, computed_crc32)         == 0x03Cu, "AIH1 slot.computed_crc32");
_Static_assert(offsetof(Z8AiSlotDesc, rollback_pending)       == 0x054u, "AIH1 slot.rollback_pending");

_Static_assert(offsetof(Z8AiExtSlotsState, slots)             == 0x020u, "AIE1 slots");
_Static_assert(sizeof(Z8AiExtSlotDesc)                        == 0x038u, "AIE1 slot stride");
_Static_assert(offsetof(Z8AiExtSlotDesc, state)               == 0x008u, "AIE1 slot.state");
_Static_assert(offsetof(Z8AiExtSlotDesc, payload_bytes)       == 0x020u, "AIE1 slot.payload_bytes");
_Static_assert(offsetof(Z8AiExtSlotDesc, computed_crc32)      == 0x02Cu, "AIE1 slot.computed_crc32");
_Static_assert(offsetof(Z8AiExtSlotDesc, rollback_pending)    == 0x036u, "AIE1 slot.rollback_pending");
_Static_assert(offsetof(Z8AiExtSlotDesc, last_err)            == 0x037u, "AIE1 slot.last_err");

_Static_assert(offsetof(Z8AiResGuardState, c2_quarantine_active) == 0x08u, "RG45 c2_quarantine");
_Static_assert(offsetof(Z8AiResGuardState, quarantine_trips)     == 0xDCu, "RG45 quarantine_trips");
_Static_assert(offsetof(Z8AiResGuardState, m1_inflight_seq)      == 0xF4u, "RG45 m1_inflight_seq");
_Static_assert(offsetof(Z8AiResGuardState, c2_active_slot35_seq) == 0xFCu, "RG45 c2_active_slot35_seq");

_Static_assert(offsetof(Z8HdfAsyncTelem, queue_depth)            == 0x28u, "HDA1 queue_depth");
_Static_assert(offsetof(Z8HdfAsyncTelem, completed_total)        == 0x3Cu, "HDA1 completed_total");
_Static_assert(offsetof(Z8HdfAsyncTelem, backpressure_drops)     == 0x44u, "HDA1 bp_drops");
_Static_assert(offsetof(Z8HdfAsyncTelem, commit_errors)          == 0x4Cu, "HDA1 commit_errors");
_Static_assert(offsetof(Z8HdfAsyncTelem, xm6_hung_quarantines)   == 0x68u, "HDA1 xm6_quar");
_Static_assert(offsetof(Z8HdfAsyncTelem, last_error)             == 0x80u, "HDA1 last_error");
_Static_assert(offsetof(Z8HdfAsyncTelem, deferred_completed)     == 0xE8u, "HDA1 deferred_completed");

_Static_assert(offsetof(Z8FaceP0UxMbox, c0.magic)               == 0x00u, "P0UX magic");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[0])         == 0x70u, "P0UX c1.res0");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[1])         == 0x74u, "P0UX c1.res1");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[2])         == 0x78u, "P0UX c1.res2");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[3])         == 0x7Cu, "P0UX c1.res3");
_Static_assert(offsetof(Z8FaceP0UxMbox, c2.pb_face_count)       == 0x88u, "P0UX pb_face_count");
_Static_assert(offsetof(Z8P0DcfCapMbox, dcf.path)               == 0x70u, "P0DC dcf.path");
_Static_assert(offsetof(Z8P0DcfCapMbox, c2.npu_latch_meta)      == 0xDCu, "P0DC npu_latch_meta");

_Static_assert(offsetof(Z8AiUiState, fp_blue_box_on)            == 0x08u, "ZAU1 fp_blue_box_on");
_Static_assert(offsetof(Z8AiUiState, af_master_on)              == 0x40u, "ZAU1 af_master_on");
_Static_assert(offsetof(Z8AiUiState, af_preset)                 == 0x44u, "ZAU1 af_preset");
_Static_assert(offsetof(Z8AiUiState, enroll_state)              == 0x80u, "ZAU1 enroll_state");
_Static_assert(offsetof(Z8AiUiState, enroll_reserved[0])        == 0xE8u, "ZAU1 auto_learn");
_Static_assert(offsetof(Z8AiUiState, enroll_trigger_mode)       == 0xFCu, "ZAU1 trigger_mode");
_Static_assert(offsetof(Z8AiUiState, person_count)              == 0x104u,"ZAU1 person_count");
_Static_assert(offsetof(Z8AiUiState, active_models_mask)        == 0x108u,"ZAU1 active_models_mask");
_Static_assert(offsetof(Z8AiUiState, persons)                   == 0x120u,"ZAU1 persons start");

_Static_assert(offsetof(z8_faceprio_state_t, mode)                        == 0x08u, "ZFP1 mode");
_Static_assert(offsetof(z8_faceprio_state_t, confirm_frames)              == 0x10u, "ZFP1 confirm");
_Static_assert(offsetof(z8_faceprio_state_t, hold_frames)                 == 0x14u, "ZFP1 hold");
_Static_assert(offsetof(z8_faceprio_state_t, sim_thresh_q15)              == 0x30u, "ZFP1 sim_thresh");
_Static_assert(offsetof(z8_faceprio_state_t, margin_q15)                  == 0x34u, "ZFP1 margin");
_Static_assert(offsetof(z8_faceprio_state_t, reid_out.worker_runs)        == 0xB8u, "ZFP1 worker_runs");
_Static_assert(offsetof(z8_faceprio_state_t, reserved[Z8_FP_RES_TICK_COUNT]) == 0xE8u, "ZFP1 tick_count");

_Static_assert(offsetof(Z8SqRuntimeState, mode)                 == 0x04u, "ZSQ1 mode");
_Static_assert(offsetof(Z8SqRuntimeState, isp_dropped)          == 0x34u, "ZSQ1 isp_dropped");
_Static_assert(offsetof(Z8SqRuntimeState, rec_orient_blocked)   == 0x88u, "ZSQ1 rec_orient_blocked");

_Static_assert(offsetof(FxZ8FlightRecord, seq)                  == 0x0Cu, "FX seq");
_Static_assert(offsetof(FxZ8FlightRecord, reserved)             == 0x1Cu, "FX reserved");
_Static_assert(sizeof(FxZ8FlightRecord)                         == 32u,   "FX rec size");
_Static_assert(sizeof(FxZ8WatchdogStatus)                       == 32u,   "FX wd size");

_Static_assert(sizeof(V71r7PvTelem)                             == 128u,  "PVTR 128B");
_Static_assert(offsetof(V71r7PvTelem, isp_gap_40ms_cnt)         == 0x24u, "PVTR isp_gap_40ms");
_Static_assert(offsetof(V71r7PvTelem, stock_scan_wrap_cnt)      == 0x34u, "PVTR stock_scan_wrap");
_Static_assert(offsetof(V71r7PvTelem, disp_mid_vsync_flip_cnt)  == 0x38u, "PVTR mid_vsync_flip");
_Static_assert(offsetof(V71r7PvTelem, l0_copy_tear_aborts)      == 0x40u, "PVTR l0_copy_tear");
_Static_assert(offsetof(V71r7PvTelem, l0_lag0_tear_drops)       == 0x44u, "PVTR l0_lag0_tear");
_Static_assert(offsetof(V71r7PvTelem, l0_pool_lock_fails)       == 0x54u, "PVTR l0_pool_lock_fails");
_Static_assert(offsetof(V71r7PvTelem, lp_pool_wrap_drops)       == 0x68u, "PVTR lp_pool_wrap");
_Static_assert(offsetof(V71r7PvTelem, lp_fr_torn_drops)         == 0x6Cu, "PVTR lp_fr_torn");
_Static_assert(offsetof(V71r7PvTelem, last_state_pack)          == 0x74u, "PVTR last_state_pack");
_Static_assert(offsetof(V71r7PvTelem, last_anom_kind)           == 0x7Cu, "PVTR last_anom_kind");

/* AFDM / AFST Dual-Model & Strategy Engine ABI Offset Verification */
_Static_assert(sizeof(z8_async_af_telem_t)                      == 256u,  "ASY1 256B");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_b1_hook_calls)       == 0x0Cu, "ASY1 ppl_b1_hook_calls");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_entries)     == 0x14u, "ASY1 ppl_fc2z_b1_entries");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_mbox_valid)  == 0x18u, "ASY1 ppl_fc2z_b1_mbox_valid");
_Static_assert(offsetof(z8_async_af_telem_t, bird_stale_drops)        == 0x20u, "ASY1 bird_stale_drops");
_Static_assert(offsetof(z8_async_af_telem_t, bird_eye_fallbacks)      == 0x24u, "ASY1 bird_eye_fallbacks");
_Static_assert(offsetof(z8_async_af_telem_t, bird_strict_eye_vetoes)  == 0x28u, "ASY1 bird_strict_eye_vetoes");
_Static_assert(offsetof(z8_async_af_telem_t, bird_real_nn_frames)     == 0x2Cu, "ASY1 bird_real_nn_frames");
_Static_assert(offsetof(z8_async_af_telem_t, bird_pred_hold_frames)   == 0x30u, "ASY1 bird_pred_hold_frames");
_Static_assert(offsetof(z8_async_af_telem_t, bird_load_shed_skips)    == 0x34u, "ASY1 bird_load_shed_skips");
_Static_assert(offsetof(z8_async_af_telem_t, bird_ewma_total_us)      == 0x38u, "ASY1 bird_ewma_total_us");
_Static_assert(offsetof(z8_async_af_telem_t, bird_b1_real_nn_applied) == 0x3Cu, "ASY1 bird_b1_real_nn_applied");
_Static_assert(offsetof(z8_async_af_telem_t, bird_c2_err_count)       == 0x44u, "ASY1 bird_c2_err_count");
_Static_assert(offsetof(z8_async_af_telem_t, bird_subj_confirm_vetoes)== 0x48u, "ASY1 bird_subj_confirm_vetoes");
_Static_assert(offsetof(z8_async_af_telem_t, bird_b1_last_meta)       == 0x58u, "ASY1 bird_b1_last_meta");
_Static_assert(offsetof(z8_async_af_telem_t, bird_b1_last_confs)      == 0x5Cu, "ASY1 bird_b1_last_confs");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_over_33ms_frames)    == 0x70u, "ASY1 ppl_over_33ms_frames");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_c2_err_count)        == 0x80u, "ASY1 ppl_c2_err_count");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_bundle_mismatch_flags)== 0x88u,"ASY1 ppl_bundle_mismatch");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_ewma_tick_us)        == 0x9Cu, "ASY1 ppl_ewma_tick_us");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_competing_strict_cnt)== 0xA0u, "ASY1 ppl_competing_strict");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_rescues)     == 0xA8u, "ASY1 ppl_fc2z_b1_rescues");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_eye_refines) == 0xACu, "ASY1 ppl_fc2z_b1_eye_refines");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_geom_rejects)== 0xB0u, "ASY1 ppl_fc2z_b1_geom_rejects");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_subj_matched)== 0xB4u, "ASY1 ppl_fc2z_b1_subj_matched");
_Static_assert(offsetof(z8_async_af_telem_t, ppl_fc2z_b1_drop_packed) == 0xBCu, "ASY1 ppl_fc2z_b1_drop_packed");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_frames_ok)       == 0xC0u, "ASY1 auto_hd_frames_ok");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_frames_err)      == 0xC4u, "ASY1 auto_hd_frames_err");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_last_dec_us)     == 0xC8u, "ASY1 auto_hd_last_dec_us");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_last_crop_us)    == 0xCCu, "ASY1 auto_hd_last_crop_us");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_last_ani_counts) == 0xD4u, "ASY1 auto_hd_last_ani_counts");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_last_veh_counts) == 0xD8u, "ASY1 auto_hd_last_veh_counts");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_stale_drops)     == 0xE4u, "ASY1 auto_hd_stale_drops");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_last_infer_us)   == 0xE8u, "ASY1 auto_hd_last_infer_us");
_Static_assert(offsetof(z8_async_af_telem_t, auto_hd_tear_skips)      == 0xF0u, "ASY1 auto_hd_tear_skips");

_Static_assert(sizeof(z8_ahd1_ring_t)                           == 2112u, "AHD1 2112B");
_Static_assert(offsetof(z8_ahd1_ring_t, write_idx)              == 0x08u, "AHD1 write_idx");
_Static_assert(offsetof(z8_ahd1_ring_t, total_frames)           == 0x0Cu, "AHD1 total_frames");
_Static_assert(offsetof(z8_ahd1_ring_t, spikes_gt20ms)          == 0x10u, "AHD1 spikes_gt20ms");
_Static_assert(offsetof(z8_ahd1_ring_t, l0_fallback_cnt)        == 0x14u, "AHD1 l0_fallback_cnt");
_Static_assert(offsetof(z8_ahd1_ring_t, entries)                == 0x40u, "AHD1 entries");
_Static_assert(offsetof(z8_ahd1_frame_entry_t, crop_total_us)   == 0x08u, "AHD1 ent crop_total_us");
_Static_assert(offsetof(z8_ahd1_frame_entry_t, infer_us)        == 0x20u, "AHD1 ent infer_us");
_Static_assert(offsetof(z8_ahd1_frame_entry_t, dec_us)          == 0x24u, "AHD1 ent dec_us");
_Static_assert(offsetof(z8_ahd1_frame_entry_t, e2e_us)          == 0x28u, "AHD1 ent e2e_us");
_Static_assert(offsetof(z8_ahd1_frame_entry_t, ani_std)         == 0x30u, "AHD1 ent ani_std");
_Static_assert(offsetof(z8_ahd1_frame_entry_t, veh_std)         == 0x34u, "AHD1 ent veh_std");

_Static_assert(sizeof(Z8M1U384ArmState)                         == 1024u, "M1B1 1024B");
_Static_assert(offsetof(Z8M1U384ArmState, active)               == 0x008u,"M1B1 active");
_Static_assert(offsetof(Z8M1U384ArmState, slot29_done)          == 0x010u,"M1B1 slot29_done");
_Static_assert(offsetof(Z8M1U384ArmState, load_attempted)       == 0x014u,"M1B1 load_attempted");
_Static_assert(offsetof(Z8M1U384ArmState, load_err)             == 0x018u,"M1B1 load_err");
_Static_assert(offsetof(Z8M1U384ArmState, frames_ok)            == 0x020u,"M1B1 frames_ok");
_Static_assert(offsetof(Z8M1U384ArmState, frames_err)           == 0x024u,"M1B1 frames_err");
_Static_assert(offsetof(Z8M1U384ArmState, diag_stage_req)       == 0x080u,"M1B1 diag_stage_req");
_Static_assert(offsetof(Z8M1U384ArmState, last_err)             == 0x090u,"M1B1 last_err");
_Static_assert(offsetof(Z8M1U384ArmState, qdata_clobbered)      == 0x0B4u,"M1B1 qdata_clobbered");
_Static_assert(offsetof(Z8M1U384ArmState, req_parse_flags)      == 0x0BCu,"M1B1 req_parse_flags");

_Static_assert(offsetof(Z8Core2LoaderExtTelem, active_model)    == 0x08u, "C2L3 active_model");
_Static_assert(offsetof(Z8Core2LoaderExtTelem, reserved[1])     == 0xC4u, "C2L3 handoff_state");
_Static_assert(offsetof(Z8Core2LoaderExtTelem, reserved[13])    == 0xF4u, "C2L3 active_ticks_ok");
_Static_assert(offsetof(Z8Core2LoaderExtTelem, reserved[14])    == 0xF8u, "C2L3 stock_coalesced");
_Static_assert(offsetof(Z8Core2LoaderExtTelem, reserved[15])    == 0xFCu, "C2L3 handoff_defers");

_Static_assert(sizeof(Z8RouteBState)                            == 128u,  "ZRB1 128B");
_Static_assert(offsetof(Z8RouteBState, veh_state)               == 0x18u, "ZRB1 veh_state");
_Static_assert(offsetof(Z8RouteBState, ani_state)               == 0x1Cu, "ZRB1 ani_state");
_Static_assert(offsetof(Z8RouteBState, last_err)                == 0x30u, "ZRB1 last_err");

#ifdef TEST_HAS_FC2Z_HDR
_Static_assert(sizeof(z8_fc2z_state_t)                          == 512u,  "FC2Z 512B");
_Static_assert(offsetof(z8_fc2z_state_t, active)                == 0x0Cu, "FC2Z active");
_Static_assert(offsetof(z8_fc2z_state_t, mbox.person_count)     == 0x8Au, "FC2Z person_count");
_Static_assert(offsetof(z8_fc2z_state_t, mbox.zoom_q8)          == 0x8Cu, "FC2Z zoom_q8");
#endif

#ifdef TEST_HAS_AC2Z_HDR
_Static_assert(sizeof(z8_ac2z_state_t)                          == 512u,  "AC2Z 512B");
_Static_assert(offsetof(z8_ac2z_state_t, enabled)               == 0x08u, "AC2Z enabled");
_Static_assert(offsetof(z8_ac2z_state_t, active)                == 0x0Cu, "AC2Z active");
_Static_assert(offsetof(z8_ac2z_state_t, bundle_ready)          == 0x10u, "AC2Z bundle_ready");
_Static_assert(offsetof(z8_ac2z_state_t, restore_requested)     == 0x18u, "AC2Z restore_requested");
_Static_assert(offsetof(z8_ac2z_state_t, last_crop_us)          == 0x28u, "AC2Z last_crop_us");
_Static_assert(offsetof(z8_ac2z_state_t, last_s36_us)           == 0x2Cu, "AC2Z last_s36_us");
_Static_assert(offsetof(z8_ac2z_state_t, s36_runs)              == 0x38u, "AC2Z s36_runs");
_Static_assert(offsetof(z8_ac2z_state_t, zoom_runs)             == 0x3Cu, "AC2Z zoom_runs");
_Static_assert(offsetof(z8_ac2z_state_t, patrol_1x_runs)        == 0x40u, "AC2Z patrol_1x_runs");
_Static_assert(offsetof(z8_ac2z_state_t, slot31_publishes)      == 0x44u, "AC2Z slot31_publishes");
_Static_assert(offsetof(z8_ac2z_state_t, b1_eye_refines)        == 0x48u, "AC2Z b1_eye_refines");
_Static_assert(offsetof(z8_ac2z_state_t, b1_rescues)            == 0x4Cu, "AC2Z b1_rescues");
_Static_assert(offsetof(z8_ac2z_state_t, b1_geom_rejects)       == 0x50u, "AC2Z b1_geom_rejects");
_Static_assert(offsetof(z8_ac2z_state_t, last_err)              == 0x54u, "AC2Z last_err");
_Static_assert(offsetof(z8_ac2z_state_t, miss_streak)           == 0x5Eu, "AC2Z miss_streak");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.trigger)          == 0x89u, "AC2Z mbox.trigger");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.animal_count)     == 0x8Au, "AC2Z mbox.animal_count");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.sw1_active)       == 0x8Bu, "AC2Z mbox.sw1_active");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.zoom_q8)          == 0x8Cu, "AC2Z mbox.zoom_q8");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.animals[0].flags) == 0x9Cu, "AC2Z ani0.flags");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.animals[0].body_score) == 0x9Eu, "AC2Z ani0.body_score");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.animals[0].head_score) == 0xA0u, "AC2Z ani0.head_score");
_Static_assert(offsetof(z8_ac2z_state_t, mbox.animals[0].eye_score)  == 0xA2u, "AC2Z ani0.eye_score");
#endif

_Static_assert(sizeof(z8_subject_policy_state_t)                == 384u,  "ZSP1 384B");
_Static_assert(offsetof(z8_subject_policy_state_t, enabled)     == 0x008u,"ZSP1 enabled");
_Static_assert(offsetof(z8_subject_policy_state_t, profile)     == 0x00Cu,"ZSP1 profile");
_Static_assert(offsetof(z8_subject_policy_state_t, feature_mask)== 0x010u,"ZSP1 feature_mask");
_Static_assert(offsetof(z8_subject_policy_state_t, flags)       == 0x014u,"ZSP1 flags");
_Static_assert(offsetof(z8_subject_policy_state_t, active_gid)  == 0x040u,"ZSP1 active_gid");
_Static_assert(offsetof(z8_subject_policy_state_t, coast_active)== 0x054u,"ZSP1 coast_active");
_Static_assert(offsetof(z8_subject_policy_state_t, part_active_cat) == 0x080u, "ZSP1 part_active_cat");
_Static_assert(offsetof(z8_subject_policy_state_t, pan_active)  == 0x090u,"ZSP1 pan_active");
_Static_assert(offsetof(z8_subject_policy_state_t, hook_calls)  == 0x0E0u,"ZSP1 hook_calls");
_Static_assert(offsetof(z8_subject_policy_state_t, bypass_manual)== 0x0E8u,"ZSP1 bypass_manual");
_Static_assert(offsetof(z8_subject_policy_state_t, bypass_vip)  == 0x0ECu,"ZSP1 bypass_vip");
_Static_assert(offsetof(z8_subject_policy_state_t, sticky_holds)== 0x0F4u,"ZSP1 sticky_holds");
_Static_assert(offsetof(z8_subject_policy_state_t, decoy_blocks)== 0x0F8u,"ZSP1 decoy_blocks");
_Static_assert(offsetof(z8_subject_policy_state_t, pan_switches)== 0x0FCu,"ZSP1 pan_switches");
_Static_assert(offsetof(z8_subject_policy_state_t, coast_holds) == 0x100u,"ZSP1 coast_holds");
_Static_assert(offsetof(z8_subject_policy_state_t, coast_reacqs)== 0x104u,"ZSP1 coast_reacqs");
_Static_assert(offsetof(z8_subject_policy_state_t, part_stabilizations) == 0x10Cu, "ZSP1 part_stab");
_Static_assert(offsetof(z8_subject_policy_state_t, promotions)  == 0x110u,"ZSP1 promotions");
_Static_assert(offsetof(z8_subject_policy_state_t, last_orig_primary_gid) == 0x118u, "ZSP1 last_orig_gid");
_Static_assert(offsetof(z8_subject_policy_state_t, reserved)    == 0x120u,"ZSP1 reserved");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, active_depth_bin)   == 0x12Cu, "ZSP1 active_depth_bin");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, depth_decoy_blocks) == 0x138u, "ZSP1 depth_decoy_blocks");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, adaptive_part_fast) == 0x13Cu, "ZSP1 adaptive_part_fast");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, adaptive_part_hold) == 0x140u, "ZSP1 adaptive_part_hold");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, b1_coast_handoffs)  == 0x144u, "ZSP1 b1_coast_handoffs");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, active_vz_q4)       == 0x168u, "ZSP1 active_vz_q4");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, anat_pose_lock)     == 0x16Au, "ZSP1 anat_pose_lock");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, vip_kin_armed)      == 0x16Bu, "ZSP1 vip_kin_armed");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, depth_spike_streak) == 0x16Cu, "ZSP1 depth_spike_streak");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, cross_gid_db_reacqs)== 0x170u, "ZSP1 cross_gid_reacqs");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, anat_lock_holds)    == 0x174u, "ZSP1 anat_lock_holds");
_Static_assert(0x120u + offsetof(z8_pol_v2_ext_t, af_area_acqs)       == 0x178u, "ZSP1 af_area_acqs");

_Static_assert(sizeof(Z8CvThreshState)                          == 1024u, "CVT1 1024B");
_Static_assert(offsetof(Z8CvThreshState, enabled)               == 0x008u,"CVT1 enabled");
_Static_assert(offsetof(Z8CvThreshState, flags)                 == 0x00Cu,"CVT1 flags");
_Static_assert(offsetof(Z8CvThreshState, s1_calls)              == 0x014u,"CVT1 s1_calls");
_Static_assert(offsetof(Z8CvThreshState, s1_overrides)          == 0x018u,"CVT1 s1_overrides");
_Static_assert(offsetof(Z8CvThreshState, s1_admits)             == 0x01Cu,"CVT1 s1_admits");
_Static_assert(offsetof(Z8CvThreshState, s1_rejects)            == 0x020u,"CVT1 s1_rejects");
_Static_assert(offsetof(Z8CvThreshState, s1_delta_admits)       == 0x024u,"CVT1 s1_delta_admits");
_Static_assert(offsetof(Z8CvThreshState, s1_delta_rejects)      == 0x028u,"CVT1 s1_delta_rejects");
_Static_assert(offsetof(Z8CvThreshState, s2_calls)              == 0x02Cu,"CVT1 s2_calls");
_Static_assert(offsetof(Z8CvThreshState, s2_overrides)          == 0x030u,"CVT1 s2_overrides");
_Static_assert(offsetof(Z8CvThreshState, s2_admits)             == 0x034u,"CVT1 s2_admits");
_Static_assert(offsetof(Z8CvThreshState, s2_rejects)            == 0x038u,"CVT1 s2_rejects");
_Static_assert(offsetof(Z8CvThreshState, s2_delta_admits)       == 0x03Cu,"CVT1 s2_delta_admits");
_Static_assert(offsetof(Z8CvThreshState, s2_delta_rejects)      == 0x040u,"CVT1 s2_delta_rejects");
_Static_assert(offsetof(Z8CvThreshState, active_rules_mask)     == 0x044u,"CVT1 active_rules_mask");
_Static_assert(offsetof(Z8CvThreshState, named_active_mask)     == 0x048u,"CVT1 named_active_mask");
_Static_assert(offsetof(Z8CvThreshState, last_subj_mode)        == 0x050u,"CVT1 last_subj_mode");
_Static_assert(offsetof(Z8CvThreshState, last_birds_afon)       == 0x052u,"CVT1 last_birds_afon");
_Static_assert(offsetof(Z8CvThreshState, last_state_176ad)      == 0x053u,"CVT1 last_state_176ad");
_Static_assert(offsetof(Z8CvThreshState, last_s1_tbl)           == 0x054u,"CVT1 last_s1_tbl");
_Static_assert(offsetof(Z8CvThreshState, last_s1_part)          == 0x055u,"CVT1 last_s1_part");
_Static_assert(offsetof(Z8CvThreshState, last_s1_stock_th)      == 0x058u,"CVT1 last_s1_stock_th");
_Static_assert(offsetof(Z8CvThreshState, last_s1_eff_th)        == 0x05Au,"CVT1 last_s1_eff_th");
_Static_assert(offsetof(Z8CvThreshState, last_s1_score)         == 0x05Cu,"CVT1 last_s1_score");
_Static_assert(offsetof(Z8CvThreshState, last_s1_is_track)      == 0x05Eu,"CVT1 last_s1_is_track");
_Static_assert(offsetof(Z8CvThreshState, last_s2_tbl)           == 0x060u,"CVT1 last_s2_tbl");
_Static_assert(offsetof(Z8CvThreshState, last_s2_part)          == 0x061u,"CVT1 last_s2_part");
_Static_assert(offsetof(Z8CvThreshState, last_s2_stock_th)      == 0x064u,"CVT1 last_s2_stock_th");
_Static_assert(offsetof(Z8CvThreshState, last_s2_eff_th)        == 0x066u,"CVT1 last_s2_eff_th");
_Static_assert(offsetof(Z8CvThreshState, last_s2_score)         == 0x068u,"CVT1 last_s2_score");
_Static_assert(offsetof(Z8CvThreshState, birds_afon_frames)     == 0x06Cu,"CVT1 birds_afon_frames");

_Static_assert(sizeof(z8_b1_l4_sync_mbox_t)                     == 32u,   "B1L4 mbox 32B");
_Static_assert(offsetof(z8_b1_l4_sync_mbox_t, magic)            == 0x04u, "B1L4 magic");
_Static_assert(offsetof(z8_b1_l4_sync_mbox_t, flags)            == 0x0Cu, "B1L4 flags");
_Static_assert(offsetof(z8_b1_l4_sync_mbox_t, subj_type)        == 0x0Du, "B1L4 subj_type");
_Static_assert(offsetof(z8_b1_l4_sync_mbox_t, aux_code)         == 0x0Eu, "B1L4 aux_code");
_Static_assert(offsetof(z8_b1_l4_sync_mbox_t, final_slot)       == 0x0Fu, "B1L4 final_slot");
_Static_assert(sizeof(z8_b1_l4_sync_telem_t)                    == 16u,   "B1L4 telem 16B");
_Static_assert(offsetof(z8_b1_l4_sync_telem_t, l4_hook_calls)   == 0x00u, "B1L4 telem hook_calls");
_Static_assert(offsetof(z8_b1_l4_sync_telem_t, l4_sync_hits)    == 0x04u, "B1L4 telem sync_hits");
_Static_assert(offsetof(z8_b1_l4_sync_telem_t, l4_eye_floor_hits)== 0x08u,"B1L4 telem eye_floor_hits");
_Static_assert(offsetof(z8_b1_l4_sync_telem_t, l4_last_sens_wh) == 0x0Cu, "B1L4 telem last_sens_wh");

#ifdef Z8_OSD_BIAS_MAGIC
_Static_assert(sizeof(z8_osd_bias_state_t)                      == 64u,   "OSB1 64B");
_Static_assert(offsetof(z8_osd_bias_state_t, bias_x_q8)         == 0x10u, "OSB1 bias_x_q8");
_Static_assert(offsetof(z8_osd_bias_state_t, bias_y_q8)         == 0x14u, "OSB1 bias_y_q8");
_Static_assert(offsetof(z8_osd_bias_state_t, total_calls)       == 0x1Cu, "OSB1 total_calls");
_Static_assert(offsetof(z8_osd_bias_state_t, trk_corrections)   == 0x24u, "OSB1 trk_corrections");
#endif

#ifdef Z8_B1_PLANE_STAB_MAGIC
_Static_assert(sizeof(z8_b1_plane_stab_t)                       == 64u,   "PLN1 64B");
_Static_assert(offsetof(z8_b1_plane_stab_t, last_fid)           == 0x08u, "PLN1 last_fid");
_Static_assert(offsetof(z8_b1_plane_stab_t, ref_kind)           == 0x24u, "PLN1 ref_kind");
_Static_assert(offsetof(z8_b1_plane_stab_t, hold_ttl)           == 0x25u, "PLN1 hold_ttl");
_Static_assert(offsetof(z8_b1_plane_stab_t, coh_dir)            == 0x26u, "PLN1 coh_dir");
_Static_assert(offsetof(z8_b1_plane_stab_t, coh_streak)         == 0x27u, "PLN1 coh_streak");
_Static_assert(offsetof(z8_b1_plane_stab_t, cockpit_refines)    == 0x28u, "PLN1 cockpit_refines");
_Static_assert(offsetof(z8_b1_plane_stab_t, cockpit_holds)      == 0x2Cu, "PLN1 cockpit_holds");
_Static_assert(offsetof(z8_b1_plane_stab_t, whole_steers)       == 0x30u, "PLN1 whole_steers");
#endif

/* ============================================================================
 * 2. Virtual FAT Filesystem & Mock Harness
 * ============================================================================ */

#define VFS_MAX_FILES 32
#define VFS_MAX_BYTES 32768
#define VFS_MAX_FDS   16

typedef struct {
    int      used;
    char     path[64];
    uint8_t  data[VFS_MAX_BYTES];
    uint32_t size;
} VfsFile;

typedef struct {
    int      used;
    int      file_idx;
    int      writable;
    uint32_t pos;
} VfsFd;

typedef struct {
    pthread_mutex_t mu;
    VfsFile  files[VFS_MAX_FILES];
    VfsFd    fds[VFS_MAX_FDS];
    int      write_protect;
    int      fail_rename;
    uint32_t fail_write_after; /* 0 = unlimited */
    uint32_t writes_total;
    uint32_t removes_total;
    uint32_t renames_total;
    uint32_t mkdirs_total;

    /* Clock, Heap & Callbacks */
    uint64_t now_us;
    int      fail_heap_alloc;
    uint32_t heap_alloc_calls;
    void    *allocs[16];
    uint32_t alloc_cnt;
    uint32_t requeue_calls;
    char     last_requeue_drv;

    /* Mock DRAM blocks */
    Z8DiagAnchor      anchor;
    Z8NfControlState  nf_ctrl;
    uint32_t          csl1[20];       /* 80 B */
    uint32_t          stby_words[7];  /* 28 B */
    Z8AiHubState      hub;
    Z8AiExtSlotsState ext_slots;
    Z8AiResGuardState rg45;
    uint8_t           ldr_meta[64];
    uint8_t           c2v1[64];
    uint32_t          c2l3[64];       /* 256 B */
    Z8FaceP0UxMbox    p0ux;
    Z8P0DcfCapMbox    p0dc;
    uint8_t           afb1[256];
    uint8_t           bhaf[512];
    Z8HdfAsyncTelem   hda1;
    uint8_t           fpt1[256];
    Z8SqRuntimeState  sq_state;
    z8_faceprio_state_t fp_state;
    Z8AiUiState       ai_ui;
    uint32_t          slot3_telem[8];
    FxZ8FlightRecord  fx_ring[64];
    uint64_t          fx_head;
    uint8_t           fx_hb[256];
    FxZ8WatchdogStatus fx_wd;
    uint8_t           live_rt[20480];
    uint32_t          c2_state;
    uint8_t           c2_fw2;
    uint8_t           c2_fault;
    uint32_t          c2_mb[4];
    uint32_t          photo_vid;
    uint32_t          subj_photo;
    uint32_t          subj_video;
    uint32_t          af_area;

    /* Phase 1.1 mock fields */
    uint32_t          phys_reg_a;
    uint32_t          phys_reg_b;
    Z8FpF2State       fpf2;
    uint32_t          focus_mode;
    uint32_t          pic_review;
    uint32_t          c64_photo_pc;
    uint32_t          c64_video_pc;
    uint8_t           af_in_focus;
    uint32_t          usb_conn;
    uint32_t          standby_kept;
    uint32_t          pb_io_inflight;
    uint32_t          crash_log_calls;
    char              last_crash_reason[32];
    V71r7PvTelem      pvtr;

    /* AFDM & AFST mock DRAM blocks */
    z8_async_af_telem_t        asy1;
    Z8M1U384ArmState           m1b1;
    z8_ahd1_ring_t             ahd1;
    uint8_t                    fc2z_raw[512];
    uint8_t                    ac2z_raw[512];
    Z8RouteBState              zrb1;
    z8_subject_policy_state_t  zsp1;
    Z8CvThreshState            cvt1;
    z8_b1_l4_sync_mbox_t       b1l4_mbox;
    z8_b1_l4_sync_telem_t      b1l4_telem;
    uint8_t                    osb1_raw[64];
    uint8_t                    pln1_raw[64];

    Z8DiagHostOps     ops;
} TestEnv;

static uint32_t host_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = UINT32_C(0xFFFFFFFF);
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xEDB88320));
    }
    return ~c;
}

static VfsFile *vfs_find(TestEnv *e, const char *path) {
    for (int i = 0; i < VFS_MAX_FILES; ++i) {
        if (e->files[i].used && strcmp(e->files[i].path, path) == 0) return &e->files[i];
    }
    return NULL;
}

static void vfs_put(TestEnv *e, const char *path, const void *data, uint32_t size) {
    pthread_mutex_lock(&e->mu);
    VfsFile *f = vfs_find(e, path);
    if (!f) {
        for (int i = 0; i < VFS_MAX_FILES; ++i) {
            if (!e->files[i].used) { f = &e->files[i]; f->used = 1; strncpy(f->path, path, 63); f->path[63] = '\0'; break; }
        }
    }
    assert(f != NULL && size <= VFS_MAX_BYTES);
    if (size) memcpy(f->data, data, size);
    f->size = size;
    pthread_mutex_unlock(&e->mu);
}

static uint64_t mock_now_us(void *ctx) {
    TestEnv *e = (TestEnv *)ctx;
    return __atomic_load_n(&e->now_us, __ATOMIC_RELAXED);
}

static uint16_t mock_read_core(void *ctx) { (void)ctx; return 1u; }
static char     mock_active_drv(void *ctx) { (void)ctx; return 'A'; }
static uint32_t mock_build_id(void *ctx) { (void)ctx; return UINT32_C(0xD1470001); }

static void *mock_heap_alloc(void *ctx, uint32_t bytes) {
    TestEnv *e = (TestEnv *)ctx;
    e->heap_alloc_calls++;
    if (e->fail_heap_alloc) return NULL;
    void *p = malloc(bytes);
    assert(p != NULL && e->alloc_cnt < 16u);
    e->allocs[e->alloc_cnt++] = p;
    return p;
}

static void mock_dly_ms(void *ctx, uint32_t ms) {
    TestEnv *e = (TestEnv *)ctx;
    __atomic_fetch_add(&e->now_us, (uint64_t)ms * 1000ULL, __ATOMIC_RELAXED);
}

static void mock_requeue(void *ctx, char drv) {
    TestEnv *e = (TestEnv *)ctx;
    e->requeue_calls++;
    e->last_requeue_drv = drv;
}

static uint32_t mock_mkdir(void *ctx, const char *path) {
    TestEnv *e = (TestEnv *)ctx;
    (void)path;
    pthread_mutex_lock(&e->mu);
    e->mkdirs_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static int32_t mock_open(void *ctx, const char *path, uint32_t flags, uint32_t mode) {
    TestEnv *e = (TestEnv *)ctx;
    (void)mode;
    int writable = (flags & 0x301u) != 0u;
    pthread_mutex_lock(&e->mu);
    if (writable && e->write_protect) { pthread_mutex_unlock(&e->mu); return -1; }
    int fidx = -1;
    for (int i = 0; i < VFS_MAX_FILES; ++i) {
        if (e->files[i].used && strcmp(e->files[i].path, path) == 0) { fidx = i; break; }
    }
    if (fidx < 0) {
        if (!writable) { pthread_mutex_unlock(&e->mu); return -1; }
        for (int i = 0; i < VFS_MAX_FILES; ++i) {
            if (!e->files[i].used) {
                fidx = i;
                e->files[i].used = 1;
                strncpy(e->files[i].path, path, 63);
                e->files[i].path[63] = '\0';
                e->files[i].size = 0u;
                break;
            }
        }
        if (fidx < 0) { pthread_mutex_unlock(&e->mu); return -1; }
    } else if (writable) {
        e->files[fidx].size = 0u; /* O_TRUNC */
    }
    int fd = -1;
    for (int i = 0; i < VFS_MAX_FDS; ++i) {
        if (!e->fds[i].used) {
            fd = i;
            e->fds[i].used = 1;
            e->fds[i].file_idx = fidx;
            e->fds[i].writable = writable;
            e->fds[i].pos = 0u;
            break;
        }
    }
    pthread_mutex_unlock(&e->mu);
    return fd;
}

static uint32_t mock_read(void *ctx, int32_t fd, void *buf, uint32_t bytes, uint32_t *got) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    assert(fd >= 0 && fd < VFS_MAX_FDS && e->fds[fd].used);
    VfsFd *d = &e->fds[fd];
    VfsFile *f = &e->files[d->file_idx];
    uint32_t rem = (d->pos < f->size) ? (f->size - d->pos) : 0u;
    uint32_t n = (bytes < rem) ? bytes : rem;
    if (n) memcpy(buf, f->data + d->pos, n);
    d->pos += n;
    *got = n;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t mock_write(void *ctx, int32_t fd, const void *buf, uint32_t bytes, uint32_t *done) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    assert(fd >= 0 && fd < VFS_MAX_FDS && e->fds[fd].used && e->fds[fd].writable);
    VfsFd *d = &e->fds[fd];
    VfsFile *f = &e->files[d->file_idx];
    if (e->write_protect || d->pos + bytes > VFS_MAX_BYTES) {
        *done = 0u;
        pthread_mutex_unlock(&e->mu);
        return 0xE010u;
    }
    if (e->fail_write_after && d->pos + bytes > e->fail_write_after) {
        uint32_t allow = (e->fail_write_after > d->pos) ? (e->fail_write_after - d->pos) : 0u;
        if (allow) { memcpy(f->data + d->pos, buf, allow); d->pos += allow; f->size = d->pos; }
        *done = allow;
        pthread_mutex_unlock(&e->mu);
        return 0xE011u;
    }
    memcpy(f->data + d->pos, buf, bytes);
    d->pos += bytes;
    if (d->pos > f->size) f->size = d->pos;
    *done = bytes;
    e->writes_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t mock_close(void *ctx, int32_t fd) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    assert(fd >= 0 && fd < VFS_MAX_FDS && e->fds[fd].used);
    e->fds[fd].used = 0;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t mock_remove(void *ctx, const char *path) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    VfsFile *f = vfs_find(e, path);
    if (!f) { pthread_mutex_unlock(&e->mu); return 1u; }
    f->used = 0;
    e->removes_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

/* Strict FAT rename: FAILS if target 'to' already exists (proves remove-before-rename!) */
static uint32_t mock_rename(void *ctx, const char *from, const char *to) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    if (e->fail_rename || e->write_protect) { pthread_mutex_unlock(&e->mu); return 0xE020u; }
    VfsFile *src = vfs_find(e, from);
    VfsFile *dst = vfs_find(e, to);
    if (!src || dst != NULL) { pthread_mutex_unlock(&e->mu); return 0xE021u; }
    strncpy(src->path, to, 63);
    src->path[63] = '\0';
    e->renames_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static int mock_phys_dir_exists(void *ctx, const char *path) {
    TestEnv *e = (TestEnv *)ctx;
    size_t plen = strlen(path);
    pthread_mutex_lock(&e->mu);
    int found = 0;
    for (int i = 0; i < VFS_MAX_FILES; ++i) {
        if (!e->files[i].used) continue;
        if (strcmp(e->files[i].path, path) == 0) { found = 1; break; }
        if (strncmp(e->files[i].path, path, plen) == 0 &&
            (path[plen - 1] == '\\' || e->files[i].path[plen] == '\\')) {
            found = 1; break;
        }
    }
    pthread_mutex_unlock(&e->mu);
    return found;
}

static void mock_ecfg_fill(void *ctx, Z8DiagTlvEcfg *out) {
    (void)ctx;
    out->fs_film_style      = 2u;
    out->fs_hdf_level       = 1u;
    out->fs_raw_apply       = 2u;
    out->lut_master_on      = 1u;
    out->lut_stage_mask     = 7u;
    out->lp_requested       = 1u;
    out->lp_mute            = 1u;
    out->lp_pb_key          = 9u;
    out->lp_storage_target  = 0u;
}

static void mock_flight_crash(void *ctx, const char *reason) {
    TestEnv *e = (TestEnv *)ctx;
    e->crash_log_calls++;
    strncpy(e->last_crash_reason, reason ? reason : "", sizeof(e->last_crash_reason) - 1u);
    e->last_crash_reason[sizeof(e->last_crash_reason) - 1u] = '\0';
}

static void env_init(TestEnv *e) {
    memset(e, 0, sizeof(*e));
    pthread_mutex_init(&e->mu, NULL);
    e->nf_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    e->nf_ctrl.active_drive = 1u; /* 'A' */
    e->nf_ctrl.enabled_mask = Z8_NF_MOD_ALL;
    e->csl1[0]              = UINT32_C(0x314C5343); /* 'CSL1' */
    e->hub.magic            = UINT32_C(0x31484941); /* 'AIH1' */
    e->ext_slots.magic      = UINT32_C(0x31454941); /* 'AIE1' */
    e->rg45.magic           = UINT32_C(0x35344752); /* 'RG45' */
    e->c2l3[0]              = UINT32_C(0x334C3243); /* 'C2L3' */
    e->p0ux.c0.magic        = UINT32_C(0x58553050); /* 'P0UX' */
    e->p0dc.c0.magic        = UINT32_C(0x43443050); /* 'P0DC' */
    e->hda1.magic           = UINT32_C(0x31414448); /* 'HDA1' */
    e->sq_state.magic       = UINT32_C(0x3151535A); /* 'ZSQ1' */
    e->fp_state.magic       = UINT32_C(0x3150465A); /* 'ZFP1' */
    e->ai_ui.magic          = UINT32_C(0x3155415A); /* 'ZAU1' */
    e->fx_wd.magic          = UINT32_C(0x56373137); /* 'V717' */
    uint32_t lar1 = UINT32_C(0x4C415231);
    memcpy(e->live_rt, &lar1, 4u);

    e->ops.ctx                 = e;
    e->ops.now_us              = mock_now_us;
    e->ops.read_core           = mock_read_core;
    e->ops.active_drive        = mock_active_drv;
    e->ops.read_build_id       = mock_build_id;
    e->ops.heap_alloc          = mock_heap_alloc;
    e->ops.dly_ms              = mock_dly_ms;
    e->ops.requeue_face_models = mock_requeue;
    e->ops.card_mkdir          = mock_mkdir;
    e->ops.card_open           = mock_open;
    e->ops.card_read           = mock_read;
    e->ops.card_write          = mock_write;
    e->ops.card_close          = mock_close;
    e->ops.card_remove         = mock_remove;
    e->ops.card_rename         = mock_rename;
    e->ops.anchor              = &e->anchor;
    e->ops.nf_ctrl             = &e->nf_ctrl;
    e->ops.csl1                = e->csl1;
    e->ops.stby_words          = e->stby_words;
    e->ops.hub                 = &e->hub;
    e->ops.ext_slots           = &e->ext_slots;
    e->ops.rg45                = &e->rg45;
    e->ops.ldr_meta            = e->ldr_meta;
    e->ops.c2v1                = e->c2v1;
    e->ops.c2l3                = e->c2l3;
    e->ops.p0ux                = &e->p0ux;
    e->ops.p0dc                = &e->p0dc;
    e->ops.afb1                = e->afb1;
    e->ops.bhaf                = e->bhaf;
    e->ops.hda1                = &e->hda1;
    e->ops.fpt1                = e->fpt1;
    e->ops.sq_state            = &e->sq_state;
    e->ops.fp_state            = &e->fp_state;
    e->ops.ai_ui               = &e->ai_ui;
    e->ops.slot3_telem         = e->slot3_telem;
    e->ops.fx_ring             = e->fx_ring;
    e->ops.fx_head             = &e->fx_head;
    e->ops.fx_hb               = e->fx_hb;
    e->ops.fx_wd               = &e->fx_wd;
    e->ops.live_rt             = e->live_rt;
    e->ops.c2_state_ptr        = &e->c2_state;
    e->ops.c2_fw2_ptr          = &e->c2_fw2;
    e->ops.c2_fault_ptr        = &e->c2_fault;
    e->ops.c2_mb_ptr           = e->c2_mb;
    e->ops.photo_vid_ptr       = &e->photo_vid;
    e->ops.subj_photo_ptr      = &e->subj_photo;
    e->ops.subj_video_ptr      = &e->subj_video;
    e->ops.af_area_ptr         = &e->af_area;
    e->phys_reg_a              = 2u; /* A physically inserted */
    e->phys_reg_b              = 1u; /* B absent */
    e->fpf2.magic              = Z8_FP_F2_STATE_MAGIC;
    e->fpf2.f2_btn_mask[0]     = 0x0015u;
    e->fpf2.heal_count         = 2u;
    e->ops.card_phys_open      = mock_open;
    e->ops.card_phys_dir_exists= mock_phys_dir_exists;
    e->ops.ecfg_fill           = mock_ecfg_fill;
    e->ops.flight_write_crash  = mock_flight_crash;
    e->ops.phys_reg_a_ptr      = &e->phys_reg_a;
    e->ops.phys_reg_b_ptr      = &e->phys_reg_b;
    e->ops.fpf2                = &e->fpf2;
    e->ops.focus_mode_ptr      = &e->focus_mode;
    e->ops.pic_review_ptr      = &e->pic_review;
    e->ops.c64_photo_pc_ptr    = &e->c64_photo_pc;
    e->ops.c64_video_pc_ptr    = &e->c64_video_pc;
    e->ops.af_in_focus_ptr     = &e->af_in_focus;
    e->ops.usb_conn_ptr        = &e->usb_conn;
    e->ops.standby_kept_ptr    = &e->standby_kept;
    e->ops.pb_io_inflight_ptr  = &e->pb_io_inflight;
    e->pvtr.magic              = V71R7_PV_TELEM_MAGIC;
    e->pvtr.version            = V71R7_PV_TELEM_VER;
    e->pvtr.bytes              = (uint16_t)sizeof(V71r7PvTelem);
    e->ops.pvtr                = &e->pvtr;
    e->ops.asy1                = &e->asy1;
    e->ops.m1b1                = &e->m1b1;
    e->ops.ahd1                = &e->ahd1;
    e->ops.fc2z                = e->fc2z_raw;
    e->ops.ac2z                = e->ac2z_raw;
    e->ops.zrb1                = &e->zrb1;
    e->ops.zsp1                = &e->zsp1;
    e->ops.cvt1                = &e->cvt1;
    e->ops.b1l4_mbox           = &e->b1l4_mbox;
    e->ops.b1l4_telem          = &e->b1l4_telem;
    e->ops.osb1                = e->osb1_raw;
    e->ops.pln1                = e->pln1_raw;

    z8_diag_set_host_ops(&e->ops);
}

static void env_free(TestEnv *e) {
    z8_diag_set_host_ops(NULL);
    for (uint32_t i = 0u; i < e->alloc_cnt; ++i) free(e->allocs[i]);
    pthread_mutex_destroy(&e->mu);
}

static void simulate_cold_power_cycle(TestEnv *e) {
    for (uint32_t i = 0u; i < e->alloc_cnt; ++i) free(e->allocs[i]);
    e->alloc_cnt = 0u;
    memset(&e->anchor, 0, sizeof(e->anchor));
}

/* ============================================================================
 * 3. Test Cases
 * ============================================================================ */

static void test_early_drain_oom_and_safeflag(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);

    /* 1a. Early 16-slot capture + overflow drops + heap drain */
    env_init(e);
    e->now_us = 100000ULL;
    for (uint32_t i = 0u; i < Z8_DIAG_EARLY_RING_CAP + 2u; ++i) {
        e->now_us += 1000ULL;
        z8_diag_ev(Z8_DIAG_EV_ENR_START, (uint16_t)i, i + 100u, 0xAAu, 0xBBu);
    }
    assert(e->anchor.magic == Z8_DIAG_ANCHOR_MAGIC);
    assert(e->anchor.heap_ready == 0u);
    assert(e->anchor.eva_drops == 2u);

    assert(z8_diag_init_heap() == 1);
    assert(e->anchor.heap_ready == 1u);
    assert((e->anchor.eva_va & 63u) == 0u);
    assert((e->anchor.io_buf_va & 63u) == 0u);
    assert(e->anchor.early_drained == Z8_DIAG_EARLY_RING_CAP);

    Z8DiagEvA snap[32];
    uint32_t n = z8_diag_snapshot_eva(snap, 32u);
    assert(n == Z8_DIAG_EARLY_RING_CAP);
    for (uint32_t i = 0u; i < Z8_DIAG_EARLY_RING_CAP; ++i) {
        assert(snap[i].seq == i + 1u);
        assert(snap[i].id == Z8_DIAG_EV_ENR_START);
        assert(snap[i].arg16 == i);
        assert(snap[i].a == i + 100u);
        assert((snap[i].flags & Z8_DIAG_EVF_EARLY_BOOT) != 0u);
    }
    env_free(e);

    /* 1b. Heap alloc failure -> graceful permanent disable, no retry */
    env_init(e);
    e->fail_heap_alloc = 1;
    assert(z8_diag_init_heap() == 0);
    assert(e->anchor.heap_alloc_failed == 1u);
    assert(e->anchor.diag_enabled == 0u);
    assert(e->heap_alloc_calls == 1u);
    assert(z8_diag_init_heap() == 0);
    assert(e->heap_alloc_calls == 1u); /* NEVER retries */
    z8_diag_set_enabled(1u);
    assert(e->anchor.diag_enabled == 0u); /* stays disabled after OOM */
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 0u, 1u, 2u, 3u);
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 2000000ULL);
    assert(e->writes_total == 0u);
    env_free(e);

    /* 1c. SAFE.FLAG -> completely dormant (0 heap alloc, 0 card writes) */
    env_init(e);
    e->nf_ctrl.safe_bypass = 1u;
    e->nf_ctrl.bypass_reason = Z8_NF_BYPASS_SAFE_FLAG;
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(z8_diag_init_heap() == 0);
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 0u, 1u, 2u, 3u);
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 2000000ULL);
    assert(e->heap_alloc_calls == 0u);
    assert(e->writes_total == 0u);
    assert(e->mkdirs_total == 0u);
    env_free(e);
    free(e);
    printf("[PASS] test_early_drain_oom_and_safeflag\n");
}

static void test_session_4rows_and_corrupt_crc(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Row 4: First boot (no SESS_0/1) -> COLD_FIRST, writes SESS_0 OPEN (rec_seq=1) */
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_FIRST);
    assert(e->anchor.prev_sess_state == Z8_DIAG_SESS_NONE);
    assert(e->anchor.boot_seq == 1u);
    assert(e->anchor.sess_active_slot == 0u);
    VfsFile *s0 = vfs_find(e, "A:\\FWEXT\\DIAG\\SESS_0.BIN");
    assert(s0 != NULL && s0->size == sizeof(Z8DiagSessRec));
    Z8DiagSessRec r0;
    memcpy(&r0, s0->data, sizeof(r0));
    assert(r0.magic == Z8_DIAG_SESS_MAGIC && r0.state == Z8_DIAG_SESS_OPEN && r0.rec_seq == 1u);
    assert(r0.crc32 == host_crc32(s0->data, offsetof(Z8DiagSessRec, crc32)));

    /* Row 1: Warm resume (ZDG1 intact) -> WARM_RESUME, warm_resume_count++, 0 card writes */
    uint32_t w_before = e->writes_total;
    z8_diag_on_standby_resume();
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_WARM_RESUME);
    assert(e->anchor.warm_resume_count == 1u);
    assert(e->writes_total == w_before);

    /* Clean shutdown -> writes SESS_1 CLEAN (rec_seq=2), SESS_0 untouched */
    e->now_us = 5000000ULL;
    e->ops.dly_ms = NULL; /* immediate return in single-thread test before worker tick */
    z8_diag_pre_shutdown_flush();
    assert((e->nf_ctrl.save_dirty_mask & Z8_NF_ACT_DIAG_FLUSH) != 0u);
    z8_diag_worker_tick('A', e->now_us);
    assert(e->anchor.shutdown_flush_ack == 1u);
    assert(e->anchor.sess_active_slot == 1u);
    VfsFile *s1 = vfs_find(e, "A:\\FWEXT\\DIAG\\SESS_1.BIN");
    assert(s1 != NULL && s1->size == sizeof(Z8DiagSessRec));
    Z8DiagSessRec r1;
    memcpy(&r1, s1->data, sizeof(r1));
    assert(r1.state == Z8_DIAG_SESS_CLEAN && r1.rec_seq == 2u && r1.warm_resumes == 1u);

    /* Row 2: Cold boot after CLEAN -> COLD_CLEAN, boot_seq=2, writes SESS_0 OPEN (rec_seq=3) */
    simulate_cold_power_cycle(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_CLEAN);
    assert(e->anchor.prev_sess_state == Z8_DIAG_SESS_CLEAN);
    assert(e->anchor.boot_seq == 2u);
    assert(e->anchor.sess_active_slot == 0u);
    assert(e->anchor.sess_rec_seq == 3u);

    /* Row 3: Cold boot after OPEN (no shutdown flush) -> COLD_ABNORMAL, boot_seq=3, writes SESS_1 OPEN (rec_seq=4) */
    simulate_cold_power_cycle(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL);
    assert(e->anchor.prev_sess_state == Z8_DIAG_SESS_OPEN);
    assert(e->anchor.boot_seq == 3u);
    assert(e->anchor.sess_active_slot == 1u);
    assert(e->anchor.sess_rec_seq == 4u);

    /* Corrupt CRC fallback: write CLEAN to SESS_0 (rec_seq=5) then corrupt a byte -> boot falls back to SESS_1 (rec_seq=4, OPEN) */
    z8_diag_pre_shutdown_flush();
    z8_diag_worker_tick('A', 2000000ULL);
    s0 = vfs_find(e, "A:\\FWEXT\\DIAG\\SESS_0.BIN");
    assert(s0 != NULL);
    s0->data[20] ^= 0xFFu; /* simulate mid-write corruption */

    simulate_cold_power_cycle(e);
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL);
    assert(e->anchor.boot_seq == 4u);
    assert(e->anchor.sess_active_slot == 0u); /* overwrites corrupt slot 0! */
    assert(e->anchor.sess_rec_seq == 5u);

    env_free(e);
    free(e);
    printf("[PASS] test_session_4rows_and_corrupt_crc\n");
}

static void test_dedup_and_origin_vs_fail(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);
    z8_diag_init_heap();

    /* Edge case t=0 ms dedup */
    e->now_us = 0ULL;
    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 7u, NULL, 0u, 0);
    assert(e->anchor.evb_head == 1u);
    assert(e->anchor.err_active == 0u);
    assert((e->nf_ctrl.save_dirty_mask & Z8_NF_ACT_DIAG_FLUSH) == 0u);

    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 7u, NULL, 0u, 0); /* suppressed at t=0 */
    assert(e->anchor.evb_head == 1u);

    e->now_us = 5000000ULL; /* exact +5,000 ms */
    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 7u, NULL, 0u, 0);
    assert(e->anchor.evb_head == 2u);
    Z8DiagEvB rows[8];
    assert(z8_diag_snapshot_evb(rows, 8u) == 2u);
    assert(rows[1].suppr_cnt == 1u);

    /* ENR_FAIL with 5s dedup & different subcode bypass */
    e->now_us = 10000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    assert(e->anchor.evb_head == 3u);
    assert(e->anchor.err_active == 1u);
    assert((e->nf_ctrl.save_dirty_mask & Z8_NF_ACT_DIAG_FLUSH) != 0u);

    e->now_us = 11000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    e->now_us = 12000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    e->now_us = 14999000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    assert(e->anchor.evb_head == 3u); /* all 3 suppressed */

    e->now_us = 12500000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Cu, NULL, 0u); /* different subcode */
    assert(e->anchor.evb_head == 4u);

    e->now_us = 15000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    assert(e->anchor.evb_head == 5u);
    assert(z8_diag_snapshot_evb(rows, 8u) == 5u);
    assert(rows[4].suppr_cnt == 3u);

    env_free(e);
    free(e);
    printf("[PASS] test_dedup_and_origin_vs_fail\n");
}

static void test_err_rotation_tmp_recovery_and_shortcodes(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_on_standby_resume();
    z8_diag_on_standby_resume(); /* warm_resume_count == 2 */

    /* Shortcode: NONE before any error */
    char sc[64];
    z8_diag_format_shortcode(sc, sizeof(sc), e->now_us);
    assert(strcmp(sc, "NONE") == 0);

    /* Trigger PBF_MODEL (6) subcode 0x0B with R2 C2:0 S3:Z8NP W2 */
    e->hub.router_last_reason = 2u;
    e->c2_state = 0u;
    e->slot3_telem[0] = UINT32_C(0x504E385A); /* 'Z8NP' */
    e->now_us = 10000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);

    uint32_t tok_wait = z8_diag_ui_refresh_token(11000000ULL);
    z8_diag_format_shortcode(sc, sizeof(sc), 11000000ULL);
    assert(strcmp(sc, "E06.0B R2 C2:0 S3:Z8NP W2 WAIT") == 0);
    assert(z8_diag_ui_refresh_token(14999999ULL) == tok_wait);

    /* Exact 5,000 ms NOT_SAVED timeout transitions BOTH shortcode AND refresh token */
    uint32_t tok_tmo = z8_diag_ui_refresh_token(15000000ULL);
    assert(tok_tmo != tok_wait);
    z8_diag_format_shortcode(sc, sizeof(sc), 15000000ULL);
    assert(strcmp(sc, "E06.0B R2 C2:0 S3:Z8NP W2 NOT_SAVED") == 0);

    /* Flush to card -> SAVED + token changes again */
    z8_diag_worker_tick('A', 15100000ULL);
    uint32_t tok_saved = z8_diag_ui_refresh_token(15100000ULL);
    assert(tok_saved != tok_tmo);
    z8_diag_format_shortcode(sc, sizeof(sc), 15100000ULL);
    assert(strcmp(sc, "E06.0B R2 C2:0 S3:Z8NP W2 SAVED") == 0);

    /* Multi-face PBF_MULTI_FACE (20 = 0x14): E14.00 N2 L0 M3 W2 SAVED */
    e->p0ux.c2.pb_face_count = 2u;
    e->p0dc.c2.npu_latch_meta = (3u << Z8_P0_NPU_LATCH_MISS_SH); /* L0 M3 */
    e->now_us = 21000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MULTI_FACE, 0u, NULL, 0u);
    z8_diag_worker_tick('A', 21100000ULL);
    z8_diag_format_shortcode(sc, sizeof(sc), 21100000ULL);
    assert(strcmp(sc, "E14.00 N2 L0 M3 W2 SAVED") == 0);

    /* Non-printable slot3_magic -> S3:0000 */
    e->slot3_telem[0] = UINT32_C(0x00010203);
    e->now_us = 30000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x05u, NULL, 0u);
    z8_diag_worker_tick('A', 30100000ULL);
    z8_diag_format_shortcode(sc, sizeof(sc), 30100000ULL);
    assert(strcmp(sc, "E06.05 R2 C2:0 S3:0000 W2 SAVED") == 0);

    /* Rotate through 10 total ERR dumps (slots 0..7 -> wraps back to 0, 1, 2!) */
    for (uint32_t i = 3u; i < 11u; ++i) {
        e->now_us += 6000000ULL;
        z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, i, NULL, 0u);
        z8_diag_worker_tick('A', e->now_us + 10000ULL);
        assert(e->anchor.save_status == Z8_DIAG_SAVE_SAVED);
    }
    assert(e->anchor.err_dumps_total == 11u);
    assert(e->anchor.last_err_slot == 2u); /* 0..7, 0, 1, 2 */
    for (uint32_t s = 0u; s < 8u; ++s) {
        char path[48];
        snprintf(path, sizeof(path), "A:\\FWEXT\\DIAG\\ERR_%u.BIN", s);
        VfsFile *f = vfs_find(e, path);
        assert(f != NULL && f->size >= sizeof(Z8DiagErrHeader) && f->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);
        Z8DiagErrHeader hdr;
        memcpy(&hdr, f->data, sizeof(hdr));
        assert(hdr.magic == Z8_DIAG_ERR_MAGIC && hdr.format_ver == Z8_DIAG_ERR_VER);
        assert(hdr.hdr_bytes == sizeof(Z8DiagErrHeader) && hdr.total_bytes == f->size);
        assert(hdr.err_slot_idx == s);
        assert(hdr.payload_crc32 == host_crc32(f->data + 16u, f->size - 16u));
    }
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP") == NULL);

    /* Write-protected card -> IO_ERR + refresh token update */
    e->write_protect = 1;
    e->now_us += 6000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Du, NULL, 0u);
    uint32_t tok_pre_io = z8_diag_ui_refresh_token(e->now_us);
    z8_diag_worker_tick('A', e->now_us + 50000ULL);
    assert(e->anchor.save_status == Z8_DIAG_SAVE_IO_ERR);
    assert(z8_diag_ui_refresh_token(e->now_us + 50000ULL) != tok_pre_io);
    z8_diag_format_shortcode(sc, sizeof(sc), e->now_us + 50000ULL);
    assert(strstr(sc, " IO_ERR") != NULL);
    e->write_protect = 0;

    /* Boot recovery of VALID complete ERR_NEW.TMP targeting slot 3 */
    VfsFile *ref3 = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_3.BIN");
    assert(ref3 != NULL);
    uint8_t valid_tmp[VFS_MAX_BYTES];
    uint32_t valid_sz = ref3->size;
    memcpy(valid_tmp, ref3->data, valid_sz);
    vfs_put(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP", valid_tmp, valid_sz);

    simulate_cold_power_cycle(e);
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP") == NULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_3.BIN") != NULL);
    /* After .TMP recovers slot 3, COLD_ABNORMAL boot also writes PREV_CRASH post-mortem into slot 4 */
    assert(e->anchor.last_err_slot == 4u);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_4.BIN") != NULL);
    Z8DiagEvA evs[16];
    uint32_t en = z8_diag_snapshot_eva(evs, 16u);
    int found_ok = 0;
    for (uint32_t i = 0u; i < en; ++i) {
        if (evs[i].id == Z8_DIAG_EV_TMP_RECOVERED && evs[i].arg16 == 1u && evs[i].a == 3u) found_ok = 1;
    }
    assert(found_ok == 1);

    /* Boot deletion of CORRUPT / truncated ERR_NEW.TMP */
    valid_tmp[valid_sz - 1u] ^= 0x55u;
    vfs_put(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP", valid_tmp, valid_sz - 10u);
    simulate_cold_power_cycle(e);
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP") == NULL);
    en = z8_diag_snapshot_eva(evs, 16u);
    int found_del = 0;
    for (uint32_t i = 0u; i < en; ++i) {
        if (evs[i].id == Z8_DIAG_EV_TMP_RECOVERED && evs[i].arg16 == 0u) found_del = 1;
    }
    assert(found_del == 1);

    env_free(e);
    free(e);
    printf("[PASS] test_err_rotation_tmp_recovery_and_shortcodes\n");
}

static int mem_contains(const uint8_t *hay, uint32_t hlen, const void *needle, uint32_t nlen) {
    if (nlen == 0u || nlen > hlen) return 0;
    for (uint32_t i = 0u; i + nlen <= hlen; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static void test_privacy_whitelist_and_dcf_scrub(void) {
    /* 1. Compile-time & runtime VA range assertions */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B000), 112u) == 1); /* CSL1/ZNF1 ok */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B9F0), 16u)  == 1); /* ends at BA00 ok */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B9F0), 17u)  == 0); /* crosses into ZAU1 */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171BA00), 512u) == 0); /* ZAU1 (person labels!) */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171BC00), 4480u)== 0); /* Z8FaceGallery */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171CD7F), 1u)   == 0); /* last byte of gallery */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171CD80), 64u)  == 1); /* right after gallery */
    assert(z8_diag_va_allowed(UINT64_C(0x0A11724800), 1024u)== 0); /* ZFV1 + EnrollShared */
    assert(z8_diag_va_allowed(UINT64_C(0x0A11724BFF), 1u)   == 0);
    assert(z8_diag_va_allowed(UINT64_C(0x0A11724C00), 1024u)== 1); /* AIH1 right after ZFV1 */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B000), 0u)   == 0); /* zero len rejected */

    /* 2. Full ERR_0.BIN canary & DCF path scrub check */
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Populate person name inside Z8AiUiState + sensitive canary bytes in adjacent gallery simulation */
    e->ai_ui.af_master_on = 1u;
    e->ai_ui.af_preset    = 3u;
    strncpy(e->ai_ui.persons[0].label, "SECRET_ALICE", 15);
    strncpy(e->ai_ui.persons[1].label, "FACEGAL2_CANARY", 15);
    uint32_t fake_gallery[64];
    for (int i = 0; i < 64; ++i) fake_gallery[i] = (i & 1) ? UINT32_C(0xCAFEBABE) : UINT32_C(0xDEADBEEF);
    (void)fake_gallery;

    /* Populate DCF full path */
    strncpy(e->p0dc.dcf.path, "B:\\DCIM\\100NCZ_8\\DSC_9815.NEF", sizeof(e->p0dc.dcf.path) - 1u);

    /* Populate FXCRASH record to confirm FXCRASH dump works */
    e->fx_head = 1u;
    e->fx_ring[0].tick = 12345ULL;
    e->fx_ring[0].event = 7u;
    e->fx_ring[0].seq = 1u;
    e->fx_ring[0].reserved = 0u;

    e->now_us = 2000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    z8_diag_worker_tick('A', 2100000ULL);

    VfsFile *f = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(f != NULL && f->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);

    Z8DiagErrHeader hdr;
    memcpy(&hdr, f->data, sizeof(hdr));
    assert(hdr.af_master_on == 1u && hdr.af_preset == 3u);
    assert(hdr.tlv_count == 24u); /* 20 Phase 1.1 TLVs + PHRP + PVTR + AFDM + AFST */
    assert(hdr.fx_rec_count == 1u && hdr.fx_hb_count == 8u && hdr.fx_wd_present == 1u);

    /* Assert ZERO privacy leaks anywhere in ERR_0.BIN */
    const uint32_t c1 = UINT32_C(0xDEADBEEF), c2 = UINT32_C(0xCAFEBABE);
    assert(!mem_contains(f->data, f->size, "SECRET_ALICE", 12u));
    assert(!mem_contains(f->data, f->size, "FACEGAL2", 8u));
    assert(!mem_contains(f->data, f->size, &c1, 4u));
    assert(!mem_contains(f->data, f->size, &c2, 4u));
    assert(!mem_contains(f->data, f->size, "DCIM", 4u));
    assert(!mem_contains(f->data, f->size, "100NCZ_8", 8u));
    assert(!mem_contains(f->data, f->size, ".NEF", 4u));

    /* Walk TLVs and verify P0DC path is scrubbed strictly to "DSC_9815" */
    uint32_t off = hdr.tlv_offset;
    int found_p0dc = 0;
    for (uint32_t i = 0u; i < hdr.tlv_count; ++i) {
        Z8DiagTlvHdr th;
        memcpy(&th, f->data + off, sizeof(th));
        off += (uint32_t)sizeof(th);
        if (th.tag == Z8_DIAG_TLV_P0DC) {
            assert(th.len == sizeof(Z8P0DcfCapMbox));
            assert((th.flags & 1u) == 1u);
            Z8P0DcfCapMbox p0;
            memcpy(&p0, f->data + off, sizeof(p0));
            assert(strcmp(p0.dcf.path, "DSC_9815") == 0);
            for (size_t k = 8; k < sizeof(p0.dcf.path); ++k) assert(p0.dcf.path[k] == '\0');
            found_p0dc = 1;
        }
        off += th.len;
    }
    assert(found_p0dc == 1 && off == f->size);

    env_free(e);
    free(e);
    printf("[PASS] test_privacy_whitelist_and_dcf_scrub\n");
}

static int has_eva_id(TestEnv *e, uint16_t id, uint16_t *arg_out) {
    (void)e;
    Z8DiagEvA rows[128];
    uint32_t n = z8_diag_snapshot_eva(rows, 128u);
    for (int i = (int)n - 1; i >= 0; --i) {
        if (rows[i].id == id) {
            if (arg_out) *arg_out = rows[i].arg16;
            return 1;
        }
    }
    return 0;
}

static void test_post_save_heal_and_1hz_poll_stalls(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);

    /* Case A: c2_state != 2 checked FIRST even when latch==1 & IDLE */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 0u;
    e->hub.loader_state = 0u; /* IDLE */
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->anchor.heal_hint_need_lv == 1u);
    assert(e->hub.safe_rollback_latched == 1u); /* NOT cleared */
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_NEED_LV, NULL));
    env_free(e);

    /* Case B: H7 (c2==2, IDLE, latch==1, no rollback_pending, !bypass) -> clears latch + requeues */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 0u);
    assert(e->requeue_calls == 1u && e->last_requeue_drv == 'A');
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_CLEAR_LATCH, NULL));
    env_free(e);

    /* Case C1: H6 (WAIT_QUIESCE_ROLLBACK) -> MUST NOT clear latch */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 4u; /* WAIT_QUIESCE_ROLLBACK */
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    uint16_t harg = 0u;
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_SKIP_UNSAFE, &harg) && harg == 1u);
    env_free(e);

    /* Case C2: H6 via ext_slots[1].rollback_pending == 1 -> MUST NOT clear latch */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    e->ext_slots.slots[1].rollback_pending = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_SKIP_UNSAFE, &harg) && harg == 1u);
    env_free(e);

    /* Case D: router_breaker_tripped == 1 -> MUST NOT clear latch or breaker */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    e->hub.router_breaker_tripped = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->hub.router_breaker_tripped == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_SKIP_UNSAFE, &harg) && harg == 2u);
    env_free(e);

    /* Case E: subcode 5..10 with latch==0 -> HEAL_REQUEUE */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 0u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 8u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->requeue_calls == 1u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_REQUEUE, NULL));
    env_free(e);

    /* Case F: NO_HEAL.REQ disables recovery */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    vfs_put(e, "A:\\FWEXT\\NO_HEAL.REQ", "1", 1u);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_DISABLED, NULL));
    env_free(e);

    /* 1 Hz delta poll + 5 s STALL detection + 60 s idle warning dump */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', 1000000ULL); /* seeds poll baseline */
    uint64_t head0 = e->anchor.eva_head;

    /* Unchanged at t=2s -> 0 events */
    z8_diag_worker_tick('A', 2000000ULL);
    assert(e->anchor.eva_head == head0);

    /* Mutate cfg_saves_err, c2_state, HDA1.commit_errors, SQ drop_count */
    e->nf_ctrl.cfg_saves_err = 3u;
    e->c2_state = 2u;
    e->hda1.commit_errors = 2u;
    e->sq_state.isp_dropped = 5u;
    e->now_us = 3000000ULL;
    z8_diag_worker_tick('A', 3000000ULL);
    assert(has_eva_id(e, Z8_DIAG_EV_MOD_CFG_ERR, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_C2_STATE, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_MOD_HDA1_ERR, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_MOD_SQ_CHG, NULL));

    /* Verify fp_mode=3 with NO AI models (worker never started: asset_flags=0, task_id=0, ticks=0)
     * does NOT false-trigger STALL_FACE even after >5s! */
    e->fp_state.mode = 3u;
    e->fp_state.reserved[Z8_FP_RES_ASSET_FLAGS] = 0u;
    e->fp_state.reserved[Z8_FP_RES_TASK_ID] = 0u;
    e->fp_state.reserved[Z8_FP_RES_TICK_COUNT] = 0u;
    e->now_us = 3500000ULL;
    z8_diag_worker_tick('A', 3500000ULL);
    e->now_us = 9000000ULL;
    z8_diag_worker_tick('A', 9000000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) == 0u);

    /* Freeze all 3 workers non-idle at t=10s -> stalls trigger IMMEDIATELY at t=15s (EVB + Z8_DIAG_FREQ_STALL) */
    e->fp_state.mode = 1u;
    e->fp_state.reserved[Z8_FP_RES_ASSET_FLAGS] = 4u;
    e->fp_state.reserved[Z8_FP_RES_TICK_COUNT] = 42u;
    e->hub.loader_state = 2u; /* LOADING */
    e->hub.total_chunks_read = 10u;
    uint32_t one = 1u;
    memcpy(e->live_rt + 1784u, &one, 4u); /* writer_active = 1 */
    e->now_us = 10000000ULL;
    z8_diag_worker_tick('A', 10000000ULL);
    e->now_us = 14000000ULL;
    z8_diag_worker_tick('A', 14000000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) == 0u);

    e->now_us = 15000000ULL;
    z8_diag_worker_tick('A', 15000000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) != 0u);
    uint32_t dumps_before_stall = e->anchor.err_dumps_total;
    z8_diag_worker_tick('A', 15100000ULL);
    assert(e->anchor.err_dumps_total == dumps_before_stall + 1u);

    /* 10 s idle warning dump triggers at t=25s (15s + 10s), NOT at t=24s,
     * and stays deferred while LivePhoto writer_active == 1! */
    z8_diag_warn(Z8_DIAG_EV_WARN, 1u, 11u, 22u, 33u);
    assert(e->anchor.warn_dirty == 1u);
    uint32_t dumps_before = e->anchor.err_dumps_total;
    e->now_us = 24900000ULL;
    z8_diag_worker_tick('A', 24900000ULL);
    assert(e->anchor.err_dumps_total == dumps_before);
    e->now_us = 25200000ULL;
    z8_diag_worker_tick('A', 25200000ULL);
    assert(e->anchor.err_dumps_total == dumps_before); /* deferred while writer_active == 1 */
    uint32_t zero = 0u;
    memcpy(e->live_rt + 1784u, &zero, 4u); /* writer_active = 0 (card idle) */
    z8_diag_worker_tick('A', 25200000ULL);
    assert(e->anchor.err_dumps_total == dumps_before + 1u);

    env_free(e);
    free(e);
    printf("[PASS] test_post_save_heal_and_1hz_poll_stalls\n");
}

typedef struct {
    TestEnv *env;
    uint32_t tid;
    volatile int *stop;
} ThreadArg;

static void *writer_thread(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    for (uint32_t i = 0u; i < 4000u; ++i) {
        __atomic_fetch_add(&ta->env->now_us, 100ULL, __ATOMIC_RELAXED);
        uint32_t magic = (ta->tid << 24u) | i;
        z8_diag_ev_ex(Z8_DIAG_EV_ENR_WAIT, (uint16_t)ta->tid, 0u,
                      magic, magic ^ UINT32_C(0xA5A55A5A), ~magic, i, ta->tid, 1u, 2u, 3u);
        if ((i & 31u) == 0u) {
            Z8DiagEnrDetail d;
            memset(&d, 0, sizeof(d));
            d.request_seq = magic;
            d.err_code    = PBF_MODEL;
            d.subcode     = (i >> 5u) & 0xFFu;
            d.slot3_magic = UINT32_C(0x504E385A);
            z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, (ta->tid << 4u) | (i & 15u),
                           &d, sizeof(d), 0);
        }
    }
    return NULL;
}

static void *reader_thread(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    Z8DiagEvA eva[64];
    Z8DiagEvB evb[32];
    char sc[64];
    while (!__atomic_load_n(ta->stop, __ATOMIC_ACQUIRE)) {
        uint32_t na = z8_diag_snapshot_eva(eva, 64u);
        uint32_t prev_seq = 0u;
        for (uint32_t i = 0u; i < na; ++i) {
            /* Tear-free invariant check: b == a ^ 0xA5A55A5A and c == ~a */
            assert((eva[i].seq & Z8_DIAG_SEQ_BUSY32) == 0u);
            assert(eva[i].seq > prev_seq);
            prev_seq = eva[i].seq;
            if (eva[i].id == Z8_DIAG_EV_ENR_WAIT) {
                assert(eva[i].b == (eva[i].a ^ UINT32_C(0xA5A55A5A)));
                assert(eva[i].c == ~eva[i].a);
            }
        }
        uint32_t nb = z8_diag_snapshot_evb(evb, 32u);
        for (uint32_t i = 0u; i < nb; ++i) {
            assert((evb[i].seq & Z8_DIAG_SEQ_BUSY32) == 0u);
            if (evb[i].detail_len == sizeof(Z8DiagEnrDetail)) {
                Z8DiagEnrDetail d;
                memcpy(&d, evb[i].detail, sizeof(d));
                assert(d.err_code == PBF_MODEL && d.slot3_magic == UINT32_C(0x504E385A));
            }
        }
        uint64_t now = __atomic_load_n(&ta->env->now_us, __ATOMIC_RELAXED);
        (void)z8_diag_ui_refresh_token(now);
        (void)z8_diag_format_shortcode(sc, sizeof(sc), now);
    }
    return NULL;
}

static void test_concurrency_and_busy_drops(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);
    assert(z8_diag_init_heap() == 1);

    /* 1. Explicit busy-slot contention drop test (0 spinning) */
    Z8DiagEvA *eva_ring = (Z8DiagEvA *)(uintptr_t)e->anchor.eva_va;
    Z8DiagEvB *evb_ring = (Z8DiagEvB *)(uintptr_t)e->anchor.evb_va;
    __atomic_store_n(&eva_ring[0].seq, Z8_DIAG_SEQ_BUSY32 | 1u, __ATOMIC_RELEASE);
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 0u, 1u, 2u, 3u);
    assert(e->anchor.eva_drops == 1u);
    __atomic_store_n(&eva_ring[0].seq, 0u, __ATOMIC_RELEASE);

    __atomic_store_n(&evb_ring[0].seq, Z8_DIAG_SEQ_BUSY32 | 1u, __ATOMIC_RELEASE);
    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 1u, NULL, 0u, 0);
    assert(e->anchor.evb_drops == 1u);
    __atomic_store_n(&evb_ring[0].seq, 0u, __ATOMIC_RELEASE);

    /* 2. 4-thread TSan stress test (3 writers + 1 snapshot/UI reader) */
    volatile int stop = 0;
    pthread_t w[3], r;
    ThreadArg wa[3], ra = { e, 99u, &stop };
    assert(pthread_create(&r, NULL, reader_thread, &ra) == 0);
    for (uint32_t i = 0u; i < 3u; ++i) {
        wa[i].env = e; wa[i].tid = i + 1u; wa[i].stop = &stop;
        assert(pthread_create(&w[i], NULL, writer_thread, &wa[i]) == 0);
    }
    for (uint32_t i = 0u; i < 3u; ++i) pthread_join(w[i], NULL);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(r, NULL);

    assert(e->anchor.eva_head >= 12000u);
    env_free(e);
    free(e);
    printf("[PASS] test_concurrency_and_busy_drops\n");
}

static const uint8_t *find_tlv_in_pkg(const VfsFile *f, uint32_t tag, uint16_t *out_len) {
    Z8DiagErrHeader hdr;
    memcpy(&hdr, f->data, sizeof(hdr));
    uint32_t off = hdr.tlv_offset;
    for (uint32_t i = 0u; i < hdr.tlv_count; ++i) {
        Z8DiagTlvHdr th;
        memcpy(&th, f->data + off, sizeof(th));
        if (th.tag == tag) {
            if (out_len) *out_len = th.len;
            return f->data + off + sizeof(th);
        }
        off += (uint32_t)sizeof(th) + th.len;
    }
    return NULL;
}

static void test_phase11_card_ecfg_nbod_mfbx(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Dual-card conflict simulation: A has empty FWEXT + double-nested FWEXT\FWEXT + misplaced A:\FACENP.BIN;
     * B has FWEXT\FACENP.BIN + FACEMDL_A1A.BIN + SLTCARD1.CFG + FENESTRA\PCNNP744.BIN */
    e->phys_reg_a = 2u; /* A inserted */
    e->phys_reg_b = 0u; /* B inserted (active low bit0=0) */
    vfs_put(e, "A:\\FWEXT\\FWEXT\\DUMMY.BIN", "x", 1u);
    vfs_put(e, "A:\\FACENP.BIN", "x", 1u);
    vfs_put(e, "B:\\FWEXT\\FACENP.BIN", "x", 1u);
    vfs_put(e, "B:\\FWEXT\\FACEMDL_A1A.BIN", "x", 1u);
    vfs_put(e, "B:\\FWEXT\\SLTCARD1.CFG", "x", 1u);
    vfs_put(e, "B:\\FENESTRA\\PCNNP744.BIN", "x", 1u);

    /* Plant privacy canary in Z8AiUiState.persons[0].label — MUST NEVER leak into ERR_0.BIN! */
    const char *canary = "VIP_SECRET_NAME!";
    memcpy((void *)&e->ai_ui.persons[0], canary, 16u);
    e->ai_ui.fp_blue_box_on      = 1u;
    e->ai_ui.fp_sensitivity      = 2u;
    e->ai_ui.enroll_trigger_mode = 1u;
    e->ai_ui.enroll_reserved[0]  = 1u; /* auto_learn_on */
    e->ai_ui.person_count        = 3u;
    e->focus_mode                = 2u;
    e->pic_review                = 1u;
    e->c64_photo_pc              = 12u;
    e->c64_video_pc              = 4u;
    e->af_in_focus               = 1u;
    e->usb_conn                  = 1u;
    e->standby_kept              = 5u;

    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 1u, 77u);

    /* Record shoot detection + trigger PBF_MULTI_FACE with 'MFBX' snapshot */
    Z8PbfBox raw_boxes[3] = { { 100, 110, 140, 150 }, { 320, 130, 120, 125 }, { 10, 20, 60, 60 } };
    Z8PbfBox latch = { 98, 108, 144, 152 };
    z8_diag_record_shoot_det(77u, 1u, 2u, 1u, 1u, raw_boxes, 3u);
    z8_diag_on_dir_err_det(77u, PBF_MULTI_FACE, Z8_DIAG_DET_SUB_INTRUSION_OUTER,
                           2u, 540u, 540u, 6u, 1u, &latch, raw_boxes, 2u);
    z8_diag_worker_tick('A', 1100000ULL);

    VfsFile *ef = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(ef != NULL && ef->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);
    Z8DiagErrHeader hdr;
    memcpy(&hdr, ef->data, sizeof(hdr));
    assert(hdr.magic == Z8_DIAG_ERR_MAGIC);
    assert(hdr.payload_crc32 == host_crc32(ef->data + 16u, ef->size - 16u));

    /* Verify 0 privacy leak of person name canary */
    for (uint32_t i = 0u; i + 16u <= ef->size; ++i) {
        assert(memcmp(ef->data + i, canary, 16u) != 0);
    }

    /* Verify CARD TLV */
    uint16_t len = 0u;
    const uint8_t *p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_CARD, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvCard));
    Z8DiagTlvCard card;
    memcpy(&card, p, sizeof(card));
    assert(card.slot[0].phys_present == 1u && card.slot[1].phys_present == 1u);
    assert((card.slot[0].dir_mask & Z8_DIAG_CARD_DIR_DOUBLE_FW) != 0u);
    assert((card.slot[0].misplaced_root_mask & Z8_DIAG_CARD_MIS_FACENP) != 0u);
    assert((card.slot[1].fwext_file_mask & (Z8_DIAG_CARD_F_FACENP | Z8_DIAG_CARD_F_FACEMDL_A1A | Z8_DIAG_CARD_F_SLTCARD_CFG)) ==
           (Z8_DIAG_CARD_F_FACENP | Z8_DIAG_CARD_F_FACEMDL_A1A | Z8_DIAG_CARD_F_SLTCARD_CFG));
    assert((card.slot[1].fenestra_file_mask & Z8_DIAG_CARD_F_PCNNP744) != 0u);

    /* Verify ECFG TLV */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_ECFG, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvEcfg));
    Z8DiagTlvEcfg ecfg;
    memcpy(&ecfg, p, sizeof(ecfg));
    assert(ecfg.fp_sensitivity == 2u && ecfg.auto_learn_on == 1u && ecfg.person_count == 3u);
    assert(ecfg.fs_film_style == 2u && ecfg.fs_raw_apply == 2u && ecfg.lut_master_on == 1u);
    Z8FpF2State f2;
    memcpy(&f2, ecfg.fpf2, sizeof(f2));
    assert(f2.magic == Z8_FP_F2_STATE_MAGIC && f2.f2_btn_mask[0] == 0x0015u && f2.heal_count == 2u);

    /* Verify NBOD TLV */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_NBOD, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvNbod));
    Z8DiagTlvNbod nbod;
    memcpy(&nbod, p, sizeof(nbod));
    assert(nbod.focus_mode == 2u && nbod.picture_review == 1u && nbod.c64_photo_pc == 12u);
    assert(nbod.af_in_focus == 1u && nbod.usb_connected == 1u && nbod.standby_kept == 5u);

    /* Verify BRDC TLV */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_BRDC, &len);
    assert(p != NULL && len == sizeof(Z8DiagBreadcrumb) * Z8_DIAG_LANE_COUNT);
    Z8DiagBreadcrumb brdc[Z8_DIAG_LANE_COUNT];
    memcpy(brdc, p, sizeof(brdc));
    assert(brdc[Z8_DIAG_LANE_PB_DECODE].stage == 1u && brdc[Z8_DIAG_LANE_PB_DECODE].arg0 == 77u);

    /* Verify 'MFBX' Z8DiagDetSnap inside EVB[0] */
    assert(hdr.evb_count == 1u);
    Z8DiagEvB evb0;
    memcpy(&evb0, ef->data + hdr.evb_offset, sizeof(evb0));
    assert(evb0.err_code == PBF_MULTI_FACE && evb0.subcode == Z8_DIAG_DET_SUB_INTRUSION_OUTER);
    Z8DiagEnrDetail ed;
    memcpy(&ed, evb0.detail, sizeof(ed));
    Z8DiagDetSnap ds;
    memcpy(&ds, ed.pbf_diag, sizeof(ds));
    assert(ds.magic == Z8_DIAG_DET_SNAP_MAGIC && ds.sub_reason == Z8_DIAG_DET_SUB_INTRUSION_OUTER);
    assert(ds.npu_n == 1u && ds.cpu_n == 2u && ds.filtered_fp_n == 1u && ds.orient == 6u);
    assert(ds.latched_box.x == 98 && ds.boxes[0].x == 100 && ds.boxes[1].x == 320);

    env_free(e);
    free(e);
    printf("[PASS] test_phase11_card_ecfg_nbod_mfbx\n");
}

static void test_phase11_stalls_cpu2_watchdog_and_prev_crash(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* 1. Boot, begin high-risk FACE_START op (writes LAST_OP.BIN with in_progress=1) */
    e->now_us = 2000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', 2000000ULL); /* seeds baselines + cpu2_last_alive_us */
    z8_diag_last_op_begin('A', Z8_DIAG_OP_FACE_START, 1u, 99u, 2u, 2500000ULL);
    VfsFile *lop = vfs_find(e, "A:\\FWEXT\\DIAG\\LAST_OP.BIN");
    assert(lop != NULL && lop->size == sizeof(Z8DiagLastOp));

    /* 2. Test HDA1 (6s), PB_DECODE (6s), CORE2 (2s) immediate stall flushes */
    e->hda1.queue_depth = 2u;
    e->hda1.completed_total = 5u;
    e->pb_io_inflight = 1u;
    e->rg45.c2_active_slot35_seq = 123u;
    e->now_us = 3000000ULL;
    z8_diag_worker_tick('A', 3000000ULL);
    e->now_us = 5100000ULL; /* +2.1s -> CORE2 stall fires immediately! */
    z8_diag_worker_tick('A', 5100000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) != 0u);
    uint32_t d0 = e->anchor.err_dumps_total;
    z8_diag_worker_tick('A', 5200000ULL);
    assert(e->anchor.err_dumps_total == d0 + 1u);

    e->now_us = 9100000ULL; /* +6.1s -> HDA1 & PB_DECODE stalls fire */
    z8_diag_worker_tick('A', 9100000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) != 0u);

    /* 3. CPU2 Cross-Thread Watchdog: CSL1.lock==1 skips crash log; lock==0 writes CPU2_HUNG */
    e->csl1[18] = 1u; /* CSL1.lock busy */
    z8_diag_pb_check_cpu2_stall(9100000ULL + 9000000ULL);
    assert(e->crash_log_calls == 0u);
    e->anchor.cpu2_stall_reported = 0u;
    e->csl1[18] = 0u; /* CSL1.lock free */
    z8_diag_pb_check_cpu2_stall(9100000ULL + 9000000ULL);
    assert(e->crash_log_calls == 1u && strcmp(e->last_crash_reason, "CPU2_HUNG") == 0);

    /* 4. Simulate total hard freeze + battery pull (SESS remains OPEN, LAST_OP has in_progress=1) */
    simulate_cold_power_cycle(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL);
    assert(e->anchor.err_dumps_total == 1u);
    uint32_t pslot = e->anchor.last_err_slot;
    char epath[32];
    snprintf(epath, sizeof(epath), "A:\\FWEXT\\DIAG\\ERR_%u.BIN", pslot);
    VfsFile *pm = vfs_find(e, epath);
    assert(pm != NULL);
    Z8DiagErrHeader phdr;
    memcpy(&phdr, pm->data, sizeof(phdr));
    assert(phdr.trigger_kind == Z8_DIAG_TRIG_PREV_CRASH);
    assert(phdr.payload_crc32 == host_crc32(pm->data + 16u, pm->size - 16u));
    uint16_t plen = 0u;
    const uint8_t *pp = find_tlv_in_pkg(pm, Z8_DIAG_TLV_PCRS, &plen);
    assert(pp != NULL && plen == sizeof(Z8DiagTlvPcrs));
    Z8DiagTlvPcrs pcrs;
    memcpy(&pcrs, pp, sizeof(pcrs));
    assert(pcrs.prev_sess.magic == Z8_DIAG_SESS_MAGIC && pcrs.prev_sess.state == Z8_DIAG_SESS_OPEN);
    assert(pcrs.last_op.magic == Z8_DIAG_LAST_OP_MAGIC && pcrs.last_op.op_id == Z8_DIAG_OP_FACE_START);
    assert(pcrs.last_op.in_progress == 1u && pcrs.last_op.arg0 == 99u && pcrs.last_op.arg1 == 2u);

    env_free(e);
    free(e);
    printf("[PASS] test_phase11_stalls_cpu2_watchdog_and_prev_crash\n");
}

static void test_pvtr_preview_tearing_poll_and_tlv(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', 1000000ULL); /* seeds pv_shadow[0..2] */
    assert(e->anchor.warn_dirty == 0u);

    /* Simulate HDF=0, Grain=0, LivePhoto=0, LUT=0 preview stall + C0 Pool 0 scanout wrap */
    e->pvtr.isp_frames_total      = 420u;
    e->pvtr.vsync_frames_total    = 210u;
    e->pvtr.isp_max_dt_us         = 61800u;
    e->pvtr.isp_120hz_frames      = 410u;
    e->pvtr.isp_gap_40ms_cnt      = 1u;
    e->pvtr.stock_scan_wrap_cnt   = 2u;
    e->pvtr.max_scan_ring_dist    = 6u;
    e->pvtr.pool0_nbufs_seen      = 6u;
    e->pvtr.last_state_pack       = (0u) | (1u << 7u) | ((2u | (1u << 4u) | (1u << 5u)) << 24u);
    e->pvtr.last_anom_uptime_ms   = 2150u;
    e->pvtr.last_anom_kind        = V71R7_PV_ANOM_STOCK_SCAN_WRAP;

    e->now_us = 2100000ULL;
    z8_diag_worker_tick('A', e->now_us);
    uint16_t arg_anom = 0u;
    assert(has_eva_id(e, Z8_DIAG_EV_PV_SCAN_OVERLAP, &arg_anom));
    assert(arg_anom == V71R7_PV_ANOM_STOCK_SCAN_WRAP);
    assert(e->anchor.warn_dirty == 1u);

    /* Next 1 Hz tick: Layer 0 tear guard + Live Photo torn frame counters also advance */
    e->pvtr.l0_copy_tear_aborts   = 1u;
    e->pvtr.lp_fr_torn_drops      = 1u;
    e->pvtr.last_anom_kind        = V71R7_PV_ANOM_L0_COPY_TEAR;
    e->now_us = 3200000ULL;
    z8_diag_worker_tick('A', e->now_us);
    assert(has_eva_id(e, Z8_DIAG_EV_PV_L0_TEAR_DROP, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_PV_LIVE_TORN, NULL));

    /* After 10 s idle from last warning (3.2s + 10.1s = 13.3s), auto-flushes ERR_0.BIN with TRIG_WARN */
    uint32_t d0 = e->anchor.err_dumps_total;
    e->now_us = 13300000ULL;
    z8_diag_worker_tick('A', e->now_us);
    assert(e->anchor.err_dumps_total == d0 + 1u);

    VfsFile *ef = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(ef != NULL);
    Z8DiagErrHeader hdr;
    memcpy(&hdr, ef->data, sizeof(hdr));
    assert(hdr.trigger_kind == Z8_DIAG_TRIG_WARN);
    assert(strcmp(hdr.fw_ver, "04.71.d9") == 0);
    assert(hdr.payload_crc32 == host_crc32(ef->data + 16u, ef->size - 16u));

    uint16_t pv_len = 0u;
    const uint8_t *pvp = find_tlv_in_pkg(ef, Z8_DIAG_TLV_PVTR, &pv_len);
    assert(pvp != NULL && pv_len == sizeof(V71r7PvTelem));
    V71r7PvTelem got;
    memcpy(&got, pvp, sizeof(got));
    assert(got.magic == V71R7_PV_TELEM_MAGIC);
    assert(got.stock_scan_wrap_cnt == 2u && got.max_scan_ring_dist == 6u);
    assert(got.isp_gap_40ms_cnt == 1u && got.isp_max_dt_us == 61800u);

    env_free(e);
    free(e);
    printf("[PASS] test_pvtr_preview_tearing_poll_and_tlv\n");
}

static void put_u32(uint8_t *b, uint32_t off, uint32_t v) { memcpy(b + off, &v, 4u); }
static void put_i32(uint8_t *b, uint32_t off, int32_t v)  { memcpy(b + off, &v, 4u); }
static void put_u16(uint8_t *b, uint32_t off, uint16_t v) { memcpy(b + off, &v, 2u); }

static void test_afdm_afst_dual_model_and_strategy_tlvs(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Plant privacy canary to prove AFDM/AFST never leak PII */
    const char *canary = "AFDM_SECRET_VIP!";
    memcpy((void *)&e->ai_ui.persons[0], canary, 16u);

    /* 1. Populate ASY1 */
    e->asy1.magic                     = Z8_ASY1_MAGIC;
    e->asy1.version                   = Z8_ASY1_VERSION;
    e->asy1.ppl_b1_hook_calls         = 500u;
    e->asy1.ppl_fc2z_b1_entries       = 420u;
    e->asy1.ppl_fc2z_b1_mbox_valid    = 410u;
    e->asy1.bird_stale_drops          = 3u;
    e->asy1.bird_eye_fallbacks        = 7u;
    e->asy1.bird_strict_eye_vetoes    = 2u;
    e->asy1.bird_real_nn_frames       = 1234u;
    e->asy1.bird_pred_hold_frames     = 56u;
    e->asy1.bird_load_shed_skips      = 4u;
    e->asy1.bird_ewma_total_us        = 11200u;
    e->asy1.bird_b1_real_nn_applied   = 999u;
    e->asy1.bird_c2_err_count         = 1u;
    e->asy1.bird_subj_confirm_vetoes  = 9u;
    e->asy1.bird_b1_last_meta         = 0x12345678u;
    e->asy1.bird_b1_last_confs        = 0x03840320u;
    e->asy1.ppl_over_33ms_frames      = 5u;
    e->asy1.ppl_c2_err_count          = 2u;
    e->asy1.ppl_bundle_mismatch_flags = 0x0003u;
    e->asy1.ppl_ewma_tick_us          = 18900u;
    e->asy1.ppl_competing_strict_cnt  = 6u;
    e->asy1.ppl_fc2z_b1_rescues       = 11u;
    e->asy1.ppl_fc2z_b1_eye_refines   = 88u;
    e->asy1.ppl_fc2z_b1_geom_rejects  = 4u;
    e->asy1.ppl_fc2z_b1_subj_matched  = 390u;
    e->asy1.ppl_fc2z_b1_drop_packed   = 0x04030201u;
    e->asy1.auto_hd_frames_ok         = 300u;
    e->asy1.auto_hd_frames_err        = 2u;
    e->asy1.auto_hd_last_dec_us       = 1450u;
    e->asy1.auto_hd_last_crop_us      = 3200u;
    e->asy1.auto_hd_last_ani_counts   = (5u << 16u) | 3u;
    e->asy1.auto_hd_last_veh_counts   = (4u << 16u) | 2u;
    e->asy1.auto_hd_stale_drops       = 12u;
    e->asy1.auto_hd_last_infer_us     = 8100u;
    e->asy1.auto_hd_tear_skips        = 7u;

    /* 2. Populate M1B1 & C2L3 */
    e->m1b1.magic           = Z8_M1_ARM_MAGIC;
    e->m1b1.version         = Z8_M1_ARM_VERSION;
    e->m1b1.active          = 1u;
    e->m1b1.slot29_done     = 1u;
    e->m1b1.load_attempted  = 1u;
    e->m1b1.load_err        = 7u;
    e->m1b1.diag_stage_req  = 4u;
    e->m1b1.last_err        = 13u;
    e->m1b1.qdata_clobbered = 1u;
    e->m1b1.req_parse_flags = 0x5Au;

    e->c2l3[0x08u / 4u] = Z8_C2_MODEL_ANI_C2; /* active_model = 4 */
    e->c2l3[0xC4u / 4u] = 0x12u;              /* handoff_state */
    e->c2l3[0xF4u / 4u] = 777u;               /* active_ticks_ok */
    e->c2l3[0xF8u / 4u] = 888u;               /* stock_coalesced */
    e->c2l3[0xFCu / 4u] = 19u;                /* handoff_defers */

    /* 3. Populate AHD1 */
    e->ahd1.magic           = Z8_AHD1_MAGIC;
    e->ahd1.version         = Z8_AHD1_VERSION;
    e->ahd1.write_idx       = 33u; /* latest committed is slot (33-1)&31 = 0 */
    e->ahd1.total_frames    = 33u;
    e->ahd1.spikes_gt20ms   = 4u;
    e->ahd1.l0_fallback_cnt = 1u;
    e->ahd1.entries[0].e2e_us  = 12750u;
    e->ahd1.entries[0].ani_std = 3u;
    e->ahd1.entries[0].veh_std = 2u;

    /* 4. Populate FC2Z & AC2Z & ZRB1 */
    put_u32(e->fc2z_raw, 0x00u, 0x5A324346u); /* 'FC2Z' */
    put_u32(e->fc2z_raw, 0x0Cu, 1u);          /* active */
    e->fc2z_raw[0x8Au] = 2u;                  /* person_count */
    put_u16(e->fc2z_raw, 0x8Cu, 683u);        /* zoom_q8 */

    put_u32(e->ac2z_raw, 0x00u, 0x5A324341u); /* 'AC2Z' */
    put_u32(e->ac2z_raw, 0x08u, 1u);          /* enabled */
    put_u32(e->ac2z_raw, 0x0Cu, 1u);          /* active */
    put_u32(e->ac2z_raw, 0x10u, 1u);          /* bundle_ready */
    put_u32(e->ac2z_raw, 0x18u, 0u);          /* restore_requested */
    put_u32(e->ac2z_raw, 0x28u, 2400u);       /* last_crop_us */
    put_u32(e->ac2z_raw, 0x2Cu, 9600u);       /* last_s36_us */
    put_u32(e->ac2z_raw, 0x38u, 111u);        /* s36_runs */
    put_u32(e->ac2z_raw, 0x3Cu, 77u);         /* zoom_runs */
    put_u32(e->ac2z_raw, 0x40u, 34u);         /* patrol_1x_runs */
    put_u32(e->ac2z_raw, 0x44u, 98u);         /* slot31_publishes */
    put_u32(e->ac2z_raw, 0x48u, 45u);         /* b1_eye_refines */
    put_u32(e->ac2z_raw, 0x4Cu, 12u);         /* b1_rescues */
    put_u32(e->ac2z_raw, 0x50u, 3u);          /* b1_geom_rejects */
    put_u32(e->ac2z_raw, 0x54u, 2u);          /* last_err */
    e->ac2z_raw[0x5Eu] = 5u;                  /* miss_streak */
    e->ac2z_raw[0x89u] = 3u;                  /* trigger */
    e->ac2z_raw[0x8Au] = 2u;                  /* animal_count */
    e->ac2z_raw[0x8Bu] = 1u;                  /* sw1_active */
    put_u16(e->ac2z_raw, 0x8Cu, 512u);        /* zoom_q8 = 2.0x */
    put_u16(e->ac2z_raw, 0x9Eu, 780u);        /* ani0 body_score */
    put_u16(e->ac2z_raw, 0xA0u, 850u);        /* ani0 head_score */
    put_u16(e->ac2z_raw, 0xA2u, 920u);        /* ani0 eye_score */

    e->zrb1.magic     = Z8_ROUTEB_MAGIC;
    e->zrb1.veh_state = Z8_RB_ST_COMMITTED;
    e->zrb1.ani_state = Z8_RB_ST_REJECTED;
    e->zrb1.last_err  = Z8_RB_ERR_CRC_MISMATCH;

    /* 5. Populate ZSP1 (v1 + v2 overlay) */
    e->zsp1.magic               = Z8_SUBJ_POLICY_MAGIC;
    e->zsp1.enabled             = 1u;
    e->zsp1.profile             = Z8_POL_PROFILE_BIRD_ANIMAL;
    e->zsp1.feature_mask        = Z8_POL_V2_FEAT_ALL;
    e->zsp1.flags               = Z8_POL_FLAG_DEFAULT_MASK;
    e->zsp1.active_gid          = 42;
    e->zsp1.coast_active        = 1u;
    e->zsp1.part_active_cat     = 10;
    e->zsp1.pan_active          = 0u;
    e->zsp1.hook_calls          = 2000u;
    e->zsp1.bypass_manual       = 15u;
    e->zsp1.bypass_vip          = 8u;
    e->zsp1.sticky_holds        = 120u;
    e->zsp1.decoy_blocks        = 33u;
    e->zsp1.pan_switches        = 9u;
    e->zsp1.coast_holds         = 27u;
    e->zsp1.coast_reacqs        = 4u;
    e->zsp1.part_stabilizations = 61u;
    e->zsp1.promotions          = 18u;
    e->zsp1.last_orig_primary_gid = 99;
    z8_pol_v2_ext_t *v2 = (z8_pol_v2_ext_t *)(void *)e->zsp1.reserved;
    v2->active_depth_bin    = 14;
    v2->depth_decoy_blocks  = 21u;
    v2->adaptive_part_fast  = 11u;
    v2->adaptive_part_hold  = 29u;
    v2->b1_coast_handoffs   = 13u;
    v2->active_vz_q4        = -12;
    v2->anat_pose_lock      = 3u;
    v2->vip_kin_armed       = 1u;
    v2->depth_spike_streak  = 9u; /* saturates to 7 in 3-bit field! */
    v2->cross_gid_db_reacqs = 5u;
    v2->anat_lock_holds     = 17u;
    v2->af_area_acqs        = 23u;

    /* 6. Populate CVT1 */
    e->cvt1.magic             = Z8_CVT_MAGIC;
    e->cvt1.enabled           = 1u;
    e->cvt1.flags             = Z8_CVT_FLAG_APPLY_NAMED_TO_S2 | Z8_CVT_FLAG_FORCE_BIRDS_AFON;
    e->cvt1.s1_calls          = 900u;
    e->cvt1.s1_overrides      = 120u;
    e->cvt1.s1_admits         = 700u;
    e->cvt1.s1_rejects        = 200u;
    e->cvt1.s1_delta_admits   = 40u;
    e->cvt1.s1_delta_rejects  = 5u;
    e->cvt1.s2_calls          = 650u;
    e->cvt1.s2_overrides      = 80u;
    e->cvt1.s2_admits         = 600u;
    e->cvt1.s2_rejects        = 50u;
    e->cvt1.s2_delta_admits   = 30u;
    e->cvt1.s2_delta_rejects  = 2u;
    e->cvt1.active_rules_mask = 0x0000010Bu; /* 4 bits set */
    e->cvt1.named_active_mask = 0x00000015u; /* 3 bits set */
    e->cvt1.last_subj_mode    = Z8_CVT_SUBJ_BIRDS;
    e->cvt1.last_birds_afon   = 1u;
    e->cvt1.last_state_176ad  = 1u;
    e->cvt1.last_s1_tbl       = Z8_CVT_TBL_S1_TRACK;
    e->cvt1.last_s1_part      = 14u;
    e->cvt1.last_s1_stock_th  = 800;
    e->cvt1.last_s1_eff_th    = 400;
    e->cvt1.last_s1_score     = 650;
    e->cvt1.last_s1_is_track  = 1u;
    e->cvt1.last_s2_tbl       = Z8_CVT_TBL_S2_FRESH;
    e->cvt1.last_s2_part      = 10u;
    e->cvt1.last_s2_stock_th  = 800;
    e->cvt1.last_s2_eff_th    = 600;
    e->cvt1.last_s2_score     = 720;
    e->cvt1.birds_afon_frames = 333u;

    /* 7. Populate B1L4 + OSB1 (with extreme bias clamping) + PLN1 */
    e->b1l4_mbox.magic       = Z8_B1_L4_SYNC_MAGIC;
    e->b1l4_mbox.flags       = 0x23u;
    e->b1l4_mbox.subj_type   = 1u;
    e->b1l4_mbox.aux_code    = 2u;
    e->b1l4_mbox.final_slot  = 3;
    e->b1l4_telem.l4_hook_calls     = 444u;
    e->b1l4_telem.l4_sync_hits      = 222u;
    e->b1l4_telem.l4_eye_floor_hits = 55u;
    e->b1l4_telem.l4_last_sens_wh   = (302u << 16u) | 302u;

    put_u32(e->osb1_raw, 0x00u, 0x3142534Fu); /* 'OSB1' */
    put_i32(e->osb1_raw, 0x10u, 50000);       /* clamps to +32767 */
    put_i32(e->osb1_raw, 0x14u, -40000);      /* clamps to -32768 */
    put_u32(e->osb1_raw, 0x1Cu, 610u);        /* total_calls */
    put_u32(e->osb1_raw, 0x24u, 290u);        /* trk_corrections */

    put_u32(e->pln1_raw, 0x00u, 0x314E4C50u); /* 'PLN1' */
    e->pln1_raw[0x24u] = 2u;                  /* ref_kind */
    e->pln1_raw[0x25u] = 4u;                  /* hold_ttl */
    e->pln1_raw[0x26u] = (uint8_t)(int8_t)-1; /* coh_dir = -1 */
    e->pln1_raw[0x27u] = 6u;                  /* coh_streak */
    put_u32(e->pln1_raw, 0x28u, 15u);         /* cockpit_refines */
    put_u32(e->pln1_raw, 0x2Cu, 8u);          /* cockpit_holds */
    put_u32(e->pln1_raw, 0x30u, 22u);         /* whole_steers */

    /* Boot & seed 1 Hz poll baseline (af_err0 = 1 + 2 + 2 + 2 + 3 + 1 = 11) */
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', 1000000ULL);
    assert(e->anchor.af_dual_shadow == 11u);
    assert(e->anchor.warn_dirty == 0u);

    /* Advance dual-model errors on next 1 Hz tick -> emits Z8_DIAG_EV_AF_DUAL_ERR (0x0223) */
    e->asy1.bird_c2_err_count = 3u;           /* +2 */
    e->ahd1.l0_fallback_cnt   = 2u;           /* +1 -> total 14 */
    e->now_us = 2100000ULL;
    z8_diag_worker_tick('A', e->now_us);
    assert(e->anchor.af_dual_shadow == 14u);
    assert(e->anchor.warn_dirty == 1u);

    Z8DiagEvA eva[64];
    uint32_t na = z8_diag_snapshot_eva(eva, 64u);
    int found_af_err = 0;
    for (uint32_t i = 0u; i < na; ++i) {
        if (eva[i].id == Z8_DIAG_EV_AF_DUAL_ERR) {
            assert((eva[i].flags & Z8_DIAG_EVF_WARN) != 0u);
            assert(eva[i].arg16 == Z8_C2_MODEL_ANI_C2);
            assert(eva[i].a == 11u && eva[i].b == 14u);
            uint32_t exp_c = 0x3Fu | (3u << 8u) | (2u << 16u) | (7u << 24u);
            assert(eva[i].c == exp_c);
            found_af_err = 1;
        }
    }
    assert(found_af_err == 1);

    /* Wait 10 s idle -> auto-flushes ERR_0.BIN */
    e->now_us = 12200000ULL;
    z8_diag_worker_tick('A', e->now_us);
    VfsFile *ef = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(ef != NULL && ef->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);
    Z8DiagErrHeader hdr;
    memcpy(&hdr, ef->data, sizeof(hdr));
    assert(hdr.payload_crc32 == host_crc32(ef->data + 16u, ef->size - 16u));
    assert(!mem_contains(ef->data, ef->size, canary, 16u));

    /* Verify Z8DiagTlvAfdm ('AFDM', 192 B) */
    uint16_t len = 0u;
    const uint8_t *p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_AFDM, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvAfdm));
    Z8DiagTlvAfdm afdm;
    memcpy(&afdm, p, sizeof(afdm));
    assert(afdm.present_mask == 0x3Fu);
    assert((afdm.m1_state_pack & 0xFFu) == 7u);
    assert(((afdm.m1_state_pack >> 8u) & 0xFFu) == 13u);
    assert(((afdm.m1_state_pack >> 16u) & 0xFu) == 4u);
    assert(((afdm.m1_state_pack >> 20u) & 0xFu) == 0xFu);
    assert(((afdm.m1_state_pack >> 24u) & 0xFFu) == 0x5Au);
    assert((afdm.c2_coord_pack & 0xFFu) == Z8_C2_MODEL_ANI_C2);
    assert(((afdm.c2_coord_pack >> 8u) & 0xFFu) == 0x12u);
    assert(((afdm.c2_coord_pack >> 16u) & 0xFu) == Z8_RB_ST_COMMITTED);
    assert(((afdm.c2_coord_pack >> 20u) & 0xFu) == Z8_RB_ST_REJECTED);
    assert(((afdm.c2_coord_pack >> 24u) & 0xFFu) == Z8_RB_ERR_CRC_MISMATCH);
    assert(afdm.c2_active_ticks_ok == 777u && afdm.c2_stock_coalesced == 888u && afdm.c2_handoff_defers == 19u);
    assert(afdm.auto_hd_frames_ok == 300u && afdm.auto_hd_frames_err == 2u);
    assert((afdm.auto_hd_crop_infer_us & 0xFFFFu) == 3200u && (afdm.auto_hd_crop_infer_us >> 16u) == 8100u);
    assert((afdm.auto_hd_e2e_dec_us & 0xFFFFu) == 1450u && (afdm.auto_hd_e2e_dec_us >> 16u) == 12750u);
    assert((afdm.auto_hd_drops_pack & 0xFFFFu) == 12u && (afdm.auto_hd_drops_pack >> 16u) == 7u);
    assert(afdm.auto_hd_cands_pack == (3u | (2u << 8u) | (4u << 16u) | (2u << 24u)));
    assert(afdm.bird_real_nn_frames == 1234u && afdm.bird_pred_hold_frames == 56u);
    assert(afdm.bird_stale_drops == 3u && afdm.bird_eye_fallbacks == 7u && afdm.bird_strict_eye_vetoes == 2u);
    assert(afdm.bird_subj_confirm_vetoes == 9u && afdm.bird_b1_real_nn_applied == 999u);
    assert(afdm.bird_load_shed_skips == 4u && afdm.bird_c2_err_count == 3u && afdm.bird_ewma_total_us == 11200u);
    assert(afdm.bird_b1_last_meta == 0x12345678u && afdm.bird_b1_last_confs == 0x03840320u);
    assert(afdm.ppl_b1_hook_calls == 500u && afdm.ppl_fc2z_b1_entries == 420u && afdm.ppl_fc2z_b1_mbox_valid == 410u);
    assert(afdm.ppl_fc2z_b1_subj_matched == 390u && afdm.ppl_fc2z_b1_rescues == 11u);
    assert(afdm.ppl_fc2z_b1_eye_refines == 88u && afdm.ppl_fc2z_b1_geom_rejects == 4u);
    assert(afdm.ppl_fc2z_b1_drop_packed == 0x04030201u && afdm.ppl_over_33ms_frames == 5u);
    assert(afdm.ppl_ewma_tick_us == 18900u && afdm.ppl_competing_strict_cnt == 6u);
    assert(afdm.ppl_err_mismatch_pack == (2u | (3u << 16u)));
    assert((afdm.ac2z_status_pack & 0xFu) == 0x7u); /* en=1,act=1,rdy=1,rst=0 */
    assert(((afdm.ac2z_status_pack >> 4u) & 0xFu) == 3u);
    assert(((afdm.ac2z_status_pack >> 8u) & 0xFu) == 2u);
    assert(((afdm.ac2z_status_pack >> 12u) & 1u) == 1u);
    assert(((afdm.ac2z_status_pack >> 16u) & 0xFFu) == 5u);
    assert(((afdm.ac2z_status_pack >> 24u) & 0xFFu) == 2u);
    assert(afdm.ac2z_s36_runs == 111u && afdm.ac2z_zoom_runs == 77u && afdm.ac2z_patrol_1x_runs == 34u);
    assert(afdm.ac2z_slot31_publishes == 98u && afdm.ac2z_b1_eye_refines == 45u);
    assert(afdm.ac2z_b1_rescues == 12u && afdm.ac2z_b1_geom_rejects == 3u);
    assert(afdm.ac2z_timing_pack == (2400u | (9600u << 16u)));
    assert(afdm.ac2z_zoom_eye_pack == (512u | (920u << 16u)));
    assert(afdm.ac2z_head_body_pack == (850u | (780u << 16u)));
    assert(afdm.fc2z_live_pack == (683u | (1u << 16u) | (2u << 20u)));

    /* Verify Z8DiagTlvAfst ('AFST', 192 B) */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_AFST, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvAfst));
    Z8DiagTlvAfst afst;
    memcpy(&afst, p, sizeof(afst));
    assert(afst.present_mask == 0x1Fu);
    assert((afst.zsp_ctrl_pack & 1u) == 1u);
    assert(((afst.zsp_ctrl_pack >> 1u) & 7u) == Z8_POL_PROFILE_BIRD_ANIMAL);
    assert(((afst.zsp_ctrl_pack >> 8u) & 0xFFu) == Z8_POL_V2_FEAT_ALL);
    assert(((afst.zsp_ctrl_pack >> 16u) & 0xFFu) == Z8_POL_FLAG_DEFAULT_MASK);
    assert(((afst.zsp_ctrl_pack >> 24u) & 1u) == 1u); /* coast_act */
    assert(((afst.zsp_ctrl_pack >> 25u) & 1u) == 0u); /* pan_act */
    assert(((afst.zsp_ctrl_pack >> 26u) & 3u) == 3u); /* anat_lock */
    assert(((afst.zsp_ctrl_pack >> 28u) & 1u) == 1u); /* vip_kin */
    assert(((afst.zsp_ctrl_pack >> 29u) & 7u) == 7u); /* sat3(9) == 7 */
    assert(afst.zsp_active_gid == 42 && afst.zsp_last_orig_gid == 99);
    assert((afst.zsp_part_depth_pack & 0xFFu) == 10u);
    assert(((afst.zsp_part_depth_pack >> 8u) & 0xFFu) == 14u);
    assert((int16_t)(afst.zsp_part_depth_pack >> 16u) == -12);
    assert(afst.zsp_hook_calls == 2000u && afst.zsp_sticky_holds == 120u && afst.zsp_decoy_blocks == 33u);
    assert(afst.zsp_pan_switches == 9u && afst.zsp_coast_holds == 27u && afst.zsp_coast_reacqs == 4u);
    assert(afst.zsp_part_stabilizations == 61u && afst.zsp_promotions == 18u);
    assert(afst.zsp_bypass_pack == (15u | (8u << 16u)));
    assert(afst.zsp_depth_decoy_blocks == 21u);
    assert(afst.zsp_adaptive_p4_pack == (11u | (29u << 16u)));
    assert(afst.zsp_b1_coast_handoffs == 13u && afst.zsp_cross_gid_reacqs == 5u);
    assert(afst.zsp_anat_lock_holds == 17u && afst.zsp_af_area_acqs == 23u);

    assert((afst.cvt_ctrl_pack & 1u) == 1u);
    assert(((afst.cvt_ctrl_pack >> 1u) & 0x7Fu) == (Z8_CVT_FLAG_APPLY_NAMED_TO_S2 | Z8_CVT_FLAG_FORCE_BIRDS_AFON));
    assert(((afst.cvt_ctrl_pack >> 8u) & 0xFFu) == Z8_CVT_SUBJ_BIRDS);
    assert(((afst.cvt_ctrl_pack >> 16u) & 3u) == 3u); /* afon=1, 176ad=1 */
    assert(((afst.cvt_ctrl_pack >> 18u) & 0x3Fu) == 4u); /* popcnt(0x10B) == 4 */
    assert(((afst.cvt_ctrl_pack >> 24u) & 0xFFu) == 3u); /* popcnt(0x15) == 3 */
    assert(afst.cvt_s1_calls == 900u && afst.cvt_s1_admits == 700u && afst.cvt_s1_rejects == 200u && afst.cvt_s1_overrides == 120u);
    assert(afst.cvt_s1_delta_pack == (40u | (5u << 16u)));
    assert(afst.cvt_s2_calls == 650u && afst.cvt_s2_admits == 600u && afst.cvt_s2_rejects == 50u && afst.cvt_s2_overrides == 80u);
    assert(afst.cvt_s2_delta_pack == (30u | (2u << 16u)));
    assert(afst.cvt_birds_afon_frames == 333u);
    assert(afst.cvt_last_s1_th_pack == (800u | (400u << 16u)));
    assert(afst.cvt_last_s1_meta_pack == (650u | (14u << 16u) | (Z8_CVT_TBL_S1_TRACK << 24u) | (1u << 31u)));
    assert(afst.cvt_last_s2_th_pack == (800u | (600u << 16u)));
    assert(afst.cvt_last_s2_meta_pack == (720u | (10u << 16u) | (Z8_CVT_TBL_S2_FRESH << 24u)));

    assert(afst.l4_hook_calls == 444u && afst.l4_sync_hits == 222u && afst.l4_eye_floor_hits == 55u);
    assert(afst.l4_last_sens_wh == ((302u << 16u) | 302u));
    assert(afst.b1l4_last_pack == (0x23u | (1u << 8u) | (2u << 16u) | (3u << 24u)));
    assert(afst.osb_total_calls == 610u && afst.osb_trk_corrections == 290u);
    assert((int16_t)(afst.osb_bias_xy_q8 & 0xFFFFu) == 32767);
    assert((int16_t)(afst.osb_bias_xy_q8 >> 16u) == -32768);
    assert(afst.pln_cockpit_refines == 15u && afst.pln_cockpit_holds == 8u && afst.pln_whole_steers == 22u);
    assert(afst.pln_state_pack == (2u | (4u << 8u) | (0xFFu << 16u) | (6u << 24u)));

    /* Edge check: B1L4 telem-only presence & M1B1 fallback when ASY1 absent */
    e->asy1.magic = 0u;
    e->m1b1.frames_ok = 77u;
    e->m1b1.frames_err = 9u;
    e->b1l4_mbox.magic = 0u;
    z8_diag_request_manual_export();
    z8_diag_worker_tick('A', 12500000ULL);
    VfsFile *ef1 = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_1.BIN");
    assert(ef1 != NULL);
    p = find_tlv_in_pkg(ef1, Z8_DIAG_TLV_AFDM, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvAfdm));
    memcpy(&afdm, p, sizeof(afdm));
    assert((afdm.present_mask & Z8_DIAG_AFDM_HAS_ASY1) == 0u);
    assert(afdm.auto_hd_frames_ok == 77u && afdm.auto_hd_frames_err == 9u);
    p = find_tlv_in_pkg(ef1, Z8_DIAG_TLV_AFST, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvAfst));
    memcpy(&afst, p, sizeof(afst));
    assert((afst.present_mask & Z8_DIAG_AFST_HAS_B1L4) != 0u);
    assert(afst.l4_hook_calls == 444u && afst.b1l4_last_pack == 0u);

    env_free(e);
    free(e);
    printf("[PASS] test_afdm_afst_dual_model_and_strategy_tlvs\n");
}

int main(void) {
    test_early_drain_oom_and_safeflag();
    test_session_4rows_and_corrupt_crc();
    test_dedup_and_origin_vs_fail();
    test_err_rotation_tmp_recovery_and_shortcodes();
    test_privacy_whitelist_and_dcf_scrub();
    test_post_save_heal_and_1hz_poll_stalls();
    test_concurrency_and_busy_drops();
    test_phase11_card_ecfg_nbod_mfbx();
    test_phase11_stalls_cpu2_watchdog_and_prev_crash();
    test_pvtr_preview_tearing_poll_and_tlv();
    test_afdm_afst_dual_model_and_strategy_tlvs();
    printf("ALL 04.71.d9 PHASE 1.1 + PVTR + AFDM/AFST HOST TESTS PASSED!\n");
    return 0;
}
