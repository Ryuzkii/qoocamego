#!/usr/bin/env python3
"""Read, validate, extract, and rebuild QooCam EGO SODK firmware containers."""

from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import struct
import sys
import zlib


SODK_MAGIC = b"SODK"
SODK_HEADER_SIZE = 0x4A0
PART_ENTRY = struct.Struct("<8s32sIIII")


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_sodk(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) < SODK_HEADER_SIZE or data[:4] != SODK_MAGIC:
        raise ValueError(f"{path}: not a SODK firmware image")

    header = data[:SODK_HEADER_SIZE]
    saved_header_crc = struct.unpack_from("<I", header, 4)[0]
    calc_header_crc = zlib.crc32(header[8:]) & 0xFFFFFFFF
    if saved_header_crc != calc_header_crc:
        raise ValueError(
            f"{path}: header CRC mismatch {saved_header_crc:#010x} != {calc_header_crc:#010x}"
        )

    version = header[8:40].split(b"\0", 1)[0].decode("ascii", errors="strict")
    payload_size = struct.unpack_from("<I", header, 44)[0]
    if payload_size != len(data) - SODK_HEADER_SIZE:
        raise ValueError(
            f"{path}: payload size mismatch {payload_size} != {len(data) - SODK_HEADER_SIZE}"
        )

    count = struct.unpack_from("<I", header, 60)[0]
    if not 1 <= count <= 16 or 64 + count * PART_ENTRY.size > SODK_HEADER_SIZE:
        raise ValueError(f"{path}: invalid partition count {count}")

    partitions: list[dict] = []
    by_name: dict[str, dict] = {}
    for index in range(count):
        name_raw, extra, offset, size, crc, flag = PART_ENTRY.unpack_from(
            header, 64 + index * PART_ENTRY.size
        )
        name = name_raw.rstrip(b"\0").decode("ascii")
        if not name or name in by_name:
            raise ValueError(f"{path}: invalid or duplicate partition name {name!r}")
        if offset < SODK_HEADER_SIZE or offset + size > len(data):
            raise ValueError(f"{path}: partition {name} is outside the image")
        payload = data[offset : offset + size]
        calc_crc = zlib.crc32(payload) & 0xFFFFFFFF
        if calc_crc != crc:
            raise ValueError(
                f"{path}: partition {name} CRC mismatch {crc:#010x} != {calc_crc:#010x}"
            )
        entry = {
            "index": index,
            "name": name,
            "extra": extra,
            "offset": offset,
            "size": size,
            "crc": crc,
            "flag": flag,
            "data": payload,
        }
        partitions.append(entry)
        by_name[name] = entry

    return {
        "path": path,
        "data": data,
        "header": header,
        "version": version,
        "payload_size": payload_size,
        "partitions": partitions,
        "by_name": by_name,
    }


def rebuild_sodk(original_path: Path, replacements: dict[str, bytes], version: str) -> bytes:
    parsed = parse_sodk(original_path)
    original = parsed["data"]
    header = bytearray(parsed["header"])
    version_bytes = version.encode("ascii")
    if len(version_bytes) > 32:
        raise ValueError("SODK version is longer than 32 bytes")

    output_parts: list[bytes] = []
    cursor = SODK_HEADER_SIZE
    for index, part in enumerate(parsed["partitions"]):
        name = part["name"]
        payload = replacements.get(name, part["data"])
        if len(payload) > 0xFFFFFFFF:
            raise ValueError(f"partition {name} is too large")
        crc = zlib.crc32(payload) & 0xFFFFFFFF
        PART_ENTRY.pack_into(
            header,
            64 + index * PART_ENTRY.size,
            part["name"].encode("ascii"),
            part["extra"],
            cursor,
            len(payload),
            crc,
            part["flag"],
        )
        output_parts.append(payload)
        cursor += len(payload)

    if cursor - SODK_HEADER_SIZE > 0xFFFFFFFF:
        raise ValueError("SODK payload is too large")
    header[8:40] = version_bytes.ljust(32, b"\0")
    struct.pack_into("<I", header, 44, cursor - SODK_HEADER_SIZE)
    struct.pack_into("<I", header, 4, zlib.crc32(header[8:]) & 0xFFFFFFFF)
    return bytes(header) + b"".join(output_parts)


def extract_sodk(input_path: Path, output_dir: Path) -> dict:
    parsed = parse_sodk(input_path)
    output_dir.mkdir(parents=True, exist_ok=True)
    for part in parsed["partitions"]:
        (output_dir / f"{part['name']}.bin").write_bytes(part["data"])
    return parsed


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    inspect = sub.add_parser("inspect", help="validate and describe a SODK image")
    inspect.add_argument("firmware", type=Path)

    extract = sub.add_parser("extract", help="extract all SODK partitions")
    extract.add_argument("firmware", type=Path)
    extract.add_argument("--output-dir", type=Path, required=True)

    args = parser.parse_args(argv)
    if args.command == "inspect":
        parsed = parse_sodk(args.firmware)
        print(f"file={args.firmware} version={parsed['version']} size={len(parsed['data'])}")
        for part in parsed["partitions"]:
            print(
                f"{part['name']:8s} offset={part['offset']:#x} size={part['size']:#x} "
                f"crc={part['crc']:#010x} sha256={sha256(part['data'])}"
            )
    elif args.command == "extract":
        parsed = extract_sodk(args.firmware, args.output_dir)
        print(f"extracted {len(parsed['partitions'])} partitions to {args.output_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
