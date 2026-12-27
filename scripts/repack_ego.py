#!/usr/bin/env python3
"""Repack the official QooCam EGO firmware with the egomod custom filesystem."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys

from ego_image import rebuild_sodk, sha256


ROOT = Path(__file__).resolve().parent.parent
DEFAULT_VENDOR = ROOT / "vendor" / "update_v3.0.17.ego"
DEFAULT_CUSTOM_TREE = ROOT / "build" / "custom"
DEFAULT_BUILD_DIR = ROOT / "build"
DEFAULT_OUTPUT = ROOT / "firmware" / "update_debug_v3.0.17.6.ego"
FW_VERSION = "v3.0.17.6"

LEB_SIZE = 126976
MAX_LEBS = 638
MOD_CUSTOM_MAX_LEBS = 403
# A 4 MiB UBIFS journal keeps the modified image inside the original 403-LEB volume.
UBIFS_JOURNAL_BYTES = 4 * 1024 * 1024

# usb_f_uvc.ko builds the Camera Terminal bmControls bitmap inside
# uvc_alloc_inst(). The stock bytes are [0x02, 0x00, 0x00] (AE mode only).
# Set D5 (UVC_CT_FOCUS_ABSOLUTE_CONTROL) to expose V4L2_CID_FOCUS_ABSOLUTE.
UVC_KMOD_PATH = Path("modules/4.9.227/usb_f_uvc.ko")
UVC_KMOD_BMCONTROLS_OFF = 0x109C
UVC_KMOD_BMCONTROLS_ORIG = bytes.fromhex("00000302")
UVC_KMOD_BMCONTROLS_PATCHED = bytes.fromhex("00000322")

NEW_KANDAO_INIT = """#!/bin/sh
echo 0 > /proc/mi_modules/mi_sys/debug_level

# Copy default egomod.conf to /data if missing or still on older defaults
if [ ! -e /data/egomod.conf ] || ! grep -q "egomod_conf_v9" /data/egomod.conf; then
    if [ -e /customer/bin/egomod_default.conf ]; then
        cp /customer/bin/egomod_default.conf /data/egomod.conf
    fi
fi

# Live dev override paths in /data/egomod_dev/ (allows hot-updating .so/.sh over USB without reflashing)
LIB_CARDV=/customer/lib/libegomod_cardv.so
LIB_EAGLE=/customer/lib/libegomod_eagle.so
SH_POWER=/customer/bin/egomod_power.sh
SH_DIAG=/customer/bin/egomod_diag.sh
[ -x /data/egomod_dev/libegomod_cardv.so ] && LIB_CARDV=/data/egomod_dev/libegomod_cardv.so
[ -x /data/egomod_dev/libegomod_eagle.so ] && LIB_EAGLE=/data/egomod_dev/libegomod_eagle.so
[ -x /data/egomod_dev/egomod_power.sh ]    && SH_POWER=/data/egomod_dev/egomod_power.sh
[ -x /data/egomod_dev/egomod_diag.sh ]     && SH_DIAG=/data/egomod_dev/egomod_diag.sh

# Emergency bypass: place an empty file named "egomod_disable" on SD card root or /data
if [ -e /mnt/mmc/egomod_disable ] || [ -e /data/egomod_disable ]; then
    kd_configable_startup.sh /data/logcfg.ini cardv /customer/bin/default.ini &
    kd_configable_startup.sh /data/logcfg.ini eagle &
else
    LD_PRELOAD=$LIB_CARDV kd_configable_startup.sh /data/logcfg.ini cardv /customer/bin/default.ini &
    LD_PRELOAD=$LIB_EAGLE kd_configable_startup.sh /data/logcfg.ini eagle &
    if [ -x "$SH_POWER" ]; then
        "$SH_POWER" &
    fi
fi

wait_rec.sh
if [ -e /customer/wifi/rcInsDriver.sh ]; then
\t/customer/wifi/rcInsDriver.sh &
fi;

