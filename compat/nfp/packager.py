#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""NFP-compatible CLI packager, unified catalog bridge, and verifier for z8-extended.

Provides a drop-in NikonFirmwarePatch-familiar command-line workflow for
z8-extended without forking or vendoring any upstream NikonFirmwarePatch files:
  - --list / --catalog-json   : List z8-extended profiles/modules and optionally
                                read an external upstream NFP gui-catalog.json
  - --check-stock <bin>       : Validate official Nikon Z8 C 3.11 Z_8_0311.bin
  - --patch / <stock> <out>   : Plan (--dry-run) or build firmware via build.py
  - --verify <bin>            : Verify container CRC-16, SHA-1, modules, identity
  - --probe-toolchain         : Inspect local Python, Clang 21, LLVM, & VM tools
"""
from __future__ import annotations

import argparse
import ast
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from core.package import (
    PACKAGE_BYTES,
    STOCK_MAIN_SHA256,
    STOCK_PACKAGE_SHA256,
    Z8Package,
    compute_build_id,
    verify_stock_package,
)
from core.package.z8_package import (
    BUILD_ID_OFF,
    CODE_VERSION_OFF,
    RUNTIME_ID_OFF,
    TAG_RE,
    TRAILER_ID_OFF,
    VERSION_RE,
    eg_module_name,
    package_filename,
    sha256_bytes,
    sha256_file,
)
from core.pipeline.builder import check_paths_for_plan, find_default_font
from core.pipeline.registry import build_plan, load_nfp_manifest, load_registry

NFP_CANONICAL_GROUPS: tuple[str, ...] = (
    'video-recording',
    'log-colour',
    'still-photo-tools',
    'raw-precapture',
)

ABOUT_NFP_OMISSION_REASON = (
    'Upstream "About NFP" Setup Menu row is cleanly omitted when composing with '
    'z8-extended so Setup Menu Row 0 (Page 0x5D5) remains owned by z8-extended.'
)

REQUIRED_LLVM_TOOLS: tuple[str, ...] = (
    'ld.lld',
    'llvm-nm',
    'llvm-objcopy',
    'llvm-objdump',
    'llvm-readelf',
)

HOMEBREW_LLVM_DIRS: tuple[str, ...] = (
    '/opt/homebrew/opt/llvm@21/bin',
    '/opt/homebrew/opt/llvm/bin',
    '/usr/local/opt/llvm@21/bin',
    '/usr/local/opt/llvm/bin',
)


MACOS_FALLBACK_CJK_FONTS: tuple[str, ...] = (
    '/System/Library/Fonts/PingFang.ttc',
    '/System/Library/Fonts/STHeiti Medium.ttc',
    '/System/Library/Fonts/STHeiti Light.ttc',
    '/System/Library/Fonts/Hiragino Sans GB.ttc',
    '/System/Library/Fonts/Supplemental/Songti.ttc',
)


def detect_default_cjk_font() -> Path | None:
    """Detect a system CJK TrueType/TTC font across Linux, WSL, and macOS 14+."""
    found = find_default_font()
    if found is not None:
        return found
    for raw in MACOS_FALLBACK_CJK_FONTS:
        p = Path(raw)
        if p.is_file():
            return p
    return None


def _decode_public_version_words(main_bytes: bytes) -> str | None:
    """Decode the 3 ARM64 mov/movk instructions at MAIN+0xEB29FC back to 'NN.NN'."""
    if len(main_bytes) < CODE_VERSION_OFF + 12:
        return None
    w0, w1, w2 = struct.unpack_from('<3I', main_bytes, CODE_VERSION_OFF)
    if (w0 & ~0x1FFFE0, w1 & ~0x1FFFE0, w2 & ~0x1FFFE0) != (0x52800008, 0x72A00008, 0x52800009):
        return None
    raw = struct.pack('<I', ((w0 >> 5) & 0xFFFF) | (((w1 >> 5) & 0xFFFF) << 16))
    raw += struct.pack('<H', (w2 >> 5) & 0xFFFF)
    if len(raw) != 6 or raw[5] != 0:
        return None
    try:
        return raw[:5].decode('ascii')
    except UnicodeDecodeError:
        return None


def _decode_ascii_field(buf: bytes, offset: int, length: int) -> str | None:
    if len(buf) < offset + length:
        return None
    try:
        return buf[offset:offset + length].decode('ascii')
    except UnicodeDecodeError:
        return None


def load_nfp_adapter_metadata() -> dict[str, Any]:
    """Load compat/nfp/manifest.json dynamically without hardcoding upstream tags/hashes."""
    man = load_nfp_manifest()
    upstream = man.get('upstream', {})
    return {
        'schema': man.get('schema'),
        'adapter_id': man.get('adapter_id', 'nfp'),
        'upstream_name': upstream.get('name', 'NikonFirmwarePatch'),
        'upstream_repository': upstream.get('repository', 'https://github.com/XinmiaoZhao/NikonFirmwarePatch'),
        'upstream_tag': upstream.get('tag', 'unknown'),
        'upstream_commit': upstream.get('commit', 'unknown'),
        'upstream_license': upstream.get('license', 'GPL-3.0-only'),
        'distribution_policy': upstream.get('distribution_policy', 'external-only'),
        'relocation_count': len(man.get('relocations', [])),
        'special_site_count': len(man.get('special_sites', [])),
        'about_nfp_omitted': True,
        'about_nfp_reason': ABOUT_NFP_OMISSION_REASON,
    }


def _parse_features_tuple_ast(features_py: Path) -> list[str] | None:
    """Safely extract top-level FEATURES tuple from upstream features.py via AST (no exec)."""
    if not features_py.is_file():
        return None
    try:
        tree = ast.parse(features_py.read_text(encoding='utf-8'), filename=str(features_py))
    except (OSError, SyntaxError):
        return None
    for node in tree.body:
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if isinstance(target, ast.Name) and target.id == 'FEATURES':
                    if isinstance(node.value, (ast.Tuple, ast.List)):
                        vals = [
                            elt.value
                            for elt in node.value.elts
                            if isinstance(elt, ast.Constant) and isinstance(elt.value, str)
                        ]
                        if vals:
                            return vals
    return None


def _detect_upstream_git_info(nfp_dir: Path) -> dict[str, str | None]:
    """Read upstream tag/commit metadata best-effort from release-manifest.json or git."""
    info: dict[str, str | None] = {'tag': None, 'commit': None, 'source': None}
    rel_manifest = nfp_dir / 'release-manifest.json'
    if rel_manifest.is_file():
        try:
            rec = json.loads(rel_manifest.read_text(encoding='utf-8'))
            info['tag'] = rec.get('tag')
            info['commit'] = rec.get('source_commit')
            info['source'] = 'release-manifest.json'
            return info
        except (OSError, ValueError):
            pass

    if (nfp_dir / '.git').exists() and shutil.which('git'):
        try:
            commit = subprocess.check_output(
                ['git', '-C', str(nfp_dir), 'rev-parse', '--short=7', 'HEAD'],
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=5,
            ).strip()
            tag = None
            try:
                tag = subprocess.check_output(
                    ['git', '-C', str(nfp_dir), 'describe', '--tags', '--exact-match'],
                    stderr=subprocess.DEVNULL,
                    text=True,
                    timeout=5,
                ).strip()
            except subprocess.CalledProcessError:
                try:
                    tag = subprocess.check_output(
                        ['git', '-C', str(nfp_dir), 'describe', '--tags', '--always'],
                        stderr=subprocess.DEVNULL,
                        text=True,
                        timeout=5,
                    ).strip()
                except subprocess.CalledProcessError:
                    tag = None
            info['tag'] = tag
            info['commit'] = commit or None
            info['source'] = 'git'
        except (OSError, subprocess.SubprocessError):
            pass
    return info


def inspect_upstream_nfp_dir(nfp_dir: Path) -> dict[str, Any]:
    """Inspect an external unmodified upstream NikonFirmwarePatch checkout read-only."""
    root = Path(nfp_dir).expanduser().resolve()
    if not root.is_dir():
        raise FileNotFoundError(f'Upstream NikonFirmwarePatch directory not found: {root}')

    adapter = load_nfp_adapter_metadata()
    git_info = _detect_upstream_git_info(root)
    gui_catalog_path = root / 'resources' / 'gui-catalog.json'
    features_py_path = root / 'features.py'

    features_from_py = _parse_features_tuple_ast(features_py_path)
    feature_entries: list[dict[str, Any]] = []
    gui_catalog_schema: int | None = None

    if gui_catalog_path.is_file():
        raw_cat = json.loads(gui_catalog_path.read_text(encoding='utf-8'))
        gui_catalog_schema = raw_cat.get('schema')
        for item in raw_cat.get('features', []):
            fid = item.get('id')
            if not isinstance(fid, str):
                continue
            feature_entries.append({
                'id': fid,
                'name': item.get('name', {'en': fid}),
                'summary': item.get('summary', {}),
                'camera_entry': item.get('camera_entry', {}),
                'includes_count': len(item.get('includes', [])),
                'limits_count': len(item.get('limits', [])),
                'docs': [d.get('path') for d in item.get('docs', []) if isinstance(d, dict) and d.get('path')],
                'source': 'resources/gui-catalog.json',
            })
    elif features_from_py:
        for fid in features_from_py:
            feature_entries.append({
                'id': fid,
                'name': {'en': fid},
                'summary': {},
                'camera_entry': {},
                'includes_count': 0,
                'limits_count': 0,
                'docs': [],
                'source': 'features.py',
            })
    else:
        raise ValueError(
            f'Directory does not look like an upstream NikonFirmwarePatch checkout '
            f'(neither resources/gui-catalog.json nor features.py found): {root}'
        )

    detected_ids = [f['id'] for f in feature_entries]
    missing_canonical = [g for g in NFP_CANONICAL_GROUPS if g not in detected_ids]
    detected_tag = git_info['tag']
    expected_tag = adapter['upstream_tag']
    tag_matches = bool(detected_tag and expected_tag and detected_tag == expected_tag)

    return {
        'path': str(root),
        'detected_tag': detected_tag,
        'detected_commit': git_info['commit'],
        'metadata_source': git_info['source'],
        'gui_catalog_present': gui_catalog_path.is_file(),
        'gui_catalog_schema': gui_catalog_schema,
        'features_py_present': features_py_path.is_file(),
        'features_py_groups': features_from_py,
        'feature_groups': feature_entries,
        'missing_canonical_groups': missing_canonical,
        'adapter_expected_tag': expected_tag,
        'adapter_expected_commit': adapter['upstream_commit'],
        'tag_matches_adapter': tag_matches,
        'omitted_upstream_items': [
            {
                'id': 'about-nfp',
                'name': 'About NFP (Setup Menu)',
                'status': 'omitted',
                'reason': ABOUT_NFP_OMISSION_REASON,
            }
        ],
        'group_selection_policy': {
            'default_groups': list(NFP_CANONICAL_GROUPS),
            'audited_composition': 'all-4-groups',
            'note': (
                'compat/nfp/relocate_nfp.py builds and audits the full 4-group relocated '
                'NFP bundle with zero ROM collisions against z8-extended.'
            ),
        },
    }


def parse_nfp_groups(raw_values: list[str] | None) -> list[str]:
    """Parse --groups (comma-separated) or --features (space-separated) into canonical order."""
    if not raw_values:
        return list(NFP_CANONICAL_GROUPS)

    tokens: list[str] = []
    for raw in raw_values:
        for part in raw.split(','):
            tok = part.strip()
            if tok:
                tokens.append(tok)

    if not tokens or tokens == ['all']:
        return list(NFP_CANONICAL_GROUPS)

    seen: set[str] = set()
    invalid: list[str] = []
    dups: list[str] = []
    for tok in tokens:
        if tok == 'all':
            return list(NFP_CANONICAL_GROUPS)
        if tok not in NFP_CANONICAL_GROUPS:
            invalid.append(tok)
        elif tok in seen:
            dups.append(tok)
        else:
            seen.add(tok)

    if invalid:
        raise ValueError(
            f'Unknown NFP feature group(s): {", ".join(invalid)}. '
            f'Valid groups: {", ".join(NFP_CANONICAL_GROUPS)} (or "all").'
        )
    if dups:
        raise ValueError(f'Duplicate NFP feature group(s): {", ".join(dups)}')

    return [g for g in NFP_CANONICAL_GROUPS if g in seen]


def _parse_module_list(raw_values: list[str] | None) -> list[str]:
    out: list[str] = []
    for raw in raw_values or []:
        for part in raw.split(','):
            tok = part.strip()
            if tok and tok not in out:
                out.append(tok)
    return out


def _clang_version_line(binary: str) -> str | None:
    try:
        proc = subprocess.run(
            [binary, '--version'],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
        if proc.returncode != 0:
            return None
        lines = proc.stdout.splitlines()
        return lines[0].strip() if lines else None
    except (OSError, subprocess.SubprocessError):
        return None


def _find_clang_major(major: int, override: str | None = None) -> dict[str, Any]:
    candidates: list[str] = []
    if override:
        candidates.append(override)
    candidates.extend([
        f'clang-{major}',
        f'/opt/homebrew/opt/llvm@{major}/bin/clang',
        f'/usr/local/opt/llvm@{major}/bin/clang',
        '/opt/homebrew/opt/llvm/bin/clang',
        '/usr/local/opt/llvm/bin/clang',
        'clang',
        '/usr/bin/clang',
    ])

    checked: set[str] = set()
    for cand in candidates:
        resolved = shutil.which(cand) if not os.path.isabs(cand) else (cand if os.path.isfile(cand) else None)
        if not resolved:
            continue
        real = str(Path(resolved).resolve())
        if real in checked:
            continue
        checked.add(real)
        ver = _clang_version_line(real)
        if ver and f'clang version {major}.' in ver:
            return {'found': True, 'path': real, 'version': ver}
    return {'found': False, 'path': None, 'version': None}


def _find_llvm_bin_dir(clang_path: str | None, override: Path | None = None) -> dict[str, Any]:
    candidate_dirs: list[Path] = []
    if override is not None:
        candidate_dirs.append(Path(override).expanduser().resolve())
    if clang_path:
        candidate_dirs.append(Path(clang_path).resolve().parent)
    lld = shutil.which('ld.lld')
    if lld:
        candidate_dirs.append(Path(lld).resolve().parent)
    for d in HOMEBREW_LLVM_DIRS:
        p = Path(d)
        if p.is_dir():
            candidate_dirs.append(p.resolve())

    # Deduplicate preserving order
    unique_dirs: list[Path] = []
    seen: set[Path] = set()
    for d in candidate_dirs:
        if d not in seen:
            seen.add(d)
            unique_dirs.append(d)

    best_dir: Path | None = None
    best_tools: dict[str, str | None] = {t: None for t in REQUIRED_LLVM_TOOLS}
    best_count = -1

    for d in unique_dirs:
        found: dict[str, str | None] = {}
        for tool in REQUIRED_LLVM_TOOLS:
            tp = d / tool
            found[tool] = str(tp) if tp.is_file() and os.access(tp, os.X_OK) else None
        cnt = sum(1 for v in found.values() if v)
        if cnt > best_count:
            best_count = cnt
            best_dir = d
            best_tools = found
        if cnt == len(REQUIRED_LLVM_TOOLS):
            break

    # Fill any missing tool from current PATH if split across directories
    resolved_tools = dict(best_tools)
    for tool, val in list(resolved_tools.items()):
        if not val:
            w = shutil.which(tool)
            if w:
                resolved_tools[tool] = str(Path(w).resolve())

    missing = [t for t, v in resolved_tools.items() if not v]
    return {
        'found': len(missing) == 0,
        'dir': str(best_dir) if best_dir and best_count > 0 else None,
        'tools': resolved_tools,
        'missing': missing,
    }


def _probe_python_modules(python_bin: str) -> dict[str, bool]:
    """Check whether optional build-time Python packages are importable."""
    code = (
        'import importlib.util, json; '
        'mods = ("keystone", "capstone", "PIL"); '
        'print(json.dumps({m: importlib.util.find_spec(m) is not None for m in mods}))'
    )
    try:
        proc = subprocess.run(
            [python_bin, '-B', '-c', code],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            return json.loads(proc.stdout.strip())
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    return {'keystone': False, 'capstone': False, 'PIL': False}


def probe_toolchain(
    *,
    live_clang: str | None = None,
    movie_clang: str | None = None,
    llvm_bin: Path | None = None,
    python_bin: str | None = None,
) -> dict[str, Any]:
    """Inspect local host toolchain readiness for building z8-extended on macOS or Linux."""
    # Preserve venv symlinks: resolving sys.executable dereferences venv/bin/python3
    # to the system interpreter and drops venv site-packages!
    py_exe = os.path.abspath(python_bin or sys.executable)
    py_mods = _probe_python_modules(py_exe)
    c21 = _find_clang_major(21, live_clang)
    c18 = _find_clang_major(18, movie_clang)
    lbin = _find_llvm_bin_dir(c21['path'], llvm_bin)
    font = detect_default_cjk_font()

    fallbacks = {
        name: shutil.which(cmd)
        for name, cmd in (
            ('docker', 'docker'),
            ('orbstack', 'orb'),
            ('lima', 'limactl'),
            ('podman', 'podman'),
            ('wsl', 'wsl.exe'),
        )
    }

    hints: list[str] = []
    if sys.platform == 'darwin':
        if not c21['found'] or not lbin['found']:
            hints.append(
                'Install native LLVM 21 + lld on macOS via Homebrew: '
                'brew install llvm@21  (or: brew install llvm if Xcode 26 Apple clang 21 is installed)'
            )
    else:
        if not c21['found'] or not lbin['found']:
            hints.append('Install LLVM 21 + lld (e.g. apt install clang-21 lld-21 llvm-21).')

    missing_py = [m for m in ('keystone', 'capstone') if not py_mods.get(m)]
    if missing_py:
        hints.append('Install Python build dependencies: pip3 install -r requirements.txt')
    if not py_mods.get('PIL'):
        hints.append('Pillow not found (optional if building with --skip-fontzh; install via pip3 install Pillow).')

    native_ready = bool(
        c21['found']
        and lbin['found']
        and py_mods.get('keystone')
        and py_mods.get('capstone')
    )

    return {
        'schema': 'z8-extended.toolchain-probe/v1',
        'platform': sys.platform,
        'machine': platform.machine(),
        'python': {
            'executable': py_exe,
            'version': platform.python_version(),
            'packages': py_mods,
        },
        'clang_21': c21,
        'clang_18': c18,
        'llvm_bin': lbin,
        'default_cjk_font': str(font) if font else None,
        'native_build_ready': native_ready,
        'container_fallbacks': {k: v for k, v in fallbacks.items() if v},
        'hints': hints,
    }


def build_unified_catalog(with_nfp: Path | None = None) -> dict[str, Any]:
    """Build a unified JSON catalog of z8-extended + optional external upstream NFP."""
    reg = load_registry()
    adapter = load_nfp_adapter_metadata()

    catalog: dict[str, Any] = {
        'schema': 'z8-extended.packager-catalog/v1',
        'repository': 'z8-extended',
        'target': reg['target'],
        'core': reg['core'],
        'profiles': reg['profiles'],
        'modules': reg['modules'],
        'optional_toggles': [
            {
                'id': mid,
                'name': info['name'],
                'license': info['license'],
                'default_enabled': bool(info.get('default_enabled', False)),
                'cli_enable': f'--enable {mid}',
                'cli_disable': f'--disable {mid}',
                'summary': info.get('summary', ''),
            }
            for mid, info in reg['modules'].items()
            if info.get('optional')
        ],
        'compat_nfp_adapter': adapter,
        'upstream_nfp': None,
    }

    if with_nfp is not None:
        catalog['upstream_nfp'] = inspect_upstream_nfp_dir(with_nfp)

    return catalog


def format_catalog_text(catalog: dict[str, Any]) -> str:
    """Render unified catalog as human-readable CLI output."""
    lines: list[str] = []
    tgt = catalog['target']
    lines.append(f"=== z8-extended Target: {tgt['camera']} ({tgt['base_firmware']}) ===")
    lines.append(f"  Stock package: {tgt['stock_package_name']} ({tgt['stock_package_bytes']:,} B)")
    lines.append(f"  Stock SHA-256: {tgt['stock_package_sha256']}")

    lines.append('\n=== Profiles ===')
    for pid, pinfo in catalog['profiles'].items():
        lines.append(f"  {pid:14s} -> {', '.join(pinfo['modules'])}")
        lines.append(f"                 {pinfo['description']}")

    lines.append('\n=== Optional Modules ===')
    for opt in catalog['optional_toggles']:
        state = 'default ON' if opt['default_enabled'] else 'default OFF'
        lines.append(f"  {opt['id']:14s} [{state:11s}] [{opt['license']}]  {opt['name']}")
        lines.append(f"                 enable: {opt['cli_enable']}  |  disable: {opt['cli_disable']}")

    ad = catalog['compat_nfp_adapter']
    lines.append('\n=== External Upstream NikonFirmwarePatch Adapter (Non-Fork) ===')
    lines.append(f"  Upstream : {ad['upstream_repository']} @ {ad['upstream_tag']} ({ad['upstream_commit']})")
    lines.append(f"  License  : {ad['upstream_license']} ({ad['distribution_policy']})")
    lines.append(f"  Setup UI : About NFP cleanly omitted ({ad['about_nfp_reason']})")

    unfp = catalog.get('upstream_nfp')
    if unfp:
        lines.append(f"\n=== Detected Upstream NFP Checkout: {unfp['path']} ===")
        lines.append(
            f"  Detected tag/commit : {unfp['detected_tag'] or 'unknown'} / "
            f"{unfp['detected_commit'] or 'unknown'} (adapter expects {unfp['adapter_expected_tag']})"
        )
        for fg in unfp['feature_groups']:
            en_name = fg['name'].get('en', fg['id']) if isinstance(fg.get('name'), dict) else fg['id']
            zh_name = fg['name'].get('zh-Hans', '') if isinstance(fg.get('name'), dict) else ''
            label = f'{en_name} / {zh_name}' if zh_name else en_name
            lines.append(f"  - {fg['id']:18s}  {label}")
        for om in unfp.get('omitted_upstream_items', []):
            lines.append(f"  x {om['id']:18s}  [OMITTED] {om['reason']}")
    else:
        lines.append('\n  (Pass --with-nfp <upstream-nfp-dir> to inspect external upstream NFP feature groups)')

    return '\n'.join(lines)


def check_stock(stock_path: Path) -> dict[str, Any]:
    """Validate official Nikon Z8 C 3.11 Z_8_0311.bin via core/package."""
    info = verify_stock_package(stock_path)
    pkg = Z8Package(Path(stock_path).read_bytes())
    if sha256_bytes(pkg.main) != STOCK_MAIN_SHA256:
        raise ValueError(f'Extracted stock MAIN SHA-256 mismatch: {sha256_bytes(pkg.main)}')
    identity = _decode_ascii_field(pkg.main, RUNTIME_ID_OFF, 8)
    pub_ver = _decode_public_version_words(pkg.main)
    return {
        'ok': True,
        'status': 'COMPATIBLE',
        'path': info['path'],
        'bytes': info['bytes'],
        'input_sha256': info['sha256'],
        'main_sha256': sha256_bytes(pkg.main),
        'identity': identity,
        'public_version': pub_ver,
        'modules': [
            {'name': m.name, 'offset': m.offset, 'size': m.size, 'sha256': m.sha256}
            for m in pkg.modules
        ],
        'compat_nfp_adapter': load_nfp_adapter_metadata(),
    }


def verify_package(
    pkg_path: Path,
    *,
    expected_version: str | None = None,
    expected_tag: str | None = None,
) -> dict[str, Any]:
    """Verify a Nikon Z8 .bin update package container, CRCs, fixed modules, and identity."""
    p = Path(pkg_path)
    if not p.is_file():
        raise FileNotFoundError(f'Package file not found: {p}')
    if expected_tag and not expected_version:
        raise ValueError('--tag verification requires --version')
    if expected_version and not VERSION_RE.match(expected_version):
        raise ValueError(f'Invalid expected version {expected_version!r}; expected NN.NN')
    if expected_tag and not TAG_RE.match(expected_tag):
        raise ValueError(f'Invalid expected tag {expected_tag!r}; expected [a-z][0-9]')

    size = p.stat().st_size
    if size != PACKAGE_BYTES:
        raise ValueError(f'Unsupported package size {size} B (expected {PACKAGE_BYTES} B)')

    raw = p.read_bytes()
    pkg = Z8Package(raw)
    eg_mod = pkg.modules[2]
    runtime_id = _decode_ascii_field(pkg.main, RUNTIME_ID_OFF, 8)
    trailer_id = _decode_ascii_field(pkg.main, TRAILER_ID_OFF, 8)
    pub_ver = _decode_public_version_words(pkg.main)

    if not runtime_id or runtime_id != trailer_id:
        raise ValueError(f'Runtime/trailer identity mismatch: {runtime_id!r} vs {trailer_id!r}')
    if not pub_ver or pub_ver != runtime_id[:5]:
        raise ValueError(f'Public version word {pub_ver!r} does not match runtime identity {runtime_id!r}')

    expected_eg = f"eg2070_{runtime_id[:5].replace('.', '')}{runtime_id[6:]}.bi"
    if eg_mod.name != expected_eg:
        raise ValueError(f'EG module name {eg_mod.name!r} does not match embedded identity {runtime_id!r}')

    if expected_version:
        want_tag = expected_tag or runtime_id[6:]
        want_id = f'{expected_version}.{want_tag}'
        if runtime_id != want_id:
            raise ValueError(f'Package identity {runtime_id!r} != expected {want_id!r}')

    embedded_bid = struct.unpack_from('<I', pkg.main, BUILD_ID_OFF)[0]
    computed_bid = compute_build_id(pkg.main)
    is_stock = pkg.sha256 == STOCK_PACKAGE_SHA256
    build_id_valid = True if is_stock else (embedded_bid == computed_bid)

    return {
        'passed': True,
        'status': 'PASS',
        'path': str(p.resolve()),
        'bytes': len(raw),
        'sha256': pkg.sha256,
        'eg_module': eg_mod.name,
        'main_sha256': sha256_bytes(pkg.main),
        'eg_sha256': eg_mod.sha256,
        'identity': runtime_id,
        'public_version': pub_ver,
        'is_stock_c311': is_stock,
        'embedded_build_id': f'0x{embedded_bid:08x}',
        'computed_build_id': f'0x{computed_bid:08x}',
        'build_id_matches': build_id_valid,
        'modules': [
            {'name': m.name, 'offset': m.offset, 'size': m.size, 'sha256': m.sha256}
            for m in pkg.modules
        ],
    }


def _validate_version_tag(version: str, tag: str) -> None:
    if not VERSION_RE.match(version):
        raise ValueError(f'Invalid version {version!r}; expected NN.NN (e.g. 04.71)')
    if not TAG_RE.match(tag):
        raise ValueError(f'Invalid tag {tag!r}; expected [a-z][0-9] (e.g. p3)')


def build_packager_plan(
    *,
    profile: str = 'full',
    enable: list[str] | None = None,
    disable: list[str] | None = None,
    with_nfp: Path | None = None,
    with_nfp_bundle: Path | None = None,
    with_spaf: Path | None = None,
    nfp_groups: list[str] | None = None,
    allow_nfp_superset: bool = False,
    version: str = '04.71',
    tag: str = 'e1',
    stock: Path | None = None,
    output: Path | None = None,
    font: Path | None = None,
    skip_fontzh: bool = False,
    no_xm6: bool = False,
    main_only: bool = False,
    live_clang: str | None = None,
    movie_clang: str | None = None,
    llvm_bin: Path | None = None,
    python_bin: str | None = None,
    write_sha256: bool = True,
) -> dict[str, Any]:
    """Validate inputs, resolve build plan, inspect NFP/toolchain, and build exact command."""
    _validate_version_tag(version, tag)
    en_list = _parse_module_list(enable)
    dis_list = _parse_module_list(disable)
    nfp_enabled = bool(with_nfp or with_nfp_bundle)
    groups_requested = parse_nfp_groups(nfp_groups) if nfp_enabled else []

    nfp_is_subset = nfp_enabled and (set(groups_requested) != set(NFP_CANONICAL_GROUPS))
    nfp_selection: dict[str, Any] = {
        'enabled': nfp_enabled,
        'adapter': load_nfp_adapter_metadata(),
        'groups_requested': groups_requested,
        'groups_effective': list(NFP_CANONICAL_GROUPS) if nfp_enabled else [],
        'subset_requested': nfp_is_subset,
        'allow_nfp_superset': allow_nfp_superset,
        'about_nfp_omitted': True,
        'about_nfp_reason': ABOUT_NFP_OMISSION_REASON,
        'upstream_inspection': None,
    }
    if nfp_is_subset:
        nfp_selection['subset_note'] = (
            'compat/nfp/relocate_nfp.py currently composes the audited 4-group relocated '
            'NFP bundle (video-recording, log-colour, still-photo-tools, raw-precapture). '
            'Select all 4 groups, or pass --allow-nfp-superset to compose all 4 audited groups.'
        )

    if with_nfp is not None:
        nfp_selection['upstream_inspection'] = inspect_upstream_nfp_dir(with_nfp)

    plan = build_plan(
        profile=profile,
        enable=en_list,
        disable=dis_list,
        with_nfp=nfp_enabled,
        with_spaf=bool(with_spaf),
        no_xm6=no_xm6,
        skip_fontzh=skip_fontzh,
    )
    missing_paths = check_paths_for_plan(plan)

    stock_status: dict[str, Any]
    if stock is None:
        stock_status = {'checked': False, 'reason': 'no --stock path provided'}
    elif Path(stock).is_file():
        stock_status = {'checked': True, **check_stock(Path(stock))}
    else:
        stock_status = {
            'checked': False,
            'exists': False,
            'path': str(Path(stock)),
            'reason': f'stock file not found: {stock}',
        }

    tc = probe_toolchain(
        live_clang=live_clang,
        movie_clang=movie_clang,
        llvm_bin=llvm_bin,
        python_bin=python_bin,
    )

    pkg_fname = package_filename(version)
    out_is_bin = bool(output is not None and output.suffix.lower() == '.bin')
    output_info = {
        'raw_output': str(output) if output is not None else None,
        'mode': 'file' if out_is_bin else 'directory',
        'package_filename': output.name if out_is_bin and output is not None else pkg_fname,
        'eg_module': eg_module_name(version, tag),
        'write_sha256': write_sha256,
    }

    py_exe = tc['python']['executable']
    cmd: list[str] = [
        py_exe,
        '-B',
        str(REPO_ROOT / 'build.py'),
        '--profile', profile,
        '--version', version,
        '--tag', tag,
    ]
    for m in en_list:
        cmd.extend(['--enable', m])
    for m in dis_list:
        cmd.extend(['--disable', m])
    if with_nfp is not None:
        cmd.extend(['--with-nfp', str(Path(with_nfp).expanduser().resolve())])
    if with_nfp_bundle is not None:
        cmd.extend(['--with-nfp-bundle', str(Path(with_nfp_bundle).expanduser().resolve())])
    if with_spaf is not None:
        cmd.extend(['--with-spaf', str(Path(with_spaf).expanduser().resolve())])
    if stock is not None:
        cmd.extend(['--stock', str(Path(stock).expanduser().resolve())])
    if output is not None:
        target_dir = str(output.expanduser().resolve().parent / '.z8ext_stage') if out_is_bin else str(output.expanduser().resolve())
        cmd.extend(['--output-dir', target_dir])
    if font is not None:
        cmd.extend(['--font', str(Path(font).expanduser().resolve())])
    elif not skip_fontzh and tc.get('default_cjk_font'):
        cmd.extend(['--font', tc['default_cjk_font']])
    if skip_fontzh:
        cmd.append('--skip-fontzh')
    if no_xm6:
        cmd.append('--no-xm6')
    if main_only:
        cmd.append('--main-only')
    if live_clang:
        cmd.extend(['--live-clang', live_clang])
    elif tc['clang_21']['found'] and tc['clang_21']['path']:
        cmd.extend(['--live-clang', tc['clang_21']['path']])
    if movie_clang:
        cmd.extend(['--movie-clang', movie_clang])
    elif tc['clang_18']['found'] and tc['clang_18']['path']:
        cmd.extend(['--movie-clang', tc['clang_18']['path']])
    if llvm_bin is not None:
        cmd.extend(['--llvm-bin', str(Path(llvm_bin).expanduser().resolve())])
    elif tc['llvm_bin']['found'] and tc['llvm_bin']['dir']:
        cmd.extend(['--llvm-bin', tc['llvm_bin']['dir']])

    return {
        'schema': 'z8-extended.packager-plan/v1',
        'ok': len(missing_paths) == 0,
        'identity': f'{version}.{tag}',
        'version': version,
        'tag': tag,
        'plan': plan,
        'missing_paths': missing_paths,
        'stock_check': stock_status,
        'nfp': nfp_selection,
        'spaf': {
            'enabled': bool(with_spaf),
            'path': str(Path(with_spaf).expanduser().resolve()) if with_spaf is not None else None,
        },
        'output': output_info,
        'toolchain': tc,
        'build_command': cmd,
    }


def execute_patch(
    *,
    stock: Path,
    output: Path,
    profile: str = 'full',
    enable: list[str] | None = None,
    disable: list[str] | None = None,
    with_nfp: Path | None = None,
    with_nfp_bundle: Path | None = None,
    with_spaf: Path | None = None,
    nfp_groups: list[str] | None = None,
    allow_nfp_superset: bool = False,
    version: str = '04.71',
    tag: str = 'e1',
    font: Path | None = None,
    skip_fontzh: bool = False,
    no_xm6: bool = False,
    main_only: bool = False,
    live_clang: str | None = None,
    movie_clang: str | None = None,
    llvm_bin: Path | None = None,
    python_bin: str | None = None,
    write_sha256: bool = True,
    nfp_clean_dir: bool = False,
    log_to_stderr: bool = False,
) -> dict[str, Any]:
    """Run build.py, verify the resulting .bin, and materialize exact output + SHA-256 receipt."""
    plan_doc = build_packager_plan(
        profile=profile,
        enable=enable,
        disable=disable,
        with_nfp=with_nfp,
        with_nfp_bundle=with_nfp_bundle,
        with_spaf=with_spaf,
        nfp_groups=nfp_groups,
        allow_nfp_superset=allow_nfp_superset,
        version=version,
        tag=tag,
        stock=stock,
        output=output,
        font=font,
        skip_fontzh=skip_fontzh,
        no_xm6=no_xm6,
        main_only=main_only,
        live_clang=live_clang,
        movie_clang=movie_clang,
        llvm_bin=llvm_bin,
        python_bin=python_bin,
        write_sha256=write_sha256,
    )

    if not plan_doc['ok']:
        raise FileNotFoundError(f"Missing repository files: {plan_doc['missing_paths'][:5]}")

    if not plan_doc['stock_check'].get('checked'):
        raise FileNotFoundError(plan_doc['stock_check'].get('reason', 'Invalid stock firmware'))

    if plan_doc['nfp']['subset_requested'] and not allow_nfp_superset:
        raise ValueError(plan_doc['nfp']['subset_note'])

    tc = plan_doc['toolchain']
    if not tc['native_build_ready']:
        hint_text = ' | '.join(tc.get('hints', [])) or 'Install LLVM 21 + lld + requirements.txt'
        raise RuntimeError(f'Native AArch64 EL1 build toolchain incomplete on this host. {hint_text}')

    out_path = Path(output).expanduser().resolve()
    out_is_bin = out_path.suffix.lower() == '.bin'
    use_staging = out_is_bin or nfp_clean_dir

    if nfp_clean_dir and out_path.exists():
        raise FileExistsError(f'Output directory already exists (use a new directory): {out_path}')

    def _run_in_dir(work_dir: Path) -> dict[str, Any]:
        cmd = list(plan_doc['build_command'])
        # Replace --output-dir target with exact work_dir
        if '--output-dir' in cmd:
            idx = cmd.index('--output-dir')
            cmd[idx + 1] = str(work_dir)
        else:
            cmd.extend(['--output-dir', str(work_dir)])

        stream_dst = sys.stderr if log_to_stderr else sys.stdout
        proc = subprocess.run(
            cmd,
            cwd=str(REPO_ROOT),
            stdout=stream_dst,
            stderr=sys.stderr,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f'build.py failed with exit code {proc.returncode}')
        receipt_path = work_dir / 'manifest.json'
        if not receipt_path.is_file():
            raise RuntimeError(f'build.py did not produce manifest.json in {work_dir}')
        return json.loads(receipt_path.read_text(encoding='utf-8'))

    if use_staging:
        with tempfile.TemporaryDirectory(prefix='z8ext-pkg-') as td:
            work_dir = Path(td)
            receipt = _run_in_dir(work_dir)
            built_name = receipt.get('package_filename') or package_filename(version)
            built_bin = work_dir / built_name

            if main_only:
                if out_is_bin:
                    raise ValueError('--main-only cannot target a .bin file path')
                out_path.mkdir(parents=True, exist_ok=True)
                shutil.copy2(work_dir / 'main.main', out_path / 'main.main')
                shutil.copy2(work_dir / 'manifest.json', out_path / 'manifest.json')
                return {
                    'status': 'BUILT_MAIN_ONLY',
                    'output': str(out_path / 'main.main'),
                    'receipt': receipt,
                }

            verification = verify_package(built_bin, expected_version=version, expected_tag=tag)
            bin_sha = verification['sha256']

            if out_is_bin:
                out_path.parent.mkdir(parents=True, exist_ok=True)
                tmp_target = out_path.with_suffix(out_path.suffix + '.tmp')
                shutil.copy2(built_bin, tmp_target)
                tmp_target.replace(out_path)
                sha_file: Path | None = None
                if write_sha256:
                    sha_file = Path(str(out_path) + '.sha256')
                    sha_file.write_text(f'{bin_sha}  {out_path.name}\n', encoding='utf-8')
                return {
                    'status': 'BUILT_AND_LOCALLY_VERIFIED',
                    'output': str(out_path),
                    'sha256': bin_sha,
                    'sha256_file': str(sha_file) if sha_file else None,
                    'identity': f'{version}.{tag}',
                    'verification': verification,
                    'receipt': receipt,
                }

            # Clean 3-file NFP-compatible output directory
            out_path.mkdir(parents=True, exist_ok=False)
            final_bin = out_path / built_name
            shutil.copy2(built_bin, final_bin)
            if sha256_file(final_bin) != bin_sha:
                raise IOError('Output .bin readback SHA-256 mismatch')
            (out_path / 'SHA256SUMS.txt').write_text(f'{bin_sha}  {built_name}\n', encoding='utf-8')
            nfp_manifest = {
                'schema': 'z8-extended.nfp-compat-manifest/v1',
                'status': 'BUILT_AND_LOCALLY_VERIFIED',
                'input_sha256': plan_doc['stock_check']['input_sha256'],
                'input_filename': Path(stock).name,
                'input_bytes': PACKAGE_BYTES,
                'output_filename': built_name,
                'output_bytes': final_bin.stat().st_size,
                'output_sha256': bin_sha,
                'output_identity': f'{version}.{tag}',
                'features': plan_doc['nfp']['groups_requested'],
                'z8_extended': receipt,
                'independent_verification': verification,
            }
            (out_path / 'manifest.json').write_text(
                json.dumps(nfp_manifest, ensure_ascii=False, indent=2) + '\n',
                encoding='utf-8',
            )
            return {
                'status': 'BUILT_AND_LOCALLY_VERIFIED',
                'output': str(final_bin),
                'output_dir': str(out_path),
                'sha256': bin_sha,
                'identity': f'{version}.{tag}',
                'verification': verification,
                'receipt': receipt,
            }

    # Standard directory output preserving full build.py stages
    out_path.mkdir(parents=True, exist_ok=True)
    receipt = _run_in_dir(out_path)
    if main_only:
        return {
            'status': 'BUILT_MAIN_ONLY',
            'output': str(out_path / 'main.main'),
            'receipt': receipt,
        }
    built_name = receipt.get('package_filename') or package_filename(version)
    final_bin = out_path / built_name
    verification = verify_package(final_bin, expected_version=version, expected_tag=tag)
    return {
        'status': 'BUILT_AND_LOCALLY_VERIFIED',
        'output': str(final_bin),
        'output_dir': str(out_path),
        'sha256': verification['sha256'],
        'identity': f'{version}.{tag}',
        'verification': verification,
        'receipt': receipt,
    }


def _build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog='packager.py',
        description='NFP-compatible CLI packager, unified catalog bridge, and verifier for z8-extended',
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    # Actions
    ap.add_argument('--list', action='store_true', help='List z8-extended profiles/modules and optional upstream NFP catalog')
    ap.add_argument('--catalog-json', action='store_true', help='Emit unified machine-readable JSON catalog')
    ap.add_argument('--check-stock', type=Path, metavar='STOCK_BIN', help='Validate official Nikon Z8 C 3.11 Z_8_0311.bin')
    ap.add_argument('--check', action='store_true', help='NFP patch.py-compatible alias for --check-stock (uses positional stock.bin)')
    ap.add_argument('--verify', type=Path, metavar='PKG_BIN', help='Verify a built or stock Nikon Z8 .bin container')
    ap.add_argument('--patch', action='store_true', help='Plan (--dry-run) or build firmware via build.py')
    ap.add_argument('--probe-toolchain', action='store_true', help='Inspect local Python, Clang 21, LLVM binutils, and container fallbacks')

    # Positional arguments compatible with NFP patch.py (<stock.bin> [<output.bin_or_dir>])
    ap.add_argument('positional', nargs='*', help='Optional positional [stock.bin] [output.bin_or_dir]')

    # Input / Output
    ap.add_argument('--stock', type=Path, help='Path to official Nikon Z8 C 3.11 Z_8_0311.bin')
    ap.add_argument('--output', '--output-dir', '-o', dest='output', type=Path,
                    help='Output .bin file path OR output directory')
    ap.add_argument('--no-sha256', action='store_true', help='Do not emit <output>.sha256 sidecar when targeting a .bin file')
    ap.add_argument('--nfp-clean-dir', action='store_true',
                    help='Emit only the 3 NFP-App expected files (Z_8_NNNN.bin, manifest.json, SHA256SUMS.txt) into a new output directory')

    # Profiles & Modules
    ap.add_argument('--profile', default='full', help='z8-extended profile: full | core-no-lut | bird-only (default: full)')
    ap.add_argument('--enable', action='append', default=[], help='Enable optional module (e.g. --enable usb-diag)')
    ap.add_argument('--disable', action='append', default=[], help='Disable optional module (e.g. --disable lut-3d)')

    # Upstream NFP (non-fork external checkout)
    ap.add_argument('--with-nfp', type=Path, default=None,
                    help='Path to external unmodified upstream XinmiaoZhao/NikonFirmwarePatch checkout')
    ap.add_argument('--with-nfp-bundle', type=Path, default=None,
                    help='Path to pre-generated relocated NFP bundle directory')
    ap.add_argument('--with-spaf', type=Path, default=None,
                    help='Path to external unmodified upstream South-Bridge/z8-single-point-subject-detection checkout')
    ap.add_argument('--groups', action='append', default=[],
                    help='Comma-separated NFP feature groups (default: all 4 canonical groups)')
    ap.add_argument('--features', nargs='+', default=[],
                    help='NFP patch.py-compatible space-separated feature groups alias for --groups')
    ap.add_argument('--allow-nfp-superset', action='store_true',
                    help='Allow composing the full audited 4-group relocated NFP bundle when a subset is named')

    # Firmware identity & build options
    ap.add_argument('--version', default='04.71', help='Public firmware version NN.NN (default: 04.71)')
    ap.add_argument('--tag', default='e1', help='Internal 2-char build tag [a-z][0-9] (default: e1)')
    ap.add_argument('--font', type=Path, default=None, help='CJK TrueType font (.ttc/.ttf) for Stage 3')
    ap.add_argument('--skip-fontzh', action='store_true', help='Skip Stage 3 CJK font overlay (English UI only)')
    ap.add_argument('--no-xm6', action='store_true', help='Skip CEVA-XM6 DSP coexist overlay (pure ARM NEON)')
    ap.add_argument('--main-only', action='store_true', help='Emit raw main.main only (skip .bin packaging)')

    # Toolchain & execution controls
    ap.add_argument('--live-clang', default=None, help='Clang 21 binary path or name (auto-detected if omitted)')
    ap.add_argument('--movie-clang', default=None, help='Optional Clang 18 binary path or name')
    ap.add_argument('--llvm-bin', type=Path, default=None, help='Directory containing ld.lld / llvm-objcopy / llvm-nm')
    ap.add_argument('--dry-run', action='store_true',
                    help='Validate plan, paths, optional stock & NFP catalog, and print exact JSON build plan without compiling')
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = _build_arg_parser()
    args = ap.parse_args(argv)

    # Resolve positional [stock] [output]
    stock_path: Path | None = args.stock
    output_path: Path | None = args.output
    if len(args.positional) > 2:
        ap.error('At most two positional arguments are accepted: [stock.bin] [output.bin_or_dir]')
    if len(args.positional) >= 1 and stock_path is None:
        stock_path = Path(args.positional[0])
    if len(args.positional) == 2 and output_path is None:
        output_path = Path(args.positional[1])

    if args.probe_toolchain:
        tc = probe_toolchain(
            live_clang=args.live_clang,
            movie_clang=args.movie_clang,
            llvm_bin=args.llvm_bin,
        )
        print(json.dumps(tc, indent=2))
        return 0

    if args.catalog_json or args.list:
        cat = build_unified_catalog(with_nfp=args.with_nfp)
        if args.catalog_json:
            print(json.dumps(cat, ensure_ascii=False, indent=2))
        else:
            print(format_catalog_text(cat))
        return 0

    if args.check_stock or args.check:
        target = args.check_stock or stock_path
        if target is None:
            ap.error('--check-stock / --check requires a path to Z_8_0311.bin')
        info = check_stock(target)
        print(json.dumps(info, indent=2))
        return 0

    if args.verify is not None:
        # Only enforce --version/--tag if explicitly passed by caller
        raw_argv = argv if argv is not None else sys.argv[1:]
        exp_ver = args.version if '--version' in raw_argv else None
        exp_tag = args.tag if '--tag' in raw_argv else None
        res = verify_package(args.verify, expected_version=exp_ver, expected_tag=exp_tag)
        print(json.dumps(res, indent=2))
        return 0

    raw_groups = list(args.groups) + list(args.features)
    if args.dry_run:
        plan_doc = build_packager_plan(
            profile=args.profile,
            enable=args.enable,
            disable=args.disable,
            with_nfp=args.with_nfp,
            with_nfp_bundle=args.with_nfp_bundle,
            with_spaf=args.with_spaf,
            nfp_groups=raw_groups or None,
            allow_nfp_superset=args.allow_nfp_superset,
            version=args.version,
            tag=args.tag,
            stock=stock_path,
            output=output_path,
            font=args.font,
            skip_fontzh=args.skip_fontzh,
            no_xm6=args.no_xm6,
            main_only=args.main_only,
            live_clang=args.live_clang,
            movie_clang=args.movie_clang,
            llvm_bin=args.llvm_bin,
            write_sha256=not args.no_sha256,
        )
        plan_doc['mode'] = 'dry-run'
        print(json.dumps(plan_doc, ensure_ascii=False, indent=2))
        return 0 if plan_doc['ok'] else 1

    if args.patch or (stock_path is not None and output_path is not None):
        if stock_path is None or output_path is None:
            ap.error('Building requires both stock input and output path (or pass --dry-run to inspect the build plan)')
        result = execute_patch(
            stock=stock_path,
            output=output_path,
            profile=args.profile,
            enable=args.enable,
            disable=args.disable,
            with_nfp=args.with_nfp,
            with_nfp_bundle=args.with_nfp_bundle,
            with_spaf=args.with_spaf,
            nfp_groups=raw_groups or None,
            allow_nfp_superset=args.allow_nfp_superset,
            version=args.version,
            tag=args.tag,
            font=args.font,
            skip_fontzh=args.skip_fontzh,
            no_xm6=args.no_xm6,
            main_only=args.main_only,
            live_clang=args.live_clang,
            movie_clang=args.movie_clang,
            llvm_bin=args.llvm_bin,
            write_sha256=not args.no_sha256,
            nfp_clean_dir=args.nfp_clean_dir,
        )
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 0

    ap.print_help()
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (ValueError, OSError, RuntimeError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        raise SystemExit(1)
