// SPDX-License-Identifier: GPL-3.0-only
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BUFN 160u
#define MAGIC 1u
static struct cs { uint32_t magic, paths, rewrites, refused; } state;
#define S (&state)
static void cs_init_once(struct cs *s) { s->magic = MAGIC; }
static unsigned selected;
static uint32_t drive(void) { return selected; }
static char *native(char *p) { return p; }

static unsigned folders[2], files[2][2], probes, handles;
static int dir_ok(const char *p, volatile uint32_t *code) {
    *code = 0;
    return !!(folders[*p - 'A'] & (strstr(p, "FENESTRA") ? 2 : 1));
}
static int32_t o_open(const char *p, uint32_t f, uint32_t a) {
    assert(!f && a == 0x20u);
    ++probes;
    const char *names[] = {"FACENP.BIN", "LAND5MDL.BIN", "FACEMDL_A1A.BIN",
                           "FACEA1A.BIN", "SAFE.FLAG"};
    for (unsigned i = 0; i < 5; ++i)
        if (!strcmp(strrchr(p, '\\') + 1, names[i]) &&
            (files[*p - 'A'][!!strstr(p, "FENESTRA")] & (1u << i))) {
            ++handles;
            return 7;
        }
    return 0x7fff0000;
}
static void CLOSE_FILE(int32_t fd) { assert(fd == 7 && handles); --handles; }
#include "../core/runtime/cardslot/paths.h"

static void check(const char *p, const char *expected) {
    char buf[BUFN];
    assert(fenestra(p));
    const char *actual = route(p, buf);
    assert(actual && !strcmp(actual, expected) && !handles);
}

int main(void) {
    assert(!fenestra("A:\\FWEXT2") && !fenestra("B:\\DCIM") && !fenestra(0));
    selected = 2;
    folders[1] = 2;
    check("B:\\FWEXT", "B:\\FENESTRA");
    check("A:\\FWEXT\\FACECFG1.CFG", "B:\\FENESTRA\\FACECFG1.CFG");
    selected = 1;
    folders[0] = 3;
    files[0][0] = 1;
    files[0][1] = 11;  // legacy short A1A name
    check("A:\\FWEXT\\FACECFG1.CFG", "A:\\FWEXT\\FACECFG1.CFG");
    assert(!probes);
    check("A:\\FWEXT\\FACENP.BIN", "A:\\FENESTRA\\FACENP.BIN");
    unsigned first = probes;
    check("A:\\FWEXT\\FACEA1A.BIN", "A:\\FENESTRA\\FACEA1A.BIN");
    check("A:\\FWEXT\\LAND5MDL.BIN", "A:\\FENESTRA\\LAND5MDL.BIN");
    check("A:\\FWEXT\\GALLERY.BIN", "A:\\FWEXT\\GALLERY.BIN");
    check("A:\\FWEXT\\FACENP.BIN.tmp", "A:\\FWEXT\\FACENP.BIN.tmp");
    check("B:\\FWEXT\\FACE_C2.BIN", "B:\\FENESTRA\\FACE_C2.BIN");
    assert(first && first == probes);
    state.paths = 0;
    files[0][0] = 7;
    check("A:\\FWEXT\\FACENP.BIN", "A:\\FWEXT\\FACENP.BIN");
    state.paths = 0;
    files[0][0] = 1;
    files[0][1] = 6;
    check("A:\\FWEXT\\LAND5MDL.BIN", "A:\\FWEXT\\LAND5MDL.BIN");
    selected = 2;
    files[0][1] |= 16;
    CLOSE_FILE(slow_open("A:\\FWEXT\\SAFE.FLAG", 0, 0x20));
    assert(!handles);
    char big[BUFN], buf[BUFN];
    memset(big, 'X', sizeof big);
    memcpy(big, "B:\\FWEXT\\", 9);
    big[BUFN - 1] = 0;
    assert(!route(big, buf));
    puts("PASS cardslot paths");
}
