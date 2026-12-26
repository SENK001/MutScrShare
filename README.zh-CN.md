# MutScrShare

Windows 局域网低延迟屏幕共享：**DXGI Desktop Duplication** 采集 → **FFmpeg**
硬件编码 → 自研 **UDP 组播 + Reed-Solomon 前向纠错** 传输 → 解码 → **Qt** 观看端。

**English: [README.md](README.md)**

文档：[GPU 零拷贝设计与移植指南](docs/GPU-ZEROCOPY.md) · [TODO / 路线图](docs/TODO.md)

**Android 接收端**：[android/README.md](android/README.md)（Material 风格，
组播 + Reed-Solomon FEC + MediaCodec 硬件解码 H.264 / HEVC / AV1）。

## 功能

- **采集** —— DXGI Desktop Duplication，可选显示器，鼠标指针直接合成进画面。
- **编码器** —— 优先硬件：AMD AMF（H.264/HEVC）、NVIDIA NVENC、Intel QSV、
  MediaFoundation；软件：libx264 与 SVT-AV1（实时模式 + 屏幕内容模式）。每个包
  携带 H.264 / HEVC / AV1 标识，观看端自动选择对应解码器（可用时走 D3D11VA 硬解）。
- **GPU 零拷贝** —— 使用 AMF 编码时，桌面纹理经 D3D11 VideoProcessor 转成 NV12
  后直接在 GPU 上编码；选择其它编码器走经典 CPU 路径，GPU 初始化失败也会自动回退。
- **传输** —— UDP 组播 + Reed-Solomon FEC（默认 `k=16 r=4`），按码率自动限制
  发包节奏以抗突发丢包，另有单播控制信道让客户端在丢包后按需请求关键帧。
- **观看窗口** —— 等比缩放（最大 1:1，不放大），右键菜单（窗口顶置 / 全屏），
  双击切换全屏，左上角延迟指示。窗口对截屏不可见（`WDA_EXCLUDEFROMCAPTURE`），
  因此同机"边分享边观看"不会再出现递归镜像。
- **网卡选择** —— 分享端和观看端各自独立选择网卡，方便有多块网卡（无线 + 虚拟
  网卡）的机器。

## 环境要求

- Windows 10 2004 或更高版本（用到的截屏排除 API 需要）。
- Visual Studio 2022（MSVC x64）与 CMake ≥ 3.21。
- vcpkg 并设置 `VCPKG_ROOT` 指向其目录，提供 Qt 6（Widgets、Network）与 FFmpeg：

```powershell
vcpkg install "ffmpeg[nvcodec,amf,qsv,svt-av1,dav1d,x264]:x64-windows" --recurse
vcpkg install qtbase:x64-windows
```

FFmpeg 的特性不能少装：没有 `amf` 就没有 AMF 编码，没有 `svt-av1` 就没有 AV1，
没有 `x264` 就没有软件 H.264。注意启用 `x264` 会让 FFmpeg 构建变为 GPL。

## 构建

```powershell
cmake --preset vs2022-x64              # 配置（需要 VCPKG_ROOT）
cmake --build --preset release         # Release            -> build/Release/
cmake --build --preset relwithdebinfo  # 优化 + .pdb 调试符号
cmake --build --preset debug
```

构建会把运行库 DLL 自动部署到可执行文件旁边，因此
`build\Release\MutScrShare.exe` 可直接运行（整个目录拷走即可分发）。

二进制版本会自动跟随分支/标签：`baseline_X.Y.Z_dev` 和
`baseline_X.Y.Z` 标签都会生成版本 `X.Y.Z`（也可用 `-DMUTSCR_VERSION=X.Y.Z`
显式覆盖）。生成干净的发布 zip：

```powershell
python scripts/package_release.py
# dist/MutScrShare-<version>-win64.zip
```

GitHub Actions（`.github/workflows/ci.yml`）执行 Windows Release 构建、
确定性测试并上传发布包。

## 使用

1. 启动 `MutScrShare.exe`。
2. **分享端** —— 选择屏幕、编码器（默认"自动"= 硬件优先）、帧率、码率、发送
   网卡，以及是否显示鼠标指针，点击 **开始分享**。
3. **观看端** —— 在另一台（或同一台）机器上填写相同的组播地址/端口，选择接收
   网卡，点击 **开始观看**。

默认值：组播地址 `239.255.23.11`、端口 `6007`（控制信道 `6008`）、30 fps、
4 Mbps、每 5 秒一个关键帧、分辨率 1920×1080。分享端分辨率可选
**原画（跟随屏幕原生分辨率）**、4K、2K、1080p、720p；选择高分辨率时建议
相应提高码率。

