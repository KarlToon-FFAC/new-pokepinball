#!/usr/bin/env python3
"""Generate an NXAPKP01 incremental binary delta patch between two APKs.

Usage:
    apk_patch.py OLD_APK NEW_APK OUT_PATCH
"""
import hashlib
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
GEN_SRC = HERE / "apk_patch_gen.c"
GEN_BIN = Path("/tmp/nx_apk_patch_gen")


def ensure_generator():
    if not GEN_BIN.exists() or GEN_BIN.stat().st_mtime < GEN_SRC.stat().st_mtime:
        subprocess.run(
            ["gcc", "-O2", "-Wall", "-Wextra", "-o", str(GEN_BIN), str(GEN_SRC), "-lz"],
            check=True,
        )
    return GEN_BIN


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    old_apk, new_apk, out_patch = map(Path, sys.argv[1:])
    if not old_apk.is_file() or not new_apk.is_file():
        sys.exit("apk_patch: OLD_APK and NEW_APK must exist")
    out_patch.parent.mkdir(parents=True, exist_ok=True)
    gen = ensure_generator()
    subprocess.run([str(gen), str(old_apk), str(new_apk), str(out_patch)], check=True)
    size = out_patch.stat().st_size
    digest = sha256_file(out_patch)
    print(f"patch: {out_patch} ({size} bytes, sha256={digest})")


if __name__ == "__main__":
    main()
