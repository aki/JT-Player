#pragma once
// W3 界面：Win32 主窗口 + Direct2D/DirectWrite 自绘三栏布局。
// 左栏封面卡 + 虚拟滚动播放列表，中央歌词大屏（WIC 封面压暗背景）
// + 双 VU 条 + 真实波形 seek 条，右栏属性区 + 双模拟表盘 + 32 段频谱，
// 底栏播放键居中。原生标题栏已去掉（WM_NCCALCSIZE 无边框方案，保留
// DWM 阴影/圆角/贴边吸附），最小化/最大化/关闭与顶栏机架风格融合自绘。
// W4：EQ 面板（9 段滑杆/预设）+ 设置面板（齿轮入口，含换肤选择）
// 为主窗内浮层。绘制颜色、字体与主要尺寸全部读取 Theme token，
// 不硬编码颜色。
// W5 系统集成：托盘图标+右键菜单、媒体键（RegisterHotKey +
// WM_APPCOMMAND）、单实例（互斥体 + WM_COPYDATA 转发命令行文件）、
// 任务栏进度条 + 缩略图按钮、关闭到托盘可选设置。
#include <windows.h>
#include <d2d1.h>
#include <d2d1_1.h> // D2D 1.1 设备上下文（P1-4）
#include <d2d1helper.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h> // IDXGIDevice3::Trim（最小化回收驱动分配）
#include <dcomp.h> // DirectComposition 浮层（P2-6）
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <shellapi.h>

#include <array>
#include <cstdint>
#include <set>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

#include "app/AppController.h"
#include "audio/FfmpegDecoder.h"
#include "audio/WaveformScanner.h"
#include "online/Updater.h"
#include "ui/Theme.h"
#include "visual/VisualMath.h"

class JTApp
{
public:
    JTApp() = default;
    ~JTApp();
    JTApp(const JTApp &) = delete;
    JTApp &operator=(const JTApp &) = delete;

    int run(HINSTANCE instance, int showCmd);

private:
    enum class ButtonId {
        None,
        AddFiles,
        AddFolder,
        DeleteSelected,
        ClearPlaylist,
        Gear,
        OnlineSearch,
        Vocal,
        Eq,
        Previous,
        PlayPause,
        Next,
        Repeat,
        Minimize,
        Maximize,
        Close,
    };

    struct Button {
        ButtonId id = ButtonId::None;
        D2D1_RECT_F rect{};
        std::wstring label;
        bool active = false;
        bool enabled = true;
    };

    struct Layout {
        D2D1_RECT_F client{};
        D2D1_RECT_F topBar{};
        D2D1_RECT_F left{};
        D2D1_RECT_F center{};
        D2D1_RECT_F right{};
        D2D1_RECT_F bottomBar{};
        D2D1_RECT_F listTitle{};
        D2D1_RECT_F list{};
        D2D1_RECT_F search{};
        D2D1_RECT_F listButtons{};
        D2D1_RECT_F spectrum{}; // 经典版最右下角 32 段频谱（猫形为胡须区）
        D2D1_RECT_F lyricsStage{};
        D2D1_RECT_F vuMeters{};
        D2D1_RECT_F waveform{};
        D2D1_RECT_F rightCover{};
        D2D1_RECT_F metadata{};
        D2D1_RECT_F rightMeters{};
        D2D1_RECT_F volumeTrack{};
        // 猫形模式几何（经典模式全零）：脸椭圆/双耳三角/双眼表/鼻子
        D2D1_RECT_F catFace{};
        std::array<D2D1_POINT_2F, 3> catEarLeft{};
        std::array<D2D1_POINT_2F, 3> catEarRight{};
        D2D1_RECT_F catEyeLeft{};
        D2D1_RECT_F catEyeRight{};
        D2D1_POINT_2F catNose{};
    };

