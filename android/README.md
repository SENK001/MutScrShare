# MutScrShare Android 接收端

Android 客户端接收 Windows 分享端发出的 UDP 组播流，完成 Reed-Solomon FEC
重组后通过 `MediaCodec` 硬件解码并直接渲染到 `SurfaceView`。

## 能力

- 复用桌面端协议：36 字节小包头、1200 字节数据报、`k=16 r=4` FEC
- 与桌面端一致的分块重组、乱序等待、丢失恢复、关键帧重同步
- 单播控制信道（端口 +1）请求关键帧；控制信道不通时等待周期关键帧
- `MediaCodec` 低延迟硬解：`video/avc`、`video/hevc`、`video/av01`
- 优先选择厂商 `*.low_latency` 解码器，失败时回退框架默认解码器
- Wi-Fi `MulticastLock`，`SurfaceView` 按视频宽高比居中显示
- Material Design 风格界面：紫色 AppBar、白色卡片、胶囊按钮
- 分辨率/码率/帧率由桌面分享端决定，Android 端自适应解码显示
- 全屏 `TextureView` 播放：标题栏/状态条以悬浮层盖在画面上，单击画面隐藏/显示
- 双指捏合缩放 1×–5×；放大后单指拖动画面，边界自动夹紧避免露出空白

## 环境

- JDK 17+（本机使用 Gradle 默认 JDK 即可）
- Gradle 9.x，Android Gradle Plugin 9.4.1（由 Gradle 解析缓存/仓库）
- Android SDK：Platform 36、Build-Tools 37.0.0（`compileSdk 36`）
- `minSdk 26`，`targetSdk 35`
- 已在 Xiaomi 25053RT47C（Android 17 / API 37 / SM8735 / 1280×2772）验证

## 构建

```powershell
cd android
gradle :app:assembleDebug
# 输出: app/build/outputs/apk/debug/app-debug.apk

gradle :app:assembleRelease
# 输出: app/build/outputs/apk/release/app-release.apk
```

离线环境如果提示缺少 `aapt2` Maven 产物，可显式使用本机 SDK 的 aapt2：

```powershell
gradle --offline -Pandroid.aapt2FromMavenOverride="D:\Programs\Android\Sdk\build-tools\37.0.0\aapt2.exe" :app:assembleDebug
```

`local.properties` 由本机 SDK 路径生成，不提交仓库。Release 构建目前复用
debug 签名，便于直接侧载；正式发布请替换为正式签名配置。

版本号自动跟随分支/标签：`baseline_X.Y.Z_dev` 和标签 `baseline_X.Y.Z`
都会得到 `X.Y.Z`，与 Windows 端一致。

## 安装与使用

```powershell
adb install -r app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n com.senk.mutscrshare/.MainActivity
```

也可以直接带参数自动开始观看：

```powershell
adb shell am start -n com.senk.mutscrshare/.MainActivity `
  --ez autostart true --es group 239.255.23.11 --ei port 6007
```

`autostart` 还可配合 `--ef zoom 2.0` 在首个视频帧到达后自动应用初始缩放（便于自动化验证）。

操作步骤：

1. 手机与 Windows 分享端连接到同一局域网/Wi-Fi。
2. Windows 端选择分享网卡（如 `WLAN`），点击“开始分享”。
3. Android 端确认组播地址 `239.255.23.11`、端口 `6007`，点击“开始观看”。
4. 顶部显示当前解码器、帧率与丢帧数；点“停止观看”返回设置卡片。
5. 播放时单击画面可隐藏/显示顶部栏和底部状态条；双指捏合缩放，放大后单指拖动。

## 网络排查

- 手机与电脑需要在同一子网，且路由器/AP 允许组播（关闭 AP Isolation）。
- 需要放行电脑入站 UDP `6007`（组播数据）与 `6008`（控制信道）。
- 控制信道被防火墙挡住时画面仍可通过 5 秒周期关键帧出现，只是首次同步变慢。
- Android 端会在开始观看时获取 `WifiManager.MulticastLock`；请保持应用在前台。
- 若一直“等待关键帧”，先确认电脑防火墙允许 `MutScrShare` /
  `headless_autotest` 的入站 UDP，再确认手机屏幕未休眠。

## 已验证组合

| 分享端编码器 | Android 解码器 | 实测 |
|---|---|---:|
| `hevc_amf` (GPU 零拷贝, 1920×1080, 4 Mbps) | `c2.qti.hevc.decoder.low_latency` | 27–30 fps，丢帧 0 |
| `libx264` (1920×1080, 4 Mbps) | `c2.qti.avc.decoder.low_latency` | 30.6 fps，丢帧 0 |
| `libsvtav1` (1920×1080, 4 Mbps) | `c2.qti.av1.decoder.low_latency` | 28.9 fps，丢帧 0 |

此外，组播组 `239.255.23.11:6007` → 手机 Wi-Fi `192.168.2.5` 的接收、
停止/重新开始、以及 Java 侧 Reed-Solomon 丢失恢复与帧重组自测均通过。
