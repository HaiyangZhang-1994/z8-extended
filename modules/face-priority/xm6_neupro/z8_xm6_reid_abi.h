/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11) ARM64 EL1 <-> CEVA-XM6 Core 2 (ELF#2) Slot 33
 * Face Re-ID & NeuPro-S CNNHA Hardware Offload Shared Descriptor ABI.
 *
 * Verified against:
 *   - Official z8-c311-main.bin DspFramework (0x40C909A8, 0x40C91F50..0x40C92170)
 *   - Official z8_xm6_elf2.elf (SHA-256 c7787ceda602a291dea500b778aefa682a20a7c6345363d33a3b24fa3bfd041f)
 *   - NeuPro::CNNHARuntime vtable @ 0x4221C918 & g_NikonDspFrameworkFunctionTable @ 0x4221C808
 *   - Unused 1.5 MiB QData slot in 16 MiB DSP Pool: DSP_POOL_BASE + 0x00AF0000 .. + 0x00C70000
 *
 * Shared header compiles cleanly on BOTH:
 *   - ARM64 bare-metal EL1: clang --target=aarch64-none-elf -mcpu=cortex-a53 -mgeneral-regs-only
 *   - CEVA-XM6 DSP:         CEVA-ToolBox V18.0.3 clang.exe --target=cevaxm6-unknown-unknown-elf
 */
#ifndef Z8_XM6_REID_ABI_H
#define Z8_XM6_REID_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Verified EXPEED 7 XM6 Core 2 (ELF#2) & NeuPro-S Platform Constants
 * ============================================================================ */

#define Z8_XM6_CORE2_ID                    2u
/*
 * CRITICAL REAL-SILICON SAFETY INVARIANT (verified from main.main 0x40C912CC / 0x40C91684):
 *   ARM64 DspFramework 0x40C912CC(slot_id) returns 1 for slot_id <= 0x22 (including
 *   slots 33 [0x21] and 34 [0x22]!), routing them through 0x4167C748[33] -> 0x40C91758
 *   which dereferences in_param & out_param as ARM64 tagDSPImageParam* pointers and
 *   would Data-Abort EL1 on raw 32-bit DSP VAs!
 *   Slots 35..63 (0x23..0x3F) return 0 from 0x40C912CC (raw 32-bit pass-through, exact
 *   same safe path as Core 0 Slots 39..41), and Core 2 NikonTask_NonOsWorker
 *   (pmss_dispatch.s:3149) natively dispatches all slots <= 0x3F via 0x4221C808[slot].
 *   Therefore Core 2 custom Re-ID / NeuPro-S probe uses Slot 35 (0x23)!
 */
#define Z8_XM6_CORE2_SLOT_REID             35u /* First raw-passthrough free slot (35..63) */

/* Core 2 IOMMU window range (verified from 0x40C916D4 + 0x4167C860: 0x48..0x4D) */
#define Z8_XM6_CORE2_IOMMU_WIN_FIRST       0x48u
#define Z8_XM6_CORE2_IOMMU_WIN_LAST        0x4Du
#define Z8_XM6_LOADER_IOMMU_WIN            0x60u

/* Core 2 idle mailbox sentinel words @ 0x0A02E80200[0..3] (matches Core 0) */
#define Z8_XM6_C2_MAILBOX_IDLE_W0          0xDEADBEEFu
#define Z8_XM6_C2_MAILBOX_IDLE_W1          0x10000000u
#define Z8_XM6_C2_MAILBOX_IDLE_W2          0xDEADBEEFu
#define Z8_XM6_C2_MAILBOX_IDLE_W3          0x10000000u

/* ARM64 EL1 fixed DRAM observability addresses (verified read-only via z8_nf_probe.py) */
#define Z8_XM6_DSP_POOL_BASE_PTR_VA        0x0A02E803E0ULL /* uint64_t: 16 MiB DSP Pool base    */
#define Z8_XM6_CORE2_FW_LOADED_VA          0x0A02E803EAULL /* uint8_t:  fw_loaded[2] == 1       */
#define Z8_XM6_QDATA_SLOT3_LOADED_VA       0x0A02E803EBULL /* uint8_t:  unused slot3 (+0xAF0000)*/
#define Z8_XM6_LOADER_FAULT_VA             0x0A02E803EEULL /* uint8_t:  0 == clean              */
#define Z8_XM6_CORE2_CTRL_STATE_VA         0x0A02E7FA64ULL /* uint32_t: 2 == RUNNING            */
#define Z8_XM6_CORE2_MAILBOX_VA            0x0A02E80200ULL /* uint32_t[4]: idle DEADBEEF/10000000*/

/* 16 MiB DSP Pool offsets (0x40C91F50..0x40C92170) */
#define Z8_XM6_CORE2_ELF_POOL_OFFSET       0x004A0000u     /* ELF#2 PMSS/IDM                    */
#define Z8_XM6_CORE2_UNUSED_QDATA_OFFSET   0x00AF0000u     /* 1.5 MiB FREE (+0xAF0000..+0xC70000)*/
#define Z8_XM6_CORE2_UNUSED_QDATA_BYTES    0x00180000u     /* 1,572,864 B                       */

/* Verified ARM64 EL1 DspFramework & cache ROM addresses (z8-c311-main.bin) */
#define Z8_XM6_FN_SUBMIT_ASYNC_VA          0x40C909A8ULL   /* DspFramework_SubmitAsync(req*)    */
#define Z8_XM6_FN_CANCEL_ASYNC_VA          0x40C90BECULL   /* DspFramework_CancelAsync(req*)    */
#define Z8_XM6_FN_IOMMU_WIN_BASE_VA        0x40CB6D50ULL   /* IOMMU_GetArmBase(win) -> u64      */
#define Z8_XM6_FN_IOMMU_WIN_SIZE_VA        0x40CB6D0CULL   /* IOMMU_GetWindowSize(win) -> u32   */
#define Z8_XM6_FN_IOMMU_ARM2DSP_VA         0x40CB6B50ULL   /* IOMMU_ArmToDsp32(win, va, &dsp)   */
#define Z8_XM6_FN_DCACHE_CIVAC_VA          0x40D2B9C8ULL   /* DCache_CleanInvalidate(p, bytes)  */

/* Verified ELF#2 (XM6 Core 2) internal addresses */
#define Z8_ELF2_SLOT_TABLE_VA              0x4221C808u     /* 64-entry slot table (35..63 raw)  */
#define Z8_ELF2_CUSTOM_TEXT_VMA            0x42124500u     /* PHDR[11] .text.z8c2reid entry VMA */
#define Z8_ELF2_MSS_SET_DATA_MEM_REGION_VA 0x41CF04C0u     /* mss_set_data_memory_region        */
#define Z8_ELF2_CNNHARUNTIME_VTABLE_VA     0x4221C918u     /* 33-entry NeuPro::CNNHARuntime vt  */
#define Z8_ELF2_CNNHARUNTIME_CTOR_VA       0x41D1C1E0u     /* NeuPro::CNNHARuntime::CNNHARuntime*/
#define Z8_ELF2_NEUPRO_CPM_BASE            0x00108000u     /* NeuPro-S CPM IO control base      */
#define Z8_ELF2_NEUPRO_AXI_BASE            0x10000000u     /* NeuPro-S AXI MMIO (+0x40000 FIFO) */
#define Z8_ELF2_NIKONDMA_CREATE1D_VA       0x00001E60u     /* NikonDMA::CreateDescriptor1D      */
#define Z8_ELF2_NIKONDMA_DISPATCH_NS_VA    0x00001F20u     /* NikonDMA::DispatchRequestNoSync   */
#define Z8_ELF2_NIKONDMA_DISPATCH_VA       0x00002320u     /* NikonDMA::DispatchRequest         */
#define Z8_ELF2_NIKONDMA_WAIT_VA           0x00002480u     /* NikonDMA::WaitRequest             */
#define Z8_ELF2_DMA_READ_QUEUE_VA          0x00004440u     /* IDM read queue (ch 0, E2I)        */
#define Z8_ELF2_DMA_WRITE_QUEUE_VA         0x42170000u     /* FW_EXT_WORKBUF+0 (ch 1, reserve 64B)*/

/* ============================================================================
 * 2. Shared Request / Response Wire Structures (Exact 64 B Cache-Line Aligned)
 * ============================================================================ */

#define Z8_XM6_REID_REQ_MAGIC              0x50463258u     /* 'X2FP'                            */
#define Z8_XM6_REID_RESP_MAGIC             0x52463258u     /* 'X2FR'                            */
#define Z8_XM6_REID_ABI_VERSION            1u
#define Z8_XM6_NEUPRO_REG_MAGIC            0x5AA5A55Au     /* NeuPro-S hardware registry magic  */

typedef enum z8_xm6_reid_opcode {
    Z8_XM6_REID_OP_PING             = 0u, /* Zero-risk Core 2 liveness & latency echo        */
    Z8_XM6_REID_OP_RUN_NEUPRO_TASK  = 1u, /* Run cloned 0x5AA5A55A task in +0xAF0000         */
    Z8_XM6_REID_OP_RUN_FACENET_SIMD = 2u  /* Run 512-bit XM6 SIMD FaceNet inference          */
} z8_xm6_reid_opcode_t;

/* Request flags */
#define Z8_XM6_REID_FLAG_CHECK_VTABLE      (1u << 0) /* Verify vtable == 0x4221C918          */
#define Z8_XM6_REID_FLAG_SKIP_INIT_REG     (1u << 1) /* Registry already relocated by caller */
#define Z8_XM6_REID_FLAG_READ_CPM_CAPS     (1u << 2) /* Reserved diagnostic flag             */
#define Z8_XM6_REID_FLAG_INIT_RT           (1u << 3) /* Construct+set at runtime_obj_va & persist */
#define Z8_XM6_REID_FLAG_AUTO_STRIDE       (1u << 4) /* Read native td[8..10] strides from task_desc */
#define Z8_XM6_REID_FLAG_INIT_DEV          (1u << 5) /* EXPLICIT OPT-IN: configure MSS MMIO & call initDevice(NULL) (writes 0x100 to CPM 0x108000!) */

/* Slot 33 return & response status codes (matches EXPEED 7 DspFramework conventions) */
#define Z8_XM6_REID_STATUS_OK              0x00000000u
#define Z8_XM6_REID_ERR_ABORT              0x10000000u
#define Z8_XM6_REID_ERR_BAD_PARAM          0x10000001u
#define Z8_XM6_REID_ERR_BAD_MAGIC          0x10000002u
#define Z8_XM6_REID_ERR_UNIMPLEMENTED      0x10000003u
#define Z8_XM6_REID_ERR_VTABLE_MISMATCH    0x10000004u
#define Z8_XM6_REID_ERR_NEUPRO_INIT_DEV    0x10000010u
#define Z8_XM6_REID_ERR_NEUPRO_INIT_REG    0x10000011u
#define Z8_XM6_REID_ERR_NEUPRO_UPDATE_BUF  0x10000012u
#define Z8_XM6_REID_ERR_NEUPRO_EXEC        0x10000013u
#define Z8_XM6_REID_ERR_NEUPRO_WAIT        0x10000014u

/*
 * ARM64 -> XM6 Core 2 Slot 33 request descriptor (exact 64 B, 64B cache-line aligned).
 * All pointer fields are 32-bit XM6 DSP virtual addresses (IOMMU-mapped into Core 2).
 */
typedef struct z8_xm6_reid_req {
    uint32_t magic;              /* +0x00: Z8_XM6_REID_REQ_MAGIC ('X2FP')                  */
    uint16_t version;            /* +0x04: Z8_XM6_REID_ABI_VERSION (1)                     */
    uint16_t opcode;             /* +0x06: z8_xm6_reid_opcode_t (0=PING, 1=NEUPRO, 2=SIMD) */
    uint32_t seq;                /* +0x08: Monotonic sequence number echoed in resp        */
    uint32_t nonce;              /* +0x0C: Caller nonce echoed in resp (liveness proof)    */
    uint32_t flags;              /* +0x10: Z8_XM6_REID_FLAG_*                              */
    uint32_t task_id;            /* +0x14: NeuPro-S task index (0..n_tasks-1)              */
    uint32_t registry_dsp_va;    /* +0x18: 0x5AA5A55A Registry base in +0xAF0000 slot      */
    uint32_t runtime_obj_va;     /* +0x1C: Optional existing CNNHARuntime* (0 = stack tmp) */
    uint32_t in_tensor_dsp_va;   /* +0x20: Input tensor (64B-aligned DSP VA)               */
    uint32_t out_tensor_dsp_va;  /* +0x24: Output tensor / 64-D embedding (64B-aligned)    */
    uint16_t in_w;               /* +0x28: Input width  (e.g. 24 for R0.T7, 64 for SIMD)   */
    uint16_t in_h;               /* +0x2A: Input height (e.g. 16 for R0.T7, 64 for SIMD)   */
    uint16_t out_w;              /* +0x2C: Output width (e.g. 24 for R0.T7)                */
    uint16_t out_h;              /* +0x2E: Output height(e.g. 16 for R0.T7)                */
    uint32_t model_dsp_va;       /* +0x30: Optional Z8FaceNet-INT8-64 weights (OP_SIMD)    */
    uint32_t work_dsp_va;        /* +0x34: Optional scratch workspace (64B-aligned DSP VA) */
    uint32_t work_bytes;         /* +0x38: Scratch workspace size in bytes                 */
    uint32_t reserved;           /* +0x3C: Must be 0                                       */
} Z8Xm6ReidReq;

_Static_assert(sizeof(Z8Xm6ReidReq) == 64u, "Z8Xm6ReidReq must be exact 64 B cache line");
_Static_assert(offsetof(Z8Xm6ReidReq, registry_dsp_va) == 0x18u, "req.registry_dsp_va");
_Static_assert(offsetof(Z8Xm6ReidReq, in_tensor_dsp_va) == 0x20u, "req.in_tensor_dsp_va");
_Static_assert(offsetof(Z8Xm6ReidReq, out_tensor_dsp_va) == 0x24u, "req.out_tensor_dsp_va");

/*
 * XM6 Core 2 Slot 33 -> ARM64 response descriptor (exact 64 B, 64B cache-line aligned).
 * Written back from XM6 IDM to DRAM via NikonDMA channel 1 (I2E) before returning.
 */
typedef struct z8_xm6_reid_resp {
    uint32_t magic;              /* +0x00: Z8_XM6_REID_RESP_MAGIC ('X2FR')                 */
    uint16_t version;            /* +0x04: Z8_XM6_REID_ABI_VERSION (1)                     */
    uint16_t opcode;             /* +0x06: Echoed request opcode                           */
    uint32_t seq;                /* +0x08: Echoed request seq                              */
    uint32_t nonce_echo;         /* +0x0C: Echoed (req.nonce ^ 0xA55A5AA5)                 */
    uint32_t status;             /* +0x10: Z8_XM6_REID_STATUS_OK or Z8_XM6_REID_ERR_*      */
    uint32_t neupro_rc;          /* +0x14: Raw return code from CNNHARuntime method        */
    uint32_t vtable_entry0;      /* +0x18: Sampled *(uint32_t*)0x4221C918 (expect 41D1AEC0)*/
    uint32_t neupro_n_tasks;     /* +0x1C: Reported task count from registry / runtime     */
    uint32_t reg_magic_seen;     /* +0x20: Sampled *(uint32_t*)(reg+0x3C) (0x5AA5A55A)     */
    uint32_t reg_hw_rev;         /* +0x24: Sampled *(uint32_t*)(reg+0x2C) (0x3001)         */
    uint32_t tasks_executed;     /* +0x28: Number of NeuPro-S tasks executed in this call  */
    uint32_t step_stage;         /* +0x2C: Last completed step (1=DMA,2=Init,3=Upd,4=Ex,5=W)*/
    uint32_t out_tensor_dsp_va;  /* +0x30: Echoed output DSP VA                            */
    uint32_t dma_tokens;         /* +0x34: Packed (write_tok << 16) | (read_tok & 0xFFFF)  */
    uint32_t reserved[2];        /* +0x38..+0x3F: 0                                        */
} Z8Xm6ReidResp;

_Static_assert(sizeof(Z8Xm6ReidResp) == 64u, "Z8Xm6ReidResp must be exact 64 B cache line");
_Static_assert(offsetof(Z8Xm6ReidResp, status) == 0x10u, "resp.status");
_Static_assert(offsetof(Z8Xm6ReidResp, step_stage) == 0x2Cu, "resp.step_stage");

#define Z8_XM6_REID_PING_XOR               0xA55A5AA5u

/* ============================================================================
 * 3. ARM64 EL1 DspFramework_SubmitAsync (0x40C909A8) & Cache Coherency Helpers
 * ============================================================================ */

#if defined(__aarch64__) || defined(Z8_XM6_C2_HOST_TEST)

/* Exact 64B wire struct for DspFramework_SubmitAsync (0x40C909A8), matching Z8Xm6DspReq */
typedef struct z8_xm6_c2_dsp_req {
    uint32_t core_id;       /* +0x00: Z8_XM6_CORE2_ID (2)                             */
    uint32_t reserved_04;   /* +0x04: 0                                               */
    uint32_t slot_id;       /* +0x08: Z8_XM6_CORE2_SLOT_REID (33)                     */
    uint32_t reserved_0c;   /* +0x0C: 0                                               */
    uint64_t in_param;      /* +0x10: Zero-extended 32-bit DSP VA of Z8Xm6ReidReq     */
    uint64_t out_param;     /* +0x18: Zero-extended 32-bit DSP VA of Z8Xm6ReidResp    */
    uint32_t channel;       /* +0x20: 0 = normal priority queue                       */
    uint32_t reserved_24;   /* +0x24: 0                                               */
    void   (*callback)(uint32_t code, void *req); /* +0x28: MUST be non-NULL          */
    uint32_t dsp_status;    /* +0x30: init 0xDEADBEEF; 0 = OK after completion        */
    uint32_t reserved_34;   /* +0x34: 0                                               */
    uint64_t reserved_38;   /* +0x38: 0 (pad to 64 B)                                 */
} Z8Xm6Core2DspReq;

_Static_assert(sizeof(Z8Xm6Core2DspReq) == 0x40u, "Z8Xm6Core2DspReq must be 64 B");
_Static_assert(offsetof(Z8Xm6Core2DspReq, callback) == 0x28u, "dsp_req.callback");
_Static_assert(offsetof(Z8Xm6Core2DspReq, dsp_status) == 0x30u, "dsp_req.dsp_status");

#endif /* __aarch64__ || Z8_XM6_C2_HOST_TEST */

#if defined(__aarch64__) && !defined(Z8_XM6_C2_HOST_TEST)

/*
 * Cache coherency rules for ARM64 EL1 <-> XM6 Core 2 DMA buffers:
 *   1. Before SubmitAsync:
 *        - Clean (`dc cvac`) Z8Xm6ReidReq + any input tensor/registry written by ARM64.
 *        - Clean+Invalidate (`dc civac`) Z8Xm6ReidResp + output tensor so no dirty ARM
 *          cache line can evict over XM6 DMA writes while Core 2 is running.
 *   2. After completion callback fires:
 *        - Invalidate (`dc ivac`) Z8Xm6ReidResp + output tensor before reading on ARM64.
 *   All buffers MUST be 64B-aligned and multiples of 64 B!
 */
static inline void z8_xm6_c2_dcache_clean(const void *buf, uint32_t bytes) {
    uintptr_t p   = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void z8_xm6_c2_dcache_inval(void *buf, uint32_t bytes) {
    uintptr_t p   = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc ivac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void z8_xm6_c2_dcache_clean_inval(void *buf, uint32_t bytes) {
    uintptr_t p   = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

#ifndef Z8_FACEPRIO_HOST_TEST
/* Read-only liveness & idle-mailbox check on XM6 Core 2 before submitting Slot 33. */
static inline int z8_xm6_c2_is_ready(void) {
    uint8_t fault = *(const volatile uint8_t *)(uintptr_t)Z8_XM6_LOADER_FAULT_VA;
    uint8_t fw2   = *(const volatile uint8_t *)(uintptr_t)Z8_XM6_CORE2_FW_LOADED_VA;
    uint32_t st   = *(const volatile uint32_t *)(uintptr_t)Z8_XM6_CORE2_CTRL_STATE_VA;
    if (fault != 0u || fw2 != 1u || st != 2u) {
        return 0;
    }
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)Z8_XM6_CORE2_MAILBOX_VA;
    return (mb[0] == Z8_XM6_C2_MAILBOX_IDLE_W0 &&
            mb[1] == Z8_XM6_C2_MAILBOX_IDLE_W1 &&
            mb[2] == Z8_XM6_C2_MAILBOX_IDLE_W2 &&
            mb[3] == Z8_XM6_C2_MAILBOX_IDLE_W3) ? 1 : 0;
}

/*
 * Prototype ARM64 submission wrapper for DspFramework_SubmitAsync (0x40C909A8).
 * Caller MUST ensure reid_req / reid_resp / tensor buffers are 64B-aligned and
 * mapped into Core 2's 32-bit DSP address space, and cb != NULL.
 */
static inline int z8_xm6_c2_submit_slot33_async(
    Z8Xm6Core2DspReq   *dsp_req,
    const Z8Xm6ReidReq *reid_req,
    uint32_t            req_dsp_va,
    Z8Xm6ReidResp      *reid_resp,
    uint32_t            resp_dsp_va,
    void              (*cb)(uint32_t code, void *req)
) {
    typedef void (*submit_async_fn_t)(Z8Xm6Core2DspReq *req);
    if (!dsp_req || !reid_req || !reid_resp || !cb ||
        req_dsp_va == 0u || resp_dsp_va == 0u ||
        ((uintptr_t)reid_req & 63u) != 0u || ((uintptr_t)reid_resp & 63u) != 0u) {
        return -1;
    }

    z8_xm6_c2_dcache_clean(reid_req, (uint32_t)sizeof(*reid_req));
    z8_xm6_c2_dcache_clean_inval(reid_resp, (uint32_t)sizeof(*reid_resp));

    dsp_req->core_id     = Z8_XM6_CORE2_ID;
    dsp_req->reserved_04 = 0u;
    dsp_req->slot_id     = Z8_XM6_CORE2_SLOT_REID;
    dsp_req->reserved_0c = 0u;
    dsp_req->in_param    = (uint64_t)req_dsp_va;
    dsp_req->out_param   = (uint64_t)resp_dsp_va;
    dsp_req->channel     = 0u;
    dsp_req->reserved_24 = 0u;
    dsp_req->callback    = cb;
    dsp_req->dsp_status  = 0xDEADBEEFu;
    dsp_req->reserved_34 = 0u;
    dsp_req->reserved_38 = 0u;

    ((submit_async_fn_t)(uintptr_t)Z8_XM6_FN_SUBMIT_ASYNC_VA)(dsp_req);
    return 0;
}

static inline void z8_xm6_c2_finish_resp(Z8Xm6ReidResp *reid_resp) {
    if (reid_resp) {
        z8_xm6_c2_dcache_inval(reid_resp, (uint32_t)sizeof(*reid_resp));
    }
}
#endif /* !Z8_FACEPRIO_HOST_TEST */

#endif /* __aarch64__ */

#ifdef __cplusplus
}
#endif

#endif /* Z8_XM6_REID_ABI_H */