    struct TextFormats {
        Microsoft::WRL::ComPtr<IDWriteTextFormat> smallLeft;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> smallCenter;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> smallRight;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> baseLeft;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> baseCenter;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> baseRight;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> titleLeft;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> titleCenter;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> monoLeft;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> monoCenter;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> monoRight;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> lyricsCurrent;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> lyricsNeighbor;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> iconCenter;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK searchEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK dcompHostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleSearchMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool createDeviceResources();
    // P1-4 现代呈现：D3D11 + DXGI 合成交换链 + D2D 1.1 设备上下文；
    // 任一步失败回退旧 ID2D1HwndRenderTarget 路径，绝不黑屏。
    bool createModernResources(UINT width, UINT height);
    bool createSwapChainTargets(UINT width, UINT height);
    // 浮层交换链懒创建/关闭即销毁，且只建面板/菜单大小（不再全窗）：
    // 全窗双缓冲是内存大头（最大化 1920x1080 两块约 17MB，CI 实测
    // 开设置 +27MB），面板 700x700dip 时两块只占约 4-7MB。
    // 全窗遮罩改由主层绘制（onPaint），浮层只画内容本身。
    D2D1_RECT_F overlayContentRect() const; // 面板/菜单并集+阴影边距
    bool ensureOverlayResources();
    void releaseOverlayResources();
    void trimGraphicsMemory(); // 最小化/藏托盘时回收驱动与缓存
    void discardDeviceResources();
    bool ensureTextFormats(bool force = false);
    void onPaint();
    void onResize(UINT width, UINT height);
    void applyResize(UINT width, UINT height);
    void applyPendingResize(); // 拖动节流后补上最终尺寸
    bool ensureTriangleGeometries();
    void drawTriangle(bool nav, float cx, float cy, float s, float dir);
    void onDpiChanged(UINT dpi, const RECT *suggested);
    void layoutSearchEdit();
    // EDIT 实际窗口矩形：内缩于 layout.search，边框/衬底由父窗画，
    // EDIT 本体区域父窗 D2D 绘制必须剪裁排除，否则盖住输入文字。
    D2D1_RECT_F searchEditRect(const Layout &layout) const;
    Layout computeLayout() const;
    std::vector<Button> buildButtons(const Layout &layout);

    float scale() const { return m_dpiScale; }
    // 经典界面等比例缩放：m_uiScale 随窗口尺寸变化（设计基准
    // 1440x860，computeLayout 里量化更新），dip() 统一乘上它，
    // 栏宽/间距/控件/字号一起缩放，不再只有歌词区和指针表被拉长。
    // 猫形布局按脸部比例自适应，不参与（系数恒为 1）。
    float uiScale() const { return catModeActive() ? 1.0f : m_uiScale; }
    float dip(double value) const
    {
        return static_cast<float>(value * m_dpiScale * uiScale());
    }

    // 猫形模式：uiMode=cat 且未最大化（最大化恢复矩形+经典布局）
    bool catModeActive() const;
    Layout computeCatLayout(float width, float height) const;
    // 异形 region：猫形且无面板/浮层时椭圆脸+双耳三角，否则清除；
    // 面板打开时临时恢复矩形，关闭后恢复猫形（面板四角不被裁）
    void applyWindowRegion();
    void applyUiMode(const std::wstring &mode); // 设置切换，立即生效
    // 经典/猫形窗口尺寸分别记忆：切猫形方正默认 1100x900，
    // 切回经典恢复原尺寸（会话内记忆，最大化时不改）
    void resizeForUiMode(bool cat);
    void refreshSearchEditVisibility(); // 猫形/面板时隐藏搜索 EDIT
    void drawCatFace(const Layout &layout, const std::vector<Button> &buttons);
    void drawCatSpectrum(const D2D1_RECT_F &rect); // 胡须区横向频谱带
    void drawCatProgress(const Layout &layout);    // 下巴进度条（可拖 seek）
    void drawLyricsStage(const Layout &layout);    // 经典/猫形共用歌词区
    void syncVideo(); // tick：切歌启停视频解码 + 同步播放位置
    bool drawVideoFrame(const D2D1_RECT_F &rect); // 有画面返回 true
    void drawTopBar(const Layout &layout, const std::vector<Button> &buttons);
    void drawLeftPanel(const Layout &layout);
    void drawCenterPanel(const Layout &layout);
    void drawRightPanel(const Layout &layout);
    void drawBottomBar(const Layout &layout, const std::vector<Button> &buttons);
    void drawButton(const Button &button);
    void drawCover(const D2D1_RECT_F &rect, bool darkened);
    // W3 仪表绘制（数据由 updateMeters 在 20fps 节拍里更新）
    void drawVuMeters(const Layout &layout);
    void drawWaveform(const Layout &layout);
    // Accuphase 式宽幅功率表：单声道一只（L 上 R 下，金/白针）
    void drawPowerMeter(const D2D1_RECT_F &rect, int channel);
    void drawSpectrum(const D2D1_RECT_F &rect);
    void drawPanelTitle(const D2D1_RECT_F &rect, const std::wstring &title,
                        const std::wstring &rightText = std::wstring());
    void updateMeters(double dtSeconds);
    bool metersSettled() const;
    void ensureWaveformScan();
    double waveformRatioAt(float x) const;
    void previewWaveformAt(float x);
    void seekWaveformAt(float x);
    void ensureCoverBitmap(); // P1-2：后台 WIC 解码，PostMessage 回 UI
    void handleCoverReady(void *resultPtr);
    void drawOverlayLayer(bool clearOnly = false); // P2-6 DComp 浮层

