/* SPDX-License-Identifier: GPL-3.0-only
 * Self-contained Host ASan+UBSan unit tests for the CEVA-XM6 Core 2 Slot 36
 * unified/HD runtime (`modules/face-priority/xm6_neupro/src/z8_m1_u384_xm6_runtime.c`).
 */
#include "z8_m1_u384_xm6_runtime.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wr32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void test_crc32_known_vector(void) {
    const uint8_t msg[] = "123456789";
    uint32_t got = z8_m1_u384_crc32(msg, 9u);
    assert(got == 0xCBF43926u);
}

static void test_arena_layouts(void) {
    Z8M1U384BundleHeader hdr;
    Z8M1ArenaLayout lay;

    /* 1. Legacy M1U3 v1 (384x256) */
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = Z8_M1U384_MAGIC;
    hdr.version = Z8_M1U384_VERSION;
    z8_m1_compute_arena_layout(&hdr, &lay);
    assert(lay.in_w == 384u && lay.in_h == 256u);
    assert(lay.fine_c == 56u && lay.coarse_c == 56u && lay.with_p3 == 0u);
    assert(lay.peak_bytes == Z8_M1_ARENA_REQUIRED_BYTES);
    assert(lay.off_buf_coarse == Z8_M1_OFF_BUF_COARSE56);
    assert(lay.off_buf_fine == Z8_M1_OFF_BUF_FINE56);

    /* 2. Parameterized BC2U v5 HD (480x320, 5 registries) */
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = Z8_BIRD_C2_MAGIC;
    hdr.version = Z8_BIRD_C2_VER_HD5;
    hdr.n_registries = 5u;
    hdr.in_w = 480u;
    hdr.in_h = 320u;
    hdr.ani_c = 24u;
    hdr.veh_c = 40u;
    z8_m1_compute_arena_layout(&hdr, &lay);
    assert(lay.in_w == 480u && lay.in_h == 320u);
    assert(lay.w4 == 30u && lay.h4 == 20u && lay.w5 == 15u && lay.h5 == 10u);
    assert(lay.fine_c == 24u && lay.coarse_c == 40u && lay.with_p3 == 0u);
    assert(lay.peak_bytes > 0u && lay.peak_bytes <= Z8_M1U384_CDNN_HEAP_BYTES - 64u);
    assert((lay.off_buf_coarse & 63u) == 0u && (lay.off_buf_fine & 63u) == 0u);

    /* 3. Parameterized BC2U v6 HD+P3 (576x384, 6 registries, V4Light channels) */
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = Z8_BIRD_C2_MAGIC;
    hdr.version = Z8_BIRD_C2_VER_HD6_P3;
    hdr.n_registries = 6u;
    hdr.in_w = 576u;
    hdr.in_h = 384u;
    hdr.ch_stem = 16u;
    hdr.ch_s2 = 24u;
    hdr.ch_s3 = 48u;
    hdr.ch_s4 = 64u;
    hdr.ch_s5 = 96u;
    hdr.ani_c = 24u;
    hdr.veh_c = 40u;
    hdr.p3_c = 24u;
    z8_m1_compute_arena_layout(&hdr, &lay);
    assert(lay.with_p3 == 1u && lay.p3_c == 24u);
    assert(lay.off_buf_p3_out > lay.off_buf_fine);
    assert(lay.peak_bytes <= Z8_M1U384_CDNN_HEAP_BYTES - 64u);
}

static void test_preproc_and_bridges(void) {
    /* 1. LUT preproc + zeroed guard tail */
    int16_t lut[256];
    for (int i = 0; i < 256; ++i) {
        lut[i] = (int16_t)((i - 128) * 16);
    }
    uint8_t src[16];
    for (uint32_t i = 0; i < 16u; ++i) {
        src[i] = (uint8_t)(i * 17u);
    }
    int16_t dst[20];
    for (uint32_t i = 0; i < 20u; ++i) {
        dst[i] = 1234;
    }
    z8_m1_u384_u8_to_i16_chw(dst, src, lut, 16u, 4u);
    for (uint32_t i = 0; i < 16u; ++i) {
        assert(dst[i] == lut[src[i]]);
    }
    for (uint32_t i = 16u; i < 20u; ++i) {
        assert(dst[i] == 0);
    }

    /* 2. Bridge add + symmetric clamp + floor leaky >> 3 */
    const int16_t a[6] = { 30000, -30000, -9, -8, -1, 42 };
    const int16_t b[6] = { 10000, -10000,  0,  0,  0,  8 };
    int16_t out[6];
    z8_m1_u384_bridge_add_leaky(out, a, b, 6u, 0);
    assert(out[0] == 32767 && out[1] == -32767 && out[2] == -9 && out[5] == 50);

    z8_m1_u384_bridge_add_leaky(out, a, b, 6u, 1);
    assert(out[0] == 32767);
    assert(out[1] == -4096); /* -((32767 + 7) >> 3) = -4096 */
    assert(out[2] == -2);    /* -((9 + 7) >> 3) = -2 */
    assert(out[3] == -1);    /* -((8 + 7) >> 3) = -1 */
    assert(out[4] == -1);    /* -((1 + 7) >> 3) = -1 */
    assert(out[5] == 50);

    /* 3. Bridge nearest2x_add ([C=2, H=2, W=2] -> [C=2, H=4, W=4]) */
    int16_t p_hi[2 * 4 * 4];
    int16_t lat[2 * 2 * 2] = {
        10, 20, 30, 40,
        -100, 32760, -32760, 5,
    };
    int16_t out2x[2 * 4 * 4];
    for (int i = 0; i < 32; ++i) {
        p_hi[i] = (int16_t)(i - 16);
    }
    p_hi[16 + 2] = 100;   /* clamp high test */
    p_hi[16 + 8] = -100;  /* clamp low test */
    z8_m1_u384_bridge_nearest2x_add(out2x, p_hi, lat, 2u, 2u, 2u);
    assert(out2x[0] == p_hi[0] + 10);
    assert(out2x[1] == p_hi[1] + 10);
    assert(out2x[4] == p_hi[4] + 10);
    assert(out2x[5] == p_hi[5] + 10);
    assert(out2x[2] == p_hi[2] + 20);
    assert(out2x[15] == p_hi[15] + 40);
    assert(out2x[16 + 2] == 32767);
    assert(out2x[16 + 8] == -32767);
}

