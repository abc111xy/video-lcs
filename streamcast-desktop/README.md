# StreamCast Desktop

Windows / Linux 桌面开播端。摄像头或屏幕采集，优先用 WebCodecs 编 H.264（不支持时回退 JPEG），
推给中继服务，与 Android、网页端、iOS 端使用同一套协议。

## 开发

```bash
npm install
npm start
```

> 依赖 Electron 32。国内网络建议先设置镜像：
> `export ELECTRON_MIRROR=https://npmmirror.com/mirrors/electron/`

## 打包

```bash
npm run dist    # Windows(zip) + Linux(AppImage/tar.gz)
```

产物在 `dist/`：

| 文件 | 说明 |
|---|---|
| `StreamCast-<版本>-win.zip` | 解压后双击 `StreamCast.exe`，免安装 |
| `StreamCast-<版本>.AppImage` | `chmod +x` 后直接运行 |

Electron 的跨平台打包特性：在 Linux 上也能产出 Windows 包（本项目已关闭
`signAndEditExecutable` 以免依赖 wine，因此 exe 使用的是 Electron 默认图标与元信息）。

## 功能

- 采集源：摄像头 / 屏幕或单个窗口（下拉选择，缩略图预览）
- 分辨率 480p / 720p / 1080p / 1440p；帧率 10 / 15 / 24 / 30
- 编码：自动（优先 H.264）/ 强制 H.264 / JPEG；JPEG 模式可调画质 35–88
- 系统声音：Linux 走 PulseAudio/PipeWire monitor + ffmpeg → AAC；Windows 走 Chromium loopback
- 桌面悬浮窗：置顶迷你预览 + 时长/码率/观众数，可拖动、5 秒折叠、一键停止
- 断线自动重连、码率 AIMD、拥塞丢帧、新观众加入补发参数集与关键帧
- 房间号、昵称、服务器地址（默认 `https://spl.app.workbuddy.host`）
- 应用内登录（账号与网页端通用），登录态存 `localStorage`
- 实时统计：观看人数、帧率、码率、直播时长；F9 开停 / F10 悬浮窗；托盘菜单

## 结构

```
main.js            主进程：窗口、屏幕源枚举、托盘、快捷键、悬浮窗、ffmpeg 音频
preload.js         主窗口 IPC 桥（采集源 / 音频 / 悬浮窗 / 快捷键）
overlay-preload.js 悬浮窗 IPC 桥
app/index.html     渲染层：采集、WebCodecs 编码、发送队列、UI
app/overlay.html   悬浮窗：迷你预览 + 状态 + 操作按钮
build/icon.*       图标
```

## 注意

- 未配置代码签名。Windows SmartScreen 可能提示「未知发布者」，选择「仍要运行」即可。
- Linux AppImage 的启动项带 `--no-sandbox`（electron-builder 在 root 环境下生成），
  如需完整沙箱可自行修改 `.desktop` 中的 `Exec`。
- 屏幕采集在 Wayland 下取决于桌面环境是否支持 PipeWire 屏幕共享。
- 系统声音依赖 `ffmpeg`（`sudo apt install ffmpeg`）；没有时勾选会提示，视频不受影响。
- H.264 由 Chromium 自带的 OpenH264 软件编码（有 VAAPI 时可能走硬编），
  720p/1080p 在普通桌面 CPU 上约 6–10 ms/帧。
