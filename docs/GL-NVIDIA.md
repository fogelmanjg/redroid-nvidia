# NVIDIA 3D on redroid — the GL / virgl / vtest path

**Status: working, validated end to end on an RTX 4060.** Real 3D (SuperTuxKart, native x86_64),
clean textures, no black screen. This is the path redroid-nvidia maintains. The Venus/Vulkan path
(`patches/mesa/`, `patches/minigbm`'s Venus bits) is **deprecated** — kept for reference, not
maintained — because NVIDIA never landed a usable Venus-over-vtest path (see the repo README and
DEVLOG for that history).

Known limitations are real and documented at the bottom; they are performance/scaling limits, not
correctness — the picture is correct. They have a clear improvement roadmap.

---

## Why this exists

`gpuMode=host` (Mesa GBM → native GL) boots on AMD/Intel but **not on NVIDIA**: `gralloc.redroid.so`
fails at `gbm_create_device()` with `EINVAL` — NVIDIA's proprietary stack has no `gbm` driver-table
entry (only `nouveau` does). That native wall is still there. Instead of patching it, this path
routes the guest's GL through **virgl over the vtest protocol** to a host renderer that uses the
NVIDIA driver directly.

## Architecture

```
  ANDROID GUEST (container)                           HOST (NVIDIA)
  ┌──────────────────────────┐                        ┌───────────────────────────────┐
  │ apps / SurfaceFlinger     │                        │ virgl_test_server              │
  │   │ EGL/GLES (Mesa virgl) │   vtest proto (UDS)    │  (virglrenderer 1.11.0,        │
  │   ▼                       │  ───────────────────►  │   --multi-clients: one fork    │
  │ virgl winsys (vtest)      │   + dma-buf fd         │   per guest GL connection)     │
  │   │                       │     (SCM_RIGHTS)       │        │ NVIDIA GL (EGL         │
  │   ▼                       │                        │        ▼  surfaceless)         │
  │ minigbm dma-buf (layers)  │ ◄───── copyback ────── │ renders on the real GPU        │
  └──────────────────────────┘                        └───────────────────────────────┘
```

- The guest Mesa **virgl** Gallium driver speaks **vtest** (a Unix-socket protocol) to the host
  `virgl_test_server`. See [`../patches/mesa-gl/`](../patches/mesa-gl/) for the guest side.
- `--multi-clients`: the daemon's listener **forks a child per guest GL connection**. The app and
  SurfaceFlinger are *different forks*, each with its own GL context.
- We extended vtest to **import a guest dma-buf as a host resource** (the buffers minigbm allocates
  for SF layers and windows), passed as an fd over `SCM_RIGHTS`. Without this the host renderer
  can't see the guest's graphics buffers and composition is empty.

## The black-screen root cause (closed)

The import works; the **sample/render did not**. NVIDIA's GL, given a dma-buf `EGLImage` that is
**foreign + LINEAR layout** (`DRM_FORMAT_MOD_LINEAR`, modifier 0):

- does **not land rendering** into it (silent, no Xid), and
- returns **black when sampling** from it.

It is a **symmetric limitation**: NVIDIA wants its own **tiled / GEM** textures for both rendering
and sampling; it does not handle a foreign-linear EGLImage either way. Native GL textures (GEM,
tiled) render and sample perfectly — confirmed by a faithful sampler test (shader + FBO + draw):
`sampled_tiledGEM_native` exact, `sampled_udmabufLINEAR_foreign` = `0xff000000` black.

Why the layers are linear: SF layers are shared **cross-process** (app → SF), and the cross-fork
sharing mechanism (udmabuf) is **CPU-linear** sysmem.

## Fix B — GEM-shadow (sampler-shadow), what ships

Host patch and build notes: [`../patches/virglrenderer-gl/`](../patches/virglrenderer-gl/).

The limitation is **symmetric** — NVIDIA mishandles a foreign-LINEAR EGLImage both when rendering
into it and when sampling from it — so fix B shadows **both directions**. For each imported dma-buf
whose bind is a **render target or a sampler view** and whose layout is LINEAR (`modifier == 0`),
the daemon keeps a **native GL texture** (GEM/tiled — NVIDIA renders and samples these fine) and
keeps the guest udmabuf mapped (`dup` + `mmap`):

- **Producer side (render target):** render into the native texture, then **copy back** to the
  guest udmabuf after the frame's draws (`glReadPixels` → row-by-row `memcpy` respecting the
  udmabuf stride, with `DMA_BUF_IOCTL_SYNC`) so the consumer (scanout / encoder) sees the pixels.
