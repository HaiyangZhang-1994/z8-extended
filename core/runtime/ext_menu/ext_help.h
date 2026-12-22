/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* Separate read-only banks keep localized strings out of the menu code bank. */
#define HELP(name, en, sc, tc, ja) \
    static const uint16_t name##_en[] __attribute__((section(".menu_help.en"))) = u##en; \
    static const uint16_t name##_sc[] __attribute__((section(".menu_help.sc"))) = u##sc; \
    static const uint16_t name##_tc[] __attribute__((section(".menu_help.tc"))) = u##tc; \
    static const uint16_t name##_ja[] __attribute__((section(".menu_help.ja"))) = u##ja;
#include "ext_help.inc"
#undef HELP
enum HelpId {
#define HELP(name, en, sc, tc, ja) H_##name,
#include "ext_help.inc"
#undef HELP
    H_COUNT
};
static const ExtLabel4 help_labels[H_COUNT] __attribute__((section(".menu_help.index"))) = {
#define HELP(name, en, sc, tc, ja) [H_##name] = {name##_en, name##_sc, name##_tc, name##_ja},
#include "ext_help.inc"
#undef HELP
};

static const ExtLabel4 *help_for_row(uint32_t view, uint32_t row, uint32_t safe, uint32_t empty) {
    static const uint8_t ids[][EXT_CHILD_ROWS] __attribute__((section(".menu_help.index"))) = {
        [VIEW_ROOT] = {H_live,H_film,H_lut,H_slots,H_vertical,H_sq,H_face,H_af,H_diag,H_back},
        [VIEW_LIVE] = {H_back,H_live,H_lp_fmt,H_mute,H_key,H_store,H_log,H_lstat},
        [VIEW_FILMSIM] = {H_back,H_grain,H_strength,H_size,H_sharp,H_hdf,H_mist,H_scope,H_raw,H_flive,H_preview,H_engine,H_test},
        [VIEW_LUT] = {H_back,H_master,H_lp,H_jpeg,H_clip,H_clear,H_pool,H_path},
        [VIEW_C64] = {H_back,H_limit,H_hide_c20,H_c64_del,H_drive,H_sync,H_usage,H_card},
        [VIEW_C64_DEL] = {H_back,H_c64_del_item},
        [VIEW_SQ] = {H_back,H_speed,H_rate,H_normal,H_g2,H_g1,H_sstat},
        [VIEW_FACEPRIO] = {H_back,H_priority,H_enroll,H_list,H_blue,H_match,H_multi,H_learn,H_reload,H_models},
        [VIEW_FACE_LIST] = {H_back,H_person},
        [VIEW_FACE_DETAIL] = {H_back,H_include,H_up,H_down,H_pin,H_inspect,H_add,H_forget,H_delete},
        [VIEW_PHOTO_SOURCE] = {H_back,H_shot,H_album},
        [VIEW_AF_OPT] = {H_back,H_enable,H_scene,H_lock,H_coast,H_part,H_depth,H_eye,H_style,H_hits,H_more,H_follow,H_c2hd,H_birdmdl},
        [VIEW_DIAG] = {H_back,H_version,H_drec,H_drec,H_dlast,H_dexp,H_save,H_counts,H_status,H_reset},
        [VIEW_AF_MORE] = {H_back},
        [VIEW_LIVE_FORMAT] = {H_back,H_lp_fmt,H_lp_fmt,H_lp_fmt}
    };
    if (view >= sizeof(ids)/sizeof(ids[0]) || row >= EXT_CHILD_ROWS) return &k_help;
    if (view == VIEW_ROOT && safe) {
        static const uint8_t bypass[] = {H_safe,H_folder,H_diag,H_back};
        if (row >= sizeof(bypass)) return &k_help;
        return &help_labels[row == 1 && safe == 2 ? H_flag : bypass[row]];
    }
    if (view == VIEW_FACE_LIST && row) return &help_labels[empty ? H_enroll : H_person];
    if (view == VIEW_C64_DEL && row) return &help_labels[H_c64_del_item];
    if (view == VIEW_AF_OPT || view == VIEW_AF_MORE) {
        row = af_row(view, row);
        view = VIEW_AF_OPT;
    }
    return &help_labels[ids[view][row]];
}
