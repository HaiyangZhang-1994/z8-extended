/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * One half-press in CL or CH: the burst runs from the half-press on, without a time
 * limit, and only the photos around a full press are processed and written.
 *
 * The burst from the half-press (shutter lines, release check, GUI tick) is
 * derived from Born2Ski/NikonFirmwarePatch photo-tools v18.3 (z8nvme/nvme.c,
 * GPL-3.0), changed for this module on 2026-12-25 and 2026-12-26.  There a photo
 * goes through the whole image processing and is dropped when its file is about
 * to be written, so the buffer drains during a long half-press.  Here the
 * decision comes before the image processing:
 *
 *   submit   every photo of the session is stamped with its exposure time
 *   gate     ready check of the pipeline stage in front of the development:
 *            keep = go on, drop = the stock abort path (it frees the buffers;
 *            the file number stays used), hold = "not ready yet"
 *   repost   the stock engine asks a stage that is not ready again at once;
 *            while nothing but held photos waits it sleeps until the next
 *            tick, shutter edge or photo
 */
#include "bp_fw.h"

#define RELEASE_CHECK   BP_MS(150)     /* the contact follows a real release by 42..110 ms */
#define TICK_MS         50u
#define SCREEN_BACK     BP_MS(400)      /* the live view has to run again */
#define SCREEN_WAIT     BP_MS(1000)    /* for a review or an unknown view that stays */
#define TICK_LOST       BP_MS(2000)
#define TAIL            BP_MS(2000)    /* photos under way when the session ends */

extern void bp_tick_entry(void);
#define STAGE_EVENT     1u              /* engine event: look at the waiting photos of lane 0 */

static int swap(volatile uint32_t *at, uint32_t from, uint32_t to)
{
    uint32_t v, f;

    __asm__ volatile("1:\tldaxr %w0, [%2]\n\tcmp %w0, %w3\n\tb.ne 2f\n\tstlxr %w1, %w4, [%2]\n\tcbnz %w1, 1b\n2:"
                     : "=&r"(v), "=&r"(f) : "r"(at), "r"(from), "r"(to) : "memory", "cc");
    return v == from;
}

static int marked(uint32_t state) { return (state & 0xFFFF0000u) == BP_MAGIC; }

/* The state belongs to this power-on: only the module sets the full-press copy
 * while it is active, and the counter has not started again since. */
static int ours(uint64_t now)
{
    return (R32(CSC_FULL) & 1u) && now >= S->t_start && now >= S->t_tick;
}

static int live(uint64_t now) { return marked(S->state) && ours(now); }

static int timer(void)
{
    if (R8(TIMER_AT)) return 1;                         /* pending */
    W64(TIMER_AT + 0x10, (uintptr_t)bp_tick_entry);    /* the UI loop may fire on another core */
    BP_BARRIER();
    if (!fw_timer(TIMER_SLOT, TICK_MS, bp_tick_entry)) return 0;
    W8(TIMER_AT + 0x18, 1);                             /* keep it over a change of the screen */
    return 1;
}

/* Safe in interrupt context: the stock call tells the two apart. */
static void wake(void)
{
    uint64_t engine;

    if (!S->waiting) return;
    BP_BARRIER();                                       /* pairs with bp_gate() */
    engine = S->engine;
    if (!engine) return;
    S->n_wake++;
    fw_engine_event(engine, STAGE_EVENT);
}

static void ended(uint64_t now)
{
    bp_release(&S->presses, now);
    S->t_end = now;
    S->tail = 1;
}

static void stop(uint32_t state, uint64_t now)
{
    if (!swap(&S->state, state, 0)) return;
    ended(now);
    fw_line(PIN_FULL, 0);
    if (!(R32(LINES) >> 4 & 1u)) fw_line(PIN_HALF, 0);
    wake();
}

/* The shutter lines (interrupt).  During a session a full press only opens a
 * window, and a dropped half-press line is checked by step() first. */
