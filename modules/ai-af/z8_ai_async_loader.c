/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1)
 * r9-allmodels (04.16.p0) Stepwise Async Streaming AI Hot-Loader:
 *   - ALL 5 IPU PCNNP Detection Models (744 Bird, 754 Airplane, 700 People, 740 Animal, 750 Vehicle)
 *   - FACENP.BIN (NeuPro-XL Face Re-ID on Core 2 Slot 35)
 *   - FACEMDL_A1A.BIN / FACEA1A.BIN & LAND5MDL.BIN (CPU1 NEON Face Re-ID)
 *   - Zero-Risk Automatic Exact ROM Rollback for ALL modified IPU slots (0, 4, 5, 6, 7)
 *   - Mode-Aware Face Backend Router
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
 *   - 0 writable .data / .bss in ROM (all state in AIH1 @ 0x0A11724C00 & AIE1 @ 0x0A1172AF00).
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-spills, 0 ARMv8.2+, 0 Split LL/SC.
 *   - NEVER reads card directly into a live IPU/DSP pool; streams 1..2 x 64 KiB chunks
 *     per tick via a 64B-aligned 0x0A... DMA bounce buffer + DCache_CleanInvalidate +
 *     isolated slot[13] staging pool + incremental IEEE CRC32, committing ONLY after
 *     consecutive True Quiesce checks.
 */

#include "z8_ai_async_loader.h"
#include "z8_nf_shared.h"
#include "z8_diag_d1.h"
#include "z8_ai_ui_abi.h"
#define Z8_AI_RG_IMPL 1
#include "z8_ai_res_guard.h"
#include "z8_facenp_runtime.h"
#include "z8_birdnp_runtime.h"
#ifdef Z8_AI_HUB_HOST_TEST
#include <stdlib.h>
#endif

/* ============================================================================
 * 1. ROM-Verified 5-Model IPU PCNNP Descriptor Table (Pure POD .rodata)
 * ============================================================================ */

typedef struct z8_ipu_pcnnp_spec {
    uint8_t  slot_id;
    uint8_t  pcnnp_idx;
    uint16_t model_id;
    uint16_t dram_off_64k;
    uint16_t slot_64k;
    uint16_t rom_va_64k;
    uint16_t hdr_bytes;
    uint32_t body_bytes;
    uint32_t total_bytes;
} z8_ipu_pcnnp_spec_t;

static inline uint32_t sp_slot_bytes(const z8_ipu_pcnnp_spec_t *sp)  { return (uint32_t)sp->slot_64k << 16; }
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
static inline uint32_t sp_dram_offset(const z8_ipu_pcnnp_spec_t *sp) { return (uint32_t)sp->dram_off_64k << 16; }
static inline uint64_t sp_rom_va(const z8_ipu_pcnnp_spec_t *sp)      { return (uint64_t)sp->rom_va_64k << 16; }
#endif

static const z8_ipu_pcnnp_spec_t k_ipu_pcnnp_specs[5] = {
    { (uint8_t)Z8_AI_SLOT_BIRD744,     (uint8_t)Z8_IPU_PCNNP744_INDEX, 744u, 0x0050u, 0x0018u, 0x4231u,
      (uint16_t)Z8_IPU_PCNNP744_HDR_BYTES, Z8_IPU_PCNNP744_PAYLOAD_BYTES, Z8_IPU_PCNNP744_TOTAL_BYTES },
    { (uint8_t)Z8_AI_SLOT_AIRPLANE754, (uint8_t)Z8_IPU_PCNNP754_INDEX, 754u, 0x0068u, 0x0018u, 0x425Bu,
      (uint16_t)Z8_IPU_PCNNP754_HDR_BYTES, Z8_IPU_PCNNP754_PAYLOAD_BYTES, Z8_IPU_PCNNP754_TOTAL_BYTES },
    { (uint8_t)Z8_AI_SLOT_PEOPLE700,   (uint8_t)Z8_IPU_PCNNP700_INDEX, 700u, 0x0000u, 0x0014u, 0x4203u,
      (uint16_t)Z8_IPU_PCNNP700_HDR_BYTES, Z8_IPU_PCNNP700_PAYLOAD_BYTES, Z8_IPU_PCNNP700_TOTAL_BYTES },
    { (uint8_t)Z8_AI_SLOT_ANIMAL740,   (uint8_t)Z8_IPU_PCNNP740_INDEX, 740u, 0x001Cu, 0x0012u, 0x421Fu,
      (uint16_t)Z8_IPU_PCNNP740_HDR_BYTES, Z8_IPU_PCNNP740_PAYLOAD_BYTES, Z8_IPU_PCNNP740_TOTAL_BYTES },
    { (uint8_t)Z8_AI_SLOT_VEHICLE750,  (uint8_t)Z8_IPU_PCNNP750_INDEX, 750u, 0x002Eu, 0x0012u, 0x4249u,
      (uint16_t)Z8_IPU_PCNNP750_HDR_BYTES, Z8_IPU_PCNNP750_PAYLOAD_BYTES, Z8_IPU_PCNNP750_TOTAL_BYTES }
};

static const z8_ipu_pcnnp_spec_t *ai_find_ipu_spec(z8_ai_slot_id_t slot_id) {
    for (uint32_t i = 0u; i < 5u; ++i) {
        if ((uint32_t)k_ipu_pcnnp_specs[i].slot_id == (uint32_t)slot_id) {
            return &k_ipu_pcnnp_specs[i];
        }
    }
    return (const z8_ipu_pcnnp_spec_t *)0;
}

int z8_ai_slot_is_ipu(z8_ai_slot_id_t slot_id) {
    return (ai_find_ipu_spec(slot_id) != (const z8_ipu_pcnnp_spec_t *)0) ? 1 : 0;
}

int z8_ai_slot_for_ipu_model(uint32_t model_id) {
    for (uint32_t i = 0u; i < 5u; ++i) {
        if ((uint32_t)k_ipu_pcnnp_specs[i].model_id == model_id) {
            return (int)k_ipu_pcnnp_specs[i].slot_id;
        }
    }
    return -1;
}

/* ============================================================================
 * 2. Freestanding Scalar Helpers (Zero Libc, Zero FP, Strict-Align Safe)
 * ============================================================================ */

static void ai_zero_bytes(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void ai_copy_bytes_fast(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        uint64_t *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        uint32_t q = n >> 3;
        for (uint32_t i = 0u; i < q; ++i) {
            d64[i] = s64[i];
        }
        uint32_t done = q << 3;
        for (uint32_t i = done; i < n; ++i) {
            d[i] = s[i];
        }
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static uint32_t ai_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void ai_make_slot_path_ex(char out[64], char drv, const char *fname) {
    out[0] = (drv == 'B' || drv == 'b') ? 'B' : 'A';
    out[1] = ':';
    out[2] = '\\';
    out[3] = 'F'; out[4] = 'W'; out[5] = 'E'; out[6] = 'X'; out[7] = 'T';
    out[8] = '\\';
    uint32_t at = 9u;
    while (fname && *fname && at < 63u) {
        out[at++] = *fname++;
    }
    out[at] = '\0';
}

#ifndef Z8_AI_HUB_HOST_TEST
static int ai_want_bird_radar_model(void) {
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    if (!c || __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return 0;
    if (__atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u) return 0;
    uint32_t w = __atomic_load_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
    return (z8_nf_c2_word_bird_mdl(w) == Z8_AF_BIRD_MDL_RADAR) ? 1 : 0;
}
static void ai_set_bird_radar_status(int fallback, int live) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    if (!c || __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return;
    uint32_t w = __atomic_load_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
    w &= ~(Z8_NF_C2_BIT_RADAR_FB | Z8_NF_C2_BIT_RADAR_LIVE);
    if (fallback) w |= Z8_NF_C2_BIT_RADAR_FB;
    if (live)     w |= Z8_NF_C2_BIT_RADAR_LIVE;
    __atomic_store_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], w, __ATOMIC_RELEASE);
}
#else
static uint32_t g_ai_host_bird_radar_mode = 0u;
static uint32_t g_ai_host_bird_radar_fb   = 0u;
static uint32_t g_ai_host_bird_radar_live = 0u;
void z8_ai_host_set_bird_radar_mode(uint32_t mode) {
    __atomic_store_n(&g_ai_host_bird_radar_mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ai_host_bird_radar_fb, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ai_host_bird_radar_live, 0u, __ATOMIC_RELEASE);
}
uint32_t z8_ai_host_get_bird_radar_fb(void)   { return __atomic_load_n(&g_ai_host_bird_radar_fb, __ATOMIC_ACQUIRE); }
uint32_t z8_ai_host_get_bird_radar_live(void) { return __atomic_load_n(&g_ai_host_bird_radar_live, __ATOMIC_ACQUIRE); }
static int ai_want_bird_radar_model(void) {
    return (__atomic_load_n(&g_ai_host_bird_radar_mode, __ATOMIC_ACQUIRE) == Z8_AF_BIRD_MDL_RADAR) ? 1 : 0;
}
static void ai_set_bird_radar_status(int fallback, int live) {
    __atomic_store_n(&g_ai_host_bird_radar_fb, fallback ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ai_host_bird_radar_live, live ? 1u : 0u, __ATOMIC_RELEASE);
}
#endif

static int ai_path_is_bird_radar(const char *path) {
    if (!path) return 0;
    uint32_t n = 0u;
    while (n < 63u && path[n] != '\0') ++n;
    if (n < 12u) return 0;
    const char *t = path + (n - 12u);
    return (t[0]=='P' && t[1]=='C' && t[2]=='N' && t[3]=='N' && t[4]=='P' &&
            t[5]=='7' && t[6]=='4' && t[7]=='R' && t[8]=='.' &&
            t[9]=='B' && t[10]=='I' && t[11]=='N') ? 1 : 0;
}

static void ai_make_slot_path(char out[64], char drv, z8_ai_slot_id_t slot_id) {
    const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec(slot_id);
    if (sp) {
        if (slot_id == Z8_AI_SLOT_BIRD744 && ai_want_bird_radar_model()) {
            ai_make_slot_path_ex(out, drv, "PCNNP74R.BIN");
            return;
        }
        char buf[16];
        uint32_t m = (uint32_t)sp->model_id;
        buf[0] = 'P'; buf[1] = 'C'; buf[2] = 'N'; buf[3] = 'N'; buf[4] = 'P';
        buf[5] = (char)('0' + (m / 100u));
        buf[6] = (char)('0' + ((m / 10u) % 10u));
        buf[7] = (char)('0' + (m % 10u));
        buf[8] = '.'; buf[9] = 'B'; buf[10] = 'I'; buf[11] = 'N'; buf[12] = '\0';
        ai_make_slot_path_ex(out, drv, buf);
        return;
    }
    const char *fname = "FACENP.BIN";
    if (slot_id == Z8_AI_SLOT_BIRDNP) {
        fname = "BIRDNP.BIN";
    } else if (slot_id == Z8_AI_SLOT_FACE_A1A) {
        fname = "FACEMDL_A1A.BIN";
    } else if (slot_id == Z8_AI_SLOT_FACE_LAND5) {
        fname = "LAND5MDL.BIN";
    }
    ai_make_slot_path_ex(out, drv, fname);
}

/* ============================================================================
 * 3. Incremental Bitwise IEEE 802.3 CRC-32 & 'Z8M1' Manifest Codec
 * ============================================================================ */

uint32_t z8_ai_crc32_update(uint32_t state, const uint8_t *buf, uint32_t len) {
    if (!buf || len == 0u) {
        return state;
    }
    uint32_t crc = state;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc;
}

uint32_t z8_ai_crc32_final(uint32_t state) {
    return ~state;
}

uint32_t z8_ai_crc32_buf(const uint8_t *buf, uint32_t len) {
    return z8_ai_crc32_final(z8_ai_crc32_update(0xFFFFFFFFu, buf, len));
}

void z8_ai_manifest_seal(Z8AiManifestHdr *hdr) {
    if (!hdr) return;
    hdr->magic   = Z8_AI_MANIFEST_MAGIC;
    hdr->version = Z8_AI_MANIFEST_VERSION;
    for (uint32_t i = 0u; i < 5u; ++i) {
        hdr->reserved[i] = 0u;
    }
    hdr->header_crc32 = z8_ai_crc32_buf((const uint8_t *)hdr, 60u);
}

int z8_ai_manifest_verify(const Z8AiManifestHdr *hdr) {
    if (!hdr) return 0;
    if (hdr->magic != Z8_AI_MANIFEST_MAGIC || hdr->version != Z8_AI_MANIFEST_VERSION) {
        return 0;
    }
    if ((hdr->slot_id >= (uint32_t)Z8_AI_SLOT_COUNT &&
         hdr->slot_id != (uint32_t)Z8_AI_SLOT_BIRDNP) ||
        hdr->payload_bytes == 0u) {
        return 0;
    }
    uint32_t calc = z8_ai_crc32_buf((const uint8_t *)hdr, 60u);
    return (calc == hdr->header_crc32) ? 1 : 0;
}

/* ============================================================================
 * 4. Platform Dispatch Layer & Unified 8-Slot Accessors (AIH1 0..3 + AIE1 4..7)
 * ============================================================================ */

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
#define AI_FN(addr, type) ((type)(uintptr_t)(addr))

static void ai_dsb_sy(void)    { __asm__ volatile("dsb sy" ::: "memory"); }
static void ai_dmb_ishst(void) { __asm__ volatile("dmb ishst" ::: "memory"); }
static void ai_dmb_ish(void)   { __asm__ volatile("dmb ish" ::: "memory"); }

static uint64_t ai_bm_now_us(void) {
    uint64_t t = 0u, f = 0u;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(t), "=r"(f) :: "memory");
    if (f == 0u) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}

static int ai_bm_in_uncached_ram(uint64_t addr, uint64_t bytes) {
    return (addr >= Z8_AI_UNCACHED_RAM_START &&
            addr <  Z8_AI_UNCACHED_RAM_END &&
            bytes <= (Z8_AI_UNCACHED_RAM_END - addr)) ? 1 : 0;
}

static inline uintptr_t ai_to_cached_va(uintptr_t va) {
    if (va >= UINT64_C(0x0A00000000) && va < UINT64_C(0x0A40000000)) {
        uintptr_t cva = AI_FN(UINT64_C(0x41186718), uintptr_t (*)(uintptr_t))(va);
        if ((cva >= UINT64_C(0x0A00000000) && cva < UINT64_C(0x0A40000000)) ||
            (cva >= UINT64_C(0x0E00000000) && cva < UINT64_C(0x0E40000000))) {
            return cva;
        }
    }
    return va;
}

static int ai_bm_slot13_is_unused(void) {
    uintptr_t loaded_va = (uintptr_t)(Z8_IPU_PCNNP_STATUS_TBL_VA +
                                      (uint64_t)Z8_IPU_PCNNP770_INDEX * 20ULL + 16ULL);
    return (*(const volatile uint32_t *)loaded_va == 0u) ? 1 : 0;
}

