/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef Z8_AF_PHOTO_LAYOUT_H
#define Z8_AF_PHOTO_LAYOUT_H
#include <stdint.h>

/* Shared boot-cleared tail. Both producers run independently. */
#define Z8_NF_C2L3_STATE_VA    UINT64_C(0x0A1171FE00)
#define Z8_NF_PHOTO_TELEM_VA   UINT64_C(0x0A1171FF00)
#define Z8_NF_BHAF_STATE_VA    UINT64_C(0x0A11720000)

#endif
