# Devlog

Session-by-session log — what was tried, what worked, what didn't, and why. See the
[README](README.md) for the current shape of the problem and the roadmap.

The first entries below happened inside
[redroid-hwenc](https://github.com/fogelmanjg/redroid-hwenc)'s own devlog, while that project was
checking whether its AMD/Intel VA-API encode work would extend to NVIDIA too. It doesn't — NVIDIA
needs its own rendering foundation first — so this history moved here, where the actual ongoing
work lives. Copied verbatim rather than summarized, so nothing about the reasoning gets lost in
translation.

## 2026-09-19 — NVIDIA: real architecture finding, plus an unrelated blocker

Set up a fresh machine from scratch for this one: Docker CE, `nvidia-container-toolkit`
(confirmed working — `docker run --gpus all ... nvidia-smi` succeeds inside a container), and
`nvidia-vaapi-driver` (Debian packages it: `nvidia-vaapi-driver 0.0.13-1`).

**Real finding, worth designing around now rather than discovering later:** unlike Mesa
(AMD/Intel), which bundles VA-API encode support automatically, `nvidia-vaapi-driver` is
**decode-only**. `vainfo` with it loaded lists plenty of decode profiles
(H.264/HEVC/VP8/VP9/AV1, all `VAEntrypointVLD`) and **zero** `VAEntrypointEncSlice` entries. The
RTX 4060 (Ada Lovelace) obviously has strong hardware encode — but it's exposed through NVENC,
NVIDIA's own proprietary API, not through VA-API. This means a future hardware Codec2 component
can't be a single VA-API backend for every vendor — it needs a vendor split: VA-API for AMD/Intel
(see redroid-hwenc), a separate NVENC-based path for NVIDIA (here).

**Unrelated blocker, not chased to a conclusion that night:** redroid itself won't boot on this
particular fresh install. `vold` and `blank_screen` — and only those two, both perfectly normal
64-bit x86-64 PIE binaries with the same `/system/bin/linker64` interpreter as everything else —
fail with `cannot execv(...): No such file or directory` moments after their process is forked,
while `hwservicemanager`/`servicemanager` start fine. Reproduces identically with `--gpus all`
removed and with `androidboot.redroid_gpu_mode=guest` (pure software rendering, no GPU
dependency at all) — so it's not GPU/NVIDIA-toolkit related. Ruled out: image corruption (layer
ID matches the source host exactly), binder device permissions (fixed a real `chmod 666` miss
along the way, different bug, didn't fix this one), storage driver (identical overlay2-on-btrfs
setup works fine on another machine), 32-bit/IA32 emulation (both binaries are 64-bit; kernel
has `CONFIG_IA32_EMULATION=y` anyway), and container-level AppArmor confinement (profile is
correctly `unconfined` for this `--privileged` container). Leading suspicion: a mount-namespace
propagation quirk specific to this fresh Debian trixie + Docker 29.8.1 + containerd 2.3.5
install, since both failing services do their own mount-namespace work at start. Not resolved —
parked separate from the (already answered) VA-API question above.

## 2026-09-19 (same day) — Hunted the boot blocker down: two missing host kernel modules, then the real NVIDIA issue

Picked this back up on a second, independent fresh host (a GTX 1050 Ti machine, also a from-
scratch Docker + nvidia-container-toolkit install) specifically to tell apart "quirk of one
machine" from "something structural." Same crash, identical `cannot execv` signature. Confirmed
this had nothing to do with Docker/containerd version either — downgraded to the exact versions
running on the machine where redroid boots fine (Docker 29.7.2, containerd 2.3.3); crash
persisted unchanged.

The real trail was earlier in `dmesg`, above where the `execv` errors show up (easy to miss if
you only grep for the visible symptom):

```
apexd-bootstrap: Failed to activate .../com.android.tzdata.apex: Could not create loop device
  for .../com.android.tzdata.apex: Failed to open loop-control: No such device
init: Service apexd-bootstrap has 'reboot_on_failure' option and failed, shutting down system.
```

`apexd-bootstrap` — the thing that mounts Android's APEX modules, itself a hard boot dependency
— was failing because **the `loop` kernel module wasn't loaded on the host.** `/dev/loop-control`
existed as a stale device node, but nothing backed it (`lsmod | grep loop` was empty), so opening
it returned ENODEV. That failure trips `apexd-bootstrap`'s `reboot_on_failure`, which makes
Android's init do its own internal soft-reboot — and it's a strictly worse state *after* that
soft-reboot that produces the `vold`/`blank_screen` `execv` errors seen in the earlier entry.
Those were downstream noise, not the cause.

`modprobe loop` got loop devices created, but the APEX *mount* still failed
(`Mounting failed for .../com.android.tzdata.apex: No such device`) — this time because
**`ext4` wasn't registered as a filesystem in the kernel either** (`cat /proc/filesystems` had
no `ext4` line at all, vs. a working host which listed it with `ext4`/`mbcache`/`jbd2` loaded).
`modprobe ext4` fixed that too.

With both modules loaded, redroid boots almost all the way: `vold`, `apexd`, `adbd`,
`gpuservice`, the graphics composer service — all come up clean. **The actual remaining failure
is now squarely an NVIDIA/Mesa incompatibility, not a host config gap:**

```
MESA: Using gralloc header from libdrm/android/gralloc_handle.h. [...] Initializing a fallback
  gralloc as a helper: Using fallback gralloc implementation
libc: Fatal signal 6 (SIGABRT) [...] in tid ... (surfaceflinger)
  #03 SkiaGLRenderEngine::chooseEglConfig
  #04 SkiaGLRenderEngine::create
```

redroid's own vendor gralloc (`gralloc.redroid.so`, built against Mesa/GBM assumptions) isn't
being used — Mesa's client library falls back to a generic gralloc implementation instead, and
SurfaceFlinger's Skia-based render engine then aborts trying to pick an EGL config against
whatever that fallback actually hands it through NVIDIA's proprietary EGL/GL stack. This crashes
`surfaceflinger` in a loop (`exited 4 times before boot completed`), which is why
`sys.boot_completed` never gets set.

**Where this leaves NVIDIA support:** it's not a missing package or a config flag this time — it's
a real vendor HAL incompatibility between redroid's Mesa-oriented gralloc/hwcomposer and NVIDIA's
driver stack. `gpuMode=guest` (pure software rendering, no GPU driver in the loop) should sidestep
this entirely and is worth confirming as a fallback; getting `gpuMode=host` genuinely working on
NVIDIA would mean either an NVIDIA-aware gralloc/hwcomposer HAL (nobody seems to have published
one for redroid) or something narrower fixing just this EGL config negotiation — not yet
investigated further.

**Worth carrying back to `redroid-manager`'s Doctor, independent of the NVIDIA question:** missing
`loop`/`ext4` kernel modules is a real, generic footgun for anyone deploying redroid on a host
that's never needed them before — cheap, high-value checks to add.

## 2026-09-19 (same day) — NVIDIA options, tried in order: guest mode works, two real sub-bugs found, core issue confirmed

Went through the cheap options before assuming a full vendor HAL rewrite is necessary.

**`gpuMode=guest` (pure software rendering) confirmed working on NVIDIA** — boots clean in ~14s,
completely sidesteps the gralloc/EGL crash since no GPU driver is involved at all. Not a real fix
(no hardware acceleration), but a legitimate practical fallback, and useful confirmation that
everything *else* (loop/ext4/binder/Codec2) is solid on this hardware — the remaining problem is
narrowly scoped to `gpuMode=host`'s graphics HAL.

**Checked whether NVIDIA's GBM/Vulkan pieces are actually reaching the container** (they need to,
for any Mesa-side fix to have a chance): confirmed complete. `nvidia-container-toolkit`'s CDI
spec (`/var/run/cdi/nvidia.yaml`) injects `libnvidia-egl-gbm.so`, `nvidia-drm_gbm.so`, the EGL
external platform configs, and the Vulkan ICD (`nvidia_icd.json`) into the container. Nothing
missing here — ruling this out as the cause narrows the problem to an actual negotiation failure,
not an incomplete environment.

**Tried forcing Zink** (Mesa's OpenGL-over-Vulkan driver, hoping to route around NVIDIA's
native EGL/GBM path entirely) via `MESA_LOADER_DRIVER_OVERRIDE=zink` / `GALLIUM_DRIVER=zink` env
vars on the container. Inconclusive as a fix — the crash signature didn't change, and log
evidence suggests these env vars don't actually get honored by the code path in play here
(Android's `platform_android` EGL backend, not a normal desktop Mesa app), so this wasn't a real
test of Zink, just a reminder that the override point needs to be found more precisely if this
route gets revisited.

**Found and fixed a real, separate bug along the way:** the crash logs (once actually read
closely, past the vold/blank_screen detour) showed `EGL-MAIN: failed to open
/dev/dri/renderD128: Permission denied` before the "fallback gralloc" messages. The device node
`--gpus all` creates inside the container is `crw-rw---- root:992` — and `surfaceflinger` runs as
Android's `system` AID, which isn't a member of that group inside the container's (Android-only)
user model. Chmod'ing the device from the *host* has no effect (nvidia-container-toolkit
recreates the node fresh inside the container, not a true bind-mount of the host's permission
bits) — fixed it with `docker exec ... chmod 666 /dev/dri/*` from inside the running container
instead.

**With that permission bug fixed, the actual root cause is confirmed, cleanly, with no more
noise in the way:** `RenderEngine: no suitable EGLConfig found, giving up`, in
`SkiaGLRenderEngine::chooseEglConfig`. Device access is no longer the problem — this is a genuine
EGL config negotiation failure between whatever Mesa's Android-platform fallback gralloc offers
and what NVIDIA's EGL implementation is willing to hand back. redroid's own vendor gralloc
(`gralloc.redroid.so`) apparently isn't even the one being used here (Mesa's log explicitly says
it's using a "fallback gralloc" instead) — so there are really two layered questions now: (1) why
does `gralloc.redroid.so` decline to handle NVIDIA in the first place, and (2) why does Mesa's
own fallback then fail to agree on an EGL config with NVIDIA specifically. Neither answered yet.

**Where this leaves it:** the cheap options are exhausted and didn't produce a fix — this really
does look like it needs actual HAL-level work, not a config/env-var nudge. `gpuMode=guest` stays
the practical fallback for NVIDIA hosts in the meantime.

## 2026-09-19 (same day) — Prior art exists, but it doesn't fit redroid's headless model

Before assuming a HAL rewrite from scratch, searched for whether anyone solved the equivalent
problem in a similar project. They have:
[**waydroid-nvidia**](https://github.com/Shiro836/waydroid-nvidia) gets full GPU-accelerated
Android-in-container on NVIDIA working — real, verified (Minecraft Bedrock, 2ms present-to-present
latency benchmarks). The approach: proxy Vulkan (Mesa Venus) from the Android guest over a unix
socket to a host-side renderer, allocate buffers host-side as NVIDIA block-linear images, and
hand them to the consumer as native NVIDIA dmabufs — no cross-vendor EGL/gralloc negotiation at
all, which is exactly the class of problem hit here.

**The catch that matters for this project:** this architecture requires a real Wayland compositor
(KWin/Plasma, verified) already running on the host — the Android container renders *through*
that existing desktop session, it isn't headless. That's a real, new constraint that doesn't exist
for AMD/Intel today, and matters for the headless-server use case this whole effort cares about.
Porting this approach as-is would mean giving up headless operation specifically on NVIDIA hosts.

Other requirements worth noting if this gets revisited: `nvidia-open`/`nvidia-open-dkms` kernel
modules specifically (not the classic proprietary blob) — not yet confirmed which one was running
on the test machines. Driver 595.71+ with `nvidia-drm.modeset=1`. Turing (RTX 20/GTX 16) or
newer GPUs — the GTX 1050 Ti used for the tests above is Pascal, older than what's verified to
work; the RTX 4060 (Ada) in this same fleet would qualify. Separately, NVIDIA's developer forums
note they don't build `nvidia-utils` against bionic libc — a known ABI friction point in this
space generally, distinct from this specific bug but the same swampy territory.

Not a drop-in fix, but the most concrete lead that exists for this specific problem today.

## 2026-09-22 — Repo split off from redroid-hwenc

redroid-hwenc reached a real, confirmed-on-two-vendors Tier 5 (AMD + Intel, VA-API hardware
encode working end to end for a real app). NVIDIA needs its own foundation first (see README) and
the technical work is unrelated to VA-API encode, so this history moved here rather than
continuing to live inside a project that's actually about something else now. Nothing new
investigated yet in this entry — the four entries above are the starting point, not new findings.

## 2026-09-22 (same day) — The `gpuMode=host` crash was a false diagnosis: driver capability was never actually on

Went hunting for whether "you need a special NVIDIA-flavored Docker" (a claim floating around
online) was real, before touching architecture. It isn't, quite — `nvidia-docker2` (the old
wrapper) is deprecated and archived, fully replaced by `nvidia-container-toolkit`, which runs on
stock Docker CE (already what's installed everywhere in this fleet). But chasing it turned up
something real: `nvidia-container-toolkit` hard-codes `NVIDIA_DRIVER_CAPABILITIES` to
**`utility,compute` only** when it's unset — no `graphics`, no `video`, no `display`. Every prior
test of `gpuMode=host` on NVIDIA (see the three entries above) used bare `--gpus all`, which only
controls GPU *visibility*, never *capabilities* — and `NVIDIA_DRIVER_CAPABILITIES` was never set
anywhere. The earlier "confirmed complete" check of NVIDIA's GBM/EGL/Vulkan pieces reaching the
container was done by reading `nvidia-container-toolkit`'s generated CDI spec on the *host*
(`/var/run/cdi/nvidia.yaml`), not by checking what actually landed inside a *running* container —
that file lists mounts for every capability by construction, so it couldn't have caught this.

Tested on `jgustavo48` (RTX 4060 / Ada, driver 595.91.07, toolkit 1.20.1, driver's own
`nvidia_drm` already has `modeset=Y`). Two real bugs found and fixed on the way to a clean test:

- **`modprobe loop ext4` only loads `loop`.** Classic footgun: `modprobe` treats trailing
  arguments as *parameters* to the first module, not additional module names. `ext4` was silently
  never loaded on this fresh host despite the command appearing to succeed — reproduced the exact
  `apexd-bootstrap`/`No such device` boot failure from the very first NVIDIA entry above, on a
  machine that should've been past that. Fixed with two separate `modprobe` calls. Worth folding
  into `redroid-manager`'s Doctor checks as its own item, distinct from "are the modules loaded at
  all."
- **`/dev/binder*` and `/dev/dri/renderD128` need `chmod 666` from the host / from inside the
  running container respectively** — consistent with bugs already logged in the entries above,
  just re-confirmed on a fresh machine.

With `docker run --gpus all -e NVIDIA_DRIVER_CAPABILITIES=all ...` (graphics libraries confirmed
actually present inside the running container this time — `libnvidia-egl-gbm.so`,
`nvidia_icd.json`, `/usr/lib/x86_64-linux-gnu/gbm/nvidia-drm_gbm.so` all found via `docker exec`,
not just inferred from the host-side CDI file): **the previously-documented crash signature is
gone.** No more `SkiaGLRenderEngine::chooseEglConfig` / `Fatal signal 6`. `surfaceflinger` still
doesn't come up and boot still doesn't complete, but for a completely different, more specific
reason:

```
GRALLOC-GBM: failed to create gbm device
AllocatorHal: failed to open gralloc0 device: Invalid argument
```

**This is real progress, not just a different flavor of the same wall.** Before, Mesa's Android
gralloc was silently declining to even try and falling back to a generic implementation that then
failed to negotiate with NVIDIA's EGL — a vague, one-shot failure. Now redroid's actual vendor
gralloc (`gralloc.redroid.so` / `/vendor/lib64/libgbm.so.1`, tagged `GRALLOC-GBM` in these logs)
is genuinely running and calling `gbm_create_device()` for real, and failing at that specific
call, repeatably.

**Why it fails, reasoned through rather than guessed:** `/vendor/lib64/libgbm.so.1` inside the
container is Mesa's *own* GBM implementation, built against Android's bionic libc as part of
redroid's vendor partition — its `gbm_create_device()` dispatches by matching the DRM driver name
(via `drmGetVersion()`) against Mesa's own compiled-in DRI driver table (`i915`, `radeonsi`,
`amdgpu`, etc.). NVIDIA's driver name isn't in that table, so it fails closed — `EINVAL`, no
usable device. Meanwhile NVIDIA's *actual* real GBM backend
(`/usr/lib/x86_64-linux-gnu/gbm/nvidia-drm_gbm.so`, confirmed present and correctly injected by
CDI) sits under a completely different, glibc-only path — one that Android's bionic-linked vendor
HAL processes have no mechanism to even look in, let alone load a glibc shared object from,
independent of whether the file exists. **This is a real ABI/namespace wall between Android's
guest-side Mesa GBM and NVIDIA's host-side GBM backend, not a missing file or a config knob** —
matches the "NVIDIA doesn't build `nvidia-utils` against bionic" friction point already flagged as
a risk two entries above, now hit directly and concretely instead of just anticipated.

**Where this leaves it:** the driver-capabilities fix is real and worth keeping as standard
practice for every future NVIDIA test (`NVIDIA_DRIVER_CAPABILITIES=all` on every `docker run` from
now on) — it moved the failure from a vague dead end to a precise, understood one. But it also
closes off the hope that this was ever going to be a config-level fix: Android's guest-side gralloc
genuinely cannot talk to NVIDIA's driver directly, cross-libc, cross-namespace. That's exactly the
class of problem `waydroid-nvidia`'s Venus-proxy architecture (see two entries above) was built to
sidestep — route rendering through a host-side process that *can* load NVIDIA's real stack,
instead of expecting the Android guest to do it directly. It remains the strongest lead, now with
direct confirmation (not just analogy) that the guest-direct path is a dead end on this stack.

## 2026-09-22 (same day) — Tier 1: nothing to reuse, but a real separate bug found and a stronger confirmation of the wall

Went looking for whether redroid's own Mesa build already ships some form of host-forwarding
(gfxstream, Venus, anything) before assuming the whole guest/host proxy needs to be built from
scratch — redroid-hwenc's own notes mention this build's Mesa compiling "gfxstream/ANGLE" pieces
for Android. Checked directly inside a running container image (`redroid-jg-15:gapps-official`
on `jgustavo48`): **there is no gfxstream, no Venus, nothing host-forwarding at all.** ANGLE
(`libEGL_angle.so`) is present, but reading `/vendor/bin/gpu_config.sh` directly shows exactly
what it's for — `gpu_setup_guest()` uses it purely as an alternative **software** GLES
implementation (a pick between ANGLE and SwiftShader when no usable GPU is found), completely
unrelated to hardware forwarding. `gpu_setup_host()` only ever sets `ro.hardware.egl=mesa` /
`ro.hardware.gralloc=gbm` — plain native Mesa GBM, no proxy layer of any kind. Nothing to reuse
here; the earlier note was about what Mesa's upstream source tree *can* compile for Android in
general, not what's actually wired into this image. Tier 1 closes clean, just with a "no" instead
of a shortcut.

**Real, separate bug found while reading that script**, worth fixing independent of the NVIDIA
question: `setup_render_node()`'s auto-detect loop only recognizes a fixed driver allow-list
(`i915|amdgpu|nouveau|virtio_gpu|v3d|vc4|msm_drm|panfrost`) when picking a DRI node in `host`
mode. `nouveau` (the FOSS reverse-engineered NVIDIA driver) is in that list — but the proprietary
NVIDIA driver registers itself as `nvidia-drm` in `/sys/kernel/debug/dri/N/name` (confirmed
directly: `nvidia-drm dev=0000:07:00.0`), which matches nothing in the list. Without an explicit
`androidboot.redroid_gpu_node=` override, the auto-detect loop silently never sets
`gralloc.gbm.device` at all on an NVIDIA host, even in explicit `host` mode (whose top-level
branch doesn't check the loop's return value, so `gpu_setup_host()` runs anyway, just with that
property left unset). A real gap worth reporting upstream separately, and worth always passing
`androidboot.redroid_gpu_node=/dev/dri/renderD128` explicitly on NVIDIA hosts going forward.

**But fixing it changes nothing about the actual wall.** Re-tested with both
`androidboot.redroid_gpu_mode=host` and `androidboot.redroid_gpu_node=/dev/dri/renderD128` passed
together (confirmed via `getprop`: `gralloc.gbm.device` correctly set to `/dev/dri/renderD128`,
mode correctly `host`) — `vendor.gralloc-2-0` fails at `gbm_create_device()` with the exact same
`Invalid argument`, crash-loops `surfaceflinger` the same way, boot doesn't complete. Same result
with the device path now provably correct end to end. This rules out "the property just wasn't
set" as an alternate explanation and leaves Tier 0's diagnosis standing on firmer ground: Mesa's
own `libgbm.so.1` (this build's bionic-compiled GBM) simply has no driver backend for NVIDIA's
proprietary stack — only for `nouveau`, the open driver, which isn't what's running here. The
wall holds regardless of which correct device node it's pointed at. Tier 2 (understanding
`waydroid-nvidia`'s Venus-proxy architecture, and specifically whether its Wayland-compositor
requirement is structural or incidental) is next.

## 2026-09-22 (same day) — Tier 2: the Wayland requirement is confirmed incidental, and a correction to Tier 1's "nothing to reuse"

Read `waydroid-nvidia`'s own `docs/architecture.md` directly rather than inferring from the
README's prose. Two outcomes, one of them a real correction to what got written a few hours ago.

**The Wayland/KWin requirement is exactly as incidental as hoped, confirmed by reading the actual
pipeline, not just the marketing description:**

```
Android app ── Vulkan ──▶ guest Mesa Venus (bionic, vulkan.virtio.so)
                              │ Venus protocol over vtest unix socket
                              ▼
                     virglrenderer render server (host)
                              │ real Vulkan
                              ▼
                     NVIDIA proprietary driver ──▶ GPU
                              │ VkImage (block-linear) ─exported▶ dmabuf
                              ▼
       guest gralloc (minigbm vtest backend) imports the dmabuf
                              │
                     hwcomposer.waydroid ──▶ Wayland ──▶ KWin
```

The entire rendering path — guest Venus driver, unix-socket transport, **`virglrenderer`**
(a standalone host process, not KWin) issuing real Vulkan calls against NVIDIA, buffers coming
back as dmabufs — completes with zero involvement from Wayland or KWin. Wayland only shows up in
the *last* arrow, and it's `hwcomposer.waydroid` specifically — Waydroid's own hwcomposer HAL,
written to hand composited frames to a Wayland surface so they appear as a window on the host
desktop — that requires it, not the rendering pipeline itself. The doc's own "why host-side
allocation" section confirms this framing explicitly: the reason buffers must be NVIDIA-native
block-linear is "on a machine whose displays are on the NVIDIA GPU, **KWin** composites on
NVIDIA" — a display-time constraint, not a rendering-time one.

This matters directly for redroid: redroid already has its own hwcomposer HAL
(`vendor.hwcomposer-2-1`, already running today, headless by construction — redroid has never
needed a physical display or a compositor to produce a frame buffer). Nothing about this project
needs `hwcomposer.waydroid`, Wayland, or KWin at all — only the guest-Venus / host-virglrenderer /
gralloc-import chain above it, feeding into redroid's *own*, already-headless hwcomposer instead.

**Correction to this same day's earlier Tier 1 entry:** "nothing to reuse" was too strong.
Searched the actual redroid vendor partition (not just `gpu_config.sh`'s logic) for virtio-gpu/
Venus artifacts and found real ones, already shipped, currently dormant:

```
/vendor/lib64/hw/vulkan.virtio.so     — the exact guest Venus Vulkan driver
/vendor/lib64/dri/virtio_gpu_dri.so   — Mesa's virtio-gpu Gallium/DRI driver
```

`gpu_config.sh` even has a `virtio_gpu` case already (`setprop ro.hardware.vulkan virtio`) — it's
just never reached, because nothing on these test hosts registers a `virtio_gpu` DRI node (redroid
does GPU passthrough via a direct `/dev/dri` bind-mount, not a paravirtualized virtio-gpu device,
so the auto-detect loop never finds one to trigger it). The driver being *present* doesn't mean
the *host-forwarding infrastructure* is present — no `virglrenderer` process, no vtest socket, no
patched minigbm vtest allocation backend exist anywhere in this stack yet — so Tier 1's core
conclusion stands (nothing *wired up and working* to reuse), but "nothing to reuse *at all*" was
inaccurate. The real, corrected picture: the guest half of this bridge is already sitting in the
image; what's missing is everything on the host side, plus (per waydroid-nvidia's own component
map) a real, non-trivial patch to minigbm — their `gbm_mesa_driver/vtest_wrapper.c` is described
as "net-new," i.e. stock minigbm doesn't support vtest-based GPU allocation without it.

**Where this leaves it:** the plan is real and considerably narrower than "port Waydroid's whole
NVIDIA stack." What's actually needed: (1) a host-side `virglrenderer` process running in
vtest/venus mode against the real NVIDIA driver — the project's own patches to `virglrenderer`'s
`vtest/`/`src/venus/` are exactly this piece, (2) redroid's guest props set manually
(`ro.hardware.vulkan=virtio`, `ro.hardware.egl=angle`, `mesa.vn.debug=vtest`,
`mesa.vtest.socket.name=/dev/venus.sock`) instead of relying on the driver-name auto-detect loop,
and (3) minigbm's vtest allocation wrapper, ported from their fork since stock minigbm doesn't
have it. None of it touches Wayland, KWin, or `hwcomposer.waydroid` — redroid keeps its own,
already-headless display path throughout. Tier 3 (minimal headless host-side renderer prototype)
is next: get a bare `virglrenderer` vtest/venus server talking to the real NVIDIA driver, confirmed
working standalone, before wiring anything into redroid's boot process at all.

## 2026-09-22 (same day) — Tier 3: real Venus compute round-trip confirmed on the actual NVIDIA driver, standalone

