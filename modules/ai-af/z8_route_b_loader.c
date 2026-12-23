/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1)
 * Route B Pre-Slot-29 QData Boot Hot-Loader (0x40FE86D0 -> z8_route_b_pre_slot29_hook).
 *
 * Bare-metal build flags (strict scalar EL1 contract):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard Pure-EL1 invariants:
 *   - 0 writable .data / .bss in ROM (all telemetry in Z8RouteBState @ 0x0A11725180).
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 ARMv8.2+, 0 LL/SC (ldxr/stxr/ldaxr/stlxr).
 *   - NEVER touches Slot 30 (CCdnnNetwork_Release).
 *   - NEVER reads card directly into Normal-NC DSP Pool; streams strictly via 64B-aligned
 *     cacheable 64 KiB heap bounce buffer with DCache_CleanInvalidate before & after read.
 *   - Chunked <= 0x80000 (512 KiB) FW_CLEAN (0x40D2B8B8) + dsb sy (prevents 0x88000 assert!).
 *   - Zeroes +0xAF0000 staging buffer cleanly after use so FACENP.BIN has a pristine Slot 3.
 */

#include "z8_route_b_loader.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_async_loader.h"

void z8_xm6_c2_on_core2_start(void);          /* z8_xm6_c2_probe.c */
void z8_m1_on_core2_start(void);              /* z8_m1_u384_arm64.c */

/* ============================================================================
 * 1. Scalar Freestanding Helpers (Zero Libc, Zero LL/SC, Strict-Align Safe)
 * ============================================================================ */

static uint32_t rb_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void rb_zero_u64(void *dst, uint32_t n) {
    uint64_t *d64 = (uint64_t *)dst;
    for (uint32_t i = 0u; i < (n >> 3); ++i) {
        d64[i] = 0ULL;
    }
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = n & ~7u; i < n; ++i) {
        d[i] = 0u;
    }
}

static void rb_copy_u64(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        uint64_t *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        for (uint32_t i = 0u; i < (n >> 3); ++i) {
            d64[i] = s64[i];
        }
        for (uint32_t i = n & ~7u; i < n; ++i) {
            d[i] = s[i];
        }
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static void rb_make_path(char out[64], char drv, int in_fenestra, const char *name) {
    static const char k_fen[7] = "FWEXT\\";
    uint32_t at = 0u;
    out[at++] = (drv == 'B' || drv == 'b') ? 'B' : 'A';
    out[at++] = ':';
    out[at++] = '\\';
    if (in_fenestra) {
        for (uint32_t i = 0u; i < 6u; ++i) out[at++] = k_fen[i];
    }
    while (name && *name && at < 63u) {
        out[at++] = *name++;
    }
    out[at] = '\0';
}

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
#define RB_FN(addr, type) ((type)(uintptr_t)(addr))

static void rb_dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static uint64_t rb_bm_now_us(void) {
    uint64_t t = 0u, f = 0u;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(t), "=r"(f) :: "memory");
    if (f == 0u) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}

static int rb_in_uncached_ram(uint64_t addr, uint64_t bytes) {
    return (addr >= Z8_AI_UNCACHED_RAM_START &&
            addr <  Z8_AI_UNCACHED_RAM_END &&
            bytes <= (Z8_AI_UNCACHED_RAM_END - addr)) ? 1 : 0;
}
#else
static void rb_dsb_sy(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

/* ============================================================================
 * 2. Platform Dispatch Wrappers (Zero-Overhead Bare-Metal EL1 vs Host Ops)
 * ============================================================================ */

static int32_t rb_card_open(const z8_route_b_ops_t *ops, const char *path) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->card_open) return ops->card_open(ops->user, path, 0u, 0x20u);
    (void)path;
    return -1;
#else
    (void)ops;
    int32_t fd = RB_FN(Z8_ROM_FN_CARD_OPEN_VA, int32_t (*)(const char *, uint32_t, uint32_t))(path, 0u, 0x20u);
    return (fd < 0 || (uint32_t)fd == 0x7FFF0000u) ? -1 : fd;
#endif
}

