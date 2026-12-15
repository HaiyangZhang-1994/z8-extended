#!/usr/bin/env python3
"""Apply the Zero-Fenestra CJK Font Engine overlay onto a verified Z8 MAIN.

Exact patched sites (every pre-patch byte asserted!):
  1. 0x40880d74 (set_primary_font):   b v68_set_primary_font
  2. 0x41184d8c..0x41184d94 (loader): copy-end 0x40b8a000 -> 0x40c00000
  3. 0x401fe060 (Build ID):           recomputed SHA-256[0:4] | 0x01000000
  (ZERO Fenestra hooks, ZERO 0x401cd328, ZERO 0x401fe20c, ZERO 0x4032e130 chaining!)
"""
import argparse
import hashlib
import json
import struct
import subprocess
import tempfile
from pathlib import Path

BASE = 0x40160000
HERE = Path(__file__).resolve().parent

CODE_CAVE = 0x401FEF00
CODE_CAVE_MAX = 0x401FFF80 - CODE_CAVE  # 4,224 B

CJK1_VA = 0x408C6000
CJK1_MAX = 0x40951000 - CJK1_VA  # 569,344 B

CJK2_VA = 0x40B8A000
CJK2_MAX = 0x40C00000 - CJK2_VA  # 483,328 B

BUILD_ID_VA = 0x401FE060

EXPECTED_SITES = {
    'SET_PRIMARY_FONT': (0x40880D74, 'e80300aa'),  # mov x8, x0
    'LOADER_END_0':     (0x41184D8C, '080094d2'),  # mov x8, #0xa000
    'LOADER_END_1':     (0x41184D90, '0817a8f2'),  # movk x8, #0x40b8, lsl #16
}


def enc_b(at: int, target: int) -> bytes:
    off = (target - at) >> 2
    assert -(1 << 25) <= off < (1 << 25), f"B out of range: {hex(at)} -> {hex(target)}"
    return struct.pack('<I', 0x14000000 | (off & 0x03FFFFFF))


