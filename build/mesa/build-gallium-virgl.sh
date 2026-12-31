#!/bin/bash
# Standalone cross-build of Mesa's guest classic-virgl GLES/EGL stack
# (gallium "virgl" driver + EGL + GLES1/2), separate from build.sh's
# Venus Vulkan ICD build. Exploratory: OpenGL/virgl-classic backend,
# evaluated as an alternative to ANGLE-over-Vulkan for GPUs/drivers where
# the Vulkan/Venus path misbehaves.
#
# Usage: build-gallium-virgl.sh SRCDIR [BUILDDIR]
# Env:   NDK (default /opt/android-ndk), NDK_PKGCONFIG (default: system pkg-config),
#        ANDROID_ABI (x86_64|x86, default x86_64), ANDROID_API (default 34)
set -eu

SRCDIR=$1
BUILDDIR=${2:-/tmp/mesa-build-gallium-virgl-$ANDROID_ABI}

NDK=${NDK:-/opt/android-ndk}
NDK_PKGCONFIG=${NDK_PKGCONFIG:-/usr/bin/pkg-config}
ANDROID_ABI=${ANDROID_ABI:-x86_64}
ANDROID_API=${ANDROID_API:-34}

case "$ANDROID_ABI" in
    x86_64)
        TARGET=x86_64-linux-android
        CPU_FAMILY=x86_64
        CPU=x86_64
        ;;
    x86)
        TARGET=i686-linux-android
        CPU_FAMILY=x86
        CPU=i686
        ;;
    *)
        echo "unsupported ANDROID_ABI: $ANDROID_ABI" >&2
        exit 1
        ;;
esac

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CROSS_FILE="$BUILDDIR-cross.ini"
mkdir -p "$BUILDDIR"

sed \
    -e "s#@NDK@#$NDK#g" \
    -e "s#@NDK_PKGCONFIG@#$NDK_PKGCONFIG#g" \
    -e "s#@TARGET@#$TARGET#g" \
    -e "s#@ANDROID_API@#$ANDROID_API#g" \
    -e "s#@CPU_FAMILY@#$CPU_FAMILY#g" \
    -e "s#@CPU@#$CPU#g" \
    "$SCRIPT_DIR/android-cross.ini.in" > "$CROSS_FILE"

if [ ! -f "$BUILDDIR/build.ninja" ]; then
    meson setup "$BUILDDIR" "$SRCDIR" \
        --cross-file "$CROSS_FILE" \
        -Dplatforms=android \
        -Dandroid-stub=true \
        -Dandroid-libbacktrace=disabled \
        -Dvulkan-drivers= \
        -Dgallium-drivers=virgl \
        -Dshared-glapi=enabled \
        -Dgles1=enabled \
        -Dgles2=enabled \
        -Degl=enabled \
        -Dopengl=false \
        -Dplatform-sdk-version="$ANDROID_API" \
        -Dforce_fallback_for=libdrm
fi

ninja -C "$BUILDDIR"