**Prerequisite discovered first, not assumed**: `waydroid-nvidia`'s own `tests/run-probe.sh`
explicitly requires the **open** NVIDIA kernel module — the closed/proprietary `.ko` has no
DMA-BUF support, and every buffer in this whole approach is one. Checked `jgustavo48` (the RTX
4060 machine, driver 595.91.07): running the closed module (`nvidia-kernel-dkms`). Confirmed with
the user this was worth doing given how central it is (a live gaming/streaming machine, Sunshine
running on it), talked through what does and doesn't change (same userspace either way — GLX/EGL/
Vulkan/CUDA/NVENC libraries are identical, only the `.ko` differs; the one real unknown flagged
was HDMI HDR 4:4:4 output, tied to `nvidia-drm.ko`'s modesetting specifically), then swapped via
NVIDIA's own CUDA apt repo (`nvidia-open` metapackage, pinned to the exact installed 595.91.07 —
Debian's own `contrib` package for this is stuck on a stale, mismatched 550.163.01 and would have
been a real footgun). Dry-run first, confirmed a clean 1:1 swap (`nvidia-kernel-dkms` out,
`nvidia-kernel-open-dkms` in, matching versions, nothing else touched), DKMS build verified
successful for the running kernel *before* rebooting, Secure Boot confirmed disabled (so MOK
signing was a non-issue either way). Rebooted. Came back clean: `NVRM version: ... Open Kernel
Module ...`, `nvidia_drm` modeset still `Y`, Plasma/X11 session, KWin and Sunshine both back up on
their own via autologin/systemd user units, `glxinfo`/`vulkaninfo` both report the real RTX 4060.
No regressions observed; HDR/4:4:4 specifically is the one thing that needs the user's own eyes on
an actual TV connection to fully confirm.

**The actual Tier 3 test**: downloaded the project's own `v0.1.2` GitHub release
(`waydroid-nvidia-host-x86_64-v0.1.2.tar.zst`, checksum verified against the release's
`SHA256SUMS`) rather than building `virglrenderer` from source — it's exactly three files
(`virgl_test_server`, `virgl_render_server`, `libvirglrenderer.so.1`), no NVIDIA-specific host
setup needed beyond the kernel module above. Also found the glibc build of Mesa's virtio/Venus
Vulkan guest driver **already packaged in Debian** (`mesa-vulkan-drivers` ships
`libvulkan_virtio.so` + `virtio_icd.json`) — no need to cross-compile Mesa for this standalone
test at all; that's only required later for the actual Android/bionic guest side.

Two real bugs, found and fixed in order:

1. `virgl_test_server --venus --use-egl-surfaceless --rendernode /dev/dri/renderD128
   --socket-path <path>` starts silently either way — success or failure both produce no output by
   default. The vtest socket got created either way, so "the socket exists" is not proof the
   server is healthy. Needed `VIRGL_LOG_LEVEL=debug` to get real diagnostics at all.
2. With that on, the actual failure was `proxy: failed to exec
   /usr/local/libexec/virgl_render_server: No such file or directory` — `virgl_test_server` forks
   a sandboxed helper process (`virgl_render_server`, the one that actually holds the Vulkan
   context) at a **hardcoded** path, not relative to wherever the binaries happen to sit. The
   release tarball ships it as a plain file alongside the others, expecting the AUR
   package/systemd unit to install it to that path — running ad hoc from an extracted tarball
   needs that done manually. Fixed with a plain `cp` to `/usr/local/libexec/virgl_render_server`
   (creating the dir) plus `libvirglrenderer.so.1` into `/usr/local/lib` + `ldconfig` so the helper
   process's own dependency resolves too.

**With both fixed, the real test — `tests/vnprobe.c`, compiled locally against Debian's system
`libvulkan-dev`** (a real Vulkan compute pipeline: shader module, descriptor set, command buffer,
dispatch, fence wait, mapped-memory readback, checked value-by-value against the expected
computed result — not a toy, the same rigor this project holds itself to elsewhere) **— passed
outright, first real run after both fixes**:

```
device: Virtio-GPU Venus (NVIDIA GeForce RTX 4060)
PASS: 65536 elements computed correctly on 'Virtio-GPU Venus (NVIDIA GeForce RTX 4060)'
```

The full chain — Debian's packaged Mesa Venus Vulkan driver (client) → `VTEST_SOCKET_NAME` unix
socket → `virgl_test_server` → `virgl_render_server` → the real, open-module NVIDIA driver → RTX
4060 → 65536 correctly computed values read back — works standalone, no Wayland, no redroid, no
Android anywhere in the loop yet. This is the exact shape of bridge redroid needs, proven to
actually carry real GPU work end to end on this hardware before touching redroid's boot process at
all. Tier 4 (real integration into redroid) is next: get this same host renderer reachable from
inside a redroid container, with redroid's *own* dormant guest Venus driver
(`vulkan.virtio.so`, found in Tier 2) talking to it instead of this standalone test client.

## 2026-09-22 (same day) — Tier 4, first real finding: the prebuilt gralloc wrapper isn't a drop-in, checked before assuming

Started Tier 4 by checking whether `waydroid-nvidia`'s own guest-side release could shortcut
things the way the host release did for Tier 3. Downloaded and checksum-verified
`waydroid-nvidia-guest-android-x86_64-v0.1.2.tar.zst` and `-guest-prebuilts-v0.1.2.tar.zst`.
Found exactly the file Tier 2 flagged as genuinely missing — `vendor/lib64/libgbm_mesa_wrapper.so`,
the built vtest gralloc backend — plus their own `vulkan.virtio.so` build and (not needed here)
their `hwcomposer.waydroid.so` and a patched LineageOS 20 `surfaceflinger` binary, both specific
to Waydroid's own Android base and not something to mix into redroid's.

**Checked whether it's actually a drop-in before assuming it is**, since redroid's real
`gralloc.gbm.so` was already read directly in Tier 1/2: `strings` on it shows it links straight
against `libgbm.so.1` and calls the standard GBM C ABI (`gbm_create_device`, etc.) — no
indirection. `readelf --dyn-syms` on their `libgbm_mesa_wrapper.so`, by contrast, exports exactly
**one** symbol: `get_gbm_ops` — a custom vtable-style entry point, not the standard GBM ABI at
all. This means their file only works with a gralloc dispatcher that already knows to `dlopen()`
it and call `get_gbm_ops()` — a patch to minigbm's *own* internal backend-selection logic that
lives in Waydroid's fork, not in redroid's stock, unpatched gralloc/minigbm. Dropping the file
into redroid's vendor partition as-is would do nothing; nothing in redroid's `gralloc.gbm.so`
would ever call it.

**Where this actually leaves Tier 4**: the "one real missing piece" framing from Tier 2 was
correct about *what's* missing (a vtest-aware GBM allocation backend) but understated *how* it
has to be delivered for redroid specifically — not as a foreign wrapper file, but as a proper
minigbm build with the vtest backend compiled in *as a normal backend*, exporting the standard
`gbm_*` symbols redroid's `gralloc.gbm.so` already calls, so it becomes a genuine drop-in
replacement for the vendor partition's existing `libgbm.so.1`. That means building minigbm from
source against the Android NDK, with `waydroid-nvidia`'s `src/minigbm-vtest/vtest_wrapper.c` (or
the reasoning in it) adapted into a standard backend rather than used through their custom
dispatch hook — real cross-compile work, not a config change or a binary copy, and meaningfully
more than what Tiers 0-3 needed. Their own `vulkan.virtio.so` build is likely fine to reuse as-is
(same standard Vulkan ICD entry points redroid's own copy already uses) — the gralloc layer is
the one piece that needs real source work. Paused here to decide how deep to go on this build
before spending the hours it needs.

## 2026-09-22 (same day) — Tier 4: a real minigbm backend, built end to end, blocked by a linker namespace mismatch

Went ahead with the real build. Found something that changes the whole plan for the better first:
a full local AOSP checkout for this exact redroid build already exists on disk
(`~/aosp-redroid-15`), including `external/minigbm` — the actual source this image's gralloc HALs
trace back to, and a working build container (`redroid-builder`) already used for prior work.

**Real discovery, checked rather than assumed**: `gralloc.cros.so` and `gralloc.gbm.so` are
**prebuilts** in this tree (`device/redroid-prebuilts/Android.mk`, `LOCAL_SRC_FILES := prebuilts/
$(TARGET_ARCH)/lib/...`) — not built by the normal `m` product build at all. `gralloc.gbm.so`
links Mesa's own `libgbm.so.1` (confirmed earlier); `gralloc.cros.so`, by contrast, has
`backend_amdgpu`/`backend_i915`/`backend_virtgpu`/etc statically linked in — genuinely minigbm's
`drv.c` dispatch, matching this exact `external/minigbm` checkout. Two different gralloc
implementations exist side by side in the vendor partition; redroid's `gpu_config.sh` just always
picks `gbm` (Mesa) in host mode, never `cros` (minigbm). This means the real target for a new
backend is minigbm's `cros` build, reachable via `ro.hardware.gralloc=cros` — not Mesa's `gbm` at
all, and not something `gpu_config.sh` currently ever selects.

**Wrote a new minigbm backend**, registered for DRM driver name `nvidia-drm` (the string
`drmGetVersion()` actually reports for this hardware — confirmed back in Tier 0). Used
`dumb_driver.c`'s existing `INIT_DUMB_DRIVER_WITH_NAME` macro as the starting shape (the simplest
real backend in the tree, already registers `backend_nouveau` the same way) — this first pass
uses minigbm's generic `DRM_IOCTL_MODE_CREATE_DUMB` path (every real KMS driver supports it,
including `nvidia-drm.ko` with `modeset=1`), so it's CPU-mappable linear buffers only, no GPU
acceleration yet — a canary to validate the whole build→deploy→test loop cheaply before writing
the much larger vtest/Venus-based real backend. Registered in `drv.c`'s `drv_backend_list[]`
alongside the existing entries.

**Built successfully with Soong**, end to end, inside `redroid-builder`: `lunch
redroid_x86_64-ap3a-userdebug && m gralloc.minigbm` — first build (Soong analysis phase from a
`out/` that had never actually been built), ~16 minutes, exit 0. Confirmed the new backend's
string (`nvidia-drm`) is genuinely compiled into `libminigbm_gralloc.so` — the real backend
library that the thin `gralloc.minigbm.so` HAL shim dynamically depends on (a two-file split this
Soong config produces, different from the prebuilt's single statically-linked file, discovered by
comparing `NEEDED` entries).

**Deployed for a real test**: copied both new `.so` files (64 and 32-bit) into a fresh container
as `gralloc.cros.so` / `libminigbm_gralloc.so`, plus a patched `gpu_config.sh` that sets
`ro.hardware.gralloc=cros` specifically when the detected driver is `nvidia-drm` (leaving every
other vendor's existing `gbm` selection untouched — a real, driver-conditional change, not a
blanket override). **New, different, more specific failure** — real progress, not a repeat:

```
vndksupport: Could not load /vendor/lib64/hw/gralloc.cros.so from sphal namespace:
  dlopen failed: library "libdmabufheap.so" not found: needed by ... in namespace sphal.
```

`libdmabufheap.so` genuinely exists on the system partition (confirmed present) — this is Android's
linker **namespace** isolation refusing to let a vendor HAL loaded through the `sphal` namespace
see it, not a missing file. This build's Soong defaults for `libminigbm_gralloc` pull in
`libdmabufheap`/`libgralloctypes`/`libnativewindow` as direct dependencies — a newer, Gralloc4-
style dependency set this specific redroid image's actual deployed linker/VINTF configuration
apparently doesn't expose to vendor HALs (the original prebuilt `gralloc.cros.so` never needed any
of these — confirmed via its own, much smaller `NEEDED` list read back in Tier 1). Two real paths
forward, neither chased tonight: (1) find and flip whatever Soong config selects the older,
simpler allocation path (avoiding the new dependency entirely) that the original prebuilt was
clearly built with, or (2) fix the actual VINTF/linkerconfig namespace rule to expose
`libdmabufheap.so` to `sphal`. Real, understood, scoped blocker — not a mystery — paused here for
the day.

## 2026-09-23 — Tier 4: gralloc actually loads and allocates — the wall moved to EGL, exactly where expected

