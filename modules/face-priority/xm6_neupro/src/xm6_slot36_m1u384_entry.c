/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.50 / r133) CEVA-XM6 Core 2 (ELF#2 PHDR[11])
 * Custom Slot 36 (0x24) Entry Point @ VMA 0x42126000:
 *   M1_Unified_384 Mode B (30 Hz Full-Rate Unified Animal + Vehicle).
 *
 * Strictly freestanding C11:
 *   - ZERO .rodata, ZERO .data, ZERO .bss, ZERO libc calls
 *   - Reuses stock g_pPrivate (*0x421F0008):
 *       * CDNN DRAM heap (g_pPrivate + 0x18, 3,335,872 B) for 1.314 MiB ping-pong arena
 *       * Shared float32 tail output (g_pPrivate + 0x376C00) for sequential postprocess
 *       * FW_APP_WORKBUF (0x9000, 65,536 B) for unmodified CAnimalDetectionPostprocess_Main
 *         (0x41D147A0) & CVehicleDetectionPostprocess_Main (0x41D17B40)
 *   - Direct volatile DRAM word I/O + AXI read-back barrier before return.
 */

#include "z8_xm6_reid_abi.h"
#include "z8_m1_u384_xm6_runtime.h"
#include "z8_m1_u384_slot36_abi.h"

/* External ELF#2 symbols (resolved via linker PROVIDE in z8_elf2_slot35_36.ld) */
extern void mss_set_data_memory_region(const void *region_cfg);
extern void _ZN6NeuPro12CNNHARuntimeC1Ev(void *self);
extern void CAnimalDetectionPostprocess_Main(void *workbuf);
extern void CVehicleDetectionPostprocess_Main(void *workbuf);

/* Verified NeuPro::CNNHARuntime vtable layout (@ 0x4221C918 in ELF#2) */
typedef struct m1_neupro_vtable {
    void     (*set)(void *self, uint32_t cpm_base, uint32_t axi_base, uint32_t axi_base2);         /* [ 0] */
    uint32_t (*getVersion)(const void *self);                                                      /* [ 1] */
    void     (*_reserved_02)(void *self);                                                          /* [ 2] */
    void    *(*getInterruptIf)(const void *self);                                                  /* [ 3] */
    void     (*dtor_d2)(void *self);                                                               /* [ 4] */
    void     (*dtor_d0)(void *self);                                                               /* [ 5] */
    uint32_t (*initDevice)(void *self, const void *cfg_map);                                       /* [ 6] */
    uint32_t (*initRegistry)(void *self, void *reg_base);                                          /* [ 7] */
    uint32_t (*setRegistry)(void *self, void *reg_base, void *scratch, uint32_t size);             /* [ 8] */
    uint32_t (*getRegistrySize)(const void *self, uint32_t *out_bytes);                            /* [ 9] */
    uint32_t (*getNoOfTasks)(const void *self, uint32_t *out_tasks);                               /* [10] */
    uint32_t (*updateTaskBuffers)(void *self, uint32_t task_id,
                                  const uint8_t *in_ptr, uint32_t in_w, uint32_t in_ch_stride,
                                  uint8_t *out_ptr, uint32_t out_w, uint32_t out_ch_stride);       /* [11] */
    uint32_t (*executeTask)(void *self, uint32_t task_id);                                         /* [12] */
    uint32_t (*getTaskAttributes_v1)(void *self, uint32_t task_id, void *metrics);                 /* [13] */
    uint32_t (*waitTask)(void *self);                                                              /* [14] */
} M1NeuProVtable;

/* Persistent 256-byte runtime block placed at req->runtime_obj_dsp_va */
typedef struct m1_persistent_block {
    uint32_t        rt_words[48]; /* +0x00..+0xBF: 192 B (>= 156 B CNNHARuntime) */
    Z8M1U384Context ctx;          /* +0xC0..+0xDF: persistent bundle/arena ctx   */
    uint32_t        pad[8];       /* +0xE0..+0xFF                                */
} M1PersistentBlock;

_Static_assert(sizeof(M1PersistentBlock) <= 256u, "M1PersistentBlock must fit in 256 B");

typedef struct m1_hw_user {
    void                 *rt;
    const M1NeuProVtable *vt;
    uint32_t              last_rc;
} M1HwUser;

static void m1_zero_u32(uint32_t *p, uint32_t count) {
    volatile uint32_t *vp = (volatile uint32_t *)p;
    for (uint32_t i = 0u; i < count; ++i) {
        vp[i] = 0u;
    }
}

static void m1_copy_u32_volatile(void *dst, const void *src, uint32_t words) {
    volatile uint32_t *d = (volatile uint32_t *)dst;
    const volatile uint32_t *s = (const volatile uint32_t *)src;
    for (uint32_t i = 0u; i < words; ++i) {
        d[i] = s[i];
    }
}

static void m1_ensure_neupro_mmio_regions(void) {
    uint32_t cfg[14];
    m1_zero_u32(cfg, 14u);
    cfg[0]  = Z8_ELF2_NEUPRO_AXI_BASE; /* 0x10000000 */
    cfg[1]  = 0x10u;
    cfg[2]  = 0x2u;
    cfg[11] = 0xAu;
    mss_set_data_memory_region(cfg);

    m1_zero_u32(cfg, 14u);
    cfg[0]  = 0x10500000u;
    cfg[1]  = 0x20u;
    cfg[2]  = 0x1u;
    cfg[11] = 0xBu;
    cfg[12] = 0xFu;
    cfg[13] = 0x5u;
    mss_set_data_memory_region(cfg);
}

static uint32_t m1_hw_init_reg(void *user, uint32_t reg_idx, void *reg_base) {
    (void)reg_idx;
    M1HwUser *u = (M1HwUser *)user;
    uint32_t rc = u->vt->initRegistry(u->rt, reg_base);
    u->last_rc = rc;
    return rc;
}

static uint32_t m1_hw_set_reg(void *user, uint32_t reg_idx, void *reg_base) {
    (void)reg_idx;
    M1HwUser *u = (M1HwUser *)user;
    uint32_t rc = u->vt->setRegistry(u->rt, reg_base, (void *)0, 0u);
    u->last_rc = rc;
    return rc;
}

static uint32_t m1_hw_upd_buf(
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
    (void)reg_idx;
    M1HwUser *u = (M1HwUser *)user;
    uint32_t rc = u->vt->updateTaskBuffers(
        u->rt, task_id, in_ptr, in_w, in_ch_stride, out_ptr, out_w, out_ch_stride
    );
    u->last_rc = rc;
    return rc;
}

static uint32_t m1_hw_exec(void *user, uint32_t reg_idx, uint32_t task_id) {
    (void)reg_idx;
    M1HwUser *u = (M1HwUser *)user;
    uint32_t rc = u->vt->executeTask(u->rt, task_id);
    u->last_rc = rc;
    return rc;
}

static uint32_t m1_hw_wait(void *user, uint32_t reg_idx) {
    (void)reg_idx;
    M1HwUser *u = (M1HwUser *)user;
    uint32_t rc = u->vt->waitTask(u->rt);
    u->last_rc = rc;
    return rc;
}

static void m1_hw_ani_pp(void *user, void *workbuf) {
    (void)user;
    CAnimalDetectionPostprocess_Main(workbuf);
}

static void m1_hw_veh_pp(void *user, void *workbuf) {
    (void)user;
    CVehicleDetectionPostprocess_Main(workbuf);
}

/* ============================================================================
 * Exported XM6 Core 2 Slot 36 Entry Point (VMA 0x42126000 inside PHDR[11])
 * ============================================================================ */
__attribute__((section(".text.z8c2m1u384.entry"), used))
uint32_t z8_xm6_slot36_m1u384_entry(void *in_param, void *out_param) {
    if (in_param == (void *)0 || out_param == (void *)0) {
        return Z8_M1_ERR_BAD_PARAM;
    }

    Z8M1U384ModeBReq  req_local  __attribute__((aligned(64)));
    Z8M1U384ModeBResp resp_local __attribute__((aligned(64)));
    volatile Z8M1U384ModeBResp *live_out = (volatile Z8M1U384ModeBResp *)out_param;

    m1_zero_u32((uint32_t *)&resp_local, (uint32_t)(sizeof(resp_local) / 4u));
    m1_copy_u32_volatile(&req_local, in_param, (uint32_t)(sizeof(req_local) / 4u));

    uint32_t g_priv_va = *(const volatile uint32_t *)(uintptr_t)Z8_M1_ELF2_GPRIVATE_PTR_VA;
    resp_local.magic        = Z8_M1_RESP_MAGIC;
    resp_local.version      = Z8_M1_ABI_VERSION;
    resp_local.seq          = req_local.seq;
    resp_local.g_private_va = g_priv_va;
    resp_local.step_stage   = 1u;

    uint32_t st = Z8_M1_OK;

    if (req_local.magic != Z8_M1_REQ_MAGIC || req_local.version != Z8_M1_ABI_VERSION) {
        st = Z8_M1_ERR_BAD_MAGIC;
    } else if ((req_local.flags & Z8_M1_REQ_FLAG_PING) != 0u) {
        resp_local.step_stage = 0x10u;
        st = Z8_M1_OK;
    } else if (g_priv_va == 0u ||
               req_local.in_img_dsp_va == 0u ||
               req_local.bundle_dsp_va == 0u ||
               req_local.runtime_obj_dsp_va == 0u) {
        st = Z8_M1_ERR_BAD_PARAM;
    } else {
        M1PersistentBlock *pb = (M1PersistentBlock *)(uintptr_t)req_local.runtime_obj_dsp_va;
        void *rt = (void *)pb->rt_words;
        int init_rt = ((req_local.flags & Z8_M1_REQ_FLAG_INIT_RT) != 0u) ? 1 : 0;

        if (init_rt) {
            live_out->step_stage = 2u;
            m1_ensure_neupro_mmio_regions();
            m1_zero_u32((uint32_t *)pb, (uint32_t)(sizeof(M1PersistentBlock) / 4u));
            _ZN6NeuPro12CNNHARuntimeC1Ev(rt);
        }

        const M1NeuProVtable *vt = *(const M1NeuProVtable *const *)rt;
        if (vt == (const M1NeuProVtable *)0 ||
            ((req_local.flags & Z8_M1_REQ_FLAG_CHECK_VTABLE) != 0u &&
             (uintptr_t)vt != (uintptr_t)Z8_ELF2_CNNHARUNTIME_VTABLE_VA)) {
            st = Z8_M1_ERR_INIT_REG;
        } else {
            if (init_rt) {
                live_out->step_stage = 3u;
                vt->set(rt, Z8_ELF2_NEUPRO_CPM_BASE, Z8_ELF2_NEUPRO_AXI_BASE, Z8_ELF2_NEUPRO_AXI_BASE);
                uint32_t drc = vt->initDevice(rt, (const void *)0);
                if (drc != 0u) {
                    resp_local.neupro_rc = drc;
                    st = Z8_M1_ERR_INIT_REG;
                } else {
                    uint32_t arena_aligned   = (g_priv_va + 0x18u + 63u) & ~63u;
                    pb->ctx.bundle_base      = (uint8_t *)(uintptr_t)req_local.bundle_dsp_va;
                    pb->ctx.bundle_bytes     = req_local.bundle_bytes;
                    pb->ctx.arena_base       = (uint8_t *)(uintptr_t)arena_aligned;
                    pb->ctx.arena_bytes      = Z8_M1U384_CDNN_HEAP_BYTES - 64u;
                    pb->ctx.g_private_base   = (uint8_t *)(uintptr_t)g_priv_va;
                    pb->ctx.fw_app_workbuf   = (uint8_t *)(uintptr_t)Z8_ELF2_FW_APP_WORKBUF_VA;
                    pb->ctx.regs_initialized = 0u;
                    pb->ctx.step_stage_ptr   = &live_out->step_stage;
                }
            }

            if (st == Z8_M1_OK) {
                /* Refresh pointers (64B-aligned arena for 256-bit VPU vector bursts) */
                uint32_t arena_aligned = (g_priv_va + 0x18u + 63u) & ~63u;
                pb->ctx.bundle_base    = (uint8_t *)(uintptr_t)req_local.bundle_dsp_va;
                pb->ctx.bundle_bytes   = req_local.bundle_bytes;
                pb->ctx.arena_base     = (uint8_t *)(uintptr_t)arena_aligned;
                pb->ctx.arena_bytes    = Z8_M1U384_CDNN_HEAP_BYTES - 64u;
                pb->ctx.g_private_base = (uint8_t *)(uintptr_t)g_priv_va;
                pb->ctx.fw_app_workbuf = (uint8_t *)(uintptr_t)Z8_ELF2_FW_APP_WORKBUF_VA;
                pb->ctx.step_stage_ptr = &live_out->step_stage;

                M1HwUser hw;
                hw.rt      = rt;
                hw.vt      = vt;
                hw.last_rc = 0u;

                Z8M1U384RuntimeOps ops;
                ops.init_registry       = m1_hw_init_reg;
                ops.set_registry        = m1_hw_set_reg;
                ops.update_task_buffers = m1_hw_upd_buf;
                ops.execute_task        = m1_hw_exec;
                ops.wait_task           = m1_hw_wait;
                ops.animal_postprocess  = m1_hw_ani_pp;
                ops.vehicle_postprocess = m1_hw_veh_pp;
                ops.user                = &hw;

                live_out->step_stage = 4u;
                st = z8_m1_u384_run_mode_b_frame(
                    &pb->ctx,
                    &ops,
                    (const uint8_t *)(uintptr_t)req_local.in_img_dsp_va,
                    &resp_local.dual
                );
                resp_local.neupro_rc  = hw.last_rc;
                resp_local.step_stage = (st == Z8_M1_OK) ? Z8_M1_STEP_DONE : (0xE000u | (live_out->step_stage & 0xFFu));
            }
        }
    }

    resp_local.status = st;
    m1_copy_u32_volatile(out_param, &resp_local, (uint32_t)(sizeof(resp_local) / 4u));
    /* AXI read-back barrier guarantees all 448 B land in DRAM before IPCU_SendReply */
    volatile uint32_t axi_flush_sink = ((const volatile uint32_t *)out_param)[0];
    (void)axi_flush_sink;

    return st;
}
