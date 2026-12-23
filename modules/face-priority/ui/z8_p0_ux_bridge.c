/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 -> P0 Face Registration & Management UX Production Bridge
 *
 * Linked into .face_ux_grid (24 KiB @ 0x40AFA000..0x40B00000).
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align -mno-outline-atomics):
 *   - 0 writable .data/.bss globals in bare-metal ROM.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 LL/SC (pure ldar/stlr + dmb ishst/ishld).
 *   - shared canvas (reuses ZFV1.insp_heap_buf_va 1,382,424 B & PB_SCENE_DATA_BYTES).
 *   - 0 B extra thumbnail heap (reads directly from Z8FaceVault 528,448 B).
 */
#include "z8_p0_ux_bridge.h"
#include "z8_ai_ui_abi.h"
#include "z8_enroll_hud_card.h"
#include "z8_nf_shared.h"
#include "z8_p0_dcf_cap.h"
#include "z8_diag_d1.h"
#include <string.h>

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && \
    !defined(P0_UX_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#pragma clang section text=".face_ux_grid" rodata=".face_ux_grid.rodata"
#endif

#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || \
    defined(Z8_ENROLL_HOST_TEST) || defined(P0_UX_HOST_TEST) || defined(Z8_CONC_HOST_TEST)
__attribute__((weak)) Z8FaceP0UxMbox    z8_p0_ux_host_mbox;
__attribute__((weak)) Z8FaceP0GridState z8_p0_grid_host_state;
__attribute__((weak)) Z8P0DcfCapMbox    z8_p0_dcf_cap_host_mbox;
#endif

#define P0_LDAR(x)      __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define P0_STLR(x, v)   __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define P0_DMB_ST()     __atomic_thread_fence(__ATOMIC_RELEASE)
#define P0_DMB_LD()     __atomic_thread_fence(__ATOMIC_ACQUIRE)

/* ============================================================================
 * 1. Zero-LL/SC Mailbox Initialization (CPU0 / CPU1 / CPU2 Single-Writer Split)
 * ============================================================================ */

void z8_p0_ux_mbox_ensure_init(void) {
    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    if (P0_LDAR(m->c0.magic) == Z8_P0_UX_MBOX_MAGIC &&
        m->c0.abi_ver == Z8_P0_UX_MBOX_ABI_VER) {
        return;
    }
    /* Clear only CPU0 line fields; boot-zeroed DRAM already zeroes c1/c2/hil */
    m->c0.abi_ver               = Z8_P0_UX_MBOX_ABI_VER;
    m->c0.ui_cmd_seq            = 0u;
    m->c0.ui_cmd_op             = (uint32_t)Z8_P0_CMD_NONE;
    m->c0.target_person         = -1;
    m->c0.source_mode           = (uint32_t)P0_SRC_PHOTO_CAPTURE;
    m->c0.confirm_choice        = 0u;
    m->c0.strict_gate_req_flags = Z8_P0_STRICT_FLAG_NONE; /* Default STRICT ON! */
    P0_DMB_ST();
    P0_STLR(m->c0.magic, Z8_P0_UX_MBOX_MAGIC);
}

void z8_p0_grid_view_ensure_init(void) {
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    if (P0_LDAR(gv->c0.magic) == Z8_P0_GRID_VIEW_MAGIC) {
        return;
    }
    gv->c0.ui_seq             = 0u;
    gv->c0.grid_active        = 0u;
    gv->c0.sub_mode           = (uint32_t)P0_GRID_MODE_BROWSE;
    gv->c0.cursor_idx         = 0u;
    gv->c0.action_idx         = 0u;
    gv->c0.active_person_mask = 0u;
    gv->c0.vault_gen_seen     = 0u;
    gv->c0.dirty_flags        = 0u;
    P0FaceGridState tmp;
    memset(&tmp, 0, sizeof(tmp));
    gv->c0.grid = tmp;
    P0_DMB_ST();
    P0_STLR(gv->c0.magic, Z8_P0_GRID_VIEW_MAGIC);
}

static void ux_c0_publish(uint32_t cmd_op, int32_t target_person,
                          uint32_t source_mode, uint32_t confirm_choice) {
    z8_p0_ux_mbox_ensure_init();
    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    m->c0.ui_cmd_op      = cmd_op;
    m->c0.target_person  = target_person;
    m->c0.source_mode    = source_mode;
    m->c0.confirm_choice = confirm_choice;
    uint32_t nxt = m->c0.ui_cmd_seq + 1u;
    if (!nxt) nxt = 1u;
    P0_DMB_ST();
    P0_STLR(m->c0.ui_cmd_seq, nxt);
}

void z8_p0_ux_publish_session_start(int32_t  target_person,
                                    uint32_t source_mode,
                                    uint32_t strict_flags) {
    z8_p0_ux_mbox_ensure_init();
    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    m->c0.strict_gate_req_flags = strict_flags;
    ux_c0_publish((uint32_t)Z8_P0_CMD_START_ENROLL, target_person, source_mode, 0u);
}

/* ============================================================================
 * 2. 2x4 Avatar Grid Lifecycle, Canvas Reuse & Key Dispatch (0 Extra Heap!)
 * ============================================================================ */

void z8_p0_grid_open(uint8_t initial_cursor) {
    z8_p0_grid_view_ensure_init();
    /* Ensure Sample Inspector Wall is mutually exclusive on shared 1,382,424 B canvas */
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    if (P0_LDAR(vc->magic) == Z8_FACE_VAULT_CTRL_MAGIC &&
        P0_LDAR(vc->insp_active) != 0u) {
        P0_STLR(vc->insp_active, 0u);
    }

    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    P0FaceGridState st;
    p0_face_grid_open(&st, initial_cursor);
    gv->c0.grid       = st;
    gv->c0.sub_mode   = st.mode;
    gv->c0.cursor_idx = st.cursor;
    gv->c0.action_idx = st.action_cursor;
    uint32_t seq = gv->c0.ui_seq + 1u;
    if (!seq) seq = 1u;
    P0_DMB_ST();
    P0_STLR(gv->c0.grid_active, 1u);
    P0_STLR(gv->c0.ui_seq, seq);
    ux_c0_publish((uint32_t)Z8_P0_CMD_GRID_OPEN, (int32_t)(st.cursor & 7u),
                  (uint32_t)P0_SRC_PHOTO_CAPTURE, 0u);
}

/* r4: Open 2x4 Grid directly into the 2-entry Shoot-Photo / From-Album supplement picker
 * for target_slot (replace_pose_1based: 0=auto free slot, 1..4=explicit replace core slot 0..3). */
void z8_p0_grid_open_source_pick_slot(uint8_t target_slot, uint8_t replace_pose_1based) {
    z8_p0_grid_view_ensure_init();
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    if (P0_LDAR(vc->magic) == Z8_FACE_VAULT_CTRL_MAGIC &&
        P0_LDAR(vc->insp_active) != 0u) {
        P0_STLR(vc->insp_active, 0u);
    }

    uint8_t slot = (uint8_t)(target_slot & 7u);
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    P0FaceGridState st;
    p0_face_grid_open(&st, slot);
    st.mode                = (uint8_t)P0_GRID_MODE_SOURCE_PICK;
    st.source_cursor       = (uint8_t)P0_SRC_PHOTO_CAPTURE;
    st.source_target_slot  = (int8_t)slot;
    st.ui_flags           &= (uint8_t)~P0_GRID_FLAG_SRC_FROM_ACT;
    st.source_replace_pose = (replace_pose_1based <= 4u) ? replace_pose_1based : 0u;
    gv->c0.grid       = st;
    gv->c0.sub_mode   = st.mode;
    gv->c0.cursor_idx = st.cursor;
    gv->c0.action_idx = st.action_cursor;
    uint32_t seq = gv->c0.ui_seq + 1u;
    if (!seq) seq = 1u;
    P0_DMB_ST();
    P0_STLR(gv->c0.grid_active, 1u);
    P0_STLR(gv->c0.ui_seq, seq);
    ux_c0_publish((uint32_t)Z8_P0_CMD_GRID_OPEN, (int32_t)slot,
                  (uint32_t)P0_SRC_PHOTO_CAPTURE, 0u);
}

void z8_p0_grid_open_source_pick(uint8_t target_slot) {
    z8_p0_grid_open_source_pick_slot(target_slot, 0u);
}

void z8_p0_grid_close(void) {
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    if (P0_LDAR(gv->c0.magic) != Z8_P0_GRID_VIEW_MAGIC) return;
    P0FaceGridState st = gv->c0.grid;
    p0_face_grid_close(&st);
    gv->c0.grid     = st;
    gv->c0.sub_mode = (uint32_t)P0_GRID_MODE_BROWSE;
    uint32_t seq = gv->c0.ui_seq + 1u;
    if (!seq) seq = 1u;
    P0_DMB_ST();
    P0_STLR(gv->c0.grid_active, 0u);
    P0_STLR(gv->c0.ui_seq, seq);
    ux_c0_publish((uint32_t)Z8_P0_CMD_GRID_CLOSE, -1, 0u, 0u);
}

int z8_p0_grid_is_active(void) {
    const volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    if (P0_LDAR(gv->c0.magic) != Z8_P0_GRID_VIEW_MAGIC) return 0;
    return (P0_LDAR(gv->c0.grid_active) != 0u) ? 1 : 0;
}

uint32_t z8_p0_grid_hud_status(void) {
    const volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    if (P0_LDAR(gv->c0.magic) != Z8_P0_GRID_VIEW_MAGIC) return 0u;
    if (P0_LDAR(gv->c0.grid_active) == 0u) return 0u;
    uint32_t seq = P0_LDAR(gv->c0.ui_seq);
    /* Incorporate gallery dirty gen so immediate OK -> #1 pin redraws cleanly */
    const volatile Z8AiUiState *ui = z8_ai_ui_state();
    uint32_t ggen = (P0_LDAR(ui->magic) == Z8_AI_UI_STATE_MAGIC)
                  ? P0_LDAR(ui->fp_gallery_dirty_gen) : 0u;
    uint32_t mix = (seq + ggen) & 0x7FFFFu;
    return UINT32_C(0x40000000) | Z8_AI_HUD_INSPECTOR_BIT |
           (mix << 8u) | 0x80u | (gv->c0.cursor_idx & 7u);
}

void z8_p0_grid_build_slots(P0GridPersonSlot out_slots[P0_GRID_SLOTS],
                            const Z8FaceVault *vault) {
    if (!out_slots) return;
    memset(out_slots, 0, sizeof(P0GridPersonSlot) * P0_GRID_SLOTS);

    const volatile Z8AiUiState *ui = z8_ai_ui_state();
    int ui_ok = (P0_LDAR(ui->magic) == Z8_AI_UI_STATE_MAGIC) ? 1 : 0;
    uint32_t pcnt = ui_ok ? P0_LDAR(ui->person_count) : 0u;
    if (pcnt > P0_GRID_SLOTS) pcnt = P0_GRID_SLOTS;
    int32_t act_vip = (ui_ok && P0_LDAR(ui->fp_active_vip_blue) != 0u)
                    ? ui->fp_active_vip_person : -1;

    for (uint32_t i = 0u; i < P0_GRID_SLOTS; ++i) {
        if (!ui_ok || i >= pcnt) continue;
        const volatile Z8AiPersonSummary *ps = &ui->persons[i];
        if (!ps->valid) continue;
        P0GridPersonSlot *dst = &out_slots[i];
        dst->valid         = 1u;
        dst->enabled       = ps->enabled ? 1u : 0u;
        dst->core_count    = (ps->angle_count <= 4u) ? ps->angle_count : 4u;
        dst->adapt_count   = (uint8_t)(ps->flags & 0x0Fu);
        if (dst->adapt_count > 4u) dst->adapt_count = 4u;
        dst->is_active_vip = (act_vip == (int32_t)i) ? 1u : 0u;
        dst->has_thumb     = p0_core_thumb(vault,i) ? 1u : 0u;
        for (uint32_t k = 0u; k < 15u; ++k) {
            dst->label[k] = ps->label[k];
            if (dst->label[k] == '\0') break;
        }
        dst->label[15] = '\0';
    }
}

void z8_p0_grid_render_into_buf(const Z8FaceVault *vault,
                                uint64_t           now_us,
                                uint8_t           *rgba_600x380) {
    if (!rgba_600x380) return;
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    if (P0_LDAR(gv->c0.magic) != Z8_P0_GRID_VIEW_MAGIC) {
        memset(rgba_600x380, 0, P0_GRID_BYTES);
        return;
    }

    const volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    uint32_t vgen0 = (P0_LDAR(vc->magic) == Z8_FACE_VAULT_CTRL_MAGIC)
                   ? P0_LDAR(vc->vault_dirty_gen) : 0u;

    P0GridPersonSlot slots[P0_GRID_SLOTS];
    z8_p0_grid_build_slots(slots, vault);

    P0FaceGridState st = gv->c0.grid;
    p0_face_grid_render_rgba(&st, vault, slots, now_us, rgba_600x380);

    uint32_t vgen1 = (P0_LDAR(vc->magic) == Z8_FACE_VAULT_CTRL_MAGIC)
                   ? P0_LDAR(vc->vault_dirty_gen) : 0u;
    if (vgen1 != vgen0) {
        /* Vault mutated concurrently mid-blit; re-render once with fresh snapshot */
        z8_p0_grid_build_slots(slots, vault);
        p0_face_grid_render_rgba(&st, vault, slots, now_us, rgba_600x380);
    }

    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < P0_GRID_SLOTS; ++i) {
        if (slots[i].valid) mask |= (1u << i);
    }
    gv->c0.active_person_mask = mask;
    gv->c0.vault_gen_seen     = vgen1;
}

