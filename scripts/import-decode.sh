#!/bin/bash
# import-decode.sh -- bring the hardware video DECODE artifact into redroid-nvidia.
#
# Decode is NOT built in this repo. It is a single, vendor-neutral Codec2 VA-API component
# whose one home is the sibling project redroid-hwenc; on NVIDIA it decodes through
# nvidia-vaapi-driver (NVDEC). To stop shipping an NVIDIA bundle that is missing decode, a
# redroid-nvidia *release* imports that artifact from redroid-hwenc (the single source of truth)
# and stages it as "nvdec", so an NVIDIA deployer who takes redroid-nvidia gets encode (NVENC),
# 3D (GL/venus3d) AND decode (nvdec) without having to clone and build redroid-hwenc separately.
#
# This is an import, not a fork and not a re-build: the bytes come straight from redroid-hwenc.
# See the repo README ("Current status" / Tier 6), docs/DECODE-IMPORT.md, and redroid-forge
# docs/HW-MEDIA-TOPOLOGY.md for the model.
#
# Usage:
#   import-decode.sh [OUTDIR]
#
# Source of the artifact (first that resolves wins):
#   1. REDROID_HWENC_SRC_DIR  -- a local redroid-hwenc artifact tree (an AOSP build output, the
#                                same tree you would point REDROID_CODEC2_ARTIFACTS_DIR at).
#   2. a redroid-hwenc GitHub release asset, when REDROID_HWENC_RELEASE_TAG is set and the `gh`
#      CLI is available (the steady-state path once redroid-hwenc publishes releases).
#
# Env:
#   REDROID_HWENC_SRC_DIR      local redroid-hwenc artifact tree to copy from (preferred today).
#   REDROID_HWENC_RELEASE_TAG  redroid-hwenc release tag to download (e.g. v0.4.0); needs `gh`.
#   REDROID_HWENC_REPO         GitHub repo for the release path (default fogelmanjg/redroid-hwenc).
#
# Output:
#   OUTDIR (default ./artifacts/nvdec) -- a copy of the Codec2 VA-API artifact tree. Point the
#   forge's REDROID_CODEC2_ARTIFACTS_DIR (or its REDROID_HWENC_ARTIFACTS_DIR alias) at it.
set -eu

OUTDIR=${1:-./artifacts/nvdec}
REDROID_HWENC_REPO=${REDROID_HWENC_REPO:-fogelmanjg/redroid-hwenc}

die() { echo "import-decode: $*" >&2; exit 1; }

# A redroid-hwenc artifact tree is the AOSP build output: it carries native libs (lib64/) and the
# Codec2 media component. Validate loosely -- enough to catch "pointed at the wrong folder" without
# hardcoding a brittle exact layout that a future redroid-hwenc build might reshuffle.
validate_tree() {
    local dir=$1
    [ -d "$dir" ] || die "source '$dir' is not a directory"
    if ! find "$dir" -maxdepth 3 -name '*.so' -print -quit | grep -q .; then
        die "source '$dir' has no *.so -- is it really a redroid-hwenc artifact tree?"
    fi
}

stage_from_dir() {
    local src=$1
    validate_tree "$src"
    echo "import-decode: copying redroid-hwenc artifact tree from $src"
    rm -rf "$OUTDIR"
    mkdir -p "$OUTDIR"
    # -a preserves the tree; trailing /. copies contents, not the dir itself.
    cp -a "$src/." "$OUTDIR/"
}

stage_from_release() {
    local tag=$1
    command -v gh >/dev/null 2>&1 || die "REDROID_HWENC_RELEASE_TAG set but the 'gh' CLI is not installed"
    local tmp
    tmp=$(mktemp -d)
    echo "import-decode: downloading $REDROID_HWENC_REPO release $tag"
    gh release download "$tag" --repo "$REDROID_HWENC_REPO" --dir "$tmp" \
        || die "could not download release $tag from $REDROID_HWENC_REPO"
    # Expect a single artifact tarball; unpack it and stage its contents.
    local tgz
    tgz=$(find "$tmp" -maxdepth 1 -name '*.tar.gz' -o -name '*.tgz' | head -1)
    [ -n "$tgz" ] || die "release $tag has no .tar.gz artifact asset"
    local unpacked="$tmp/unpacked"
    mkdir -p "$unpacked"
    tar -xzf "$tgz" -C "$unpacked"
    # If the tarball has a single top-level dir, descend into it.
    local inner
    inner=$(find "$unpacked" -mindepth 1 -maxdepth 1 -type d | head -1)
    if [ -n "$inner" ] && [ "$(find "$unpacked" -mindepth 1 -maxdepth 1 | wc -l)" = "1" ]; then
        stage_from_dir "$inner"
    else
        stage_from_dir "$unpacked"
    fi
    rm -rf "$tmp"
}

if [ -n "${REDROID_HWENC_SRC_DIR:-}" ]; then
    stage_from_dir "$REDROID_HWENC_SRC_DIR"
elif [ -n "${REDROID_HWENC_RELEASE_TAG:-}" ]; then
    stage_from_release "$REDROID_HWENC_RELEASE_TAG"
else
    die "nothing to import from. Set REDROID_HWENC_SRC_DIR (a local redroid-hwenc artifact tree)
       or REDROID_HWENC_RELEASE_TAG (a redroid-hwenc release to download with gh). See the
       header of this script, or docs/DECODE-IMPORT.md."
fi

echo "import-decode: done -> $OUTDIR"
echo "import-decode: point the forge at it with"
echo "    REDROID_CODEC2_ARTIFACTS_DIR=$(cd "$OUTDIR" && pwd)"
