#!/usr/bin/env python3
"""Package the adr command-line tool for one platform as a release download.

The archive holds one folder, adr-cli-VERSION-PLATFORM/, with the program, the
auto recovery model, the dirt detection model, the licences and the CLI guide.
Entries are written in a fixed order with fixed dates and permissions, so the
same inputs always give the same archive. Linux and macOS get a .tar.gz (the
program keeps its executable bit), Windows a .zip. Never uploads anything.

  python3 tools/package_cli.py --version 2.2.0 --platform linux-x86_64 \
      --program build/cli/adr --dirt-model build/models/figue-model.bin \
      --output-dir installers/linux/build
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PLATFORMS = {'linux-x86_64': 'tar.gz', 'macos-universal': 'tar.gz', 'win64': 'zip'}
STAMP = 1767225600  # 2026-01-01 00:00:00 UTC


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def contents(version: str, platform: str, program: Path, recovery: Path, dirt: Path) -> list[tuple[str, bytes, int]]:
    exe = 'adr.exe' if platform == 'win64' else 'adr'
    if platform == 'win64' and program.suffix.lower() != '.exe':
        raise ValueError('the Windows program must be adr.exe')
    files = [(exe, program, 0o755), ('recovery-model.bin', recovery, 0o644), ('figue-model.bin', dirt, 0o644),
             ('LICENSE', ROOT / 'LICENSE', 0o644), ('WEIGHTS_LICENSE.txt', ROOT / 'WEIGHTS_LICENSE', 0o644),
             ('CLI.md', ROOT / 'docs' / 'CLI.md', 0o644)]
    out = []
    for name, path, mode in files:
        if not path.is_file():
            raise ValueError(f'missing {name}: {path}')
        data = path.read_bytes()
        if not data:
            raise ValueError(f'empty {name}: {path}')
        out.append((name, data, mode))
    readme = (f'Advanced Dirt Removal {version} command-line tool ({platform})\n\n'
              f'Run `{exe} help` for every option, or read CLI.md.\n'
              f'Keep recovery-model.bin and figue-model.bin next to {exe}: auto recovery,\n'
              'Dirt check and Find dirt load them from there.\n\n'
              'SHA-256\n' + ''.join(f'{digest(d)}  {n}\n' for n, d, _ in out))
    out.append(('README.txt', readme.encode(), 0o644))
    return out


def package(version: str, platform: str, program: Path, recovery: Path, dirt: Path, output_dir: Path) -> Path:
    if platform not in PLATFORMS:
        raise ValueError(f'platform must be one of {", ".join(PLATFORMS)}')
    top = f'adr-cli-{version}-{platform}'
    target = output_dir / f'{top}.{PLATFORMS[platform]}'
    files = contents(version, platform, program, recovery, dirt)
    output_dir.mkdir(parents=True, exist_ok=True)
    if target.exists():
        raise ValueError(f'{target} exists; remove it or choose another folder')
    if PLATFORMS[platform] == 'zip':
        with zipfile.ZipFile(target, 'x', compression=zipfile.ZIP_DEFLATED) as archive:
            for name, data, mode in files:
                entry = zipfile.ZipInfo(f'{top}/{name}', date_time=(2026, 1, 1, 0, 0, 0))
                entry.compress_type = zipfile.ZIP_DEFLATED
                entry.external_attr = (0o100000 | mode) << 16
                archive.writestr(entry, data)
    else:
        raw = io.BytesIO()
        with tarfile.open(fileobj=raw, mode='w', format=tarfile.PAX_FORMAT) as archive:
            folder = tarfile.TarInfo(top)
            folder.type, folder.mode, folder.mtime = tarfile.DIRTYPE, 0o755, STAMP
            archive.addfile(folder)
            for name, data, mode in files:
                info = tarfile.TarInfo(f'{top}/{name}')
                info.size, info.mode, info.mtime = len(data), mode, STAMP
                archive.addfile(info, io.BytesIO(data))
        with open(target, 'xb') as stream, gzip.GzipFile(fileobj=stream, mode='wb', mtime=STAMP, filename='') as gz:
            gz.write(raw.getvalue())
    verify(target, top, files)
    return target


def verify(target: Path, top: str, files: list[tuple[str, bytes, int]]) -> None:
    expected = {f'{top}/{n}': (d, m) for n, d, m in files}
    if target.suffix == '.zip':
        with zipfile.ZipFile(target) as archive:
            if archive.testzip() is not None or sorted(archive.namelist()) != sorted(expected):
                raise ValueError(f'archive verification failed: {target.name}')
            for name, (data, _) in expected.items():
                if archive.read(name) != data:
                    raise ValueError(f'archive payload changed: {name}')
    else:
        with tarfile.open(target) as archive:
            members = {m.name: m for m in archive.getmembers() if m.isfile()}
            if sorted(members) != sorted(expected):
                raise ValueError(f'archive verification failed: {target.name}')
            for name, (data, mode) in expected.items():
                if archive.extractfile(members[name]).read() != data or members[name].mode != mode:
                    raise ValueError(f'archive payload changed: {name}')


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--version', required=True)
    parser.add_argument('--platform', required=True, choices=sorted(PLATFORMS))
    parser.add_argument('--program', type=Path, required=True, help='the built adr (adr.exe on Windows)')
    parser.add_argument('--recovery-model', type=Path, default=ROOT / 'ofx' / 'resources' / 'recovery-model.bin')
    parser.add_argument('--dirt-model', type=Path, required=True, help='packed figue-model.bin')
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    target = package(args.version, args.platform, args.program, args.recovery_model, args.dirt_model, args.output_dir)
    print(f'Built: {target}  sha256 {digest(target.read_bytes())}')


if __name__ == '__main__':
    main()