void bp_line(uint64_t pin, uint64_t level)
{
    uint32_t p = (uint32_t)pin, state;
    uint64_t now;

    if (p != PIN_HALF && p != PIN_FULL) { fw_line(pin, level); return; }
    state = S->state;
    if (!marked(state)) {
        if (level) S->tail = 0;                         /* the next photos are new ones */
        fw_line(pin, level);
        return;
    }
    now = now_ticks();
    if (!ours(now)) { fw_line(pin, level); return; }
    if (now - S->t_tick > TICK_LOST) {
        stop(state, now);
        if (level) S->tail = 0;
        fw_line(pin, level);
        return;
    }
    if (p == PIN_FULL) {
        if (level) { S->pressed = 1; bp_press(&S->presses, now, BP_MS(S->pre_ms)); }
        else bp_release(&S->presses, now);
        wake();
    } else if (!level) {
        S->t_release = now;
        swap(&S->state, state, BP_RELEASING);
    } else if (state != BP_ACTIVE) {
        swap(&S->state, state, BP_ACTIVE);
    }
}

static void start(void)
{
    uint32_t pre, exposure = 0, state = S->state;
    uint64_t now;

    if (marked(state) || state == BP_STARTING) return;
    if (!(R32(LINES) >> 4 & 1u) || !(R32(CSC_HALF) & 1u) || (R32(CSC_FULL) & 1u)) return;
    pre = bp_pre_ms(&exposure);
    if (!pre || !swap(&S->state, state, BP_STARTING)) return;
    now = now_ticks();
    if (S->t_start > now || S->t_end > now) {           /* the counter has started again */
        for (uint32_t k = 0; k < BP_STAMPS; k++) STAMPS->at[k].key = 0;
        S->presses.open = 0;
        S->presses.count = 0;
        S->waiting = 0;
    }
    S->pre_ms = pre;
    S->exposure_ms = exposure;
    S->t_start = S->t_tick = S->t_release = now;
    S->t_end = 0;
    S->tail = 0;
    S->pressed = 0;
    S->held = 0;
    bp_release(&S->presses, now);                      /* a window left open by a stop */
    if (!timer()) { S->state = 0; return; }             /* without the tick nothing would end the session */
    BP_BARRIER();
    S->state = BP_ACTIVE;
    fw_line(PIN_FULL, 1);                               /* CSC sees a full press, as from the line */
}

/* What is on the screen when a half-press comes, which closes most of it. */
enum { SCREEN_SHOOTING, SCREEN_OVERLAY, SCREEN_CHANGES, SCREEN_AWAY };

static int in_ram(uint64_t p)
{
    return !(p & 3u) && ((p >= 0xA00000000ull && p < 0xA40000000ull) || (p >= 0xE00000000ull && p < 0xE40000000ull));
}

static int screen(void)
{
    uint64_t view = R64(VIEW_POINTER), page;
    uint32_t id;

    if (!in_ram(view)) return SCREEN_CHANGES;
    id = R32(view + VIEW_ID);
    if (id == VIEW_MENU || (id == VIEW_PLAYBACK && R8(PLAYBACK_MEMORY))) return SCREEN_AWAY;
    if (id != VIEW_SHOOTING || R32(view + VIEW_READY) != 1u) return SCREEN_CHANGES;
    page = fw_page();
    return in_ram(page) && R32(page) >> 16 == PAGE_SHOOTING ? SCREEN_SHOOTING : SCREEN_OVERLAY;
}

/* A half-press that could not start the burst at once does so when the shooting
 * screen has been back for SCREEN_BACK; a release or a full press in between
 * leaves everything to the stock firmware.  The menu and the playback are waited
 * for as long as they stay, everything else (the review of a new photo) for
 * SCREEN_WAIT.  The live view runs on behind an overlay such as the i menu: the
 * time of closing it is enough, and one that stays open does not matter. */
static void from_screen(uint64_t now)
{
    int on;

    if (marked(S->state) || now < S->t_screen || !(R32(LINES) >> 4 & 1u) || !(R32(CSC_HALF) & 1u) || (R32(CSC_FULL) & 1u)) {
        S->t_screen = 0;
        return;
    }
    on = screen();
    if (bp_too_early() || on == SCREEN_AWAY || (on == SCREEN_CHANGES && now - S->t_half < SCREEN_WAIT)) S->t_screen = now;
    else if (now - S->t_screen >= SCREEN_BACK) {
        S->t_screen = 0;
        start();
        return;
    }
    timer();
}

