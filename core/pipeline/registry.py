# SPDX-License-Identifier: GPL-3.0-only
"""Module registry loader, dependency resolver, and ROM bank collision auditor."""
from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
REGISTRY_PATH = REPO_ROOT / 'modules/registry.json'
NFP_MANIFEST_PATH = REPO_ROOT / 'compat/nfp/manifest.json'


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

    for mod_id in enabled_modules:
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
    spans = collect_banks(registry, enabled, include_nfp=with_nfp, include_spaf=with_spaf)
    overlaps = audit_bank_overlaps(spans)
    if overlaps:
        a, b = overlaps[0]
        raise ValueError(
            f'ROM bank collision between {a.owner}/{a.name} ({a.lo:#x}..{a.hi:#x}) '
            f'and {b.owner}/{b.name} ({b.lo:#x}..{b.hi:#x})'
        )
    return {
        'schema': 'z8-extended.build-plan/v1',
        'profile': profile,
        'enabled_modules': enabled,
        'disabled_modules': disabled,
        'lut_3d_enabled': 'lut-3d' in enabled,
        'usb_diag_enabled': 'usb-diag' in enabled,
        'bird_af_enabled': 'bird-af' in enabled,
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
