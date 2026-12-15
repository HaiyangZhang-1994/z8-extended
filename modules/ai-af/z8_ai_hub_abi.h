/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1) Unified AI Hub & Hot-Loader ABI
 * (r9-allmodels 04.16.p0 edition: ALL 5 IPU PCNNP models + FACENP/A1a/Land5 + Route B QData).
 */
#ifndef Z8_AI_HUB_ABI_H
#define Z8_AI_HUB_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed DRAM Control Tail Allocation (0x0A11724C00..0x0A1172B000, 25.0 KiB)
 *
 *   0x0A11724C00..0x0A11724FFF ( 1,024 B): Z8AiHubState         ('AIH1', slots 0..3 + XM6C2)
 *   0x0A11725000..0x0A1172517F (   384 B): Z8SubjectPolicyState ('ZSP1')
 *   0x0A11725180..0x0A117251FF (   128 B): Z8RouteBState        ('ZRB1', Route B QData)
 *   0x0A11725200..0x0A1172AEFF (23,808 B): Z8L2RingTrace        ('L2T1', 92 frames)
 *   0x0A1172AF00..0x0A1172AFFF (   256 B): Z8AiExtSlotsState    ('AIE1', IPU slots 4..7)
 * ============================================================================ */

#define Z8_AI_HUB_STATE_VA               0x0A11724C00ULL /* Exact 1,024 B (<= 2 KiB)       */
#define Z8_AI_EXT_SLOTS_VA               0x0A1172AF00ULL /* Exact   256 B (slots 4..7)     */
#define Z8_AI_HUB_TAIL_END_VA            0x0A1172B000ULL /* End of 25.0 KiB free tail      */
#define Z8_AI_HUB_MAGIC                  0x31484941u     /* 'AIH1'                         */
#define Z8_AI_HUB_VERSION                1u
#define Z8_AI_EXT_SLOTS_MAGIC            0x31454941u     /* 'AIE1'                         */
#define Z8_AI_EXT_SLOTS_VERSION          1u

/* Shared No-Fenestra control & standby quiesce addresses */
#define Z8_AI_NF_CTRL_VA                 0x0A1171B090ULL /* Z8NfControlState (112 B)       */
#define Z8_AI_NF_CTRL_MAGIC              0x31464E5Au     /* 'ZNF1'                         */
#define Z8_AI_STANDBY_QUIESCE_VA         0x0A1171B050ULL /* uint32_t: !=0 when quiesced    */

/* General heap safety ceiling for all AI Hub dynamic allocations (Red-Team v2.1) */
#define Z8_AI_HEAP_BUDGET_MAX_BYTES      204800u         /* Hard cap: <= 200 KiB           */
#define Z8_AI_FACE_A1A_MAX_BYTES         163840u         /* FACEA1A + LAND5 <= 160 KiB     */
#define Z8_AI_FACE_A1A_SLOT_MAX_BYTES    131072u         /* FACEMDL_A1A.BIN <= 128 KiB     */
#define Z8_AI_FACE_LAND5_SLOT_MAX_BYTES   32768u         /* LAND5MDL.BIN    <=  32 KiB     */
#define Z8_AI_DMA_BOUNCE_BYTES           65536u          /* 64 KiB, 64B-aligned 0x0A...    */
#define Z8_AI_MAX_CHUNKS_PER_STEP        2u              /* 1..2 x 64 KiB per worker tick  */
#define Z8_AI_DEFAULT_QUIESCE_CHECKS     3u              /* Consecutive True Quiesce polls */

/* ============================================================================
 * 2. Verified v2.1 + Disassembly-Proven Nikon Z8 C3.11 Hardware & ROM Addresses
 * ============================================================================ */

/* ARM64 DRAM alias ranges (uncached/DMA 0x0A... and cacheable SMP 0x0E...) */
#define Z8_AI_UNCACHED_RAM_START         0x0A00000000ULL
#define Z8_AI_UNCACHED_RAM_END           0x0A40000000ULL
#define Z8_AI_CACHED_RAM_START           0x0E00000000ULL
#define Z8_AI_CACHED_RAM_END             0x0E40000000ULL

/* IPU DRAM pool, PCNNP table & in-flight queues (verified from 0x40C99604/9DD0/AC08/B200) */
#define Z8_IPU_POOL_BASE_VA              0x0A00200000ULL /* IPU DRAM pool base             */
#define Z8_IPU_POOL_BASE_PTR_VA          0x0A02E90120ULL /* uint64_t*: live IPU pool base  */
#define Z8_IPU_DIR_PTR_VA                0x0A02E901A0ULL /* uint64_t*: 0x0A009E0000 dir    */
#define Z8_IPU_PCNNP_TABLE_VA            0x0A00CEC000ULL /* 9 PCNNP blocks (9.81 MiB span) */
#define Z8_IPU_PCNNP_TOTAL_SPAN          0x009D0000u     /* 0x0A00CEC000..0x0A016BC000     */
#define Z8_IPU_PCNNP_ROM_DESC_VA         0x0A02813258ULL /* 9 x 24B ROM range/size table   */
#define Z8_IPU_PCNNP_STATUS_TBL_VA       0x0A02813330ULL /* 9 x 20B {id,0,3,idx,loaded}    */
#define Z8_IPU_READY_FLAG_VA             0x0A02E8D8ECULL /* uint8_t: 1=IPU ready (0x40C9A05C)*/