    void fillRect(const D2D1_RECT_F &rect, const theme::Color &color, float alpha = 1.0f);
    void strokeRect(const D2D1_RECT_F &rect, const theme::Color &color,
                    float width = 1.0f, float alpha = 1.0f);
    void fillRoundRect(const D2D1_RECT_F &rect, const theme::Color &color,
                       float alpha = 1.0f);
    void strokeRoundRect(const D2D1_RECT_F &rect, const theme::Color &color,
                         float width = 1.0f, float alpha = 1.0f);
    void drawText(const std::wstring &text, const D2D1_RECT_F &rect,
                  IDWriteTextFormat *format, const theme::Color &color,
                  float alpha = 1.0f);
    void drawLine(float x1, float y1, float x2, float y2,
                  const theme::Color &color, float width = 1.0f,
                  float alpha = 1.0f);

    // ---- W4 浮层面板（EQ / 设置） ----
    enum class Panel { None, Eq, Settings, OnlineSearch };
    // 面板内可点区域：绘制与命中共用同一份几何（buildPanelHits 生成）
    struct PanelHit {
        D2D1_RECT_F rect{};
        int action = 0; // PanelAction
        int arg = 0;    // 预设序号/频段/色块序号/皮肤序号等
    };
    enum PanelAction {
        kPanelClose = 1,
        kPanelEqPreset,
        kPanelEqBand,     // 竖滑杆（拖动）
        kPanelEqToggle,
        kPanelVocalToggle,
        kPanelFontSlider, // 横滑杆（拖动）
        kPanelColorSwatch,
        kPanelColorCustom,
        kPanelOffsetSlider,
        kPanelOnlineToggle,
        kPanelVolumeSlider,
        kPanelRepeatMode,
        kPanelSkinChoice,
        kPanelOpenEq,
        kPanelCloseToTrayToggle,
        kPanelSettingsTab,    // arg: 0 通用 / 1 音源
        kPanelSourceImport,
        kPanelSourceToggle,   // arg: 音源序号
        kPanelSourceUp,
        kPanelSourceDown,
        kPanelSourceRemove,
        kPanelDownloadDir,
        kPanelDownloadQuality, // arg: 0..3
        kPanelOpenSources,     // 在线搜索面板 -> 设置音源页
        kPanelSourceImportUrl, // 音源页：展开/收起 URL 导入行
        kPanelSourceImportUrlGo, // 执行 URL 导入
        kPanelSourceUpdateAll,   // 一键更新全部音源
        kPanelOnlinePlatform,  // arg: 0 酷我 / 1 网易云 / 2 QQ
        kPanelOnlineSearchGo,  // 执行搜索
        kPanelOnlineRow,       // arg: 结果序号（单击只选中，双击试听）
        kPanelOnlinePreview,   // arg: 结果序号（行内试听按钮）
        kPanelOnlineDownload,  // arg: 结果序号（行内下载按钮）
        kPanelOnlinePrevPage,
        kPanelOnlineNextPage,
        kPanelOnlineStopPreview,
        kPanelUiMode,         // arg: 0 经典 / 1 猫形
        kPanelRepoLink,       // 设置底部：GitHub 仓库链接
        kPanelCheckUpdate,    // 设置底部：检查更新图标
        kPanelAutoPlayToggle, // 通用/播放：打开播放开关
        kPanelLyricsBgToggle, // 通用/歌词：背景封面开关
        kPanelLyricsBgDir,    // 通用/歌词：选择轮播文件夹
        kPanelLyricsBgClear,  // 通用/歌词：清除轮播文件夹
    };
    void openPanel(Panel panel);
    void closePanel();
    D2D1_RECT_F panelRect() const;
    std::vector<PanelHit> buildPanelHits() const;
    const PanelHit *panelHitAt(float x, float y) const;
    void drawPanel();
    void drawEqPanel(const D2D1_RECT_F &panel);
    void drawSettingsPanel(const D2D1_RECT_F &panel);
    // 通用设置分类布局（播放/歌词/界面/关于）：命中与绘制共用行 Y（dip 偏移）
    struct SettingsRows {
        float playHeader, autoPlay, volume, repeat, eq;
        float lyricsHeader, font, color, offset, online, bg;
        float uiHeader, skin, uiMode, tray;
        float aboutHeader, aboutLine1, repo;
    };
    SettingsRows settingsRows() const;
    void drawSourcesTab(const D2D1_RECT_F &panel);
    void drawOnlineSearchPanel(const D2D1_RECT_F &panel);
    void importSourcesDialog();
    // 面板内输入框（在线搜索关键词 / 音源 URL 共用一个 EDIT）
    void layoutPanelEdit();
    D2D1_RECT_F panelEditRect() const;
    D2D1_RECT_F onlineListRect(const D2D1_RECT_F &panel) const;
    std::wstring panelEditText() const;
    // 在线搜索/试听/下载（S1-S3）：后台结果经 WM_APP 消息回 UI 线程
    void doOnlineSearch(int page);
    void previewOnlineTrack(int index);
    void resolveAndPlay(int index, int qualityPos, int generation);
    // 在线列表曲目双击：按存的 musicInfo 取链播放（同试听通道）
    void playOnlineListTrack(int sourceIndex);
    void importPlaylist(const std::wstring &targetList);
    void doImportPlaylist(const std::wstring &targetList,
                          const std::wstring &link);
    // 在线缓存本地：试听/在线播放的音频缓存到 appDataDir/online-cache，
    // 下次同曲优先播缓存（免取链）；总量超 500MB 删最旧
    std::wstring onlineCachePath(const online::OnlineTrack &track,
                                 const std::string &quality,
                                 const std::wstring &ext) const;
    std::wstring findOnlineCache(const online::OnlineTrack &track,
                                 const std::vector<std::string> &chain) const;
    void cacheOnlineTrack(const online::OnlineTrack &track,
                          const std::string &quality,
                          const std::wstring &url);
    void pruneOnlineCache();
    // 清除在线缓存：all=true 清全部（在线列表根行右键），
    // 否则只清选中在线曲目的缓存（曲目右键「清除选中缓存」）
    void clearOnlineCache(bool all);
    // 定位缓存：all=true 打开缓存目录（在线列表右键），否则在
    // 资源管理器里定位选中在线曲目的缓存文件（无缓存时提示）
    void locateOnlineCache(bool all);
    bool openCacheForTrack(const Track &track); // 定位单首缓存文件
    void downloadOnlineTrack(int index);
    // 在线列表右键「下载」：整表/选中在线曲目入下载队列（顺序下载，
    // 已在队列的跳过；完成不重复入列表，在线曲目仍在原列表）
    void queuePlaylistDownloads(const std::vector<int> &sourceIndices);
    void startNextDownload();
    void importSourceFromUrl();
    void updateAllSources(); // 一键更新：按 @updateUrl/导入链接逐个更新
    void handleOnlineEvent(void *eventPtr);
    // 在线更新（设置底部链接+图标）：查 Release -> 确认 -> 下载暂存
    // -> 替换文件 -> 启动新版并退出旧进程；状态行显示在设置底部
    void checkForUpdate();
    void handleUpdateEvent(void *eventPtr);
    void chooseDownloadDir();
    void chooseLyricsBgDir();
    // 歌词背景轮播：扫描自定义文件夹图片，10 秒一张（无文件夹用封面）
    void refreshLyricsBgImages();
    void ensureLyricsBgBitmap();
    void drawLyricsBackground(const D2D1_RECT_F &rect);
    void drawPanelButton(const D2D1_RECT_F &rect, const std::wstring &label,
                         bool active, bool hover);
    void drawHSlider(const D2D1_RECT_F &track, double ratio);
    bool panelMouseDown(float x, float y);
    void panelDragTo(float x, float y);
    void activatePanelHit(const PanelHit &hit);
    void chooseCustomLyricsColor();
    // 换肤：扫描 exe 旁 skins/*.json，切换即时重载 Theme 全窗重绘
    std::wstring exeDir() const;
    void refreshSkinList();
    void applySkin(const std::wstring &skinStem, bool persist);

