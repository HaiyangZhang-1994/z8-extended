/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 / C 4.50 (r133) CEVA-XM6 Core 2 (ELF#2) Combined PHDR[11] Linker Script:
 *   - Slot 35 (0x23) z8_xm6_slot33_reid_entry    pinned at exact VMA 0x42124500
 *   - Slot 36 (0x24) z8_xm6_slot36_m1u384_entry  pinned at exact VMA 0x42126000
 *
 * Both reside inside the SINGLE existing PHDR[11] (.text.z8c2reid, 0x42124500..0x42170000,
 * 310,016 B budget, 0 new PT_LOAD headers, 0 B .rodata/.data/.bss!).
 */

ENTRY(z8_xm6_slot33_reid_entry)

/* Verified Z8 C3.11 ELF#2 built-in symbols (from z8_xm6_elf2_unswapped.elf .symtab) */
PROVIDE(mss_set_data_memory_region        = 0x41cf04c0);
PROVIDE(_ZN6NeuPro12CNNHARuntimeC1Ev      = 0x41d1c1e0);
PROVIDE(CAnimalDetectionPostprocess_Main  = 0x41d147a0);
PROVIDE(CVehicleDetectionPostprocess_Main = 0x41d17b40);

MEMORY
{
    DRAM_C2_REID (rx) : ORIGIN = 0x42124500, LENGTH = 310016 /* 0x42124500 .. 0x42170000 */
}

SECTIONS
{
    .text.z8c2reid 0x42124500 : ALIGN(32)
    {
        __z8c2reid_text_start = .;
        KEEP(*(.text.z8c2reid.entry))
        *xm6_slot33_reid.o(.text .text.*)
        . = ALIGN(32);
        ASSERT(. <= 0x1b00, "FATAL: Slot 35 code overflowed into Slot 36 @ 0x42126000!");

        . = 0x1b00; /* 0x42124500 + 0x1b00 = 0x42126000 */
        __z8c2m1u384_text_start = .;
        KEEP(*(.text.z8c2m1u384.entry))
        *(.text .text.*)
        . = ALIGN(32);
        __z8c2reid_text_end = .;
    } > DRAM_C2_REID =0x00000000

    .rodata :
    {
        *(.rodata .rodata.*)
    } > DRAM_C2_REID

    .data :
    {
        *(.data .data.*)
    } > DRAM_C2_REID

    .bss (NOLOAD) :
    {
        *(.bss .bss.* COMMON)
    } > DRAM_C2_REID

    /DISCARD/ :
    {
        *(.comment)
        *(.eh_frame*)
        *(.note.GNU-stack)
    }
}

ASSERT(SIZEOF(.text.z8c2reid)        <= 310016, "FATAL: .text.z8c2reid exceeds 0x42170000!")
ASSERT((SIZEOF(.text.z8c2reid) % 32) == 0,      "FATAL: .text.z8c2reid must be a 32-byte multiple!")
ASSERT(SIZEOF(.rodata)               == 0,      "FATAL: .rodata must be 0 bytes for single-PHDR[11]!")
ASSERT(SIZEOF(.data)                 == 0,      "FATAL: writable .data must be 0 bytes!")
ASSERT(SIZEOF(.bss)                  == 0,      "FATAL: writable .bss must be 0 bytes!")
