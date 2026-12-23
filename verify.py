#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Independent repository boundary, ROM bank, and package verifier for z8-extended."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
from pathlib import Path

from core.package import PACKAGE_BYTES, STOCK_PACKAGE_SHA256, Z8Package, verify_stock_package
from core.pipeline.builder import check_paths_for_plan
from core.pipeline.registry import (
    NFP_V052_UNRELOCATED_BANKS,
    REPO_ROOT,
    audit_bank_overlaps,
    build_plan,
    collect_banks,
    load_nfp_manifest,
    load_registry,
)

IGNORED_DIRS = {'.git', '__pycache__', '.venv', 'build', 'out', 'objects'}

FORBIDDEN_FILENAMES = {
    'ZF_GRAIN.BIN',
    'Z_8_0311.bin',
    'Z_8_0311.BIN',
    'STARTUP-Z8.0',
    'BOOT-Z8.FLAG',
    'v050_bundle.bin',
    'nofenestra_overlay.zlib',
    'overlay.zlib',
    'CC-BY-NC-SA-4.0.txt',
    'FENESTRA-EXCEPTIONS.md',
}

SPDX_RE = re.compile(r'SPDX-License-Identifier:\s*([^\s*]+)')
SPDX_SOURCE_EXTS = {'.c', '.h', '.S', '.py', '.sh', '.swift'}

FORBIDDEN_EXTENSIONS = {'.wlm', '.zip', '.dmg', '.main', '.nef', '.NEF', '.mov', '.MOV'}

# Only tiny audited DSP coexist blobs (< 32 KiB) are permitted as .bin assets
CORE2_TEXT = 'modules/face-priority/xm6_neupro/text_z8c2reid_0x42124500.bin'
ALLOWED_SMALL_BINS = {
    CORE2_TEXT,
    'modules/filmsim-hdf/xm6_coexist/text_z8fx_0x418c4580.bin',
    'modules/filmsim-hdf/xm6_coexist/text_z8fx_0x418c4580_raw_le.bin',
    'modules/filmsim-hdf/xm6_coexist/rodata_idm_0x0003bc40.bin',
}

SECRET_PATTERNS = (
    re.compile(r'gh[opusr]_[A-Za-z0-9]{30,}'),
    re.compile(r'github_pat_[A-Za-z0-9_]{30,}'),
    re.compile(r'-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----'),
)

PERSONAL_PATH_RE = re.compile(r'(?:/Users/ycx|/home/ycx)')


def audit_text_file_bytes(rel: str, suffix: str, data: bytes) -> list[str]:
    """Audit a single text/source file's bytes for hygiene, line endings, secrets, and SPDX."""
    violations: list[str] = []
    if b'\0' in data:
        violations.append(f'Unexpected NUL byte in non-binary file: {rel}')
        return violations
    if b'\r\n' in data:
        violations.append(f'CRLF line endings forbidden (use LF): {rel}')
    size = len(data)
    if size > 768 * 1024:
        violations.append(f'Source file exceeds 768 KiB limit ({size} B): {rel}')
    text = data.decode('utf-8', errors='replace')
    for pat in SECRET_PATTERNS:
        if pat.search(text):
            violations.append(f'Secret/token pattern detected in: {rel}')
    if rel != 'verify.py' and PERSONAL_PATH_RE.search(text):
        violations.append(f'Hardcoded personal path in: {rel}')
    if suffix in SPDX_SOURCE_EXTS and not rel.startswith('LICENSES/'):
        m_spdx = SPDX_RE.search(text[:500])
        if not m_spdx:
            violations.append(f'Missing SPDX-License-Identifier header in: {rel}')
        elif m_spdx.group(1) != 'GPL-3.0-only':
            violations.append(f'Non-GPL-3.0-only SPDX ({m_spdx.group(1)}) in: {rel}')
    return violations