static uint32_t rb_card_read(const z8_route_b_ops_t *ops, int32_t fd, void *dst, uint32_t n, uint32_t *got) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->card_read) return ops->card_read(ops->user, fd, dst, n, got);
    (void)fd; (void)dst; (void)n;
    if (got) *got = 0u;
    return 1u;
#else
    (void)ops;
    return RB_FN(Z8_ROM_FN_CARD_READ_VA,
                 uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))(fd, dst, n, got);
#endif
}

static void rb_card_close(const z8_route_b_ops_t *ops, int32_t fd) {
    if (fd < 0) return;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->card_close) (void)ops->card_close(ops->user, fd);
#else
    (void)ops;
    (void)RB_FN(Z8_ROM_FN_CARD_CLOSE_VA, uint32_t (*)(int32_t))(fd);
#endif
}

static void rb_fw_clean_single(const z8_route_b_ops_t *ops, void *addr, uint32_t bytes) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->fw_clean) ops->fw_clean(ops->user, addr, bytes);
#else
    (void)ops;
    RB_FN(Z8_ROM_FN_FW_CLEAN_VA, void (*)(void *, uint32_t))(addr, bytes);
#endif
}

static void rb_cache_maint_chunked(
    const z8_route_b_ops_t *ops,
    volatile Z8RouteBState *rb,
    void                   *addr,
    uint32_t                bytes,
    int                     is_civac
) {
    if (!addr || bytes == 0u) return;
    uintptr_t raw   = (uintptr_t)addr;
    uintptr_t start = raw & ~(uintptr_t)63u;
    uintptr_t end   = (raw + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uintptr_t span  = end - start;
    uint8_t  *cur   = (uint8_t *)start;
    while (span > 0u) {
        uint32_t chunk = (span > Z8_DCACHE_MAX_CHUNK_BYTES) ? Z8_DCACHE_MAX_CHUNK_BYTES : (uint32_t)span;
        if (is_civac) {
#ifdef Z8_AI_HUB_HOST_TEST
            if (ops && ops->dcache_civac) ops->dcache_civac(ops->user, cur, chunk);
#else
            (void)ops;
            (void)RB_FN(Z8_ROM_FN_DCACHE_CIVAC_VA, int (*)(void *, uint32_t))(cur, chunk);
#endif
        } else {
            rb_fw_clean_single(ops, cur, chunk);
            if (rb) rb->fw_clean_chunks++;
        }
        cur  += chunk;
        span -= chunk;
    }
    rb_dsb_sy();
}

static void rb_dcache_civac(const z8_route_b_ops_t *ops, void *addr, uint32_t bytes) {
    rb_cache_maint_chunked(ops, (volatile Z8RouteBState *)0, addr, bytes, 1);
}

static void rb_fw_clean_chunked(
    const z8_route_b_ops_t *ops,
    volatile Z8RouteBState *rb,
    void                   *addr,
    uint32_t                bytes
) {
    rb_cache_maint_chunked(ops, rb, addr, bytes, 0);
}

static void *rb_heap_alloc(const z8_route_b_ops_t *ops, uint32_t bytes) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->heap_alloc) return ops->heap_alloc(ops->user, bytes, 0u);
    (void)bytes;
    return (void *)0;
#else
    (void)ops;
    return RB_FN(Z8_ROM_FN_HEAP_ALLOC_VA, void *(*)(uint32_t, uint32_t))(bytes, 0u);
#endif
}

static void rb_heap_free(const z8_route_b_ops_t *ops, void *ptr) {
    if (!ptr) return;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->heap_free) ops->heap_free(ops->user, ptr);
#else
    (void)ops;
    RB_FN(Z8_ROM_FN_HEAP_FREE_VA, void (*)(void *))(ptr);
#endif
}

static uint64_t rb_now_us(const z8_route_b_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    return (ops && ops->now_us) ? ops->now_us(ops->user) : 0ULL;
#else
    (void)ops;
    return rb_bm_now_us();
#endif
}

