#!/usr/bin/env python3
"""Verify cardv hook target addresses against the stock v3.0.17 ELF."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys


EXPECTED = {
    "_Z26cardv_process_record_startPKcj": 0x001446F5,
    "_Z21KD_UsbFunctionsUninitv": 0x0012509D,
    "_Z19KD_UsbFunctionsInit12KD_USB_UVC_E": 0x00124E41,
    "_Z14CarDV_UVC_InitPc": 0x001544A9,
}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "cardv",
        nargs="?",
        type=Path,
        default=Path("build/custom/bin/cardv"),
    )
    args = parser.parse_args(argv)

    result = subprocess.run(
        ["arm-linux-gnueabihf-readelf", "--dyn-syms", "-W", str(args.cardv)],
        check=True,
        text=True,
        capture_output=True,
    )
    symbols: dict[str, int] = {}
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) < 8:
            continue
        # readelf -W columns are Num:, Value, Size, Type, Bind, Vis, Ndx, Name.
        if not re.fullmatch(r"[0-9a-fA-F]+:", parts[0]):
            continue
        try:
            value = int(parts[1], 16)
        except ValueError:
            continue
        symbols[parts[-1]] = value

    failed = False
    for name, expected in EXPECTED.items():
        actual = symbols.get(name)
        if actual is None:
            print(f"ERROR: missing symbol {name}", file=sys.stderr)
            failed = True
        elif actual != expected:
            print(
                f"ERROR: {name} address is {actual:#010x}, expected {expected:#010x}",
                file=sys.stderr,
            )
            failed = True
        else:
            print(f"  hook target {name} = {actual:#010x}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
