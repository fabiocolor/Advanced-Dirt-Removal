#!/usr/bin/env python3
"""Assemble verified release downloads locally. Never uploads or changes Git refs."""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# Command-line tool archives (tools/package_cli.py), required from 2.2.0 on.
CLI_ARCHIVES = {'linux': 'linux-x86_64.tar.gz', 'macos': 'macos-universal.tar.gz', 'windows': 'win64.zip'}


def digest(path: Path) -> str:
    sha = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            sha.update(block)
    return sha.hexdigest()


def check_cli_archive(path: Path, version: str, platform: str) -> None:
    """The archive holds one adr-cli-VERSION-PLATFORM folder with the program and both models."""
    expected = f'adr-cli-{version}-{CLI_ARCHIVES[platform]}'
    if path.name != expected:
        raise ValueError(f'command-line tool archive must be named {expected}')
    top = expected.rsplit('.zip', 1)[0].rsplit('.tar.gz', 1)[0]
    if platform == 'windows':
        with zipfile.ZipFile(path) as archive:
            if archive.testzip() is not None:
                raise ValueError(f'archive verification failed: {path.name}')
            names = archive.namelist()
    else:
        with tarfile.open(path, 'r:gz') as archive:
            names = archive.getnames()
    program = 'adr.exe' if platform == 'windows' else 'adr'
    if any(n != top and not n.startswith(top + '/') for n in names) or not {
            f'{top}/{program}', f'{top}/recovery-model.bin', f'{top}/figue-model.bin'} <= set(names):
        raise ValueError(f'unexpected contents in {path.name}')


def check_linux_installer(path: Path) -> None:
    """Every packed file must be readable by all users: `sudo ./install.sh` copies the modes as
    they are, and Resolve then runs as an ordinary user."""
    try:
        with tarfile.open(path, 'r:gz') as archive:
            members = archive.getmembers()
    except tarfile.TarError as error:
        raise ValueError(f'{path.name} is not a gzip tar archive') from error
    for member in members:
        need = 0o555 if member.isdir() else 0o444
        if member.mode & need != need:
            raise ValueError(f'{path.name}: {member.name} has mode {member.mode:04o}; '
                             'it would be unreadable after installation')


def stage(manifest: Path, inputs: Path, output: Path, recovery_model: Path | None = None) -> dict:
    spec = json.loads(manifest.read_text())
    version = spec['version']
    if not re.fullmatch(r'\d+\.\d+\.\d+', version):
        raise ValueError('expected a three-part release version')
    if output.exists():
        raise ValueError('output already exists; choose a new directory to preserve previous candidates')
    verified = []
    for asset in spec['assets']:
        name = asset['filename']
        if Path(name).name != name or name in ('', '.', '..'):
            raise ValueError('asset filename must be a plain basename')
        if asset.get('kind', 'installer') not in ('installer', 'cli'):
            raise ValueError(f'unknown asset kind for {name}')
        source = inputs / name
        if digest(source) != asset['sha256']:
            raise ValueError(f'hash mismatch: {name}; do not ship an unverified rebuild')
        verified.append((asset, source))
    tools = [(a, s) for a, s in verified if a.get('kind') == 'cli']
    verified = [(a, s) for a, s in verified if a.get('kind', 'installer') == 'installer']
    if {a['platform'] for a, _ in verified} != {'macos', 'windows', 'linux'} or len(verified) != 3:
        raise ValueError('expected one verified installer for each platform')
    if tools or tuple(map(int, version.split('.'))) >= (2, 2, 0):
        if {a['platform'] for a, _ in tools} != set(CLI_ARCHIVES) or len(tools) != 3:
            raise ValueError('expected one verified command-line tool archive for each platform')
        for asset, source in tools:
            check_cli_archive(source, version, asset['platform'])
    if tuple(map(int, version.split('.'))) >= (2, 3, 1):
        check_linux_installer(next(s for a, s in verified if a['platform'] == 'linux'))
    weights = recovery_model if recovery_model is not None else (ROOT / 'ofx' / 'resources' / 'recovery-model.bin')
    weights_hash = digest(weights)
    if spec.get('weights_sha256', weights_hash) != weights_hash:
        raise ValueError('weights hash differs from the release manifest')
    output.mkdir(parents=True)
    for asset, source in verified:
        platform = asset['platform']
        if platform == 'linux':
            shutil.copyfile(source, output / source.name)
        else:
            if platform == 'windows':
                shutil.copyfile(source, output / source.name)
            name = (f'AdvancedDirtRemoval-{version}-macos.zip' if platform == 'macos'
                    else f'AdvancedDirtRemoval-Setup-{version}-win64.zip')
            with zipfile.ZipFile(output / name, 'x', compression=zipfile.ZIP_DEFLATED) as archive:
                entry = zipfile.ZipInfo(source.name, date_time=(2026, 1, 1, 0, 0, 0))
                entry.compress_type = zipfile.ZIP_DEFLATED
                entry.external_attr = 0o100644 << 16
                archive.writestr(entry, source.read_bytes())
            with zipfile.ZipFile(output / name) as archive:
                if archive.namelist() != [source.name] or archive.testzip() is not None:
                    raise ValueError(f'archive verification failed: {name}')
                if hashlib.sha256(archive.read(source.name)).hexdigest() != asset['sha256']:
                    raise ValueError(f'archive payload changed: {name}')
    for _, source in tools:
        shutil.copyfile(source, output / source.name)
    # Standalone release attachments need links that work outside the repository.
    for name in ('INSTALL.md', 'RELEASE_NOTES.md'):
        text = (ROOT / 'docs' / name).read_text()
        base = f'https://github.com/fabiocolor/Advanced-Dirt-Removal/blob/v{version}'
        text = re.sub(r'\]\(((?:USER_GUIDE|TESTED|BUILD|INSTALL|RELEASE_NOTES)\.md)([^)]*)\)',
                      rf']({base}/docs/\1\2)', text)
        text = re.sub(r'\]\(\.\./([^)]+)\)', rf']({base}/\1)', text)
        (output / name).write_text(text)
    shutil.copyfile(ROOT / 'LICENSE', output / 'LICENSE')
    shutil.copyfile(ROOT / 'WEIGHTS_LICENSE', output / 'WEIGHTS_LICENSE.txt')
    shutil.copyfile(weights, output / f'recovery-model-{version}.bin')
    report = {'version': version, 'publication': 'held_for_owner_approval', 'inputs': spec['assets'],
              'weights_sha256': weights_hash,
              'downloads': {p.name: {'sha256': digest(p), 'bytes': p.stat().st_size}
                            for p in sorted(output.iterdir())}}
    (output / 'release-manifest.json').write_text(json.dumps(report, indent=2) + '\n')
    files = sorted(output.iterdir())
    (output / 'SHA256SUMS').write_text(''.join(f'{digest(p)}  {p.name}\n' for p in files))
    for path in files:
        assert digest(path) == next(line.split()[0] for line in (output / 'SHA256SUMS').read_text().splitlines()
                                    if line.endswith('  ' + path.name))
    return report


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--manifest', type=Path, required=True)
    parser.add_argument('--input-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--recovery-model', type=Path, default=None)
    args = parser.parse_args()
    report = stage(args.manifest, args.input_dir, args.output_dir, recovery_model=args.recovery_model)
    print(f"Verified {len(report['inputs'])} installers and tool archives; staged downloads and SHA256SUMS in {args.output_dir}")


if __name__ == '__main__':
    main()
