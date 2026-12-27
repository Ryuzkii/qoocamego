#!/usr/bin/env python3
"""Verify the generated rescue SD files and their embedded initramfs."""

from __future__ import annotations

import argparse
import gzip
from pathlib import Path
import subprocess
import sys
import tempfile

from build_rescue import (
    BUSYBOX_APPLETS,
    EXPECTED_CUSTOM_SHA256,
    EXPECTED_ENV_SHA256,
    EXPECTED_ROOTFS700_SHA256,
    EXPECTED_UBOOT_SHA256,
    INITRD_OFFSET,
    KERNEL_OFFSET,
    ROOTFS_WINDOW_SIZE,
    SD_MODULES,
    SCRIPT_SIZE,
    UBI_APPLETS,
    VENDOR_SHA256,
    make_env_image,
    patch_uboot,
    required_volume_size,
)
from ego_image import parse_sodk, sha256


ROOT = Path(__file__).resolve().parent.parent


def parse_cpio(data: bytes) -> dict[str, tuple[int, bytes]]:
    cursor = 0
    entries: dict[str, tuple[int, bytes]] = {}
    while True:
        if data[cursor : cursor + 6] != b"070701":
            raise ValueError(f"invalid CPIO header at {cursor:#x}")
        values = [int(data[cursor + 6 + i * 8 : cursor + 14 + i * 8], 16) for i in range(13)]
        mode = values[1]
        size = values[6]
        name_size = values[11]
        name_start = cursor + 110
        name = data[name_start : name_start + name_size - 1].decode("utf-8")
        cursor = (name_start + name_size + 3) & ~3
        payload = data[cursor : cursor + size]
        cursor = (cursor + size + 3) & ~3
        if name == "TRAILER!!!":
            break
        entries[name] = (mode, payload)
    return entries


