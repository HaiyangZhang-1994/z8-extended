/* SPDX-License-Identifier: GPL-3.0-only
 * Stage 2 Adapter: Nikon Zf 18-level Silver-Halide Grain (z8_zf_grain)
 * and V71 Live pre-baked 512x256 twisted-torus grain tile baking.
 * Operates strictly on 8-bit luma Plane 0 (Y); Cb/Cr/U/V are strictly untouched.
 * Freestanding C11, scalar-only (-mgeneral-regs-only), zero malloc, zero .data/.bss.
 */
#include "z8_filmsim_stages.h"
#include "z8_zf_grain.h"

static int resolve_grain_preset(uint32_t zf_intensity,
                                uint32_t zf_size,
                                uint32_t zf_blur_mode,
                                uint8_t reduced_res,
                                z8_zf_grain_preset *out)
{
    out->intensity = 0U;
    out->size = Z8_ZF_GRAIN_SIZE_MIN;
    out->blur_mode = Z8_ZF_GRAIN_BLUR_SHARP;
    out->reduced_res = reduced_res;

    if (zf_intensity == 0U) {
        return Z8_FS_INT_BYPASS;
    }
    if (zf_intensity > Z8_ZF_GRAIN_INTENSITY_MAX ||
        zf_size < Z8_ZF_GRAIN_SIZE_MIN || zf_size > Z8_ZF_GRAIN_SIZE_MAX ||
        zf_blur_mode > Z8_ZF_GRAIN_BLUR_SHARP) {
        return Z8_FS_INT_E_ARGUMENT;
    }
    out->intensity = (uint8_t)zf_intensity;
    out->size = (uint8_t)zf_size;
    out->blur_mode = (uint8_t)zf_blur_mode;
    out->reduced_res = reduced_res;
    return Z8_FS_INT_OK;
}

static int map_grain_rc(int rc)
{
    switch (rc) {
    case Z8_ZF_GRAIN_OK:              return Z8_FS_INT_OK;
    case Z8_ZF_GRAIN_DISABLED:        return Z8_FS_INT_BYPASS;
    case Z8_ZF_GRAIN_CANCELLED:       return Z8_FS_INT_CANCELLED;
    case Z8_ZF_GRAIN_CANCELLED_DIRTY: return Z8_FS_INT_CANCELLED_DIRTY;
    case Z8_ZF_GRAIN_E_FORMAT:        return Z8_FS_INT_E_FORMAT;
    case Z8_ZF_GRAIN_E_CAPACITY:      return Z8_FS_INT_E_CAPACITY;
    case Z8_ZF_GRAIN_E_ALIAS:         return Z8_FS_INT_E_ALIAS;
    case Z8_ZF_GRAIN_E_WORKSPACE:     return Z8_FS_INT_E_WORKSPACE;
    case Z8_ZF_GRAIN_E_MAPS:          return Z8_FS_INT_E_ASSET;
    case Z8_ZF_GRAIN_E_ARGUMENT:      return Z8_FS_INT_E_ARGUMENT;
    default:                          return Z8_FS_INT_E_INTERNAL;
    }
}

int z8_fs_stage_grain_run(uint32_t zf_intensity,
                          uint32_t zf_size,
                          uint32_t zf_blur_mode,
                          const void *zf_maps,
                          uint64_t shot_id,
                          uint32_t count,
                          const z8_fs_stage_plane *planes,
                          void *workspace, size_t workspace_bytes,
                          int (*cancelled)(void *), void *cancel_ctx)
{
    if (!planes || count == 0U || count > Z8_ZF_GRAIN_MAX_PLANES || shot_id == 0U) {
        return Z8_FS_INT_E_ARGUMENT;
    }

    z8_zf_grain_preset preset;
    int prc = resolve_grain_preset(zf_intensity, zf_size, zf_blur_mode, 0U, &preset);
    if (prc != Z8_FS_INT_OK) {
        return prc;
    }

    if (!zf_maps) {
        return Z8_FS_INT_E_ASSET;
    }
    if (!workspace || workspace_bytes < Z8_ZF_GRAIN_WORKSPACE_BYTES) {
        return Z8_FS_INT_E_WORKSPACE;
    }

    z8_zf_grain_group_job job;
    job.abi = Z8_ZF_GRAIN_ABI;
    job.count = count;
    job.shot_id = shot_id;
    job.maps = (const z8_zf_grain_maps *)zf_maps;
    job.preset = preset;
    job.cancelled = cancelled;
    job.cancel_context = cancel_ctx;

    for (uint32_t i = 0U; i < count; ++i) {
        const z8_fs_stage_plane *sp = &planes[i];
        z8_zf_grain_plane *dp = &job.planes[i];
        dp->y = sp->y;
        dp->y_bytes = sp->y_bytes;
        dp->width = sp->width;
        dp->height = sp->height;
        dp->y_stride = sp->y_stride;
        dp->res_mode = sp->is_full_res ? Z8_ZF_GRAIN_RES_FULL : Z8_ZF_GRAIN_RES_REDUCED;
        dp->reserved[0] = 0U;
        dp->reserved[1] = 0U;
        dp->reserved[2] = 0U;
    }

    int rc = z8_zf_grain_apply_group(&job, workspace, workspace_bytes);
    return map_grain_rc(rc);
}