def compile_overlay(c_src: Path, cjk1_size: int, cjk2_size: int):
    with tempfile.TemporaryDirectory() as td:
        t = Path(td)
        obj = t / 'v68.o'
        elf = t / 'v68.elf'
        binf = t / 'v68.bin'
        lds = t / 'v68.ld'
        lds.write_text(f"""
SECTIONS {{
    . = {CODE_CAVE:#x};
    .text : {{ *(.text*) }}
    .rodata : ALIGN(8) {{ *(.rodata*) }}
    /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
""")
        subprocess.run([
            'clang-21', '--target=aarch64-none-elf', '-std=c11', '-O2',
            '-ffreestanding', '-fno-builtin', '-fno-pic', '-fno-pie',
            '-mgeneral-regs-only', '-mstrict-align', '-mno-outline-atomics',
            '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-Wall', '-Wextra', '-Werror',
            f'-DCJK1_SIZE={cjk1_size}u',
            f'-DCJK2_SIZE={cjk2_size}u',
            '-c', str(c_src), '-o', str(obj),
        ], check=True)
        subprocess.run([
            'ld.lld', '-T', str(lds), '-o', str(elf), str(obj),
        ], check=True)

        shdr = subprocess.run(['llvm-readelf', '-S', str(elf)], capture_output=True, text=True, check=True).stdout
        for line in shdr.splitlines():
            for bad in (' .data ', ' .bss ', ' .got ', ' .rela.'):
                assert bad not in line, f"Unexpected section {bad.strip()} in overlay ELF:\n{shdr}"

        nm = subprocess.run(['llvm-nm', str(elf)], capture_output=True, text=True, check=True).stdout
        syms = {}
        for line in nm.splitlines():
            parts = line.split()
            if len(parts) == 3:
                syms[parts[2]] = int(parts[0], 16)

        subprocess.run(['llvm-objcopy', '-O', 'binary', str(elf), str(binf)], check=True)
        raw = binf.read_bytes()
        assert len(raw) <= CODE_CAVE_MAX, f"Overlay too big: {len(raw)} > {CODE_CAVE_MAX}"
        return raw, syms


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--base-main', type=Path, required=True)
    ap.add_argument('--expected-base-sha256', type=str, default=None)
    ap.add_argument('--cjk1', type=Path, default=HERE / 'fonts' / 'cjk_ext_1.hif')
    ap.add_argument('--cjk2', type=Path, default=HERE / 'fonts' / 'cjk_ext_2.hif')
    ap.add_argument('--c-src', type=Path, default=HERE / 'v68_patch_code.c')
    ap.add_argument('--version', type=str, default='v71r7-nofenestra-font-zh')
    ap.add_argument('--identity', type=str, default='04.07.p0', choices=('04.07.p0', '04.08.p0', '04.09.p0', '04.10.p0', '04.11.p0', '04.12.p0', '04.13.p0', '04.14.p0', '04.15.p0', '04.16.p0', '04.17.p0', '04.18.p0', '04.19.p0', '04.20.p0', '04.21.p0', '04.22.p0', '04.23.p0', '04.24.p0', '04.25.p0', '04.26.p0', '04.27.p0', '04.28.p0', '04.29.p0', '04.30.p0', '04.31.p0', '04.32.p0', '04.33.p0', '04.34.p0', '04.35.p0', '04.36.p0', '04.37.p0', '04.38.p0', '04.39.p0', '04.40.p0', '04.41.p0', '04.42.p0', '04.43.p0', '04.44.p0', '04.45.p0', '04.46.p0', '04.47.p0', '04.48.p0', '04.49.p0', '04.50.p0', '04.51.p0', '04.52.p0', '04.53.p0', '04.54.p0', '04.55.p0', '04.56.p0', '04.57.p0', '04.61.p0', '04.62.p0', '04.63.p0', '04.64.p0', '04.65.p0', '04.66.p0', '04.67.p0', '04.68.p0', '04.69.p0', '04.70.p0', '04.71.p0', '04.71.p1'))
    ap.add_argument('--out-main', type=Path, required=True)
    ap.add_argument('--out-json', type=Path, required=True)
    args = ap.parse_args()

    orig = args.base_main.read_bytes()
    assert len(orig) == 81807709, f"Unexpected MAIN size: {len(orig)}"
    base_sha = hashlib.sha256(orig).hexdigest()
    if args.expected_base_sha256:
        assert base_sha == args.expected_base_sha256.lower()

    cjk1 = args.cjk1.read_bytes()
    cjk2 = args.cjk2.read_bytes()
    assert 0 < len(cjk1) <= CJK1_MAX and cjk1[:4] == b'hif\x01'
    assert 0 < len(cjk2) <= CJK2_MAX and cjk2[:4] == b'hif\x01'

    old_bid = struct.unpack_from('<I', orig, BUILD_ID_VA - BASE)[0]
    for name, (addr, hx) in EXPECTED_SITES.items():
        got = orig[addr - BASE:addr - BASE + 4].hex()
        assert got == hx, f"Site {name} @ {hex(addr)}: expected {hx}, got {got}"

    assert not any(orig[CODE_CAVE - BASE:CODE_CAVE - BASE + CODE_CAVE_MAX]), "CODE_CAVE not zero!"
    assert not any(orig[CJK1_VA - BASE:CJK1_VA - BASE + CJK1_MAX]), "CJK1 cave not zero!"
    assert not any(orig[CJK2_VA - BASE:CJK2_VA - BASE + CJK2_MAX]), "CJK2 cave not zero!"

    overlay, syms = compile_overlay(args.c_src, len(cjk1), len(cjk2))
    assert 'v68_set_primary_font' in syms

    img = bytearray(orig)
    img[CJK1_VA - BASE:CJK1_VA - BASE + len(cjk1)] = cjk1
    img[CJK2_VA - BASE:CJK2_VA - BASE + len(cjk2)] = cjk2
    img[CODE_CAVE - BASE:CODE_CAVE - BASE + len(overlay)] = overlay

    patches = {
        0x40880D74: enc_b(0x40880D74, syms['v68_set_primary_font']),
        0x41184D8C: struct.pack('<I', 0xD2800008),  # mov x8, #0
        0x41184D90: struct.pack('<I', 0xF2A81808),  # movk x8, #0x40c0, lsl #16
    }
    for addr, raw in patches.items():
        img[addr - BASE:addr - BASE + len(raw)] = raw

    # Apply Zero-Fenestra 04.07.p0 / 04.08.p0 / 04.09.p0 / 04.10.p0 identity at the 3 MAIN identity sites
    # (04.10.p0 upgrades in 1 step from C 3.11, C 4.06, C 4.07, C 4.08, and C 4.09!)
    # 1. 0xEB29FC: mov w8, #0x3430 ('04'); movk w8, #0x302e/0x312e, lsl #16 ('.0'/'.1'); mov w9, #0x0037..0x0030
    v0406_old = struct.pack('<3I', 0x52868608, 0x72a605c8, 0x528006c9)  # "04.06\0"
    id_insns_map = {
        '04.07.p0': (0x52868608, 0x72a605c8, 0x528006e9),
        '04.08.p0': (0x52868608, 0x72a605c8, 0x52800709),
        '04.09.p0': (0x52868608, 0x72a605c8, 0x52800729),
        '04.10.p0': (0x52868608, 0x72a625c8, 0x52800609),
        '04.11.p0': (0x52868608, 0x72a625c8, 0x52800629),
        '04.12.p0': (0x52868608, 0x72a625c8, 0x52800649),
        '04.13.p0': (0x52868608, 0x72a625c8, 0x52800669),
        '04.14.p0': (0x52868608, 0x72a625c8, 0x52800689),
        '04.15.p0': (0x52868608, 0x72a625c8, 0x528006a9),
        '04.16.p0': (0x52868608, 0x72a625c8, 0x528006c9),
        '04.17.p0': (0x52868608, 0x72a625c8, 0x528006e9),
        '04.18.p0': (0x52868608, 0x72a625c8, 0x52800709),
        '04.19.p0': (0x52868608, 0x72a625c8, 0x52800729),
        '04.20.p0': (0x52868608, 0x72a645c8, 0x52800609),
        '04.21.p0': (0x52868608, 0x72a645c8, 0x52800629),
        '04.22.p0': (0x52868608, 0x72a645c8, 0x52800649),
        '04.23.p0': (0x52868608, 0x72a645c8, 0x52800669),
        '04.24.p0': (0x52868608, 0x72a645c8, 0x52800689),
        '04.25.p0': (0x52868608, 0x72a645c8, 0x528006a9),
        '04.26.p0': (0x52868608, 0x72a645c8, 0x528006c9),
        '04.27.p0': (0x52868608, 0x72a645c8, 0x528006e9),
        '04.28.p0': (0x52868608, 0x72a645c8, 0x52800709),
        '04.29.p0': (0x52868608, 0x72a645c8, 0x52800729),
        '04.30.p0': (0x52868608, 0x72a665c8, 0x52800609),
        '04.31.p0': (0x52868608, 0x72a665c8, 0x52800629),
        '04.32.p0': (0x52868608, 0x72a665c8, 0x52800649),
        '04.33.p0': (0x52868608, 0x72a665c8, 0x52800669),
        '04.34.p0': (0x52868608, 0x72a665c8, 0x52800689),
        '04.35.p0': (0x52868608, 0x72a665c8, 0x528006a9),
        '04.36.p0': (0x52868608, 0x72a665c8, 0x528006c9),
        '04.37.p0': (0x52868608, 0x72a665c8, 0x528006e9),
        '04.38.p0': (0x52868608, 0x72a665c8, 0x52800709),
        '04.39.p0': (0x52868608, 0x72a665c8, 0x52800729),
        '04.40.p0': (0x52868608, 0x72a685c8, 0x52800609),
        '04.41.p0': (0x52868608, 0x72a685c8, 0x52800629),
        '04.42.p0': (0x52868608, 0x72a685c8, 0x52800649),
        '04.43.p0': (0x52868608, 0x72a685c8, 0x52800669),
        '04.44.p0': (0x52868608, 0x72a685c8, 0x52800689),
        '04.45.p0': (0x52868608, 0x72a685c8, 0x528006a9),
        '04.46.p0': (0x52868608, 0x72a685c8, 0x528006c9),
        '04.47.p0': (0x52868608, 0x72a685c8, 0x528006e9),
        '04.48.p0': (0x52868608, 0x72a685c8, 0x52800709),
        '04.49.p0': (0x52868608, 0x72a685c8, 0x52800729),
        '04.50.p0': (0x52868608, 0x72a6a5c8, 0x52800609),
        '04.51.p0': (0x52868608, 0x72a6a5c8, 0x52800629),
    '04.52.p0': (0x52868608, 0x72a6a5c8, 0x52800649),
    '04.53.p0': (0x52868608, 0x72a6a5c8, 0x52800669),
    '04.54.p0': (0x52868608, 0x72a6a5c8, 0x52800689),
    '04.55.p0': (0x52868608, 0x72a6a5c8, 0x528006a9),
    '04.56.p0': (0x52868608, 0x72a6a5c8, 0x528006c9),
    '04.57.p0': (0x52868608, 0x72a6a5c8, 0x528006e9),
    '04.61.p0': (0x52868608, 0x72a6c5c8, 0x52800629),
    '04.62.p0': (0x52868608, 0x72a6c5c8, 0x52800649),
    '04.63.p0': (0x52868608, 0x72a6c5c8, 0x52800669),
    '04.64.p0': (0x52868608, 0x72a6c5c8, 0x52800689),
    '04.65.p0': (0x52868608, 0x72a6c5c8, 0x528006a9),
    '04.66.p0': (0x52868608, 0x72a6c5c8, 0x528006c9),
    '04.67.p0': (0x52868608, 0x72a6c5c8, 0x528006e9),
    '04.68.p0': (0x52868608, 0x72a6c5c8, 0x52800709),
    '04.69.p0': (0x52868608, 0x72a6c5c8, 0x52800729),
    '04.70.p0': (0x52868608, 0x72a6e5c8, 0x52800609),
    '04.71.p0': (0x52868608, 0x72a6e5c8, 0x52800629),
    '04.71.p1': (0x52868608, 0x72a6e5c8, 0x52800629),
    }
    v_new = struct.pack('<3I', *id_insns_map[args.identity])
    id_bytes = args.identity.encode('ascii')
    assert len(id_bytes) == 8
    assert bytes(img[0xEB29FC:0xEB2A08]) == v0406_old, f"0xEB29FC preimage mismatch: {img[0xEB29FC:0xEB2A08].hex()}"
    assert bytes(img[0x14EAA90:0x14EAA98]) == b'04.06.p0'
    assert bytes(img[-9:-1]) == b'04.06.p0'
    img[0xEB29FC:0xEB2A08] = v_new
    img[0x14EAA90:0x14EAA98] = id_bytes
    img[-9:-1] = id_bytes

    # Restamp Build ID at 0x401FE060
    struct.pack_into('<I', img, BUILD_ID_VA - BASE, 0)
    new_bid = struct.unpack('<I', hashlib.sha256(bytes(img)).digest()[:4])[0] | 0x01000000
    struct.pack_into('<I', img, BUILD_ID_VA - BASE, new_bid)

    out_bytes = bytes(img)
    out_sha = hashlib.sha256(out_bytes).hexdigest()
    args.out_main.parent.mkdir(parents=True, exist_ok=True)
    args.out_main.write_bytes(out_bytes)
    args.out_json.parent.mkdir(parents=True, exist_ok=True)

    info = {
        'version': args.version,
        'identity': args.identity,
        'base_main_sha256': base_sha,
        'main_sha256': out_sha,
        'build_id': hex(new_bid),
        'previous_build_id': hex(old_bid),
        'overlay': {
            'va': hex(CODE_CAVE),
            'bytes': len(overlay),
            'max_bytes': CODE_CAVE_MAX,
            'free_bytes': CODE_CAVE_MAX - len(overlay),
            'symbols': {k: hex(v) for k, v in sorted(syms.items()) if k.startswith('v68_')},
        },
        'cjk_ext_1': {'va': hex(CJK1_VA), 'bytes': len(cjk1), 'sha256': hashlib.sha256(cjk1).hexdigest()},
        'cjk_ext_2': {'va': hex(CJK2_VA), 'bytes': len(cjk2), 'sha256': hashlib.sha256(cjk2).hexdigest()},
        'patches': {hex(a): b.hex() for a, b in sorted(patches.items())},
        'physical_camera_verified': False,
    }
    args.out_json.write_text(json.dumps(info, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(info, indent=2))


if __name__ == '__main__':
    main()