观看窗口：右键选择 **窗口顶置 / 全屏**，双击切换全屏。

本机快速自测：设置环境变量 `MSS_AUTOSTART=1` 启动，会自动开始分享并打开观看窗口。

## 测试

独立可执行文件（未接入 CTest），构建后与主程序在同一目录：

| 可执行文件 | 覆盖内容 |
|---|---|
| `fec_selftest` | Reed-Solomon 编解码 |
| `regression_tests` | 确定性协议/FEC/乱序/重启重同步/解析/客户端生命周期回归 |
| `pipeline_selftest` | 真实采集 → 编码 → 组播回环 → 解码 |
| `reassembly_test [宽] [高] [丢包率]` | 确定性 FEC/重组/解码（默认 1280×720、30% 丢包） |
| `headless_autotest [秒数]` | 完整服务端+客户端回环，主要回归手段 |
| `capture_timing`、`cursor_test` | 采集层 |
| `gpu_probe` | D3D11/AMF 零拷贝能力探针（配置时加 `-DBUILD_GPU_PROBE=ON`） |

常用环境变量：

- `AUTOTEST_ENC=x264|amf|svtav1`、`AUTOTEST_IFACE=<索引>`、`AUTOTEST_FPS/BR/PACING/FECR`
- `AUTOTEST_NOGPU=1`、`AUTOTEST_NOCURSOR=1`、`AUTOTEST_NODECODE=1`、`AUTOTEST_NOCLIENT=1`
- `MSS_FPS_LOG=<路径>` —— 逐帧诊断（`capdur`、`encdur`、`dec`、`enc`、`empty`、
  `mcif`、`gpu`、`ontop`、`fullscreen`、`wda` 等）

健康的 `headless_autotest` 结果应为 `delivered == decoded`、`drops=0`，1080p 下端到端
延迟约 13–30 ms；不符合这些条件时进程返回非零退出码。

## 目录结构

```
src/capture   DXGI 采集、指针合成（CPU 路径 + GPU 小区域回填）
src/codec     FFmpeg 编解码；GPU 零拷贝路径 (VideoEncoderGpu.cpp)
src/net       组播收发 + 单播控制信道
src/fec       作用于包流的 Reed-Solomon
src/protocol  36 字节包头、1164 字节符号、1200 字节数据报
src/core      ScreenServer / ScreenClient 工作线程
src/ui        主窗口 + 独立观看窗口
scripts/      发布打包脚本（package_release.py）
.github/      GitHub Actions CI
android/      Android 接收端（Gradle / Java / MediaCodec）
```

## 开源协议

GNU General Public License v3.0 或更高版本（SPDX：`GPL-3.0-or-later`），详见
[LICENSE](LICENSE)。Copyright (C) 2026 SENK001。

选 GPL 是由依赖决定的：本项目的 FFmpeg 构建启用了 x264（`GPL-2.0-or-later`），
使 FFmpeg 整体变为 GPL；Qt 6 为 `LGPL-3.0`（LGPLv3 可整体转为 GPLv3）。（注：动态链接 Qt 即可满足 LGPLv3，无需开源 Qt 改动。）因此分发二进制时还需一并满足 FFmpeg/x264 的 GPL 义务（提供对应源码）。

| 组件 | 协议 |
|---|---|
| FFmpeg（经 x264 触发 `--enable-gpl`）| GPL-2.0-or-later |
| x264 | GPL-2.0-or-later |
| Qt 6（Widgets、Network）| LGPL-3.0，动态链接 |
| SVT-AV1、dav1d、Intel VPL、zlib/zstd/bz2/brotli | 宽松协议（BSD/MIT/zlib）|

如果必须使用宽松协议：从 FFmpeg 特性里去掉 `x264`（端口将不再带 GPL 标记）并改用
合适的 Qt 构建，届时才可以考虑 MIT/Apache-2.0。

## 说明与限制

- 仅支持 Windows（依赖 DXGI、D3D11、`SetWindowDisplayAffinity`）。
- 组播必须从能到达观看端的网卡发出：机器上有虚拟网卡时请显式选择网卡。
- SVT-AV1 是软件编码，笔记本 APU 上 1080p 约 26 fps；H.264/HEVC 硬件编码开销低得多。
- `MSS_FPS_LOG` 未设置时诊断日志完全关闭（无额外开销）。