/* ALL 5 IPU Detection PCNNP Models (ROM-verified against z8-c311-main.bin 0x44C7E258/330):
 *
 *   idx 0: 700 People   ROM 0x42030000..0x42170000 (0x140000) -> DRAM +0x000000 (0x0A00CEC000) hdr 0xF0 body 1,300,972
 *   idx 3: 740 Animal   ROM 0x421F0000..0x42310000 (0x120000) -> DRAM +0x1C0000 (0x0A00EAC000) hdr 0xB0 body 1,165,636
 *   idx 4: 750 Vehicle  ROM 0x42490000..0x425B0000 (0x120000) -> DRAM +0x2E0000 (0x0A00FCC000) hdr 0xB0 body 1,130,110
 *   idx 6: 744 Bird     ROM 0x42310000..0x42490000 (0x180000) -> DRAM +0x500000 (0x0A011EC000) hdr 0xB0 body 1,543,726
 *   idx 7: 754 Airplane ROM 0x425B0000..0x42730000 (0x180000) -> DRAM +0x680000 (0x0A0136C000) hdr 0xB0 body 1,540,550
 */

/* PCNNP 744 (Bird, idx 6, canonical slot 0) */
#define Z8_IPU_PCNNP744_INDEX            6u
#define Z8_IPU_PCNNP744_DRAM_OFFSET      0x00500000u     /* sum(idx 0..5) = 0x500000       */
#define Z8_IPU_PCNNP744_DRAM_VA          0x0A011EC000ULL /* 0x0A00CEC000 + 0x500000        */
#define Z8_IPU_PCNNP744_ROM_VA           0x42310000ULL   /* Stock ROM PCNNP 744 start      */
#define Z8_IPU_PCNNP744_SLOT_BYTES       0x00180000u     /* 1.50 MiB = 1,572,864 B slot    */
#define Z8_IPU_PCNNP744_HDR_BYTES        0x000000B0u     /* 176 B "PCNNP\0\0\0" header     */
#define Z8_IPU_PCNNP744_PAYLOAD_BYTES    1543726u        /* 0x00178E2E exact payload bytes */
#define Z8_IPU_PCNNP744_TOTAL_BYTES      1543904u        /* 0x00178EE0 aligned container   */
#define Z8_IPU_DIR_PCNNP744_ENTRY_VA     0x0A009E0AE0ULL /* IPU_DIR[6] entry base (0x40 B) */
#define Z8_IPU_DIR_PCNNP744_SIZE_VA      0x0A009E0AECULL /* IPU_DIR[6].size (uint32_t)     */

/* PCNNP 754 (Airplane, idx 7, canonical slot 4) */
#define Z8_IPU_PCNNP754_INDEX            7u
#define Z8_IPU_PCNNP754_DRAM_OFFSET      0x00680000u     /* sum(idx 0..6) = 0x680000       */
#define Z8_IPU_PCNNP754_DRAM_VA          0x0A0136C000ULL /* 0x0A00CEC000 + 0x680000        */
#define Z8_IPU_PCNNP754_ROM_VA           0x425B0000ULL   /* Stock ROM PCNNP 754 start      */
#define Z8_IPU_PCNNP754_SLOT_BYTES       0x00180000u     /* 1.50 MiB = 1,572,864 B slot    */
#define Z8_IPU_PCNNP754_HDR_BYTES        0x000000B0u     /* 176 B "PCNNP\0\0\0" header     */
#define Z8_IPU_PCNNP754_PAYLOAD_BYTES    1540550u        /* 0x001781C6 exact payload bytes */
#define Z8_IPU_PCNNP754_TOTAL_BYTES      1540736u        /* 0x00178280 aligned container   */

/* PCNNP 700 (People, idx 0, canonical slot 5) */
#define Z8_IPU_PCNNP700_INDEX            0u
#define Z8_IPU_PCNNP700_DRAM_OFFSET      0x00000000u     /* idx 0 = base of PCNNP table    */
#define Z8_IPU_PCNNP700_DRAM_VA          0x0A00CEC000ULL /* 0x0A00CEC000 + 0x000000        */
#define Z8_IPU_PCNNP700_ROM_VA           0x42030000ULL   /* Stock ROM PCNNP 700 start      */
#define Z8_IPU_PCNNP700_SLOT_BYTES       0x00140000u     /* 1.25 MiB = 1,310,720 B slot    */
#define Z8_IPU_PCNNP700_HDR_BYTES        0x000000F0u     /* 240 B "PCNNP\0\0\0" header!    */
#define Z8_IPU_PCNNP700_PAYLOAD_BYTES    1300972u        /* 0x0013D9EC exact payload bytes */
#define Z8_IPU_PCNNP700_TOTAL_BYTES      1301216u        /* 0x0013DAE0 aligned container   */

/* PCNNP 740 (Animal, idx 3, canonical slot 6) */
#define Z8_IPU_PCNNP740_INDEX            3u
#define Z8_IPU_PCNNP740_DRAM_OFFSET      0x001C0000u     /* 0x140000+0x30000+0x50000       */
#define Z8_IPU_PCNNP740_DRAM_VA          0x0A00EAC000ULL /* 0x0A00CEC000 + 0x1C0000        */
#define Z8_IPU_PCNNP740_ROM_VA           0x421F0000ULL   /* Stock ROM PCNNP 740 start      */
#define Z8_IPU_PCNNP740_SLOT_BYTES       0x00120000u     /* 1.125 MiB = 1,179,648 B slot   */
#define Z8_IPU_PCNNP740_HDR_BYTES        0x000000B0u     /* 176 B "PCNNP\0\0\0" header     */
#define Z8_IPU_PCNNP740_PAYLOAD_BYTES    1165636u        /* 0x0011C944 exact payload bytes */
#define Z8_IPU_PCNNP740_TOTAL_BYTES      1165824u        /* 0x0011CA00 aligned container   */

