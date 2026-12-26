# MutScrShare

Low-latency LAN screen sharing for Windows: **DXGI Desktop Duplication** capture →
**FFmpeg** hardware encoding → custom **UDP multicast + Reed-Solomon FEC**
transport → decode → **Qt** viewer.

**中文文档: [README.zh-CN.md](README.zh-CN.md)**

Docs: [GPU zero-copy design & porting guide](docs/GPU-ZEROCOPY.md) ·
[TODO / roadmap](docs/TODO.md)

**Android receiver**: [android/README.md](android/README.md) (Material UI,
multicast + Reed-Solomon FEC + MediaCodec hardware decoding for H.264 / HEVC / AV1).

## Features

- **Capture** — DXGI Desktop Duplication, per-monitor selection, hardware cursor
  composited into the frame.
- **Encoders** — hardware first: AMD AMF (H.264/HEVC), NVIDIA NVENC, Intel QSV,
  MediaFoundation; software: libx264 and SVT-AV1 (real-time + screen-content
  mode). H.264 / HEVC / AV1 are signalled per packet and the viewer picks the
  matching decoder (D3D11VA hardware decode when available).
- **GPU zero-copy** — for the AMF encoder the desktop texture is converted to
  NV12 by a D3D11 video processor and encoded straight off the GPU; every other
  encoder choice runs the classic CPU path, and a failed GPU setup falls back to
  it automatically.
- **Transport** — UDP multicast with Reed-Solomon FEC (`k=16 r=4` by default),
  datagram pacing against burst loss, and a unicast control channel so clients
  can request an on-demand keyframe after loss.
- **Viewer** — keeps the aspect ratio and never upscales beyond 1:1, right-click
  menu (always-on-top / fullscreen), double-click fullscreen, latency indicator.
  The window is excluded from screen capture (`WDA_EXCLUDEFROMCAPTURE`), so
  sharing and viewing on the same machine no longer mirror the viewer.
- **Networking** — separate NIC selection for the sharing side and the viewing
  side, useful on machines with several adapters (Wi-Fi + virtual switches).

## Requirements

- Windows 10 version 2004 or newer (API used to exclude the viewer from capture).
- Visual Studio 2022 (MSVC, x64) and CMake ≥ 3.21.
- vcpkg with `VCPKG_ROOT` pointing at the checkout, providing Qt 6 (Widgets,
  Network) and FFmpeg:

```powershell
vcpkg install "ffmpeg[nvcodec,amf,qsv,svt-av1,dav1d,x264]:x64-windows" --recurse
vcpkg install qtbase:x64-windows
```

Dropping the FFmpeg features removes the corresponding encoders/decoders from the
build (no AMF without `amf`, no AV1 without `svt-av1`, no software H.264 without
`x264`). Note that `x264` switches the FFmpeg build to GPL.

## Build

```powershell
cmake --preset vs2022-x64              # configure (needs VCPKG_ROOT)
cmake --build --preset release         # Release            -> build/Release/
cmake --build --preset relwithdebinfo  # optimized + .pdb
cmake --build --preset debug
```

The build deploys the runtime DLLs next to the executables, so
`build\Release\MutScrShare.exe` runs as-is (copy that folder to distribute it).

The binary version follows the branch/tag automatically: `baseline_X.Y.Z_dev`
and tags `baseline_X.Y.Z` produce version `X.Y.Z` (override with
`-DMUTSCR_VERSION=X.Y.Z` if needed). Build the clean release archive with:

```powershell
python scripts/package_release.py
# dist/MutScrShare-<version>-win64.zip
```

GitHub Actions (`.github/workflows/ci.yml`) builds Release, runs deterministic
tests and uploads the release zip.

## Usage

1. Start `MutScrShare.exe`.
2. **Sharing side** — pick the monitor, encoder (default *Auto* = hardware
   first), frame rate, bitrate, the outgoing NIC, and whether to include the
   mouse cursor; press **开始分享 / Start sharing**.
3. **Viewing side** — on another machine (or the same one), select the same
   multicast group/port and the incoming NIC, then press **开始观看 / Start
   watching**.