/* Dynamically resolve ANY of the 5 IPU PCNNP models from 0x0A02813258 + 0x0A02E90120/1A0 */
static uint64_t ai_bm_resolve_pcnnp_target(const z8_ipu_pcnnp_spec_t *sp) {
    if (!sp) return 0ULL;
    uint64_t pool_base = *(const volatile uint64_t *)(uintptr_t)Z8_IPU_POOL_BASE_PTR_VA;
    uint64_t dir_ptr   = *(const volatile uint64_t *)(uintptr_t)Z8_IPU_DIR_PTR_VA;
    if (ai_bm_in_uncached_ram(pool_base, 0x01000000ULL) &&
        ai_bm_in_uncached_ram(dir_ptr, 0x100ULL)) {
        uint32_t pcnnp_off = *(const volatile uint32_t *)(uintptr_t)(dir_ptr + 0x80ULL);
        uint32_t slot_off  = 0u;
        for (uint32_t k = 0u; k < (uint32_t)sp->pcnnp_idx; ++k) {
            uintptr_t rec = (uintptr_t)(Z8_IPU_PCNNP_ROM_DESC_VA + (uint64_t)k * 24ULL);
            uint32_t sz = *(const volatile uint32_t *)(rec + 16u);
            if (sz == 0u) {
                uint64_t rs = *(const volatile uint64_t *)(rec + 0u);
                uint64_t re = *(const volatile uint64_t *)(rec + 8u);
                if (re > rs && (re - rs) <= 0x00400000ULL) {
                    sz = (uint32_t)(re - rs);
                }
            }
            slot_off += sz;
        }
        uint64_t cand = pool_base + (uint64_t)pcnnp_off + (uint64_t)slot_off;
        if (ai_bm_in_uncached_ram(cand, sp_slot_bytes(sp))) {
            const uint8_t *hdr = (const uint8_t *)(uintptr_t)cand;
            if (ai_rd_u32_le(hdr) == Z8_AI_MAGIC_PCNNP_LO &&
                ai_rd_u32_le(hdr + 4u) == Z8_AI_MAGIC_PCNNP_HI) {
                return cand;
            }
        }
    }
    /* Fallback to verified fixed Z8 C3.11 DRAM VA iff "PCNNP\0\0\0" header magic confirms it */
    uint64_t fb_va = Z8_IPU_PCNNP_TABLE_VA + (uint64_t)sp_dram_offset(sp);
    const uint8_t *fb = (const uint8_t *)(uintptr_t)fb_va;
    if (ai_rd_u32_le(fb) == Z8_AI_MAGIC_PCNNP_LO &&
        ai_rd_u32_le(fb + 4u) == Z8_AI_MAGIC_PCNNP_HI) {
        return fb_va;
    }
    return 0ULL;
}

static int ai_bm_resolve_slot_mem(
    volatile Z8AiHubState *hub,
    z8_ai_slot_id_t        slot_id,
    uint64_t              *out_target_va,
    uint64_t              *out_staging_va,
    uint64_t              *out_rom_backup_va,
    uint32_t              *out_rom_backup_bytes
) {
    *out_target_va        = 0ULL;
    *out_staging_va       = 0ULL;
    *out_rom_backup_va    = 0ULL;
    *out_rom_backup_bytes = 0u;

    const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec(slot_id);
    if (sp) {
        if (!ai_bm_slot13_is_unused()) return 0;
        uint64_t tgt = ai_bm_resolve_pcnnp_target(sp);
        if (tgt == 0ULL) return 0;
        *out_target_va        = tgt;
        *out_staging_va       = Z8_IPU_STAGING_SLOT13_VA;
        *out_rom_backup_va    = sp_rom_va(sp);
        *out_rom_backup_bytes = sp->total_bytes;
        return 1;
    }
    if (slot_id == Z8_AI_SLOT_FACENP || slot_id == Z8_AI_SLOT_BIRDNP) {
        if (!ai_bm_slot13_is_unused()) return 0;
        uint64_t dsp_pool = *(const volatile uint64_t *)(uintptr_t)Z8_DSP_POOL_BASE_PTR_VA;
        if (!ai_bm_in_uncached_ram(dsp_pool, 0x01000000ULL) || (dsp_pool & 0xFFFFULL) != 0ULL) {
            return 0;
        }
        uint64_t slot3 = dsp_pool + (uint64_t)Z8_DSP_QDATA_SLOT3_OFFSET;
        if (!ai_bm_in_uncached_ram(slot3, Z8_DSP_QDATA_SLOT3_BYTES)) {
            return 0;
        }
        *out_target_va  = slot3;
        *out_staging_va = Z8_IPU_STAGING_SLOT13_VA;
        return 1;
    }
    if (slot_id == Z8_AI_SLOT_FACE_A1A || slot_id == Z8_AI_SLOT_FACE_LAND5) {
        if (!hub || !ai_bm_slot13_is_unused()) return 0;
        uint64_t existing = hub->slots[slot_id].target_va;
        if (existing != 0ULL) {
            *out_target_va  = existing;
            *out_staging_va = Z8_IPU_STAGING_SLOT13_VA;
            return 1;
        }
        uint32_t body_sz  = (slot_id == Z8_AI_SLOT_FACE_A1A) ? 106592u : 29984u;
        uint32_t alloc_sz = body_sz + 64u;
        if (hub->heap_used_bytes > Z8_AI_HEAP_BUDGET_MAX_BYTES ||
            alloc_sz > (Z8_AI_HEAP_BUDGET_MAX_BYTES - hub->heap_used_bytes)) {
            return 0;
        }
        void *raw = AI_FN(Z8_ROM_FN_HEAP_ALLOC_VA, void *(*)(uint32_t, uint32_t))(alloc_sz, 0u);
        if (!raw) return 0;
        uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
        hub->heap_used_bytes += alloc_sz;
        *out_target_va  = (uint64_t)aligned;
        *out_staging_va = Z8_IPU_STAGING_SLOT13_VA;
        return 1;
    }
    return 0;
}

#else
static void ai_dsb_sy(void)    { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static void ai_dmb_ishst(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static void ai_dmb_ish(void)   { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline uintptr_t ai_to_cached_va(uintptr_t va) { return va; }
#endif

void z8_ai_ext_slots_init(volatile Z8AiExtSlotsState *ext) {
    if (!ext) return;
    ai_zero_bytes((void *)(uintptr_t)ext, (uint32_t)sizeof(*ext));
    ext->version    = Z8_AI_EXT_SLOTS_VERSION;
    ext->slot_base  = Z8_AI_EXT_SLOT_BASE;
    ext->slot_count = Z8_AI_EXT_SLOT_COUNT;
    for (uint32_t i = 0u; i < Z8_AI_EXT_SLOT_COUNT; ++i) {
        uint32_t sid = Z8_AI_EXT_SLOT_BASE + i;
        const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec((z8_ai_slot_id_t)sid);
        ext->slots[i].slot_id  = sid;
        ext->slots[i].model_id = sp ? (uint32_t)sp->model_id : 0u;
        ext->slots[i].state    = Z8_AI_SLOT_EMPTY;
        ext->slots[i].flags    = Z8_AI_SFLAG_HAS_ROM_BACKUP | Z8_AI_SFLAG_NEEDS_IPU_QUIESCE |
                                 Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE;
    }
    ai_dmb_ishst();
    __atomic_store_n(&ext->magic, Z8_AI_EXT_SLOTS_MAGIC, __ATOMIC_RELEASE);
}

static volatile Z8AiExtSlotsState *ai_get_ext_slots(const z8_ai_loader_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    volatile Z8AiExtSlotsState *ext = (ops && ops->ext_slots) ? ops->ext_slots : (volatile Z8AiExtSlotsState *)0;
#else
    (void)ops;
    volatile Z8AiExtSlotsState *ext = (volatile Z8AiExtSlotsState *)(uintptr_t)Z8_AI_EXT_SLOTS_VA;
#endif
    if (ext && __atomic_load_n(&ext->magic, __ATOMIC_ACQUIRE) != Z8_AI_EXT_SLOTS_MAGIC) {
        z8_ai_ext_slots_init(ext);
    }
    return ext;
}

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
#define Z8_L744_SEC __attribute__((section(".face_vault.l744")))
#else
#define Z8_L744_SEC
#endif

static inline volatile Z8IpuL744LockBlock *ldr_l744_lock_ptr(volatile Z8AiHubState *hub) {
    return (volatile Z8IpuL744LockBlock *)(uintptr_t)&hub->reserved_tail[0];
}

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
static inline volatile Z8AiLoaderStageMeta *ldr_stage_meta(void) {
    return (volatile Z8AiLoaderStageMeta *)(uintptr_t)Z8_AI_LDR_STAGE_META_VA;
}
#else
static Z8AiLoaderStageMeta g_ldr_stage_meta_host;
static inline volatile Z8AiLoaderStageMeta *ldr_stage_meta(void) {
    return (volatile Z8AiLoaderStageMeta *)&g_ldr_stage_meta_host;
}
#endif

static inline int ldr_l744_is_locked(volatile Z8AiHubState *hub) {
    if (!hub) return 0;
    if ((hub->hub_flags & Z8_AI_HUB_FLAG_LARGE744_LOCKED) != 0u) return 1;
    volatile Z8IpuL744LockBlock *blk = ldr_l744_lock_ptr(hub);
    return (blk->magic == Z8_IPU_L744_LOCK_MAGIC && blk->active == 1u) ? 1 : 0;
}

static inline void ldr_ipu_excl_ensure_magic(volatile Z8AiHubState *hub) {
    volatile Z8IpuL744LockBlock *blk = ldr_l744_lock_ptr(hub);
    if (blk->magic != Z8_IPU_L744_LOCK_MAGIC) {
        blk->active             = 0u;
        blk->locked_off         = 0u;
        blk->locked_size        = 0u;
        blk->reapply_count      = 0u;
        blk->gdma_skip_cnt      = 0u;
        blk->reject_count       = 0u;
        blk->commit_in_progress = 0u;
        blk->blocked_submits    = 0u;
        ai_dsb_sy();
        blk->magic              = Z8_IPU_L744_LOCK_MAGIC;
        ai_dsb_sy();
    }
}

static inline void ldr_ipu_excl_release(volatile Z8AiHubState *hub) {
    if (!hub) return;
    volatile Z8IpuL744LockBlock *blk = ldr_l744_lock_ptr(hub);
    __atomic_store_n(&blk->commit_in_progress, 0u, __ATOMIC_SEQ_CST);
    ai_dsb_sy();
}

static inline uint32_t ldr_slot_rflags(uint32_t sid, uint32_t sflags) {
    uint32_t rf = 0u;
    if ((sflags & Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE) != 0u ||
        sid == (uint32_t)Z8_AI_SLOT_FACENP ||
        sid == (uint32_t)Z8_AI_SLOT_BIRDNP ||
        z8_ai_slot_is_ipu((z8_ai_slot_id_t)sid)) {
        rf |= Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW;
    }
    if (sid == (uint32_t)Z8_AI_SLOT_FACE_A1A ||
        sid == (uint32_t)Z8_AI_SLOT_FACE_LAND5) {
        rf |= Z8_AI_RFLAG_CPU_MODELS;
    }
    if (rf == 0u) {
        rf = Z8_AI_RFLAG_ALL;
    }
    return rf;
}

static inline void ldr_assert_quiesce_gate(volatile Z8AiHubState *hub) {
    if (!hub) return;
    __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 1u, __ATOMIC_SEQ_CST);
    ai_dmb_ish();
    Z8_CONC_INJECT(Z8_CONC_PT_LDR_AFTER_QUIESCE_SET,
                   __atomic_load_n(&hub->loader_state, __ATOMIC_RELAXED), hub->active_slot);
}

static inline void ldr_release_quiesce_to_idle(
    volatile Z8AiHubState *hub,
    int                    bump_epoch
) {
    if (!hub) return;
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (bump_epoch || __atomic_load_n(&rg->loader_partial_write, __ATOMIC_SEQ_CST) != 0u) {
        (void)z8_ai_rg_bump_epoch(hub);
        __atomic_store_n(&rg->loader_partial_write, 0u, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&hub->loader_state, Z8_AI_LDR_IDLE, __ATOMIC_SEQ_CST);
    ai_dmb_ish();
    __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 0u, __ATOMIC_SEQ_CST);
    ai_dmb_ish();
}

static inline void ldr_l744_set_754_loaded(uint32_t val) {
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    *(volatile uint32_t *)(uintptr_t)Z8_IPU_STATUS_754_LOADED_VA = val;
    ai_dsb_sy();
#else
    (void)val;
#endif
}

Z8_L744_SEC static void *ldr_heap_alloc(const z8_ai_loader_ops_t *ops, uint32_t bytes) {
    if (bytes == 0u) return (void *)0;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->heap_alloc) {
        return ops->heap_alloc(ops->user, bytes, 0u);
    }
    return malloc((size_t)bytes);
#else
    (void)ops;
    return AI_FN(Z8_ROM_FN_HEAP_ALLOC_VA, void *(*)(uint32_t, uint32_t))(bytes, 0u);
#endif
}

Z8_L744_SEC static void ldr_heap_free(const z8_ai_loader_ops_t *ops, void *ptr) {
    if (!ptr) return;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->heap_free) {
        ops->heap_free(ops->user, ptr);
        return;
    }
    free(ptr);
#else
    (void)ops;
    AI_FN(Z8_ROM_FN_HEAP_FREE_VA, void (*)(void *))(ptr);
#endif
}

static inline uint64_t ldr_l744_get_stg_va(volatile const Z8AiHubState *hub) {
    return ((uint64_t)hub->snap_reserved[7] << 32) | (uint64_t)hub->snap_reserved[6];
}

static inline void ldr_l744_set_stg(volatile Z8AiHubState *hub, uint64_t va, uint32_t cap) {
    hub->snap_reserved[6] = (uint32_t)(va & 0xFFFFFFFFULL);
    hub->snap_reserved[7] = (uint32_t)(va >> 32);
    hub->snap_reserved[8] = cap;
}

Z8_L744_SEC static void ldr_l744_free_stg(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    if (!hub) return;
    uint64_t va = ldr_l744_get_stg_va(hub);
    if (va != 0ULL) {
        ldr_l744_set_stg(hub, 0ULL, 0u);
        ldr_heap_free(ops, (void *)(uintptr_t)va);
    }
}

Z8_L744_SEC static int ldr_l744_stg_va_valid(
    volatile const Z8AiHubState *hub,
    uint64_t                     va,
    uint32_t                     len
) {
    if (va == 0ULL || len == 0u) return 0;
    uint64_t end = va + (uint64_t)len;
    if (end < va) return 0;
#ifdef Z8_AI_HUB_HOST_TEST
    volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
    uint64_t tgt = (sm->active && sm->slot_id == (uint32_t)Z8_AI_SLOT_BIRD744)
                 ? sm->target_va
                 : hub->slots[Z8_AI_SLOT_BIRD744].target_va;
    if (tgt != 0ULL) {
        uint64_t tgt_end = tgt + (uint64_t)Z8_IPU_PCNNP744_LARGE_MAX_BYTES + 0x50000ULL;
        if (!(end <= tgt || va >= tgt_end)) return 0;
    }
    return 1;
#else
    (void)hub;
    if (va < 0x0A00000000ULL || end > 0x0A40000000ULL) return 0;
    /* Strictly non-overlapping with 0x0A00200000..0x0A01800000 IPU/IPS1 region */
    if (!(end <= 0x0A00200000ULL || va >= 0x0A01800000ULL)) return 0;
    return 1;
#endif
}

static inline int ai_slot_is_valid_id(uint32_t sid) {
    return (sid < (uint32_t)Z8_AI_SLOT_COUNT || sid == (uint32_t)Z8_AI_SLOT_BIRDNP) ? 1 : 0;
}

static inline int ai_slot_uses_legacy_desc(uint32_t sid) {
    return (sid < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT || sid == (uint32_t)Z8_AI_SLOT_BIRDNP) ? 1 : 0;
}

static inline uint32_t ai_slot_legacy_idx(uint32_t sid) {
    return (sid == (uint32_t)Z8_AI_SLOT_BIRDNP) ? (uint32_t)Z8_AI_SLOT_FACENP : sid;
}

uint32_t z8_ai_slot3_active_magic(volatile const Z8AiHubState *hub) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return 0u;
    }
    if (__atomic_load_n(&hub->slots[Z8_AI_SLOT_FACENP].state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
        return 0u;
    }
    uint64_t base = hub->slots[Z8_AI_SLOT_FACENP].target_va;
    if (base == 0ULL) {
        return 0u;
    }
    const uint8_t *p = (const uint8_t *)(uintptr_t)(base + (uint64_t)hub->slots[Z8_AI_SLOT_FACENP].target_offset);
    return ai_rd_u32_le(p);
}