def audit_source_tree(root: Path = REPO_ROOT) -> dict:
    """Audit repository for proprietary leaks, NFP fork residue, personal paths, and bank overlaps."""
    violations: list[str] = []
    file_count = 0

    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames if d not in IGNORED_DIRS)
        for fname in sorted(filenames):
            if fname == '.git':
                continue
            if fname == '.DS_Store' or fname.startswith('._'):
                violations.append(f'macOS metadata file present: {Path(dirpath, fname).relative_to(root)}')
                continue
            p = Path(dirpath, fname)
            rel = p.relative_to(root).as_posix()
            file_count += 1

            if p.is_symlink():
                violations.append(f'Symlink forbidden in source tree: {rel}')
                continue

            if fname.startswith('fenestra_') and p.suffix == '.h':
                violations.append(f'Forbidden legacy Fenestra header present: {rel}')
                continue

            if fname in FORBIDDEN_FILENAMES:
                violations.append(f'Forbidden proprietary/vendored artifact: {rel}')
                continue

            if p.suffix in FORBIDDEN_EXTENSIONS:
                violations.append(f'Forbidden binary/archive extension: {rel}')
                continue

            size = p.stat().st_size
            if p.suffix == '.bin':
                if rel == CORE2_TEXT and (size != 26272 or hashlib.sha256(p.read_bytes()).hexdigest() !=
                                          'f34eb90ba69e4cee94b04cee35f720a775a93367596938b301f2b8195a26fe15'):
                    violations.append('Invalid Core 2 payload')
                if rel not in ALLOWED_SMALL_BINS or size > 256 * 1024:
                    violations.append(f'Unapproved or oversized .bin asset ({size} B): {rel}')
                continue

            if p.suffix == '.png':
                if not rel.startswith('docs/images/') or size > 512 * 1024:
                    violations.append(f'Unapproved or oversized PNG ({size} B): {rel}')
                continue

            # Text / source checks
            data = p.read_bytes()
            violations.extend(audit_text_file_bytes(rel, p.suffix, data))

    # Validate module registry, profiles, path existence, and ROM bank disjointness
    reg = load_registry(root / 'modules/registry.json')
    nfp_man = load_nfp_manifest(root / 'compat/nfp/manifest.json')
    for profile in reg['profiles']:
        for with_nfp in (False, True):
            for with_spaf in (False, True):
                combos = (
                    ([], ['usb-diag']), ([], ['usb-diag', 'bird-af']), ([], ['usb-diag', 'lut-3d'])
                ) if with_spaf else (
                    ([], []), (['usb-diag'], []), ([], ['usb-diag']), ([], ['bird-af']), ([], ['lut-3d'])
                )
                for extra_en, extra_dis in combos:
                    prof_mods = (set(reg['profiles'][profile]['modules']) | set(extra_en)) - set(extra_dis)
                    if with_nfp and 'bird-af' in prof_mods and 'lut-3d' in prof_mods:
                        try:
                            build_plan(profile=profile, enable=extra_en, disable=extra_dis,
                                       with_nfp=with_nfp, with_spaf=with_spaf)
                        except ValueError:
                            continue
                        violations.append(
                            f'Expected NFP+bird-af+lut-3d conflict guard for '
                            f'profile={profile} en={extra_en} dis={extra_dis}'
                        )
                        continue
                    plan = build_plan(profile=profile, enable=extra_en, disable=extra_dis,
                                      with_nfp=with_nfp, with_spaf=with_spaf)
                    missing = check_paths_for_plan(plan)
                    for m in missing:
                        violations.append(
                            f'Missing path for profile={profile} en={extra_en} dis={extra_dis} '
                            f'nfp={with_nfp} spaf={with_spaf}: {m}')

    # Double-check NFP relocated ranges never overlap declared forbidden banks
    nfp_reloc_spans = []
    for r in nfp_man['relocations']:
        if 'new_range' in r:
            nfp_reloc_spans.append((r['id'], int(r['new_range'][0], 16), int(r['new_range'][1], 16)))
    for fb in nfp_man['forbidden_banks']:
        flo, fhi = int(fb['lo'], 16), int(fb['hi'], 16)
        for rid, rlo, rhi in nfp_reloc_spans:
            if rlo < fhi and flo < rhi:
                violations.append(f'NFP relocation {rid} ({rlo:#x}..{rhi:#x}) overlaps forbidden bank {fb["name"]}')

    # Full-set bank check (standalone full, NFP+LUT without bird-af, and NFP+bird-af without lut-3d;
    # SPAF shares 0x40ADD000 with hil_lab so test with usb-diag disabled when include_spaf=True)
    all_mods = list(reg['modules'])
    standalone_spans = collect_banks(reg, all_mods, include_nfp=False, include_spaf=False)
    for a, b in audit_bank_overlaps(standalone_spans):
        violations.append(f'Standalone bank overlap: {a.owner}/{a.name} vs {b.owner}/{b.name}')
    standalone_spaf = collect_banks(reg, [m for m in all_mods if m != 'usb-diag'], include_nfp=False, include_spaf=True)
    for a, b in audit_bank_overlaps(standalone_spaf):
        violations.append(f'Standalone SPAF bank overlap: {a.owner}/{a.name} vs {b.owner}/{b.name}')

    for label, nfp_mods, inc_spaf in (
        ('nfp_lut',       [m for m in all_mods if m != 'bird-af'], False),
        ('nfp_bird',      [m for m in all_mods if m != 'lut-3d'],  False),
        ('nfp_lut_spaf',  [m for m in all_mods if m not in ('bird-af', 'usb-diag')], True),
        ('nfp_bird_spaf', [m for m in all_mods if m not in ('lut-3d', 'usb-diag')],  True),
    ):
        nfp_spans = collect_banks(reg, nfp_mods, include_nfp=True, include_spaf=inc_spaf)
        for a, b in audit_bank_overlaps(nfp_spans):
            violations.append(f'{label} bank overlap: {a.owner}/{a.name} vs {b.owner}/{b.name}')
        for s in nfp_spans:
            for gname, glo, ghi in NFP_V052_UNRELOCATED_BANKS:
                if s.lo < ghi and glo < s.hi:
                    violations.append(
                        f'{label} bank {s.owner}/{s.name} ({s.lo:#x}..{s.hi:#x}) '
                        f'overlaps {gname} ({glo:#x}..{ghi:#x})'
                    )

    return {
        'passed': len(violations) == 0,
        'files_audited': file_count,
        'profiles_checked': sorted(reg['profiles']),
        'violations': violations,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description='Verify z8-extended source cleanliness, bank layout, or built packages')
    ap.add_argument('--audit-source', action='store_true', help='Run full source cleanliness, license-boundary, and bank audit')
    ap.add_argument('--check-stock', type=Path, help='Validate official Nikon Z8 C3.11 Z_8_0311.bin')
    ap.add_argument('--check-package', type=Path, help='Validate structure, CRC-16, and SHA-1 of a built Z_8_NNNN.bin')
    args = ap.parse_args(argv)

    if args.check_stock:
        info = verify_stock_package(args.check_stock)
        print(json.dumps({'passed': True, **info}, indent=2))
        return 0

    if args.check_package:
        raw = args.check_package.read_bytes()
        pkg = Z8Package(raw)
        print(json.dumps({
            'passed': True,
            'bytes': len(raw),
            'sha256': pkg.sha256,
            'eg_module': pkg.modules[2].name,
            'main_sha256': pkg.modules[2].sha256,
        }, indent=2))
        return 0

    # Default action: source audit
    res = audit_source_tree()
    print(json.dumps(res, indent=2))
    return 0 if res['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