int z8_p0_grid_handle_keys(int               in_any_lv,
                           const uint8_t    *raw_body,
                           uint32_t         *decoded_words,
                           uint64_t          now_us,
                           Z8P0GridDispatch *out_disp) {
    if (out_disp) memset(out_disp, 0, sizeof(*out_disp));
    if (!raw_body || !decoded_words) return 0;
    if (!z8_p0_grid_is_active()) return 0;

    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    const volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    const Z8FaceVault *vault = (P0_LDAR(vc->magic) == Z8_FACE_VAULT_CTRL_MAGIC)
                             ? (const Z8FaceVault *)(uintptr_t)P0_LDAR(vc->vault_ptr_va)
                             : (const Z8FaceVault *)0;

    P0GridPersonSlot slots[P0_GRID_SLOTS];
    z8_p0_grid_build_slots(slots, vault);

    uint16_t cur_mask = p0_face_grid_decode_hw_keys(raw_body, decoded_words, 1);
    P0FaceGridState st = gv->c0.grid;
    uint8_t repl_pose = (st.source_replace_pose <= 4u) ? st.source_replace_pose : 0u;
    P0GridEvent ev;
    memset(&ev, 0, sizeof(ev));

    int consumed = p0_face_grid_handle_key_mask(&st, slots, cur_mask, in_any_lv, now_us, &ev);
    int closing = (!st.active ||
                   ev.action == (uint32_t)P0_GRID_ACT_CLOSE ||
                   ev.action == (uint32_t)P0_GRID_ACT_OPEN_INSPECTOR ||
                   ev.action == (uint32_t)P0_GRID_ACT_START_ENROLL) ? 1 : 0;
    if (closing) {
        p0_face_grid_close(&st);
    }
    gv->c0.grid       = st;
    gv->c0.sub_mode   = st.mode;
    gv->c0.cursor_idx = st.cursor;
    gv->c0.action_idx = st.action_cursor;

    if (closing) {
        P0_DMB_ST();
        P0_STLR(gv->c0.grid_active, 0u);
    }
    if (ev.dirty || ev.action != (uint32_t)P0_GRID_ACT_NONE) {
        uint32_t seq = gv->c0.ui_seq + 1u;
        if (!seq) seq = 1u;
        P0_DMB_ST();
        P0_STLR(gv->c0.ui_seq, seq);
    }

    if (out_disp) {
        out_disp->ev = ev;
        if (ev.action == (uint32_t)P0_GRID_ACT_PIN_TOP &&
            ev.target_slot >= 1 && ev.target_slot < (int32_t)P0_GRID_SLOTS) {
            out_disp->gal_op         = Z8_GAL_OP_PIN_TOP;
            out_disp->gal_arg        = (uint32_t)ev.target_slot;
            out_disp->need_save_kick = 1u;
            ux_c0_publish((uint32_t)Z8_P0_CMD_PIN_TOP, ev.target_slot, 0u, 0u);
        } else if (ev.action == (uint32_t)P0_GRID_ACT_TOGGLE_ENABLE &&
                   ev.target_slot >= 0 && ev.target_slot < (int32_t)P0_GRID_SLOTS) {
            out_disp->gal_op         = Z8_GAL_OP_TOGGLE_ENABLE;
            out_disp->gal_arg        = (uint32_t)ev.target_slot;
            out_disp->need_save_kick = 1u;
            ux_c0_publish((uint32_t)Z8_P0_CMD_TOGGLE_ENABLE, ev.target_slot, 0u, 0u);
        } else if (ev.action == (uint32_t)P0_GRID_ACT_DELETE_PERSON &&
                   ev.target_slot >= 0 && ev.target_slot < (int32_t)P0_GRID_SLOTS) {
            out_disp->gal_op         = Z8_GAL_OP_DELETE;
            out_disp->gal_arg        = (uint32_t)ev.target_slot;
            out_disp->need_save_kick = 1u;
            ux_c0_publish((uint32_t)Z8_P0_CMD_DELETE_PERSON, ev.target_slot, 0u, 0u);
        } else if (ev.action == (uint32_t)P0_GRID_ACT_OPEN_INSPECTOR &&
                   ev.target_slot >= 0 && ev.target_slot < (int32_t)P0_GRID_SLOTS) {
            out_disp->open_inspector = 1u;
            ux_c0_publish((uint32_t)Z8_P0_CMD_OPEN_INSPECTOR, ev.target_slot, 0u, 0u);
        } else if (ev.action == (uint32_t)P0_GRID_ACT_START_ENROLL) {
            out_disp->start_enroll        = 1u;
            out_disp->replace_pose_1based = repl_pose;
            z8_p0_ux_publish_session_start(ev.target_slot, ev.enroll_source, Z8_P0_STRICT_FLAG_NONE);
        } else if (ev.action == (uint32_t)P0_GRID_ACT_CLOSE) {
            ux_c0_publish((uint32_t)Z8_P0_CMD_GRID_CLOSE, -1, 0u, 0u);
        }
    }
    return consumed;
}