/* PCNNP 750 (Vehicle, idx 4, canonical slot 7) */
#define Z8_IPU_PCNNP750_INDEX            4u
#define Z8_IPU_PCNNP750_DRAM_OFFSET      0x002E0000u     /* 0x1C0000 + 0x120000            */
#define Z8_IPU_PCNNP750_DRAM_VA          0x0A00FCC000ULL /* 0x0A00CEC000 + 0x2E0000        */
#define Z8_IPU_PCNNP750_ROM_VA           0x42490000ULL   /* Stock ROM PCNNP 750 start      */
#define Z8_IPU_PCNNP750_SLOT_BYTES       0x00120000u     /* 1.125 MiB = 1,179,648 B slot   */
#define Z8_IPU_PCNNP750_HDR_BYTES        0x000000B0u     /* 176 B "PCNNP\0\0\0" header     */
#define Z8_IPU_PCNNP750_PAYLOAD_BYTES    1130110u        /* 0x00113E7E exact payload bytes */
#define Z8_IPU_PCNNP750_TOTAL_BYTES      1130304u        /* 0x00113F40 aligned container   */

/* Unused IPU slot[13] (PCNNP 770, idx 8): 1.81 MiB, loaded[8]==0 at boot
 *   0x0A014EC000..0x0A0166C000 (1.50 MiB = 0x180000): Isolated model staging pool
 *   0x0A0166C000..0x0A016BC000 (320 KiB = 0x050000): 1-Shot 'IPS1' snapshot buffer (321,792 B)
 * All 5 IPU detection models (max 1,543,904 B) fit cleanly inside 0x180000 (1,572,864 B)!
 */
#define Z8_IPU_PCNNP770_INDEX            8u
#define Z8_IPU_STAGING_SLOT13_OFFSET     0x00800000u     /* 0x0A00CEC000 + 0x800000        */
#define Z8_IPU_STAGING_SLOT13_VA         0x0A014EC000ULL /* 1.50 MiB safe staging pool     */
#define Z8_IPU_STAGING_SLOT13_BYTES      0x00180000u     /* 1,572,864 B (0 overlap w/snap) */
#define Z8_IPU_SNAP_SLOT13_TAIL_VA       0x0A0166C000ULL /* 327,680 B 1-shot 'IPS1' buffer */
#define Z8_IPU_SNAP_SLOT13_TAIL_BYTES    0x00050000u     /* 0x50000 >= 0x4E900 (321,792 B) */
#define Z8_IPU_STAGING_BOUNCE_OFFSET     0x001A0000u     /* Legacy symbol kept for compat  */

/* IPU in-flight circular doubly-linked list heads & service mutex */
#define Z8_IPU_MTX_IPUSVC_VA             0x0A02E8D3F0ULL /* MTX_IPUSVC (list lock only!)   */
#define Z8_IPU_QUEUE_PENDING_VA          0x0A02E8D408ULL /* Pending queue sentinel head    */
#define Z8_IPU_QUEUE_INFLIGHT_VA         0x0A02E8D420ULL /* In-flight queue sentinel head  */

/* Verified ROM helpers (disassembly-verified on z8-c311-main.bin) */
#define Z8_IPU_FN_REBOOT_HELPER_VA       0x40C99648ULL   /* Switch table ref inside 9604   */
#define Z8_IPU_FN_DISPATCH_VA            0x40C99604ULL   /* IPU event dispatch entry       */
#define Z8_IPU_FN_REBOOT_INTERNAL_VA     0x40C99A18ULL   /* IPU internal reboot sequence   */
#define Z8_IPU_FN_SEND_REBOOT_VA         0x40C99D14ULL   /* Posts event 0x40 -> clean reboot*/
#define Z8_IPU_DIR_PTR_VA                0x0A02E901A0ULL /* Pointer to live IPU_DIR struct  */
#define Z8_IPU_READY_FLAG_VA             0x0A02E8D8ECULL /* 1-byte IPU ready flag (0/1)     */
#define Z8_IPU_STATUS_754_LOADED_VA      0x0A02E90188ULL /* 754 loaded status word          */
#define Z8_IPU_REBOOT_TIMEOUT_US         1500000ULL      /* 1500 ms bounded reboot poll     */
#define Z8_IPU_PCNNP744_LARGE_MAX_BYTES  0x00480000u     /* 4.50 MiB (0x500000..0x980000)   */
#define Z8_IPU_L744_LOCK_MAGIC           0x3434374Cu     /* 'L744'                          */
#define Z8_IPU_L744_MAX_END_OFFSET       0x00980000u     /* 0x0A0166C000 (keeps IPS1 safe)  */
#define Z8_ROM_FN_HEAP_ALLOC_VA          0x40D2C408ULL   /* RTOS Pool 0 alloc(size, flags)  */
#define Z8_ROM_FN_HEAP_FREE_VA           0x40D2C448ULL   /* RTOS Pool 0 free(ptr)           */
#define Z8_ROM_FN_FW_CLEAN_VA            0x40D2B8B8ULL   /* FW_CLEAN(p, n) (<= 0x88000)    */
#define Z8_ROM_FN_DCACHE_CIVAC_VA        0x40D2B9C8ULL   /* DCache_CleanInvalidate(p, n)   */
#define Z8_DCACHE_MAX_CHUNK_BYTES        0x00080000u     /* <= 512 KiB (native assert cap) */
#define Z8_ROM_FN_CARD_OPEN_VA           0x402DD4F8ULL   /* int32_t open(path, flg, attr)  */
#define Z8_ROM_FN_CARD_CLOSE_VA          0x402DD558ULL   /* uint32_t close(fd)             */
#define Z8_ROM_FN_CARD_READ_VA           0x402DD6C8ULL   /* uint32_t read(fd, p, n, &got)  */
#define Z8_ROM_FN_HEAP_ALLOC_VA          0x40D2C408ULL   /* void *alloc(bytes, flags)      */
#define Z8_ROM_FN_HEAP_FREE_VA           0x40D2C448ULL   /* void free(ptr)                 */

