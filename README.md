# WiCam 手机无线摄像头

将 **OPPO Reno14** 手机变成 **Windows 10** 电脑的无线高清摄像头（1080P、30FPS）和麦克风，通过同一 Wi-Fi 直连，内置用户态 DirectShow 虚拟摄像头（`WiCam Camera`），可直接供 **微信视频号直播伴侣** 选择使用。

## 目录结构

- `android/`：Android 手机端（Kotlin + Camera2 + MediaCodec H.264 硬编码 + AudioRecord PCM + 前台保活服务）
- `windows/virtualcam/`：Windows 原生 C++ 组件
  - `WiCamCam.dll`：纯 DirectShow 用户态虚拟摄像头（`WiCam Camera`，支持 YUY2/RGB24、竖屏 1080×1920 与横屏 1920×1080）
  - `WiCamDecoder.dll`：基于 Windows 原生 Media Foundation 的 H.264 低延迟解码器
- `windows/desktop/`：Windows 桌面端主程序（.NET 8 WPF，负责接收音视频、预览、远程控制、写入虚拟摄像头、音频路由）
- `.github/workflows/`：GitHub Actions 自动编译脚本（推送代码后自动输出 APK 和 Windows 压缩包）

## 快速使用

详细图文步骤见 [docs/使用与直播设置说明.md](docs/使用与直播设置说明.md)。

1. 将本仓库代码推送到 GitHub：`https://github.com/yuanchao426-ui/shouji-wuxian-shexiangtou`
2. 打开仓库的 **Actions** 页面，等待两个任务全部变绿：
   - `Build Android APK` → 下载 `WiCam-Android-APK`（解压安装到手机）
   - `Build Windows App & Virtual Camera` → 下载 `WiCam-Windows-x64`（解压到固定目录，例如 `D:\WiCam`）
3. 电脑端首次运行 `WiCam.exe`，点击右侧 **「一键注册」** 注册虚拟摄像头（或右键以管理员身份运行 `install_cam.bat`）。
4. 手机和电脑连接同一个 Wi-Fi，同时打开两端 WiCam 即可自动发现连接！
