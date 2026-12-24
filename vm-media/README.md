# Aurora VM Media (Zero-Copy VA-API Bridge for Apple Silicon VMs)

Hardware-accelerated video **decoding and encoding** inside Proxmox ARM64 VMs on Apple Silicon (tested on **Mac mini M4**, Aurora kernel `7.3.0-10-aurora`, stock QEMU `11.1.3`) — with **no QEMU patches, no host kernel patches, and no guest kernel driver**.

## How it works

```
[Guest VM: FFmpeg / VA-API client]
   └─ aurora_virt_drv_video.so (userspace libva driver)
        ├─ control RPC (1:1 host VA IDs) ──► virtio-vsock (port 5100)
        └─ slice & NV12/P010 surfaces ─────► ivshmem-plain BAR2 (resource2_wc, 512 MiB memfd)
                                                   │
[Host: aurora_media_host] ◄────────────────────────┘
   ├─ slices QEMU's memfd via /dev/udmabuf (16 KiB-aligned slots)
   └─ aurora-silicon/libva-v4l2_request (DRM_PRIME_2 import)
        ├─ /dev/video12  apple-avd  (AV1, VP9 8/10-bit, HEVC 8/10-bit, H.264 decode)
        └─ /dev/video18  apple-ave  (HEVC 8/10-bit, H.264 encode)
```

Because Apple Silicon uses unified memory and all three media blocks (`avd`, `ave`, `scaler`) sit behind Apple DART IOMMUs, `/dev/udmabuf` lets the host slice QEMU's `ivshmem-plain` `memfd` into DMA-BUFs that `apple-avd` writes decoded frames into directly (`decoding into client-exported dma-bufs`).

## Supported codecs (exposed via `vainfo`)

| Codec | Decode (`apple-avd`) | Encode (`apple-ave`) | Notes |
|---|---|---|---|
| **AV1** (Profile 0, 8-bit) | Yes (0-copy) | No | M4 has no HW AV1 encoder |
| **VP9** (Profile 0 / 2, 8 & 10-bit) | Yes (0-copy) | No | M4 has no HW VP9 encoder |
| **HEVC** (Main / Main10, 8 & 10-bit) | Yes (0-copy) | Yes | Max encoder height < 3024 px (`4032x3024` rejected by VA-API) |
| **H.264** (CBP / Main / High) | Yes (0-copy) | Yes | — |
| **HEIC / AVIF photos** (12 MP `4032x3024`) | Yes (via `ffmpeg -hwaccel vaapi`) | No | `libheif` CLI tools remain CPU-only |

Not exposed via `libva-v4l2-request`: Apple HW JPEG (`/dev/video13–16`) and HW ProRes (`/dev/video10–11`).

## Files

- `proto.h` — binary RPC protocol over `AF_VSOCK` + shared `ivshmem` arena layout (32 MiB slice arena + 16 KiB-aligned surface slots).
- `aurora_media_host.c` — host daemon (`memfd` discovery, `udmabuf` slicing, `DMA_BUF_IOCTL_SYNC` coherency, `libva-v4l2-request` backend).
- `aurora_virt_drv_video.c` — guest userspace VA-API driver (`__vaDriverInit_1_22`, `resource2_wc` BAR2 mapping, 1:1 host `VASurfaceID`/`VABufferID` pass-through, `vaDeriveImage`/`vaMapBuffer` direct BAR pointer, `vaPutImage`/`vaGetImage`, `VAEncCodedBufferType` readback).
- `Makefile` — builds `aurora_media_host` and `aurora_virt_drv_video.so`.

## Measured results (Mac mini M4, Debian trixie VM, 10 cores, 8 GiB RAM)

### Decode (1080p30 & 4K30 = 150 frames / 5s, 12 MP photos)

