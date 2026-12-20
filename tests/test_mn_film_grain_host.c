/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan unit tests for Nikon MakerNote Tag 0x006B (Film Grain metadata
 * for Nikon NX Studio) against the real production photo_hooks.c translation unit.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "filmsim_runtime.h"
#include "z8_filmsim_pipeline.h"
#include "z8_hdf_async.h"
#include "z8_native_filmsim_photo.h"
#include "z8_photo_perf_telem.h"

/* Production symbols under test in modules/filmsim-hdf/src/photo/photo_hooks.c */
typedef struct {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint32_t value_off;
    uint32_t pad;
    void (*write_fn)(uint8_t *ifd_entry, const void *meta_src, void *writer_ctx);
} TestTiffTagDesc;

extern void z8_mn_write_film_grain_entry(uint8_t *ifd_entry, void *writer_ctx,
                                         uint8_t intensity, uint8_t size);
extern uint32_t z8_mn_inject_film_grain_tag(void *emitter, const void *writer_ctx,
                                            uint32_t active_cnt,
                                            uint64_t expected_desc_table,
                                            int grain_on, const void *desc_ptr);
extern uint32_t z8_np_hook_mn_inject(void *emitter, const void *meta_src,
                                     void *writer_ctx, uint32_t active_cnt);

/* ---- Controllable mocks for photo_hooks.c wait & Auto Review tests ---- */
static uint64_t g_hook_clock_us = 1000000ULL;
static uint32_t g_hook_play_seq = 0u;
static struct z8_native_filmsim_photo *g_hook_slots[2] = { 0, 0 };
static int      g_review_wait_ticks = 0;
static int      g_review_wait_calls = 0;
static int      g_review_begin_ret = 0;
static int      g_review_begin_calls = 0;
static int      g_review_end_calls = 0;
static int      g_review_scaler_swapped = 0;
static int      g_poll_ticks_until_ready = 0;
static int      g_yield_calls = 0;
static int      g_yield_last_blocked = -1;
static uint64_t g_yield_at_elapsed_us = 0u;
static uint64_t g_wait_start_clock_us = 0u;
static int      g_photo_cfg_active = 0;
static Z8FilmSimConfig g_photo_cfg;
static int      g_nfsp_begin_calls = 0;
static int      g_nfsp_begin_ret = 0;
static int      g_s0_free_at_tick = 0;
static int      g_hook_yield_ticks = 0;
static Z8HdfAsyncEngine *g_mock_hda = 0;
static uint32_t g_mock_swap_seq = 0u;
static int      g_mock_orig_review_ret = 0;
static int      g_mock_orig_review_bumps_swap = 0;
static int      g_mock_post_grade_calls = 0;
static int      g_hda_on_resize_calls = 0;
static int      g_mock_post_grade_last_hdf = -1;
static int      g_mock_post_grade_last_grain = -1;

static void hook_mock_yield(void *ctx)
{
    (void)ctx;
    g_hook_clock_us += 10000ULL; /* 10 ms per mock yield tick */
    ++g_hook_yield_ticks;
    if (g_s0_free_at_tick > 0 && g_hook_yield_ticks >= g_s0_free_at_tick && g_hook_slots[0]) {
        __atomic_store_n(&g_hook_slots[0]->phase, Z8_NFSP_IDLE, __ATOMIC_RELEASE);
    }
    if (g_review_wait_ticks > 0) {
        --g_review_wait_ticks;
    }
    if (g_poll_ticks_until_ready > 0) {
        --g_poll_ticks_until_ready;
    }
}

struct z8_hdf_async_engine *filmsim_runtime_async_hdf(void) { return g_mock_hda; }

uint64_t filmsim_host_review_scaler(void *params)
{
    g_review_scaler_swapped = (params && ((const uint8_t *)params)[0] == 0xA5u) ? 1 : 0;
    return 1u;
}