/* XM6 Core 2 (NeuPro-S) DSP pool & live lifecycle state */
#define Z8_DSP_POOL_BASE_PTR_VA          0x0A02E803E0ULL /* uint64_t*: 16 MiB DSP Pool     */
#define Z8_DSP_QDATA_SLOT3_OFFSET        0x00AF0000u     /* 1.50 MiB free QData Slot 3     */
#define Z8_DSP_QDATA_SLOT3_BYTES         0x00180000u     /* 1,572,864 B                    */
#define Z8_DSP_QDATA_VEH_OFFSET          0x00C70000u     /* Slot 32 Vehicle QData (1.5 MiB)*/
#define Z8_DSP_QDATA_ANI_OFFSET          0x00DF0000u     /* Slot 31 Animal QData (2.06 MiB)*/
#define Z8_DSP_FACENP_LOAD_OFFSET        0x00050000u     /* +320 KiB -> 0x0A02340000       */
#define Z8_DSP_FACENP_MAX_BYTES          0x00130000u     /* 1,245,184 B (1,216 KiB) cap    */
#define Z8_DSP_CORE2_FW_LOADED_VA        0x0A02E803EAULL /* uint8_t: fw_loaded[2] == 1     */
#define Z8_DSP_FW_LOADED4_VEH_VA         0x0A02E803ECULL /* uint8_t: fw_loaded[4] (Veh 32) */
#define Z8_DSP_FW_LOADED5_ANI_VA         0x0A02E803EDULL /* uint8_t: fw_loaded[5] (Ani 31) */
#define Z8_DSP_LOADER_FAULT_VA           0x0A02E803EEULL /* uint8_t: 0 == clean            */
#define Z8_DSP_CORE2_STATE_VA            0x0A02E7FA64ULL /* uint32_t: 2=RUN, 0=Video OFF!  */
#define Z8_DSP_CORE2_MAILBOX_VA          0x0A02E80200ULL /* uint32_t[4]: idle sentinel     */
#define Z8_DSP_C2_MB_IDLE_W0             0xDEADBEEFu
#define Z8_DSP_C2_MB_IDLE_W1             0x10000000u
#define Z8_DSP_C2_MB_IDLE_W2             0xDEADBEEFu
#define Z8_DSP_C2_MB_IDLE_W3             0x10000000u

/* IPU Planar RGB 384x256x3 ring buffer & 744 FP16 output head (verified Phase 0) */
#define Z8_IPU_RGB_RING_START_VA         0x0A1DBC5000ULL /* First Planar RGB slot          */
#define Z8_IPU_RGB_RING_END_VA           0x0A1DE4D000ULL /* End of Planar RGB ring (9 sl)  */
#define Z8_IPU_RGB_SLOT_STRIDE           0x00048000u     /* 294,912 B = 384 * 256 * 3      */
#define Z8_IPU_RGB_RING_SLOTS            9u
#define Z8_IPU_744_MODEL_ID              744u
#define Z8_IPU_744_IN_W                  384u
#define Z8_IPU_744_IN_H                  256u
#define Z8_IPU_744_IN_C                  3u
#define Z8_IPU_744_VIDEO_H               216u            /* 16:9 video CV coord height     */
#define Z8_IPU_744_OUT_HEAD_BYTES        0x00006300u     /* 25,344 B (0x4200 + 0x2100)     */

/* Known payload magic words */
#define Z8_AI_MANIFEST_MAGIC             0x314D385Au     /* 'Z8M1' 64B manifest header     */
#define Z8_AI_MANIFEST_VERSION           1u
#define Z8_AI_MAGIC_PCNNP_LO             0x4E4E4350u     /* "PCNN"                         */
#define Z8_AI_MAGIC_PCNNP_HI             0x00000050u     /* "P\0\0\0"                      */
#define Z8_AI_MAGIC_NEUPRO_REG           0x5AA5A55Au     /* NeuPro-S registry magic +0x3C  */
#define Z8_AI_MAGIC_FACENP               0x504E385Au     /* 'Z8NP' FACENP.BIN container    */
#define Z8_AI_MAGIC_BIRDNP               0x4E42385Au     /* 'Z8BN' BIRDNP.BIN container    */
#define Z8_AI_MAGIC_FACE_A1A             0x4146385Au     /* 'Z8FA' FACEMDL_A1A.BIN         */
#define Z8_AI_MAGIC_FACE_R3              0x4D46385Au     /* 'Z8FM' legacy r3 FACEMDL.BIN   */
#define Z8_AI_MAGIC_LAND5                0x354C385Au     /* 'Z8L5' LAND5MDL.BIN            */

/* ============================================================================
 * 3. Enumerations (Slots, States, Errors, Modes, Backend Routing)
 * ============================================================================ */

typedef enum z8_ai_slot_id {
    Z8_AI_SLOT_BIRD744      = 0u, /* PCNNP744.BIN (Bird,     IPU idx 6) */
    Z8_AI_SLOT_FACENP       = 1u, /* FACENP.BIN   (NeuPro-XL Face Re-ID)*/
    Z8_AI_SLOT_FACE_A1A     = 2u, /* FACEMDL_A1A.BIN / FACEA1A.BIN      */
    Z8_AI_SLOT_FACE_LAND5   = 3u, /* LAND5MDL.BIN (5-pt Aligner)        */
    Z8_AI_SLOT_LEGACY_COUNT = 4u, /* Inline Z8AiHubState.slots[0..3]    */
    Z8_AI_SLOT_AIRPLANE754  = 4u, /* PCNNP754.BIN (Airplane, IPU idx 7) */
    Z8_AI_SLOT_PEOPLE700    = 5u, /* PCNNP700.BIN (People,   IPU idx 0) */
    Z8_AI_SLOT_ANIMAL740    = 6u, /* PCNNP740.BIN (Animal,   IPU idx 3) */
    Z8_AI_SLOT_VEHICLE750   = 7u, /* PCNNP750.BIN (Vehicle,  IPU idx 4) */
    Z8_AI_SLOT_COUNT        = 8u, /* Total canonical AI Hub slots 0..7  */
    Z8_AI_SLOT_BIRDNP       = 8u, /* Wave 2 BIRDNP.BIN (shares Slot 3!) */
    Z8_AI_SLOT_MAX_ID       = 9u  /* 0..7 canonical + 8 Wave 2 BIRDNP   */
} z8_ai_slot_id_t;