static int rb_file_exists(const z8_route_b_ops_t *ops, char drv, int in_fenestra, const char *name) {
    char path[64];
    rb_make_path(path, drv, in_fenestra, name);
    int32_t fd = rb_card_open(ops, path);
    if (fd >= 0) {
        rb_card_close(ops, fd);
        return 1;
    }
    return 0;
}

static int rb_check_safe_bypass(const z8_route_b_ops_t *ops, volatile Z8RouteBState *rb) {
    int sb = 0;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->is_standby_or_nf_safe) sb = ops->is_standby_or_nf_safe(ops->user);
#else
    if (*(const volatile uint32_t *)(uintptr_t)Z8_AI_STANDBY_QUIESCE_VA != 0u) {
        sb = 1;
    } else {
        const volatile uint32_t *ctrl = (const volatile uint32_t *)(uintptr_t)Z8_AI_NF_CTRL_VA;
        if (ctrl[0] == Z8_AI_NF_CTRL_MAGIC && ctrl[2] != 0u) sb = 1;
    }
#endif
    if (sb) {
        rb->flags |= Z8_RB_FLAG_STANDBY_OR_NF;
        return 1;
    }
    /* Direct SAFE.FLAG card check covers early-boot calls before ext_cfg runs! */
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (rb_file_exists(ops, (i < 2u) ? 'A' : 'B', (int)(i & 1u), "SAFE.FLAG")) {
            rb->flags |= Z8_RB_FLAG_SAFE_FILE_FOUND;
            return 1;
        }
    }
    return 0;
}

static int rb_get_pool_info(
    const z8_route_b_ops_t *ops,
    uint64_t               *out_pool,
    uint8_t                *out_fw4,
    uint8_t                *out_fw5,
    uint8_t                *out_fault
) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->get_pool_info) return ops->get_pool_info(ops->user, out_pool, out_fw4, out_fw5, out_fault);
    *out_pool = 0ULL; *out_fw4 = 0u; *out_fw5 = 0u; *out_fault = 1u;
    return 0;
#else
    (void)ops;
    uint64_t pool = *(const volatile uint64_t *)(uintptr_t)Z8_DSP_POOL_BASE_PTR_VA;
    uint8_t  fw4  = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_FW_LOADED4_VEH_VA;
    uint8_t  fw5  = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_FW_LOADED5_ANI_VA;
    uint8_t  flt  = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_LOADER_FAULT_VA;
    *out_pool  = pool;
    *out_fw4   = fw4;
    *out_fw5   = fw5;
    *out_fault = flt;
    if (fw4 != 1u || fw5 != 1u || flt != 0u) return 0;
    if ((pool & 0xFFFFULL) != 0ULL || !rb_in_uncached_ram(pool, 0x01000000ULL)) return 0;
    return 1;
#endif
}

static uint32_t rb_get_active_drive(const z8_route_b_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    return (ops && ops->get_active_drive) ? ops->get_active_drive(ops->user) : 0u;
#else
    (void)ops;
    const volatile uint32_t *ctrl = (const volatile uint32_t *)(uintptr_t)Z8_AI_NF_CTRL_VA;
    if (ctrl[0] == Z8_AI_NF_CTRL_MAGIC) {
        uint32_t d = ctrl[3];
        if (d == 1u || d == 2u) return d;
    }
    return 0u;
#endif
}

/* ============================================================================
 * 3. Exhaustive QData Structural Validator (Zero-Brick Gate)
 * ============================================================================ */

static const uint32_t k_expeed7_hw_caps[10] = {
    0x00080000u, 0x00002000u, 0x00020000u, 0x00000800u, 0x00002000u,
    0x00002000u, 0x00002000u, 0x00004000u, 0x00003001u, 0x00000080u
};

static const uint32_t k_veh_reg_offs[3]  = { Z8_ROUTEB_VEH_REG0_OFF, Z8_ROUTEB_VEH_REG1_OFF, Z8_ROUTEB_VEH_REG2_OFF };
static const uint32_t k_veh_reg_tasks[3] = { 8u, 4u, 3u };
static const uint32_t k_ani_reg_offs[3]  = { Z8_ROUTEB_ANI_REG0_OFF, Z8_ROUTEB_ANI_REG1_OFF, Z8_ROUTEB_ANI_REG2_OFF };
static const uint32_t k_ani_reg_tasks[3] = { 8u, 4u, 4u };

