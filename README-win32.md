# JT Player Win32 + Direct2D 版（win32-d2d 分支）

去掉 Qt，纯 Win32 + Direct2D/DirectWrite 自绘，占用对标 AIMP（约 20MB/1%）。
Qt Widgets 版在 `qt-rewrite` 分支保留可用，验证通过后再切换默认。

## 阶段

- **W0 逻辑剥离**：引擎/解码/列表/歌词/在线歌词/控制器去 Qt
  （信号槽→回调、QString→std::wstring、QNetwork→WinHTTP、QJson→自写轻量 JSON，
  兼容 Qt 版 playlist.json / state.json），控制台测试程序验证。
- **W1 窗口骨架**：Win32 主窗口 + Direct2D/DirectWrite + Theme 皮肤加载。
- **W2 列表+歌词**：三栏布局（左封面卡+虚拟滚动列表、中央歌词大屏
  WIC 封面压暗背景、右栏属性区）、顶栏、底栏播放键居中+齿轮占位；
  双击播放、拖拽入窗、空格/Delete/方向键、系统 EDIT 搜索框、Per-Monitor DPI。
- **W3 仪表+自绘标题栏**：去掉原生标题栏（无边框方案，保留 DWM
  阴影/Win11 圆角/贴边吸附/双击最大化，最大化不遮任务栏），最小化/
  最大化/关闭与顶栏机架风格融合；中央双 VU 条（分段+dB 刻度+峰值保持）、
  真实波形 seek 条（后台整曲扫描峰值、已播/未播分色、点击/拖动 seek、
  悬停时间预览）、右栏双模拟表盘（阻尼表针+峰值金点）+ 32 段频谱
  （峰值帽）+ CD 碟旋转。仪表 20fps 局部重绘，仅播放且窗口可见时刷新，
  暂停回落停稳/隐藏/最小化自动停刷。
- **W4 面板+换肤**：EQ 浮层面板（9 段竖滑杆 62Hz–16kHz
  ±12dB 拖动实时生效、9 预设、EQ 开关、VOCAL，改滑杆自动转自定义，
  持久化兼容现有 state.json）；设置浮层面板（左下齿轮打开：歌词字号、
  当前行颜色 6 预设+自定义取色、歌词偏移 ±3s、在线歌词开关、音量、
  循环模式、EQ 入口、关于含 BASS 非商用/FFmpeg LGPL 说明）；换肤选择
  （扫描 skins/*.json，切换即时重载 Theme 全窗重绘并记住选择，随包
  附 default + deepblue 深蓝示例皮肤）。FFmpeg 改手动动态加载
  （BtbN 导入库让 MSVC 忽略 /DELAYLOAD，实测启动即加载 avcodec；
  现 exe 导入表无 FFmpeg，首次真正调用才 LoadLibrary）。
- **W5 系统集成**：系统托盘常驻（图标按 Theme 运行时光栅化，
  悬停显示曲名-歌手；右键菜单播放/暂停/上一首/下一首/显示主窗口/
  关闭到托盘开关/退出，双击恢复，Explorer 重启自动重建）；媒体键
  （RegisterHotKey 全局播放暂停/上下首/停止 + WM_APPCOMMAND 降级）；
  单实例（命名互斥体，第二个实例经 WM_COPYDATA 把命令行文件转发给
  已有实例播放并唤醒窗口，双击音频文件即播）；任务栏进度条（播放
  绿色/暂停黄色）+ 缩略图按钮（上一首/播放暂停/下一首）；关闭按钮
  最小化到托盘为可选设置（设置面板或托盘菜单开关，默认关，存
  state.json closeToTray）；多显示器 DPI 移动适配（WM_DPICHANGED
  重算布局、显示器拔掉后窗口拉回工作区）。
- **W6 打包发布（当前，定版 1.0.0）**：版本号单源（CMake
  `project(VERSION 1.0.0)`，exe 版本资源 `JTPlayer.rc.in` 生成、关于面板
  宏注入）；发布 README（`README.md`：功能/格式/快捷键/换肤/许可证）+
  MIT `LICENSE`；发布包清单核对（JTPlayer.exe + 7 DLL + skins +
  README/LICENSE，`jt_tests.exe` 不进发布包）；workflow 增加 `v*` tag
  触发 Release（softprops/action-gh-release，单层
  `JT-Player-Win32.zip`），workflow 文件因 App 无 workflows 权限由
  仓库所有者手动替换后打 tag 发布。

## 构建（Windows x64，MSVC 2022）

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
build\Release\jt_tests.exe
```

- 无 Qt 依赖，不再需要 install-qt / windeployqt；静态 CRT（/MT）。
- BASS / bassflac / BASS_FX / FFmpeg 构建时下载校验（同 Qt 版），DLL 不入仓；
  FFmpeg 手动动态加载、bass_fx 为 delay-load，启动不加载。
- 手动播放验证：`jt_tests.exe --play <音频文件>`（播 5 秒打印状态）。

## 授权

BASS / BASS_FX 个人非商业免费，商用需向 Un4seen 购买授权；
FFmpeg 为 LGPL shared 构建，动态链接分发需附 LICENSE。

## 换肤

所有颜色/字体/间距/圆角走 `src/ui/Theme.h` 的 token 结构，绘制代码不硬编码颜色。
皮肤是一个 JSON 文件（模板 `skins/default.json`）+ 可选贴图（背景/面板/碟面，
路径相对皮肤文件目录）：改颜色写 `"#RRGGBB"`，缺字段自动回退内置默认，
皮肤损坏不影响启动。运行时换肤在设置面板里选（扫描 skins/ 目录，切换即时生效并记住；
把自己的 JSON 放进 skins/ 即可出现在列表里，一行最多显示 4 个）。