/* ---- Minimal link stubs for non-MakerNote photo_hooks.c symbols ---- */
uint64_t z8_np_original_resize(uint64_t x) { return x; }
uint64_t z8_np_original_thumbnail(uint64_t x) { (void)x; return 0u; }
uint64_t z8_np_original_cleanup(uint64_t x) { return x; }
uint64_t z8_np_original_review_func(uint64_t x)
{
    (void)x;
    if (g_mock_orig_review_bumps_swap) {
        ++g_mock_swap_seq;
    }
    return (uint64_t)g_mock_orig_review_ret;
}
void live_exposure_confirm_notify(void) {}
uint64_t filmsim_host_jpeg_engine(uint64_t e, void *p) { (void)e; (void)p; return 1u; }
int filmsim_runtime_photo_config(Z8FilmSimConfig *o, uint32_t *s)
{
    if (!g_photo_cfg_active) {
        return 0;
    }
    if (o) *o = g_photo_cfg;
    if (s) *s = 7u;
    return 1;
}
struct z8_native_filmsim_photo *filmsim_runtime_photo_slot(unsigned idx)
{ return idx < 2u ? g_hook_slots[idx] : 0; }
uint64_t filmsim_runtime_time_us(void) { return g_hook_clock_us; }
uint32_t filmsim_play_sequence(void) { return g_hook_play_seq; }
int z8_filmsim_cfg_needs_hdf(const Z8FilmSimConfig *c) { return c && c->hdf_level > 0u; }
int z8_filmsim_cfg_needs_grain(const Z8FilmSimConfig *c) { return c && c->zf_intensity > 0u; }
int z8_nfsp_begin(struct z8_native_filmsim_photo *p, uint64_t ctx, const Z8FilmSimConfig *c, uint32_t s)
{
    (void)p; (void)ctx; (void)c; (void)s;
    ++g_nfsp_begin_calls;
    return g_nfsp_begin_ret;
}
void z8_nfsp_cancel(struct z8_native_filmsim_photo *p) { (void)p; }
int z8_nfsp_poll_generation(struct z8_native_filmsim_photo *p, uint64_t g)
{ (void)p; (void)g; return g_poll_ticks_until_ready <= 0; }
int z8_nfsp_yield_pending_hdf(struct z8_native_filmsim_photo *p, uint64_t g, uint32_t pl, int bl)
{
    (void)p; (void)g; (void)pl;
    ++g_yield_calls;
    g_yield_last_blocked = bl;
    g_yield_at_elapsed_us = g_hook_clock_us - g_wait_start_clock_us;
    return 1;
}
void z8_nfsp_timeout_generation(struct z8_native_filmsim_photo *p, uint64_t g) { (void)p; (void)g; }
uint64_t z8_nfsp_context_generation(struct z8_native_filmsim_photo *p, uint64_t ctx)
{ (void)ctx; return (p && p->generation) ? p->generation : 0u; }
int z8_nfsp_prepare_generation(struct z8_native_filmsim_photo *p, uint64_t ctx, uint64_t g, uint64_t s, uint64_t t)
{ (void)p; (void)ctx; (void)g; (void)s; (void)t; g_wait_start_clock_us = s; return 1; }
uint64_t z8_nfsp_cleanup_begin(struct z8_native_filmsim_photo *p, uint64_t o) { (void)p; (void)o; return 0u; }
int z8_nfsp_cleanup_poll(struct z8_native_filmsim_photo *p, uint64_t g) { (void)p; (void)g; return 1; }
void z8_nfsp_cleanup_end(struct z8_native_filmsim_photo *p, uint64_t g) { (void)p; (void)g; }
void z8_nfsp_wait_return(struct z8_native_filmsim_photo *p, uint64_t o, uint32_t e, uint64_t r)
{ (void)p; (void)o; (void)e; (void)r; }
void z8_nfsp_thumbnail_return(struct z8_native_filmsim_photo *p, uint64_t o, uint64_t r)
{ (void)p; (void)o; (void)r; }
int z8_nfsp_engine_begin_ex(struct z8_native_filmsim_photo *p, uint64_t o, const void *pa, void *lo, void *de, uint32_t sl)
{ (void)p; (void)o; (void)pa; (void)lo; (void)de; (void)sl; return 0; }
void z8_nfsp_engine_end(struct z8_native_filmsim_photo *p, uint64_t r) { (void)p; (void)r; }
int z8_nfsp_review_should_wait(struct z8_native_filmsim_photo *p, uint64_t o)
{
    (void)o;
    ++g_review_wait_calls;
    return (p && g_review_wait_ticks > 0) ? 1 : 0;
}
int z8_nfsp_review_begin(struct z8_native_filmsim_photo *p, uint64_t o, const void *pa, void *lo)
{
    (void)p; (void)o; (void)pa;
    ++g_review_begin_calls;
    if (g_review_begin_ret && g_review_wait_ticks == 0) {
        memset(lo, 0xA5, Z8_NFSP_REVIEW_PARAMS_BYTES);
        return 1;
    }
    return 0;
}
void z8_nfsp_review_end(struct z8_native_filmsim_photo *p) { (void)p; ++g_review_end_calls; }
void z8_nfsp_review_mark_priority(struct z8_native_filmsim_photo *p, uint64_t o) { (void)p; (void)o; }
const void *z8_nfsp_hevc_begin(struct z8_native_filmsim_photo *p, uint64_t o, const void *pa, int a)
{ (void)p; (void)o; (void)pa; (void)a; return 0; }
int z8_nfsp_hevc_end(struct z8_native_filmsim_photo *p, uint64_t o, uint64_t ok)
{ (void)p; (void)o; (void)ok; return 0; }
void z8_hdf_async_release_if_dormant(Z8HdfAsyncEngine *e) { (void)e; }
void z8_hdf_async_on_resize(Z8HdfAsyncEngine *e, uint64_t c, const Z8FilmSimConfig *cfg,
                            uint32_t s, int l, int h, int g)
{ (void)e; (void)c; (void)cfg; (void)s; (void)l; (void)h; (void)g; ++g_hda_on_resize_calls; }
int z8_hdf_async_on_thumbnail(Z8HdfAsyncEngine *e, uint64_t c) { (void)e; (void)c; return 0; }
void z8_hdf_async_on_cleanup(Z8HdfAsyncEngine *e, uint64_t o) { (void)e; (void)o; }
void z8_hdf_async_on_wait(Z8HdfAsyncEngine *e, uint64_t o, uint32_t ev, uint64_t r)
{ (void)e; (void)o; (void)ev; (void)r; }
void z8_hdf_async_on_thumbnail_resize(Z8HdfAsyncEngine *e, uint64_t o, uint64_t r)
{ (void)e; (void)o; (void)r; }
void z8_hdf_async_on_engine_capture(Z8HdfAsyncEngine *e, uint64_t o, uint32_t eng, const void *p, uint32_t sl)
{ (void)e; (void)o; (void)eng; (void)p; (void)sl; }
int z8_hdf_async_review_request(Z8HdfAsyncEngine *e, uint64_t o) { (void)e; (void)o; return 0; }
int z8_hdf_async_review_should_wait(Z8HdfAsyncEngine *e, uint64_t o) { (void)e; (void)o; return 0; }
int z8_hdf_async_review_begin(Z8HdfAsyncEngine *e, uint64_t o, const void *op, void *lp, uint32_t *ji)
{ (void)e; (void)o; (void)op; (void)lp; if (ji) *ji = UINT32_C(0xFFFFFFFF); return 0; }
void z8_hdf_async_review_end(Z8HdfAsyncEngine *e, uint32_t ji) { (void)e; (void)ji; }
uint32_t z8_hdf_async_review_swap_seq(const Z8HdfAsyncEngine *e) { (void)e; return g_mock_swap_seq; }
void z8_hdf_async_review_note_scaler_swap(Z8HdfAsyncEngine *e) { (void)e; ++g_mock_swap_seq; }
int z8_hdf_async_review_post_grade(Z8HdfAsyncEngine *e, uint64_t c, const Z8FilmSimConfig *cfg,
                                   int h, int g)
{
    (void)e; (void)c; (void)cfg;
    ++g_mock_post_grade_calls;
    g_mock_post_grade_last_hdf = h;
    g_mock_post_grade_last_grain = g;
    return 1;
}

