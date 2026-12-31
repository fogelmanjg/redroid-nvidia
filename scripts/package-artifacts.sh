#!/usr/bin/env bash
# Packs the built guest files into the two release tarballs (Android 15):
#   package-artifacts.sh <nvenc-dir> <gl-nvidia-dir> <version> <out-dir>
# The input folders use the layout the forge reads (REDROID_NVENC_ARTIFACTS_DIR and
# REDROID_GL_NVIDIA_ARTIFACTS_DIR) and are not modified. Strips debug symbols, removes the build
# machine's home path that Mesa embeds, and refuses to pack if any is left.
# Needs llvm-strip (the NDK's: set LLVM_STRIP).
set -euo pipefail
[ $# = 4 ] || { sed -n '2,8p' "$0"; exit 2; }
nvenc=$1 gl=$2 version=$3 out=$4
strip=${LLVM_STRIP:-llvm-strip}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
mkdir -p "$out"
cp -a "$nvenc" "$work/nvenc"; cp -a "$gl" "$work/gl-nvidia"

find "$work/gl-nvidia" -name '*.so' -exec "$strip" --strip-unneeded {} +
# Mesa's search path for separate pipe drivers: unused here (the driver is inside libgallium_dri.so).
# Same length, padded with NULs, so nothing else in the file moves.
find "$work/gl-nvidia" -name '*.so' -exec perl -0777 -pi -e \
  's{/home/[^\0]*/(lib(?:64)?/gallium-pipe)}{my $n="/vendor/$1"; $n . "\0" x (length($&)-length($n))}ge' {} +

if grep -rlaE '/home/|/root/' "$work"; then echo "personal paths left in the files above" >&2; exit 1; fi

pack() { # <folder> <tarball name>
  (cd "$work/$1" && find . -type f ! -name SHA256SUMS | LC_ALL=C sort | xargs sha256sum > SHA256SUMS)
  find "$work/$1" -type d -exec chmod 755 {} +; find "$work/$1" -type f -exec chmod 644 {} +
  [ -d "$work/$1/bin" ] && find "$work/$1/bin" -type f -exec chmod 755 {} +
  tar -C "$work/$1" --sort=name --owner=0 --group=0 --numeric-owner --mtime='UTC 2026-01-01' -cf - . | gzip -9n > "$out/$2"
}
pack nvenc "redroid-nvenc-artifacts-$version.tar.gz"
pack gl-nvidia "redroid-gl-nvidia-artifacts-$version.tar.gz"
(cd "$out" && sha256sum ./*-"$version".tar.gz)