# USB RNDIS Live Debug Daemon (192.168.22.10, telnet port 2323 passwordless root)
# (disable by placing an empty file /mnt/mmc/egomod_usb_normal on SD card)
if [ -x /customer/bin/egomod_usb_debug.sh ]; then
    /customer/bin/egomod_usb_debug.sh &
fi

# Hardware power/thermal/pipeline profiler -> /mnt/mmc/egomod_diag.txt
# (skip by placing an empty file /mnt/mmc/egomod_nodiag on SD card)
if [ -x "$SH_DIAG" ]; then
    "$SH_DIAG" &
fi
"""

def tree_manifest(root: Path) -> dict[str, dict]:
    manifest: dict[str, dict] = {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        st = path.lstat()
        mode = stat.S_IMODE(st.st_mode)
        if stat.S_ISLNK(st.st_mode):
            manifest[rel] = {"type": "symlink", "target": os.readlink(path)}
        elif stat.S_ISDIR(st.st_mode):
            manifest[rel] = {"type": "dir", "mode": mode}
        elif stat.S_ISREG(st.st_mode):
            manifest[rel] = {
                "type": "file",
                "mode": mode,
                "size": st.st_size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            }
        else:
            raise ValueError(f"unsupported file type in custom tree: {rel}")
    return manifest


def assert_original_metadata_preserved(original: dict[str, dict], stage: Path) -> None:
    current = tree_manifest(stage)
    for rel, expected in original.items():
        if rel not in current:
            raise RuntimeError(f"original custom entry disappeared: {rel}")
        actual = current[rel]
        if actual["type"] != expected["type"]:
            raise RuntimeError(f"original custom entry changed type: {rel}")
        if expected["type"] != "symlink" and actual["mode"] != expected["mode"]:
            raise RuntimeError(
                f"original custom metadata changed for {rel}: "
                f"{actual['mode']:o} != {expected['mode']:o}"
            )
        if expected["type"] == "symlink" and actual["target"] != expected["target"]:
            raise RuntimeError(f"original custom symlink target changed: {rel}")


def patch_eagle_usb(stage_dir: Path) -> None:
    usb_sh = stage_dir / "bin" / "eagle_usb.sh"
    if not usb_sh.exists():
        raise RuntimeError("official custom tree is missing bin/eagle_usb.sh")

    usb_txt = usb_sh.read_text(encoding="utf-8")
    guard = "\t[ ! -e /mnt/mmc/egomod_usb_normal ] && [ ! -e /data/egomod_usb_normal ] && return 0\n"
    for fn_hdr in ["enable_msdc()\n{\n", "enable_uvc()\n{\n", "disable_rndis()\n{\n", "disable_udc()\n{\n", "uninit_usb()\n{\n"]:
        if fn_hdr in usb_txt:
            usb_txt = usb_txt.replace(fn_hdr, fn_hdr + guard, 1)

    usb_txt = usb_txt.replace(
        'echo -e "333333\\n666666\\n1000000" > ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/streaming/mjpeg/default/${UVC_FRAME_HEIGHT}p/dwFrameInterval',
        'echo -e "83333\\n166666\\n333333\\n666666\\n1000000" > ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/streaming/mjpeg/default/${UVC_FRAME_HEIGHT}p/dwFrameInterval',
    )
    usb_txt = usb_txt.replace(
        'echo -e "166666\\n333333\\n1000000" > ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/streaming/framebase/h264/${UVC_FRAME_HEIGHT}p/dwFrameInterval',
        'echo -e "83333\\n166666\\n333333\\n1000000" > ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/streaming/framebase/h264/${UVC_FRAME_HEIGHT}p/dwFrameInterval',
    )
    usb_txt = usb_txt.replace(
        '\t\t\tconfig_frame_mjpeg 3840 1080 333333 1\n',
        '\t\t\tconfig_frame_mjpeg 3840 1080 333333 1\n'
        '\t\t\tconfig_frame_mjpeg 2560 720 83333 2\n'
        '\t\t\tconfig_frame_mjpeg 1920 540 83333 3\n'
        '\t\t\tconfig_frame_mjpeg 1280 360 83333 4\n',
    )
    usb_txt = usb_txt.replace(
        '\t\t\tconfig_frame_h264 3840 1080 333333 1\n',
        '\t\t\tconfig_frame_h264 3840 1080 333333 1\n'
        '\t\t\tconfig_frame_h264 2560 720 83333 2\n'
        '\t\t\tconfig_frame_h264 1920 540 83333 3\n'
        '\t\t\tconfig_frame_h264 1280 360 83333 4\n',
    )
    usb_txt = usb_txt.replace(
        '\t\t\tconfig_frame_h264 3840 1080 166666 1\n',
        '\t\t\tconfig_frame_h264 3840 1080 166666 1\n'
        '\t\t\tconfig_frame_h264 2560 720 83333 2\n'
        '\t\t\tconfig_frame_h264 1920 540 83333 3\n'
        '\t\t\tconfig_frame_h264 1280 360 83333 4\n',
    )

    usb_txt = usb_txt.replace(
        "config_uvc()\n{\n",
        "# egomod: trim whitespace so an empty UDC file is not mistaken for a bound gadget\n"
        "usb_udc_is_bound()\n"
        "{\n"
        "\t[ -n \"$(cat ${USB_DEVICE_DIR}/UDC 2>/dev/null)\" ]\n"
        "}\n\n"
        "config_uvc()\n{\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "/bFrameIndex\n",
        "/bFrameIndex 2>/dev/null || true\n",
    )
    usb_txt = usb_txt.replace(
        "    ln -s ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/header/default ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/class/fs/default\n",
        "    [ -L ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/class/fs/default ] || ln -s ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/header/default ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/class/fs/default\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "    ln -s ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/header/default ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/class/ss/default\n",
        "    [ -L ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/class/ss/default ] || ln -s ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/header/default ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX}/control/class/ss/default\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "uninit_usb()\n{\n" + guard + '\techo "" > ${USB_DEVICE_DIR}/UDC\n    rm ${USB_CONFIGS_DIR}/*.instance*\n',
        "uninit_usb()\n{\n" + guard
        + "\tusb_udc_is_bound && echo \"\" > ${USB_DEVICE_DIR}/UDC 2>/dev/null || true\n"
        + "\tsleep 1\n"
        + "\trm -f ${USB_CONFIGS_DIR}/*.instance* 2>/dev/null || true\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "\tln -s ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX} ${USB_CONFIGS_DIR}/uvc.instance${UVC_STREAM_INDEX}\n",
        "\t[ -L ${USB_CONFIGS_DIR}/uvc.instance${UVC_STREAM_INDEX} ] || ln -s ${USB_FUNCTIONS_DIR}/uvc.instance${UVC_STREAM_INDEX} ${USB_CONFIGS_DIR}/uvc.instance${UVC_STREAM_INDEX}\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "\tln -s ${USB_FUNCTIONS_DIR}/mass_storage.instance0 ${USB_CONFIGS_DIR}/mass_storage.instance0\n",
        "\t[ -L ${USB_CONFIGS_DIR}/mass_storage.instance0 ] || ln -s ${USB_FUNCTIONS_DIR}/mass_storage.instance0 ${USB_CONFIGS_DIR}/mass_storage.instance0\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "disable_udc()\n{\n" + guard + "\techo \"\" > ${USB_DEVICE_DIR}/UDC\n",
        "disable_udc()\n{\n" + guard
        + "\tusb_udc_is_bound && echo \"\" > ${USB_DEVICE_DIR}/UDC 2>/dev/null || true\n",
        1,
    )
    usb_txt = usb_txt.replace(
        "enable_udc()\n{\n",
        "enable_udc()\n{\n\tusb_udc_is_bound && return 0\n",
        1,
    )
    required = [
        "egomod_usb_normal",
        "dwFrameInterval",
        "83333\\n166666\\n333333\\n666666\\n1000000",
        "config_frame_mjpeg 2560 720 83333 2",
        "config_frame_h264 2560 720 83333 2",
        "usb_udc_is_bound()",
        "usb_udc_is_bound && echo \"\" > ${USB_DEVICE_DIR}/UDC 2>/dev/null || true",
        "\tsleep 1\n",
        "usb_udc_is_bound && return 0",
    ]
    if "cleanup_uvc_formats" in usb_txt or "EGOMOD_UVC_EXISTED" in usb_txt:
        raise RuntimeError("eagle_usb.sh still contains UVC configfs reuse workaround")
    missing = [item for item in required if item not in usb_txt]
    if missing:
        raise RuntimeError(f"eagle_usb.sh patch verification failed: {missing}")

    usb_sh.write_text(usb_txt, encoding="utf-8", newline="\n")
    os.chmod(usb_sh, 0o775)


def patch_uvc_module(stage_dir: Path) -> None:
    module = stage_dir / UVC_KMOD_PATH
    if not module.is_file():
        raise RuntimeError(f"official custom tree is missing {UVC_KMOD_PATH}")

    data = bytearray(module.read_bytes())
    off = UVC_KMOD_BMCONTROLS_OFF
    original = bytes(data[off:off + len(UVC_KMOD_BMCONTROLS_ORIG)])
    if original != UVC_KMOD_BMCONTROLS_ORIG:
        raise RuntimeError(
            f"unexpected usb_f_uvc Camera Terminal bmControls bytes at {off:#x}: "
            f"{original.hex()}"
        )
    data[off:off + len(UVC_KMOD_BMCONTROLS_PATCHED)] = UVC_KMOD_BMCONTROLS_PATCHED
    module.write_bytes(data)
    module.chmod(0o775)


def patch_wifi_init(stage_dir: Path) -> None:
    rc_wifi = stage_dir / "wifi" / "rcInsDriver.sh"
    if not rc_wifi.exists():
        raise RuntimeError("official custom tree is missing wifi/rcInsDriver.sh")
    rc_txt = rc_wifi.read_text(encoding="utf-8")
    if '\nNETEN="ON"\n' in rc_txt:
        rc_txt = rc_txt.replace(
            '\nNETEN="ON"\n',
            '\n# egomod: respect nvconf WiFi menu setting instead of forcing ON\n[ -z "$NETEN" ] && NETEN="OFF"\n',
        )
    elif "# egomod: respect nvconf WiFi menu setting" not in rc_txt:
        raise RuntimeError("unexpected wifi/rcInsDriver.sh content")
    rc_wifi.write_text(rc_txt, encoding="utf-8", newline="\n")
    os.chmod(rc_wifi, 0o755)


def install_overlay(stage_dir: Path, build_dir: Path) -> None:
    files = [
        (build_dir / "libegomod_eagle.so", stage_dir / "lib" / "libegomod_eagle.so", 0o755),
        (build_dir / "libegomod_cardv.so", stage_dir / "lib" / "libegomod_cardv.so", 0o755),
        (ROOT / "deploy" / "egomod.conf", stage_dir / "bin" / "egomod_default.conf", 0o644),
        (ROOT / "deploy" / "egomod_diag.sh", stage_dir / "bin" / "egomod_diag.sh", 0o755),
        (ROOT / "deploy" / "egomod_power.sh", stage_dir / "bin" / "egomod_power.sh", 0o755),
        (ROOT / "deploy" / "egomod_usb_debug.sh", stage_dir / "bin" / "egomod_usb_debug.sh", 0o755),
    ]
    for source, target, mode in files:
        if not source.is_file():
            raise FileNotFoundError(f"missing overlay input: {source}")
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
        target.chmod(mode)

    init_path = stage_dir / "kandao_init.sh"
    init_path.write_text(NEW_KANDAO_INIT, encoding="utf-8", newline="\n")
    init_path.chmod(0o755)


def verify_critical_permissions(stage_dir: Path) -> None:
    expected = {
        "start.sh": 0o755,
        "kandao_init.sh": 0o755,
        "bin/eagle": 0o775,
        "bin/cardv": 0o775,
        "bin/kd_configable_startup.sh": 0o775,
        "bin/eagle_usb.sh": 0o775,
        "wifi/rcInsDriver.sh": 0o755,
        "bin/egomod_diag.sh": 0o755,
        "bin/egomod_power.sh": 0o755,
        "bin/egomod_usb_debug.sh": 0o755,
        "bin/egomod_default.conf": 0o644,
        "lib/libegomod_eagle.so": 0o755,
        "lib/libegomod_cardv.so": 0o755,
    }
    for rel, mode in expected.items():
        path = stage_dir / rel
        if not path.is_file():
            raise RuntimeError(f"required custom file is missing: {rel}")
        actual = stat.S_IMODE(path.stat().st_mode)
        if actual != mode:
            raise RuntimeError(f"{rel} mode is {actual:o}, expected {mode:o}")


def build_ubifs(stage_dir: Path, image_path: Path) -> None:
    image_path.parent.mkdir(parents=True, exist_ok=True)
    if image_path.exists():
        image_path.unlink()
    subprocess.run(
        [
            "mkfs.ubifs",
            "-r",
            str(stage_dir),
            "-o",
            str(image_path),
            "-m",
            "2048",
            "-e",
            str(LEB_SIZE),
            "-c",
            str(MAX_LEBS),
            "-x",
            "lzo",
            "-j",
            str(UBIFS_JOURNAL_BYTES),
            "--squash-uids",
        ],
        check=True,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vendor", type=Path, default=DEFAULT_VENDOR)
    parser.add_argument("--custom-tree", type=Path, default=DEFAULT_CUSTOM_TREE)
    parser.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD_DIR)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--manifest", type=Path, default=DEFAULT_BUILD_DIR / "custom_manifest.json")
    args = parser.parse_args(argv)

    if not args.custom_tree.is_dir():
        raise SystemExit(f"custom tree not found: {args.custom_tree}")
    if not args.vendor.is_file():
        raise SystemExit(f"vendor firmware not found: {args.vendor}")

    stage_dir = args.build_dir / "custom_stage"
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    shutil.copytree(args.custom_tree, stage_dir, symlinks=True)

    source_manifest = tree_manifest(stage_dir)
    patch_eagle_usb(stage_dir)
    patch_uvc_module(stage_dir)
    patch_wifi_init(stage_dir)
    install_overlay(stage_dir, args.build_dir)
    verify_critical_permissions(stage_dir)
    assert_original_metadata_preserved(source_manifest, stage_dir)

    final_manifest = tree_manifest(stage_dir)
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(
        json.dumps(final_manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )

    custom_image = args.build_dir / "custom_mod.bin"
    build_ubifs(stage_dir, custom_image)
    custom_data = custom_image.read_bytes()
    if len(custom_data) % LEB_SIZE:
        raise RuntimeError(f"custom UBIFS image is not LEB aligned: {len(custom_data)}")
    custom_lebs = len(custom_data) // LEB_SIZE
    if custom_lebs > MOD_CUSTOM_MAX_LEBS:
        raise RuntimeError(
            f"custom image needs {custom_lebs} LEBs, exceeds rescue capacity {MOD_CUSTOM_MAX_LEBS}"
        )

    firmware = rebuild_sodk(args.vendor, {"custom": custom_data}, FW_VERSION)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(firmware)

    for name in ("libegomod_eagle.so", "libegomod_cardv.so"):
        shutil.copy2(args.build_dir / name, args.output.parent / name)

    print(f"staged custom entries: {len(final_manifest)}")
    print(f"custom UBIFS: {len(custom_data)} bytes ({custom_lebs} LEBs)")
    print(f"firmware: {args.output} ({len(firmware)} bytes)")
    print(f"firmware sha256: {sha256(firmware)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