/* ---- Controllable Film Grain EXIF mock ---- */
static int     g_grain_active = 0;
static uint8_t g_grain_intensity = 0u;
static uint8_t g_grain_size = 0u;

int filmsim_runtime_query_grain_exif(uint8_t *intensity_out, uint8_t *size_out)
{
    if (!g_grain_active) {
        return 0;
    }
    if (intensity_out) {
        *intensity_out = g_grain_intensity;
    }
    if (size_out) {
        *size_out = g_grain_size;
    }
    return 1;
}

static void dummy_inline_tag_writer(uint8_t *ifd_entry, const void *meta_src, void *writer_ctx)
{
    (void)meta_src;
    (void)writer_ctx;
    ifd_entry[8] = 0xAAu;
    ifd_entry[9] = 0x55u;
    ifd_entry[10] = 0x00u;
    ifd_entry[11] = 0x00u;
}

static uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void init_mock_emitter_and_ctx(uint8_t emitter[0x358], uint8_t writer_ctx[0x80],
                                      uint8_t *tiff_buf, uint32_t ifd_kind,
                                      uint64_t desc_table,
                                      TestTiffTagDesc *descs, const uint16_t *tags,
                                      uint32_t count)
{
    memset(emitter, 0, 0x358);
    memset(writer_ctx, 0, 0x80);

    uint64_t tiff_base = (uint64_t)(uintptr_t)tiff_buf;
    memcpy(writer_ctx + 0x10u, &tiff_base, sizeof(tiff_base));
    memcpy(writer_ctx + 0x34u, &ifd_kind, sizeof(ifd_kind));
    memcpy(emitter + 0x18u, &desc_table, sizeof(desc_table));

    for (uint32_t i = 0u; i < count; ++i) {
        descs[i].tag = tags[i];
        descs[i].type = 3u;
        descs[i].count = 1u;
        descs[i].value_off = 0u;
        descs[i].pad = 0u;
        descs[i].write_fn = dummy_inline_tag_writer;
        uintptr_t p = (uintptr_t)&descs[i];
        memcpy(emitter + 0x30u + (size_t)i * sizeof(uintptr_t), &p, sizeof(p));
    }
    uint16_t cnt16 = (uint16_t)count;
    memcpy(emitter + 0x350u, &cnt16, sizeof(cnt16));
}

