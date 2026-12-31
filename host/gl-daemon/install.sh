#!/bin/bash
# install.sh -- install the host-side GL renderer daemon (gl-nvidia) as a systemd service.
# Installs the prebuilt binaries of patches/virglrenderer-gl/bin, or those of the directory given
# as the first argument. Run as root. Restarting the daemon drops the GL connection of running
# gl-nvidia instances: stop them first. See docs/GL-NVIDIA.md.
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${1:-$HERE/../../patches/virglrenderer-gl/bin}"
PREFIX=/opt/redroid-nvidia/gl-daemon
UNIT=gl-nvidia-daemon.service

[ "$(id -u)" = 0 ] || { echo "install: run as root (sudo)" >&2; exit 1; }
for f in virgl_test_server libvirglrenderer.so.1.11.0; do
    [ -f "$SRC/$f" ] || { echo "install: $SRC/$f is missing" >&2; exit 1; }
done

mkdir -p "$PREFIX"
install -m 0755 "$SRC/virgl_test_server" "$PREFIX/virgl_test_server"
install -m 0644 "$SRC/libvirglrenderer.so.1.11.0" "$PREFIX/libvirglrenderer.so.1.11.0"
ln -sfn libvirglrenderer.so.1.11.0 "$PREFIX/libvirglrenderer.so.1"

if LD_LIBRARY_PATH="$PREFIX" ldd "$PREFIX/virgl_test_server" | grep 'not found'; then
    echo "install: the libraries above are missing on this host (Debian: libepoxy0 libgbm1 libdrm2 libx11-6)" >&2
    exit 1
fi

install -m 0644 "$HERE/$UNIT" "/etc/systemd/system/$UNIT"
systemctl daemon-reload
systemctl enable "$UNIT"
# restart, not "enable --now": that would leave an already running daemon on the old binary.
systemctl restart "$UNIT"
systemctl is-active "$UNIT"
echo "install: done, serving /dev/nvenc-helper/virgl-gl.sock"
