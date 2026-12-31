# redroid-nvidia

Getting [redroid](https://github.com/remote-android/redroid-doc) (Android running in a Docker
container) to use an NVIDIA GPU: real 3D acceleration, hardware video decode and hardware video
encode.

## Use it

The easy way is [redroid-forge](https://github.com/fogelmanjg/redroid-forge) 1.7.0-rc.3 or later, where
these are the `gl-nvidia`, `hwdec` and `nvenc` modules. From its folder, one command downloads the files
of this project, verifies them and installs the three host services:

```bash
scripts/setup-modules.sh nvidia
```

To use them somewhere else, the files are in the
[releases](https://github.com/fogelmanjg/redroid-nvidia/releases) and the services in [host/](host/).
Android 15 only.

## The problem

This is the sibling project to [redroid-hwenc](https://github.com/fogelmanjg/redroid-hwenc), which
adds hardware video encode on AMD and Intel, and decode on every vendor, to redroid (via VA-API).
That project could start from a real foundation: `gpuMode=host` (GPU-accelerated
rendering via Mesa) already works on AMD/Intel, so the work was specifically about wiring hardware
*encode* on top of that.

NVIDIA didn't have that foundation when this project started:

- **`gpuMode=host` didn't boot on NVIDIA.** `gralloc.redroid.so` (Mesa's GBM, built against
  Android's bionic libc) genuinely ran but failed at `gbm_create_device()` with `EINVAL` — no
  driver-table entry for NVIDIA's proprietary stack, only for `nouveau`. A real cross-libc wall,
  not a config gap. **Still true today** — nothing patches this native path directly — see
  "Current status" below for the different path this project built instead.
- **`gpuMode=guest` (pure software rendering) does work** as a fallback, but that's no
  acceleration at all.
- **Hardware video encode can't reuse redroid-hwenc's approach at all.** `nvidia-vaapi-driver` is
  decode-only — NVIDIA's real hardware encoder (NVENC) is a different, proprietary API, not
  VA-API.

## Current status

**Real 3D acceleration on NVIDIA now works end to end — through a GL path, not the Venus one this
project started with.** The Android guest's OpenGL runs over Mesa's **virgl** driver and the
**vtest** protocol to a host `virgl_test_server` that renders on the real NVIDIA stack; a host-side
fix ("fix B", GEM sampler-shadow) works around a symmetric NVIDIA limitation where a foreign,
LINEAR-layout dma-buf `EGLImage` neither renders into nor samples correctly (it returns black).
Tested on two very different generations, a **GTX 1050 Ti** (Pascal) and an **RTX 4060** (Ada): Android
boots with `gpuMode=host` and real games run with a correct picture.
This is the path the project maintains; full architecture, root-cause and fix in
[docs/GL-NVIDIA.md](docs/GL-NVIDIA.md), patches under [patches/mesa-gl](patches/mesa-gl/) (guest)
and [patches/virglrenderer-gl](patches/virglrenderer-gl/) (host).

**The earlier Venus/Vulkan-proxy path is now deprecated — kept for reference, not maintained.** It
was a real result: booted to a rendered home screen with GPU acceleration and is clean on a
**GTX 1050 Ti** (Pascal). But on the **RTX 4060** (Ada) it hit NVIDIA driver-level walls that are
*not* this project's code — a texture-corruption path (Skia's `RenderEngine` hardcoding
`VK_IMAGE_TILING_OPTIMAL`, Tier 5) and a `SIGABRT` in `vn_ring_submit_locked` from an open NVIDIA
kernel-driver bug ("prime fence" import, Tier 5/7) that reproduces across driver branches. The GL
path routes around both. The Venus tiers below, its patches and the DEVLOG history are retained —
Venus may be revisited if those upstream bugs get fixed, or for a Vulkan-only need.

**Hardware video decode** is the vendor-neutral Codec2 VA-API component from redroid-hwenc (NVIDIA
decodes through `nvidia-vaapi-driver` / NVDEC). It is not re-built here: a redroid-nvidia release
**imports** it from redroid-hwenc (the single source) and ships it as `nvdec`, so the NVIDIA bundle
is complete in one place — see [`scripts/import-decode.sh`](scripts/import-decode.sh) and
[`docs/DECODE-IMPORT.md`](docs/DECODE-IMPORT.md).
**Hardware video encode (NVENC)** runs via a host daemon (`nvenc_scm_daemon`) on the same card.

**The three work together in one instance, on both cards** (31/12/2026, Debian 13, Android 15): a game, screen
recording through NVENC, and H.264, HEVC and VP9 videos decoded by the card. The generations in between and the
RTX 50 series are expected to work, but nobody has tried them yet. Cards older than the GTX 10 series are untested.

Known limits:

- The GL path copies buffers through the CPU, which costs performance. Removing that copy is future work.
- In redroid-forge, apps that use Android's basic player (the Gallery, for example) still decode in software
  ([redroid-forge #132](https://github.com/fogelmanjg/redroid-forge/issues/132)): the hardware decoding tests above
  needed a manual change to the codec list. Videos larger than the instance's decode limit, such as 1080p on a
  600x1000 screen, also go to software.
- Android 15 only.

## Pre-existing footguns (worth checking before you start)

Found during initial investigation, independent of the GPU-acceleration work itself:

- **`loop`/`ext4` kernel modules not loaded** blocks redroid from booting *at all* on a fresh
  NVIDIA host, with a confusing downstream symptom (`vold` failing) unrelated to the real cause.
  `modprobe loop ext4` fixes it.
- **`/dev/dri/renderD128` inside the container is `root:992`**, and `surfaceflinger` isn't in that
  group — host-side `chmod` has no effect since `nvidia-container-toolkit` recreates the node
  fresh inside the container. Fix from *inside* the running container instead.
- **`NVIDIA_DRIVER_CAPABILITIES` defaults to `utility,compute` only** — no `graphics`/`video`/
  `display` — unless set explicitly (`NVIDIA_DRIVER_CAPABILITIES=all`).

See DEVLOG's 2026-09-19 entries for the full diagnosis trail on each.

## Roadmap (by difficulty, not by time)

Each tier assumes the previous one is done, documented session by session in
[DEVLOG.md](DEVLOG.md) as it happens — bugs and dead ends included. This list says what was
expected and what came of it; DEVLOG.md and, where one exists, a `patches/*/README.md` have the
real story. ⭐ marks the highest-leverage checkpoint.

> **Note:** the tiers below chart the original **Venus/Vulkan** route (now deprecated — see
> "Current status"). The **GL/virgl/vtest** path that actually delivers clean 3D is
> described in "Current status" and [docs/GL-NVIDIA.md](docs/GL-NVIDIA.md); it reaches Tier 5's goal
> (real 3D end to end) by a different mechanism than these tiers assumed.

- [x] **Tier 0 — Get a real, precise diagnosis.** Found the actual gap (`NVIDIA_DRIVER_CAPABILITIES` silently missing `graphics`/`video`) and, once fixed, the real blocker underneath: Android's bionic-built Mesa GBM has no driver-table entry for NVIDIA and no way to reach NVIDIA's real (glibc-only) GBM backend — confirming a Venus-proxy approach is the right direction. → DEVLOG 2026-09-19/22
- [x] **Tier 1 — Check what redroid's own Mesa already ships before porting anything.** `host` mode is plain native Mesa GBM, no forwarding logic active — but the vendor partition already ships a *dormant* guest-side Venus driver, just never activated. → DEVLOG 2026-09-22
- [x] **Tier 2 — ⭐ Understand `waydroid-nvidia`'s Venus-proxy architecture.** Confirmed its Wayland requirement is incidental (display sink only, not part of the rendering pipeline) — redroid's own headless hwcomposer never needs it. → DEVLOG 2026-09-22
- [x] **Tier 3 — ⭐ Minimal headless host-side renderer prototype.** A real Vulkan compute shader, dispatch to readback, confirmed correct over the vtest wire protocol against the real RTX 4060 — no Android anywhere in the loop. → DEVLOG 2026-09-22
- [x] **Tier 4 — ⭐ Real integration — booted to the Android home screen with real NVIDIA GPU acceleration through Venus, for the first time.** Wrote a real minigbm backend (`nvidia_venus.c`) and hand-ported `waydroid-nvidia`'s own guest-side Mesa patches. Several independent bugs found along the way (a raw-fd-vs-GEM-handle bug, two missing Venus guest capabilities, a 32-bit ABI truncation). → [patches/mesa/README.md](patches/mesa/README.md), [patches/minigbm/README.md](patches/minigbm/README.md), DEVLOG 2026-09-22/24
- [x] **Tier 5 — Confirm real 3D acceleration end to end. ✅ Achieved via the GL path** (SuperTuxKart clean on the RTX 4060 — see "Current status" and [docs/GL-NVIDIA.md](docs/GL-NVIDIA.md)). **The Venus route below stalled here on RTX-4060 driver-level bugs, not this project's code:** renders correctly, one CPU-readback corruption bug not fixed, plus a separate real crash on the RTX 4060 specifically. Root-caused the corruption to Skia's `RenderEngine` hardcoding `VK_IMAGE_TILING_OPTIMAL`, so a CPU reader sees the driver's real tiled layout as if it were linear — the direct fixes tried both made it worse for independent reasons, the real fix (a separate untiling copy step) isn't implemented. **Shelved in favor of Tier 7**: NVENC reads the tiled surface directly and never hits this path. **A second, unrelated issue on the RTX 4060**: `surfaceflinger` can abort outright (`SIGABRT` in `vn_ring_submit_locked`) when a new `AHardwareBuffer` gets queried for Vulkan properties (e.g. `scrcpy`'s own pointer surface) — root-caused to a real NVIDIA kernel driver assertion failure (`gpu_vaspace.c`/`dmaAllocMapping_GM107`), confirmed as a known, currently-open upstream bug (not fixed as of driver 610.57.04, per NVIDIA's own `open-gpu-kernel-modules` issue tracker) and reproduces identically on two different driver branches (595.91.07 and 580.105.08) — not specific to one driver version as first assumed. Doesn't reproduce on the GTX 1050 Ti. → DEVLOG 2026-09-24/27
- [x] **Tier 6 — Hardware video decode. Closed by reference (2026-09-27), now shipped by import (2026-12-30)**: the same VA-API mechanism [redroid-hwenc](https://github.com/fogelmanjg/redroid-hwenc)'s own daemon already speaks for AMD/Intel encode, with NVIDIA folded in as a fourth GPU rather than duplicated here — fully integrated (daemon dispatch + a real `c2.hardware.decoder.h264` component) and verified bit-exact. It is no longer only referenced: a redroid-nvidia release now **imports** the decode artifact from redroid-hwenc and ships it as `nvdec`, so an NVIDIA bundle is complete in one place (see [`scripts/import-decode.sh`](scripts/import-decode.sh), [`docs/DECODE-IMPORT.md`](docs/DECODE-IMPORT.md)). → [redroid-hwenc's DEVLOG](https://github.com/fogelmanjg/redroid-hwenc/blob/main/DEVLOG.md), 2026-09-27 entries
- [x] **Tier 7 — ⭐ Hardware video encode (NVENC). ✅ Works on the GTX 1050 Ti and the RTX 4060 together with the GL path** (31/12/2026, see "Current status"). **The rest of this entry is about the Venus route**, where correct, decodable output was confirmed end to end from both a synthetic buffer and a real captured Android frame. A host-side daemon design like redroid-hwenc's, but through CUDA's external-memory interop (NVENC isn't VA-API) instead of a plain dma-buf import — including a new vtest command (`VCMD_ENCODE_RESOURCE`) so the daemon needs zero changes to Venus's own resource-creation code, and an `SCM_RIGHTS` transport (mirroring redroid-hwenc's own daemon) for buffers Venus never allocated, like a real `Surface` capture. `c2.hardware.encoder.h264 (hw)` now appears in a real `scrcpy --list-encoders` run and produces a correctly positioned, correctly colored, `ffprobe`-valid recording. **What was left there**: a low-severity scanline-dropout artifact on the RTX 4060 specifically (not seen in the GL-path tests), root-caused to a real driver-level limitation — a "prime fence" import failure that also affects Android's own compositor independent of NVENC — confirmed **absent** on a GTX 1050 Ti. Retested on driver 580.105.08 (2026-09-27): same class of RTX-4060-only crash reproduces (see Tier 5's own updated entry) — this is a known, currently-open NVIDIA driver bug (not this project's own code), confirmed via NVIDIA's own issue tracker and developer forum; the one publicly-confirmed workaround (Resizable BAR) is already applied here at its maximum and doesn't help. Next untried candidate is driver branch 590. → [patches/virglrenderer/README.md](patches/virglrenderer/README.md), [patches/codec2/README.md](patches/codec2/README.md), [patches/nvenc-daemon/README.md](patches/nvenc-daemon/README.md), DEVLOG 2026-09-25/27

Even if it doesn't go further, each tier on its own is a publishable contribution.

## Hardware compatibility

| GPU | Architecture | 3D (GL path) | Encode (NVENC) | Decode (NVDEC) | Older Venus route |
|---|---|---|---|---|---|
| GTX 1050 Ti | Pascal | Works | Works | Works: H.264, HEVC, VP9 | Clean |
| RTX 4060 | Ada Lovelace | Works | Works | Works: H.264, HEVC, VP9 | Texture corruption and crashes from an NVIDIA driver bug (Tier 5/7) |

Tested on 31/12/2026 with Debian 13 and Android 15, in redroid-forge 1.7.0 (rc.2 with one later fix on the GTX
1050 Ti; rc.1 to rc.3 on the RTX 4060). Decode has the limits listed in "Current status".

## Why a separate repo

redroid-hwenc went from "nobody has published a fix in 4 years" to a real, working, two-vendor
solution — see [redroid-hwenc's own DEVLOG](https://github.com/fogelmanjg/redroid-hwenc/blob/main/DEVLOG.md)
for exactly how, session by session, bugs and all. This is the same kind of problem, for a GPU
vendor where the starting line is further back. Separate repo because the actual technical work is
unrelated (this is about rendering/gralloc first, not encode), but the same intent: solve it in
public, document the real process — including the dead ends — as it happens.

## Contributing

Same as redroid-hwenc: no CLA, no friction, plain Apache-2.0. If you've got NVIDIA hardware and
want to help — more GPU generations/driver versions for the compatibility table (RTX 20, 30 and 50 above all),
or even the native `gpuMode=host` boot crash this project
ended up routing around instead of fixing directly — a PR or an issue comment is worth more than
asking for permission first.

## License

Apache License 2.0 — see [LICENSE](LICENSE).
