# JT Player — Qt C++ 重写（Widgets 自绘版）

旧 Electron 版（0.2.5）在 `main` 分支保留；本分支 `qt-rewrite` 按方案清单
（PLAN.md）分阶段重写：BASS 主引擎，BASS_FX 做 EQ，FFmpeg 补格式。
只做 Windows x64。

## 阶段3：FFmpeg 补格式 + 标签封面

- 格式路由（`src/audio/FormatRoute.h`）：MP3/WAV/OGG/FLAC/AIFF 走 BASS
  原生优先；M4A/AAC/Opus/WebM/MP4 音轨/WMA/APE/DSD（dsf/dff）走 FFmpeg
  解码成 float PCM 喂 BASS push stream，VU/频谱/后续 EQ 同一条链；
  BASS 打开失败自动回退 FFmpeg。seek 重建 push stream 从目标点解码，
  缓冲约 2 秒节流，结束回调触发自动下一首/单曲循环
- 标签（`src/audio/FfmpegDecoder`）：标题/歌手/专辑/内嵌封面/时长/采样率/
  码率/位深/编码名；列表加文件后后台串行扫描回填并持久化，右栏属性表与
  左栏封面卡、中央歌词背景用真实标签+内嵌封面（无标签文件名兜底，
  封面同目录图片兜底）；波形扫描对 FFmpeg 格式走 FFmpeg 解码回退
- FFmpeg 动态链接 LGPL shared（BtbN 固定 autobuild n8.1.4，CMake 构建时
  下载校验 SHA256，DLL 不入仓），只用 avformat/avcodec/avutil/swresample
  四个 DLL 且 `/DELAYLOAD`：不播 FFmpeg 格式、不读标签时不加载；
  DLL 缺失时代码跳过 FFmpeg 路径不崩溃（BASS 格式照常）
- 打包分发需带上四个 FFmpeg DLL 并附 LGPL LICENSE（包内 LICENSE.txt）；
  产物 zip 体积会明显变大（avcodec DLL 本身约 93MB，压缩后约 35MB 量级）

## 界面层换 Qt Widgets 自绘（对标 AIMP 低占用）

QML/Quick 版实测内存约 100MB、CPU 约 5%，与 AIMP（Delphi + BASS，
约 20MB / 1%）差距大，主因是 QML 场景图。界面层已换为 Qt Widgets
全自绘（QPainter，AIMP 同路线），引擎/列表/歌词/波形模块不变：

- 去掉 Qml/Quick 依赖，CMake 只留 Core/Gui/Widgets/Test；
  旧 QML 界面移入 `qml-legacy/` 保留（Main.qml/Theme.qml/VisualItems），
  不参与构建
- `src/ui/`：MainWindow（JS 版布局：顶栏/左列表/中央歌词大屏/右 CD 舱+
  属性表+双表盘+频谱/双 VU 条+波形/底栏播放键居中）、Meters
  （VU 条/表盘/频谱/波形/旋转碟）、LyricsWidget、Theme 色板
- 仪表刷新 20fps，仅播放且窗口可见时跑（暂停/最小化/隐藏即停并归零）；
  静态层（波形/表盘刻度/碟面/歌词背景）缓存 QPixmap，每帧只合成+
  动态元素，局部 update 只重绘仪表区；封面缩放上限 640
- 目标占用：内存 30–45MB、CPU 1–2%（待实测确认）
- 打包：`windeployqt` 不再需要 `--qmldir qml`，产物不再带 QtQuick/Qml
  相关 DLL 与 qml 目录，体积更小；bass.dll/bassflac.dll 仍需手动带上

## 阶段2 + 界面重构（按 JS 版截图）

- 界面布局对齐 Electron 版：顶栏正在播放居中、左列表（封面卡+序号/歌名/
  歌手/时长）、中央歌词大屏（封面预缩放压暗背景）、右 CD 舱（红色旋转碟+
  封面）/AUDIO METADATA 属性表/双模拟表盘/频谱、中央下方双条电平+波形、
  底栏播放控制键真居中（左 VOCAL/EQ/TRACK/大时间，右音量）