uint32_t z8_route_b_validate_qdata(const uint8_t *buf, uint32_t len, int is_animal) {
    uint32_t expect_len = is_animal ? Z8_ROUTEB_ANI_BYTES : Z8_ROUTEB_VEH_BYTES;
    if (!buf || len != expect_len) {
        return (uint32_t)Z8_RB_ERR_SIZE_MISMATCH;
    }

    /* 1. 64-byte QData header ("XM6NeuPro\0" + version=9) & exact 0x40 + graph_sz + data_sz */
    if (rb_rd_u32_le(buf + 0x00u) != 9u ||
        rb_rd_u32_le(buf + 0x04u) != 0x4E364D58u ||
        rb_rd_u32_le(buf + 0x08u) != 0x72507565u ||
        rb_rd_u32_le(buf + 0x0Cu) != 0x0000006Fu) {
        return (uint32_t)Z8_RB_ERR_BAD_QDATA_HDR;
    }
    uint32_t graph_sz = rb_rd_u32_le(buf + 0x40u);
    uint32_t data_sz  = rb_rd_u32_le(buf + 0x44u);
    if (graph_sz < 0x100u || data_sz < 0x1000u ||
        graph_sz > expect_len || data_sz > expect_len ||
        (0x40u + graph_sz + data_sz) != expect_len) {
        return (uint32_t)Z8_RB_ERR_BAD_QDATA_HDR;
    }

    /* 2. Validate ALL 3 NeuPro-S Registries (magic, unrelocated pre[14]==0, hw_caps, tasks, bounds) */
    const uint32_t *offs  = is_animal ? k_ani_reg_offs  : k_veh_reg_offs;
    const uint32_t *tasks = is_animal ? k_ani_reg_tasks : k_veh_reg_tasks;

    for (uint32_t r = 0u; r < 3u; ++r) {
        uint32_t base = offs[r];
        if (base > expect_len || (expect_len - base) < 0x40u) {
            return (uint32_t)Z8_RB_ERR_BAD_REG_BOUNDS;
        }
        const uint8_t *reg = buf + base;
        if (rb_rd_u32_le(reg + 0x3Cu) != Z8_AI_MAGIC_NEUPRO_REG) {
            return (uint32_t)Z8_RB_ERR_BAD_REG_MAGIC;
        }
        /* CRITICAL: pre[14] (+0x38) MUST be 0 (unrelocated!). Never flash a relocated snapshot! */
        if (rb_rd_u32_le(reg + 0x38u) != 0u) {
            return (uint32_t)Z8_RB_ERR_REG_RELOCATED;
        }
        if (rb_rd_u32_le(reg + 0x08u) != tasks[r]) {
            return (uint32_t)Z8_RB_ERR_BAD_TASK_COUNT;
        }
        for (uint32_t c = 0u; c < 10u; ++c) {
            if (rb_rd_u32_le(reg + 0x0Cu + c * 4u) != k_expeed7_hw_caps[c]) {
                return (uint32_t)Z8_RB_ERR_BAD_HW_CAPS;
            }
        }
        uint32_t reg_sz = rb_rd_u32_le(reg + 0x34u);
        if (reg_sz < 0x100u || reg_sz > (expect_len - base)) {
            return (uint32_t)Z8_RB_ERR_BAD_REG_BOUNDS;
        }
    }

    return (uint32_t)Z8_RB_ERR_OK;
}

/* ============================================================================
 * 4. Stream Single Model via 64 KiB Bounce -> Staging (+0xAF0000) -> Validate -> Commit
 * ============================================================================ */