uint32_t z8_ai_slot_get_state(
    volatile const Z8AiHubState *hub,
    const z8_ai_loader_ops_t    *ops,
    z8_ai_slot_id_t              slot_id
) {
    uint32_t sid = (uint32_t)slot_id;
    if (!hub || !ai_slot_is_valid_id(sid)) {
        return Z8_AI_SLOT_EMPTY;
    }
    if (sid == (uint32_t)Z8_AI_SLOT_BIRDNP) {
        uint32_t ls = __atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE);
        if (ls != Z8_AI_LDR_IDLE && __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE) == sid) {
            return (ls == Z8_AI_LDR_WAIT_QUIESCE_COMMIT)
                 ? Z8_AI_SLOT_WAITING_QUIESCE : Z8_AI_SLOT_STAGING;
        }
        uint32_t st = __atomic_load_n(&hub->slots[Z8_AI_SLOT_FACENP].state, __ATOMIC_ACQUIRE);
        if (st == Z8_AI_SLOT_COMMITTED) {
            return (z8_ai_slot3_active_magic(hub) == Z8_AI_MAGIC_BIRDNP)
                 ? Z8_AI_SLOT_COMMITTED : Z8_AI_SLOT_EMPTY;
        }
        return st;
    }
    if (sid < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT) {
        return __atomic_load_n(&hub->slots[sid].state, __ATOMIC_ACQUIRE);
    }
    volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
    if (!ext) return Z8_AI_SLOT_EMPTY;
    return __atomic_load_n(&ext->slots[sid - Z8_AI_EXT_SLOT_BASE].state, __ATOMIC_ACQUIRE);
}

uint32_t z8_ai_slot_get_flags(
    volatile const Z8AiHubState *hub,
    const z8_ai_loader_ops_t    *ops,
    z8_ai_slot_id_t              slot_id
) {
    uint32_t sid = (uint32_t)slot_id;
    if (!hub || !ai_slot_is_valid_id(sid)) {
        return 0u;
    }
    if (ai_slot_uses_legacy_desc(sid)) {
        return hub->slots[ai_slot_legacy_idx(sid)].flags;
    }
    volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
    if (!ext) return 0u;
    return ext->slots[sid - Z8_AI_EXT_SLOT_BASE].flags;
}

/* Compact read/write view across both inline slots[0..3] (+slot 8 BIRDNP) and extended slots[4..7] */
static void slot_set_state_err(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  sid,
    uint32_t                  st,
    uint32_t                  err,
    int                       keep_if_committed
) {
    if (ai_slot_uses_legacy_desc(sid)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx(sid)];
        __atomic_store_n(&sd->last_err, err, __ATOMIC_RELAXED);
        if (!keep_if_committed || __atomic_load_n(&sd->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            ai_dmb_ishst();
            __atomic_store_n(&sd->state, st, __ATOMIC_RELEASE);
        }
        return;
    }
    volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
    if (!ext || sid >= (uint32_t)Z8_AI_SLOT_COUNT) return;
    volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
    __atomic_store_n(&ed->last_err, (uint8_t)err, __ATOMIC_RELAXED);
    if (!keep_if_committed || __atomic_load_n(&ed->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
        ai_dmb_ishst();
        __atomic_store_n(&ed->state, st, __ATOMIC_RELEASE);
        if (st == Z8_AI_SLOT_COMMITTED) {
            ext->committed_mask |= (1u << sid);
        } else if (st == Z8_AI_SLOT_ROLLED_BACK || st == Z8_AI_SLOT_EMPTY) {
            ext->committed_mask &= ~(1u << sid);
        }
    }
}

static int32_t ldr_card_open(const z8_ai_loader_ops_t *ops, const char *path) {
#ifdef Z8_AI_HUB_HOST_TEST
    return (ops && ops->card_open) ? ops->card_open(ops->user, path, 0u, 0x20u) : -1;
#else
    (void)ops;
    int32_t fd = AI_FN(Z8_ROM_FN_CARD_OPEN_VA, int32_t (*)(const char *, uint32_t, uint32_t))(path, 0u, 0x20u);
    return (fd < 0 || (uint32_t)fd == 0x7FFF0000u) ? -1 : fd;
#endif
}

static uint32_t ldr_card_read(
    const z8_ai_loader_ops_t *ops,
    int32_t                   fd,
    void                     *dst,
    uint32_t                  bytes,
    uint32_t                 *got_out
) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->card_read) return ops->card_read(ops->user, fd, dst, bytes, got_out);
    (void)fd; (void)dst; (void)bytes;
    if (got_out) *got_out = 0u;
    return 1u;
#else
    (void)ops;
    return AI_FN(Z8_ROM_FN_CARD_READ_VA,
                 uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))(fd, dst, bytes, got_out);
#endif
}

static void ldr_card_close(const z8_ai_loader_ops_t *ops, int32_t fd) {
    if (fd < 0) return;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->card_close) (void)ops->card_close(ops->user, fd);
#else
    (void)ops;
    (void)AI_FN(Z8_ROM_FN_CARD_CLOSE_VA, uint32_t (*)(int32_t))(fd);
#endif
}

static void ldr_dcache_civac_chunked(
    const z8_ai_loader_ops_t *ops,
    void                     *addr,
    uint32_t                  bytes
) {
    if (!addr || bytes == 0u) return;
    uintptr_t raw   = (uintptr_t)addr;
    uintptr_t start = raw & ~(uintptr_t)63u;
    uintptr_t end   = (raw + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uintptr_t span  = end - start;
    uint8_t  *cur   = (uint8_t *)start;

    while (span > 0u) {
        uint32_t chunk = (span > Z8_DCACHE_MAX_CHUNK_BYTES)
                       ? Z8_DCACHE_MAX_CHUNK_BYTES
                       : (uint32_t)span;
#ifdef Z8_AI_HUB_HOST_TEST
        if (ops && ops->dcache_civac) (void)ops->dcache_civac(ops->user, cur, chunk);
#else
        (void)ops;
        (void)AI_FN(Z8_ROM_FN_DCACHE_CIVAC_VA, int (*)(void *, uint32_t))(cur, chunk);
#endif
        cur  += chunk;
        span -= chunk;
    }
    ai_dsb_sy();
}

static int ldr_ipu_queues_empty(const z8_ai_loader_ops_t *ops, uint32_t *out_mask) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->ipu_queues_empty) return ops->ipu_queues_empty(ops->user, out_mask);
    if (out_mask) *out_mask = 0u;
    return 0;
#else
    (void)ops;
    const volatile uint64_t *qp = (const volatile uint64_t *)(uintptr_t)Z8_IPU_QUEUE_PENDING_VA;
    const volatile uint64_t *qi = (const volatile uint64_t *)(uintptr_t)Z8_IPU_QUEUE_INFLIGHT_VA;
    int p_empty = (qp[0] == Z8_IPU_QUEUE_PENDING_VA  && qp[1] == Z8_IPU_QUEUE_PENDING_VA)  ? 1 : 0;
    int i_empty = (qi[0] == Z8_IPU_QUEUE_INFLIGHT_VA && qi[1] == Z8_IPU_QUEUE_INFLIGHT_VA) ? 1 : 0;
    if (out_mask) {
        *out_mask = (p_empty ? 1u : 0u) | (i_empty ? 2u : 0u);
    }
    return (p_empty && i_empty) ? 1 : 0;
#endif
}

static int ldr_core2_mailbox_idle(const z8_ai_loader_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    return (ops && ops->core2_mailbox_idle) ? ops->core2_mailbox_idle(ops->user) : 0;
#else
    (void)ops;
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)Z8_DSP_CORE2_MAILBOX_VA;
    return (mb[0] == Z8_DSP_C2_MB_IDLE_W0 &&
            mb[1] == Z8_DSP_C2_MB_IDLE_W1 &&
            mb[2] == Z8_DSP_C2_MB_IDLE_W2 &&
            mb[3] == Z8_DSP_C2_MB_IDLE_W3) ? 1 : 0;
#endif
}

static void ldr_core2_hw_status(
    const z8_ai_loader_ops_t *ops,
    uint32_t                 *out_state,
    uint8_t                  *out_fw2,
    uint8_t                  *out_fault
) {
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->core2_hw_status) {
        ops->core2_hw_status(ops->user, out_state, out_fw2, out_fault);
        return;
    }
    *out_state = 0u; *out_fw2 = 0u; *out_fault = 1u;
#else
    (void)ops;
    *out_state = *(const volatile uint32_t *)(uintptr_t)Z8_DSP_CORE2_STATE_VA;
    *out_fw2   = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_CORE2_FW_LOADED_VA;
    *out_fault = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_LOADER_FAULT_VA;
#endif
}

static uint64_t ldr_now_us(const z8_ai_loader_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    return (ops && ops->now_us) ? ops->now_us(ops->user) : 0ULL;
#else
    (void)ops;
    return ai_bm_now_us();
#endif
}

static int ldr_is_true_safe_bypass(const z8_ai_loader_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    return (ops && ops->is_safe_bypass) ? ops->is_safe_bypass(ops->user) : 0;
#else
    (void)ops;
    const volatile uint32_t *ctrl = (const volatile uint32_t *)(uintptr_t)Z8_AI_NF_CTRL_VA;
    return (ctrl[0] == Z8_AI_NF_CTRL_MAGIC && ctrl[2] != 0u) ? 1 : 0;
#endif
}

static int ldr_is_standby_quiesce(const z8_ai_loader_ops_t *ops) {
#ifdef Z8_AI_HUB_HOST_TEST
    (void)ops;
    return 0;
#else
    (void)ops;
    return __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_AI_STANDBY_QUIESCE_VA,
                           __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
#endif
}

static int ldr_is_safe_bypass(const z8_ai_loader_ops_t *ops) {
    return (ldr_is_standby_quiesce(ops) || ldr_is_true_safe_bypass(ops)) ? 1 : 0;
}

Z8_L744_SEC static int ldr_ipu_reboot(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  expected_l744_size
) {
    volatile Z8IpuL744LockBlock *blk = hub ? ldr_l744_lock_ptr(hub) : (volatile Z8IpuL744LockBlock *)0;
    uint32_t pre_reapply = blk ? blk->reapply_count : 0u;
    int check_l744 = (blk && blk->magic == Z8_IPU_L744_LOCK_MAGIC &&
                      blk->active == 1u && expected_l744_size != 0u) ? 1 : 0;

#ifdef Z8_AI_HUB_HOST_TEST
    if (!ops || !ops->ipu_reboot) return 0;
    if (!ops->ipu_ready_flag) {
        return ops->ipu_reboot(ops->user);
    }
    *ops->ipu_ready_flag = 0u;
    ai_dsb_sy();
    if (!ops->ipu_reboot(ops->user)) {
        return 0;
    }
    uint64_t t0 = ldr_now_us(ops);
    for (uint32_t iter = 0u; iter < 100000u; ++iter) {
        if (*ops->ipu_ready_flag == 1u) {
            ai_dsb_sy();
            if (!check_l744) return 1;
            if (blk->reapply_count <= pre_reapply) return 0;
            if (!ops->ipu_dir6_entry) return 0;
            uint64_t e6 = *ops->ipu_dir6_entry;
            uint32_t off6 = (uint32_t)(e6 & 0xFFFFFFFFULL);
            uint32_t sz6  = (uint32_t)(e6 >> 32);
            return (off6 == Z8_IPU_PCNNP744_DRAM_OFFSET && sz6 == expected_l744_size) ? 1 : 0;
        }
        if (ops->ipu_reboot_poll_step) {
            ops->ipu_reboot_poll_step(ops->user);
        }
        uint64_t now = ldr_now_us(ops);
        if (now >= t0 && (now - t0) >= Z8_IPU_REBOOT_TIMEOUT_US) {
            return 0;
        }
    }
    return 0;
#else
    volatile uint8_t *ready_flag = (volatile uint8_t *)(uintptr_t)Z8_IPU_READY_FLAG_VA;
    *ready_flag = 0u;
    ai_dsb_sy();
    AI_FN(Z8_IPU_FN_SEND_REBOOT_VA, void (*)(void))();
    uint64_t t0 = ldr_now_us(ops);
    for (;;) {
        for (volatile uint32_t spin = 0u; spin < 256u; ++spin) {
            __asm__ volatile("yield" ::: "memory");
        }
        if (*ready_flag == 1u) {
            ai_dsb_sy();
            if (!check_l744) return 1;
            if (blk->reapply_count <= pre_reapply) return 0;
            uint64_t dir_va = *(const volatile uint64_t *)(uintptr_t)Z8_IPU_DIR_PTR_VA;
            if (dir_va == 0ULL) return 0;
            uint64_t e6 = *(const volatile uint64_t *)(uintptr_t)(dir_va + 0xAE8ULL);
            uint32_t off6 = (uint32_t)(e6 & 0xFFFFFFFFULL);
            uint32_t sz6  = (uint32_t)(e6 >> 32);
            return (off6 == Z8_IPU_PCNNP744_DRAM_OFFSET && sz6 == expected_l744_size) ? 1 : 0;
        }
        uint64_t now = ldr_now_us(ops);
        if (now >= t0 && (now - t0) >= Z8_IPU_REBOOT_TIMEOUT_US) {
            return 0;
        }
    }
#endif
}

static int ldr_check_true_quiesce_ex(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  req_flags,
    uint32_t                  check_rflags
) {
    uint32_t qmask = 0u;
    int ipu_ok = ldr_ipu_queues_empty(ops, &qmask);
    int c2_ok  = ldr_core2_mailbox_idle(ops);
    uint32_t combined = (qmask & 3u) | (c2_ok ? 4u : 0u);
    hub->last_quiesce_mask = combined;

    /* Complete pending Slot 35 quarantine release ONLY once late callback cleared
     * slot->req_in_flight (AIH1 reserved_tail[26]) AND Core 2 mailbox is idle. */
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (c2_ok && z8_ai_rg_c2_is_quarantined(rg)) {
        if (__atomic_load_n(&hub->reserved_tail[26], __ATOMIC_SEQ_CST) == 0u) {
            z8_ai_rg_c2_clear_quarantine(hub, rg, 1);
        }
    }

    if ((req_flags & Z8_AI_SFLAG_NEEDS_IPU_QUIESCE) != 0u && !ipu_ok) {
        return 0;
    }
    if ((req_flags & Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE) != 0u && !c2_ok) {
        return 0;
    }

    uint32_t rmask = check_rflags;
    if ((req_flags & Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE) != 0u) {
        rmask |= Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW;
    }
    if (rmask != 0u) {
        if (z8_ai_rg_count_active_readers(hub, rmask) != 0u) {
            return 0;
        }
    }
    return 1;
}

Z8_L744_SEC static int ldr_ipu_excl_acquire(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  req_flags,
    uint32_t                  check_rflags
) {
    ldr_assert_quiesce_gate(hub);
    if ((req_flags & Z8_AI_SFLAG_NEEDS_IPU_QUIESCE) != 0u) {
        ldr_ipu_excl_ensure_magic(hub);
        volatile Z8IpuL744LockBlock *blk = ldr_l744_lock_ptr(hub);
        __atomic_store_n(&blk->commit_in_progress, 1u, __ATOMIC_SEQ_CST);
        ai_dsb_sy();
    }
    Z8_CONC_INJECT(Z8_CONC_PT_LDR_BEFORE_EXCL_RECHECK, req_flags, check_rflags);
    if (!ldr_check_true_quiesce_ex(hub, ops, req_flags, check_rflags)) {
        ldr_ipu_excl_release(hub);
        return 0;
    }
    Z8_CONC_INJECT(Z8_CONC_PT_LDR_AFTER_EXCL_RECHECK, req_flags, check_rflags);
    return 1;
}