| Workload | VM 0-copy (`vaapi` surface) | VM 0-copy (guest reads BAR) | VM CPU (10 cores) | Raw NV12 SHA-256 vs CPU |
|---|---|---|---|---|
| AV1 1080p (8-bit) | 0.100s (0.002s CPU, 49.9x) | 0.245s (0.017s CPU, 20.4x) | 0.249s (0.578s CPU, 20.1x) | Bit-exact |
| VP9 1080p (8-bit) | 0.156s (0.016s CPU, 32.1x) | 0.186s (0.040s CPU, 27.0x) | 0.230s (0.590s CPU, 21.8x) | Bit-exact |
| VP9 1080p (10-bit P010) | 0.169s (0.016s CPU, 29.5x) | — | — | Verified |
| HEVC 1080p (8-bit) | 0.083s (0.009s CPU, 60.3x) | 0.124s (0.048s CPU, 40.5x) | 0.112s (0.658s CPU, 44.5x) | Bit-exact |
| HEVC 1080p (10-bit P010) | 0.093s (0.028s CPU, 53.9x) | — | — | Verified |
| H.264 1080p (8-bit) | 0.061s (0.014s CPU, 82.4x) | 0.111s (0.034s CPU, 45.0x) | 0.069s (0.356s CPU, 72.5x) | Bit-exact |
| AV1 4K (8-bit) | 0.295s (0.008s CPU, 16.9x) | 0.955s (0.227s CPU, 5.24x) | 0.777s (2.037s CPU, 6.43x) | — |
| VP9 4K (8-bit) | 0.587s (0.025s CPU, 8.52x) | 0.613s (0.208s CPU, 8.16x) | 0.545s (2.218s CPU, 9.18x) | — |
| HEVC 4K (8-bit) | 0.206s (0.021s CPU, 24.3x) | 0.535s (0.172s CPU, 9.34x) | 0.352s (2.388s CPU, 14.2x) | — |
| HEIC 12 MP (4032x3024) | 0.011s (0.004s CPU) | 0.081s (0.005s CPU) | 0.528s (0.526s CPU) | Bit-exact |
| AVIF 12 MP (4032x3024) | 0.005s (0.001s CPU) | 0.023s (0.000s CPU) | 0.048s (0.112s CPU) | Bit-exact |

### Encode (150 frames / 5s)

| Workload | VM HW (`apple-ave`) | VM CPU (10 cores) | Round-trip HW decode |
|---|---|---|---|
| H.264 1080p (8-bit, 8M) | 137 fps (0.069s CPU, 4.55x) | `libx264` fast: 0.795s (4.25s CPU) | 82.4x (0.001s CPU) |
| HEVC 1080p (8-bit, 8M) | 142 fps (0.118s CPU, 4.73x) | `libx265` fast: 2.024s (12.08s CPU) | 79.4x (0.022s CPU) |
| HEVC 1080p (10-bit P010, 8M) | 102 fps (0.483s CPU, 3.39x) | — | 70.9x (0.021s CPU) |
| HEVC 4K (8-bit, 16M, live lavfi) | 44 fps (0.908s CPU, 1.47x) | — | 24.5x (0.016s CPU) |
| H.264 4K (8-bit, 16M, live lavfi) | 45 fps (0.948s CPU, 1.50x) | — | 22.7x (0.014s CPU) |

## Verified end-to-end in Immich (`jellyfin-ffmpeg 8.1.3`, Docker inside VM 920)

Full 3-engine zero-copy pipeline confirmed inside `immich_server`:
`apple-avd (/dev/video12)` → `apple-scaler (/dev/video17)` → `apple-ave (/dev/video18, dmabuf zero-copy)`

- **AV1 1080p → H.264 720p:** passed on first attempt, full HW decode + scale + encode (< 1s, 90 frames, 1.8 MB).
- **HEVC 1080p → H.264 720p:** passed on first attempt, full HW decode + scale + encode (< 1s, 90 frames, 1.3 MB).
- **H.264 1080p → H.264 720p:** passed on first attempt, full HW decode + scale + encode (< 1s, 90 frames, 1.5 MB).
- **VP9 1080p → H.264 720p:** hit one `vaEndPicture -> 0x1` on HW VP9 decode during the first attempt, then retried and completed via HW `scale_vaapi` + HW `h264_vaapi` zero-copy encode (< 1s, 90 frames, 1.7 MB).

### Notes specific to Immich / `jellyfin-ffmpeg 8.1.3`

