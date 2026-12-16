/* SPDX-License-Identifier: GPL-3.0-only */
/* Logical FWEXT paths. All probes use the original filesystem trampolines. */
#define PATH_CODE __attribute__((section(".paths"), noinline))


static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static PATH_CODE int fenestra(const char *p) {
    static const char tag[] = "A:\\FWEXT";
    if (!p || (*p != 'A' && *p != 'B')) return 0;
    for (unsigned i = 1; i < 8u; ++i)
        if (p[i] != tag[i]) return 0;
    return !p[8] || p[8] == '\\';
}

static const char *legacy_root(char card) {
    return card == 'A' ? "A:\\FENESTRA" : "B:\\FENESTRA";
}

static PATH_CODE const char *make_path(char *buf, char card, int legacy, const char *suffix) {
    const char *root = legacy ? legacy_root(card) : "A:\\FWEXT";
    unsigned i = 0;
    while (root[i]) { buf[i] = root[i]; ++i; }
    buf[0] = card;
    while (*suffix && i < BUFN - 1u) buf[i++] = *suffix++;
    buf[i] = 0;
    return *suffix ? 0 : native(buf);
}

static int valid_fd(int32_t fd) { return fd >= 0 && fd != 0x7fff0000; }

static PATH_CODE int exists(char card, int legacy, const char *suffix) {
    char buf[BUFN];
    int32_t fd = o_open(make_path(buf, card, legacy, suffix), 0u, 0x20u);
    if (!valid_fd(fd)) return 0;
    (void)CLOSE_FILE(fd);
    return 1;
}

static const char *const models[] = {
    "\\FACENP.BIN", "\\LAND5MDL.BIN", "\\FACEMDL_A1A.BIN", "\\FACEA1A.BIN"
};

static PATH_CODE int complete(char card, int legacy) {
    return exists(card, legacy, models[0]) && exists(card, legacy, models[1]) &&
           (exists(card, legacy, models[2]) || exists(card, legacy, models[3]));
}

enum { CURRENT = 1, LEGACY_ALL, LEGACY_MODELS, BOTH };

/* Cache per physical slot. Defer file probes until a face model is requested.
 * Concurrent first users must all follow the same winning group decision. */
static PATH_CODE int use_legacy(char card, const char *suffix) {
    volatile uint32_t *cache = &S->paths;
    unsigned shift = card == 'A' ? 0u : 8u;
    uint32_t state = __atomic_load_n(cache, __ATOMIC_ACQUIRE);
    for (;;) {
        unsigned mode = (state >> shift) & 0xffu;
        unsigned next;
        if (!mode) {
            uint32_t code;
            int current = dir_ok(card == 'A' ? "A:\\FWEXT" : "B:\\FWEXT", &code);
            int legacy = dir_ok(legacy_root(card), &code);
            if (current < 0 || legacy < 0 || (!current && !legacy)) return 0;
            next = current ? (legacy ? BOTH : CURRENT) : LEGACY_ALL;
        } else {
            if (mode == LEGACY_ALL) return 1;
            if (mode == CURRENT) return 0;
            unsigned i = 0;
            while (i < 4 && !equal(suffix, models[i])) ++i;
            if (i == 4) return 0;
            if (mode == LEGACY_MODELS) return 1;
            next = !complete(card, 0) && complete(card, 1) ? LEGACY_MODELS : CURRENT;
        }
        uint32_t updated = (state & ~(0xffu << shift)) | (next << shift);
        if (__atomic_compare_exchange_n(cache, &state, updated, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            state = updated;
    }
}

static PATH_CODE const char *route(const char *p, char *buf) {
    if (p[0] == 'B' && __atomic_load_n(&S->magic, __ATOMIC_ACQUIRE) != MAGIC)
        cs_init_once(S);
    uint32_t d = p[0] == 'B' ? 2u : drive();
    if (d == 1 || d == 2) {
        char card = d == 1 ? 'A' : 'B';
        int legacy = use_legacy(card, p + 8);
        if (!legacy && card == *p) return p;
        const char *q = make_path(buf, card, legacy, p + 8);
        if (q) {
            __atomic_fetch_add(&S->rewrites, 1u, __ATOMIC_RELAXED);
            return q;
        }
    }
    __atomic_fetch_add(&S->refused, 1u, __ATOMIC_RELAXED);
    return 0;
}

static PATH_CODE int32_t slow_open(const char *p, uint32_t f, uint32_t a) {
    char b[BUFN];
    /* Boot bypass always checks physical slots, even with a drive override. */
    if (!f && equal(p + 8, "\\SAFE.FLAG")) {
        int32_t fd = o_open(p, f, a);
        if (valid_fd(fd)) return fd;
        return o_open(make_path(b, *p, 1, p + 8), f, a);
    }
    const char *q = route(p, b);
    return q ? o_open(q, f, a) : (int32_t)0x8000ff01u;
}