    // ---- 播放列表右键菜单 / 属性 / 删除确认浮层 ----
    enum class Overlay {
        None,
        ContextMenu,
        Properties,
        ConfirmDelete,
        Prompt // 增加子列表 / 导入歌单：主窗内自绘输入浮层（随皮肤）
    };
    enum OverlayAction {
        kOverlayLocate = 101,
        kOverlayProperties,
        kOverlayDelete,
        kOverlayClose,
        kOverlayConfirmDelete,
        kOverlayCancel,
        kOverlayAddSubList,   // 列表行右键：增加子列表
        kOverlayDeleteList,   // 列表行右键：删除列表
        kOverlayImportPlaylist,     // 在线/自建列表行右键：导入歌单
        kOverlayImportFolder,       // 本地列表行右键：导入文件夹
        kOverlayDownload,           // 在线列表/在线曲目右键：下载
        kOverlayLocateCache,        // 在线列表/在线曲目右键：定位缓存
        kOverlayClearCache,         // 在线列表/在线曲目右键：清除缓存
        kOverlayPromptOk,           // 输入浮层：确定
    };
    enum class PromptKind { None, AddSubList, ImportPlaylist };
    void openPrompt(PromptKind kind, const std::wstring &title,
                    const std::wstring &label,
                    const std::wstring &placeholder,
                    const std::wstring &target);
    void confirmPrompt();
    D2D1_RECT_F promptEditRect() const; // 输入浮层 EDIT 外框（衬底）
    void openContextMenu(int row, float x, float y);
    void openProperties(int row);
    void requestDeleteSelected(); // 弹确认，确认后才删（按钮/Delete/右键共用）
    void closeOverlay();
    D2D1_RECT_F overlayRect() const;
    std::vector<PanelHit> buildOverlayHits() const;
    bool overlayMouseDown(float x, float y);
    void drawOverlay();
    void locateTrackFile(int row);
    void confirmDelete();