Z8_L744_SEC static int ldr_pre_live_write_verify(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  req_flags,
    uint32_t                  check_rflags,
    uint32_t                  inject_pt,
    uint32_t                  sid
) {
    Z8_CONC_INJECT(inject_pt, sid, req_flags);
    if (__atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST) == 0u ||
        !ldr_check_true_quiesce_ex(hub, ops, req_flags, check_rflags)) {
        volatile Z8AiResGuardState *rg = z8_ai_rg_state();
        uint32_t ab = __atomic_load_n(&rg->loader_busy_aborts, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->loader_busy_aborts, ab + 1u, __ATOMIC_RELAXED);
        ldr_ipu_excl_release(hub);
        hub->quiesce_streak = 0u;
        hub->quiesce_busy_waits++;
        return 0;
    }
    __atomic_store_n(&z8_ai_rg_state()->loader_partial_write, 1u, __ATOMIC_SEQ_CST);
    return 1;
}

/* ============================================================================
 * 5. Slot Capacity, Header & Payload Validation Rules (All 8 Canonical Slots)
 * ============================================================================ */

static uint32_t ldr_slot_max_payload(z8_ai_slot_id_t slot_id, uint32_t flags) {
    const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec(slot_id);
    if (sp) {
        return (flags & Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) ? sp->total_bytes : sp->body_bytes;
    }
    if (slot_id == Z8_AI_SLOT_FACENP || slot_id == Z8_AI_SLOT_BIRDNP) {
        return Z8_DSP_FACENP_MAX_BYTES;
    }
    if (slot_id == Z8_AI_SLOT_FACE_A1A) {
        return Z8_AI_FACE_A1A_SLOT_MAX_BYTES;
    }
    return Z8_AI_FACE_LAND5_SLOT_MAX_BYTES;
}

static uint32_t ldr_other_heap_slot_bytes(volatile const Z8AiHubState *hub, z8_ai_slot_id_t slot_id) {
    z8_ai_slot_id_t peer = (slot_id == Z8_AI_SLOT_FACE_A1A)
                         ? Z8_AI_SLOT_FACE_LAND5
                         : Z8_AI_SLOT_FACE_A1A;
    uint32_t st = hub->slots[peer].state;
    if (st == Z8_AI_SLOT_COMMITTED || st == Z8_AI_SLOT_WAITING_QUIESCE) {
        return hub->slots[peer].payload_bytes;
    }
    return 0u;
}

static void ldr_abort_active(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    z8_ai_err_code_t          err
) {
    if (hub->open_fd != 0xFFFFFFFFu) {
        ldr_card_close(ops, (int32_t)hub->open_fd);
        hub->open_fd = 0xFFFFFFFFu;
    }
    ldr_l744_free_stg(hub, ops);
    uint32_t prev_st = __atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE);
    uint32_t prev_staged = hub->payload_staged;
    if (prev_st == Z8_AI_LDR_WAIT_QUIESCE_L744) {
        if ((hub->slots[Z8_AI_SLOT_BIRD744].flags & Z8_AI_SFLAG_LARGE744_ACTIVE) == 0u) {
            hub->hub_flags &= ~Z8_AI_HUB_FLAG_LARGE744_LOCKED;
        }
    }
    uint32_t sid = __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE);
    if (sid == (uint32_t)Z8_AI_SLOT_BIRD744 && ai_path_is_bird_radar((const char *)hub->cur_path)) {
        ai_set_bird_radar_status(1, 0);
    }
    if (ai_slot_is_valid_id(sid)) {
        slot_set_state_err(hub, ops, sid, Z8_AI_SLOT_ERROR, (uint32_t)err, 1);
    }
    z8_diag_ev(Z8_DIAG_EV_LDR_ERR, (uint16_t)(sid & 0xFFFFu), (uint32_t)err, prev_st, prev_staged);
    ldr_stage_meta()->active = 0u;
    ldr_ipu_excl_release(hub);
    hub->last_err       = (uint32_t)err;
    __atomic_store_n(&hub->active_slot, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    hub->quiesce_streak = 0u;
    ldr_release_quiesce_to_idle(hub, 0);
}

static int ldr_validate_staged_payload(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  sid
) {
    uint32_t n = hub->payload_staged;
    uint64_t staging_va = 0ULL;
    uint32_t flags = 0u, target_offset = 0u, expected_crc32 = 0u;
    volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();

    if (sm->active && sm->slot_id == sid) {
        staging_va     = sm->staging_va;
        flags          = sm->flags;
        target_offset  = sm->target_offset;
        expected_crc32 = sm->expected_crc32;
    } else if (ai_slot_uses_legacy_desc(sid)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx(sid)];
        staging_va     = sd->staging_va;
        flags          = sd->flags;
        target_offset  = sd->target_offset;
        expected_crc32 = sd->expected_crc32;
    } else {
        volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
        if (!ext) return (int)Z8_AI_ERR_STAGING_UNAVAIL;
        volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
        staging_va     = ext->staging_va;
        flags          = ed->flags;
        target_offset  = ed->target_offset;
        expected_crc32 = ed->expected_crc32;
    }

    const uint8_t *buf = (const uint8_t *)(uintptr_t)staging_va;

    /* 1. Exact/bounded size validation */
    if (hub->has_manifest) {
        if (n != hub->cur_manifest.payload_bytes) {
            hub->size_rejects++;
            return (int)Z8_AI_ERR_SIZE_MISMATCH;
        }
    }

    const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec((z8_ai_slot_id_t)sid);
    if (sp) {
        if ((flags & Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) != 0u) {
            uint32_t unaligned_tot = (uint32_t)sp->hdr_bytes + sp->body_bytes;
            if ((n != sp->total_bytes && n != unaligned_tot) ||
                target_offset != 0u ||
                n > sp_slot_bytes(sp) ||
                n > Z8_IPU_STAGING_SLOT13_BYTES) {
                hub->size_rejects++;
                return (int)Z8_AI_ERR_SIZE_MISMATCH;
            }
            if (ai_rd_u32_le(buf) != Z8_AI_MAGIC_PCNNP_LO ||
                ai_rd_u32_le(buf + 4u) != Z8_AI_MAGIC_PCNNP_HI) {
                return (int)Z8_AI_ERR_BAD_MAGIC;
            }
        } else {
            if (n != sp->body_bytes ||
                target_offset != (uint32_t)sp->hdr_bytes ||
                (target_offset + n) > sp_slot_bytes(sp) ||
                n > Z8_IPU_STAGING_SLOT13_BYTES) {
                hub->size_rejects++;
                return (int)Z8_AI_ERR_SIZE_MISMATCH;
            }
        }
        if (hub->has_manifest && hub->cur_manifest.payload_magic != 0u) {
            if (ai_rd_u32_le(buf) != hub->cur_manifest.payload_magic) {
                return (int)Z8_AI_ERR_BAD_MAGIC;
            }
        }
    } else if (sid == Z8_AI_SLOT_FACENP) {
        if (target_offset < Z8_DSP_FACENP_LOAD_OFFSET ||
            n < (uint32_t)sizeof(Z8FaceNpHeader) ||
            n > Z8_DSP_FACENP_MAX_BYTES ||
            (target_offset + n) > Z8_DSP_QDATA_SLOT3_BYTES) {
            hub->size_rejects++;
            return (int)Z8_AI_ERR_SIZE_MISMATCH;
        }
        if (!hub->has_manifest || hub->cur_manifest.payload_magic == 0u ||
            hub->cur_manifest.payload_magic == Z8_AI_MAGIC_FACENP) {
            if (ai_rd_u32_le(buf) != Z8_AI_MAGIC_FACENP ||
                z8_facenp_validate_container(buf, n) != Z8_FACENP_OK) {
                return (int)Z8_AI_ERR_BAD_MAGIC;
            }
        } else if (hub->cur_manifest.payload_magic == Z8_AI_MAGIC_NEUPRO_REG) {
            if (ai_rd_u32_le(buf + 0x3Cu) != Z8_AI_MAGIC_NEUPRO_REG ||
                ai_rd_u32_le(buf + 0x34u) != n) {
                return (int)Z8_AI_ERR_BAD_MAGIC;
            }
        }
    } else if (sid == (uint32_t)Z8_AI_SLOT_BIRDNP) {
        if (target_offset < Z8_DSP_FACENP_LOAD_OFFSET ||
            n < (uint32_t)sizeof(Z8BirdNpHeader) ||
            n > Z8_DSP_FACENP_MAX_BYTES ||
            (target_offset + n) > Z8_DSP_QDATA_SLOT3_BYTES) {
            hub->size_rejects++;
            return (int)Z8_AI_ERR_SIZE_MISMATCH;
        }
        if (ai_rd_u32_le(buf) != Z8_AI_MAGIC_BIRDNP ||
            z8_birdnp_validate_container(buf, n) != Z8_BIRDNP_OK) {
            return (int)Z8_AI_ERR_BAD_MAGIC;
        }
    } else {
        uint32_t other   = ldr_other_heap_slot_bytes(hub, (z8_ai_slot_id_t)sid);
        uint32_t slot_hi = (sid == Z8_AI_SLOT_FACE_A1A)
                         ? Z8_AI_FACE_A1A_SLOT_MAX_BYTES
                         : Z8_AI_FACE_LAND5_SLOT_MAX_BYTES;
        if (n < 64u || n > slot_hi || (n + other) > Z8_AI_FACE_A1A_MAX_BYTES) {
            hub->size_rejects++;
            return (int)Z8_AI_ERR_HEAP_LIMIT;
        }
        uint32_t exp_magic = (sid == Z8_AI_SLOT_FACE_A1A)
                           ? Z8_AI_MAGIC_FACE_A1A
                           : Z8_AI_MAGIC_LAND5;
        if (hub->has_manifest && hub->cur_manifest.payload_magic != 0u) {
            exp_magic = hub->cur_manifest.payload_magic;
        }
        if (ai_rd_u32_le(buf) != exp_magic) {
            return (int)Z8_AI_ERR_BAD_MAGIC;
        }
    }

    /* 2. Final IEEE 802.3 CRC32 verification BEFORE touching live IPU/DSP/heap pool!
     * Stage CRC/sizes in shadow metadata; never mutate a live COMMITTED descriptor before quiesce. */
    uint32_t final_crc = z8_ai_crc32_final(hub->running_crc32);
    sm->computed_crc32 = final_crc;
    sm->file_bytes     = hub->bytes_read;
    sm->payload_bytes  = n;
    if (ai_slot_uses_legacy_desc(sid)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx(sid)];
        if (__atomic_load_n(&sd->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            sd->computed_crc32 = final_crc;
        }
    } else {
        volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
        if (ext) {
            volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
            if (__atomic_load_n(&ed->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
                ed->computed_crc32 = final_crc;
            }
        }
    }
    if (expected_crc32 != 0u && final_crc != expected_crc32) {
        hub->crc_rejects++;
        return (int)Z8_AI_ERR_CRC_MISMATCH;
    }

    if (ai_slot_uses_legacy_desc(sid)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx(sid)];
        if (__atomic_load_n(&sd->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            sd->file_bytes    = hub->bytes_read;
            sd->payload_bytes = n;
        }
    } else {
        volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
        if (ext) {
            volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
            if (__atomic_load_n(&ed->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
                ed->payload_bytes = n;
            }
        }
    }
    return (int)Z8_AI_ERR_OK;
}

/* ============================================================================
 * 6. Public Hub Init, Job Start, Rollback Request & Stepwise State Machine
 * ============================================================================ */

int z8_ai_hub_init(
    volatile Z8AiHubState *hub,
    void                  *bounce_buf_64k,
    uint32_t               bounce_bytes
) {
    if (!hub || !bounce_buf_64k || bounce_bytes < Z8_AI_DMA_BOUNCE_BYTES) {
        return -(int)Z8_AI_ERR_BAD_ARG;
    }
    if (((uintptr_t)bounce_buf_64k & 63u) != 0u) {
        return -(int)Z8_AI_ERR_BOUNCE_UNALIGNED;
    }
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    if (!ai_bm_in_uncached_ram((uint64_t)(uintptr_t)bounce_buf_64k, bounce_bytes)) {
        return -(int)Z8_AI_ERR_BOUNCE_UNALIGNED;
    }
#endif

    ai_zero_bytes((void *)(uintptr_t)hub, (uint32_t)sizeof(*hub));
    ai_zero_bytes((void *)(uintptr_t)ldr_stage_meta(), (uint32_t)sizeof(Z8AiLoaderStageMeta));
    z8_ai_rg_reset_all(z8_ai_rg_state());
    hub->version             = Z8_AI_HUB_VERSION;
    hub->loader_state        = Z8_AI_LDR_IDLE;
    hub->active_slot         = 0xFFFFFFFFu;
    hub->open_fd             = 0xFFFFFFFFu;
    hub->max_chunks_per_step = Z8_AI_MAX_CHUNKS_PER_STEP;
    hub->quiesce_required    = Z8_AI_DEFAULT_QUIESCE_CHECKS;
    hub->bounce_buf_va       = (uint64_t)(uintptr_t)bounce_buf_64k;
    hub->bounce_buf_bytes    = Z8_AI_DMA_BOUNCE_BYTES;
    hub->snap_rgb_slot_idx   = 0xFFFFFFFFu;

    for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT; ++i) {
        hub->slots[i].slot_id = i;
        hub->slots[i].state   = Z8_AI_SLOT_EMPTY;
    }
    hub->slots[Z8_AI_SLOT_BIRD744].flags =
        Z8_AI_SFLAG_HAS_ROM_BACKUP | Z8_AI_SFLAG_NEEDS_IPU_QUIESCE | Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE;
    hub->slots[Z8_AI_SLOT_FACENP].flags = Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE;

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    z8_ai_ext_slots_init((volatile Z8AiExtSlotsState *)(uintptr_t)Z8_AI_EXT_SLOTS_VA);
#endif

    ai_dmb_ishst();
    __atomic_store_n(&hub->magic, Z8_AI_HUB_MAGIC, __ATOMIC_RELEASE);
    return 0;
}

