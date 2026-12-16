/* SPDX-License-Identifier: GPL-3.0-only */
/* Dedicated CEVA-XM6 dcli.exe Bit-Exactness & Cycle Benchmark Suite
 * for 10-bit HIF10_420 Ricoh Optical HDF v2 (Pure-HDF + Fused HDF+Grain)
 * against the EXACT shipped coexist_nikondma objects + NikonDMA mode=4 mock.
 */
#include "ricoh_hdf_xm6_v2.h"
#include "xm6_cycles_port.h"
#include "nikondma_mock.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define EXT_TEST_SEC __attribute__((section(".ext_test_bufs"), aligned(64)))

#define BENCH_W        8256U
#define BENCH_H          16U
#define BENCH_STRIDE10 11008U /* (((4*8256+2)/3)+63)&~63 */
#define MAX_Y_BYTES    (BENCH_STRIDE10 * 52U)
#define MAX_C_BYTES    (BENCH_STRIDE10 * 28U)

static uint8_t  g_ext_ws[Z8_XM6_HDF_EXT_BYTES] EXT_TEST_SEC;
static uint8_t  g_src_y[MAX_Y_BYTES]           EXT_TEST_SEC;
static uint8_t  g_src_c[MAX_C_BYTES]           EXT_TEST_SEC;
static uint8_t  g_dst_y[MAX_Y_BYTES]           EXT_TEST_SEC;
static uint8_t  g_dst_c[MAX_C_BYTES]           EXT_TEST_SEC;
static uint8_t  g_ip_y[MAX_Y_BYTES]            EXT_TEST_SEC;
static uint8_t  g_ip_c[MAX_C_BYTES]            EXT_TEST_SEC;
static int16_t  g_gmap[83U * 83U + 32U]        EXT_TEST_SEC;
static Z8Xm6StillSubParam g_subp               EXT_TEST_SEC;
static uint16_t g_tmp_u16[8264U]               EXT_TEST_SEC;

static uint32_t hif10_stride(uint32_t w)
{
    return (((4U * w + 2U) / 3U) + 63U) & ~63U;
}

static void pack_row_u10(uint8_t *dst, const uint16_t *src, uint32_t w)
{
    uint32_t groups = (w + 2U) / 3U;
    uint32_t *d32 = (uint32_t *)(void *)dst;
    for (uint32_t g = 0U; g < groups; ++g) {
        uint32_t i = g * 3U;
        uint32_t s0 = (i + 0U < w) ? ((uint32_t)src[i + 0U] & 0x3FFU) : 0U;
        uint32_t s1 = (i + 1U < w) ? ((uint32_t)src[i + 1U] & 0x3FFU) : 0U;
        uint32_t s2 = (i + 2U < w) ? ((uint32_t)src[i + 2U] & 0x3FFU) : 0U;
        d32[g] = s0 | (s1 << 10) | (s2 << 20);
    }
}

static uint64_t fnv1a_rows(const uint8_t *buf, uint32_t row_bytes, uint32_t rows, uint32_t stride)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (uint32_t r = 0U; r < rows; ++r) {
        const uint8_t *p = buf + (size_t)r * stride;
        for (uint32_t x = 0U; x < row_bytes; ++x) {
            h ^= (uint64_t)p[x];
            h *= UINT64_C(0x100000001b3);
        }
    }
    return h;
}

static void init_grain_map(void)
{
    uint32_t s = 0x13579BDFU;
    for (uint32_t i = 0U; i < 83U * 83U; ++i) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        g_gmap[i] = (int16_t)((int32_t)(s % 161U) - 80);
    }
}

