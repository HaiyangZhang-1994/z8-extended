# SPDX-License-Identifier: GPL-3.0-only
"""Comprehensive tests for NFP-compatible CLI packager and macOS non-fork bridge."""
from __future__ import annotations

import ast
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import verify as z8_verify
from compat.nfp import packager
from compat.nfp.macos import nfp_app_bridge
from core.pipeline.registry import load_nfp_manifest

PACKAGER_PY = REPO_ROOT / 'compat/nfp/packager.py'
BRIDGE_PY = REPO_ROOT / 'compat/nfp/macos/nfp_app_bridge.py'
MACOS_DIR = REPO_ROOT / 'compat/nfp/macos'

PRIVATE_HOST_RE = re.compile(r'win' + r'-lab')


def _create_mock_upstream_nfp(root: Path, *, tag: str = 'v0.5.2', commit: str = 'b01d1a6') -> Path:
    """Create a minimal synthetic upstream NFP directory (no real upstream code)."""
    (root / 'resources').mkdir(parents=True, exist_ok=True)
    catalog = {
        'schema': 2,
        'features': [
            {
                'id': fid,
                'name': {'en': title, 'zh-Hans': zh},
                'summary': {'en': f'Synthetic summary for {fid}'},
                'camera_entry': {'en': 'Menu'},
                'includes': [{'en': 'item'}],
                'limits': [],
                'docs': [{'title': {'en': 'Doc'}, 'path': f'docs/{fid}.md'}],
            }
            for fid, title, zh in (
                ('video-recording', 'Video Recording', '视频录制'),
                ('log-colour', 'Log Colour', 'Log 色彩'),
                ('still-photo-tools', 'Photo Tools', '照片工具'),
                ('raw-precapture', 'RAW Pre-capture', 'RAW 预拍摄'),
            )
        ],
    }
    (root / 'resources/gui-catalog.json').write_text(json.dumps(catalog, indent=2), encoding='utf-8')
    (root / 'features.py').write_text(
        "FEATURES = ('video-recording', 'log-colour', 'still-photo-tools', 'raw-precapture')\n",
        encoding='utf-8',
    )
    (root / 'release-manifest.json').write_text(
        json.dumps({'schema': 2, 'tag': tag, 'source_commit': commit, 'files': {}}, indent=2),
        encoding='utf-8',
    )
    return root


