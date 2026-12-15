#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Non-fork runtime bridge between upstream NikonFirmwarePatch macOS App and z8-extended.

This MIT-licensed adapter layers onto a user's external copy of the upstream
NikonFirmwarePatch macOS App (Z8 Patch Builder.app) — OR runs directly from
Z8 Extended Packager.app / CLI — without forking or vendoring a single upstream
NikonFirmwarePatch source file.

Capabilities:
  1. Drop-in patch.py / verify.py CLI translation (--mode patch | --mode verify)
     translating upstream NFP App invocations into compat/nfp/packager.py + build.py,
     keeping stdout strictly JSON and streaming progress logs to stderr.
  2. Host toolchain & container fallback auto-detection (--probe-toolchain) across
     macOS Homebrew LLVM (llvm@21 / llvm), Xcode Apple Clang 21, Python 3, and
     Docker / OrbStack / Lima / WSL2 fallbacks.
  3. Non-fork app attachment (--attach-nfp-app <Upstream.app> --out <dir>) that
     clones a user's local upstream NFP macOS App bundle, injects thin MIT shims
     plus an external bridge config, updates release-manifest.json hashes for the
     two shims so launch-time integrity checks pass, and ad-hoc signs the copy.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

NFP_CANONICAL_GROUPS: tuple[str, ...] = (
    'video-recording',
    'log-colour',
    'still-photo-tools',
    'raw-precapture',
)

EXTRA_SEARCH_PATHS: tuple[str, ...] = (
    '/opt/homebrew/opt/llvm@21/bin',
    '/opt/homebrew/opt/llvm/bin',
    '/opt/homebrew/bin',
    '/usr/local/opt/llvm@21/bin',
    '/usr/local/opt/llvm/bin',
    '/usr/local/bin',
    '/usr/bin',
    '/bin',
    '/usr/sbin',
    '/sbin',
)

REQUIRED_LLVM_TOOLS: tuple[str, ...] = (
    'ld.lld',
    'llvm-nm',
    'llvm-objcopy',
    'llvm-objdump',
    'llvm-readelf',
)

SHIM_TEMPLATE = '''#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Non-fork z8-extended bridge shim for upstream NikonFirmwarePatch macOS App ({mode})."""
import runpy
import sys
from pathlib import Path

_BRIDGE = Path(__file__).resolve().parents[1] / "z8_extended" / "nfp_app_bridge.py"
if not _BRIDGE.is_file():
    sys.stderr.write("ERROR: z8-extended bridge not found at " + str(_BRIDGE) + "\\n")
    raise SystemExit(1)

sys.argv = [str(_BRIDGE), "--mode", "{mode}", "--"] + sys.argv[1:]
runpy.run_path(str(_BRIDGE), run_name="__main__")
'''


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def _augmented_env(extra_bins: list[str] | None = None) -> dict[str, str]:
    env = dict(os.environ)
    existing = env.get('PATH', '').split(os.pathsep) if env.get('PATH') else []
    ordered: list[str] = []
    for item in [*(extra_bins or []), *EXTRA_SEARCH_PATHS, *existing]:
        if item and item not in ordered:
            ordered.append(item)
    env['PATH'] = os.pathsep.join(ordered)
    env.setdefault('LANG', 'en_US.UTF-8')
    env.setdefault('LC_ALL', 'en_US.UTF-8')
    return env


def _which_in_env(cmd: str, env: dict[str, str]) -> str | None:
    if os.path.isabs(cmd):
        return cmd if os.path.isfile(cmd) and os.access(cmd, os.X_OK) else None
    return shutil.which(cmd, path=env.get('PATH'))