/* ============================================================================
 * 3. Stage 2A & 2B Strict Single-Face Gate Adapters (Fixes n == 0 Fallback!)
 *    Placed in .face_ux_p0 (28 KiB) alongside p0_strict_enroll & p0_enroll_plan.
 * ============================================================================ */

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && \
    !defined(P0_UX_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#pragma clang section text=".face_ux_p0" rodata=".face_ux_p0.rodata"
#endif

static void ux_c2_publish(uint32_t pb_state, uint32_t face_cnt, uint32_t err,
                          P0Rect det_box, uint32_t roi_w, uint32_t roi_h,
                          uint8_t ovr_used, uint8_t sub_reason) {
    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    m->c2.pb_state         = pb_state;
    m->c2.pb_face_count    = face_cnt;
    m->c2.pb_selected_face = 0u;
    m->c2.pb_last_err      = err;
    m->c2.pb_det_x         = det_box.x;
    m->c2.pb_det_y         = det_box.y;
    m->c2.pb_det_w         = det_box.w;
    m->c2.pb_det_h         = det_box.h;
    m->c2.pb_roi_w         = roi_w;
    m->c2.pb_roi_h         = roi_h;
    m->c2.pb_override_used = ovr_used;
    m->c2.pb_sub_reason    = sub_reason;
    m->c2.reserved[0]      = 0u;
    m->c2.reserved[1]      = 0u;
    uint32_t nxt = m->c2.pb_ack_seq + 1u;
    if (!nxt) nxt = 1u;
    P0_DMB_ST();
    P0_STLR(m->c2.pb_ack_seq, nxt);
}

int z8_p0_pb_finish_strict(uint32_t  phase,
                           uint32_t  img_w,
                           uint32_t  img_h,
                           int       ok,
                           int       n,
                           Z8PbfBox *boxes_8,
                           Z8PbfBox *out_rect,
                           uint32_t *out_next_phase,
                           uint32_t *out_err) {
    P0Rect zero_box = { 0, 0, 0, 0 };
    if (out_next_phase) *out_next_phase = PBF_ERROR;
    if (out_err) *out_err = PBF_SOURCE;

    if (ok <= 0 || img_w < 128u || img_h < 128u || img_w > 640u || img_h > 640u) {
        ux_c2_publish((uint32_t)Z8_P0_PB_ERR, 0u, PBF_SOURCE, zero_box, img_w, img_h,
                      0u, (uint8_t)P0_SUB_BAD_ROI);
        return 0;
    }

    if (phase == PBF_LOADING) {
        P0Rect g = p0_guide_rect(img_w, img_h);
        if (out_rect) {
            out_rect->x = g.x; out_rect->y = g.y;
            out_rect->w = g.w; out_rect->h = g.h;
        }
        if (out_next_phase) *out_next_phase = PBF_READING;
        if (out_err) *out_err = 0u;
        ux_c2_publish((uint32_t)Z8_P0_PB_DECODING, 0u, 0u, g, img_w, img_h,
                      0u, (uint8_t)P0_SUB_OK);
        return 2;
    }

    if (phase != PBF_READING || img_w != img_h || n < 0 || n > 8) {
        ux_c2_publish((uint32_t)Z8_P0_PB_ERR, (n > 0) ? (uint32_t)n : 0u, PBF_SOURCE,
                      zero_box, img_w, img_h, 0u, (uint8_t)P0_SUB_BAD_ROI);
        return 0;
    }

    /* Read optional override flag (DEFAULT 0 = STRICT SINGLE-FACE ON!) */
    P0HdGateConfig cfg;
    p0_hd_gate_config_default(&cfg);
    const volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    if (P0_LDAR(m->c0.magic) == Z8_P0_UX_MBOX_MAGIC) {
        uint32_t rflags = P0_LDAR(m->c0.strict_gate_req_flags);
        if ((rflags & Z8_P0_STRICT_FLAG_ALLOW_FALLBACK) != 0u) {
            cfg.allow_zero_det_override = 1u;
        }
    }

    P0Rect det_boxes[P0_HD_MAX_DETS];
    uint32_t cnt = (uint32_t)n;
    for (uint32_t i = 0u; i < cnt && i < P0_HD_MAX_DETS; ++i) {
        det_boxes[i].x = boxes_8 ? boxes_8[i].x : 0;
        det_boxes[i].y = boxes_8 ? boxes_8[i].y : 0;
        det_boxes[i].w = boxes_8 ? boxes_8[i].w : 0;
        det_boxes[i].h = boxes_8 ? boxes_8[i].h : 0;
    }

    P0Rect accepted;
    uint8_t sub_reason = 0u, ovr_used = 0u;
    uint32_t rc = p0_hd_strict_box_precheck(img_w, img_h, cnt, det_boxes, &cfg,
                                            &accepted, &sub_reason, &ovr_used);
    if (rc != PBF_OK) {
        if (out_next_phase) *out_next_phase = PBF_ERROR;
        if (out_err) *out_err = rc;
        ux_c2_publish((uint32_t)Z8_P0_PB_ERR, cnt, rc, zero_box, img_w, img_h,
                      ovr_used, sub_reason);
        return 0;
    }

    /* Preserve real detected box (never clobber with synthetic 3/4 box in strict mode!) */
    if (boxes_8) {
        boxes_8[0].x = accepted.x;
        boxes_8[0].y = accepted.y;
        boxes_8[0].w = accepted.w;
        boxes_8[0].h = accepted.h;
    }
    if (out_next_phase) *out_next_phase = PBF_ANALYZE;
    if (out_err) *out_err = 0u;
    ux_c2_publish((uint32_t)Z8_P0_PB_DECODING, cnt, 0u, accepted, img_w, img_h,
                  ovr_used, (uint8_t)P0_SUB_OK);
    return 1;
}

uint32_t z8_p0_worker_strict_hd_gate_ex(const int32_t        q_sym[10],
                                        uint16_t             sharpness,
                                        uint8_t              eye_detail,
                                        uint8_t              eye_std_min,
                                        uint8_t              mouth_std_min,
                                        uint8_t              flip_err_q8,
                                        uint8_t              verify_ok,
                                        const Z8PbfCropGeom *crop_opt,
                                        P0HdGateDiag        *out_diag) {
    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    P0HdGateConfig cfg;
    p0_hd_gate_config_default(&cfg);

    /* Read CPU0 override request & CPU2 published HD detection snapshot */
    uint32_t rflags = (P0_LDAR(m->c0.magic) == Z8_P0_UX_MBOX_MAGIC)
                    ? P0_LDAR(m->c0.strict_gate_req_flags) : 0u;
    if ((rflags & Z8_P0_STRICT_FLAG_ALLOW_FALLBACK) != 0u) {
        cfg.allow_zero_det_override = 1u;
    }

    (void)P0_LDAR(m->c2.pb_ack_seq);
    P0_DMB_LD();
    uint32_t roi_w    = m->c2.pb_roi_w;
    uint32_t roi_h    = m->c2.pb_roi_h;
    uint32_t det_cnt  = m->c2.pb_face_count;
    uint32_t ovr_used = m->c2.pb_override_used;
    P0Rect det = { m->c2.pb_det_x, m->c2.pb_det_y, m->c2.pb_det_w, m->c2.pb_det_h };

    P0HdGateInput in;
    memset(&in, 0, sizeof(in));
    in.roi_w         = roi_w;
    in.roi_h         = roi_h;
    in.guide_box     = (P0Rect){ 0, 0, (int32_t)roi_w, (int32_t)roi_h };
    in.det_count     = det_cnt;
    in.det_boxes[0]  = det;
    in.has_landmarks = q_sym ? 1u : 0u;
    in.sharpness     = sharpness;
    in.eye_detail    = eye_detail;
    in.eye_std_min   = eye_std_min;
    in.mouth_std_min = mouth_std_min;
    in.flip_err_q8   = flip_err_q8;
    in.verify_ok     = verify_ok;

    /* Back-project 96x96 tile landmarks q_sym[10] into original HD ROI Q8 coords
     * using the exact shared EnrollCropGeometry when present (preserving det as detection box!). */
    if (q_sym && det.w > 0 && det.h > 0 && roi_w >= 128u) {
        int32_t x0 = 0, y0 = 0, side = 0;
        if (crop_opt && crop_opt->valid && crop_opt->side > 0) {
            x0   = crop_opt->x0;
            y0   = crop_opt->y0;
            side = crop_opt->side;
        } else {
            int32_t dmax = (det.w > det.h) ? det.w : det.h;
            side = ovr_used ? (int32_t)roi_w : ((dmax * 3) / 2);
            x0   = det.x + (det.w - side) / 2;
            y0   = det.y + (det.h - side) / 2;
        }
        for (uint32_t k = 0u; k < 5u; ++k) {
            in.lm_q8[2u * k]      = x0 * 256 + (int32_t)(((int64_t)q_sym[2u * k] * (int64_t)side) / 96LL);
            in.lm_q8[2u * k + 1u] = y0 * 256 + (int32_t)(((int64_t)q_sym[2u * k + 1u] * (int64_t)side) / 96LL);
        }
    }

    P0HdGateDiag dg;
    uint32_t rc = p0_hd_strict_gate(&in, &cfg, &dg);
    if (out_diag) *out_diag = dg;

    /* Publish CPU1 strict gate telemetry (sole writer of c1 line!) */
    m->c1.strict_gate_reason = dg.sub_reason;
    m->c1.cand_face_count    = det_cnt;
    m->c1.primary_lv_w       = (det.w > 0) ? (uint32_t)det.w : 0u;
    m->c1.primary_iod_px     = dg.iod_q8;
    m->c1.last_err           = rc;
    uint32_t nxt = m->c1.strict_eval_seq + 1u;
    if (!nxt) nxt = 1u;
    P0_DMB_ST();
    P0_STLR(m->c1.strict_eval_seq, nxt);
    return rc;
}

uint32_t z8_p0_worker_strict_hd_gate(const int32_t  q_sym[10],
                                     uint16_t       sharpness,
                                     uint8_t        eye_detail,
                                     uint8_t        eye_std_min,
                                     uint8_t        mouth_std_min,
                                     uint8_t        flip_err_q8,
                                     uint8_t        verify_ok,
                                     P0HdGateDiag  *out_diag) {
    return z8_p0_worker_strict_hd_gate_ex(q_sym, sharpness, eye_detail, eye_std_min,
                                          mouth_std_min, flip_err_q8, verify_ok,
                                          (const Z8PbfCropGeom *)0, out_diag);
}

/* ============================================================================
 * 4. Unified 3-Entry & Auto-Supplement Planner Adapter (CPU1 Worker)
 * ============================================================================ */

static uint8_t bridge_yaw_to_src(int16_t yaw_deg) {
    if (yaw_deg <= -16) return Z8_FSRC_LEFT;
    if (yaw_deg >= 16)  return Z8_FSRC_RIGHT;
    return Z8_FSRC_FRONT;
}

static uint32_t bridge_pick_manual_slot(uint8_t used_mask, int16_t yaw_deg) {
    /* Slot 0 is ALWAYS protected as the frontal anchor! Only allocate 1..3 */
    uint8_t used = (uint8_t)(used_mask | 1u);
    uint8_t src  = bridge_yaw_to_src(yaw_deg);
    uint32_t pref = (src == Z8_FSRC_LEFT) ? 1u : (src == Z8_FSRC_RIGHT) ? 2u : 3u;
    for (uint32_t j = 0u; j < 3u; ++j) {
        uint32_t pose = 1u + ((pref - 1u + j) % 3u);
        if ((used & (1u << pose)) == 0u) return pose;
    }
    return 0u; /* 4/4 full */
}

uint32_t z8_p0_worker_eval_plan(const Z8P0WorkerPlanIn *in,
                                P0EnrollPlan           *out_plan) {
    P0EnrollPlan plan;
    memset(&plan, 0, sizeof(plan));
    plan.decision     = (uint32_t)P0_PLAN_REJECT;
    plan.assigned_vip = -1;
    plan.err_code     = PBF_MODEL;

    if (!in || !in->vault_ok || in->pend_mask != P0_PEND_MASK_BOTH ||
        in->facenp_fp == 0u || in->facenp_pcs_bad != 0u || !in->dim_ok) {
        plan.err_code = PBF_MODEL;
        goto publish;
    }

    uint8_t pose_src = bridge_yaw_to_src(in->yaw_deg);

    if (in->target_1based == 0u) {
        /* New registration entry -> check auto-detect existing person FIRST! */
        if (in->dup_slot == -2) {
            /* Single-model disagreement or ambiguous margin -> FAIL CLOSED! */
            plan.err_code = PBF_DUP_CONFLICT;
            goto publish;
        }
        if (in->dup_slot >= 0) {
            uint32_t k = (uint32_t)in->dup_slot;
            if (k >= P0_GAL_MAX_PERSONS || k >= in->person_count || !in->target_enabled) {
                plan.err_code = PBF_CHANGED;
                goto publish;
            }
            if (!in->target_trusted) {
                plan.err_code = PBF_UNTRUSTED;
                goto publish;
            }
            if (in->template_count > 6u) {
                plan.assigned_vip = (int32_t)k;
                plan.err_code     = PBF_NO_SLOT;
                goto publish;
            }
            uint32_t free_slot = bridge_pick_manual_slot(in->used_pose_mask, in->yaw_deg);
            if (free_slot == 0u) {
                plan.assigned_vip        = (int32_t)k;
                plan.existing_core_count = 4u;
                plan.err_code            = PBF_NO_SLOT;
                goto publish;
            }
            /* AUTO-SUPPLEMENT: works even when person_count == 8! Preserves Slot 0! */
            plan.decision            = (uint32_t)P0_PLAN_CONFIRM_AUTO_SUPP;
            plan.err_code            = PBF_OK;
            plan.assigned_vip        = (int32_t)k;
            plan.pose_slot           = (uint8_t)free_slot;
            plan.pose_source         = pose_src;
            plan.existing_core_count = (in->existing_core_cnt <= 4u) ? in->existing_core_cnt : 4u;
            plan.auto_detected       = 1u;
            plan.sim_q15             = in->dup_sim_q15;
            goto publish;
        }
        /* Truly new person (dup_slot == -1) */
        if (in->person_count >= P0_GAL_MAX_PERSONS) {
            plan.err_code = PBF_FULL;
            goto publish;
        }
        plan.decision            = (uint32_t)P0_PLAN_CONFIRM_NEW;
        plan.err_code            = PBF_OK;
        plan.assigned_vip        = (int32_t)in->person_count;
        plan.pose_slot           = 0u; /* Frontal anchor slot 0 */
        plan.pose_source         = pose_src;
        plan.existing_core_count = 0u;
        plan.auto_detected       = 0u;
        plan.sim_q15             = 0;
        goto publish;
    }

    /* Explicit target VIP supplement (target_1based = 1..8) */
    uint32_t ti = in->target_1based - 1u;
    if (ti >= P0_GAL_MAX_PERSONS || ti >= in->person_count || !in->target_enabled) {
        plan.err_code = PBF_CHANGED;
        goto publish;
    }
    if (!in->target_trusted) {
        plan.err_code = PBF_UNTRUSTED;
        goto publish;
    }
    if (in->dup_slot != (int32_t)ti) {
        /* Fail closed unless BOTH models agree on exact target VIP */
        plan.err_code = PBF_WRONG_VIP;
        goto publish;
    }
    uint32_t slot = 0u;
    if (in->replace_pose_1based >= 1u && in->replace_pose_1based <= 4u) {
        /* Explicit in-place sample replacement from Sample Inspector (allowed even at 4/4!) */
        if ((uint32_t)in->template_count + (uint32_t)in->replace_need_slots > 8u) {
            plan.assigned_vip        = (int32_t)ti;
            plan.existing_core_count = (in->existing_core_cnt <= 4u) ? in->existing_core_cnt : 4u;
            plan.err_code            = PBF_NO_SLOT;
            goto publish;
        }
        slot = (uint32_t)(in->replace_pose_1based - 1u);
    } else {
        if (in->template_count > 6u) {
            plan.assigned_vip = (int32_t)ti;
            plan.err_code     = PBF_NO_SLOT;
            goto publish;
        }
        slot = bridge_pick_manual_slot(in->used_pose_mask, in->yaw_deg);
        if (slot == 0u) {
            plan.assigned_vip        = (int32_t)ti;
            plan.existing_core_count = 4u;
            plan.err_code            = PBF_NO_SLOT;
            goto publish;
        }
    }
    plan.decision            = (uint32_t)P0_PLAN_CONFIRM_EXPLICIT_SUPP;
    plan.err_code            = PBF_OK;
    plan.assigned_vip        = (int32_t)ti;
    plan.pose_slot           = (uint8_t)slot;
    plan.pose_source         = pose_src;
    plan.existing_core_count = (in->existing_core_cnt <= 4u) ? in->existing_core_cnt : 4u;
    plan.auto_detected       = 0u;
    plan.sim_q15             = in->dup_sim_q15;

publish:
    if (out_plan) *out_plan = plan;
    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    m->c1.match_person_idx  = plan.assigned_vip;
    m->c1.match_sim_q15     = plan.sim_q15;
    m->c1.plan_action       = plan.decision;
    m->c1.plan_slot_idx     = plan.pose_slot;
    m->c1.last_err          = plan.err_code;
    m->c1.existing_core_cnt = plan.existing_core_count;
    uint32_t ack = m->c1.worker_ack_seq + 1u;
    if (!ack) ack = 1u;
    P0_DMB_ST();
    P0_STLR(m->c1.worker_ack_seq, ack);
    return plan.err_code;
}

/* ============================================================================
 * 5. CPU2 PB Save Publish & Low-Stack Confirmation Screen Renderer (0 Extra Heap!)
 * ============================================================================ */

void z8_p0_pb_publish_save_result(int32_t  person_idx,
                                  uint32_t sample_count,
                                  uint32_t save_rc,
                                  uint32_t vault_gen) {
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    gv->c2.save_in_progress        = 0u;
    gv->c2.last_saved_person       = person_idx;
    gv->c2.last_saved_sample_count = sample_count;
    gv->c2.last_save_rc            = save_rc;
    uint32_t pseq = gv->c2.pb_seq + 1u;
    if (!pseq) pseq = 1u;
    P0_DMB_ST();
    P0_STLR(gv->c2.pb_seq, pseq);

    volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    m->c2.pb_state            = (save_rc == 0u) ? (uint32_t)Z8_P0_PB_DONE : (uint32_t)Z8_P0_PB_ERR;
    m->c2.pb_vault_commit_gen = vault_gen;
    m->c2.pb_last_err         = save_rc;
    uint32_t ack = m->c2.pb_ack_seq + 1u;
    if (!ack) ack = 1u;
    P0_DMB_ST();
    P0_STLR(m->c2.pb_ack_seq, ack);
}

int z8_p0_pb_draw_confirm(uint8_t           *rgba_600x380,
                          uint32_t           phase,
                          uint32_t           err,
                          uint32_t           person,
                          uint8_t            target,
                          uint8_t            pose,
                          uint8_t            fixed,
                          uint8_t            auto_supp,
                          uint8_t            auto_core_cnt,
                          const uint16_t    *preview,
                          uint16_t           preview_w,
                          uint16_t           preview_h,
                          const Z8FaceVault *vault) {
    if (!rgba_600x380) return 0;
    /* Handle ALL PBF_CONFIRM (with preview), PBF_DONE, and PBF_ERROR for fixed capture
     * or unified From-Album confirmation using the Canon #0E0E10 dark dialog identity! */
    int has_prev = (preview && preview_w >= 16u && preview_w <= 160u &&
                    preview_h >= 16u && preview_h <= 160u) ? 1 : 0;
    if (phase == PBF_CONFIRM && !has_prev) return 0;
    if (phase != PBF_CONFIRM &&
        !(phase == PBF_DONE && (fixed || person > 0u)) &&
        !(phase == PBF_ERROR && (fixed || err == PBF_MULTI_FACE || err == PBF_DUP_CONFLICT))) {
        return 0;
    }

    const volatile Z8FaceP0UxMbox *m = z8_p0_ux_mbox();
    (void)P0_LDAR(m->c1.worker_ack_seq);
    P0_DMB_LD();
    uint32_t m_core = m->c1.existing_core_cnt;
    int32_t  m_vip  = m->c1.match_person_idx;

    uint32_t p1 = (target >= 1u && target <= 8u) ? (uint32_t)target
                : (person >= 1u && person <= 8u) ? person
                : (m_vip >= 0 && m_vip < 8) ? (uint32_t)(m_vip + 1) : 1u;
    uint32_t batch_cont = (auto_core_cnt & 0x80u) ? 1u : 0u;
    uint32_t core_raw = (uint32_t)(auto_core_cnt & 7u);
    uint32_t core = core_raw ? core_raw
                  : ((m_core <= 4u) ? m_core : 4u);
    uint32_t flags = (auto_supp ? Z8_P0_DIR_FLAG_AUTO_SUPP : 0u) |
                     ((core & 7u) << 1u) |
                     (((uint32_t)(target & 0xFu)) << 4u) |
                     (((uint32_t)(pose & 0xFu)) << 8u) |
                     (fixed ? 0u : Z8_P0_DIR_FLAG_FROM_ALBUM) |
                     (batch_cont ? Z8_P0_DIR_FLAG_BATCH_CONT : 0u);

    uint32_t dir_phase = (phase == PBF_CONFIRM) ? (uint32_t)Z8_P0_DIR_CONFIRM
                       : (phase == PBF_DONE)    ? (uint32_t)Z8_P0_DIR_DONE
                                                : (uint32_t)Z8_P0_DIR_ERROR;

    z8_p0_direct_confirm_render_rgba(rgba_600x380, P0_GRID_W, P0_GRID_H,
                                     dir_phase, err, p1, flags, 1u,
                                     has_prev ? preview : (const uint16_t *)0,
                                     preview_w, preview_h, vault);
    return 1;
}

/* ============================================================================
 * 6. r5 Zero-Playback Direct Confirm Bridge, Key Controller & NV12->RGB565 Cropper
 *    Balanced across .face_ux_p0 (freed ~1.6 KB), .pbf462.p0dir (.birdnp_v2), .face_vault.p0dir!
 * ============================================================================ */

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && \
    !defined(P0_UX_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#pragma clang section text=".face_ux_p0.text.p0dir" rodata=".face_ux_p0.rodata.p0dir"
#endif

P0_UX_P0_SEC void z8_p0_direct_arm_c0(uint32_t req_seq) {
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    gv->dir_c0.req_seq          = req_seq;
    gv->dir_c0.focus_btn        = 1u; /* Default right button: [确定] / [重拍] */
    gv->dir_c0.btn_op           = (uint32_t)Z8_P0_DIR_OP_NONE;
    gv->dir_c0.nav_prev         = 0u; /* Event-driven key hook: 1st press on Confirm/Error must respond immediately */
    gv->dir_c0.active_ack_phase = (uint32_t)Z8_P0_DIR_IDLE;
    P0_DMB_ST();
    P0_STLR(gv->dir_c0.magic, Z8_P0_DIRECT_MAGIC);
}

P0_UX_P0_SEC void z8_p0_direct_reset_dormant(void) {
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    P0_STLR(gv->dir_c2.portrait_va, 0ULL);
    gv->dir_c2.portrait_w   = 0u;
    gv->dir_c2.portrait_h   = 0u;
    gv->dir_c2.direct_err   = 0u;
    gv->dir_c2.reserved[1]  = 0u;
    P0_DMB_ST();
    P0_STLR(gv->dir_c2.direct_phase, (uint32_t)Z8_P0_DIR_IDLE);
    volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
    if (P0_LDAR(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) {
        P0_STLR(dc->c0.arm_active, 0u);
    }
}

P0_UX_P0_SEC int z8_p0_direct_is_active(void) {
    const volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    return (P0_LDAR(gv->dir_c2.direct_phase) != (uint32_t)Z8_P0_DIR_IDLE) ? 1 : 0;
}

P0_UX_P0_SEC uint32_t z8_p0_direct_hud_status(void) {
    const volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    uint32_t phase = P0_LDAR(gv->dir_c2.direct_phase);
    if (phase == (uint32_t)Z8_P0_DIR_IDLE) return 0u;
    uint32_t dseq = P0_LDAR(gv->dir_c2.dirty_seq);
    uint32_t useq = 0u;
    uint32_t fbtn = 1u;
    if (P0_LDAR(gv->dir_c0.magic) == Z8_P0_DIRECT_MAGIC) {
        useq = P0_LDAR(gv->dir_c0.ui_dirty_seq);
        fbtn = P0_LDAR(gv->dir_c0.focus_btn) & 1u;
    }
    uint32_t diag_tok = (phase == (uint32_t)Z8_P0_DIR_ERROR) ? z8_diag_ui_refresh_token(z8_diag_now_us()) : 0u;
    uint32_t mix = (dseq + useq + diag_tok) & 0xFFFFu;
    return UINT32_C(0x4C000000) | (mix << 8u) | (fbtn << 4u) | (phase & 0xFu);
}

static void dir_c0_emit_op(volatile Z8FaceP0GridState *gv, uint32_t op) {
    gv->dir_c0.btn_op = op;
    uint32_t nxt = gv->dir_c0.btn_seq + 1u;
    if (!nxt) nxt = 1u;
    P0_DMB_ST();
    P0_STLR(gv->dir_c0.btn_seq, nxt);
}

P0_UX_DIR_SEC int z8_p0_direct_handle_keys(const uint8_t *raw_body, uint32_t *decoded_words) {
    if (!raw_body || !decoded_words) return 0;
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    uint32_t phase = P0_LDAR(gv->dir_c2.direct_phase);
    if (phase == (uint32_t)Z8_P0_DIR_IDLE) return 0;

    if (P0_LDAR(gv->dir_c0.magic) != Z8_P0_DIRECT_MAGIC) {
        z8_p0_direct_arm_c0(P0_LDAR(gv->dir_c2.direct_req_seq));
    }

    if (phase != gv->dir_c0.active_ack_phase) {
        gv->dir_c0.active_ack_phase = phase;
        if (phase == (uint32_t)Z8_P0_DIR_CONFIRM || phase == (uint32_t)Z8_P0_DIR_ERROR ||
            (phase == (uint32_t)Z8_P0_DIR_DONE &&
             (P0_LDAR(gv->dir_c2.flags) & Z8_P0_DIR_FLAG_BATCH_CONT) != 0u)) {
            P0_STLR(gv->dir_c0.focus_btn, 1u);
            uint32_t us = gv->dir_c0.ui_dirty_seq + 1u;
            if (!us) us = 1u;
            P0_STLR(gv->dir_c0.ui_dirty_seq, us);
        }
    }

    uint16_t cur_mask = p0_face_grid_decode_hw_keys(raw_body, decoded_words, 1);
    /* Strictly strip all navigation/OK/MENU/PLAY/DELETE/S2 bits so nothing leaks to LiveView or Menu */
    decoded_words[0] &= ~UINT32_C(0x400080F0);
    decoded_words[1] &= ~UINT32_C(0x0000C003);
    decoded_words[2] &= ~UINT32_C(0x00108000);

    uint16_t prev = (uint16_t)(gv->dir_c0.nav_prev & 0xFFFFu);
    gv->dir_c0.nav_prev = (uint32_t)cur_mask;
    uint16_t edge = (uint16_t)(cur_mask & (uint16_t)(~prev));
    if (edge == 0u) return 1;

    /* Never allow cancellation while card write is in flight */
    if (phase == (uint32_t)Z8_P0_DIR_SAVING) return 1;

    if (phase == (uint32_t)Z8_P0_DIR_CONFIRM || phase == (uint32_t)Z8_P0_DIR_ERROR) {
        if ((edge & (P0_KEY_LEFT | P0_KEY_RIGHT)) != 0u) {
            uint32_t cur_f = P0_LDAR(gv->dir_c0.focus_btn) & 1u;
            uint32_t nf = ((edge & P0_KEY_LEFT) != 0u) ? 0u : 1u;
            if (nf != cur_f) {
                P0_STLR(gv->dir_c0.focus_btn, nf);
                uint32_t us = gv->dir_c0.ui_dirty_seq + 1u;
                if (!us) us = 1u;
                P0_STLR(gv->dir_c0.ui_dirty_seq, us);
            }
        } else if ((edge & P0_KEY_OK) != 0u) {
            uint32_t fb = P0_LDAR(gv->dir_c0.focus_btn) & 1u;
            uint32_t op = (phase == (uint32_t)Z8_P0_DIR_CONFIRM)
                        ? (fb ? (uint32_t)Z8_P0_DIR_OP_CONFIRM : (uint32_t)Z8_P0_DIR_OP_CANCEL)
                        : (fb ? (uint32_t)Z8_P0_DIR_OP_RESHOOT : (uint32_t)Z8_P0_DIR_OP_CANCEL);
            dir_c0_emit_op(gv, op);
        } else if ((edge & P0_KEY_MENU) != 0u) {
            dir_c0_emit_op(gv, (uint32_t)Z8_P0_DIR_OP_CANCEL);
        }
        return 1;
    }

    if (phase == (uint32_t)Z8_P0_DIR_EXTRACTING) {
        if ((edge & P0_KEY_MENU) != 0u) {
            dir_c0_emit_op(gv, (uint32_t)Z8_P0_DIR_OP_CANCEL);
        }
        return 1;
    }

    if (phase == (uint32_t)Z8_P0_DIR_DONE) {
        if ((P0_LDAR(gv->dir_c2.flags) & Z8_P0_DIR_FLAG_BATCH_CONT) != 0u) {
            if ((edge & (P0_KEY_LEFT | P0_KEY_RIGHT)) != 0u) {
                uint32_t cur_f = P0_LDAR(gv->dir_c0.focus_btn) & 1u;
                uint32_t nf = ((edge & P0_KEY_LEFT) != 0u) ? 0u : 1u;
                if (nf != cur_f) {
                    P0_STLR(gv->dir_c0.focus_btn, nf);
                    uint32_t us = gv->dir_c0.ui_dirty_seq + 1u;
                    if (!us) us = 1u;
                    P0_STLR(gv->dir_c0.ui_dirty_seq, us);
                }
            } else if ((edge & P0_KEY_OK) != 0u) {
                uint32_t fb = P0_LDAR(gv->dir_c0.focus_btn) & 1u;
                dir_c0_emit_op(gv, fb ? (uint32_t)Z8_P0_DIR_OP_CONTINUE : (uint32_t)Z8_P0_DIR_OP_CANCEL);
            } else if ((edge & P0_KEY_MENU) != 0u) {
                dir_c0_emit_op(gv, (uint32_t)Z8_P0_DIR_OP_CANCEL);
            }
            return 1;
        }
        if ((edge & (P0_KEY_OK | P0_KEY_MENU)) != 0u) {
            dir_c0_emit_op(gv, (uint32_t)Z8_P0_DIR_OP_CANCEL);
        }
        return 1;
    }

    return 1;
}

static inline uint8_t dir_clamp_u8(int32_t v) {
    return (v <= 0) ? 0u : (v >= 255) ? 255u : (uint8_t)v;
}

static inline int32_t dir_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

/* Unified pure-integer enrollment crop geometry (HeadInd dual-anchor + soft eye constraint + 4-border clamp).
 * Shared as single source of truth across portrait preview, pbf_crop 96x96 tile, HD Strict Gate, and r7 Eye Gate. */
P0_UX_P0_SEC Z8PbfCropGeom z8_pbf_compute_crop_geom(uint32_t img_w,
                                                    uint32_t img_h,
                                                    Z8PbfBox face_box,
                                                    int      has_head,
                                                    Z8PbfBox head_box,
                                                    int      has_eyes,
                                                    int32_t  elx,
                                                    int32_t  ely,
                                                    int32_t  erx,
                                                    int32_t  ery,
                                                    int      use_npu_face_bias,
                                                    int      full_override) {
    Z8PbfCropGeom out = { 0, 0, 0, 0u };
    int32_t iw = (int32_t)img_w;
    int32_t ih = (int32_t)img_h;
    if (iw < 32 || ih < 32) return out;
    int32_t min_wh = (iw < ih) ? iw : ih;

    if (full_override) {
        out.side  = min_wh;
        out.x0    = (iw - min_wh) / 2;
        out.y0    = (ih - min_wh) / 2;
        out.valid = 1u;
        return out;
    }
    if (face_box.w <= 0 || face_box.h <= 0) return out;

    int32_t fw        = face_box.w;
    int32_t fh        = face_box.h;
    int32_t fcx       = face_box.x + (fw / 2);
    int32_t fcy       = face_box.y + (fh / 2);
    int32_t face_side = (fw > fh) ? fw : fh;

    int32_t anchor_cx   = fcx;
    int32_t anchor_cy   = fcy;
    int32_t anchor_side = face_side;

    if (use_npu_face_bias) {
        /* Mirror z8_face_geom_v2.c:268-362 HeadInd dual-anchor (or -16% upward fallback)
         * specifically for chin-biased Nikon NPU FaceInd boxes. */
        int use_head_dual = 0;
        if (has_head && head_box.w >= 4 && head_box.h >= 4) {
            int32_t ix0 = (face_box.x > head_box.x) ? face_box.x : head_box.x;
            int32_t iy0 = (face_box.y > head_box.y) ? face_box.y : head_box.y;
            int32_t ix1 = (face_box.x + fw < head_box.x + head_box.w) ? (face_box.x + fw) : (head_box.x + head_box.w);
            int32_t iy1 = (face_box.y + fh < head_box.y + head_box.h) ? (face_box.y + fh) : (head_box.y + head_box.h);
            int32_t head_side = (head_box.w > head_box.h) ? head_box.w : head_box.h;
            if (ix1 > ix0 && iy1 > iy0 && head_side >= (face_side * 75) / 100) {
                use_head_dual = 1;
            }
        }
        if (use_head_dual) {
            int32_t hw = head_box.w, hh = head_box.h;
            int32_t hcy = head_box.y + (hh / 2);
            int32_t head_side = (hw > hh) ? hw : hh;
            anchor_cx = dir_clamp_i32(fcx, head_box.x + hw / 6, head_box.x + hw - hw / 6);
            anchor_cy = hcy + (hh * 6) / 100;
            /* 78% of HeadInd clamped to [1.00x .. 1.45x] FaceInd (avoids double-expansion before 1.50x tile) */
            int32_t head_scale = (head_side * 78 + 50) / 100;
            int32_t max_scale  = (face_side * 145 + 50) / 100;
            anchor_side = dir_clamp_i32(head_scale, face_side, max_scale);
            /* Encompassment guard: keep FaceInd safely inside the 1.20x core window */
            int32_t roi_half = (anchor_side * 60) / 100;
            if (face_box.y < anchor_cy - roi_half) {
                int32_t need_up = (anchor_cy - roi_half) - face_box.y;
                anchor_cy -= (need_up < hh / 4) ? need_up : (hh / 4);
            } else if (face_box.y + fh > anchor_cy + roi_half &&
                       face_box.y + fh <= head_box.y + hh + hh / 12) {
                int32_t need_dn = (face_box.y + fh) - (anchor_cy + roi_half);
                anchor_cy += (need_dn < hh / 6) ? need_dn : (hh / 6);
            }
        } else {
            /* HeadInd unavailable -> shift raw FaceInd upward by 16% of face height */
            int32_t dy_up = (fh * 16) / 100;
            anchor_cy = fcy - dy_up;
        }
    }

    int32_t side = (anchor_side * 3) / 2;
    if (side < 32) side = 32;
    if (side > min_wh) side = min_wh;

    int32_t x0 = anchor_cx - (side / 2);
    int32_t y0 = anchor_cy - (side / 2);

    /* Soft eye-line framing constraint: nudge eye midpoint gently toward [38%, 45%] of tile height
     * (capped at side / 8 so pitched/tilted poses never cause unnatural jumps). */
    if (has_eyes && elx >= 0 && elx < iw && ely >= 0 && ely < ih &&
        erx >= 0 && erx < iw && ery >= 0 && ery < ih) {
        int32_t eye_y = (ely + ery) / 2;
        int32_t lo_y  = y0 + (side * 38) / 100;
        int32_t hi_y  = y0 + (side * 45) / 100;
        int32_t cap   = side / 8;
        if (eye_y < lo_y) {
            int32_t d = lo_y - eye_y;
            if (d > cap) d = cap;
            y0 -= d;
        } else if (eye_y > hi_y) {
            int32_t d = eye_y - hi_y;
            if (d > cap) d = cap;
            y0 += d;
        }
    }

    /* Four-border safe window clamp: eliminates top/bottom/left/right border-replication smearing */
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 + side > iw) x0 = iw - side;
    if (y0 + side > ih) y0 = ih - side;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;

    out.x0    = x0;
    out.y0    = y0;
    out.side  = side;
    out.valid = 1u;
    return out;
}

/* Compute LAND5 eye-mouth-centered face box inside 96x96 tile for 64x64 sample-wall vault thumbnails.
 * z8_face_vault_pack_rgb565_from_nv12 expands this box by 1.30x and shifts -4% up so eyes sit ~36-40%. */
P0_UX_DIR_SEC void z8_p0_thumb_box_from_land5(const int32_t q_sym[10],
                                              uint32_t      edist_q8,
                                              int32_t       em_v_q8,
                                              int32_t      *out_x0,
                                              int32_t      *out_y0,
                                              int32_t      *out_x1,
                                              int32_t      *out_y1) {
    if (!q_sym || !out_x0 || !out_y0 || !out_x1 || !out_y1) return;
    int32_t mx  = (q_sym[0] + q_sym[2]) >> 1;
    int32_t my  = (q_sym[1] + q_sym[3]) >> 1;
    int32_t mmx = (q_sym[6] + q_sym[8]) >> 1;
    int32_t mmy = (q_sym[7] + q_sym[9]) >> 1;
    int32_t cx  = (((mx + mmx) >> 1) + 128) >> 8;
    int32_t cy  = (((my + mmy) >> 1) + 128) >> 8;

    uint32_t iod_px = (edist_q8 + 128u) >> 8;
    uint32_t em_px  = (em_v_q8 > 0)
                    ? (uint32_t)(((uint64_t)edist_q8 * (uint64_t)(uint32_t)em_v_q8 + 32768ULL) >> 16)
                    : iod_px;
    uint32_t ref_px = (iod_px > em_px) ? iod_px : em_px;
    int32_t  f_side = dir_clamp_i32((int32_t)((ref_px * 22u + 5u) / 10u), 36, 74);

    int32_t x0 = dir_clamp_i32(cx - (f_side >> 1), 0, 96 - f_side);
    int32_t y0 = dir_clamp_i32(cy - (f_side >> 1), 0, 96 - f_side);
    *out_x0 = x0;
    *out_y0 = y0;
    *out_x1 = x0 + f_side;
    *out_y1 = y0 + f_side;
}

/* Pure-integer studio-range BT.601 NV12 -> out_w x out_h RGB565 portrait cropper from explicit crop geom */
P0_UX_P0_SEC int z8_p0_direct_rgb565_from_crop(const Z8PbfImage *img,
                                               Z8PbfCropGeom     crop,
                                               uint16_t         *out_rgb565,
                                               uint32_t          out_w,
                                               uint32_t          out_h) {
    if (!img || !img->y || !img->uv || !out_rgb565 || !crop.valid) return 0;
    if (img->w < 32u || img->h < 32u || img->stride < img->w || out_w < 16u || out_h < 16u) return 0;

    int32_t iw = (int32_t)img->w;
    int32_t ih = (int32_t)img->h;
    int32_t min_wh = (iw < ih) ? iw : ih;
    int32_t pside = crop.side;
    if (pside < 32) pside = 32;
    if (pside > min_wh) pside = min_wh;

    int32_t cx0 = crop.x0;
    int32_t cy0 = crop.y0;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx0 + pside > iw) cx0 = iw - pside;
    if (cy0 + pside > ih) cy0 = ih - pside;

    int32_t max_x_q8 = (iw - 1) * 256;
    int32_t max_y_q8 = (ih - 1) * 256;
    int32_t step_x_q16 = (pside * 65536) / (int32_t)out_w;
    int32_t step_y_q16 = (pside * 65536) / (int32_t)out_h;

    int32_t sy_q16 = cy0 * 65536 + (step_y_q16 / 2) - 32768;
    for (uint32_t oy = 0u; oy < out_h; ++oy, sy_q16 += step_y_q16) {
        int32_t sy_q8 = sy_q16 >> 8;
        if (sy_q8 < 0) sy_q8 = 0;
        if (sy_q8 > max_y_q8) sy_q8 = max_y_q8;
        int32_t y0 = sy_q8 >> 8, fy = sy_q8 & 255;
        int32_t y1 = (y0 + 1 < ih) ? (y0 + 1) : y0;
        int32_t wy0 = 256 - fy;
        const uint8_t *yrow0 = img->y + (uint32_t)y0 * img->stride;
        const uint8_t *yrow1 = img->y + (uint32_t)y1 * img->stride;
        int32_t uy = (sy_q8 + 128) >> 8;
        if (uy >= ih) uy = ih - 1;
        const uint8_t *uvrow = img->uv + (uint32_t)(uy >> 1) * img->stride;

        uint16_t *dst_row = out_rgb565 + oy * out_w;
        int32_t sx_q16 = cx0 * 65536 + (step_x_q16 / 2) - 32768;
        for (uint32_t ox = 0u; ox < out_w; ++ox, sx_q16 += step_x_q16) {
            int32_t sx_q8 = sx_q16 >> 8;
            if (sx_q8 < 0) sx_q8 = 0;
            if (sx_q8 > max_x_q8) sx_q8 = max_x_q8;
            int32_t x0 = sx_q8 >> 8, fx = sx_q8 & 255;
            int32_t x1 = (x0 + 1 < iw) ? (x0 + 1) : x0;
            int32_t wx0 = 256 - fx;

            int32_t yt = (int32_t)yrow0[x0] * wx0 + (int32_t)yrow0[x1] * fx;
            int32_t yb = (int32_t)yrow1[x0] * wx0 + (int32_t)yrow1[x1] * fx;
            int32_t yv = (yt * wy0 + yb * fy + 32768) >> 16;

            int32_t ux = (sx_q8 + 128) >> 8;
            if (ux >= iw) ux = iw - 1;
            uint32_t u_idx = (uint32_t)ux & ~1u;
            int32_t uv_u = (int32_t)uvrow[u_idx] - 128;
            int32_t uv_v = (int32_t)uvrow[u_idx + 1u] - 128;

            int32_t a = (yv - 16) * 298 + 128;
            uint8_t r = dir_clamp_u8((a + 409 * uv_v) >> 8);
            uint8_t g = dir_clamp_u8((a - 100 * uv_u - 208 * uv_v) >> 8);
            uint8_t b = dir_clamp_u8((a + 516 * uv_u) >> 8);
            dst_row[ox] = (uint16_t)((((uint32_t)r >> 3u) << 11u) |
                                     (((uint32_t)g >> 2u) << 5u) |
                                     ((uint32_t)b >> 3u));
        }
    }
    return 1;
}

P0_UX_P0_SEC int z8_p0_direct_rgb565_from_nv12(const Z8PbfImage *img,
                                               Z8PbfBox          face_box,
                                               uint16_t         *out_rgb565,
                                               uint32_t          out_w,
                                               uint32_t          out_h) {
    if (!img) return 0;
    Z8PbfBox zhead = { 0, 0, 0, 0 };
    Z8PbfCropGeom cg = z8_pbf_compute_crop_geom(
        img->w, img->h, face_box, 0, zhead, 0, 0, 0, 0, 0, 0, 0
    );
    return z8_p0_direct_rgb565_from_crop(img, cg, out_rgb565, out_w, out_h);
}

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && \
    !defined(P0_UX_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#pragma clang section text=".pbf462.p0dir" rodata=".face_ux_p0.rodata.p0dir"
#endif

static Z8_DIAG_SEC_EXT2 Z8_DIAG_NOINLINE void dir_c2_set_phase_ex(volatile Z8FaceP0GridState *gv, uint32_t phase, uint32_t err, int skip_diag) {
    if (phase == (uint32_t)Z8_P0_DIR_ERROR && !skip_diag) {
        z8_diag_on_dir_err(gv->dir_c2.direct_req_seq, err, gv->dir_c2.reserved[4]);
    }
    gv->dir_c2.direct_err = err;
    uint32_t ds = gv->dir_c2.dirty_seq + 1u;
    if (!ds) ds = 1u;
    gv->dir_c2.dirty_seq = ds;
    P0_DMB_ST();
    P0_STLR(gv->dir_c2.direct_phase, phase);
}

static Z8_DIAG_SEC_EXT2 Z8_DIAG_NOINLINE void dir_c2_set_phase(volatile Z8FaceP0GridState *gv, uint32_t phase, uint32_t err) {
    dir_c2_set_phase_ex(gv, phase, err, 0);
}

static Z8_DIAG_SEC_EXT2 Z8_DIAG_NOINLINE void dir_c2_fail_det(volatile Z8FaceP0GridState *gv, Z8Pbf *p, uint64_t now_us,
                                                              uint32_t ecode, uint32_t dsub, int n, uint32_t orient,
                                                              uint8_t tier, const Z8PbfBox *latch) {
    p->started = now_us;
    z8_diag_on_dir_err_det(p->request_seq, ecode, dsub, (uint32_t)(n > 0 ? n : 0),
                           p->view.image.w, p->view.image.h, orient, (uint32_t)tier,
                           latch, p->view.boxes, (uint32_t)(n > 0 ? n : 0));
    dir_c2_set_phase_ex(gv, (uint32_t)Z8_P0_DIR_ERROR, ecode, 1);
}

static P0_UX_P0_SEC void dir_c2_finish_idle(volatile Z8FaceP0GridState *gv,
                               volatile Z8EnrollSharedBlock *sh,
                               volatile Z8P0DcfCapMbox *dc,
                               Z8Pbf *p,
                               int abort_job) {
    if (abort_job && p) {
        PBF_SET(p->cancel, 1u);
        uint32_t s = PBF_GET(p->job);
        if (s == PBJ_LOAD || s == PBJ_QUEUE || s == PBJ_REPLY) {
            (void)z8_pbf_cas_job(p, s, PBJ_IDLE);
        } else if (s == PBJ_READY) {
            (void)z8_pbf_cas_job(p, s, PBJ_ABORT);
        }
    }
    P0_STLR(gv->dir_c2.portrait_va, 0ULL);
    gv->dir_c2.portrait_w  = 0u;
    gv->dir_c2.portrait_h  = 0u;
    gv->dir_c2.reserved[1] = 0u;
    dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_IDLE, 0u);
    if (dc && P0_LDAR(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) {
        P0_STLR(dc->c0.arm_active, 0u);
    }
    if (sh && P0_LDAR(sh->magic) == Z8_ENROLL_SHARED_MAGIC &&
        sh->version == Z8_ENROLL_SHARED_VERSION && P0_LDAR(sh->pb_stage) == 4u) {
        P0_STLR(sh->pb_stage, 0u);
    }
}

static P0_UX_P0_SEC int dir_c2_pop_btn(volatile Z8FaceP0GridState *gv, uint32_t *out_op) {
    if (P0_LDAR(gv->dir_c0.magic) != Z8_P0_DIRECT_MAGIC) return 0;
    uint32_t bs = P0_LDAR(gv->dir_c0.btn_seq);
    if (bs == gv->dir_c2.reserved[0]) return 0;
    P0_DMB_LD();
    uint32_t op = gv->dir_c0.btn_op;
    gv->dir_c2.reserved[0] = bs;
    if (out_op) *out_op = op;
    return 1;
}

P0_UX_DIR_SEC int z8_p0_direct_poll(Z8Pbf *p, uint64_t now_us, int paused, char out_path[32]) {
    volatile Z8FaceP0GridState   *gv = z8_p0_grid_view();
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    volatile Z8P0DcfCapMbox      *dc = z8_p0_dcf_cap_mbox();
    uint32_t phase = P0_LDAR(gv->dir_c2.direct_phase);
    int sh_ok = (P0_LDAR(sh->magic) == Z8_ENROLL_SHARED_MAGIC &&
                 sh->version == Z8_ENROLL_SHARED_VERSION) ? 1 : 0;

    if (phase == (uint32_t)Z8_P0_DIR_IDLE) {
        if (paused || !p || !p->media || p->view.phase != 0u || !sh_ok) return 0;
        uint32_t req = P0_LDAR(sh->pb_req_seq);
        if (!req || !sh->photo_capture || P0_LDAR(sh->pb_abort_seq) == req ||
            p->opened_seq == req) return 0;
        if (P0_LDAR(dc->c0.magic) != Z8_P0_DCF_CAP_MAGIC ||
            P0_LDAR(dc->dcf.closed_req_seq) != req || dc->dcf.path[0] == '\0') return 0;

        uint32_t job = PBF_GET(p->job);
        if (job == PBJ_REPLY) { PBF_SET(p->job, PBJ_IDLE); job = PBJ_IDLE; }
        if (job != PBJ_IDLE) return 1;

        /* Wait for physical S2 release + DCF quiesce before card read / NPU:
         *  - Single-shot (burst_extra_cnt == 0): 50 ms after DCF finalize+close (unchanged).
         *  - Burst shot (s2_phys_down == 1 or burst_extra_cnt > 0): stay in IDLE while S2 is
         *    physically held (with an 8 s + 500 ms DCF-silence safety cap), then wait 250 ms
         *    after the latest photo DCF activity so all burst frames finish flushing cleanly. */
        uint64_t cus = dc->dcf.closed_us;
        uint64_t aus = P0_LDAR(dc->dcf.last_activity_us);
        uint64_t quiet_ref = (aus > cus) ? aus : cus;
        uint32_t burst_n = P0_LDAR(dc->dcf.burst_extra_cnt);
        uint64_t wait_us = (burst_n != 0u) ? UINT64_C(250000) : UINT64_C(50000);
        uint8_t  s2_down = __atomic_load_n(&sh->key_filter.s2_phys_down, __ATOMIC_ACQUIRE);
        if (s2_down != 0u) {
            int stale_s2 = (cus != 0u && now_us >= cus && (now_us - cus) >= UINT64_C(8000000) &&
                            quiet_ref != 0u && now_us >= quiet_ref &&
                            (now_us - quiet_ref) >= UINT64_C(500000)) ? 1 : 0;
            if (!stale_s2) return 1;
        }
        if (quiet_ref != 0u && now_us >= quiet_ref && (now_us - quiet_ref) < wait_us) return 1;

        if (out_path) {
            for (uint32_t i = 0u; i < 31u; ++i) {
                char c = dc->dcf.path[i];
                out_path[i] = c;
                if (c == '\0') break;
            }
            out_path[31] = '\0';
        }

        p->request_seq  = req;
        p->request_gen  = sh->photo_gen;
        p->request_vgen = sh->photo_vgen;
        p->target       = sh->photo_target;
        {
            const volatile Z8FaceP0UxMbox *um = z8_p0_ux_mbox();
            uint8_t repl = 0u, bnew = 0u;
            if (P0_LDAR(um->c0.magic) == Z8_P0_UX_MBOX_MAGIC && um->c0.reserved[1] == req) {
                if (um->c0.reserved[0] <= 4u) repl = (uint8_t)um->c0.reserved[0];
                if ((um->c0.reserved[2] & Z8_P0_SESS_FLAG_BATCH_NEW) != 0u) bnew = 1u;
            }
            p->replace_pose_1based = repl;
            p->batch_active        = bnew;
        }
        p->epoch        = PBF_GET(*p->media);
        p->started      = now_us;
        p->session_at   = now_us;
        PBF_SET(p->lease_us, now_us);
        PBF_SET(p->cancel, 0u);
        PBF_SET(p->event, 0u);
        p->view.target        = (uint8_t)(p->target & 0xFu);
        p->view.fixed         = 1u;
        p->view.auto_supp     = 0u;
        p->view.auto_core_cnt = 0u;
        p->view.sel           = 0u;
        p->view.count         = 0u;
        p->view.hi_res        = 0u;
        p->view.detail        = 0u;
        p->view.preview       = (const uint16_t *)0;
        p->view.preview_w     = 0u;
        p->view.preview_h     = 0u;

        gv->dir_c2.direct_req_seq = req;
        gv->dir_c2.person_1based  = p->target;
        gv->dir_c2.flags          = ((p->target & 0xFu) << 4u);
        P0_STLR(gv->dir_c2.portrait_va, 0ULL);
        gv->dir_c2.portrait_w     = 0u;
        gv->dir_c2.portrait_h     = 0u;
        gv->dir_c2.decode_ms      = 0u;
        gv->dir_c2.infer_ms       = 0u;
        gv->dir_c2.fast_tier      = 0u;
        gv->dir_c2.reserved[0]    = (P0_LDAR(gv->dir_c0.magic) == Z8_P0_DIRECT_MAGIC)
                                  ? P0_LDAR(gv->dir_c0.btn_seq) : 0u;
        gv->dir_c2.reserved[1]    = 1u; /* decoding */
        P0_STLR(sh->pb_stage, 4u);
        z8_diag_ev_enr_start(1u, p->target, req);
        dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_EXTRACTING, 0u);
        p->opened_seq             = req;
        return 2;
    }

    uint32_t req = gv->dir_c2.direct_req_seq;
    if (paused || !p || !sh_ok ||
        (phase != (uint32_t)Z8_P0_DIR_SAVING && P0_LDAR(sh->pb_abort_seq) == req)) {
        dir_c2_finish_idle(gv, sh_ok ? sh : (volatile Z8EnrollSharedBlock *)0, dc, p, 1);
        return 1;
    }

    uint32_t op = (uint32_t)Z8_P0_DIR_OP_NONE;
    int has_btn = dir_c2_pop_btn(gv, &op);

    if (phase == (uint32_t)Z8_P0_DIR_EXTRACTING) {
        if (has_btn && op == (uint32_t)Z8_P0_DIR_OP_CANCEL) {
            dir_c2_finish_idle(gv, sh, dc, p, 1);
            return 1;
        }
        uint32_t job = PBF_GET(p->job);
        if (job == PBJ_READY || job == PBJ_REPLY) {
            uint64_t dt = (now_us >= p->started) ? (now_us - p->started) : 0u;
            gv->dir_c2.infer_ms      = (dt < UINT64_C(65535000)) ? (uint16_t)(dt / 1000u) : 65535u;
        }
        if (job == PBJ_READY) {
            gv->dir_c2.person_1based = p->person;
            gv->dir_c2.flags = (p->view.auto_supp ? Z8_P0_DIR_FLAG_AUTO_SUPP : 0u) |
                               (((uint32_t)(p->view.auto_core_cnt & 7u)) << 1u) |
                               (((uint32_t)(p->target & 0xFu)) << 4u) |
                               (((uint32_t)(p->pose & 0xFu)) << 8u);
            if (P0_LDAR(gv->dir_c2.portrait_va) == 0ULL &&
                PBF_GET(p->preview_valid) && p->preview_w >= 16u && p->preview_h >= 16u) {
                gv->dir_c2.portrait_w = p->preview_w;
                gv->dir_c2.portrait_h = p->preview_h;
                P0_STLR(gv->dir_c2.portrait_va, (uint64_t)(uintptr_t)p->preview_rgb565);
            }
            PBF_SET(p->lease_us, now_us);
            p->started = now_us;
            dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_CONFIRM, 0u);
            return 1;
        }
        if (job == PBJ_REPLY) {
            uint32_t err = p->result ? p->result : PBF_QUALITY;
            gv->dir_c2.person_1based = p->person;
            PBF_SET(p->job, PBJ_IDLE);
            p->started = now_us;
            dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, err);
            return 1;
        }
        if (now_us >= p->started && (now_us - p->started) > UINT64_C(12000000)) {
            uint32_t s = job;
            if (s == PBJ_LOAD || s == PBJ_QUEUE) {
                (void)z8_pbf_cas_job(p, s, PBJ_IDLE);
            }
            z8_p0_ux_mbox()->c1.reserved[0] = (s & 0xFFu) | (1u << 16u);
            p->started = now_us;
            dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, PBF_BUSY);
        }
        return 1;
    }

    if (phase == (uint32_t)Z8_P0_DIR_CONFIRM) {
        PBF_SET(p->lease_us, now_us);
        if (PBF_GET(p->job) == PBJ_REPLY) {
            uint32_t err = p->result ? p->result : PBF_CHANGED;
            gv->dir_c2.person_1based = p->person;
            PBF_SET(p->job, PBJ_IDLE);
            p->started = now_us;
            dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, err);
            return 1;
        }
        if (now_us >= p->session_at && (now_us - p->session_at) > UINT64_C(90000000)) {
            dir_c2_finish_idle(gv, sh, dc, p, 1);
            return 1;
        }
        if (has_btn && op == (uint32_t)Z8_P0_DIR_OP_CANCEL) {
            dir_c2_finish_idle(gv, sh, dc, p, 1);
            return 1;
        }
        if (has_btn && op == (uint32_t)Z8_P0_DIR_OP_CONFIRM) {
            volatile Z8AiUiState *u = z8_ai_ui_state();
            volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
            if (p->gen != u->fp_gallery_saved_gen || p->vgen != vc->vault_saved_gen ||
                p->gen != P0_LDAR(u->fp_gallery_dirty_gen) || p->vgen != P0_LDAR(vc->vault_dirty_gen) ||
                u->enroll_state != Z8_ENROLL_IDLE || P0_LDAR(u->gal_save_status) == 1u) {
                (void)z8_pbf_cas_job(p, PBJ_READY, PBJ_ABORT);
                p->started = now_us;
                dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, PBF_BUSY);
                return 1;
            }
            p->started = now_us;
            if (z8_pbf_cas_job(p, PBJ_READY, PBJ_COMMIT)) {
                dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_SAVING, 0u);
            } else {
                dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, PBF_CHANGED);
            }
            return 1;
        }
        return 1;
    }

    if (phase == (uint32_t)Z8_P0_DIR_SAVING) {
        if (PBF_GET(p->job) == PBJ_REPLY) {
            uint32_t err = p->result;
            if (!err) {
                volatile Z8AiUiState *u = z8_ai_ui_state();
                volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
                uint32_t status = P0_LDAR(u->gal_save_status);
                if (status == 2u && vc->vault_loaded && vc->magic == Z8_FACE_VAULT_CTRL_MAGIC &&
                    u->fp_gallery_saved_gen == p->gen + 1u && u->fp_gallery_dirty_gen == p->gen + 1u &&
                    vc->vault_saved_gen == p->vgen + 1u && vc->vault_dirty_gen == p->vgen + 1u) {
                    uint32_t post_cnt = 1u;
                    if (p->person >= 1u && p->person <= 8u) {
                        const Z8FaceVault *vv = (const Z8FaceVault *)(uintptr_t)P0_LDAR(vc->vault_ptr_va);
                        if (vv && vv->hdr.magic == Z8_FACE_VAULT_MAGIC) {
                            uint32_t cnt = 0u;
                            for (uint32_t si = 0u; si < Z8_FACE_VAULT_CORE_SLOTS; ++si) {
                                if (vv->entries[p->person - 1u][si].meta.valid) cnt++;
                            }
                            if (cnt >= 1u) post_cnt = cnt;
                        } else {
                            post_cnt = (uint32_t)(p->view.auto_core_cnt + 1u);
                            if (post_cnt > 4u) post_cnt = 4u;
                        }
                    }
                    uint32_t batch_cont = (p->batch_active && !p->view.auto_supp && post_cnt < 4u &&
                                           p->person >= 1u && p->person <= 8u) ? 1u : 0u;
                    gv->dir_c2.person_1based = p->person;
                    gv->dir_c2.flags = (p->view.auto_supp ? Z8_P0_DIR_FLAG_AUTO_SUPP : 0u) |
                                       ((post_cnt & 7u) << 1u) |
                                       (((uint32_t)(p->target & 0xFu)) << 4u) |
                                       (((uint32_t)(p->pose & 0xFu)) << 8u) |
                                       (batch_cont ? Z8_P0_DIR_FLAG_BATCH_CONT : 0u);
                    z8_p0_pb_publish_save_result((p->person >= 1u && p->person <= 8u) ? (int32_t)(p->person - 1u) : -1,
                                                 post_cnt, 0u, vc->vault_saved_gen);
                    PBF_SET(p->job, PBJ_IDLE);
                    p->started = now_us;
                    dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_DONE, 0u);
                    return 1;
                }
                if (status == 3u || (now_us >= p->started && (now_us - p->started) > UINT64_C(12000000))) {
                    z8_p0_ux_mbox()->c1.reserved[0] = Z8_DIAG_PBF_SUB_SAVE_COMMIT_IO_FAIL;
                    err = PBF_SAVE;
                } else {
                    return 1;
                }
            }
            PBF_SET(p->job, PBJ_IDLE);
            z8_p0_pb_publish_save_result(-1, 0u, err, 0u);
            p->started = now_us;
            dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, err);
            return 1;
        }
        if (now_us >= p->started && (now_us - p->started) > UINT64_C(12000000)) {
            z8_p0_ux_mbox()->c1.reserved[0] = (PBF_GET(p->job) & 0xFFu) | (2u << 16u);
            p->started = now_us;
            dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, PBF_BUSY);
        }
        return 1;
    }

    if (phase == (uint32_t)Z8_P0_DIR_DONE) {
        int bcont = ((gv->dir_c2.flags & Z8_P0_DIR_FLAG_BATCH_CONT) != 0u) ? 1 : 0;
        if (bcont && has_btn && op == (uint32_t)Z8_P0_DIR_OP_CONTINUE) {
            uint32_t next_tgt = gv->dir_c2.person_1based & 0xFu;
            dir_c2_finish_idle(gv, sh, dc, p, 0);
            if (next_tgt >= 1u && next_tgt <= 8u) {
                (void)z8_fp_photo_session_ex(next_tgt, 1u, 0u, Z8_P0_SESS_FLAG_BATCH_NEW);
            }
            return 1;
        }
        uint64_t lim_us = bcont ? UINT64_C(60000000) : UINT64_C(1500000);
        if ((has_btn && op == (uint32_t)Z8_P0_DIR_OP_CANCEL) ||
            (now_us >= p->started && (now_us - p->started) >= lim_us)) {
            dir_c2_finish_idle(gv, sh, dc, p, 0);
        }
        return 1;
    }

    if (phase == (uint32_t)Z8_P0_DIR_ERROR) {
        if (has_btn && op == (uint32_t)Z8_P0_DIR_OP_RESHOOT) {
            uint32_t orig_tgt = sh->photo_target & 0xFu;
            uint32_t orig_rep = p->replace_pose_1based;
            uint32_t orig_flg = p->batch_active ? Z8_P0_SESS_FLAG_BATCH_NEW : 0u;
            dir_c2_finish_idle(gv, sh, dc, p, 1);
            (void)z8_fp_photo_session_ex(orig_tgt, 1u, orig_rep, orig_flg);
            return 1;
        }
        if ((has_btn && op == (uint32_t)Z8_P0_DIR_OP_CANCEL) ||
            (now_us >= p->started && (now_us - p->started) > UINT64_C(60000000))) {
            dir_c2_finish_idle(gv, sh, dc, p, 1);
        }
        return 1;
    }

    return 0;
}

