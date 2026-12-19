# JT Player — Qt C++ 重写（阶段0）

旧 Electron 版（0.2.5）在 `master` 分支保留；本分支 `qt-rewrite` 按方案清单
（PLAN.md）分阶段重写：Qt 6 + QML 界面，BASS 主引擎，BASS_FX 做 EQ，
FFmpeg 补格式。只做 Windows x64。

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

`bass.dll` 会自动拷贝到 exe 同目录；分发时用 `windeployqt` 收集 Qt 依赖，
并带上 `bass.dll`。

## 授权

- BASS：个人非商业免费；商用需向 Un4seen Developments 购买授权
- Qt：LGPLv3，动态链接
- 后续 FFmpeg 选 LGPL 共享构建、动态链接

## 后续阶段

1 引擎+列表 → 2 界面还原（VU/频谱/波形/碟舱）→ 3 FFmpeg 补格式+元数据
→ 4 EQ/DSP → 5 歌词 → 6 托盘/媒体键/单实例 → 7 打包发布
