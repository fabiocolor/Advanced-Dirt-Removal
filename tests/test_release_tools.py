"""Checks for release integrity and publication-boundary handling; no GPU required."""
import argparse
import contextlib
import hashlib
import importlib.util
import io
import json
import subprocess
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def module(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'tools' / f'{name}.py')
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


scan = module('check_release')
stage = module('stage_release')


class ReleaseTools(unittest.TestCase):
    def test_compressed_member_is_scanned_without_extracting_files(self):
        pattern = scan.re.compile(b'blocked_marker')
        payload = io.BytesIO()
        with zipfile.ZipFile(payload, 'w', compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr('../../outside.bin', 'blocked_marker'.encode('utf-16-le'))
        hits = []
        scan.scan_payload('candidate.zip', payload.getvalue(), [pattern], hits)
        self.assertEqual(len(hits), 1)
        self.assertIn('candidate.zip!/../../outside.bin', hits[0])

    def test_unicode_metadata_and_new_history(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)

            def git(*args):
                return subprocess.run(['git', '-C', directory, *args], check=True, capture_output=True, text=True).stdout.strip()

            git('init', '-q')
            git('config', 'user.name', 'Release Test')
            git('config', 'user.email', 'test@example.invalid')
            (root / 'old.txt').write_text('blocked_marker\n')
            git('add', '.')
            git('commit', '-qm', 'Accepted baseline')
            base = git('rev-parse', 'HEAD')
            (root / 'old.txt').write_text('clean text\n')
            git('add', '.')
            git('commit', '-qm', 'Replace old description')
            denylist = root / '.deny'
            denylist.write_text('blocked_marker\n')
            args = argparse.Namespace(denylist=denylist, paths=[], history=False, history_since=base)
            with patch.object(scan, 'ROOT', root), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(scan.cmd_scan(args), 0)
                (root / 'metadata.bin').write_bytes(b'\0' + 'blocked_marker'.encode('utf-16-le'))
                self.assertEqual(scan.cmd_scan(args), 1)
                (root / 'metadata.bin').write_bytes(b'\0' + 'blocked_marker'.encode('utf-16-be'))
                self.assertEqual(scan.cmd_scan(args), 1)
                (root / 'metadata.bin').write_bytes(b'\0clean payload')
                git('add', 'metadata.bin')
                git('commit', '-qm', '-blocked_marker in a message')
                self.assertEqual(scan.cmd_scan(args), 1)

    def test_verified_archives_tamper_and_existing_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs').mkdir()
            (root / 'docs/INSTALL.md').write_text('[Guide](USER_GUIDE.md#recovery) [Read](../README.md#licence)')
            (root / 'docs/RELEASE_NOTES.md').write_text('2.0.0 [Tests](TESTED.md)')
            (root / 'LICENSE').write_text('Code licence')
            (root / 'WEIGHTS_LICENSE').write_text('Weights licence')
            weights = root / 'ofx/resources/recovery-model.bin'
            weights.parent.mkdir(parents=True)
            weights.write_bytes(b'model weights')
            inputs = root / 'inputs'
            inputs.mkdir()
            assets = []
            for platform, ext in [('macos', 'pkg'), ('windows', 'exe'), ('linux', 'tar.gz')]:
                data = (platform + ' installer').encode()
                name = f'installer.{ext}'
                (inputs / name).write_bytes(data)
                assets.append({'platform': platform, 'filename': name, 'sha256': hashlib.sha256(data).hexdigest()})
            manifest = root / 'manifest.json'
            manifest.write_text(json.dumps({'version': '2.0.0', 'assets': assets}))
            with patch.object(stage, 'ROOT', root):
                output = root / 'release'
                stage.stage(manifest, inputs, output)
                with zipfile.ZipFile(output / 'AdvancedDirtRemoval-Setup-2.0.0-win64.zip') as archive:
                    self.assertEqual(archive.namelist(), ['installer.exe'])
                    self.assertEqual(archive.read('installer.exe'), b'windows installer')
                self.assertIn('/blob/v2.0.0/docs/USER_GUIDE.md#recovery', (output / 'INSTALL.md').read_text())
                self.assertIn('](https://github.com/fabiocolor/Advanced-Dirt-Removal/blob/v2.0.0/README.md#licence)',
                              (output / 'INSTALL.md').read_text())
                self.assertIn('/blob/v2.0.0/docs/TESTED.md', (output / 'RELEASE_NOTES.md').read_text())
                self.assertEqual((output / 'LICENSE').read_text(), 'Code licence')
                self.assertEqual((output / 'WEIGHTS_LICENSE.txt').read_text(), 'Weights licence')
                self.assertEqual((output / 'recovery-model-2.0.0.bin').read_bytes(), weights.read_bytes())
                self.assertEqual((output / 'installer.exe').read_bytes(), b'windows installer')
                for line in (output / 'SHA256SUMS').read_text().splitlines():
                    digest, name = line.split('  ')
                    self.assertEqual(stage.digest(output / name), digest)
                with self.assertRaises(ValueError):
                    stage.stage(manifest, inputs, output)
                (inputs / 'installer.exe').write_bytes(b'modified installer')
                with self.assertRaises(ValueError):
                    stage.stage(manifest, inputs, root / 'bad-release')
                self.assertFalse((root / 'bad-release').exists())

    def test_linux_installer_modes(self):
        with tempfile.TemporaryDirectory() as directory:
            def pack(name, modes):
                path = Path(directory) / name
                with tarfile.open(path, 'w:gz') as archive:
                    for member, (mode, is_dir) in modes.items():
                        info = tarfile.TarInfo(member)
                        info.mode = mode
                        if is_dir:
                            info.type = tarfile.DIRTYPE
                            archive.addfile(info)
                        else:
                            info.size = 1
                            archive.addfile(info, io.BytesIO(b'x'))
                return path
            good = {'top': (0o755, True), 'top/install.sh': (0o755, False), 'top/model.bin': (0o644, False)}
            stage.check_linux_installer(pack('good.tar.gz', good))
            for member, mode in [('top/model.bin', 0o600), ('top/install.sh', 0o711), ('top', 0o700)]:
                with self.assertRaises(ValueError):
                    stage.check_linux_installer(pack('bad.tar.gz', {**good, member: (mode, good[member][1])}))
            (Path(directory) / 'plain.tar.gz').write_bytes(b'not an archive')
            with self.assertRaises(ValueError):
                stage.check_linux_installer(Path(directory) / 'plain.tar.gz')

    def test_cli_archives_required_from_2_2_0(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'docs').mkdir()
            for name in ('INSTALL.md', 'RELEASE_NOTES.md'):
                (root / 'docs' / name).write_text('notes')
            (root / 'LICENSE').write_text('Code licence')
            (root / 'WEIGHTS_LICENSE').write_text('Weights licence')
            weights = root / 'ofx/resources/recovery-model.bin'
            weights.parent.mkdir(parents=True)
            weights.write_bytes(b'model weights')
            inputs = root / 'inputs'
            inputs.mkdir()
            assets = []
            for platform, ext in [('macos', 'pkg'), ('windows', 'exe'), ('linux', 'tar.gz')]:
                data = (platform + ' installer').encode()
                (inputs / f'installer.{ext}').write_bytes(data)
                assets.append({'platform': platform, 'filename': f'installer.{ext}',
                               'sha256': hashlib.sha256(data).hexdigest()})
            manifest = root / 'manifest.json'
            manifest.write_text(json.dumps({'version': '2.2.0', 'assets': assets}))
            with patch.object(stage, 'ROOT', root):
                with self.assertRaises(ValueError):
                    stage.stage(manifest, inputs, root / 'no-tools')
            for platform, suffix in stage.CLI_ARCHIVES.items():
                name = f'adr-cli-2.2.0-{suffix}'
                top = name.rsplit('.zip', 1)[0].rsplit('.tar.gz', 1)[0]
                program = 'adr.exe' if platform == 'windows' else 'adr'
                members = [program, 'recovery-model.bin', 'figue-model.bin']
                if platform == 'windows':
                    with zipfile.ZipFile(inputs / name, 'w') as archive:
                        for member in members:
                            archive.writestr(f'{top}/{member}', member)
                else:
                    with tarfile.open(inputs / name, 'w:gz') as archive:
                        for member in members:
                            info = tarfile.TarInfo(f'{top}/{member}')
                            info.size = len(member)
                            archive.addfile(info, io.BytesIO(member.encode()))
                assets.append({'platform': platform, 'kind': 'cli', 'filename': name,
                               'sha256': stage.digest(inputs / name)})
            manifest.write_text(json.dumps({'version': '2.2.0', 'assets': assets}))
            with patch.object(stage, 'ROOT', root):
                output = root / 'release'
                stage.stage(manifest, inputs, output)
                for suffix in stage.CLI_ARCHIVES.values():
                    self.assertTrue((output / f'adr-cli-2.2.0-{suffix}').is_file())
                    self.assertIn(f'adr-cli-2.2.0-{suffix}', (output / 'SHA256SUMS').read_text())
                assets[-1]['filename'] = 'adr-cli-2.2.0-linux.tar.gz'
                manifest.write_text(json.dumps({'version': '2.2.0', 'assets': assets}))
                (inputs / 'adr-cli-2.2.0-linux.tar.gz').write_bytes((inputs / 'adr-cli-2.2.0-linux-x86_64.tar.gz').read_bytes())
                with self.assertRaises(ValueError):
                    stage.stage(manifest, inputs, root / 'misnamed')


if __name__ == '__main__':
    unittest.main()
