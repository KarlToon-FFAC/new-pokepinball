#!/usr/bin/env python3
"""Makes update.txt, the file of a release by which the game finds out that
there is a newer version (include/nx_update.h says what is in it).

    update_manifest.py OUT/update.txt PACKAGE... [--android-patch FROM_CODE:OLD_APK:PATCH_FILE]... [--key FILE]
    update_manifest.py --check OUT/update.txt PACKAGE... [--android-patch FROM_CODE:OLD_APK:PATCH_FILE]...
    update_manifest.py --public FILE

The packages are known by their names (release.sh's). The version, its code
and the repository are product.mk's; the tests give others (--version, --code).
Versions follow <major>.<minor>.<patch> or <major>.<minor>.<patch>-T<rev> (rev >= 1).

--android-patch FROM_CODE:OLD_APK:PATCH_FILE adds an Android incremental binary
delta entry covered by the Ed25519 signature:
    android_patch <from_code> <from_sha256> <patch_size> <patch_sha256> <target_sha256> <patch_filename>

--key FILE is the private Ed25519 key that signs it, a PEM file; it has to be
the other half of product.mk's GAME_UPDATE_KEY (or --public-key, in the
tests), or no game would believe it.

Exit status: 0 made (or right), 1 something is wrong.
"""
import argparse
import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

PRODUCT = Path(__file__).resolve().parents[1] / 'product.mk'
MOST = 8192  # nx_update.c
SYSTEMS = (('windows', '-windows.zip'), ('linux', '-linux-x86_64.AppImage'),
           ('android', '-android.apk'), ('switch', '-import.nro'))
VERSION_RE = re.compile(r'^(\d+)\.(\d+)\.(\d+)(?:-T([1-9]\d*))?$')


def parse_version(text):
    """Parse '<major>.<minor>.<patch>[-T<rev>]' -> (major, minor, patch, trev) or None."""
    m = VERSION_RE.fullmatch(text or '')
    if not m:
        return None
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)) if m.group(4) else 0)


def compare_versions(a, b):
    pa, pb = parse_version(a), parse_version(b)
    if pa is None or pb is None:
        raise ValueError(f'invalid version: {a!r} vs {b!r}')
    return (pa > pb) - (pa < pb)


def sha256_file(path):
    h = hashlib.sha256()
    size = 0
    with Path(path).open('rb') as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
    return size, h.hexdigest()


def product():
    text = PRODUCT.read_text(encoding='utf-8')
    return dict(re.findall(r'^([A-Z_]+) := (.*)$', text, re.M))


def openssl(*args, data=None):
    try:
        done = subprocess.run(['openssl', *args], input=data, capture_output=True)
    except FileNotFoundError:
        sys.exit('update_manifest: openssl is not installed')
    if done.returncode != 0:
        sys.exit(f'update_manifest: openssl {args[0]}: {done.stderr.decode(errors="replace").strip()}')
    return done.stdout


def public_half(key):
    """The key's 32 bytes, in hexadecimal: the end of its DER form."""
    der = openssl('pkey', '-in', key, '-pubout', '-outform', 'DER')
    if len(der) != 44 or der[:12].hex() != '302a300506032b6570032100':
        sys.exit(f'update_manifest: {key} is not an Ed25519 key')
    return der[12:].hex()


def sign(key, text):
    with tempfile.NamedTemporaryFile() as message:  # (it does not take a one-shot key's from a pipe)
        message.write(text)
        message.flush()
        signature = openssl('pkeyutl', '-sign', '-rawin', '-inkey', key, '-in', message.name)
    if len(signature) != 64:
        sys.exit('update_manifest: that is not an Ed25519 signature')
    return signature.hex()


def signed(public, text, signature):
    der = bytes.fromhex('302a300506032b6570032100' + public)
    with tempfile.TemporaryDirectory() as folder:
        names = [str(Path(folder, n)) for n in ('key', 'text', 'signature')]
        for name, data in zip(names, (der, text, signature)):
            Path(name).write_bytes(data)
        try:
            return subprocess.run(['openssl', 'pkeyutl', '-verify', '-rawin', '-pubin', '-keyform', 'DER', '-inkey', names[0],
                                   '-in', names[1], '-sigfile', names[2]], capture_output=True).returncode == 0
        except FileNotFoundError:
            sys.exit('update_manifest: openssl is not installed')


