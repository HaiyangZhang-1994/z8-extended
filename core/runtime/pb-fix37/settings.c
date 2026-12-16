/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Pure-EL1 playback settings stub: Live playback key configuration lives in
 * the native EL1 Setup Menu (Page 0x5D5), so legacy page injection is inactive.
 */
#include "settings.h"
#include "runtime.h"

PbSettings *pb_settings_state(void)
{
    return 0;
}

void pb_settings_poll(PbRuntime *r)
{
    (void)r;
}

int pb_settings_install(PbSettings *s)
{
    (void)s;
    return 0;
}
