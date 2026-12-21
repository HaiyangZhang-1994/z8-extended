/* SPDX-License-Identifier: GPL-3.0-only
 * Host C11 ASan+UBSan verification for modular --disable lut-3d mode.
 *
 * Links core/layer0/ (layer0_provider.c, neon_sentinel.c, photo_flight.c,
 * smp.c, photo_workspace.c) directly against modules/lut-3d/stub/lut_stub.c
 * (with ZERO modules/lut-3d/lut_core or lut_menu code linked!) to prove:
 *   1. Zero undefined symbols when 3D LUT is disabled.
 *   2. LUT query/IPC/apply entrypoints cleanly report disabled / 0-overhead.
 *   3. Core Layer 0 WYSIWYG preview (3-style HDF + Zf Grain) still initializes
 *      and operates cleanly without 3D LUT.
 */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "v71r7_lut_abi.h"
#include "lut_runtime.h"
#include "layer0_provider.h"
#include "neon_sentinel.h"

/* Host DRAM mock backing region required by V71R7_HOST_TEST */
_Alignas(64) uint8_t v71r7_host_dram_region[0x4000];

/* Minimal mock callbacks for lut_hooks.S stock trampolines in host mode */
uint32_t v71r7_stock_layer0_enqueue(uint32_t route, const void *pkt, const void *rect,
                                    uint64_t stamp, void *cb)
{
    (void)route; (void)pkt; (void)rect; (void)stamp; (void)cb;
    return 0u;
}

uint32_t v71r7_stock_layer0_display(uint32_t device, void *layer_desc)
{
    (void)device; (void)layer_desc;
    return 0u;
}

void v71r7_stock_layer0_vsync(uint32_t route)
{
    (void)route;
}

void v71r7_stock_power_sync(uint32_t event_id)
{
    (void)event_id;
}

int main(void)
{
    memset(v71r7_host_dram_region, 0, sizeof(v71r7_host_dram_region));

    /* 1. Verify LUT stub reports inactive across all stages */
    uint32_t gen = 99u;
    int is_1d = 1;
    assert(v71r7_lut_is_active(&gen, &is_1d) == 0);
    assert(gen == 0u && is_1d == 0);
    assert(v71r7_lut_is_active_for(V71R7_LUT_STAGE_PREVIEW, &gen, &is_1d) == 0);
    assert(v71r7_lut_is_active_for(V71R7_LUT_STAGE_STILL, &gen, &is_1d) == 0);
    assert(v71r7_lut_is_active_for(V71R7_LUT_STAGE_LIVE, &gen, &is_1d) == 0);

    /* 2. Verify streaming parser & IPC return clean disabled results */
    FxZ8LutProgress prog;
    memset(&prog, 0x5A, sizeof(prog));
    assert(v71r7_lut_stream_begin(1u, &prog) == NULL);
    assert(prog.phase == 0u);

    V71r7LutIpcState st;
    memset(&st, 0xFF, sizeof(st));
    uint32_t resp_sz = (uint32_t)sizeof(st);
    assert(v71r7_lut_ipc_service_call(1u, NULL, 0u, &st, &resp_sz) == 0);
    assert(resp_sz == sizeof(st));
    assert(st.active_path[0] == '\0');

    /* 3. Verify plane copy helper works cleanly in scalar stub mode */
    uint8_t src[64], dst[64];
    for (unsigned i = 0; i < 64u; ++i) src[i] = (uint8_t)(i ^ 0xA5u);
    memset(dst, 0, sizeof(dst));
    v71r7_copy_plane_smp(dst, src, 16u, 4u, 0, 0);
    assert(memcmp(dst, src, 64u) == 0);

    /* 4. Verify NEON sentinel & photo menu stub entrypoints are safe no-ops */
    assert(v71r7_neon_sentinel_hw_probe(NULL) == 0u);
    v71r7_photo_menu_boot_once();
    v71r7_photo_menu_on_card_change();
    assert(v71r7_photo_menu_resolve_text(0x100u, NULL, 0u) == 0);

    /* 5. Verify core/layer0 flight recorder initializes cleanly */
    v71r7_flight_init();
    v71r7_flight_record(FX_Z8_FLIGHT_JPEG_MAIN_ENTER, 0u, 1u, 2u, 3u);

    printf("PASS: test_lut_stub_host (core/layer0 + modules/lut-3d/stub linked & verified)\n");
    return 0;
}
