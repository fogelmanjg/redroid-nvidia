# Hardware video decode on NVIDIA: imported, not re-built

Short version: **redroid-nvidia does not build hardware video decode.** It imports it from
[redroid-hwenc](https://github.com/fogelmanjg/redroid-hwenc) at release time and ships it as
`nvdec`. This page says why, and how.

## Why it is not here

Hardware **decode** is a single, vendor-neutral Codec2 **VA-API** component. The same artifact
decodes on AMD (radeonsi), Intel (iHD) and NVIDIA — on NVIDIA through `nvidia-vaapi-driver`, which
routes VA-API decode (`VAEntrypointVLD`) to **NVDEC**. There is nothing NVIDIA-specific to build:
the component is the same one redroid-hwenc already builds and ships. Re-building or forking it
here would create a second copy of one thing and a sync debt between the two.

So the seam between the two projects is **VA-API media vs NVIDIA-native**, not "AMD/Intel vs
NVIDIA":

- **redroid-hwenc** owns the Codec2 VA-API media component — encode (AMD/Intel) **and** decode
  (all vendors). It is the single source of truth for decode.
- **redroid-nvidia** owns the NVIDIA-native pieces that have no VA-API equivalent: **NVENC**
  encode and **GL/venus3d** 3D.

Decode sits in the first bucket, so it lives in redroid-hwenc. (Full model: redroid-forge
`docs/HW-MEDIA-TOPOLOGY.md`.)

## Why it is still shipped here

"It lives in the other repo" used to mean an NVIDIA user who took redroid-nvidia got NVENC and 3D
but **no decode** — they had to discover redroid-hwenc and build it too. That is the hole this
import closes: a redroid-nvidia release now carries the decode artifact, imported from
redroid-hwenc, labelled `nvdec`, so the NVIDIA bundle is complete in one place.

The forge reinforces the labelling: on an NVIDIA host it shows the single decode module as
**`nvdec`** (and as `hwdec` on AMD/Intel) — the intuitive counterpart of `nvenc`.

## How to run the import

`scripts/import-decode.sh` performs the import. It takes the artifact from whichever source
resolves first:

1. **A local redroid-hwenc artifact tree** (the working path today) — an AOSP build output, the
   same tree you would otherwise point `REDROID_CODEC2_ARTIFACTS_DIR` at:

   ```sh
   REDROID_HWENC_SRC_DIR=/path/to/redroid-hwenc-artifacts ./scripts/import-decode.sh
   ```

2. **A redroid-hwenc GitHub release** (the steady-state path, once redroid-hwenc publishes
   release assets) — needs the `gh` CLI:

   ```sh
   REDROID_HWENC_RELEASE_TAG=v1.0.0 ./scripts/import-decode.sh
   ```

Either way it stages the tree under `./artifacts/nvdec` (override with a positional argument) and
prints the `REDROID_CODEC2_ARTIFACTS_DIR` value to hand the forge. The bytes are copied straight
from redroid-hwenc — this is an import, not a fork and not a second build.

## Keeping it current

When redroid-hwenc ships a new decode build, re-run the import against that release tag (or the
refreshed local tree). Nothing in this repo needs to change for a decode-only update — that is the
point of importing rather than vendoring the source.