/* r135: Dedicated 64 B uncached DRAM block for Wave 2 & Slot 3 Hot-Swap Telemetry
 * @ 0x0A1171E800..0x0A1171E83F (immediately after M1B1 0x0A1171E400..0x0A1171E7FF).
 * Strictly disjoint from Z8AfB1State.reserved[0..7] which is exclusively owned by
 * z8_hook_b1_af_roi.c (motion-lead / low-SNR damper / depth tracker)! */
#define Z8_B1_SLOT3_TELEM_VA             0x0A1171E800ULL
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
#define Z8_B1_SLOT3_RES(afb1_ptr)        ((volatile uint32_t *)(uintptr_t)Z8_B1_SLOT3_TELEM_VA)
#else
#define Z8_B1_SLOT3_RES(afb1_ptr)        ((afb1_ptr)->reserved)
#endif

#define Z8_B1_RES_SLOT3_MAGIC            0u /* +0x00: 0 / 'Z8NP' / 'Z8BN' active at +0x050000 */
#define Z8_B1_RES_SLOT3_SWAPS            1u /* +0x04: completed FACENP<->BIRDNP hot-swaps     */
#define Z8_B1_RES_BIRDNP_INFERS          2u /* +0x08: total BirdNP Core 2 inferences          */
#define Z8_B1_RES_BIRDNP_LAST_LOGIT      3u /* +0x0C: last bird_logit_q12 (int32 as uint32)   */
#define Z8_B1_RES_FACENP_V2_EYE_PUBS     4u /* +0x10: total FACENP_V2 'FN96' eye publishes    */
#define Z8_B1_RES_SWAP_META              5u /* +0x14: [15:0]=cd, [16]=has_fnp, [17]=has_bnp, [31:24]=bird_hold */
#define Z8_B1_RES_BIRDNP_LAST_ERR        6u /* +0x18: last BirdNP worker / swap status code   */
#define Z8_B1_RES_BIRDNP_BYTES           7u /* +0x1C: committed BIRDNP payload bytes          */

#define Z8_B1_SWAP_META_HAS_FACENP       (1u << 16)
#define Z8_B1_SWAP_META_HAS_BIRDNP       (1u << 17)
#define Z8_B1_SWAP_META_LAST_FACENP      (1u << 18)
#define Z8_B1_SWAP_META_LAST_BIRDNP      (1u << 19)
#define Z8_B1_SWAP_META_HAS_FACE_A1A     (1u << 20)
#define Z8_B1_SWAP_META_HAS_FACE_LAND5   (1u << 21)

/* r139: Lock-free 64 B Layer0 <-> SubjectDb frame sync sidecar @ 0x0A1171E840..0x0A1171E87F */
#define Z8_L0_TAP_SYNC_VA                0x0A1171E840ULL
#define Z8_L0_SYNC_MAGIC                 0x3153304Cu /* 'L0S1' */
#define Z8_L0_SYNC_FLAG_HAS_STAMP        (1u << 0)
#define Z8_L0_SYNC_FLAG_HAS_CV_FID       (1u << 1)
#define Z8_L0_SYNC_FLAG_STAMP_MONO       (1u << 2)
#define Z8_L0_SYNC_FLAG_ROUTE_CHANGED    (1u << 3)

typedef struct z8_l0_tap_sync {
    uint32_t seq;
    uint32_t magic;
    uint32_t tap_seq;
    uint32_t route;
    uint64_t source_stamp;
    uint64_t enqueue_us;
    uint32_t cv_frame_id_enq;
    uint32_t det_frame_id_enq;
    uint32_t y_raw_lo32;
    uint32_t delta_us;
    uint32_t flags;
    uint32_t enqueue_count;
    uint32_t reserved[2];
} z8_l0_tap_sync_t;
_Static_assert(sizeof(z8_l0_tap_sync_t) == 64u, "z8_l0_tap_sync_t must be 64 B");

/* r139: Zero-LL/SC Dekker Slot-3/Core2 quiesce words in Z8AiHubState.router_reserved[0..3] */
#define Z8_AI_ROUTER_RES_WORKER_LEASE    0u /* written by CPU1 worker (0/1)  */
#define Z8_AI_ROUTER_RES_LOADER_QUIESCE  1u /* written by async loader (0/1) */
#define Z8_AI_ROUTER_RES_SLOT3_EPOCH     2u /* bumped by async loader        */
#define Z8_AI_ROUTER_RES_C2_LEASE        3u /* written by Core 2 dispatch    */

/* 4.60: policy and telemetry must never write any lease or the slot epoch. */
#define Z8_AI_ROUTER_RES_FACE_ERRORS     4u /* CPU1: FaceNP failures */
#define Z8_AI_ROUTER_RES_AUTO_HOLD       5u /* AIO: non-people countdown, 0..30 */
_Static_assert(((1u<<Z8_AI_ROUTER_RES_WORKER_LEASE) |
                (1u<<Z8_AI_ROUTER_RES_LOADER_QUIESCE) |
                (1u<<Z8_AI_ROUTER_RES_SLOT3_EPOCH) |
                (1u<<Z8_AI_ROUTER_RES_C2_LEASE) |
                (1u<<Z8_AI_ROUTER_RES_FACE_ERRORS) |
                (1u<<Z8_AI_ROUTER_RES_AUTO_HOLD)) == 63u, "router word alias");

