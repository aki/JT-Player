# JT Player 静听 1.0.17（Win32 + Direct2D 版，x64）

本地 HiFi 音乐播放器，免费分发、禁止收费。纯 Win32 + Direct2D/DirectWrite
自绘机架风格界面，无 Qt/Electron 依赖，占用对标 AIMP（约 20MB 内存、1% CPU）。
解压即跑，不写注册表（设置存 `%APPDATA%\JT Player\JT Player\`）。

> 本分支（`win32-d2d`）是 Win32 原生版。Electron 版在 `main` 分支，
> Qt Widgets 版在 `qt-rewrite` 分支。

## 功能

- **三栏机架界面**：左封面卡 + 播放列表（虚拟滚动，上万首不卡、搜索过滤、
  Ctrl/Shift 多选），中央歌词大屏（封面压暗背景、当前行高亮滚动、点击行跳转），
  右栏 CD 碟旋转 + 封面 + 音频属性表（编码/采样率/码率位深/声道/无损标识）。
- **仪表**：双 VU 条（dB 刻度、峰值保持）、Accuphase 式宽幅功率表（右栏 L/R 上下叠放双表、刻度铺满表盘、阻尼摆动）、
  最右下角 32 段纵向频谱（峰值帽）、真实波形 seek 条（后台整曲扫描、点击/拖动定位、
  悬停时间预览）。20fps 局部重绘，仅播放且窗口可见时刷新。
- **自绘标题栏**：无原生边框，保留贴边吸附、双击最大化、边缘缩放、
  DWM 阴影与 Win11 圆角，最大化不遮任务栏。
- **歌词**：同名 `.lrc` → 内嵌歌词 → 在线搜索（网易云 → QQ 音乐兜底，
  结果缓存到本地，可在设置中关闭在线搜索）。字号、当前行颜色、时间偏移可调。
- **9 段均衡器**：62Hz–16kHz ±12dB，9 预设（平直/人声/古典/爵士/摇滚/
  耳机/低音/高音/自定义），拖动实时生效，另有 VOCAL 人声增强开关。
- **播放**：循环模式（顺序/单曲/随机）、断点续播、播放列表持久化、
  拖拽文件/文件夹入窗、双击音频文件直接播放（单实例转发）。
- **系统集成**：系统托盘（右键菜单、双击恢复、可选关闭到托盘）、
  键盘媒体键（播放暂停/上下首/停止）、任务栏进度条与缩略图按钮、
  Per-Monitor V2 DPI、多显示器适配。
- **换肤**：颜色/字体/间距全部走主题 token，皮肤是一个 JSON 文件，
  设置面板里即时切换并记住选择（随包附 `default` 与 `deepblue` 深蓝两套）。
- **界面模式**：设置里可切换经典三栏 / 猫形大猫脸异形窗（双耳为在线
  搜索与设置入口、双眼为 L/R 功率表、胡须为频谱、嘴巴为播放控制、
  下巴为进度条，列表不显示）；最大化时恢复经典矩形，面板打开时临时
  恢复矩形，选择会记住。
- **在线搜索**：底栏齿轮右侧放大镜入口，酷我/网易云/QQ 三平台搜索，
  单击选中歌曲，点行内「试听」播放（不入播放列表，停止后回到本地
  曲目，双击行也可试听），点「下载」保存到设置目录
  （默认音质可调，下载自动写标题/歌手/专辑/封面标签并加入列表）。
  播放/下载直链由第三方音源脚本取链：设置「音源」页可导入多个
  洛雪音源 .js 文件（或从 URL 导入），启用/禁用/排序/删除，脚本在
  QuickJS 沙箱中运行（仅可发网络请求）。软件不内置任何音源，
  请遵守当地版权法规。
- **在线更新**：设置面板最下方有 GitHub 仓库链接与检查更新图标，
  点击查最新 Release，有新版确认后下载更新包、校验解压、替换
  程序文件并自动重启；失败不破坏现有安装。

## 支持格式

| 引擎 | 格式 |
|---|---|
| BASS 原生 | MP3、WAV、OGG/OGA、FLAC、AIFF/AIF |
| FFmpeg 解码 | M4A/M4B、AAC、Opus、WebM、MP4/MKA、WMA、APE、DSD（DSF/DFF）、ALAC |
| 视频（画面在歌词区） | MP4、MKV、AVI、MOV、WebM、FLV、TS、M4V、MPG/MPEG、WMV、3GP（需有音轨；歌词叠加底部一行） |

BASS 打开失败的格式自动回退 FFmpeg。标签与内嵌封面后台扫描补全。

## 快捷键

| 按键 | 动作 |
|---|---|
| 空格 | 播放 / 暂停 |
| ← / → | 快退 / 快进 5 秒 |
| ↑ / ↓、Home / End、PageUp / PageDown | 列表移动选择（可配 Ctrl/Shift 多选） |
| Enter | 播放选中曲目 |
| Delete | 删除选中曲目 |
| Ctrl+A | 全选 |
| Ctrl+F | 聚焦搜索框（Esc 清空，Enter 播第一首，↓ 回列表） |
| Esc | 关闭 EQ / 设置面板 |
| 媒体键 | 播放暂停 / 上一首 / 下一首 / 停止（全局） |

## 换肤

皮肤文件放在 exe 旁的 `skins\` 目录，设置面板（左下齿轮）里点选即时生效。
格式见 `skins/default.json`：颜色写 `"#RRGGBB"`，只写要改的字段即可，
缺失字段回退内置默认；可选背景/面板/碟面贴图（路径相对皮肤文件目录）。
皮肤文件损坏不会影响启动。

## 发布包内容

`JT-Player-x64.zip`（64 位）解压后（单层，无嵌套）：

```
JTPlayer.exe          主程序（约 0.7MB，静态 CRT，不依赖 VC++ 运行库）
bass.dll              BASS 音频引擎
bassflac.dll          FLAC 插件
bass_fx.dll           EQ 效果（delay-load，开 EQ 前不加载）
avcodec-62.dll        FFmpeg（手动动态加载，播到相关格式才加载）
avformat-62.dll
avutil-60.dll
swresample-6.dll
skins\                default.json + deepblue.json + teal.json（青绿，与应用图标同配色）
README.md             本文件
LICENSE               MIT 许可证（本程序）
LICENSE-FFmpeg.txt    FFmpeg LGPL 许可证文本
```

Release 同时提供内容相同的 `JT-Player-Win32.zip`，仅为兼容旧版应用内更新的资产名；两个包均为 64 位（x64）。

系统要求：Windows 10/11 x64。播放列表与设置保存在
`%APPDATA%\JT Player\JT Player\`（`playlist.json` / `state.json` /
在线歌词缓存），与 Qt 版格式兼容，可互读。

## 从源码构建

Windows x64 + MSVC 2022 + CMake ≥ 3.21：

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
build\Release\jt_tests.exe
```

BASS / bassflac / BASS_FX / FFmpeg / QuickJS-ng 在配置时自动下载并校验 SHA256，
DLL 不入仓。`jt_tests.exe` 是逻辑层测试程序，不进发布包。

## 许可证

- 本程序：MIT，免费分发，禁止收费（见仓库 LICENSE）。
- **BASS / BASS_FX**（Un4seen）：个人非商业使用免费；**商用需向
  Un4seen 购买授权**。本包按非商业免费分发附带其 DLL。
- **FFmpeg**：LGPL shared 构建，动态链接；随包附 `LICENSE-FFmpeg.txt`，
  DLL 可自行替换为兼容版本。FFmpeg 源码见 https://ffmpeg.org 。
- **QuickJS-ng**：MIT，静态编译进 exe（音源脚本沙箱）。
