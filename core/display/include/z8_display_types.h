/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Clean-room status codes shared by the z8-extended EL1 display library.
 */
#ifndef Z8_DISPLAY_TYPES_H
#define Z8_DISPLAY_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifndef Z8_DISPLAY_FX_RESULT_DEFINED
#define Z8_DISPLAY_FX_RESULT_DEFINED 1
typedef enum {
    FX_OK = 0,
    FX_ARGUMENT = 1,
    FX_STATE = 2,
    FX_CAPABILITY = 3,
    FX_BUDGET = 4,
    FX_BUSY = 5,
    FX_STALE = 6,
    FX_TIMEOUT = 7,
    FX_IO = 8,
    FX_BOUNDS = 9,
    FX_INTEGRITY = 10,
    FX_CLOSE = 11,
    FX_EMPTY = 12,
    FX_INTERRUPTED = 13
} FxResult;
#endif

#endif /* Z8_DISPLAY_TYPES_H */
