# SPDX-License-Identifier: GPL-3.0-only
"""Module registry loader, dependency resolver, and ROM bank collision auditor."""
from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
REGISTRY_PATH = REPO_ROOT / 'modules/registry.json'
NFP_MANIFEST_PATH = REPO_ROOT / 'compat/nfp/manifest.json'

# Upstream NFP v0.5.2 unrelocated code/data/RAM regions that must remain free
# whenever --with-nfp is active.
NFP_V052_UNRELOCATED_BANKS: tuple[tuple[str, int, int], ...] = (
    ('nfp_prores',        0x408C0000, 0x408C6000),
    ('nfp_anamorphic_hi', 0x40974000, 0x40976000),
    ('nfp_ap_state',      0x4097F000, 0x40980000),
    ('nfp_pixelshift',    0x40990000, 0x409B0000),
    ('nfp_quality_png',   0x40A20000, 0x40A24000),
    ('nfp_video_menu',    0x40A30000, 0x40A32000),
    ('nfp_log_workspace', 0x40B0E000, 0x40B10000),
    ('nfp_log_icons',     0x40B20000, 0x40B45000),
)


@dataclass(frozen=True)
class BankSpan:
    owner: str
    name: str
    lo: int
    hi: int

    @property
    def size(self) -> int:
        return self.hi - self.lo


def load_registry(path: Path = REGISTRY_PATH) -> dict:
    data = json.loads(path.read_text(encoding='utf-8'))
    if data.get('schema') != 'z8-extended.modules/v1':
        raise ValueError(f'Unsupported module registry schema: {data.get("schema")}')
    return data


def load_nfp_manifest(path: Path = NFP_MANIFEST_PATH) -> dict:
    data = json.loads(path.read_text(encoding='utf-8'))
    if data.get('schema') != 'z8-extended.compat.nfp/v1':
        raise ValueError(f'Unsupported NFP compat manifest schema: {data.get("schema")}')
    return data


def resolve_selection(
    registry: dict,
    *,
    profile: str = 'full',
    enable: list[str] | None = None,
    disable: list[str] | None = None,
) -> list[str]:
    """Resolve enabled module IDs from profile + explicit enable/disable overrides."""
    profiles = registry['profiles']
    if profile not in profiles:
        raise ValueError(f'Unknown profile {profile!r}; available: {sorted(profiles)}')

    all_modules = registry['modules']
    selected = set(profiles[profile]['modules'])

    for mod in enable or []:
        if mod not in all_modules:
            raise ValueError(f'Unknown module to enable: {mod!r}')
        selected.add(mod)

    for mod in disable or []:
        if mod not in all_modules:
            raise ValueError(f'Unknown module to disable: {mod!r}')
        if not all_modules[mod].get('optional', False):
            raise ValueError(f'Module {mod!r} is required by the current EL1 runtime and cannot be disabled')
        selected.discard(mod)

    # Enforce dependency closure
    changed = True
    while changed:
        changed = False
        for mod in list(selected):
            for dep in all_modules[mod].get('depends', []):
                if dep == 'core':
                    continue
                if dep not in selected:
                    raise ValueError(f'Enabled module {mod!r} requires disabled module {dep!r}')

    # Preserve registry declaration order for determinism
    return [m for m in all_modules if m in selected]


def collect_banks(registry: dict, enabled_modules: list[str], *, include_nfp: bool = False,
                  include_spaf: bool = False) -> list[BankSpan]:
    """Collect all ROM bank spans for core + enabled modules (+ optional NFP compat)."""
    spans: list[BankSpan] = []
    for b in registry['core']['banks']:
        spans.append(BankSpan('core', b['name'], int(b['lo'], 16), int(b['hi'], 16)))

    # When composing with NFP v0.5.2 without lut-3d, bird-af folds into the freed
    # core lut_menu / lut_core banks rather than claiming its 4 standalone banks
    # (which are occupied by NFP v0.5.2 prores / anamorphic / quality / video_menu).
    fold_bird_into_lut = include_nfp and ('bird-af' in enabled_modules) and ('lut-3d' not in enabled_modules)

    for mod_id in enabled_modules:
        if mod_id == 'bird-af' and fold_bird_into_lut:
            continue
        mod = registry['modules'][mod_id]
        for b in mod.get('banks', []):
            spans.append(BankSpan(f'module:{mod_id}', b['name'], int(b['lo'], 16), int(b['hi'], 16)))

    if include_nfp:
        nfp = registry['compat_adapters']['nfp']
        for b in nfp.get('relocated_banks', []):
            spans.append(BankSpan('compat:nfp', b['name'], int(b['lo'], 16), int(b['hi'], 16)))
    if include_spaf:
        spaf = registry['compat_adapters']['spaf']
        for b in spaf.get('relocated_banks', []):
            spans.append(BankSpan('compat:spaf', b['name'], int(b['lo'], 16), int(b['hi'], 16)))

    return sorted(spans, key=lambda s: (s.lo, s.hi))