def _create_mock_upstream_app(parent: Path) -> Path:
    """Create a minimal synthetic upstream macOS .app bundle for attach testing."""
    app = parent / 'Z8 Patch Builder.app'
    toolkit = app / 'Contents/Resources/toolkit'
    (app / 'Contents/MacOS').mkdir(parents=True, exist_ok=True)
    toolkit.mkdir(parents=True, exist_ok=True)

    patch_txt = '#!/usr/bin/env python3\nprint("upstream-mock-patch")\n'
    verify_txt = '#!/usr/bin/env python3\nprint("upstream-mock-verify")\n'
    (toolkit / 'patch.py').write_text(patch_txt, encoding='utf-8')
    (toolkit / 'verify.py').write_text(verify_txt, encoding='utf-8')

    def _entry(path: Path) -> dict:
        raw = path.read_bytes()
        return {'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()}

    manifest = {
        'schema': 2,
        'tag': 'v0.5.2',
        'source_commit': 'b01d1a6',
        'files': {
            'patch.py': _entry(toolkit / 'patch.py'),
            'verify.py': _entry(toolkit / 'verify.py'),
        },
    }
    (toolkit / 'release-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    return app


class PackagerCliTests(unittest.TestCase):
    def _run_py(self, script: Path, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, '-B', str(script), *args],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
            check=False,
        )

    def test_list_and_catalog_json_pure(self):
        r_list = self._run_py(PACKAGER_PY, '--list')
        self.assertEqual(r_list.returncode, 0, r_list.stderr)
        self.assertIn('core-no-lut', r_list.stdout)
        self.assertIn('usb-diag', r_list.stdout)
        self.assertIn('default ON', r_list.stdout)
        self.assertIn('About NFP', r_list.stdout)

        r_json = self._run_py(PACKAGER_PY, '--catalog-json')
        self.assertEqual(r_json.returncode, 0, r_json.stderr)
        data = json.loads(r_json.stdout)
        self.assertEqual(data['schema'], 'z8-extended.packager-catalog/v1')
        self.assertIn('full', data['profiles'])
        self.assertIn('core-no-lut', data['profiles'])
        self.assertIn('bird-only', data['profiles'])
        self.assertIsNone(data['upstream_nfp'])

        # Must dynamically match compat/nfp/manifest.json (never hardcoded)
        man = load_nfp_manifest()
        self.assertEqual(data['compat_nfp_adapter']['upstream_tag'], man['upstream']['tag'])
        self.assertEqual(data['compat_nfp_adapter']['upstream_commit'], man['upstream']['commit'])
        self.assertTrue(data['compat_nfp_adapter']['about_nfp_omitted'])

        # Verify optional toggles include lut-3d, bird-af, and usb-diag (all default ON on diag branch)
        opts = {o['id']: o for o in data['optional_toggles']}
        self.assertTrue(opts['lut-3d']['default_enabled'])
        self.assertTrue(opts['bird-af']['default_enabled'])
        self.assertTrue(opts['usb-diag']['default_enabled'])

    def test_catalog_json_with_mock_upstream_nfp(self):
        with tempfile.TemporaryDirectory() as td:
            mock_nfp = _create_mock_upstream_nfp(Path(td) / 'mock-nfp')
            r = self._run_py(PACKAGER_PY, '--catalog-json', '--with-nfp', str(mock_nfp))
            self.assertEqual(r.returncode, 0, r.stderr)
            data = json.loads(r.stdout)
            unfp = data['upstream_nfp']
            self.assertIsNotNone(unfp)
            self.assertEqual(unfp['detected_tag'], 'v0.5.2')
            self.assertEqual(unfp['detected_commit'], 'b01d1a6')
            self.assertTrue(unfp['gui_catalog_present'])
            self.assertEqual(
                [fg['id'] for fg in unfp['feature_groups']],
                ['video-recording', 'log-colour', 'still-photo-tools', 'raw-precapture'],
            )
            self.assertEqual(unfp['missing_canonical_groups'], [])
            omitted_ids = [item['id'] for item in unfp['omitted_upstream_items']]
            self.assertIn('about-nfp', omitted_ids)

    def test_dry_run_profiles_and_flags(self):
        # 1. full profile (default: lut-3d ON, usb-diag ON)
        r_full = self._run_py(PACKAGER_PY, '--patch', '--profile', 'full', '--version', '04.71', '--tag', 'd9', '--dry-run')
        self.assertEqual(r_full.returncode, 0, r_full.stderr)
        d_full = json.loads(r_full.stdout)
        self.assertEqual(d_full['mode'], 'dry-run')
        self.assertTrue(d_full['ok'])
        self.assertEqual(d_full['identity'], '04.71.d9')
        self.assertTrue(d_full['plan']['lut_3d_enabled'])
        self.assertTrue(d_full['plan']['usb_diag_enabled'])
        self.assertFalse(d_full['plan']['compat_nfp_enabled'])

        # 2. core-no-lut profile (lut-3d OFF, usb-diag ON; verifies default identity 04.71.d9)
        r_core = self._run_py(PACKAGER_PY, '--patch', '--profile', 'core-no-lut', '--skip-fontzh', '--dry-run')
        self.assertEqual(r_core.returncode, 0, r_core.stderr)
        d_core = json.loads(r_core.stdout)
        self.assertTrue(d_core['ok'])
        self.assertEqual(d_core['identity'], '04.71.d9')
        self.assertFalse(d_core['plan']['lut_3d_enabled'])
        self.assertTrue(d_core['plan']['usb_diag_enabled'])
        self.assertFalse(d_core['plan']['font_cjk_enabled'])
        self.assertIn('--skip-fontzh', d_core['build_command'])

        # 2b. bird-only profile (bird-af ON, lut-3d OFF, usb-diag ON on diag branch)
        r_bird = self._run_py(PACKAGER_PY, '--patch', '--profile', 'bird-only', '--dry-run')
        self.assertEqual(r_bird.returncode, 0, r_bird.stderr)
        d_bird = json.loads(r_bird.stdout)
        self.assertTrue(d_bird['ok'])
        self.assertTrue(d_bird['plan']['bird_af_enabled'])
        self.assertFalse(d_bird['plan']['lut_3d_enabled'])
        self.assertTrue(d_bird['plan']['usb_diag_enabled'])

        # 3. full + --disable lut-3d + --disable usb-diag
        r_opt = self._run_py(
            PACKAGER_PY, '--patch', '--profile', 'full',
            '--disable', 'lut-3d', '--disable', 'usb-diag',
            '--output', '/tmp/Z_8_0471.bin', '--dry-run',
        )
        self.assertEqual(r_opt.returncode, 0, r_opt.stderr)
        d_opt = json.loads(r_opt.stdout)
        self.assertTrue(d_opt['ok'])
        self.assertFalse(d_opt['plan']['lut_3d_enabled'])
        self.assertFalse(d_opt['plan']['usb_diag_enabled'])
        self.assertEqual(d_opt['output']['mode'], 'file')
        self.assertEqual(d_opt['output']['package_filename'], 'Z_8_0471.bin')

    def test_dry_run_with_mock_nfp_groups_validation(self):
        with tempfile.TemporaryDirectory() as td:
            mock_nfp = _create_mock_upstream_nfp(Path(td) / 'mock-nfp')

            # full (lut-3d + bird-af) + --with-nfp fails fast with actionable message
            r_conflict = self._run_py(
                PACKAGER_PY, '--patch', '--profile', 'full',
                '--with-nfp', str(mock_nfp), '--dry-run',
            )
            self.assertNotEqual(r_conflict.returncode, 0)
            self.assertIn('--disable bird-af', r_conflict.stderr)

            # All 4 groups default (with --disable bird-af to keep 3D LUT + NFP)
            r_all = self._run_py(
                PACKAGER_PY, '--patch', '--profile', 'full', '--disable', 'bird-af',
                '--with-nfp', str(mock_nfp), '--dry-run',
            )
            self.assertEqual(r_all.returncode, 0, r_all.stderr)
            d_all = json.loads(r_all.stdout)
            self.assertTrue(d_all['plan']['compat_nfp_enabled'])
            self.assertFalse(d_all['plan']['bird_af_enabled'])
            self.assertFalse(d_all['nfp']['subset_requested'])
            self.assertEqual(d_all['nfp']['groups_requested'], list(packager.NFP_CANONICAL_GROUPS))
            self.assertTrue(d_all['nfp']['about_nfp_omitted'])

            # bird-only + --with-nfp folds bird-af into freed LUT banks
            r_bird_nfp = self._run_py(
                PACKAGER_PY, '--patch', '--profile', 'bird-only',
                '--with-nfp', str(mock_nfp), '--dry-run',
            )
            self.assertEqual(r_bird_nfp.returncode, 0, r_bird_nfp.stderr)
            d_bird_nfp = json.loads(r_bird_nfp.stdout)
            self.assertTrue(d_bird_nfp['plan']['compat_nfp_enabled'])
            self.assertTrue(d_bird_nfp['plan']['bird_af_enabled'])
            self.assertTrue(d_bird_nfp['plan']['bird_af_in_lut_banks'])

            # Partial subset clearly flagged with subset_note
            r_sub = self._run_py(
                PACKAGER_PY, '--patch', '--profile', 'core-no-lut',
                '--with-nfp', str(mock_nfp),
                '--groups', 'video-recording,log-colour',
                '--dry-run',
            )
            self.assertEqual(r_sub.returncode, 0, r_sub.stderr)
            d_sub = json.loads(r_sub.stdout)
            self.assertTrue(d_sub['nfp']['subset_requested'])
            self.assertIn('subset_note', d_sub['nfp'])

            # Invalid group rejected cleanly
            r_bad = self._run_py(
                PACKAGER_PY, '--patch', '--profile', 'core-no-lut', '--with-nfp', str(mock_nfp),
                '--groups', 'not-a-real-group', '--dry-run',
            )
            self.assertNotEqual(r_bad.returncode, 0)
            self.assertIn('Unknown NFP feature group', r_bad.stderr)

    def test_check_stock_and_verify_reject_invalid_files(self):
        with tempfile.TemporaryDirectory() as td:
            bad_bin = Path(td) / 'fake.bin'
            bad_bin.write_bytes(b'not-a-firmware')

            r_stock = self._run_py(PACKAGER_PY, '--check-stock', str(bad_bin))
            self.assertNotEqual(r_stock.returncode, 0)
            self.assertIn('ERROR:', r_stock.stderr)

            r_ver = self._run_py(PACKAGER_PY, '--verify', str(bad_bin))
            self.assertNotEqual(r_ver.returncode, 0)
            self.assertIn('ERROR:', r_ver.stderr)


class MacOSBridgeTests(unittest.TestCase):
    def test_translate_nfp_patch_check_and_build(self):
        cfg = {
            'z8_extended_root': str(REPO_ROOT),
            'upstream_nfp_root': '/tmp/mock-nfp',
            'profile': 'core-no-lut',
            'enable': ['usb-diag'],
            'disable': [],
            'skip_fontzh': True,
            'allow_nfp_superset': False,
        }

        tx_check = nfp_app_bridge.translate_nfp_patch_args(['/tmp/Z_8_0311.bin', '--check'], cfg)
        self.assertEqual(tx_check['action'], 'check')
        self.assertIn('--check-stock', tx_check['packager_cmd'])

        tx_build = nfp_app_bridge.translate_nfp_patch_args(
            [
                '/tmp/Z_8_0311.bin',
                '--features', 'video-recording', 'log-colour', 'still-photo-tools', 'raw-precapture',
                '--version', '04.71', '--tag', 'p3',
                '--output', '/tmp/nfp-out-dir',
            ],
            cfg,
        )
        self.assertEqual(tx_build['action'], 'build')
        self.assertEqual(tx_build['profile'], 'core-no-lut')
        cmd = tx_build['packager_cmd']
        self.assertIn('--nfp-clean-dir', cmd)
        self.assertIn('--profile', cmd)
        self.assertIn('core-no-lut', cmd)
        self.assertIn('--enable', cmd)
        self.assertIn('usb-diag', cmd)
        self.assertIn('--skip-fontzh', cmd)
        self.assertIn('--with-nfp', cmd)

        # Subset rejected when allow_nfp_superset is False
        with self.assertRaises(ValueError):
            nfp_app_bridge.translate_nfp_patch_args(
                [
                    '/tmp/Z_8_0311.bin',
                    '--features', 'video-recording',
                    '--version', '04.71', '--tag', 'p3',
                    '--output', '/tmp/nfp-out-dir',
                ],
                cfg,
            )

        # Subset allowed when allow_nfp_superset is True
        cfg_super = dict(cfg, allow_nfp_superset=True)
        tx_super = nfp_app_bridge.translate_nfp_patch_args(
            [
                '/tmp/Z_8_0311.bin',
                '--features', 'video-recording',
                '--version', '04.71', '--tag', 'p3',
                '--output', '/tmp/nfp-out-dir',
            ],
            cfg_super,
        )
        self.assertIn('--allow-nfp-superset', tx_super['packager_cmd'])

    def test_translate_nfp_verify(self):
        cfg = {'z8_extended_root': str(REPO_ROOT)}
        tx = nfp_app_bridge.translate_nfp_verify_args(
            [
                '/tmp/Z_8_0311.bin', '/tmp/out/Z_8_0471.bin',
                '--features', 'video-recording', 'log-colour', 'still-photo-tools', 'raw-precapture',
                '--version', '04.71', '--tag', 'p3',
            ],
            cfg,
        )
        self.assertEqual(tx['action'], 'verify')
        self.assertIn('--check-stock', tx['stock_cmd'])
        self.assertIn('--verify', tx['verify_cmd'])
        self.assertIn('04.71', tx['verify_cmd'])
        self.assertIn('p3', tx['verify_cmd'])

    def test_toolchain_probe_cli(self):
        proc = subprocess.run(
            [sys.executable, '-B', str(BRIDGE_PY), '--probe-toolchain'],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertEqual(data['schema'], 'z8-extended.macos-bridge-toolchain/v1')
        self.assertIn('python', data)
        self.assertIn('clang_21', data)
        self.assertIn('llvm_bin', data)
        self.assertIn('native_build_ready', data)
        self.assertIn('container_fallbacks', data)

    def test_attach_to_mock_upstream_app_preserves_original_and_updates_manifest(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            src_app = _create_mock_upstream_app(base / 'src')
            orig_patch = (src_app / 'Contents/Resources/toolkit/patch.py').read_bytes()
            orig_manifest = (src_app / 'Contents/Resources/toolkit/release-manifest.json').read_bytes()

            out_dir = base / 'out'
            res = nfp_app_bridge.attach_to_upstream_nfp_app(
                source_app=src_app,
                output_dir=out_dir,
                z8_extended_root=REPO_ROOT,
                profile='core-no-lut',
                enable=['usb-diag'],
                skip_fontzh=True,
                sign_adhoc=False,
            )
            self.assertEqual(res['status'], 'ATTACHED')
            self.assertTrue(res['original_untouched'])

            # Original app bundle must be byte-for-byte untouched
            self.assertEqual((src_app / 'Contents/Resources/toolkit/patch.py').read_bytes(), orig_patch)
            self.assertEqual((src_app / 'Contents/Resources/toolkit/release-manifest.json').read_bytes(), orig_manifest)

            # Bridged copy checks
            dst_app = Path(res['bridged_app'])
            self.assertTrue(dst_app.is_dir())
            self.assertTrue((dst_app / 'Contents/Resources/z8_extended/nfp_app_bridge.py').is_file())
            cfg = json.loads((dst_app / 'Contents/Resources/z8_extended/bridge_config.json').read_text(encoding='utf-8'))
            self.assertEqual(cfg['profile'], 'core-no-lut')
            self.assertEqual(cfg['enable'], ['usb-diag'])
            self.assertTrue(cfg['skip_fontzh'])

            # Every file inside toolkit/ must match updated release-manifest.json (zero unlisted files)
            toolkit = dst_app / 'Contents/Resources/toolkit'
            man = json.loads((toolkit / 'release-manifest.json').read_text(encoding='utf-8'))
            toolkit_files = sorted(
                p.relative_to(toolkit).as_posix()
                for p in toolkit.rglob('*')
                if p.is_file() and p.name != 'release-manifest.json'
            )
            self.assertEqual(toolkit_files, ['patch.py', 'verify.py'])
            for rel in toolkit_files:
                raw = (toolkit / rel).read_bytes()
                self.assertEqual(man['files'][rel]['bytes'], len(raw))
                self.assertEqual(man['files'][rel]['sha256'], hashlib.sha256(raw).hexdigest())


class NonForkAndHygieneTests(unittest.TestCase):
    def test_zero_vendored_upstream_nfp_files_in_macos_dir(self):
        forbidden_names = {
            'Z8PatchBuilder',
            'Z8PatchBuilderTests',
            'gui-catalog.json',
            'combinations.json',
            'compiled.json',
            'precapture.json',
            'runtime.json',
            'Localizable.xcstrings',
            'build_app.py',
            'sync_strings.py',
            'make_dmg_background.swift',
            'z8opengate',
            'z8prores',
            'z8heif',
            'z8area',
            'z8pixelshift',
            'z8precapture',
            'z8log',
        }
        for dirpath, dirnames, filenames in os.walk(MACOS_DIR):
            for name in list(dirnames) + list(filenames):
                self.assertNotIn(
                    name,
                    forbidden_names,
                    f'Unexpected upstream NFP artifact vendored in compat/nfp/macos/: {Path(dirpath, name)}',
                )
            self.assertNotIn('.build', dirnames, 'Swift .build scratch directory must not exist inside repo')

    def test_spdx_headers_syntax_and_no_personal_paths(self):
        owned_files = [
            PACKAGER_PY,
            BRIDGE_PY,
            MACOS_DIR / 'build_macos_app.sh',
            MACOS_DIR / 'README.md',
            MACOS_DIR / 'README.zh-CN.md',
            MACOS_DIR / 'Z8ExtendedPackager/Package.swift',
            Path(__file__).resolve(),
        ]
        swift_sources = sorted((MACOS_DIR / 'Z8ExtendedPackager/Sources').rglob('*.swift'))
        self.assertGreaterEqual(len(swift_sources), 4)
        owned_files.extend(swift_sources)

        for path in owned_files:
            self.assertTrue(path.is_file(), f'Expected file missing: {path}')
            text = path.read_text(encoding='utf-8')
            self.assertIn('SPDX-License-Identifier: GPL-3.0-only', text[:400], f'Missing GPL-3.0-only SPDX header in {path}')
            self.assertIsNone(z8_verify.PERSONAL_PATH_RE.search(text), f'Personal path leaked in {path}')
            self.assertIsNone(PRIVATE_HOST_RE.search(text), f'Private host reference leaked in {path}')
            if path.suffix == '.py':
                ast.parse(text, filename=str(path))


if __name__ == '__main__':
    unittest.main()
