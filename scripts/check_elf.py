#!/usr/bin/env python3
"""Reject ARM shared libraries that require symbols newer than camera glibc 2.30."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys


VERSION_RE = re.compile(r"GLIBC_([0-9]+)\.([0-9]+)")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("libraries", nargs="+", type=Path)
    args = parser.parse_args(argv)

    failed = False
    for library in args.libraries:
        result = subprocess.run(
            ["arm-linux-gnueabihf-readelf", "-V", str(library)],
            check=True,
            text=True,
            capture_output=True,
        )
        versions = sorted(
            {(int(major), int(minor)) for major, minor in VERSION_RE.findall(result.stdout)},
            reverse=True,
        )
        if not versions:
            raise RuntimeError(f"no GLIBC symbol versions found in {library}")
        rendered = ", ".join(f"GLIBC_{major}.{minor}" for major, minor in sorted(versions))
        print(f"{library}: {rendered}")
        if any(version > (2, 30) for version in versions):
            print(f"ERROR: {library} requires GLIBC newer than 2.30", file=sys.stderr)
            failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
