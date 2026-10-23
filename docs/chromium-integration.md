# Chromium integration notes

The driver targets Chromium's Linux VA-API decode path without carrying a private
Chromium fork. The most relevant upstream files are:

- [`media/gpu/vaapi/vaapi_wrapper.cc`](https://chromium.googlesource.com/chromium/src/+/main/media/gpu/vaapi/vaapi_wrapper.cc)
- [`media/gpu/vaapi/vaapi_video_decoder.cc`](https://chromium.googlesource.com/chromium/src/+/main/media/gpu/vaapi/vaapi_video_decoder.cc)
- [`media/gpu/vaapi/h264_vaapi_video_decoder_delegate.cc`](https://chromium.googlesource.com/chromium/src/+/main/media/gpu/vaapi/h264_vaapi_video_decoder_delegate.cc)
- [`media/gpu/vaapi/h265_vaapi_video_decoder_delegate.cc`](https://chromium.googlesource.com/chromium/src/+/main/media/gpu/vaapi/h265_vaapi_video_decoder_delegate.cc)

The repository previously contained unversioned copies of two Chromium `.cc` files.
Those snapshots were removed because they become stale quickly and were not build inputs.
Use the upstream links and record the Chromium revision when investigating behavior.

Important compatibility points implemented by vpu-vaapi:

- surfaces can be synchronized and exported before their first decode;
- exported NV12 uses separate linear layers and stable DMA-BUF backing;
- surface generations prevent a late CAPTURE frame from overwriting a reused target;
- reservation fences cover asynchronous writes to exported DMA-BUFs;
- H.264/HEVC parameter buffers and slices are converted to complete Annex-B access units;
- the stateful decoder is drained or given access-unit boundaries so the final picture is
  not replaced by stale surface contents during Chromium reset/flush.

## Operational requirement: the system DMA-heap must be writable

Chromium allocates its VA surface backings from the system DMA-heap. On a default
kernel `/dev/dma_heap/system` is `crw------- root root`, so every
`vaCreateSurfaces` falls back to a memfd backing, which EGL cannot import:

```
[surf] dma_heap unavailable (Permission denied); using memfd backing (not GPU-importable)
```

The symptom is misleading: the decoder runs fine (`vainfo` lists
`VAProfileHEVCMain : VAEntrypointVLD`, Chrome even creates the VA configs), but
Chrome shows a **black video** with only `eglCreateImage failed 0x00003003` in
its log, and mpv's `vo=gpu` fails its interop and silently drops to software
decoding. Nothing in that points at a permission problem.

`src/platform/qcom/config/99-qcom-iris-dmaheap.rules` fixes it:

```
SUBSYSTEM=="dma_heap", KERNEL=="system", MODE="0666"
```

`install-system.sh` installs it, and nabu-main's Debian image now ships it too
(nabu-main `cf42a2d`). Check with `ls -l /dev/dma_heap/system` (expect
`crw-rw-rw-`); if `mpv --vo=gpu --hwdec=vaapi -v` logs "Loading failed", you are
still on memfd.

Note that `vainfo` succeeding does **not** prove the presentation path works: it
creates and destroys surfaces but never imports one into EGL.

On this device (Adreno 640 + Wayland) the only zero-copy presenter that works is
mpv's `--vo=dmabuf-wayland`, which uses the Wayland dmabuf protocol and bypasses
EGL entirely. Chrome has no equivalent, so it always needs the EGLImage path -
which makes the udev rule a hard requirement for Chrome hardware decoding.