static uint32_t rb_load_and_commit_one(
    const z8_route_b_ops_t *ops,
    volatile Z8RouteBState *rb,
    char                    drv,
    const char             *fname,
    int                     is_animal,
    uint8_t                *bounce_64k,
    uint8_t                *staging,
    uint8_t                *dst,
    uint32_t               *out_staged_max,
    uint32_t               *out_state,
    uint32_t               *out_crc32,
    uint32_t               *out_bytes,
    uint32_t               *out_has_manifest
) {
    uint32_t expect_len = is_animal ? Z8_ROUTEB_ANI_BYTES : Z8_ROUTEB_VEH_BYTES;
    char path[64];
    rb_make_path(path, drv, 1, fname);

    int32_t fd = rb_card_open(ops, path);
    if (fd < 0) {
        *out_state = (uint32_t)Z8_RB_ST_NONE;
        return (uint32_t)Z8_RB_ERR_OK;
    }

    /* Safety guard: verify target slot in DSP Pool has NOT already been relocated by Core 2! */
    uint32_t reg0_off = is_animal ? Z8_ROUTEB_ANI_REG0_OFF : Z8_ROUTEB_VEH_REG0_OFF;
    if (rb_rd_u32_le(dst + reg0_off + 0x3Cu) == Z8_AI_MAGIC_NEUPRO_REG &&
        rb_rd_u32_le(dst + reg0_off + 0x38u) != 0u) {
        rb_card_close(ops, fd);
        *out_state = (uint32_t)Z8_RB_ST_REJECTED;
        return (uint32_t)Z8_RB_ERR_TARGET_RELOCATED;
    }

    uint32_t staged      = 0u;
    uint32_t crc_state   = 0xFFFFFFFFu;
    int      hdr_checked = 0;
    int      has_man     = 0;
    uint32_t exp_crc     = 0u;
    uint32_t err         = (uint32_t)Z8_RB_ERR_OK;

    for (;;) {
        uint32_t got = 0u;
        rb_dcache_civac(ops, bounce_64k, Z8_AI_DMA_BOUNCE_BYTES);
        uint32_t rrc = rb_card_read(ops, fd, bounce_64k, Z8_AI_DMA_BOUNCE_BYTES, &got);
        if (rrc != 0u || got > Z8_AI_DMA_BOUNCE_BYTES) {
            err = (uint32_t)Z8_RB_ERR_READ_FAIL;
            break;
        }
        if (got == 0u) {
            break;
        }
        rb_dcache_civac(ops, bounce_64k, got);

        uint32_t off = 0u;
        if (!hdr_checked) {
            hdr_checked = 1;
            if (got >= 64u && rb_rd_u32_le(bounce_64k) == Z8_AI_MANIFEST_MAGIC) {
                /* Verify 'Z8M1' 64B header CRC32 & exact payload_bytes */
                uint32_t ver   = rb_rd_u32_le(bounce_64k + 0x04u);
                uint32_t plen  = rb_rd_u32_le(bounce_64k + 0x10u);
                uint32_t pcrc  = rb_rd_u32_le(bounce_64k + 0x14u);
                uint32_t hcrc  = rb_rd_u32_le(bounce_64k + 0x3Cu);
                uint32_t calc  = z8_ai_crc32_buf(bounce_64k, 60u);
                if (ver != Z8_AI_MANIFEST_VERSION || calc != hcrc || plen != expect_len) {
                    err = (uint32_t)Z8_RB_ERR_BAD_MANIFEST;
                    break;
                }
                has_man = 1;
                exp_crc = pcrc;
                off     = 64u;
            }
        }

        uint32_t pay = got - off;
        if (pay > 0u) {
            if (staged > expect_len || pay > (expect_len - staged)) {
                err = (uint32_t)Z8_RB_ERR_SIZE_MISMATCH;
                break;
            }
            rb_copy_u64(staging + staged, bounce_64k + off, pay);
            crc_state = z8_ai_crc32_update(crc_state, bounce_64k + off, pay);
            staged += pay;
            if (staged > *out_staged_max) {
                *out_staged_max = staged;
            }
        }
    }

    rb_card_close(ops, fd);

    if (err == (uint32_t)Z8_RB_ERR_OK && staged != expect_len) {
        err = (uint32_t)Z8_RB_ERR_SIZE_MISMATCH;
    }

    uint32_t final_crc = z8_ai_crc32_final(crc_state);
    if (err == (uint32_t)Z8_RB_ERR_OK && has_man && exp_crc != 0u && final_crc != exp_crc) {
        err = (uint32_t)Z8_RB_ERR_CRC_MISMATCH;
    }

    if (err == (uint32_t)Z8_RB_ERR_OK) {
        err = z8_route_b_validate_qdata(staging, staged, is_animal);
    }

    if (err != (uint32_t)Z8_RB_ERR_OK) {
        *out_state        = (uint32_t)Z8_RB_ST_REJECTED;
        *out_has_manifest = (uint32_t)has_man;
        return err;
    }

    /* 100% validated: atomic scalar copy staging -> target + chunked <= 512 KiB FW_CLEAN! */
    rb_copy_u64(dst, staging, expect_len);
    rb_fw_clean_chunked(ops, rb, dst, expect_len);

    *out_state        = (uint32_t)Z8_RB_ST_COMMITTED;
    *out_crc32        = final_crc;
    *out_bytes        = expect_len;
    *out_has_manifest = (uint32_t)has_man;
    return (uint32_t)Z8_RB_ERR_OK;
}

