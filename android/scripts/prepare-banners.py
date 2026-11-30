#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify and stage a pinned Banners driver variant and its notices outside Git."""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import urllib.request
import zipfile


def verified(payload, expected, name):
    if (len(payload) != expected['bytes'] or
            hashlib.sha256(payload).hexdigest() != expected['sha256']):
        raise RuntimeError('Banners file integrity failed: ' + name)
    return payload


def safe_name(name):
    path = PurePosixPath(name)
    if path.is_absolute() or '..' in path.parts or str(path) != name:
        raise RuntimeError('Unsafe Banners package path: ' + name)
    return name


def prepare(repository, variant, args):
    standard = variant == 'standard'
    suffix = 'standard' if standard else 'astro'
    default_output = repository.parent / 'lumen-deps' / ('turnip-banners-20261018-r3-' + suffix)
    destination = (args.output or default_output).resolve()
    if destination == repository or repository in destination.parents:
        raise ValueError('Driver binaries must remain outside the repository')
    recipe_name = 'turnip-banners-standard' if standard else 'turnip-banners'
    recipe = repository / 'android/gpu-drivers' / recipe_name
    lock_payload = (recipe / 'source-lock.json').read_bytes()
    lock = json.loads(lock_payload)
    names = list(lock['files']) + list(lock['legal_files']) + ['source-lock.json']
    if len(names) != len(set(names)):
        raise RuntimeError('Overlapping Banners package records')
    for name in names:
        safe_name(name)
    files = {'source-lock.json': lock_payload}
    for name, expected in lock['legal_files'].items():
        files[name] = verified((recipe / name).read_bytes(), expected, name)
    if args.check:
        for name, expected in lock['files'].items():
            verified((destination / name).read_bytes(), expected, name)
        for name, payload in files.items():
            if (destination / name).read_bytes() != payload:
                raise RuntimeError('Prepared Banners notice differs: ' + name)
        print(f'Verified existing {lock["name"]} package: {destination}')
        return
    if args.archive:
        archive = args.archive.read_bytes()
    else:
        with urllib.request.urlopen(lock['archive_url'], timeout=60) as response:
            archive = response.read()
    verified(archive, {'bytes': lock['archive_bytes'],
                       'sha256': lock['archive_sha256']}, 'upstream archive')
    with zipfile.ZipFile(io.BytesIO(archive)) as package:
        if sorted(package.namelist()) != sorted(lock['files']):
            raise RuntimeError('Banners archive contents differ from the pinned package')
        for name, expected in lock['files'].items():
            files[name] = verified(package.read(name), expected, name)
    # Validate all inputs and existing paths before writing. Preserve a different
    # developer candidate; preparing this package never executes or rebuilds it.
    for name, payload in files.items():
        path = destination / name
        if path.is_symlink() or destination not in path.resolve().parents:
            raise RuntimeError('Refusing a linked Banners destination: ' + str(path))
        if path.exists() and path.read_bytes() != payload:
            raise RuntimeError('Refusing to replace a different existing file: ' + str(path))
    for name, payload in files.items():
        path = destination / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(payload)
    print(f'Verified {lock["name"]} package: {destination}')


def main():
    repository = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--variant', choices=('a8xx', 'standard'),
                        help='Prepare one driver. By default prepare both, or A8xx with --archive/--output')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--archive', type=Path,
                        help='Use a local copy of the pinned upstream ZIP')
    parser.add_argument('--check', action='store_true',
                        help='Verify the prepared package without downloading or writing')
    args = parser.parse_args()
    if args.variant:
        variants = [args.variant]
    elif args.archive or args.output:
        # Preserve the original single-package command line.
        variants = ['a8xx']
    else:
        variants = ['a8xx', 'standard']
    for variant in variants:
        prepare(repository, variant, args)


if __name__ == '__main__':
    main()
