# virglrenderer (host **GL / vtest daemon**) — dma-buf import + fix B

Host side of the working NVIDIA GL path. The daemon (`virgl_test_server` +
`libvirglrenderer.so`) renders the guest's GL with the NVIDIA proprietary stack and talks the
**vtest** protocol to the guest Mesa virgl driver ([`../mesa-gl/`](../mesa-gl/)).

**✅ Validated live on an RTX 4060 (2026-12-28):** boots `boot_completed=1`, SurfaceFlinger running,
`0` `COMMAND_UNEXPECTED`, `vtest_gpu_alloc` allocating on the 4060, launcher renders real (wallpaper
+ Google widget + nav bar, no corruption) — plus the earlier full-session 3D validation
(SuperTuxKart native, clean). Full rationale in [`../../docs/GL-NVIDIA.md`](../../docs/GL-NVIDIA.md).

Two additions on top of upstream virglrenderer (base in [`BASE`](BASE) = `a000871c`,
`virglrenderer-1.3.0-84`, SONAME `libvirglrenderer.so.1.11.0`):

1. **dma-buf import** — import a guest dma-buf fd (`SCM_RIGHTS`) as a host resource
   (`VCMD_RESOURCE_IMPORT_EGLIMAGE` = 46, carrying full pixel layout), plus the GPU-buffer alloc
   path the guest gralloc uses (`VCMD_RESOURCE_ALLOC_GPU` = 41, in `vtest_gpu_alloc.c`).
2. **fix B — GEM-shadow (sampler-shadow)** — make NVIDIA both render into *and* sample those
   buffers despite the symmetric foreign-LINEAR layout limitation. Full design and recipe in
   [`../../docs/GL-NVIDIA.md`](../../docs/GL-NVIDIA.md).

## Contents

| Path | What |
|------|------|
| `fixB-gl-import.patch` | `git diff` vs `a000871c` — 9 files, GL-only (no diagnostic scaffolding, no Venus) |
| `files/vtest/vtest_gpu_alloc.{c,h}` | project source the patched `meson.build` references but does not create (not upstream) |
| `bin/virgl_test_server` | prebuilt, **validated** server — sha256 `859558f8…` |
| `bin/libvirglrenderer.so.1.11.0` | prebuilt, **validated** lib — sha256 `a71310c7…` |

## Build

```
git clone https://gitlab.freedesktop.org/virgl/virglrenderer.git && cd virglrenderer
git checkout a000871c
git apply /path/to/fixB-gl-import.patch          # touches 9 existing files
cp /path/to/files/vtest/vtest_gpu_alloc.{c,h} vtest/   # the 2 new sources
meson setup build -Dvenus=true -Dtests=false ... && ninja -C build
```

Or just use the prebuilt `bin/` artifacts (checksums above). Run the daemon with `--multi-clients`
(a fork per guest GL connection), listening on the per-instance socket the forge binds.

## ⚠️ vtest command classification (gotcha for future Venus-stripping)

The vtest dispatch table is indexed by command id; the NVIDIA path added commands 39–46 that are
**shared transport**, not all Venus. Verified in the guest source which component sends what:

- **GL path needs these — never remove:** `39 SYNC_EXPORT_SYNC_FILE` and `41 RESOURCE_ALLOC_GPU`
  (both sent by the guest gralloc, `minigbm/nvidia_venus.c`), `46 RESOURCE_IMPORT_EGLIMAGE` + the
  standard virgl commands (sent by Mesa's virgl winsys).
- **Venus/Vulkan-only — safe to leave out:** `42 TIMELINE_GET`, `43 SUBMIT_CMD2_TIMELINE`,
  `44 SEMAPHORE_IMPORT_SYNC_FD` (0 references in Mesa virgl and in gralloc).

Removing `41` once left a NULL dispatch slot and crash-looped SurfaceFlinger (the guest *does* send
it). The dispatch itself is NULL-safe (`if (dispatch == NULL) return COMMAND_UNEXPECTED`), so the
crash was SF reacting to the rejected alloc, not the daemon. This patch keeps `39/41/46`; the two
`[SHADOW]` `fprintf` that remain fire only on real error paths (shadow table full / `dup`+`mmap`
failure), not as diagnostics.

The shadow table is bounded at `SHADOW_MAX = 32` live entries and frees itself as the guest unrefs
resources (`shadow_unregister`), so it leaks nothing — see the `SHADOW_MAX` caveat in
[`../../docs/GL-NVIDIA.md`](../../docs/GL-NVIDIA.md) for the one future scenario (a swapchain with
>32 live shadow buffers) where gralloc-identity dedup would be the fix.

## Credit

Built with Claude (Anthropic) — direction and decisions by the maintainer
([`fogelmanjg`](https://github.com/fogelmanjg)), implementation largely Claude's. The root cause,
fix B (sampler-shadow) and the live RTX 4060 validation came out of paired human + Claude debugging
sessions (a guest-side and a host-side half); an earlier GEM-shadow-for-render-target design was
fix B's precursor.
