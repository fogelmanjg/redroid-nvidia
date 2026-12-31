#!/bin/bash
# build.sh -- build the Codec2 VA-API daemon (hardware decode) from redroid-hwenc, for glibc.
#
# Decode is NOT a redroid-nvidia component: it is the vendor-neutral Codec2 VA-API daemon whose one
# home is redroid-hwenc (tier5-vaapi-daemon). This just builds it natively (glibc) so it can run as
# a host service on an NVIDIA box, where nvidia-vaapi-driver + libcuda/libnvcuvid live. See
# docs/DECODE-HOST-DAEMON.md and redroid-forge docs/HW-MEDIA-TOPOLOGY.md.
#
# Source (first that resolves):
#   REDROID_HWENC_SRC_DIR  -- a local redroid-hwenc checkout (uses its tier5-vaapi-daemon/).
#   otherwise              -- clones the pinned tag below with git.
#
# Output: ./daemon (next to this script). HWDEC=1 is required (it is the decode path).
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
# Pinned to match the forge image build (Dockerfile REDROID_HWENC_VERSION/COMMIT). Override via env.
REDROID_HWENC_VERSION="${REDROID_HWENC_VERSION:-v0.4.0}"
REDROID_HWENC_COMMIT="${REDROID_HWENC_COMMIT:-729e6d9a3354d4712095ce8bf1ee5c9140a6ed82}"
REDROID_HWENC_REPO="${REDROID_HWENC_REPO:-https://github.com/fogelmanjg/redroid-hwenc.git}"

die() { echo "build: $*" >&2; exit 1; }

for t in gcc make pkg-config; do command -v "$t" >/dev/null || die "missing build tool: $t"; done
for p in libva libva-drm gbm egl libdrm libavcodec libavutil; do
    pkg-config --exists "$p" || die "missing dev lib: $p (see docs/DECODE-HOST-DAEMON.md 'Prerequisites')"
done

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

if [ -n "${REDROID_HWENC_SRC_DIR:-}" ]; then
    src="$REDROID_HWENC_SRC_DIR/tier5-vaapi-daemon"
    [ -d "$src" ] || die "REDROID_HWENC_SRC_DIR has no tier5-vaapi-daemon/"
    echo "build: using local redroid-hwenc at $REDROID_HWENC_SRC_DIR"
else
    echo "build: cloning redroid-hwenc $REDROID_HWENC_VERSION"
    git clone --depth 1 --branch "$REDROID_HWENC_VERSION" "$REDROID_HWENC_REPO" "$work/redroid-hwenc"
    actual="$(git -C "$work/redroid-hwenc" rev-parse HEAD)"
    [ "$actual" = "$REDROID_HWENC_COMMIT" ] \
        || die "redroid-hwenc $REDROID_HWENC_VERSION is at $actual, expected $REDROID_HWENC_COMMIT"
    src="$work/redroid-hwenc/tier5-vaapi-daemon"
fi

echo "build: make HWDEC=1"
make -C "$src" clean >/dev/null 2>&1 || true
make -C "$src" HWDEC=1
cp "$src/daemon" "$HERE/daemon"
echo "build: done -> $HERE/daemon"
file "$HERE/daemon" 2>/dev/null || true