/* Simulate Z8 emit_tiff_ifd Pass 2 (0x40d2653c..0x40d265ac) verbatim. */
static void run_pass2_and_verify_grain(uint8_t emitter[0x358], uint8_t writer_ctx[0x80],
                                       uint8_t *tiff_buf, uint32_t new_cnt,
                                       int expect_tag_006b,
                                       uint8_t expect_intensity, uint8_t expect_size)
{
    /* TIFF MakerNote header: "II*\0" + IFD0 offset 8 */
    memset(tiff_buf, 0xCC, 4096);
    tiff_buf[0] = 'I';
    tiff_buf[1] = 'I';
    tiff_buf[2] = 0x2Au;
    tiff_buf[3] = 0x00u;
    tiff_buf[4] = 0x08u;
    tiff_buf[5] = 0x00u;
    tiff_buf[6] = 0x00u;
    tiff_buf[7] = 0x00u;

    uint8_t *ifd_ptr = tiff_buf + 8u;
    /* strh w24, [x21], #2 */
    ifd_ptr[0] = (uint8_t)(new_cnt & 0xFFu);
    ifd_ptr[1] = (uint8_t)((new_cnt >> 8) & 0xFFu);
    ifd_ptr += 2u; /* NOTE: 2-byte aligned, NOT 4-byte aligned, just like Z8! */

    /* next_ifd_offset = 0, then align up to 4 bytes -> writer_ctx->cur_payload_ptr */
    uint8_t *end_ptr = ifd_ptr + (size_t)new_cnt * 12u;
    memset(end_ptr, 0, 4u);
    uintptr_t aligned_payload = ((uintptr_t)(end_ptr + 7u)) & ~(uintptr_t)3u;
    uint64_t cur_ptr = (uint64_t)aligned_payload;
    memcpy(writer_ctx + 0x20u, &cur_ptr, sizeof(cur_ptr));

    uint16_t stored_cnt = 0u;
    memcpy(&stored_cnt, emitter + 0x350u, sizeof(stored_cnt));
    assert((uint32_t)stored_cnt == new_cnt);

    uint8_t *entry_cursor = ifd_ptr;
    for (uint32_t i = 0u; i < new_cnt; ++i) {
        uintptr_t desc_va = 0u;
        memcpy(&desc_va, emitter + 0x30u + (size_t)i * sizeof(uintptr_t), sizeof(desc_va));
        const TestTiffTagDesc *desc = (const TestTiffTagDesc *)desc_va;
        memcpy(entry_cursor, desc, 12u);
        desc->write_fn(entry_cursor, 0, writer_ctx);
        entry_cursor += 12u;
    }

    /* Verify TIFF IFD sorting and Tag 0x006B presence/payload */
    uint16_t parsed_cnt = rd_u16_le(tiff_buf + 8u);
    assert(parsed_cnt == new_cnt);
    uint16_t prev_tag = 0u;
    int found_006b = 0;
    for (uint32_t i = 0u; i < parsed_cnt; ++i) {
        const uint8_t *e = tiff_buf + 10u + (size_t)i * 12u;
        uint16_t tag = rd_u16_le(e + 0u);
        uint16_t typ = rd_u16_le(e + 2u);
        uint32_t cnt = rd_u32_le(e + 4u);
        uint32_t val = rd_u32_le(e + 8u);
        if (i > 0u) {
            assert(tag > prev_tag);
        }
        prev_tag = tag;
        if (tag == 0x006Bu) {
            found_006b++;
            assert(typ == 7u);
            assert(cnt == 16u);
            assert((val & 3u) == 0u);
            assert(val == (uint32_t)(aligned_payload - (uintptr_t)tiff_buf));
            const uint8_t *p = tiff_buf + val;
            assert(p[0] == '0' && p[1] == '1' && p[2] == '0' && p[3] == '0');
            assert(p[4] == expect_intensity);
            assert(p[5] == expect_size);
            for (int k = 6; k < 16; ++k) {
                assert(p[k] == 0u);
            }
        }
    }
    assert(found_006b == (expect_tag_006b ? 1 : 0));

    uint64_t final_cur = 0u;
    memcpy(&final_cur, writer_ctx + 0x20u, sizeof(final_cur));
    assert(final_cur == (uint64_t)aligned_payload + (expect_tag_006b ? 16u : 0u));
}

static void test_all_18_grain_combos_and_tag_list_sizes(void)
{
    /* Realistic 82-tag NEF / 76-tag JPG / 75-tag HIF sorted lists straddling 0x0062..0x0083 */
    uint16_t nef_tags[82];
    uint32_t n = 0u;
    for (uint16_t t = 0x0001u; t <= 0x003Eu; ++t) {
        nef_tags[n++] = t;
    }
    nef_tags[n++] = 0x0056u;
    nef_tags[n++] = 0x0062u; /* index 63 */
    nef_tags[n++] = 0x0083u; /* index 64 -> 0x006B must land right here! */
    for (uint16_t t = 0x0084u; n < 82u; ++t) {
        nef_tags[n++] = t;
    }
    assert(n == 82u);

    uint32_t list_sizes[3] = { 82u, 76u, 75u };
    uint8_t emitter[0x358];
    uint8_t writer_ctx[0x80];
    uint8_t tiff_buf[4096];
    TestTiffTagDesc descs[100];

    for (unsigned ls = 0u; ls < 3u; ++ls) {
        uint32_t cnt = list_sizes[ls];
        for (uint8_t inten = 1u; inten <= 6u; ++inten) {
            for (uint8_t sz = 1u; sz <= 3u; ++sz) {
                g_grain_active = 1;
                g_grain_intensity = inten;
                g_grain_size = sz;

                init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                                          5u, UINT64_C(0x440CD0B0),
                                          descs, nef_tags, cnt);
                uint32_t new_cnt = z8_np_hook_mn_inject(emitter, 0, writer_ctx, cnt);
                assert(new_cnt == cnt + 1u);

                /* Verify exact sorted insertion slot between 0x0062 and 0x0083 */
                uintptr_t p63 = 0u, p64 = 0u, p65 = 0u;
                memcpy(&p63, emitter + 0x30u + 63u * sizeof(uintptr_t), sizeof(p63));
                memcpy(&p64, emitter + 0x30u + 64u * sizeof(uintptr_t), sizeof(p64));
                memcpy(&p65, emitter + 0x30u + 65u * sizeof(uintptr_t), sizeof(p65));
                assert(((const TestTiffTagDesc *)p63)->tag == 0x0062u);
                assert(((const TestTiffTagDesc *)p64)->tag == 0x006Bu);
                assert(((const TestTiffTagDesc *)p65)->tag == 0x0083u);

                run_pass2_and_verify_grain(emitter, writer_ctx, tiff_buf,
                                           new_cnt, 1, inten, sz);
            }
        }
    }
    printf("PASS: test_all_18_grain_combos_and_tag_list_sizes (NEF 82 / JPG 76 / HIF 75 x 18 combos)\n");
}