/* ============================================================================
 * 5. Public Pre-Slot-29 Hook Entrypoint (0x40FE86D0)
 * ============================================================================ */

#ifndef Z8_AI_HUB_HOST_TEST
static
#endif
void z8_route_b_run_with_ops(
    void                   *slot29_req,
    uint32_t                slot29_req_len,
    volatile Z8RouteBState *rb,
    const z8_route_b_ops_t *ops
) {
    uint64_t t0 = rb_now_us(ops);

    if (rb) {
        if (rb->magic != Z8_ROUTEB_MAGIC) {
            rb_zero_u64((void *)(uintptr_t)rb, (uint32_t)sizeof(*rb));
            rb->magic   = Z8_ROUTEB_MAGIC;
            rb->version = Z8_ROUTEB_VERSION;
        }
        rb->hook_calls++;
        rb->last_err = (uint32_t)Z8_RB_ERR_OK;
        rb->veh_err  = (uint32_t)Z8_RB_ERR_OK;
        rb->ani_err  = (uint32_t)Z8_RB_ERR_OK;
    }

    /* 1. Instant Safe Bypass (SAFE.FLAG on A:/B: OR standby/NF safe_bypass) */
    if (rb && rb_check_safe_bypass(ops, rb)) {
        rb->safe_bypass_skips++;
        rb->veh_state = (uint32_t)Z8_RB_ST_SKIPPED;
        rb->ani_state = (uint32_t)Z8_RB_ST_SKIPPED;
        rb->last_err  = (uint32_t)Z8_RB_ERR_SAFE_BYPASS;
        goto finish;
    }

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    /* j10 Re-wake guard: Route B only needs to run on initial boot Slot 29 init (hook_calls == 1).
     * On subsequent Core 2 restarts (playback resume, Photo<->Video, live Video VIP toggle, or REC),
     * NEVER touch card I/O during REC or risk staging over a live committed Slot 3 FACENP.BIN! */
    if (rb && rb->hook_calls > 1u) {
        int rec_now = (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A031B6038) != 0u ||
                       *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A031C1818) != 0u);
        const volatile Z8AiHubState *hub_chk = (const volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
        int fn_live = (hub_chk->magic == Z8_AI_HUB_MAGIC &&
                       __atomic_load_n(&hub_chk->slots[Z8_AI_SLOT_FACENP].state, __ATOMIC_ACQUIRE) == Z8_AI_SLOT_COMMITTED);
        if (rec_now || fn_live) {
            goto finish;
        }
    }
