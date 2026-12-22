/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11) CEVA-XM6 Core 2 (ELF#2) Custom Slot 35 (0x23) Entry (r7 Direct-I/O):
 *   - OP_PING (0): Zero-risk Core 2 liveness & latency echo via direct volatile DRAM word I/O
 *     (matching official stock Core 2 slots CAnimalDetectionApi / CVehicleDetectionApi;
 *      avoids uninitialized NikonDMA ch0/ch1 CDspXmDmaDriver @ CPM 0x100800/0x100A00!)
 *   - OP_RUN_NEUPRO_TASK (1): Standalone single-task (n_tasks==1, e.g. R0.T7) AND
 *     hardware-chained multi-task (n_tasks>1, e.g. Reg 1 T0..T3) NeuPro-S CNNHA execution
 *     via NeuPro::CNNHARuntime vtable (0x4221C918: set, initDevice, initRegistry,
 *     updateTaskBuffers, executeTask, waitTask), with optional persistent runtime_obj_va,
 *     live uncached DRAM sub-step trace, and MSS AXI MMIO region (0x10000000) configuration.
 *   - OP_RUN_FACENET_SIMD (2): Reserved Phase-2 hook for ELF#2 512-bit XM6 SIMD kernels
 *
 * Target compiler flags (CEVA-XM6 LLVM/Clang):
 *   clang --target=cevaxm6-unknown-unknown-elf -mcpu=rtlv1.2.0 \
 *     -mfp=1 -mvfp=0 -mnonlinear=2 -O2 -std=c11 -fno-builtin \
 *     -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
 *     -c xm6_slot33_reid.c -o xm6_slot33_reid.o
 *
 * Strictly ZERO .data, ZERO .bss, ZERO .rodata, ZERO malloc (except NeuPro initDevice),
 * ZERO FP, ZERO NikonDMA ch0/ch1, stack <= 512 B (well inside 16 KiB __STACK_SECT).
 */

#include "z8_xm6_reid_abi.h"

/* ============================================================================
 * 1. ELF#2 Built-In MSS & NeuPro-S Symbols (Verified from ELF#2 .symtab)
 * ============================================================================ */

/*
 * External ELF#2 symbols (resolved via linker PROVIDE in z8_elf2_slot35.ld):
 *   mss_set_data_memory_region     = 0x41CF04C0
 *   _ZN6NeuPro12CNNHARuntimeC1Ev   = 0x41D1C1E0
 */
extern void mss_set_data_memory_region(const void *region_cfg);

extern void _ZN6NeuPro12CNNHARuntimeC1Ev(void *self);

/* Live sub-step trace codes written directly to out_param->reserved[0] */
#define XM6_TRACE_PING_DONE        0x00000001u
#define XM6_TRACE_NP_ENTER         0x00000100u
#define XM6_TRACE_NP_MMIO_REGIONS  0x00000101u
#define XM6_TRACE_NP_CTOR          0x00000102u
#define XM6_TRACE_NP_SET           0x00000103u
#define XM6_TRACE_NP_INIT_DEV      0x00000104u
#define XM6_TRACE_NP_INIT_REG      0x00000105u
#define XM6_TRACE_NP_GET_NTASKS    0x00000106u
#define XM6_TRACE_NP_UPD_BUF_0     0x00000107u
#define XM6_TRACE_NP_UPD_BUF_LAST  0x00000108u
#define XM6_TRACE_NP_EXEC_TASK     0x00000109u
#define XM6_TRACE_NP_WAIT_TASK     0x0000010Au
#define XM6_TRACE_NP_DONE          0x0000010Bu

#define XM6_R7_DIRECT_IO_TAG       0x52370001u /* 'R7' direct volatile word I/O */

/* ============================================================================
 * 2. Verified NeuPro::CNNHARuntime 33-Entry Vtable Layout (@ 0x4221C918 in ELF#2)
 * ============================================================================ */

typedef struct neupro_cnnha_vtable {
    void     (*set)(void *self, uint32_t cpm_base, uint32_t axi_base, uint32_t axi_base2);         /* [ 0] +0x00: 0x41D1AEC0 */
    uint32_t (*getVersion)(const void *self);                                                      /* [ 1] +0x04: 0x41D1AEE0 */
    void     (*_reserved_02)(void *self);                                                          /* [ 2] +0x08: 0x41D1C1A0 */
    void    *(*getInterruptIf)(const void *self);                                                  /* [ 3] +0x0C: 0x41D1C1C0 */
    void     (*dtor_d2)(void *self);                                                               /* [ 4] +0x10: 0x41D1AFA0 */
    void     (*dtor_d0)(void *self);                                                               /* [ 5] +0x14: 0x41D1B0E0 */
    uint32_t (*initDevice)(void *self, const void *cfg_map);                                       /* [ 6] +0x18: 0x41D1CF60 */
    uint32_t (*initRegistry)(void *self, void *reg_base);                                          /* [ 7] +0x1C: 0x41D19100 */
    uint32_t (*setRegistry)(void *self, void *reg_base, void *scratch, uint32_t size);             /* [ 8] +0x20: 0x41D19A40 */
    uint32_t (*getRegistrySize)(const void *self, uint32_t *out_bytes);                            /* [ 9] +0x24: 0x41D19AC0 */
    uint32_t (*getNoOfTasks)(const void *self, uint32_t *out_tasks);                               /* [10] +0x28: 0x41D19B40 */
    uint32_t (*updateTaskBuffers)(void *self, uint32_t task_id,
                                  const uint8_t *in_ptr, uint32_t in_w, uint32_t in_ch_stride,
                                  uint8_t *out_ptr, uint32_t out_w, uint32_t out_ch_stride);       /* [11] +0x2C: 0x41D19BC0 */
    uint32_t (*executeTask)(void *self, uint32_t task_id);                                         /* [12] +0x30: 0x41D1CFE0 */
    uint32_t (*getTaskAttributes_v1)(void *self, uint32_t task_id, void *metrics);                 /* [13] +0x34: 0x41D1A920 */
    uint32_t (*waitTask)(void *self);                                                              /* [14] +0x38: 0x41D1D260 */
    uint32_t (*getBiasPtr)(const void *self, uint32_t task_id, int32_t **out_ptr);                 /* [15] +0x3C: 0x41D1AAA0 */
    uint32_t (*getClipPtr)(const void *self, uint32_t task_id, int16_t **out_ptr);                 /* [16] +0x40: 0x41D1AB40 */
    uint32_t (*getPostClipShiftPtr)(const void *self, uint32_t task_id, uint8_t **out_ptr);        /* [17] +0x44: 0x41D1ABE0 */
    uint32_t (*getScalePtr)(const void *self, uint32_t task_id, int16_t **out_ptr);                /* [18] +0x48: 0x41D1AC80 */
    uint32_t (*getPostScaleShiftPtr)(const void *self, uint32_t task_id, uint8_t **out_ptr);       /* [19] +0x4C: 0x41D1AD20 */
} NeuProCnnhaVtable;

/* Minimum verified sizeof(NeuPro::CNNHARuntime) == 0x9C (156 B, nikon_cdnn_wrappers.s:3126) */
typedef struct neupro_cnnha_obj_buf {
    const NeuProCnnhaVtable *vptr;
    uint32_t                 body[43]; /* 176 B total (>= 156 B, 16B-aligned) */
} NeuProCnnhaObjBuf;

/* ============================================================================
 * 3. Internal Helpers (Zero Libc Dependencies, Zero Writable Statics, Zero .rodata)
 * ============================================================================ */

static void xm6_zero_u32(uint32_t *p, uint32_t count) {
    volatile uint32_t *vp = (volatile uint32_t *)p;
    for (uint32_t i = 0u; i < count; ++i) {
        vp[i] = 0u;
    }
}

static void xm6_copy_u32_volatile(void *dst, const void *src, uint32_t words) {
    volatile uint32_t *d = (volatile uint32_t *)dst;
    const volatile uint32_t *s = (const volatile uint32_t *)src;
    for (uint32_t i = 0u; i < words; ++i) {
        d[i] = s[i];
    }
}

static void xm6_trace(volatile Z8Xm6ReidResp *live_out, Z8Xm6ReidResp *resp, uint32_t code) {
    resp->reserved[0] = code;
    if (live_out != (volatile Z8Xm6ReidResp *)0) {
        live_out->reserved[0] = code;
    }
}

/*
 * Configure XM6 MSS Data Memory Regions 0xA (0x10000000 NeuPro-S AXI MMIO) and
 * 0xB (0x10500000) identically to official CevaHardwareInit (nikon_cdnn_wrappers.s:3074..3105).
 * Ensures AXI FIFO 0x10040000 is mapped uncached even when camera boots in People mode
 * and official CDNN Slot 29 has never initialized NeuPro-S yet!
 */
static void xm6_ensure_neupro_mmio_regions(void) {
    uint32_t cfg[14];
    xm6_zero_u32(cfg, 14u);
    cfg[0]  = Z8_ELF2_NEUPRO_AXI_BASE; /* 0x10000000 */
    cfg[1]  = 0x10u;
    cfg[2]  = 0x2u;
    cfg[11] = 0xAu;                    /* Region 10 */
    mss_set_data_memory_region(cfg);

    xm6_zero_u32(cfg, 14u);
    cfg[0]  = 0x10500000u;
    cfg[1]  = 0x20u;
    cfg[2]  = 0x1u;
    cfg[11] = 0xBu;                    /* Region 11 */
    cfg[12] = 0xFu;
    cfg[13] = 0x5u;
    mss_set_data_memory_region(cfg);
}

/*
 * Read a task's native buffer strides directly from the 0x5AA5A55A registry's task_desc:
 *   entry   = reg_base + 0x50 + task_idx * 0x2C
 *   desc    = reg_base + *(uint32_t*)(entry + 0x20)
 *   td[8]   = *(uint32_t*)(desc + 0x20) -> lo16 = in_w,  hi16 = out_w
 *   td[9]   = *(uint32_t*)(desc + 0x24) -> in_ch_stride  (elements per channel)
 *   td[10]  = *(uint32_t*)(desc + 0x28) -> out_ch_stride (elements per channel)
 * Passing exact native strides hits updateTaskBuffers's zero-recalculation fast path!
 */
static void xm6_read_task_strides(
    uint32_t  reg_base,
    uint32_t  task_idx,
    uint32_t *out_in_w,
    uint32_t *out_in_ch,
    uint32_t *out_out_w,
    uint32_t *out_out_ch
) {
    const volatile uint32_t *ent =
        (const volatile uint32_t *)(uintptr_t)(reg_base + 0x50u + task_idx * 0x2Cu);
    uint32_t desc_off = ent[8]; /* +0x20: desc_off relative to reg_base */
    const volatile uint32_t *td =
        (const volatile uint32_t *)(uintptr_t)(reg_base + desc_off);
    uint32_t td8  = td[8];
    uint32_t td9  = td[9];
    uint32_t td10 = td[10];
    *out_in_w   = td8 & 0xFFFFu;
    *out_out_w  = (td8 >> 16) & 0xFFFFu;
    *out_in_ch  = td9;
    *out_out_ch = td10;
}

/*
 * Execute a single-task (n_tasks==1) or hardware-chained multi-task (n_tasks>1)
 * NeuPro-S CNNHA registry via NeuPro::CNNHARuntime vtable.
 *
 * Runtime lifecycle:
 *   - runtime_obj_va == 0:
 *       transient stack-backed runtime -> ctor + set + initDevice -> run -> dtor_d2.
 *   - runtime_obj_va != 0 && (flags & Z8_XM6_REID_FLAG_INIT_RT):
 *       in-place init at runtime_obj_va -> ctor + set + initDevice -> run -> KEEP (no dtor_d2).
 *   - runtime_obj_va != 0 && !(flags & Z8_XM6_REID_FLAG_INIT_RT):
 *       reuse caller's already-initialized runtime directly -> run -> KEEP (no dtor_d2).
 */
static uint32_t xm6_run_neupro_task(
    const Z8Xm6ReidReq     *req,
    Z8Xm6ReidResp          *resp,
    volatile Z8Xm6ReidResp *live_out
) {
    xm6_trace(live_out, resp, XM6_TRACE_NP_ENTER);
    if (req->registry_dsp_va == 0u ||
        req->in_tensor_dsp_va == 0u ||
        req->out_tensor_dsp_va == 0u) {
        resp->status = Z8_XM6_REID_ERR_BAD_PARAM;
        return Z8_XM6_REID_ERR_BAD_PARAM;
    }

    const volatile uint32_t *reg_hdr = (const volatile uint32_t *)(uintptr_t)req->registry_dsp_va;
    uint32_t reg_magic = reg_hdr[0x3Cu / 4u];
    uint32_t reg_rev   = reg_hdr[0x2Cu / 4u];
    resp->reg_magic_seen = reg_magic;
    resp->reg_hw_rev     = reg_rev;
    if (reg_magic != Z8_XM6_NEUPRO_REG_MAGIC) {
        resp->status = Z8_XM6_REID_ERR_BAD_MAGIC;
        return Z8_XM6_REID_ERR_BAD_MAGIC;
    }

    NeuProCnnhaObjBuf local_rt;
    void *rt = (void *)(uintptr_t)req->runtime_obj_va;
    int own_rt  = 0;
    int init_rt = 0;

    if (rt == (void *)0) {
        rt      = &local_rt;
        own_rt  = 1;
        init_rt = 1;
    } else if ((req->flags & Z8_XM6_REID_FLAG_INIT_RT) != 0u) {
        own_rt  = 0;
        init_rt = 1;
    }

    if (init_rt) {
        /* P0-4 #3: NEVER unconditionally call initDevice(NULL) (writes 0x100 to CPM 0x108000,
         * hard-resetting NeuPro-S and breaking stock CDNN!). Require explicit opt-in FLAG_INIT_DEV
         * when constructing a new CNNHARuntime (only used during verified-idle People-mode probe). */
        if ((req->flags & Z8_XM6_REID_FLAG_INIT_DEV) == 0u) {
            resp->status = Z8_XM6_REID_ERR_NEUPRO_INIT_DEV;
            return Z8_XM6_REID_ERR_NEUPRO_INIT_DEV;
        }
        xm6_trace(live_out, resp, XM6_TRACE_NP_MMIO_REGIONS);
        xm6_ensure_neupro_mmio_regions();
        xm6_zero_u32((uint32_t *)rt, (uint32_t)(sizeof(NeuProCnnhaObjBuf) / 4u));
        xm6_trace(live_out, resp, XM6_TRACE_NP_CTOR);
        _ZN6NeuPro12CNNHARuntimeC1Ev(rt);
    }

    const NeuProCnnhaVtable *vt = *(const NeuProCnnhaVtable *const *)rt;
    if (vt == (const NeuProCnnhaVtable *)0 ||
        ((req->flags & Z8_XM6_REID_FLAG_CHECK_VTABLE) != 0u &&
         (uintptr_t)vt != (uintptr_t)Z8_ELF2_CNNHARUNTIME_VTABLE_VA)) {
        if (init_rt && vt && vt->dtor_d2) {
            vt->dtor_d2(rt);
        }
        if (!own_rt && init_rt) {
            *(volatile uint32_t *)rt = 0u;
        }
        resp->status = Z8_XM6_REID_ERR_VTABLE_MISMATCH;
        return Z8_XM6_REID_ERR_VTABLE_MISMATCH;
    }

    uint32_t rc = 0u;

    if (init_rt) {
        xm6_trace(live_out, resp, XM6_TRACE_NP_SET);
        vt->set(rt, Z8_ELF2_NEUPRO_CPM_BASE, Z8_ELF2_NEUPRO_AXI_BASE, Z8_ELF2_NEUPRO_AXI_BASE);
        if ((req->flags & Z8_XM6_REID_FLAG_INIT_DEV) != 0u) {
            xm6_trace(live_out, resp, XM6_TRACE_NP_INIT_DEV);
            rc = vt->initDevice(rt, (const void *)0);
            if (rc != 0u) {
                resp->neupro_rc = rc;
                resp->status    = Z8_XM6_REID_ERR_NEUPRO_INIT_DEV;
                vt->dtor_d2(rt);
                if (!own_rt) {
                    *(volatile uint32_t *)rt = 0u;
                }
                return resp->status;
            }
        }
    }

    /* Step 2: initRegistry (idempotent when reg+0x38 == reg_base) */
    xm6_trace(live_out, resp, XM6_TRACE_NP_INIT_REG);
    if ((req->flags & Z8_XM6_REID_FLAG_SKIP_INIT_REG) == 0u) {
        rc = vt->initRegistry(rt, (void *)(uintptr_t)req->registry_dsp_va);
        if (rc != 0u) {
            resp->neupro_rc = rc;
            resp->status    = Z8_XM6_REID_ERR_NEUPRO_INIT_REG;
            if (own_rt) vt->dtor_d2(rt);
            return resp->status;
        }
    } else {
        rc = vt->setRegistry(rt, (void *)(uintptr_t)req->registry_dsp_va, (void *)0, 0u);
        if (rc != 0u) {
            resp->neupro_rc = rc;
            resp->status    = Z8_XM6_REID_ERR_NEUPRO_INIT_REG;
            if (own_rt) vt->dtor_d2(rt);
            return resp->status;
        }
    }
    resp->step_stage = 2u;

    uint32_t n_tasks = 0u;
    xm6_trace(live_out, resp, XM6_TRACE_NP_GET_NTASKS);
    (void)vt->getNoOfTasks(rt, &n_tasks);
    resp->neupro_n_tasks = n_tasks;
    if (n_tasks == 0u) {
        n_tasks = 1u;
    }
    if (req->task_id >= n_tasks) {
        resp->status = Z8_XM6_REID_ERR_BAD_PARAM;
        if (own_rt) vt->dtor_d2(rt);
        return resp->status;
    }

    const uint8_t *in_ptr  = (const uint8_t *)(uintptr_t)req->in_tensor_dsp_va;
    uint8_t       *out_ptr = (uint8_t *)(uintptr_t)req->out_tensor_dsp_va;
    int use_auto_stride    = ((req->flags & Z8_XM6_REID_FLAG_AUTO_STRIDE) != 0u) ||
                             (req->in_w == 0u || req->in_h == 0u ||
                              req->out_w == 0u || req->out_h == 0u);

    /* Step 3: updateTaskBuffers (single-task OR multi-task hardware chain T0 + T_{n-1}) */
    uint32_t tasks_to_report = 1u;
    if (n_tasks > 1u && req->task_id == 0u) {
        uint32_t t0_iw = 0u, t0_ich = 0u, t0_ow = 0u, t0_och = 0u;
        uint32_t tn_iw = 0u, tn_ich = 0u, tn_ow = 0u, tn_och = 0u;
        xm6_read_task_strides(req->registry_dsp_va, 0u, &t0_iw, &t0_ich, &t0_ow, &t0_och);
        xm6_read_task_strides(req->registry_dsp_va, n_tasks - 1u, &tn_iw, &tn_ich, &tn_ow, &tn_och);
        if (t0_iw == 0u || t0_ich == 0u) {
            t0_iw  = (uint32_t)req->in_w;
            t0_ich = (uint32_t)req->in_h;
            t0_ow  = (uint32_t)req->out_w;
            t0_och = (uint32_t)req->out_h;
        }
        if (tn_ow == 0u || tn_och == 0u) {
            tn_iw  = (uint32_t)req->in_w;
            tn_ich = (uint32_t)req->in_h;
            tn_ow  = (uint32_t)req->out_w;
            tn_och = (uint32_t)req->out_h;
        }

        xm6_trace(live_out, resp, XM6_TRACE_NP_UPD_BUF_0);
        rc = vt->updateTaskBuffers(rt, 0u, in_ptr, t0_iw, t0_ich, out_ptr, t0_ow, t0_och);
        if (rc != 0u) {
            resp->neupro_rc = rc;
            resp->status    = Z8_XM6_REID_ERR_NEUPRO_UPDATE_BUF;
            if (own_rt) vt->dtor_d2(rt);
            return resp->status;
        }
        xm6_trace(live_out, resp, XM6_TRACE_NP_UPD_BUF_LAST);
        rc = vt->updateTaskBuffers(rt, n_tasks - 1u, in_ptr, tn_iw, tn_ich, out_ptr, tn_ow, tn_och);
        if (rc != 0u) {
            resp->neupro_rc = rc;
            resp->status    = Z8_XM6_REID_ERR_NEUPRO_UPDATE_BUF;
            if (own_rt) vt->dtor_d2(rt);
            return resp->status;
        }
        tasks_to_report = n_tasks;
    } else {
        uint32_t iw = (uint32_t)req->in_w;
        uint32_t ih = (uint32_t)req->in_h;
        uint32_t ow = (uint32_t)req->out_w;
        uint32_t oh = (uint32_t)req->out_h;
        if (use_auto_stride) {
            xm6_read_task_strides(req->registry_dsp_va, req->task_id, &iw, &ih, &ow, &oh);
        }
        if (iw == 0u || ih == 0u || ow == 0u || oh == 0u) {
            resp->status = Z8_XM6_REID_ERR_BAD_PARAM;
            if (own_rt) vt->dtor_d2(rt);
            return resp->status;
        }
        xm6_trace(live_out, resp, XM6_TRACE_NP_UPD_BUF_0);
        rc = vt->updateTaskBuffers(rt, req->task_id, in_ptr, iw, ih, out_ptr, ow, oh);
        if (rc != 0u) {
            resp->neupro_rc = rc;
            resp->status    = Z8_XM6_REID_ERR_NEUPRO_UPDATE_BUF;
            if (own_rt) vt->dtor_d2(rt);
            return resp->status;
        }
    }
    resp->step_stage = 3u;

    /* Step 4: executeTask (pushes 64B root_dma to AXI 0x10040000 & kicks CPM 0x108000) */
    xm6_trace(live_out, resp, XM6_TRACE_NP_EXEC_TASK);
    rc = vt->executeTask(rt, req->task_id);
    if (rc != 0u) {
        resp->neupro_rc = rc;
        resp->status    = Z8_XM6_REID_ERR_NEUPRO_EXEC;
        if (own_rt) vt->dtor_d2(rt);
        return resp->status;
    }
    resp->step_stage = 4u;

    /* Step 5: waitTask (polls CPM 0x108004 bit0 & strobes 0x108168 completion ack) */
    xm6_trace(live_out, resp, XM6_TRACE_NP_WAIT_TASK);
    rc = vt->waitTask(rt);
    if (rc != 0u) {
        resp->neupro_rc = rc;
        resp->status    = Z8_XM6_REID_ERR_NEUPRO_WAIT;
        if (own_rt) vt->dtor_d2(rt);
        return resp->status;
    }
    xm6_trace(live_out, resp, XM6_TRACE_NP_DONE);
    resp->step_stage     = 5u;
    resp->tasks_executed = tasks_to_report;
    resp->neupro_rc      = 0u;
    resp->status         = Z8_XM6_REID_STATUS_OK;

    if (own_rt) {
        vt->dtor_d2(rt);
    }
    return Z8_XM6_REID_STATUS_OK;
}

/* ============================================================================
 * 4. Exported XM6 Core 2 Slot 35 Entry Point (VMA 0x42124500)
 *    Prototype: uint32_t slot_fn(void *in_param [r0], void *out_param [r1])
 * ============================================================================ */

__attribute__((section(".text.z8c2reid.entry"), used))
uint32_t z8_xm6_slot33_reid_entry(void *in_param, void *out_param) {
    if (in_param == (void *)0 || out_param == (void *)0) {
        return Z8_XM6_REID_ERR_BAD_PARAM;
    }

    /* 64B-aligned IDM stack copies read/written via direct volatile CPU word I/O */
    Z8Xm6ReidReq  req_local  __attribute__((aligned(64)));
    Z8Xm6ReidResp resp_local __attribute__((aligned(64)));
    volatile Z8Xm6ReidResp *live_out = (volatile Z8Xm6ReidResp *)out_param;

    xm6_zero_u32((uint32_t *)&resp_local, (uint32_t)(sizeof(resp_local) / 4u));
    xm6_copy_u32_volatile(&req_local, in_param, (uint32_t)(sizeof(req_local) / 4u));

    resp_local.magic             = Z8_XM6_REID_RESP_MAGIC;
    resp_local.version           = Z8_XM6_REID_ABI_VERSION;
    resp_local.opcode            = req_local.opcode;
    resp_local.seq               = req_local.seq;
    resp_local.nonce_echo        = req_local.nonce ^ Z8_XM6_REID_PING_XOR;
    resp_local.vtable_entry0     = *(const volatile uint32_t *)(uintptr_t)Z8_ELF2_CNNHARUNTIME_VTABLE_VA;
    resp_local.out_tensor_dsp_va = req_local.out_tensor_dsp_va;
    resp_local.dma_tokens        = XM6_R7_DIRECT_IO_TAG;
    resp_local.step_stage        = 1u; /* Direct volatile read completed */

    uint32_t ret_status = Z8_XM6_REID_STATUS_OK;

    if (req_local.magic != Z8_XM6_REID_REQ_MAGIC ||
        req_local.version != Z8_XM6_REID_ABI_VERSION) {
        ret_status = Z8_XM6_REID_ERR_BAD_MAGIC;
        resp_local.status = ret_status;
    } else if (req_local.opcode == (uint16_t)Z8_XM6_REID_OP_PING) {
        /* Zero-risk Core 2 liveness & latency echo (touches NO NeuPro-S or DMA registers) */
        resp_local.status      = Z8_XM6_REID_STATUS_OK;
        resp_local.reserved[0] = XM6_TRACE_PING_DONE;
        ret_status             = Z8_XM6_REID_STATUS_OK;
    } else if (req_local.opcode == (uint16_t)Z8_XM6_REID_OP_RUN_NEUPRO_TASK) {
        ret_status = xm6_run_neupro_task(&req_local, &resp_local, live_out);
    } else if (req_local.opcode == (uint16_t)Z8_XM6_REID_OP_RUN_FACENET_SIMD) {
        /* Phase 2 SIMD backend hook: ELF#2 512-bit vector CNN operators */
        ret_status = Z8_XM6_REID_ERR_UNIMPLEMENTED;
        resp_local.status = ret_status;
    } else {
        ret_status = Z8_XM6_REID_ERR_BAD_PARAM;
        resp_local.status = ret_status;
    }

    xm6_copy_u32_volatile(out_param, &resp_local, (uint32_t)(sizeof(resp_local) / 4u));
    /* AXI read-back barrier guarantees all 64 B land in DRAM before IPCU_SendReply */
    volatile uint32_t axi_flush_sink = ((const volatile uint32_t *)out_param)[0];
    (void)axi_flush_sink;

    return ret_status;
}