#define Z8_AI_EXT_SLOT_BASE  4u
#define Z8_AI_EXT_SLOT_COUNT 4u

typedef enum z8_ai_slot_state {
    Z8_AI_SLOT_EMPTY           = 0u,
    Z8_AI_SLOT_STAGING         = 1u,
    Z8_AI_SLOT_WAITING_QUIESCE = 2u,
    Z8_AI_SLOT_COMMITTED       = 3u,
    Z8_AI_SLOT_ROLLING_BACK    = 4u,
    Z8_AI_SLOT_ROLLED_BACK     = 5u,
    Z8_AI_SLOT_ERROR           = 6u
} z8_ai_slot_state_t;

typedef enum z8_ai_loader_state {
    Z8_AI_LDR_IDLE                 = 0u,
    Z8_AI_LDR_OPENING              = 1u,
    Z8_AI_LDR_STREAMING            = 2u,
    Z8_AI_LDR_WAIT_QUIESCE_COMMIT  = 3u,
    Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK= 4u,
    Z8_AI_LDR_WAIT_QUIESCE_L744    = 5u,
    Z8_AI_LDR_STREAMING_L744_WRITE = 6u
} z8_ai_loader_state_t;

/* Per-slot & manifest flags */
#define Z8_AI_SFLAG_HAS_MANIFEST         (1u << 0)
#define Z8_AI_SFLAG_HAS_ROM_BACKUP       (1u << 1)
#define Z8_AI_SFLAG_NEEDS_IPU_QUIESCE    (1u << 2)
#define Z8_AI_SFLAG_NEEDS_CORE2_QUIESCE  (1u << 3)
#define Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT (1u << 4)
#define Z8_AI_SFLAG_FULL_PCNNP_CONTAINER (1u << 5)
#define Z8_AI_SFLAG_REQUIRE_CRC          (1u << 6)
#define Z8_AI_SFLAG_ALLOW_LARGE744       (1u << 7) /* Opt-in via \FENESTRA\LARGE744.REQ          */
#define Z8_AI_SFLAG_LARGE744_ACTIVE      (1u << 8) /* Committed exclusive Large-744 (> 0x180000) */

/* Master hub_flags (+0x7C) */
#define Z8_AI_HUB_FLAG_LARGE744_LOCKED   (1u << 0) /* Exclusive owner of 0x0A011EC000..0x0A0166C000 */

/* 32-byte IPU Directory Lock & Submit Exclusion Control Block at Z8AiHubState.reserved_tail[0..7] (0x0A11724F60) */
typedef struct z8_ipu_l744_lock_block {
    uint32_t magic;              /* +0x00: 'L744' (0x3434374C)                         */
    uint32_t active;             /* +0x04: 1=locked, 0=stock                           */
    uint32_t locked_off;         /* +0x08: 0x00500000                                  */
    uint32_t locked_size;        /* +0x0C: 32B-aligned <= 0x480000                     */
    uint32_t reapply_count;      /* +0x10: incremented by z8_hook_ipu_init_dir_tail    */
    uint32_t gdma_skip_cnt;      /* +0x14: incremented by GDMA suppression hooks       */
    uint32_t reject_count;       /* +0x18: incremented on OOB/alignment rejection      */
    uint16_t commit_in_progress; /* +0x1C: 1=IPU submit gated during commit/rollback   */
    uint16_t blocked_submits;    /* +0x1E: count of IPU submits cleanly rejected       */
} Z8IpuL744LockBlock;

_Static_assert(sizeof(Z8IpuL744LockBlock) == 32u, "Z8IpuL744LockBlock must be exact 32 B");

typedef enum z8_ai_err_code {
    Z8_AI_ERR_OK               = 0u,
    Z8_AI_ERR_BAD_ARG          = 1u,
    Z8_AI_ERR_BUSY             = 2u,
    Z8_AI_ERR_OPEN_FAIL        = 3u,
    Z8_AI_ERR_READ_FAIL        = 4u,
    Z8_AI_ERR_BAD_MANIFEST     = 5u,
    Z8_AI_ERR_BAD_MAGIC        = 6u,
    Z8_AI_ERR_SIZE_MISMATCH    = 7u,
    Z8_AI_ERR_CRC_MISMATCH     = 8u,
    Z8_AI_ERR_STAGING_UNAVAIL  = 9u,
    Z8_AI_ERR_TARGET_UNAVAIL   = 10u,
    Z8_AI_ERR_BOUNCE_UNALIGNED = 11u,
    Z8_AI_ERR_HEAP_LIMIT       = 12u,
    Z8_AI_ERR_ROM_VERIFY_FAIL  = 13u,
    Z8_AI_ERR_QUIESCE_ABORT    = 14u,
    Z8_AI_ERR_NO_MEM           = 15u
} z8_ai_err_code_t;

typedef enum z8_subject_detect_mode {
    Z8_SUBJ_MODE_OFF      = 0u,
    Z8_SUBJ_MODE_AUTO     = 1u,
    Z8_SUBJ_MODE_PEOPLE   = 2u,
    Z8_SUBJ_MODE_ANIMAL   = 3u,
    Z8_SUBJ_MODE_VEHICLE  = 4u,
    Z8_SUBJ_MODE_BIRD     = 5u,
    Z8_SUBJ_MODE_AIRPLANE = 6u
} z8_subject_detect_mode_t;

typedef enum z8_face_backend_choice {
    Z8_FACE_BACKEND_NONE      = 0u,
    Z8_FACE_BACKEND_CPU1_A1A  = 1u,
    Z8_FACE_BACKEND_NEUPRO_XL = 2u
} z8_face_backend_choice_t;