#endif

    /* 2. Verify fw_loaded[4/5] == 1, loader_fault == 0, valid DSP Pool base */
    uint64_t pool_base = 0ULL;
    uint8_t  fw4 = 0u, fw5 = 0u, flt = 1u;
    if (!rb_get_pool_info(ops, &pool_base, &fw4, &fw5, &flt) || pool_base == 0ULL) {
        if (rb) {
            rb->pool_not_ready_skips++;
            rb->veh_state = (uint32_t)Z8_RB_ST_SKIPPED;
            rb->ani_state = (uint32_t)Z8_RB_ST_SKIPPED;
            rb->last_err  = (uint32_t)Z8_RB_ERR_POOL_NOT_READY;
        }
        goto finish;
    }

    uint64_t stg_va = pool_base + (uint64_t)Z8_ROUTEB_STAGING_OFF;
    uint64_t veh_va = pool_base + (uint64_t)Z8_ROUTEB_VEH_OFF;
    uint64_t ani_va = pool_base + (uint64_t)Z8_ROUTEB_ANI_OFF;
    if (rb) {
        rb->dsp_pool_base = pool_base;
        rb->veh_dst_va    = veh_va;
        rb->ani_dst_va    = ani_va;
    }

    /* 3. Fast presence probe on preferred drive first, then alternate drive */
    uint32_t pref = rb_get_active_drive(ops);
    char order[2];
    order[0] = (pref == 2u) ? 'B' : 'A';
    order[1] = (order[0] == 'A') ? 'B' : 'A';

    char chosen_drv = 0;
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (rb_file_exists(ops, order[i], 1, "QDATA_VEH.BIN") ||
            rb_file_exists(ops, order[i], 1, "QDATA_ANI.BIN")) {
            chosen_drv = order[i];
            break;
        }
    }
    if (chosen_drv == 0) {
        /* Neither file present: 0 B heap alloc, 0 writes to DSP Pool! */
        goto finish;
    }
#ifndef Z8_AI_HUB_HOST_TEST
    /* r110: Keep stock Nikon NeuPro Animal/Vehicle QData untouched when AI AF Optimization is OFF,
     * unless user opted in via AFOPT0/1.CFG (master_on==1) or ROUTEB_FORCE.REQ! */
    if (!rb_file_exists(ops, chosen_drv, 1, "ROUTEB_FORCE.REQ")) {
        _Alignas(64) uint8_t af_buf[64];
        uint32_t best_seq = 0u;
        uint8_t  master_on = 0u;
        int      found_af  = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char af_path[64];
            rb_make_path(af_path, chosen_drv, 1, s ? "AFOPT1.CFG" : "AFOPT0.CFG");
            int32_t fd = rb_card_open(ops, af_path);
            if (fd >= 0) {
                uint32_t got = 0u;
                rb_dcache_civac(ops, af_buf, 64u);
                uint32_t rrc = rb_card_read(ops, fd, af_buf, 64u, &got);
                rb_card_close(ops, fd);
                if (rrc == 0u && got == 64u) {
                    rb_dcache_civac(ops, af_buf, 64u);
                    if (rb_rd_u32_le(af_buf + 0x00u) == 0x3146415Au && af_buf[0x10u] <= 1u) {
                        uint32_t seq = rb_rd_u32_le(af_buf + 0x08u);
                        if (!found_af || seq > best_seq) {
                            best_seq  = seq;
                            master_on = af_buf[0x10u];
                            found_af  = 1;
                        }
                    }
                }
            }
        }
        if (!master_on) {
            if (rb) {
                rb->veh_state = (uint32_t)Z8_RB_ST_SKIPPED;
                rb->ani_state = (uint32_t)Z8_RB_ST_SKIPPED;
            }
            goto finish;
        }
    }