def main():
    values = product()
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('out', nargs='?')
    parser.add_argument('packages', nargs='*')
    parser.add_argument('--key')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--public', metavar='FILE')
    parser.add_argument('--public-key', default=values['GAME_UPDATE_KEY'])
    parser.add_argument('--version', default=values['GAME_VERSION'])
    parser.add_argument('--code', type=int, default=int(values['GAME_VERSION_CODE']))
    parser.add_argument('--android-patch', action='append', default=[],
                        metavar='FROM_CODE:OLD_APK:PATCH_FILE',
                        help='Add an Android incremental binary delta patch entry')
    args = parser.parse_args()
    if args.public:
        print(public_half(args.public))
        return
    if not args.out or not args.packages:
        parser.error('OUT and the packages are needed')
    if parse_version(args.version) is None or args.code <= 0:
        sys.exit('update_manifest: invalid version (expected X.Y.Z or X.Y.Z-TN) or code')

    lines = [f'{values["GAME_SLUG"]} update 1', f'version {args.version}', f'code {args.code}', f'tag v{args.version}']
    known = {}
    android_target_sha = None
    for package in map(Path, args.packages):
        system = next((s for s, end in SYSTEMS if package.name == values['GAME_SLUG'] + end), None)
        if system is None or system in known:
            sys.exit(f'update_manifest: {package.name}: not a package of a release, or twice')
        size, digest = sha256_file(package)
        known[system] = f'{system} {size} {digest} {package.name}'
        if system == 'android':
            android_target_sha = digest
    lines += [known[s] for s, _ in SYSTEMS if s in known]

    for spec in args.android_patch:
        parts = spec.split(':', 2)
        if len(parts) != 3 or not parts[0].isdigit():
            sys.exit(f'update_manifest: --android-patch must be FROM_CODE:OLD_APK:PATCH_FILE (got {spec!r})')
        from_code = int(parts[0])
        old_apk, patch_file = Path(parts[1]), Path(parts[2])
        if from_code <= 0 or from_code >= args.code:
            sys.exit(f'update_manifest: invalid from_code {from_code} (must be 1..{args.code - 1})')
        if not android_target_sha:
            sys.exit('update_manifest: --android-patch requires the target android APK in PACKAGE...')
        if not old_apk.is_file() or not patch_file.is_file():
            sys.exit(f'update_manifest: missing file in --android-patch {spec}')
        _, from_sha = sha256_file(old_apk)
        patch_size, patch_sha = sha256_file(patch_file)
        lines.append(
            f'android_patch {from_code} {from_sha} {patch_size} {patch_sha} {android_target_sha} {patch_file.name}'
        )

    text = ('\n'.join(lines) + '\n').encode()
    if args.check:
        said = Path(args.out).read_bytes()
        end = re.search(rb'signature ([0-9a-f]{128})\n\Z', said)
        if (said[:end.start()] if end else said) != text:
            sys.exit(f'update_manifest: {args.out} is not of these packages and this version')
        if not end:
            sys.exit(f'update_manifest: {args.out} is not signed')
        if not re.fullmatch('[0-9a-f]{64}', args.public_key) or not signed(args.public_key, text, bytes.fromhex(end[1].decode())):
            sys.exit(f"update_manifest: {args.out} is not signed with the key the game carries (product.mk's GAME_UPDATE_KEY)")
        print(f'{args.out}: version {args.version} ({args.code}), {", ".join(known)}, signed: right')
        return
    if args.key:
        if public_half(args.key) != args.public_key:
            sys.exit("update_manifest: the key is not the one the game carries (product.mk's GAME_UPDATE_KEY)")
        text += f'signature {sign(args.key, text)}\n'.encode()
    if len(text) >= MOST:
        sys.exit('update_manifest: too long for the game')
    Path(args.out).write_bytes(text)
    print(f'{args.out}: version {args.version} ({args.code}), {", ".join(known)}, '
          + ('signed' if args.key else 'NOT SIGNED'))


if __name__ == '__main__':
    main()
