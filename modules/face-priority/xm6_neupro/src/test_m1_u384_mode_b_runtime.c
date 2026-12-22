/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan/UBSan 0-LSB Bit-Exact Verification Suite for M1_Unified_384 Mode B Runtime.
 *
 * Build & run:
 *   clang -O2 -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *     z8_m1_u384_xm6_runtime.c test_m1_u384_mode_b_runtime.c -o test_m1_u384_mode_b_runtime
 *   ./test_m1_u384_mode_b_runtime M1U384.BIN oracle_vectors.bin
 */

#include "z8_m1_u384_xm6_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ORACLE_MAGIC 0x4F524331u

typedef struct oracle_case {
    char     name[32];
    uint8_t  bgr_u8[3 * 256 * 384];
    int16_t  x_i16[3 * 256 * 384];
    int16_t  x_s3[64 * 32 * 48];
    int16_t  s3_c2[64 * 32 * 48];
    int16_t  s3_out[64 * 32 * 48];
    int16_t  p4_in[128 * 16 * 24];
    int16_t  s4_c[128 * 16 * 24];
    int16_t  p4[128 * 16 * 24];
    int16_t  p5_in[160 * 8 * 12];
    int16_t  s5_c[160 * 8 * 12];
    int16_t  p5[160 * 8 * 12];
    int16_t  fpn_lat[128 * 8 * 12];
    int16_t  coarse_56[56 * 8 * 12];
    int16_t  p4_plus[128 * 16 * 24];
    int16_t  fine_56[56 * 16 * 24];
    float    ani_fine_f32[30 * 16 * 24];
    float    ani_coarse_f32[30 * 8 * 12];
    float    veh_fine_f32[26 * 16 * 24];
    float    veh_coarse_f32[26 * 8 * 12];
} OracleCase;

typedef struct task_buf_rec {
    const uint8_t *in_ptr;
    uint32_t       in_w;
    uint32_t       in_ch;
    uint8_t       *out_ptr;
    uint32_t       out_w;
    uint32_t       out_ch;
    int            patched;
} TaskBufRec;

typedef struct mock_hw_state {
    const OracleCase *oc;
    uint8_t          *arena_base;
    uint32_t          arena_bytes;
    uint8_t          *g_private_base;
    uint8_t          *fw_app_workbuf;

    uint32_t          init_reg_mask;
    uint32_t          active_reg;
    uint32_t          update_calls;
    uint32_t          exec_calls;
    uint32_t          wait_calls;
    TaskBufRec        tasks[5][6];

    int               max_diff_in;
    int               max_diff_b1;
    int               max_diff_b2;
    int               max_diff_b3;
    int               max_diff_b4;
    int               ani_post_ok;
    int               veh_post_ok;
    Z8Elf2OutBox      expected_ani_boxes[16];
    Z8Elf2OutBox      expected_veh_boxes[16];
} MockHwState;

static int max_abs_diff_i16(const int16_t *a, const int16_t *b, uint32_t n) {
    int md = 0;
    for (uint32_t i = 0u; i < n; ++i) {
        int d = (int)a[i] - (int)b[i];
        if (d < 0) d = -d;
        if (d > md) md = d;
    }
    return md;
}