static void test_dormant_and_guards(void)
{
    uint16_t tags[4] = { 0x0001u, 0x0062u, 0x0083u, 0x00B7u };
    uint8_t emitter[0x358], emitter_orig[0x358];
    uint8_t writer_ctx[0x80];
    uint8_t tiff_buf[4096];
    TestTiffTagDesc descs[100];

    /* 1. Grain OFF / Dormant / SAFE.FLAG -> 0 bytes changed */
    g_grain_active = 0;
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, tags, 4u);
    memcpy(emitter_orig, emitter, sizeof(emitter));
    assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 4u) == 4u);
    assert(memcmp(emitter, emitter_orig, sizeof(emitter)) == 0);
    run_pass2_and_verify_grain(emitter, writer_ctx, tiff_buf, 4u, 0, 0u, 0u);

    /* 2. Non-MakerNote ifd_kind (0..8 except 5) -> untouched even when Grain ON */
    g_grain_active = 1;
    g_grain_intensity = 4u;
    g_grain_size = 2u;
    for (uint32_t kind = 0u; kind <= 8u; ++kind) {
        if (kind == 5u) {
            continue;
        }
        init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                                  kind, UINT64_C(0x440CD0B0), descs, tags, 4u);
        memcpy(emitter_orig, emitter, sizeof(emitter));
        assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 4u) == 4u);
        assert(memcmp(emitter, emitter_orig, sizeof(emitter)) == 0);
    }

    /* 3. Wrong desc_table != 0x440CD0B0 -> untouched */
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CC6F0), descs, tags, 4u);
    memcpy(emitter_orig, emitter, sizeof(emitter));
    assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 4u) == 4u);
    assert(memcmp(emitter, emitter_orig, sizeof(emitter)) == 0);

    /* 4. Duplicate Tag 0x006B already present -> untouched */
    uint16_t dup_tags[4] = { 0x0001u, 0x0062u, 0x006Bu, 0x0083u };
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, dup_tags, 4u);
    memcpy(emitter_orig, emitter, sizeof(emitter));
    assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 4u) == 4u);
    assert(memcmp(emitter, emitter_orig, sizeof(emitter)) == 0);

    /* 5. Capacity cap: active_cnt == 100 and active_cnt == 0 -> untouched, 0 OOB */
    uint16_t full_tags[100];
    for (uint32_t i = 0u; i < 100u; ++i) {
        full_tags[i] = (uint16_t)(0x0100u + i);
    }
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, full_tags, 100u);
    memcpy(emitter_orig, emitter, sizeof(emitter));
    assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 100u) == 100u);
    assert(memcmp(emitter, emitter_orig, sizeof(emitter)) == 0);

    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, tags, 0u);
    assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 0u) == 0u);

    /* 6. Mismatched emitter->active_cnt != active_cnt -> untouched */
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, tags, 4u);
    uint16_t bad_cnt = 3u;
    memcpy(emitter + 0x350u, &bad_cnt, sizeof(bad_cnt));
    assert(z8_np_hook_mn_inject(emitter, 0, writer_ctx, 4u) == 4u);

    printf("PASS: test_dormant_and_guards\n");
}

static void test_boundary_positions_and_midflight_toggle(void)
{
    uint8_t emitter[0x358];
    uint8_t writer_ctx[0x80];
    uint8_t tiff_buf[4096];
    TestTiffTagDesc descs[10];

    g_grain_active = 1;
    g_grain_intensity = 5u;
    g_grain_size = 3u;

    /* All tags < 0x006B -> append at tail */
    uint16_t low_tags[3] = { 0x0001u, 0x0002u, 0x0062u };
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, low_tags, 3u);
    uint32_t c1 = z8_np_hook_mn_inject(emitter, 0, writer_ctx, 3u);
    assert(c1 == 4u);
    run_pass2_and_verify_grain(emitter, writer_ctx, tiff_buf, c1, 1, 5u, 3u);

    /* All tags > 0x006B -> insert at index 0 */
    uint16_t high_tags[3] = { 0x0083u, 0x0093u, 0x00B7u };
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, high_tags, 3u);
    uint32_t c2 = z8_np_hook_mn_inject(emitter, 0, writer_ctx, 3u);
    assert(c2 == 4u);
    run_pass2_and_verify_grain(emitter, writer_ctx, tiff_buf, c2, 1, 5u, 3u);

    /* Mid-flight toggle-off between Pass 1 inject and Pass 2 write_fn -> valid Off payload */
    init_mock_emitter_and_ctx(emitter, writer_ctx, tiff_buf,
                              5u, UINT64_C(0x440CD0B0), descs, high_tags, 3u);
    uint32_t c3 = z8_np_hook_mn_inject(emitter, 0, writer_ctx, 3u);
    assert(c3 == 4u);
    g_grain_active = 0;
    run_pass2_and_verify_grain(emitter, writer_ctx, tiff_buf, c3, 1, 0u, 0u);

    /* Direct writer clamping checks: invalid intensity -> (0,0); invalid size -> default (2) */
    uint8_t entry[12];
    memset(entry, 0, sizeof(entry));
    uint64_t base = (uint64_t)(uintptr_t)tiff_buf;
    uint64_t cur = base + 64u;
    memcpy(writer_ctx + 0x10u, &base, sizeof(base));
    memcpy(writer_ctx + 0x20u, &cur, sizeof(cur));
    z8_mn_write_film_grain_entry(entry, writer_ctx, 9u, 3u);
    assert(tiff_buf[64] == '0' && tiff_buf[67] == '0' && tiff_buf[68] == 0u && tiff_buf[69] == 0u);
    z8_mn_write_film_grain_entry(entry, writer_ctx, 3u, 0u);
    assert(tiff_buf[80] == '0' && tiff_buf[83] == '0' && tiff_buf[84] == 3u && tiff_buf[85] == 2u);
    assert(rd_u32_le(entry + 4u) == 16u);
    assert(rd_u32_le(entry + 8u) == 80u);

    printf("PASS: test_boundary_positions_and_midflight_toggle\n");
}

