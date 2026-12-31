#!/bin/bash
# install.sh -- install the host-side VA-API decode daemon (nvdec) on an NVIDIA box.
# Builds it from redroid-hwenc, installs the binary + systemd unit, enables and starts it.
# Run as root (needs apt, /opt, and systemd). See docs/DECODE-HOST-DAEMON.md.
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
PREFIX=/opt/redroid-nvidia/vaapi-daemon
UNIT=/etc/systemd/system/vaapi-daemon.service

[ "$(id -u)" = 0 ] || { echo "install: run as root (sudo)" >&2; exit 1; }

echo "install: dependencies"
if command -v apt-get >/dev/null; then
    apt-get update -qq || true
    apt-get install -y gcc make pkg-config libva-dev libavcodec-dev libavutil-dev \
        libdrm-dev libgbm-dev libegl-dev
    apt-get install -y git meson ninja-build libffmpeg-nvenc-dev libgstreamer-plugins-bad1.0-dev \
        || echo "install: could not install what the NVDEC driver needs to build" >&2
else
    echo "install: non-apt host -- install gcc make pkg-config and the -dev libs for"
    echo "         libva libva-drm gbm egl libdrm libavcodec libavutil yourself, then re-run." >&2
fi

echo "install: build"
"$HERE/build.sh"

echo "install: place binary -> $PREFIX/daemon"
mkdir -p "$PREFIX"
install -m 0755 "$HERE/daemon" "$PREFIX/daemon"

# The daemon looks here first and in the system's folders next (see the unit), so a host where this
# can't be built still decodes with its nvidia-vaapi-driver package.
echo "install: NVDEC driver -> $PREFIX/dri"
if "$HERE/build-driver.sh"; then
    mkdir -p "$PREFIX/dri"
    install -m 0644 "$HERE/nvidia_drv_video.so" "$PREFIX/dri/.new"
    mv "$PREFIX/dri/.new" "$PREFIX/dri/nvidia_drv_video.so"
else
    rm -rf "$PREFIX/dri"
    echo "install: using the system's nvidia-vaapi-driver, VP9 will show small differences" >&2
fi

echo "install: systemd unit -> $UNIT"
install -m 0644 "$HERE/vaapi-daemon.service" "$UNIT"
systemctl daemon-reload
systemctl enable --now vaapi-daemon.service

sleep 2
echo "install: status"
systemctl is-active vaapi-daemon.service || true
journalctl -u vaapi-daemon.service --no-pager 2>/dev/null | grep -E 'hwdec:|Listening' | tail -2 || true
echo "install: done. Enable 'nvdec' on an instance in the forge; it will adopt this daemon."