    const Button *buttonAt(float x, float y) const;
    int listRowAt(float x, float y);
    // 双根常显：本地/在线根列表吸顶占列表顶部两行，内容在其下滚动；
    // 根行不在滚动区重复出现，display 索引 = 去掉双根后的行序
    int pinnedRootRow(bool online);
    bool isPinnedRootRow(int row);
    int displayRowCount();
    int displayIndexOfRow(int row); // 双根行返回 -1
    int rowAtDisplayIndex(int display);
    void activateButton(ButtonId id);
    void selectRow(int row, bool ctrl, bool shift, bool ensureVisible = true);
    void ensureRowVisible(int row);
    void clampListScroll();
    void deleteSelectedRows();
    void addFilesDialog();
    // category 空=本地列表；playFirst=false 为右键导入（不自动播放）
    void addFolderDialog(const std::wstring &category = L"",
                         bool playFirst = true);
    void handleDroppedFiles(HDROP drop);
    void setVolumeFromX(float x);
    void showNotice(const std::wstring &text);
    void invalidate() const;
    void invalidateRect(const D2D1_RECT_F &rect) const;
    // 无边框标题栏：DWM 阴影/圆角、命中测试（拖动/缩放/吸附走系统）
    void applyFrameStyle();
    LRESULT hitTestFrame(HWND hwnd, LPARAM lp);