extern uint64_t z8_np_hook_review_scaler(void *params, uint64_t outer);
extern uint64_t z8_np_hook_thumbnail(uint64_t ctx);

static void test_review_scaler_bounded_wait_and_burst_deadline(void)
{
    struct z8_native_filmsim_photo s0, s1;
    memset(&s0, 0, sizeof(s0));
    memset(&s1, 0, sizeof(s1));
    s0.ops.yield = hook_mock_yield;
    s1.ops.yield = hook_mock_yield;
    g_hook_slots[0] = &s0;
    g_hook_slots[1] = &s1;

    uint8_t params[Z8_NFSP_REVIEW_PARAMS_BYTES];
    memset(params, 0x11, sizeof(params));

    /* 1. Auto Review waits for in-flight PROCESS -> READY (50 ms) and swaps graded shadow! */
    g_hook_clock_us = 1000000ULL;
    g_hook_play_seq = 0u;
    g_review_wait_ticks = 5; /* 5 x 10 ms = 50 ms */
    g_review_wait_calls = 0;
    g_review_begin_ret = 1;
    g_review_begin_calls = 0;
    g_review_end_calls = 0;
    g_review_scaler_swapped = 0;
    assert(z8_np_hook_review_scaler(params, UINT64_C(0x1000)) == 1u);
    assert(g_review_wait_ticks == 0 && g_review_wait_calls >= 6);
    assert(g_review_scaler_swapped == 1 && g_review_end_calls == 1);

    /* 2. Auto Review wait caps cleanly at 800 ms and passes through stock without deadlock */
    g_hook_clock_us = 2000000ULL;
    g_review_wait_ticks = 200; /* 2000 ms > 800 ms cap */
    g_review_scaler_swapped = 0;
    assert(z8_np_hook_review_scaler(params, UINT64_C(0x1000)) == 1u);
    assert(g_hook_clock_us - 2000000ULL == 800000ULL);
    assert(g_review_scaler_swapped == 0);

    /* 3. Auto Review wait aborts immediately when physical PLAY is pressed */
    g_hook_clock_us = 3000000ULL;
    g_hook_play_seq = 42u;
    g_review_wait_ticks = 50;
    assert(z8_np_hook_review_scaler(params, UINT64_C(0x1000)) == 1u);
    assert(g_hook_clock_us == 3000000ULL); /* 0 ms wait when PLAY pressed */
    g_hook_play_seq = 0u;

    /* 4. Burst z8_np_wait_nfsp: s0=READY, s1=PENDING finishing at 350 ms MUST NOT bypass at 100 ms! */
    g_hook_clock_us = 4000000ULL;
    s0.phase = Z8_NFSP_READY;
    s0.generation = 0u;
    s1.phase = Z8_NFSP_PENDING;
    s1.generation = 77u;
    g_poll_ticks_until_ready = 35; /* 350 ms > old 100 ms bug, < new 1200 ms guard */
    g_yield_calls = 0;
    g_yield_last_blocked = -1;
    assert(z8_np_hook_thumbnail(UINT64_C(0x2000)) == 0u);
    assert(g_yield_calls == 0 && g_poll_ticks_until_ready == 0);

    /* 5. Safety-net blocked deadline still triggers cleanly at >= 1200 ms if genuinely stuck */
    g_hook_clock_us = 5000000ULL;
    g_poll_ticks_until_ready = 500; /* 5000 ms -> hits 1200 ms safety net */
    g_yield_calls = 0;
    g_yield_last_blocked = -1;
    g_yield_at_elapsed_us = 0u;
    assert(z8_np_hook_thumbnail(UINT64_C(0x2000)) == 0u);
    assert(g_yield_calls == 1 && g_yield_last_blocked == 1);
    assert(g_yield_at_elapsed_us >= UINT64_C(1200000));

    g_hook_slots[0] = 0;
    g_hook_slots[1] = 0;
    printf("PASS: test_review_scaler_bounded_wait_and_burst_deadline\n");
}

extern uint64_t z8_np_hook_resize(uint64_t ctx);
extern uint64_t z8_np_hook_review_func(uint64_t ctx);

static int mock_ram_read(void *opaque, uint64_t addr, void *dst, size_t n)
{
    (void)opaque;
    if (!addr || !dst || !n) return 0;
    memcpy(dst, (const void *)(uintptr_t)addr, n);
    return 1;
}