#endif
    if (rb) {
        rb->card_drive = (uint32_t)(uint8_t)chosen_drv;
    }

    /* 4. Acquire 64B-aligned cacheable 64 KiB DMA bounce buffer (temp heap alloc preferred -> 0 race!) */
    void    *raw_alloc  = rb_heap_alloc(ops, Z8_AI_DMA_BOUNCE_BYTES + 64u);
    uint8_t *bounce_64k = (uint8_t *)0;
    if (raw_alloc) {
        uintptr_t al = ((uintptr_t)raw_alloc + 63u) & ~(uintptr_t)63u;
        bounce_64k = (uint8_t *)al;
        if (rb) rb->flags |= Z8_RB_FLAG_TEMP_BOUNCE;
    }
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    else {
        const volatile Z8AiHubState *hub = (const volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
        if (hub->magic == Z8_AI_HUB_MAGIC &&
            hub->loader_state == Z8_AI_LDR_IDLE &&
            hub->bounce_buf_va != 0ULL &&
            (hub->bounce_buf_va & 63ULL) == 0ULL &&
            hub->bounce_buf_bytes >= Z8_AI_DMA_BOUNCE_BYTES) {
            bounce_64k = (uint8_t *)(uintptr_t)hub->bounce_buf_va;
            if (rb) rb->flags |= Z8_RB_FLAG_HUB_BOUNCE;
        }
    }
#endif
    if (!bounce_64k) {
        if (rb) rb->last_err = (uint32_t)Z8_RB_ERR_NO_BOUNCE;
        goto finish;
    }

    /* 5. Stage, validate, and commit QDATA_VEH.BIN (+0xC70000) & QDATA_ANI.BIN (+0xDF0000) */
    uint8_t *staging   = (uint8_t *)(uintptr_t)stg_va;
    uint32_t max_stg   = 0u;
    uint32_t v_st = 0u, v_crc = 0u, v_bytes = 0u, v_man = 0u;
    uint32_t a_st = 0u, a_crc = 0u, a_bytes = 0u, a_man = 0u;

    uint32_t v_err = rb_load_and_commit_one(
        ops, rb, chosen_drv, "QDATA_VEH.BIN", 0,
        bounce_64k, staging, (uint8_t *)(uintptr_t)veh_va,
        &max_stg, &v_st, &v_crc, &v_bytes, &v_man
    );
    uint32_t a_err = rb_load_and_commit_one(
        ops, rb, chosen_drv, "QDATA_ANI.BIN", 1,
        bounce_64k, staging, (uint8_t *)(uintptr_t)ani_va,
        &max_stg, &a_st, &a_crc, &a_bytes, &a_man
    );

    /* 6. Always zero staging (+0xAF0000) cleanly so FACENP.BIN / XM6PROBE start pristine! */
    if (max_stg > 0u) {
        uint32_t zlen = (max_stg + 63u) & ~63u;
        if (zlen > Z8_DSP_QDATA_SLOT3_BYTES) zlen = Z8_DSP_QDATA_SLOT3_BYTES;
        rb_zero_u64(staging, zlen);
        rb_fw_clean_chunked(ops, rb, staging, zlen);
        if (rb) rb->staging_zeroed = 1u;
    }

    if (raw_alloc) {
        rb_heap_free(ops, raw_alloc);
    }

    if (rb) {
        rb->veh_state        = v_st;
        rb->veh_crc32        = v_crc;
        rb->veh_bytes        = v_bytes;
        rb->veh_has_manifest = v_man;
        rb->veh_err          = v_err;

        rb->ani_state        = a_st;
        rb->ani_crc32        = a_crc;
        rb->ani_bytes        = a_bytes;
        rb->ani_has_manifest = a_man;
        rb->ani_err          = a_err;

        if (v_err != (uint32_t)Z8_RB_ERR_OK)      rb->last_err = v_err;
        else if (a_err != (uint32_t)Z8_RB_ERR_OK) rb->last_err = a_err;
    }

finish:
    if (rb) {
        uint64_t t1 = rb_now_us(ops);
        rb->elapsed_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
    }
    /* 7. Always execute original intercepted instruction FW_CLEAN(slot29_req, slot29_req_len)! */
    rb_fw_clean_single(ops, slot29_req, slot29_req_len);
}

void z8_route_b_pre_slot29_hook(void *slot29_req, uint32_t slot29_req_len) {
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    volatile Z8RouteBState *rb = (volatile Z8RouteBState *)(uintptr_t)Z8_ROUTEB_STATE_VA;
    z8_xm6_c2_on_core2_start();
    z8_m1_on_core2_start();
    z8_route_b_run_with_ops(slot29_req, slot29_req_len, rb, (const z8_route_b_ops_t *)0);
#else
    (void)slot29_req;
    (void)slot29_req_len;
#endif
}
