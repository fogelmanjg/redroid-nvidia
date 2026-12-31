# Hardware video decode on NVIDIA: the host-side VA-API daemon

Short version: on NVIDIA, hardware video **decode** (the forge's `nvdec` module) runs as a
**glibc host-side daemon**, exactly like NVENC (`nvenc_scm_daemon`) and the GL/vtest server do.
The forge connects to the socket it serves and uses it; it never runs this daemon itself.

## Why it must run on the host (not in the forge container)

The VA-API decode daemon is the Codec2 VA-API daemon built by
[redroid-hwenc](https://github.com/fogelmanjg/redroid-hwenc) (`tier5-vaapi-daemon`). On AMD/Intel
the forge runs it inside its own container, because that image ships Mesa's VA-API drivers and they
run on the DRM render node alone.

NVIDIA is different. Its VA-API decode goes through `nvidia-vaapi-driver` (`nvidia_drv_video.so`),
which pulls in the NVIDIA userspace — `libcuda`, `libnvcuvid` — and NVDEC. That whole stack is
**glibc**, and the forge's container image is **Alpine/musl**: glibc `.so`s and binaries do not run
there (`va_openDriver()` returns -1, the daemon exits "nothing to do", the container crash-loops).
The NVIDIA Container Toolkit injects the host's driver libs, but they are still glibc and still will
not load on musl.

So the daemon runs on the host, where glibc + `nvidia-vaapi-driver` already live — the same place
NVENC and the GL server already run. This is the `VA-API media vs NVIDIA-native` seam from
redroid-forge `docs/HW-MEDIA-TOPOLOGY.md`: the component comes from redroid-hwenc (single source),
NVIDIA just needs it hosted where its glibc stack is.

## Prerequisites (host)

- An NVIDIA GPU with the proprietary driver.
- Build tools and dev headers: `gcc make pkg-config libva-dev libavcodec-dev libavutil-dev`
  plus Mesa GBM/EGL and libdrm dev (already present on a desktop GPU host), and for the driver below
  `git meson ninja-build libffmpeg-nvenc-dev libgstreamer-plugins-bad1.0-dev`. `install.sh` installs
  them where there is `apt`.

## Install

```sh
sudo ./host/vaapi-daemon/install.sh
```

It builds the daemon from redroid-hwenc (`make HWDEC=1`), installs it to
`/opt/redroid-nvidia/vaapi-daemon/daemon`, installs and enables `vaapi-daemon.service`, and starts
it. The service runs the daemon with `LIBVA_DRIVER_NAME=nvidia`, serving
`/dev/vaapi-helper/socket` (the forge's default `REDROID_FORGE_VAAPI_DIR`). The socket is created
world-connectable so the forge container can reach it through its `/dev/vaapi-helper` bind.

### The NVDEC driver, with a VP9 fix

`nvidia-vaapi-driver` up to 0.0.18 forgets part of VP9's loop-filter state between frames, so most VP9
frames came out slightly different from what the file says. The fix is
[its pull request 477](https://github.com/elFarto/nvidia-vaapi-driver/pull/477), not merged yet.
`install.sh` builds 0.0.18 with that patch (`build-driver.sh`) into `/opt/redroid-nvidia/vaapi-daemon/dri`,
which only this daemon uses; the system's driver is left alone. If it can't be built, the daemon uses the
`nvidia-vaapi-driver` package, if installed: everything works, with those differences in VP9.

## Verify

```sh
systemctl is-active vaapi-daemon.service
journalctl -u vaapi-daemon.service | grep -E 'hwdec:|Listening'
```

A healthy start logs (seen on an RTX 4060):

```
hwdec: VA-API NVDEC driver [direct backend]; decodes in hardware: h264 hevc(+10b) vp9(+10b) vp8 mpeg2 vc1 av1(+10b)
Listening on /dev/vaapi-helper/socket ...
```

Then enable `nvdec` on an instance in the forge. The forge will adopt this daemon (log:
`a VA-API daemon ... already serves /dev/vaapi-helper/socket: using it`) and the instance's
`/vendor/etc/media_codecs.xml` will list `c2.hardware.decoder.{h264,hevc,vp9}`. If the daemon is
**not** running, the forge fails `nvdec` with a clear message pointing back here instead of trying
(and failing) to run the daemon in its Alpine container.

## Keeping it current

The daemon source is redroid-hwenc's `tier5-vaapi-daemon` — the single source of the Codec2 VA-API
component (see redroid-hwenc's README and redroid-forge `docs/HW-MEDIA-TOPOLOGY.md`). When it
updates, re-run `install.sh` to rebuild and restart. Nothing NVIDIA-specific is forked here; this is
only the host packaging of the shared component.

## What was tested

On 31/12/2026, on a GTX 1050 Ti and an RTX 4060 (Debian 13, Android 15): H.264, HEVC and VP9 files up to 720p play
with a correct picture through this daemon. An earlier version of this page advised leaving `nvdec` off on the
RTX 4060; that no longer applies.

Compared frame by frame with a software decoder, H.264, HEVC and VP9 at 360p and 720p are identical on both cards,
through the daemon and from an app inside Android.

By default, apps that use Android's basic player still pick the software decoder
([redroid-forge #132](https://github.com/fogelmanjg/redroid-forge/issues/132)); those tests changed the codec list by
hand to use the hardware one. Videos larger than the instance's decode limit also go to software.