static void test_fix3_begin_nfsp_wait_and_fix4_review_func(void)
{
    struct z8_native_filmsim_photo s0, s1;
    memset(&s0, 0, sizeof(s0));
    memset(&s1, 0, sizeof(s1));
    s0.ops.yield = hook_mock_yield;
    s1.ops.yield = hook_mock_yield;
    s0.ops.read = mock_ram_read;
    s1.ops.read = mock_ram_read;
    g_hook_slots[0] = &s0;
    g_hook_slots[1] = &s1;

    /* Build mock ctx -> outer -> metadata (HIF10: container=1, quality=3) */
    uint8_t ctx_buf[0x40], outer_buf[0x800], meta_buf[0x320];
    memset(ctx_buf, 0, sizeof(ctx_buf));
    memset(outer_buf, 0, sizeof(outer_buf));
    memset(meta_buf, 0, sizeof(meta_buf));
    uint64_t p_outer = (uint64_t)(uintptr_t)outer_buf;
    uint64_t p_meta  = (uint64_t)(uintptr_t)meta_buf;
    uint32_t q_hif = 3u, cont_hif = 1u;
    memcpy(ctx_buf + 0x18u, &p_outer, 8u);
    memcpy(outer_buf + 0x790u, &p_meta, 8u);
    memcpy(meta_buf + 0x294u, &q_hif, 4u);
    memcpy(meta_buf + 0x2fcu, &cont_hif, 4u);

    memset(&g_photo_cfg, 0, sizeof(g_photo_cfg));
    g_photo_cfg.hdf_level = 3u;
    g_photo_cfg.zf_intensity = 6u;
    g_photo_cfg.raw_apply = Z8_RAW_APPLY_HDF_ONLY;
    g_photo_cfg_active = 1;
    g_mock_hda = 0;

    /* Fix #3a: s0=READY, s1=PROCESS -> z8_np_hook_resize waits until s0 frees at tick 5 (50 ms)! */
    s0.phase = Z8_NFSP_READY;
    s1.phase = Z8_NFSP_PROCESS;
    s0.photos_bypassed = 0u;
    g_hook_clock_us = 1000000ULL;
    g_hook_play_seq = 0u;
    g_hook_yield_ticks = 0;
    g_s0_free_at_tick = 5;
    g_nfsp_begin_calls = 0;
    g_nfsp_begin_ret = 1;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 1 && s0.photos_bypassed == 0u && g_hook_yield_ticks == 5);

    /* Fix #3b: Non-draining slots (COLLECT + QUARANTINE) break in 0 ms (deadlock-free)! */
    s0.phase = Z8_NFSP_COLLECT;
    s1.phase = Z8_NFSP_QUARANTINE;
    s0.photos_bypassed = 0u;
    g_hook_yield_ticks = 0;
    g_s0_free_at_tick = 0;
    g_nfsp_begin_calls = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 0 && s0.photos_bypassed == 1u && g_hook_yield_ticks == 0);

    /* Fix #3c: Playback press breaks in 0 ms even when s0=READY, s1=PROCESS! */
    s0.phase = Z8_NFSP_READY;
    s1.phase = Z8_NFSP_PROCESS;
    s0.photos_bypassed = 0u;
    g_hook_play_seq = 9u;
    g_hook_yield_ticks = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(s0.photos_bypassed == 1u && g_hook_yield_ticks == 0);
    g_hook_play_seq = 0u;

    /* Fix #4a: FUN_40eade18 RAW quick-develop (no 0x40eae0e4 swap) -> triggers review_post_grade! */
    Z8HdfAsyncEngine mock_eng;
    memset(&mock_eng, 0, sizeof(mock_eng));
    mock_eng.ops.read_ram = mock_ram_read;
    g_mock_hda = &mock_eng;
    g_mock_swap_seq = 10u;
    g_mock_orig_review_ret = 0;
    g_mock_orig_review_bumps_swap = 0;
    g_mock_post_grade_calls = 0;
    assert(z8_np_hook_review_func((uint64_t)(uintptr_t)ctx_buf) == 0u);
    assert(g_mock_post_grade_calls == 1 && g_mock_post_grade_last_hdf == 1 && g_mock_post_grade_last_grain == 1);

    /* Fix #4b: 0x40eae0e4 already swapped -> ZERO double-grading! */
    g_mock_orig_review_bumps_swap = 1;
    g_mock_post_grade_calls = 0;
    assert(z8_np_hook_review_func((uint64_t)(uintptr_t)ctx_buf) == 0u);
    assert(g_mock_post_grade_calls == 0);
    g_mock_orig_review_bumps_swap = 0;

    /* Fix #4c: RAW-only (quality=1, container=0) respects raw_apply (HDF_ONLY -> hdf=1, grain=0; OFF -> skip)! */
    uint32_t q_raw = 1u, cont_8 = 0u;
    memcpy(meta_buf + 0x294u, &q_raw, 4u);
    memcpy(meta_buf + 0x2fcu, &cont_8, 4u);
    g_mock_post_grade_calls = 0;
    assert(z8_np_hook_review_func((uint64_t)(uintptr_t)ctx_buf) == 0u);
    assert(g_mock_post_grade_calls == 1 && g_mock_post_grade_last_hdf == 1 && g_mock_post_grade_last_grain == 0);

    g_photo_cfg.raw_apply = Z8_RAW_APPLY_OFF;
    g_mock_post_grade_calls = 0;
    assert(z8_np_hook_review_func((uint64_t)(uintptr_t)ctx_buf) == 0u);
    assert(g_mock_post_grade_calls == 0);

    g_photo_cfg_active = 0;
    g_mock_hda = 0;
    g_hook_slots[0] = 0;
    g_hook_slots[1] = 0;
    printf("PASS: test_fix3_begin_nfsp_wait_and_fix4_review_func\n");
}