- `src/lyrics/LyricsModel`：同名 `.lrc` 解析（多时间标签、offset、UTF-8/GBK），
  中央滚动高亮、点击歌词行跳转；在线歌词阶段5接
- 性能：仪表刷新 60→30fps 且仅播放+窗口可见时跑（暂停/最小化停并归零）；
  自绘组件 FramebufferObject 渲染；波形 900 桶与表盘刻度静态层缓存，
  每帧只合成缓存+动态元素；封面图 sourceSize 上限（背景 640、缩略图 116/300）；
  波形扫描缓存上限 8 首淘汰最旧
- `PlayerEngine` 新增 `bitDepth`（BASS origres）与 `coverUrl`

## 阶段1内容（引擎+列表+静态布局）

- `src/playlist/PlaylistModel`：添加文件/文件夹递归扫描、去重、搜索过滤、
  多选删除、拖拽排序、JSON 持久化（`%APPDATA%/JT Player/playlist.json`）
- `src/app/AppController`：循环三模式（列表/单曲/随机）、上一首/下一首、
  结束自动下一首、断点续播（列表+当前曲+进度+音量+循环模式存 `state.json`，
  启动恢复不自动播放）
- `PlayerEngine`：bassflac 插件加载（FLAC 可播）、电平/FFT 数据接口预留阶段2
- `qml/Main.qml` + `qml/Theme.qml`：三栏静态布局（左列表/中碟舱占位/
  右歌词占位）+ 底栏控制，DESIGN 色板 token 化；拖拽文件入窗、空格播放暂停、
  Delete 删选中、←/→ 快退快进
- CMake 构建时下载校验 bassflac，`bassflac.dll` 拷到 exe 旁
  （打包分发时需与 `bass.dll` 一起带上）

## 阶段0内容（骨架播 MP3）

- `CMakeLists.txt`：Qt 6（Core/Gui/Qml/Quick/Test）、MSVC x64、C++17
- `src/audio/PlayerEngine`：BASS 初始化、打开文件、播放/暂停/停止、
  进度/音量，QML 可绑定属性；无音频设备时不崩溃，报错走 `errorString`
- `src/app/main.cpp` + `qml/Main.qml`：深色最小界面（DESIGN.md 色板），
  打开文件、播放/暂停、进度条拖拽、音量
- `third_party/bass/bass.h`：BASS 2.4 头文件（入仓）；
  `bass.dll`/`bass.lib` 不入仓，CMake 配置时从 un4seen 官网下载
  `bass24.zip`、校验 SHA256 后提取 x64 版，失败会明确报错
- `tests/test_player_engine.cpp`：Qt Test，验格式判断/初始状态/音量钳制，
  不依赖音频设备，CI 可跑

## 本地构建

需要 Qt 6.8（MSVC 2022 64-bit 组件）与 Visual Studio 2022。

```bat
cmake -S . -B build -A x64 -DCMAKE_PREFIX_PATH=C:\Qt\6.8.0\msvc2022_64
cmake --build build --config Release
build\Release\test_player_engine.exe
build\Release\JT Player.exe
```

`bass.dll`/`bassflac.dll` 与四个 FFmpeg DLL 会自动拷贝到 exe 同目录；
分发时用 `windeployqt` 收集 Qt 依赖，并带上这些 DLL。

## 授权

- BASS：个人非商业免费；商用需向 Un4seen Developments 购买授权
- Qt：LGPLv3，动态链接
- FFmpeg：LGPLv3 共享构建（BtbN lgpl 包）、动态链接，分发附 LICENSE

## 后续阶段

1 引擎+列表 → 2 界面还原（VU/频谱/波形/碟舱）→ 3 FFmpeg 补格式+元数据
→ 4 EQ/DSP → 5 歌词 → 6 托盘/媒体键/单实例 → 7 打包发布
