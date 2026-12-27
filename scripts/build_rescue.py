#!/usr/bin/env python3
"""Build the self-contained QooCam EGO SD rescue card files."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import lzma
import math
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zlib

from ego_image import parse_sodk, sha256


ROOT = Path(__file__).resolve().parent.parent
VENDOR_FW = ROOT / "vendor" / "update_v3.0.17.ego"
ROOTFS_TREE = ROOT / "build" / "rootfs"
CUSTOM_TREE = ROOT / "build" / "custom"
MOD_FIRMWARE = ROOT / "firmware" / "update_debug_v3.0.17.6.ego"
OUT_DIR = ROOT / "rescue" / "sd-files"
SCRIPT_OUT = ROOT / "rescue" / "recovery-script.txt"

VENDOR_SHA256 = "b090e6d24a623b83ddf8821a09f8a876d1038a12ff64ca70f2ddbf6e3ca44ea1"
EXPECTED_UBOOT_SHA256 = "2a7e27c643df31dcd76e243008fc9845a1fc68a8f6d54fa0fdd1646228f42d26"
EXPECTED_ENV_SHA256 = "ce1a48e2b26b36a401e5c49e3beda0ec96eaf4eaeead2052208497f237037af5"
EXPECTED_ROOTFS700_SHA256 = "78e25e868151737f9436fc7b6df387ef0c93f27b3f866a69efa2b064b038057d"
EXPECTED_CUSTOM_SHA256 = "94ad08b5fc2de371b551fad306a82b4b055a4035b4d23b35a1dea8bbc9b3daca"

SCRIPT_SIZE = 0x4000
ALIGN = 0x1000
KERNEL_OFFSET = SCRIPT_SIZE
INITRD_OFFSET = 0x254000
KERNEL_LOAD_ADDR = 0x23000000
INITRD_LOAD_ADDR = 0x21000000
ENV_LOAD_ADDR = 0x22000000
ENV_OFFSET = 0x380000
ENV_SIZE = 0x20000
ROOTFS_OFFSET = 0xDC0000
ROOTFS_WINDOW_SIZE = 0x700000
LEB_SIZE = 126976
MIN_CUSTOM_LEBS = 403
MAX_CUSTOM_LEBS = 403

MTD_PARTS = (
    "mtdparts=nand0:768k@1280k(IPL0),384k(IPL_CUST0),384k(IPL_CUST1),"
    "384k(UBOOT0),384k(UBOOT1),256k(ENV0),5m(KERNEL),5m(RECOVERY),7m(rootfs),"
    "0x20000(KEY_CUST),0x500000(MISC),0x800000(ubi0),0x1600000(ubi1),-(ubi2)"
)

ENV_VARIABLES = [
    "SdUpgradeImage=update.eagle",
    "baudrate=115200",
    "bootargs=ubi.mtd=ubi0,2048 rootfstype=ramfs initrd=0x21000000,0x700000 "
    "LX_MEM=0x3ffe0000 mma_heap=mma_heap_name0,miu=0,sz=0x1F000000 "
    "mma_memblock_remove=1 cma=2M@0x23800000 "
    "mmap_reserved=fb,miu=0,sz=0x800000,max_start_off=0x3F000000,max_end_off=0x3F800000 "
    f"loglevel=3 {MTD_PARTS}",
    "bootcmd=bootlogo 0 0 0 0; nand read.e 0x22000000 KERNEL 0x400000; "
    "nand read.e 0x21000000 rootfs 0x700000; bootm 0x22000000;"
    "nand read.e 0x22000000 RECOVERY 0x400000; "
    "nand read.e 0x21000000 rootfs 0x700000; bootm 0x22000000",
    "bootdelay=0",
    "filesize=80000",
    "initrd_block=110",
    "initrd_high=0x21000000",
    "initrd_size=58fb44",
    "mtddevname=IPL0",
    "mtddevnum=0",
    "mtdids=nand0=nand0",
    f"mtdparts={MTD_PARTS}",
    "partition=nand0,0",
    "stderr=serial",
    "stdin=serial",
    "stdout=serial",
    "usb_folder=images",
]

SD_MODULES = ["fat.ko", "vfat.ko", "mmc_core.ko", "mmc_block.ko", "kdrv_sdmmc.ko"]

BUSYBOX_APPLETS = [
    "[",
    "cat",
    "cmp",
    "cp",
    "dd",
    "dmesg",
    "echo",
    "false",
    "insmod",
    "ls",
    "mkdir",
    "mknod",
    "mount",
    "mountpoint",
    "poweroff",
    "reboot",
    "sha256sum",
    "sh",
    "sleep",
    "stat",
    "sync",
    "true",
    "umount",
]

UBI_APPLETS = ["ubiattach", "ubidetach", "ubimkvol", "ubirmvol", "ubiupdatevol"]


def align(value: int, boundary: int) -> int:
    return (value + boundary - 1) & ~(boundary - 1)


def make_env_image() -> bytes:
    payload = b"".join(item.encode("ascii") + b"\0" for item in ENV_VARIABLES) + b"\0"
    if len(payload) > ENV_SIZE - 4:
        raise ValueError("U-Boot environment exceeds 128 KiB")
    image = bytearray(ENV_SIZE)
    image[4 : 4 + len(payload)] = payload
    struct.pack_into("<I", image, 0, zlib.crc32(image[4:]) & 0xFFFFFFFF)
    return bytes(image)


def patch_uboot(original_image: bytes) -> bytes:
    header = bytearray(original_image[:64])
    if header[:4] != b"\x27\x05\x19\x56" or original_image[64:69] != b"\xfd7zXZ":
        raise ValueError("unexpected official U-Boot image format")
    unpacked = bytearray(lzma.decompress(original_image[64:]))
    if len(unpacked) != 750868:
        raise ValueError(f"unexpected U-Boot size: {len(unpacked)}")
    if unpacked[0x1490:0x1494] != bytes.fromhex("b10000eb"):
        raise ValueError("unexpected U-Boot boot command call site")

    # Replace the bootcmd call with the sdstar command handler.
    unpacked[0x1490:0x1494] = bytes.fromhex("1b4c00eb")
    compressed = lzma.compress(
        unpacked, format=lzma.FORMAT_XZ,
        check=lzma.CHECK_CRC64, preset=6
    )

    header[4:8] = b"\0\0\0\0"
    header[12:16] = struct.pack(">I", len(compressed))
    header[24:28] = struct.pack(">I", zlib.crc32(compressed) & 0xFFFFFFFF)
    header[4:8] = struct.pack(">I", zlib.crc32(header) & 0xFFFFFFFF)
    return bytes(header) + compressed


def build_rescue_script(kernel_size: int) -> str:
    lines = [
        "# QooCam EGO v3.0.17 single-pass rescue package",
        "bootframebuffer progressbar 5",
        f"fatload mmc 0 0x21000000 ROOTFS700.BIN 0x{ROOTFS_WINDOW_SIZE:x} 0",
        f"nand erase 0x{ROOTFS_OFFSET:x} 0x{ROOTFS_WINDOW_SIZE:x}",
        f"nand write.e 0x21000000 0x{ROOTFS_OFFSET:x} 0x{ROOTFS_WINDOW_SIZE:x}",
        "bootframebuffer progressbar 25",
        f"fatload mmc 0 0x{ENV_LOAD_ADDR:x} ENV0NEW.BIN 0x{ENV_SIZE:x} 0",
        f"nand erase 0x{ENV_OFFSET:x} 0x{ENV_SIZE:x}",
        f"nand write.e 0x{ENV_LOAD_ADDR:x} 0x{ENV_OFFSET:x} 0x{ENV_SIZE:x}",
        "bootframebuffer progressbar 40",
        f"fatload mmc 0 0x{KERNEL_LOAD_ADDR:x} $(SdUpgradeImage) 0x{kernel_size:x} 0x{KERNEL_OFFSET:x}",
        f"fatload mmc 0 0x{INITRD_LOAD_ADDR:x} $(SdUpgradeImage) 0x{ROOTFS_WINDOW_SIZE:x} 0x{INITRD_OFFSET:x}",
        "fatrm mmc 0 UBOOT",
        "fatrm mmc 0 SigmastarUpgradeSD.bin",
        "fatrm mmc 0 SigmastarUpgrade.bin",
        "fatrm mmc 0 SigmastarUpgradeSD_SSC8838G.bin",
        "fatrm mmc 0 Update.eagle",
        "fatrm mmc 0 update.eagle",
        "fatrm mmc 0 auto_update.txt",
        "bootframebuffer progressbar 60",
        f"bootm 0x{KERNEL_LOAD_ADDR:x}",
        "% <- this is end of script symbol",
    ]
    return "\n".join(lines) + "\n"


def build_package(kernel: bytes, initrd_window: bytes, script: str) -> bytes:
    script_bytes = script.encode("ascii")
    if len(script_bytes) > SCRIPT_SIZE:
        raise ValueError("sdstar script exceeds 16 KiB")
    package = bytearray(script_bytes.ljust(SCRIPT_SIZE, b"\xff"))
    if len(package) != KERNEL_OFFSET:
        raise AssertionError("kernel offset mismatch")
    package.extend(kernel)
    package.extend(b"\xff" * (align(len(package), ALIGN) - len(package)))
    if len(package) != INITRD_OFFSET:
        raise AssertionError((hex(len(package)), hex(INITRD_OFFSET)))
    package.extend(initrd_window)
    package.extend(b"\xff" * (align(len(package), ALIGN) - len(package)))
    package.extend(b"12345678")
    package.extend(package[:16])
    return bytes(package)


def cpio_entry(
    name: str,
    mode: int,
    data: bytes = b"",
    ino: int = 1,
    nlink: int = 1,
    rdevmajor: int = 0,
    rdevminor: int = 0,
) -> bytes:
    name_b = name.encode("utf-8") + b"\0"
    fields = [
        ino,
        mode,
        0,
        0,
        nlink,
        0,
        len(data),
        0,
        0,
        rdevmajor,
        rdevminor,
        len(name_b),
        0,
    ]
    header = b"070701" + b"".join(f"{value:08x}".encode() for value in fields)
    out = bytearray(header)
    out.extend(name_b)
    out.extend(b"\0" * ((-len(out)) % 4))
    out.extend(data)
    out.extend(b"\0" * ((-len(out)) % 4))
    return bytes(out)


def make_cpio(root: Path) -> bytes:
    entries: list[tuple[str, os.stat_result, bytes | None]] = []
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        blob = None
        if not path.is_symlink():
            blob = path.read_bytes() if path.is_file() else None
        entries.append((rel, path.lstat(), blob))

    out = bytearray()
    ino = 1
    for name, st, blob in entries:
        if stat.S_ISDIR(st.st_mode):
            out.extend(cpio_entry(name, 0o040755, b"", ino, 2))
        elif stat.S_ISLNK(st.st_mode):
            target = os.readlink(root / name).encode("utf-8")
            out.extend(cpio_entry(name, 0o120777, target, ino, 1))
        elif stat.S_ISREG(st.st_mode):
            mode = 0o100755 if st.st_mode & 0o111 else 0o100644
            out.extend(cpio_entry(name, mode, blob or b"", ino, 1))
        else:
            raise ValueError(f"unsupported file type in initramfs: {name}")
        ino += 1

    out.extend(cpio_entry("dev/console", 0o020600, b"", ino, 1, 5, 1))
    ino += 1
    out.extend(cpio_entry("dev/null", 0o020666, b"", ino, 1, 1, 3))
    ino += 1
    out.extend(cpio_entry("TRAILER!!!", 0, b"", ino, 1))
    return bytes(out)


def critical_file_hashes(custom_tree: Path) -> dict[str, str]:
    paths = {
        "start.sh": "start.sh",
        "kandao_init.sh": "kandao_init.sh",
        "bin/eagle": "bin/eagle",
        "bin/cardv": "bin/cardv",
    }
    result = {}
    for key, rel in paths.items():
        path = custom_tree / rel
        if not path.is_file():
            raise FileNotFoundError(f"missing stock custom file: {rel}")
        result[key] = hashlib.sha256(path.read_bytes()).hexdigest()
    return result


def build_init_script(volume_size: int, volume_lebs: int, hashes: dict[str, str]) -> str:
    return f"""#!/bin/sh