    // ---- W5 系统集成 ----
    // 图标按 Theme token 运行时光栅化（无 .rc 资源文件）：kind 见 cpp
    HICON makeGlyphIcon(int kind, int sizePx) const;
    void setupTray();
    void removeTray();
    void updateTrayTip();
    void showTrayMenu();
    void hideToTray();
    void restoreFromTray();
    void ensureOnScreen(); // 显示器拔掉后窗口落在屏外时拉回工作区
    void registerMediaKeys();
    void unregisterMediaKeys();
    void handleMediaCommand(int command); // 0 播放暂停 1 上一首 2 下一首 3 停止
    void setupTaskbar();
    void updateTaskbar(bool force = false);
    bool forwardToExistingInstance(
        const std::vector<std::wstring> &paths); // 单实例转发

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
    HWND m_dcompHost = nullptr; // DComp 专用子窗（EDIT 的下层兄弟）
    int m_frameShapedState = -1; // applyFrameStyle 上次的异形状态（-1 未应用）
    HWND m_searchEdit = nullptr;
    HWND m_panelEdit = nullptr; // 在线关键词 / 音源 URL 输入
    WNDPROC m_searchEditOldProc = nullptr;
    HFONT m_searchFont = nullptr;
    HBRUSH m_searchBrush = nullptr;
    float m_dpiScale = 1.0f;
    mutable float m_uiScale = 1.0f; // 经典界面缩放（computeLayout 更新）
    float m_formatsUiScale = 0.0f;  // 文本格式上次构建时的 uiScale

    AppController m_controller;
    theme::Theme m_theme = theme::defaultTheme();
    Layout m_layout{};
    SIZE m_classicWindowSize{0, 0}; // 经典/猫形尺寸分别记忆
    SIZE m_catWindowSize{0, 0};
    std::vector<Button> m_buttons;

    Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    Microsoft::WRL::ComPtr<IWICImagingFactory> m_wicFactory;
    // 呈现目标抽象：现代路径指向设备上下文，旧路径指向 HwndRT，
    // 全部绘制代码只用 ID2D1RenderTarget 接口，两条路径共用。
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> m_renderTarget;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brush;
    // P1-4/P2-6 现代呈现资源（失败时全部为空，走旧路径）
    bool m_useModern = false;
    bool m_useDComp = false;
    Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory1;
    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDevice;
    Microsoft::WRL::ComPtr<IDXGIFactory2> m_dxgiFactory; // 浮层懒建用
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_deviceContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionDevice> m_dcompDevice;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_rootVisual;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_mainVisual;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_overlayVisual;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_overlaySwapChain;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_overlayBitmap;
    // 浮层绘制复用主设备上下文/画刷，只多一块目标位图
    bool m_overlayShown = false; // 浮层当前是否有内容（关闭时清一次）
    // 浮层交换链的窗口坐标原点/像素尺寸：视觉偏移到原点，
    // 绘制时平移 -原点，draw* 代码仍用全窗坐标。
    float m_overlayOriginX = 0.0f;
    float m_overlayOriginY = 0.0f;
    UINT m_overlayWidth = 0;
    UINT m_overlayHeight = 0;
    bool m_drawingOverlayLayer = false; // 浮层绘制中跳过全窗遮罩
    // P1-1 文本布局缓存：key=文本+格式+宽高，LRU 上限淘汰；
    // 格式重建（DPI/换肤/字号）时整表清空。
    struct TextLayoutKey {
        std::wstring text;
        const void *format = nullptr;
        int width = 0;
        int height = 0;
        bool operator==(const TextLayoutKey &o) const
        {
            return format == o.format && width == o.width &&
                   height == o.height && text == o.text;
        }
    };
    struct TextLayoutKeyHash {
        size_t operator()(const TextLayoutKey &k) const
        {
            size_t h = std::hash<std::wstring>{}(k.text);
            h ^= std::hash<const void *>{}(k.format) + 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= static_cast<size_t>(k.width * 1315423911u + k.height);
            return h;
        }
    };
    struct TextLayoutEntry {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        uint64_t lastUse = 0;
    };
    std::unordered_map<TextLayoutKey, TextLayoutEntry, TextLayoutKeyHash>
        m_textLayoutCache;
    uint64_t m_textLayoutClock = 0;
    // P1-2 封面异步解码代次：切歌后旧结果丢弃
    int m_coverGeneration = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_coverBitmap;
    std::wstring m_coverKey;
    // 歌词背景轮播状态
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_bgBitmap;
    std::wstring m_bgKey;
    int m_bgGeneration = 0;
    std::vector<std::wstring> m_bgImages;
    std::wstring m_bgScannedDir;
    size_t m_bgIndex = 0;
    ULONGLONG m_bgNextMs = 0;
    // 单位三角形几何缓存（工厂级，跨 render target 复用，绘制时变换）
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> m_playTriangle;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> m_navTriangle;
    // 全窗减搜索 EDIT 矩形的剪裁几何缓存（尺寸/EDIT 位置变化才重建）
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> m_paintClipGeometry;
    D2D1_RECT_F m_paintClipKey{};
    D2D1_SIZE_F m_paintClipSize{};
    // resize 拖动节流：WM_ENTERSIZEMOVE..EXITSIZEMOVE 期间限制
    // render target Resize + 全窗重绘频率，避免背缓冲反复重分配
    // 造成拖动中内存瞬时暴涨（松手后恢复）。
    bool m_inSizeMove = false;
    bool m_hasPendingResize = false;
    UINT m_pendingResizeW = 0;
    UINT m_pendingResizeH = 0;
    ULONGLONG m_lastResizeApplyMs = 0;
    // 搜索框字体/画刷缓存键：不变就不重建 GDI 对象
    int m_searchFontPx = 0;
    std::wstring m_searchFontFamily;
    COLORREF m_searchBrushColor = CLR_INVALID;
    TextFormats m_formats;
    bool m_formatsDirty = true;