static void fill_hif10_scene(uint8_t *y_buf, uint8_t *c_buf, uint32_t w, uint32_t h,
                             uint32_t stride, uint32_t pattern)
{
    uint32_t ch = (h + 1U) >> 1;
    uint32_t w3 = ((w + 2U) / 3U) * 3U;
    memset(y_buf, 0xA5, (size_t)stride * h);
    memset(c_buf, 0xA5, (size_t)stride * ch);
    for (uint32_t y = 0U; y < h; ++y) {
        for (uint32_t x = 0U; x < w; ++x) {
            uint16_t v;
            if (pattern == 0U) {
                /* Bright highlight spots + smooth gradient + fine 10-bit LSBs */
                uint32_t hi = (((x & 63U) < 20U) && ((y & 31U) < 12U)) ? 1U : 0U;
                v = hi ? (uint16_t)(900U + ((x * 7U + y * 13U) & 123U))
                       : (uint16_t)(240U + ((x * 5U + y * 11U) & 511U));
            } else if (pattern == 1U) {
                /* Extreme corner stress: 0, 1023, saturated bands, LSBs 0..3 */
                uint32_t band = (x >> 4) & 7U;
                if (band == 0U) v = 0U;
                else if (band == 1U) v = 1023U;
                else if (band == 2U) v = (uint16_t)(1020U - (y & 7U));
                else if (band == 3U) v = (uint16_t)(y & 7U);
                else v = (uint16_t)((x * 37U + y * 53U) & 1023U);
            } else {
                /* 100% bright bench scene -> 0 dark-tile skips (worst-case active bloom) */
                v = (uint16_t)(600U + ((x * 3U + y * 19U) & 423U));
                if (v > 1023U) v = 1023U;
            }
            g_tmp_u16[x] = v;
        }
        for (uint32_t x = w; x < w3; ++x) g_tmp_u16[x] = 0U;
        pack_row_u10(y_buf + (size_t)y * stride, g_tmp_u16, w);
    }
    for (uint32_t cy = 0U; cy < ch; ++cy) {
        for (uint32_t x = 0U; x < w; x += 2U) {
            uint16_t cb, cr;
            if (pattern == 1U) {
                uint32_t band = (x >> 4) & 7U;
                if (band == 1U) { cb = 0U; cr = 1023U; }
                else if (band == 2U) { cb = 1023U; cr = 0U; }
                else if (band == 3U) { cb = 1023U; cr = 1023U; }
                else if (band == 4U) { cb = 0U; cr = 0U; }
                else {
                    cb = (uint16_t)((x * 29U + cy * 71U) & 1023U);
                    cr = (uint16_t)((x * 41U + cy * 83U) & 1023U);
                }
            } else {
                cb = (uint16_t)(380U + ((x * 13U + cy * 29U) & 255U));
                cr = (uint16_t)(390U + ((x * 17U + cy * 31U) & 255U));
            }
            g_tmp_u16[x]      = cb;
            g_tmp_u16[x + 1U] = cr;
        }
        for (uint32_t x = w; x < w3; ++x) g_tmp_u16[x] = 512U;
        pack_row_u10(c_buf + (size_t)cy * stride, g_tmp_u16, w);
    }
}

static void setup_dma_regions(uint32_t y_sz, uint32_t c_sz, int is_ip, int with_subp)
{
    nikondma_mock_reset(Z8_XM6_HDF_IDM_ADDR, Z8_XM6_HDF_IDM_ADDR + Z8_XM6_HDF_IDM_BYTES);
    nikondma_mock_add_ext((uintptr_t)g_ext_ws, (uintptr_t)g_ext_ws + sizeof(g_ext_ws));
    if (is_ip) {
        nikondma_mock_add_ext((uintptr_t)g_ip_y,   (uintptr_t)g_ip_y   + y_sz);
        nikondma_mock_add_ext((uintptr_t)g_ip_c,   (uintptr_t)g_ip_c   + c_sz);
    } else {
        nikondma_mock_add_ext((uintptr_t)g_src_y,  (uintptr_t)g_src_y  + y_sz);
        nikondma_mock_add_ext((uintptr_t)g_src_c,  (uintptr_t)g_src_c  + c_sz);
        nikondma_mock_add_ext((uintptr_t)g_dst_y,  (uintptr_t)g_dst_y  + y_sz);
        nikondma_mock_add_ext((uintptr_t)g_dst_c,  (uintptr_t)g_dst_c  + c_sz);
    }
    if (with_subp) {
        nikondma_mock_add_ext((uintptr_t)&g_subp,  (uintptr_t)&g_subp  + sizeof(g_subp));
        nikondma_mock_add_ext((uintptr_t)g_gmap,   (uintptr_t)g_gmap   + sizeof(g_gmap));
    }
}

