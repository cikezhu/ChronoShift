#!/usr/bin/env python3
"""Builds the release archive from an explicit file list.

ChronoShift-<program>-<extension>.exe must never be packaged: the launcher
creates one per registered type so that Explorer can show that program's icon
for that format. They belong to the installation directory at runtime, not to
the archive the user unpacks.
"""

import os
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "release", "ChronoShift-x64")
ARCHIVE = os.path.join(ROOT, "release", "ChronoShift-V1.0-x64.zip")
FILES = [
    "ChronoShift.exe",
    "ChronoShift32.exe",
    "chronoshift_hook32.dll",
    "chronoshift_hook64.dll",
    "使用说明.md",
]


def main() -> int:
    missing = [name for name in FILES if not os.path.isfile(os.path.join(OUT_DIR, name))]
    if missing:
        print("package: missing " + ", ".join(missing), file=sys.stderr)
        return 1

    if os.path.exists(ARCHIVE):
        os.remove(ARCHIVE)

    with zipfile.ZipFile(ARCHIVE, "w", zipfile.ZIP_DEFLATED) as archive:
        for name in FILES:
            archive.write(os.path.join(OUT_DIR, name), "ChronoShift-x64/" + name)

    print(ARCHIVE, os.path.getsize(ARCHIVE))
    with zipfile.ZipFile(ARCHIVE) as archive:
        for info in archive.infolist():
            print("  %-28s %8d" % (info.filename, info.file_size))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