Picked back up on `jgustavo48` (Wake-on-LAN from `jgustavo-server01`, same LAN — reloaded
`loop`/`ext4`/`binder` and re-chmod'd the binder nodes, none of which survive a reboot).

**Path 1 from yesterday (find a Soong flag to skip `libdmabufheap`) turned out to be a dead end,
checked rather than assumed**: removed it from `minigbm_cros_gralloc_defaults`'s `shared_libs` and
rebuilt — real compile failure, `cros_gralloc_driver.h` genuinely `#include`s
`BufferAllocator/BufferAllocator.h` from that library. Yesterday's "nothing in the source
references it" check was wrong because it grepped for the string `dmabufheap`, and the actual
usage is via that header path and a `BufferAllocator` class name — neither contains that
substring. Reverted the removal immediately; lesson logged so the same mistake doesn't repeat.

**Path 2 (fix the namespace) also didn't pan out as expected, but a simpler fix did**: added
`libdmabufheap.so` to `/system/etc/llndk.libraries.txt` and rebooted a fresh container — the
generated `/linkerconfig/ld.config.txt` **did not change at all**; grepping it for `dmabufheap`
came back completely empty, meaning `linkerconfig` isn't sourcing the `sphal` namespace's allowed
list from that plain text file the way its LLNDK role would suggest (or something else about this
image's boot path bypasses that step) — not fully understood, and not worth the time to fully
understand tonight. Skipped straight to the pragmatic fix instead: **same-partition libraries never
cross the namespace boundary at all**, already proven by `libgralloctypes.so` (present on both
`/system` and `/vendor`, never triggered the error). Copied `libdmabufheap.so` (both ABIs) from
`/system/lib*/` straight into `/vendor/lib*/` before boot. That one error disappeared completely.

**A second, different missing library then surfaced** (progress, not a regression):
`gralloc.cros.so` also wants plain `libdrm.so`, while this image only ships the versioned
`libdrm.so.2` (the original prebuilt was built against that older SONAME convention; this Soong
config's default emits the newer unversioned one). Same fix shape, cheaper this time — no need to
copy a whole library, just `ln -s libdrm.so.2 libdrm.so` in both vendor lib dirs; same real ABI,
different name. Created live on an already-crash-looping container and picked up on the very next
restart attempt, no reboot needed.

**With both fixed, `gralloc.cros.so` genuinely loads and works**:

```
MESA: Using gralloc0 CrOS API
```

No more `vndksupport`/`dlopen failed` anywhere in the log — a real, clean load, confirmed on
several consecutive service restarts. `vendor.gralloc-2-0` no longer exits with status 1 at all.
**This is the actual fix for the bug chased since Tier 0** — the buffer-allocation half of the
NVIDIA wall is closed: minigbm's real backend dispatch (`drv_get_backend()` matching `nvidia-drm`)
now succeeds where Mesa's own GBM never could.

**`surfaceflinger` still crashes — but at a different, later, and expected point**:

```
Abort message: 'no suitable EGLConfig found, giving up (... vendor: Android ... Client API: OpenGL_ES)'
```

This is architecturally correct and not a setback: gralloc (buffer *allocation*) and EGL
(GPU *rendering*) are separate components. Fixing gralloc only closes half the wall from Tier 0 —
`ro.hardware.egl` is still `mesa` (`gpu_setup_host()` never touches it), so SurfaceFlinger's
RenderEngine is still asking Mesa's own EGL/GBM implementation to create a context, which still
has no NVIDIA backend, for the exact reason established back in Tier 0. The dumb-buffer canary
backend was never meant to produce real 3D acceleration by itself — it was built specifically to
validate the write→build→deploy loop cheaply before writing the real vtest/Venus backend. It did
exactly that, and did it while also landing a genuine, permanent fix (buffer allocation actually
works now).

**Where this leaves it, precisely scoped**: the remaining wall is EGL/rendering only, and the fix
shape is already known and already proven standalone in Tier 3 — `ro.hardware.egl=angle` (already
shipped in this image) on top of Venus (`ro.hardware.vulkan=virtio`, `mesa.vn.debug=vtest`,
`mesa.vtest.socket.name=...`, matching `waydroid-nvidia`'s own architecture doc) talking to the
same `virgl_test_server`/`virgl_render_server` host process already confirmed working against the
real RTX 4060. Next concrete step: extend the dumb-buffer backend into the real vtest-based GPU
allocator (the actual point of Tier 4), and set the EGL/Vulkan props alongside it, so gralloc and
EGL are both talking to the same host renderer instead of gralloc alone.

## 2026-09-23 (same day) — Tier 4: real Venus-backed gralloc, and RenderEngine genuinely stands up Vulkan on the RTX 4060

Rewrote the backend for real. Yesterday's dumb-buffer canary proved the write→build→deploy loop;
today it got replaced with an actual minigbm `struct backend` (`nvidia_venus.c`, registered as
`backend_nvidia_venus` for driver name `nvidia-drm`, replacing the dumb-buffer registration
entirely so there's no name collision) that allocates over the same vtest wire protocol confirmed
standalone in Tier 3 (`VCMD_CREATE_RENDERER` handshake, `VCMD_RESOURCE_ALLOC_GPU`, fd received via
`SCM_RIGHTS`) — this time implemented against minigbm's real `bo_create`/`bo_import`/`bo_destroy`/
`bo_map`/`bo_unmap`/`resource_info` callbacks instead of a bespoke vtable, so it's a genuine
backend the rest of minigbm's dispatch and the cros_gralloc mapper layer treat like any other.
Read `<sys/system_properties.h>` value `mesa.vtest.socket.name` directly, matching the same
property name Venus's Vulkan side already uses — one socket, one property, both sides agree on it
without any new plumbing.

Also patched `gpu_config.sh` further: `setup_vulkan()` gained an `nvidia-drm` case setting
`ro.hardware.vulkan=virtio` + `mesa.vn.debug=vtest` + `mesa.vtest.socket.name=/dev/venus/venus.sock`
(mirroring `waydroid-nvidia`'s own architecture doc), and `gpu_setup_host()` now sets
`ro.hardware.egl=angle` specifically for `nvidia-drm` instead of `mesa` — ANGLE-on-Venus is the
real GPU path, matching Tier 2's research.

Built clean with Soong (confirmed the actual exit code explicitly this time, not just the tail of
a piped command — yesterday's silent failure taught that lesson). Deployed against a real
`virgl_test_server` this time run with `--multi-clients` (a real boot makes several sequential
connections, unlike the one-shot Tier 3 probe), with its socket bind-mounted from the host into
the container at `/dev/venus/venus.sock` via a shared directory — no code needed to know
Docker exists, just a systeem property naming a path both sides serve.

Also carried forward the two library fixes from earlier today (`libdmabufheap.so` copied into
`/vendor/lib*`, `libdrm.so` symlinked to `libdrm.so.2`) — a fresh container needs both every time,
they're not something the build itself produces.

**Result — real, measured progress on the actual goal, not a canary this time**:

```
ANGLE: Renderer (Vulkan 1.1.274 (NVIDIA Virtio-GPU Venus (NVIDIA GeForce RTX 4060) (0x00002808)))
RenderEngine: renderer: ANGLE (NVIDIA, Vulkan 1.1.274 (... RTX 4060 ...), NVIDIA-24.0.0.8)
```

The "no suitable EGLConfig found" abort from every earlier attempt is **completely gone**.
SurfaceFlinger's RenderEngine now genuinely creates a Vulkan device against the real GPU through
Venus and reports its real name — the EGL/rendering half of the wall chased since Tier 0 is now
also cracked, not just the gralloc/allocation half from earlier today. The host renderer log
confirms it isn't a fluke: `vtest_gpu_alloc: allocating on "NVIDIA GeForce RTX 4060"` — a real
allocation request reached the host and was serviced.

**Still crashes, but three steps deeper and in a precisely diagnosable place**:

```
Abort message: 'output buffer not gpu writeable'
  SkiaRenderEngine::drawLayersInternal -> drawHolePunchLayer -> Cache::primeShaderCache
```

This is Android's shader-cache-priming step doing a real test draw into a gralloc-allocated
buffer, and Skia's own Vulkan import path asserting the buffer isn't usable as a render target.
Scoped to this backend's own `bo_create()`: the `VCMD_ALLOC_GPU_FLAG_MAPPABLE` flag translation
logic (or the `format_modifier` reported back through `resource_info()`) isn't correctly
distinguishing "real GPU-renderable buffer" from "CPU-mappable buffer" for whatever `use_flags`
combination this specific priming call passes — not a mystery, a debuggable flag-mapping bug in
code written today, not an architectural wall. Next step: trace exactly which `use_flags` this
call passes and fix the mapping so a genuinely renderable (non-mappable, real modifier) buffer
comes back for it.

## 2026-09-23 (same day) — Chasing "output buffer not gpu writeable" further: real per-call evidence, ruled out the easy explanations

Added logging (`__android_log_print`, tag `nvidia_venus`) directly to `bo_create()` to see the
real `use_flags` per call instead of guessing. Real data, not a repeat: the failing buffer is a
**720x1280 buffer, `use_flags=0x25`** (`BO_USE_SCANOUT | BO_USE_RENDERING | BO_USE_TEXTURE`) — a
genuine render request, correctly translated to `alloc_flags=0x2` (SCANOUT only, **not**
MAPPABLE) — which should route to the host's real GPU-renderable Vulkan-image path, not the
CPU/udmabuf one (confirmed by reading `virglrenderer-vtest/vtest_gpu_alloc.c`: the two paths are
entirely separate functions, `vtest_gpu_alloc_gpu()` vs `_cpu()`, selected purely by that flag).
The backend logs `bo_create 720x1280: OK fd=8 stride=2880` — success, from inside
`vendor.gralloc-2-0`'s own process — no error anywhere in the allocation path itself.

**Read the actual AOSP assertion source** (`RenderEngine::validateOutputBufferUsage`,
`frameworks/native/libs/renderengine/RenderEngine.cpp`): it checks
`buffer->getUsage() & GraphicBuffer::USAGE_HW_RENDER` on the `GraphicBuffer` C++ object itself —
and `GraphicBuffer::initWithSize()` only sets that field from the *original caller's requested*
usage, and only `if (err == NO_ERROR)` from the allocator. Traced the actual call site
(`Cache::primeShaderCache`, `frameworks/native/libs/renderengine/skia/Cache.cpp:704-708`): the
failing buffer (`dstBuffer`) is explicitly constructed with
`GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE` — the request itself is correct.

**Tried the obvious mitigation, found it doesn't work — and *why* it doesn't is itself real
information**: `SurfaceFlinger.cpp` exposes real, official properties
(`debug.sf.prime_shader_cache.hole_punch`, `.solid_layers`, etc.) gating each individual priming
draw. Set all of them to `false` for the `nvidia-drm` case. Result: the crash's backtrace offset
*shifted* (skipped past `drawHolePunchLayer`, as expected) but the **identical** abort still fires
from a *different* draw call moments later. Checked `Cache.cpp` exhaustively: `dstTexture` (the
same buffer) is used by well over a dozen draw calls, several unconditional
(`drawBlurLayers` gated only by `renderengine->supportsBackgroundBlur()`, not any settable prop)
or gated by properties that don't cover every path. **This rules out "some priming step doesn't
handle this buffer correctly"** — every single draw into this specific buffer fails identically,
which means the buffer itself never becomes genuinely GPU-writable in the first place, regardless
of which code tries to use it first. Disabling priming steps one at a time was never going to be
the real fix; reverted that framing.

**Where this leaves it, honestly**: allocation succeeds (my code, confirmed), the request is
correct (AOSP's code, confirmed), and yet the resulting buffer isn't usable as a render target by
the time ANGLE/Skia gets to it. The likely remaining suspects, not yet checked: (1) something in
`cros_gralloc_buffer.cc`'s own post-allocation handling that doesn't correctly carry render
capability into the `native_handle_t`/AHardwareBuffer descriptor for a *non-DRI* backend it wasn't
originally written against (every existing minigbm backend is a real local DRM driver;
`nvidia_venus` is the first one whose buffers come from a remote process entirely — some assumption
elsewhere in that gralloc layer may implicitly expect that), or (2) something ANGLE's own Vulkan
image-import path checks on the `AHardwareBuffer` (via
`vkGetAndroidHardwareBufferPropertiesANDROID`-style queries) that this backend's buffer doesn't
satisfy even though its Vulkan-side allocation on the host was created with the right
`VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT`. A real, narrower, well-evidenced next step — not a
rabbit hole — for the next session: instrument or trace the cros_gralloc→AHardwareBuffer→ANGLE
import path specifically, since both endpoints (host-side Vulkan image creation, backend's own
`bo_create`) are now independently confirmed correct.

## 2026-09-23 (same day) — Three real, root-cause bugs found and fixed; the wall moves to Vulkan/EGL native-buffer import

Picked the trail back up with the exact plan the last entry laid out: trace the import path
directly instead of guessing further. Found three separate, real, independently-confirmed bugs,
each one exposing the next once fixed — this is the real story of why "output buffer not gpu
writeable" resisted every earlier theory: it was never one bug, it was three stacked in a row,
and each earlier fix attempt was correct but insufficient because the *next* one masked the result.

**Bug 1 — `bo->handle` held a raw fd, not a GEM handle (this backend's own bug).** Reread
`drv_bo_get_plane_fd()` in `drv.c` line by line: it calls
`drmPrimeHandleToFD(bo->drv->fd, bo->handle.u32, ...)` — meaning every minigbm backend is expected
to store a real, *local* GEM handle in `bo->handle`, valid on this driver's own DRM fd, which
`drv_bo_get_plane_fd()` re-exports to a fresh fd on demand. This backend was instead storing the
raw fd received from the host directly as `bo->handle.s32` — a fd number, not a GEM handle,
meaningless to `drmPrimeHandleToFD()` on this device. That call failed with ENOENT every single
time, silently, and **this — not anything about the render request or Skia's shader-cache
priming — was the actual original cause of "output buffer not gpu writeable" all along**: the
allocation was failing deep inside `cros_gralloc_driver::allocate()` (`goto destroy_hnd`, no
distinctive log at that exact site), so `GraphicBuffer::initWithSize()`'s `usage = inUsage` line
never ran, `usage` stayed 0, and the later `validateOutputBufferUsage()` check failed for a buffer
that was never actually allocated — not because it wasn't "gpu writeable" in any deeper sense.
Fixed by importing the fd via `DRM_IOCTL_PRIME_FD_TO_HANDLE` into a real local GEM handle right
in `bo_create()`, and switching `bo_import`/`bo_destroy`/`bo_unmap` to minigbm's own existing
generic helpers (`drv_prime_bo_import`, `drv_gem_bo_destroy`, `drv_bo_munmap`) instead of
reimplementing the same ioctls — they already do exactly this, correctly, and reusing them is both
less code and a stronger correctness guarantee than a hand-rolled equivalent.

**Bug 2 — a real double-free in AOSP's own `cros_gralloc_driver::allocate()`, never triggered
before.** Fixing bug 1 let allocation proceed further than it ever had for this GPU — and hit a
Scudo "invalid chunk state" heap-corruption abort in `allocator@2.0-s`. Traced the crash to
`cros_gralloc_buffer::~cros_gralloc_buffer()` calling `drv_bo_destroy(bo_)` unconditionally
(confirmed by reading its destructor directly) — and `allocate()`'s own `destroy_hnd:` cleanup
label calls `drv_bo_destroy(bo)` *again*, explicitly, on the same `bo`, whenever a failure occurs
*after* the local `buffer` unique_ptr already owns it (e.g. the `initialize_metadata()` failure
path). Once `buffer` goes out of scope at the `return ret;` right after, its destructor destroys
`bo` a second time. This is real AOSP source, unrelated to this backend, and had plausibly never
fired before in this codebase because every previous NVIDIA attempt failed *earlier* (bug 1, before
`buffer` was ever constructed) — genuinely new territory, first execution of this exact code path
on this hardware. Fixed with a one-line guard: only call the explicit `drv_bo_destroy(bo)` at
`destroy_hnd:` `if (!buffer)` — otherwise let the unique_ptr's own destructor handle it exactly
once.

**Bug 3 — `initialize_metadata()` called unconditionally, also real AOSP source, also newly
exposed.** With the double-free fixed, allocation failed cleanly (no crash) with "Failed to
initialize metadata: failed to get metadata region" → "Buffer does not have reserved region." —
traced to `cros_gralloc_driver::allocate()` calling `buffer->initialize_metadata(descriptor)`
unconditionally, while the reserved region backing that metadata is only ever created a few lines
earlier `if (hnd->reserved_region_size > 0)`, itself gated on `descriptor->enable_metadata_fd`.
When the caller (redroid's `gralloc0_alloc()` shim) doesn't request `enable_metadata_fd`, no
region exists to initialize — and nothing ever checked that before trying. This is the clearest
sign yet that `gralloc.cros.so` (minigbm's real backend dispatch) has plausibly **never been
exercised through a real boot on this AOSP tree before** — every earlier redroid GPU
(AMD, Intel) used Mesa's separate `gralloc.gbm.so` in host mode, never `cros`. Fixed by gating the
`initialize_metadata()` call on the same `descriptor->enable_metadata_fd` condition already used
for creating the region in the first place.

**With all three fixed, buffer allocation is now genuinely, fully correct** — confirmed via the
`nvidia_venus` logging: every real format/size combination the caller needs succeeds cleanly, no
crashes, no silent failures; the only remaining "Failed to allocate" is a single harmless format
probe (`format 59`, not one this backend registers support for, exactly as it should behave for
an unsupported format on real hardware too).

**The wall moved one level deeper, to Vulkan/EGL's own native-buffer import — a real, different,
more specific problem than anything above**:

```
D skia: Could not create EGL image, err = (0x300c)   [EGL_BAD_PARAMETER]
```

traced through `GaneshBackendTexture` → `SkiaRenderEngine::mapExternalTextureBuffer` →
`GrAHardwareBufferUtils::MakeGLBackendTexture` (confirmed via the `RenderEngine: ... SkiaGL Backend
(Ganesh)` log line that GL, not Vulkan, is the active Ganesh backend here — meaning ANGLE's own
`eglCreateImageKHR(..., EGL_NATIVE_BUFFER_ANDROID, ...)` is what's failing, internally, presumably
by itself needing to import the AHardwareBuffer into *its own* Vulkan context via
`VK_ANDROID_external_memory_android_hardware_buffer` — a genuinely different Vulkan extension than
the `VK_EXT_external_memory_dma_buf` this whole pipeline (host allocation, Venus transport) is
built around. ANGLE and Skia are both prebuilt/vendored-as-source-but-effectively-fixed here, so
this isn't a bug in code written for this project — it's a real, substantive architecture question
about whether Venus's guest-side Vulkan driver even implements/needs to implement the ANDROID
hardware buffer external-memory extension for AHardwareBuffer reimport to work, distinct from the
dma-buf path already proven working for host-side allocation. Not chased further tonight — a real
frontier, not a rabbit hole, and a good place to pick back up.

## 2026-09-23 (same day) — Traced one level further into Mesa itself: `vn_android.c` exists, the exact rejection point doesn't (yet)

Checked the obvious first question before assuming Venus is missing the extension outright:
`external/mesa3d/src/virtio/vulkan/vn_android.c` is real, present, ~1080 lines, with genuine
`VK_ANDROID_external_memory_android_hardware_buffer` support code
(`vn_android_image_from_anb`, `vn_android_get_ahb_format_properties`, etc.) — so this isn't a
"Venus doesn't support AHardwareBuffer at all" situation. The extension exists; something more
specific about *this* buffer is what it rejects.

Traced the property-query chain it depends on: `vn_android_gralloc_get_buffer_properties()` calls
Mesa's own `u_gralloc` abstraction, which for CrOS gralloc (`u_gralloc_cros_api.c`) dispatches to
the legacy `gralloc_module_t::perform()` op `CROS_GRALLOC_DRM_GET_BUFFER_INFO` — implemented in
`gralloc0.cc`'s `gralloc0_perform()`, which calls this backend's own `resource_info()` directly
(confirmed by reading it) — a completely different, independent code path from the
reserved-region/metadata machinery bugs 2 and 3 fixed earlier today. `vn_android`'s own check —
`if (info.modifier == DRM_FORMAT_MOD_INVALID) { vn_log(...); return false; }` — would explain the
failure exactly if it fired, but on paper this backend's `resource_info()` returns a real,
non-invalid modifier value (whatever the host's `vkGetImageDrmFormatModifierPropertiesEXT`
reported), so nothing here should trip it.

**Checked empirically rather than trusting the paper trail**: redeployed (no rebuild needed —
`vulkan.virtio.so` is an unmodified prebuilt) and grepped fresh logs for `vn_log`'s own output
strings (`u_gralloc_get_buffer_basic_info failed`, `Unexpected DRM_FORMAT_MOD_INVALID`) around the
`Could not create EGL image, err = (0x300c)` failure. **Neither appeared** — meaning either this
exact branch isn't where the rejection happens, or Mesa's own logging at that call site is below
whatever verbosity level reaches logcat by default (not yet confirmed which). Genuinely
undetermined which, tonight — the honest state is "the failure is somewhere in or downstream of
`vn_android_image_from_anb`, not yet isolated to a specific line," not "confirmed to be X."

**Where this leaves it**: real progress in scope (ruled out the reserved-region/metadata bugs as
the cause of *this* specific failure, confirmed the AHardwareBuffer-support code genuinely exists
in this Mesa build), but the exact rejection point inside `vn_android.c`'s import chain is still
open. Next session: either force Mesa's debug logging verbose enough to surface `vn_log` output
reliably, or add a temporary printf directly in `vn_android_image_from_anb_internal` (this is
local, buildable Mesa source, same NDK/build path already used for `vulkan.virtio.so` in
`waydroid-nvidia`'s own `build/mesa/build.sh` recipe) to nail the exact call that returns
non-`VK_SUCCESS`.

## 2026-09-23 (same day) — Build environment for Mesa is ready; traced the real call chain across three codebases; the exact rejection point still isn't pinned down, and now we know why

Set up what's actually needed to build Mesa's guest Venus driver from source, matching
`waydroid-nvidia`'s own documented recipe: installed `meson`/`ninja` on the host, downloaded
Android NDK r27c to `/opt/android-ndk` (this AOSP checkout's own bundled
`prebuilts/ndk/current/` turned out to be headers/sources only, no actual toolchain binaries —
the real NDK needs to come from Google directly). Confirmed the local `external/mesa3d` checkout
here is a genuine, clean git tree (AOSP's own upstream mirror) that should work directly with
`waydroid-nvidia`'s meson cross-file recipe without needing a separate clone.

**Before spending a build cycle, traced the real call chain by hand across three separate
codebases (Mesa, AOSP frameworks, ANGLE) — this by itself corrected a wrong assumption from
earlier tonight**: the crash goes through `EGL_NATIVE_BUFFER_ANDROID`, which in ANGLE's Vulkan
backend (`DisplayVkAndroid::createExternalImageSibling`,
`external/angle/src/libANGLE/renderer/vulkan/android/`) is handled by
`HardwareBufferImageSiblingVkAndroid` — genuinely the **AHardwareBuffer** import path
(`vkGetAndroidHardwareBufferPropertiesANDROID`), not the ANB/WSI-swapchain path
(`vn_android_image_from_anb`) chased earlier — those are two different Vulkan mechanisms that
happen to share the word "native buffer." `ValidateHardwareBuffer`/`initImpl` in
`HardwareBufferImageSiblingVkAndroid.cpp` confirmed `EGL_BAD_PARAMETER` (`0x300c`) is ANGLE's
*generic* fallback for any non-`VK_SUCCESS` result here — it doesn't distinguish which underlying
Vulkan call actually failed, which is exactly why the EGL-level error alone couldn't localize
anything further.

**Checked the two real prerequisites for Venus even offering the AHardwareBuffer extension**,
since `vn_physical_device_get_native_extensions()` only sets
`ANDROID_external_memory_android_hardware_buffer = true` when the *renderer* (the host side)
exposes both `EXT_image_drm_format_modifier` and `EXT_queue_family_foreign`. Wrote a tiny
standalone probe (`list_exts.c`, ~30 lines) reusing the exact same Tier 3 vtest connection method
— no Android boot needed — enumerating `vkEnumerateDeviceExtensionProperties` over the real
Venus/vtest connection. **Both prerequisites are confirmed present**, ruling that out cleanly.
(The probe's own report that `ANDROID_external_memory_android_hardware_buffer` itself is absent is
expected and uninformative — it's gated behind `#if DETECT_OS_ANDROID`, true only in the real NDK
Android build, not in this Debian-packaged `libvulkan_virtio.so` used for the standalone test.)

**Found why every earlier `vn_log` grep came up empty, and it isn't the log content**:
`vn_log()` (`vn_common.c`) tags every message `"MESA-VIRTIO"` at `MESA_LOG_DEBUG` priority — not
`"anb"`, `"vn_android"`, or `"u_gralloc"` as I'd been grepping for (those are inside the *message
text*, which should still substring-match — but a completely clean, tag-scoped, verbose-priority
query (`logcat -d -s MESA-VIRTIO:V`) *also* came up completely empty). Since `MESA-VIRTIO`-tagged
lines are real and appear elsewhere in this same project's history (Tier 0's original crash logs
show them), their total absence here is itself the real finding: **none of `vn_android.c`'s
existing `vn_log()` call sites are being reached at all** for this failure — not the ones in
`vn_android_gralloc_get_buffer_properties`, not the ones in `vn_android_get_ahb_format_properties`,
not the ones in `vn_android_image_from_anb_internal`. The rejection happens *before* any of them —
either inside ANGLE's own code prior to calling into Mesa, or in a Mesa function this session
hasn't read yet.

**Where this leaves it**: three codebases now understood in real detail (ANGLE's dispatch,
Venus's extension negotiation confirmed correctly wired end to end, AOSP's u_gralloc→gralloc0
bridge), the actual failure point still not pinned to a line — but for a well-understood, now much
narrower reason (wrong log tag assumption, corrected) rather than an open mystery. The build
environment is ready and waiting; next session's most direct move is a real Mesa build with a
`fprintf(stderr, ...)` dropped at the very top of `HardwareBufferImageSiblingVkAndroid::initImpl`
peers on the ANGLE side (also locally buildable, `external/angle`) and/or at the top of
`vn_GetAndroidHardwareBufferPropertiesANDROID`'s actual entry point on the Mesa side (not yet
located — `vn_android_get_ahb_format_properties` is the *helper*, not the public Vulkan entry
point that calls it) — bypassing Android's log-level system entirely, since it's demonstrably not
reliable for this specific investigation.

## 2026-09-23 (same day) — Built the instrumented Mesa driver; found the crash isn't in Mesa at all — it's two infra bugs and one real, deeper Venus gap upstream of it

Set up the standalone Mesa cross-build for real this time. `waydroid-nvidia`'s recipe needed two
small fixes not mentioned anywhere: meson 1.3.2 calls the fallback option `force_fallback_for`,
not `allow-fallback-for` (renamed at some point upstream), and this AOSP `external/mesa3d`
checkout needs `python3-mako` (`meson.build` checks for it explicitly, otherwise fails before
configuring anything) and a `libdrm` wrap (`meson wrap install libdrm` — not vendored in this
tree's `subprojects/`). With both fixed, `ninja -C ... src/virtio/vulkan/libvulkan_virtio.so`
built clean on the first real attempt: 244 targets, no errors. Instrumented
`vn_android.c`'s `vn_GetAndroidHardwareBufferPropertiesANDROID` (the real entry point ANGLE calls)
and its helpers with unconditional prints — switched from `fprintf(stderr, ...)` to
`__android_log_print(ANDROID_LOG_ERROR, "REDROID-DIAG", ...)` partway through, since stderr from a
library loaded into `surfaceflinger` has no guaranteed path to `logcat`, while `__android_log_print`
does (confirmed via `strings`/`readelf --dyn-syms`: the tag is embedded, `liblog.so` was already a
linked dependency, `__android_log_print` resolves `UND` against it).

**Never got to test a single one of those prints — the deploy itself would not boot stably long
enough to matter**, and chasing that turned into the real work of this session. Three real,
independently-confirmed problems, in the order they were found:

**1. Two freshly-created test containers sharing one GPU/vtest server crash-loop the whole
Android container, not just Vulkan.** Created a second test container (`jg-t4-diag2`) alongside
the already-running, stable `jg-t4-dbg3` to test the new library — it died with exit code 129
(SIGHUP) every ~15-20s, no matter what was deployed into it, even a byte-for-byte copy of dbg3's
own known-good, untouched `vulkan.virtio.so`. Root-caused by elimination: stopped `dbg3` and the
*exact same* fresh-container recipe survived past 5 minutes immediately. Never fully diagnosed
*why* two guests fighting over one `virgl_test_server --multi-clients` instance destabilizes the
whole container rather than just failing GPU calls cleanly — logged as a real constraint for all
future testing on this box (single GPU, single test container at a time) rather than chased
further, since the instructions returned by the answer already point at the practical fix.

**2. `docker cp`-deployed test containers need `libdrm.so -> libdrm.so.2` reapplied on *every*
fresh container, and skipping it fails silently at the worst possible layer.** Established
routine for `gralloc.cros.so` from Tier 4's own earlier sessions; forgot to reapply it to a new
container built from scratch today. Consequence was not a gralloc error — it was
`vkEnumerateInstanceVersion` itself, the very first Vulkan loader call, returning
`VK_ERROR_OUT_OF_HOST_MEMORY` with **zero indication it was a missing-library problem**, because
`vulkan.virtio.so` (which needs `libdrm.so`, confirmed via `readelf -d`) never got far enough
through `dlopen()` to report why. Re-running the symlink fix without touching anything else made
this specific failure disappear completely on the next `surfaceflinger` restart.

**3. Once both of the above were out of the way, `SurfaceFlinger` chose the GL Skia backend
instead of Vulkan by default — an aconfig flag (`vulkan_renderengine`) gates it, and it isn't
flipped in this build — which is a separate, older bug from the two above (this is why the
original `EGL_BAD_PARAMETER` investigation's own "RenderEngine confirmed creating a real Vulkan
device" note from earlier sessions was evidently against a differently-configured test run, not
this checked-in `gpu_config.sh`).** Forced it directly with
`setprop debug.renderengine.backend skiavkthreaded` (checked first, ahead of the aconfig flag, in
`SurfaceFlinger.cpp`'s `chooseRenderEngineType()`) — added permanently to `gpu_config.sh`'s
`nvidia-drm` branch. This got `SkiaVK Backend (Ganesh)` selected and logged for the first time all
session.

**With all three fixed, hit a new, real, precisely-diagnosed wall — not Mesa, not our own code:**
`RenderEngine`'s `VulkanInterface::init()` now aborts with *"Vulkan device does not support
sufficient external semaphore sync fd features. exportFromImportedHandleTypes 0x0 (needed 0x10)
compatibleHandleTypes 0x0 (needed 0x10) externalSemaphoreFeatures 0x0 (needed 0x3)"* — i.e.
`VK_KHR_external_semaphore_fd`'s `SYNC_FD` handle type, which `SurfaceFlinger` requires
unconditionally for its Android-native-fence compositor pipeline. Confirmed by direct comparison,
same running `virgl_test_server`, same GPU: the **host** NVIDIA driver fully supports it
(`vulkaninfo` on jgustavo48 lists `VK_KHR_external_semaphore_fd` as a real device extension) but
it **never reaches the guest** — `list_exts` against the live vtest connection shows
`VK_KHR_external_semaphore` (the base extension) present but `_fd` absent from the 108 extensions
actually forwarded. Checked this AOSP tree's own `external/virglrenderer/src/venus/vkr_common.c`
(line 97): its static allowlist already has `.KHR_external_semaphore_fd = true` — so either this
generic AOSP mirror isn't the same source `waydroid-nvidia`'s prebuilt v0.1.2 binaries were built
from, or there's a runtime capability check beyond the allowlist that's failing specifically here.
Not yet resolved — this is the real next-session target, and it sits **upstream of** the whole
`EGL_BAD_PARAMETER`/AHardwareBuffer chase from earlier tonight (RenderEngine has to finish
initializing as Vulkan at all before any AHardwareBuffer import would even be attempted), which
means today's fixes make the AHB investigation *reachable* through a real boot for the first time,
rather than resolving it directly.

## 2026-09-24 (same night) — Found waydroid-nvidia's own fix for exactly this, hand-ported it, and it worked: real NVIDIA GPU acceleration booted redroid to the home screen for the first time

Went looking for how `waydroid-nvidia` itself solves the `VK_KHR_external_semaphore_fd` gap,
since it's the same fundamental problem (Venus over vtest, NVIDIA host, container/LXC use case)
this project has been chasing independently. Found the real repo
([`Shiro836/waydroid-nvidia`](https://github.com/Shiro836/waydroid-nvidia) — not the empty
`waydroid-nvidia/waydroid-nvidia` name) and its `patches/` directory, which turned out to contain
exactly this project's next two walls, already solved, as real patches against upstream
virglrenderer and Mesa:

- **`patches/virglrenderer/0001-...sync_file...patch`**: adds a whole new vtest wire command,
  `VCMD_SYNC_EXPORT_SYNC_FILE`, letting the host resolve a pending venus timeline sync point to
  its `VkFence` and export a real kernel `sync_file` fd from it (`vkGetFenceFdKHR` +
  `VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT`) — legal specifically because vtest's target use
  case is client and server sharing the same kernel (LXC/container), unlike a real VM. **Already
  present in the host binaries this project has been using** (`waydroid-nvidia`'s `v0.1.2`
  release, published *after* this patch's date) — confirmed via `strings` on
  `virgl_test_server`/`libvirglrenderer.so.1` showing `vtest_sync_export_sync_file`/
  `vkr_queue_export_fence_sync_file`. No host rebuild needed.
- **`patches/mesa/0001-...sync_fd...patch`**: the matching *guest* side in
  `vn_renderer_vtest.c` — queries `VCMD_PARAM_HAS_VENUS_SYNC_FD`, and when present, sets
  `info->has_external_sync = true` and wires up `sync_ops.export_syncobj`. **This is the piece
  actually missing** — this project's own Mesa build (vanilla AOSP mirror) hardcodes
  `has_external_sync = false` unconditionally, matching yesterday's finding exactly.
- **`patches/mesa/0002-...dma_buf...patch`**: a second, related gap — `bo_ops.create_from_dma_buf`
  is also hardcoded `NULL` in vanilla Mesa's vtest transport. Realized this would matter *before*
  even applying it, since `vn_get_memory_dma_buf_properties()` — deep in the AHardwareBuffer
  import path this project has been chasing since Tier 4 began — calls
  `vn_renderer_bo_create_from_dma_buf()` unconditionally.

Both Mesa patches target upstream desktop Mesa (`gitlab.freedesktop.org/mesa/mesa`, base
`a8ce4d8f`), not this project's AOSP mirror — the two trees have drifted enough (missing
intermediate `VCMD_*` command IDs entirely) that `git apply`/`git am` failed outright. Hand-ported
both onto this tree instead, keeping upstream's exact wire-protocol numbers
(`VCMD_SYNC_EXPORT_SYNC_FILE = 39`, `VCMD_PARAM_HAS_VENUS_SYNC_FD = 3`,
`VCMD_RESOURCE_IMPORT_BLOB = 40`) so it stays wire-compatible with the already-deployed,
already-patched host binaries without needing to touch them. See
[`patches/mesa/`](patches/mesa/) for the ported patch, the two originals kept for reference, and
the full explanation.

**Rebuilt, redeployed, and immediately hit a *third* bug** — this time genuinely new, not
described in either waydroid-nvidia patch: `vn_android_gralloc_shared_present_usage_init_once()`
aborts with `assertion "_vn_android_gralloc.front_rendering_usage" failed`. Traced it to a
32-bit-truncation bug in minigbm's own `gralloc0.cc`: `GRALLOC_DRM_GET_USAGE`'s
`BUFFER_USAGE_FRONT_RENDERING` is `(1ULL << 32)`, but both minigbm's local variable and Mesa's own
call-site output parameter are plain `uint32_t` — the bit is silently lost on **both** ends of
this legacy ABI, so the query always "succeeds" while reporting exactly 0. Rather than widen a
legacy ABI on both sides for a flag this project doesn't need, softened Mesa's assert to accept
that as a legitimate outcome.

**With all three fixes in place, RenderEngine initialized as real Vulkan for the first time ever
in this project**: `Vulkan device supports sufficient external semaphore sync fd features` →
`Success init Vulkan interface in 228.9 ms` → `GaneshVkRenderEngine::create: successfully
initialized GaneshVkRenderEngine`. Immediately after, the exact `REDROID-DIAG` instrumentation
dropped into `vn_android.c` the night before — sitting untested since a build-environment
detour — started firing for real, repeatedly, against real gralloc buffers:
`vn_GetAndroidHardwareBufferPropertiesANDROID called` → `vn_android_get_ahb_format_properties ->
0` → `dma_buf_fd = 25` → `vn_get_memory_dma_buf_properties -> 0 (alloc_size=65536
mem_type_bits=0x3)` → `vn_GetAndroidHardwareBufferPropertiesANDROID SUCCESS`, over and over, for
different buffer sizes/formats. **This is the exact `EGL_BAD_PARAMETER` wall from Tier 4's
opening — resolved, not worked around**: it was never a bug in the AHardwareBuffer import
logic itself, which was correct the whole time; it was blocked from ever running by the two
missing vtest transport capabilities above.

`sys.boot_completed` reached `1`. `surfaceflinger` stayed up, same PID, no restart loop.
`screencap` from inside the guest shows Android's real setup wizard ("Hi there" / language
picker / START button) — composited through real Vulkan RenderEngine, through Venus, through a
real NVIDIA RTX 4060, for the first time in this project. Saved as
[`docs/tier4-first-boot-nvidia-venus.png`](docs/tier4-first-boot-nvidia-venus.png). The image has
a visible horizontal line-tearing/corruption artifact — legible, not a crash, but a real
correctness bug still open, almost certainly a stride/row-pitch mismatch somewhere in this
project's own buffer plumbing (`nvidia_venus.c`'s minigbm backend is the prime suspect, being the
one piece of this whole chain written from scratch rather than ported from a working reference).
**This is Tier 5's actual next target**: find and fix that stride bug, then confirm a real,
undistorted rendered frame.

## 2026-09-24 (later the same night) — Tier 5: ruled out the stride theory, ruled out cache coherency, found a much better-supported lead in the brand-new sync_fd path itself

Started from the leading theory above (a stride/row-pitch bug in `nvidia_venus.c`). Killed it
with one cheap test: took three more `screencap`s back to back of the exact same static "Hi
there" screen. **All three came back with different corruption patterns and different
checksums.** A real stride bug is deterministic — same static frame, same wrong math, same wrong
picture every time. Non-deterministic corruption on unchanging content means a race, not a
logic bug. Checked the actual stride math anyway while there (`vtest_gpu_alloc_cpu`'s host-side
`ALIGN(width * bpp, 256)`, confirmed against real logged values like `720x1280 -> stride=3072`)
— it's correct.

**Next theory: missing CPU/GPU cache coherency on the shared-kernel udmabuf memory.** This
backend had no `bo_invalidate`/`bo_flush` at all (every other minigbm backend has them). Added
them using the generic `DMA_BUF_IOCTL_SYNC` ioctl (the right primitive here specifically because
vtest's target deployment is client and server sharing one kernel — a real dma-buf, not a
virtualized transport, so the standard Linux mechanism applies directly; a device-specific ioctl
like i915's `SET_DOMAIN` wouldn't). Rebuilt (`m gralloc.minigbm` in the `redroid-build-t4`
Soong container — hit one fresh snag: the `libdrm-2.4.134` meson subproject fetched for last
night's standalone Mesa build had its own `Android.bp`, colliding with `external/libdrm`'s;
deleted the extracted subproject directory, since Soong only needs `external/libdrm` and the
meson wrap was purely for the unrelated standalone build), redeployed, retested. **No change** —
same kind of non-deterministic corruption. Added temporary always-on logging to confirm the
hooks even fire: **zero calls, ever**, across a full boot and multiple screenshots. Traced why:
the active lock path on this Android 15 build is the newer AIDL `IMapper` v5
(`cros_gralloc/mapper_stablec/Mapper.cpp`), whose `lock()`/`unlock()` call
`cros_gralloc_driver::lock()`/`unlock()` directly — `drv_bo_invalidate`/`drv_bo_flush` are only
reachable through the *separate*, caller-optional `flushLockedBuffer()`/`rereadLockedBuffer()`
AIDL methods, which nothing in this path calls. Kept the fix anyway (correct regardless, harmless,
useful for any caller that does use those methods) but it's confirmed not the active mechanism —
see `patches/minigbm/README.md`'s update.

**Traced what `cros_gralloc_driver::lock()` actually does instead**: `cros_gralloc_sync_wait(acquire_fence,
...)` — it does wait on a real Android sync fence before returning a CPU pointer, which is the
*correct* design (the producer's fence, not a manual cache flush, is what's supposed to gate a
safe CPU read). Read `cros_gralloc_sync_wait()` itself
(`cros_gralloc_helpers.cc`): `if (fence < 0) return 0;` — a negative fence value is treated as
"already signaled, nothing to wait for." **This is exactly the convention today's own
`vn_queue.c` patch introduced**: `vn_create_sync_file()` now accepts `*out_fd >= -1` as success,
where `-1` means "the host says this already retired." If the *acquire fence* SurfaceFlinger
attaches to the buffer it hands off to the next consumer (`screencap`, in this case) comes from
this exact code path and is `-1` when the GPU work is *not actually done yet*, `screencap` would
read the buffer with zero wait — a textbook non-deterministic torn-read, matching every symptom
observed (mostly-correct content, since the GPU is usually fast enough anyway; occasional
partial corruption, since "usually" isn't "always"; different every capture, since it's a race).

Traced *why* a premature `-1` is plausible without finding a definitive smoking gun yet: guest's
`vn_create_sync_file()` submits the GPU work and, on the very next line, asks to export a
sync_file for that same work — two separate messages over the *same synchronous vtest socket*,
each under its own short-lived `sock_mutex` lock (not one held across both). The host's
`vtest_sync_export_sync_file()` (virglrenderer, `vtest_renderer.c`) answers by scanning
`ctx->timelines[ring].submits` for a still-pending entry that references this exact sync object
at the requested value — if it isn't there, the response is unconditionally "already signaled,"
with no distinction between "genuinely retired already" and "hasn't been registered as pending
yet." Whether the host's own submit-handling registers that bookkeeping entry synchronously
within the same command dispatch (safe) or only later via an async callback (racy) is *not yet
confirmed* — that's the concrete next step, and it requires reading/instrumenting
`virglrenderer`'s own `vkr_queue_sync_submit`/`vtest_submit_cmd2` server-side handling, which
means setting up a build environment for `virglrenderer` itself (this project only has Mesa's
build environment so far; the host binaries in use are `waydroid-nvidia`'s own prebuilt release,
already includes the untouched, still-marked-WIP-by-upstream sync_fd code as-is).

**Tested the cheap version of that theory directly**: added a diagnostic-only 2ms `usleep()` in
guest-side `vtest_sync_export_syncobj()` before asking the host to export the fence, rebuilt,
redeployed, recaptured. **No change** — same kind of corruption, same non-determinism. 2ms is a
very long time for a simple UI composite on an RTX 4060; if the bug were "the host hasn't
finished its own internal bookkeeping list update yet," that gap should have papered over it
completely. Reverted the delay (kept out of the published patch) — this specific mechanism is
very likely not it, though not conclusively ruled out for other timing scales.

**Went straight to the actual bytes instead of theorizing further.** `screencap`'s raw dump mode
(`screencap /path` with no `-p` — a 16-byte header, width/height/format/dataspace, followed by
tightly-packed RGBA, no padding) gives a clean way to inspect real pixel values without a PNG
codec in the way. Confirmed the header: `720x1280`, `RGBA_8888` — matches the buffer already
being traced (`bo_create 720x1280 ... stride=3072`). Read actual pixel bytes along a fixed
column: real, correct Android/Material background blue — `(66, 133, 244, 255)` — alternating with
**exactly `(0, 0, 0, 0)`** — not noise, not stale data, literally untouched, zero-filled memory (a
fresh memfd page that was never written). Measured the run-lengths of zero vs. non-zero pixels
along a row: **every run is an exact multiple of 16 pixels (64 bytes)** — `96, 32, 48, 16, 64, 32,
16, 32, 96, 32, 16, 16, 48, 16, 32, 16, 96, 16, ...`. Across the whole 1280-row buffer: 41 rows
entirely zero, 1 row entirely written, 1238 rows a mix — always quantized to that same 16-pixel
grain.

**This rules out both prior theories outright and points somewhere much more specific.** Not a
stride/row-pitch bug (those corrupt whole-row alignment, not a sub-row 64-byte grid — and the
pattern would be identical every capture, not different each time). Not a simple
"cache/DMA-visibility hasn't happened yet" race either — that would leave *stale old content*
where a write hasn't landed, not a hard `(0,0,0,0)`, and it wouldn't naturally quantize to a fixed
64-byte grid. A 64-byte-aligned, exactly-quantized pattern of "written vs. genuinely never
written at all" is the signature of a **tiled/block-linear GPU memory layout being read back as
if it were plain row-major linear** — i.e. something in this chain (most likely wherever
`vtest_gpu_alloc_cpu`'s "always linear, CPU stride == GPU stride" assumption meets whatever
Vulkan operation actually populates this buffer — a `vkCmdCopyImage`-style blit from
`RenderEngine`'s real rendered frame into this CPU-visible destination) isn't actually writing
in the flat linear order everyone downstream assumes, leaving real content in some 64-byte-wide
columns/blocks and never touching the memory in between.

**Found the exact source within the hour.** `RenderEngine` uses Skia directly
(`GaneshVkRenderEngine`) for its own Vulkan backend — that's a completely separate codebase from
ANGLE (ANGLE is the GLES-over-Vulkan layer used by *apps*, not by `SurfaceFlinger` itself; a wrong
turn earlier in this same session). Skia's own AHardwareBuffer-to-VkImage import
(`external/skia/src/gpu/ganesh/vk/AHardwareBufferVk.cpp`,
`make_vk_backend_texture`) hardcodes `VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;`
unconditionally — with its own `TODO` comment already admitting it: *"Check the supported
tilings... to see if we have to use linear. Add better linear support throughout Ganesh."*
Confirmed empirically this is genuinely the active path (added logging at Mesa's
`vn_android_get_image_builder` — the *different*, ANB-specific helper that correctly builds a
real explicit-modifier chain — and confirmed it never fires for this 720x1280 buffer at all,
only for an unrelated 30x30 one with a real vendor-tiled modifier). This lines up exactly with
the byte-level evidence: `OPTIMAL` here means the real NVIDIA driver (via Venus) writes into this
buffer using its own proprietary block-linear addressing, while every CPU reader (`screencap`,
gralloc's `lock()`) interprets the exact same bytes as plain row-major linear — the 64-byte-grid
pattern is that addressing mismatch made visible.

**Patched it two ways and tested on real hardware — and the obvious fix made things
measurably worse.** Added a check in both Skia's `make_vk_backend_texture` and (for
completeness, since it shares the identical hardcoded pattern with an identical justifying
comment) ANGLE's `AhbDescUsageToVkImageTiling`: when the `AHardwareBuffer`'s usage indicates real
CPU access (`AHARDWAREBUFFER_USAGE_CPU_READ`/`WRITE_MASK` != `NEVER`), request
`VK_IMAGE_TILING_LINEAR` instead — reasoning that a buffer needing genuine CPU byte access simply
cannot be validly `OPTIMAL`, and this project's `vtest_gpu_alloc_cpu` memfd+udmabuf backing has no
real tiled allocation to begin with. Built a full standalone ANGLE (Soong module `libEGL_angle`/
`libGLESv2_angle`, `~15` minutes) to test the ANGLE side (confirmed unused by this path, no visible
effect either way), then rebuilt `surfaceflinger` itself (Skia is statically linked in via
`libskia`/`libskia_renderengine`, so the real fix needs a `surfaceflinger` rebuild, not just a
shared-lib swap) with the `LINEAR` change. **Result: substantially worse** — raw pixel dumps went
from "real content alternating with structured 64-byte zero blocks" to "almost entirely zero,
essentially no legible content at all." The real NVIDIA driver, via Venus, evidently does not
handle `LINEAR` tiling for AHB import correctly at all here — not merely "unsupported for
`INPUT_ATTACHMENT` usage" as Skia's/ANGLE's own comments specifically call out, but broken for
this basic case too. **Reverted both changes cleanly**, rebuilt, redeployed, and confirmed a
fresh boot reproduces exactly the original (better) partially-legible corruption — the revert is
clean and this is genuinely back to Tier 4's baseline, not a regression.

**Where this leaves Tier 5**: the system boots and runs end-to-end with real GPU acceleration —
this isn't a hard blocker, `sys.boot_completed=1` and `surfaceflinger` stays up, and the actual
UI is legible under the corruption. The root cause is now fully identified and located to a
specific line in a specific, buildable file — but the "obvious" fix is empirically proven wrong
on this real hardware/driver combination, which is itself valuable: it rules out a whole category
of solution. What's actually needed is not a tiling-mode switch but an **explicit untiling
readback step** — the real driver's own block-linear layout is opaque to any non-driver reader by
design, so something has to ask the driver itself to produce a genuinely linear copy before the
CPU (or `screencap`, or anything else) touches the memory. Concretely, that likely means: keep
`OPTIMAL` for the image the GPU actually renders into, and add a real `vkCmdCopyImage`-to-a-
separate-genuinely-linear-buffer step (or find and correctly use whatever untiling mechanism
Venus/the host driver already exposes for exactly this) before handing pixels back to a CPU
reader — a distinct, separate buffer/copy step, not a property of the single AHB-imported image.
That's a real, scoped, next-session architectural task now that the wrong path (tiling-mode
switch) is conclusively ruled out.

## 2026-09-25 (same session, continued) — Built a virglrenderer environment, found waydroid-nvidia already had a real fix for this on the shelf, and independently reproduced why its own author backed away from it

Went looking at how the **host** allocates the CPU-mappable buffer in the first place, since the
guest-side tiling experiments were exhausted. Cloned real upstream virglrenderer
(`gitlab.freedesktop.org/virgl/virglrenderer`) at the *exact* base commit `waydroid-nvidia`'s own
patches target (`dc35e4d`, unlike Mesa's drifted AOSP mirror) and applied all four of its
virglrenderer patches (`0001` sync_fd export, `0002` dma_buf import, `0003` listen backlog,
`0004` gpu-alloc + global-priority) plus the standalone `vtest_gpu_alloc.c`/`.h` files - **applied
and built clean on the first try**, producing a real `virgl_test_server`/`libvirglrenderer.so.1`
from source for the first time in this project (previously only ever used `waydroid-nvidia`'s
prebuilt release binaries).

Reading `vtest_gpu_alloc.c` in full while there surfaced something important: it already contains
a **complete, working, real-Vulkan implementation of a linear, host-visible, renderable image**
(`vtest_gpu_alloc_image()` with `linear=true` - explicit `DRM_FORMAT_MOD_LINEAR` modifier,
`VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT` so the GPU can render into it,
`HOST_VISIBLE|HOST_CACHED` memory, exported via a real `vkGetMemoryFdKHR`, with `rowPitch`
read back from the driver's own `vkGetImageSubresourceLayout()` rather than hand-computed). But
`vtest_gpu_alloc_cpu()` - the function actually used for every `MAPPABLE` (CPU-visible) buffer,
including screenshot destinations - doesn't call it. It uses a separate, much simpler memfd +
`/dev/udmabuf` path instead, under a comment from the original author: *"experiment control:
udmabuf-first (NVIDIA-linear path suspected of breaking hwcomposer's own SW buffers)"*. In other
words: the "real" fix already exists in this exact codebase, and its own author already suspected
it was broken and shelved it in favor of the cruder fallback - without (as far as this project
can tell) ever having confirmed it either way.

**Confirmed it themselves.** Rewired `vtest_gpu_alloc_cpu()` to call the existing
`vtest_gpu_alloc_image(..., true, ...)` path instead of the memfd/udmabuf one - a small, surgical
change reusing code that was already there and already built cleanly. Backed up the original host
binaries, deployed the patched build, restarted everything, rebooted the guest.

**Result: real, reproducible breakage, immediately** - not the subtle 64-byte-grid corruption from
before, but a hard failure. The host's `virgl_render_server` log filled with
`vkQueueSubmit resulted in CS error` / `ring_submit_cmd: vn_dispatch_command failed` on every
single `surfaceflinger` connection attempt, tearing down the Vulkan context each time
(`destroying context N (surfaceflinger) with a valid instance`) and forcing `surfaceflinger` to
retry from scratch repeatedly before finally limping to a boot-completed state that rendered as a
**flat, completely blank white screen** - no corruption pattern at all, but also zero legible
content, strictly worse than the OPTIMAL-tiling baseline. This is an actual command-stream
rejection by the real NVIDIA driver when this specific combination (an explicitly-linear,
host-visible, dedicated-allocation, dma_buf-exported image, later bound as a live Vulkan render
target by a completely different process/context across the vtest boundary) gets used for real
rendering, not merely a misinterpretation-after-the-fact like the tiling experiments were.
**Independently reproduces, for the first time with hard evidence, exactly what the original
`vtest_gpu_alloc_cpu` author's comment already suspected** - this is a real, confirmed dead end,
not merely an untested caution.

Reverted cleanly: restored the original backed-up host binaries (`virgl_test_server`,
`libvirglrenderer.so.1`, `virgl_render_server` at both its normal path and the hardcoded
`/usr/local/libexec/virgl_render_server` sandbox location), confirmed checksums match the
pre-experiment originals exactly, restarted, rebooted the guest, and confirmed a screenshot
reproduces the exact known-good (partially-legible-under-corruption) baseline again.

**What this rules out, concretely**: any fix that makes the CPU-mappable buffer a *real, directly
GPU-renderable* Vulkan image - whether via a bare tiling-mode change (yesterday's ANGLE/Skia
experiment) or via a fully-correct, driver-native linear allocation with an explicit modifier and
GPU usage flags (today's host-side experiment, using code the project itself already had written
and built). Both independently fail, for different reasons (misread corruption vs. outright
command-stream rejection), suggesting the *combination* of "renderable" and "CPU-visible" for a
single buffer crossing the vtest/venus boundary is fundamentally unreliable on this stack, not
just a matter of getting one flag or one struct field right.

**What's actually left to try, in order of how invasive it is**:
1. Keep the screenshot/`AHB`-imported image `OPTIMAL` (as upstream does, and as this project now
   confirms is the *more* stable of the two options), and add a genuinely separate second buffer
   plus an explicit `vkCmdCopyImage`/`vkCmdBlitImage` step - GPU renders into the `OPTIMAL` image
   as it already does today, then a *driver-native* copy (which correctly understands both
   layouts, since it's the same driver on both sides) transfers the result into a truly separate,
   never-rendered-into, always-linear destination buffer that only the CPU ever touches. This is
   real, standard practice on other platforms and doesn't require the single buffer to serve both
   roles at once - the actual gap here is that neither this project's own `nvidia_venus.c`
   backend nor Skia's AHB import code currently perform this second copy at all.
2. Investigate whether `virgl_render_server`'s `vkQueueSubmit` failure has a specific, fixable
   cause (a missing barrier, wrong queue family, wrong sharing mode) rather than being a hard
   platform limit - the log's `CS error` is generic and hasn't been traced further than confirming
   it happens and reliably tearing down the whole context.
3. Look at whether NVIDIA's own proprietary tools/extensions expose a supported way to read back
   an `OPTIMAL` image's real pixel data (an official untiling path) rather than assuming Vulkan's
   standard `vkCmdCopyImage` machinery is what's needed.

The `virgl_test_server`/`virgl_render_server`/`libvirglrenderer.so.1` build environment set up
today (real upstream source at the exact patch base commit, meson-buildable, confirmed working as
a drop-in replacement for `waydroid-nvidia`'s prebuilt release) is real, reusable infrastructure
for whichever of the above gets picked up next - this was the missing piece before today (Mesa's
build environment existed; virglrenderer's didn't).

## 2026-09-25 (same session) — Checked whether the corruption is screencap-specific by testing scrcpy: it isn't

Before investing days in the two-buffer fix above, checked a much cheaper question first: does
the corruption actually reach the *practical* use case (watching/recording the screen), or is it
narrowly a `screencap`/raw-CPU-lock artifact that a real consumer like video mirroring might
route around entirely (e.g. via a GPU-native encoder path that never touches the buffer from the
CPU at all)? Connected `adb` directly to the container's Docker bridge IP
(`adb connect 172.17.0.2:5555` - no port publishing needed, host and container share the bridge
network) and ran `scrcpy --no-window --no-audio --record=... --time-limit=3` headless (no X
display on this SSH session), then pulled a frame out of the recording with `ffmpeg -update 1`.

**Same corruption, clearly present in the actual video output** - same style of horizontal noise
bands, same legible-text-under-noise character as `screencap`'s output. This makes sense on
reflection rather than being a surprise: this project hasn't done Tier 6/7 (hardware
decode/encode) yet, so without a real NVENC-backed encoder, Android's `MediaCodec` falls back to
a *software* H.264 encoder for scrcpy's virtual-display mirroring, and software encoders need a
CPU-readable RGBA source to convert to YUV - hitting the exact same broken CPU-lock/tiled-misread
path as `screencap`, not some separate hardware pipeline.

**Practical implication, worth carrying into whatever's picked up next**: this isn't a narrowly-
scoped "screenshots are ugly" bug - today, *every* available way to get pixels out of this guest
for viewing or recording goes through the same broken path, because there is currently no
alternative to a CPU-based encode. That raises (but doesn't resolve) an interesting strategic
question for next time: a **real hardware encoder (Tier 7, NVENC)** might sidestep this whole
problem for the video/streaming use case specifically, since hardware video encoders typically
consume a GPU-native (tiled) surface directly through a dedicated hardware block, never touching
it from the CPU at all - if so, Tier 7 could deliver a correct-looking video/streaming path well
before Tier 5's own two-buffer fix is built, even though `screencap`/any genuine CPU pixel read
would still need Tier 5's fix regardless. Not attempted this session - flagged as a real
prioritization option for whoever picks this back up.

## 2026-09-25 (new session) - Decision: shelve Tier 5, pursue Tier 7 first, and use the encoder to answer Tier 5 in reverse

Picked this project back up specifically to act on the prioritization question the previous
session ended on. Decision made explicitly before touching any code: don't build Tier 5's own
two-buffer untiling fix and then put an encoder on top of it - do the trip in reverse. Build
Tier 7 (NVENC) first, since a real hardware encoder consumes the driver's native tiled surface
directly and never asks for a CPU pointer at all. If that holds up on real hardware, Tier 7
answers Tier 5's practical (video/streaming) half by construction, without needing Tier 5's fix
as a prerequisite - `screencap`/any genuine raw-CPU-pixel read would still need it, but that's no
longer blocking anything.

First checked whether this is even structurally possible before writing any spike code, by
rereading `nvidia_venus.c` (the minigbm backend from Tier 4): `nvidia_venus_bo_create()` only sets
the host's `VCMD_ALLOC_GPU_FLAG_MAPPABLE` flag when `use_flags` includes `SW_READ_OFTEN`/
`SW_WRITE_OFTEN`/`SW_READ_RARELY`/`SW_WRITE_RARELY`/`LINEAR` - `HW_VIDEO_ENCODER` alone isn't in
that list. That means a buffer gralloc allocates purely for `GRALLOC_USAGE_HW_VIDEO_ENCODER` (no
`SW_READ`) already, today, with zero changes needed, comes back from the host's
`vtest_gpu_alloc_gpu()` as a real, `OPTIMAL`/DRM-modifier-tiled, GPU-only allocation - exactly the
shape a hardware encoder wants, and exactly the shape Tier 5's whole problem was about buffers
that *also* need to be `SW_READ`. The guest-allocation side of Tier 7 needs no work at all; the
real open question was purely on the host/encode side: can that same kind of dma-buf actually get
into NVENC.

### Environment setup

Confirmed available on `jgustavo48` (the RTX 4060 box): `libcuda1`/`libnvidia-encode1` runtime
libraries at driver version 595.91.07, `ffmpeg` already built with `h264_nvenc`/`hevc_nvenc`/
`av1_nvenc` (confirming the driver's encode stack works in principle) - but no NVENC/CUDA *headers*
installed anywhere, and no `nv-codec-headers`/`ffnvcodec` package in Debian's repos. Installed
FFmpeg's own `nv-codec-headers` (MIT, `github.com/FFmpeg/nv-codec-headers`, the exact project used
to build the system's own `ffmpeg`) via `git clone` + `make install PREFIX=/usr/local` - gives
`nvEncodeAPI.h` (the actual NVENC struct/function surface) and `dynlink_cuda.h` (just enough of the
CUDA driver API for external-memory interop, matching what `ffmpeg` itself depends on). Also
installed `libegl-dev`/`libgles2-mesa-dev` in case an EGLImage-based import path turned out to be
necessary - it wasn't; keeping the note since the packages are now on the box either way.

### The spike: `tests/tier7_nvenc_dualexport_spike.c`

Standalone, no Android/redroid/virglrenderer involved - mirrors `vtest_gpu_alloc_image()`'s own
Vulkan setup (same device-selection logic, same DRM-modifier enumeration, same
`VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT`/`COLOR_ATTACHMENT`/`DEVICE_LOCAL` image, same dedicated
`vkGetMemoryFdKHR` export) to build exactly the kind of buffer `vtest_gpu_alloc_gpu()` already
hands the guest today, then cleared it to a known color (220,180,40) via `vkCmdClearColorImage` -
a real GPU command, no CPU write anywhere - and tried to get that exact allocation into NVENC.

**First real finding, immediate**: CUDA's own `cuImportExternalMemory` (`dynlink_cuda.h`'s
`CUexternalMemoryHandleType`) has no dma_buf-specific handle type at all - only `OPAQUE_FD`,
`OPAQUE_WIN32`, `OPAQUE_WIN32_KMT`, `D3D12_HEAP`, `D3D12_RESOURCE`. Tried the obvious thing first:
import the fd `vkGetMemoryFdKHR` exported with `VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT` as
`CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD` anyway (a common claim online that they're the same
kind of fd underneath on Linux). **Failed immediately and reproducibly**: `CUDA_ERROR_UNKNOWN`
(999). Confirms the two handle-type *tags* are not interchangeable on this driver, whatever the
underlying fd mechanism actually is.

**Fix, confirmed working on the first try**: request *both* handle-type bits at allocation time -
`VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT | VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR`
in both `VkExternalMemoryImageCreateInfo::handleTypes` and `VkExportMemoryAllocateInfo::handleTypes`
- then call `vkGetMemoryFdKHR` *twice* against the one `VkDeviceMemory`, once per handle type. The
driver accepted the combined-handle-types image/allocation without complaint and happily produced
two independent, valid fds referencing the same real GPU allocation. The `DMA_BUF`-tagged one is
byte-for-byte what today's guest-side pipeline already receives and imports unchanged (no
minigbm/Mesa/vtest protocol change needed for that half at all); the `OPAQUE_FD`-tagged one is what
CUDA needs. `cuImportExternalMemory` on that second fd succeeded immediately, followed by
`cuExternalMemoryGetMappedMipmappedArray`/`cuMipmappedArrayGetLevel` producing a real `CUarray` -
tagged with `CUDA_ARRAY3D_VIDEO_ENCODE_DECODE` (a flag `dynlink_cuda.h` defines specifically for
this use, alongside `CUDA_ARRAY3D_SURFACE_LDST`).

**Two further real bugs, both driver/header version mismatches, neither a logic error**:

1. Every NVENC call failed with `NV_ENC_ERR_INVALID_VERSION` (15) despite struct fields looking
   correct. Root cause: the installed `ffnvcodec` header represents NVENC SDK 13.1, but this
   driver's actual `libnvidia-encode.so.1` (595.91.07) only implements 13.0 - confirmed directly
   via `NvEncodeAPIGetMaxSupportedVersion()`, which returns a `(major<<4)|minor` packed value
   (208 = 0xD0 = 13.0) using a *different* encoding than the `NVENCAPI_VERSION` macro
   (`major | (minor<<24)`) used inside every `NV_ENC_*_VER` struct-version constant. Every one of
   those constants bakes in the *header's* major.minor at compile time via
   `NVENCAPI_STRUCT_VERSION()`, so passing them as-is always claims a newer API than the driver
   supports. Fixed by querying the driver's real major.minor first and reconstructing each
   struct's version tag from that instead of the header's compile-time macro (a small `MKVER()`
   helper). One further subtlety: a handful of structs' official version macros
   (`NV_ENC_CONFIG_VER`, `NV_ENC_INITIALIZE_PARAMS_VER`, `NV_ENC_PRESET_CONFIG_VER`,
   `NV_ENC_PIC_PARAMS_VER`, `NV_ENC_LOCK_BITSTREAM_VER`) OR in an extra `(1u<<31)` bit that isn't
   version-dependent - dropping it (on the theory it was a 13.1-only addition) broke nothing
   directly but wasn't the actual fix; putting it back alongside the driver-reconstructed version
   is what the working version below uses. `NV_ENCODE_API_FUNCTION_LIST_VER` and
   `NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER` needed the same driver-based reconstruction with no
   extra bit.
2. With (1) fixed, `NvEncOpenEncodeSessionEx` on the CUDA context succeeded, but
   `NvEncInitializeEncoder` on that same, just-validated context then failed with
   `NV_ENC_ERR_INVALID_ENCODERDEVICE` (3) - misleading given the session had *just* opened
   against the identical device pointer. Real cause: NVENC manages pushing/popping the CUDA
   context internally and expects to receive a *floating* context, not one left current on the
   calling thread - exactly what NVIDIA's own `NvEncoderCuda` sample does (`cuCtxPopCurrent`
   right after `cuCtxCreate`). Fixed by popping the context after all CUDA-side setup
   (`cuImportExternalMemory` etc., which do need it current) finishes, immediately before any
   NVENC call.

**With all three fixed, the full chain ran end to end on the real RTX 4060, first clean run**:
real Vulkan `OPTIMAL`/DRM-modifier-tiled image -> dual dma_buf+opaque_fd export from one
allocation -> CUDA external-memory import -> `CUarray` -> `NvEncRegisterResource`
(`NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY`, `NV_ENC_BUFFER_FORMAT_ARGB` matching
`VK_FORMAT_B8G8R8A8_UNORM`'s byte order) -> `NvEncMapInputResource` -> `NvEncEncodePicture` ->
314 bytes of real H.264 via `NvEncLockBitstream`. Pulled the file over, decoded it with `ffmpeg`,
sampled a pixel: `(214, 184, 44)` against the `(220, 180, 40)` cleared in - a small, expected
delta from H.264's YUV420 round-trip (chroma subsampling + rounding), not a bug. **Zero CPU reads
of the pixel data anywhere in this path**, confirming the core Tier 7 hypothesis directly.

One operational gotcha along the way, not a correctness bug: leaving the NVENC session and CUDA
context open at process exit hung the process indefinitely (had to `kill -9` it from another
session) - the driver's own teardown path apparently blocks waiting on something related to the
still-open encoder. Fixed by calling `NvEncDestroyEncoder()` explicitly before `return 0` -
process now exits cleanly (confirmed with `timeout 20`).

### What's next

The guest-allocation side needs nothing (confirmed above). What's left is wiring the confirmed
host-side encode path into the real pipeline: either a standalone host daemon in
redroid-hwenc's Tier 5 shape (Unix socket, `SCM_RIGHTS` dma-buf fd, minimal protocol) or - a
redroid-nvidia-specific simplification worth trying first, since it wasn't available to
redroid-hwenc's AMD/Intel daemon - logic added directly inside `virgl_render_server` itself, which
already holds the exact `VkDevice` used to allocate whatever buffer Venus routes through it and
could skip the dual-export/fd-round-trip dance entirely for its own allocations. Either way, the
Android-side piece is a `c2.hardware.encoder.h264` Codec2 component that can be adapted quite
directly from redroid-hwenc's own `VaapiEncComponent.{h,cpp}` (built on `SimpleC2Component`,
`process()` extracting the input `C2GraphicBlock`'s dma-buf fd) - swapping only the VA-API-specific
transport for whatever the chosen NVENC-side daemon/protocol turns out to need.

## 2026-09-25 (same session, continued) - Spike 2: does this work on a resource Venus itself owns, with zero Venus changes? First attempt fails silently, second confirms it

Kept pulling the thread from "what's next" above, specifically the "no Venus changes needed"
option, since it's structurally the cleanest. Found the exact building block that makes it
possible without reading deeper into Venus's own resource-creation code first:
`virgl_renderer_resource_export_blob(res_id, &fd_type, &fd)` is already a real, public
virglrenderer API (`src/virglrenderer.h`) that hands back a dma-buf fd for *any* tracked resource
by ID - including, in principle, whatever real resource Venus creates to back SurfaceFlinger's
render target. The remaining open question was narrow and cleanly testable on its own: given only
that fd (not the `VkImage`/`VkDevice` that produced it - deliberately not touching Venus's own
image-creation code), can the *encode side*, running as fully separate, independent Vulkan state,
still get real pixel data into NVENC?

**First attempt** (`tests/tier7_nvenc_reexport_spike-FAILED.c`): the most direct generalization of
spike 1's dual-export trick - import the foreign fd via `VkImportMemoryFdInfoKHR` and, in the same
`vkAllocateMemory` call, chain a `VkExportMemoryAllocateInfo` requesting `OPAQUE_FD_BIT_KHR`
re-export, on a totally separate `VkInstance`/`VkDevice` standing in for "the encode side, in a
different process, with none of the producer's state". **Silent, confirmed failure**: the call
returns `VK_SUCCESS`, `cuImportExternalMemory` and the rest of the CUDA/NVENC chain all succeed
with no error, NVENC produces a plausible byte count - but decoding the output and downsampling to
a single average pixel gives `(1,0,2)`, essentially black, not the producer's real (30,200,90)
clear color. Added one diagnostic query before concluding anything:
`vkGetPhysicalDeviceImageFormatProperties2()` with a `VkPhysicalDeviceExternalImageFormatInfo`
asking about `DMA_BUF_BIT_EXT` for this exact modifier/format/usage combination reports
`compatibleHandleTypes=0x200` and `exportFromImportedHandleTypes=0x200` - both equal to
`DMA_BUF_BIT_EXT`'s own bit (`0x200`) and *not* including `OPAQUE_FD_BIT_KHR`'s bit (`0x1`) at
all. Per the Vulkan spec, chaining an export request for a handle type absent from
`exportFromImportedHandleTypes` is invalid usage - this driver just doesn't validate it, and
silently does something wrong instead of returning an error. A real, reproducible dead end, kept
as a documented negative result rather than deleted, same as `patches/virglrenderer/vtest_gpu_alloc.c-tried-and-reverted`
from Tier 5.

**Second attempt** (`tests/tier7_nvenc_copy_export_spike.c`): the driver's own query already
pointed at the fix - `DMA_BUF_BIT_EXT` *is* self-compatible (`0x200` includes itself), so a plain
import with no export chained should be valid and correct. Confirmed exactly that: import the
foreign fd on the encode side's own `VkDevice` with only `DMA_BUF_BIT_EXT` declared (no
`VkExportMemoryAllocateInfo` at all this time), bind it to a new `VkImage` using the resource's
real modifier via `VkImageDrmFormatModifierExplicitCreateInfoEXT` (not the "list" variant used at
allocation time - this side already knows the *one* modifier the resource has). Separately,
allocate a second, genuinely fresh image the encode side owns outright, built with spike 1's
already-confirmed-working dual-handle-type shape (`DMA_BUF_BIT_EXT | OPAQUE_FD_BIT_KHR` declared
at this allocation's own creation time - the part that was never in question). Real GPU work
in between: `vkCmdCopyImage` from the imported image into the fresh one, both kept `OPTIMAL`/tiled
throughout the whole operation - deliberately never touching Tier 5's broken `LINEAR`/CPU-mappable
path at any point. Exported *that* copy as `OPAQUE_FD_BIT_KHR` (self-allocated, self-compatible,
no spec violation this time) and ran it through the identical CUDA/NVENC chain as spike 1.
**Confirmed correct on the first real run**: decoded output downsamples to `(44,226,94)` against
the producer's real `(30,200,90)` clear - the same order of YUV-round-trip delta spike 1 already
showed, not a new error.

**What this settles**: the real Tier 7 daemon can be built entirely around
`virgl_renderer_resource_export_blob()` against an existing, Venus-owned resource ID, with *zero*
changes to Venus's own resource- or image-creation code anywhere in virglrenderer - at the cost of
one extra real GPU-to-GPU copy per encoded frame (cheap relative to the encode itself, and
standard practice for hardware-encoder pipelines elsewhere). Combined with the first spike, the
full shape of the eventual real integration is now fully de-risked end to end: `res_id` in
(from whatever real resource SurfaceFlinger/Venus is already using) -> `export_blob` -> plain
import -> GPU copy into a self-owned dual-export image -> `OPAQUE_FD` export -> CUDA -> NVENC ->
H.264 bytes out. What remains is plumbing, not open technical risk: the actual vtest command and
its guest-side Codec2 caller.

## 2026-09-25 (same session, continued) - The actual vtest command: VCMD_ENCODE_RESOURCE, wired and confirmed over the real wire protocol

Picked up exactly where the last entry left off - "what remains is plumbing" - and built that
plumbing for real: a new custom vtest command, `VCMD_ENCODE_RESOURCE`, added directly to
virglrenderer's `vtest/` alongside the existing `VCMD_RESOURCE_ALLOC_GPU`/`VCMD_RESOURCE_EXPORT_FD`
machinery, wrapping spike 3's confirmed shape (plain-import -> GPU copy -> NVENC) in a real,
persistent server-side module: `vtest_gpu_encode.c`/`.h`, same lazy-`dlopen` philosophy as
`vtest_gpu_alloc.c` (Vulkan *and* now CUDA/NVENC all optional at runtime, so the server still works
on non-NVIDIA hosts without this command). See `patches/virglrenderer/README.md` for the exact
protocol additions (`vtest_protocol.h`/`vtest.h`/`vtest_server.c`/`vtest_renderer.c`) - kept as
prose there, same as this project's own earlier `VCMD_RESOURCE_ALLOC_GPU` additions, rather than a
checked-in diff against the already-heavily-patched working tree.

**Design decision made before writing code**: the request carries the resource's width/height/
format/stride/modifier directly from the caller, rather than this command deriving them via
`virgl_renderer_resource_get_info_ext()`. Tried the "derive it" version first anyway, to see if it
would just work - it didn't: a real, immediate `EINVAL` (confirmed via the function's own
`report_failed_call` logging), because that API only knows format/dimensions for classic
(`RESOURCE_CREATE`-style) resources, not the opaque host3d blob resources every buffer in this
project's own pipeline actually is. Switching to caller-supplied layout is also strictly more
realistic for the eventual real caller: a Codec2 component already has this exact information from
its own gralloc/`AHardwareBuffer_describe()` metadata, with no need to round-trip through
virglrenderer's resource tracking for it at all.

### Building a standalone test client - and hitting virglrenderer's *other* generic resource-creation path for the first time

To test the new command without Android, needed *some* real `res_id` to point it at.
`tests/tier7_vcmd_encode_resource_test.c` speaks the raw vtest wire protocol by hand (same
`sock_write_all`/`sock_read_all`/`sock_recv_fd`/`sock_send_fd` pattern `nvidia_venus.c` already
uses guest-side, just from a standalone host program): allocate a real dma_buf via the existing
`VCMD_RESOURCE_ALLOC_GPU`, then register that *exact* fd as a tracked resource via
`VCMD_RESOURCE_IMPORT_BLOB` (this project's own earlier addition, not stock upstream) to get a real
`res_id`, then call `VCMD_ENCODE_RESOURCE`.

**First real bug, found via `gdb`**: `VCMD_RESOURCE_IMPORT_BLOB` reliably `SIGSEGV`'d inside
`virgl_renderer_context_export_fence()` (called from its own synchronous barrier, added by this
project's earlier patches to guarantee a just-imported resource is safe to use immediately - see
that function's own comment about the render-server socket race it's guarding against). Root
cause, found by inspecting `vtest_lazy_init_context()`: `VCMD_RESOURCE_IMPORT_BLOB`/
`VCMD_ENCODE_RESOURCE` both have `init_context: true` in the command table, which lazily creates a
context with **no capset** (`virgl_renderer_context_create()`, not `_with_flags()`) if the client
never explicitly ran `VCMD_CONTEXT_INIT` first - and a capset-less context's `ctx->export_fence`
callback apparently isn't safe to call as the very first operation on it. Fixed by adding an
explicit `VCMD_CONTEXT_INIT` with `capset_id = VIRTGPU_DRM_CAPSET_VENUS` (4, from
`virtgpu_drm.h`) before the import - real Venus contexts are what every actual client uses anyway.

**That fix turned out incomplete - the same crash still happened intermittently** (roughly 1-in-3
to 1-in-5 runs, confirmed by looping the test against fresh server instances). Added temporary
`fprintf`/`fflush` debug tracing directly around the crash site to pin it down further - and the
tracing itself made the crash mostly go away, confirming a genuine timing-sensitive race in the
proxy render-server IPC path (`proxy_context_export_fence()`'s round trip to the sandboxed render
process), not a logic bug reachable through any normal sequence of calls. Concretely: **no real
client would ever hit this** - redroid's actual guest Mesa Venus driver always creates a real
`VkInstance`/`VkDevice` (genuine ring-0 traffic) long before it ever imports a dma_buf as a blob
resource; only this minimal, hand-rolled test client skips straight to the import with zero prior
Venus activity on the context. Documented in `patches/virglrenderer/README.md` as a known,
pre-existing, narrow race - out of scope to fix as part of Tier 7 - and worked around for testing
purposes by just retrying the test a few times when the server happens to lose the race.

### Second real bug: CUDA context current/popped state across a *persistent*, multi-call encoder

With the crash worked around, `VCMD_RESOURCE_IMPORT_BLOB` returned a real `res_id`, and
`VCMD_ENCODE_RESOURCE` ran - and failed with `-EIO`. Added targeted, temporary debug tracing
through every Vulkan/CUDA/NVENC call in `vtest_gpu_encode.c` (removed again once the bug was
found) and isolated it immediately: `cuImportExternalMemory` returning `CUDA_ERROR_INVALID_CONTEXT`
(201). Root cause: unlike the two standalone spikes (each a one-shot program: create context, do
everything once, exit), `vtest_gpu_encode.c` is a **persistent** module reused across many calls.
Its one-time init (`encode_cuda_nvenc_init_locked()`) pops the CUDA context right after creating
it, exactly like the spikes did, so NVENC's session-open gets the floating context it needs. But
the *per-resolution* reconfigure step (`encode_reconfigure_locked()`, which runs on every call
whose width/height differs from the last) makes further real CUDA calls
(`cuImportExternalMemory`, `cuExternalMemoryGetMappedMipmappedArray`) - and by the time that runs,
the context is already popped from init, no longer current on this thread. Fixed with an explicit
`cuCtxSetCurrent(enc.cuctx)` right before those CUDA calls in the reconfigure step, then popping
again (`cuCtxPopCurrent_v2`) before continuing to the NVENC calls later in the *same* function -
a real, Tier-7-specific consequence of turning the spikes' single-shot flow into a persistent,
resolution-aware, multi-frame-capable module; not something either spike's own one-shot structure
could have surfaced.

**With both fixed, the full chain ran end to end over the real vtest wire protocol, first clean
run after the fixes**: connect -> `VCMD_CREATE_RENDERER` -> `VCMD_RESOURCE_ALLOC_GPU` (real
256x256 dma_buf on the RTX 4060) -> `VCMD_CONTEXT_INIT(VENUS)` -> `VCMD_RESOURCE_IMPORT_BLOB` (real
`res_id=1`) -> `VCMD_ENCODE_RESOURCE` -> 83 bytes of real H.264, confirmed `ffprobe`-valid
(`codec_name=h264`, `width=256`, `height=256`). All temporary debug tracing removed afterward;
rebuilt clean with no warnings.

### What's left

Purely the guest side now. A `c2.hardware.encoder.h264` Codec2 component, adapted from
redroid-hwenc's own `VaapiEncComponent.{h,cpp}` (same `SimpleC2Component` base, same
`C2GraphicBlock` dma-buf extraction pattern) - swapping its VA-API daemon socket call for
`VCMD_ENCODE_RESOURCE` over the vtest connection `nvidia_venus.c` already maintains. The one open
question this session didn't need to answer yet: how the component learns a given
`HW_VIDEO_ENCODER`-usage buffer's Venus `res_id` from the guest side (likely
`DRM_IOCTL_VIRTGPU_RESOURCE_INFO` or an equivalent virtio-gpu ioctl against the GEM handle
`nvidia_venus_bo_create()` already imports via `DRM_IOCTL_PRIME_FD_TO_HANDLE` - a real but
well-scoped next question, not an open unknown the way the encode path itself was before this
session).

## 2026-09-25 (same session, continued) - The guest side: a real Codec2 component, written and confirmed building against this project's actual AOSP tree

Picked up the exact open question the last entry ended on. Found the full local AOSP checkout
this project's own Tier 4 work already used (`~/aosp-redroid-15` on `server01`, with a persistent
build container, `redroid-build-persist`, already running) - and, inside it, something better than
expected: `external/vaapi_codec2/`, a full copy of redroid-hwenc's own
`tier5-vaapi-daemon/codec2-component/` tree, already present in this exact checkout (both
hardware-encoder projects were developed against the same AOSP tree). Real, working
`service.cpp`/`Android.bp`/`.rc`/manifest/seccomp-policy structure to adapt directly, not just a
description to reimplement from scratch.

**Checked one architectural assumption before writing any component code**: does
`VCMD_ENCODE_RESOURCE`'s resource lookup need to happen on the *same* vtest connection that
created the resource, or can a completely separate connection (the future Codec2 component's own)
reference a resource id some other connection (minigbm's `nvidia_venus.c`, or the guest's real
Venus/Mesa driver) registered? Read `virgl_renderer_resource_export_blob()`'s actual source
(`src/virglrenderer.c`) rather than assuming: it resolves through `virgl_resource_lookup(res_id)` -
no `ctx_id` parameter anywhere in the call. Confirms virglrenderer's resource table is genuinely
global across the whole server process, not scoped per client connection the way
`vtest_resource_import_blob()`'s own per-context bookkeeping (`ctx->resource_table`) might
suggest. This is what makes the whole design valid: the component can open its own, brand-new
vtest connection, entirely independent of whatever connection actually created the resource.

**New module**: `external/nvenc_codec2/` (vendored into this repo as
[`patches/codec2/`](patches/codec2/README.md)) -

- `component/vtest_encode_client.{h,cpp}`: two free functions.
  `vtest_encode_resolve_res_id()` does `DRM_IOCTL_PRIME_FD_TO_HANDLE` (a *separate* open() of the
  same render node `nvidia_venus.c` uses - confirmed fine, since `DRM_IOCTL_VIRTGPU_RESOURCE_INFO`
  reports a property of the resource itself, not of the caller's local handle table) followed by
  `DRM_IOCTL_VIRTGPU_RESOURCE_INFO` to get the real Venus resource id - a standard virtio-gpu
  ioctl, no Venus/minigbm changes needed for this half either.
  `vtest_encode_resource()` opens a fresh vtest connection (same `mesa.vtest.socket.name`
  property/`VCMD_CREATE_RENDERER` handshake `nvidia_venus.c` itself uses) and issues
  `VCMD_ENCODE_RESOURCE`.
- `component/NvencEncComponent.{h,cpp}`: the real `C2Component`, adapted from `VaapiEncComponent`.
  One real simplification confirmed along the way, not just assumed: `VaapiEncComponent`'s own
  comments describe genuine detective work to figure out a Surface-sourced frame's native_handle_t
  layout (it wasn't a `cros_gralloc_handle_t` at all on that AMD/Intel build - empirically dumped
  integer offsets matched against known buffer dimensions). This project's own gralloc HAL is
  confirmed `cros_gralloc` (Tier 4's own bringup), which has a real, public, documented
  `cros_gralloc_handle_t` (`external/minigbm/cros_gralloc/cros_gralloc_handle.h`) - `process()`
  reads `fds[0]`/`width`/`height`/`strides[0]`/`format`/`format_modifier` straight off it, with the
  same `numFds`/`numInts`/`magic` validation `cros_gralloc_convert_handle()` itself does, no
  reverse-engineering needed for this part. Reused the real header directly (added this project's
  own path to `libminigbm_gralloc_headers`'s Soong `visibility` list - a one-line, behavior-free
  build-system opt-in) rather than duplicating the struct and risking drift.
- `service/`: `service.cpp`/`Android.bp`/`.rc`/manifest/seccomp-policy, copied and renamed from
  `external/vaapi_codec2/service/` - same `IComponentStore/default` registration, same
  `createComponent()`/`createInterface()` shape, same seccomp policy set (unmodified so far).

**Built successfully with Soong inside `redroid-build-persist`**: `m
libnvenc_codec2_component` compiled clean first try, both 64 and 32-bit, no warnings. `m
android.hardware.media.c2-nvenc-service` (the full service binary) hit one real, expected bug on
the first attempt: `ld.lld: error: undefined symbol: drmIoctl` - `libdrm`, declared on the
component's own `cc_library_static` `shared_libs`, doesn't propagate to the final `cc_binary` that
links it. Recognized this immediately as the *exact same* gotcha `VaapiEncComponent`'s own service
`Android.bp` already has a comment about, for `libcodec2_soft_common`/`libstagefright_foundation` -
fixed the same way, by re-listing `libdrm` explicitly in the service's own `shared_libs`. Second
build: clean, full binary produced at
`out/target/product/redroid_x86_64/vendor/bin/hw/android.hardware.media.c2-nvenc-service`.

**What's confirmed vs. not**: everything here is confirmed at the build level (compiles and links
against this project's real, exact AOSP tree) and via source-level reasoning (the global
resource-id scope finding, the real gralloc struct). **Not yet tested**: actual deployment into a
running redroid container - `dumpsys media.c2` recognizing the component (needs the stock AOSP
default Codec2 service disabled/replaced first, same as redroid-hwenc's own deployment needed,
since only one `IComponentStore` may register as `"default"` at a time), whether a real
Surface-sourced encoder input buffer really does arrive as a `cros_gralloc_handle_t` in practice
(the one assumption not yet exercised against a real frame), and the actual `MediaCodec` → this
component → `VCMD_ENCODE_RESOURCE` → NVENC round trip end to end. Exactly the same shape as
redroid-hwenc's own Tier 4 (skeleton builds and registers) vs. Tier 5 (real integration) split -
a real, separate next checkpoint, not something to rush into the same session as writing the code.

## 2026-09-25 (same day, new session) — Real deployment on jgustavo48: first-ever full boot, scrcpy working, Tier 5's corruption confirmed live and confirmed mild

Different kind of session from everything above — no new code in this project's own patches, all
of it live infrastructure debugging on `jgustavo48` (the user's own machine, RTX 4060, driver
595.91.07), working from `server01` over SSH. Goal: deploy a real redroid container and actually
look at it through `scrcpy`, closing the loop between all the spike-level Tier 7 work above and an
actual usable device — and, unplanned, it ended up also being the first real, live look at Tier
5's corruption bug through its actual intended use case (viewing/streaming), not just `screencap`.

**Host prerequisites, again — a longer list than last time.** `jgustavo46` already had a documented
checklist for this (`loop`/`ext4` modules, `iptable_filter`/`ip6table_filter`) from earlier work,
but `jgustavo48` needed a longer sequence, found the hard way, each fix revealing the next failure:

1. `docker cp` against *any* container (even ones with no relation to today's work) failed with
   `mkdirat dev/binder: file exists`. Root cause: `/dev/binder`, `/dev/hwbinder`, `/dev/vndbinder`
   existed as plain empty **directories**, not device nodes — leftover from some earlier Docker
   run that bind-mounted a path before the real node existed. Fixed by `rmdir`-ing them, reading
   the real registered minor numbers from `/proc/misc`, and `mknod`-ing them by hand.
2. Container exited immediately (`apexd-bootstrap` failing `DM_DEV_CREATE`/`loop-control`
   errors). `loop` module wasn't loaded at all. `modprobe loop max_loop=64`, then had to bind-mount
   all 64 `/dev/loop0`-`/dev/loop63` plus `/dev/loop-control` explicitly — `--privileged` alone
   doesn't expose devices created after the Docker daemon itself started.
3. Same `apexd` failure class persisting: `ext4` module never loaded either (host is pure btrfs,
   no other reason for the kernel to have it). `modprobe ext4`.
4. Boot proceeded further but `netd` logged a long run of `iptables error: ... unable to
   initialize table` lines, and `system_server`/`ActivityManager` never finished registering AIDL
   services — looked like an unrelated crash loop until traced back to this. Needed a genuinely
   long list of netfilter modules, found by fixing one `iptables error` at a time and rerunning:
   `iptable_filter`, `ip6table_filter`, `iptable_raw`, `iptable_mangle`, `iptable_nat`, their IPv6
   counterparts, `xt_owner`, `xt_cgroup`, `xt_socket`, `xt_bpf`, `xt_connmark`, `xt_MASQUERADE`,
   `xt_mark`, `xt_mac`, `xt_NFLOG`, `xt_u32`, `xt_TCPMSS`, `xt_policy`, and `dummy` (for the
   bandwidth-accounting interface). `xt_idletimer`/`xt_quota2` don't exist in this kernel build at
   all and appear non-fatal — netd logs the specific rule failure and continues. Confirmed zero
   `iptables error` lines on the next clean boot.

**With the host finally clean, the actual GPU bug turned out to be two missing files, not a driver
regression.** `RenderEngine`/`surfaceflinger` failed with `Could not initialize Vulkan RenderEngine!`
(`vkEnumerateInstanceVersion failed`, or in other attempts `Could not find any physical devices`).
Spent real effort ruling out a Venus/driver-negotiation problem first — `strace`d `surfaceflinger`
for any `connect()`/`openat()` toward the venus socket and found **zero** attempts at all, which
was the actual tell. `logcat` (not `strace`) had the real answer: `vulkan.virtio.so` — the actual
Vulkan ICD — was never present in `/vendor/lib64/` on any freshly-created container. Checked every
`deploy_t4_*.sh` script kept in `~/waydroid-nvidia-test/` on `jgustavo48` (including one literally
named `deploy_t4_egl.sh`): **none of them copy it**, only gralloc/minigbm/dmabufheap. Copied the
correct, already-built `vulkan.virtio.syncfd.so` (the later build with the sync_fd patch, sitting
unused in that same directory) to `/vendor/lib64/vulkan.virtio.so`, plus the matching ANGLE
libraries to the `egl/` subdirectories `gpu_config.sh` expects. That produced a *different* failure
— `Could not find any physical devices, bailing` — traced via `logcat` grep for
`MESA|VN_|venus|virtio` straight to `vndksupport`: `dlopen failed: library "libdrm.so" not found:
needed by ... vulkan.virtio.so in namespace sphal`. The ICD's own `libdrm.so` dependency (the
*unversioned* name — the image only ships `libdrm.so.2`) was missing. Pulled the correct one from
this project's own AOSP build output (`~/aosp-redroid-15/out/target/product/redroid_x86_64/
vendor/lib64/libdrm.so`) and copied it in. **This produced the first real Venus connection activity
ever seen on this host** — `gl_version 46 - core profile enabled` in the vtest server's own log,
for the first time.

**One more hang after that, found via a native backtrace rather than more log-reading.**
Boot got further but stalled indefinitely with `RenderEngine` claiming success
(`Success init Vulkan interface`) yet nothing ever completing. `docker exec <container> debuggerd
-b <surfaceflinger-pid>` showed the main thread blocked in `RenderEngineThreaded::
waitUntilInitialized()`, while a *second* thread was blocked in `read()` inside
`vn_renderer_create_vtest` in `vulkan.virtio.so` — `surfaceflinger` opens more than one Venus
connection, and the vtest server wasn't handling the second one. Root cause: it had been launched
without `--multi-clients`. Restarted with the full flag set
(`--no-fork --multi-clients --venus --use-egl-surfaceless --rendernode /dev/dri/renderD128
--socket-path ...`) and got, for the first time in this project's history, `sys.boot_completed=1`
on a genuinely fresh container (`jg-fresh2`), confirmed via `dumpsys activity` showing the setup
wizard resumed/focused with zero fatal crashes.

**`adb connect 172.17.0.2:5555` worked immediately** (the container's own Docker-bridge IP, no
port publishing needed), and the first `scrcpy` attempt connected but showed a **persistently empty
window**, failing repeatedly with `IllegalStateException: Pending dequeue output buffer request
cancelled` even after scrcpy's own automatic retries at lower resolutions. Assumed at first this
might be Tier 5's already-documented corruption bug surfacing as an outright failure instead of
visual corruption — checked `logcat` instead of guessing further, and the real story was upstream
of that exception entirely: a native tombstone in the **32-bit** `media.codec` process
(`hw/android.hardware.media.omx@1.0-service`, ABI `x86`) aborting with `Abort message:
'gralloc-mapper is missing'`, repeating every scrcpy retry. Same class of bug as the Vulkan ICD
fix above, just the 32-bit twin nobody had deployed: `/vendor/lib64/libdrm.so` (64-bit) had been
fixed, but `/vendor/lib/libdrm.so` (32-bit, unversioned) was still missing — the 32-bit
`gralloc.cros.so` needs it too, and the 32-bit OMX media server is what actually backs the video
encoder's producer side. Copied the 32-bit `libdrm.so` from the same AOSP build output
(`.../vendor/lib/libdrm.so`) to `/vendor/lib/libdrm.so`, cleared logcat, and had the user retry.

**Real image, this time.** `scrcpy` connected, rendered a real, legible Android home screen
(`OpenGL version: 4.6.0 NVIDIA 595.91.07` in scrcpy's own banner, 720×1280 texture) — Google search
bar, Gallery/Play Store/Contacts icons, all sharp. The user reported the *very first* screen
(setup-wizard-adjacent, more animated) flickered with black blocks occasionally, but subsequent
screens mostly didn't — asked directly whether this was NVENC. Checked rather than assumed:
`dumpsys media.c2` showed no `nvenc` component registered at all (expected — the service binary
has never been copied into any running container), confirming this was the **stock software
encoder**, and that the corruption is exactly Tier 5's already-diagnosed race
(`screencap`'s own non-deterministic, different-every-capture pattern from that investigation),
now seen for the first time through the actual intended use case. Practical severity, confirmed
directly by the user rather than assumed from the DEVLOG's own theoretical severity language:
"solo levemente molesta... totalmente usable" — roughly one bad frame here and there,
self-correcting on the next one, not the systemic problem the original diagnosis session's tone
might have suggested to a future reader.

**Two closing, operational fixes.** (1) Disabled the Setup Wizard permanently at the image level —
`jg-fresh2`'s `/system` is just container-layer files with no dm-verity, so `echo
"ro.setupwizard.mode=DISABLED" >> /system/build.prop` directly, no `adb remount` dance needed.
Committed the container (which by this point also had every deployment fix above baked into its
layers) as a new image, `redroid-jg-15:gapps-nosetup`, alongside the original `gapps-official` tag
(not overwritten, kept as a fallback). (2) Tried to validate the fix against genuinely fresh
`/data` by launching a second container from the new image while `jg-fresh2` was still running —
it exited immediately (code 129, no logs at all, crashed before logcat even started). Root cause:
both containers were bind-mounting the *same* real `/dev/binder`/`/dev/hwbinder`/`/dev/vndbinder`
nodes — binder is real shared kernel state here (this is containerization, not virtualization), so
two Android instances fighting over one binder driver's context-manager slot is fatal to the
second one. Not fixed this session (deferred — needs a second `binder_linux` device set for real
concurrent-container support, a genuine but separate infrastructure task), but now a known,
diagnosed prerequisite rather than a mystery for next time.

**Where this leaves the project.** Tier 7's actual guest-side component
(`android.hardware.media.c2-nvenc-service`, built and confirmed compiling in the previous session)
has still never been deployed into a running container or exercised against a real frame — that
remains the single, cleanly-scoped next step, and this session's corruption result is the honest,
uncontaminated *before* picture it needs to improve on. Full host-prerequisite checklist for
`jgustavo48` (all four kernel-module fixes above, in the order they actually bite, plus the exact
`libdrm.so`/`vulkan.virtio.so` deployment gap) written up as a standalone reference doc, kept
outside this repo since it's host-specific operational knowledge rather than project code.

## 2026-09-26 — Real deployment, part 2: `c2.hardware.encoder.h264` actually visible to a real app for the first time, and the next wall is exactly where redroid-hwenc's own history said it would be

Picked up immediately where the previous session left off: deploy the already-built NVENC Codec2
service into a running container and see how far it gets. Before touching anything, checked
`redroid-hwenc`'s own `DEVLOG.md`/`README.md` first, since it already solved this *exact* class of
problem for VA-API and shares this same AOSP checkout - genuinely load-bearing: it corrected a wrong
assumption sitting in this project's own `patches/codec2/README.md` ("needs the stock default
Codec2 service disabled/replaced first"). **Not true.** redroid-hwenc's real, working deployment
registers its store *alongside* the stock one - the stock service on this build is
`IComponentStore/software` (legacy HIDL-backed), not `/default` at all, so a new AIDL store named
`/default` never collides with it. Saved real time by reading their four already-diagnosed bugs
before hitting them blind:

1. Instance name must match the Framework Compatibility Matrix pattern `default[0-9]*` or
   `vendor[0-9]*_software` - `getName()`/manifest `<fqname>` must literally be `default`. Already
   correct in this project's code from the start (the comment explaining why was already there).
2. `debug.stagefright.ccodec` must be `4`, which only happens via `redroid.c2.sh`, gated on
   `ro.boot.use_redroid_c2=1` *and* `/dev/dma_heap/system` or `/dev/ion` existing. Fixed by adding
   `androidboot.use_redroid_c2=1` to the container's `/init` cmdline args (redroid's `docker run`
   `CMD` is literally `/init`'s own argv - confirmed via `docker inspect`, no redroid-specific env
   mechanism involved).
3. Needs a `media_codecs.xml` entry (`<MediaCodec name="c2.hardware.encoder.h264" .../>`) or
   `Codec2InfoBuilder` silently drops the component before `MediaCodecList` ever sees it. **Already
   present** in `hardware/redroid/omx/media_codecs.xml` - redroid-hwenc added this exact line for
   the exact same component *name* (`c2.hardware.encoder.h264`, shared by both projects' components
   since both target the same conceptual "the" hardware encoder slot), so no new edit needed here.
4. A `C2StreamProfileLevelInfo` param must be declared or `addSupportedProfileLevels()` drops the
   component before `MediaCodecList` sees it. Already present too (copied from `VaapiEncComponent`
   at a point where it already had this fix).

So, encouragingly, none of the four *code-level* traps applied - all already handled by having
adapted from a component that had already hit them. What was still missing was purely deployment:

**Restarted the container with `androidboot.use_redroid_c2=1` added**, confirmed
`debug.stagefright.ccodec=4` took effect, then `docker cp`'d the service binary/`.rc`/manifest/
seccomp policy in and `docker restart`'d so init would parse the new `.rc` and VINTF manifest
fragment fresh. **First real bug**: `CANNOT LINK EXECUTABLE ... library "libcodec2.so" not found`.
The AOSP build *does* produce a vendor-side copy (`vendor/lib64/libcodec2.so`) separate from the
`/system/lib64/libcodec2.so` the container already had - vendor-namespace processes can't reach
across into `/system/lib64/` the same way the earlier session's `vulkan.virtio.so`/`libdrm.so` gap
worked, so a vendor binary needs its *own* copy of every non-VNDK-core dependency. Rather than
chase the next missing library one crash at a time again, resolved the **full transitive closure**
up front this time: wrote a small script that recursively parses each `.so`'s `DT_NEEDED` entries
via `readelf -d` and walks the dependency graph against `vendor/lib64/`'s own build output,
collecting every library actually needed. Produced 45 libraries in one pass (`libcodec2_hal_common`,
`libcodec2_vndk`, `android.hardware.media.c2-V1-ndk`, `libcodec2_aidl`, the whole
`android.hardware.graphics.*` HIDL/AIDL family, `libfmq`, `libhidlbase`, `libminijail`, etc.) -
tarred them up and deployed all at once, instead of the slow one-crash-per-fix loop every earlier
session in this project used. **This is worth doing first, every time, from now on**: `readelf -d
<binary> | grep NEEDED` plus one recursive pass against the build output is strictly better than
iterating on linker crashes.

With the full closure deployed, the service actually started and logged the load-bearing line:
`servicemanager: Found android.hardware.media.c2.IComponentStore/default in device VINTF manifest`,
and `dumpsys android.hardware.media.c2.IComponentStore/default` correctly listed
`c2.hardware.encoder.h264` (rank 1). **The service is a lazy HAL** (doesn't stay resident with no
client bound - `pgrep` finding nothing between calls is expected, not a crash, confirmed by the
registration succeeding and later working end to end).

**Second real bug, same shape as redroid-hwenc's own bug #4**: `scrcpy --list-encoders` still
didn't show it - `Codec2Client: Available Codec2 services: "software"` only, `default` never even
queried. `mediaserver` builds its codec list once, lazily, on first request, and caches it for its
whole process lifetime - since this exact boot had the service crash-looping on missing libraries
for its first ~20 seconds, mediaserver's first query almost certainly happened during that window.
`kill -9`'ing `mediaserver` (letting `init` restart it fresh) is the documented fix - tried it
alone first and it *wasn't* sufficient this time, still only `"software"`. The actual second
factor: `media.c2.hal.selection=aidl` / `cmd device_config put codec_fwk aidl_hal true` (both unset
by default on this build) gate whether `Codec2Client::GetServiceNames()` even attempts the AIDL
`default` store at all, not just which one wins - setting both, then killing `mediaserver` again,
changed the log line to `Available Codec2 services: "default" "software"` (both now queried).
**Setting only this flag without the entry from the next paragraph in place first caused a total
regression** (zero video encoders at all, not just ours missing) - a real, confusing red herring
worth flagging: it's not that this flag broke anything by itself, it's that it exposed the *next*
bug in a way that aborted `Codec2InfoBuilder`'s entire list-building pass instead of just skipping
our component.

**Third real bug, found via the actual `Codec2InfoBuilder` log line rather than guessing**:
`component 'c2.hardware.encoder.h264' not found in xml`. The *deployed* `/vendor/etc/media_codecs.xml`
inside this specific container image predates the line redroid-hwenc added to the source tree - the
running image was built before that edit landed, so despite the source-of-truth file being correct,
the actual file on disk wasn't. `diff`ed the source against the deployed copy to confirm the *only*
difference was the missing `<MediaCodec>` line (not a stale/incompatible file otherwise), then
deployed the source file wholesale. With that plus the AIDL flags plus another `mediaserver`
restart: **`c2.hardware.encoder.h264 (hw) [vendor]` appeared in `scrcpy --list-encoders` for the
first time in this project's history** - the same milestone line redroid-hwenc's own DEVLOG recorded
for VA-API, now true for NVENC too.

**Pointed scrcpy at it for real** (`--video-encoder=c2.hardware.encoder.h264`, headless via
`SDL_VIDEODRIVER=dummy --no-playback --record=...`, since this session runs over SSH with no real
display - `scrcpy --no-playback` alone still tries to open a window without it). Got the same
generic `IllegalStateException: Pending dequeue output buffer request cancelled` scrcpy always
throws when the underlying encoder errors internally (redroid-hwenc's own DEVLOG hit the identical
exception text for an entirely different underlying cause - `radeonsi: VCN - DCC surfaces not
supported` - so this exception text alone is not diagnostic, only the symptom that *something*
failed inside the encoder). The real cause, from this component's own logcat tag:
`NvencEncComponent: input handle isn't a cros_gralloc_handle (numFds=1 numInts=46)` - i.e. exactly
the open question `patches/codec2/README.md` already flagged as unconfirmed ("whether a real
Surface-sourced encoder input buffer really does arrive as a `cros_gralloc_handle_t` in practice"),
now answered for real: **it doesn't**. A genuine `cros_gralloc_handle_t` needs exactly 36 ints of
payload after the `native_handle_t` header (computed directly from the struct's own field layout);
the real buffer arrives with 47 (1 fd + 46 ints) - a completely different, larger structure, not a
truncated or version-skewed cros_gralloc handle. This is the *same* discovery redroid-hwenc's own
`VaapiEncComponent` already made on AMD/Intel (its own header has a comment about exactly this),
just never yet confirmed on this project's own NVIDIA/cros_gralloc stack until now.

Added temporary diagnostic logging (dumping every raw fd/int in the unrecognized handle as hex),
rebuilt just the two affected modules (`m libnvenc_codec2_component && m
android.hardware.media.c2-nvenc-service`, ~17s each thanks to Soong's incremental build, no full
image rebuild needed for a `docker cp`-based deploy), redeployed, and re-triggered a real capture.
**Real data captured**: `fds=[10]`, and, at consistent integer offsets across two separate capture
attempts, values that decode cleanly against known facts about this exact device - `0x2d0`/`0x500`
(720/1280, the display's real dimensions) and `0x34324241` (the ASCII bytes `AB24`, DRM's fourcc
for `ABGR8888`) both appearing at fixed offsets, plus a stride-shaped value (`0xc00` = 3072 bytes,
matching Tier 5's own already-confirmed `3072`-byte stride for this exact 720-wide buffer) at
another fixed offset. Not yet identified *which* Android-internal wrapper type this actually is
(searched this project's own AOSP tree for the handle's own apparent magic constant, `0xabcddcba` -
no match, meaning it's very likely produced by a prebuilt component this tree doesn't have source
for, not something this project's own patches touch). Ruled out one easy explanation before writing
this up: `DRM_IOCTL_VIRTGPU_RESOURCE_INFO` (already used elsewhere in this same component to resolve
the Venus `res_id`) can't supply width/height/stride/format instead of parsing this handle - its
kernel struct (`drm_virtgpu_resource_info`) only carries `bo_handle`/`res_handle`/`size`/`blob_mem`,
confirmed by reading the actual kernel header, not assumed.

**Where this leaves Tier 7**: `c2.hardware.encoder.h264` is now real, registered, and discoverable
by genuine framework clients exactly like redroid-hwenc's own hardware encoder is - the entire
service-registration half of this tier, previously all theory and build-level confirmation, is now
live and confirmed on real hardware. What's left is the identical *shape* of problem redroid-hwenc's
own Tier 5.6-5.7 had to solve next: decode the real Surface-sourced buffer's actual layout (this
session captured real, consistent raw bytes to work from - the next session's job is turning that
into a second, fallback parsing path in `NvencEncComponent::process()`, exactly mirroring how
`VaapiEncComponent` itself grew a non-cros_gralloc fallback path for its own equivalent discovery),
then get an actual encoded frame out the other end. The diagnostic logging added this session should
stay in the component (behind the existing `ALOGE` calls, not gated further) since it's cheap and
was directly load-bearing for this exact investigation.

## 2026-09-26 (same day, continued) — The handle-format question is solved; the real remaining blocker is one level deeper, and it's an architecture question, not a parsing bug

Picked the handle-format question back up immediately. Cross-validated the empirical offsets from
the previous entry against a *second* real capture at a different resolution
(scrcpy's own `-m800` auto-retry, 450×800 instead of the native 720×1280) — the same four fixed
offsets (stride, total size, width, height) tracked the *actual* new values correctly in both
captures (`stride × height == total_size` held exactly for both: `3072×1280` and `2048×800`), and
the format offset held the DRM fourcc `AB24` (`ABGR8888`) in both. This is strong, cross-checked
confirmation, not a one-off coincidence — implemented a real fallback path in
`NvencEncComponent::process()` (kept the original `cros_gralloc_handle_t` path first, for hand-built
`C2Work` tests, which may still send genuine cros_gralloc handles; added the generic-wrapper path as
a fallback when the size check fails), rebuilt (~17s), redeployed, retested.

**The fallback parses cleanly — no more "isn't a cros_gralloc_handle" or "matches neither known
layout" errors.** But the very next step, `vtest_encode_resolve_res_id()` (`DRM_IOCTL_PRIME_FD_TO_HANDLE`
followed by `DRM_IOCTL_VIRTGPU_RESOURCE_INFO`, this component's own mechanism for turning a raw
dma-buf fd into virglrenderer's Venus resource id), now fails: `DRM_IOCTL_VIRTGPU_RESOURCE_INFO
failed: Out of memory`. `PRIME_FD_TO_HANDLE` itself succeeds fine (`bo_handle=1`, a normal-looking
fresh GEM handle) — only the *virtgpu-specific* second ioctl fails.

**Checked something that should have been checked before ever trusting this mechanism as general:
what driver `/dev/dri/renderD128` actually is inside this container.** `cat
/sys/class/drm/renderD128/device/uevent` → `DRIVER=nvidia`. This is the **real NVIDIA render node**,
not a virtio-gpu kernel driver — there is no actual virtio-gpu kernel device anywhere in this
container-based (not VM-based) architecture at all. `DRM_IOCTL_VIRTGPU_RESOURCE_INFO`'s ioctl number
only means "give me this blob resource's virtio-gpu metadata" when sent to an *actual* virtio-gpu
driver; sent to the real NVIDIA driver, it's just some ioctl number in NVIDIA's own command space —
whatever it does there is incidental, not a real resource lookup. That the standalone
`tests/tier7_vcmd_encode_resource_test.c` client got a real, working `res_id` back from this exact
call sequence earlier in this project's history was real and reproducible, but only because *that*
test's buffer was one this component's *own* allocation path (`nvidia_venus.c`'s
`vtest_gpu_alloc_gpu()`) created in the first place — meaning something in that allocation flow
leaves this exact ioctl answerable for buffers *it* made, not that the ioctl generically resolves
any dma-buf's Venus identity.

**The real, now well-understood shape of the remaining problem**: `scrcpy`'s actual capture buffer
(from `GraphicBufferSource`'s virtual-display capture, the real production path any screen-recording
app would use) is a genuine, importable dma-buf — `PRIME_FD_TO_HANDLE` proves that — but it was never
allocated through this project's own Venus/`nvidia_venus.c` GPU-allocation path, so virglrenderer's
host-side resource table has no entry for it at all. `virgl_renderer_resource_export_blob(res_id)`
— the whole mechanism `VCMD_ENCODE_RESOURCE` is built on — fundamentally cannot reach a buffer that
was never registered as a Venus resource in the first place, no matter how correctly its
`native_handle_t` gets parsed. This isn't a bug to fix in the parsing code; it's confirmation that
**this specific class of buffer needs a different transport than the one built so far.**

The good news: this project doesn't actually need Venus/virtio-gpu's resource-id abstraction to move
this fd at all. redroid runs guest and host on the *same real kernel* (containerization, not
virtualization) — exactly the situation `redroid-hwenc`'s own VA-API daemon already solves, by
passing the raw dma-buf fd directly from the Codec2 component to its host-side daemon over a plain
Unix domain socket with `SCM_RIGHTS` (no Venus, no resource ids, no virtio-gpu anywhere in that
path — it doesn't need any of that plumbing because the fd is already valid on the same kernel both
sides share). This project's own `VCMD_ENCODE_RESOURCE` was the right tool for encoding a buffer
Venus itself allocated (Tier 7's original spikes, all genuinely GPU-tiled/Venus-owned resources) —
but for a plain, non-Venus dma-buf like this one, the daemon's simpler `SCM_RIGHTS` pattern is the
correct mechanism, not a variant of the existing one.

**Where this leaves Tier 7, precisely**: two working, understood transports for two different kinds
of input, not one universal path — `VCMD_ENCODE_RESOURCE` for genuinely Venus-owned resources
(proven, three real spikes deep), and a new, small `SCM_RIGHTS`-based listener (mirroring
`redroid-hwenc`'s own already-working daemon code almost directly, since the underlying mechanism is
identical) for plain dma-bufs like `GraphicBufferSource`'s capture buffer. The component's own
`process()` needs to pick the right transport based on whether `vtest_encode_resolve_res_id()`
actually finds a resource id (already distinguishable, since it returns 0 on failure) — falling back
to the new socket path when it does. Not yet built - the next concrete, well-scoped step, with a
working reference implementation to adapt sitting in the sibling project rather than needing to be
invented from scratch.

## 2026-09-26 (same day, continued) — The SCM_RIGHTS transport built and confirmed producing real, valid, decodable NVENC output; two more real bugs found closing the loop with a genuine client

Built the new transport described at the end of the previous entry. `patches/virglrenderer/
nvenc_scm_protocol.h` defines the wire shape (width/height/drm_format/stride/modifier, an
`EncodeRequest`/`EncodeResponse` pair - deliberately the same shape as redroid-hwenc's own VA-API
daemon protocol, since the mechanism is identical). `patches/virglrenderer/nvenc_scm_listener.c`
runs as its own detached thread inside `virgl_test_server` (started once from `vtest_main`'s own
entry point, right before the main server loop) - `accept()`s connections, receives an fd via
`recvmsg()`/`SCM_RIGHTS`, and calls straight into the *existing* `vtest_gpu_encode_dmabuf()` -
confirmed that function never needed anything Venus-specific, only a dma-buf fd and its layout, so
zero changes to the actual NVENC/Vulkan/CUDA pipeline were needed, only a new way to reach it.
Guest side: `vtest_encode_via_scm()` in `vtest_encode_client.cpp`, called from
`NvencEncComponent::process()` as a fallback exactly when `vtest_encode_resolve_res_id()` returns 0
(a real, importable dma-buf that isn't a Venus resource) rather than as a replacement for the
existing, still-correct `VCMD_ENCODE_RESOURCE` path.

**One real correctness bug caught before it shipped**: the initial draft had the SCM listener's fd
parameter "consumed" the same way redroid-hwenc's own protocol comment describes its dma-buf fd -
but that daemon's fd is genuinely owned by its sender in a way this project's isn't.
`dmabufFd` here is *borrowed* from the input `C2Handle`/`native_handle_t` (exactly like the
existing `vtest_encode_resolve_res_id()` call already treats it) - closing it from
`vtest_encode_via_scm()` would use-after-close whatever else in the framework still holds that same
block. Fixed before ever deploying it: the guest side never closes its borrowed fd (SCM_RIGHTS
already gives the host an independent kernel-level dup), only the *host's own* received copy
(`vtest_gpu_encode_dmabuf()`'s existing, correct contract) gets closed.

**A second, real design gap, thought through rather than guessed**: this new path has no reliable
modifier to send - the generic native_handle_t wrapper this component falls back to parsing has no
identifiable modifier field at all (see the previous entry). Matching redroid-hwenc's own VA-API
daemon philosophy (*the host determines its own real modifier by asking its own driver*, never
trusting a value the sender can't actually know), added `vtest_gpu_encode_discover_modifier()` to
`vtest_gpu_encode.c` - the same non-linear/single-plane/renderable+samplable enumeration
`vtest_gpu_alloc.c`'s own allocator already uses when it first creates a buffer, reused here as a
query rather than an allocation. The SCM listener calls it whenever the guest sends modifier `0`
(its own "don't know" sentinel), overriding the guest's value rather than trusting it.

**First real test, immediately encouraging**: no more `IllegalStateException` from scrcpy at all -
progress past every previous wall. Real bytes came back (310 for the first frame, 40 for
subsequent ones) but scrcpy's recorder rejected the stream with `The first video packet is not a
config packet`. Added a temporary raw-bytes dump on the host side and inspected the actual output
directly (`ffprobe`): **a completely valid, correctly decodable H.264 stream** - real SPS (`0x67`)
and PPS (`0x68`) NALs followed by a real IDR slice (`0x65`), `ffprobe` reporting `key_frame=1
width=720 height=1280 pix_fmt=yuv420p pict_type=I` with zero errors. The NVENC pipeline, the
SCM_RIGHTS transport, and the modifier auto-discovery are all now confirmed correct on real
hardware, encoding a real captured Android frame - the remaining gap was purely in how the bytes
get handed to the framework, not whether they're right.

Two more real, distinct bugs, both found by reading actual reference AOSP source rather than
guessing at Codec2's own conventions:

1. **NVENC's own default (`repeatSPSPPS=0`) doesn't inline SPS/PPS in-band at all** - they're
   retrievable once, separately, via `nvEncGetSequenceParams()`, which this module never called.
   Set `presetcfg.presetCfg.encodeCodecConfig.h264Config.repeatSPSPPS = 1` in
   `encode_reconfigure_locked()` so every IDR carries its own SPS/PPS inline - confirmed this is
   what actually produced the SPS/PPS bytes the `ffprobe` dump above depends on.
2. **A raw Annex-B buffer with inline SPS/PPS still isn't what the framework expects as
   "the config packet."** Read AOSP's own reference software encoder
   (`frameworks/av/media/codec2/components/avc/C2SoftAvcEnc.cpp`) rather than guess: on a
   component's first output work, it wraps just the header bytes in a
   `C2StreamInitDataInfo::output` and pushes it onto `work->worklets.front()->output.configUpdate`
   - a *separate* channel from the regular output buffer, not something inferred from buffer
   content. Added the same shape to `NvencEncComponent::process()`: on the first successful encode
   only, scans the returned bytes for the first VCL NAL (slice types 1-5, distinguishable from SPS/
   PPS/other NAL types safely since H.264's own emulation-prevention bytes make a genuine start
   code sequence impossible to occur by coincidence inside NAL payloads), splits everything before
   it into a `C2StreamInitDataInfo`, and sends only the frame portion as the regular buffer from
   then on.

**Not yet confirmed working end to end** - a real, separate design gap surfaced immediately after
deploying this fix, before it could be properly exercised: the persistent host-side encoder session
(`vtest_gpu_encode.c`'s own `enc` struct, by design reused across calls - see the 2026-09-25 Tier 7
entries for why) only re-initializes NVENC (where `repeatSPSPPS` lives) on a *resolution* change,
never on a genuinely new streaming session at the same resolution. A guest-side container restart
without a matching *host-side* vtest-server restart reconnects into the same persistent, already-
"warmed" encoder state, which correctly continues emitting P-frames rather than a fresh IDR+SPS/PPS
- meaning the CSD-split fix's own retest kept receiving 40-byte P-frame-shaped buffers with nothing
to split, not a failure of the split logic itself. This is a real, well-understood gap with a known
shape (the reference `C2SoftAvcEnc.cpp` handles the equivalent case via
`C2StreamRequestSyncFrameTuning` - explicit "give me a fresh IDR now" signaling from the framework,
which this component doesn't implement yet) - the concrete next item, not a mystery.

**A separate, real operational finding, worth flagging even though it's not this session's bug to
fix**: forcing `cmd device_config put codec_fwk aidl_hal true` (needed - see the previous session's
own finding that `Codec2Client::GetServiceNames()` never even queries the `default` AIDL store
without it) persists across container restarts (`device_config`'s backing store lives in
`/data/misc/`, unlike `setprop`), and after several rapid restart cycles in the same session,
`zygote` itself began crash-looping (`ServerConfigurableFlagsReset ... updatable crashing
detected`), taking `netd` down with it and breaking host-to-container networking entirely (the
actual proximate symptom hit: `ping` to the container's own bridge IP returning "Destination Host
Unreachable"). Not confirmed whether the `aidl_hal` flag itself is the trigger or a coincidence of
this session's unusually high restart cadence - a fresh container from the same image, with the
flag never set, also hit a boot hang once under the same rapid-restart conditions, then booted
clean on the very next attempt with no changes at all. Logged as a real, reproducible-enough
caution for next time (avoid rapid-fire container/vtest-server restarts back to back; give each one
time to fully settle) rather than a confirmed root cause.

## 2026-09-26 (same day, continued further) — A complete, valid, correctly-muxed H.264/MP4 recorded end to end for the first time — and a new, real content bug found underneath the plumbing bugs

Deployed the full NVENC service (binary + all 45 shared libraries from the earlier recursive
`readelf` closure + the CSD-split fix) into a fresh container, this time re-applying
`debug.stagefright.ccodec=4`/`debug.stagefright.c2inputsurface=-1` directly via `setprop` at
runtime rather than the boot-cmdline gate (simpler when the container wasn't launched with
`androidboot.use_redroid_c2=1` in the first place - these are plain `debug.*` properties, not
`ro.*`, so nothing stops setting them after boot). Confirmed `c2.hardware.encoder.h264 (hw)
[vendor]` registered and listed by a real `scrcpy --list-encoders` again.

**First real milestone: `scrcpy --record` completed successfully, zero errors, against a genuinely
fresh encoder session** (the vtest server this test connected to had never encoded a single frame
before, so `encode_reconfigure_locked()` correctly fired and applied `repeatSPSPPS`). `ffprobe`
confirms a **fully valid, correctly muxed MP4**: real H.264 High profile, 720×1280, 11 frames,
`extradata_size=40` (the SPS+PPS the CSD-split fix produced, now living where a real MP4 container
expects it), `probe_score=100`. This is the first time in this project's entire history that a real
client recorded a complete, structurally correct video file through the hardware encoder path -
every plumbing bug from today's earlier entries (service registration, shared-library closure,
`media_codecs.xml`, `repeatSPSPPS`, the CSD/`configUpdate` split) is now confirmed fixed together,
not just individually.

**But the actual picture is wrong**: extracted a frame and inspected it directly rather than
declare victory on file validity alone - solid black. Checked `signalstats`' `YAVG` across every
frame of two separate recordings (11 frames, then 22): **exactly `16` (limited-range black) on
every single frame, zero variance** - not a corrupted/garbled read (which would show noise or
structure, matching Tier 5's own well-documented 64-byte-grid pattern), not a warm-up artifact
(persists across the entire clip, not just frame 0). Two theories tested directly rather than
assumed:

1. **A missing producer-fence wait.** `SurfaceFlinger`'s `GraphicBufferSource` hands a captured
   buffer to a consumer together with an acquire fence a real `BufferQueue` consumer is supposed to
   wait on before touching the memory, in case the GPU compositor is still writing when the buffer
   is dequeued - `NvencEncComponent::process()` reads the fd immediately with no such wait at all.
   Added `block.fence().wait(...)` right after obtaining the block. **Ruled out**: `logcat` showed
   a kernel-level `nv_drm_prime_fence_context_create_ioctl: *ERROR* Failed to import fence
   semaphore surface` correlated 1:1 with every single encode call (22 errors for 22 frames, zero
   anywhere else in a 200-line window before this code ran) - the wait fails at the driver level
   every time rather than actually blocking, so it protects nothing in this specific environment.
   Reverted (kept as a documented, ruled-out theory in the component's own comment, not a live
   no-op) rather than left in as false reassurance.
2. **Format mapping.** Directly confirmed `libdrm`'s own `DRM_FORMAT_ABGR8888 = fourcc_code('A',
   'B','2','4') = 0x34324241` matches exactly what the raw handle dump showed, and
   `drm_format_to_vk()` maps it to `VK_FORMAT_R8G8B8A8_UNORM` correctly - format identification
   itself isn't the bug.

**Leading theory, not yet tested**: this SCM_RIGHTS path derives `stride` from one specific integer
offset inside the still-unidentified generic wrapper handle, and separately derives `modifier` from
`vtest_gpu_encode_discover_modifier()` (a driver query, independent of the buffer's actual origin).
Those two values are then both fed into the *same* `VkImageDrmFormatModifierExplicitCreateInfoEXT`
plane layout for the plain-import step - but for anything other than `DRM_FORMAT_MOD_LINEAR`, a
"row pitch" is not a simple linear byte-stride at all; it's specific to whatever proprietary tiling
arrangement that exact modifier defines, defined by the driver, not computable independently by
whoever happens to be sending the request. Pairing a stride read from an unrelated part of an
unknown struct with a modifier discovered through a completely different, unrelated query - with no
guarantee the two ever described the same real layout to begin with - is a very plausible way to
get an image that creates and copies without any Vulkan validation error (nothing here is exposed
to CPU-side validation the way the plain byte comparison in Tier 5's own bug was) while still being
wrong, silently. The existing Venus-owned-resource path (`VCMD_ENCODE_RESOURCE`) never has this
problem, since Venus's own resource creation is the one true source of both values together,
already proven correct across three real spikes.

**Not yet fixed** - the next concrete step: either avoid the explicit modifier/stride pairing
entirely for this path (e.g., importing without `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` if this
platform's dma-buf import allows an implicit/opaque tiling negotiation instead of a caller-supplied
explicit one), or find a way to query stride and modifier as a *matched pair* from the same source
for a buffer this component didn't allocate - genuinely open, not yet attempted.

## 2026-09-26 (same day, continued further still) — Three real, live-debugged fixes with the user directly connected, and the actual remaining crash root-caused to a specific Mesa/Venus assert

Continued live, with the user connecting via `scrcpy` themselves while checking each finding in
real time - a genuinely different, faster debugging loop than the usual "deploy, headless test,
inspect" cycle, since crashes and symptoms could be reproduced and correlated within seconds of
them happening on real hardware.

**Fix 1 - a real GEM handle leak, confirmed as a contributing cause of an intermittent
SurfaceFlinger crash.** `NvencEncComponent::renderNodeFd()` keeps one render-node fd open for the
component's entire lifetime (by design, documented in its own header), but
`vtest_encode_resolve_res_id()` imported a brand new local GEM handle via
`DRM_IOCTL_PRIME_FD_TO_HANDLE` on every single call and never released it - a real, unbounded leak
into that one fd's own handle table. Caught red-handed: a completely unrelated buffer (a 108x108
right-click context-menu icon, nothing to do with this component at all) triggered
`DRM_IOCTL_GEM_CLOSE failed (handle=1) error -1` in `nvidia_venus.c`'s own logging, immediately
before SurfaceFlinger's RenderEngine aborted - the exact leaked handle number. Fixed by adding
`DRM_IOCTL_GEM_CLOSE` right after resolving the resource id; nothing past that point needs the
local handle. Real, but (as later confirmed) not the *only* cause of this crash - see below.

**Fix 2 - `force_idr`, closing the loop on the "not a config packet" / "non-existing PPS"
family of errors for good.** The persistent host-side encoder session
(`vtest_gpu_encode.c`) only re-initializes NVENC - where `repeatSPSPPS` lives - on a genuine
*resolution* change, never on a new streaming session at the same resolution. Every earlier test
in this arc needed a fresh `virgl_test_server` restart before each single attempt to get a valid
IDR+SPS/PPS, which is obviously not sustainable for a real user connecting and reconnecting.
Added a `force_idr` field to the SCM_RIGHTS wire protocol and
`vtest_gpu_encode_force_idr()` (resets the persistent session's cached resolution, forcing the next
call to re-run `encode_reconfigure_locked()` regardless of size match) on the host side; the
component now requests it on its own first call, using the same `mCsdSent` flag already tracking
whether a CSD has been produced yet. **Confirmed reliable across multiple consecutive live
connection attempts with zero server/container restarts in between** - the exact fragility this
was meant to fix.

**Fix 3 - the real reason the hardware and software encoders never appeared together, and it
was never actually a "both vs. either/or" limitation.** The user asked the sharp, right question
directly: does enabling the hardware encoder inherently exclude the software one, and how does
redroid-hwenc's own AMD/Intel deployment look by comparison? Checked redroid-hwenc's own README
directly rather than assume: `"scrcpy picks up c2.hardware.encoder.h264 automatically... with no
changes to redroid or scrcpy needed at all"` - i.e. coexistence is normal and expected, not
something this project should have to fight for. Traced the actual mechanism with real
tools instead of guessing: `dumpsys android.hardware.media.c2.IComponentStore/software` (the exact
binder name `Codec2Client` queries in AIDL mode) reported **`NONE`** - a real, empty stub, while
`lshal` confirmed the *actual* working software codecs are a genuine, separate legacy HIDL service
(`android.hardware.media.c2@1.0/1.1/1.2::IComponentStore/software`, backed by the real
`mediaswcodec` process, pid confirmed via `/proc/<pid>/cmdline`). The root cause:
`mediaswcodec` decides **once, at its own process startup**, which interface(s) to register,
based on `media.c2.hal.selection` *at that moment* - since it starts early in boot, long before
this session's runtime `setprop`/`device_config put` calls ever ran, it had already committed to
HIDL-only. Restarting `mediaserver` alone (the existing, already-known fix for its own stale
*client-side* cache) does nothing for this - it's a completely different process with a completely
different, one-time startup decision. **Fix: `kill -9` on `mediaswcodec` itself, after setting the
properties**, forcing it to restart and re-evaluate - confirmed immediately via `dumpsys` going
from `NONE` to a full, real component list, and `scrcpy --list-encoders` then showing
`c2.hardware.encoder.h264 (hw) [vendor]` *and* `c2.android.avc.encoder (sw)` *side by side*, freely
selectable via scrcpy's own `--video-encoder` flag with no other change needed - exactly matching
redroid-hwenc's own experience once done correctly, confirming this was never an inherent
either/or limitation, only an ordering bug in *this* session's own setup sequence.

**With all three fixes in place, the user connected live and it still crashed** - same exact
`SIGABRT` in `vn_ring_submit_locked`, called from
`vn_GetPhysicalDeviceFormatProperties2`/`vn_GetAndroidHardwareBufferPropertiesANDROID`, same full
stack down to `SkiaRenderEngine::mapExternalTextureBuffer`, confirming the GEM leak (fix 1) was a
real bug but not the sole cause - this crash is more fundamental. Read the actual Mesa source for
`vn_ring_submit_locked` (`external/mesa3d/src/virtio/vulkan/vn_ring.c`, from this project's own
earlier `0001-venus-vtest-sync-fd-and-dma-buf-import-plus-fixes.patch`) rather than keep guessing
from stack traces alone: the function and its helpers (`vn_ring_cs_upload_locked`,
`vn_ring_submission_prepare`) carry several live `assert()`s on internal command-stream-encoder
state (`cs->storage_type == VN_CS_ENCODER_STORAGE_POINTER && cs->buffer_count == 1`, `cs_size ==
vn_cs_encoder_get_len(cs)`) - on a userdebug build, these are real, active checks, not compiled out.
The exact same `vn_GetAndroidHardwareBufferPropertiesANDROID` call chain was already confirmed
**reliably working**, repeatedly, for many different buffer sizes/formats back in Tier 4's own
`REDROID-DIAG`-instrumented testing - the one thing different about *this* buffer is that it's the
first-ever `HW_VIDEO_ENCODER`-usage buffer this exact code path has had to handle: `nvidia_venus.c`
allocates it GPU-only/`OPTIMAL`-tiled (`alloc_flags=0x0`, no `MAPPABLE`, per Tier 4's own documented
behavior), unlike every buffer Tier 4's own testing used. **Working hypothesis, not yet confirmed**:
something about querying AHB format properties for a non-mappable, GPU-only-tiled buffer corrupts
or exhausts the ring's own command-stream encoder state in a way ordinary (mappable) buffers never
did - genuinely new territory for this already-proven-working call chain, not a regression in
anything touched today.

**Where this leaves the project**: the three fixes above are real, valuable, and committed
independently of whatever remains broken - a live connection is now far more resilient (no
`virgl_test_server` restart choreography needed, both encoders freely selectable) even though the
hardware path itself still crashes intermittently and the picture is still black when it doesn't.
**Next concrete step**: instrument `vn_ring_cs_upload_locked`/`vn_ring_submission_prepare` (or
whichever of their internal asserts is the one actually firing - not yet pinned down to a single
line) specifically for a `HW_VIDEO_ENCODER`-usage buffer's format-properties query, to find what's
actually different about this call versus the many confirmed-working ones from Tier 4.

## 2026-09-26 (same day, continued yet further, from a second machine over Tailscale) — A real regression in this project's own modified `virgl_test_server`, found and fixed by going back to first principles, and the actual remaining bug finally isolated in the clear

Resumed with the user connecting from a different machine (`jgustavo46`) over Tailscale, through a
`socat` port-forward to the container's Docker-bridge address (no code changes needed for this,
just host networking - `TCP-LISTEN:15555,fork,reuseaddr` forwarding to the container's `172.17.0.2:5555`).

**A real architectural question, worth its own detour.** The user asked directly: shouldn't AMD/
Intel and NVIDIA ideally share one redroid image, with vendor differences handled entirely on the
host? Answered honestly rather than assume it was already true: redroid-hwenc never needed Venus at
all (AMD/Intel's own Mesa drivers run natively in the bionic guest), while this project needed it
unconditionally (NVIDIA's proprietary driver can't be ported to bionic) - so today, the two
projects' encode components are structurally similar (grab a dma-buf fd, hand it to a host-side
process, get bytes back) but not literally shared code. Confirmed this is a real, achievable future
goal, not yet attempted - noted in the main README.

**Software encoder, tested for the first time this session against a genuine live (not headless)
connection, immediately surfaced two more real, load-bearing bugs.** Both traced with the same
"check the real evidence, don't guess" discipline as everything else today:

1. **A crash tied to live mirroring, not to the encoder at all.** Live connections crashed
   `SurfaceFlinger` almost immediately (identical `SIGABRT` signature to every earlier "hardware
   encoder" crash); a plain `--record` session on the exact same container, same duration, never
   did. Tested directly rather than assumed: `--no-control` on a live connection stopped the crash
   entirely. This means the whole day's "hardware encoder crashes SurfaceFlinger" framing was
   *wrong* - the trigger is scrcpy's control channel (very likely the pointer/cursor icon surface
   Android sets up once a real `InputManager` connection exists), completely independent of which
   video encoder is in use. Not yet fixed, but now correctly scoped as a general live-mirroring
   issue, not an NVENC-specific one.
2. **A silent regression in this project's own modified `virgl_test_server` that broke *normal*
   rendering entirely** - discovered because, even with `--no-control` avoiding the crash, the
   screen came back solid white (not black, not the software encoder's own known corruption -
   genuinely blank) on every container tested, including brand-new ones. `screencap` itself started
   hanging outright at one point, traced via `debuggerd -b` to `RenderEngine`/`SurfaceFlinger`
   sitting completely idle (`condition_variable::wait`, no pending work at all) while `screencap`'s
   own thread blocked forever on a `std::future` that would never be fulfilled - not a Venus/Mesa
   assert this time, a request that never even reached RenderEngine. Also found, along the way, six
   orphaned `virgl_render_server` child processes accumulated from the day's many crash-and-restart
   cycles (each holding real host memory, likely real GPU-side Vulkan context state too) - killed
   them, which helped the *hang* specifically but not the white screen.
   **Isolated the real cause with a clean A/B test**: swapped back to the untouched, pristine
   `virgl_test_server` binary (the one waydroid-nvidia's own release ships, kept as a backup since
   session one) - real content, every time, on multiple fresh containers. Swapped back to this
   project's own modified binary (with `VCMD_ENCODE_RESOURCE` support) - white, every time. **This
   project's own build of `virgl_test_server` has a real regression**, unrelated to anything in
   today's earlier fixes.

   First hypothesis, plausible but wrong: the new `nvenc_scm_listener` pthread (added two sessions
   ago, running for the process's entire lifetime) combined with `virgl_test_server`'s own internal
   `fork()` (used once per Venus context, to spawn its `virgl_render_server` child) - a textbook
   hazard, since a thread holding any libc-internal lock (malloc's arena lock, the dynamic linker's
   own lock from a `dlopen()`) at the exact moment another part of the process calls `fork()` leaves
   that lock permanently held in the child, deadlocking any later call that needs it (essentially
   any `malloc()`). Removed the pthread entirely, moved the SCM_RIGHTS listener to a genuinely
   separate process instead (`patches/nvenc-daemon/nvenc_scm_daemon.c`, a small standalone `gcc`-built
   binary reusing `vtest_gpu_encode.c` unchanged, its own `main()`, no shared address space with
   `virgl_test_server` at all - this also happens to structurally match redroid-hwenc's own VA-API
   daemon, directly relevant to the architecture question above). **Rebuilt, retested - still
   white.** The pthread was a real, worth-keeping architectural fix (removes a genuine hazard
   class), but it was not the cause of *this* regression. Checked for a shared-library ABI mismatch
   next (a stale `libvirglrenderer.so.1` next to a rebuilt `virgl_test_server`) - ruled out directly,
   `md5sum` confirmed the deployed library is byte-for-byte the one this project's own rebuild
   produces. Checked the new wire-protocol command ID (`VCMD_ENCODE_RESOURCE = 45`) for a collision
   with anything existing - none found, 45 is genuinely the next free number after 44. **Root cause
   not yet pinned to a specific line** - deferred rather than chased further tonight, since a clean,
   practical workaround exists and unblocks everything else.

   **The practical fix, available specifically because the SCM daemon is now a separate process**:
   run the *pristine*, confirmed-correct `virgl_test_server` for real Venus/rendering traffic,
   alongside the new *standalone* `nvenc_scm_daemon` for encoding - since a real
   `GraphicBufferSource` capture buffer was already confirmed (previous session) to always resolve
   via `SCM_RIGHTS`, never `VCMD_ENCODE_RESOURCE`, this combination loses nothing for the actual use
   case while completely avoiding whatever regression lives in this project's own modified
   `virgl_test_server`. Confirmed working: `screencap` renders real content again (search bar, all
   icons, the wallpaper - with the already-known, separately-tracked Tier 5 dashed-line corruption,
   nothing new), and a real NVENC encode through the standalone daemon still produces a complete,
   valid, `probe_score=100` MP4 with zero crashes.

**With the rendering-breaking regression out of the picture, the actual remaining NVENC content bug
is finally visible on its own, and it's exactly what the stride/modifier hypothesis predicted** -
not solid black anymore (that was very likely this same regression compounding with the real bug,
producing a strictly-worse combined symptom), but genuine, recognizable, *structured* corruption:
a real status bar and layout visible, with the same checkerboard-block pattern this project's own
Tier 5 investigation already extensively characterized as the signature of reading GPU-tiled
memory as if it were plain linear. This is real, concrete progress - the previous "totally opaque,
uniformly black" symptom is gone, replaced by a symptom this project already has a full diagnostic
playbook for. **Next session**: apply Tier 5's own untiling-readback approach (or a correctly
paired stride/modifier, now that a clean baseline exists to test against) to this specific
SCM_RIGHTS-sourced buffer.

### 2026-09-26 (same day, continued yet further still): the checkerboard bug, solved - three real bugs, one wrong assumption exposed by direct evidence

Picked up exactly where the previous entry left off: apply a correct stride/modifier pairing to the
SCM_RIGHTS-sourced buffer. What actually happened took several wrong turns before landing on the
real fix - each one a genuine finding worth keeping, since the wrong turns are what eventually
forced the evidence that solved it.

**Wrong turn 1: "this driver exposes one non-linear candidate, just pick it."** Added logging to
`vtest_gpu_encode_discover_modifier()` and found the opposite: **six** real non-linear candidates
for `AB24`/`ABGR8888` on this RTX 4060 (`0x300000000606010` through `...015`), differing only in
NVIDIA's own low-nibble block-height field of its public `BLOCK_LINEAR_2D` modifier encoding - a
real tiling parameter the driver picks based on the image's actual height. The existing code just
took the first match, with no basis for picking the *correct* one among six. Fixed properly by
mirroring `vtest_gpu_alloc.c`'s own pattern: create a throwaway image with the full candidate list
via `VkImageDrmFormatModifierListCreateInfoEXT` and read back which one the driver *actually*
assigned via `vkGetImageDrmFormatModifierPropertiesEXT()` - the same choice the driver would make
for a real allocation at this size, not a guess. Real fix, kept - but the corrupted frame that came
out the other end was pixel-for-pixel *unchanged*. Something else was still wrong.

**Wrong turn 2: the explicit import's `rowPitch` used the sender's plain gralloc `stride` directly.**
For a non-linear modifier, `VkSubresourceLayout::rowPitch` in an explicit-layout import isn't a
plain byte stride the way a linear image's is - it's the driver's own internal tiled pitch, which
`stride` (a linear-image concept) can't supply by arithmetic. Fixed the same way as the modifier
itself: probe a throwaway image at the real modifier, read back its real layout via
`vkGetImageSubresourceLayout()`, use *that*. Also real, also kept - and also produced a
byte-for-byte identical corrupted frame. That result should have been the tell: if changing the
pitch fed into an import changes nothing about the output, the import isn't the thing reading it
wrong.

**Wrong turn 3, and the width bug that was real: `width` is the display size, not the buffer's own
size.** Added a one-line diagnostic print of the values actually flowing through
`vtest_gpu_encode_dmabuf()` and found `stride=3072` for a 720-wide frame - 768 pixels at 4
bytes/px, not 720. Every image this daemon created for the imported/probed buffer used
`extent.width = width` (720): a width that doesn't match the memory the dma-buf actually
describes. `NvencEncComponent.cpp`'s own comment already separately confirmed this same wrapper
carries an aligned/padded width at a different offset than the display width it also reports -
this daemon just wasn't using it. Fixed by deriving the buffer's real width from
`stride / bytes_per_pixel` and using *that* for the imported/probe images, cropping down to the
display width/height only in the final copy region. Confirmed self-consistent immediately: the
probed real rowPitch for a 768-wide image came back as exactly 3072 - matching the sender's stride
exactly. A real, necessary fix - and the resulting frame *changed* (proof something upstream of the
copy was now different) but was still corrupted, in a similar smeared way.

**The actual breakthrough: stop guessing, look at the real bytes.** Three plausible-sounding fixes
in and the picture was still wrong, which means the remaining theories (tiling variant, pitch,
width) were treating symptoms of something not yet directly observed. Added a five-line temporary
diagnostic to the daemon: `mmap()` the raw dma-buf fd directly with `PROT_READ`, bypassing Vulkan,
CUDA and every modifier-interpretation theory entirely, and dump the bytes to a file. Rendered them
as plain, tightly-packed linear RGBA at the now-known-correct 768×1280 real width. **The actual
Android home screen came out immediately and almost perfectly recognizable** - search bar, Google
logo, wallpaper, every launcher icon in the right place - with only a minor, separate artifact
(thin scattered horizontal dropout lines, most consistent with a synchronization/torn-write issue
in the *source* buffer, not with anything this project's own pipeline does to it).

This settled the real question directly instead of arguing about it further: **this buffer is
genuinely `DRM_FORMAT_MOD_LINEAR` (0)**, exactly as the sender had reported all along (there's no
identifiable modifier field in this wrapper, so it reports 0 - correctly, as it turns out). The bug
was never in the modifier math. The bug was that `nvenc_scm_daemon.c`'s own `handle_connection()`
treated a reported `modifier == 0` as "unknown, please guess" and called
`vtest_gpu_encode_discover_modifier()` to replace it with a real, confirmed, but *wrong* non-linear
modifier - forcing a genuinely linear buffer through tiled-import machinery for every single frame
this transport has ever encoded. Fixed by trusting the sender's `0` as a real answer: removed the
override entirely, `modifier = req.modifier` unconditionally now.

**One more independent bug, found immediately after by symptom, not by theory**: with the source
import finally correct, the encoded frame was *still* wrong, but visibly differently wrong (a
diagonal shear/wave pattern, not the earlier checkerboard) - and structurally more damaged than the
now-known-good raw source bytes. The remaining culprit: `encode_reconfigure_locked()`'s own
`copy_image` (the persistent surface this module owns and hands to NVENC via
`NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY`) was being created with its modifier candidate list forced
down to a single entry - whatever the *source's* modifier turned out to be (now correctly 0,
meaning `copy_image` was being forced to LINEAR too). But `copy_image` is a surface this module
allocates fresh for NVENC's own benefit - its ideal layout is a completely independent question
from whatever the source happened to use, and NVENC/CUDA-array interop almost certainly wants
whatever the driver considers optimal for that role, not "whatever the source was." Fixed by
refactoring `vtest_gpu_encode_discover_modifier()` into a lock-free `discover_modifier_locked()`
core (needed since `vtest_gpu_encode_dmabuf()` already holds `enc_mutex` at this call site) and
using it to pick `copy_image`'s own modifier independently, from its own real candidate list, every
time it's (re)configured.

**Result: a real, correctly-positioned, correctly-colored Android home screen, decoded from actual
NVENC hardware output** - search bar, wallpaper, every icon exactly where it belongs. The only
remaining artifact is the same scanline-level dropout noise already present in the raw,
unprocessed source bytes, confirmed via the mmap dump above - i.e. it's upstream of this project's
own encode pipeline entirely, not introduced by it. Four real, independent bugs fixed this session:
the modifier-candidate selection (kept, matters for the still-separate `VCMD_ENCODE_RESOURCE`
transport, which really can carry non-zero source modifiers), the explicit-layout rowPitch source
(kept, same reasoning), the display-vs-real buffer width mismatch (kept, load-bearing), the
wrongly-overridden source modifier (the actual root cause of the checkerboard), and copy_image's
modifier wrongly tied to the source's (the actual root cause of the final shear). A fifth real bug
found and fixed the same day: `copy_image`'s NVENC `bufferFormat` was hardcoded to
`NV_ENC_BUFFER_FORMAT_ARGB` regardless of the source's real channel order, producing a visible R/B
channel swap - fixed by deriving it from the actual format instead.

### 2026-09-26 (same day, one more round): cross-machine GPU/driver comparison - the remaining artifact is a real, systemic NVIDIA driver limitation, not this project's bug

User's own question, and a good one: how much of the remaining scanline dropout is this project's
code versus something about this specific GPU/driver not being fully supported? Tested by standing
up the exact same pipeline - literally the same container image, `docker commit`-snapshotted off the
working jgustavo48 setup and transferred whole, plus the same host binaries - on **jgustavo47** (GTX
1050 Ti, Pascal, driver 580.105.08, notably *older* than the 595.71+ waydroid-nvidia's own write-up
documents as the minimum for this whole Venus approach).

Getting there needed fixing three real host prerequisites, none of them GPU-related: missing
`ext4`/`erofs` kernel modules (Android's APEX packages loop-mount as one of these; a host that never
needed either had neither loaded - a documented gotcha from this same fleet's own jgustavo46 bring-up
history), `/dev/binder`/`hwbinder`/`vndbinder` created `0600` instead of `0666` by a bare `modprobe`,
and `virgl_test_server`'s own `virgl_render_server` helper missing from its hardcoded install path
(`/usr/local/libexec/`) - none of these are specific to this project or to NVIDIA, just gaps from a
host that had never run redroid before.

**With those fixed, both encoders on the 1050 Ti are clean** - no scanline dropout, no color swap,
software and NVENC output visually indistinguishable from each other. A direct Vulkan probe
confirmed both GPUs expose the *same* DRM modifier structure for this format (7 candidates: 6
non-linear block-linear variants plus linear, same low-nibble block-height encoding, just a
different chip-family ID baked into the modifier) - so it isn't that the older card has less tiling
complexity to get right.

**The actual mechanism, found by re-testing `block.fence().wait()` a second time** (the user's own
suggestion, after proposing and then talking ourselves out of a full EGL-native-fence-sync
experiment): re-added it with proper logging, rebuilt, redeployed. Result: `wait()` returns `C2_OK`
(`valid=1 ready=1`) on every call, while the kernel logs `nv_drm_prime_fence_context_create_ioctl:
Failed to import fence semaphore surface` at the same rate underneath it - i.e. libui's `Fence::wait()`
(confirmed by reading its actual source, `vndk/C2Fence.cpp` → `ui/Fence.h`: it's already a plain
`sync_wait()` on the fence's own fd, not some higher-level Vulkan/EGL-specific mechanism) fails open
(reports ready) rather than blocking when the driver can't resolve the fence, rather than actually
protecting anything - confirming the original revert's finding still holds, this time with the two
independently-fixed bugs from earlier today ruled out as a co-factor. Reverted again (kept as a
documented, clearly-explained no-op) rather than left in, since it only adds kernel log spam.

**The real finding**: this same kernel error fires continuously - roughly every 100ms, matching a
composition/vsync cadence - with the fence-wait line removed from this project's code entirely,
confirming it's *not specific to this encode path at all*. Something in Android's own normal
graphics stack (SurfaceFlinger/HWComposer's own internal presentation-fence handling) already hits
this same NVIDIA driver limitation continuously, independent of NVENC or even scrcpy running at all.
Checked jgustavo47 for the same signature under equivalent load: **zero occurrences**. This is a
real, systemic gap in this specific NVIDIA driver version's (595.91.07) support for importing a
"prime fence" across this project's own guest/host-shared-kernel usage pattern on this GPU
architecture (Ada) - not something reachable from userspace on the guest side at all (Vulkan, EGL,
CUDA all need the identical kernel primitive to mean anything), and not a flaw in this project's own
code, since the identical code and container are clean on different hardware. The older/slower GPU
very likely just has enough natural timing margin in its own composition pipeline that the missing
real synchronization never gets exercised badly enough to visibly tear a frame - not because
anything is actually correct there either.

**Practical conclusion**: the scanline dropout on the RTX 4060 is a known, characterized, driver-level
limitation with no fix reachable from this project's own code. Given its low severity (thin,
scattered dropout - not the earlier checkerboard/shear corruption, both of which *were* real bugs in
this project's own code and are now fixed) and that it doesn't reproduce on other supported hardware,
it's reasonable to document and accept it rather than keep chasing a fix that depends on NVIDIA's own
driver team.

## 2026-09-27 (same day, continued) — RTX 4060 retested on driver 580.105.08: a different, worse crash, confirmed as a known, still-open NVIDIA driver bug, independent of driver version

`jgustavo48` came back up on driver **580.105.08** (the same driver already confirmed clean on the
GTX 1050 Ti) after an unrelated driver-troubleshooting session outside this project - worth retesting
before assuming the RTX 4060's own open item from the previous entry (the 595.91.07-specific "prime
fence" scanline dropout) was still the right framing.

**Fresh-boot host prerequisites, again**: `jgustavo48` hit the exact same class of post-reboot gap
`reference_redroid_host_prerequisites_debian_btrfs` already documented for `jgustavo46` - `loop`/
`ext4` kernel modules not loaded, and (worse) Docker had already auto-created `/dev/binder`,
`/dev/hwbinder`, `/dev/vndbinder`, and **all 64** `/dev/loop0`-`/dev/loop63` as empty host-side
directories (Docker's own behavior when a bind-mount source doesn't exist yet at container-start
time) - so simply `modprobe`-ing the modules afterward couldn't create the real device nodes in
their place. Fixed by `rmdir`-ing every leftover directory first, then `modprobe binder_linux
devices=binder,hwbinder,vndbinder` / `modprobe loop max_loop=64` / `modprobe ext4`, `chmod 0666` on
the binder nodes. Worth promoting to persistent `/etc/modules-load.d/` + `/etc/modprobe.d/` config
on `jgustavo48` (as the reference doc already recommends) so this stops being a manual step after
every reboot - not yet done.

**With the container actually booting, real GPU acceleration confirmed working again on this
GPU/driver combination** (ANGLE reported real Vulkan 1.3 via Venus against the RTX 4060, matching
Tier 4's own original finding) - and separately, the user connected directly to the host's own
desktop session via Moonlight and confirmed normal, full 3D-accelerated desktop use with no issues
at all on 580.105.08, ruling out a host-level driver problem before even touching redroid.

**scrcpy crashed the guest outright** - not the scanline artifact this time, something worse: full
`system_server`/`surfaceflinger` death (`DeadSystemException` spamming every input event scrcpy's
control channel tried to inject). `logcat -b crash` pinned the real fault: a `SIGABRT` in
`surfaceflinger`'s own `RenderEngine` thread, `abort` <- `vn_ring_submit_locked` <-
`vn_GetPhysicalDeviceFormatProperties2` <- `vn_GetAndroidHardwareBufferPropertiesANDROID` <- Skia's
`GetAHardwareBufferProperties`/`MakeVulkanBackendTexture` <- `GaneshBackendTexture` <-
`mapExternalTextureBuffer` - **the identical stack already documented in the 2026-09-26 session**
("Same day, continued live with the user directly connected"), which had been provisionally
attributed to something specific about driver 595.91.07. It is not: same crash, same stack, now
confirmed on 580.105.08 too. That earlier attribution was wrong - this is not tied to one specific
driver build.

**Ruled out image and host-software drift as variables, cleanly**: pulled the exact
`redroid-nvenc-snapshot:latest` image already confirmed clean on the GTX 1050 Ti (same image ID,
`ed068da1e0b7`, present on both hosts) and booted a fresh container from it on `jgustavo48` with the
identical bind-mount set `jg-nvenc` used - same crash. Checksummed the host-side
`libvirglrenderer.so.1` (the component that actually implements the Venus/Vulkan translation this
crash lives inside) on both machines: **byte-identical** (`08b90e9a...`). Guest image, host Venus
library, and driver version are now all confirmed identical between a machine where this works and
one where it doesn't - the only remaining variable is the physical GPU itself.

**Root-caused one level deeper than the guest-side abort, via `dmesg`**: at the exact moment of the
crash, the host kernel logs a real NVIDIA driver-internal assertion failure, not just a Vulkan
validation error:
```
NVRM: nvAssertFailedNoLog: Assertion failed: vaHi <= pMemBlock->end @ gpu_vaspace.c:2227
NVRM: nvCheckFailedNoLog: Check failed: NV_OK == status @ virt_mem_allocator_gm107.c:2606
NVRM: dmaAllocMapping_GM107: can't update VA space for mapping @vaddr=0xdf7c800000
```
This is NVIDIA's own proprietary kernel driver failing to satisfy a GPU virtual-address-space mapping
request it made to itself - genuinely upstream of anything Venus, Mesa, or this project's own guest
image could be responsible for. The host-side `virgl_render_server` log corroborates it from the
Vulkan API's own vantage point: `vkQueueSubmit resulted in CS error` / `ring_submit_cmd:
vn_dispatch_command failed`, i.e. a real command-stream rejection, not a benign validation warning.

**This exact assertion signature is a known, currently-open NVIDIA driver bug**, not something
specific to this project's own usage pattern - confirmed via NVIDIA's own `open-gpu-kernel-modules`
GitHub repo and developer forums:
- [Issue #1364](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1364) (driver 610.57.04,
  GA102) and [#1165](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1165) (GTX 1650,
  `virt_mem_allocator_gm107.c`) - both open, no NVIDIA-provided fix, reporters explicitly ruled out
  IOMMU/PCIe topology/thermal/VRAM exhaustion as causes without finding the real one.
- [Issue #1140](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1140) (RTX 4090) and
  [#1396](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1396) describe the same
  `dmaAllocMapping_GM107` failure mode as **BAR1 virtual-address-space exhaustion**, and an NVIDIA
  employee confirmed on the
  [developer forum thread](https://forums.developer.nvidia.com/t/bug-report-wayland-only-dmaallocmapping-gm107-va-mapping-failures-does-not-reproduce-on-x11/353598)
  for this exact error signature that "issue doesn't persist once we enable resizable bar option in
  BIOS" - multiple users on RTX 3080/3090/4070 Ti/5070 Ti and even a GTX 1060 confirmed the same fix.
- **That fix does not apply here**: checked `lspci -vv` on `jgustavo48` and BAR1 is already resized
  to its maximum, `8GB` (`Capabilities: Physical Resizable BAR` shows `current size: 8GB, supported:
  ... 8GB`) - the full VRAM size, not the default 256MB the reported cases started from. The known
  public workaround for this bug class is already applied and doesn't help in this case.
- Confirmed this is affects multiple GPU generations in the wild (not Ada-specific) and multiple
  driver branches (595.71.05 through 610.57.04, now also 580.105.08 here) - it's a real, unresolved
  gap in NVIDIA's own VA-space/DMA-mapping allocator, tracked internally by NVIDIA (referenced
  internal ticket #5762513 in one issue) but with no public fix or alternate workaround documented
  anywhere found.
- Checked the open-source `nv-reg.h`/`nvrm_registry.h` registry-key headers directly for any
  undocumented tunable that could restrict GPU VA-space allocations to a smaller range (the user's
  own hypothesis: the 1050 Ti's 4GB VRAM vs. the 4060's 8GB likely changes the allocator's internal
  layout enough to dodge the bug by accident). Found one superficially-matching key,
  `RMRestrictVARange` ("Restrict the VA range to be <= VASPACE_SIZE_FERMI") - not applicable: it's a
  legacy Fermi-era compatibility knob for GPUs with mixed 49-bit/non-49-bit VA support across engine
  blocks, a fixed constant unrelated to installed VRAM size, and not confirmed settable through the
  standard `NVreg_RegistryDwords` interface on a modern driver. Not attempted.

**Decision**: try NVIDIA driver branch 590 next (the candidate already identified in the previous
entry, still untested) rather than chase either the ReBAR angle (already maxed, doesn't help) or the
`RMRestrictVARange` angle (wrong knob, real risk of destabilizing unrelated GPU engines for an
unconfirmed payoff). Given driver-branch experiments on this specific bug are expected to potentially
hang the machine outright (this bug class already causes full GPU/system lockups in the linked
reports, not just an app crash), the user is adding a 220V WiFi power switch to `jgustavo48` (matching
the existing setup on `jgustavo-server01` and `jgustavo46`) before continuing, specifically so a
hung GPU/driver state can be power-cycled remotely rather than needing physical access.

## 2026-11-09 — venus3d guest artifacts lost and rebuilt; host+nvenc+venus3d re-validated end to end on both GPUs

The `REDROID_VENUS3D_ARTIFACTS_DIR` guest-side build (`vulkan.virtio.so` ×2 ABIs,
`libminigbm_gralloc.so`/`gralloc.minigbm.so` ×2 ABIs, ANGLE, libdrm/libdmabufheap) turned out to
exist nowhere durable — not on the live fleet hosts, not as a GitHub release here, not in the 4TB
SATA backup (which only had an unrelated, unpatched AOSP snapshot). Rebuilt clean from the current,
already-patched `aosp-redroid-15` tree on `jgustavo-server01` (`m gralloc.minigbm` via Soong for the
gralloc side, a standalone meson+NDK cross-build against this tree's own patched Mesa source for
`vulkan.virtio.so`, following `build/mesa/build.sh`) — confirmed real (not stock/stub) via the known
patch-marker strings (`REDROID-DIAG`, `nvidia-drm`/`nvidia_venus`/`backend_nvidia_venus`). The
host-side daemon (`virgl_test_server` + `virgl_render_server` + `libvirglrenderer.so.1`) was never
actually lost — found intact at `/opt/redroid-forge/venus3d-daemon/` on both `jgustavo47` and
`jgustavo48`, left there from the 2026-11-01 session referenced above.

**Published as [`v1.0.0`](https://github.com/fogelmanjg/redroid-nvidia/releases/tag/v1.0.0)** so this
doesn't have to be rebuilt from scratch again: the guest artifacts tarball, the host daemon binaries,
and a license-attribution `NOTICE.md` (Mesa MIT, minigbm BSD-3-Clause, ANGLE BSD-3-Clause, AOSP
libdrm/libdmabufheap MIT/Apache-2.0 — all redistributable per `redroid-forge`'s own
`docs/REQUIREMENTS.md` §6 license policy).

With the artifacts back, re-ran the full `gpuMode: host` + `nvenc` + `venus3d` combination end to end
on both machines (redroid-forge, `android-15-official` base):

- **Confirmed `venus3d` is load-bearing for `gpuMode: host` on NVIDIA, not optional**: a `host`-mode
  instance with only `nvenc` (no `venus3d`) crash-loops `surfaceflinger` forever (`SIGABRT`, `'no
  suitable EGLConfig found, giving up'` in `SkiaGLRenderEngine`) — `gralloc.redroid.so`'s Mesa/GBM
  path has no NVIDIA entry, so RenderEngine can never initialize. This is this project's module
  design working as intended, not a new bug; it was a gap in the first re-test attempt, not in the
  code.
- **GTX 1050 Ti (`jgustavo47`)**: clean end to end — `surfaceflinger` boots, `dumpsys SurfaceFlinger`
  shows a real Vulkan device (`Vulkan device initialized: 1`), `NvencEncComponent` encodes real
  frames (confirmed live in logcat), user watched it over scrcpy and called it done, no issues.
- **RTX 4060 (`jgustavo48`)**: same clean boot and the same real Vulkan/NVENC confirmed live
  (`app_process`/scrcpy-server running on-device, fresh `NvencEncComponent` log lines seconds old).
  The known texture/tiling issue from the 2026-11-01 entry above still reproduces, but — watched live
  today rather than inferred from a game's automated screens — the user describes it as **rare and
  self-resolving within a couple of frames**, mildly noticeable only on screens with large sharp
  black/white contrast areas. Downgrading how this gets described from "known issue" (implying
  something closer to the `virgl_test_server --venus` crash documented above) to a minor, transient,
  non-blocking visual artifact — the project's own public compatibility claims (`redroid-forge`
  README) were more cautious about this than today's direct hands-on testing supports.

No root-cause work done on the tiling artifact itself this session (unlike the crash above, which
got the deep kernel-log/driver-bug treatment) — deferred. Opus (audio) encode also broke
specifically in this `nvenc`+`venus3d` combination (`c2.android.opus.encoder` doesn't register even
though the `ro.boot.use_redroid_c2=1` boot flag and `debug.stagefright.ccodec=4` are both correctly
set, and manually restarting `mediaswcodec` doesn't fix it either) — a new, real, unresolved finding,
also deferred; AAC/FLAC still work, so audio isn't silently broken, just not Opus specifically in
this combination.

## 2026-12-28 — NVIDIA GL path works end to end: black screen root-caused and fixed (sampler-shadow); Venus path deprecated

The Venus/Vulkan route above reached a rendered home screen but stalled on the RTX 4060 against
NVIDIA driver-level bugs (Tier 5 corruption, the `vn_ring_submit_locked` prime-fence crash). This
session a **different path — the Android guest's OpenGL over Mesa's `virgl` driver and the `vtest`
protocol to a host `virgl_test_server` on the real NVIDIA driver — reached clean, uncorrupted 3D on
the RTX 4060 for the first time.** That GL path is now the one this project maintains; Venus is kept
for reference but deprecated.

### Symptom

On the GL path (SurfaceFlinger's GLES RenderEngine → mesa-virgl → vtest → host virglrenderer on an
NVIDIA GPU), the screen came up **black**. Not a crash, not a boot failure: the guest composed
frames, the host GL context reported no errors, fences signalled — and every sampled/presented
surface was opaque black (`0xff000000`). This reproduced cleanly on an **RTX 4060** (Ada); the same
stack had been clean on older NVIDIA silicon, which pointed at a driver/path interaction rather than
a logic bug in the renderer.

### Root cause

Cross-process buffer sharing between the guest's producers (apps, HWUI) and the compositor goes
through **udmabuf** — CPU system memory, **LINEAR** layout (modifier 0). The host imports each
shared buffer as an **EGLImage** (`eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT)`) and hands virglrenderer
a GL texture backed by it. A faithful sampler test (sample a known pattern through both a native GL
texture and a foreign udmabuf-linear EGLImage, compare bit-for-bit) isolated it:

- **Native GL textures** (`glTexStorage`/`glTexImage`) sample **correctly**.
- The **content itself** in the udmabuf is correct (CPU reads it fine).
- A **foreign dma-buf EGLImage with LINEAR layout** samples (and renders) as **opaque black** on
  this driver. `eglCreateImage` *succeeds* — the import is accepted; it's the sampling/rendering of
  it that comes back black.

NVIDIA's GL driver on this hardware does not land a foreign linear dma-buf EGLImage as a usable
sampler source / render target. Because all cross-process sharing is linear udmabuf, *every*
composited layer hit this — hence a fully black screen rather than partial corruption.

### The fix — "sampler-shadow" (fix B)

Stop sampling the foreign EGLImage. For every buffer imported with
`(bind & (VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW)) && modifier == 0`, the host creates a
**native GL texture** (a real GEM-backed texture the driver *does* render and sample) and keeps the
guest's udmabuf mapped alongside it:

- **Producer side:** render into the native texture, then **copy back** to the udmabuf
  (`glGetTexImage`, with `DMA_BUF_IOCTL_SYNC`) so downstream consumers see the pixels.
- **Consumer side (compositor):** **upload** the udmabuf into the native texture before the draw that
  samples it, then sample the native texture — never the foreign EGLImage.

Upload runs **before** command submission (both `submit_cmd` paths); copyback **after**. Pure sampler
imports with a real tiled modifier still take the normal EGLImage path; only the linear-udmabuf case
is shadowed. Resources release cleanly on unref (the shadow entry frees its mapping + fd; the native
texture is destroyed by the renderer) — no leak, and none of the teardown crashes the EGLImage path
used to have. The shadow table is bounded (`SHADOW_MAX = 32` live entries); a swapchain that ever
kept more than that would need gralloc-identity dedup — a known future lever, not observed in use.

### Host protocol surface

Two vtest commands carry the GL path (the guest emits both on the GL socket; both are GL-path, **not**
Venus/Vulkan):

- **`VCMD_RESOURCE_IMPORT_EGLIMAGE` (46)** — import a dma-buf as a sampleable GL texture, carrying
  full pixel layout (width/height/fourcc/stride/offset/modifier) so the host can build the EGLImage
  (or, for linear, the shadow texture).
- **`VCMD_RESOURCE_ALLOC_GPU` (41)** — the guest gralloc (minigbm) allocating window buffers *native
  to the compositing GPU*, with a per-context allocation rate limit on the host side.

### Guest side (mesa-virgl)

The guest is desktop Mesa 25.0.7's `virgl` Gallium driver, cross-compiled for Android (both ABIs,
x86_64 + i686), talking vtest over a Unix socket. Its winsys was extended to import a guest dma-buf as
a host resource (`virgl_vtest_winsys_resource_create_from_handle`), passing the fd over `SCM_RIGHTS`
and emitting `VCMD_RESOURCE_IMPORT_EGLIMAGE` (46); an earlier bind fix (a composited layer arrives as
`RENDER_TARGET | SAMPLER_VIEW`, not sampler-only) was necessary but not sufficient on its own. Buffer
allocation is the guest gralloc (minigbm), which emits `VCMD_RESOURCE_ALLOC_GPU` (41) and
`VCMD_SYNC_EXPORT_SYNC_FILE` (39) — both GL-path, sent by gralloc, not Venus. See `patches/mesa-gl/`.

### Venus/Vulkan path — deprecated, kept for reference

Venus was a real result and stays clean on a GTX 1050 Ti (Pascal), but on the RTX 4060 (Ada) it hit
two NVIDIA driver-level walls that are not this project's code: the Tier 5 texture corruption (Skia's
`RenderEngine` hardcoding `VK_IMAGE_TILING_OPTIMAL`) and a `SIGABRT` in `vn_ring_submit_locked` from
an open NVIDIA kernel-driver "prime fence" bug that reproduces across driver branches. The GL path
routes around both. The Venus tiers, patches (`patches/mesa`, the Venus bits of `patches/minigbm`)
and this history are retained; Venus may be revisited if those upstream bugs are fixed, or for a
Vulkan-only need.

### Validation

On an RTX 4060 host: clean boot, launcher renders real (wallpaper, widgets, nav bar), and — for the
first time on this path/hardware — **real, uncorrupted 3D** (SuperTuxKart, native x86_64, running to
steady-state gameplay).

A late smoke-test of the diagnostics-stripped build caught a classification bug worth recording: the
vtest dispatch table is **indexed by command id**, so a removed handler leaves a `NULL` slot that the
guest hits as `COMMAND_UNEXPECTED` — which, when the guest is its gralloc allocating buffers, cascades
into a SurfaceFlinger crash-loop. `ALLOC_GPU` (41) had been mis-filed as Venus and dropped; it is
squarely GL-path (gralloc). Lesson: split the host surface by *who emits it*, not by which backend it
superficially resembles. (Verified in the guest source: mesa-virgl and gralloc emit 39/41/46 and the
standard virgl commands; 42/43/44 — timeline/semaphore — are Venus-only.)

### Cost and honest tradeoffs

The shadow is correct but not free: the copyback is a blocking GPU→CPU readback. Measured on native
x86-64 gameplay at the validated resolution, steady-state cost is on the order of **~3 ms and ~15 MB
per frame per instance** (upload + copyback), bounded to the *active* buffers — a single-digit-ms
slice of a 60 fps budget, dominated by the blocking readback. It scales per instance, so a busy host
with many instances is where it matters. The real structural cost is that a frame bounces
GPU→CPU→GPU to cross the process boundary (linear udmabuf is CPU-visible by construction). Clear
levers, roughly in order, none blocking today:

1. **Dirty-skip** — don't copy back unchanged buffers.
2. **Async PBO readback** — hide the readback latency instead of blocking.
3. **Tiled cross-process sharing** — avoid the linear round-trip entirely (needs a matching guest change).
4. **All-on-GPU to the encoder** — keep the frame on the GPU and feed NVENC directly (encode is
   already hardware/NVENC in the pipeline).

### Packaging and credit

The stack is vendored in this repo: [`docs/GL-NVIDIA.md`](docs/GL-NVIDIA.md) (architecture, root
cause, fix, wiring, limits), [`patches/mesa-gl/`](patches/mesa-gl/) (guest, Mesa 25.0.7) and
[`patches/virglrenderer-gl/`](patches/virglrenderer-gl/) (host: the clean patch vs virglrenderer
`a000871c`, the `vtest_gpu_alloc` sources, and validated prebuilt binaries). It is consumed by
redroid-forge as a first-class `gl-nvidia` mode (sibling of the venus3d module), reusing the
per-instance socket mount.

**Credit:** built with Claude (Anthropic) — direction and decisions by the maintainer, implementation
largely Claude's. The root cause, fix B (sampler-shadow) and the live RTX 4060 validation came out of
paired human + Claude debugging sessions (a guest-side and a host-side half).

## 2026-12-31 — NVENC: one session per stream; VP9 exact

**Two video streams at the same time broke both.** The daemon had one encoder for the whole host, so with two
viewers of one instance, or two instances, each P frame was coded against the previous frame of whichever stream
came last. It went unnoticed because every test until now had one viewer. redroid-hwenc had the same bug and the fix is the same: the daemon keeps one NVENC session
per (process, `stream_id`), and the component picks a random id each time it starts. The id sits in what was the
request's tail padding, so old and new components and daemons still talk to each other; an old component sends 0, which already
keeps instances apart. Sessions idle for 30 s are given back. GeForce drivers cap the sessions (12 on the RTX
4060, driver 620): past that, a new stream takes the place of one that has been quiet for 2 s, or is refused. Taking sessions from
live streams was tried first and dropped everybody to 2 fps.

Also gone: a leak of the CUDA mapping on every resolution change, and a diagnostic log line per frame.

Checked on both cards: three streams of one instance at once on the GTX 1050 Ti, and three plus one from another
instance on the RTX 4060, all correct at 57-59 fps. Fourteen on the RTX 4060: twelve run at about 27 fps, two are refused.

**VP9 was not exact.** Compared with ffmpeg's software decoder, 176 of 180 frames differed (slightly). It is a bug in
nvidia-vaapi-driver, fixed by its unmerged pull request 477; the decode daemon now brings its own build with it. H.264, HEVC and
VP9 are now identical frame by frame on both cards, through the daemon and from inside Android.