/* V71.7-r26 Live/Preview unlocked Small/Medium/Large blur kernels ({3, 5, 9}, matching
 * Nikon Zf Slot 40 LiveView/Video) with L2-norm-matched Map0 visibility weights so
 * Medium (K5) and Large (K9) keep consistent subjective strength without washing out,
 * while Still Photo (z8_zf_grain_resolve_preset) remains 100% Nikon Zf C3.01 bit-exact. */
static const uint8_t k_live_blur_sizes[3] = { 3U, 5U, 9U };
static const uint8_t k_live_weights_q4[3][6] = {
    { 2U, 2U, 3U, 4U,  6U,  9U }, /* Size 1 (Small,  K3, L2=0.3750) - unchanged */
    { 2U, 3U, 4U, 6U,  8U, 12U }, /* Size 2 (Medium, K5, L2=0.2890) - unlocked */
    { 3U, 4U, 6U, 8U, 11U, 15U }, /* Size 3 (Large,  K9, L2=0.2077) - unlocked */
};

static int resolve_live_grain_dsp(uint32_t zf_intensity,
                                  uint32_t zf_size,
                                  uint32_t zf_blur_mode,
                                  z8_zf_grain_dsp_params *out)
{
    if (zf_intensity == 0U) {
        return Z8_FS_INT_BYPASS;
    }
    if (zf_intensity > Z8_ZF_GRAIN_INTENSITY_MAX ||
        zf_size < Z8_ZF_GRAIN_SIZE_MIN || zf_size > Z8_ZF_GRAIN_SIZE_MAX ||
        zf_blur_mode > Z8_ZF_GRAIN_BLUR_SHARP) {
        return Z8_FS_INT_E_ARGUMENT;
    }
    out->bypass     = 0U;
    out->blend_w    = k_live_weights_q4[zf_size - 1U][zf_intensity - 1U];
    out->blur_size  = k_live_blur_sizes[zf_size - 1U];
    out->map_select = 0U;
    out->knee_lo    = Z8_ZF_GRAIN_DEFAULT_KNEE_LO;
    out->knee_hi    = Z8_ZF_GRAIN_DEFAULT_KNEE_HI;
    out->blur_mode  = (uint8_t)zf_blur_mode;
    out->reserved   = 0U;
    return Z8_FS_INT_OK;
}

