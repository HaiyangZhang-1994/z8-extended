/* SPDX-License-Identifier: GPL-3.0-only */
/* Host ASan+UBSan unit test for C64 in-camera slot delete (0 .NP3 card deletion)
 * and persistent Hide Stock C20 (SC_FLAG_HIDE_C20) in slotcard.c + ext_menu_ui.c. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "slotcard.h"

/* In-memory simulated card directory holding SC*.REC generation files */
#define MAX_SIM_FILES 32u
typedef struct {
    uint32_t gen;
    uint32_t len;
    int      present;
    uint8_t  data[SC_FILE_MAX];
} SimFile;

typedef struct {
    SimFile  files[MAX_SIM_FILES];
    int      open_idx;
    uint32_t open_pos;
    int      open_wr;
    uint32_t deleted_count;
} SimCard;

static SimFile *sim_find(SimCard *c, uint32_t gen) {
    for (uint32_t i = 0u; i < MAX_SIM_FILES; ++i)
        if (c->files[i].present && c->files[i].gen == gen) return &c->files[i];
    return NULL;
}

static void run_sc(Sc *s, SimCard *c) {
    ScIo io;
    ScReply rep;
    memset(&rep, 0, sizeof(rep));
    for (uint32_t step = 0u; step < 8192u; ++step) {
        if (sc_next(s, &rep, &io) == SC_DONE) return;
        memset(&rep, 0, sizeof(rep));
        switch (io.op) {
        case SC_IO_SCAN: {
            uint32_t best = 0u;
            for (uint32_t i = 0u; i < MAX_SIM_FILES; ++i)
                if (c->files[i].present && c->files[i].gen > best) best = c->files[i].gen;
            rep.value = best;
            rep.result = SC_R_OK;
            break;
        }
        case SC_IO_OPEN_READ: {
            SimFile *f = sim_find(c, io.gen);
            if (!f) { rep.result = SC_R_MISSING; break; }
            c->open_idx = (int)(f - c->files);
            c->open_pos = 0u;
            c->open_wr = 0;
            rep.result = SC_R_OK;
            break;
        }
        case SC_IO_CREATE: {
            if (sim_find(c, io.gen)) { rep.result = SC_R_FAILED; break; }
            int free_i = -1;
            for (uint32_t i = 0u; i < MAX_SIM_FILES; ++i)
                if (!c->files[i].present) { free_i = (int)i; break; }
            assert(free_i >= 0);
            c->files[free_i].present = 1;
            c->files[free_i].gen = io.gen;
            c->files[free_i].len = 0u;
            c->open_idx = free_i;
            c->open_pos = 0u;
            c->open_wr = 1;
            rep.result = SC_R_OK;
            break;
        }
        case SC_IO_READ: {
            assert(c->open_idx >= 0 && !c->open_wr);
            SimFile *f = &c->files[c->open_idx];
            uint32_t rem = (c->open_pos < f->len) ? (f->len - c->open_pos) : 0u;
            uint32_t n = (io.bytes < rem) ? io.bytes : rem;
            if (n) memcpy(io.read, f->data + c->open_pos, n);
            c->open_pos += n;
            rep.done = n;
            rep.result = SC_R_OK;
            break;
        }
        case SC_IO_WRITE: {
            assert(c->open_idx >= 0 && c->open_wr);
            SimFile *f = &c->files[c->open_idx];
            assert(c->open_pos + io.bytes <= SC_FILE_MAX);
            memcpy(f->data + c->open_pos, io.write, io.bytes);
            c->open_pos += io.bytes;
            if (c->open_pos > f->len) f->len = c->open_pos;
            rep.done = io.bytes;
            rep.result = SC_R_OK;
            break;
        }
        case SC_IO_CLOSE:
            c->open_idx = -1;
            rep.result = SC_R_OK;
            break;
        case SC_IO_DELETE: {
            SimFile *f = sim_find(c, io.gen);
            if (f) { f->present = 0; ++c->deleted_count; }
            rep.result = SC_R_OK;
            break;
        }
        default:
            assert(0 && "unexpected op");
        }
    }
    assert(0 && "sc_next did not terminate");
}

static void make_rec(uint8_t out[SC_RECORD], uint32_t idx, const char *name) {
    memset(out, 0, SC_RECORD);
    uint32_t bank = idx / 64u, slot = idx % 64u;
    out[0] = 1u; /* valid */
    for (uint32_t p = 0u; p < 3u; ++p) {
        uint32_t k = (p == 1u ? 0u : UINT32_C(0x01000000)) | ((0x7cu + bank) << 8u) | (slot << 2u) | p;
        out[4u + 4u * p + 0u] = (uint8_t)k;
        out[4u + 4u * p + 1u] = (uint8_t)(k >> 8u);
        out[4u + 4u * p + 2u] = (uint8_t)(k >> 16u);
        out[4u + 4u * p + 3u] = (uint8_t)(k >> 24u);
    }
    size_t n = strlen(name);
    if (n > 19u) n = 19u;
    memcpy(out + 16u, name, n);
}

