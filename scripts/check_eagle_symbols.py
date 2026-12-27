#!/usr/bin/env python3
"""Verify eagle hook targets and fixed Qt thunks against stock v3.0.17."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys


EXPECTED_SYMBOLS = {
    "_ZN25CameraDeviceModuleService9startScanEv": 0x003ACB49,
    "_ZN13TopBarPrivate14setBatteryInfoEN7kdsstar9KSSCamera12BatteryParamE": 0x004D0F15,
    "_ZN13TopBarPrivate11setPropertyE7QStringS0_P7QWidget": 0x004D0981,
}

# The unexported QSlotObject thunks are verified by exact instruction bytes.
EXPECTED_BYTES = {
    0x00521740: bytes.fromhex("2de9f04f2ded048b"),  # date guard QSlotObject impl
    0x00521776: bytes.fromhex("8df62dfe"),        # bl getLocalDateTime
    0x003ACB48: bytes.fromhex("f0b54ff4fa710569"),  # startScan prologue
    0x004D16B0: bytes.fromhex("f0b50c468fb0c8b1"),  # TopBar battery QSlotObject impl
    0x004D16E4: bytes.fromhex("fff716fc"),        # bl TopBarPrivate::setBatteryInfo
    0x010B6C10: bytes.fromhex("38b50d468168c560"),  # QTimer::setInterval(int)
    0x004913E2: bytes.fromhex("ef01f201"),        # createPage slots 26 (unused) / 27 (AutoPlaying)
}


def elf_load_segments(elf: Path) -> list[tuple[int, int, int, int]]:
    result = subprocess.run(
        ["arm-linux-gnueabihf-readelf", "-lW", str(elf)],
        check=True,
        text=True,
        capture_output=True,
    )
    segments: list[tuple[int, int, int, int]] = []
    for line in result.stdout.splitlines():
        match = re.match(
            r"\s*LOAD\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)\s+"
            r"0x[0-9a-fA-F]+\s+(0x[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+)",
            line,
        )
        if match:
            file_off, vaddr, filesz, memsz = (int(x, 16) for x in match.groups())
            segments.append((file_off, vaddr, filesz, memsz))
    return segments


def read_virtual(data: bytes, segments: list[tuple[int, int, int, int]],
                 vaddr: int, length: int) -> bytes | None:
    for file_off, seg_vaddr, filesz, _memsz in segments:
        if seg_vaddr <= vaddr and vaddr + length <= seg_vaddr + filesz:
            start = file_off + vaddr - seg_vaddr
            return data[start:start + length]
    return None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "eagle",
        nargs="?",
        type=Path,
        default=Path("build/custom/bin/eagle"),
    )
    args = parser.parse_args(argv)

    result = subprocess.run(
        ["arm-linux-gnueabihf-readelf", "--dyn-syms", "-W", str(args.eagle)],
        check=True,
        text=True,
        capture_output=True,
    )
    symbols: dict[str, int] = {}
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) < 8 or not re.fullmatch(r"[0-9a-fA-F]+:", parts[0]):
            continue
        try:
            symbols[parts[-1]] = int(parts[1], 16)
        except ValueError:
            continue

    failed = False
    for name, expected in EXPECTED_SYMBOLS.items():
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
            print(f"  eagle symbol {name} = {actual:#010x}")

    data = args.eagle.read_bytes()
    segments = elf_load_segments(args.eagle)
    for vaddr, expected in EXPECTED_BYTES.items():
        actual = read_virtual(data, segments, vaddr, len(expected))
        if actual != expected:
            shown = actual.hex() if actual is not None else "<unmapped>"
            print(
                f"ERROR: bytes at {vaddr:#010x} are {shown}, expected {expected.hex()}",
                file=sys.stderr,
            )
            failed = True
        else:
            print(f"  eagle thunk bytes {vaddr:#010x} = {actual.hex()}")

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
