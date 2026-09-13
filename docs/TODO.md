# TODO / 路线图

图例：✅ 已完成　⬜ 待办　🔬 需要在特定硬件上验证

## 1. GPU 零拷贝扩展到其它硬件编码器 🔬

现状 ✅：只有 AMD AMF（`hevc_amf`/`h264_amf`）走 GPU 零拷贝，本机（AMD 核显）已实测
通过；其余编码器走 CPU 路径。原理、平台约束与扩展步骤见
[GPU-ZEROCOPY.md](GPU-ZEROCOPY.md)。

- ⬜ **MediaFoundation**（`hevc_mf`/`h264_mf`）—— 与 AMF 同为 `AV_PIX_FMT_D3D11` 输入，
  改动最小（`VideoEncoderGpu.cpp::openGpuEncoder()` 放开 `EncoderKind::MediaFoundation`，
  `ScreenServer.cpp` 加入 `gpuEligible`）。
  验证条件：一台 `hevc_mf` 能打开的 Windows 机器（本机探测不到该编码器）。
- ⬜ **QSV**（`hevc_qsv`/`h264_qsv`）—— 由捕获的 D3D11 device 派生 QSV device，
  `av_hwframe_map` 把 NV12 纹理映射为 mfx surface。
  验证条件：Intel 核显/独显。
- ⬜ **NVENC**（`hevc_nvenc`/`h264_nvenc`）—— D3D11→CUDA 互操作后 `av_hwframe_map`。
  验证条件：NVIDIA 显卡；另外要确认 CUDA 驱动 API 头文件的获取方式（当前 ffmpeg 用的是
  `ffnvcodec` 动态加载，不含 CUDA 驱动头）。

每个厂商的验收标准（与 AMF 相同）：`gpu_probe` 通过 + `headless_autotest` 中
`delivered == decoded`、`drops=0`，且延迟/耗时明显优于 `AUTOTEST_NOGPU=1` 的 CPU 路径。

## 2. 验证 SVT-AV1 的按需关键帧

⬜ 反馈信道（客户端丢包后请求关键帧）依赖 `avcodec_send_frame(frame->pict_type = I)`。
ffmpeg 的 libsvtav1 注释称 `gop_size > 1` 时不支持任意关键帧请求，而 SVT-AV1 4.x 在
低延迟模式下应支持"飞行中"关键帧。需要在 `AUTOTEST_ENC=svtav1` 下单独验证：
运行中人为丢包 → 客户端请求关键帧 → 观察服务端日志 `kfreq/kf` 是否配对增长、
客户端是否在下一个周期内恢复，而不是等到 5 秒的周期关键帧。

## 3. 小清理

- ⬜ `VideoEncoder::availableBackendNames()` 与 `kindFromName()` 已无调用方，
  确认后删除（编码器下拉框现在由 `availableBackends()` 探测生成）。
- ⬜ ``libx264`` 在 1080p 下满负荷（约 28 fps，延迟 30–60 ms 随负载波动）。若还要压：
  试 `ultrafast`（画质换速度）或开启 x264 的帧级多线程（当前 `thread_count = 1`）。

## 4. 可选功能（尚未决定是否要做）

- ⬜ 音频转发（当前是纯视频）。
- ⬜ 传输加密（当前面向可信局域网，明文组播）。
- ⬜ 多显示器同时分享（当前一次只分享一个输出）。

## 已完成的里程碑

- ✅ Phase 1a 采集循环：单次 `AcquireNextFrame` + 节拍休眠，采集看门狗
- ✅ Phase 1b GPU 零拷贝（AMF，本机验证）
- ✅ Phase 2 AMF 低延迟调优、默认 HEVC、codec 信令、解码器多 codec
- ✅ Phase 3 单播反馈信道（按需关键帧）
- ✅ Phase 4 SVT-AV1 屏幕内容编码（vcpkg 重编 ffmpeg，含 libdav1d 解码）
- ✅ Phase 5 观看窗口预缩放渲染（避免整帧拷贝/CPU 缩放）
- ✅ Phase 6 帧率/耗时/延迟度量（`MSS_FPS_LOG`）
- ✅ 观看窗口右键菜单/双击全屏、对捕获不可见（WDA）、延迟图标
- ✅ 编码器选择改为按本机能力探测（硬件优先）