export PATH=/bin:/sbin:/usr/sbin:/usr/bin

mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs devtmpfs /dev 2>/dev/null || mount -t tmpfs tmpfs /dev 2>/dev/null
mkdir -p /dev/pts /tmp /mnt/mmc /mnt/data /mnt/customer
mount -t devpts devpts /dev/pts 2>/dev/null
mount -t tmpfs tmpfs /tmp 2>/dev/null

status=PASS

ensure_ubi_nodes() {{
    [ -c /dev/ubi_ctrl ] || mknod /dev/ubi_ctrl c 10 60 2>/dev/null
    for node in /sys/class/ubi/ubi*; do
        [ -d "$node" ] || continue
        name=${{node##*/}}
        dev=$(cat "$node/dev" 2>/dev/null)
        [ -n "$dev" ] || continue
        major=${{dev%:*}}
        minor=${{dev#*:}}
        [ -c "/dev/$name" ] || mknod "/dev/$name" c "$major" "$minor" 2>/dev/null
    done
}}

wait_for_node() {{
    wanted=$1
    i=0
    while [ "$i" -lt 10 ]; do
        mdev -s 2>/dev/null
        ensure_ubi_nodes
        [ -e "$wanted" ] && return 0
        sleep 1
        i=$((i + 1))
    done
    return 1
}}

check_mode() {{
    actual=$(stat -c '%a' "$1" 2>/dev/null)
    echo "mode $1=$actual (expected $2)"
    if [ "$actual" != "$2" ]; then
        echo "MODE_FAIL $1"
        status=FAIL
    fi
}}

check_sha() {{
    digest=$(sha256sum "$1" 2>/dev/null)
    digest=${{digest%% *}}
    echo "sha256 $1=$digest (expected $2)"
    if [ "$digest" != "$2" ]; then
        echo "SHA256_FAIL $1"
        status=FAIL
    fi
}}

for module in fat vfat mmc_core mmc_block kdrv_sdmmc; do
    insmod "/modules/$module.ko" 2>/dev/null
done
echo /sbin/mdev > /proc/sys/kernel/hotplug 2>/dev/null
mdev -s 2>/dev/null
sleep 3
mdev -s 2>/dev/null

mounted=0
for dev in /dev/mmcblk0p1 /dev/mmcblk0; do
    if [ -b "$dev" ]; then
        mount -t vfat -o rw "$dev" /mnt/mmc 2>/dev/null
        if mountpoint -q /mnt/mmc; then
            mounted=1
            break
        fi
    fi
done

if [ "$mounted" != "1" ]; then
    sleep 3
    poweroff -f 2>/dev/null
    while true; do sleep 60; done
fi

OUT=/mnt/mmc/RESCUE-LOG.TXT
{{
    echo "=== QooCam EGO single-pass rescue ==="
    echo "uptime: $(cat /proc/uptime 2>/dev/null)"
    echo "--- cmdline ---"
    cat /proc/cmdline 2>&1
    echo "--- kernel ---"
    cat /proc/version 2>&1
    echo "--- partitions ---"
    cat /proc/partitions 2>&1
}} > "$OUT" 2>&1

echo "--- verify U-Boot NAND writes ---" >> "$OUT"
dd if=/dev/mtd5 of=/mnt/mmc/VERIFY-ENV0.BIN bs=4096 count=64 >> "$OUT" 2>&1
dd_rc=$?
echo "dd ENV0 rc=$dd_rc" >> "$OUT"
cmp /mnt/mmc/VERIFY-ENV0.BIN /mnt/mmc/ENV0NEW.BIN >> "$OUT" 2>&1
cmp_rc=$?
echo "cmp ENV0 rc=$cmp_rc" >> "$OUT"
[ "$dd_rc" = "0" ] && [ "$cmp_rc" = "0" ] || status=FAIL

dd if=/dev/mtd8 of=/mnt/mmc/VERIFY-ROOTFS.BIN bs=4096 count=1792 >> "$OUT" 2>&1
dd_rc=$?
echo "dd ROOTFS rc=$dd_rc" >> "$OUT"
cmp /mnt/mmc/VERIFY-ROOTFS.BIN /mnt/mmc/ROOTFS700.BIN >> "$OUT" 2>&1
cmp_rc=$?
echo "cmp ROOTFS rc=$cmp_rc" >> "$OUT"
[ "$dd_rc" = "0" ] && [ "$cmp_rc" = "0" ] || status=FAIL
sync

echo "--- UBI1 read-only check ---" >> "$OUT"
/usr/sbin/ubiattach -m 12 -d 1 /dev/ubi_ctrl >> "$OUT" 2>&1
echo "ubiattach mtd12 rc=$?" >> "$OUT"
wait_for_node /dev/ubi1_0
if [ -c /dev/ubi1_0 ]; then
    mount -t ubifs -o ro /dev/ubi1_0 /mnt/data >> "$OUT" 2>&1
    rc=$?
    echo "mount /dev/ubi1_0 rc=$rc" >> "$OUT"
    if [ "$rc" = "0" ]; then
        ls -la /mnt/data >> "$OUT" 2>&1
        stat -c '%A %a %u:%g %s %n' /mnt/data/logcfg.ini >> "$OUT" 2>&1
        umount /mnt/data 2>/dev/null
    else
        status=FAIL
    fi
else
    echo "UBI1 device node missing" >> "$OUT"
    status=FAIL
fi

echo "--- UBI2 customer volume rebuild ---" >> "$OUT"
/usr/sbin/ubiattach -m 13 -d 2 /dev/ubi_ctrl >> "$OUT" 2>&1
echo "ubiattach mtd13 rc=$?" >> "$OUT"
mdev -s 2>/dev/null
ensure_ubi_nodes

if [ -c /dev/ubi2_0 ]; then
    echo "removing existing customer volume" >> "$OUT"
    /usr/sbin/ubirmvol /dev/ubi2 -n 0 >> "$OUT" 2>&1
    echo "ubirmvol rc=$?" >> "$OUT"
    sleep 1
    mdev -s 2>/dev/null
    ensure_ubi_nodes
fi

/usr/sbin/ubimkvol /dev/ubi2 -n 0 -N customer -s {volume_size} >> "$OUT" 2>&1
mkvol_rc=$?
echo "ubimkvol rc=$mkvol_rc size={volume_size} lebs={volume_lebs}" >> "$OUT"
[ "$mkvol_rc" = "0" ] || status=FAIL
wait_for_node /dev/ubi2_0

if [ -c /dev/ubi2_0 ]; then
    customer_bytes=$(cat /sys/class/ubi/ubi2_0/data_bytes 2>/dev/null)
    echo "customer_bytes=$customer_bytes expected={volume_size}" >> "$OUT"
    [ "$customer_bytes" = "{volume_size}" ] || status=FAIL

    /usr/sbin/ubiupdatevol /dev/ubi2_0 /mnt/mmc/CUSTOM.BIN >> "$OUT" 2>&1
    update_rc=$?
    echo "ubiupdatevol rc=$update_rc" >> "$OUT"
    [ "$update_rc" = "0" ] || status=FAIL
    sync

    mount -t ubifs -o ro /dev/ubi2_0 /mnt/customer >> "$OUT" 2>&1
    mount_rc=$?
    echo "mount /dev/ubi2_0 rc=$mount_rc" >> "$OUT"
    if [ "$mount_rc" = "0" ]; then
        stat -c '%A %a %u:%g %s %n' \
            /mnt/customer/start.sh \
            /mnt/customer/kandao_init.sh \
            /mnt/customer/bin/eagle \
            /mnt/customer/bin/cardv \
            /mnt/customer/bin/kd_configable_startup.sh >> "$OUT" 2>&1

        check_mode /mnt/customer/start.sh 755
        check_mode /mnt/customer/kandao_init.sh 755
        check_mode /mnt/customer/bin/eagle 775
        check_mode /mnt/customer/bin/cardv 775
        check_mode /mnt/customer/bin/kd_configable_startup.sh 775

        check_sha /mnt/customer/start.sh {hashes['start.sh']}
        check_sha /mnt/customer/kandao_init.sh {hashes['kandao_init.sh']}
        check_sha /mnt/customer/bin/eagle {hashes['bin/eagle']}
        check_sha /mnt/customer/bin/cardv {hashes['bin/cardv']}
        umount /mnt/customer 2>/dev/null
    else
        status=FAIL
    fi
else
    echo "UBI2 customer device node missing" >> "$OUT"
    status=FAIL
fi

/usr/sbin/ubidetach -d 1 /dev/ubi_ctrl >> "$OUT" 2>&1
/usr/sbin/ubidetach -d 2 /dev/ubi_ctrl >> "$OUT" 2>&1

echo "RESCUE_STATUS=$status" >> "$OUT"
sync

umount /mnt/data 2>/dev/null
umount /mnt/customer 2>/dev/null
umount /mnt/mmc 2>/dev/null
sync
sleep 5
poweroff -f 2>/dev/null
"""


def build_initramfs(rootfs_tree: Path, custom_tree: Path, init_script: str) -> tuple[bytes, bytes]:
    with tempfile.TemporaryDirectory(prefix="qoocamego-rescue-initramfs.") as tmp:
        root = Path(tmp)
        for directory in (
            "bin", "sbin", "usr/sbin", "lib", "etc", "dev", "proc", "sys", "tmp",
            "mnt/mmc", "modules",
        ):
            (root / directory).mkdir(parents=True, exist_ok=True)

        busybox = rootfs_tree / "bin" / "busybox"
        if not busybox.is_file():
            raise FileNotFoundError(f"stock BusyBox not found: {busybox}")
        shutil.copy2(busybox, root / "bin" / "busybox")

        for applet in BUSYBOX_APPLETS:
            if applet in {"insmod", "poweroff", "reboot"}:
                target = root / "sbin" / applet
            else:
                target = root / "bin" / applet
            target.symlink_to(os.path.relpath(root / "bin" / "busybox", target.parent))
        (root / "sbin" / "mdev").symlink_to("../bin/busybox")
        for applet in UBI_APPLETS:
            target = root / "usr" / "sbin" / applet
            target.symlink_to(os.path.relpath(root / "bin" / "busybox", target.parent))

        for source_name, link_name in (
            ("ld-2.30.so", "ld-linux-armhf.so.3"),
            ("libc-2.30.so", "libc.so.6"),
            ("libm-2.30.so", "libm.so.6"),
        ):
            source = rootfs_tree / "lib" / source_name
            if not source.is_file():
                raise FileNotFoundError(f"camera rootfs library not found: {source}")
            shutil.copy2(source, root / "lib" / source_name)
            (root / "lib" / link_name).symlink_to(source_name)

        for module in SD_MODULES:
            source = custom_tree / "modules" / "4.9.227" / module
            if not source.is_file():
                raise FileNotFoundError(f"camera kernel module not found: {source}")
            shutil.copy2(source, root / "modules" / module)

        (root / "etc" / "mtab").write_text("", encoding="ascii")
        init_path = root / "init"
        init_path.write_text(init_script, encoding="ascii", newline="\n")
        init_path.chmod(0o755)

        cpio = make_cpio(root)
        gz = gzip.compress(cpio, compresslevel=9, mtime=0)
        return cpio, gz


def required_volume_size() -> tuple[int, int]:
    required_lebs = MIN_CUSTOM_LEBS
    if MOD_FIRMWARE.is_file():
        parsed = parse_sodk(MOD_FIRMWARE)
        modified_custom_size = parsed["by_name"]["custom"]["size"]
        required_lebs = max(required_lebs, math.ceil(modified_custom_size / LEB_SIZE))
    if required_lebs > MAX_CUSTOM_LEBS:
        raise RuntimeError(
            f"required customer volume {required_lebs} LEBs exceeds safe limit {MAX_CUSTOM_LEBS}"
        )
    return required_lebs * LEB_SIZE, required_lebs


def write_sha256sums(directory: Path, names: list[str]) -> None:
    lines = []
    for name in sorted(names):
        lines.append(f"{sha256((directory / name).read_bytes())}  {name}")
    (directory / "SHA256SUMS").write_text("\n".join(lines) + "\n", encoding="ascii")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vendor", type=Path, default=VENDOR_FW)
    parser.add_argument("--rootfs-tree", type=Path, default=ROOTFS_TREE)
    parser.add_argument("--custom-tree", type=Path, default=CUSTOM_TREE)
    parser.add_argument("--output-dir", type=Path, default=OUT_DIR)
    parser.add_argument("--script-output", type=Path, default=SCRIPT_OUT)
    args = parser.parse_args(argv)

    vendor_data = args.vendor.read_bytes()
    if sha256(vendor_data) != VENDOR_SHA256:
        raise SystemExit("vendor firmware SHA-256 does not match the supported v3.0.17 image")
    parsed = parse_sodk(args.vendor)
    parts = parsed["by_name"]

    kernel = parts["kernel"]["data"]
    rootfs = parts["rootfs"]["data"]
    custom = parts["custom"]["data"]
    uboot = parts["u-boot"]["data"]
    if len(kernel) != 0x24F6A4 or len(rootfs) != 0x59124C:
        raise RuntimeError("unexpected official kernel or rootfs size")

    rootfs700 = rootfs + bytes(ROOTFS_WINDOW_SIZE - len(rootfs))
    env0new = make_env_image()
    patched_uboot = patch_uboot(uboot)

    if sha256(rootfs700) != EXPECTED_ROOTFS700_SHA256:
        raise RuntimeError("padded rootfs SHA-256 mismatch")
    if sha256(env0new) != EXPECTED_ENV_SHA256:
        raise RuntimeError("patched U-Boot environment SHA-256 mismatch")
    if sha256(patched_uboot) != EXPECTED_UBOOT_SHA256:
        raise RuntimeError("patched U-Boot SHA-256 mismatch")
    if sha256(custom) != EXPECTED_CUSTOM_SHA256:
        raise RuntimeError("official custom SHA-256 mismatch")

    volume_size, volume_lebs = required_volume_size()
    hashes = critical_file_hashes(args.custom_tree)
    init_script = build_init_script(volume_size, volume_lebs, hashes)
    cpio, initrd_gz = build_initramfs(args.rootfs_tree, args.custom_tree, init_script)
    if len(initrd_gz) > ROOTFS_WINDOW_SIZE:
        raise RuntimeError("rescue initramfs exceeds the 7 MiB initrd window")
    initrd_window = initrd_gz.ljust(ROOTFS_WINDOW_SIZE, b"\0")

    script = build_rescue_script(len(kernel))
    package = build_package(kernel, initrd_window, script)

    args.output_dir.mkdir(parents=True, exist_ok=True)
    files = {
        "CUSTOM.BIN": custom,
        "ENV0NEW.BIN": env0new,
        "ROOTFS700.BIN": rootfs700,
        "UBOOT": patched_uboot,
        "SigmastarUpgradeSD.bin": package,
        "SigmastarUpgrade.bin": package,
        "SigmastarUpgradeSD_SSC8838G.bin": package,
        "Update.eagle": package,
        "update.eagle": package,
        "auto_update.txt": package,
    }
    for name, data in files.items():
        (args.output_dir / name).write_bytes(data)
    args.script_output.parent.mkdir(parents=True, exist_ok=True)
    args.script_output.write_text(script, encoding="ascii", newline="\n")
    write_sha256sums(args.output_dir, list(files))

    print(f"patched U-Boot: {len(patched_uboot)} bytes sha256={sha256(patched_uboot)}")
    print(f"rescue package: {len(package)} bytes sha256={sha256(package)}")
    print(f"initramfs: cpio={len(cpio)} gzip={len(initrd_gz)}")
    print(f"customer volume: {volume_size} bytes ({volume_lebs} LEBs)")
    print(f"output directory: {args.output_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
