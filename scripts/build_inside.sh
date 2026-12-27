#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

if [[ "$(id -u)" -ne 0 ]]; then
    echo "error: run scripts/build.sh, which executes this script as root inside Docker" >&2
    exit 1
fi

chown_outputs() {
    if [[ "${HOST_UID:-}" =~ ^[0-9]+$ && "${HOST_GID:-}" =~ ^[0-9]+$ ]]; then
        chown -R "$HOST_UID:$HOST_GID" \
            "$ROOT/build" "$ROOT/firmware" "$ROOT/rescue/sd-files"
    fi
}
trap chown_outputs EXIT

echo "==> Checking build dependencies"
for tool in arm-linux-gnueabihf-gcc arm-linux-gnueabihf-readelf gzip cpio mkfs.ubifs \
            qemu-arm ubireader_extract_files python3; do
    command -v "$tool" >/dev/null || { echo "missing build tool: $tool" >&2; exit 1; }
done

echo "==> Cleaning generated build directories"
python3 - <<'PY'
from pathlib import Path
import shutil
root = Path("build")
for name in ("stock", "rootfs", "custom", "custom_stage", "verify"):
    path = root / name
    if path.exists():
        shutil.rmtree(path)
PY
mkdir -p build/stock build/rootfs build/custom build/verify firmware rescue/sd-files

echo "==> Extracting official SODK v3.0.17 firmware"
python3 scripts/ego_image.py extract vendor/update_v3.0.17.ego --output-dir build/stock
python3 scripts/ego_image.py inspect vendor/update_v3.0.17.ego

echo "==> Extracting stock rootfs and custom UBIFS with permissions preserved"
(
    cd build/rootfs
    gzip -dc ../stock/rootfs.bin | cpio -idmu --no-absolute-filenames --quiet
)
ubireader_extract_files -k -o build/custom build/stock/custom.bin

python3 - <<'PY'
from pathlib import Path
import stat
checks = {
    Path("build/rootfs/bin/busybox"): 0o755,
    Path("build/rootfs/lib/ld-2.30.so"): 0o755,
    Path("build/rootfs/lib/libc-2.30.so"): 0o755,
    Path("build/custom/start.sh"): 0o755,
    Path("build/custom/kandao_init.sh"): 0o755,
    Path("build/custom/bin/eagle"): 0o775,
    Path("build/custom/bin/cardv"): 0o775,
}
for path, expected in checks.items():
    actual = stat.S_IMODE(path.stat().st_mode)
    if actual != expected:
        raise RuntimeError(f"{path} mode is {actual:o}, expected {expected:o}")
    print(f"  {actual:o} {path}")
PY

python3 scripts/check_cardv_symbols.py build/custom/bin/cardv
python3 scripts/check_eagle_symbols.py build/custom/bin/eagle

CC=arm-linux-gnueabihf-gcc
CAM_LIB="$ROOT/build/rootfs/lib"
CFLAGS="-O2 -mcpu=cortex-a7 -mthumb -mfloat-abi=hard -mfpu=vfpv3 -fno-stack-protector -fPIC -Wall -Wextra"
CAM_LINK_LIBS="$CAM_LIB/libdl.so.2 $CAM_LIB/libpthread.so.0 $CAM_LIB/libm.so.6 $CAM_LIB/libc.so.6 $CAM_LIB/ld-linux-armhf.so.3 $CAM_LIB/libgcc_s.so.1"

echo "==> Building libegomod_eagle.so"
$CC $CFLAGS -c src/thumb_hook.c   -o build/thumb_hook.o
$CC $CFLAGS -c src/focus_mod.c    -o build/focus_mod.o
$CC $CFLAGS -c src/zoom_mod.c     -o build/zoom_mod.o
$CC $CFLAGS -c src/video_mod.c    -o build/video_mod.o
$CC $CFLAGS -c src/power_mod.c    -o build/power_mod.o
$CC $CFLAGS -c src/egomod_eagle.c -o build/egomod_eagle.o
$CC -shared -nostdlib -Wl,-soname,libegomod_eagle.so \
    -Wl,-rpath-link,"$CAM_LIB" \
    build/thumb_hook.o build/focus_mod.o build/zoom_mod.o build/video_mod.o build/power_mod.o build/egomod_eagle.o \
    $CAM_LINK_LIBS -o build/libegomod_eagle.so

echo "==> Building libegomod_cardv.so"
$CC $CFLAGS -c src/egomod_cardv.c -o build/egomod_cardv.o
$CC -shared -nostdlib -Wl,-soname,libegomod_cardv.so \
    -Wl,-rpath-link,"$CAM_LIB" \
    build/thumb_hook.o build/egomod_cardv.o $CAM_LINK_LIBS \
    -o build/libegomod_cardv.so

echo "==> Checking ELF symbol versions"
python3 scripts/check_elf.py build/libegomod_eagle.so build/libegomod_cardv.so

echo "==> Building ARMv7 hook test against camera glibc 2.30"
$CC $CFLAGS -fno-PIE -no-pie -nodefaultlibs \
    tests/test_arm_hooks.c src/thumb_hook.c \
    -Wl,-rpath-link,"$CAM_LIB" -Wl,--dynamic-linker=/lib/ld-linux-armhf.so.3 \
    $CAM_LINK_LIBS -o build/test_arm_hooks

echo "==> Running ARMv7 tests under QEMU"
qemu-arm -L "$ROOT/build/rootfs" ./build/test_arm_hooks

echo "==> Repacking modified firmware"
python3 scripts/repack_ego.py

echo "==> Re-extracting final firmware and verifying every mode and hash"
python3 scripts/verify_firmware.py

echo "==> Building single-pass SD rescue files"
python3 scripts/build_rescue.py
python3 scripts/verify_rescue.py

echo "==> Writing checksums"
(
    cd firmware
    sha256sum \
        update_debug_v3.0.17.6.ego \
        libegomod_eagle.so \
        libegomod_cardv.so > SHA256SUMS
)

echo "==> Build complete"
ls -lh firmware
ls -lh rescue/sd-files