int z8_ai_loader_start_slot(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    z8_ai_slot_id_t           slot_id,
    char                      drive_letter,
    uint32_t                  expected_crc32,
    uint32_t                  flags
) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC || !ai_slot_is_valid_id((uint32_t)slot_id)) {
        return -(int)Z8_AI_ERR_BAD_ARG;
    }
    if (hub->bounce_buf_va == 0ULL || (hub->bounce_buf_va & 63ULL) != 0ULL) {
        return -(int)Z8_AI_ERR_BOUNCE_UNALIGNED;
    }
    if (__atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE) != Z8_AI_LDR_IDLE) {
        return -(int)Z8_AI_ERR_BUSY;
    }
    if (ldr_is_safe_bypass(ops) || hub->safe_rollback_latched != 0u) {
        return -(int)Z8_AI_ERR_QUIESCE_ABORT;
    }
    if (ldr_l744_is_locked(hub) &&
        slot_id != Z8_AI_SLOT_BIRD744 &&
        z8_ai_slot_is_ipu(slot_id)) {
        slot_set_state_err(hub, ops, (uint32_t)slot_id, Z8_AI_SLOT_ERROR,
                           (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL, 1);
        hub->last_err = (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL;
        return -(int)Z8_AI_ERR_STAGING_UNAVAIL;
    }

    volatile Z8AiExtSlotsState *ext = (volatile Z8AiExtSlotsState *)0;
    if (!ai_slot_uses_legacy_desc((uint32_t)slot_id)) {
        ext = ai_get_ext_slots(ops);
        if (!ext) {
            hub->last_err = (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL;
            return -(int)Z8_AI_ERR_STAGING_UNAVAIL;
        }
    }

    uint64_t tgt_va = 0ULL, stg_va = 0ULL, rom_va = 0ULL;
    uint32_t rom_bytes = 0u;
    int resolved = 0;
#ifdef Z8_AI_HUB_HOST_TEST
    if (ops && ops->resolve_slot_mem) {
        resolved = ops->resolve_slot_mem(ops->user, slot_id, &tgt_va, &stg_va, &rom_va, &rom_bytes);
    }
#else
    resolved = ai_bm_resolve_slot_mem(hub, slot_id, &tgt_va, &stg_va, &rom_va, &rom_bytes);
#endif
    if (ldr_l744_is_locked(hub) &&
        slot_id != Z8_AI_SLOT_BIRD744 &&
        (stg_va == Z8_IPU_STAGING_SLOT13_VA || tgt_va == Z8_IPU_PCNNP754_DRAM_VA)) {
        slot_set_state_err(hub, ops, (uint32_t)slot_id, Z8_AI_SLOT_ERROR,
                           (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL, 1);
        hub->last_err = (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL;
        return -(int)Z8_AI_ERR_STAGING_UNAVAIL;
    }
    if (!resolved || tgt_va == 0ULL || stg_va == 0ULL || tgt_va == stg_va) {
        slot_set_state_err(hub, ops, (uint32_t)slot_id, Z8_AI_SLOT_ERROR,
                           (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL, 1);
        hub->last_err = (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL;
        return -(int)Z8_AI_ERR_STAGING_UNAVAIL;
    }

    const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec(slot_id);
    uint32_t init_flags = flags;
    uint32_t init_off   = 0u;
    if (sp) {
        init_flags |= Z8_AI_SFLAG_HAS_ROM_BACKUP | Z8_AI_SFLAG_NEEDS_IPU_QUIESCE |
                      Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE;
        init_off = (flags & Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) ? 0u : sp->hdr_bytes;
    } else if (slot_id == Z8_AI_SLOT_FACENP || slot_id == Z8_AI_SLOT_BIRDNP) {
        init_flags &= ~Z8_AI_SFLAG_NEEDS_IPU_QUIESCE;
        init_flags |= Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE;
        init_off = Z8_DSP_FACENP_LOAD_OFFSET;
    }

    volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
    sm->target_va        = tgt_va;
    sm->staging_va       = stg_va;
    sm->rom_backup_va    = rom_va;
    sm->rom_backup_bytes = rom_bytes;
    sm->expected_crc32   = expected_crc32;
    sm->computed_crc32   = 0u;
    sm->target_offset    = init_off;
    sm->flags            = init_flags;
    sm->file_bytes       = 0u;
    sm->payload_bytes    = 0u;
    sm->model_version    = 0u;
    sm->slot_id          = (uint32_t)slot_id;
    sm->active           = 1u;

    /* Never overwrite a live COMMITTED descriptor before quiesce! Only mirror into
     * inactive descriptors; live slots are published atomically inside ldr_execute_commit. */
    if (ai_slot_uses_legacy_desc((uint32_t)slot_id)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx((uint32_t)slot_id)];
        if (__atomic_load_n(&sd->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            sd->target_va        = tgt_va;
            sd->staging_va       = stg_va;
            sd->rom_backup_va    = rom_va;
            sd->rom_backup_bytes = rom_bytes;
            sd->expected_crc32   = expected_crc32;
            sd->computed_crc32   = 0u;
            sd->target_offset    = init_off;
            sd->last_err         = (uint32_t)Z8_AI_ERR_OK;
            sd->rollback_pending = 0u;
            sd->flags            = init_flags;
            __atomic_store_n(&sd->state, Z8_AI_SLOT_STAGING, __ATOMIC_RELEASE);
        }
    } else {
        volatile Z8AiExtSlotDesc *ed = &ext->slots[(uint32_t)slot_id - Z8_AI_EXT_SLOT_BASE];
        ext->staging_va      = stg_va;
        if (__atomic_load_n(&ed->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            ed->slot_id          = (uint32_t)slot_id;
            ed->model_id         = sp ? (uint32_t)sp->model_id : 0u;
            ed->target_va        = tgt_va;
            ed->rom_backup_va    = rom_va;
            ed->expected_crc32   = expected_crc32;
            ed->computed_crc32   = 0u;
            ed->target_offset    = init_off;
            ed->last_err         = (uint8_t)Z8_AI_ERR_OK;
            ed->rollback_pending = 0u;
            ed->flags            = init_flags;
            __atomic_store_n(&ed->state, Z8_AI_SLOT_STAGING, __ATOMIC_RELEASE);
        }
    }

    char path[64];
    ai_make_slot_path(path, drive_letter, slot_id);
    for (uint32_t i = 0u; i < 64u; ++i) {
        hub->cur_path[i] = path[i];
    }
    ai_zero_bytes((void *)(uintptr_t)&hub->cur_manifest, (uint32_t)sizeof(hub->cur_manifest));

    hub->drive_letter   = (uint32_t)(uint8_t)path[0];
    __atomic_store_n(&hub->active_slot, (uint32_t)slot_id, __ATOMIC_RELEASE);
    hub->open_fd        = 0xFFFFFFFFu;
    hub->bytes_read     = 0u;
    hub->payload_staged = 0u;
    hub->running_crc32  = 0xFFFFFFFFu;
    hub->has_manifest   = 0u;
    hub->hdr_parsed     = 0u;
    hub->hdr_skip_rem   = 0u;
    hub->quiesce_streak = 0u;
    hub->pending_flags  = flags;
    hub->last_err       = (uint32_t)Z8_AI_ERR_OK;

    ai_dmb_ishst();
    __atomic_store_n(&hub->loader_state, Z8_AI_LDR_OPENING, __ATOMIC_SEQ_CST);
    return 0;
}

int z8_ai_loader_request_rollback(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return -(int)Z8_AI_ERR_BAD_ARG;
    }

    if (hub->open_fd != 0xFFFFFFFFu) {
        ldr_card_close(ops, (int32_t)hub->open_fd);
        hub->open_fd = 0xFFFFFFFFu;
    }
    ldr_l744_free_stg(hub, ops);

    uint32_t need_quiesce_rollback = 0u;
    for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT; ++i) {
        volatile Z8AiSlotDesc *sd = &hub->slots[i];
        if (sd->state == Z8_AI_SLOT_COMMITTED || sd->state == Z8_AI_SLOT_ROLLING_BACK) {
            if (i == (uint32_t)Z8_AI_SLOT_BIRD744 &&
                ((sd->flags & Z8_AI_SFLAG_LARGE744_ACTIVE) != 0u || ldr_l744_is_locked(hub))) {
                ldr_l744_lock_ptr(hub)->active = 0u;
                ai_dsb_sy();
            }
            sd->rollback_pending = 1u;
            sd->state            = Z8_AI_SLOT_ROLLING_BACK;
            need_quiesce_rollback++;
        } else if (sd->state == Z8_AI_SLOT_STAGING || sd->state == Z8_AI_SLOT_WAITING_QUIESCE) {
            if (i == (uint32_t)Z8_AI_SLOT_BIRD744 &&
                (sd->flags & Z8_AI_SFLAG_LARGE744_ACTIVE) == 0u) {
                hub->hub_flags &= ~Z8_AI_HUB_FLAG_LARGE744_LOCKED;
            }
            sd->rollback_pending = 0u;
            sd->state            = Z8_AI_SLOT_EMPTY;
        }
    }

    volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
    if (ext) {
        for (uint32_t i = 0u; i < Z8_AI_EXT_SLOT_COUNT; ++i) {
            volatile Z8AiExtSlotDesc *ed = &ext->slots[i];
            if (ed->state == Z8_AI_SLOT_COMMITTED || ed->state == Z8_AI_SLOT_ROLLING_BACK) {
                ed->rollback_pending = 1u;
                ed->state            = Z8_AI_SLOT_ROLLING_BACK;
                need_quiesce_rollback++;
            } else if (ed->state == Z8_AI_SLOT_STAGING || ed->state == Z8_AI_SLOT_WAITING_QUIESCE) {
                ed->rollback_pending = 0u;
                ed->state            = Z8_AI_SLOT_EMPTY;
            }
        }
    }

    uint32_t packed_slots = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        packed_slots |= (hub->slots[i].state & 0xFu) << (i * 4u);
    }
    if (ext) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            packed_slots |= (ext->slots[i].state & 0xFu) << (16u + i * 4u);
        }
    }
    z8_diag_ev_ldr_rollback(need_quiesce_rollback, packed_slots, hub->rollback_total);

    ldr_stage_meta()->active   = 0u;
    /* Fix H7 at source: never latch safe_rollback_latched=1 in IDLE when nothing needed rollback
     * unless true SAFE.FLAG / NO_CARD bypass is actively asserted! */
    if (need_quiesce_rollback > 0u || ldr_is_true_safe_bypass(ops)) {
        hub->safe_rollback_latched = 1u;
    }
    __atomic_store_n(&hub->active_slot, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    hub->quiesce_streak        = 0u;

    if (need_quiesce_rollback > 0u) {
        ldr_assert_quiesce_gate(hub);
        (void)z8_ai_rg_bump_epoch(hub);
        __atomic_store_n(&hub->loader_state, Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK, __ATOMIC_SEQ_CST);
        return (int)need_quiesce_rollback;
    }

    /* A cancelled first commit can already hold the loader gate. */
    ldr_ipu_excl_release(hub);
    ldr_release_quiesce_to_idle(hub, 0);
    return 0;
}

static __attribute__((noinline)) z8_ai_step_rc_t ldr_execute_commit(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    uint32_t sid = __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE);
    if (!ai_slot_is_valid_id(sid)) {
        ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_ARG);
        return Z8_AI_STEP_REJECTED_ERROR;
    }

    volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
    int use_sm = (sm->active && sm->slot_id == sid) ? 1 : 0;
    uint64_t tgt_va = 0ULL, stg_va = 0ULL;
    uint32_t off = 0u, len = 0u, flg = 0u;
    volatile Z8AiExtSlotsState *ext = (volatile Z8AiExtSlotsState *)0;

    if (!ai_slot_uses_legacy_desc(sid)) {
        ext = ai_get_ext_slots(ops);
        if (!ext) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_STAGING_UNAVAIL);
            return Z8_AI_STEP_REJECTED_ERROR;
        }
    }
    if (use_sm) {
        tgt_va = sm->target_va;
        stg_va = sm->staging_va;
        off    = sm->target_offset;
        len    = sm->payload_bytes;
        flg    = sm->flags;
    } else if (ai_slot_uses_legacy_desc(sid)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx(sid)];
        tgt_va = sd->target_va;
        stg_va = sd->staging_va;
        off    = sd->target_offset;
        len    = sd->payload_bytes;
        flg    = sd->flags;
    } else {
        volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
        tgt_va = ed->target_va;
        stg_va = ext->staging_va;
        off    = ed->target_offset;
        len    = ed->payload_bytes;
        flg    = ed->flags;
    }

    uint32_t check_rf = ldr_slot_rflags(sid, flg);
    if (!ldr_pre_live_write_verify(hub, ops, flg, check_rf,
                                   (uint32_t)Z8_CONC_PT_LDR_BEFORE_LIVE_WRITE, sid)) {
        return Z8_AI_STEP_WAITING_QUIESCE;
    }

    uint8_t       *dst = (uint8_t *)(uintptr_t)(tgt_va + (uint64_t)off);
    const uint8_t *src = (const uint8_t *)(uintptr_t)stg_va;

    uint64_t t0 = ldr_now_us(ops);
    ai_copy_bytes_fast(dst, src, len);
    if (sid == (uint32_t)Z8_AI_SLOT_FACE_LAND5 ||
        sid == (uint32_t)Z8_AI_SLOT_FACE_A1A   ||
        sid == (uint32_t)Z8_AI_SLOT_FACENP     ||
        sid == (uint32_t)Z8_AI_SLOT_BIRDNP) {
        ai_dsb_sy();
        ldr_dcache_civac_chunked(ops, (void *)ai_to_cached_va((uintptr_t)dst), len);
    } else {
        ldr_dcache_civac_chunked(ops, dst, len);
    }
    uint64_t t1 = ldr_now_us(ops);

    /* Publish quiesced descriptor metadata AFTER live DRAM write while 0 readers are active! */
    if (ai_slot_uses_legacy_desc(sid)) {
        volatile Z8AiSlotDesc *sd = &hub->slots[ai_slot_legacy_idx(sid)];
        if (use_sm) {
            sd->target_va        = sm->target_va;
            sd->staging_va       = sm->staging_va;
            sd->rom_backup_va    = sm->rom_backup_va;
            sd->rom_backup_bytes = sm->rom_backup_bytes;
            sd->expected_crc32   = sm->expected_crc32;
            sd->computed_crc32   = sm->computed_crc32;
            sd->target_offset    = sm->target_offset;
            sd->file_bytes       = sm->file_bytes;
            sd->payload_bytes    = sm->payload_bytes;
            sd->flags            = sm->flags;
            if (hub->has_manifest) sd->model_version = sm->model_version;
            sd->rollback_pending = 0u;
        }
        sd->last_commit_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
        sd->commit_count++;
        sd->last_err = (uint32_t)Z8_AI_ERR_OK;
    } else {
        volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
        if (use_sm) {
            const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec((z8_ai_slot_id_t)sid);
            ed->slot_id          = sid;
            ed->model_id         = sp ? (uint32_t)sp->model_id : 0u;
            ed->target_va        = sm->target_va;
            ed->rom_backup_va    = sm->rom_backup_va;
            ed->expected_crc32   = sm->expected_crc32;
            ed->computed_crc32   = sm->computed_crc32;
            ed->target_offset    = sm->target_offset;
            ed->payload_bytes    = sm->payload_bytes;
            ed->flags            = sm->flags;
            ed->rollback_pending = 0u;
        }
        if (ed->commit_count < 255u) ed->commit_count++;
        ed->last_err = (uint8_t)Z8_AI_ERR_OK;
    }
    sm->active = 0u;

    if (z8_ai_slot_is_ipu((z8_ai_slot_id_t)sid)) {
        if ((flg & Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT) != 0u) {
            if (ldr_ipu_reboot(hub, ops, 0u)) {
                hub->ipu_reboots++;
            }
        }
        ldr_ipu_excl_release(hub);
    }

    slot_set_state_err(hub, ops, sid, Z8_AI_SLOT_COMMITTED, (uint32_t)Z8_AI_ERR_OK, 0);
    hub->commit_total++;
    {
        uint32_t ccrc = ai_slot_uses_legacy_desc(sid)
                      ? hub->slots[ai_slot_legacy_idx(sid)].computed_crc32
                      : (ext ? ext->slots[sid - Z8_AI_EXT_SLOT_BASE].computed_crc32 : 0u);
        uint32_t cms = (t1 >= t0) ? (uint32_t)((t1 - t0) / 1000u) : 0u;
        z8_diag_ev(Z8_DIAG_EV_LDR_COMMIT, (uint16_t)(sid & 0xFFFFu), len, ccrc, cms);
    }
    __atomic_store_n(&hub->active_slot, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    hub->quiesce_streak = 0u;
    ldr_release_quiesce_to_idle(hub, 1);
    return Z8_AI_STEP_COMMITTED;
}