static void step(void)
{
    uint32_t state = S->state, exposure;
    uint64_t now = now_ticks();

    if (live(now)) {
        S->t_tick = now;
        exposure = bp_exposure_ms();
        if (exposure) S->exposure_ms = exposure;       /* the light has changed */
        if (state == BP_ACTIVE && !(R32(LINES) >> 4 & 1u)) {
            S->t_release = now;                         /* let go of while the session was starting */
            swap(&S->state, state, BP_RELEASING);
        } else if (state == BP_RELEASING && now - S->t_release >= RELEASE_CHECK
                && !(R32(CONTACTS) >> 31 & 1u) && swap(&S->state, state, 0)) {
            ended(now);
            fw_line(PIN_FULL, 0);
            fw_line(PIN_HALF, 0);
        }
        wake();
        timer();
    } else if (S->t_end && now >= S->t_end && now - S->t_end < TAIL) {
        wake();                                         /* the last photos of the session */
        timer();
    }
    if (S->t_screen) from_screen(now);
}

void bp_tick(void) { step(); }

/* In front of the capture state control's event handler. */
void bp_event(uint32_t event)
{
    if (event == EV_HALF_ON) {
        if (marked(S->state) && !ours(now_ticks())) S->state = 0;
        S->t_screen = 0;
        if (marked(S->state)) return;
        if (!bp_too_early()) {
            if (!bp_pre_ms(0)) return;
            if (screen() == SCREEN_SHOOTING) { start(); return; }
        }
        S->t_half = now_ticks();
        if (timer()) S->t_screen = S->t_half;
    } else if (event == EV_PHOTO_DONE && marked(S->state)) {
        step();
    }
}

/* ---- the still pipeline ---- */

/* A job keeps its context and its photo record until it is finished. */
static uint32_t key_of(uint64_t ctx)
{
    uint64_t record = R64(ctx + CTX_RECORD);
    uint32_t key = (uint32_t)ctx, photo = record ? (uint32_t)R64(record + RECORD_PHOTO) : 0u;

    key ^= photo << 7 | photo >> 25;
    return key ? key : 1u;
}

/* Under the submit mutex of the stock function. */
uint32_t bp_submit(uint64_t job)
{
    if (S->t_start) {                                   /* no session since power-on: stock */
        uint64_t now = now_ticks(), end = S->t_end;
        uint32_t key = key_of(R64(job));

        if (live(now) || (S->tail && now >= end && now - end < TAIL)) bp_stamp_put(STAMPS, key, now - BP_EXPOSURE);
        else bp_stamp_drop(STAMPS, key);
    }
    return fw_submit(job);
}

/* The abort check at the top of the stage's ready function: 0 = go on, 1 = the
 * photo is dropped, 2 = ask again later. */
uint32_t bp_gate(uint64_t ctx)
{
    uint64_t now, t;
    uint32_t key, r;

    if (!S->t_start) return fw_aborted(ctx);
    now = now_ticks();
    key = key_of(ctx);
    if (!bp_stamp_get(STAMPS, key, now, &t)) return fw_aborted(ctx);
    r = fw_aborted(ctx);
    if (!(r & 1u)) {
        /* A photo of an earlier session cannot get a press any more. */
        int may = live(now) && now - S->t_tick < TICK_LOST && t + BP_EXPOSURE >= S->t_start;

        switch (bp_verdict(&S->presses, t, BP_MS(S->exposure_ms), now, BP_MS(S->pre_ms), may)) {
        case BP_HOLD:
            S->engine = R64(ctx + CTX_ENGINE);
            S->held = key;
            BP_BARRIER();
            S->waiting = 1;
            return 2;
        case BP_DROP:
            W8(ctx + CTX_ABORT, 1);
            r = fw_aborted(ctx);
            S->n_drop++;
            break;
        default:
            S->n_keep++;
            break;
        }
    }
    bp_stamp_drop(STAMPS, key);
    S->held = 0;
    S->waiting = 0;
    return r;
}

/* The engine has put a job back that was not ready and is about to call itself
 * again.  `node` is the job's place in the waiting list `list`. */
void bp_repost(uint64_t engine, uint32_t event, uint64_t node, uint64_t list)
{
    uint32_t held = S->held;

    if (held && S->engine == engine && R64(list + NODE_NEXT) == node && key_of(R64(node - JOB_NODE)) == held) {
        uint64_t now = now_ticks();

        if (live(now) && now - S->t_tick < TICK_LOST) return;
    }
    fw_engine_event(engine, event);
}

/* 0 = no session, 1 = buffering, 2 = the full press is held. */
uint32_t bp_phase(void)
{
    if (!(R32(CSC_HALF) & 1u) || !live(now_ticks())) return 0;
    return S->presses.open ? 2u : 1u;
}