    ButtonId m_hoverButton = ButtonId::None;
    ButtonId m_pressedButton = ButtonId::None;
    bool m_mouseTracking = false;
    bool m_draggingVolume = false;
    bool m_draggingScrollbar = false;
    float m_scrollbarGrabOffset = 0.0f;
    bool m_windowActive = true;

    // W3 仪表状态：电平平滑 + 峰值保持 + 表针阻尼 + 频谱回落
    std::array<double, 2> m_vuLevel{0.0, 0.0};   // 归一化 0..1（-40..0dB）
    std::array<visual::PeakHold, 2> m_vuPeak;
    std::array<visual::Needle, 2> m_needle;
    std::array<double, 32> m_spectrum{};
    std::array<visual::PeakHold, 32> m_spectrumPeak;
    double m_discAngle = 0.0;                     // CD 碟旋转角（弧度）
    ULONGLONG m_lastTickMs = 0;
    int m_lastLyricsIndex = -2;
    int m_lastBottomSecond = -1; // 底栏时间秒，变化才刷底栏

    // 波形：后台扫描整曲峰值，结果经 PostMessage 回 UI 线程
    WaveformScanner m_waveScanner;
    std::vector<double> m_wavePeaks;              // 交织 [L,R,...] 0..1
    std::wstring m_wavePath;
    bool m_waveScanning = false;
    bool m_draggingWaveform = false;
    double m_waveHoverRatio = -1.0;               // -1 = 无悬停预览

    // W4 面板状态
    Panel m_panel = Panel::None;
    std::vector<PanelHit> m_panelHits;
    int m_panelHoverAction = 0;
    int m_panelHoverArg = -1;
    int m_panelDragAction = 0; // 正在拖的滑杆动作，0=无
    int m_panelDragArg = -1;
    std::vector<std::wstring> m_skinStems; // skins/*.json 文件名主干
    int m_settingsTab = 0; // 设置面板页签：0 通用 / 1 音源
    bool m_urlImportMode = false; // 音源页 URL 导入行展开
    bool m_urlImporting = false;
    bool m_sourceUpdating = false; // 一键更新音源进行中
    // 在线搜索状态（S1-S3）
    int m_onlinePlatform = 0; // 0 kw / 1 wy / 2 tx
    std::wstring m_onlineKeyword;
    std::vector<online::OnlineTrack> m_onlineResults;
    int m_onlinePage = 1;
    int m_onlineTotal = 0;
    bool m_onlineSearching = false;
    bool m_onlineListMode = false; // 结果是歌单/Top50 整表（不分页）
    std::wstring m_onlineListTitle; // 歌单名 / 热歌榜 Top50
    std::wstring m_onlineStatus;
    double m_onlineScrollY = 0.0;
    int m_onlineGeneration = 0; // 搜索/试听代次，旧结果丢弃
    int m_onlineSelectedIndex = -1; // 搜索结果选中行（-1 无）
    int m_previewIndex = -1;        // 正在试听的结果序号（-1 无）
    online::OnlineTrack m_previewTrack; // 正在取链/试听的在线曲目（搜索或在线列表）
    std::wstring m_importTargetList;    // 歌单导入目标列表
    struct DownloadTask {
        online::OnlineTrack track;
        int resultIndex = -1;
        bool fromPlaylist = false; // 在线列表下载：完成不重复入列表
        int qualityPos = 0;
        std::vector<std::string> chain;
    };
    std::vector<DownloadTask> m_downloadQueue;
    bool m_downloading = false;
    int m_downloadIndex = -1;   // 正在下载的结果序号
    int m_downloadPercent = -1; // -1 未知/取链中
    std::wstring m_downloadName;
    std::wstring m_downloadQualityLabel; // 当前下载实际取链档位（降档后同步更新）
    // 在线更新状态（设置面板底部状态行）
    bool m_updateBusy = false;
    int m_updatePercent = -1; // 下载进度，-1 非下载阶段
    std::wstring m_updateStatus;

