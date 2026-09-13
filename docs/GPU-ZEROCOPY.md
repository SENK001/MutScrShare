# GPU 零拷贝（D3D11 VideoProcessor → 硬件编码器）

本文说明当前零拷贝路径的实现、设计时踩到的平台约束，以及**如何在支持的设备上验证与扩展**。

## 现状

只有 **AMD AMF**（`hevc_amf` / `h264_amf`）走 GPU 零拷贝，其余编码器（SVT-AV1、libx264，
以及暂未验证的 MediaFoundation/QSV/NVENC）走原有 CPU 路径。是否启用由
`ServerSettings::gpuZeroCopy`（默认开）和所选编码器共同决定：只有 `Auto` / `Amf`
才会尝试 GPU 路径，失败自动回退。

本机（AMD Radeon 核显）实测：

| 指标 | CPU 路径 | GPU 零拷贝 |
|---|---|---|
| `capdur`（每帧采集耗时）| 3.39 ms | **0.39 ms** |
| `encdur`（每帧编码耗时）| 7.39 ms | **0.12 ms** |
| 端到端延迟 | 26–28 ms | **13–21 ms** |

## 数据流

```
DXGI Desktop Duplication
      │  CopyResource（GPU）
      ▼
BGRA 纹理（DxgiScreenCapture::gpuFrame_，SRV|RTV）
      │  光标：只对指针覆盖的小区域做 CopySubresourceRegion → Map → 混合 → 写回
      ▼
ID3D11VideoProcessor：BGRA → NV12（可缩放，输入尺寸 → 编码输出尺寸）
      ▼
NV12 纹理环（VideoEncoder::nv12Ring_，8 张单纹理）
      ▼  AVFrame{ format = AV_PIX_FMT_D3D11, data[0] = 纹理 }
h264_amf / hevc_amf（在同一块 D3D11 device 上）
```

关键点：**全程不回读整帧**（CPU 路径每帧要 Map + memcpy ≈8 MB，再做 BGRA→NV12 的
`sws_scale`）；这里 CPU 只碰光标那几十个像素。

## 平台约束（都是在真实驱动上踩出来的）

1. **ffmpeg 的 D3D11 帧池不能用**：它会把池分配成一张 NV12 **纹理数组**并带
   `D3D11_BIND_RENDER_TARGET`，本驱动直接返回 `E_INVALIDARG`。因此我们自己建**单张**
   NV12 纹理（SRV|RTV 合法），通过 `AVD3D11VAFramesContext::texture` 交给 ffmpeg 采用。
2. **ffmpeg 会"接管"你交给它的东西**：`AVD3D11VADeviceContext::device` 和
   `AVD3D11VAFramesContext::texture` 在 uninit 时会被 `Release()`，所以传入前必须
   自己 `AddRef()`；否则后面双重释放（表现是跑几秒后在 `DxgiScreenCapture::close()`
   里崩）。同理，手工包帧时必须设置 `AVFrame::buf[0]`（带 Release 回调），否则
   `avcodec_send_frame` 直接返回 `EINVAL`。
3. **AMF 只吃 NV12 硬件帧**：给 `hevc_amf` 一个 BGRA 的 D3D11 frames ctx 会在
   `encoder->Init()` 失败，必须先用 VideoProcessor 转成 NV12。
4. **设备要开多线程保护**：AMF 在自己的线程上编码，捕获又在另一条线程用同一块
   device，不开 `ID3D10Multithread::SetMultithreadProtected(TRUE)` 会随机崩。
5. **捕获重建会换设备**：看门狗 / AccessLost 触发时优先用
   `DxgiScreenCapture::resetDuplication()`（复用同一 device）；必须整体重开时，先
   `detachEncoderBeforeCaptureReset()` 拆掉编码器，否则驱动在释放设备时崩溃。

## 代码位置

| 文件 | 职责 |
|---|---|
| `src/capture/DxgiScreenCapture.{h,cpp}` | `setGpuMode()` / `frameTexture()` / `patchCursorGpu()` / `resetDuplication()` |
| `src/codec/VideoEncoderGpu.cpp` | `openGpu()` / `encodeTexture()`：建纹理环、绑 ffmpeg device、VideoProcessor |
| `src/core/ScreenServer.cpp` | 决定是否走 GPU 路径（`gpuEligible`）、失败回退、捕获重建后重建编码器 |
| `tests/gpu_probe.cpp` | 能力探针：把整条链路在本地驱动上跑一遍 |

## 在新设备上验证

```powershell
cmake --preset vs2022-x64 -DBUILD_GPU_PROBE=ON
cmake --build --preset release --target gpu_probe
build\Release\gpu_probe.exe
```

判定：最后一行必须是 `GPU PROBE PASSED`。中途各检查项含义：

- `av_hwframe_ctx_init with user-provided NV12 texture` —— 该驱动是否接受单张 NV12 + RTV
- `video processor accepts BGRA input` / `NV12 output` —— 视频处理器格式支持
- `frame wraps OUR NV12 texture` —— 帧是否正确指向自建纹理
- `encoded packets via GPU zero-copy chain` —— AMF 是否真的编出了包

端到端回归：

```powershell
build\Release\headless_autotest.exe 10      # 默认走 GPU 零拷贝
$env:AUTOTEST_NOGPU=1; build\Release\headless_autotest.exe 10   # CPU 路径对照
```

健康结果：`delivered == decoded`、`drops=0`，GPU 路径延迟应明显低于 CPU 路径。

## 扩展到其它硬件编码器

各家需要的输入格式与"从捕获 D3D11 纹理映射过去"的方式不同：

| 编码器 | ffmpeg 输入 | 需要的适配 | 验证硬件 |
|---|---|---|---|
| MediaFoundation（`hevc_mf`/`h264_mf`）| `AV_PIX_FMT_D3D11` | 与 AMF **相同**：把 `VideoEncoderGpu.cpp` 的编码器选择放开到 `EncoderKind::MediaFoundation`，其余逻辑不变 | 能打开 `hevc_mf` 的 Windows 机器 |
| QSV（`hevc_qsv`/`h264_qsv`）| `AV_PIX_FMT_QSV` | 由捕获的 D3D11 device **派生 QSV device**，再用 `av_hwframe_map` 把 NV12 纹理映射成 mfx surface | Intel 核显/独显 |
| NVENC（`hevc_nvenc`/`h264_nvenc`）| `AV_PIX_FMT_CUDA` | D3D11→CUDA 互操作（ffmpeg 的 CUDA hwcontext 支持从 D3D11VA 映射，底层是 CUDA 驱动 API 的纹理注册），再 `av_hwframe_map` 交给编码器 | NVIDIA 显卡 |

新增一个厂商的检查清单：

1. 先跑 `gpu_probe`，把选中的编码器名换成目标厂商，确认它接受"自建纹理"这种喂法；
2. `VideoEncoderGpu.cpp`：在 `openGpuEncoder()` 里按厂商选择编码器与 frames ctx 的
   `sw_format` / `format`，必要时插入 `av_hwframe_map`；
3. `ScreenServer.cpp`：把该 `EncoderKind` 加进 `gpuEligible`；
4. 回归：`headless_autotest`（GPU 与 `AUTOTEST_NOGPU=1` 两条路径）、`pipeline_selftest`、
   `reassembly_test`；
5. 在 `docs/TODO.md` 里勾掉对应条目，并回填实测的数字。

**注意**：没有对应硬件就不要合并——本项目只接受在真实驱动上验证过的零拷贝路径
（AMF 这条就是被三个只在真实驱动上才会暴露的坑调出来的）。