- **Consumer side (sampler view):** **upload** the guest udmabuf content into the native texture
  before sampling, then sample the native texture.

All of this runs per-client in that fork's GL context, with these rules (31/12/2026; each one fixes a
bug seen on a real instance):

- **Video buffers (NV12, YV12)** are allocated by the guest gralloc as plain bytes with the planar layout
  decided there (`patches/minigbm/nvidia_venus.c`). Mesa imports each plane as its own texture, so its
  import cache is keyed by dma-buf *and* plane offset.
- **The copy uses the buffer's own format.** It assumed 4 bytes per pixel, so an RGB565 window (CIFI)
  was read past its end and the renderer died with SIGSEGV; the app then aborted in
  `virgl_vtest_send_resource_create`.
- **Upload on first use in a submit; copy back only what GL wrote.** Copying back every buffer let
  SurfaceFlinger overwrite the frame an app was drawing.
- **The guest waits for the host before handing a buffer over.** vtest exports no fence fds, so a
  buffer counts as ready the moment it is queued. Without the wait, older frames show up in motion.
- **Guest uploads into an imported buffer go through a temporary texture** (`host_only` in Mesa's virgl
  driver). It has no guest memory to map, and uploads were lost without an error when the buffer was
  idle: that is why launcher icons were missing.

The native texture is deleted normally on destroy (**0 leak**).

**Credit:** built with Claude (Anthropic) — direction and decisions by the maintainer
([`fogelmanjg`](https://github.com/fogelmanjg)), implementation largely Claude's. The root cause,
the sampler-shadow fix (fix B) and the live validation on an RTX 4060 came out of paired
human + Claude debugging sessions (a guest-side and a host-side half); an earlier
GEM-shadow-for-render-target design was fix B's precursor.

## Forge wiring

The forge (redroid-forge **1.2.0**, privileged) reuses the **venus3d module's socket plumbing** —
it bind-mounts the daemon socket into the guest at the venus path:

```
/dev/nvenc-helper/virgl-gl.sock   ->   /vendor/venus.sock   (bind, into the guest)
```

So the same per-instance mount that venus3d used now carries the GL daemon. In the forge this is
exposed as a **`gl-nvidia` mode** (first-class, sibling of `venus3d`); see redroid-forge for the
module side. The 1.7.x privileged line of redroid-forge is what integrates this.

## Deploy (host side)

- Build the daemon (virglrenderer 1.11.0 + the import handler + fix B) → `virgl_test_server` +
  `libvirglrenderer.so.1.11.0`. See [`../patches/virglrenderer-gl/`](../patches/virglrenderer-gl/).
- Install it with [`../host/gl-daemon/install.sh`](../host/gl-daemon/) (as root). It enables a systemd
  service that starts before Docker; without the socket, Docker creates a directory in its place and
  no instance can start.
- Encode is already **NVENC** on the same card (`nvenc_scm_daemon`, `/dev/nvenc-helper/`), a
  sibling of this project's encode work.

## Known limitations & roadmap (not blocking correctness)

Fix B costs **2 CPU copies per shadowed buffer per frame** (upload + the blocking `glReadPixels`
copyback). Measured on STK native x86_64 at 1280×720, ~2 active buffers: **~3.1 ms/frame +
~14.8 MB/frame per instance**, bounded to *active* buffers. Real instances run 600×1000 (~35% fewer
pixels) → lower. At 60 fps that's ~19% of the frame budget for one instance; acceptable per
instance for a stable release.

**The scaling risk is aggregate, not per-instance.** PROD runs several redroid on the *same*
daemon and the *same* GPU. The **blocking copyback (`glReadPixels`) serializes GPU→CPU** and is the
real bottleneck as N grows; VRAM (8 GB on a 4060) and NVENC's concurrent-session cap are other
ceilings on N. The deeper issue is the frame **bouncing GPU→CPU→GPU** between processes (daemon,
compositor, NVENC) because cross-process sharing is udmabuf (CPU-linear).

Improvement ladder (host-side first, cheapest first):

1. **dirty-skip** — skip upload/copyback when the udmabuf is unchanged (seqno/hash). Host-only, cheap.
2. **async readback (PBO)** — remove the blocking stall of the copyback. Host-only.
3. **guest-tiled (fix A)** — route layer buffers to host-GEM-tiled via the BLOB path so no CPU copy
   is needed (premise: foreign-*tiled* EGLImage sampling — **unverified**). Host + guest.
4. **ceiling: all-in-GPU** — share a GPU dma-buf render → composition → NVENC so the frame never
   leaves the GPU; only the bitstream crosses. Requires the compositor output *and* NVENC input to
   move to GPU dma-buf.