    // W5 状态
    HANDLE m_singleMutex = nullptr;
    HICON m_trayIcon = nullptr;
    bool m_trayAdded = false;
    bool m_exiting = false; // 托盘菜单「退出」置位，绕过关闭到托盘
    std::wstring m_trayTip;
    UINT m_taskbarCreatedMsg = 0;   // TaskbarButtonCreated
    UINT m_explorerRestartMsg = 0;  // TaskbarCreated（Explorer 重启）
    Microsoft::WRL::ComPtr<IUnknown> m_taskbar; // ITaskbarList3（cpp 内转型）
    void *m_thumbImages = nullptr;              // HIMAGELIST（避免 commctrl 头）
    std::array<HICON, 4> m_thumbIcons{};        // 上一首/播放/暂停/下一首
    bool m_thumbButtonsAdded = false;
    int m_thumbPlayState = -1; // 缩略图播放按钮当前图标：0 播放 1 暂停
    int m_taskbarPercent = -1;
    bool m_taskbarPaused = false;

    // 右键菜单/属性/删除确认状态
    Overlay m_overlay = Overlay::None;
    bool m_contextIsList = false; // 右键菜单针对列表行
    bool m_contextIsLocalSide = false;  // 本地列表/其子列表（导入文件夹）
    bool m_contextIsOnlineSide = false; // 在线列表/其子列表（导入歌单/下载）
    bool m_contextIsOnlineList = false; // 在线列表根行（多一项清除缓存）
    bool m_contextHasOnlineTrack = false; // 选中含在线曲目（下载/清缓存）
    int m_contextDownloadCount = 0; // 可下载在线曲目数（整表或选中）
    unsigned long long m_contextCacheBytes = 0; // 打开菜单时的缓存大小
    int m_onlineCacheGeneration = 0; // 清缓存后后台下载不再写回
    PromptKind m_promptKind = PromptKind::None;
    std::wstring m_promptTitle;
    std::wstring m_promptLabel;
    std::wstring m_promptPlaceholder;
    std::wstring m_promptTarget; // 父列表 / 导入目标列表
    int m_overlayRow = -1; // 菜单/属性针对的可见行
    float m_menuX = 0.0f;
    float m_menuY = 0.0f;
    int m_overlayHover = 0;
    std::vector<PanelHit> m_overlayHits;
    std::vector<int> m_pendingDeleteRows;
    std::wstring m_propertyTitle;
    std::vector<std::pair<std::wstring, std::wstring>> m_propertyRows;

    // 视频（歌词区呈现）：独立解码线程，最新帧建 D2D 位图
    VideoDecoder m_video;
    std::wstring m_videoPath;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_videoBitmap;
    double m_videoFramePts = -1.0;
    int m_videoW = 0;
    int m_videoH = 0;

    std::set<int> m_selectedRows;
    int m_anchorRow = -1;
    int m_focusRow = -1;
    double m_listScrollY = 0.0; // 物理像素
    double m_lyricsDisplayIndex = -1.0;
    std::wstring m_notice;
    ULONGLONG m_noticeUntil = 0;
};