def audit_bank_overlaps(spans: list[BankSpan]) -> list[tuple[BankSpan, BankSpan]]:
    """Return list of any overlapping (span_a, span_b) pairs."""
    overlaps: list[tuple[BankSpan, BankSpan]] = []
    ordered = sorted(spans, key=lambda s: (s.lo, s.hi))
    for i, a in enumerate(ordered):
        if a.lo >= a.hi:
            raise ValueError(f'Invalid bank range for {a.owner}/{a.name}: {a.lo:#x}..{a.hi:#x}')
        for b in ordered[i + 1:]:
            if b.lo < a.hi:
                overlaps.append((a, b))
            else:
                break
    return overlaps


def build_plan(
    *,
    profile: str = 'full',
    enable: list[str] | None = None,
    disable: list[str] | None = None,
    with_nfp: bool = False,
    with_spaf: bool = False,
    no_xm6: bool = False,
    skip_fontzh: bool = False,
) -> dict:
    """Produce a deterministic, overlap-checked build plan dictionary."""
    registry = load_registry()
    enabled = resolve_selection(registry, profile=profile, enable=enable, disable=disable)
    disabled = [m for m in registry['modules'] if m not in enabled]
    lut_3d_enabled = 'lut-3d' in enabled
    bird_af_enabled = 'bird-af' in enabled
    if with_nfp and bird_af_enabled and lut_3d_enabled:
        raise ValueError(
            'Compat NFP v0.5.2 occupies bird-af standalone banks '
            '(0x408C0000, 0x40974000, 0x40A20000, 0x40A30000). '
            'When using --with-nfp, either pass --disable bird-af (keeps 3D LUT + NFP) '
            'or pass --disable lut-3d / --profile core-no-lut / --profile bird-only '
            '(folds bird-af into the freed LUT banks alongside full NFP v0.5.2).'
        )
    bird_af_in_lut_banks = with_nfp and bird_af_enabled and not lut_3d_enabled
    spans = collect_banks(registry, enabled, include_nfp=with_nfp, include_spaf=with_spaf)
    overlaps = audit_bank_overlaps(spans)
    if overlaps:
        a, b = overlaps[0]
        raise ValueError(
            f'ROM bank collision between {a.owner}/{a.name} ({a.lo:#x}..{a.hi:#x}) '
            f'and {b.owner}/{b.name} ({b.lo:#x}..{b.hi:#x})'
        )
    if with_nfp:
        for s in spans:
            for gname, glo, ghi in NFP_V052_UNRELOCATED_BANKS:
                if s.lo < ghi and glo < s.hi:
                    raise ValueError(
                        f'ROM bank collision between {s.owner}/{s.name} ({s.lo:#x}..{s.hi:#x}) '
                        f'and upstream NFP v0.5.2 {gname} ({glo:#x}..{ghi:#x})'
                    )
    return {
        'schema': 'z8-extended.build-plan/v1',
        'profile': profile,
        'enabled_modules': enabled,
        'disabled_modules': disabled,
        'lut_3d_enabled': lut_3d_enabled,
        'usb_diag_enabled': 'usb-diag' in enabled,
        'bird_af_enabled': bird_af_enabled,
        'bird_af_in_lut_banks': bird_af_in_lut_banks,
        'compat_nfp_enabled': with_nfp,
        'compat_spaf_enabled': with_spaf,
        'xm6_dsp_enabled': not no_xm6,
        'font_cjk_enabled': not skip_fontzh,
        'total_bank_bytes': sum(s.size for s in spans),
        'banks': [
            {
                'owner': s.owner,
                'name': s.name,
                'lo': f'0x{s.lo:08X}',
                'hi': f'0x{s.hi:08X}',
                'bytes': s.size,
            }
            for s in spans
        ],
    }