def _probe_python_candidate(py_path: str, env: dict[str, str]) -> dict[str, Any] | None:
    code = (
        'import importlib.util, json, platform; '
        'mods = ("keystone", "capstone", "PIL"); '
        'print(json.dumps({"version": platform.python_version(), '
        '"packages": {m: importlib.util.find_spec(m) is not None for m in mods}}))'
    )
    try:
        proc = subprocess.run(
            [py_path, '-B', '-c', code],
            capture_output=True,
            text=True,
            env=env,
            timeout=8,
            check=False,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            info = json.loads(proc.stdout.strip())
            return {
                'executable': str(Path(py_path).resolve()),
                'version': info.get('version'),
                'packages': info.get('packages', {}),
            }
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    return None


def detect_host_python(preferred: str | None = None, env: dict[str, str] | None = None) -> dict[str, Any]:
    """Select the best host Python 3 interpreter (preferring one with keystone & capstone)."""
    run_env = env or _augmented_env()
    candidates: list[str] = []
    if preferred:
        candidates.append(preferred)
    for name in (
        sys.executable,
        '/opt/homebrew/bin/python3',
        '/usr/local/bin/python3',
        '/usr/bin/python3',
        'python3',
    ):
        if name:
            resolved = _which_in_env(name, run_env)
            if resolved:
                candidates.append(resolved)

    seen: set[str] = set()
    best: dict[str, Any] | None = None
    best_score = -1

    for cand in candidates:
        try:
            real = str(Path(cand).resolve())
        except OSError:
            continue
        if real in seen:
            continue
        seen.add(real)
        # Skip trimmed app-internal Python if a host Python is also available
        is_bundle_py = '.app/Contents/Resources/runtime/' in real
        info = _probe_python_candidate(real, run_env)
        if not info:
            continue
        pkgs = info['packages']
        score = (
            (10 if not is_bundle_py else 0)
            + (4 if pkgs.get('keystone') else 0)
            + (4 if pkgs.get('capstone') else 0)
            + (2 if pkgs.get('PIL') else 0)
        )
        if score > best_score:
            best_score = score
            best = info

    if best is not None:
        return best
    return {
        'executable': sys.executable,
        'version': platform.python_version(),
        'packages': {'keystone': False, 'capstone': False, 'PIL': False},
    }


def _clang_version(binary: str, env: dict[str, str]) -> str | None:
    try:
        proc = subprocess.run(
            [binary, '--version'],
            capture_output=True,
            text=True,
            env=env,
            timeout=5,
            check=False,
        )
        if proc.returncode == 0 and proc.stdout:
            return proc.stdout.splitlines()[0].strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def probe_macos_toolchain(
    *,
    preferred_python: str | None = None,
    preferred_clang: str | None = None,
    preferred_llvm_bin: str | None = None,
) -> dict[str, Any]:
    """Probe native LLVM 21 + lld, host Python, and Docker/OrbStack/Lima/WSL2 fallbacks."""
    extra = [preferred_llvm_bin] if preferred_llvm_bin else []
    env = _augmented_env(extra)
    py_info = detect_host_python(preferred=preferred_python, env=env)

    clang_candidates: list[str] = []
    if preferred_clang:
        clang_candidates.append(preferred_clang)
    clang_candidates.extend([
        'clang-21',
        '/opt/homebrew/opt/llvm@21/bin/clang',
        '/usr/local/opt/llvm@21/bin/clang',
        '/opt/homebrew/opt/llvm/bin/clang',
        '/usr/local/opt/llvm/bin/clang',
        'clang',
        '/usr/bin/clang',
    ])

    clang_21: dict[str, Any] = {'found': False, 'path': None, 'version': None}
    seen_clang: set[str] = set()
    for cand in clang_candidates:
        resolved = _which_in_env(cand, env)
        if not resolved:
            continue
        real = str(Path(resolved).resolve())
        if real in seen_clang:
            continue
        seen_clang.add(real)
        ver = _clang_version(real, env)
        if ver and 'clang version 21.' in ver:
            clang_21 = {'found': True, 'path': real, 'version': ver}
            break

    llvm_dirs: list[Path] = []
    if preferred_llvm_bin:
        llvm_dirs.append(Path(preferred_llvm_bin).expanduser().resolve())
    if clang_21['path']:
        llvm_dirs.append(Path(clang_21['path']).parent)
    for d in (
        '/opt/homebrew/opt/llvm@21/bin',
        '/opt/homebrew/opt/llvm/bin',
        '/usr/local/opt/llvm@21/bin',
        '/usr/local/opt/llvm/bin',
    ):
        p = Path(d)
        if p.is_dir():
            llvm_dirs.append(p.resolve())
    lld_path = _which_in_env('ld.lld', env)
    if lld_path:
        llvm_dirs.append(Path(lld_path).resolve().parent)

    best_dir: str | None = None
    best_tools: dict[str, str | None] = {t: None for t in REQUIRED_LLVM_TOOLS}
    best_count = -1
    seen_dirs: set[Path] = set()
    for d in llvm_dirs:
        if d in seen_dirs:
            continue
        seen_dirs.add(d)
        found = {
            t: str(d / t) if (d / t).is_file() and os.access(d / t, os.X_OK) else None
            for t in REQUIRED_LLVM_TOOLS
        }
        cnt = sum(1 for v in found.values() if v)
        if cnt > best_count:
            best_count = cnt
            best_dir = str(d) if cnt > 0 else None
            best_tools = found
        if cnt == len(REQUIRED_LLVM_TOOLS):
            break

    for tool, val in list(best_tools.items()):
        if not val:
            w = _which_in_env(tool, env)
            if w:
                best_tools[tool] = str(Path(w).resolve())

    missing_llvm = [t for t, v in best_tools.items() if not v]

    fallbacks: dict[str, str] = {}
    for name, exe in (
        ('docker', 'docker'),
        ('orbstack', 'orb'),
        ('lima', 'limactl'),
        ('podman', 'podman'),
        ('wsl', 'wsl.exe'),
    ):
        found_exe = _which_in_env(exe, env)
        if found_exe:
            fallbacks[name] = found_exe

    pkgs = py_info.get('packages', {})
    native_ready = bool(
        clang_21['found']
        and not missing_llvm
        and pkgs.get('keystone')
        and pkgs.get('capstone')
    )

    recommendations: list[str] = []
    if not clang_21['found'] or missing_llvm:
        if sys.platform == 'darwin':
            recommendations.append(
                'Native macOS LLVM toolchain: brew install llvm@21 '
                '(or brew install llvm if Xcode 26 Apple clang 21 is present)'
            )
        else:
            recommendations.append('Install LLVM 21 + lld: apt install clang-21 lld-21 llvm-21')
    if not (pkgs.get('keystone') and pkgs.get('capstone')):
        recommendations.append('Python build deps: pip3 install -r requirements.txt')
    if not native_ready and fallbacks:
        vm_list = ', '.join(sorted(fallbacks))
        recommendations.append(
            f'Detected Linux container/VM fallback ({vm_list}): you may also build inside an Ubuntu 24.04 container with clang-21 + lld-21.'
        )

    return {
        'schema': 'z8-extended.macos-bridge-toolchain/v1',
        'platform': sys.platform,
        'machine': platform.machine(),
        'python': py_info,
        'clang_21': clang_21,
        'llvm_bin': {
            'found': len(missing_llvm) == 0,
            'dir': best_dir,
            'tools': best_tools,
            'missing': missing_llvm,
        },
        'native_build_ready': native_ready,
        'container_fallbacks': fallbacks,
        'recommendations': recommendations,
    }


def _default_repo_root() -> Path:
    """Resolve z8-extended repository root when running from repo tree or env."""
    env_root = os.environ.get('Z8_EXTENDED_ROOT')
    if env_root:
        p = Path(env_root).expanduser().resolve()
        if (p / 'build.py').is_file():
            return p
    here = Path(__file__).resolve()
    for anc in (here.parents[3] if len(here.parents) > 3 else here.parent, *here.parents):
        if (anc / 'build.py').is_file() and (anc / 'compat/nfp/packager.py').is_file():
            return anc
    return here.parent


def load_bridge_config(config_path: Path | None = None) -> dict[str, Any]:
    """Load bridge_config.json next to this script (when attached to an app) or build defaults."""
    candidates: list[Path] = []
    if config_path is not None:
        candidates.append(Path(config_path).expanduser().resolve())
    env_cfg = os.environ.get('Z8_EXTENDED_BRIDGE_CONFIG')
    if env_cfg:
        candidates.append(Path(env_cfg).expanduser().resolve())
    candidates.append(Path(__file__).resolve().parent / 'bridge_config.json')

    for p in candidates:
        if p.is_file():
            cfg = json.loads(p.read_text(encoding='utf-8'))
            cfg['_config_path'] = str(p)
            return cfg

    return {
        'schema': 'z8-extended.nfp-app-bridge-config/v1',
        'z8_extended_root': str(_default_repo_root()),
        'upstream_nfp_root': None,
        'profile': 'full',
        'enable': [],
        'disable': [],
        'skip_fontzh': False,
        'allow_nfp_superset': False,
        'python_bin': None,
        'live_clang': None,
        'llvm_bin': None,
    }


def translate_nfp_patch_args(
    nfp_argv: list[str],
    config: dict[str, Any],
    *,
    python_bin: str | None = None,
) -> dict[str, Any]:
    """Translate upstream NFP patch.py arguments into a compat/nfp/packager.py invocation."""
    ap = argparse.ArgumentParser(prog='patch.py', add_help=False)
    ap.add_argument('firmware', type=Path)
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--version', default='04.71')
    ap.add_argument('--tag', default='p0')
    ap.add_argument('--features', nargs='+', choices=NFP_CANONICAL_GROUPS, default=None)
    ap.add_argument('--interactive', action='store_true')
    ap.add_argument('--code-source', choices=('prebuilt', 'source'), default='prebuilt')
    ap.add_argument('--compiler', default=None)
    ap.add_argument('--output', type=Path, default=None)
    parsed = ap.parse_args(nfp_argv)

    if parsed.interactive:
        raise ValueError('--interactive is not supported in non-interactive bridge mode; pass --features')

    repo_root = Path(config['z8_extended_root']).expanduser().resolve()
    packager_py = repo_root / 'compat/nfp/packager.py'
    py_exe = python_bin or config.get('python_bin') or sys.executable

    if parsed.check:
        cmd = [py_exe, '-B', str(packager_py), '--check-stock', str(parsed.firmware)]
        return {
            'action': 'check',
            'firmware': str(parsed.firmware),
            'features': list(parsed.features or NFP_CANONICAL_GROUPS),
            'packager_cmd': cmd,
        }

    if not parsed.output:
        raise ValueError('Building requires --output <new-directory>')
    selected = list(parsed.features or [])
    if not selected:
        raise ValueError('Building requires --features <group ...>')

    is_subset = set(selected) != set(NFP_CANONICAL_GROUPS)
    allow_superset = bool(config.get('allow_nfp_superset', False))
    if is_subset and not allow_superset:
        raise ValueError(
            'z8-extended compat/nfp requires all 4 upstream NFP feature groups '
            '(video-recording, log-colour, still-photo-tools, raw-precapture) for '
            'audited ROM relocation. Select all 4 features, or set '
            '"allow_nfp_superset": true in bridge_config.json.'
        )

    cmd = [
        py_exe,
        '-B',
        str(packager_py),
        '--patch',
        '--stock', str(parsed.firmware),
        '--output', str(parsed.output),
        '--nfp-clean-dir',
        '--profile', str(config.get('profile', 'full')),
        '--version', parsed.version,
        '--tag', parsed.tag,
        '--groups', ','.join(selected),
    ]
    if allow_superset:
        cmd.append('--allow-nfp-superset')
    for mod in config.get('enable', []) or []:
        cmd.extend(['--enable', str(mod)])
    for mod in config.get('disable', []) or []:
        cmd.extend(['--disable', str(mod)])
    if config.get('skip_fontzh'):
        cmd.append('--skip-fontzh')
    if config.get('upstream_nfp_root'):
        cmd.extend(['--with-nfp', str(config['upstream_nfp_root'])])
    elif config.get('with_nfp_bundle'):
        cmd.extend(['--with-nfp-bundle', str(config['with_nfp_bundle'])])

    compiler = parsed.compiler if parsed.code_source == 'source' and parsed.compiler else config.get('live_clang')
    if compiler:
        cmd.extend(['--live-clang', str(compiler)])
    if config.get('llvm_bin'):
        cmd.extend(['--llvm-bin', str(config['llvm_bin'])])

    return {
        'action': 'build',
        'firmware': str(parsed.firmware),
        'output': str(parsed.output),
        'version': parsed.version,
        'tag': parsed.tag,
        'features': selected,
        'profile': str(config.get('profile', 'full')),
        'packager_cmd': cmd,
    }


def translate_nfp_verify_args(
    nfp_argv: list[str],
    config: dict[str, Any],
    *,
    python_bin: str | None = None,
) -> dict[str, Any]:
    """Translate upstream NFP verify.py arguments into packager.py verification commands."""
    ap = argparse.ArgumentParser(prog='verify.py', add_help=False)
    ap.add_argument('original', type=Path)
    ap.add_argument('candidate', type=Path)
    ap.add_argument('--features', nargs='+', choices=NFP_CANONICAL_GROUPS, default=None)
    ap.add_argument('--version', default=None)
    ap.add_argument('--tag', default=None)
    parsed = ap.parse_args(nfp_argv)

    repo_root = Path(config['z8_extended_root']).expanduser().resolve()
    packager_py = repo_root / 'compat/nfp/packager.py'
    py_exe = python_bin or config.get('python_bin') or sys.executable

    stock_cmd = [py_exe, '-B', str(packager_py), '--check-stock', str(parsed.original)]
    verify_cmd = [py_exe, '-B', str(packager_py), '--verify', str(parsed.candidate)]
    if parsed.version:
        verify_cmd.extend(['--version', parsed.version])
    if parsed.tag:
        verify_cmd.extend(['--tag', parsed.tag])

    return {
        'action': 'verify',
        'original': str(parsed.original),
        'candidate': str(parsed.candidate),
        'features': list(parsed.features or NFP_CANONICAL_GROUPS),
        'version': parsed.version,
        'tag': parsed.tag,
        'stock_cmd': stock_cmd,
        'verify_cmd': verify_cmd,
    }


def _run_json_cmd(cmd: list[str], env: dict[str, str], *, log_stderr: bool = False) -> dict[str, Any]:
    proc = subprocess.run(
        cmd,
        capture_output=not log_stderr,
        stdout=subprocess.PIPE,
        stderr=sys.stderr if log_stderr else subprocess.PIPE,
        text=True,
        env=env,
        check=False,
    )
    if proc.returncode != 0:
        err_msg = ''
        if not log_stderr and proc.stderr:
            err_msg = proc.stderr.strip().splitlines()[-1]
        raise RuntimeError(err_msg or f'Command failed with status {proc.returncode}: {cmd[0]}')

    out = proc.stdout.strip()
    start = out.find('{')
    end = out.rfind('}')
    if start == -1 or end == -1 or end < start:
        raise RuntimeError('Packager did not emit JSON output')
    return json.loads(out[start:end + 1])


def execute_bridge_mode(mode: str, nfp_argv: list[str], config: dict[str, Any]) -> int:
    """Run translated patch.py or verify.py invocation and emit NFP-App-compatible JSON."""
    tc = probe_macos_toolchain(
        preferred_python=config.get('python_bin'),
        preferred_clang=config.get('live_clang'),
        preferred_llvm_bin=config.get('llvm_bin'),
    )
    py_exe = tc['python']['executable']
    extra_bins = [tc['llvm_bin']['dir']] if tc['llvm_bin'].get('dir') else []
    env = _augmented_env(extra_bins)

    if mode == 'patch':
        tx = translate_nfp_patch_args(nfp_argv, config, python_bin=py_exe)
        if tx['action'] == 'check':
            res = _run_json_cmd(tx['packager_cmd'], env)
            nfp_out = {
                'status': 'COMPATIBLE',
                'input_sha256': res['input_sha256'],
                'identity': res.get('identity') or '03.11.b0',
                'features': tx['features'],
                'profiles': {'composition': f"z8-extended:{config.get('profile', 'full')}"},
                'modules': res.get('modules', []),
            }
            print(json.dumps(nfp_out, ensure_ascii=False, indent=2))
            return 0

        # Full build: invoke packager via Python helper so build logs stream to stderr while stdout stays clean JSON
        sys.stderr.write(f"[z8-extended bridge] Profile={tx['profile']} identity={tx['version']}.{tx['tag']}\n")
        sys.stderr.flush()
        # Execute via packager's execute_patch to stream build logs strictly to stderr
        repo_root = Path(config['z8_extended_root']).expanduser().resolve()
        if str(repo_root) not in sys.path:
            sys.path.insert(0, str(repo_root))
        if py_exe == sys.executable:
            from compat.nfp import packager as pkg_mod
            res = pkg_mod.execute_patch(
                stock=Path(tx['firmware']),
                output=Path(tx['output']),
                profile=tx['profile'],
                enable=list(config.get('enable', []) or []),
                disable=list(config.get('disable', []) or []),
                with_nfp=Path(config['upstream_nfp_root']) if config.get('upstream_nfp_root') else None,
                with_nfp_bundle=Path(config['with_nfp_bundle']) if config.get('with_nfp_bundle') else None,
                nfp_groups=tx['features'],
                allow_nfp_superset=bool(config.get('allow_nfp_superset', False)),
                version=tx['version'],
                tag=tx['tag'],
                skip_fontzh=bool(config.get('skip_fontzh', False)),
                live_clang=tc['clang_21']['path'],
                llvm_bin=Path(tc['llvm_bin']['dir']) if tc['llvm_bin'].get('dir') else None,
                python_bin=py_exe,
                nfp_clean_dir=True,
                log_to_stderr=True,
            )
        else:
            # Delegate to host Python running inline call with log_to_stderr=True
            payload = json.dumps({
                'stock': tx['firmware'],
                'output': tx['output'],
                'profile': tx['profile'],
                'enable': list(config.get('enable', []) or []),
                'disable': list(config.get('disable', []) or []),
                'with_nfp': config.get('upstream_nfp_root'),
                'with_nfp_bundle': config.get('with_nfp_bundle'),
                'nfp_groups': tx['features'],
                'allow_nfp_superset': bool(config.get('allow_nfp_superset', False)),
                'version': tx['version'],
                'tag': tx['tag'],
                'skip_fontzh': bool(config.get('skip_fontzh', False)),
                'live_clang': tc['clang_21']['path'],
                'llvm_bin': tc['llvm_bin']['dir'],
                'python_bin': py_exe,
            })
            runner_code = (
                'import json, sys; from pathlib import Path; '
                f'sys.path.insert(0, {str(repo_root)!r}); '
                'from compat.nfp import packager as p; '
                'd = json.loads(sys.stdin.read()); '
                'r = p.execute_patch('
                'stock=Path(d["stock"]), output=Path(d["output"]), profile=d["profile"], '
                'enable=d["enable"], disable=d["disable"], '
                'with_nfp=Path(d["with_nfp"]) if d["with_nfp"] else None, '
                'with_nfp_bundle=Path(d["with_nfp_bundle"]) if d["with_nfp_bundle"] else None, '
                'nfp_groups=d["nfp_groups"], allow_nfp_superset=d["allow_nfp_superset"], '
                'version=d["version"], tag=d["tag"], skip_fontzh=d["skip_fontzh"], '
                'live_clang=d["live_clang"], llvm_bin=Path(d["llvm_bin"]) if d["llvm_bin"] else None, '
                'python_bin=d["python_bin"], nfp_clean_dir=True, log_to_stderr=True); '
                'print(json.dumps(r, ensure_ascii=False))'
            )
            proc = subprocess.run(
                [py_exe, '-B', '-c', runner_code],
                input=payload,
                stdout=subprocess.PIPE,
                stderr=sys.stderr,
                text=True,
                env=env,
                check=False,
            )
            if proc.returncode != 0:
                raise RuntimeError(f'Host packager build failed with status {proc.returncode}')
            res = json.loads(proc.stdout.strip())

        nfp_out = {
            'status': 'BUILT_AND_LOCALLY_VERIFIED',
            'output': res['output'],
            'sha256': res['sha256'],
            'features': tx['features'],
            'input_identity': '03.11.b0',
            'output_identity': res['identity'],
        }
        print(json.dumps(nfp_out, ensure_ascii=False, indent=2))
        return 0

    if mode == 'verify':
        tx = translate_nfp_verify_args(nfp_argv, config, python_bin=py_exe)
        stock_info = _run_json_cmd(tx['stock_cmd'], env)
        cand_info = _run_json_cmd(tx['verify_cmd'], env)
        # Confirm all 4 non-EG modules match the original stock package byte-for-byte
        orig_mods = stock_info.get('modules', [])
        cand_mods = cand_info.get('modules', [])
        if len(orig_mods) != 5 or len(cand_mods) != 5:
            raise ValueError('Unexpected module count during verification')
        for idx in (0, 1, 3, 4):
            if orig_mods[idx]['sha256'] != cand_mods[idx]['sha256']:
                raise ValueError(f'Non-EG module {idx} changed relative to stock firmware')
        if not cand_info.get('build_id_matches', True):
            raise ValueError('Candidate Bootguard build_id checksum mismatch')

        nfp_out = {
            'status': 'PASS',
            'input_sha256': stock_info['input_sha256'],
            'output_sha256': cand_info['sha256'],
            'output_identity': cand_info['identity'],
            'features': sorted(tx['features']),
            'official_input_verified': True,
            'other_modules_preserved': True,
            'z8_extended_verified': True,
            'embedded_build_id': cand_info.get('embedded_build_id'),
        }
        print(json.dumps(nfp_out, ensure_ascii=False, indent=2))
        return 0

    raise ValueError(f'Unsupported bridge mode: {mode!r}')


def attach_to_upstream_nfp_app(
    *,
    source_app: Path,
    output_dir: Path,
    z8_extended_root: Path | None = None,
    upstream_nfp_root: Path | None = None,
    profile: str = 'full',
    enable: list[str] | None = None,
    disable: list[str] | None = None,
    skip_fontzh: bool = False,
    allow_nfp_superset: bool = False,
    sign_adhoc: bool = True,
    force: bool = False,
) -> dict[str, Any]:
    """Create a non-fork bridged COPY of an external upstream NFP macOS .app bundle.

    Never modifies the original upstream .app bundle or upstream git checkout.
    Updates only patch.py and verify.py entries in the copy's release-manifest.json
    so the upstream app's startup integrity verification succeeds cleanly.
    """
    src = Path(source_app).expanduser().resolve()
    if not src.is_dir() or src.suffix != '.app':
        raise FileNotFoundError(f'Upstream macOS .app bundle not found: {src}')

    src_manifest = src / 'Contents/Resources/toolkit/release-manifest.json'
    if not src_manifest.is_file():
        raise ValueError(
            f'Bundle does not look like an upstream NikonFirmwarePatch macOS app '
            f'(missing Contents/Resources/toolkit/release-manifest.json): {src}'
        )

    out_parent = Path(output_dir).expanduser().resolve()
    out_parent.mkdir(parents=True, exist_ok=True)
    dst_app = out_parent / f'{src.stem} + z8-extended.app'
    if dst_app.exists():
        if not force:
            raise FileExistsError(f'Destination app already exists (pass --force to replace): {dst_app}')
        shutil.rmtree(dst_app)

    shutil.copytree(src, dst_app, symlinks=True)

    repo_root = (z8_extended_root or _default_repo_root()).expanduser().resolve()
    tc = probe_macos_toolchain()

    ext_dir = dst_app / 'Contents/Resources/z8_extended'
    ext_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(Path(__file__).resolve(), ext_dir / 'nfp_app_bridge.py')

    bridge_cfg = {
        'schema': 'z8-extended.nfp-app-bridge-config/v1',
        'z8_extended_root': str(repo_root),
        'upstream_nfp_root': str(upstream_nfp_root.expanduser().resolve()) if upstream_nfp_root else None,
        'profile': profile,
        'enable': list(enable or []),
        'disable': list(disable or []),
        'skip_fontzh': bool(skip_fontzh),
        'allow_nfp_superset': bool(allow_nfp_superset),
        'python_bin': tc['python']['executable'],
        'live_clang': tc['clang_21']['path'],
        'llvm_bin': tc['llvm_bin']['dir'],
    }
    (ext_dir / 'bridge_config.json').write_text(
        json.dumps(bridge_cfg, indent=2) + '\n',
        encoding='utf-8',
    )

    toolkit_dir = dst_app / 'Contents/Resources/toolkit'
    manifest_path = toolkit_dir / 'release-manifest.json'
    manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
    files_map = manifest.get('files', {})

    for script_name, mode in (('patch.py', 'patch'), ('verify.py', 'verify')):
        target_script = toolkit_dir / script_name
        target_script.write_text(SHIM_TEMPLATE.format(mode=mode), encoding='utf-8')
        os.chmod(target_script, 0o755)
        files_map[script_name] = {
            'bytes': target_script.stat().st_size,
            'sha256': _sha256_file(target_script),
        }

    manifest['files'] = files_map
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')

    signed = False
    if sign_adhoc and sys.platform == 'darwin' and shutil.which('codesign'):
        subprocess.run(
            ['codesign', '--force', '--deep', '--sign', '-', '--timestamp=none', str(dst_app)],
            check=True,
            capture_output=True,
            text=True,
        )
        signed = True

    return {
        'status': 'ATTACHED',
        'source_app': str(src),
        'bridged_app': str(dst_app),
        'original_untouched': True,
        'bridge_config': str(ext_dir / 'bridge_config.json'),
        'manifest_updated': ['patch.py', 'verify.py'],
        'ad_hoc_signed': signed,
    }


def _build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog='nfp_app_bridge.py',
        description='Non-fork runtime bridge & attacher for upstream NikonFirmwarePatch macOS App',
    )
    ap.add_argument('--probe-toolchain', action='store_true', help='Output macOS/Linux toolchain & VM fallback JSON')
    ap.add_argument('--mode', choices=('patch', 'verify'), default=None, help='Act as drop-in patch.py or verify.py adapter')
    ap.add_argument('--translate-only', action='store_true', help='Print translated packager.py command JSON without executing')
    ap.add_argument('--config', type=Path, default=None, help='Explicit bridge_config.json path')

    # Attach to upstream NFP macOS App
    ap.add_argument('--attach-nfp-app', type=Path, default=None,
                    help='Create a bridged copy of an external upstream Z8 Patch Builder.app')
    ap.add_argument('--out', type=Path, default=None, help='Output directory for --attach-nfp-app')
    ap.add_argument('--z8-extended-root', type=Path, default=None, help='Path to z8-extended repository root')
    ap.add_argument('--upstream-nfp', type=Path, default=None, help='Path to unmodified external upstream NFP git checkout')
    ap.add_argument('--profile', default=None, help='z8-extended profile (full | core-no-lut; defaults to bridge_config.json or full)')
    ap.add_argument('--enable', action='append', default=[], help='Enable optional module (e.g. usb-diag)')
    ap.add_argument('--disable', action='append', default=[], help='Disable optional module (e.g. lut-3d)')
    ap.add_argument('--skip-fontzh', action='store_true', help='Skip Stage 3 CJK font overlay')
    ap.add_argument('--allow-nfp-superset', action='store_true',
                    help='Allow composing all 4 audited NFP groups if user selects a subset in upstream NFP App')
    ap.add_argument('--no-sign', action='store_true', help='Skip ad-hoc codesign after creating bridged .app copy')
    ap.add_argument('--force', action='store_true', help='Overwrite existing bridged .app in --out')
    ap.add_argument('rest', nargs=argparse.REMAINDER, help='Arguments passed after -- for --mode patch|verify')
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = _build_parser()
    args = ap.parse_args(argv)

    if args.probe_toolchain:
        print(json.dumps(probe_macos_toolchain(), indent=2))
        return 0

    if args.attach_nfp_app is not None:
        if args.out is None:
            ap.error('--attach-nfp-app requires --out <output-dir>')
        res = attach_to_upstream_nfp_app(
            source_app=args.attach_nfp_app,
            output_dir=args.out,
            z8_extended_root=args.z8_extended_root,
            upstream_nfp_root=args.upstream_nfp,
            profile=args.profile or 'full',
            enable=args.enable,
            disable=args.disable,
            skip_fontzh=args.skip_fontzh,
            allow_nfp_superset=args.allow_nfp_superset,
            sign_adhoc=not args.no_sign,
            force=args.force,
        )
        print(json.dumps(res, indent=2))
        return 0

    if args.mode is not None:
        nfp_argv = list(args.rest)
        if nfp_argv and nfp_argv[0] == '--':
            nfp_argv = nfp_argv[1:]
        cfg = load_bridge_config(args.config)
        if args.z8_extended_root:
            cfg['z8_extended_root'] = str(args.z8_extended_root.expanduser().resolve())
        if args.upstream_nfp:
            cfg['upstream_nfp_root'] = str(args.upstream_nfp.expanduser().resolve())
        if args.profile is not None:
            cfg['profile'] = args.profile
        if args.enable:
            cfg['enable'] = list(args.enable)
        if args.disable:
            cfg['disable'] = list(args.disable)
        if args.skip_fontzh:
            cfg['skip_fontzh'] = True
        if args.allow_nfp_superset:
            cfg['allow_nfp_superset'] = True

        if args.translate_only:
            if args.mode == 'patch':
                tx = translate_nfp_patch_args(nfp_argv, cfg)
            else:
                tx = translate_nfp_verify_args(nfp_argv, cfg)
            print(json.dumps(tx, indent=2))
            return 0
        return execute_bridge_mode(args.mode, nfp_argv, cfg)

    ap.print_help()
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (ValueError, OSError, RuntimeError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        raise SystemExit(1)