typedef enum z8_ai_route_reason {
    Z8_ROUTE_OK_NEUPRO_XL      = 0u,
    Z8_ROUTE_FALLBACK_MODE     = 1u,
    Z8_ROUTE_FALLBACK_VIDEO    = 2u,
    Z8_ROUTE_FALLBACK_C2_FW    = 3u,
    Z8_ROUTE_FALLBACK_C2_BUSY  = 4u,
    Z8_ROUTE_FALLBACK_NO_MODEL = 5u,
    Z8_ROUTE_FALLBACK_BREAKER  = 6u,
    Z8_ROUTE_DISABLED_SAFE     = 7u
} z8_ai_route_reason_t;

typedef enum z8_ipu_snap_state {
    Z8_SNAP_DISARMED  = 0u,
    Z8_SNAP_ARMED     = 1u,
    Z8_SNAP_CAPTURING = 2u,
    Z8_SNAP_DONE      = 3u,
    Z8_SNAP_ERROR     = 4u
} z8_ipu_snap_state_t;

#define Z8_SNAP_FLAG_DEFER_CRC           (1u << 0)
#define Z8_SNAP_FLAG_CHECK_RING_RANGE    (1u << 1)

/* ============================================================================
 * 4. Optional 64-Byte Signed/CRC Manifest Header ('Z8M1')
 * ============================================================================ */

typedef struct z8_ai_manifest_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t slot_id;
    uint32_t flags;
    uint32_t payload_bytes;
    uint32_t payload_crc32;
    uint32_t payload_magic;
    uint32_t target_offset;
    uint32_t model_version;
    uint32_t min_fw_rev;
    uint32_t reserved[5];
    uint32_t header_crc32;
} Z8AiManifestHdr;

_Static_assert(sizeof(Z8AiManifestHdr) == 64u, "Z8AiManifestHdr must be 64 B");
_Static_assert(offsetof(Z8AiManifestHdr, header_crc32) == 0x3Cu, "header_crc32 +0x3C");

/* ============================================================================
 * 5. Per-Slot Descriptor (96 B) & Master DRAM Hub State (1,024 B @ 0x0A11724C00)
 * ============================================================================ */

typedef struct z8_ai_slot_desc {
    uint32_t slot_id;
    uint32_t state;
    uint32_t flags;
    uint32_t last_err;
    uint64_t target_va;
    uint64_t staging_va;
    uint64_t rom_backup_va;
    uint32_t file_bytes;
    uint32_t payload_bytes;
    uint32_t target_offset;
    uint32_t rom_backup_bytes;
    uint32_t expected_crc32;
    uint32_t computed_crc32;
    uint32_t rom_backup_crc32;
    uint32_t model_version;
    uint32_t commit_count;
    uint32_t rollback_count;
    uint32_t last_commit_us;
    uint32_t rollback_pending;
    uint32_t reserved[2];
} Z8AiSlotDesc;

_Static_assert(sizeof(Z8AiSlotDesc) == 96u, "Z8AiSlotDesc must be 96 B");
_Static_assert(offsetof(Z8AiSlotDesc, target_va) == 0x10u, "target_va +0x10");

typedef struct z8_ai_hub_state {
    /* 0x000..0x03F (64 B) */
    uint32_t magic;
    uint32_t version;
    uint32_t loader_state;
    uint32_t active_slot;
    uint32_t drive_letter;
    uint32_t max_chunks_per_step;
    uint32_t quiesce_required;
    uint32_t quiesce_streak;
    uint32_t open_fd;
    uint32_t bytes_read;
    uint32_t payload_staged;
    uint32_t running_crc32;
    uint32_t has_manifest;
    uint32_t hdr_parsed;
    uint32_t hdr_skip_rem;
    uint32_t pending_flags;

    /* 0x040..0x07F (64 B) */
    uint64_t bounce_buf_va;
    uint32_t bounce_buf_bytes;
    uint32_t heap_used_bytes;
    uint32_t total_steps;
    uint32_t total_chunks_read;
    uint32_t crc_rejects;
    uint32_t size_rejects;
    uint32_t quiesce_busy_waits;
    uint32_t commit_total;
    uint32_t rollback_total;
    uint32_t ipu_reboots;
    uint32_t last_err;
    uint32_t last_quiesce_mask;
    uint32_t safe_rollback_latched;
    uint32_t hub_flags;

    /* 0x080..0x0BF (64 B) */
    uint32_t router_last_backend;
    uint32_t router_last_reason;
    uint32_t router_last_subj_mode;
    uint32_t router_core2_state;
    uint32_t router_core2_flags;
    uint32_t router_neupro_picks;
    uint32_t router_cpu1_picks;
    uint32_t router_video_fallbacks;
    uint32_t router_auto_fallbacks;
    uint32_t router_breaker_tripped;
    uint32_t router_reserved[6];

    /* 0x0C0..0x13F (128 B) */
    uint32_t snap_armed;             /* +0x0C0 */
    uint32_t snap_state;             /* +0x0C4 */
    uint32_t snap_target_model_id;   /* +0x0C8 */
    uint32_t snap_flags;             /* +0x0CC */
    uint64_t snap_dst_va;            /* +0x0D0 */
    uint32_t snap_dst_cap;           /* +0x0D8 */
    uint32_t snap_bytes_written;     /* +0x0DC */
    uint32_t snap_frame_id;          /* +0x0E0 */
    uint32_t snap_model_id;          /* +0x0E4 */
    uint32_t snap_rgb_slot_idx;      /* +0x0E8 */
    uint32_t snap_box_count;         /* +0x0EC */
    uint32_t snap_rgb_crc32;         /* +0x0F0 */
    uint32_t snap_out_crc32;         /* +0x0F4 */
    uint32_t snap_capture_us;        /* +0x0F8 */
    uint32_t snap_captures_ok;       /* +0x0FC */
    uint32_t snap_last_err;          /* +0x100 */
    uint32_t snap_crc_ready;         /* +0x104 */
    uint64_t snap_last_rgb_va;       /* +0x108 */
    uint64_t snap_last_out_va;       /* +0x110 */
    uint32_t snap_reserved[10];      /* +0x118..+0x13F: [0]=pend_model,[1]=defer_st,[2]=reboot_cd,[3]=qmask(0..7),[4]=qdrv */

    /* 0x140..0x2BF (384 B): Legacy slots 0..3 (100% r8.1 ABI compatible!) */
    Z8AiSlotDesc slots[Z8_AI_SLOT_LEGACY_COUNT];

    /* 0x2C0..0x2FF (64 B) */
    Z8AiManifestHdr cur_manifest;

    /* 0x300..0x33F (64 B) */
    char cur_path[64];

    /* 0x340..0x3FF (192 B): Geometry v2 + reserved_tail[0..7]=L744 lock, [8..39]=Z8Xm6C2AsyncSlot */
    uint64_t gallery_v2_va;
    uint32_t geom_head_dual_hits;
    uint32_t geom_face_fallback_hits;
    uint32_t geom_backhead_skips;
    uint32_t geom_zero_eye_filters;
    uint32_t geom_video_frames;
    uint32_t geom_photo_frames;
    uint32_t reserved_tail[40];
} Z8AiHubState;

