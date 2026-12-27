#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
SD_FILES="$ROOT/rescue/sd-files"

usage() {
    cat <<'EOF'
Usage: sudo ./rescue/prepare_sd.sh --yes /dev/sdX

This erases the entire selected SD card, creates an MBR active FAT32 partition
with type 0x0c, and copies every verified file from rescue/sd-files/ to its root.
EOF
}

if [[ "${1:-}" == "--help" || "${1:-}" == "-h" ]]; then
    usage
    exit 0
fi
if [[ "${1:-}" != "--yes" || $# -ne 2 ]]; then
    usage
    exit 2
fi

device=$(readlink -f "$2")
if [[ ! -b "$device" ]]; then
    echo "error: not a block device: $2" >&2
    exit 1
fi
if [[ ! "$device" =~ ^/dev/(mmcblk[0-9]+|sd[a-z]+)$ ]]; then
    echo "error: refusing non-SD/USB style whole-disk device: $device" >&2
    exit 1
fi
if [[ "$(lsblk -dn -o TYPE "$device")" != "disk" ]]; then
    echo "error: specify the whole disk, not a partition: $device" >&2
    exit 1
fi
if lsblk -nr -o MOUNTPOINT "$device" | grep -q '[^[:space:]]'; then
    echo "error: unmount every partition on $device before running this script" >&2
    lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$device" >&2
    exit 1
fi

for tool in sfdisk partprobe mkfs.vfat sha256sum lsblk blockdev python3; do
    command -v "$tool" >/dev/null || { echo "missing tool: $tool" >&2; exit 1; }
done

(cd "$SD_FILES" && sha256sum -c SHA256SUMS)

source_bytes=$(du -sb "$SD_FILES" | awk '{print $1}')
device_bytes=$(blockdev --getsize64 "$device")
required_bytes=$((source_bytes + 16 * 1024 * 1024))
if [[ "$device_bytes" -lt "$required_bytes" ]]; then
    echo "error: $device has $device_bytes bytes, need at least $required_bytes" >&2
    exit 1
fi

echo "==> Erasing and partitioning $device as active MBR FAT32 (type 0x0c)"
printf 'label: dos\nstart=2048, type=c, bootable\n' | \
    sfdisk --quiet --wipe always "$device"
partprobe "$device" || true
if command -v udevadm >/dev/null 2>&1; then
    udevadm settle --timeout=10 || true
fi
sleep 1

python3 - "$device" <<'PY'
from pathlib import Path
import sys

with Path(sys.argv[1]).open("rb") as handle:
    mbr = handle.read(512)
entry = mbr[446:462]
if mbr[510:512] != b"\x55\xaa":
    raise SystemExit("error: MBR signature was not written")
if entry[0] != 0x80:
    raise SystemExit(f"error: partition boot flag is {entry[0]:#04x}, expected 0x80")
if entry[4] != 0x0C:
    raise SystemExit(f"error: partition type is {entry[4]:#04x}, expected 0x0c")
print("MBR verified: bootable=0x80 type=0x0c")
PY

partition=$(lsblk -nr -o PATH,TYPE "$device" | awk '$2 == "part" {print $1; exit}')
if [[ -z "$partition" || ! -b "$partition" ]]; then
    echo "error: FAT32 partition was not created" >&2
    exit 1
fi

echo "==> Formatting $partition as FAT32"
mkfs.vfat -F 32 -n EGORECOVER "$partition"

mount_dir=$(mktemp -d)
cleanup() {
    if mountpoint -q "$mount_dir" 2>/dev/null; then
        umount "$mount_dir" || true
    fi
    rmdir "$mount_dir" 2>/dev/null || true
}
trap cleanup EXIT

mount -t vfat -o rw,flush "$partition" "$mount_dir"
cp "$SD_FILES"/* "$mount_dir"/
sync
(cd "$mount_dir" && sha256sum -c SHA256SUMS)
sync
umount "$mount_dir"
rmdir "$mount_dir"
trap - EXIT
sync

echo "==> Wrote verified rescue files to $partition"
lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$device"
echo "Rescue card is ready. Eject it safely before inserting it into the camera."
