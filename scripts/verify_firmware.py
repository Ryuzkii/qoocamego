#!/usr/bin/env python3
"""Verify the final SODK firmware and re-extract its custom UBIFS permissions."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import stat
import subprocess
import sys

from ego_image import parse_sodk, sha256
from repack_ego import (
    LEB_SIZE,
    MOD_CUSTOM_MAX_LEBS,
    UVC_KMOD_BMCONTROLS_OFF,
    UVC_KMOD_BMCONTROLS_PATCHED,
    UVC_KMOD_PATH,
    tree_manifest,
)


ROOT = Path(__file__).resolve().parent.parent


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--firmware",
        type=Path,
        default=ROOT / "firmware" / "update_debug_v3.0.17.6.ego",
    )
    parser.add_argument(
        "--vendor",
        type=Path,
        default=ROOT / "vendor" / "update_v3.0.17.ego",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        default=ROOT / "build" / "custom_manifest.json",
    )
    parser.add_argument(
        "--verify-dir",
        type=Path,
        default=ROOT / "build" / "verify",
    )
    args = parser.parse_args(argv)

    final = parse_sodk(args.firmware)
    vendor = parse_sodk(args.vendor)
    if final["version"] != "v3.0.17.6":
        raise RuntimeError(f"unexpected firmware version: {final['version']}")

    final_parts = final["by_name"]
    vendor_parts = vendor["by_name"]
    for name in ("u-boot", "kernel", "rootfs"):
        if final_parts[name]["data"] != vendor_parts[name]["data"]:
            raise RuntimeError(f"{name} partition differs from official v3.0.17")

    custom = final_parts["custom"]["data"]
    if len(custom) % LEB_SIZE:
        raise RuntimeError("custom partition is not LEB aligned")
    lebs = len(custom) // LEB_SIZE
    if lebs > MOD_CUSTOM_MAX_LEBS:
        raise RuntimeError(f"custom partition uses {lebs} LEBs, exceeds {MOD_CUSTOM_MAX_LEBS}")

    modified_custom = ROOT / "build" / "custom_mod.bin"
    if modified_custom.is_file() and modified_custom.read_bytes() != custom:
        raise RuntimeError("firmware custom partition differs from build/custom_mod.bin")

    if args.verify_dir.exists():
        shutil.rmtree(args.verify_dir)
    extracted_tree = args.verify_dir / "custom_tree"
    extracted_tree.mkdir(parents=True)
    custom_file = args.verify_dir / "custom_final.bin"
    custom_file.write_bytes(custom)

    subprocess.run(
        ["ubireader_extract_files", "-k", "-o", str(extracted_tree), str(custom_file)],
        check=True,
    )

    expected = tree_manifest_from_json(args.manifest)
    actual = tree_manifest(extracted_tree)
    if actual != expected:
        missing = sorted(set(expected) - set(actual))
        extra = sorted(set(actual) - set(expected))
        changed = sorted(
            name for name in set(expected) & set(actual) if expected[name] != actual[name]
        )
        raise RuntimeError(
            f"re-extracted custom tree mismatch: missing={missing[:10]} "
            f"extra={extra[:10]} changed={changed[:10]}"
        )

    critical = {
        "start.sh": 0o755,
        "kandao_init.sh": 0o755,
        "bin/eagle": 0o775,
        "bin/cardv": 0o775,
        "bin/kd_configable_startup.sh": 0o775,
        "bin/eagle_usb.sh": 0o775,
        "lib/libegomod_eagle.so": 0o755,
        "lib/libegomod_cardv.so": 0o755,
    }
    for rel, mode in critical.items():
        actual_mode = stat.S_IMODE((extracted_tree / rel).stat().st_mode)
        if actual_mode != mode:
            raise RuntimeError(f"{rel} mode is {actual_mode:o}, expected {mode:o}")

    uvc_module = (extracted_tree / UVC_KMOD_PATH).read_bytes()
    actual_bmcontrols = bytes(uvc_module[
        UVC_KMOD_BMCONTROLS_OFF:
        UVC_KMOD_BMCONTROLS_OFF + len(UVC_KMOD_BMCONTROLS_PATCHED)
    ])
    if actual_bmcontrols != UVC_KMOD_BMCONTROLS_PATCHED:
        raise RuntimeError(
            "usb_f_uvc Camera Terminal focus bitmap was not patched: "
            f"{actual_bmcontrols.hex()}"
        )

    print(f"firmware verified: {args.firmware}")
    print(f"firmware size={len(final['data'])} sha256={sha256(final['data'])}")
    print(f"custom UBIFS: {len(custom)} bytes ({lebs} LEBs)")
    print(f"custom tree verified: {len(actual)} entries, all modes and hashes preserved")
    print("usb_f_uvc Camera Terminal bmControls: "
          f"{actual_bmcontrols.hex()} (Focus Absolute exposed)")
    for rel, mode in critical.items():
        print(f"  {mode:o} {rel}")
    return 0


def tree_manifest_from_json(path: Path) -> dict[str, dict]:
    import json

    if not path.is_file():
        raise FileNotFoundError(f"custom manifest not found: {path}")
    return json.loads(path.read_text(encoding="utf-8"))


if __name__ == "__main__":
    sys.exit(main())
