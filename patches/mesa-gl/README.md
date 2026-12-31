# Mesa (guest **GL / virgl** driver) patches — NVIDIA 3D over vtest

**This is the path that works on NVIDIA.** It is the sibling of the Venus/Vulkan guest patch in
[`../mesa/`](../mesa/), which is now **deprecated** (see the repo README): NVIDIA never landed a
usable Venus-over-vtest path, but the **OpenGL-over-virgl/vtest** path below does — validated end
to end with real 3D (SuperTuxKart, native x86_64) on an RTX 4060, clean textures, no black screen.

## What this is

The Android guest runs Mesa's **virgl** Gallium driver talking to a host
`virgl_test_server` (virglrenderer) over a Unix socket (the **vtest** protocol). The host renders
with the NVIDIA proprietary GL stack and hands results back. The stock vtest transport could not
share the guest's graphics buffers (the dma-bufs minigbm allocates for SurfaceFlinger layers and
windows) with the host renderer — so these patches **extend the vtest protocol to import a guest
dma-buf as a host resource**, which is what lets composition and app rendering actually appear.

See [`../../docs/GL-NVIDIA.md`](../../docs/GL-NVIDIA.md) for the full architecture, the root-cause
of the black screen, and the host-side **fix B** (GEM-shadow + copyback) that makes NVIDIA render
into these imported buffers.

## Base

- **Mesa `25.0.7`** — the upstream freedesktop release (see [`BASE`](BASE)), **not** the AOSP
  `external/mesa3d` mirror the Venus path used. This path cross-compiles desktop Mesa for Android.
- Guest libs are built for **both ABIs**: `x86_64` (64-bit) and `i686` (32-bit) — Android needs
  both for 32-bit apps.

## What changed (the files under `files/`)

Dropped onto a clean Mesa 25.0.7 checkout at their real paths:

| File | Role |
|------|------|
| `src/virtio/vtest/vtest_protocol.h` | vtest wire protocol: the **dma-buf import** command/params |
| `src/gallium/winsys/virgl/vtest/virgl_vtest_winsys.{c,h}` | vtest winsys: import a guest dma-buf fd as a host resource (`resource_create_from_handle`), fd passing |
| `src/gallium/winsys/virgl/vtest/virgl_vtest_socket.c` | socket transport for the new command (SCM_RIGHTS fd send) |
| `src/gallium/drivers/virgl/virgl_screen.c` | advertise the import capability to the guest GL driver |

> Packaged as **vendored files** rather than a `git am` patch on purpose: like the Venus path, the
> trees drift and `git apply` fails outright across Mesa versions. A clean unified diff against a
> pristine 25.0.7 checkout is a nice-to-have follow-up, not required to build. The host binary it
> talks to must carry the matching import handler (see the virglrenderer / daemon package).

## How to build

Prereq: a cross-compiled **libdrm** in a prefix (the build points `-Dc_args`/`-Dc_link_args` at
`prefix*/include` and `prefix*/lib`). Cross files live in [`build/`](build/).

**64-bit (`x86_64`):**
```
meson setup mesa-virgl-build src \
  -Dbuildtype=release -Dplatforms=android -Dandroid-stub=true -Dplatform-sdk-version=35 \
  -Dgallium-drivers=virgl -Dvulkan-drivers= -Dglx=disabled -Dgbm=disabled -Degl=enabled \
  -Dgles1=enabled -Dgles2=enabled -Dopengl=true -Dshared-glapi=enabled \
  -Dllvm=disabled -Dvideo-codecs= -Dbuild-tests=false -Dtools= \
  -Dc_args='-I<prefix>/include -I<prefix>/include/libdrm' \
  -Dc_link_args='-L<prefix>/lib -Wl,-z,max-page-size=16384' \
  -Dcpp_link_args='-L<prefix>/lib -static-libstdc++ -Wl,-z,max-page-size=16384' \
  --cross-file=build/cross-android.ini
ninja -C mesa-virgl-build
```

**32-bit (`i686`):** same, with `--cross-file=build/cross-android-i686.ini` and the `prefix-i686`
paths. `-Wl,-z,max-page-size=16384` is required for Android's 16 KB page ABI.

The product is `libgallium_dri.so` / `libEGL`/`libGLESv2` (virgl-backed) that go into the guest
image's vendor GL libs, pointed at the host vtest socket.