/* Pure-integer native 540x540 HD sharpness (matches z8_face_crop_sharpness_y, zero external link) */
static P0_UX_P0_SEC uint32_t dir_native_sharp_y(const Z8PbfImage *img, Z8PbfBox b) {
    if (!img || !img->y || img->stride < 8u || b.w < 8 || b.h < 8) return 0u;
    int32_t ix0 = b.x + (b.w / 5);
    int32_t ix1 = b.x + b.w - (b.w / 5);
    int32_t iy0 = b.y + (b.h / 5);
    int32_t iy1 = b.y + b.h - (b.h / 5);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > (int32_t)img->w) ix1 = (int32_t)img->w;
    if (iy1 > (int32_t)img->h) iy1 = (int32_t)img->h;
    if (ix1 - ix0 < 4 || iy1 - iy0 < 4) return 0u;

    uint32_t sum_y = 0u, sum_g = 0u, cnt = 0u;
    for (int32_t y = iy0 + 1; y < iy1 - 1; y += 2) {
        const uint8_t *rm = img->y + (uint32_t)(y - 1) * img->stride;
        const uint8_t *rc = img->y + (uint32_t)y * img->stride;
        const uint8_t *rp = img->y + (uint32_t)(y + 1) * img->stride;
        for (int32_t x = ix0 + 1; x < ix1 - 1; x += 2) {
            int32_t gx = (int32_t)rc[x + 1] - (int32_t)rc[x - 1];
            int32_t gy = (int32_t)rp[x] - (int32_t)rm[x];
            if (gx < 0) gx = -gx;
            if (gy < 0) gy = -gy;
            sum_y += (uint32_t)rc[x];
            sum_g += (uint32_t)(gx + gy);
            cnt++;
        }
    }
    if (cnt == 0u) return 0u;
    uint32_t mean_y = sum_y / cnt;
    if (mean_y < 18u || mean_y > 242u) return 0u;
    return (sum_g * 16u) / cnt;
}

