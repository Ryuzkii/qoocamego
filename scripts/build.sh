#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
IMAGE="qoocamego-builder:latest"

if ! command -v docker >/dev/null 2>&1; then
    echo "error: Docker is required to build the firmware" >&2
    exit 1
fi

echo "==> Building reproducible builder image"
docker build -t "$IMAGE" "$ROOT/docker"

echo "==> Building firmware and rescue artifacts"
docker run --rm \
    -e "HOST_UID=$(id -u)" \
    -e "HOST_GID=$(id -g)" \
    -v "$ROOT:/work" \
    -w /work \
    "$IMAGE" \
    /work/scripts/build_inside.sh

echo "==> Artifacts ready"
echo "  $ROOT/firmware/update_debug_v3.0.17.6.ego"
echo "  $ROOT/rescue/sd-files/"