static int ldr_rollback_one_ipu(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    const z8_ipu_pcnnp_spec_t *sp,
    uint64_t                  target_va,
    uint64_t                  rom_backup_va,
    uint32_t                  target_offset,
    uint32_t                  payload_bytes,
    uint32_t                  rom_backup_bytes,
    uint32_t                  flags,
    uint32_t                 *out_crc32
) {
    if (rom_backup_va == 0ULL || target_va == 0ULL || !sp) {
        return 0;
    }
    uint32_t restore_off = target_offset;
    uint32_t restore_len = payload_bytes;
    if (restore_len == 0u || (restore_off + restore_len) > sp_slot_bytes(sp)) {
        restore_off = 0u;
        restore_len = (rom_backup_bytes != 0u) ? rom_backup_bytes : sp->total_bytes;
    }
    uint8_t       *dst = (uint8_t *)(uintptr_t)(target_va + (uint64_t)restore_off);
    const uint8_t *rom = (const uint8_t *)(uintptr_t)(rom_backup_va + (uint64_t)restore_off);

    ai_copy_bytes_fast(dst, rom, restore_len);
    ldr_dcache_civac_chunked(ops, dst, restore_len);

    uint32_t rom_crc = z8_ai_crc32_buf(rom, restore_len);
    uint32_t dst_crc = z8_ai_crc32_buf(dst, restore_len);
    *out_crc32 = dst_crc;
    if (rom_crc != dst_crc) {
        return 0;
    }
    if ((flags & Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT) != 0u) {
        if (ldr_ipu_reboot(hub, ops, 0u)) {
            hub->ipu_reboots++;
        }
    }
    return 1;
}

Z8_L744_SEC static int ldr_l744_restore_744_and_754(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                 *out_744_crc
) {
    volatile Z8IpuL744LockBlock *blk = ldr_l744_lock_ptr(hub);
    blk->active = 0u;
    ai_dsb_sy();

    volatile Z8AiSlotDesc *sd = &hub->slots[Z8_AI_SLOT_BIRD744];
    const z8_ipu_pcnnp_spec_t *sp744 = ai_find_ipu_spec(Z8_AI_SLOT_BIRD744);
    const z8_ipu_pcnnp_spec_t *sp754 = ai_find_ipu_spec(Z8_AI_SLOT_AIRPLANE754);

    int ok744 = 0;
    if (sp744 && sd->target_va != 0ULL && sd->rom_backup_va != 0ULL) {
        uint32_t len744 = (sd->rom_backup_bytes != 0u && sd->rom_backup_bytes <= Z8_IPU_PCNNP744_SLOT_BYTES)
                        ? sd->rom_backup_bytes : Z8_IPU_PCNNP744_SLOT_BYTES;
        uint8_t       *dst = (uint8_t *)(uintptr_t)sd->target_va;
        const uint8_t *rom = (const uint8_t *)(uintptr_t)sd->rom_backup_va;
        ai_copy_bytes_fast(dst, rom, len744);
        ldr_dcache_civac_chunked(ops, dst, len744);
        uint32_t rcrc = z8_ai_crc32_buf(rom, len744);
        uint32_t dcrc = z8_ai_crc32_buf(dst, len744);
        if (out_744_crc) *out_744_crc = dcrc;
        ok744 = (rcrc == dcrc) ? 1 : 0;
    }

    int ok754 = 0;
    if (sp754) {
        uint64_t tgt754 = 0ULL, stg754 = 0ULL, rom754 = 0ULL;
        (void)stg754;
        uint32_t rom754_bytes = 0u;
        int res754 = 0;
#ifdef Z8_AI_HUB_HOST_TEST
        if (ops && ops->resolve_slot_mem) {
            res754 = ops->resolve_slot_mem(ops->user, Z8_AI_SLOT_AIRPLANE754,
                                           &tgt754, &stg754, &rom754, &rom754_bytes);
        }
#else
        tgt754 = Z8_IPU_PCNNP754_DRAM_VA;
        rom754 = Z8_IPU_PCNNP754_ROM_VA;
        rom754_bytes = Z8_IPU_PCNNP754_SLOT_BYTES;
        res754 = 1;
#endif
        if (res754 && tgt754 != 0ULL && rom754 != 0ULL) {
            uint32_t len754 = (rom754_bytes != 0u && rom754_bytes <= Z8_IPU_PCNNP754_SLOT_BYTES)
                            ? rom754_bytes : Z8_IPU_PCNNP754_SLOT_BYTES;
            uint8_t       *dst754 = (uint8_t *)(uintptr_t)tgt754;
            const uint8_t *src754 = (const uint8_t *)(uintptr_t)rom754;
            ai_copy_bytes_fast(dst754, src754, len754);
            ldr_dcache_civac_chunked(ops, dst754, len754);
            ok754 = (z8_ai_crc32_buf(src754, len754) == z8_ai_crc32_buf(dst754, len754)) ? 1 : 0;
        }
    }

    ldr_l744_set_754_loaded(1u);
    hub->hub_flags &= ~Z8_AI_HUB_FLAG_LARGE744_LOCKED;
    sd->flags      &= ~Z8_AI_SFLAG_LARGE744_ACTIVE;
    ai_dsb_sy();
    return (ok744 && ok754) ? 1 : 0;
}

Z8_L744_SEC static z8_ai_step_rc_t ldr_l744_stage_chunk(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    const uint8_t            *src,
    uint32_t                  pay_len
) {
    if (hub->payload_staged == 0u) {
        if (pay_len < 8u ||
            ai_rd_u32_le(src) != Z8_AI_MAGIC_PCNNP_LO ||
            ai_rd_u32_le(src + 4u) != Z8_AI_MAGIC_PCNNP_HI) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_MAGIC);
            return Z8_AI_STEP_REJECTED_ERROR;
        }
        uint32_t alloc_bytes = Z8_IPU_PCNNP744_LARGE_MAX_BYTES;
        if (hub->has_manifest && hub->cur_manifest.payload_bytes > 0u) {
            if (hub->cur_manifest.payload_bytes > Z8_IPU_PCNNP744_LARGE_MAX_BYTES) {
                hub->size_rejects++;
                ldr_abort_active(hub, ops, Z8_AI_ERR_SIZE_MISMATCH);
                return Z8_AI_STEP_REJECTED_ERROR;
            }
            alloc_bytes = (hub->cur_manifest.payload_bytes + 31u) & ~31u;
            if (alloc_bytes > Z8_IPU_PCNNP744_LARGE_MAX_BYTES) {
                hub->size_rejects++;
                ldr_abort_active(hub, ops, Z8_AI_ERR_SIZE_MISMATCH);
                return Z8_AI_STEP_REJECTED_ERROR;
            }
        }
        void *raw = ldr_heap_alloc(ops, alloc_bytes);
        uint64_t va = (uint64_t)(uintptr_t)raw;
        if (!raw || !ldr_l744_stg_va_valid(hub, va, alloc_bytes)) {
            if (raw) ldr_heap_free(ops, raw);
            ldr_abort_active(hub, ops, Z8_AI_ERR_NO_MEM);
            return Z8_AI_STEP_REJECTED_ERROR;
        }
        ldr_l744_set_stg(hub, va, alloc_bytes);
    }

    uint64_t stg_va  = ldr_l744_get_stg_va(hub);
    uint32_t stg_cap = hub->snap_reserved[8];
    if (stg_va == 0ULL ||
        hub->payload_staged > stg_cap ||
        pay_len > (stg_cap - hub->payload_staged) ||
        (hub->payload_staged + pay_len) > Z8_IPU_PCNNP744_LARGE_MAX_BYTES) {
        hub->size_rejects++;
        ldr_abort_active(hub, ops, Z8_AI_ERR_SIZE_MISMATCH);
        return Z8_AI_STEP_REJECTED_ERROR;
    }

    ai_copy_bytes_fast((uint8_t *)(uintptr_t)stg_va + hub->payload_staged, src, pay_len);
    hub->running_crc32 = z8_ai_crc32_update(hub->running_crc32, src, pay_len);
    hub->payload_staged += pay_len;
    return Z8_AI_STEP_IN_PROGRESS;
}