_Static_assert(sizeof(Z8AiHubState) == 1024u, "Z8AiHubState must be exact 1,024 B (<= 2 KiB)");
_Static_assert(offsetof(Z8AiHubState, bounce_buf_va) == 0x040u, "bounce_buf_va +0x040");
_Static_assert(offsetof(Z8AiHubState, router_last_backend) == 0x080u, "router +0x080");
_Static_assert(offsetof(Z8AiHubState, snap_armed) == 0x0C0u, "snap_armed +0x0C0");
_Static_assert(offsetof(Z8AiHubState, slots) == 0x140u, "slots +0x140");
_Static_assert(offsetof(Z8AiHubState, cur_manifest) == 0x2C0u, "cur_manifest +0x2C0");
_Static_assert(offsetof(Z8AiHubState, cur_path) == 0x300u, "cur_path +0x300");
_Static_assert(offsetof(Z8AiHubState, gallery_v2_va) == 0x340u, "gallery_v2_va +0x340");

/* ============================================================================
 * 6. Extended IPU PCNNP Slots State ('AIE1', Exact 256 B @ 0x0A1172AF00)
 *    Holds canonical slots 4..7 (754 Airplane, 700 People, 740 Animal, 750 Vehicle)
 *    with ZERO collision against AIH1 (0x0A11724C00), ZSP1, ZRB1, or L2T1!
 * ============================================================================ */

typedef struct z8_ai_ext_slot_desc {
    uint32_t slot_id;          /* +0x00: 4..7                                       */
    uint32_t model_id;         /* +0x04: 754, 700, 740, 750                         */
    uint32_t state;            /* +0x08: z8_ai_slot_state_t (4B atomic-safe)        */
    uint32_t flags;            /* +0x0C: Z8_AI_SFLAG_*                              */
    uint64_t target_va;        /* +0x10: resolved IPU DRAM VA (8B aligned)          */
    uint64_t rom_backup_va;    /* +0x18: stock ROM VA (8B aligned)                  */
    uint32_t payload_bytes;    /* +0x20: committed payload byte length              */
    uint32_t target_offset;    /* +0x24: 0 (container) or hdr_bytes (0xB0 / 0xF0)   */
    uint32_t expected_crc32;   /* +0x28: manifest/caller expected CRC32             */
    uint32_t computed_crc32;   /* +0x2C: computed IEEE CRC32                        */
    uint32_t rom_backup_crc32; /* +0x30: verified ROM CRC32 after rollback          */
    uint8_t  commit_count;     /* +0x34: commits completed                          */
    uint8_t  rollback_count;   /* +0x35: rollbacks completed                        */
    uint8_t  rollback_pending; /* +0x36: 1 if rollback queued                       */
    uint8_t  last_err;         /* +0x37: z8_ai_err_code_t                           */
} Z8AiExtSlotDesc;

_Static_assert(sizeof(Z8AiExtSlotDesc) == 56u, "Z8AiExtSlotDesc must be exact 56 B");
_Static_assert(offsetof(Z8AiExtSlotDesc, target_va) == 0x10u, "ext target_va +0x10");
_Static_assert(offsetof(Z8AiExtSlotDesc, rom_backup_va) == 0x18u, "ext rom_backup_va +0x18");

typedef struct z8_ai_ext_slots_state {
    uint32_t magic;            /* +0x00: 'AIE1' (0x31454941)                        */
    uint32_t version;          /* +0x04: 1                                          */
    uint32_t slot_base;        /* +0x08: 4                                          */
    uint32_t slot_count;       /* +0x0C: 4                                          */
    uint64_t staging_va;       /* +0x10: shared slot[13] staging VA                 */
    uint32_t committed_mask;   /* +0x18: bit[sid]=1 for committed slots 4..7        */
    uint32_t reserved;         /* +0x1C                                             */
    Z8AiExtSlotDesc slots[Z8_AI_EXT_SLOT_COUNT]; /* +0x20..+0xFF (4 * 56 = 224 B)   */
} Z8AiExtSlotsState;

_Static_assert(sizeof(Z8AiExtSlotsState) == 256u, "Z8AiExtSlotsState must be exact 256 B");
_Static_assert(offsetof(Z8AiExtSlotsState, slots) == 0x20u, "ext slots +0x20");
_Static_assert((Z8_AI_EXT_SLOTS_VA + sizeof(Z8AiExtSlotsState)) <= Z8_AI_HUB_TAIL_END_VA,
               "Z8AiExtSlotsState must fit strictly within 0x0A1172B000");

#ifdef __cplusplus
}
#endif

#endif /* Z8_AI_HUB_ABI_H */