static int run_exact_case(const char *name, uint32_t w, uint32_t h, uint32_t mono,
                          uint32_t pattern, int fused_blur)
{
    uint32_t stride = hif10_stride(w);
    uint32_t ch = (h + 1U) >> 1;
    uint32_t row_bytes = ((w + 2U) / 3U) * 4U;
    uint32_t y_sz = stride * h;
    uint32_t c_sz = stride * ch;

    fill_hif10_scene(g_src_y, g_src_c, w, h, stride, pattern);
    memcpy(g_ip_y, g_src_y, y_sz);
    memcpy(g_ip_c, g_src_c, c_sz);
    memset(g_dst_y, 0x5A, y_sz);
    memset(g_dst_c, 0x5A, c_sz);
    memset((void *)(uintptr_t)Z8_XM6_HDF_IDM_ADDR, 0xCC, Z8_XM6_HDF_IDM_BYTES);
    memset(g_ext_ws, 0xDD, sizeof(g_ext_ws));

    Z8Xm6HdfParams in;
    z8_xm6_hdf_init_params(&in, Z8_XM6_HDF_LEVEL_STRONG, (uint8_t)mono, Z8_XM6_HDF_MODE_STILL_GENERAL);
    in.src.plane_addr[0] = (uint64_t)(uintptr_t)g_src_y;
    in.src.plane_addr[1] = (uint64_t)(uintptr_t)g_src_c;
    in.src.width         = (int32_t)w;
    in.src.height        = (int32_t)h;
    in.src.stride[0]     = (int32_t)stride;
    in.src.stride[1]     = (int32_t)stride;
    in.src.format        = Z8_XM6_FMT_HIF10_420;
    in.ext_work_addr     = (uint64_t)(uintptr_t)g_ext_ws;
    in.ext_work_bytes    = sizeof(g_ext_ws);
    if (fused_blur >= 0) {
        memset(&g_subp, 0, sizeof(g_subp));
        g_subp.magic            = Z8_XM6_HDF_STILL_SUBPARAM_MAGIC;
        g_subp.stage_mask       = Z8_XM6_HDF_STILL_STAGE_ALL;
        g_subp.grain_flags      = Z8_XM6_HDF_STILL_GRAIN_ENABLE;
        g_subp.map_blend_weight = 12U;
        g_subp.blur_kernel_size = (uint8_t)fused_blur;
        g_subp.map_dim          = 83U;
        g_subp.tile_period      = 5U;
        g_subp.tile_step        = 23U;
        g_subp.z8_mode_flags    = 1U;
        g_subp.tone_knee_lo     = 32U;
        g_subp.tone_knee_hi     = 223U;
        g_subp.prng_seed        = 0xCAFEBABEU;
        g_subp.mapA_addr        = (uint64_t)(uintptr_t)g_gmap;
        in.fused_flags          = Z8_XM6_HDF_FLAG_STILL_SUBPARAM;
        in.gtile_addr_lo        = (uint32_t)(uintptr_t)&g_subp;
        in.gtile_addr_hi        = 0U;
    }
    Z8Xm6HdfOutParam out = in.src;
    out.plane_addr[0] = (uint64_t)(uintptr_t)g_dst_y;
    out.plane_addr[1] = (uint64_t)(uintptr_t)g_dst_c;

    setup_dma_regions(y_sz, c_sz, 0, fused_blur >= 0);
    uint64_t c0 = xm6_read_cycles_inline();
    int32_t rc = Z8_RicohHdf_Slot41(&in, &out);
    uint64_t c1 = xm6_read_cycles_inline();
    uint32_t err1 = nikondma_mock_total_errors();
    uint32_t unw1 = nikondma_mock_unwaited_writes();
    uint64_t pure = (c1 - c0) - g_ndma_audit.mock_xfer_cycles;
    uint32_t desc_cnt = g_ndma_audit.calls_create_desc;

    /* Run identical case IN-PLACE and assert 0-LSB match vs out-of-place! */
    in.src.plane_addr[0] = (uint64_t)(uintptr_t)g_ip_y;
    in.src.plane_addr[1] = (uint64_t)(uintptr_t)g_ip_c;
    out.plane_addr[0]    = (uint64_t)(uintptr_t)g_ip_y;
    out.plane_addr[1]    = (uint64_t)(uintptr_t)g_ip_c;
    memset((void *)(uintptr_t)Z8_XM6_HDF_IDM_ADDR, 0xCC, Z8_XM6_HDF_IDM_BYTES);
    memset(g_ext_ws, 0xDD, sizeof(g_ext_ws));
    setup_dma_regions(y_sz, c_sz, 1, fused_blur >= 0);
    int32_t rc2 = Z8_RicohHdf_Slot41(&in, &out);
    uint32_t err2 = nikondma_mock_total_errors();
    uint32_t unw2 = nikondma_mock_unwaited_writes();

    uint64_t yh  = fnv1a_rows(g_dst_y, row_bytes, h, stride);
    uint64_t chh = fnv1a_rows(g_dst_c, row_bytes, ch, stride);
    uint64_t ip_yh  = fnv1a_rows(g_ip_y, row_bytes, h, stride);
    uint64_t ip_chh = fnv1a_rows(g_ip_c, row_bytes, ch, stride);

    int ok = (rc == 0 && rc2 == 0 && err1 == 0 && unw1 == 0 && err2 == 0 && unw2 == 0 &&
              yh == ip_yh && chh == ip_chh);
    printf("[HIF10 %s] %-24s rc=%d/%d err=%u/%u unw=%u/%u desc=%u pure=%llu Y=%016llx C=%016llx\n",
           ok ? "PASS" : "FAIL", name, (int)rc, (int)rc2, err1, err2, unw1, unw2,
           desc_cnt, (unsigned long long)pure, (unsigned long long)yh, (unsigned long long)chh);
    if (!ok) {
        printf("       IP Y=%016llx C=%016llx dma1=(desc:%u ch:%u sz:%u al4:%u len4:%u idm:%u ext:%u tok:%u)\n",
               (unsigned long long)ip_yh, (unsigned long long)ip_chh,
               g_ndma_audit.err_desc_not_zero, g_ndma_audit.err_bad_ch_dir,
               g_ndma_audit.err_bad_size, g_ndma_audit.err_align_mod4,
               g_ndma_audit.err_len_mod4, g_ndma_audit.err_idm_oob,
               g_ndma_audit.err_ext_oob, g_ndma_audit.err_bad_token);
    }
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_bench_8256(const char *name, uint32_t fmt, int fused_blur)
{
    uint32_t w = BENCH_W, h = BENCH_H;
    uint32_t stride = (fmt == Z8_XM6_FMT_HIF10_420) ? BENCH_STRIDE10 : BENCH_W;
    uint32_t ch = h >> 1;
    uint32_t y_sz = stride * h;
    uint32_t c_sz = stride * ch;

    if (fmt == Z8_XM6_FMT_HIF10_420) {
        fill_hif10_scene(g_src_y, g_src_c, w, h, stride, 2U);
    } else {
        for (uint32_t y = 0U; y < h; ++y) {
            for (uint32_t x = 0U; x < w; ++x) {
                g_src_y[(size_t)y * stride + x] = (uint8_t)(160U + ((x + y * 5U) & 95U));
            }
        }
        for (uint32_t cy = 0U; cy < ch; ++cy) {
            for (uint32_t x = 0U; x < w; ++x) {
                g_src_c[(size_t)cy * stride + x] = (uint8_t)(100U + ((x * 3U + cy * 7U) & 63U));
            }
        }
    }
    memcpy(g_dst_y, g_src_y, y_sz);
    memcpy(g_dst_c, g_src_c, c_sz);
    memset((void *)(uintptr_t)Z8_XM6_HDF_IDM_ADDR, 0xCC, Z8_XM6_HDF_IDM_BYTES);
    memset(g_ext_ws, 0xDD, sizeof(g_ext_ws));

    Z8Xm6HdfParams in;
    z8_xm6_hdf_init_params(&in, Z8_XM6_HDF_LEVEL_MEDIUM, 0U, Z8_XM6_HDF_MODE_STILL_GENERAL);
    in.src.plane_addr[0] = (uint64_t)(uintptr_t)g_src_y;
    in.src.plane_addr[1] = (uint64_t)(uintptr_t)g_src_c;
    in.src.width         = (int32_t)w;
    in.src.height        = (int32_t)h;
    in.src.stride[0]     = (int32_t)stride;
    in.src.stride[1]     = (int32_t)stride;
    in.src.format        = fmt;
    in.ext_work_addr     = (uint64_t)(uintptr_t)g_ext_ws;
    in.ext_work_bytes    = sizeof(g_ext_ws);
    in.fused_flags       = Z8_XM6_HDF_FLAG_STILL_SUBPARAM;
    in.gtile_addr_lo     = (uint32_t)(uintptr_t)&g_subp;
    in.gtile_addr_hi     = 0U;

    Z8Xm6HdfOutParam out = in.src;
    out.plane_addr[0] = (uint64_t)(uintptr_t)g_dst_y;
    out.plane_addr[1] = (uint64_t)(uintptr_t)g_dst_c;

    /* Run Stage 1 + 2 first */
    memset(&g_subp, 0, sizeof(g_subp));
    g_subp.magic      = Z8_XM6_HDF_STILL_SUBPARAM_MAGIC;
    g_subp.stage_mask = Z8_XM6_HDF_STILL_STAGE_1 | Z8_XM6_HDF_STILL_STAGE_2;
    setup_dma_regions(y_sz, c_sz, 0, 1);
    uint64_t a0 = xm6_read_cycles_inline();
    int32_t rc12 = Z8_RicohHdf_Slot41(&in, &out);
    uint64_t a1 = xm6_read_cycles_inline();
    uint64_t s12_pure = (a1 - a0) - g_ndma_audit.mock_xfer_cycles;
    uint32_t s12_desc = g_ndma_audit.calls_create_desc;
    uint32_t s12_err  = nikondma_mock_total_errors() + nikondma_mock_unwaited_writes();

    /* Run Stage 3 (measured separately for exact per-row extrapolation to 5504 rows!) */
    g_subp.stage_mask = Z8_XM6_HDF_STILL_STAGE_3;
    if (fused_blur >= 0) {
        g_subp.grain_flags      = Z8_XM6_HDF_STILL_GRAIN_ENABLE;
        g_subp.map_blend_weight = 12U;
        g_subp.blur_kernel_size = (uint8_t)fused_blur;
        g_subp.map_dim          = 83U;
        g_subp.tile_period      = 5U;
        g_subp.tile_step        = 23U;
        g_subp.z8_mode_flags    = 1U;
        g_subp.tone_knee_lo     = 32U;
        g_subp.tone_knee_hi     = 223U;
        g_subp.prng_seed        = 0x12345678U;
        g_subp.mapA_addr        = (uint64_t)(uintptr_t)g_gmap;
    }
    setup_dma_regions(y_sz, c_sz, 0, 1);
    uint64_t b0 = xm6_read_cycles_inline();
    int32_t rc3 = Z8_RicohHdf_Slot41(&in, &out);
    uint64_t b1 = xm6_read_cycles_inline();
    uint64_t s3_total = b1 - b0;
    uint64_t s3_pure  = s3_total - g_ndma_audit.mock_xfer_cycles;
    uint32_t s3_desc  = g_ndma_audit.calls_create_desc;
    uint32_t s3_err   = nikondma_mock_total_errors() + nikondma_mock_unwaited_writes();

    uint32_t rb = (fmt == Z8_XM6_FMT_HIF10_420) ? (((w + 2U) / 3U) * 4U) : w;
    uint64_t yh  = fnv1a_rows(g_dst_y, rb, h, stride);
    uint64_t chh = fnv1a_rows(g_dst_c, rb, ch, stride);
    /* Extrapolate Stage 3 to 5504 rows (5504 / 16 = 344x) */
    uint64_t ext_s3_mcyc = (s3_pure * 344ULL) / 1000000ULL;
    printf("[BENCH %s] %-22s rc=%d/%d err=%u/%u s12_pure=%llu(desc=%u) s3_pure=%llu(tot=%llu,desc=%u) -> 8256x5504_s3=%llu Mcyc Y=%016llx C=%016llx\n",
           (rc12 == 0 && rc3 == 0 && s12_err == 0 && s3_err == 0) ? "PASS" : "FAIL",
           name, (int)rc12, (int)rc3, s12_err, s3_err,
           (unsigned long long)s12_pure, s12_desc,
           (unsigned long long)s3_pure, (unsigned long long)s3_total, s3_desc,
           (unsigned long long)ext_s3_mcyc,
           (unsigned long long)yh, (unsigned long long)chh);
    fflush(stdout);
    return (rc12 == 0 && rc3 == 0 && s12_err == 0 && s3_err == 0) ? 0 : 1;
}

int main(void)
{
    xm6_cycles_init();
    init_grain_map();
    int fail = 0;
    fail += run_exact_case("132x48_pure_color",  132U, 48U, 0U, 0U, -1);
    fail += run_exact_case("132x49_pure_odd_h",  132U, 49U, 0U, 0U, -1);
    fail += run_exact_case("132x48_pure_mono",   132U, 48U, 1U, 0U, -1);
    fail += run_exact_case("132x48_fused_b0",    132U, 48U, 0U, 0U,  0);
    fail += run_exact_case("132x48_fused_b3",    132U, 48U, 0U, 0U,  3);
    fail += run_exact_case("256x32_corners",     256U, 32U, 0U, 1U, -1);
    fail += run_bench_8256("8256x16_hif10_pure",  Z8_XM6_FMT_HIF10_420, -1);
    fail += run_bench_8256("8256x16_hif10_fb3",   Z8_XM6_FMT_HIF10_420,  3);
    fail += run_bench_8256("8256x16_nv12_pure",   Z8_XM6_FMT_NV12,      -1);
    printf("HIF10_BENCH_SUMMARY: FAIL=%d\n", fail);
    fflush(stdout);
    return fail ? 1 : 0;
}