static P0_UX_P0_SEC void dir_rot_pt_540(uint32_t orient, int32_t *px, int32_t *py) {
    int32_t x = *px, y = *py;
    if (orient == 3u)      { *px = 539 - x; *py = 539 - y; }
    else if (orient == 6u) { *px = 539 - y; *py = x; }
    else if (orient == 8u) { *px = y;       *py = 539 - x; }
}

static P0_UX_P0_SEC void dir_rot_box_540(uint32_t orient, int32_t *bx, int32_t *by, int32_t *bw, int32_t *bh) {
    int32_t x = *bx, y = *by, w = *bw, h = *bh;
    if (orient == 3u) {
        x = 540 - (x + w); y = 540 - (y + h);
    } else if (orient == 6u) {
        int32_t nx = 540 - (y + h), ny = x, nw = h, nh = w;
        x = nx; y = ny; w = nw; h = nh;
    } else if (orient == 8u) {
        int32_t nx = y, ny = 540 - (x + w), nw = h, nh = w;
        x = nx; y = ny; w = nw; h = nh;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > 540) w = 540 - x;
    if (y + h > 540) h = 540 - y;
    *bx = x; *by = y; *bw = w; *bh = h;
}

P0_UX_P0_SEC void z8_p0_direct_on_decoded(Z8Pbf    *p,
                                          int       ok,
                                          int       n,
                                          uint8_t   tier,
                                          uint16_t  decode_ms,
                                          uint8_t  *portrait_buf_51200,
                                          uint64_t  now_us) {
    volatile Z8FaceP0GridState   *gv = z8_p0_grid_view();
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    volatile Z8P0DcfCapMbox      *dc = z8_p0_dcf_cap_mbox();
    if (!p || P0_LDAR(gv->dir_c2.direct_phase) != (uint32_t)Z8_P0_DIR_EXTRACTING) return;

    gv->dir_c2.fast_tier = tier;
    gv->dir_c2.decode_ms = decode_ms;
    /* Last word of direct C2 line. Preserve raw detector count before latch fusion. */
    gv->dir_c2.reserved[4] = (uint32_t)n;

    uint32_t op = (uint32_t)Z8_P0_DIR_OP_NONE;
    if ((dir_c2_pop_btn(gv, &op) && op == (uint32_t)Z8_P0_DIR_OP_CANCEL) || PBF_GET(p->cancel)) {
        dir_c2_finish_idle(gv, sh, dc, p, 1);
        return;
    }

    /* r7 Pillar 2 + Dual-Anchor HeadInd: Read pre-shutter Nikon NPU face+head+eye latch (seqlock in P0DC.c2). */
    int use_npu_latch = 0;
    uint32_t has_eyes = 0u, has_head = 0u, nsh = 0u, orient = 1u;
    int32_t elx = 0, ely = 0, erx = 0, ery = 0;
    Z8PbfBox latched_box  = { 0, 0, 0, 0 };
    Z8PbfBox latched_head = { 0, 0, 0, 0 };
    if (ok > 0 && p->view.image.w == 540u && p->view.image.h == 540u &&
        P0_LDAR(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) {
        uint32_t l_req = 0u, l_meta = 0u, l_fxy = 0u, l_fwh = 0u, l_lxy = 0u, l_rxy = 0u;
        uint32_t l_hxy = 0u, l_hwh = 0u;
        int got_snap = 0;
        for (uint32_t t = 0u; t < 2u; ++t) {
            uint32_t s1 = P0_LDAR(dc->c2.npu_latch_seq);
            if ((s1 & 1u) != 0u) continue;
            P0_DMB_LD();
            l_req  = dc->c2.npu_latch_req;
            l_meta = dc->c2.npu_latch_meta;
            l_fxy  = dc->c2.npu_face_xy;
            l_fwh  = dc->c2.npu_face_wh;
            l_lxy  = dc->c2.npu_leye_xy;
            l_rxy  = dc->c2.npu_reye_xy;
            orient = dc->c2.dec_orient;
            l_hxy  = dc->c2.npu_head_xy;
            l_hwh  = dc->c2.npu_head_wh;
            P0_DMB_LD();
            if (s1 == P0_LDAR(dc->c2.npu_latch_seq)) {
                got_snap = 1;
                break;
            }
        }
        if (orient != 3u && orient != 6u && orient != 8u) orient = 1u;
        z8_diag_ev_enr_detect(1u, p->request_seq, 540u, 540u, decode_ms, 0u,
                              (uint32_t)(n > 0 ? n : 0), p->view.boxes,
                              (got_snap ? 1u : 0u) | ((l_req == p->request_seq ? 1u : 0u) << 1u) |
                              ((l_meta & 0xFFFFu) << 8u) | ((orient & 0xFu) << 24u));
        /* The guide retains a missing face for up to nine frames. A stale
         * crop cannot corroborate or contradict one fresh detection. Run
         * the original strict photo gates without its eye/head coordinates. */
        uint32_t missing = (l_meta >> Z8_P0_NPU_LATCH_MISS_SH) & Z8_P0_NPU_LATCH_MISS_MASK;
        if (got_snap && l_req == p->request_seq && (l_meta & Z8_P0_NPU_LATCH_VALID) != 0u &&
            !(n == 1 && missing != 0u)) {
            int32_t bx = (int32_t)(l_fxy & 0xFFFFu), by = (int32_t)(l_fxy >> 16u);
            int32_t bw = (int32_t)(l_fwh & 0xFFFFu), bh = (int32_t)(l_fwh >> 16u);
            dir_rot_box_540(orient, &bx, &by, &bw, &bh);
            if (bw >= 72 && bh >= 72) {
                latched_box = (Z8PbfBox){ bx, by, bw, bh };
                if ((l_meta & Z8_P0_NPU_LATCH_HAS_HEAD) != 0u) {
                    int32_t hx = (int32_t)(l_hxy & 0xFFFFu), hy = (int32_t)(l_hxy >> 16u);
                    int32_t hw = (int32_t)(l_hwh & 0xFFFFu), hh = (int32_t)(l_hwh >> 16u);
                    dir_rot_box_540(orient, &hx, &hy, &hw, &hh);
                    if (hw >= 48 && hh >= 48) {
                        latched_head = (Z8PbfBox){ hx, hy, hw, hh };
                        has_head = 1u;
                    }
                }
                has_eyes = (l_meta & Z8_P0_NPU_LATCH_HAS_EYES) ? 1u : 0u;
                if (has_eyes) {
                    elx = (int32_t)(l_lxy & 0xFFFFu); ely = (int32_t)(l_lxy >> 16u);
                    erx = (int32_t)(l_rxy & 0xFFFFu); ery = (int32_t)(l_rxy >> 16u);
                    dir_rot_pt_540(orient, &elx, &ely);
                    dir_rot_pt_540(orient, &erx, &ery);
                    /* Enforce image-left (elx) <= image-right (erx) to match LAND5 q_sym[0..3] */
                    if (elx > erx) {
                        int32_t tx = elx, ty = ely;
                        elx = erx; ely = ery;
                        erx = tx;  ery = ty;
                    }
                    if (elx < 0 || elx >= 540 || ely < 0 || ely >= 540 ||
                        erx < 0 || erx >= 540 || ery < 0 || ery >= 540) {
                        has_eyes = 0u;
                    }
                }
                /* 1. Outer Multi-Face Intrusion Guard: reject any 2nd large face outside latched person */
                int32_t pad_x = bw / 4, pad_y = bh / 4;
                for (int k = 0; k < n && k < 8; ++k) {
                    Z8PbfBox db = p->view.boxes[k];
                    if (db.w < 108 || db.h < 108) continue;
                    int32_t dcx = db.x + db.w / 2, dcy = db.y + db.h / 2;
                    if (dcx >= bx - pad_x && dcx <= bx + bw + pad_x &&
                        dcy >= by - pad_y && dcy <= by + bh + pad_y) continue;
                    int32_t ix0 = (db.x > bx) ? db.x : bx;
                    int32_t iy0 = (db.y > by) ? db.y : by;
                    int32_t ix1 = (db.x + db.w < bx + bw) ? (db.x + db.w) : (bx + bw);
                    int32_t iy1 = (db.y + db.h < by + bh) ? (db.y + db.h) : (by + bh);
                    int32_t inter = (ix1 > ix0 && iy1 > iy0) ? ((ix1 - ix0) * (iy1 - iy0)) : 0;
                    int32_t a1 = db.w * db.h, a2 = bw * bh;
                    int32_t mina = (a1 < a2) ? a1 : a2;
                    if (mina > 0 && inter * 10 < mina) {
                        dir_c2_fail_det(gv, p, now_us, n == 1 ? PBF_Q_CROP : PBF_MULTI_FACE,
                                        Z8_DIAG_DET_SUB_INTRUSION_OUTER, n, orient, tier, &latched_box);
                        return;
                    }
                }
                /* 2. Check sharpness on the selected crop before downsampling */
                nsh = dir_native_sharp_y(&p->view.image, latched_box);
                if (nsh < 64u) {
                    p->started = now_us;
                    dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, PBF_Q_BLUR);
                    return;
                }
                use_npu_latch = 1;
                p->view.boxes[0] = latched_box;
                n = 1;
            }
        }
    }

    uint32_t next_phase = PBF_ERROR, err = PBF_SOURCE;
    Z8PbfBox rect = p->view.rect;
    int rc = z8_p0_pb_finish_strict(PBF_READING, p->view.image.w, p->view.image.h,
                                    ok, n, p->view.boxes, &rect, &next_phase, &err);
    if (rc != 1) {
        uint32_t ecode = err ? err : PBF_NOFACE;
        uint32_t dsub = (ecode == PBF_SOURCE) ? Z8_DIAG_DET_SUB_DECODE_FAIL
                      : (ecode == PBF_NOFACE) ? Z8_DIAG_DET_SUB_ZERO_FACES
                      : (ecode == PBF_MULTI_FACE)
                            ? (use_npu_latch ? Z8_DIAG_DET_SUB_NPU700_MULTI : Z8_DIAG_DET_SUB_CPU_HAAR_NO_LATCH)
                            : Z8_DIAG_DET_SUB_STRICT_PRECHECK;
        dir_c2_fail_det(gv, p, now_us, ecode, dsub, n, orient, tier, use_npu_latch ? &latched_box : (const Z8PbfBox *)0);
        return;
    }

    if (use_npu_latch) {
        volatile Z8FaceP0UxMbox *um = z8_p0_ux_mbox();
        um->c2.reserved[0] = UINT32_C(0x80000000) |
                             (has_eyes ? UINT32_C(0x40000000) : 0u) |
                             ((uint32_t)(elx & 0x3FF) << 0u) |
                             ((uint32_t)(ely & 0x3FF) << 10u) |
                             ((uint32_t)(erx & 0x3FF) << 20u);
        um->c2.reserved[1] = ((uint32_t)(ery & 0x3FF) << 0u) |
                             ((orient & 0xFu) << 10u) |
                             (((nsh > 0xFFFFu) ? 0xFFFFu : nsh) << 16u);
    }

    p->view.sel        = 0u;
    p->view.count      = 1u;
    p->view.hi_res     = 1u;
    p->view.detail     = 1u;
    p->view.auto_tried = 1u;
    p->view.fixed      = 1u;

    /* Compute single authoritative crop geometry (separate from pb_det_* detection box!):
     * shared across 160x160 confirm portrait, 96x96 pbf_crop tile, HD Strict Gate, and r7 Eye Gate. */
    p->crop_geom = z8_pbf_compute_crop_geom(
        p->view.image.w, p->view.image.h, p->view.boxes[0],
        (use_npu_latch && has_head) ? 1 : 0, latched_head,
        (use_npu_latch && has_eyes) ? 1 : 0, elx, ely, erx, ery,
        use_npu_latch,
        (p->view.fixed && PBF_GET(z8_p0_ux_mbox()->c2.pb_override_used)) ? 1 : 0
    );

    /* Render crisp 160x160 RGB565 portrait into PbRuntime.pixels + 1048576 (0 B extra heap!) */
    if (portrait_buf_51200 &&
        z8_p0_direct_rgb565_from_crop(&p->view.image, p->crop_geom,
                                      (uint16_t *)(void *)portrait_buf_51200, 160u, 160u)) {
        gv->dir_c2.portrait_w = 160u;
        gv->dir_c2.portrait_h = 160u;
        P0_STLR(gv->dir_c2.portrait_va, (uint64_t)(uintptr_t)portrait_buf_51200);
    }

    if (!z8_pbf_crop_tile_pub(p)) {
        p->started = now_us;
        dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR,
                         p->diag.fail_code ? p->diag.fail_code : PBF_Q_SMALL);
        return;
    }

    volatile Z8AiUiState *u = z8_ai_ui_state();
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    p->gen  = P0_LDAR(u->fp_gallery_dirty_gen);
    p->vgen = P0_LDAR(vc->vault_dirty_gen);
    if (p->request_seq != P0_LDAR(sh->pb_req_seq) ||
        p->request_gen != p->gen || p->request_vgen != p->vgen || u->pending_gal_op ||
        p->gen != u->fp_gallery_saved_gen || p->vgen != vc->vault_saved_gen ||
        u->enroll_state != Z8_ENROLL_IDLE || P0_LDAR(u->gal_save_status) == 1u) {
        p->started = now_us;
        dir_c2_set_phase(gv, (uint32_t)Z8_P0_DIR_ERROR, PBF_BUSY);
        return;
    }

    p->started = now_us;
    PBF_SET(p->lease_us, now_us);
    p->result = 0u;
    p->person = 0u;
    PBF_SET(p->preview_valid, 0u);
    gv->dir_c2.reserved[1] = 2u; /* awaiting CPU1 inference */
    P0_DMB_ST();
    p->screening = 0u;
    PBF_SET(p->job, PBJ_LOAD);
    z8_pbf_kick_face_start();
}