static void test_bundle_validation(void) {
    const uint32_t reg_sz = 256u;
    const uint32_t total = Z8_M1U384_HEADER_BYTES + 6u * reg_sz;
    uint8_t *buf = (uint8_t *)calloc(1u, total);
    assert(buf != NULL);

    Z8M1U384BundleHeader *hdr = (Z8M1U384BundleHeader *)buf;
    hdr->magic = Z8_BIRD_C2_MAGIC;
    hdr->version = Z8_BIRD_C2_VER_HD6_P3;
    hdr->header_bytes = Z8_M1U384_HEADER_BYTES;
    hdr->total_bytes = total;
    hdr->n_registries = 6u;
    hdr->in_w = 480u;
    hdr->in_h = 320u;
    hdr->in_c = 3u;
    hdr->ani_c = 24u;
    hdr->veh_c = 40u;
    hdr->p3_c = 24u;
    hdr->packed_out_c = 88u;
    hdr->fine_w = 30u;
    hdr->fine_h = 20u;
    hdr->coarse_w = 15u;
    hdr->coarse_h = 10u;
    hdr->ch_stem = 16u;
    hdr->ch_s2 = 24u;
    hdr->ch_s3 = 48u;
    hdr->ch_s4 = 64u;
    hdr->ch_s5 = 96u;

    Z8M1ArenaLayout lay;
    z8_m1_compute_arena_layout(hdr, &lay);
    hdr->off_buf_coarse = lay.off_buf_coarse;
    hdr->off_buf_fine = lay.off_buf_fine;

    for (uint32_t i = 0; i < 6u; ++i) {
        uint32_t off = Z8_M1U384_HEADER_BYTES + i * reg_sz;
        uint8_t *reg = buf + off;
        wr32_le(reg + 0x3Cu, Z8_M1U384_NEUPRO_MAGIC);
        reg[0x40] = (uint8_t)(i + 1u);
        hdr->regs[i].offset = off;
        hdr->regs[i].size = reg_sz;
        hdr->regs[i].crc32 = z8_m1_u384_crc32(reg, reg_sz);
    }
    hdr->payload_crc32 = z8_m1_u384_crc32(buf + Z8_M1U384_HEADER_BYTES, total - Z8_M1U384_HEADER_BYTES);
    hdr->header_crc32 = 0u;
    hdr->header_crc32 = z8_m1_u384_crc32(buf, Z8_M1U384_HEADER_BYTES);

    assert(z8_m1_u384_validate_bundle(buf, total, 1) == Z8_M1_OK);

    /* Corrupt payload -> Z8_M1_ERR_PAYLOAD_CRC */
    buf[Z8_M1U384_HEADER_BYTES + 0x41] ^= 0x55u;
    assert(z8_m1_u384_validate_bundle(buf, total, 1) == Z8_M1_ERR_PAYLOAD_CRC);
    buf[Z8_M1U384_HEADER_BYTES + 0x41] ^= 0x55u;

    /* Corrupt header LUT -> Z8_M1_ERR_HDR_CRC */
    hdr->input_lut[0] ^= 1;
    assert(z8_m1_u384_validate_bundle(buf, total, 1) == Z8_M1_ERR_HDR_CRC);
    hdr->input_lut[0] ^= 1;

    /* Mismatched off_buf_coarse -> Z8_M1_ERR_ARENA_TOO_SMALL */
    hdr->off_buf_coarse += 64u;
    assert(z8_m1_u384_validate_bundle(buf, total, 0) == Z8_M1_ERR_ARENA_TOO_SMALL);
    hdr->off_buf_coarse -= 64u;

    /* Bad magic -> Z8_M1_ERR_BAD_MAGIC */
    hdr->magic = 0xDEADBEEFu;
    assert(z8_m1_u384_validate_bundle(buf, total, 0) == Z8_M1_ERR_BAD_MAGIC);

    free(buf);
}

int main(void) {
    test_crc32_known_vector();
    test_arena_layouts();
    test_preproc_and_bridges();
    test_bundle_validation();
    printf("PASS: test_xm6_c2_runtime_host (CRC32, arena layouts, bridges, BC2U v6 bundle validation)\n");
    return 0;
}