int z8_fs_stage_grain_live_bake(uint32_t zf_intensity, uint32_t zf_size,
                                uint32_t zf_blur_mode,
                                const void *zf_maps, uint64_t seed,
                                int8_t *tile_out, size_t tile_bytes,
                                void *workspace, size_t workspace_bytes)
{
    z8_zf_grain_dsp_params dsp;
    int prc = resolve_live_grain_dsp(zf_intensity, zf_size, zf_blur_mode, &dsp);
    if (prc != Z8_FS_INT_OK) {
        return prc;
    }

    if (!zf_maps) {
        return Z8_FS_INT_E_ASSET;
    }
    if (!tile_out) {
        return Z8_FS_INT_E_ARGUMENT;
    }
    if (tile_bytes < Z8_ZF_LIVE_TILE_BYTES) {
        return Z8_FS_INT_E_CAPACITY;
    }
    if (!workspace || workspace_bytes < Z8_ZF_GRAIN_WORKSPACE_BYTES) {
        return Z8_FS_INT_E_WORKSPACE;
    }

    const z8_zf_grain_maps *maps = (const z8_zf_grain_maps *)zf_maps;
    if (tile_bytes < Z8_ZF_LIVE_TILE_BANK_BYTES) {
        int rc = z8_zf_grain_live_bake_tile_params(&dsp, maps, seed,
                                                   tile_out, Z8_ZF_LIVE_TILE_BYTES,
                                                   workspace, workspace_bytes);
        return map_grain_rc(rc);
    }

    /* Multi-bank double-height seamless twisted-torus pool:
     * each 256 KiB bank uses an independent golden-ratio seed and expands rows 256..511
     * via +192 horizontal twist so any 512B-aligned oy in [0..255] is 100% seamless. */
    size_t banks = tile_bytes / Z8_ZF_LIVE_TILE_BANK_BYTES;
    if (banks > 4U) {
        banks = 4U;
    }
    for (size_t b = 0U; b < banks; ++b) {
        int8_t *bank_ptr = tile_out + b * Z8_ZF_LIVE_TILE_BANK_BYTES;
        uint64_t bseed = (b == 0U)
                             ? seed
                             : (seed ^ (UINT64_C(0x9E3779B97F4A7C15) * (uint64_t)b));
        int rc = z8_zf_grain_live_bake_tile_params(&dsp, maps, bseed,
                                                   bank_ptr, Z8_ZF_LIVE_TILE_BYTES,
                                                   workspace, workspace_bytes);
        if (rc != Z8_ZF_GRAIN_OK) {
            return map_grain_rc(rc);
        }
        z8_zf_grain_live_expand_torus_bank(bank_ptr);
    }
    return Z8_FS_INT_OK;
}

int z8_fs_stage_grain_run_raw_maps(uint32_t zf_intensity,
                                   uint32_t zf_size,
                                   uint32_t zf_blur_mode,
                                   uint8_t is_full_res,
                                   const int16_t *map0,
                                   const int16_t *map1,
                                   uint32_t prng_seed,
                                   uint8_t *y, uint32_t y_stride,
                                   uint32_t width, uint32_t height,
                                   void *workspace, size_t workspace_bytes)
{
    z8_zf_grain_preset preset;
    int prc = resolve_grain_preset(zf_intensity, zf_size, zf_blur_mode,
                                   is_full_res ? 0U : 1U, &preset);
    if (prc != Z8_FS_INT_OK) {
        return prc;
    }
    if (!map0 || !map1) {
        return Z8_FS_INT_E_ASSET;
    }
    if (!y || !width || !height || y_stride < width) {
        return Z8_FS_INT_E_FORMAT;
    }
    if (!workspace || workspace_bytes < Z8_ZF_GRAIN_WORKSPACE_BYTES) {
        return Z8_FS_INT_E_WORKSPACE;
    }

    z8_zf_grain_dsp_params dsp;
    int rrc = z8_zf_grain_resolve_preset(&preset, &dsp);
    if (rrc != Z8_ZF_GRAIN_OK) {
        return map_grain_rc(rrc);
    }

    z8_zf_grain_maps maps;
    maps.map0 = map0;
    maps.map1 = map1;

    z8_zf_grain_plane_job pj;
    pj.abi            = Z8_ZF_GRAIN_ABI;
    pj.maps           = &maps;
    pj.params         = dsp;
    pj.src_y          = y;
    pj.src_y_bytes    = (size_t)y_stride * height;
    pj.src_y_stride   = y_stride;
    pj.dst_y          = y;
    pj.dst_y_bytes    = (size_t)y_stride * height;
    pj.dst_y_stride   = y_stride;
    pj.width          = width;
    pj.height         = height;
    pj.prng_seed      = prng_seed ? prng_seed : Z8_ZF_GRAIN_DEFAULT_PRNG_SEED;
    pj.cancelled      = NULL;
    pj.cancel_context = NULL;

    int rc = z8_zf_grain_process_plane(&pj, workspace, workspace_bytes);
    return map_grain_rc(rc);
}