- `jellyfin-ffmpeg`'s bundled `libva` (`1.24`) ignores `LIBVA_DRIVER_NAME` and searches for `virtio_gpu_drv_video.so`, so mount `aurora_virt_drv_video.so` at `/usr/local/lib/dri/virtio_gpu_drv_video.so:ro` (it exports `__vaDriverInit_1_22`, `_1_23`, and `_1_24`).
- Apply `libva-v4l2-request-vpp-enotty.patch` before building `libva-v4l2_request`: on kernel `7.3.0-10-aurora`, `/dev/video17` (`apple-scaler`) returns `ENOTTY` for `VIDIOC_S_CTRL(ROTATE/HFLIP/VFLIP)` and `VIDIOC_S_SELECTION(CROP/COMPOSE)` even on identity full-frame scales.
- In Docker, `immich-server` needs `cap_add: [SYS_RAWIO, SYS_ADMIN]`, `security_opt: [seccomp:unconfined, apparmor:unconfined]`, `/dev/dri/renderD128`, `/dev/vsock`, and `/sys/devices` + `/sys/bus/pci/devices:ro` so it can `open()`/`mmap()` `resource2_wc`.
- **Single-client / hardening note:** still a prototype daemon (no multi-VM isolation, no auto-start hook yet).

## Build & run (prototype)

Dependencies on Debian trixie (`libva 2.22`): `build-essential meson ninja-build pkg-config libva-dev libdrm-dev linux-libc-dev`.

```sh
# Build bridge
make

# Build Aurora's libva-v4l2_request against trixie's libva 2.22 (host backend)
git clone --depth 1 https://github.com/aurora-silicon/libva-v4l2_request.git
meson setup build-v4l2r libva-v4l2_request --buildtype=release
ninja -C build-v4l2r src/v4l2_request_drv_video.so
```

Attach `ivshmem-plain` and `vhost-vsock-pci` to the Proxmox VM (pick a unique `guest-cid` per VM):

```sh
qm set <VMID> -args '-object memory-backend-memfd,id=aurora_mem,size=512M,share=on,seal=on -device ivshmem-plain,id=aurora_media,memdev=aurora_mem -device vhost-vsock-pci,id=aurora_vsock,guest-cid=<VMID>'
```

Start the host daemon (matching the `ivshmem` `memfd` size so it never picks the VM's main RAM `memfd`):

```sh
modprobe vhost_vsock
LIBVA_DRIVERS_PATH=/path/to/drv22 LIBVA_DRIVER_NAME=v4l2_request \
  ./aurora_media_host --qemu-pid "$(cat /var/run/qemu-server/<VMID>.pid)" \
  --memfd-name memory-backend-memfd --memfd-mb 512
```

Inside the guest VM, copy `aurora_virt_drv_video.so` to `/usr/lib/aarch64-linux-gnu/dri/`, load `vmw_vsock_virtio_transport`, and run with `LIBVA_DRIVER_NAME=aurora_virt`:

```sh
LIBVA_DRIVER_NAME=aurora_virt vainfo --display drm --device /dev/dri/renderD128
LIBVA_DRIVER_NAME=aurora_virt ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i input.mkv -f null -
```

## Prototype caveats (before daily/production use)

- **Single-client prototype:** one daemon instance serves one VM at a time (multi-VM needs per-VM CID filtering + Proxmox hookscript startup/teardown).
- **Permissions:** `resource2_wc` is root-only by default (needs a udev rule for non-root users).
- **Security:** `aurora_media_host` trusts guest RPC fields more than a hardened multi-tenant daemon should; add strict bounds checking and per-client isolation before exposing to untrusted VMs.
- **ARM64 BAR mapping:** `aurora_virt_drv_video.c` maps `resource2_wc` (not `resource2`, which is `Device-nGnRE` and triggers `SIGBUS` on unaligned `memcpy`). Uncached BAR reads add overhead when the guest CPU reads 4K frames directly from the BAR (`guest reads BAR`).
- **Encode input layout:** FFmpeg allocates its `hwupload` input surface before `vaCreateConfig(EncSlice)`, so the very first input surface may get a decode-sized `uv_offset` (`pitch * ALIGN(h, 16)` rather than `pitch * h`), causing `libva-v4l2-request` to use its internal staging path for that surface rather than direct `apple-ave` DMABUF input.
- **Encoded output path:** `VAEncCodedBufferType` currently copies the compressed bitstream back over `vsock` instead of placing it in the `ivshmem` arena (compressed frames are small, so overhead is minor).
- **Host/guest ABI:** `aurora_virt_drv_video.so` exports `__vaDriverInit_1_22` (Debian trixie `libva 2.22`). Building for Debian forky (`libva 2.24`) only requires matching the init symbol and `libva-dev` version.
