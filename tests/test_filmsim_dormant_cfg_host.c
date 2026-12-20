/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan regression test for dormant FilmSim config snapshot preservation
 * (ext_cfg.c fs_cfg_resolve_snapshot): verifies that while filmsim_runtime_context is
 * NULL (0-byte cold-boot dormant invariant), menu toggles and persisted FLMSIM0/1.CFG
 * fields (raw_apply, zf_size, zf_blur_mode, hdf_style, live_link, wysiwyg_preview)
 * are preserved instead of being clobbered by Z8_FS_OP_GET's default(0) reply.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "z8_filmsim_abi.h"

extern void ext_fs_cfg_finalize_host(Z8FilmSimConfig *c, uint32_t seq);
extern int  ext_fs_cfg_valid_host(const Z8FilmSimConfig *c);
extern void ext_fs_cfg_default_host(Z8FilmSimConfig *c);
extern void ext_fs_cfg_resolve_snapshot_host(Z8FilmSimConfig *out,
                                             int get_rc,
                                             const Z8FilmSimConfig *rt_cfg,
                                             uint32_t rt_status_flags,
                                             const Z8FilmSimConfig *cached_cfg);

static void test_dormant_raw_apply_full_cycle(void) {
    /* Simulate cold-boot 0-byte dormant runtime: Z8_FS_OP_GET always returns default
     * (seq==0, raw_apply==0) and Z8_FS_OP_STATUS sets Z8_FS_FLAG_DORMANT. */
    Z8FilmSimConfig rt_def, cached, snap;
    ext_fs_cfg_default_host(&rt_def);
    ext_fs_cfg_default_host(&cached);
    uint32_t dormant_flags = Z8_FS_FLAG_EL1_READY | Z8_FS_FLAG_DORMANT;

    /* Cycle Row 8 (raw_apply) 0 -> 1 -> 2 -> 0 -> 1 cleanly even at seq==0 and seq>0. */
    uint8_t seq_expected[4] = { 1u, 2u, 0u, 1u };
    for (uint32_t step = 0u; step < 4u; ++step) {
        ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_def, dormant_flags, &cached);
        assert(snap.raw_apply == cached.raw_apply);
        snap.raw_apply = (uint8_t)((snap.raw_apply + 1u) % Z8_RAW_APPLY_COUNT);
        ext_fs_cfg_finalize_host(&snap, step); /* tests both seq==0 and seq>0 */
        cached = snap;

        Z8FilmSimConfig verify = rt_def;
        ext_fs_cfg_resolve_snapshot_host(&verify, 0, &verify, dormant_flags, &cached);
        assert(verify.raw_apply == seq_expected[step]);
        assert(ext_fs_cfg_valid_host(&verify));
    }
}

static void test_cold_boot_persisted_dormant_fields_preserved(void) {
    /* Simulate FLMSIM0.CFG loaded on cold boot with dormant Grain=Off, HDF=Off,
     * but custom zf_size, zf_blur_mode, hdf_style, raw_apply, live_link, wysiwyg_preview. */
    Z8FilmSimConfig rt_def, cached, snap;
    ext_fs_cfg_default_host(&rt_def);
    ext_fs_cfg_default_host(&cached);
    cached.zf_intensity    = 4u; /* film_style==OFF => still dormant per z8_filmsim_cfg_is_dormant */
    cached.zf_size         = Z8_ZF_SIZE_MAX;
    cached.zf_blur_mode    = Z8_ZF_BLUR_EXACT;
    cached.hdf_style       = Z8_HDF_STYLE_WHITE_MIST;
    cached.raw_apply       = Z8_RAW_APPLY_HDF_GRAIN;
    cached.live_link       = Z8_LIVE_LINK_ON;
    cached.wysiwyg_preview = Z8_WYSIWYG_ON;
    ext_fs_cfg_finalize_host(&cached, 105u);

    uint32_t dormant_flags = Z8_FS_FLAG_EL1_READY | Z8_FS_FLAG_DORMANT;
    ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_def, dormant_flags, &cached);
    assert(snap.seq == 105u);
    assert(snap.zf_intensity == 4u);
    assert(snap.zf_size == Z8_ZF_SIZE_MAX);
    assert(snap.zf_blur_mode == Z8_ZF_BLUR_EXACT);
    assert(snap.hdf_style == Z8_HDF_STYLE_WHITE_MIST);
    assert(snap.raw_apply == Z8_RAW_APPLY_HDF_GRAIN);
    assert(snap.live_link == Z8_LIVE_LINK_ON);
    assert(snap.wysiwyg_preview == Z8_WYSIWYG_ON);

    /* When user subsequently wakes FilmSim (e.g. hdf_level=1), all fields survive intact. */
    snap.hdf_level = Z8_HDF_WEAK;
    ext_fs_cfg_finalize_host(&snap, 106u);
    assert(snap.zf_intensity == 4u);
    assert(snap.zf_blur_mode == Z8_ZF_BLUR_EXACT);
    assert(snap.raw_apply == Z8_RAW_APPLY_HDF_GRAIN);
    assert(snap.hdf_style == Z8_HDF_STYLE_WHITE_MIST);
}