static uint32_t rd_u32_le_host(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16_le_host(const uint8_t *p) {
    return (uint16_t)(((uint32_t)p[0]) | ((uint32_t)p[1] << 8));
}

static void wr_u16_le_host(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

/* ============================================================================
 * Mock NeuPro::CNNHARuntime & Native ELF#2 Postprocess Callbacks
 * ============================================================================ */

static uint32_t mock_init_registry(void *user, uint32_t reg_idx, void *reg_base) {
    MockHwState *st = (MockHwState *)user;
    if (reg_idx >= 5u || !reg_base) return 1u;
    if (rd_u32_le_host((const uint8_t *)reg_base + 0x3Cu) != Z8_M1U384_NEUPRO_MAGIC) return 2u;
    st->init_reg_mask |= (1u << reg_idx);
    return 0u;
}

static uint32_t mock_set_registry(void *user, uint32_t reg_idx, void *reg_base) {
    MockHwState *st = (MockHwState *)user;
    if (reg_idx >= 5u || !reg_base) return 1u;
    st->active_reg = reg_idx;
    return 0u;
}

static uint32_t mock_update_task_buffers(
    void          *user,
    uint32_t       reg_idx,
    uint32_t       task_id,
    const uint8_t *in_ptr,
    uint32_t       in_w,
    uint32_t       in_ch_stride,
    uint8_t       *out_ptr,
    uint32_t       out_w,
    uint32_t       out_ch_stride
) {
    MockHwState *st = (MockHwState *)user;
    if (reg_idx >= 5u || task_id >= 6u) return 1u;
    if (reg_idx != st->active_reg) return 2u;

    /* Verify pointers are strictly inside 1.314 MiB arena and non-aliasing! */
    if (in_ptr < st->arena_base || in_ptr >= st->arena_base + st->arena_bytes) return 3u;
    if (out_ptr < st->arena_base || out_ptr >= st->arena_base + st->arena_bytes) return 4u;
    if (in_ptr == out_ptr) return 5u;
    if (in_w == 0u || in_ch_stride == 0u || out_w == 0u || out_ch_stride == 0u) return 6u;

    TaskBufRec *r = &st->tasks[reg_idx][task_id];
    r->in_ptr  = in_ptr;
    r->in_w    = in_w;
    r->in_ch   = in_ch_stride;
    r->out_ptr = out_ptr;
    r->out_w   = out_w;
    r->out_ch  = out_ch_stride;
    r->patched = 1;
    st->update_calls++;
    return 0u;
}

static uint32_t mock_execute_task(void *user, uint32_t reg_idx, uint32_t task_id) {
    MockHwState *st = (MockHwState *)user;
    if (task_id != 0u || reg_idx != st->active_reg) return 1u;
    st->exec_calls++;

    const OracleCase *oc = st->oc;
    if (reg_idx == 0u) {
        /* Verify input LUT conversion against Python oracle (0-LSB!) */
        const int16_t *in_i16 = (const int16_t *)st->tasks[0][0].in_ptr;
        st->max_diff_in = max_abs_diff_i16(in_i16, oc->x_i16, 3u * 256u * 384u);
        /* Verify native strides of Reg0 T0..T5 */
        if (st->tasks[0][0].in_w != 384u || st->tasks[0][0].out_w != 192u) return 10u;
        if (st->tasks[0][3].in_w != 96u  || st->tasks[0][3].out_w != 48u)  return 11u;
        if (st->tasks[0][5].out_w != 48u || st->tasks[0][5].out_ch != 1536u) return 12u;
        /* Emit oracle Reg0 DRAM outputs: T3 (x_s3) and T5 (s3_c2) */
        memcpy(st->tasks[0][3].out_ptr, oc->x_s3,  sizeof(oc->x_s3));
        memcpy(st->tasks[0][5].out_ptr, oc->s3_c2, sizeof(oc->s3_c2));
    } else if (reg_idx == 1u) {
        /* Verify XM6 Bridge 1 (s3_out) exact 0-LSB before Reg1 runs! */
        const int16_t *s3_out = (const int16_t *)st->tasks[1][0].in_ptr;
        st->max_diff_b1 = max_abs_diff_i16(s3_out, oc->s3_out, 64u * 32u * 48u);
        if (st->tasks[1][0].in_w != 48u || st->tasks[1][1].out_w != 24u) return 13u;
        memcpy(st->tasks[1][0].out_ptr, oc->p4_in, sizeof(oc->p4_in));
        memcpy(st->tasks[1][1].out_ptr, oc->s4_c,  sizeof(oc->s4_c));
    } else if (reg_idx == 2u) {
        /* Verify XM6 Bridge 2 (p4) exact 0-LSB before Reg2 runs! */
        const int16_t *p4 = (const int16_t *)st->tasks[2][0].in_ptr;
        st->max_diff_b2 = max_abs_diff_i16(p4, oc->p4, 128u * 16u * 24u);
        if (st->tasks[2][0].in_w != 24u || st->tasks[2][1].out_w != 12u) return 14u;
        memcpy(st->tasks[2][0].out_ptr, oc->p5_in, sizeof(oc->p5_in));
        memcpy(st->tasks[2][1].out_ptr, oc->s5_c,  sizeof(oc->s5_c));
    } else if (reg_idx == 3u) {
        /* Verify XM6 Bridge 3 (p5) exact 0-LSB before Reg3 runs! */
        const int16_t *p5 = (const int16_t *)st->tasks[3][0].in_ptr;
        st->max_diff_b3 = max_abs_diff_i16(p5, oc->p5, 160u * 8u * 12u);
        if (st->tasks[3][0].in_ptr != st->tasks[3][1].in_ptr) return 15u;
        memcpy(st->tasks[3][0].out_ptr, oc->fpn_lat,   sizeof(oc->fpn_lat));
        memcpy(st->tasks[3][2].out_ptr, oc->coarse_56, sizeof(oc->coarse_56));
    } else if (reg_idx == 4u) {
        /* Verify XM6 Bridge 4 (p4_plus) exact 0-LSB before Reg4 runs! */
        const int16_t *p4_plus = (const int16_t *)st->tasks[4][0].in_ptr;
        st->max_diff_b4 = max_abs_diff_i16(p4_plus, oc->p4_plus, 128u * 16u * 24u);
        if (st->tasks[4][2].out_w != 24u || st->tasks[4][2].out_ch != 384u) return 16u;
        memcpy(st->tasks[4][2].out_ptr, oc->fine_56, sizeof(oc->fine_56));
    }
    return 0u;
}

static uint32_t mock_wait_task(void *user, uint32_t reg_idx) {
    MockHwState *st = (MockHwState *)user;
    if (reg_idx != st->active_reg) return 1u;
    st->wait_calls++;
    return 0u;
}

static void mock_animal_postprocess(void *user, void *workbuf_v) {
    MockHwState *st = (MockHwState *)user;
    uint8_t *wb = (uint8_t *)workbuf_v;

    /* Check tmp_box_count and out_det_count were zeroed */
    if (rd_u16_le_host(wb + Z8_WORKBUF_ANI_TMP_CNT_OFF) != 0u ||
        rd_u16_le_host(wb + Z8_WORKBUF_ANI_OUT_CNT_OFF) != 0u) {
        fprintf(stderr, "FAIL: Animal workbuf counts not zeroed!\n");
        exit(1);
    }
    uint32_t off0 = rd_u32_le_host(wb + Z8_WORKBUF_ANI_POUTMAP0_OFF);
    uint32_t off1 = rd_u32_le_host(wb + Z8_WORKBUF_ANI_POUTMAP1_OFF);
    if (off0 != Z8_ELF2_GPRIVATE_ANI_FINE_OFF || off1 != Z8_ELF2_GPRIVATE_ANI_CRS_OFF) {
        fprintf(stderr, "FAIL: Animal pOutMap offsets mismatch: 0x%x / 0x%x\n", off0, off1);
        exit(1);
    }

    const float *af = (const float *)(st->g_private_base + off0);
    const float *ac = (const float *)(st->g_private_base + off1);
    if (memcmp(af, st->oc->ani_fine_f32, sizeof(st->oc->ani_fine_f32)) != 0 ||
        memcmp(ac, st->oc->ani_coarse_f32, sizeof(st->oc->ani_coarse_f32)) != 0) {
        fprintf(stderr, "FAIL: Animal dequantized float32 tensor != Python oracle (non-zero ULP)!\n");
        exit(1);
    }

    /* Emit deterministic Animal OutBox[16] & det_count = 3 */
    wr_u16_le_host(wb + Z8_WORKBUF_ANI_OUT_CNT_OFF, 3u);
    memcpy(wb + Z8_WORKBUF_ANI_OUTBOX_OFF, st->expected_ani_boxes, sizeof(st->expected_ani_boxes));
    st->ani_post_ok = 1;
}

static void mock_vehicle_postprocess(void *user, void *workbuf_v) {
    MockHwState *st = (MockHwState *)user;
    uint8_t *wb = (uint8_t *)workbuf_v;

    if (rd_u16_le_host(wb + Z8_WORKBUF_VEH_TMP_CNT_OFF) != 0u ||
        rd_u16_le_host(wb + Z8_WORKBUF_VEH_OUT_CNT_OFF) != 0u) {
        fprintf(stderr, "FAIL: Vehicle workbuf counts not zeroed!\n");
        exit(1);
    }
    uint32_t off0 = rd_u32_le_host(wb + Z8_WORKBUF_VEH_POUTMAP0_OFF);
    uint32_t off1 = rd_u32_le_host(wb + Z8_WORKBUF_VEH_POUTMAP1_OFF);
    if (off0 != Z8_ELF2_GPRIVATE_VEH_FINE_OFF || off1 != Z8_ELF2_GPRIVATE_VEH_CRS_OFF) {
        fprintf(stderr, "FAIL: Vehicle pOutMap offsets mismatch: 0x%x / 0x%x\n", off0, off1);
        exit(1);
    }

    const float *vf = (const float *)(st->g_private_base + off0);
    const float *vc = (const float *)(st->g_private_base + off1);
    if (memcmp(vf, st->oc->veh_fine_f32, sizeof(st->oc->veh_fine_f32)) != 0 ||
        memcmp(vc, st->oc->veh_coarse_f32, sizeof(st->oc->veh_coarse_f32)) != 0) {
        fprintf(stderr, "FAIL: Vehicle dequantized float32 tensor != Python oracle (non-zero ULP)!\n");
        exit(1);
    }

    /* Deliberately clobber Animal's old OutBox slot in FW_APP_WORKBUF AND g_pPrivate+0x376C00
     * to PROVE zero-clobber handoff! */
    memset(wb + Z8_WORKBUF_ANI_OUTBOX_OFF, 0xA5, 192u);
    memset(st->g_private_base + Z8_ELF2_GPRIVATE_OUT_OFF, 0x5A, 57600u);

    /* Emit deterministic Vehicle OutBox[16] & det_count = 2 */
    wr_u16_le_host(wb + Z8_WORKBUF_VEH_OUT_CNT_OFF, 2u);
    memcpy(wb + Z8_WORKBUF_VEH_OUTBOX_OFF, st->expected_veh_boxes, sizeof(st->expected_veh_boxes));
    st->veh_post_ok = 1;
}

static void test_bridge_edge_cases(void) {
    const int16_t a[8] = { 30000, -30000, -1, -7, -8, -9,  0,  1234 };
    const int16_t b[8] = { 10000, -10000,  0,  0,  0,  0, -1,  5678 };
    const int16_t exp_leaky[8] = { 32767, -4096, -1, -1, -1, -2, -1, 6912 };
    int16_t dst[8];

    z8_m1_u384_bridge_add_leaky(dst, a, b, 8u, 1);
    for (int i = 0; i < 8; ++i) {
        if (dst[i] != exp_leaky[i]) {
            fprintf(stderr, "FAIL: bridge_add_leaky edge[%d]: got %d, want %d\n", i, dst[i], exp_leaky[i]);
            exit(1);
        }
    }
    printf("[PASS] XM6 Bridge edge cases (saturation +/-32767 & negative floor >> 3): 0-LSB\n");
}

static uint8_t *read_entire_file(const char *path, uint32_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "FAIL: could not read %s\n", path);
        exit(1);
    }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <M1U384.BIN> <oracle_vectors.bin>\n", argv[0]);
        return 2;
    }

    test_bridge_edge_cases();

    uint32_t bundle_len = 0u;
    uint8_t *bundle = read_entire_file(argv[1], &bundle_len);

    /* 1. Validate intact M1U384.BIN */
    uint32_t st = z8_m1_u384_validate_bundle(bundle, bundle_len, 1);
    if (st != Z8_M1_OK) {
        fprintf(stderr, "FAIL: validate_bundle returned %u\n", st);
        return 1;
    }
    printf("[PASS] M1U384.BIN validation (%u B, header+payload+5x reg CRC32 & magic OK)\n", bundle_len);

    /* 2. Corruption detection test */
    bundle[0x400] ^= 0x01u;
    if (z8_m1_u384_validate_bundle(bundle, bundle_len, 1) != Z8_M1_ERR_PAYLOAD_CRC) {
        fprintf(stderr, "FAIL: payload corruption not detected!\n");
        return 1;
    }
    bundle[0x400] ^= 0x01u;
    bundle[0x04] ^= 0x01u;
    if (z8_m1_u384_validate_bundle(bundle, bundle_len, 0) != Z8_M1_ERR_BAD_VERSION) {
        fprintf(stderr, "FAIL: header version corruption not detected!\n");
        return 1;
    }
    bundle[0x04] ^= 0x01u;
    printf("[PASS] M1U384.BIN corruption detection (fail-closed CRC32 & header checks)\n");

    /* 3. Load multi-tile hardware oracle vectors */
    uint32_t oracle_len = 0u;
    uint8_t *oracle_raw = read_entire_file(argv[2], &oracle_len);
    uint32_t omagic = rd_u32_le_host(oracle_raw);
    uint32_t n_cases = rd_u32_le_host(oracle_raw + 4);
    if (omagic != ORACLE_MAGIC || n_cases == 0u ||
        oracle_len != 8u + n_cases * (uint32_t)sizeof(OracleCase)) {
        fprintf(stderr, "FAIL: invalid oracle_vectors.bin (len=%u, expected=%zu)\n",
                oracle_len, 8u + (size_t)n_cases * sizeof(OracleCase));
        return 1;
    }

    uint8_t *arena = (uint8_t *)calloc(1, Z8_M1_ARENA_REQUIRED_BYTES);
    uint8_t *g_priv = (uint8_t *)calloc(1, 0x384D00u);
    uint8_t *workbuf = (uint8_t *)calloc(1, Z8_ELF2_FW_APP_WORKBUF_BYTES);
    if (!arena || !g_priv || !workbuf) {
        fprintf(stderr, "FAIL: OOM\n");
        return 1;
    }

    Z8M1U384Context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bundle_base    = bundle;
    ctx.bundle_bytes   = bundle_len;
    ctx.arena_base     = arena;
    ctx.arena_bytes    = Z8_M1_ARENA_REQUIRED_BYTES;
    ctx.g_private_base = g_priv;
    ctx.fw_app_workbuf = workbuf;

    for (uint32_t ci = 0u; ci < n_cases; ++ci) {
        const OracleCase *oc = (const OracleCase *)(oracle_raw + 8u + ci * sizeof(OracleCase));
        MockHwState hw;
        memset(&hw, 0, sizeof(hw));
        hw.oc             = oc;
        hw.arena_base     = arena;
        hw.arena_bytes    = Z8_M1_ARENA_REQUIRED_BYTES;
        hw.g_private_base = g_priv;
        hw.fw_app_workbuf = workbuf;

        for (uint16_t b = 0u; b < 16u; ++b) {
            hw.expected_ani_boxes[b].cx       = (uint16_t)(100u + b * 10u);
            hw.expected_ani_boxes[b].cy       = (uint16_t)(200u + b * 5u);
            hw.expected_ani_boxes[b].w        = 48u;
            hw.expected_ani_boxes[b].h        = 64u;
            hw.expected_ani_boxes[b].cv_score = (uint16_t)(900u - b * 20u);
            hw.expected_ani_boxes[b].cls_id   = (uint16_t)(b % 5u);

            hw.expected_veh_boxes[b].cx       = (uint16_t)(500u + b * 12u);
            hw.expected_veh_boxes[b].cy       = (uint16_t)(300u + b * 7u);
            hw.expected_veh_boxes[b].w        = 96u;
            hw.expected_veh_boxes[b].h        = 44u;
            hw.expected_veh_boxes[b].cv_score = (uint16_t)(880u - b * 15u);
            hw.expected_veh_boxes[b].cls_id   = (uint16_t)(b % 4u);
        }

        Z8M1U384RuntimeOps ops;
        ops.init_registry       = mock_init_registry;
        ops.set_registry        = mock_set_registry;
        ops.update_task_buffers = mock_update_task_buffers;
        ops.execute_task        = mock_execute_task;
        ops.wait_task           = mock_wait_task;
        ops.animal_postprocess  = mock_animal_postprocess;
        ops.vehicle_postprocess = mock_vehicle_postprocess;
        ops.user                = &hw;

        Z8M1U384DualResult res;
        memset(&res, 0, sizeof(res));

        st = z8_m1_u384_run_mode_b_frame(&ctx, &ops, oc->bgr_u8, &res);
        if (st != Z8_M1_OK) {
            fprintf(stderr, "FAIL: case[%u] (%s) run_mode_b_frame returned %u\n", ci, oc->name, st);
            return 1;
        }
        if (ci == 0u && hw.init_reg_mask != 0x1Fu) {
            fprintf(stderr, "FAIL: init_reg_mask=0x%x != 0x1F\n", hw.init_reg_mask);
            return 1;
        }
        if (hw.update_calls != 15u || hw.exec_calls != 5u || hw.wait_calls != 5u) {
            fprintf(stderr, "FAIL: calls upd=%u exec=%u wait=%u\n",
                    hw.update_calls, hw.exec_calls, hw.wait_calls);
            return 1;
        }
        if (hw.max_diff_in != 0 || hw.max_diff_b1 != 0 || hw.max_diff_b2 != 0 ||
            hw.max_diff_b3 != 0 || hw.max_diff_b4 != 0) {
            fprintf(stderr, "FAIL: non-zero LSB diff! in=%d b1=%d b2=%d b3=%d b4=%d\n",
                    hw.max_diff_in, hw.max_diff_b1, hw.max_diff_b2, hw.max_diff_b3, hw.max_diff_b4);
            return 1;
        }
        if (!hw.ani_post_ok || !hw.veh_post_ok ||
            res.ani_det_count != 3u || res.veh_det_count != 2u ||
            memcmp(res.ani_boxes, hw.expected_ani_boxes, sizeof(res.ani_boxes)) != 0 ||
            memcmp(res.veh_boxes, hw.expected_veh_boxes, sizeof(res.veh_boxes)) != 0) {
            fprintf(stderr, "FAIL: dual-postprocess handoff or zero-clobber check failed!\n");
            return 1;
        }

        printf("[PASS] Case %u (%-24s) | 15x updBuf + 5x exec/wait | "
               "0-LSB (in=%d B1=%d B2=%d B3=%d B4=%d) | f32=0-ULP | DualPostproc=0-Clobber\n",
               ci, oc->name,
               hw.max_diff_in, hw.max_diff_b1, hw.max_diff_b2, hw.max_diff_b3, hw.max_diff_b4);
    }

    free(workbuf);
    free(g_priv);
    free(arena);
    free(oracle_raw);
    free(bundle);

    printf("\nALL HOST ASan/UBSan 0-LSB VERIFICATION GATES PASSED!\n");
    return 0;
}