Z8_L744_SEC static z8_ai_step_rc_t ldr_l744_pass1_finish(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    volatile Z8AiSlotDesc *sd = &hub->slots[Z8_AI_SLOT_BIRD744];
    uint32_t n = hub->payload_staged;
    uint32_t aligned = (n + 31u) & ~31u;
    uint64_t stg_va  = ldr_l744_get_stg_va(hub);
    uint32_t stg_cap = hub->snap_reserved[8];

    if (hub->has_manifest && n != hub->cur_manifest.payload_bytes) {
        hub->size_rejects++;
        ldr_abort_active(hub, ops, Z8_AI_ERR_SIZE_MISMATCH);
        return Z8_AI_STEP_REJECTED_ERROR;
    }
    if (stg_va == 0ULL || n > stg_cap ||
        n <= Z8_IPU_PCNNP744_HDR_BYTES ||
        n > Z8_IPU_PCNNP744_LARGE_MAX_BYTES ||
        aligned > Z8_IPU_PCNNP744_LARGE_MAX_BYTES ||
        (Z8_IPU_PCNNP744_DRAM_OFFSET + aligned) > Z8_IPU_L744_MAX_END_OFFSET) {
        hub->size_rejects++;
        ldr_abort_active(hub, ops, Z8_AI_ERR_SIZE_MISMATCH);
        return Z8_AI_STEP_REJECTED_ERROR;
    }

    const uint8_t *stg = (const uint8_t *)(uintptr_t)stg_va;
    if (ai_rd_u32_le(stg) != Z8_AI_MAGIC_PCNNP_LO ||
        ai_rd_u32_le(stg + 4u) != Z8_AI_MAGIC_PCNNP_HI) {
        ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_MAGIC);
        return Z8_AI_STEP_REJECTED_ERROR;
    }

    volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
    int use_sm = (sm->active && sm->slot_id == (uint32_t)Z8_AI_SLOT_BIRD744) ? 1 : 0;
    uint32_t exp_crc   = use_sm ? sm->expected_crc32 : sd->expected_crc32;
    uint32_t final_crc = z8_ai_crc32_final(hub->running_crc32);
    uint32_t buf_crc   = z8_ai_crc32_buf(stg, n);
    sm->computed_crc32 = final_crc;
    sm->file_bytes     = hub->bytes_read;
    sm->payload_bytes  = n;
    if (__atomic_load_n(&sd->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
        sd->computed_crc32 = final_crc;
    }
    if (buf_crc != final_crc || (exp_crc != 0u && final_crc != exp_crc)) {
        hub->crc_rejects++;
        ldr_abort_active(hub, ops, Z8_AI_ERR_CRC_MISMATCH);
        return Z8_AI_STEP_REJECTED_ERROR;
    }

    if (__atomic_load_n(&sd->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
        sd->file_bytes    = hub->bytes_read;
        sd->payload_bytes = n;
    }
    if (n > Z8_IPU_PCNNP744_SLOT_BYTES) {
        hub->hub_flags |= Z8_AI_HUB_FLAG_LARGE744_LOCKED;
        ai_dsb_sy();
    }
    slot_set_state_err(hub, ops, Z8_AI_SLOT_BIRD744, Z8_AI_SLOT_WAITING_QUIESCE, (uint32_t)Z8_AI_ERR_OK, 0);
    ldr_assert_quiesce_gate(hub);
    hub->quiesce_streak = 0u;
    __atomic_store_n(&hub->loader_state, Z8_AI_LDR_WAIT_QUIESCE_L744, __ATOMIC_SEQ_CST);
    return Z8_AI_STEP_WAITING_QUIESCE;
}

Z8_L744_SEC static z8_ai_step_rc_t ldr_l744_step_wait_quiesce(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    volatile Z8AiSlotDesc *sd = &hub->slots[Z8_AI_SLOT_BIRD744];
    volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
    int use_sm = (sm->active && sm->slot_id == (uint32_t)Z8_AI_SLOT_BIRD744) ? 1 : 0;
    uint32_t req_flags = use_sm ? sm->flags : sd->flags;
    uint32_t check_rf  = ldr_slot_rflags((uint32_t)Z8_AI_SLOT_BIRD744, req_flags);
    ldr_assert_quiesce_gate(hub);
    if (!ldr_check_true_quiesce_ex(hub, ops, req_flags, check_rf)) {
        hub->quiesce_streak = 0u;
        hub->quiesce_busy_waits++;
        return Z8_AI_STEP_WAITING_QUIESCE;
    }
    hub->quiesce_streak++;
    uint32_t req = (hub->quiesce_required >= 2u) ? hub->quiesce_required : 2u;
    if (hub->quiesce_streak < req) {
        return Z8_AI_STEP_WAITING_QUIESCE;
    }
    if (!ldr_ipu_excl_acquire(hub, ops, req_flags, check_rf)) {
        hub->quiesce_streak = 0u;
        hub->quiesce_busy_waits++;
        return Z8_AI_STEP_WAITING_QUIESCE;
    }

    uint64_t stg_va  = ldr_l744_get_stg_va(hub);
    uint32_t stg_cap = hub->snap_reserved[8];
    uint64_t tgt_va  = use_sm ? sm->target_va : sd->target_va;
    uint32_t n       = use_sm ? sm->payload_bytes : sd->payload_bytes;
    uint32_t aligned = (n + 31u) & ~31u;
    if (stg_va == 0ULL || tgt_va == 0ULL ||
        n <= Z8_IPU_PCNNP744_HDR_BYTES || n > stg_cap ||
        aligned > Z8_IPU_PCNNP744_LARGE_MAX_BYTES) {
        ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_ARG);
        return Z8_AI_STEP_REJECTED_ERROR;
    }

    if (!ldr_pre_live_write_verify(hub, ops, req_flags, check_rf,
                                   (uint32_t)Z8_CONC_PT_LDR_BEFORE_LIVE_WRITE,
                                   (uint32_t)Z8_AI_SLOT_BIRD744)) {
        return Z8_AI_STEP_WAITING_QUIESCE;
    }

    if (use_sm) {
        sd->target_va        = sm->target_va;
        sd->staging_va       = sm->staging_va;
        sd->rom_backup_va    = sm->rom_backup_va;
        sd->rom_backup_bytes = sm->rom_backup_bytes;
        sd->expected_crc32   = sm->expected_crc32;
        sd->computed_crc32   = sm->computed_crc32;
        sd->target_offset    = sm->target_offset;
        sd->file_bytes       = sm->file_bytes;
        sd->payload_bytes    = sm->payload_bytes;
        sd->flags            = sm->flags;
        if (hub->has_manifest) sd->model_version = sm->model_version;
        sd->rollback_pending = 0u;
        sm->active           = 0u;
    }

    uint8_t       *dst = (uint8_t *)(uintptr_t)sd->target_va;
    const uint8_t *stg = (const uint8_t *)(uintptr_t)stg_va;
    int is_large = (aligned > Z8_IPU_PCNNP744_SLOT_BYTES) ? 1 : 0;

    /* Atomic quiesced commit (~2 ms): single uninterrupted copy + CIVAC + free staging */
    if (is_large) {
        ldr_l744_set_754_loaded(0u);
    }
    ai_copy_bytes_fast(dst, stg, n);
    if (aligned > n) {
        ai_zero_bytes(dst + n, aligned - n);
    }
    ldr_dcache_civac_chunked(ops, dst, aligned);
    ai_dsb_sy();
    ldr_l744_free_stg(hub, ops);

    volatile Z8IpuL744LockBlock *blk = ldr_l744_lock_ptr(hub);
    if (is_large) {
        blk->active        = 0u;
        ai_dsb_sy();
        blk->magic         = Z8_IPU_L744_LOCK_MAGIC;
        blk->locked_off    = Z8_IPU_PCNNP744_DRAM_OFFSET;
        blk->locked_size   = aligned;
        blk->reapply_count = 0u;
        blk->gdma_skip_cnt = 0u;
        blk->reject_count  = 0u;
        /* Preserve commit_in_progress (1) and blocked_submits across arming */
        ai_dsb_sy();
        blk->active        = 1u;
        ai_dsb_sy();
        sd->flags |= Z8_AI_SFLAG_LARGE744_ACTIVE;
    } else {
        blk->active = 0u;
        hub->hub_flags &= ~Z8_AI_HUB_FLAG_LARGE744_LOCKED;
        sd->flags      &= ~Z8_AI_SFLAG_LARGE744_ACTIVE;
        ai_dsb_sy();
    }

    if ((sd->flags & Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT) != 0u || is_large) {
        if (!ldr_ipu_reboot(hub, ops, is_large ? aligned : 0u)) {
            blk->active = 0u;
            ai_dsb_sy();
            /* Strict quiesce-only rollback: NEVER write to 0x0A011EC000 while IPU is busy! */
            if (ldr_check_true_quiesce_ex(hub, ops, sd->flags, check_rf)) {
                if (is_large) {
                    (void)ldr_l744_restore_744_and_754(hub, ops, (uint32_t *)0);
                    (void)ldr_ipu_reboot(hub, ops, 0u);
                } else {
                    const z8_ipu_pcnnp_spec_t *sp744 = ai_find_ipu_spec(Z8_AI_SLOT_BIRD744);
                    uint32_t dcrc = 0u;
                    (void)ldr_rollback_one_ipu(hub, ops, sp744, sd->target_va, sd->rom_backup_va,
                                               sd->target_offset, sd->payload_bytes, sd->rom_backup_bytes,
                                               sd->flags, &dcrc);
                }
                ldr_abort_active(hub, ops, Z8_AI_ERR_QUIESCE_ABORT);
                return Z8_AI_STEP_REJECTED_ERROR;
            }
            ldr_ipu_excl_release(hub);
            (void)z8_ai_rg_bump_epoch(hub);
            sd->rollback_pending = 1u;
            sd->state            = Z8_AI_SLOT_ROLLING_BACK;
            sd->last_err         = (uint32_t)Z8_AI_ERR_QUIESCE_ABORT;
            hub->last_err        = (uint32_t)Z8_AI_ERR_QUIESCE_ABORT;
            __atomic_store_n(&hub->active_slot, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            hub->quiesce_streak  = 0u;
            ai_dmb_ishst();
            /* Keep LOADER_QUIESCE asserted while waiting to roll back */
            __atomic_store_n(&hub->loader_state, Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK, __ATOMIC_SEQ_CST);
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        hub->ipu_reboots++;
    }
    ldr_ipu_excl_release(hub);

    sd->commit_count++;
    sd->last_err = (uint32_t)Z8_AI_ERR_OK;
    slot_set_state_err(hub, ops, Z8_AI_SLOT_BIRD744, Z8_AI_SLOT_COMMITTED, (uint32_t)Z8_AI_ERR_OK, 0);
    hub->commit_total++;
    __atomic_store_n(&hub->active_slot, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    hub->quiesce_streak = 0u;
    ldr_release_quiesce_to_idle(hub, 1);
    return Z8_AI_STEP_COMMITTED;
}

Z8_L744_SEC static z8_ai_step_rc_t ldr_execute_rollback(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    int any_err = 0;

    /* 1. Legacy slots 0..3 (BIRD744, FACENP, FACE_A1A, FACE_LAND5) */
    for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT; ++i) {
        volatile Z8AiSlotDesc *sd = &hub->slots[i];
        if (sd->rollback_pending == 0u) continue;
        uint32_t s_rf = ldr_slot_rflags(i, sd->flags);
        if (!ldr_pre_live_write_verify(hub, ops, sd->flags, s_rf,
                                       (uint32_t)Z8_CONC_PT_LDR_BEFORE_RB_SLOT_WRITE, i)) {
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        uint64_t t0 = ldr_now_us(ops);
        const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec((z8_ai_slot_id_t)i);
        if (sp) {
            uint32_t dst_crc = 0u;
            int rb_ok = 0;
            if (i == (uint32_t)Z8_AI_SLOT_BIRD744 &&
                ((sd->flags & Z8_AI_SFLAG_LARGE744_ACTIVE) != 0u || ldr_l744_is_locked(hub))) {
                rb_ok = ldr_l744_restore_744_and_754(hub, ops, &dst_crc);
                if (rb_ok && ldr_ipu_reboot(hub, ops, 0u)) {
                    hub->ipu_reboots++;
                }
            } else {
                rb_ok = ldr_rollback_one_ipu(hub, ops, sp, sd->target_va, sd->rom_backup_va,
                                             sd->target_offset, sd->payload_bytes, sd->rom_backup_bytes,
                                             sd->flags, &dst_crc);
            }
            if (!rb_ok) {
                sd->rom_backup_crc32 = dst_crc;
                sd->last_err = (uint32_t)Z8_AI_ERR_ROM_VERIFY_FAIL;
                sd->state    = Z8_AI_SLOT_ERROR;
                any_err = 1;
                continue;
            }
            sd->rom_backup_crc32 = dst_crc;
        } else if (sd->target_va != 0ULL) {
            uint8_t *dst = (uint8_t *)(uintptr_t)(sd->target_va + (uint64_t)sd->target_offset);
            uint32_t zlen = 64u;
            if (i == (uint32_t)Z8_AI_SLOT_FACENP) {
                zlen = (sd->payload_bytes > 64u) ? sd->payload_bytes : 256u;
                if (zlen > Z8_DSP_FACENP_MAX_BYTES) zlen = Z8_DSP_FACENP_MAX_BYTES;
            }
            ai_zero_bytes(dst, zlen);
            ai_dsb_sy();
            ldr_dcache_civac_chunked(ops, (void *)ai_to_cached_va((uintptr_t)dst), zlen);
        }
        uint64_t t1 = ldr_now_us(ops);
        sd->last_commit_us   = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
        sd->rollback_pending = 0u;
        sd->rollback_count++;
        sd->last_err         = (uint32_t)Z8_AI_ERR_OK;
        ai_dmb_ishst();
        __atomic_store_n(&sd->state, Z8_AI_SLOT_ROLLED_BACK, __ATOMIC_RELEASE);
    }

    /* 2. Extended IPU slots 4..7 (AIRPLANE754, PEOPLE700, ANIMAL740, VEHICLE750) */
    volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
    if (ext) {
        for (uint32_t k = 0u; k < Z8_AI_EXT_SLOT_COUNT; ++k) {
            volatile Z8AiExtSlotDesc *ed = &ext->slots[k];
            if (ed->rollback_pending == 0u) continue;
            uint32_t sid = Z8_AI_EXT_SLOT_BASE + k;
            uint32_t e_rf = ldr_slot_rflags(sid, ed->flags);
            if (!ldr_pre_live_write_verify(hub, ops, ed->flags, e_rf,
                                           (uint32_t)Z8_CONC_PT_LDR_BEFORE_RB_SLOT_WRITE, sid)) {
                return Z8_AI_STEP_WAITING_QUIESCE;
            }
            const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec((z8_ai_slot_id_t)sid);
            uint32_t dst_crc = 0u;
            if (!ldr_rollback_one_ipu(hub, ops, sp, ed->target_va, ed->rom_backup_va,
                                      ed->target_offset, ed->payload_bytes, sp ? sp->total_bytes : 0u,
                                      ed->flags, &dst_crc)) {
                ed->rom_backup_crc32 = dst_crc;
                ed->last_err = (uint8_t)Z8_AI_ERR_ROM_VERIFY_FAIL;
                ed->state    = Z8_AI_SLOT_ERROR;
                any_err = 1;
                continue;
            }
            ed->rom_backup_crc32 = dst_crc;
            ed->rollback_pending = 0u;
            if (ed->rollback_count < 255u) ed->rollback_count++;
            ed->last_err = (uint8_t)Z8_AI_ERR_OK;
            ext->committed_mask &= ~(1u << sid);
            ai_dmb_ishst();
            __atomic_store_n(&ed->state, Z8_AI_SLOT_ROLLED_BACK, __ATOMIC_RELEASE);
        }
    }

    ldr_ipu_excl_release(hub);
    hub->rollback_total++;
    hub->quiesce_streak        = 0u;
    hub->safe_rollback_latched = 0u;
    ldr_release_quiesce_to_idle(hub, 1);
    return any_err ? Z8_AI_STEP_REJECTED_ERROR : Z8_AI_STEP_ROLLED_BACK;
}

static __attribute__((noinline)) int ldr_parse_first_chunk_hdr(
    volatile Z8AiHubState        *hub,
    const z8_ai_loader_ops_t     *ops,
    volatile Z8AiExtSlotsState   *ext,
    volatile Z8AiLoaderStageMeta *sm,
    int                           use_sm,
    int                           use_leg,
    uint32_t                      sid,
    uint32_t                      lidx,
    const uint8_t                *bounce,
    uint32_t                      got,
    uint32_t                     *io_flags,
    uint32_t                     *out_chunk_off
) {
    hub->hdr_parsed = 1u;
    const z8_ipu_pcnnp_spec_t *sp = ai_find_ipu_spec((z8_ai_slot_id_t)sid);
    uint32_t new_flags  = *io_flags;
    uint32_t new_crc    = use_sm
                        ? sm->expected_crc32
                        : (use_leg ? hub->slots[lidx].expected_crc32
                                   : ext->slots[sid - Z8_AI_EXT_SLOT_BASE].expected_crc32);
    uint32_t new_off    = use_sm
                        ? sm->target_offset
                        : (use_leg ? hub->slots[lidx].target_offset
                                   : ext->slots[sid - Z8_AI_EXT_SLOT_BASE].target_offset);
    uint32_t new_ver    = 0u;
    uint32_t chunk_off  = 0u;

    if (got >= 64u && ai_rd_u32_le(bounce) == Z8_AI_MANIFEST_MAGIC) {
        Z8AiManifestHdr hdr;
        ai_copy_bytes_fast(&hdr, bounce, 64u);
        if (!z8_ai_manifest_verify(&hdr) || hdr.slot_id != sid) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_MANIFEST);
            return 0;
        }
        ai_copy_bytes_fast((void *)(uintptr_t)&hub->cur_manifest, &hdr, 64u);
        hub->has_manifest = 1u;
        new_flags |= Z8_AI_SFLAG_HAS_MANIFEST |
                     (hdr.flags & (Z8_AI_SFLAG_FULL_PCNNP_CONTAINER |
                                   Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT));
        new_crc = hdr.payload_crc32;
        if ((sid == Z8_AI_SLOT_FACENP || sid == Z8_AI_SLOT_BIRDNP) && hdr.target_offset == 0u) {
            new_off = Z8_DSP_FACENP_LOAD_OFFSET;
        } else if (sp && (new_flags & Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) == 0u &&
                   hdr.target_offset == 0u) {
            /* Auto-fill verified PCNNP header skip (0xF0 for 700, 0xB0 for 740/744/750/754) */
            new_off = sp->hdr_bytes;
        } else {
            new_off = hdr.target_offset;
        }
        new_ver   = hdr.model_version;
        chunk_off = 64u;
    } else {
        if ((new_flags & Z8_AI_SFLAG_REQUIRE_CRC) != 0u && new_crc == 0u) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_MANIFEST);
            return 0;
        }
        if (sp) {
            if (got >= 8u &&
                ai_rd_u32_le(bounce) == Z8_AI_MAGIC_PCNNP_LO &&
                ai_rd_u32_le(bounce + 4u) == Z8_AI_MAGIC_PCNNP_HI) {
                new_flags |= Z8_AI_SFLAG_FULL_PCNNP_CONTAINER;
                new_off    = 0u;
            } else {
                new_flags &= ~Z8_AI_SFLAG_FULL_PCNNP_CONTAINER;
                new_off    = sp->hdr_bytes;
            }
        }
    }

    if (use_sm) {
        sm->flags          = new_flags;
        sm->expected_crc32 = new_crc;
        sm->target_offset  = new_off;
        if (hub->has_manifest) sm->model_version = new_ver;
    }
    if (use_leg) {
        if (__atomic_load_n(&hub->slots[lidx].state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            hub->slots[lidx].flags          = new_flags;
            hub->slots[lidx].expected_crc32 = new_crc;
            hub->slots[lidx].target_offset  = new_off;
            if (hub->has_manifest) hub->slots[lidx].model_version = new_ver;
        }
    } else {
        volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
        if (__atomic_load_n(&ed->state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED) {
            ed->flags          = new_flags;
            ed->expected_crc32 = new_crc;
            ed->target_offset  = new_off;
        }
    }
    *io_flags      = new_flags;
    *out_chunk_off = chunk_off;
    return 1;
}

static Z8_DIAG_SEC_EXT4 Z8_DIAG_NOINLINE z8_ai_step_rc_t ldr_handle_standby_pause(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    uint32_t                  cur_ls
) {
    if (cur_ls == Z8_AI_LDR_IDLE) {
        return Z8_AI_STEP_IDLE;
    }
    if (hub->open_fd != 0xFFFFFFFFu) {
        ldr_card_close(ops, (int32_t)hub->open_fd);
        hub->open_fd = 0xFFFFFFFFu;
    }
    ldr_l744_free_stg(hub, ops);
    uint32_t sid = __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE);
    if (ai_slot_is_valid_id(sid)) {
        if (ai_slot_uses_legacy_desc(sid)) {
            uint32_t lidx = ai_slot_legacy_idx(sid);
            volatile Z8AiSlotDesc *sd = &hub->slots[lidx];
            if (sd->state == Z8_AI_SLOT_STAGING || sd->state == Z8_AI_SLOT_WAITING_QUIESCE) {
                if (sid == (uint32_t)Z8_AI_SLOT_BIRD744 &&
                    (sd->flags & Z8_AI_SFLAG_LARGE744_ACTIVE) == 0u) {
                    hub->hub_flags &= ~Z8_AI_HUB_FLAG_LARGE744_LOCKED;
                }
                sd->rollback_pending = 0u;
                __atomic_store_n(&sd->state, Z8_AI_SLOT_EMPTY, __ATOMIC_RELEASE);
            }
        } else {
            volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
            if (ext) {
                volatile Z8AiExtSlotDesc *ed = &ext->slots[sid - Z8_AI_EXT_SLOT_BASE];
                if (ed->state == Z8_AI_SLOT_STAGING || ed->state == Z8_AI_SLOT_WAITING_QUIESCE) {
                    ed->rollback_pending = 0u;
                    __atomic_store_n(&ed->state, Z8_AI_SLOT_EMPTY, __ATOMIC_RELEASE);
                }
            }
        }
        hub->snap_reserved[3] |= (1u << sid);
    }
    ldr_stage_meta()->active = 0u;
    __atomic_store_n(&hub->active_slot, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    hub->quiesce_streak = 0u;
    ldr_ipu_excl_release(hub);
    ldr_release_quiesce_to_idle(hub, 0);
    z8_diag_ev(Z8_DIAG_EV_HEAL_STBY_PAUSE, (uint16_t)cur_ls, sid, hub->snap_reserved[3], 0u);
    return Z8_AI_STEP_IDLE;
}

z8_ai_step_rc_t z8_ai_loader_step(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return Z8_AI_STEP_REJECTED_ERROR;
    }
    hub->total_steps++;

    uint32_t cur_ls = __atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE);
    z8_diag_breadcrumb(Z8_DIAG_LANE_AI_LOADER, cur_ls, __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE));

    /* Phase 1.1 Bug 1A fix: Distinguish temporary STANDBY_QUIESCE from true SAFE.FLAG/NO_CARD bypass. */
    int true_safe = ldr_is_true_safe_bypass(ops);
    int stby_q    = ldr_is_standby_quiesce(ops);
    if (stby_q && !true_safe && !z8_diag_no_heal_req() && cur_ls != Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK) {
        return ldr_handle_standby_pause(hub, ops, cur_ls);
    }

    /* Auto-trigger zero-risk rollback if true SAFE.FLAG / NO_CARD (or NO_HEAL.REQ standby fallback) */
    if ((true_safe || (stby_q && z8_diag_no_heal_req())) &&
        cur_ls != Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK) {
        int need_rb = 0;
        if (cur_ls != Z8_AI_LDR_IDLE) {
            need_rb = 1;
        } else {
            for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_COUNT; ++i) {
                if (z8_ai_slot_get_state(hub, ops, (z8_ai_slot_id_t)i) == Z8_AI_SLOT_COMMITTED) {
                    need_rb = 1;
                    break;
                }
            }
        }
        if (need_rb) {
            int pend = z8_ai_loader_request_rollback(hub, ops);
            return (pend > 0) ? Z8_AI_STEP_WAITING_QUIESCE : Z8_AI_STEP_IDLE;
        }
    }

    if (cur_ls == Z8_AI_LDR_IDLE) {
        return Z8_AI_STEP_IDLE;
    }

    /* Phase 1: Open card file cleanly */
    if (cur_ls == Z8_AI_LDR_OPENING) {
        char path[64];
        for (uint32_t i = 0u; i < 64u; ++i) {
            path[i] = hub->cur_path[i];
        }
        int32_t fd = ldr_card_open(ops, path);
        if (fd < 0 && hub->active_slot == (uint32_t)Z8_AI_SLOT_FACE_A1A) {
            ai_make_slot_path_ex(path, (char)hub->drive_letter, "FACEA1A.BIN");
            fd = ldr_card_open(ops, path);
            if (fd >= 0) {
                for (uint32_t i = 0u; i < 64u; ++i) {
                    hub->cur_path[i] = path[i];
                }
            }
        }
        if (hub->active_slot == (uint32_t)Z8_AI_SLOT_BIRD744) {
            if (ai_path_is_bird_radar(path)) {
                if (fd < 0) {
                    /* Safe fallback: PCNNP74R.BIN missing on card -> fall back to PCNNP744.BIN */
                    ai_set_bird_radar_status(1, 0);
                    ai_make_slot_path_ex(path, (char)hub->drive_letter, "PCNNP744.BIN");
                    fd = ldr_card_open(ops, path);
                    if (fd >= 0) {
                        for (uint32_t i = 0u; i < 64u; ++i) {
                            hub->cur_path[i] = path[i];
                        }
                    }
                } else {
                    ai_set_bird_radar_status(0, 1);
                }
            } else {
                ai_set_bird_radar_status(0, 0);
            }
        }
        if (fd < 0) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_OPEN_FAIL);
            return Z8_AI_STEP_REJECTED_ERROR;
        }
        hub->open_fd = (uint32_t)fd;
        __atomic_store_n(&hub->loader_state, Z8_AI_LDR_STREAMING, __ATOMIC_SEQ_CST);
    }

    /* Phase 2: Bounded 1..2 x 64 KiB DMA bounce chunk streaming + incremental CRC32 */
    if (__atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE) == Z8_AI_LDR_STREAMING) {
        uint32_t sid = __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE);
        if (!ai_slot_is_valid_id(sid) || hub->open_fd == 0xFFFFFFFFu) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_BAD_ARG);
            return Z8_AI_STEP_REJECTED_ERROR;
        }
        int use_leg = ai_slot_uses_legacy_desc(sid);
        uint32_t lidx = ai_slot_legacy_idx(sid);
        volatile Z8AiExtSlotsState *ext = (!use_leg)
                                        ? ai_get_ext_slots(ops)
                                        : (volatile Z8AiExtSlotsState *)0;
        if (!use_leg && !ext) {
            ldr_abort_active(hub, ops, Z8_AI_ERR_STAGING_UNAVAIL);
            return Z8_AI_STEP_REJECTED_ERROR;
        }

        volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
        int use_sm = (sm->active && sm->slot_id == sid) ? 1 : 0;
        uint8_t *bounce  = (uint8_t *)(uintptr_t)hub->bounce_buf_va;
        uint8_t *staging = (uint8_t *)(uintptr_t)(use_sm
                                                  ? sm->staging_va
                                                  : (use_leg ? hub->slots[lidx].staging_va
                                                             : ext->staging_va));

        uint32_t max_chunks = hub->max_chunks_per_step;
        if (max_chunks < 1u) max_chunks = 1u;
        if (max_chunks > Z8_AI_MAX_CHUNKS_PER_STEP) max_chunks = Z8_AI_MAX_CHUNKS_PER_STEP;

        for (uint32_t c = 0u; c < max_chunks; ++c) {
            uint32_t got = 0u;
            ldr_dcache_civac_chunked(ops, bounce, Z8_AI_DMA_BOUNCE_BYTES);
            uint32_t rc = ldr_card_read(ops, (int32_t)hub->open_fd, bounce, Z8_AI_DMA_BOUNCE_BYTES, &got);
            if (rc != 0u || got > Z8_AI_DMA_BOUNCE_BYTES) {
                ldr_abort_active(hub, ops, Z8_AI_ERR_READ_FAIL);
                return Z8_AI_STEP_REJECTED_ERROR;
            }
            if (got == 0u) {
                ldr_card_close(ops, (int32_t)hub->open_fd);
                hub->open_fd = 0xFFFFFFFFu;

                uint32_t eof_flags = use_sm ? sm->flags : hub->slots[Z8_AI_SLOT_BIRD744].flags;
                if (sid == (uint32_t)Z8_AI_SLOT_BIRD744 &&
                    (eof_flags & Z8_AI_SFLAG_ALLOW_LARGE744) != 0u) {
                    return ldr_l744_pass1_finish(hub, ops);
                }

                int verr = ldr_validate_staged_payload(hub, ops, sid);
                if (verr != (int)Z8_AI_ERR_OK) {
                    ldr_abort_active(hub, ops, (z8_ai_err_code_t)verr);
                    return Z8_AI_STEP_REJECTED_ERROR;
                }
                slot_set_state_err(hub, ops, sid, Z8_AI_SLOT_WAITING_QUIESCE, (uint32_t)Z8_AI_ERR_OK, 0);
                ldr_assert_quiesce_gate(hub);
                hub->quiesce_streak = 0u;
                __atomic_store_n(&hub->loader_state, Z8_AI_LDR_WAIT_QUIESCE_COMMIT, __ATOMIC_SEQ_CST);
                return Z8_AI_STEP_WAITING_QUIESCE;
            }

            ldr_dcache_civac_chunked(ops, bounce, got);
            hub->bytes_read += got;
            hub->total_chunks_read++;

            uint32_t cur_flags = use_sm ? sm->flags : z8_ai_slot_get_flags(hub, ops, (z8_ai_slot_id_t)sid);
            uint32_t chunk_off = 0u;
            if (hub->hdr_parsed == 0u) {
                if (!ldr_parse_first_chunk_hdr(hub, ops, ext, sm, use_sm, use_leg,
                                               sid, lidx, bounce, got, &cur_flags, &chunk_off)) {
                    return Z8_AI_STEP_REJECTED_ERROR;
                }
            }

            uint32_t pay_len = got - chunk_off;
            if (pay_len > 0u) {
                if (sid == (uint32_t)Z8_AI_SLOT_BIRD744 &&
                    (cur_flags & Z8_AI_SFLAG_ALLOW_LARGE744) != 0u) {
                    /* Single-pass isolated staging into temporary RTOS heap buffer: 0 live IPU DRAM writes! */
                    z8_ai_step_rc_t lrc = ldr_l744_stage_chunk(hub, ops, bounce + chunk_off, pay_len);
                    if (lrc != Z8_AI_STEP_IN_PROGRESS) {
                        return lrc;
                    }
                } else {
                    uint32_t max_pay = ldr_slot_max_payload((z8_ai_slot_id_t)sid, cur_flags);
                    if (hub->payload_staged > max_pay || pay_len > (max_pay - hub->payload_staged)) {
                        hub->size_rejects++;
                        ldr_abort_active(hub, ops, Z8_AI_ERR_SIZE_MISMATCH);
                        return Z8_AI_STEP_REJECTED_ERROR;
                    }
                    ai_copy_bytes_fast(staging + hub->payload_staged, bounce + chunk_off, pay_len);
                    hub->running_crc32 = z8_ai_crc32_update(hub->running_crc32, bounce + chunk_off, pay_len);
                    hub->payload_staged += pay_len;
                }
            }
        }
        return Z8_AI_STEP_IN_PROGRESS;
    }

    /* Phase 2b: Large-744 True Quiesce Wait & Atomic Quiesced Commit */
    if (cur_ls == Z8_AI_LDR_WAIT_QUIESCE_L744) {
        return ldr_l744_step_wait_quiesce(hub, ops);
    }

    /* Phase 3: True Quiesce Commit Gate */
    if (cur_ls == Z8_AI_LDR_WAIT_QUIESCE_COMMIT) {
        uint32_t sid = __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE);
        volatile Z8AiLoaderStageMeta *sm = ldr_stage_meta();
        uint32_t req_flags = (sm->active && sm->slot_id == sid)
                           ? sm->flags
                           : (ai_slot_is_valid_id(sid)
                              ? z8_ai_slot_get_flags(hub, ops, (z8_ai_slot_id_t)sid)
                              : (Z8_AI_SFLAG_NEEDS_IPU_QUIESCE | Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE));
        uint32_t check_rf = ai_slot_is_valid_id(sid) ? ldr_slot_rflags(sid, req_flags) : Z8_AI_RFLAG_ALL;
        ldr_assert_quiesce_gate(hub);
        if (!ldr_check_true_quiesce_ex(hub, ops, req_flags, check_rf)) {
            hub->quiesce_streak = 0u;
            hub->quiesce_busy_waits++;
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        hub->quiesce_streak++;
        uint32_t req = (hub->quiesce_required >= 2u) ? hub->quiesce_required : 2u;
        if (hub->quiesce_streak < req) {
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        if (!ldr_ipu_excl_acquire(hub, ops, req_flags, check_rf)) {
            hub->quiesce_streak = 0u;
            hub->quiesce_busy_waits++;
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        return ldr_execute_commit(hub, ops);
    }

    /* Phase 4: True Quiesce Automatic ROM Rollback Gate (All 8 Slots!) */
    if (cur_ls == Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK) {
        uint32_t rb_flags = 0u;
        uint32_t rb_rf    = 0u;
        for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT; ++i) {
            if (hub->slots[i].rollback_pending != 0u) {
                rb_flags |= hub->slots[i].flags;
                rb_rf    |= ldr_slot_rflags(i, hub->slots[i].flags);
            }
        }
        volatile Z8AiExtSlotsState *ext = ai_get_ext_slots(ops);
        if (ext) {
            for (uint32_t k = 0u; k < Z8_AI_EXT_SLOT_COUNT; ++k) {
                if (ext->slots[k].rollback_pending != 0u) {
                    rb_flags |= ext->slots[k].flags;
                    rb_rf    |= ldr_slot_rflags(Z8_AI_EXT_SLOT_BASE + k, ext->slots[k].flags);
                }
            }
        }
        if (rb_rf == 0u) rb_rf = Z8_AI_RFLAG_ALL;
        ldr_assert_quiesce_gate(hub);
        if (!ldr_check_true_quiesce_ex(hub, ops, rb_flags, rb_rf)) {
            hub->quiesce_streak = 0u;
            hub->quiesce_busy_waits++;
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        hub->quiesce_streak++;
        uint32_t req = (hub->quiesce_required >= 2u) ? hub->quiesce_required : 2u;
        if (hub->quiesce_streak < req) {
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        if (!ldr_ipu_excl_acquire(hub, ops, rb_flags, rb_rf)) {
            hub->quiesce_streak = 0u;
            hub->quiesce_busy_waits++;
            return Z8_AI_STEP_WAITING_QUIESCE;
        }
        return ldr_execute_rollback(hub, ops);
    }

    return Z8_AI_STEP_IDLE;
}

/* ============================================================================
 * 7. Mode-Aware Runtime Face Backend Router (v2.1 Six-Mode + Video Guard)
 * ============================================================================ */

static __attribute__((noinline)) uint32_t ldr_router_guard_reason(
    volatile Z8AiHubState *hub
) {
    if ((hub && __atomic_load_n(&hub->router_breaker_tripped, __ATOMIC_ACQUIRE) != 0u) ||
        z8_ai_rg_c2_is_quarantined(z8_ai_rg_state())) {
        return (uint32_t)Z8_ROUTE_FALLBACK_BREAKER;
    }
    if (hub && hub->magic == Z8_AI_HUB_MAGIC &&
        (__atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_ACQUIRE) != 0u ||
         __atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE) != Z8_AI_LDR_IDLE)) {
        return (uint32_t)Z8_ROUTE_FALLBACK_C2_BUSY;
    }
    return 0u;
}