Defaults: group `239.255.23.11`, port `6007` (control channel `6008`), 30 fps,
4 Mbps, keyframe every 5 s, resolution 1920×1080. The sharing resolution can be
set to **Original (native screen resolution)**, 4K, 2K, 1080p or 720p; raise the
bitrate accordingly for higher resolutions.

Viewer window: right-click for **always-on-top / fullscreen**, double-click
toggles fullscreen.

For a quick single-machine check, start the app with `MSS_AUTOSTART=1` to begin
sharing and viewing immediately.

## Tests

Stand-alone executables (no CTest), built next to the app:

| Executable | What it covers |
|---|---|
| `fec_selftest` | Reed-Solomon encoder/decoder |
| `regression_tests` | deterministic protocol/FEC/out-of-order/restart/parser/client lifecycle regressions |
| `pipeline_selftest` | real capture → encode → multicast loopback → decode |
| `reassembly_test [w] [h] [lossPct]` | deterministic FEC/reassembly/decode (defaults 1280×720, 30 % loss) |
| `headless_autotest [seconds]` | full server + client loopback, the main regression check |
| `capture_timing`, `cursor_test` | capture layer |
| `gpu_probe` | D3D11/AMF zero-copy capability probe (configure with `-DBUILD_GPU_PROBE=ON`) |

Useful environment variables:

- `AUTOTEST_ENC=x264|amf|svtav1`, `AUTOTEST_IFACE=<index>`, `AUTOTEST_FPS/BR/PACING/FECR`
- `AUTOTEST_NOGPU=1`, `AUTOTEST_NOCURSOR=1`, `AUTOTEST_NODECODE=1`, `AUTOTEST_NOCLIENT=1`
- `MSS_FPS_LOG=<path>` — per-frame diagnostics (`capdur`, `encdur`, `dec`, `enc`,
  `empty`, `mcif`, `gpu`, `ontop`, `fullscreen`, `wda`, …)

A healthy `headless_autotest` run reports `delivered == decoded` with `drops=0`
and roughly 13–30 ms end-to-end latency at 1080p.

## Architecture

```
src/capture   DXGI duplication, cursor compositing (CPU path + GPU patch)
src/codec     FFmpeg encoder/decoder; zero-copy GPU path (VideoEncoderGpu.cpp)
src/net       multicast sender/receiver + unicast control channel
src/fec       Reed-Solomon over the packet stream
src/protocol  36-byte header, 1164-byte symbols, 1200-byte datagrams
src/core      ScreenServer / ScreenClient worker threads
src/ui        MainWindow + standalone viewer window
```

## License

GNU General Public License v3.0 or later (SPDX: `GPL-3.0-or-later`) — see
[LICENSE](LICENSE). Copyright (C) 2026 SENK001.

The GPL comes from the dependency stack: the FFmpeg build used here includes
x264 (`GPL-2.0-or-later`), which makes FFmpeg GPL as well, and Qt 6 is
`LGPL-3.0` (LGPLv3 may be conveyed under GPLv3). Distributing binaries therefore
also means complying with the GPL for FFmpeg/x264, i.e. offering their sources.

| Component | License |
|---|---|
| FFmpeg (built with `--enable-gpl` via x264) | GPL-2.0-or-later |
| x264 | GPL-2.0-or-later |
| Qt 6 (Widgets, Network) | LGPL-3.0, dynamically linked |
| SVT-AV1, dav1d, Intel VPL, zlib/zstd/bz2/brotli | permissive (BSD/MIT/zlib) |

If you need a permissive license, drop `x264` from the FFmpeg features (the port
then builds without the GPL flag) and relink against a Qt build you are happy
with; MIT/Apache-2.0 only becomes an option then.

## Notes and limitations

- Windows-only by design (DXGI, D3D11, `SetWindowDisplayAffinity`).
- Multicast must leave through a NIC that reaches the viewers — pick the
  interface explicitly when the machine has virtual adapters.
- SVT-AV1 is a software encoder: expect ~26 fps at 1080p30 on a laptop APU;
  hardware H.264/HEVC is much cheaper.
- `MSS_FPS_LOG` is off unless the environment variable points at a file.
