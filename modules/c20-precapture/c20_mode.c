/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * C20 as a release mode: CH at 20 fps in the place of C15.
 *
 * Derived from the C20 release mode of Born2Ski/NikonFirmwarePatch photo-tools
 * v18.3 (z8nvme/nvme.c, GPL-3.0).
 *
 * The camera stores CH (kind 1) and one flag bit, so a firmware without this
 * module finds an ordinary CH.  The user interface and the dials read C15's
 * kind (6) while the flag is set.  CH itself stays stock at every speed.
 */
#include "c20_fw.h"

enum { REQUEST_NONE, REQUEST_C20, REQUEST_OTHER };

static uint32_t flagged(void)
{
    return (R8(SAVED) & (SAVED_VALID | SAVED_C20)) == (SAVED_VALID | SAVED_C20);
}

static void set_flag(uint32_t on)
{
    uint32_t b = R8(SAVED), n;

    if (!(b & SAVED_VALID)) {
        if (!on) return;
        b = SAVED_VALID | SAVED_DEFAULT;
    }
    n = on ? b | SAVED_C20 : b & ~SAVED_C20;
    if (n != R8(SAVED)) W8(SAVED, n);
}

uint32_t c20_chosen(uint32_t mode, uint32_t kind)
{
    return mode == 1u && kind == KIND_CH && flagged() && !c20_bypassed();
}

/* Pre-capture time of a half-press now, 0 = none. */
uint32_t c20_pre_ms(void)
{
    static const uint16_t ms[4] = { 0, 300, 500, 1000 };
    uint32_t pre;

    if (!c20_chosen(fw_setting(SET_MODE), fw_setting(SET_KIND))) return 0;
    pre = fw_setting(SET_PRE);
    return pre < 4u ? ms[pre] : 0u;
}

/* The settings' rules, before a value is set: C15 is set as CH. */
uint32_t c20_rule(uint32_t id, uint32_t v, uint64_t ctx)
{
    if (c20_bypassed()) return fw_rule(id, v, ctx);
    S->request = v == KIND_C15 ? REQUEST_C20 : REQUEST_OTHER;
    return fw_rule(id, v == KIND_C15 ? KIND_CH : v, ctx);
}

/* The store itself: the flag follows the value. */
uint32_t c20_store(uint32_t id, uint32_t v, uint8_t *changed)
{
    uint32_t request = S->request, was = flagged(), is = 0, ok;

    if (c20_bypassed()) return fw_store(id, v, changed);
    S->request = REQUEST_NONE;
    if (v == KIND_C15) { v = KIND_CH; is = 1; }
    else if (v == KIND_CH) is = request == REQUEST_C20 ? 1u : request == REQUEST_OTHER ? 0u : was;
    ok = fw_store(id, v, changed);
    if ((ok & 1u) && is != was) { set_flag(is); *changed = 1; }
    return ok;
}

/* What the user interface reads: `v` is the stored kind. */
uint32_t c20_shown(uint32_t v)
{
    return v == KIND_CH && flagged() && !c20_bypassed() ? KIND_C15 : v;
}

uint32_t c20_batch(const uint32_t *ids, uint32_t *values, uint32_t n)
{
    uint32_t ok = fw_batch(ids, values, n);

    if (ok & 1u)
        for (uint32_t k = 0; k < n; k++)
            if (ids[k] == SET_KIND) { values[k] = c20_shown(values[k]); break; }
    return ok;
}

/* The effective CH speed. */
uint32_t c20_speed(uint32_t w0, uint64_t ctx)
{
    const volatile uint32_t *m = (const volatile uint32_t *)(uintptr_t)MIRROR;
    volatile uint32_t pair[2];

    if (!c20_chosen(m[0x6C / 4], m[0x80 / 4])) return fw_speed(w0, ctx);
    if (m[0] == 1u && m[0x874 / 4] == SPEED_20FPS) return 1;    /* as the stock function: unchanged */
    pair[0] = SET_CH_SPEED;
    pair[1] = SPEED_20FPS;
    return fw_put_derived(1, &pair[0], &pair[1], ctx) & 1u;
}

/* The release-mode dial steps from the position it remembers, which it takes
 * from the stored kind: put it on CH or C15 by the flag first. */
const c20_position *c20_dial(uint32_t *n)
{
    const c20_position *t = fw_dial_table(n);
    uint32_t at = R32(DIAL_AT), want, k;

    if (c20_bypassed() || at >= *n || t[at].mode != 1u || (t[at].kind != KIND_CH && t[at].kind != KIND_C15)) return t;
    if (fw_dial_get(SET_MODE) != 1u || fw_dial_get(SET_KIND) != KIND_CH) return t;
    want = flagged() ? KIND_C15 : KIND_CH;
    for (k = 0; k < *n; k++)
        if (t[k].mode == 1u && t[k].kind == want && (t[k].usable & 0xFFu)) break;
    if (k < *n && k != at) W32(DIAL_AT, k);
    return t;
}

/* The second dial changes the CH speed; C20 has none. */
uint32_t c20_dial_kind(uint32_t id)
{
    uint32_t v = fw_dial_get(id);

    return id == SET_KIND ? c20_shown(v) : v;
}