z8_face_backend_choice_t z8_ai_select_face_backend(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    z8_subject_detect_mode_t  subject_mode,
    int                       is_video_mode
) {
    (void)is_video_mode;
    uint32_t c2_state = 0u;
    uint8_t  fw2      = 0u;
    uint8_t  fault    = 1u;
    int      mb_idle  = 0;

    ldr_core2_hw_status(ops, &c2_state, &fw2, &fault);
    mb_idle = ldr_core2_mailbox_idle(ops);

    z8_face_backend_choice_t choice = Z8_FACE_BACKEND_CPU1_A1A;
    z8_ai_route_reason_t     reason = Z8_ROUTE_FALLBACK_MODE;
    uint32_t guard_r = ldr_router_guard_reason(hub);

    if (ldr_is_safe_bypass(ops)) {
        choice = Z8_FACE_BACKEND_NONE;
        reason = Z8_ROUTE_DISABLED_SAFE;
    } else if (guard_r != 0u) {
        choice = Z8_FACE_BACKEND_CPU1_A1A;
        reason = (z8_ai_route_reason_t)guard_r;
    } else if (c2_state != 2u) {
        choice = Z8_FACE_BACKEND_CPU1_A1A;
        reason = Z8_ROUTE_FALLBACK_VIDEO;
        if (hub) hub->router_video_fallbacks++;
    } else if (subject_mode != Z8_SUBJ_MODE_PEOPLE) {
        choice = Z8_FACE_BACKEND_CPU1_A1A;
        reason = Z8_ROUTE_FALLBACK_MODE;
        if (hub) hub->router_auto_fallbacks++;
    } else if (fw2 != 1u || fault != 0u) {
        choice = Z8_FACE_BACKEND_CPU1_A1A;
        reason = Z8_ROUTE_FALLBACK_C2_FW;
    } else if (!mb_idle) {
        choice = Z8_FACE_BACKEND_CPU1_A1A;
        reason = Z8_ROUTE_FALLBACK_C2_BUSY;
    } else if (!hub ||
               hub->magic != Z8_AI_HUB_MAGIC ||
               __atomic_load_n(&hub->slots[Z8_AI_SLOT_FACENP].state, __ATOMIC_ACQUIRE) != Z8_AI_SLOT_COMMITTED ||
               z8_ai_slot3_active_magic(hub) != Z8_AI_MAGIC_FACENP ||
               hub->slots[Z8_AI_SLOT_FACENP].rollback_pending != 0u ||
               hub->safe_rollback_latched != 0u) {
        choice = Z8_FACE_BACKEND_CPU1_A1A;
        reason = Z8_ROUTE_FALLBACK_NO_MODEL;
    } else {
        choice = Z8_FACE_BACKEND_NEUPRO_XL;
        reason = Z8_ROUTE_OK_NEUPRO_XL;
    }

    if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
        hub->router_last_backend   = (uint32_t)choice;
        hub->router_last_reason    = (uint32_t)reason;
        hub->router_last_subj_mode = (uint32_t)subject_mode;
        hub->router_core2_state    = c2_state;
        hub->router_core2_flags    = (uint32_t)fw2 | ((uint32_t)fault << 8) | ((uint32_t)(mb_idle ? 1u : 0u) << 16);
        if (choice == Z8_FACE_BACKEND_NEUPRO_XL) {
            hub->router_neupro_picks++;
        } else if (choice == Z8_FACE_BACKEND_CPU1_A1A) {
            hub->router_cpu1_picks++;
        }
    }

    return choice;
}
