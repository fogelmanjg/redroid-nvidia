#!/bin/bash
# build-driver.sh -- build nvidia-vaapi-driver (VA-API on top of NVDEC) with the patches in patches/.
# Only our daemon uses the result, from its own folder: the system's driver is left alone.
#
# Output: ./nvidia_drv_video.so (next to this script).
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
VERSION=v0.0.18
COMMIT=982ba1c2464b9cea5a4403df8f2c5a351ca21394
REPO="${NVIDIA_VAAPI_DRIVER_REPO:-https://github.com/elFarto/nvidia-vaapi-driver.git}"

die() { echo "build-driver: $*" >&2; exit 1; }

for t in gcc git meson ninja pkg-config; do command -v "$t" >/dev/null || die "missing build tool: $t"; done
# Without gstreamer-codecparsers the driver builds, but without VP9.
for p in libva egl libdrm ffnvcodec gstreamer-codecparsers-1.0; do
    pkg-config --exists "$p" || die "missing dev lib: $p"
done

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
git -c advice.detachedHead=false clone -q --depth 1 --branch "$VERSION" "$REPO" "$work/src"
actual="$(git -C "$work/src" rev-parse HEAD)"
[ "$actual" = "$COMMIT" ] || die "$VERSION is at $actual, expected $COMMIT"
for p in "$HERE"/patches/*.patch; do git -C "$work/src" apply "$p" || die "$p does not apply"; done

meson setup "$work/build" "$work/src" --buildtype=release >"$work/log" 2>&1 \
    && ninja -C "$work/build" nvidia_drv_video.so >>"$work/log" 2>&1 \
    || { tail -20 "$work/log" >&2; die "the build failed"; }
cp "$work/build/nvidia_drv_video.so" "$HERE/nvidia_drv_video.so"
echo "build-driver: done -> $HERE/nvidia_drv_video.so"