static void test_active_and_post_wake_runtime_passthrough(void) {
    /* 1. Active runtime (DORMANT bit clear): runtime config wins over stale cache. */
    Z8FilmSimConfig rt_act, cached, snap;
    ext_fs_cfg_default_host(&cached);
    cached.raw_apply = Z8_RAW_APPLY_HDF_ONLY;
    ext_fs_cfg_finalize_host(&cached, 10u);

    ext_fs_cfg_default_host(&rt_act);
    rt_act.hdf_level = Z8_HDF_STRONG;
    rt_act.raw_apply = Z8_RAW_APPLY_HDF_GRAIN;
    ext_fs_cfg_finalize_host(&rt_act, 11u);

    ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_act, Z8_FS_FLAG_EL1_READY, &cached);
    assert(snap.hdf_level == Z8_HDF_STRONG);
    assert(snap.raw_apply == Z8_RAW_APPLY_HDF_GRAIN);
    assert(snap.seq == 11u);

    /* 2. Allocated runtime returned to dormant with seq > 0: runtime config wins directly. */
    Z8FilmSimConfig rt_post_dorm;
    ext_fs_cfg_default_host(&rt_post_dorm);
    rt_post_dorm.raw_apply = Z8_RAW_APPLY_OFF;
    ext_fs_cfg_finalize_host(&rt_post_dorm, 12u);

    ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_post_dorm,
                                     Z8_FS_FLAG_EL1_READY | Z8_FS_FLAG_DORMANT, &cached);
    assert(snap.seq == 12u);
    assert(snap.raw_apply == Z8_RAW_APPLY_OFF);

    /* 3. Non-default apply_mode/xm6_mode in runtime: runtime config wins. */
    Z8FilmSimConfig rt_arm;
    ext_fs_cfg_default_host(&rt_arm);
    rt_arm.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
    ext_fs_cfg_finalize_host(&rt_arm, 0u);
    ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_arm,
                                     Z8_FS_FLAG_EL1_READY | Z8_FS_FLAG_DORMANT, &cached);
    assert(snap.xm6_mode == Z8_XM6_MODE_ARM_ONLY);

    /* 4. External IPC set a non-default dormant field at seq==0 on allocated ctx:
     * rt_cfg is not exact default, so rt_cfg passes through. */
    Z8FilmSimConfig rt_ext;
    ext_fs_cfg_default_host(&rt_ext);
    rt_ext.raw_apply = Z8_RAW_APPLY_HDF_GRAIN;
    ext_fs_cfg_finalize_host(&rt_ext, 0u);
    ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_ext,
                                     Z8_FS_FLAG_EL1_READY | Z8_FS_FLAG_DORMANT, &cached);
    assert(snap.raw_apply == Z8_RAW_APPLY_HDF_GRAIN);
}

static void test_error_and_corrupt_cache_fallbacks(void) {
    Z8FilmSimConfig rt_def, cached, corrupt, snap;
    ext_fs_cfg_default_host(&rt_def);
    ext_fs_cfg_default_host(&cached);
    cached.raw_apply = Z8_RAW_APPLY_HDF_GRAIN;
    ext_fs_cfg_finalize_host(&cached, 7u);

    /* 1. Runtime GET error falls back to valid cached config */
    ext_fs_cfg_resolve_snapshot_host(&snap, -1, &rt_def, 0u, &cached);
    assert(snap.raw_apply == Z8_RAW_APPLY_HDF_GRAIN && snap.seq == 7u);

    /* 2. Runtime GET error + NULL/corrupt cache falls back safely to default */
    corrupt = cached;
    corrupt.crc32 ^= 0x12345678u;
    assert(!ext_fs_cfg_valid_host(&corrupt));
    ext_fs_cfg_resolve_snapshot_host(&snap, -1, &rt_def, 0u, &corrupt);
    assert(ext_fs_cfg_valid_host(&snap) && snap.raw_apply == Z8_RAW_APPLY_OFF);
    ext_fs_cfg_resolve_snapshot_host(&snap, -1, &rt_def, 0u, NULL);
    assert(ext_fs_cfg_valid_host(&snap) && snap.raw_apply == Z8_RAW_APPLY_OFF);

    /* 3. Dormant runtime + corrupt cache keeps runtime default safely */
    ext_fs_cfg_resolve_snapshot_host(&snap, 0, &rt_def,
                                     Z8_FS_FLAG_EL1_READY | Z8_FS_FLAG_DORMANT, &corrupt);
    assert(ext_fs_cfg_valid_host(&snap) && snap.raw_apply == Z8_RAW_APPLY_OFF);
}

int main(void) {
    test_dormant_raw_apply_full_cycle();
    test_cold_boot_persisted_dormant_fields_preserved();
    test_active_and_post_wake_runtime_passthrough();
    test_error_and_corrupt_cache_fallbacks();
    printf("PASS: test_filmsim_dormant_cfg_host (all dormant FilmSim snapshot cases green)\n");
    return 0;
}
