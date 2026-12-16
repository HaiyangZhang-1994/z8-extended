/* SPDX-License-Identifier: GPL-3.0-only */
/* Pure-EL1 Nikon Z8 C3.11 CJK Font Engine overlay (0x401fef00..0x401fff80).
 * Pure read-only code; ZERO writable .data/.bss (uses 32 B of boot-cleared DRAM
 * at 0xa116d3490 for the 3 cached font faces).
 *
 * Hooks ONLY 0x40880d74 (set_primary_font):
 *   When Slot 0 is any stock CJK face (Font[0,1,2,3,13,14,15,22,23]:
 *   asc=1760, desc=288, adv0=2048), binds:
 *     Slot 1 = stock Font[18] (95/95 printable ASCII + symbols)
 *     Slot 2 = CJK_EXT_1 @ 0x408c6000 (GB2312 L1 + CJK punct)
 *     Slot 3 = CJK_EXT_2 @ 0x40b8a000 (GB2312 L1 rest + Trad + L2)
 *   When Slot 0 is non-CJK: clears Slot 1..3 = NULL -> 100% stock rendering.
 */
#include <stdint.h>

#define FONT18_ADDR   UINT64_C(0x42dbf97d)
#define FONT18_SIZE   10591u
#define CJK1_ADDR     UINT64_C(0x408c6000)
#define CJK2_ADDR     UINT64_C(0x40b8a000)
#define FONT_ROM_LO   UINT64_C(0x42b47218)
#define FONT_ROM_HI   UINT64_C(0x42dec310)
#define FONT_CACHE_VA UINT64_C(0xa116d3490)
#define OPEN_FONT_VA  UINT64_C(0x40881888)

#ifndef CJK1_SIZE
#error "CJK1_SIZE must be defined at compile time"
#endif
#ifndef CJK2_SIZE
#error "CJK2_SIZE must be defined at compile time"
#endif

typedef struct {
    uint64_t engine;
    uint64_t f18;
    uint64_t cjk1;
    uint64_t cjk2;
} V68FontCache;

typedef uint64_t (*OpenFontFn)(uint64_t engine, uint32_t type, uint64_t data, uint32_t size);

static int is_stock_cjk_face(uint64_t face) {
    if (!face) return 0;
    uint64_t rom = *(const volatile uint64_t *)(uintptr_t)(face + 24u);
    if (rom < FONT_ROM_LO || rom >= FONT_ROM_HI) return 0;
    uint32_t asc_desc = *(const uint32_t *)(uintptr_t)(rom + 8u);
    uint16_t adv0 = *(const uint16_t *)(uintptr_t)(rom + 24u);
    return asc_desc == 0x012006e0u && adv0 == 2048u;
}

uint32_t v68_set_primary_font(uint64_t engine, uint64_t face) {
    if (!engine) return 5u;

    uint64_t s1 = 0u, s2 = 0u, s3 = 0u;
    if (is_stock_cjk_face(face)) {
        volatile V68FontCache *c = (volatile V68FontCache *)(uintptr_t)FONT_CACHE_VA;
        if (c->engine != engine) {
            c->f18 = 0u;
            c->cjk1 = 0u;
            c->cjk2 = 0u;
            c->engine = engine;
        }
        OpenFontFn open_font = (OpenFontFn)(uintptr_t)OPEN_FONT_VA;
        if (!c->f18)  c->f18  = open_font(engine, 0u, FONT18_ADDR, FONT18_SIZE);
        if (!c->cjk1) c->cjk1 = open_font(engine, 0u, CJK1_ADDR, (uint32_t)CJK1_SIZE);
        if (!c->cjk2) c->cjk2 = open_font(engine, 0u, CJK2_ADDR, (uint32_t)CJK2_SIZE);
        s1 = c->f18;
        s2 = c->cjk1;
        s3 = c->cjk2;
    }

    volatile uint64_t *slots = (volatile uint64_t *)(uintptr_t)(engine + 232u);
    if (slots[0] == face && slots[1] == s1 && slots[2] == s2 && slots[3] == s3) {
        return 0u;
    }
    slots[0] = face;
    slots[1] = s1;
    slots[2] = s2;
    slots[3] = s3;
    *(volatile uint32_t *)(uintptr_t)(engine + 18640u) = 1u;
    *(volatile int32_t  *)(uintptr_t)(engine + 224u)   = -1;
    return 0u;
}
