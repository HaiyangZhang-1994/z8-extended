/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C3.11 native menu page / row / descriptor binary ABI structures.
 */
#ifndef Z8_DISPLAY_MENU_H
#define Z8_DISPLAY_MENU_H

#include "z8_display_types.h"

#define FX_NATIVE_ROWS   18u
#define FX_NATIVE_EVENTS 18u

typedef struct {
    uint32_t word[11];
} FxNativeRow;

typedef struct {
    uint64_t event;
    uint64_t callback;
    uint64_t condition;
    uint64_t next;
} FxNativeEvent;

typedef struct {
    uint32_t flags;
    uint32_t reserved;
    uintptr_t header;
    uintptr_t rows;
    uintptr_t events;
    uint16_t count;
    uint16_t geometry[15];
} FxNativeDescriptor;

typedef struct {
    uint32_t identity;
    uint32_t reserved;
    uintptr_t previous;
    uintptr_t next;
    uintptr_t surface;
    uintptr_t content;
    uintptr_t callbacks;
    uint16_t count;
    uint16_t selected;
    uint16_t scroll;
    uint16_t other;
    uint64_t unknown[3];
    uintptr_t descriptor;
    uintptr_t tail;
} FxNativePage;

_Static_assert(sizeof(FxNativeRow) == 44u, "Nikon C3.11 menu row size");
_Static_assert(sizeof(FxNativeEvent) == 32u, "Nikon C3.11 menu event size");
_Static_assert(sizeof(FxNativePage) == 96u, "Nikon C3.11 menu page size");

typedef struct {
    uint32_t image;
    uint32_t width;
    uint32_t height;
    uint32_t error;
    uintptr_t surface;
} FxNativeBackdrop;

struct FxNativeRowProgram;

typedef struct FxNativeMenu {
    FxNativePage page;
    FxNativeDescriptor descriptor;
    uint8_t header[340];
    FxNativeRow rows[FX_NATIVE_ROWS];
    uintptr_t events[FX_NATIVE_ROWS];
    uintptr_t callbacks[5];
    FxNativeEvent handlers[FX_NATIVE_ROWS][FX_NATIVE_EVENTS];
    FxNativeBackdrop backdrop;
    struct FxNativeRowProgram *programs[FX_NATIVE_ROWS];
} FxNativeMenu;

#endif /* Z8_DISPLAY_MENU_H */