static void test_delete_and_hide_c20_roundtrip(void) {
    static SimCard card;
    static Sc s1, s2, s3;
    memset(&card, 0, sizeof(card));
    card.open_idx = -1;

    uint8_t r10[SC_RECORD], r11[SC_RECORD], rv10[SC_RECORD];
    make_rec(r10, 9u, "PhotoFilm10");
    make_rec(r11, 10u, "PhotoFilm11");
    make_rec(rv10, 64u + 9u, "VideoLog10");

    /* 1. Initial commit: 3 slots, limit=64, hide_c20=0 (legacy compatible) */
    sc_init(&s1, UINT64_C(0x123456789abcdef0), 1u);
    sc_put_record(&s1, 9u, r10);
    sc_put_record(&s1, 10u, r11);
    sc_put_record(&s1, 73u, rv10);
    s1.next_limit = 64u;
    s1.next_flags = 0u;
    sc_begin_commit(&s1);
    run_sc(&s1, &card);
    assert(s1.status == SC_OK);
    assert(s1.head == 1u);
    assert(s1.used[9u] == 1u && s1.used[10u] == 1u && s1.used[73u] == 1u);
    assert(s1.flags == 0u);

    /* 2. Delete Photo C-10 (idx=9) + Video C-10 (idx=73), enable SC_FLAG_HIDE_C20, commit gen 2 */
    sc_delete_record(&s1, 9u);
    sc_delete_record(&s1, 73u);
    assert(s1.table[9u] == 0u && s1.used[9u] == 0u && s1.dirty[9u] == 0u);
    assert(s1.table[73u] == 0u && s1.used[73u] == 0u && s1.dirty[73u] == 0u);
    s1.next_limit = 64u;
    s1.next_flags = SC_FLAG_HIDE_C20;
    sc_begin_commit(&s1);
    run_sc(&s1, &card);
    assert(s1.status == SC_OK);
    assert(s1.head == 2u);
    assert(s1.flags == SC_FLAG_HIDE_C20);

    /* 3. Cold-boot reload into fresh Sc s2: deleted slots MUST NOT resurrect, hide_c20 MUST persist */
    sc_init(&s2, UINT64_C(0x999), 1u);
    sc_begin_load(&s2);
    run_sc(&s2, &card);
    assert(s2.status == SC_OK);
    assert(s2.head == 2u);
    assert(s2.limit == 64u);
    assert(s2.flags == SC_FLAG_HIDE_C20);
    assert(s2.used[9u] == 0u && s2.table[9u] == 0u);
    assert(s2.used[73u] == 0u && s2.table[73u] == 0u);
    assert(s2.used[10u] == 1u && s2.table[10u] == 1u);
    assert(memcmp(s2.records[10u], r11, SC_RECORD) == 0);

    /* 4. Re-import Photo C-10 with new name + turn hide_c20 OFF, commit gen 3, reload into s3 */
    uint8_t r10_new[SC_RECORD];
    make_rec(r10_new, 9u, "ReimportedC10");
    sc_put_record(&s2, 9u, r10_new);
    s2.next_limit = 32u;
    s2.next_flags = 0u;
    sc_begin_commit(&s2);
    run_sc(&s2, &card);
    assert(s2.status == SC_OK);
    assert(s2.head == 3u);
    assert(s2.flags == 0u);

    sc_init(&s3, UINT64_C(0x777), 1u);
    sc_begin_load(&s3);
    run_sc(&s3, &card);
    assert(s3.status == SC_OK);
    assert(s3.head == 3u);
    assert(s3.limit == 32u);
    assert(s3.flags == 0u);
    assert(s3.used[9u] == 1u && memcmp(s3.records[9u], r10_new, SC_RECORD) == 0);
    assert(s3.used[10u] == 1u && memcmp(s3.records[10u], r11, SC_RECORD) == 0);
    assert(s3.used[73u] == 0u);

    /* 5. Delete remaining slots & verify GC can reclaim unreferenced old generations */
    sc_delete_record(&s3, 9u);
    sc_delete_record(&s3, 10u);
    s3.next_limit = 64u;
    s3.next_flags = SC_FLAG_HIDE_C20;
    sc_begin_commit(&s3);
    run_sc(&s3, &card);
    assert(s3.status == SC_OK && s3.head == 4u);
    sc_begin_gc(&s3);
    run_sc(&s3, &card);
    assert(s3.status == SC_OK);
    assert(card.deleted_count >= 2u); /* gens 1 & 2 no longer referenced by any slot */
}

int main(void) {
    test_delete_and_hide_c20_roundtrip();
    printf("PASS: test_c64_delete_hide_c20_host (sc_delete_record + SC_FLAG_HIDE_C20 + GC round-trip)\n");
    return 0;
}