def verify_sha256sums(directory: Path) -> None:
    manifest = directory / "SHA256SUMS"
    if not manifest.is_file():
        raise RuntimeError("rescue SHA256SUMS is missing")
    listed: set[str] = set()
    for line in manifest.read_text(encoding="ascii").splitlines():
        expected, name = line.split("  ", 1)
        if name in listed:
            raise RuntimeError(f"duplicate rescue checksum entry: {name}")
        listed.add(name)
        actual = sha256((directory / name).read_bytes())
        if actual != expected:
            raise RuntimeError(f"rescue checksum mismatch for {name}")
    actual_files = {path.name for path in directory.iterdir() if path.name != "SHA256SUMS"}
    if listed != actual_files:
        raise RuntimeError(
            f"rescue SHA256SUMS file set mismatch: listed={sorted(listed)} actual={sorted(actual_files)}"
        )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vendor", type=Path, default=ROOT / "vendor" / "update_v3.0.17.ego")
    parser.add_argument("--rescue-dir", type=Path, default=ROOT / "rescue" / "sd-files")
    parser.add_argument("--script", type=Path, default=ROOT / "rescue" / "recovery-script.txt")
    parser.add_argument("--rootfs-tree", type=Path, default=ROOT / "build" / "rootfs")
    args = parser.parse_args(argv)

    vendor_data = args.vendor.read_bytes()
    if sha256(vendor_data) != VENDOR_SHA256:
        raise RuntimeError("vendor firmware SHA-256 mismatch")
    vendor = parse_sodk(args.vendor)
    official = vendor["by_name"]

    expected_uboot = patch_uboot(official["u-boot"]["data"])
    expected_env = make_env_image()
    expected_rootfs700 = official["rootfs"]["data"] + bytes(
        ROOTFS_WINDOW_SIZE - len(official["rootfs"]["data"])
    )

    files = {
        "UBOOT": expected_uboot,
        "ENV0NEW.BIN": expected_env,
        "ROOTFS700.BIN": expected_rootfs700,
        "CUSTOM.BIN": official["custom"]["data"],
    }
    for name, expected in files.items():
        actual = (args.rescue_dir / name).read_bytes()
        if actual != expected:
            raise RuntimeError(f"rescue file mismatch: {name}")

    if sha256(expected_uboot) != EXPECTED_UBOOT_SHA256:
        raise RuntimeError("patched U-Boot hash mismatch")
    if sha256(expected_env) != EXPECTED_ENV_SHA256:
        raise RuntimeError("patched environment hash mismatch")
    if sha256(expected_rootfs700) != EXPECTED_ROOTFS700_SHA256:
        raise RuntimeError("padded rootfs hash mismatch")
    if sha256(official["custom"]["data"]) != EXPECTED_CUSTOM_SHA256:
        raise RuntimeError("official custom hash mismatch")

    aliases = (
        "SigmastarUpgradeSD.bin",
        "SigmastarUpgrade.bin",
        "SigmastarUpgradeSD_SSC8838G.bin",
        "Update.eagle",
        "update.eagle",
        "auto_update.txt",
    )
    package = (args.rescue_dir / "SigmastarUpgradeSD.bin").read_bytes()
    for alias in aliases[1:]:
        if (args.rescue_dir / alias).read_bytes() != package:
            raise RuntimeError(f"rescue package alias mismatch: {alias}")

    script = args.script.read_bytes()
    if len(script) > SCRIPT_SIZE or package[: len(script)] != script:
        raise RuntimeError("rescue package does not begin with recovery-script.txt")
    script_text = script.decode("ascii")
    for required in (
        "nand erase 0xdc0000 0x700000",
        "nand write.e 0x21000000 0xdc0000 0x700000",
        "nand erase 0x380000 0x20000",
        "nand write.e 0x22000000 0x380000 0x20000",
        "bootm 0x23000000",
    ):
        if required not in script_text:
            raise RuntimeError(f"rescue script is missing command: {required}")
    for forbidden in ("nand erase 0x2c0000", "nand erase 0x320000", "nand erase 0x3c0000"):
        if forbidden in script_text:
            raise RuntimeError(f"rescue script unexpectedly writes protected partition: {forbidden}")

    kernel = official["kernel"]["data"]
    if package[KERNEL_OFFSET : KERNEL_OFFSET + len(kernel)] != kernel:
        raise RuntimeError("rescue package kernel payload mismatch")
    initrd_window = package[INITRD_OFFSET : INITRD_OFFSET + ROOTFS_WINDOW_SIZE]
    cpio_data = gzip.decompress(initrd_window)
    initrd_gz = gzip.compress(cpio_data, compresslevel=9, mtime=0)
    if initrd_window != initrd_gz.ljust(ROOTFS_WINDOW_SIZE, b"\0"):
        raise RuntimeError("rescue initrd window is not deterministic gzip plus zero padding")
    if package[-24:-16] != b"12345678" or package[-16:] != package[:16]:
        raise RuntimeError("rescue package trailer is invalid")

    cpio = parse_cpio(cpio_data)
    required_entries = [
        "init",
        "bin/busybox",
        "sbin/mdev",
        "sbin/insmod",
        "sbin/poweroff",
        "lib/ld-linux-armhf.so.3",
        "lib/libc.so.6",
        "lib/libm.so.6",
        "dev/console",
        "dev/null",
    ]
    required_entries.extend(f"modules/{module}" for module in SD_MODULES)
    for applet in BUSYBOX_APPLETS:
        directory = "sbin" if applet in {"insmod", "poweroff", "reboot"} else "bin"
        required_entries.append(f"{directory}/{applet}")
    required_entries.extend(f"usr/sbin/{applet}" for applet in UBI_APPLETS)
    missing = [name for name in required_entries if name not in cpio]
    if missing:
        raise RuntimeError(f"rescue initramfs is missing entries: {missing}")
    if not (cpio["init"][0] & 0o111):
        raise RuntimeError("rescue init script is not executable")

    init_script = cpio["init"][1].decode("ascii")
    volume_size, volume_lebs = required_volume_size()
    for required in (
        "RESCUE_STATUS=$status",
        "/usr/sbin/ubirmvol /dev/ubi2 -n 0",
        f"/usr/sbin/ubimkvol /dev/ubi2 -n 0 -N customer -s {volume_size}",
        "/usr/sbin/ubiupdatevol /dev/ubi2_0 /mnt/mmc/CUSTOM.BIN",
        "check_mode /mnt/customer/start.sh 755",
        "check_sha /mnt/customer/bin/eagle",
    ):
        if required not in init_script:
            raise RuntimeError(f"rescue init script is missing validation: {required}")
    if "nand erase" in init_script or "nand write" in init_script:
        raise RuntimeError("rescue initramfs unexpectedly writes NAND")

    with tempfile.NamedTemporaryFile("w", suffix="-rescue-init.sh", encoding="ascii") as handle:
        handle.write(init_script)
        handle.flush()
        subprocess.run(
            [
                "qemu-arm",
                "-L",
                str(args.rootfs_tree),
                str(args.rootfs_tree / "bin" / "busybox"),
                "sh",
                "-n",
                handle.name,
            ],
            check=True,
        )

    verify_sha256sums(args.rescue_dir)
    print(f"rescue verified: {args.rescue_dir}")
    print(f"package sha256={sha256(package)} size={len(package)}")
    print(f"initramfs gzip={len(initrd_gz)} cpio={len(cpio_data)}")
    print(f"customer volume target={volume_size} bytes ({volume_lebs} LEBs)")
    print(f"initramfs entries={len(cpio)} all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