static void test_v71_8_nfsp_primary_and_hda_overflow_routing(void)
{
    struct z8_native_filmsim_photo s0, s1;
    Z8HdfAsyncEngine mock_eng;
    memset(&s0, 0, sizeof(s0));
    memset(&s1, 0, sizeof(s1));
    memset(&mock_eng, 0, sizeof(mock_eng));
    s0.ops.yield = hook_mock_yield;
    s1.ops.yield = hook_mock_yield;
    s0.ops.read = mock_ram_read;
    s1.ops.read = mock_ram_read;
    mock_eng.ops.read_ram = mock_ram_read;
    g_hook_slots[0] = &s0;
    g_hook_slots[1] = &s1;
    g_mock_hda = &mock_eng;

    uint8_t ctx_buf[0x40], outer_buf[0x800], meta_buf[0x320];
    memset(ctx_buf, 0, sizeof(ctx_buf));
    memset(outer_buf, 0, sizeof(outer_buf));
    memset(meta_buf, 0, sizeof(meta_buf));
    uint64_t p_outer = (uint64_t)(uintptr_t)outer_buf;
    uint64_t p_meta  = (uint64_t)(uintptr_t)meta_buf;
    memcpy(ctx_buf + 0x18u, &p_outer, 8u);
    memcpy(outer_buf + 0x790u, &p_meta, 8u);

    memset(&g_photo_cfg, 0, sizeof(g_photo_cfg));
    g_photo_cfg.hdf_level = 3u;
    g_photo_cfg.zf_intensity = 6u;
    g_photo_cfg.raw_apply = Z8_RAW_APPLY_OFF;
    g_photo_cfg_active = 1;
    g_hook_play_seq = 0u;
    g_hook_clock_us = 10000000ULL;

    volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
    uint32_t prev_jpg = fpt->route_nfsp_jpg_only;
    uint32_t prev_rj  = fpt->route_nfsp_rawjpg_off;
    uint32_t prev_ovf = fpt->route_hda_overflow;

    /* 1. Single-JPG (quality=3, container=0) with NFSP free -> NFSP-primary, 0 HDA1! */
    uint32_t q_jpg = 3u, cont_8 = 0u;
    memcpy(meta_buf + 0x294u, &q_jpg, 4u);
    memcpy(meta_buf + 0x2fcu, &cont_8, 4u);
    s0.phase = Z8_NFSP_IDLE;
    s1.phase = Z8_NFSP_IDLE;
    s0.photos_bypassed = 0u;
    g_nfsp_begin_calls = 0; g_nfsp_begin_ret = 1; g_hda_on_resize_calls = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 1 && g_hda_on_resize_calls == 0 && s0.photos_bypassed == 0u);
    assert(fpt->route_nfsp_jpg_only == prev_jpg + 1u);

    /* 2. RAW+JPG with raw_apply=OFF (quality=0, container=0) -> NFSP-primary, 0 HDA1! */
    uint32_t q_rj = 0u;
    memcpy(meta_buf + 0x294u, &q_rj, 4u);
    g_nfsp_begin_calls = 0; g_hda_on_resize_calls = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 1 && g_hda_on_resize_calls == 0 && s0.photos_bypassed == 0u);
    assert(fpt->route_nfsp_rawjpg_off == prev_rj + 1u);

    /* 3. NFSP saturated (COLLECT + QUARANTINE) on Single-JPG -> overflows cleanly to HDA1 with 0 bogus bypass! */
    memcpy(meta_buf + 0x294u, &q_jpg, 4u);
    s0.phase = Z8_NFSP_COLLECT;
    s1.phase = Z8_NFSP_QUARANTINE;
    s0.photos_bypassed = 0u;
    g_nfsp_begin_calls = 0; g_hda_on_resize_calls = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 0 && g_hda_on_resize_calls == 1 && s0.photos_bypassed == 0u);
    assert(fpt->route_hda_overflow == prev_ovf + 1u);

    /* 4. NFSP saturated on RAW+JPG (raw_apply=OFF) -> also overflows cleanly to HDA1! */
    memcpy(meta_buf + 0x294u, &q_rj, 4u);
    g_nfsp_begin_calls = 0; g_hda_on_resize_calls = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 0 && g_hda_on_resize_calls == 1 && s0.photos_bypassed == 0u);
    assert(fpt->route_hda_overflow == prev_ovf + 2u);

    /* 5. HIF10 (container=1) saturated -> stays NFSP-only (never overflows to 8-bit HDA1)! */
    uint32_t cont_10 = 1u;
    memcpy(meta_buf + 0x294u, &q_jpg, 4u);
    memcpy(meta_buf + 0x2fcu, &cont_10, 4u);
    s0.photos_bypassed = 0u;
    g_nfsp_begin_calls = 0; g_hda_on_resize_calls = 0;
    assert(z8_np_hook_resize((uint64_t)(uintptr_t)ctx_buf) == (uint64_t)(uintptr_t)ctx_buf);
    assert(g_nfsp_begin_calls == 0 && g_hda_on_resize_calls == 0 && s0.photos_bypassed == 1u);

    g_photo_cfg_active = 0;
    g_mock_hda = 0;
    g_hook_slots[0] = 0;
    g_hook_slots[1] = 0;
    printf("PASS: test_v71_8_nfsp_primary_and_hda_overflow_routing\n");
}

int main(void)
{
    test_all_18_grain_combos_and_tag_list_sizes();
    test_dormant_and_guards();
    test_boundary_positions_and_midflight_toggle();
    test_review_scaler_bounded_wait_and_burst_deadline();
    test_fix3_begin_nfsp_wait_and_fix4_review_func();
    test_v71_8_nfsp_primary_and_hda_overflow_routing();
    printf("ALL MAKERNOTE 0x006B + PHOTO HOOKS HOST TESTS PASSED!\n");
    return 0;
}
