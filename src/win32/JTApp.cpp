// windows.h 必须最先，且目标版本宏由 CMake 定义 Win10，避免 SDK 头文件
// 按低版本裁掉 D2D1CreateFactory/DWriteCreateFactory 声明。
#include <windows.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <dcomp.h> // D2D1::ColorF/RectF 等辅助函数
// 不要包含 windowsx.h：它的 Get/SetWindowLongPtr 等宏会污染
// LONG_PTR/WNDPROC 转换（MSVC 报 C2632 'long' followed by 'long'、
// C2440 LONG_PTR 与 WNDPROC 无法转换）。TrackMouseEvent 声明在
// winuser.h，windows.h 已包含，无需 windowsx.h。
#include <dwrite.h>
#include <dwmapi.h> // 无边框窗口的 DWM 阴影/圆角
#include <wincodec.h>

#include "win32/JTApp.h"

#include <algorithm>
#include <cmath>
#include <commdlg.h>
#include <commctrl.h> // ImageList（任务栏缩略图按钮图标，W5）
#include <cstring>
#include <map>
#include <memory>
#include <thread>

// EM_SETCUEBANNER 原定义在 commctrl 头文件；本地定义以彻底去掉
// commctrl 子类化 API 依赖，搜索框子类化改用
// SetWindowLongPtrW(GWLP_WNDPROC) + CallWindowProcW 实现。
#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#endif
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h> // ITaskbarList3 任务栏进度/缩略图按钮（W5）
#include <string>
#include <utility>

#include "audio/EqSettings.h"
#include "audio/FfmpegDecoder.h" // 属性面板读标签
#include "platform/Text.h"

// 版本号由 CMake 按 PROJECT_VERSION 注入（W6 定版 1.0.0），
// 与 exe 版本资源同源，改版本只改 CMakeLists.txt 一处。
#ifndef JT_PLAYER_VERSION
#define JT_PLAYER_VERSION "dev"
#endif
#define JT_WIDEN2(x) L##x
#define JT_WIDEN(x) JT_WIDEN2(x)

namespace {
constexpr wchar_t kWindowClass[] = L"JTPlayerWin32Main";
constexpr UINT_PTR kTickTimerId = 1;
constexpr UINT kTickIntervalMs = 50; // 20fps：仪表刷新节拍
constexpr int kSearchEditId = 1001;
// 波形扫描完成/状态变化：扫描线程只 PostMessage，UI 线程再读结果
constexpr UINT kWaveformReadyMsg = WM_APP + 1;
constexpr int kSpectrumBands = 32;
// W5 系统集成常量
constexpr UINT kTrayMsg = WM_APP + 2;
constexpr UINT kOnlineEventMsg = WM_APP + 3; // 在线搜索/试听/下载后台结果
constexpr UINT kCoverReadyMsg = WM_APP + 4; // 封面后台解码完成（P1-2）
constexpr UINT kUpdateEventMsg = WM_APP + 5; // 在线更新后台结果
constexpr int kPanelEditId = 1002;
constexpr UINT kTrayIconId = 1;
constexpr ULONG_PTR kCopyDataMagic = 0x4A54504C; // 'JTPL' 单实例转发标记
constexpr wchar_t kSingleMutexName[] = L"Local\\JTPlayerWin32.SingleInstance";
enum TrayMenuId {
    kMenuPlayPause = 4001,
    kMenuPrevious,
    kMenuNext,
    kMenuShow,
    kMenuCloseToTray,
    kMenuExit,
};
enum MediaHotKeyId {
    kHotKeyPlayPause = 1,
    kHotKeyPrevious,
    kHotKeyNext,
    kHotKeyStop,
};
// 应用图标：exe 资源 ID 1（耳朵声波 .ico），窗口/任务栏/托盘与
// Explorer 里打包程序图标同一个；资源缺失时回退 makeGlyphIcon。
HICON loadAppIcon(int sizePx)
{
    return static_cast<HICON>(::LoadImageW(
        ::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
        sizePx, sizePx, LR_DEFAULTCOLOR));
}

// makeGlyphIcon 的 kind
enum GlyphKind {
    kGlyphTray = 0, // accent 圆盘 + 播放三角
    kGlyphPrevious,
    kGlyphPlay,
    kGlyphPause,
    kGlyphNext,
};

// 在线后台事件：工作线程 new 后 PostMessage，UI 线程处理并 delete
struct OnlineEvent {
    enum Kind {
        SearchDone,
        PreviewResolved,
        DownloadProgress,
        DownloadDone,
        SourceImportDone,
        PlaylistImportDone,
        SourceUpdateDone,
    } kind = SearchDone;
    int generation = 0;
    int index = -1;      // 结果序号
    int qualityPos = 0;  // 降级链位置
    int percent = -1;    // 下载进度
    int bitDepth = 0;    // 下载完成 FLAC 实际位深
    std::string quality; // PreviewResolved 的取链音质（缓存用）
    online::SearchResult search;
    online::PlaylistResult playlist; // 歌单导入结果
    bool ok = false;
    std::wstring url;    // 试听直链
    std::wstring text;   // 错误/提示/下载完成路径
};

std::wstring qualityLabel(const std::string &q)
{
    if (q == "flac24bit") return L"FLAC 24bit";
    if (q == "flac") return L"FLAC";
    if (q == "320k") return L"320K";
    if (q == "128k") return L"128K";
    return std::wstring(q.begin(), q.end());
}

// 在线更新后台事件：工作线程 new 后 PostMessage，UI 线程处理并 delete
struct UpdateEvent {
    enum Kind {
        Checked,    // 查 Release 完成
        Progress,   // 下载进度
        Staged,     // 下载+解压暂存完成
        Applied,    // 文件替换完成（成功则重启）
    } kind = Checked;
    int percent = -1;
    updater::ReleaseInfo release;
    updater::StageResult stage;
    bool ok = false;
    std::wstring text;
};

D2D1_COLOR_F toD2D(const theme::Color &c, float alpha = 1.0f)
{
    return D2D1::ColorF(c.rf(), c.gf(), c.bf(),
                        c.af() * std::clamp(alpha, 0.0f, 1.0f));
}

float rectWidth(const D2D1_RECT_F &r) { return std::max(0.0f, r.right - r.left); }
float rectHeight(const D2D1_RECT_F &r) { return std::max(0.0f, r.bottom - r.top); }
bool contains(const D2D1_RECT_F &r, float x, float y)
{
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}
D2D1_RECT_F insetRect(D2D1_RECT_F r, float dx, float dy)
{
    r.left += dx;
    r.right -= dx;
    r.top += dy;
    r.bottom -= dy;
    if (r.right < r.left)
        r.right = r.left;
    if (r.bottom < r.top)
        r.bottom = r.top;
    return r;
}

std::wstring formatTime(double seconds)
{
    if (!(seconds > 0.0) || !std::isfinite(seconds))
        return L"--:--";
    const int total = static_cast<int>(std::llround(seconds));
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%d:%02d", total / 60, total % 60);
    return buf;
}

std::wstring upperAscii(std::wstring s)
{
    for (wchar_t &c : s) {
        if (c >= L'a' && c <= L'z')
            c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    return s;
}

std::wstring joinDisplay(const std::wstring &a, const std::wstring &b,
                         const wchar_t *sep)
{
    if (a.empty())
        return b;
    if (b.empty())
        return a;
    return a + sep + b;
}
} // namespace

JTApp::~JTApp()
{
    if (m_searchFont)
        DeleteObject(m_searchFont);
    if (m_searchBrush)
        DeleteObject(m_searchBrush);
    if (m_trayIcon)
        ::DestroyIcon(m_trayIcon);
    for (HICON icon : m_thumbIcons) {
        if (icon)
            ::DestroyIcon(icon);
    }
    if (m_thumbImages)
        ::ImageList_Destroy(static_cast<HIMAGELIST>(m_thumbImages));
    if (m_singleMutex)
        ::CloseHandle(m_singleMutex);
}

int JTApp::run(HINSTANCE instance, int showCmd)
{
    m_instance = instance;
    // W5 单实例：互斥体判重，第二个实例把命令行文件转发给已有实例
    // （WM_COPYDATA）并唤醒其窗口后退出；转发失败（已有实例异常）时
    // 继续正常启动，避免双击文件打不开。
    std::vector<std::wstring> commandPaths;
    bool updatedRestart = false; // 在线更新后新版拉起：等旧进程退出
    {
        int argc = 0;
        LPWSTR *argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; ++i) {
                if (std::wstring(argv[i]) == L"--jt-updated")
                    updatedRestart = true;
                else
                    commandPaths.emplace_back(argv[i]);
            }
            ::LocalFree(argv);
        }
    }
    m_singleMutex = ::CreateMutexW(nullptr, FALSE, kSingleMutexName);
    if (m_singleMutex && ::GetLastError() == ERROR_ALREADY_EXISTS) {
        if (updatedRestart) {
            // 旧进程正在退出：等它释放互斥体再接管，不转发不退出；
            // 超时（旧进程卡死）则继续正常启动，避免更新后打不开
            for (int i = 0; i < 50; ++i) {
                ::CloseHandle(m_singleMutex);
                ::Sleep(200);
                m_singleMutex =
                    ::CreateMutexW(nullptr, FALSE, kSingleMutexName);
                if (!m_singleMutex ||
                    ::GetLastError() != ERROR_ALREADY_EXISTS)
                    break;
            }
        } else if (forwardToExistingInstance(commandPaths)) {
            return 0;
        }
    }
    // 清理上次在线更新遗留的旧文件备份（运行中删不掉的那批）
    updater::cleanupOldFiles(exeDir());
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    wchar_t exePath[MAX_PATH] = {};
    if (::GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::wstring dir(exePath);
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            theme::loadFromFile(m_theme, dir.substr(0, slash) + L"\\skins\\default.json");
    }

    if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                   __uuidof(ID2D1Factory), nullptr,
                                   reinterpret_cast<void **>(m_d2dFactory.GetAddressOf()))))
        return 1;
    if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                   __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(m_dwriteFactory.GetAddressOf()))))
        return 1;
    // WIC 只用于封面解码；失败时界面仍可运行，只是无封面背景。
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&m_wicFactory));

    AppController::Events controllerEvents;
    controllerEvents.onCurrentChanged = [this] {
        m_coverKey.clear();
        const int row = m_controller.playlist()->currentRow();
        if (row >= 0) {
            m_focusRow = row;
            m_anchorRow = row;
            m_selectedRows.clear();
            if (!m_controller.playlist()->isCategoryRow(row))
                m_selectedRows.insert(row);
            ensureRowVisible(row);
        }
        invalidate();
    };
    controllerEvents.onRepeatModeChanged = [this] { invalidate(); };
    controllerEvents.onSettingsChanged = [this] {
        m_formatsDirty = true;
        invalidate();
    };
    m_controller.setEvents(std::move(controllerEvents));

    // 波形扫描事件可能在扫描线程触发：只投递消息，绝不直接碰 UI。
    WaveformScanner::Events waveEvents;
    waveEvents.onPeaksChanged = [this] {
        if (m_hwnd)
            ::PostMessageW(m_hwnd, kWaveformReadyMsg, 0, 0);
    };
    waveEvents.onScanningChanged = [this] {
        if (m_hwnd)
            ::PostMessageW(m_hwnd, kWaveformReadyMsg, 1, 0);
    };
    m_waveScanner.setEvents(std::move(waveEvents));

    LyricsModel::Events lyricsEvents;
    lyricsEvents.onLyricsChanged = [this] {
        m_lyricsDisplayIndex = m_controller.lyrics()->currentIndex();
        invalidate();
    };
    lyricsEvents.onCurrentChanged = [this] { invalidate(); };
    m_controller.lyrics()->setEvents(std::move(lyricsEvents));

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    // 不带 CS_HREDRAW/CS_VREDRAW：尺寸变化时系统会全窗失效，
    // 拖动缩放每一步都整窗重绘+呈现，闪烁且费电；applyResize
    // 已主动 invalidate，够用。
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &JTApp::wndProc;
    wc.hInstance = instance;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    m_trayIcon = loadAppIcon(32); // 任务栏/Alt-Tab/托盘共用，与 exe 图标一致
    if (!m_trayIcon)
        m_trayIcon = makeGlyphIcon(kGlyphTray, 32);
    wc.hIcon = m_trayIcon;
    wc.hIconSm = m_trayIcon;
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClass;
    if (!::RegisterClassExW(&wc))
        return 1;

    const UINT systemDpi = GetDpiForSystem();
    m_dpiScale = systemDpi > 0 ? systemDpi / 96.0f : 1.0f;
    // WS_CLIPCHILDREN：父窗绘制不进入子窗（搜索 EDIT）区域，
    // 否则 D2D 全窗重绘会把 EDIT 文字整块涂掉且不使其失效，
    // 输入的字符被盖住、只剩光标闪烁。
    m_hwnd = ::CreateWindowExW(WS_EX_ACCEPTFILES, kWindowClass, L"JT Player",
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT,
                             static_cast<int>(1440 * m_dpiScale),
                             static_cast<int>(860 * m_dpiScale),
                             nullptr, nullptr, instance, this);
    if (!m_hwnd)
        return 1;
    // 去掉原生标题栏：保留 WS_OVERLAPPEDWINDOW（贴边吸附/最大化/任务栏
    // 行为不变），WM_NCCALCSIZE 把客户区扩到整个窗口，顶栏自绘按钮。
    applyFrameStyle();
    ::SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);

    const UINT windowDpi = ::GetDpiForWindow(m_hwnd);
    if (windowDpi > 0)
        m_dpiScale = windowDpi / 96.0f;

    // DComp 宿主子窗：DirectComposition 视觉树压在宿主窗口的
    // 子窗口之上，若直接绑主窗，搜索/关键词/URL 三个 EDIT 子窗
    // 会被主层+浮层整块盖住（字符看不到、与 EDIT 自绘竞速屏闪），
    // 旧的 WS_CLIPCHILDREN + D2D clip 只管绘制不管合成层级。
    // 改绑这个专用子窗并置于 EDIT 下层，EDIT 作为上层兄弟正常显示。
    // 默认隐藏，仅 DComp 成功时显示；回退旧路径时隐藏免得遮挡父窗绘制。
    // STATIC 无 SS_NOTIFY 时命中透明，鼠标消息仍落到父窗。
    m_dcompHost = ::CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 10, 10,
        m_hwnd, nullptr, instance, nullptr);
    if (m_dcompHost) {
        ::SetWindowLongPtrW(
            m_dcompHost, GWLP_USERDATA,
            static_cast<LONG_PTR>(reinterpret_cast<INT_PTR>(this)));
        ::SetWindowLongPtrW(
            m_dcompHost, GWLP_WNDPROC,
            static_cast<LONG_PTR>(
                reinterpret_cast<INT_PTR>(&JTApp::dcompHostProc)));
    }
    m_searchEdit = ::CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL,
        0, 0, 10, 10, m_hwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSearchEditId)),
        instance, nullptr);
    if (m_searchEdit) {
        ::SetWindowLongPtrW(
            m_searchEdit, GWLP_USERDATA,
            static_cast<LONG_PTR>(reinterpret_cast<INT_PTR>(this)));
        m_searchEditOldProc = reinterpret_cast<WNDPROC>(static_cast<INT_PTR>(
            ::SetWindowLongPtrW(
                m_searchEdit, GWLP_WNDPROC,
                static_cast<LONG_PTR>(
                    reinterpret_cast<INT_PTR>(&JTApp::searchEditProc)))));
        ::SendMessageW(m_searchEdit, EM_SETCUEBANNER, TRUE,
                     reinterpret_cast<LPARAM>(L"搜索歌曲 / 歌手"));
    }
    // 面板输入框：在在线搜索关键词与音源 URL 导入共用，默认隐藏
    m_panelEdit = ::CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL, 0, 0, 10, 10,
        m_hwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPanelEditId)),
        instance, nullptr);
    if (m_panelEdit) {
        ::SetWindowLongPtrW(
            m_panelEdit, GWLP_USERDATA,
            static_cast<LONG_PTR>(reinterpret_cast<INT_PTR>(this)));
        ::SetWindowLongPtrW(
            m_panelEdit, GWLP_WNDPROC,
            static_cast<LONG_PTR>(
                reinterpret_cast<INT_PTR>(&JTApp::searchEditProc)));
    }
    layoutSearchEdit();
    ::DragAcceptFiles(m_hwnd, TRUE);

    m_controller.restoreState(); // 含 uiMode：猫形启动即异形
    refreshSkinList();
    if (m_controller.skinName() != L"default")
        applySkin(m_controller.skinName(), false);
    const int currentRow = m_controller.playlist()->currentRow();
    if (currentRow >= 0) {
        m_focusRow = currentRow;
        m_anchorRow = currentRow;
        m_selectedRows.clear();
        if (!m_controller.playlist()->isCategoryRow(currentRow))
            m_selectedRows.insert(currentRow);
        ensureRowVisible(currentRow);
    }
    m_lyricsDisplayIndex = m_controller.lyrics()->currentIndex();
    if (!commandPaths.empty())
        m_controller.addPathsAndPlay(commandPaths); // 双击文件打开即播
    layoutSearchEdit();
    refreshSearchEditVisibility();
    if (m_controller.uiMode() == L"cat")
        resizeForUiMode(true); // 猫形启动即方正尺寸，经典尺寸另记
    applyWindowRegion();

    ::ShowWindow(m_hwnd, showCmd);
    ::UpdateWindow(m_hwnd);
    ::SetFocus(m_hwnd);
    ::SetTimer(m_hwnd, kTickTimerId, kTickIntervalMs, nullptr);
    // W5：托盘常驻、媒体键、任务栏（TaskbarButtonCreated 后补按钮）
    m_taskbarCreatedMsg = ::RegisterWindowMessageW(L"TaskbarButtonCreated");
    m_explorerRestartMsg = ::RegisterWindowMessageW(L"TaskbarCreated");
    setupTray();
    registerMediaKeys();
    setupTaskbar();

    MSG msg = {};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    if (SUCCEEDED(comHr))
        CoUninitialize();
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK JTApp::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    JTApp *self = nullptr;
    if (msg == WM_NCCREATE) {
        auto *cs = reinterpret_cast<CREATESTRUCTW *>(lp);
        self = static_cast<JTApp *>(cs->lpCreateParams);
        ::SetWindowLongPtrW(
            hwnd, GWLP_USERDATA,
            static_cast<LONG_PTR>(reinterpret_cast<INT_PTR>(self)));
    } else {
        self = reinterpret_cast<JTApp *>(static_cast<INT_PTR>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    }
    if (self)
        return self->handleMessage(hwnd, msg, wp, lp);
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK JTApp::searchEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    auto *self = reinterpret_cast<JTApp *>(static_cast<INT_PTR>(
        ::GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    if (self)
        return self->handleSearchMessage(hwnd, msg, wp, lp);
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK JTApp::dcompHostProc(HWND hwnd, UINT msg, WPARAM wp,
                                      LPARAM lp)
{
    // DComp 宿主是 STATIC 子窗：默认过程在 WM_ERASEBKGND 刷
    // COLOR_WINDOW 白底。拖动缩放时交换链还没跟上新尺寸，露出的
    // 宿主区域就是一圈白闪。改刷主题背景色，露出来也与界面同色。
    // 命中必须穿透：STATIC 无 SS_NOTIFY 时默认过程对 WM_NCHITTEST
    // 返回 HTTRANSPARENT，鼠标落到父窗；子类化后若走 DefWindowProc
    // 会返回 HTCLIENT，铺满客户区的宿主就把主界面所有点击全吞了
    // （v1.0.11 起控件点不动即此因，EDIT 在宿主上层不受影响）。
    if (msg == WM_NCHITTEST)
        return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) {
        auto *self = reinterpret_cast<JTApp *>(static_cast<INT_PTR>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
        RECT rc = {};
        ::GetClientRect(hwnd, &rc);
        const theme::Color bg = self ? self->m_theme.colors.bg
                                     : theme::Color{24, 26, 32, 255};
        HBRUSH brush = ::CreateSolidBrush(RGB(bg.r, bg.g, bg.b));
        if (brush) {
            ::FillRect(reinterpret_cast<HDC>(wp), &rc, brush);
            ::DeleteObject(brush);
        }
        return 1;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps = {};
        ::BeginPaint(hwnd, &ps);
        ::EndPaint(hwnd, &ps);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT JTApp::handleSearchMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCDESTROY && m_searchEditOldProc) {
        // 恢复原窗口过程，避免 EDIT 销毁后残留子类化指针。
        WNDPROC oldProc = m_searchEditOldProc;
        m_searchEditOldProc = nullptr;
        ::SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC,
            static_cast<LONG_PTR>(reinterpret_cast<INT_PTR>(oldProc)));
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return ::CallWindowProcW(oldProc, hwnd, msg, wp, lp);
    }
    if (msg == WM_KEYDOWN && hwnd == m_panelEdit &&
        m_overlay == Overlay::Prompt) {
        if (wp == VK_RETURN)
            confirmPrompt();
        else if (wp == VK_ESCAPE) {
            closeOverlay();
            ::SetFocus(m_hwnd);
        }
        return 0;
    }
    if (msg == WM_KEYDOWN && hwnd == m_panelEdit) {
        if (wp == VK_RETURN) {
            if (m_panel == Panel::OnlineSearch)
                doOnlineSearch(1);
            else if (m_panel == Panel::Settings && m_urlImportMode)
                importSourceFromUrl();
            return 0;
        }
        if (wp == VK_ESCAPE) {
            closePanel();
            ::SetFocus(m_hwnd);
            return 0;
        }
    }
    if (msg == WM_KEYDOWN) {
        if (wp == VK_ESCAPE) {
            ::SetWindowTextW(hwnd, L"");
            m_controller.playlist()->setFilter(L"");
            m_selectedRows.clear();
            m_focusRow = -1;
            m_anchorRow = -1;
            m_listScrollY = 0.0;
            ::SetFocus(m_hwnd);
            invalidate();
            return 0;
        }
        if (wp == VK_RETURN) {
            {
                const int first = m_controller.playlist()->firstTrackRow();
                if (first >= 0) {
                    selectRow(first, false, false);
                    m_controller.playAtRow(first);
                }
            }
            ::SetFocus(m_hwnd);
            return 0;
        }
        if (wp == VK_DOWN) {
            ::SetFocus(m_hwnd);
            if (m_controller.playlist()->firstTrackRow() >= 0)
                selectRow(m_controller.playlist()->firstTrackRow(),
                          false, false);
            invalidate();
            return 0;
        }
    }
    if (m_searchEditOldProc)
        return ::CallWindowProcW(m_searchEditOldProc, hwnd, msg, wp, lp);
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void JTApp::invalidate() const
{
    if (m_hwnd)
        ::InvalidateRect(m_hwnd, nullptr, FALSE);
}

void JTApp::invalidateRect(const D2D1_RECT_F &rect) const
{
    if (!m_hwnd || rectWidth(rect) <= 0.0f || rectHeight(rect) <= 0.0f)
        return;
    RECT rc = {static_cast<LONG>(std::floor(rect.left)) - 2,
               static_cast<LONG>(std::floor(rect.top)) - 2,
               static_cast<LONG>(std::ceil(rect.right)) + 2,
               static_cast<LONG>(std::ceil(rect.bottom)) + 2};
    ::InvalidateRect(m_hwnd, &rc, FALSE);
}

void JTApp::applyFrameStyle()
{
    if (!m_hwnd)
        return;
    // 猫形异形（region 裁剪）时 DWM 仍按窗口矩形画边框/阴影，
    // 猫头外会剩一圈透明四边形外框。异形时撤掉帧延伸、边框色
    // 与圆角并禁用非客户区渲染；经典/最大化/面板（矩形）恢复。
    const bool shaped = catModeActive() && m_panel == Panel::None &&
                        m_overlay == Overlay::None;
    if (m_frameShapedState == (shaped ? 1 : 0))
        return; // 状态没变不重复调 DWM（缩放时 applyWindowRegion 高频）
    m_frameShapedState = shaped ? 1 : 0;
    // 顶部延伸 1px 帧：保留 DWM 投影（无边框窗口没这步就没有阴影）
    const MARGINS margins = shaped ? MARGINS{0, 0, 0, 0}
                                   : MARGINS{0, 0, 1, 0};
    ::DwmExtendFrameIntoClientArea(m_hwnd, &margins);
    // Win11 圆角（旧系统忽略失败）：异形时不圆角
    const DWORD cornerPreference = shaped ? 1 : 2; // DONOTROUND / ROUND
    ::DwmSetWindowAttribute(m_hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */,
                            &cornerPreference, sizeof(cornerPreference));
    // Win11 边框色：异形时无边框，矩形时恢复系统默认
    const DWORD borderColor = shaped ? 0xFFFFFFFEu /* DWMWA_COLOR_NONE */
                                     : 0xFFFFFFFFu /* DWMWA_COLOR_DEFAULT */;
    ::DwmSetWindowAttribute(m_hwnd, 34 /* DWMWA_BORDER_COLOR */,
                            &borderColor, sizeof(borderColor));
    // 非客户区渲染（边框/阴影来源）：异形时禁用，矩形时跟随窗口样式
    const DWORD ncPolicy = shaped ? 1 : 0; // DWMNCRP_DISABLED / USEWINDOWSTYLE
    ::DwmSetWindowAttribute(m_hwnd, 2 /* DWMWA_NCRENDERING_POLICY */,
                            &ncPolicy, sizeof(ncPolicy));
}

LRESULT JTApp::hitTestFrame(HWND hwnd, LPARAM lp)
{
    POINT pt = {static_cast<short>(LOWORD(lp)),
                static_cast<short>(HIWORD(lp))};
    ::ScreenToClient(hwnd, &pt);
    const float x = static_cast<float>(pt.x);
    const float y = static_cast<float>(pt.y);
    const Layout layout = computeLayout();

    if (catModeActive()) {
        // 猫形命中：面板/浮层打开时已恢复矩形，整窗客户区（缩放走边框）
        const float border = std::max(dip(8.0), 8.0f);
        const bool left = x < border;
        const bool right = x >= layout.client.right - border;
        const bool top = y < border;
        const bool bottom = y >= layout.client.bottom - border;
        if (m_panel != Panel::None || m_overlay != Overlay::None) {
            if (top && left) return HTTOPLEFT;
            if (top && right) return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
            return HTCLIENT;
        }
        // 按钮/歌词/进度/音量/频谱为客户区，其余脸部空白拖动窗口
        const std::vector<Button> buttons = buildButtons(layout);
        for (const Button &button : buttons) {
            if (contains(button.rect, x, y))
                return HTCLIENT;
        }
        if (contains(layout.lyricsStage, x, y) ||
            contains(layout.waveform, x, y) ||
            contains(insetRect(layout.volumeTrack, 0.0f, -dip(12.0)), x, y) ||
            contains(layout.spectrum, x, y))
            return HTCLIENT;
        // 边缘缩放：贴窗边且在脸/耳轮廓内（region 外系统不投递命中）
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
        return HTCAPTION; // 脸部空白：拖动/双击最大化走系统
    }

    // 标题栏按钮优先于缩放边（右上角归关闭按钮，与原生一致）
    if (y < layout.topBar.bottom &&
        x >= layout.topBar.right - dip(46.0) * 3.0f)
        return HTCLIENT;
    if (!::IsZoomed(hwnd)) {
        const float border = std::max(dip(6.0), 6.0f);
        const bool left = x < border;
        const bool right = x >= layout.client.right - border;
        const bool top = y < border;
        const bool bottom = y >= layout.client.bottom - border;
        if (top && left)
            return HTTOPLEFT;
        if (top && right)
            return HTTOPRIGHT;
        if (bottom && left)
            return HTBOTTOMLEFT;
        if (bottom && right)
            return HTBOTTOMRIGHT;
        if (left)
            return HTLEFT;
        if (right)
            return HTRIGHT;
        if (top)
            return HTTOP;
        if (bottom)
            return HTBOTTOM;
    }
    // 顶栏空白区 = 标题栏：系统负责拖动、贴边吸附、双击最大化/还原
    if (contains(layout.topBar, x, y))
        return HTCAPTION;
    // 底栏空白区（按键/音量条除外）同样可拖动窗口
    if (contains(layout.bottomBar, x, y)) {
        if (contains(insetRect(layout.volumeTrack, 0.0f, -dip(12.0)), x, y))
            return HTCLIENT;
        for (const Button &button : buildButtons(layout)) {
            if (contains(button.rect, x, y))
                return HTCLIENT;
        }
        return HTCAPTION;
    }
    return HTCLIENT;
}

void JTApp::showNotice(const std::wstring &text)
{
    m_notice = text;
    m_noticeUntil = GetTickCount64() + 2200;
    invalidate();
}

bool JTApp::catModeActive() const
{
    // 最大化时恢复矩形+经典布局（全屏猫头四角漏桌面），还原后回猫形
    return m_controller.uiMode() == L"cat" &&
           !(m_hwnd && ::IsZoomed(m_hwnd));
}

JTApp::Layout JTApp::computeCatLayout(float width, float height) const
{
    // 大猫脸布局：脸椭圆按高度限宽（宽高比 <= 1.22，接近圆脸），
    // 窗口再宽脸也居中不变扁；所有控件按脸矩形比例排，不按窗宽，
    // 保证不被异形 region 裁。经典字段复用映射（lyricsStage/
    // waveform/spectrum/volumeTrack/rightMeters/bottomBar），既有
    // 命中/拖动/20fps 局部重绘逻辑不改；列表/搜索字段留空禁用。
    Layout layout;
    layout.client = D2D1::RectF(0.0f, 0.0f, width, height);
    const float W = width;
    const float H = height;
    const float faceH = H * 0.88f;
    const float faceW = std::min(W * 0.94f, faceH * 1.22f);
    const float faceL = (W - faceW) * 0.5f;
    const float faceT = H * 0.11f;
    layout.catFace = D2D1::RectF(faceL, faceT, faceL + faceW, faceT + faceH);
    auto fx = [&](float t) { return faceL + faceW * t; };
    auto fy = [&](float t) { return faceT + faceH * t; };
    // 双耳：底边两点都落在脸椭圆内（与脸大面积重叠），
    // 绘制时脸盖住耳根、region 并集无缝，不脱离。
    layout.catEarLeft = {D2D1::Point2F(fx(0.05f), fy(0.24f)),
                         D2D1::Point2F(fx(0.19f), H * 0.012f),
                         D2D1::Point2F(fx(0.44f), fy(0.10f))};
    layout.catEarRight = {D2D1::Point2F(fx(0.95f), fy(0.24f)),
                          D2D1::Point2F(fx(0.81f), H * 0.012f),
                          D2D1::Point2F(fx(0.56f), fy(0.10f))};
    // 双眼加高：眼高 0.26 脸高，刻度不挤
    const float eyeW = faceW * 0.38f;
    const float eyeH = faceH * 0.26f;
    layout.catEyeLeft = D2D1::RectF(fx(0.27f) - eyeW * 0.5f,
                                    fy(0.30f) - eyeH * 0.5f,
                                    fx(0.27f) + eyeW * 0.5f,
                                    fy(0.30f) + eyeH * 0.5f);
    layout.catEyeRight = D2D1::RectF(fx(0.73f) - eyeW * 0.5f,
                                     fy(0.30f) - eyeH * 0.5f,
                                     fx(0.73f) + eyeW * 0.5f,
                                     fy(0.30f) + eyeH * 0.5f);
    layout.rightMeters = D2D1::RectF(layout.catEyeLeft.left, layout.catEyeLeft.top,
                                     layout.catEyeRight.right, layout.catEyeRight.bottom);
    layout.lyricsStage = D2D1::RectF(fx(0.24f), fy(0.455f), fx(0.76f), fy(0.615f));
    layout.center = layout.lyricsStage;
    // 胡须区：横贯下脸的频谱带（两侧胡须线绘制时叠加），端点在脸内
    layout.spectrum = D2D1::RectF(fx(0.15f), fy(0.63f), fx(0.85f), fy(0.705f));
    layout.catNose = D2D1::Point2F(fx(0.5f), fy(0.73f));
    // 嘴巴控制区 + 下巴进度（收进脸内，约 0.26..0.74 窗宽，
    // 时间标签在条上方，拖动圆点不被下巴弧裁）
    layout.bottomBar = D2D1::RectF(fx(0.08f), fy(0.74f), fx(0.92f), fy(0.97f));
    layout.waveform = D2D1::RectF(fx(0.24f), fy(0.885f), fx(0.76f), fy(0.945f));
    layout.volumeTrack = D2D1::RectF(fx(0.72f), fy(0.815f) - dip(3.0),
                                     fx(0.875f), fy(0.815f) + dip(3.0));
    layout.topBar = D2D1::RectF(0.0f, 0.0f, W, H * 0.20f); // 耳区（失效重绘用）
    return layout;
}

void JTApp::applyWindowRegion()
{
    if (!m_hwnd)
        return;
    applyFrameStyle(); // 异形/矩形切换时同步 DWM 边框/阴影（内部有缓存）
    const bool shaped = catModeActive() && m_panel == Panel::None &&
                        m_overlay == Overlay::None;
    if (!shaped) {
        ::SetWindowRgn(m_hwnd, nullptr, TRUE); // 矩形（经典/最大化/面板）
        return;
    }
    RECT rc = {};
    ::GetWindowRect(m_hwnd, &rc);
    const float W = static_cast<float>(rc.right - rc.left);
    const float H = static_cast<float>(rc.bottom - rc.top);
    if (W <= 0.0f || H <= 0.0f)
        return;
    const Layout cat = computeCatLayout(W, H);
    RECT face = {static_cast<LONG>(cat.catFace.left),
                 static_cast<LONG>(cat.catFace.top),
                 static_cast<LONG>(cat.catFace.right),
                 static_cast<LONG>(cat.catFace.bottom)};
    HRGN region = ::CreateEllipticRgnIndirect(&face);
    auto addEar = [&](const std::array<D2D1_POINT_2F, 3> &ear) {
        POINT pts[3];
        for (int i = 0; i < 3; ++i) {
            pts[i].x = static_cast<LONG>(ear[i].x);
            pts[i].y = static_cast<LONG>(ear[i].y);
        }
        HRGN earRgn = ::CreatePolygonRgn(pts, 3, WINDING);
        if (region && earRgn)
            ::CombineRgn(region, region, earRgn, RGN_OR);
        if (earRgn)
            ::DeleteObject(earRgn);
    };
    addEar(cat.catEarLeft);
    addEar(cat.catEarRight);
    if (region)
        ::SetWindowRgn(m_hwnd, region, TRUE); // 系统接管 region 所有权
    else
        ::SetWindowRgn(m_hwnd, nullptr, TRUE);
}

void JTApp::refreshSearchEditVisibility()
{
    if (!m_searchEdit)
        return;
    const bool show = !catModeActive() && m_panel == Panel::None &&
                      m_overlay == Overlay::None;
    ::ShowWindow(m_searchEdit, show ? SW_SHOW : SW_HIDE);
    if (show)
        layoutSearchEdit();
}

void JTApp::resizeForUiMode(bool cat)
{
    // 经典/猫形窗口尺寸分别记忆（会话内）：切猫形用更方正的
    // 1100x900 默认（脸宽高比约 1.22），切回经典恢复原尺寸；
    // 最大化时不改尺寸（最大化本就经典布局）。
    if (!m_hwnd || ::IsZoomed(m_hwnd))
        return;
    RECT rc = {};
    ::GetWindowRect(m_hwnd, &rc);
    SIZE &from = cat ? m_classicWindowSize : m_catWindowSize;
    SIZE &to = cat ? m_catWindowSize : m_classicWindowSize;
    from = {rc.right - rc.left, rc.bottom - rc.top};
    if (to.cx <= 0 || to.cy <= 0)
        to = cat ? SIZE{static_cast<LONG>(1100 * m_dpiScale),
                        static_cast<LONG>(900 * m_dpiScale)}
                 : SIZE{static_cast<LONG>(1440 * m_dpiScale),
                        static_cast<LONG>(860 * m_dpiScale)};
    // 保持窗口中心，钳进当前显示器工作区
    int x = rc.left + (from.cx - to.cx) / 2;
    int y = rc.top + (from.cy - to.cy) / 2;
    HMONITOR monitor = ::MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (monitor && ::GetMonitorInfoW(monitor, &info)) {
        const RECT work = info.rcWork;
        to.cx = std::min<LONG>(to.cx, work.right - work.left);
        to.cy = std::min<LONG>(to.cy, work.bottom - work.top);
        x = std::clamp(x, static_cast<int>(work.left),
                       static_cast<int>(work.right - to.cx));
        y = std::clamp(y, static_cast<int>(work.top),
                       static_cast<int>(work.bottom - to.cy));
    }
    ::SetWindowPos(m_hwnd, nullptr, x, y, to.cx, to.cy,
                   SWP_NOZORDER | SWP_NOACTIVATE);
}

void JTApp::applyUiMode(const std::wstring &mode)
{
    m_controller.setUiMode(mode); // 落盘 state.json uiMode
    resizeForUiMode(mode == L"cat");
    m_layout = computeLayout();
    m_buttons = buildButtons(m_layout);
    refreshSearchEditVisibility();
    applyWindowRegion(); // 面板开着时保持矩形，关面板后恢复猫形
    invalidate();
}

JTApp::Layout JTApp::computeLayout() const
{
    Layout layout;
    RECT rc = {};
    if (m_hwnd)
        ::GetClientRect(m_hwnd, &rc);
    const float width = static_cast<float>(rc.right - rc.left);
    const float height = static_cast<float>(rc.bottom - rc.top);
    if (catModeActive())
        return computeCatLayout(width, height);
    // 等比例缩放系数：以设计基准 1440x860 DIP 为 1.0，取宽高
    // 两向比例较小者，钳制 0.9–1.5 并量化到 0.02，避免拖动
    // 缩放时字号/布局每像素抖动重建。最大化 1080p 约 1.20，
    // 最小窗 1024x640 为 0.9。
    if (width > 0.0f && height > 0.0f && m_dpiScale > 0.0f) {
        const float raw = std::min(width / m_dpiScale / 1440.0f,
                                   height / m_dpiScale / 860.0f);
        m_uiScale = std::round(std::clamp(raw, 0.9f, 1.5f) * 50.0f) / 50.0f;
    }
    layout.client = D2D1::RectF(0.0f, 0.0f, width, height);

    const float spacing = dip(m_theme.metrics.spacing);
    const float topH = dip(m_theme.metrics.topBarHeight);
    const float bottomH = dip(m_theme.metrics.bottomBarHeight);
    float leftW = dip(m_theme.metrics.leftSidebarWidth);
    float rightW = dip(m_theme.metrics.rightSidebarWidth);
    const float minCenter = dip(380.0);
    if (leftW + rightW + minCenter + spacing * 2 > width) {
        const float available = std::max(dip(480.0), width - minCenter - spacing * 2);
        const float ratio = available / std::max(1.0f, leftW + rightW);
        leftW *= ratio;
        rightW *= ratio;
    }

    layout.topBar = D2D1::RectF(0.0f, 0.0f, width, topH);
    layout.bottomBar = D2D1::RectF(0.0f, height - bottomH, width, height);
    const float bodyTop = topH;
    const float bodyBottom = height - bottomH;
    layout.left = D2D1::RectF(0.0f, bodyTop, leftW, bodyBottom);
    layout.right = D2D1::RectF(width - rightW, bodyTop, width, bodyBottom);
    layout.center = D2D1::RectF(leftW + spacing, bodyTop,
                                width - rightW - spacing, bodyBottom);

    const float pad = dip(m_theme.metrics.padding);
    // 左栏不再放封面卡/歌名区：保留播放列表标题行，列表在其下方。
    float y = layout.left.top + pad * 0.5f;
    layout.listTitle = D2D1::RectF(layout.left.left, y, layout.left.right,
                                   y + dip(28.0));
    y = layout.listTitle.bottom + spacing * 0.5f;
    const float searchH = dip(30.0);
    const float buttonsH = dip(38.0);
    layout.listButtons = D2D1::RectF(layout.left.left + pad,
                                     layout.left.bottom - pad - buttonsH,
                                     layout.left.right - pad,
                                     layout.left.bottom - pad);
    layout.search = D2D1::RectF(layout.left.left + pad,
                                layout.listButtons.top - spacing - searchH,
                                layout.left.right - pad,
                                layout.listButtons.top - spacing);
    // 播放列表占满左侧（标题行到搜索框之间），不再放频谱。
    layout.list = D2D1::RectF(layout.left.left + pad, y,
                              layout.left.right - pad,
                              layout.search.top - spacing);

    const float meterH = dip(66.0);
    const float waveformH = dip(78.0);
    layout.waveform = D2D1::RectF(
        layout.center.left, layout.center.bottom - waveformH,
        layout.center.right, layout.center.bottom);
    layout.vuMeters = D2D1::RectF(
        layout.center.left,
        layout.waveform.top - spacing - meterH,
        layout.center.right, layout.waveform.top - spacing);
    layout.lyricsStage = D2D1::RectF(
        layout.center.left, layout.center.top, layout.center.right,
        layout.vuMeters.top - spacing);

    // 右栏高度动态分配：封面/元数据随窗高缩放并设上限（高度收低，
    // 给指针表让高），其下上下叠放 L/R 双宽幅功率表（左声道上、
    // 右声道下），再下最右下角纵向频谱。指针表按栏宽定高
    // （每只高≈宽×0.56），不再吃掉全部剩余高度被拉高；剩余空间
    // 给频谱，频谱到上限后再补封面/元数据。左栏播放列表和
    // 中间歌词区是弹性区，窗口变大主要长在它们身上。
    const float rightAvail = rectHeight(layout.right) - pad * 2.0f - spacing * 3.0f;
    float coverH = std::clamp(rightAvail * 0.18f, dip(96.0), dip(150.0));
    float metaH = std::clamp(rightAvail * 0.24f, dip(116.0), dip(185.0));
    const float restH = std::max(0.0f, rightAvail - coverH - metaH);
    const float rightInnerW = std::max(0.0f, rightW - pad * 2.0f);
    float spectrumH = restH - rightInnerW * 1.12f;
    if (spectrumH < dip(64.0))
        spectrumH = std::min(restH * 0.4f, dip(64.0)); // 窗矮时表让高保频谱
    if (spectrumH > dip(240.0)) {
        float extra = spectrumH - dip(240.0);
        spectrumH = dip(240.0);
        const float coverAdd = std::min(extra, dip(170.0) - coverH);
        if (coverAdd > 0.0f) { coverH += coverAdd; extra -= coverAdd; }
        const float metaAdd = std::min(extra, dip(215.0) - metaH);
        if (metaAdd > 0.0f) { metaH += metaAdd; extra -= metaAdd; }
        spectrumH += extra; // 仍有剩余只能给频谱（超大窗口）
    }
    const float metersH = std::max(0.0f, rightAvail - coverH - metaH - spectrumH);
    y = layout.right.top + pad;
    layout.rightCover = D2D1::RectF(layout.right.left + pad, y,
                                    layout.right.right - pad, y + coverH);
    y = layout.rightCover.bottom + spacing;
    layout.metadata = D2D1::RectF(layout.right.left + pad, y,
                                  layout.right.right - pad,
                                  std::min(layout.right.bottom - pad, y + metaH));
    layout.rightMeters = D2D1::RectF(layout.right.left + pad,
                                     layout.metadata.bottom + spacing,
                                     layout.right.right - pad,
                                     layout.metadata.bottom + spacing + metersH);
    layout.spectrum = D2D1::RectF(layout.right.left + pad,
                                  layout.rightMeters.bottom + spacing,
                                  layout.right.right - pad,
                                  layout.right.bottom - pad);

    const float volumeW = dip(150.0);
    layout.volumeTrack = D2D1::RectF(width - pad - volumeW,
                                     layout.bottomBar.top + bottomH * 0.5f - dip(3.0),
                                     width - pad,
                                     layout.bottomBar.top + bottomH * 0.5f + dip(3.0));
    return layout;
}

std::vector<JTApp::Button> JTApp::buildButtons(const Layout &layout)
{
    std::vector<Button> buttons;
    const float spacing = dip(m_theme.metrics.spacing);
    const float pad = dip(m_theme.metrics.padding);

    if (catModeActive()) {
        // 猫形按钮：左耳在线搜索 / 右耳设置 / 嘴巴播放控制 /
        // 左腮 EQ / 右脸侧最小化·关闭（竖排，无最大化，保证能关窗）
        const D2D1_RECT_F face = layout.catFace;
        const float faceW = rectWidth(face);
        const float faceH = rectHeight(face);
        const float H = rectHeight(layout.client);
        auto fx = [&](float t) { return face.left + faceW * t; };
        auto fy = [&](float t) { return face.top + faceH * t; };
        auto add = [&](ButtonId id, D2D1_RECT_F rect, std::wstring label,
                       bool active = false) {
            Button b;
            b.id = id;
            b.rect = rect;
            b.label = std::move(label);
            b.active = active;
            buttons.push_back(std::move(b));
        };
        const float earBtn = dip(54.0);
        add(ButtonId::OnlineSearch,
            D2D1::RectF(fx(0.225f) - earBtn * 0.5f, H * 0.13f - earBtn * 0.5f,
                        fx(0.225f) + earBtn * 0.5f, H * 0.13f + earBtn * 0.5f),
            L"在线搜索", m_panel == Panel::OnlineSearch);
        add(ButtonId::Gear,
            D2D1::RectF(fx(0.775f) - earBtn * 0.5f, H * 0.13f - earBtn * 0.5f,
                        fx(0.775f) + earBtn * 0.5f, H * 0.13f + earBtn * 0.5f),
            L"⚙", m_panel == Panel::Settings);
        const float mouthY = fy(0.815f);
        const float prevW = dip(52.0), playW = dip(66.0), nextW = dip(52.0);
        const float repeatW = dip(46.0);
        const float total = prevW + playW + nextW + repeatW + spacing * 3.0f;
        float x = fx(0.5f) - total * 0.5f;
        auto mouth = [&](ButtonId id, float w, std::wstring label,
                         bool active = false) {
            add(id, D2D1::RectF(x, mouthY - dip(22.0), x + w, mouthY + dip(22.0)),
                std::move(label), active);
            x += w + spacing;
        };
        mouth(ButtonId::Previous, prevW, L"上一首");
        mouth(ButtonId::PlayPause, playW,
              m_controller.player()->playing() ? L"暂停" : L"播放",
              m_controller.player()->playing());
        mouth(ButtonId::Next, nextW, L"下一首");
        std::wstring repeatLabel = L"列表循环";
        if (m_controller.repeatMode() == AppController::RepeatMode::RepeatOne)
            repeatLabel = L"单曲循环";
        else if (m_controller.repeatMode() == AppController::RepeatMode::Shuffle)
            repeatLabel = L"随机播放";
        mouth(ButtonId::Repeat, repeatW, repeatLabel,
              m_controller.repeatMode() != AppController::RepeatMode::ListLoop);
        add(ButtonId::Eq,
            D2D1::RectF(fx(0.115f), mouthY - dip(20.0), fx(0.115f) + dip(62.0),
                        mouthY + dip(20.0)),
            m_controller.player()->eqEnabled() ? L"EQ ON" : L"EQ",
            m_controller.player()->eqEnabled() || m_panel == Panel::Eq);
        const float capW = dip(38.0);
        const ButtonId capIds[] = {ButtonId::Minimize, ButtonId::Close};
        for (int i = 0; i < 2; ++i) {
            const float cy = fy(0.34f + i * 0.075f);
            add(capIds[i],
                D2D1::RectF(fx(0.905f) - capW * 0.5f, cy - capW * 0.5f,
                            fx(0.905f) + capW * 0.5f, cy + capW * 0.5f),
                L"");
        }
        return buttons;
    }

    const ButtonId listIds[] = {ButtonId::AddFiles, ButtonId::AddFolder,
                                ButtonId::DeleteSelected, ButtonId::ClearPlaylist};
    const wchar_t *listLabels[] = {L"添加", L"文件夹", L"删除", L"清空"};
    const float listButtonW =
        (rectWidth(layout.listButtons) - spacing * 3.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        Button b;
        b.id = listIds[i];
        b.label = listLabels[i];
        b.rect = D2D1::RectF(layout.listButtons.left + i * (listButtonW + spacing),
                             layout.listButtons.top,
                             layout.listButtons.left + i * (listButtonW + spacing) + listButtonW,
                             layout.listButtons.bottom);
        b.enabled = i != 2 || !m_selectedRows.empty();
        buttons.push_back(std::move(b));
    }

    const float bottomCenterY =
        (layout.bottomBar.top + layout.bottomBar.bottom) * 0.5f;
    auto bottomButton = [&](ButtonId id, float left, float width,
                            std::wstring label, bool active = false) {
        Button b;
        b.id = id;
        b.label = std::move(label);
        b.active = active;
        b.rect = D2D1::RectF(left, bottomCenterY - dip(20.0),
                             left + width, bottomCenterY + dip(20.0));
        buttons.push_back(std::move(b));
    };

    float x = pad;
    bottomButton(ButtonId::Gear, x, dip(42.0), L"⚙",
                 m_panel == Panel::Settings);
    x += dip(42.0) + spacing;
    bottomButton(ButtonId::OnlineSearch, x, dip(42.0), L"在线搜索",
                 m_panel == Panel::OnlineSearch);
    x += dip(42.0) + spacing;
    const bool vocalActive = m_controller.player()->eqEnabled() &&
        eq::presets()[std::clamp(m_controller.player()->eqPreset(), 0,
                                 static_cast<int>(eq::presets().size()) - 1)].name ==
            std::string("VOCAL");
    bottomButton(ButtonId::Vocal, x, dip(62.0), L"VOCAL", vocalActive);
    x += dip(62.0) + spacing;
    bottomButton(ButtonId::Eq, x, dip(62.0),
                 m_controller.player()->eqEnabled() ? L"EQ ON" : L"EQ",
                 m_controller.player()->eqEnabled() ||
                     m_panel == Panel::Eq);

    const float transportWidths[] = {dip(46.0), dip(58.0), dip(46.0), dip(46.0)};
    const float transportTotal = transportWidths[0] + transportWidths[1] +
        transportWidths[2] + transportWidths[3] + spacing * 3.0f;
    x = (rectWidth(layout.client) - transportTotal) * 0.5f;
    bottomButton(ButtonId::Previous, x, transportWidths[0], L"上一首");
    x += transportWidths[0] + spacing;
    bottomButton(ButtonId::PlayPause, x, transportWidths[1],
                 m_controller.player()->playing() ? L"暂停" : L"播放",
                 m_controller.player()->playing());
    x += transportWidths[1] + spacing;
    bottomButton(ButtonId::Next, x, transportWidths[2], L"下一首");
    x += transportWidths[2] + spacing;
    std::wstring repeatLabel = L"列表循环";
    if (m_controller.repeatMode() == AppController::RepeatMode::RepeatOne)
        repeatLabel = L"单曲循环";
    else if (m_controller.repeatMode() == AppController::RepeatMode::Shuffle)
        repeatLabel = L"随机播放";
    bottomButton(ButtonId::Repeat, x, transportWidths[3], repeatLabel,
                 m_controller.repeatMode() != AppController::RepeatMode::ListLoop);

    // 自绘标题栏按钮：顶栏右端三连（最小化/最大化-还原/关闭），
    // 与原生标题栏同宽 46dip，贴窗口右上角。
    const ButtonId captionIds[] = {ButtonId::Minimize, ButtonId::Maximize,
                                   ButtonId::Close};
    const float captionW = dip(46.0);
    for (int i = 0; i < 3; ++i) {
        Button b;
        b.id = captionIds[i];
        b.rect = D2D1::RectF(
            layout.topBar.right - captionW * static_cast<float>(3 - i),
            layout.topBar.top,
            layout.topBar.right - captionW * static_cast<float>(2 - i),
            layout.topBar.bottom);
        buttons.push_back(std::move(b));
    }
    return buttons;
}

bool JTApp::ensureTextFormats(bool force)
{
    if (!m_dwriteFactory)
        return false;
    if (!force && !m_formatsDirty && m_formats.baseLeft &&
        std::abs(uiScale() - m_formatsUiScale) < 0.001f)
        return true;

    auto make = [&](Microsoft::WRL::ComPtr<IDWriteTextFormat> &out,
                    const std::wstring &family, double size,
                    DWRITE_TEXT_ALIGNMENT alignment, bool bold = false) {
        out.Reset();
        HRESULT hr = m_dwriteFactory->CreateTextFormat(
            family.c_str(), nullptr,
            bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            static_cast<float>(size * m_dpiScale * uiScale()), L"zh-cn", &out);
        if (FAILED(hr) || !out)
            return false;
        out->SetTextAlignment(alignment);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trimming{};
        trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        out->SetTrimming(&trimming, nullptr);
        return true;
    };

    m_textLayoutCache.clear(); // 格式对象即将重建，旧布局全部失效
    const auto &fonts = m_theme.fonts;
    const double smallSize = std::max(10.0, fonts.baseSize - 1.0);
    const double lyrics = std::clamp(
        static_cast<double>(m_controller.lyricsFontSize()), 14.0, 60.0);
    bool ok = true;
    ok = make(m_formats.smallLeft, fonts.family, smallSize, DWRITE_TEXT_ALIGNMENT_LEADING) && ok;
    ok = make(m_formats.smallCenter, fonts.family, smallSize, DWRITE_TEXT_ALIGNMENT_CENTER) && ok;
    ok = make(m_formats.smallRight, fonts.family, smallSize, DWRITE_TEXT_ALIGNMENT_TRAILING) && ok;
    ok = make(m_formats.baseLeft, fonts.family, fonts.baseSize, DWRITE_TEXT_ALIGNMENT_LEADING) && ok;
    ok = make(m_formats.baseCenter, fonts.family, fonts.baseSize, DWRITE_TEXT_ALIGNMENT_CENTER) && ok;
    ok = make(m_formats.baseRight, fonts.family, fonts.baseSize, DWRITE_TEXT_ALIGNMENT_TRAILING) && ok;
    ok = make(m_formats.titleLeft, fonts.family, fonts.titleSize, DWRITE_TEXT_ALIGNMENT_LEADING, true) && ok;
    ok = make(m_formats.titleCenter, fonts.family, fonts.titleSize, DWRITE_TEXT_ALIGNMENT_CENTER, true) && ok;
    ok = make(m_formats.monoLeft, fonts.monoFamily, fonts.telemetrySize, DWRITE_TEXT_ALIGNMENT_LEADING) && ok;
    ok = make(m_formats.monoCenter, fonts.monoFamily, fonts.telemetrySize, DWRITE_TEXT_ALIGNMENT_CENTER) && ok;
    ok = make(m_formats.monoRight, fonts.monoFamily, fonts.telemetrySize, DWRITE_TEXT_ALIGNMENT_TRAILING) && ok;
    ok = make(m_formats.lyricsCurrent, fonts.family, lyrics, DWRITE_TEXT_ALIGNMENT_CENTER, true) && ok;
    ok = make(m_formats.lyricsNeighbor, fonts.family, std::max(13.0, lyrics * 0.72),
              DWRITE_TEXT_ALIGNMENT_CENTER) && ok;
    ok = make(m_formats.iconCenter, fonts.family, fonts.titleSize + 4.0,
              DWRITE_TEXT_ALIGNMENT_CENTER) && ok;
    m_formatsDirty = !ok;
    if (ok)
        m_formatsUiScale = uiScale();
    return ok;
}

bool JTApp::createSwapChainTargets(UINT width, UINT height)
{
    // 为主/浮层交换链各建 D2D 目标位图并绑定设备上下文。
    auto makeTarget = [&](IDXGISwapChain1 *swapChain,
                          ID2D1DeviceContext *context,
                          Microsoft::WRL::ComPtr<ID2D1Bitmap1> &out) {
        Microsoft::WRL::ComPtr<IDXGISurface> surface;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&surface))))
            return false;
        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_PREMULTIPLIED));
        out.Reset();
        if (FAILED(context->CreateBitmapFromDxgiSurface(surface.Get(), &props,
                                                        &out)))
            return false;
        context->SetTarget(out.Get());
        return true;
    };
    (void)width; (void)height;
    if (!makeTarget(m_swapChain.Get(), m_deviceContext.Get(), m_targetBitmap))
        return false;
    // 浮层位图由 ensureOverlayResources 按内容大小建，
    // 这里只管主层（缩放时浮层已先销毁）。
    return true;
}

bool JTApp::createModernResources(UINT width, UINT height)
{
    // P1-4 + P2-6：D3D11 设备 -> DXGI 合成交换链 -> D2D 1.1
    // 设备上下文；DirectComposition 根视觉含主层 + 浮层两层。
    // 任一步失败返回 false，由 createDeviceResources 回退旧路径。
    if (!m_d2dFactory1) {
        if (FAILED(m_d2dFactory.As(&m_d2dFactory1)) || !m_d2dFactory1)
            return false;
    }
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(::D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
            D3D11_SDK_VERSION, &m_d3dDevice, &featureLevel, nullptr))) {
        // 无硬件加速（远程桌面/虚拟机）时试 WARP 软件光栅，仍走现代路径
        if (FAILED(::D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0,
                D3D11_SDK_VERSION, &m_d3dDevice, &featureLevel, nullptr)))
            return false;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(m_d3dDevice.As(&dxgiDevice)))
        return false;
    // 帧延迟默认 3 会让 DXGI 排队多帧呈现；20fps 仪表只需 1，
    // 减少驱动侧排队缓冲。失败不致命。
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(dxgiDevice.As(&dxgiDevice1)) && dxgiDevice1)
        dxgiDevice1->SetMaximumFrameLatency(1);
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory;
    if (FAILED(dxgiDevice->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&dxgiFactory))))
        return false;
    m_dxgiFactory = dxgiFactory; // 浮层交换链懒创建时复用
    if (FAILED(m_d2dFactory1->CreateDevice(dxgiDevice.Get(), &m_d2dDevice)))
        return false;
    if (FAILED(m_d2dDevice->CreateDeviceContext(
            D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_deviceContext)))
        return false;

    auto makeSwapChain = [&](DXGI_ALPHA_MODE alpha,
                             Microsoft::WRL::ComPtr<IDXGISwapChain1> &out) {
        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = alpha;
        return SUCCEEDED(dxgiFactory->CreateSwapChainForComposition(
            m_d3dDevice.Get(), &desc, nullptr, &out));
    };
    if (!makeSwapChain(DXGI_ALPHA_MODE_IGNORE, m_swapChain))
        return false;

    // DirectComposition：主层 + 浮层视觉（面板/菜单独立视觉层，
    // 打开/关闭只重绘浮层，不重绘主窗）。浮层交换链不在此创建：
    // 全窗双缓冲常驻约占两块背缓冲，面板首次打开才懒建、
    // 关闭即销毁（ensure/releaseOverlayResources）。
    // DComp 失败不致命：退到交换链直绑窗口呈现（仍是 D2D 1.1
    // 路径，无浮层分离）。
    bool dcompOk = false;
    if (m_dcompHost &&
        SUCCEEDED(::DCompositionCreateDevice(
            dxgiDevice.Get(), IID_PPV_ARGS(&m_dcompDevice))) &&
        SUCCEEDED(m_dcompDevice->CreateTargetForHwnd(m_dcompHost, TRUE,
                                                     &m_dcompTarget)) &&
        SUCCEEDED(m_dcompDevice->CreateVisual(&m_rootVisual)) &&
        SUCCEEDED(m_dcompDevice->CreateVisual(&m_mainVisual)) &&
        SUCCEEDED(m_dcompDevice->CreateVisual(&m_overlayVisual))) {
        m_mainVisual->SetContent(m_swapChain.Get());
        // 浮层视觉先空着，ensureOverlayResources 时再 SetContent
        m_rootVisual->AddVisual(m_mainVisual.Get(), FALSE, nullptr);
        m_rootVisual->AddVisual(m_overlayVisual.Get(), TRUE, m_mainVisual.Get());
        m_dcompTarget->SetRoot(m_rootVisual.Get());
        dcompOk = SUCCEEDED(m_dcompDevice->Commit());
        if (dcompOk) {
            // 宿主铺满客户区并沉底，两个 EDIT 提到最上层
            ::SetWindowPos(m_dcompHost, HWND_BOTTOM, 0, 0,
                           static_cast<int>(width),
                           static_cast<int>(height),
                           SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (m_searchEdit)
                ::SetWindowPos(m_searchEdit, HWND_TOP, 0, 0, 0, 0,
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (m_panelEdit)
                ::SetWindowPos(m_panelEdit, HWND_TOP, 0, 0, 0, 0,
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    if (!dcompOk) {
        // 无 DComp：主交换链改绑窗口（需重建为 ForHwnd），浮层关闭
        m_overlaySwapChain.Reset();
        m_dcompDevice.Reset();
        m_dcompTarget.Reset();
        m_rootVisual.Reset();
        m_mainVisual.Reset();
        m_overlayVisual.Reset();
        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        m_swapChain.Reset();
        if (FAILED(dxgiFactory->CreateSwapChainForHwnd(
                m_d3dDevice.Get(), m_hwnd, &desc, nullptr, nullptr,
                &m_swapChain)))
            return false;
        dxgiFactory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER);
    }
    m_useDComp = dcompOk;
    if (!createSwapChainTargets(width, height))
        return false;
    m_renderTarget = m_deviceContext;
    if (FAILED(m_renderTarget->CreateSolidColorBrush(
            toD2D(m_theme.colors.ink), &m_brush)))
        return false;
    // 浮层交换链懒建（ensureOverlayResources），绘制复用此上下文/画刷
    m_useModern = true;
    return true;
}

bool JTApp::createDeviceResources()
{
    if (m_renderTarget)
        return true;
    RECT rc = {};
    ::GetClientRect(m_hwnd, &rc);
    const UINT width =
        static_cast<UINT>(std::max(1L, rc.right - rc.left));
    const UINT height =
        static_cast<UINT>(std::max(1L, rc.bottom - rc.top));
    // 先试现代路径（D2D 1.1 + 交换链 + DComp），失败回退旧路径
    if (createModernResources(width, height)) {
        m_coverKey.clear();
        m_coverBitmap.Reset();
        m_bgKey.clear();
        m_bgBitmap.Reset();
        return ensureTextFormats();
    }
    discardDeviceResources(); // 清掉现代路径的半成品
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> hwndTarget;
    if (FAILED(m_d2dFactory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(
                m_hwnd, D2D1::SizeU(width, height)),
            &hwndTarget)))
        return false;
    m_renderTarget = hwndTarget;
    if (FAILED(m_renderTarget->CreateSolidColorBrush(
            toD2D(m_theme.colors.ink), &m_brush)))
        return false;
    m_coverKey.clear();
    m_coverBitmap.Reset();
    return ensureTextFormats();
}

void JTApp::discardDeviceResources()
{
    // 设备丢失/重建：现代与旧路径资源全清，下次绘制重走创建
    // （现代优先，仍失败回退旧路径，不黑屏）。
    m_coverBitmap.Reset();
    m_coverKey.clear();
    m_bgBitmap.Reset();
    m_bgKey.clear();
    ++m_bgGeneration;
    m_videoBitmap.Reset();
    m_videoW = m_videoH = 0;
    m_videoFramePts = -1.0;
    ++m_coverGeneration; // 在途封面解码结果作废
    m_brush.Reset();
    m_targetBitmap.Reset();
    m_overlayBitmap.Reset();
    if (m_deviceContext)
        m_deviceContext->SetTarget(nullptr);
    m_renderTarget.Reset();
    m_deviceContext.Reset();
    m_swapChain.Reset();
    m_overlaySwapChain.Reset();
    m_d2dDevice.Reset();
    m_dxgiFactory.Reset();
    m_d3dDevice.Reset();
    m_mainVisual.Reset();
    m_overlayVisual.Reset();
    m_rootVisual.Reset();
    m_dcompTarget.Reset();
    m_dcompDevice.Reset();
    m_useModern = false;
    m_useDComp = false;
    m_overlayShown = false;
    m_overlayWidth = 0;
    m_overlayHeight = 0;
    m_drawingOverlayLayer = false;
    if (m_dcompHost)
        ::ShowWindow(m_dcompHost, SW_HIDE); // 回退旧路径时不遮父窗绘制
}

D2D1_RECT_F JTApp::searchEditRect(const Layout &layout) const
{
    return D2D1::RectF(layout.search.left + dip(8.0),
                       layout.search.top + dip(3.0),
                       layout.search.right - dip(8.0),
                       layout.search.bottom - dip(3.0));
}

void JTApp::layoutSearchEdit()
{
    if (!m_hwnd || !m_searchEdit)
        return;
    m_layout = computeLayout();
    if (catModeActive())
        ::ShowWindow(m_searchEdit, SW_HIDE); // 猫形无列表搜索框
    const D2D1_RECT_F r = searchEditRect(m_layout);
    const int x = static_cast<int>(r.left);
    const int y = static_cast<int>(r.top);
    const int w = static_cast<int>(rectWidth(r));
    const int h = static_cast<int>(rectHeight(r));
    RECT cur = {};
    ::GetWindowRect(m_searchEdit, &cur);
    ::MapWindowPoints(nullptr, m_hwnd, reinterpret_cast<POINT *>(&cur), 2);
    if (!catModeActive() &&
        (cur.left != x || cur.top != y || cur.right - cur.left != w ||
         cur.bottom - cur.top != h)) {
        // 不带 TRUE 重绘：父窗随后全窗 invalidate，子窗单独 Redraw
        ::MoveWindow(m_searchEdit, x, y, w, h, FALSE);
        ::RedrawWindow(m_searchEdit, nullptr, nullptr,
                       RDW_INVALIDATE | RDW_UPDATENOW);
    }

    // 字体/画刷只在字号/字体族/颜色变化时重建。旧实现每次 WM_SIZE
    // 都 DeleteObject+Create，拖动缩放时每秒上百次 GDI 对象 churn，
    // 且旧字体还被编辑框引用，删除可能失败造成句柄堆积。
    const int fontPx = static_cast<int>(std::llround(
        m_theme.fonts.baseSize * m_dpiScale * uiScale()));
    if (!m_searchFont || fontPx != m_searchFontPx ||
        m_theme.fonts.family != m_searchFontFamily) {
        HFONT font = CreateFontW(
            -fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
            m_theme.fonts.family.c_str());
        if (font) {
            ::SendMessageW(m_searchEdit, WM_SETFONT,
                           reinterpret_cast<WPARAM>(font), TRUE);
            if (m_panelEdit)
                ::SendMessageW(m_panelEdit, WM_SETFONT,
                               reinterpret_cast<WPARAM>(font), TRUE);
            if (m_searchFont)
                DeleteObject(m_searchFont); // 已被新字体替换后再删旧的
            m_searchFont = font;
            m_searchFontPx = fontPx;
            m_searchFontFamily = m_theme.fonts.family;
        }
    }
    const theme::Color c = m_theme.colors.panelAlt;
    const COLORREF brushColor = RGB(c.r, c.g, c.b);
    if (!m_searchBrush || brushColor != m_searchBrushColor) {
        HBRUSH brush = CreateSolidBrush(brushColor);
        if (brush) {
            if (m_searchBrush)
                DeleteObject(m_searchBrush);
            m_searchBrush = brush;
            m_searchBrushColor = brushColor;
        }
    }
}

D2D1_RECT_F JTApp::panelEditRect() const
{
    if (m_overlay == Overlay::Prompt) {
        const D2D1_RECT_F box = promptEditRect();
        return D2D1::RectF(box.left + dip(10.0), box.top + dip(6.0),
                           box.right - dip(10.0), box.bottom - dip(6.0));
    }
    const D2D1_RECT_F panel = panelRect();
    if (m_panel == Panel::OnlineSearch) {
        // 关键词框：平台页签下方，右侧留搜索按钮
        return D2D1::RectF(panel.left + dip(32.0), panel.top + dip(103.0),
                           panel.right - dip(176.0), panel.top + dip(131.0));
    }
    if (m_panel == Panel::Settings && m_settingsTab == 1 && m_urlImportMode) {
        // URL 框：导入按钮行下方，右侧留「下载并导入」按钮
        return D2D1::RectF(panel.left + dip(32.0), panel.top + dip(151.0),
                           panel.right - dip(196.0), panel.top + dip(179.0));
    }
    return D2D1::RectF(0, 0, 0, 0);
}

void JTApp::layoutPanelEdit()
{
    if (!m_hwnd || !m_panelEdit)
        return;
    const D2D1_RECT_F r = panelEditRect();
    if (rectWidth(r) <= 0.0f) {
        ::ShowWindow(m_panelEdit, SW_HIDE);
        return;
    }
    ::MoveWindow(m_panelEdit, static_cast<int>(r.left),
                 static_cast<int>(r.top), static_cast<int>(rectWidth(r)),
                 static_cast<int>(rectHeight(r)), FALSE);
    ::ShowWindow(m_panelEdit, SW_SHOW);
    ::RedrawWindow(m_panelEdit, nullptr, nullptr,
                   RDW_INVALIDATE | RDW_UPDATENOW);
    ::SendMessageW(m_panelEdit, EM_SETCUEBANNER, TRUE,
                   reinterpret_cast<LPARAM>(
                       m_overlay == Overlay::Prompt
                           ? m_promptPlaceholder.c_str()
                           : m_panel == Panel::OnlineSearch
                                 ? L"歌名 / 歌手 / 歌单链接，空=热歌Top50"
                                 : L"粘贴音源 .js 文件的 https 链接"));
}

D2D1_RECT_F JTApp::onlineListRect(const D2D1_RECT_F &panel) const
{
    return D2D1::RectF(panel.left + dip(24.0), panel.top + dip(182.0),
                       panel.right - dip(24.0), panel.bottom - dip(64.0));
}

std::wstring JTApp::panelEditText() const
{
    if (!m_panelEdit)
        return std::wstring();
    const int len = ::GetWindowTextLengthW(m_panelEdit);
    std::vector<wchar_t> buf(static_cast<size_t>(len) + 1, L'\0');
    ::GetWindowTextW(m_panelEdit, buf.data(), len + 1);
    return buf.data();
}

void JTApp::applyResize(UINT width, UINT height)
{
    m_lastResizeApplyMs = GetTickCount64();
    m_hasPendingResize = false;
    if (m_renderTarget && width > 0 && height > 0) {
        const D2D1_SIZE_U cur = m_renderTarget->GetPixelSize();
        if (cur.width != width || cur.height != height) {
            if (m_useModern && m_swapChain) {
                // 交换链缩放：先解绑目标位图再 ResizeBuffers，
                // 失败则丢弃设备资源，下次绘制重建（现代优先回退旧）
                m_deviceContext->SetTarget(nullptr);
                m_targetBitmap.Reset();
                // 浮层只建内容大小，窗口尺寸变了内容矩形也变：
                // 直接销毁，下一次绘制按新矩形懒重建，不再
                // ResizeBuffers 到全窗尺寸。
                releaseOverlayResources();
                bool ok = SUCCEEDED(m_swapChain->ResizeBuffers(
                    0, width, height, DXGI_FORMAT_UNKNOWN, 0));
                if (!ok || !createSwapChainTargets(width, height))
                    discardDeviceResources();
                else if (m_dcompDevice)
                    m_dcompDevice->Commit();
            } else if (auto *hwndTarget =
                           static_cast<ID2D1HwndRenderTarget *>(
                               m_renderTarget.Get())) {
                hwndTarget->Resize(D2D1::SizeU(width, height));
            }
        }
    }
    if (m_dcompHost && m_useDComp && width > 0 && height > 0)
        ::SetWindowPos(m_dcompHost, HWND_BOTTOM, 0, 0,
                       static_cast<int>(width), static_cast<int>(height),
                       SWP_NOACTIVATE);
    layoutSearchEdit();
    layoutPanelEdit();
    clampListScroll();
    refreshSearchEditVisibility(); // 最大化回经典显示搜索框，还原猫形隐藏
    applyWindowRegion(); // 缩放/最大化/还原后重算猫形轮廓
    invalidate();
    // 拖动缩放中同步画完这一帧再返回：否则 DWM 先按新窗口尺寸
    // 合成、交换链还是旧帧/未呈现的新缓冲，边缘露白闪一帧。
    if (m_inSizeMove)
        ::UpdateWindow(m_hwnd);
}

void JTApp::applyPendingResize()
{
    if (m_hasPendingResize)
        applyResize(m_pendingResizeW, m_pendingResizeH);
}

void JTApp::onResize(UINT width, UINT height)
{
    // 拖动缩放期间 WM_SIZE 以鼠标移动频率连发：每次都 Resize
    // render target（背缓冲整块重分配）+ 全窗重绘（歌词/列表
    // 文本布局、仪表几何全量重建），驱动与堆缓存来不及回收，
    // 内存从几十 M 瞬时涨到几百 M，松手后才回落。拖动中节流到
    // 约 30fps 应用尺寸，其余只记最新尺寸，由 50ms tick 或
    // WM_EXITSIZEMOVE 补上最终尺寸；非拖动（最大化/还原）立即应用。
    if (m_inSizeMove) {
        const ULONGLONG now = GetTickCount64();
        if (now - m_lastResizeApplyMs < 33) {
            m_pendingResizeW = width;
            m_pendingResizeH = height;
            m_hasPendingResize = true;
            return;
        }
    }
    applyResize(width, height);
}

void JTApp::onDpiChanged(UINT dpi, const RECT *suggested)
{
    if (dpi > 0)
        m_dpiScale = dpi / 96.0f;
    m_formatsDirty = true;
    if (suggested) {
        ::SetWindowPos(m_hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    layoutSearchEdit();
    layoutPanelEdit();
    clampListScroll();
    applyWindowRegion(); // DPI 变化后重算猫形轮廓
    invalidate();
}

namespace {
// 最小化/藏到托盘时把工作集还给系统（任务管理器数字立刻降；
// 恢复时按需页入）。SetProcessWorkingSetSize(-1,-1) 为官方回收法。
void trimWorkingSet()
{
    ::SetProcessWorkingSetSize(::GetCurrentProcess(),
                               static_cast<SIZE_T>(-1),
                               static_cast<SIZE_T>(-1));
}
} // namespace

namespace {
// P1-2 封面后台解码结果：工作线程 new，PostMessage 回 UI 后 delete
struct CoverResult {
    bool isBg = false; // 歌词背景轮播图（与封面共用解码回投）
    int generation = 0;
    std::wstring key;
    UINT width = 0;
    UINT height = 0;
    std::vector<BYTE> pixels; // 32bpp PBGRA，行距 width*4
};
} // namespace

void JTApp::handleCoverReady(void *resultPtr)
{
    std::unique_ptr<CoverResult> result(
        static_cast<CoverResult *>(resultPtr));
    if (!result || !m_renderTarget || result->width == 0 ||
        result->pixels.empty())
        return;
    if (result->isBg) {
        if (result->generation != m_bgGeneration ||
            result->key != m_bgKey)
            return; // 已切到下一张/清除了文件夹
    } else if (result->generation != m_coverGeneration ||
               result->key != m_coverKey) {
        return; // 切歌/换肤后旧结果丢弃
    }
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (SUCCEEDED(m_renderTarget->CreateBitmap(
            D2D1::SizeU(result->width, result->height),
            result->pixels.data(), result->width * 4, props, &bitmap))) {
        if (result->isBg)
            m_bgBitmap = bitmap;
        else
            m_coverBitmap = bitmap;
        invalidate();
    }
}

void JTApp::ensureCoverBitmap()
{
    if (!m_renderTarget || !m_wicFactory)
        return;
    PlayerEngine *player = m_controller.player();
    std::wstring key = player->currentPath() + L"|" + player->coverPath() +
        L"|" + std::to_wstring(player->coverData().size());
    if (!player->coverData().empty()) {
        key += L"|" + std::to_wstring(player->coverData().front()) +
               L"|" + std::to_wstring(player->coverData().back());
    }
    std::wstring themeBackground;
    if (player->coverData().empty() && player->coverPath().empty() &&
        !m_theme.images.background.empty()) {
        themeBackground = m_theme.images.background;
        if (!m_theme.skinDir.empty() &&
            themeBackground.find(L':') == std::wstring::npos &&
            (themeBackground.empty() || themeBackground[0] != L'\\')) {
            themeBackground = m_theme.skinDir + L"\\" + themeBackground;
        }
        key += L"|" + themeBackground;
    }
    if (key == m_coverKey)
        return;
    m_coverKey = key;
    m_coverBitmap.Reset();
    const int generation = ++m_coverGeneration;
    // 拷贝解码输入，后台线程不碰 UI 对象；WIC 在线程内自建工厂
    std::vector<BYTE> data = player->coverData();
    const std::wstring path = !player->coverPath().empty()
        ? player->coverPath() : themeBackground;
    if (data.empty() && path.empty())
        return;
    HWND hwnd = m_hwnd;
    std::thread([hwnd, generation, key, data = std::move(data), path] {
        auto *result = new CoverResult();
        result->generation = generation;
        result->key = key;
        const HRESULT comHr =
            ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                         CLSCTX_INPROC_SERVER,
                                         IID_PPV_ARGS(&wic)))) {
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            if (!data.empty()) {
                Microsoft::WRL::ComPtr<IWICStream> stream;
                if (SUCCEEDED(wic->CreateStream(&stream)) &&
                    SUCCEEDED(stream->InitializeFromMemory(
                        const_cast<BYTE *>(data.data()),
                        static_cast<DWORD>(data.size()))))
                    wic->CreateDecoderFromStream(
                        stream.Get(), nullptr,
                        WICDecodeMetadataCacheOnDemand, &decoder);
            } else if (!path.empty()) {
                wic->CreateDecoderFromFilename(
                    path.c_str(), nullptr, GENERIC_READ,
                    WICDecodeMetadataCacheOnDemand, &decoder);
            }
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (decoder && SUCCEEDED(decoder->GetFrame(0, &frame))) {
                UINT width = 0, height = 0;
                if (SUCCEEDED(frame->GetSize(&width, &height)) &&
                    width > 0 && height > 0) {
                    const UINT maxSide = 384;
                    if (width > maxSide || height > maxSide) {
                        const double ratio =
                            static_cast<double>(maxSide) /
                            static_cast<double>(std::max(width, height));
                        width = std::max(1u, static_cast<UINT>(std::llround(
                                                 width * ratio)));
                        height = std::max(1u, static_cast<UINT>(std::llround(
                                                  height * ratio)));
                    }
                    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
                    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
                    if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
                        SUCCEEDED(scaler->Initialize(
                            frame.Get(), width, height,
                            WICBitmapInterpolationModeFant)) &&
                        SUCCEEDED(wic->CreateFormatConverter(&converter)) &&
                        SUCCEEDED(converter->Initialize(
                            scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                            WICBitmapDitherTypeNone, nullptr, 0.0,
                            WICBitmapPaletteTypeCustom))) {
                        result->width = width;
                        result->height = height;
                        result->pixels.resize(
                            static_cast<size_t>(width) * height * 4);
                        if (FAILED(converter->CopyPixels(
                                nullptr, width * 4,
                                static_cast<UINT>(result->pixels.size()),
                                result->pixels.data()))) {
                            result->width = 0;
                            result->pixels.clear();
                        }
                    }
                }
            }
        }
        if (SUCCEEDED(comHr))
            ::CoUninitialize();
        if (!::PostMessageW(hwnd, kCoverReadyMsg, 0,
                            reinterpret_cast<LPARAM>(result)))
            delete result; // 窗口已销毁
    }).detach();
}

void JTApp::fillRect(const D2D1_RECT_F &rect, const theme::Color &color, float alpha)
{
    if (!m_renderTarget || !m_brush)
        return;
    m_brush->SetColor(toD2D(color, alpha));
    m_renderTarget->FillRectangle(rect, m_brush.Get());
}

void JTApp::strokeRect(const D2D1_RECT_F &rect, const theme::Color &color,
                       float width, float alpha)
{
    if (!m_renderTarget || !m_brush)
        return;
    m_brush->SetColor(toD2D(color, alpha));
    m_renderTarget->DrawRectangle(rect, m_brush.Get(), width);
}

void JTApp::fillRoundRect(const D2D1_RECT_F &rect, const theme::Color &color, float alpha)
{
    if (!m_renderTarget || !m_brush)
        return;
    m_brush->SetColor(toD2D(color, alpha));
    m_renderTarget->FillRoundedRectangle(
        D2D1::RoundedRect(rect, dip(m_theme.metrics.cornerRadius),
                          dip(m_theme.metrics.cornerRadius)),
        m_brush.Get());
}

void JTApp::strokeRoundRect(const D2D1_RECT_F &rect, const theme::Color &color,
                            float width, float alpha)
{
    if (!m_renderTarget || !m_brush)
        return;
    m_brush->SetColor(toD2D(color, alpha));
    m_renderTarget->DrawRoundedRectangle(
        D2D1::RoundedRect(rect, dip(m_theme.metrics.cornerRadius),
                          dip(m_theme.metrics.cornerRadius)),
        m_brush.Get(), width);
}

void JTApp::drawText(const std::wstring &text, const D2D1_RECT_F &rect,
                     IDWriteTextFormat *format, const theme::Color &color,
                     float alpha)
{
    if (!m_renderTarget || !m_brush || !format || text.empty())
        return;
    m_brush->SetColor(toD2D(color, alpha));
    // P1-1 文本布局缓存：列表/歌词/固定标签每帧几十段文本，
    // 现场排版改查缓存（key=文本+格式+宽高），上限淘汰最旧。
    const float w = rectWidth(rect);
    const float h = rectHeight(rect);
    if (m_dwriteFactory && w > 0.0f && h > 0.0f) {
        TextLayoutKey key;
        key.text = text;
        key.format = format;
        key.width = static_cast<int>(w * 2.0f + 0.5f);
        key.height = static_cast<int>(h * 2.0f + 0.5f);
        auto it = m_textLayoutCache.find(key);
        if (it == m_textLayoutCache.end()) {
            Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                    text.c_str(), static_cast<UINT32>(text.size()), format,
                    w, h, &layout)) && layout) {
                if (m_textLayoutCache.size() >= 256) {
                    // 淘汰最旧四分之一，避免逐条删的抖动（上限 256，
                    // 列表滚动时布局对象不无限堆积占内存）
                    uint64_t threshold = m_textLayoutClock;
                    // 找第 128 旧的 lastUse 作为阈值（近似即可）
                    uint64_t oldest = UINT64_MAX;
                    for (const auto &kv : m_textLayoutCache)
                        oldest = std::min(oldest, kv.second.lastUse);
                    threshold = oldest + (m_textLayoutClock - oldest) / 4;
                    for (auto itr = m_textLayoutCache.begin();
                         itr != m_textLayoutCache.end();) {
                        if (itr->second.lastUse <= threshold)
                            itr = m_textLayoutCache.erase(itr);
                        else
                            ++itr;
                    }
                }
                TextLayoutEntry entry;
                entry.layout = layout;
                entry.lastUse = ++m_textLayoutClock;
                it = m_textLayoutCache.emplace(std::move(key),
                                               std::move(entry)).first;
            }
        }
        if (it != m_textLayoutCache.end() && it->second.layout) {
            it->second.lastUse = ++m_textLayoutClock;
            m_renderTarget->DrawTextLayout(
                D2D1::Point2F(rect.left, rect.top), it->second.layout.Get(),
                m_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            return;
        }
    }
    m_renderTarget->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                              format, rect, m_brush.Get(),
                              D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void JTApp::drawLine(float x1, float y1, float x2, float y2,
                     const theme::Color &color, float width, float alpha)
{
    if (!m_renderTarget || !m_brush)
        return;
    m_brush->SetColor(toD2D(color, alpha));
    m_renderTarget->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2),
                             m_brush.Get(), width);
}

bool JTApp::ensureTriangleGeometries()
{
    if (m_playTriangle && m_navTriangle)
        return true;
    if (!m_d2dFactory)
        return false;
    // 单位坐标三角形，绘制时用 SetTransform 缩放/平移/镜像，
    // 避免每次重绘（拖动缩放时每帧）新建 PathGeometry。
    auto make = [&](Microsoft::WRL::ComPtr<ID2D1PathGeometry> &out,
                    float x0, float x1) {
        if (out)
            return true;
        if (FAILED(m_d2dFactory->CreatePathGeometry(&out)))
            return false;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(out->Open(&sink))) {
            out.Reset();
            return false;
        }
        sink->BeginFigure(D2D1::Point2F(x0, -1.0f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(x1, 0.0f));
        sink->AddLine(D2D1::Point2F(x0, 1.0f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        return true;
    };
    return make(m_playTriangle, -0.65f, 1.0f) &&
           make(m_navTriangle, -1.0f, 0.55f);
}

void JTApp::drawTriangle(bool nav, float cx, float cy, float s, float dir)
{
    if (!ensureTriangleGeometries())
        return;
    ID2D1PathGeometry *geometry =
        nav ? m_navTriangle.Get() : m_playTriangle.Get();
    m_renderTarget->SetTransform(D2D1::Matrix3x2F::Scale(dir * s, s) *
                                 D2D1::Matrix3x2F::Translation(cx, cy));
    m_renderTarget->FillGeometry(geometry, m_brush.Get());
    m_renderTarget->SetTransform(D2D1::Matrix3x2F::Identity());
}

void JTApp::drawCover(const D2D1_RECT_F &rect, bool darkened)
{
    ensureCoverBitmap();
    fillRect(rect, m_theme.colors.panelAlt);
    if (m_coverBitmap) {
        const D2D1_SIZE_F bmp = m_coverBitmap->GetSize();
        const float targetRatio = rectWidth(rect) / std::max(1.0f, rectHeight(rect));
        const float sourceRatio = bmp.width / std::max(1.0f, bmp.height);
        D2D1_RECT_F source = D2D1::RectF(0.0f, 0.0f, bmp.width, bmp.height);
        if (sourceRatio > targetRatio) {
            const float w = bmp.height * targetRatio;
            source.left = (bmp.width - w) * 0.5f;
            source.right = source.left + w;
        } else if (sourceRatio < targetRatio) {
            const float h = bmp.width / std::max(0.01f, targetRatio);
            source.top = (bmp.height - h) * 0.5f;
            source.bottom = source.top + h;
        }
        m_renderTarget->DrawBitmap(m_coverBitmap.Get(), rect, 1.0f,
                                   D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                                   source);
    } else {
        drawText(L"JT", rect, m_formats.iconCenter.Get(), m_theme.colors.gold);
    }
    if (darkened)
        fillRect(rect, m_theme.colors.bg, 0.72f);
}

void JTApp::drawPanelTitle(const D2D1_RECT_F &rect, const std::wstring &title,
                           const std::wstring &rightText)
{
    const float pad = dip(m_theme.metrics.padding);
    drawText(title,
             D2D1::RectF(rect.left + pad, rect.top + dip(3.0),
                         rect.right - pad, rect.top + dip(25.0)),
             m_formats.monoLeft.Get(), m_theme.colors.signal);
    if (!rightText.empty()) {
        drawText(rightText,
                 D2D1::RectF(rect.left + pad, rect.top + dip(3.0),
                             rect.right - pad, rect.top + dip(25.0)),
                 m_formats.monoRight.Get(), m_theme.colors.muted);
    }
}

void JTApp::updateMeters(double dtSeconds)
{
    PlayerEngine *player = m_controller.player();
    const bool playing = player->playing();
    const double dt = std::clamp(dtSeconds, 0.001, 0.25);
    const std::array<double, 2> levels =
        playing ? player->getLevels() : std::array<double, 2>{0.0, 0.0};

    for (int ch = 0; ch < 2; ++ch) {
        const double norm = visual::levelToNormalized(levels[ch], -40.0, 0.0);
        if (norm >= m_vuLevel[ch]) {
            m_vuLevel[ch] = norm; // 上升即时跟随
        } else {
            const double fall = playing ? dt * 0.9 : dt * 2.2;
            m_vuLevel[ch] = std::max(norm, m_vuLevel[ch] - fall);
        }
        m_vuPeak[ch].update(m_vuLevel[ch], playing ? 30 : 0,
                            playing ? 0.008 : 0.05);
        // 功率表量程 -60..+3 dB 非线性刻度（与绘制端同一映射）
        const double needleTarget = playing
            ? visual::powerMeterDbToNormalized(
                  visual::levelToDb(levels[ch], -60.0))
            : 0.0;
        m_needle[ch].step(needleTarget, dt);
    }

    const std::vector<double> raw =
        playing ? player->getSpectrum(kSpectrumBands) : std::vector<double>();
    for (int i = 0; i < kSpectrumBands; ++i) {
        const double value = i < static_cast<int>(raw.size()) ? raw[i] : 0.0;
        if (value >= m_spectrum[i]) {
            m_spectrum[i] = value;
        } else {
            const double fall = playing ? dt * 0.85 : dt * 2.6;
            m_spectrum[i] = std::max(value, m_spectrum[i] - fall);
        }
        m_spectrumPeak[i].update(m_spectrum[i], playing ? 24 : 0,
                                 playing ? 0.01 : 0.06);
    }

    if (playing) {
        m_discAngle += dt * 1.4;
        if (m_discAngle > 6.283185307179586)
            m_discAngle -= 6.283185307179586;
    }
}

bool JTApp::metersSettled() const
{
    for (int ch = 0; ch < 2; ++ch) {
        if (m_vuLevel[ch] > 0.002 || m_vuPeak[ch].peak > 0.02 ||
            std::abs(m_needle[ch].angle) > 0.004 ||
            std::abs(m_needle[ch].velocity) > 0.02)
            return false;
    }
    for (int i = 0; i < kSpectrumBands; ++i) {
        if (m_spectrum[i] > 0.002 || m_spectrumPeak[i].peak > 0.02)
            return false;
    }
    return true;
}

void JTApp::ensureWaveformScan()
{
    if (m_controller.previewActive()) { // 直链无本地波形，只画进度
        if (!m_wavePeaks.empty() || m_waveScanning) {
            m_wavePeaks.clear();
            m_waveScanning = false;
            m_wavePath.clear();
            invalidateRect(m_layout.waveform);
        }
        return;
    }
    const std::wstring path = m_controller.player()->currentPath();
    if (path == m_wavePath)
        return;
    m_wavePath = path;
    m_wavePeaks.clear();
    m_waveScanning = !path.empty();
    m_waveScanner.scan(path); // 缓存命中同步出结果，事件经 PostMessage 回来
    invalidateRect(m_layout.waveform);
}

double JTApp::waveformRatioAt(float x) const
{
    const float pad = dip(m_theme.metrics.padding);
    const float left = m_layout.waveform.left + pad;
    const float width = std::max(1.0f, rectWidth(m_layout.waveform) - pad * 2);
    const double ratio =
        std::clamp(static_cast<double>((x - left) / width), 0.0, 1.0);
    // 量化到像素：悬停线每移动 1px 才变，避免鼠标微动逐事件重绘
    return std::floor(ratio * width) / width;
}

// 拖动中只更新预览位置/时间，不 seek（避免 FFmpeg 流重建卡顿）；
// 松手时 seekWaveformAt 落最终位置。点击在按下时直接 seek。
void JTApp::previewWaveformAt(float x)
{
    if (m_controller.player()->duration() <= 0.0)
        return;
    m_waveHoverRatio = waveformRatioAt(x);
    invalidateRect(m_layout.waveform);
}

void JTApp::seekWaveformAt(float x)
{
    PlayerEngine *player = m_controller.player();
    if (player->duration() <= 0.0)
        return;
    const double ratio = waveformRatioAt(x);
    m_waveHoverRatio = ratio;
    player->seek(ratio * player->duration());
    invalidateRect(m_layout.waveform);
    invalidateRect(m_layout.bottomBar);
}

void JTApp::drawVuMeters(const Layout &layout)
{
    const D2D1_RECT_F rect = layout.vuMeters;
    fillRoundRect(rect, m_theme.colors.panel, 0.92f);
    strokeRoundRect(rect, m_theme.colors.line, dip(m_theme.metrics.borderWidth));

    const double peakDb = -40.0 + std::max(m_vuLevel[0], m_vuLevel[1]) * 40.0;
    std::wstring readout = L"— dB";
    if (m_controller.player()->playing() && peakDb > -39.5) {
        wchar_t buf[32] = {};
        swprintf_s(buf, L"%.1f dB", peakDb);
        readout = buf;
    }
    drawPanelTitle(rect, L"POWER · DUAL VU METERS", readout);

    const float pad = dip(m_theme.metrics.padding);
    const float labelW = dip(16.0);
    const float barLeft = rect.left + pad + labelW;
    const float barRight = rect.right - pad;
    const float barWidth = std::max(1.0f, barRight - barLeft);
    const int segments = std::max(10, static_cast<int>(barWidth / dip(7.0)));
    const float segmentW = barWidth / static_cast<float>(segments);
    const double midStart = visual::dbToNormalized(-12.0, -40.0, 0.0);
    const double highStart = visual::dbToNormalized(-3.0, -40.0, 0.0);
    const wchar_t *channelLabels[] = {L"L", L"R"};

    for (int ch = 0; ch < 2; ++ch) {
        const float barTop = rect.top + dip(27.0) + ch * dip(15.0);
        const float barBottom = barTop + dip(10.0);
        drawText(channelLabels[ch],
                 D2D1::RectF(rect.left + pad, barTop - dip(3.0),
                             barLeft - dip(2.0), barBottom + dip(3.0)),
                 m_formats.monoLeft.Get(),
                 m_controller.player()->playing() ? m_theme.colors.signal
                                                  : m_theme.colors.muted);
        for (int i = 0; i < segments; ++i) {
            const double centerNorm =
                (static_cast<double>(i) + 0.5) / segments;
            theme::Color color = m_theme.colors.meterLow;
            if (centerNorm >= highStart)
                color = m_theme.colors.meterHigh;
            else if (centerNorm >= midStart)
                color = m_theme.colors.meterMid;
            const bool lit = centerNorm <= m_vuLevel[ch];
            const float x = barLeft + i * segmentW;
            fillRect(D2D1::RectF(x + dip(0.5), barTop,
                                 x + segmentW - dip(0.5), barBottom),
                     color, lit ? 1.0f : 0.15f);
        }
        if (m_vuPeak[ch].peak > 0.01) {
            const int peakSegment = std::clamp(
                static_cast<int>(m_vuPeak[ch].peak * segments), 0, segments - 1);
            const float x = barLeft + peakSegment * segmentW;
            fillRect(D2D1::RectF(x + dip(0.5), barTop,
                                 x + segmentW - dip(0.5), barBottom),
                     m_theme.colors.gold);
        }
    }

    // dB 刻度（-40..0）
    const int scaleDb[] = {-40, -30, -20, -10, -6, -3, 0};
    for (int db : scaleDb) {
        const double norm = visual::dbToNormalized(db, -40.0, 0.0);
        const float x = barLeft + static_cast<float>(norm) * barWidth;
        drawLine(x, rect.bottom - dip(12.0), x, rect.bottom - dip(9.0),
                 db >= -3 ? m_theme.colors.accent : m_theme.colors.muted,
                 dip(m_theme.metrics.borderWidth));
        wchar_t buf[16] = {};
        swprintf_s(buf, L"%d", db);
        drawText(buf,
                 D2D1::RectF(x - dip(16.0), rect.bottom - dip(11.0),
                             x + dip(16.0), rect.bottom - dip(1.0)),
                 m_formats.monoCenter.Get(),
                 db >= -3 ? m_theme.colors.accent : m_theme.colors.muted);
    }
}

void JTApp::drawWaveform(const Layout &layout)
{
    const D2D1_RECT_F rect = layout.waveform;
    fillRoundRect(rect, m_theme.colors.panel, 0.92f);
    strokeRoundRect(rect, m_theme.colors.line, dip(m_theme.metrics.borderWidth));

    PlayerEngine *player = m_controller.player();
    std::wstring rightText;
    if (m_waveScanning)
        rightText = L"扫描中…";
    else if (m_waveHoverRatio >= 0.0 && player->duration() > 0.0)
        rightText = formatTime(m_waveHoverRatio * player->duration());
    drawPanelTitle(rect, L"WAVEFORM", rightText);

    const float pad = dip(m_theme.metrics.padding);
    const float left = rect.left + pad;
    const float right = rect.right - pad;
    const float top = rect.top + dip(26.0);
    const float bottom = rect.bottom - dip(22.0);
    const float centerY = (top + bottom) * 0.5f;
    const float halfH = std::max(1.0f, (bottom - top) * 0.5f);
    const double ratio = player->duration() > 0.0
        ? std::clamp(player->positionNow() / player->duration(), 0.0, 1.0)
        : 0.0;

    if (m_wavePeaks.size() < 2) {
        drawLine(left, centerY, right, centerY,
                 m_theme.colors.waveformUnplayed,
                 dip(m_theme.metrics.borderWidth));
        drawText(m_waveScanning ? L"波形扫描中…"
                                : (player->duration() > 0.0 ? L"暂无波形"
                                                            : L"拖入音频文件"),
                 D2D1::RectF(left, centerY - dip(12.0), right,
                             centerY + dip(12.0)),
                 m_formats.smallCenter.Get(), m_theme.colors.muted);
    } else {
        const int buckets = static_cast<int>(m_wavePeaks.size()) / 2;
        const int columns = std::max(1, static_cast<int>(right - left));
        const float columnW = (right - left) / static_cast<float>(columns);
        for (int col = 0; col < columns; ++col) {
            const int b0 = col * buckets / columns;
            const int b1 = std::max(b0 + 1, (col + 1) * buckets / columns);
            double peak = 0.0;
            for (int b = b0; b < b1 && b < buckets; ++b) {
                peak = std::max(peak, m_wavePeaks[static_cast<size_t>(b) * 2]);
                peak = std::max(peak, m_wavePeaks[static_cast<size_t>(b) * 2 + 1]);
            }
            const float h = std::max(dip(1.0),
                                     static_cast<float>(peak) * halfH);
            const float x = left + col * columnW;
            const bool played =
                static_cast<double>(col) / columns <= ratio;
            fillRect(D2D1::RectF(x, centerY - h, x + std::max(1.0f, columnW - dip(0.5f)),
                                 centerY + h),
                     played ? m_theme.colors.signal
                            : m_theme.colors.waveformUnplayed,
                     played ? 0.95f : 0.85f);
        }
    }

    if (player->duration() > 0.0) {
        const float playX = left + static_cast<float>(ratio) * (right - left);
        drawLine(playX, top - dip(2.0), playX, bottom + dip(2.0),
                 m_theme.colors.accent, dip(2.0));
        if (m_waveHoverRatio >= 0.0) {
            const float hoverX =
                left + static_cast<float>(m_waveHoverRatio) * (right - left);
            drawLine(hoverX, top, hoverX, bottom, m_theme.colors.muted,
                     dip(m_theme.metrics.borderWidth), 0.7f);
        }
    }

    drawText(formatTime(player->positionNow()),
             D2D1::RectF(left, rect.bottom - dip(21.0), left + dip(90.0),
                         rect.bottom - dip(1.0)),
             m_formats.monoLeft.Get(), m_theme.colors.signal);
    drawText(formatTime(player->duration()),
             D2D1::RectF(right - dip(90.0), rect.bottom - dip(21.0), right,
                         rect.bottom - dip(1.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);
}

void JTApp::drawPowerMeter(const D2D1_RECT_F &rect, int channel)
{
    // Accuphase 式功率表（弧线版）：黑玻璃表窗 + 琥珀背光，
    // 刻度沿弧线排布（椭圆弧，数字在弧外、功率刻度在弧内），
    // 指针下端枢轴在表盘底部水平居中且可见（枢轴圆点），
    // 针绕枢轴摆动、针尖越过弧线刻度；0 附近红色区段；
    // 弧内下方居中 dB 大字 + PEAK POWER/WATTS 2 OHMS 全文。
    // 刻度 -60..+3 dB 非线性（右端密），经典双表与猫形眼表共用。
    const theme::Color needleColor = channel == 0 ? m_theme.colors.gold
                                                   : m_theme.colors.ink;
    const float w = rectWidth(rect);
    const float h = rectHeight(rect);
    if (w < dip(120.0) || h < dip(56.0))
        return;
    fillRoundRect(rect, m_theme.colors.bg);
    // 琥珀背光：自下而上的暗金渐变（分带填充，避免每帧建渐变画刷）
    const int bands = 20;
    const float bandStep = h / bands;
    for (int i = 0; i < bands; ++i) {
        const float t = static_cast<float>(i) / (bands - 1); // 0 顶 -> 1 底
        fillRect(D2D1::RectF(rect.left, rect.top + i * bandStep, rect.right,
                             rect.top + (i + 1) * bandStep + 1.0f),
                 m_theme.colors.gold, 0.02f + 0.13f * t * t);
    }
    strokeRoundRect(rect, m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    strokeRect(D2D1::RectF(rect.left + dip(5.0), rect.top + dip(5.0),
                           rect.right - dip(5.0), rect.bottom - dip(5.0)),
               m_theme.colors.gold, dip(1.0), 0.35f);

    const float cx = rect.left + w * 0.5f; // 表盘水平中心
    // 指针下端枢轴：表盘底部水平居中，可见枢轴圆点
    const D2D1_POINT_2F pivot =
        D2D1::Point2F(cx, rect.bottom - std::max(dip(12.0), h * 0.10f));
    // 弧线刻度：以枢轴为中心的椭圆弧，norm 0..1 映射角度 -48°..+48°
    // （0 = 正上方）。横半轴按表宽、纵半轴按表高，宽表弧也铺得开。
    const float arcA = w * 0.50f;
    const float arcB = h * 0.54f;
    const double kHalfAngle = 48.0 * 3.14159265358979 / 180.0;
    auto arcPoint = [&](double norm, float factor) {
        const double theta =
            (std::clamp(norm, -0.20, 1.20) - 0.5) * 2.0 * kHalfAngle;
        return D2D1::Point2F(
            pivot.x + static_cast<float>(arcA * std::sin(theta)) * factor,
            pivot.y - static_cast<float>(arcB * std::cos(theta)) * factor);
    };

    // 表盘字号按表宽自适应，格式按量化字号缓存
    auto meterFormat = [&](float px, bool bold, bool mono)
        -> IDWriteTextFormat * {
        static std::map<int, Microsoft::WRL::ComPtr<IDWriteTextFormat>> cache;
        const int key = static_cast<int>(px * 2.0f + 0.5f) * 4 +
                        (bold ? 2 : 0) + (mono ? 1 : 0);
        auto it = cache.find(key);
        if (it != cache.end())
            return it->second.Get();
        Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
        if (!m_dwriteFactory ||
            FAILED(m_dwriteFactory->CreateTextFormat(
                mono ? m_theme.fonts.monoFamily.c_str()
                     : m_theme.fonts.family.c_str(),
                nullptr,
                bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD
                     : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px,
                L"zh-cn", &fmt)) ||
            !fmt)
            return m_formats.titleCenter.Get();
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (cache.size() > 64)
            cache.clear();
        return cache.emplace(key, fmt).first->second.Get();
    };
    const float numberFontPx = std::clamp(w * 0.042f, dip(9.0), dip(18.0));
    const float powerFontPx = std::clamp(w * 0.027f, dip(7.5), dip(12.0));
    const float dbFontPx = std::clamp(w * 0.052f, dip(12.0), dip(22.0));
    const float englishFontPx = std::clamp(w * 0.031f, dip(8.0), dip(13.0));
    IDWriteTextFormat *numberFormat = meterFormat(numberFontPx, true, false);
    IDWriteTextFormat *powerFormat = meterFormat(powerFontPx, false, true);
    IDWriteTextFormat *dbFormat = meterFormat(dbFontPx, false, false);
    IDWriteTextFormat *englishFormat = meterFormat(englishFontPx, false, false);

    // 金色弧线刻度带：沿椭圆弧分段画粗线，两端超出刻度范围如原图；
    // 红色区段跨 0 两侧（norm 0.80..0.95）
    const float stripW = std::max(dip(5.0), h * 0.055f);
    auto drawArcBand = [&](double norm0, double norm1,
                           const theme::Color &color, float alpha) {
        const int segs = 48;
        D2D1_POINT_2F prev = arcPoint(norm0, 1.0f);
        for (int i = 1; i <= segs; ++i) {
            const double n = norm0 + (norm1 - norm0) * i / segs;
            const D2D1_POINT_2F p = arcPoint(n, 1.0f);
            drawLine(prev.x, prev.y, p.x, p.y, color, stripW, alpha);
            prev = p;
        }
    };
    drawArcBand(-0.14, 1.10, m_theme.colors.gold, 0.92f);
    drawArcBand(0.802, 0.946, m_theme.colors.meterHigh, 0.95f);

    // 主刻度线（径向，指向枢轴）+ 数字沿弧排布在弧外
    const int tickDb[] = {-60, -40, -30, -20, -10, -5, 0, 3};
    auto drawRadialTick = [&](double norm, float innerF, float outerF,
                              const theme::Color &color, float width,
                              float alpha = 1.0f) {
        const D2D1_POINT_2F a = arcPoint(norm, innerF);
        const D2D1_POINT_2F b = arcPoint(norm, outerF);
        drawLine(a.x, a.y, b.x, b.y, color, width, alpha);
    };
    for (int i = 0; i < 8; ++i) {
        const int db = tickDb[i];
        const double norm = visual::powerMeterDbToNormalized(db);
        const theme::Color color = db > 0 ? m_theme.colors.meterHigh
                                          : m_theme.colors.gold;
        drawRadialTick(norm, 1.0f, 1.11f, color, dip(2.0));
        if (db == -60) // 照片中 60 处为双刻度线
            drawRadialTick(norm + 0.028, 1.0f, 1.11f, color, dip(2.0));
        const D2D1_POINT_2F lp = arcPoint(norm, 1.20f);
        wchar_t buf[16] = {};
        swprintf_s(buf, L"%d", db < 0 ? -db : db);
        drawText(buf,
                 D2D1::RectF(lp.x - dip(19.0), lp.y - dip(11.0),
                             lp.x + dip(19.0), lp.y + dip(11.0)),
                 numberFormat, color);
    }
    // 两端符号 - / +，同样沿弧
    {
        const D2D1_POINT_2F lp = arcPoint(-0.06, 1.16f);
        drawText(L"-",
                 D2D1::RectF(lp.x - dip(14.0), lp.y - dip(11.0),
                             lp.x + dip(14.0), lp.y + dip(11.0)),
                 numberFormat, m_theme.colors.gold);
        const D2D1_POINT_2F rp = arcPoint(1.05, 1.16f);
        drawText(L"+",
                 D2D1::RectF(rp.x - dip(14.0), rp.y - dip(11.0),
                             rp.x + dip(14.0), rp.y + dip(11.0)),
                 numberFormat, m_theme.colors.meterHigh);
    }
    // 小刻度（主刻度之间，短径向线）
    const double minorDb[] = {-35, -25, -15};
    for (double db : minorDb)
        drawRadialTick(visual::powerMeterDbToNormalized(db), 1.0f, 1.08f,
                       m_theme.colors.gold, dip(1.4), 0.85f);
    // 红色区段四道红径向纹
    const double redNorm[] = {0.828, 0.868, 0.908, 0.948};
    for (double n : redNorm)
        drawRadialTick(n, 1.0f, 1.10f, m_theme.colors.meterHigh, dip(1.8));

    // 功率刻度（弧内）：0.01 0.1 1 10 100 1000 2000 + 小点，沿弧排布
    {
        const wchar_t *powerLabel[] = {L"0.01", L"0.1", L"1",    L"10",
                                       L"100",  L"1000", L"2000"};
        const double powerNorm[] = {0.126, 0.257, 0.376, 0.491,
                                    0.605, 0.756, 0.879};
        for (int i = 0; i < 7; ++i) {
            const D2D1_POINT_2F lp = arcPoint(powerNorm[i], 0.82f);
            drawText(powerLabel[i],
                     D2D1::RectF(lp.x - dip(21.0), lp.y - dip(8.0),
                                 lp.x + dip(21.0), lp.y + dip(8.0)),
                     powerFormat, m_theme.colors.gold, 0.8f);
            const D2D1_POINT_2F dp = arcPoint(powerNorm[i], 0.71f);
            m_brush->SetColor(toD2D(m_theme.colors.gold, 0.8f));
            m_renderTarget->FillEllipse(
                D2D1::Ellipse(dp, dip(1.6), dip(1.6)), m_brush.Get());
        }
        const double dotNorm[] = {0.198, 0.309, 0.434, 0.548, 0.684};
        for (double n : dotNorm) {
            const D2D1_POINT_2F dp = arcPoint(n, 0.71f);
            m_renderTarget->FillEllipse(
                D2D1::Ellipse(dp, dip(1.4), dip(1.4)), m_brush.Get());
        }
    }

    // 声道标（左下角，针色）
    drawText(channel == 0 ? L"L" : L"R",
             D2D1::RectF(rect.left + dip(10.0), rect.bottom - dip(26.0),
                         rect.left + dip(34.0), rect.bottom - dip(6.0)),
             m_formats.titleLeft.Get(), needleColor);
    // 弧内下方居中 dB 大字 + 英文全文（枢轴上方）
    const float dbY = rect.top + h * 0.64f;
    const float englishY = rect.top + h * 0.77f;
    drawText(L"dB",
             D2D1::RectF(cx - dip(40.0), dbY - dip(13.0),
                         cx + dip(40.0), dbY + dip(13.0)),
             dbFormat, m_theme.colors.gold);
    drawText(L"PEAK POWER/WATTS 2 OHMS",
             D2D1::RectF(cx - w * 0.42f, englishY - dip(9.0),
                         cx + w * 0.42f, englishY + dip(9.0)),
             englishFormat, m_theme.colors.gold, 0.85f);

    // 峰值保持点（弧线外侧，针色）
    if (m_vuPeak[channel].peak > 0.01) {
        const double peakDb = -40.0 + m_vuPeak[channel].peak * 40.0;
        const D2D1_POINT_2F pp =
            arcPoint(visual::powerMeterDbToNormalized(peakDb), 1.06f);
        m_brush->SetColor(toD2D(needleColor));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(pp, dip(2.5), dip(2.5)), m_brush.Get());
    }

    // 细长指针：下端在底部居中枢轴，绕枢轴摆动，
    // 针尖越过弧线刻度与数字行内侧，裁剪在表窗内
    {
        const double norm = std::clamp(m_needle[channel].angle, -0.02, 1.02);
        const D2D1_POINT_2F tip = arcPoint(norm, 1.17f);
        // 针尾越过枢轴一小段
        const D2D1_POINT_2F tail = D2D1::Point2F(
            pivot.x + (pivot.x - tip.x) * 0.06f,
            pivot.y + (pivot.y - tip.y) * 0.06f);
        m_renderTarget->PushAxisAlignedClip(
            D2D1::RectF(rect.left + dip(4.0), rect.top + dip(4.0),
                        rect.right - dip(4.0), rect.bottom - dip(4.0)),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        drawLine(tail.x + dip(1.5), tail.y, tip.x + dip(1.5), tip.y,
                 m_theme.colors.bg, dip(2.2), 0.55f);
        drawLine(tail.x, tail.y, tip.x, tip.y, needleColor, dip(1.8));
        m_renderTarget->PopAxisAlignedClip();
    }
    // 可见枢轴圆点（底部居中）：金色外圈 + 深色内芯 + 中心点
    {
        const float hubR = std::max(dip(5.0), h * 0.045f);
        m_brush->SetColor(toD2D(m_theme.colors.gold));
        m_renderTarget->FillEllipse(D2D1::Ellipse(pivot, hubR, hubR),
                                    m_brush.Get());
        m_brush->SetColor(toD2D(m_theme.colors.bg));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(pivot, hubR * 0.62f, hubR * 0.62f), m_brush.Get());
        m_brush->SetColor(toD2D(needleColor));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(pivot, hubR * 0.28f, hubR * 0.28f), m_brush.Get());
    }

    // 玻璃反光：斜向半透明高光带（克制，裁剪在表窗内）
    m_renderTarget->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    m_renderTarget->SetTransform(
        D2D1::Matrix3x2F::Rotation(-18.0f, D2D1::Point2F(cx, dbY)));
    fillRect(D2D1::RectF(cx + dip(30.0), rect.top - dip(40.0),
                         cx + dip(86.0), rect.bottom + dip(10.0)),
             m_theme.colors.ink, 0.045f);
    fillRect(D2D1::RectF(cx + dip(96.0), rect.top - dip(40.0),
                         cx + dip(112.0), rect.bottom + dip(10.0)),
             m_theme.colors.ink, 0.03f);
    m_renderTarget->SetTransform(D2D1::Matrix3x2F::Identity());
    m_renderTarget->PopAxisAlignedClip();
}

void JTApp::drawSpectrum(const D2D1_RECT_F &rect)
{
    fillRoundRect(rect, m_theme.colors.panelAlt);
    strokeRoundRect(rect, m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    drawPanelTitle(rect, L"RTA · SPECTRUM", L"32 BAND");

    const float pad = dip(m_theme.metrics.padding);
    const float left = rect.left + pad;
    const float right = rect.right - pad;
    // 高度有限时标题/频率标压缩，给柱体留空间
    const bool compact = rectHeight(rect) < dip(120.0);
    const float top = rect.top + dip(compact ? 24.0 : 28.0);
    const float bottom = rect.bottom - dip(compact ? 18.0 : 24.0);
    const float height = std::max(1.0f, bottom - top);

    const int gridDb[] = {-12, -24, -36, -48};
    for (int db : gridDb) {
        const double norm = visual::dbToNormalized(db, -60.0, 0.0);
        const float y = bottom - static_cast<float>(norm) * height;
        drawLine(left, y, right, y, m_theme.colors.line,
                 dip(m_theme.metrics.borderWidth), 0.35f);
    }

    const float bandW = (right - left) / kSpectrumBands;
    const float barW = std::max(1.0f, bandW * 0.68f);
    for (int i = 0; i < kSpectrumBands; ++i) {
        // 静止时也有基线小柱，胡须频谱不消失
        const double value = std::max(0.045, std::clamp(m_spectrum[i], 0.0, 1.0));
        const float x = left + i * bandW + (bandW - barW) * 0.5f;
        {
            theme::Color color = m_theme.colors.meterLow;
            if (value >= 0.85)
                color = m_theme.colors.meterHigh;
            else if (value >= 0.66)
                color = m_theme.colors.meterMid;
            fillRect(D2D1::RectF(x, bottom - static_cast<float>(value) * height,
                                 x + barW, bottom),
                     color, 0.92f);
        }
        if (m_spectrumPeak[i].peak > 0.01) {
            const float y = bottom -
                static_cast<float>(std::clamp(m_spectrumPeak[i].peak, 0.0, 1.0)) *
                    height;
            fillRect(D2D1::RectF(x, y - dip(1.0), x + barW, y + dip(1.0)),
                     m_theme.colors.gold);
        }
    }
    drawLine(left, bottom, right, bottom, m_theme.colors.line,
             dip(m_theme.metrics.borderWidth));

    drawText(L"20Hz",
             D2D1::RectF(left, bottom + dip(2.0), left + dip(60.0),
                         rect.bottom - dip(2.0)),
             m_formats.monoLeft.Get(), m_theme.colors.muted);
    drawText(L"1kHz",
             D2D1::RectF((left + right) * 0.5f - dip(30.0), bottom + dip(2.0),
                         (left + right) * 0.5f + dip(30.0),
                         rect.bottom - dip(2.0)),
             m_formats.monoCenter.Get(), m_theme.colors.muted);
    drawText(L"16kHz",
             D2D1::RectF(right - dip(60.0), bottom + dip(2.0), right,
                         rect.bottom - dip(2.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);
}

void JTApp::drawButton(const Button &button)
{
    const bool hover = button.enabled && m_hoverButton == button.id;
    const bool pressed = button.enabled && m_pressedButton == button.id;

    // 自绘标题栏按钮：贴顶栏右上角，关闭悬停红底，其余悬停面板色
    if (button.id == ButtonId::Minimize || button.id == ButtonId::Maximize ||
        button.id == ButtonId::Close) {
        if (pressed)
            fillRect(button.rect,
                     button.id == ButtonId::Close ? m_theme.colors.accent
                                                  : m_theme.colors.buttonPressed,
                     button.id == ButtonId::Close ? 0.85f : 1.0f);
        else if (hover)
            fillRect(button.rect,
                     button.id == ButtonId::Close ? m_theme.colors.accent
                                                  : m_theme.colors.panelAlt);
        const theme::Color glyph = (hover || pressed) &&
                button.id == ButtonId::Close
            ? m_theme.colors.ink
            : (m_windowActive ? m_theme.colors.ink : m_theme.colors.muted);
        const float cx = (button.rect.left + button.rect.right) * 0.5f;
        const float cy = (button.rect.top + button.rect.bottom) * 0.5f;
        const float g = dip(5.0); // 字形半宽
        const float stroke = std::max(1.0f, dip(1.2));
        if (button.id == ButtonId::Minimize) {
            drawLine(cx - g, cy + g * 0.6f, cx + g, cy + g * 0.6f, glyph,
                     stroke);
        } else if (button.id == ButtonId::Close) {
            drawLine(cx - g, cy - g, cx + g, cy + g, glyph, stroke);
            drawLine(cx - g, cy + g, cx + g, cy - g, glyph, stroke);
        } else if (m_hwnd && ::IsZoomed(m_hwnd)) {
            // 还原：双叠方框
            strokeRect(D2D1::RectF(cx - g + dip(2.5), cy - g,
                                   cx + g, cy + g - dip(2.5)),
                       glyph, stroke);
            fillRect(D2D1::RectF(cx - g, cy - g + dip(2.5),
                                 cx + g - dip(2.5), cy + g),
                     hover || pressed ? m_theme.colors.panelAlt
                                      : m_theme.colors.panel);
            strokeRect(D2D1::RectF(cx - g, cy - g + dip(2.5),
                                   cx + g - dip(2.5), cy + g),
                       glyph, stroke);
        } else {
            strokeRect(D2D1::RectF(cx - g, cy - g, cx + g, cy + g), glyph,
                       stroke);
        }
        return;
    }
    theme::Color fill = m_theme.colors.panelAlt;
    if (button.active)
        fill = m_theme.colors.accent;
    else if (pressed)
        fill = m_theme.colors.buttonPressed;
    fillRoundRect(button.rect, fill, button.enabled ? 1.0f : 0.55f);
    strokeRoundRect(button.rect,
                    hover ? m_theme.colors.buttonHover : m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth),
                    button.enabled ? 1.0f : 0.55f);

    const theme::Color textColor = !button.enabled ? m_theme.colors.disabled
        : button.active ? m_theme.colors.ink : m_theme.colors.ink;
    if (button.id == ButtonId::Gear) {
        drawText(button.label, button.rect, m_formats.iconCenter.Get(),
                 hover ? m_theme.colors.signal : textColor);
        return;
    }
    if (button.id == ButtonId::OnlineSearch) {
        // 自绘放大镜图标（Theme token 配色）
        const theme::Color glyph =
            hover || button.active ? m_theme.colors.signal : textColor;
        const float cx = (button.rect.left + button.rect.right) * 0.5f - dip(2.0);
        const float cy = (button.rect.top + button.rect.bottom) * 0.5f - dip(2.0);
        const float r = dip(7.0);
        m_brush->SetColor(toD2D(glyph));
        m_renderTarget->DrawEllipse(
            D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), m_brush.Get(),
            std::max(1.0f, dip(2.0)));
        drawLine(cx + r * 0.72f, cy + r * 0.72f, cx + r * 1.55f,
                 cy + r * 1.55f, glyph, std::max(1.0f, dip(2.4)));
        return;
    }
    if (button.id == ButtonId::PlayPause) {
        const float cx = (button.rect.left + button.rect.right) * 0.5f;
        const float cy = (button.rect.top + button.rect.bottom) * 0.5f;
        const float s = dip(9.0);
        m_brush->SetColor(toD2D(textColor));
        if (m_controller.player()->playing()) {
            m_renderTarget->FillRectangle(
                D2D1::RectF(cx - s * 0.75f, cy - s, cx - s * 0.2f, cy + s),
                m_brush.Get());
            m_renderTarget->FillRectangle(
                D2D1::RectF(cx + s * 0.2f, cy - s, cx + s * 0.75f, cy + s),
                m_brush.Get());
        } else {
            drawTriangle(false, cx, cy, s, 1.0f);
        }
        return;
    }
    if (button.id == ButtonId::Repeat) {
        // 循环模式图标（类似常见播放器底栏的线形图标，不再用文字）：
        // 列表循环 = 上箭头向右、下箭头向左的双向回环；
        // 单曲循环 = 同图标 + 中间「1」；随机播放 = 双交叉箭头。
        // 点击仍依次切换三档。旧版双弧箭头压在另一段弧上（错位），
        // 改直角回环，箭头与横线同轴对齐。
        const float cx = (button.rect.left + button.rect.right) * 0.5f;
        const float cy = (button.rect.top + button.rect.bottom) * 0.5f;
        const float stroke = std::max(1.0f, dip(1.9));
        const auto mode = m_controller.repeatMode();
        if (mode == AppController::RepeatMode::Shuffle) {
            const float w = dip(11.0), h = dip(6.0);
            // 上行/下行两条折线在中间交叉，右端各一个箭头；
            // 横线伸进箭头内，避免箭头与线脱节
            const float pts[2][4][2] = {
                {{cx - w, cy + h}, {cx - w * 0.35f, cy + h},
                 {cx + w * 0.35f, cy - h}, {cx + w + dip(1.0), cy - h}},
                {{cx - w, cy - h}, {cx - w * 0.35f, cy - h},
                 {cx + w * 0.35f, cy + h}, {cx + w + dip(1.0), cy + h}}};
            for (const auto &path : pts) {
                for (int i = 0; i < 3; ++i)
                    drawLine(path[i][0], path[i][1], path[i + 1][0],
                             path[i + 1][1], textColor, stroke);
                const float tipX = cx + w + dip(2.5);
                const float tipY = path[3][1];
                drawLine(tipX, tipY, tipX - dip(5.0), tipY - dip(3.6),
                         textColor, stroke);
                drawLine(tipX, tipY, tipX - dip(5.0), tipY + dip(3.6),
                         textColor, stroke);
            }
            return;
        }
        const float half = stroke * 0.5f;
        // 上：左侧竖线 + 顶部横线向右，箭头尖与横线同轴
        drawLine(cx - dip(10.0), cy + dip(2.0), cx - dip(10.0),
                 cy - dip(6.0) - half, textColor, stroke);
        drawLine(cx - dip(10.0) - half, cy - dip(6.0), cx + dip(7.0),
                 cy - dip(6.0), textColor, stroke);
        drawLine(cx + dip(11.0), cy - dip(6.0), cx + dip(7.0),
                 cy - dip(9.5), textColor, stroke);
        drawLine(cx + dip(11.0), cy - dip(6.0), cx + dip(7.0),
                 cy - dip(2.5), textColor, stroke);
        // 下：右侧竖线 + 底部横线向左，箭头尖与横线同轴
        drawLine(cx + dip(10.0), cy - dip(2.0), cx + dip(10.0),
                 cy + dip(6.0) + half, textColor, stroke);
        drawLine(cx + dip(10.0) + half, cy + dip(6.0), cx - dip(7.0),
                 cy + dip(6.0), textColor, stroke);
        drawLine(cx - dip(11.0), cy + dip(6.0), cx - dip(7.0),
                 cy + dip(2.5), textColor, stroke);
        drawLine(cx - dip(11.0), cy + dip(6.0), cx - dip(7.0),
                 cy + dip(9.5), textColor, stroke);
        if (mode == AppController::RepeatMode::RepeatOne)
            drawText(L"1",
                     D2D1::RectF(cx - dip(8.0), cy - dip(9.0),
                                 cx + dip(8.0), cy + dip(9.0)),
                     m_formats.smallCenter.Get(), textColor);
        return;
    }
    if (button.id == ButtonId::Previous || button.id == ButtonId::Next) {
        const float cx = (button.rect.left + button.rect.right) * 0.5f;
        const float cy = (button.rect.top + button.rect.bottom) * 0.5f;
        const float s = dip(8.0);
        const float dir = button.id == ButtonId::Next ? 1.0f : -1.0f;
        m_brush->SetColor(toD2D(textColor));
        m_renderTarget->FillRectangle(
            D2D1::RectF(cx + dir * s - dip(1.5), cy - s,
                        cx + dir * s + dip(1.5), cy + s),
            m_brush.Get());
        drawTriangle(true, cx, cy, s, dir);
        return;
    }
    drawText(button.label, insetRect(button.rect, dip(4.0), 0.0f),
             m_formats.smallCenter.Get(), textColor);
}

// ---- 猫形模式绘制：大猫脸（双耳入口 / 双眼表 / 歌词 / 胡须频谱 /
// 嘴巴控制 / 下巴进度）。颜色全部走 Theme token，内耳/鼻子用
// catInnerEar。窗口轮廓由 SetWindowRgn 裁剪（applyWindowRegion），
// 这里按同一几何绘制，region 外内容自然不可见。
void JTApp::drawCatSpectrum(const D2D1_RECT_F &rect)
{
    // 胡须区横向频谱带：32 段柱体横贯下脸，峰值帽同经典频谱
    const float left = rect.left;
    const float right = rect.right;
    const float bottom = rect.bottom;
    const float height = std::max(1.0f, rectHeight(rect));
    const float bandW = (right - left) / kSpectrumBands;
    const float barW = std::max(1.0f, bandW * 0.62f);
    for (int i = 0; i < kSpectrumBands; ++i) {
        const double value = std::clamp(m_spectrum[i], 0.0, 1.0);
        const float x = left + i * bandW + (bandW - barW) * 0.5f;
        if (value > 0.003) {
            theme::Color color = m_theme.colors.meterLow;
            if (value >= 0.85)
                color = m_theme.colors.meterHigh;
            else if (value >= 0.66)
                color = m_theme.colors.meterMid;
            fillRect(D2D1::RectF(x, bottom - static_cast<float>(value) * height,
                                 x + barW, bottom),
                     color, 0.85f);
        }
        if (m_spectrumPeak[i].peak > 0.01) {
            const float y = bottom -
                static_cast<float>(std::clamp(m_spectrumPeak[i].peak, 0.0, 1.0)) *
                    height;
            fillRect(D2D1::RectF(x, y - dip(1.0), x + barW, y + dip(1.0)),
                     m_theme.colors.gold, 0.9f);
        }
    }
    drawLine(left, bottom, right, bottom, m_theme.colors.line,
             dip(m_theme.metrics.borderWidth), 0.6f);
}

void JTApp::drawCatProgress(const Layout &layout)
{
    // 下巴进度条：横条 seek（命中/拖动复用波形逻辑，waveform 字段映射）
    const D2D1_RECT_F rect = layout.waveform;
    const float pad = dip(m_theme.metrics.padding);
    const float left = rect.left + pad;
    const float right = rect.right - pad;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    PlayerEngine *player = m_controller.player();
    const double ratio = player->duration() > 0.0
        ? std::clamp(player->positionNow() / player->duration(), 0.0, 1.0)
        : 0.0;
    fillRoundRect(D2D1::RectF(left, cy - dip(3.0), right, cy + dip(3.0)),
                  m_theme.colors.waveformUnplayed);
    if (ratio > 0.0)
        fillRoundRect(D2D1::RectF(left, cy - dip(3.0),
                                  left + static_cast<float>(ratio) * (right - left),
                                  cy + dip(3.0)),
                      m_theme.colors.signal);
    const float knobX = left + static_cast<float>(ratio) * (right - left);
    m_brush->SetColor(toD2D(m_theme.colors.accent));
    m_renderTarget->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(knobX, cy), dip(7.0), dip(7.0)),
        m_brush.Get());
    if (m_waveHoverRatio >= 0.0 && player->duration() > 0.0) {
        const float hoverX =
            left + static_cast<float>(m_waveHoverRatio) * (right - left);
        drawLine(hoverX, rect.top, hoverX, rect.bottom, m_theme.colors.muted,
                 dip(m_theme.metrics.borderWidth), 0.7f);
        drawText(formatTime(m_waveHoverRatio * player->duration()),
                 D2D1::RectF(hoverX - dip(40.0), rect.top - dip(42.0),
                             hoverX + dip(40.0), rect.top - dip(20.0)),
                 m_formats.monoCenter.Get(), m_theme.colors.signal);
    }
    // 时间标签在条上方两端，不被下巴弧裁
    drawText(formatTime(player->positionNow()),
             D2D1::RectF(left, rect.top - dip(20.0), left + dip(90.0),
                         rect.top + dip(2.0)),
             m_formats.monoLeft.Get(), m_theme.colors.signal);
    drawText(formatTime(player->duration()),
             D2D1::RectF(right - dip(90.0), rect.top - dip(20.0), right,
                         rect.top + dip(2.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);
}

void JTApp::drawCatFace(const Layout &layout,
                        const std::vector<Button> &buttons)
{
    const float W = rectWidth(layout.client);
    auto fillPolygon = [&](const std::array<D2D1_POINT_2F, 3> &pts,
                           const theme::Color &color, float alpha) {
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> geometry;
        if (!m_d2dFactory ||
            FAILED(m_d2dFactory->CreatePathGeometry(&geometry)))
            return;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geometry->Open(&sink)))
            return;
        sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(pts[1]);
        sink->AddLine(pts[2]);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (FAILED(sink->Close()))
            return;
        m_brush->SetColor(toD2D(color, alpha));
        m_renderTarget->FillGeometry(geometry.Get(), m_brush.Get());
        m_brush->SetColor(toD2D(m_theme.colors.gold, 0.8f));
        m_renderTarget->DrawGeometry(geometry.Get(), m_brush.Get(), dip(2.0));
    };
    auto innerEar = [&](const std::array<D2D1_POINT_2F, 3> &ear) {
        const D2D1_POINT_2F centroid = D2D1::Point2F(
            (ear[0].x + ear[1].x + ear[2].x) / 3.0f,
            (ear[0].y + ear[1].y + ear[2].y) / 3.0f);
        // 内耳缩小并向耳尖偏移，脸盖住耳根后仍完整可见
        const D2D1_POINT_2F center = D2D1::Point2F(
            centroid.x + (ear[1].x - centroid.x) * 0.30f,
            centroid.y + (ear[1].y - centroid.y) * 0.30f);
        std::array<D2D1_POINT_2F, 3> inner;
        for (int i = 0; i < 3; ++i)
            inner[i] = D2D1::Point2F(
                center.x + (ear[i].x - centroid.x) * 0.42f,
                center.y + (ear[i].y - centroid.y) * 0.42f);
        fillPolygon(inner, m_theme.colors.catInnerEar, 0.9f);
    };

    // 双耳先画，圆脸随后盖住耳根（贴合无缝），内耳最后画
    fillPolygon(layout.catEarLeft, m_theme.colors.panel, 1.0f);
    fillPolygon(layout.catEarRight, m_theme.colors.panel, 1.0f);
    // 圆脸
    const D2D1_ELLIPSE face = D2D1::Ellipse(
        D2D1::Point2F((layout.catFace.left + layout.catFace.right) * 0.5f,
                      (layout.catFace.top + layout.catFace.bottom) * 0.5f),
        rectWidth(layout.catFace) * 0.5f, rectHeight(layout.catFace) * 0.5f);
    m_brush->SetColor(toD2D(m_theme.colors.panel));
    m_renderTarget->FillEllipse(face, m_brush.Get());
    m_brush->SetColor(toD2D(m_theme.colors.gold, 0.85f));
    m_renderTarget->DrawEllipse(face, m_brush.Get(), dip(2.0));
    innerEar(layout.catEarLeft);
    innerEar(layout.catEarRight);

    // 额头：正在播放 + 状态（耳间空白）
    std::wstring now = joinDisplay(m_controller.currentTitle(),
                                   m_controller.currentArtist(), L" - ");
    if (now.empty())
        now = L"JT PLAYER 静听";
    else if (m_controller.previewActive())
        now = L"在线试听：" + now;
    drawText(now,
             D2D1::RectF(layout.catFace.left + rectWidth(layout.catFace) * 0.28f,
                         layout.catFace.top + rectHeight(layout.catFace) * 0.045f,
                         layout.catFace.left + rectWidth(layout.catFace) * 0.72f,
                         layout.catFace.top + rectHeight(layout.catFace) * 0.105f),
             m_formats.titleCenter.Get(),
             m_windowActive ? m_theme.colors.accent : m_theme.colors.muted);

    // 双眼 = L/R 声道表（椭圆剪裁内复用金嗓子表绘制）
    auto drawEye = [&](const D2D1_RECT_F &eye, int channel) {
        Microsoft::WRL::ComPtr<ID2D1EllipseGeometry> clip;
        bool pushed = false;
        if (m_d2dFactory &&
            SUCCEEDED(m_d2dFactory->CreateEllipseGeometry(
                D2D1::Ellipse(
                    D2D1::Point2F((eye.left + eye.right) * 0.5f,
                                  (eye.top + eye.bottom) * 0.5f),
                    rectWidth(eye) * 0.5f, rectHeight(eye) * 0.5f),
                &clip))) {
            m_renderTarget->PushLayer(
                D2D1::LayerParameters(D2D1::InfiniteRect(), clip.Get()),
                nullptr);
            pushed = true;
        }
        // 表窗内缩进眼椭圆，50/+3 数字不被剪裁
        drawPowerMeter(insetRect(eye, rectWidth(eye) * 0.055f,
                                 rectHeight(eye) * 0.09f),
                       channel);
        if (pushed)
            m_renderTarget->PopLayer();
        m_brush->SetColor(toD2D(m_theme.colors.gold, 0.9f));
        m_renderTarget->DrawEllipse(
            D2D1::Ellipse(D2D1::Point2F((eye.left + eye.right) * 0.5f,
                                        (eye.top + eye.bottom) * 0.5f),
                          rectWidth(eye) * 0.5f, rectHeight(eye) * 0.5f),
            m_brush.Get(), dip(2.0));
    };
    drawEye(layout.catEyeLeft, 0);
    drawEye(layout.catEyeRight, 1);

    // 中间歌词（复用经典歌词区绘制，缩小适配）
    drawLyricsStage(layout);

    // 胡须频谱带 + 两侧胡须线
    drawCatSpectrum(layout.spectrum);
    const float noseX = layout.catNose.x;
    const float noseY = layout.catNose.y;
    for (int side = -1; side <= 1; side += 2) {
        for (int i = 0; i < 3; ++i) {
            const float y0 = layout.spectrum.top + rectHeight(layout.spectrum) *
                                                       (0.25f + i * 0.25f);
            drawLine(noseX + side * dip(46.0), y0,
                     noseX + side * rectWidth(layout.catFace) * 0.40f,
                     y0 + (i - 1) * dip(16.0),
                     m_theme.colors.ink, dip(1.6), 0.55f);
        }
    }
    // 鼻子（粉三角，嘴巴控制上方）
    fillPolygon({D2D1::Point2F(noseX - dip(20.0), noseY - dip(10.0)),
                 D2D1::Point2F(noseX + dip(20.0), noseY - dip(10.0)),
                 D2D1::Point2F(noseX, noseY + dip(14.0))},
                m_theme.colors.catInnerEar, 1.0f);

    // 音量（右腮横条，拖动复用经典逻辑）
    {
        const D2D1_RECT_F track = layout.volumeTrack;
        fillRoundRect(track, m_theme.colors.waveformUnplayed);
        const float volume = static_cast<float>(
            std::clamp(m_controller.player()->volume(), 0.0, 1.0));
        D2D1_RECT_F filled = track;
        filled.right = filled.left + rectWidth(track) * volume;
        fillRoundRect(filled, m_theme.colors.signal);
        m_brush->SetColor(toD2D(m_theme.colors.ink));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(filled.right,
                                        (track.top + track.bottom) * 0.5f),
                          dip(7.0), dip(7.0)),
            m_brush.Get());
        drawText(L"VOL",
                 D2D1::RectF(track.left, track.top - dip(24.0), track.right,
                             track.top - dip(2.0)),
                 m_formats.monoRight.Get(), m_theme.colors.muted);
    }

    drawCatProgress(layout);
    for (const Button &button : buttons)
        drawButton(button);

    if (!m_notice.empty() && GetTickCount64() < m_noticeUntil) {
        const float w = dip(300.0);
        const float chipY =
            layout.catFace.top + rectHeight(layout.catFace) * 0.115f;
        D2D1_RECT_F chip = D2D1::RectF((W - w) * 0.5f, chipY,
                                       (W + w) * 0.5f, chipY + dip(30.0));
        fillRoundRect(chip, m_theme.colors.panelAlt, 0.96f);
        strokeRoundRect(chip, m_theme.colors.signal,
                        dip(m_theme.metrics.borderWidth));
        drawText(m_notice, chip, m_formats.smallCenter.Get(),
                 m_theme.colors.signal);
    }
}

void JTApp::drawTopBar(const Layout &layout,
                       const std::vector<Button> &buttons)
{
    fillRect(layout.topBar, m_theme.colors.panel);
    drawLine(layout.topBar.left, layout.topBar.bottom - dip(1.0),
             layout.topBar.right, layout.topBar.bottom - dip(1.0),
             m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    const float pad = dip(m_theme.metrics.padding);
    drawText(L"JT PLAYER  静听 HiFi 音乐",
             D2D1::RectF(layout.topBar.left + pad, layout.topBar.top,
                         layout.topBar.left + dip(280.0), layout.topBar.bottom),
             m_formats.smallLeft.Get(),
             m_windowActive ? m_theme.colors.gold : m_theme.colors.muted);

    std::wstring now = joinDisplay(m_controller.currentTitle(),
                                   m_controller.currentArtist(), L" - ");
    if (!now.empty())
        now = (m_controller.previewActive()
                   ? L"在线试听（" + m_controller.previewPlatform() + L"）："
                   : L"正在播放：") +
              now;
    // 右端留给状态文字 + 三个自绘标题栏按钮（46dip × 3）
    const float captionReserve = dip(46.0) * 3.0f;
    drawText(now,
             D2D1::RectF(layout.topBar.left + dip(290.0), layout.topBar.top,
                         layout.topBar.right - captionReserve - dip(170.0),
                         layout.topBar.bottom),
             m_formats.smallCenter.Get(),
             m_windowActive ? m_theme.colors.accent : m_theme.colors.muted);

    std::wstring state = L"● STOPPED";
    theme::Color stateColor = m_theme.colors.muted;
    if (m_controller.player()->playing()) {
        state = L"● PLAYING";
        stateColor = m_theme.colors.signal;
    } else if (m_controller.player()->state() == PlayerEngine::State::Paused) {
        state = L"● PAUSED";
        stateColor = m_theme.colors.gold;
    } else if (m_controller.player()->state() == PlayerEngine::State::Error) {
        state = L"● ERROR";
        stateColor = m_theme.colors.accent;
    }
    drawText(state,
             D2D1::RectF(layout.topBar.right - captionReserve - dip(160.0),
                         layout.topBar.top,
                         layout.topBar.right - captionReserve - pad,
                         layout.topBar.bottom),
             m_formats.monoRight.Get(), stateColor);
    for (const Button &button : buttons) {
        if (button.id == ButtonId::Minimize ||
            button.id == ButtonId::Maximize ||
            button.id == ButtonId::Close)
            drawButton(button);
    }

    if (!m_notice.empty() && GetTickCount64() < m_noticeUntil) {
        const float w = dip(300.0);
        D2D1_RECT_F chip = D2D1::RectF(
            (layout.client.right - w) * 0.5f, layout.topBar.bottom + dip(8.0),
            (layout.client.right + w) * 0.5f, layout.topBar.bottom + dip(38.0));
        fillRoundRect(chip, m_theme.colors.panelAlt, 0.96f);
        strokeRoundRect(chip, m_theme.colors.signal,
                        dip(m_theme.metrics.borderWidth));
        drawText(m_notice, chip, m_formats.smallCenter.Get(),
                 m_theme.colors.signal);
    }
}

void JTApp::drawLeftPanel(const Layout &layout)
{
    fillRect(layout.left, m_theme.colors.panel);
    drawLine(layout.left.right - dip(1.0), layout.left.top,
             layout.left.right - dip(1.0), layout.left.bottom,
             m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    const float pad = dip(m_theme.metrics.padding);
    const float spacing = dip(m_theme.metrics.spacing);

    PlaylistModel *playlist = m_controller.playlist();
    drawPanelTitle(layout.listTitle, L"播放列表 PLAYLIST",
                   std::to_wstring(playlist->totalCount()) + L" 首");

    fillRoundRect(layout.list, m_theme.colors.bg, 0.55f);
    strokeRoundRect(layout.list, m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));
    const float rowH = dip(m_theme.metrics.rowHeight);
    const int count = playlist->count();
    const float headerH = rowH; // 本地列表吸顶占一行
    const int displayCount = displayRowCount();
    {
        m_renderTarget->PushAxisAlignedClip(layout.list,
                                            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        const int first = std::max(0, static_cast<int>(m_listScrollY / rowH));
        const int visible =
            static_cast<int>((rectHeight(layout.list) - headerH) / rowH) + 2;
        const int last = std::min(displayCount, first + visible);
        const float indexW = dip(38.0);
        const float durationW = dip(48.0);
        const float artistW = dip(82.0);
        const float indent = dip(20.0); // 曲目行相对分类行缩进
        int trackOrdinal = 0;           // 可见曲目序号（分类行不编号）
        for (int d = 0; d < first; ++d) {
            const int r = rowAtDisplayIndex(d);
            if (r >= 0 && !playlist->isCategoryRow(r))
                ++trackOrdinal;
        }
        if (displayCount == 0)
            drawText(L"没有匹配的歌曲",
                     D2D1::RectF(layout.list.left, layout.list.top + headerH,
                                 layout.list.right, layout.list.bottom),
                     m_formats.baseCenter.Get(), m_theme.colors.muted);
        auto drawCategoryRow = [&](int row,
                                   const PlaylistModel::Row *treeRow,
                                   D2D1_RECT_F rowRect, bool floating) {
            // 列表行：[-] 已展开 / [+] 已收起，点整行切换；多级按层级缩进
            const float levelIndent = dip(18.0) * treeRow->depth;
            const std::wstring currentCat =
                playlist->currentIndex() >= 0
                    ? playlist->trackAt(playlist->currentIndex()).category
                    : std::wstring();
            const bool hasCurrent =
                !currentCat.empty()
                && (currentCat == treeRow->category
                    || (currentCat.size() > treeRow->category.size()
                        && currentCat.compare(0, treeRow->category.size(),
                                              treeRow->category)
                               == 0
                        && currentCat[treeRow->category.size()] == L'/'));
            fillRect(rowRect, m_theme.colors.panelAlt, floating ? 1.0f : 0.85f);
            if (hasCurrent && !treeRow->expanded) {
                fillRect(D2D1::RectF(rowRect.left, rowRect.top,
                                     rowRect.left + dip(3.0),
                                     rowRect.bottom),
                         m_theme.colors.accent);
            }
            if (row == m_focusRow) {
                strokeRect(insetRect(rowRect, dip(1.0), dip(1.0)),
                           m_theme.colors.signal,
                           dip(m_theme.metrics.borderWidth), 0.65f);
            }
            const float boxSize = dip(15.0);
            const float boxLeft = rowRect.left + dip(7.0) + levelIndent;
            const float boxTop =
                rowRect.top + (rowH - boxSize) * 0.5f;
            D2D1_RECT_F box = D2D1::RectF(boxLeft, boxTop,
                                          boxLeft + boxSize,
                                          boxTop + boxSize);
            strokeRect(box, m_theme.colors.muted,
                       dip(m_theme.metrics.borderWidth));
            drawText(treeRow->expanded ? L"-" : L"+", box,
                     m_formats.monoCenter.Get(),
                     hasCurrent ? m_theme.colors.signal
                                : m_theme.colors.ink);
            drawText(treeRow->category.substr(
                         treeRow->category.find_last_of(L'/') ==
                                 std::wstring::npos
                             ? 0
                             : treeRow->category.find_last_of(L'/') + 1),
                     D2D1::RectF(box.right + dip(8.0), rowRect.top,
                                 rowRect.right - durationW - spacing,
                                 rowRect.bottom),
                     m_formats.baseLeft.Get(),
                     hasCurrent ? m_theme.colors.signal
                                : m_theme.colors.ink);
            drawText(std::to_wstring(treeRow->trackCount) + L" 首",
                     D2D1::RectF(rowRect.right - durationW, rowRect.top,
                                 rowRect.right - dip(6.0),
                                 rowRect.bottom),
                     m_formats.monoRight.Get(), m_theme.colors.muted);
            drawLine(rowRect.left + pad, rowRect.bottom - dip(1.0),
                     rowRect.right - pad, rowRect.bottom - dip(1.0),
                     m_theme.colors.line,
                     dip(m_theme.metrics.borderWidth), 0.45f);
            if (floating) {
                // 浮空根列表：底部强调线 + 阴影，与下方曲目分开
                drawLine(rowRect.left, rowRect.bottom - dip(1.0),
                         rowRect.right, rowRect.bottom - dip(1.0),
                         m_theme.colors.signal,
                         dip(m_theme.metrics.borderWidth), 0.8f);
                fillRect(D2D1::RectF(rowRect.left, rowRect.bottom,
                                     rowRect.right,
                                     rowRect.bottom + dip(4.0)),
                         m_theme.colors.bg, 0.35f);
            }
        };
        for (int display = first; display < last; ++display) {
            const int row = rowAtDisplayIndex(display);
            const PlaylistModel::Row *treeRow = playlist->rowAt(row);
            if (!treeRow)
                continue;
            const float top = layout.list.top + headerH + display * rowH -
                              static_cast<float>(m_listScrollY);
            D2D1_RECT_F rowRect = D2D1::RectF(layout.list.left, top,
                                              layout.list.right, top + rowH);
            if (treeRow->isCategory) {
                drawCategoryRow(row, treeRow, rowRect, false);
                continue;
            }
            ++trackOrdinal;
            const int source = treeRow->sourceIndex;
            const Track track = playlist->trackAt(source);
            const bool current = source == playlist->currentIndex();
            const bool selected = m_selectedRows.count(row) != 0;
            if (current)
                fillRect(rowRect, m_theme.colors.accent, 0.34f);
            else if (selected)
                fillRect(rowRect, m_theme.colors.panelAlt);
            if (current) {
                fillRect(D2D1::RectF(rowRect.left, rowRect.top,
                                     rowRect.left + dip(3.0), rowRect.bottom),
                         m_theme.colors.accent);
            }
            if (row == m_focusRow) {
                strokeRect(insetRect(rowRect, dip(1.0), dip(1.0)),
                           m_theme.colors.signal,
                           dip(m_theme.metrics.borderWidth), 0.65f);
            }
            wchar_t indexBuf[16] = {};
            swprintf_s(indexBuf, L"%02d", trackOrdinal);
            const float trackIndent =
                indent + dip(18.0) * std::max(0, treeRow->depth - 1);
            drawText(indexBuf,
                     D2D1::RectF(rowRect.left + trackIndent, rowRect.top,
                                 rowRect.left + trackIndent + indexW,
                                 rowRect.bottom),
                     m_formats.monoLeft.Get(),
                     current ? m_theme.colors.signal : m_theme.colors.muted);
            const float titleLeft = rowRect.left + trackIndent + indexW;
            const float artistLeft = rowRect.right - durationW - artistW;
            drawText(track.title.empty() ? text::baseName(track.path) : track.title,
                     D2D1::RectF(titleLeft, rowRect.top,
                                 artistLeft - spacing, rowRect.bottom),
                     m_formats.baseLeft.Get(),
                     current ? m_theme.colors.signal : m_theme.colors.ink);
            drawText(track.artist,
                     D2D1::RectF(artistLeft, rowRect.top,
                                 rowRect.right - durationW, rowRect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            drawText(formatTime(track.duration),
                     D2D1::RectF(rowRect.right - durationW, rowRect.top,
                                 rowRect.right - dip(6.0), rowRect.bottom),
                     m_formats.monoRight.Get(), m_theme.colors.muted);
            drawLine(rowRect.left + pad, rowRect.bottom - dip(1.0),
                     rowRect.right - pad, rowRect.bottom - dip(1.0),
                     m_theme.colors.line, dip(m_theme.metrics.borderWidth), 0.45f);
        }
        // 本地列表吸顶一行，滚动区在其下（根行不重复画）
        for (int i = 0; i < 1; ++i) {
            const int root = pinnedRootRow(false);
            const PlaylistModel::Row *rootRow = playlist->rowAt(root);
            if (rootRow)
                drawCategoryRow(root, rootRow,
                                D2D1::RectF(layout.list.left,
                                            layout.list.top + i * rowH,
                                            layout.list.right,
                                            layout.list.top + (i + 1) * rowH),
                                true);
        }
        m_renderTarget->PopAxisAlignedClip();

        const double contentH = displayCount * static_cast<double>(rowH);
        const double viewportH = rectHeight(layout.list) - headerH;
        if (contentH > viewportH) {
            const float trackW = dip(7.0);
            D2D1_RECT_F track = D2D1::RectF(layout.list.right - trackW,
                                            layout.list.top + headerH,
                                            layout.list.right, layout.list.bottom);
            fillRect(track, m_theme.colors.panelAlt, 0.8f);
            const float thumbH = std::max(
                dip(28.0), static_cast<float>(viewportH * viewportH / contentH));
            const float maxScroll = static_cast<float>(contentH - viewportH);
            const float thumbTop = track.top +
                (rectHeight(track) - thumbH) *
                    static_cast<float>(m_listScrollY / std::max(1.0f, maxScroll));
            fillRoundRect(D2D1::RectF(track.left + dip(1.0), thumbTop,
                                      track.right - dip(1.0), thumbTop + thumbH),
                          m_theme.colors.muted, 0.85f);
        }
    }

    // EDIT 本体由系统绘制，这里只画边框与底色衬底。
    fillRoundRect(layout.search, m_theme.colors.panelAlt);
    strokeRoundRect(layout.search, m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));
}

void JTApp::drawCenterPanel(const Layout &layout)
{
    drawLyricsStage(layout);
    drawVuMeters(layout);
    drawWaveform(layout);
}

void JTApp::syncVideo()
{
    PlayerEngine *player = m_controller.player();
    const std::wstring path = player->currentPath();
    if (path != m_videoPath) {
        m_videoPath = path;
        m_videoBitmap.Reset();
        m_videoFramePts = -1.0;
        m_videoW = m_videoH = 0;
        m_video.stop();
        if (!path.empty() && !catModeActive())
            m_video.start(path); // 无视频流时线程自行退出
        invalidate();
    }
    if (!m_video.hasVideo())
        return;
    m_video.setTarget(player->positionNow(), player->playing());
    VideoFrame frame;
    if (m_video.takeFrameIfNewer(m_videoFramePts, frame)
        && m_renderTarget) {
        m_videoFramePts = frame.pts;
        const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_IGNORE));
        if (frame.width != m_videoW || frame.height != m_videoH
            || !m_videoBitmap) {
            Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
            if (SUCCEEDED(m_renderTarget->CreateBitmap(
                    D2D1::SizeU(UINT(frame.width), UINT(frame.height)),
                    frame.bgra.data(), UINT(frame.width * 4), props, &bmp))) {
                m_videoBitmap = bmp;
                m_videoW = frame.width;
                m_videoH = frame.height;
            }
        } else {
            D2D1_RECT_U dirty = D2D1::RectU(0, 0, UINT(frame.width),
                                            UINT(frame.height));
            m_videoBitmap->CopyFromMemory(&dirty, frame.bgra.data(),
                                          UINT(frame.width * 4));
        }
        if (::IsWindowVisible(m_hwnd) && !::IsIconic(m_hwnd)
            && !m_inSizeMove) {
            m_layout = computeLayout();
            invalidateRect(m_layout.lyricsStage);
        }
    }
}

bool JTApp::drawVideoFrame(const D2D1_RECT_F &rect)
{
    if (!m_videoBitmap || !m_video.hasVideo())
        return false;
    fillRect(rect, theme::Color{0, 0, 0, 255});
    const D2D1_SIZE_F bmp = m_videoBitmap->GetSize();
    const float scale = std::min(rectWidth(rect) / std::max(1.0f, bmp.width),
                                 rectHeight(rect) / std::max(1.0f, bmp.height));
    const float w = bmp.width * scale, h = bmp.height * scale;
    const float x = rect.left + (rectWidth(rect) - w) * 0.5f;
    const float y = rect.top + (rectHeight(rect) - h) * 0.5f;
    m_renderTarget->DrawBitmap(m_videoBitmap.Get(),
                               D2D1::RectF(x, y, x + w, y + h), 1.0f,
                               D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    return true;
}

void JTApp::drawLyricsStage(const Layout &layout)
{
    const float pad = dip(m_theme.metrics.padding);
    fillRoundRect(layout.lyricsStage, m_theme.colors.panel);
    strokeRoundRect(layout.lyricsStage, m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));

    D2D1_RECT_F stageInner = insetRect(layout.lyricsStage, dip(1.0), dip(1.0));
    m_renderTarget->PushAxisAlignedClip(stageInner,
                                        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const bool hasVideo = drawVideoFrame(stageInner);
    if (!hasVideo && m_controller.lyricsCoverBg()) {
        // 自定义文件夹轮播优先，无文件夹/无图片时用封面
        refreshLyricsBgImages();
        if (!m_bgImages.empty())
            drawLyricsBackground(stageInner);
        else
            drawCover(stageInner, true);
    }

    LyricsModel *lyrics = m_controller.lyrics();
    std::wstring source = lyrics->sourceLabel();
    if (source.empty())
        source = lyrics->hasLyrics() ? L"歌词" : L"LYRICS";
    const float chipW = std::min(rectWidth(stageInner) - pad * 2, dip(230.0));
    D2D1_RECT_F chip = D2D1::RectF(stageInner.left + pad,
                                   stageInner.top + pad,
                                   stageInner.left + pad + chipW,
                                   stageInner.top + pad + dip(28.0));
    fillRoundRect(chip, m_theme.colors.panel, 0.82f);
    strokeRoundRect(chip, m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    drawText(source, insetRect(chip, dip(8.0), 0.0f),
             m_formats.smallLeft.Get(), m_theme.colors.gold);

    const std::wstring playState = m_controller.player()->playing()
        ? L"PLAYING" : L"PAUSE";
    drawText(playState,
             D2D1::RectF(stageInner.right - dip(110.0),
                         stageInner.bottom - dip(34.0),
                         stageInner.right - pad, stageInner.bottom - dip(6.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);

    if (hasVideo) {
        // 视频模式：只叠当前歌词一行（底部字幕式），无歌词不叠
        if (lyrics->hasLyrics() && lyrics->currentIndex() >= 0) {
            theme::Color currentColor = m_theme.colors.signal;
            theme::parseColor(m_controller.lyricsColor(), currentColor);
            D2D1_RECT_F lineRect = D2D1::RectF(
                stageInner.left + pad * 2,
                stageInner.bottom - dip(64.0),
                stageInner.right - pad * 2,
                stageInner.bottom - dip(14.0));
            fillRoundRect(lineRect, m_theme.colors.bg, 0.45f);
            drawText(lyrics->lines()[std::size_t(lyrics->currentIndex())].text,
                     lineRect, m_formats.lyricsCurrent.Get(), currentColor,
                     1.0f);
        }
    } else if (!lyrics->hasLyrics()) {
        std::wstring title = m_controller.currentTitle();
        if (title.empty())
            title = L"JT Player";
        drawText(title,
                 D2D1::RectF(stageInner.left + pad,
                             stageInner.top + rectHeight(stageInner) * 0.42f,
                             stageInner.right - pad,
                             stageInner.top + rectHeight(stageInner) * 0.42f + dip(44.0)),
                 m_formats.titleCenter.Get(), m_theme.colors.ink);
        drawText(source,
                 D2D1::RectF(stageInner.left + pad,
                             stageInner.top + rectHeight(stageInner) * 0.42f + dip(46.0),
                             stageInner.right - pad,
                             stageInner.top + rectHeight(stageInner) * 0.42f + dip(76.0)),
                 m_formats.smallCenter.Get(), m_theme.colors.muted);
    } else {
        theme::Color currentColor = m_theme.colors.signal;
        theme::parseColor(m_controller.lyricsColor(), currentColor);
        const double fontPx = std::clamp(
            static_cast<double>(m_controller.lyricsFontSize()), 14.0, 60.0);
        const float lineH = dip(fontPx * 1.62);
        const float centerY = (stageInner.top + stageInner.bottom) * 0.5f;
        const int current = lyrics->currentIndex();
        const double display = m_lyricsDisplayIndex >= 0.0
            ? m_lyricsDisplayIndex : std::max(0, current);
        const int radius = static_cast<int>(rectHeight(stageInner) / lineH) + 2;
        const int first = std::max(0, static_cast<int>(std::floor(display)) - radius);
        const int last = std::min(lyrics->lineCount(),
                                  static_cast<int>(std::ceil(display)) + radius + 1);
        for (int i = first; i < last; ++i) {
            const float y = centerY + static_cast<float>(i - display) * lineH;
            D2D1_RECT_F lineRect = D2D1::RectF(
                stageInner.left + pad * 2, y - lineH * 0.5f,
                stageInner.right - pad * 2, y + lineH * 0.5f);
            if (lineRect.bottom < stageInner.top || lineRect.top > stageInner.bottom)
                continue;
            const double distance = std::abs(i - display);
            const float alpha = static_cast<float>(
                std::clamp(1.0 - distance * 0.13, 0.18, 1.0));
            if (i == current) {
                drawText(lyrics->lines()[i].text, lineRect,
                         m_formats.lyricsCurrent.Get(), currentColor, 1.0f);
            } else {
                drawText(lyrics->lines()[i].text, lineRect,
                         m_formats.lyricsNeighbor.Get(),
                         m_theme.colors.lyricsNormal, alpha);
            }
        }
    }
    m_renderTarget->PopAxisAlignedClip();
}

void JTApp::drawRightPanel(const Layout &layout)
{
    fillRect(layout.right, m_theme.colors.panel);
    drawLine(layout.right.left, layout.right.top, layout.right.left,
             layout.right.bottom, m_theme.colors.line,
             dip(m_theme.metrics.borderWidth));
    const float pad = dip(m_theme.metrics.padding);
    const float spacing = dip(m_theme.metrics.spacing);
    PlayerEngine *player = m_controller.player();

    fillRoundRect(layout.rightCover, m_theme.colors.panelAlt);
    strokeRoundRect(layout.rightCover, m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));
    drawText(L"CD-CHAMBER / MASTER",
             D2D1::RectF(layout.rightCover.left + pad, layout.rightCover.top + dip(4.0),
                         layout.rightCover.right - pad, layout.rightCover.top + dip(28.0)),
             m_formats.monoLeft.Get(), m_theme.colors.signal);

    const float discSize = std::clamp(rectHeight(layout.rightCover) - dip(68.0),
                                      dip(64.0), dip(104.0));
    const float discCx = layout.rightCover.left + pad + discSize * 0.5f;
    const float discCy = layout.rightCover.top + dip(32.0) + discSize * 0.5f;
    for (int i = 5; i >= 1; --i) {
        const float r = discSize * 0.5f * i / 5.0f;
        m_brush->SetColor(toD2D(i % 2 ? m_theme.colors.accent
                                      : m_theme.colors.panel,
                                0.88f));
        m_renderTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(discCx, discCy), r, r),
                                    m_brush.Get());
    }
    m_brush->SetColor(toD2D(m_theme.colors.bg));
    m_renderTarget->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(discCx, discCy), dip(11.0), dip(11.0)),
        m_brush.Get());
    // 碟面旋转标记：金点 + 高光弧随播放转动（角度由 updateMeters 推进）
    {
        const float markerR = discSize * 0.38f;
        const float mx = discCx + markerR * static_cast<float>(std::cos(m_discAngle));
        const float my = discCy + markerR * static_cast<float>(std::sin(m_discAngle));
        m_brush->SetColor(toD2D(m_theme.colors.gold));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(mx, my), dip(3.5), dip(3.5)),
            m_brush.Get());
        const float hx = discCx + markerR * static_cast<float>(std::cos(m_discAngle + 3.141592653589793));
        const float hy = discCy + markerR * static_cast<float>(std::sin(m_discAngle + 3.141592653589793));
        m_brush->SetColor(toD2D(m_theme.colors.ink, 0.55f));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(hx, hy), dip(2.0), dip(2.0)),
            m_brush.Get());
    }
    m_brush->SetColor(toD2D(player->playing() ? m_theme.colors.signal
                                              : m_theme.colors.muted));
    m_renderTarget->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(discCx, discCy), dip(4.0), dip(4.0)),
        m_brush.Get());

    D2D1_RECT_F squareCover = D2D1::RectF(
        layout.rightCover.right - pad - discSize,
        layout.rightCover.top + dip(32.0),
        layout.rightCover.right - pad,
        layout.rightCover.top + dip(32.0) + discSize);
    drawCover(squareCover, false);
    strokeRect(squareCover, m_theme.colors.line,
               dip(m_theme.metrics.borderWidth));

    std::vector<std::wstring> chips;
    if (!player->formatName().empty())
        chips.push_back(upperAscii(player->formatName()));
    chips.push_back(player->lossless() ? L"lossless" : L"lossy");
    if (player->sampleRate() > 0)
        chips.push_back(std::to_wstring(player->sampleRate()));
    if (player->bitDepth() > 0)
        chips.push_back(std::to_wstring(player->bitDepth()) + L"bit");
    float chipX = layout.rightCover.left + pad;
    const float chipY = layout.rightCover.bottom - dip(34.0);
    for (const std::wstring &chip : chips) {
        const float chipW = dip(58.0);
        if (chipX + chipW > layout.rightCover.right - pad)
            break;
        D2D1_RECT_F chipRect = D2D1::RectF(chipX, chipY, chipX + chipW,
                                           chipY + dip(24.0));
        fillRoundRect(chipRect, m_theme.colors.panel);
        strokeRoundRect(chipRect, m_theme.colors.line,
                        dip(m_theme.metrics.borderWidth));
        drawText(chip, chipRect, m_formats.monoCenter.Get(),
                 m_theme.colors.gold);
        chipX += chipW + spacing * 0.5f;
    }

    fillRoundRect(layout.metadata, m_theme.colors.panelAlt);
    strokeRoundRect(layout.metadata, m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));
    drawText(L"AUDIO METADATA",
             D2D1::RectF(layout.metadata.left + pad, layout.metadata.top + dip(4.0),
                         layout.metadata.right - pad, layout.metadata.top + dip(30.0)),
             m_formats.monoLeft.Get(), m_theme.colors.signal);
    drawText(L"MASTER",
             D2D1::RectF(layout.metadata.right - dip(90.0),
                         layout.metadata.top + dip(4.0),
                         layout.metadata.right - pad,
                         layout.metadata.top + dip(30.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);

    std::wstring sampleRate = L"—";
    if (player->sampleRate() > 0) {
        wchar_t buf[32] = {};
        swprintf_s(buf, L"%d Hz", player->sampleRate());
        sampleRate = buf;
    }
    std::wstring bitrate = L"—";
    if (player->bitrateKbps() > 0) {
        bitrate = std::to_wstring(player->bitrateKbps()) + L" kbps";
        if (player->bitDepth() > 0)
            bitrate += L" · " + std::to_wstring(player->bitDepth()) + L"-bit";
    }
    const std::pair<std::wstring, std::wstring> rows[] = {
        {L"曲目名称", m_controller.currentTitle()},
        {L"主要歌手", m_controller.currentArtist()},
        {L"所属专辑", m_controller.currentAlbum()},
        {L"音频编码", player->codecName().empty()
                          ? upperAscii(player->formatName()) : player->codecName()},
        {L"采样频率", sampleRate},
        {L"码率 / 位深", bitrate},
        {L"声道", player->channels() == 2 ? L"STEREO"
                    : player->channels() == 1 ? L"MONO"
                    : player->channels() > 0 ? std::to_wstring(player->channels()) + L" CH"
                                             : L"—"},
        {L"无损状态", player->lossless() ? L"LOSSLESS" : L"—"},
    };
    float rowY = layout.metadata.top + dip(34.0);
    const float rowH = std::clamp((rectHeight(layout.metadata) - dip(38.0)) / 8.0f,
                                  dip(19.0), dip(26.0));
    for (const auto &row : rows) {
        if (rowY + rowH > layout.metadata.bottom - dip(4.0))
            break;
        drawText(row.first,
                 D2D1::RectF(layout.metadata.left + pad, rowY,
                             layout.metadata.left + dip(92.0), rowY + rowH),
                 m_formats.smallLeft.Get(), m_theme.colors.muted);
        drawText(row.second.empty() ? L"—" : row.second,
                 D2D1::RectF(layout.metadata.left + dip(98.0), rowY,
                             layout.metadata.right - pad, rowY + rowH),
                 m_formats.smallRight.Get(),
                 row.first == L"采样频率" || row.first == L"码率 / 位深"
                     ? m_theme.colors.signal : m_theme.colors.ink);
        rowY += rowH;
    }

    if (rectHeight(layout.rightMeters) > dip(80.0)) {
        // 上下叠放双宽幅功率表：上表左声道、下表右声道。
        const float meterGap = dip(6.0);
        const float meterH =
            (rectHeight(layout.rightMeters) - meterGap) * 0.5f;
        drawPowerMeter(D2D1::RectF(layout.rightMeters.left,
                                   layout.rightMeters.top,
                                   layout.rightMeters.right,
                                   layout.rightMeters.top + meterH),
                       0);
        drawPowerMeter(D2D1::RectF(layout.rightMeters.left,
                                   layout.rightMeters.bottom - meterH,
                                   layout.rightMeters.right,
                                   layout.rightMeters.bottom),
                       1);
    }
    // 最右下角纵向频谱
    if (rectHeight(layout.spectrum) > dip(44.0))
        drawSpectrum(layout.spectrum);
}

void JTApp::drawBottomBar(const Layout &layout,
                          const std::vector<Button> &buttons)
{
    fillRect(layout.bottomBar, m_theme.colors.panel);
    drawLine(layout.bottomBar.left, layout.bottomBar.top,
             layout.bottomBar.right, layout.bottomBar.top,
             m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    PlayerEngine *player = m_controller.player();

    // 播放时间 + TRACK/码率/格式与齿轮/VOCAL/EQ 同一行，
    // 成组放在 EQ 与上一曲之间（时间在上、标签在下），底栏最下行不再留。
    const float spacing = dip(m_theme.metrics.spacing);
    D2D1_RECT_F eqRect{};
    D2D1_RECT_F previousRect{};
    for (const Button &button : buttons) {
        if (button.id == ButtonId::Eq)
            eqRect = button.rect;
        else if (button.id == ButtonId::Previous)
            previousRect = button.rect;
    }
    if (rectWidth(eqRect) > 0.0f && rectWidth(previousRect) > 0.0f) {
        const float regionLeft = eqRect.right + spacing;
        const float regionRight = previousRect.left - spacing;
        const float regionW = regionRight - regionLeft;
        if (regionW > dip(90.0)) {
            const float centerY = (eqRect.top + eqRect.bottom) * 0.5f;
            const std::wstring timeText =
                formatTime(player->positionNow()) + L" / " +
                formatTime(player->duration());
            drawText(timeText,
                     D2D1::RectF(regionLeft, centerY - dip(26.0), regionRight,
                                 centerY + dip(2.0)),
                     m_formats.titleCenter.Get(), m_theme.colors.signal);

            const int current = m_controller.playlist()->currentIndex();
            wchar_t trackBuf[64] = {};
            if (m_controller.previewActive())
                swprintf_s(trackBuf, L"ONLINE 试听");
            else
                swprintf_s(trackBuf, L"TRACK %02d / %02d",
                           current >= 0 ? current + 1 : 0,
                           m_controller.playlist()->totalCount());
            std::wstring formatInfo;
            if (player->bitrateKbps() > 0) {
                // 窄窗口缩写单位，防与两侧按钮重叠/截断。
                formatInfo = std::to_wstring(player->bitrateKbps()) +
                    (regionW >= dip(210.0) ? L" KBPS" : L"K");
            }
            formatInfo = joinDisplay(formatInfo,
                                     upperAscii(player->formatName()), L" ");
            const std::wstring infoText =
                joinDisplay(trackBuf, formatInfo, L"  ");
            if (!infoText.empty()) {
                drawText(infoText,
                         D2D1::RectF(regionLeft, centerY + dip(2.0),
                                     regionRight, centerY + dip(26.0)),
                         m_formats.monoCenter.Get(), m_theme.colors.gold);
            }
        }
    }

    for (const Button &button : buttons) {
        if (button.id == ButtonId::AddFiles ||
            button.id == ButtonId::AddFolder ||
            button.id == ButtonId::DeleteSelected ||
            button.id == ButtonId::ClearPlaylist ||
            button.id == ButtonId::Minimize ||
            button.id == ButtonId::Maximize ||
            button.id == ButtonId::Close)
            continue; // 列表按钮与标题栏按钮在各自面板里画
        drawButton(button);
    }

    drawText(L"VOLUME",
             D2D1::RectF(layout.volumeTrack.left,
                         layout.bottomBar.top + dip(8.0),
                         layout.volumeTrack.right,
                         layout.bottomBar.top + dip(30.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);
    fillRoundRect(layout.volumeTrack, m_theme.colors.waveformUnplayed);
    const float volume = static_cast<float>(std::clamp(player->volume(), 0.0, 1.0));
    D2D1_RECT_F filled = layout.volumeTrack;
    filled.right = filled.left + rectWidth(layout.volumeTrack) * volume;
    fillRoundRect(filled, m_theme.colors.signal);
    const float knobX = filled.right;
    const float knobY = (layout.volumeTrack.top + layout.volumeTrack.bottom) * 0.5f;
    m_brush->SetColor(toD2D(m_theme.colors.ink));
    m_renderTarget->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(knobX, knobY), dip(7.0), dip(7.0)),
        m_brush.Get());
    wchar_t volumeBuf[32] = {};
    swprintf_s(volumeBuf, L"%d%%", static_cast<int>(std::llround(volume * 100.0)));
    drawText(volumeBuf,
             D2D1::RectF(layout.volumeTrack.left,
                         layout.bottomBar.bottom - dip(30.0),
                         layout.volumeTrack.right,
                         layout.bottomBar.bottom - dip(4.0)),
             m_formats.monoRight.Get(), m_theme.colors.muted);
}

void JTApp::onPaint()
{
    PAINTSTRUCT ps = {};
    ::BeginPaint(m_hwnd, &ps);
    // 先算布局更新 uiScale，再建文本格式：最大化当帧字号就跟上，
    // 不会出现大布局小字、等下一次重绘才恢复。
    m_layout = computeLayout();
    if (createDeviceResources() && ensureTextFormats()) {
        m_buttons = buildButtons(m_layout);
        // 整帧绘制+整帧呈现：此前脏区绘制+Present1 脏区在
        // FLIP_SEQUENTIAL 双缓冲下，背缓冲里是非脏区的两帧前旧
        // 内容，DWM 合成时新旧区域交替出现——进度条 hover、
        // 仪表 tick 这类高频局部失效就整窗闪。整帧画满再呈现，
        // 每帧内容一致；WM_PAINT 本就低优先级合并，hover 的
        // 多次失效只合成一次绘制，Present(0) 不阻塞 UI 线程。
        m_renderTarget->BeginDraw();
        // 搜索 EDIT 可见时，D2D 绘制剪裁排除 EDIT 矩形：HWND render
        // target 的 Clear/填充不受 WS_CLIPCHILDREN 约束，不排除就会
        // 把 EDIT 输入文字整块涂掉（子窗不失效、只剩光标闪）。
        bool clipPushed = false;
        const bool panelEditVisible =
            m_panelEdit && ::IsWindowVisible(m_panelEdit);
        if (((m_searchEdit && ::IsWindowVisible(m_searchEdit)) ||
             panelEditVisible) &&
            m_d2dFactory) {
            const D2D1_SIZE_F size = m_renderTarget->GetSize();
            const D2D1_RECT_F edit = panelEditVisible
                                         ? panelEditRect()
                                         : searchEditRect(m_layout);
            if (!m_paintClipGeometry ||
                edit.left != m_paintClipKey.left ||
                edit.top != m_paintClipKey.top ||
                edit.right != m_paintClipKey.right ||
                edit.bottom != m_paintClipKey.bottom ||
                size.width != m_paintClipSize.width ||
                size.height != m_paintClipSize.height) {
                Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> full;
                Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> hole;
                Microsoft::WRL::ComPtr<ID2D1PathGeometry> combined;
                if (SUCCEEDED(m_d2dFactory->CreateRectangleGeometry(
                        D2D1::RectF(0.0f, 0.0f, size.width, size.height),
                        &full)) &&
                    SUCCEEDED(m_d2dFactory->CreateRectangleGeometry(
                        D2D1::RectF(edit.left - 1.0f, edit.top - 1.0f,
                                    edit.right + 1.0f, edit.bottom + 1.0f),
                        &hole)) &&
                    SUCCEEDED(m_d2dFactory->CreatePathGeometry(&combined))) {
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(combined->Open(&sink)) &&
                        SUCCEEDED(full->CombineWithGeometry(
                            hole.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr,
                            sink.Get())) &&
                        SUCCEEDED(sink->Close())) {
                        m_paintClipGeometry = combined;
                        m_paintClipKey = edit;
                        m_paintClipSize = size;
                    }
                }
            }
            if (m_paintClipGeometry) {
                m_renderTarget->PushLayer(
                    D2D1::LayerParameters(D2D1::InfiniteRect(),
                                          m_paintClipGeometry.Get()),
                    nullptr);
                clipPushed = true;
            }
        }
        m_renderTarget->Clear(toD2D(m_theme.colors.bg));
        if (catModeActive()) {
            drawCatFace(m_layout, m_buttons); // 大猫脸（列表不显示）
        } else {
            drawLeftPanel(m_layout);
            drawCenterPanel(m_layout);
            drawRightPanel(m_layout);
            drawTopBar(m_layout, m_buttons);
            drawBottomBar(m_layout, m_buttons);
            for (const Button &button : m_buttons) {
                if (button.id == ButtonId::AddFiles ||
                    button.id == ButtonId::AddFolder ||
                    button.id == ButtonId::DeleteSelected ||
                    button.id == ButtonId::ClearPlaylist)
                    drawButton(button);
            }
        }
        // P2-6：DComp 可用且面板内无 EDIT 输入框时，面板/菜单
        // 改画独立浮层（drawOverlayLayer），主层不重复画；
        // 有 EDIT 时回主层画，保证输入框剪裁逻辑不变。
        const bool panelOnOverlay = m_useDComp && !panelEditVisible;
        if (panelOnOverlay) {
            // 全窗遮罩在主层画：浮层交换链只建面板大小，
            // 遮罩若画浮层会被裁掉。面板+模态菜单叠加时
            // 原来两层遮罩叠两遍，这里同样叠两遍保持明暗。
            int dims = 0;
            if (m_panel != Panel::None)
                ++dims;
            if (m_overlay != Overlay::None &&
                m_overlay != Overlay::ContextMenu)
                ++dims;
            for (int i = 0; i < dims; ++i)
                fillRect(m_layout.client, m_theme.colors.bg, 0.62f);
        }
        if (!panelOnOverlay) {
            if (m_panel != Panel::None)
                drawPanel(); // W4 浮层（EQ/设置）
            if (m_overlay != Overlay::None)
                drawOverlay(); // 右键菜单/属性/删除确认压在最上层
        }
        if (clipPushed)
            m_renderTarget->PopLayer();
        const HRESULT drawHr = m_renderTarget->EndDraw();
        if (drawHr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
            discardDeviceResources();
        } else if (m_useModern && m_swapChain) {
            // 现代路径呈现：整帧 Present，同步间隔 0 不阻塞 UI
            // 线程等垂直同步（DWM 合成节拍，不撕裂）。失败丢弃
            // 重建，不黑屏。
            if (FAILED(m_swapChain->Present(0, 0)))
                discardDeviceResources();
            else if (panelOnOverlay)
                drawOverlayLayer();
            else if (m_overlayShown)
                drawOverlayLayer(true); // 面板回主层时清掉浮层残影
        }
    }
    ::EndPaint(m_hwnd, &ps);
}

D2D1_RECT_F JTApp::overlayContentRect() const
{
    // 浮层实际要画的区域：面板与菜单/属性框的并集，外扩阴影边距
    // （阴影偏移 dip(4/5)），再钳到客户区。交换链只建这么大。
    D2D1_RECT_F r = D2D1::RectF(0, 0, 0, 0);
    bool have = false;
    auto unite = [&](const D2D1_RECT_F &b) {
        if (!have) {
            r = b;
            have = true;
        } else {
            r.left = std::min(r.left, b.left);
            r.top = std::min(r.top, b.top);
            r.right = std::max(r.right, b.right);
            r.bottom = std::max(r.bottom, b.bottom);
        }
    };
    if (m_panel != Panel::None)
        unite(panelRect());
    if (m_overlay != Overlay::None)
        unite(overlayRect());
    if (!have)
        return r;
    const float m = dip(10.0);
    const D2D1_RECT_F client = m_layout.client;
    r.left = std::max(client.left, std::floor(r.left - m));
    r.top = std::max(client.top, std::floor(r.top - m));
    r.right = std::min(client.right, std::ceil(r.right + m));
    r.bottom = std::min(client.bottom, std::ceil(r.bottom + m));
    return r;
}

bool JTApp::ensureOverlayResources()
{
    if (!m_useDComp || !m_dxgiFactory || !m_d2dDevice || !m_overlayVisual)
        return false;
    const D2D1_RECT_F content = overlayContentRect();
    const UINT width = static_cast<UINT>(
        std::max(1.0f, content.right - content.left));
    const UINT height = static_cast<UINT>(
        std::max(1.0f, content.bottom - content.top));
    if (m_overlaySwapChain && m_overlayBitmap) {
        if (width == m_overlayWidth && height == m_overlayHeight) {
            // 尺寸不变、位置变了（如菜单换处打开）：只挪视觉
            if (content.left != m_overlayOriginX ||
                content.top != m_overlayOriginY) {
                m_overlayOriginX = content.left;
                m_overlayOriginY = content.top;
                m_overlayVisual->SetOffsetX(content.left);
                m_overlayVisual->SetOffsetY(content.top);
                if (m_dcompDevice)
                    m_dcompDevice->Commit();
            }
            return true;
        }
        releaseOverlayResources(); // 尺寸变了：销毁后按新尺寸重建
    }
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    // 复用主设备上下文/画刷画浮层（绘制时临时 SetTarget 切过去）：
    // 第二个 D2D 上下文会再带一份字形/驱动缓存，没必要。
    if (!m_deviceContext)
        return false;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(m_dxgiFactory->CreateSwapChainForComposition(
            m_d3dDevice.Get(), &desc, nullptr, &swapChain)) ||
        FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&surface)))) {
        return false;
    }
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(m_deviceContext->CreateBitmapFromDxgiSurface(
            surface.Get(), &props, &bitmap))) {
        return false;
    }
    m_overlaySwapChain = swapChain;
    m_overlayBitmap = bitmap;
    m_overlayOriginX = content.left;
    m_overlayOriginY = content.top;
    m_overlayWidth = width;
    m_overlayHeight = height;
    m_overlayVisual->SetContent(m_overlaySwapChain.Get());
    m_overlayVisual->SetOffsetX(content.left);
    m_overlayVisual->SetOffsetY(content.top);
    if (m_dcompDevice)
        m_dcompDevice->Commit();
    return true;
}

void JTApp::releaseOverlayResources()
{
    // 面板/菜单关闭即销毁浮层交换链，把两块全窗背缓冲还给系统；
    // 视觉摘掉内容后提交，残影随之消失，无需先清一帧再呈现。
    if (!m_overlaySwapChain && !m_overlayBitmap)
        return;
    if (m_overlayVisual)
        m_overlayVisual->SetContent(nullptr);
    if (m_dcompDevice)
        m_dcompDevice->Commit();
    m_overlayBitmap.Reset();
    m_overlaySwapChain.Reset();
    m_overlayShown = false;
    m_overlayOriginX = 0.0f;
    m_overlayOriginY = 0.0f;
    m_overlayWidth = 0;
    m_overlayHeight = 0;
    // Trim 让驱动把刚释放的背缓冲页还给系统，而不是留在
    // 驱动缓存里让工作集一直挂在峰值附近。
    if (m_d3dDevice) {
        Microsoft::WRL::ComPtr<IDXGIDevice3> dxgiDevice3;
        if (SUCCEEDED(m_d3dDevice.As(&dxgiDevice3)) && dxgiDevice3)
            dxgiDevice3->Trim();
    }
}

void JTApp::trimGraphicsMemory()
{
    // 最小化/藏托盘：DXGI Trim 释放驱动侧缓存分配，文本布局缓存
    // 清空（恢复时按需重排），堆空闲块回收。工作集回收由调用方
    // 的 trimWorkingSet 负责。
    if (m_d3dDevice) {
        Microsoft::WRL::ComPtr<IDXGIDevice3> dxgiDevice3;
        if (SUCCEEDED(m_d3dDevice.As(&dxgiDevice3)) && dxgiDevice3)
            dxgiDevice3->Trim();
    }
    m_textLayoutCache.clear();
    ::HeapCompact(::GetProcessHeap(), 0);
}

void JTApp::drawOverlayLayer(bool clearOnly)
{
    // P2-6 DirectComposition 浮层：面板/菜单画在独立交换链上，
    // 透明底叠在主层之上。无内容时销毁浮层交换链释放背缓冲
    // （不再常驻），有内容时懒创建。
    if (!m_useDComp)
        return;
    const bool hasContent = !clearOnly && (m_panel != Panel::None ||
                            m_overlay != Overlay::None);
    if (!hasContent) {
        releaseOverlayResources();
        return;
    }
    if (!ensureOverlayResources()) {
        // 浮层建不起来：关掉 DComp 浮层，下一帧面板回主层绘制
        m_useDComp = false;
        invalidate();
        return;
    }
    // 临时把共享上下文的目标切到浮层位图，全部 draw* 代码共用；
    // 画完切回主层位图。
    m_deviceContext->SetTarget(m_overlayBitmap.Get());
    m_deviceContext->BeginDraw();
    m_deviceContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    // 交换链只有内容大小：平移 -原点后 draw* 仍用全窗坐标；
    // 遮罩已由主层画（m_drawingOverlayLayer 让 draw* 跳过）。
    m_deviceContext->SetTransform(D2D1::Matrix3x2F::Translation(
        -m_overlayOriginX, -m_overlayOriginY));
    m_drawingOverlayLayer = true;
    drawPanel();
    drawOverlay();
    m_drawingOverlayLayer = false;
    m_deviceContext->SetTransform(D2D1::Matrix3x2F::Identity());
    const HRESULT hr = m_deviceContext->EndDraw();
    m_deviceContext->SetTarget(m_targetBitmap.Get());
    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET) ||
        FAILED(m_overlaySwapChain->Present(0, 0))) { // 不阻塞等垂直同步
        discardDeviceResources();
        invalidate();
        return;
    }
    m_overlayShown = true;
    if (m_dcompDevice)
        m_dcompDevice->Commit();
}

const JTApp::Button *JTApp::buttonAt(float x, float y) const
{
    for (const Button &button : m_buttons) {
        if (contains(button.rect, x, y))
            return &button;
    }
    return nullptr;
}

int JTApp::pinnedRootRow(bool online)
{
    if (online)
        return -1; // 在线列表已取消
    PlaylistModel *playlist = m_controller.playlist();
    const std::wstring &name = PlaylistModel::localListName();
    for (int r = 0; r < playlist->count(); ++r) {
        const PlaylistModel::Row *row = playlist->rowAt(r);
        if (row && row->isCategory && row->depth == 0
            && row->category == name)
            return r;
    }
    return -1;
}

bool JTApp::isPinnedRootRow(int row)
{
    return row >= 0 && (row == pinnedRootRow(false)
                        || row == pinnedRootRow(true));
}

int JTApp::displayRowCount()
{
    int pinned = 0;
    if (pinnedRootRow(false) >= 0)
        ++pinned;
    if (pinnedRootRow(true) >= 0)
        ++pinned;
    return std::max(0, m_controller.playlist()->count() - pinned);
}

int JTApp::displayIndexOfRow(int row)
{
    if (row < 0 || isPinnedRootRow(row))
        return -1;
    int display = row;
    for (int r = 0; r < row; ++r)
        if (isPinnedRootRow(r))
            --display;
    return display;
}

int JTApp::rowAtDisplayIndex(int display)
{
    if (display < 0)
        return -1;
    int seen = 0;
    PlaylistModel *playlist = m_controller.playlist();
    for (int r = 0; r < playlist->count(); ++r) {
        if (isPinnedRootRow(r))
            continue; // 根列表只在吸顶区显示，滚动区不重复
        if (seen == display)
            return r;
        ++seen;
    }
    return -1;
}

int JTApp::listRowAt(float x, float y)
{
    if (!contains(m_layout.list, x, y))
        return -1;
    const float rowH = dip(m_theme.metrics.rowHeight);
    // 吸顶区优先命中（展开/收起、跳转、右键都作用于本地列表）
    if (y < m_layout.list.top + rowH)
        return pinnedRootRow(false);
    const int display = static_cast<int>(
        (y - m_layout.list.top - rowH + m_listScrollY) / rowH);
    return rowAtDisplayIndex(display);
}

void JTApp::clampListScroll()
{
    if (catModeActive())
        return; // 猫形不显示列表，滚动位置保持不变
    const float rowH = dip(m_theme.metrics.rowHeight);
    const double contentH = displayRowCount() * static_cast<double>(rowH);
    const double viewportH = rectHeight(m_layout.list) - rowH;
    m_listScrollY = std::clamp(m_listScrollY, 0.0,
                               std::max(0.0, contentH - viewportH));
}

void JTApp::ensureRowVisible(int row)
{
    if (row < 0 || catModeActive() || isPinnedRootRow(row))
        return; // 根列表常显，永远可见
    if (rectHeight(m_layout.list) <= 0.0f)
        m_layout = computeLayout();
    const float rowH = dip(m_theme.metrics.rowHeight);
    const int display = displayIndexOfRow(row);
    if (display < 0)
        return;
    const double top = display * static_cast<double>(rowH);
    const double bottom = top + rowH;
    const double viewportH = rectHeight(m_layout.list) - rowH;
    if (top < m_listScrollY)
        m_listScrollY = top;
    else if (bottom > m_listScrollY + viewportH)
        m_listScrollY = bottom - viewportH;
    clampListScroll();
}

void JTApp::selectRow(int row, bool ctrl, bool shift, bool ensureVisible)
{
    const int count = m_controller.playlist()->count();
    if (count == 0)
        return;
    row = std::clamp(row, 0, count - 1);
    if (shift && m_anchorRow >= 0) {
        if (!ctrl)
            m_selectedRows.clear();
        const int first = std::min(m_anchorRow, row);
        const int last = std::max(m_anchorRow, row);
        for (int i = first; i <= last; ++i) {
            if (!m_controller.playlist()->isCategoryRow(i))
                m_selectedRows.insert(i); // 分类行不入选中集（删除只删曲目）
        }
    } else if (ctrl) {
        if (!m_controller.playlist()->isCategoryRow(row)) {
            if (m_selectedRows.count(row))
                m_selectedRows.erase(row);
            else
                m_selectedRows.insert(row);
        }
        m_anchorRow = row;
    } else {
        m_selectedRows.clear();
        if (!m_controller.playlist()->isCategoryRow(row))
            m_selectedRows.insert(row);
        m_anchorRow = row;
    }
    m_focusRow = row;
    if (ensureVisible)
        ensureRowVisible(row);
}

void JTApp::deleteSelectedRows()
{
    requestDeleteSelected(); // 先弹确认，确认后才删
}

// ---- 播放列表右键菜单 / 属性 / 删除确认 ----
// 三者共用自绘浮层：菜单贴光标弹出，属性与删除确认居中模态。
// 删除只移除列表项，不动磁盘文件；所有删除入口（右键/下方按钮/
// Delete 键）都先弹确认，多选时写明首数。

namespace {
// 列表存盘路径是 '/' 分隔，喂给 Shell/显示时换回 '\\'
std::wstring nativePath(std::wstring path)
{
    for (wchar_t &c : path) {
        if (c == L'/')
            c = L'\\';
    }
    return path;
}

std::wstring formatFileSize(unsigned long long bytes)
{
    wchar_t buf[64] = {};
    if (bytes >= 1024ull * 1024 * 1024)
        swprintf_s(buf, L"%.2f GB", bytes / 1073741824.0);
    else if (bytes >= 1024ull * 1024)
        swprintf_s(buf, L"%.2f MB", bytes / 1048576.0);
    else if (bytes >= 1024ull)
        swprintf_s(buf, L"%.1f KB", bytes / 1024.0);
    else
        swprintf_s(buf, L"%llu B", bytes);
    return buf;
}
} // namespace

namespace {
// 在线缓存文件枚举：online-cache 目录下全部普通文件（含 .part）
struct OnlineCacheFile {
    std::wstring name;
    std::wstring path;
    unsigned long long size = 0;
};
std::vector<OnlineCacheFile> listOnlineCacheFiles()
{
    std::vector<OnlineCacheFile> files;
    const std::wstring dir =
        text::joinPath(text::appDataDir(), L"online-cache");
    WIN32_FIND_DATAW found = {};
    HANDLE find = ::FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE)
        return files;
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        OnlineCacheFile file;
        file.name = found.cFileName;
        file.path = text::joinPath(dir, found.cFileName);
        file.size = (static_cast<unsigned long long>(found.nFileSizeHigh)
                     << 32) |
                    found.nFileSizeLow;
        files.push_back(std::move(file));
    } while (::FindNextFileW(find, &found));
    ::FindClose(find);
    return files;
}
// 缓存文件名 = 平台_songmid_音质.扩展名（onlineCachePath 同规则）
std::wstring onlineCachePrefix(const std::string &platform,
                               const std::wstring &songmid)
{
    return online::sanitizeFileName(
        std::wstring(platform.begin(), platform.end()) + L"_" + songmid +
        L"_");
}
bool cacheFileMatches(const OnlineCacheFile &file,
                      const std::vector<std::wstring> &prefixes)
{
    if (prefixes.empty())
        return true; // 空前缀 = 全部
    for (const std::wstring &prefix : prefixes) {
        if (file.name.rfind(prefix, 0) == 0)
            return true;
    }
    return false;
}
unsigned long long onlineCacheBytes(
    const std::vector<std::wstring> &prefixes)
{
    unsigned long long total = 0;
    for (const OnlineCacheFile &file : listOnlineCacheFiles()) {
        if (cacheFileMatches(file, prefixes))
            total += file.size;
    }
    return total;
}
// 菜单右侧提示宽度有限：123MB / 1.2GB 这种紧凑写法
std::wstring compactFileSize(unsigned long long bytes)
{
    wchar_t buf[32] = {};
    if (bytes >= 1024ull * 1024 * 1024)
        swprintf_s(buf, L"%.1fGB", bytes / 1073741824.0);
    else if (bytes >= 1024ull * 1024)
        swprintf_s(buf, L"%lluMB",
                   (bytes + 512ull * 1024) / (1024ull * 1024));
    else if (bytes >= 1024ull)
        swprintf_s(buf, L"%lluKB", (bytes + 512) / 1024);
    else
        swprintf_s(buf, L"%lluB", bytes);
    return buf;
}
} // namespace

// 增加子列表 / 导入歌单输入：主窗内自绘浮层（与属性/删除确认
// 同一套 Theme 绘制，皮肤/深浅色自动跟随），不再弹原生灰色
// 对话框。输入本体复用面板 EDIT（已在 DComp 宿主上层、底色
// 随 Theme），浮层只画标题/标签/输入框衬底/按钮。
D2D1_RECT_F JTApp::promptEditRect() const
{
    const D2D1_RECT_F box = overlayRect();
    return D2D1::RectF(box.left + dip(24.0), box.top + dip(92.0),
                       box.right - dip(24.0), box.top + dip(132.0));
}

void JTApp::openPrompt(PromptKind kind, const std::wstring &title,
                       const std::wstring &label,
                       const std::wstring &placeholder,
                       const std::wstring &target)
{
    m_promptKind = kind;
    m_promptTitle = title;
    m_promptLabel = label;
    m_promptPlaceholder = placeholder;
    m_promptTarget = target;
    m_overlay = Overlay::Prompt;
    m_overlayRow = -1;
    m_overlayHover = 0;
    if (m_searchEdit)
        ::ShowWindow(m_searchEdit, SW_HIDE); // 子窗口会压在浮层上
    if (m_panelEdit)
        ::SetWindowTextW(m_panelEdit, L"");
    applyWindowRegion(); // 猫形时临时矩形，浮层四角不被裁
    layoutPanelEdit();   // EDIT 移到浮层输入框内并显示
    if (m_panelEdit) {
        ::SetFocus(m_panelEdit); // 打开即输入
        ::SendMessageW(m_panelEdit, EM_SETSEL, 0, -1);
    }
    invalidate();
}

void JTApp::confirmPrompt()
{
    if (m_overlay != Overlay::Prompt)
        return;
    const PromptKind kind = m_promptKind;
    const std::wstring target = m_promptTarget;
    const std::wstring value = text::trim(panelEditText());
    closeOverlay(); // 先关浮层隐藏 EDIT，再执行动作
    ::SetFocus(m_hwnd);
    if (kind == PromptKind::AddSubList) {
        if (value.empty()) {
            showNotice(L"子列表名为空");
        } else if (m_controller.playlist()->addSubList(target, value)) {
            showNotice(L"已增加子列表：" + value);
        } else {
            showNotice(L"子列表已存在：" + value);
        }
    } else if (kind == PromptKind::ImportPlaylist) {
        if (value.empty())
            showNotice(L"链接为空");
        else
            doImportPlaylist(target, value);
    }
    invalidate();
}


void JTApp::openContextMenu(int row, float x, float y)
{
    PlaylistModel *playlist = m_controller.playlist();
    m_contextIsList = playlist->isCategoryRow(row);
    m_contextIsLocalSide = false;
    m_contextIsOnlineSide = false;
    m_contextIsOnlineList = false;
    m_contextHasOnlineTrack = false;
    m_contextDownloadCount = 0;
    m_contextCacheBytes = 0;
    auto underList = [](const std::wstring &path,
                        const std::wstring &root) {
        return path == root
            || (path.size() > root.size()
                && path.compare(0, root.size(), root) == 0
                && path[root.size()] == L'/');
    };
    if (m_contextIsList) {
        const PlaylistModel::Row *r = playlist->rowAt(row);
        const std::wstring category = r ? r->category : std::wstring();
        (void)underList;
        m_contextIsLocalSide = true; // 在线列表已取消，列表全是本地
        m_contextIsOnlineSide = false;
        m_contextIsOnlineList = false;
        if (m_contextIsOnlineList)
            m_contextCacheBytes = onlineCacheBytes({});
        // 整表下载数：该列表（含子列表）里的在线曲目
        for (const Track &track : playlist->tracks())
            if (track.isOnline() && underList(track.category, category))
                ++m_contextDownloadCount;
    } else {
        for (int selected : m_selectedRows) {
            const int source = playlist->sourceIndexAtRow(selected);
            if (source >= 0 && playlist->trackAt(source).isOnline())
                ++m_contextDownloadCount;
        }
        m_contextHasOnlineTrack = m_contextDownloadCount > 0;
        if (m_contextHasOnlineTrack) {
            std::vector<std::wstring> prefixes;
            for (int selected : m_selectedRows) {
                const int source = playlist->sourceIndexAtRow(selected);
                if (source >= 0 && playlist->trackAt(source).isOnline()) {
                    const Track &track = playlist->trackAt(source);
                    prefixes.push_back(onlineCachePrefix(
                        track.onlinePlatform, track.songmid));
                }
            }
            m_contextCacheBytes = onlineCacheBytes(prefixes);
        }
    }
    m_overlay = Overlay::ContextMenu;
    m_overlayRow = row;
    m_menuX = x;
    m_menuY = y;
    m_overlayHover = 0;
    if (m_searchEdit)
        ::ShowWindow(m_searchEdit, SW_HIDE); // 子窗口会压在菜单上
    applyWindowRegion();
    invalidate();
}

void JTApp::closeOverlay()
{
    if (m_overlay == Overlay::Prompt) {
        m_promptKind = PromptKind::None;
        if (m_panelEdit)
            ::ShowWindow(m_panelEdit, SW_HIDE);
    }
    m_overlay = Overlay::None;
    m_overlayRow = -1;
    m_overlayHover = 0;
    m_pendingDeleteRows.clear();
    refreshSearchEditVisibility();
    applyWindowRegion();
    invalidate();
}

D2D1_RECT_F JTApp::overlayRect() const
{
    const D2D1_RECT_F client = m_layout.client;
    if (m_overlay == Overlay::ContextMenu) {
        const float width = dip(232.0);
        // 与 buildOverlayHits 项数一致：列表行基础 3 项（增子列表/
        // 导入/删列表），在线侧或含在线曲目多「下载」，在线根行
        // 再多「清除缓存」；曲目行基础 3 项，含在线曲目多下载+清缓存
        const int items =
            m_contextIsList
                ? 3 + ((m_contextIsOnlineSide || m_contextDownloadCount > 0)
                           ? 2 // 下载 + 定位缓存
                           : 0)
                      + (m_contextIsOnlineList ? 1 : 0)
                : 3 + (m_contextHasOnlineTrack ? 3 : 0);
        const float height =
            dip(6.0) * 2 + dip(38.0) * items + dip(9.0);
        float left = m_menuX;
        float top = m_menuY;
        left = std::min(left, client.right - width - dip(8.0));
        top = std::min(top, client.bottom - height - dip(8.0));
        left = std::max(left, client.left + dip(8.0));
        top = std::max(top, client.top + dip(8.0));
        return D2D1::RectF(left, top, left + width, top + height);
    }
    float wantW = dip(460.0);
    float wantH = dip(216.0);
    if (m_overlay == Overlay::Prompt) {
        wantW = dip(560.0); // 歌单链接较长，输入框给宽一点
        wantH = dip(216.0);
    }
    if (m_overlay == Overlay::Properties) {
        wantW = dip(660.0);
        wantH = dip(56.0) + dip(30.0) *
                    static_cast<float>(std::max<size_t>(m_propertyRows.size(), 1)) +
                dip(58.0);
    }
    const float width = std::min(
        wantW, std::max(dip(320.0), rectWidth(client) - dip(32.0)));
    const float height = std::min(
        wantH, std::max(dip(200.0), rectHeight(client) - dip(32.0)));
    const float left = client.left + (rectWidth(client) - width) * 0.5f;
    const float top = client.top + (rectHeight(client) - height) * 0.5f;
    return D2D1::RectF(left, top, left + width, top + height);
}

std::vector<JTApp::PanelHit> JTApp::buildOverlayHits() const
{
    std::vector<PanelHit> hits;
    if (m_overlay == Overlay::None)
        return hits;
    const D2D1_RECT_F box = overlayRect();
    auto add = [&](D2D1_RECT_F rect, int action) {
        PanelHit hit;
        hit.rect = rect;
        hit.action = action;
        hits.push_back(hit);
    };
    if (m_overlay == Overlay::ContextMenu) {
        const float pad = dip(6.0);
        const float itemH = dip(38.0);
        float y = box.top + pad;
        auto item = [&](int action) {
            add(D2D1::RectF(box.left + pad, y, box.right - pad, y + itemH),
                action);
            y += itemH;
        };
        if (m_contextIsList) {
            // 本地列表：增加子列表 / 导入文件夹 / 删除列表
            // 在线列表：增加子列表 / 导入歌单 / 下载 /
            //          （根行：清除缓存）/ 删除列表
            item(kOverlayAddSubList);
            item(m_contextIsLocalSide ? kOverlayImportFolder
                                      : kOverlayImportPlaylist);
            if (m_contextIsOnlineSide || m_contextDownloadCount > 0) {
                item(kOverlayDownload);    // 下载整表在线曲目
                item(kOverlayLocateCache); // 打开缓存目录
            }
            if (m_contextIsOnlineList)
                item(kOverlayClearCache);
            y += dip(9.0); // 分隔线
            item(kOverlayDeleteList);
        } else {
            item(kOverlayProperties);
            item(kOverlayLocate);
            if (m_contextHasOnlineTrack) {
                item(kOverlayDownload);    // 下载选中在线曲目
                item(kOverlayLocateCache); // 定位选中曲目的缓存文件
                item(kOverlayClearCache);  // 清选中在线曲目的缓存
            }
            y += dip(9.0); // 分隔线
            item(kOverlayDelete);
        }
        return hits;
    }
    // 属性/确认：右上角关闭 ×
    add(D2D1::RectF(box.right - dip(48.0), box.top + dip(6.0),
                    box.right - dip(12.0), box.top + dip(42.0)),
        kOverlayClose);
    if (m_overlay == Overlay::Properties) {
        add(D2D1::RectF(box.right - dip(24.0) - dip(96.0),
                        box.bottom - dip(48.0), box.right - dip(24.0),
                        box.bottom - dip(14.0)),
            kOverlayClose);
    } else { // ConfirmDelete：取消 / 删除；Prompt：取消 / 确定
        const float rowY = box.bottom - dip(52.0);
        add(D2D1::RectF(box.right - dip(24.0) - dip(216.0), rowY,
                        box.right - dip(24.0) - dip(112.0), rowY + dip(36.0)),
            kOverlayCancel);
        add(D2D1::RectF(box.right - dip(24.0) - dip(100.0), rowY,
                        box.right - dip(24.0), rowY + dip(36.0)),
            m_overlay == Overlay::Prompt ? kOverlayPromptOk
                                         : kOverlayConfirmDelete);
    }
    return hits;
}

void JTApp::locateTrackFile(int row)
{
    PlaylistModel *playlist = m_controller.playlist();
    const int source = playlist->sourceIndexAtRow(row);
    if (source < 0)
        return;
    if (playlist->trackAt(source).isOnline()) {
        // 在线歌曲无本地文件：定位它的缓存文件（没缓存则提示）
        if (!openCacheForTrack(playlist->trackAt(source)))
            showNotice(L"这首还没有缓存，播放或下载后才有");
        invalidate();
        return;
    }
    const std::wstring path = nativePath(playlist->trackAt(source).path);
    if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        showNotice(L"文件不存在，无法定位");
        invalidate();
        return;
    }
    // 打开所在文件夹并选定该文件
    PIDLIST_ABSOLUTE pidl = ::ILCreateFromPathW(path.c_str());
    if (pidl) {
        ::SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ::ILFree(pidl);
    } else {
        showNotice(L"定位失败");
        invalidate();
    }
}

void JTApp::openProperties(int row)
{
    PlaylistModel *playlist = m_controller.playlist();
    const int source = playlist->sourceIndexAtRow(row);
    if (source < 0)
        return;
    const Track track = playlist->trackAt(source);
    const std::wstring path = track.isOnline()
        ? L"QQ音乐在线歌曲（双击播放）"
        : nativePath(track.path);

    TrackTags tags;
    const bool haveTags =
        ffmpeg::available() && ffmpeg::readTags(track.path, tags, false);
    ffmpeg::releaseIfIdle(); // 属性读完即卸载（播放中 FFmpeg 格式不受影响）

    auto pick = [](const std::wstring &a, const std::wstring &b) {
        return !a.empty() ? a : (!b.empty() ? b : std::wstring(L"—"));
    };
    std::wstring format = haveTags ? upperAscii(tags.formatName) : L"";
    if (format.empty()) {
        const size_t dot = track.path.find_last_of(L'.');
        if (dot != std::wstring::npos)
            format = upperAscii(track.path.substr(dot + 1));
    }
    const double duration = track.duration > 0.0 ? track.duration
                            : haveTags           ? tags.duration
                                                 : 0.0;

    std::wstring fileSize = L"—";
    std::wstring modified = L"—";
    WIN32_FILE_ATTRIBUTE_DATA attr = {};
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) {
        const unsigned long long bytes =
            (static_cast<unsigned long long>(attr.nFileSizeHigh) << 32) |
            attr.nFileSizeLow;
        fileSize = formatFileSize(bytes);
        FILETIME local = {};
        SYSTEMTIME st = {};
        if (::FileTimeToLocalFileTime(&attr.ftLastWriteTime, &local) &&
            ::FileTimeToSystemTime(&local, &st)) {
            wchar_t buf[64] = {};
            swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth,
                       st.wDay, st.wHour, st.wMinute);
            modified = buf;
        }
    } else {
        fileSize = L"文件不存在";
    }

    std::wstring channels = L"—";
    if (haveTags && tags.channels == 2)
        channels = L"立体声 STEREO";
    else if (haveTags && tags.channels == 1)
        channels = L"单声道 MONO";
    else if (haveTags && tags.channels > 0)
        channels = std::to_wstring(tags.channels) + L" 声道";

    m_propertyTitle = pick(track.title, tags.title);
    m_propertyRows = {
        {L"曲目名称", pick(track.title, tags.title)},
        {L"主要歌手", pick(track.artist, tags.artist)},
        {L"所属专辑", pick(track.album, tags.album)},
        {L"文件路径", path},
        {L"音频格式", format.empty() ? std::wstring(L"—") : format},
        {L"音频编码", haveTags && !tags.codecName.empty() ? tags.codecName
                                                           : std::wstring(L"—")},
        {L"时长", duration > 0.0 ? formatTime(duration) : std::wstring(L"—")},
        {L"文件大小", fileSize},
        {L"码率", haveTags && tags.bitrateKbps > 0
                       ? std::to_wstring(tags.bitrateKbps) + L" kbps"
                       : std::wstring(L"—")},
        {L"采样频率", haveTags && tags.sampleRate > 0
                           ? std::to_wstring(tags.sampleRate) + L" Hz"
                           : std::wstring(L"—")},
        {L"位深", haveTags && tags.bitDepth > 0
                       ? std::to_wstring(tags.bitDepth) + L"-bit"
                       : std::wstring(L"—")},
        {L"声道", channels},
        {L"无损状态", haveTags ? (tags.lossless ? L"无损 LOSSLESS" : L"有损")
                                : std::wstring(L"—")},
        {L"修改时间", modified},
    };
    m_overlay = Overlay::Properties;
    m_overlayRow = row;
    m_overlayHover = 0;
    if (m_searchEdit)
        ::ShowWindow(m_searchEdit, SW_HIDE);
    applyWindowRegion();
    invalidate();
}

void JTApp::requestDeleteSelected()
{
    m_pendingDeleteRows.clear();
    for (int row : m_selectedRows) {
        if (!m_controller.playlist()->isCategoryRow(row))
            m_pendingDeleteRows.push_back(row);
    }
    if (m_pendingDeleteRows.empty())
        return;
    m_overlay = Overlay::ConfirmDelete;
    m_overlayHover = 0;
    if (m_searchEdit)
        ::ShowWindow(m_searchEdit, SW_HIDE);
    applyWindowRegion();
    invalidate();
}

void JTApp::confirmDelete()
{
    if (!m_pendingDeleteRows.empty()) {
        m_controller.playlist()->removeRowsAt(m_pendingDeleteRows);
        m_selectedRows.clear();
        m_focusRow = -1;
        m_anchorRow = -1;
        clampListScroll();
    }
    closeOverlay();
}

bool JTApp::overlayMouseDown(float x, float y)
{
    m_layout = computeLayout();
    m_overlayHits = buildOverlayHits();
    const D2D1_RECT_F box = overlayRect();
    for (const PanelHit &hit : m_overlayHits) {
        if (!contains(hit.rect, x, y))
            continue;
        const int row = m_overlayRow;
        switch (hit.action) {
        case kOverlayLocate:
            closeOverlay();
            locateTrackFile(row);
            break;
        case kOverlayProperties:
            openProperties(row);
            break;
        case kOverlayDelete:
            // 右键行已在选中集里（未选中时右键已单选），按选中集确认
            requestDeleteSelected();
            break;
        case kOverlayAddSubList: {
            const PlaylistModel::Row *r =
                m_controller.playlist()->rowAt(row);
            const std::wstring parent = r ? r->category : std::wstring();
            if (!parent.empty())
                openPrompt(PromptKind::AddSubList, L"增加子列表",
                           L"在「" + parent + L"」下增加子列表：",
                           L"输入子列表名称，回车确定", parent);
            else
                closeOverlay();
            break;
        }
        case kOverlayClearCache: {
            const bool all = m_contextIsOnlineList;
            closeOverlay();
            clearOnlineCache(all); // 根行清全部，曲目清选中
            break;
        }
        case kOverlayLocateCache: {
            const bool all = m_contextIsList;
            closeOverlay();
            locateOnlineCache(all); // 列表开缓存目录，曲目定位缓存文件
            break;
        }
        case kOverlayPromptOk:
            confirmPrompt();
            break;
        case kOverlayDeleteList: {
            const PlaylistModel::Row *r =
                m_controller.playlist()->rowAt(row);
            const std::wstring name = r ? r->category : std::wstring();
            closeOverlay();
            if (m_controller.playlist()->isDefaultList(name)) {
                showNotice(L"本地列表不能删除");
            } else if (!name.empty()
                       && ::MessageBoxW(
                              m_hwnd,
                              (L"删除列表「" + name +
                               L"」及其子列表和其中歌曲？\n"
                               L"仅从播放列表移除，不删除磁盘文件。")
                                  .c_str(),
                              L"JT Player", MB_YESNO | MB_ICONQUESTION
                                                | MB_DEFBUTTON2)
                              == IDYES) {
                m_controller.playlist()->removeList(name);
                m_selectedRows.clear();
                m_focusRow = -1;
                clampListScroll();
                showNotice(L"已删除列表：" + name);
            }
            break;
        }
        case kOverlayImportFolder: {
            const PlaylistModel::Row *r =
                m_controller.playlist()->rowAt(row);
            const std::wstring target = r ? r->category : std::wstring();
            closeOverlay();
            // 本地根列表传空（已有曲目不搬动）；子列表进该子列表。
            // 右键导入不自动播放，只报新增数
            addFolderDialog(
                target == PlaylistModel::localListName()
                    ? std::wstring()
                    : target,
                false);
            break;
        }
        case kOverlayDownload: {
            std::vector<int> indices;
            PlaylistModel *playlist = m_controller.playlist();
            if (m_contextIsList) {
                const PlaylistModel::Row *r = playlist->rowAt(row);
                const std::wstring category =
                    r ? r->category : std::wstring();
                for (int i = 0; i < playlist->totalCount(); ++i) {
                    const Track &track = playlist->tracks()[size_t(i)];
                    if (track.isOnline()
                        && (track.category == category
                            || (track.category.size() > category.size()
                                && track.category.compare(
                                       0, category.size(), category)
                                       == 0
                                && track.category[category.size()]
                                       == L'/')))
                        indices.push_back(i); // 整表（含子列表）
                }
            } else {
                for (int selected : m_selectedRows) {
                    const int source =
                        playlist->sourceIndexAtRow(selected);
                    if (source >= 0
                        && playlist->trackAt(source).isOnline())
                        indices.push_back(source); // 选中多少下多少
                }
            }
            closeOverlay();
            queuePlaylistDownloads(indices);
            break;
        }
        case kOverlayImportPlaylist: {
            const PlaylistModel::Row *r =
                m_controller.playlist()->rowAt(row);
            const std::wstring target = r ? r->category : std::wstring();
            importPlaylist(target); // 打开自绘输入浮层，进该列表
            break;
        }
        case kOverlayConfirmDelete:
            confirmDelete();
            break;
        case kOverlayClose:
        case kOverlayCancel:
            closeOverlay();
            ::SetFocus(m_hwnd);
            break;
        default:
            break;
        }
        invalidate();
        return true;
    }
    if (!contains(box, x, y)) {
        closeOverlay(); // 点浮层外关闭（确认框/输入框点外 = 取消）
        ::SetFocus(m_hwnd);
    } else if (m_overlay == Overlay::Prompt && m_panelEdit) {
        ::SetFocus(m_panelEdit); // 点浮层空白处回到输入框
    }
    invalidate();
    return true; // 浮层打开时吞掉所有点击
}

void JTApp::drawOverlay()
{
    if (m_overlay == Overlay::None)
        return;
    m_overlayHits = buildOverlayHits();
    const D2D1_RECT_F box = overlayRect();

    if (m_overlay != Overlay::ContextMenu && !m_drawingOverlayLayer)
        fillRect(m_layout.client, m_theme.colors.bg, 0.62f); // 模态遮罩
    // 阴影 + 机架面板底
    D2D1_RECT_F shadow = box;
    shadow.left += dip(4.0);
    shadow.right += dip(4.0);
    shadow.top += dip(5.0);
    shadow.bottom += dip(5.0);
    fillRoundRect(shadow, m_theme.colors.bg, 0.55f);
    fillRoundRect(box, m_theme.colors.panel);
    strokeRoundRect(box, m_theme.colors.line,
                    std::max(1.0f, dip(m_theme.metrics.borderWidth)));

    if (m_overlay == Overlay::ContextMenu) {
        const int selected = static_cast<int>(m_selectedRows.size());
        for (const PanelHit &hit : m_overlayHits) {
            const bool hover = m_overlayHover == hit.action;
            const bool danger = hit.action == kOverlayDelete
                                || hit.action == kOverlayDeleteList;
            if (hover)
                fillRoundRect(hit.rect,
                              danger ? m_theme.colors.accent
                                     : m_theme.colors.panelAlt);
            std::wstring label;
            std::wstring hint;
            if (hit.action == kOverlayLocate) {
                label = L"定位文件";
                hint = L"LOCATE";
            } else if (hit.action == kOverlayProperties) {
                label = L"属性";
                hint = L"INFO";
            } else if (hit.action == kOverlayAddSubList) {
                label = L"增加子列表";
                hint = L"ADD";
            } else if (hit.action == kOverlayImportPlaylist) {
                label = L"导入歌单";
                hint = L"LINK";
            } else if (hit.action == kOverlayImportFolder) {
                label = L"导入文件夹";
                hint = L"DIR";
            } else if (hit.action == kOverlayDownload) {
                label = (!m_contextIsList && m_contextDownloadCount > 1)
                    ? L"下载选中（"
                          + std::to_wstring(m_contextDownloadCount)
                          + L" 首）"
                    : L"下载";
                hint = m_contextDownloadCount > 0
                    ? std::to_wstring(m_contextDownloadCount) + L"首"
                    : L"DL";
            } else if (hit.action == kOverlayLocateCache) {
                label = L"定位缓存";
                hint = L"CACHE";
            } else if (hit.action == kOverlayClearCache) {
                label = m_contextIsOnlineList ? L"清除缓存"
                                              : L"清除选中缓存";
                hint = compactFileSize(m_contextCacheBytes);
            } else if (hit.action == kOverlayDeleteList) {
                label = L"删除列表";
                hint = L"DELETE";
            } else {
                label = selected > 1
                    ? L"删除（" + std::to_wstring(selected) + L" 首）"
                    : L"删除";
                hint = L"DELETE";
            }
            // 删除项红色高亮：常态红字，悬停红底白字
            const theme::Color textColor =
                danger && !hover ? m_theme.colors.accent : m_theme.colors.ink;
            drawText(label,
                     D2D1::RectF(hit.rect.left + dip(14.0), hit.rect.top,
                                 hit.rect.right - dip(64.0), hit.rect.bottom),
                     m_formats.baseLeft.Get(), textColor);
            drawText(hint,
                     D2D1::RectF(hit.rect.right - dip(62.0), hit.rect.top,
                                 hit.rect.right - dip(12.0), hit.rect.bottom),
                     m_formats.monoRight.Get(),
                     hover ? m_theme.colors.ink : m_theme.colors.muted,
                     hover ? 0.75f : 1.0f);
        }
        // 删除项上方分隔线
        for (const PanelHit &hit : m_overlayHits) {
            if (hit.action == kOverlayDelete
                || hit.action == kOverlayDeleteList) {
                drawLine(box.left + dip(10.0), hit.rect.top - dip(4.5),
                         box.right - dip(10.0), hit.rect.top - dip(4.5),
                         m_theme.colors.line,
                         dip(m_theme.metrics.borderWidth));
            }
        }
        return;
    }

    // 属性 / 删除确认 / 输入浮层：标题 + 关闭 ×（同一套面板风格）
    drawText(m_overlay == Overlay::Properties ? L"属性"
             : m_overlay == Overlay::Prompt   ? m_promptTitle
                                              : L"删除歌曲",
             D2D1::RectF(box.left + dip(24.0), box.top + dip(6.0),
                         box.right - dip(60.0), box.top + dip(42.0)),
             m_formats.titleLeft.Get(),
             m_overlay == Overlay::ConfirmDelete ? m_theme.colors.accent
                                                 : m_theme.colors.ink);
    for (const PanelHit &hit : m_overlayHits) {
        if (hit.action != kOverlayClose || hit.rect.top > box.top + dip(48.0))
            continue;
        if (m_overlayHover == kOverlayClose)
            fillRoundRect(hit.rect, m_theme.colors.accent);
        const float cx = (hit.rect.left + hit.rect.right) * 0.5f;
        const float cy = (hit.rect.top + hit.rect.bottom) * 0.5f;
        const float g = dip(6.0);
        const float stroke = std::max(1.0f, dip(1.4));
        drawLine(cx - g, cy - g, cx + g, cy + g, m_theme.colors.ink, stroke);
        drawLine(cx - g, cy + g, cx + g, cy - g, m_theme.colors.ink, stroke);
    }

    if (m_overlay == Overlay::Properties) {
        const float rowsTop = box.top + dip(52.0);
        const float rowsBottom = box.bottom - dip(56.0);
        const int count = static_cast<int>(m_propertyRows.size());
        const float rowH = count > 0
            ? std::min(dip(30.0), (rowsBottom - rowsTop) / count)
            : dip(30.0);
        for (int i = 0; i < count; ++i) {
            const float y = rowsTop + rowH * i;
            D2D1_RECT_F rowRect = D2D1::RectF(box.left + dip(16.0), y,
                                              box.right - dip(16.0), y + rowH);
            if (i % 2 == 0)
                fillRoundRect(rowRect, m_theme.colors.panelAlt, 0.55f);
            drawText(m_propertyRows[i].first,
                     D2D1::RectF(box.left + dip(24.0), y,
                                 box.left + dip(116.0), y + rowH),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            drawText(m_propertyRows[i].second,
                     D2D1::RectF(box.left + dip(124.0), y,
                                 box.right - dip(24.0), y + rowH),
                     m_formats.smallLeft.Get(), m_theme.colors.ink);
        }
        for (const PanelHit &hit : m_overlayHits) {
            if (hit.action == kOverlayClose &&
                hit.rect.top > box.top + dip(48.0)) {
                drawPanelButton(hit.rect, L"关闭", false,
                                m_overlayHover == kOverlayClose);
            }
        }
        return;
    }

    if (m_overlay == Overlay::Prompt) {
        drawText(m_promptLabel,
                 D2D1::RectF(box.left + dip(24.0), box.top + dip(56.0),
                             box.right - dip(24.0), box.top + dip(86.0)),
                 m_formats.baseLeft.Get(), m_theme.colors.muted);
        // 输入框衬底与搜索/关键词框同款：panelAlt 底 + signal 边
        const D2D1_RECT_F editBox = promptEditRect();
        fillRoundRect(editBox, m_theme.colors.panelAlt);
        strokeRoundRect(editBox, m_theme.colors.signal,
                        std::max(1.0f, dip(m_theme.metrics.borderWidth)));
        drawText(L"回车确定 · Esc 取消",
                 D2D1::RectF(box.left + dip(24.0), box.top + dip(138.0),
                             box.right - dip(24.0), box.top + dip(162.0)),
                 m_formats.smallLeft.Get(), m_theme.colors.muted);
        for (const PanelHit &hit : m_overlayHits) {
            if (hit.action == kOverlayCancel) {
                drawPanelButton(hit.rect, L"取消", false,
                                m_overlayHover == kOverlayCancel);
            } else if (hit.action == kOverlayPromptOk) {
                // 确定键信号色主按钮（与通知条/当前歌词同色系）
                fillRoundRect(hit.rect, m_theme.colors.signal);
                strokeRoundRect(hit.rect,
                                m_overlayHover == kOverlayPromptOk
                                    ? m_theme.colors.buttonHover
                                    : m_theme.colors.signal,
                                dip(m_theme.metrics.borderWidth));
                drawText(L"确定", hit.rect, m_formats.smallCenter.Get(),
                         m_theme.colors.bg);
            }
        }
        return;
    }

    // 删除确认正文
    const int count = static_cast<int>(m_pendingDeleteRows.size());
    std::wstring headline;
    if (count == 1) {
        PlaylistModel *playlist = m_controller.playlist();
        const int source = playlist->sourceIndexAtRow(m_pendingDeleteRows[0]);
        const std::wstring title =
            source >= 0 ? playlist->trackAt(source).title : L"";
        headline = L"确定从播放列表删除《" + title + L"》吗？";
    } else {
        headline = L"确定从播放列表删除选中的 " + std::to_wstring(count) +
                   L" 首歌曲吗？";
    }
    drawText(headline,
             D2D1::RectF(box.left + dip(24.0), box.top + dip(58.0),
                         box.right - dip(24.0), box.top + dip(92.0)),
             m_formats.baseLeft.Get(), m_theme.colors.ink);
    drawText(L"仅从播放列表移除，不会删除磁盘上的文件。",
             D2D1::RectF(box.left + dip(24.0), box.top + dip(94.0),
                         box.right - dip(24.0), box.top + dip(124.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
    for (const PanelHit &hit : m_overlayHits) {
        if (hit.action == kOverlayCancel) {
            drawPanelButton(hit.rect, L"取消", false,
                            m_overlayHover == kOverlayCancel);
        } else if (hit.action == kOverlayConfirmDelete) {
            // 删除按钮红色
            fillRoundRect(hit.rect, m_theme.colors.accent);
            strokeRoundRect(hit.rect,
                            m_overlayHover == kOverlayConfirmDelete
                                ? m_theme.colors.buttonHover
                                : m_theme.colors.accent,
                            dip(m_theme.metrics.borderWidth));
            drawText(L"删除", hit.rect, m_formats.smallCenter.Get(),
                     m_theme.colors.ink);
        }
    }
}

void JTApp::setVolumeFromX(float x)
{
    const float width = rectWidth(m_layout.volumeTrack);
    if (width <= 0.0f)
        return;
    const double volume = std::clamp(
        static_cast<double>((x - m_layout.volumeTrack.left) / width), 0.0, 1.0);
    m_controller.player()->setVolume(volume);
    // 只刷音量区（含旋钮），拖动中不全窗重绘
    invalidateRect(D2D1::RectF(m_layout.volumeTrack.left - dip(10.0),
                               m_layout.volumeTrack.top - dip(28.0),
                               m_layout.volumeTrack.right + dip(10.0),
                               m_layout.volumeTrack.bottom + dip(28.0)));
}

void JTApp::activateButton(ButtonId id)
{
    switch (id) {
    case ButtonId::AddFiles:
        addFilesDialog();
        break;
    case ButtonId::AddFolder:
        addFolderDialog();
        break;
    case ButtonId::DeleteSelected:
        deleteSelectedRows();
        break;
    case ButtonId::ClearPlaylist: {
        const int count = m_controller.playlist()->totalCount();
        if (count > 0) {
            const std::wstring prompt = L"清空播放列表？共 " +
                std::to_wstring(count) + L" 首（不删除本地文件）。";
            if (::MessageBoxW(m_hwnd, prompt.c_str(), L"JT Player",
                              MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) !=
                IDYES)
                break;
        }
        m_controller.playlist()->clear();
        m_selectedRows.clear();
        m_focusRow = -1;
        m_anchorRow = -1;
        m_listScrollY = 0.0;
        break;
    }
    case ButtonId::Gear:
        openPanel(Panel::Settings);
        break;
    case ButtonId::OnlineSearch:
        openPanel(Panel::OnlineSearch);
        break;
    case ButtonId::Vocal:
        m_controller.player()->toggleVocal();
        break;
    case ButtonId::Eq:
        openPanel(Panel::Eq);
        break;
    case ButtonId::Previous:
        m_controller.playPrevious();
        break;
    case ButtonId::PlayPause:
        m_controller.togglePlayPause();
        break;
    case ButtonId::Next:
        m_controller.playNext();
        break;
    case ButtonId::Repeat:
        m_controller.cycleRepeatMode();
        break;
    case ButtonId::Minimize:
        ::ShowWindow(m_hwnd, SW_MINIMIZE);
        break;
    case ButtonId::Maximize:
        ::ShowWindow(m_hwnd, ::IsZoomed(m_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        break;
    case ButtonId::Close:
        ::PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
        break;
    case ButtonId::None:
        break;
    }
    invalidate();
}

void JTApp::addFilesDialog()
{
    std::vector<wchar_t> buffer(65536, L'\0');
    static const wchar_t filter[] =
        L"音频/歌单文件\0*.mp3;*.flac;*.ogg;*.wav;*.m4a;*.aac;*.opus;*.webm;*.mp4;*.wma;*.ape;*.dsf;*.dff;*.aiff;*.aif;*.m3u;*.m3u8;*.pls\0"
        L"所有文件\0*.*\0";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST |
                OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn))
        return;

    std::vector<std::wstring> paths;
    const wchar_t *p = buffer.data();
    std::wstring first(p);
    p += first.size() + 1;
    if (*p == L'\0') {
        paths.push_back(first);
    } else {
        while (*p != L'\0') {
            std::wstring name(p);
            paths.push_back(first + L"\\" + name);
            p += name.size() + 1;
        }
    }
    if (!paths.empty())
        m_controller.addPathsAndPlay(paths);
}

void JTApp::addFolderDialog(const std::wstring &category, bool playFirst)
{
    BROWSEINFOW bi = {};
    bi.hwndOwner = m_hwnd;
    bi.lpszTitle = L"选择音乐文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl)
        return;
    wchar_t path[MAX_PATH] = {};
    const bool ok = SHGetPathFromIDListW(pidl, path) != FALSE;
    CoTaskMemFree(pidl);
    if (!ok)
        return;
    const int before = m_controller.playlist()->totalCount();
    const int added =
        m_controller.playlist()->addFolderPath(path, category);
    if (playFirst && m_controller.playlist()->totalCount() > before)
        m_controller.playAtIndex(before);
    else if (!playFirst)
        showNotice(added > 0
                       ? L"已导入文件夹：新增 "
                             + std::to_wstring(added) + L" 首"
                       : L"文件夹里没有新增歌曲");
    invalidate();
}

void JTApp::handleDroppedFiles(HDROP drop)
{
    const UINT count = ::DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    std::vector<std::wstring> files;
    int firstAdded = -1;
    for (UINT i = 0; i < count; ++i) {
        const UINT len = ::DragQueryFileW(drop, i, nullptr, 0);
        if (len == 0)
            continue;
        std::vector<wchar_t> buf(len + 1, L'\0');
        if (::DragQueryFileW(drop, i, buf.data(), len + 1) == 0)
            continue;
        std::wstring path(buf.data());
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            const int before = m_controller.playlist()->totalCount();
            m_controller.playlist()->addFolderPath(path);
            if (firstAdded < 0 &&
                m_controller.playlist()->totalCount() > before)
                firstAdded = before;
        } else {
            files.push_back(std::move(path));
        }
    }
    ::DragFinish(drop);
    if (!files.empty()) {
        const int before = m_controller.playlist()->totalCount();
        m_controller.playlist()->addPaths(files);
        if (firstAdded < 0 && m_controller.playlist()->totalCount() > before)
            firstAdded = before;
    }
    if (firstAdded >= 0)
        m_controller.playAtIndex(firstAdded);
    invalidate();
}

// ---------------------------------------------------------------------------
// W4 浮层面板：EQ（9 段滑杆/预设/开关/VOCAL）与设置（歌词字号/颜色/
// 偏移、在线歌词、音量、循环模式、换肤、EQ 入口、关于）。
// 主窗内居中浮层，绘制与命中共用 buildPanelHits 的几何；
// 颜色/字体全部读 Theme token。点击面板外或 Esc 关闭。
// ---------------------------------------------------------------------------
namespace {

// 歌词当前行预设色（用户可选值，非界面绘制色）
const wchar_t *const kLyricsColorPresets[] = {
    L"#3DDBD9", L"#D4A84B", L"#FF5A5A",
    L"#3ECF8E", L"#ECEAE6", L"#B48CF2",
};
constexpr int kLyricsColorPresetCount = 6;

// 窄字符串标签是 UTF-8（/utf-8 编译，EQ 预设中文名等），必须走
// UTF-8 解码转宽字符；逐字节 widen 会把中文拆成乱码。
std::wstring widenLabel(const char *s)
{
    return s ? text::utf8ToWide(s) : std::wstring();
}

} // namespace

std::wstring JTApp::exeDir() const
{
    wchar_t exePath[MAX_PATH] = {};
    if (::GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
        return std::wstring();
    std::wstring dir(exePath);
    const size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring()
                                       : dir.substr(0, slash);
}

void JTApp::refreshSkinList()
{
    m_skinStems.clear();
    const std::wstring pattern = exeDir() + L"\\skins\\*.json";
    WIN32_FIND_DATAW findData = {};
    HANDLE findHandle = ::FindFirstFileW(pattern.c_str(), &findData);
    if (findHandle != INVALID_HANDLE_VALUE) {
        do {
            if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            std::wstring name(findData.cFileName);
            if (name.size() > 5)
                m_skinStems.push_back(name.substr(0, name.size() - 5));
        } while (::FindNextFileW(findHandle, &findData));
        ::FindClose(findHandle);
    }
    std::sort(m_skinStems.begin(), m_skinStems.end(),
              [](const std::wstring &a, const std::wstring &b) {
                  if (a == L"default")
                      return true;
                  if (b == L"default")
                      return false;
                  return a < b;
              });
    if (m_skinStems.empty())
        m_skinStems.push_back(L"default");
}

void JTApp::applySkin(const std::wstring &skinStem, bool persist)
{
    // 先回内置默认再逐字段覆盖：缺字段/坏值自动回退，坏皮肤不影响使用
    theme::Theme next = theme::defaultTheme();
    const std::wstring path =
        exeDir() + L"\\skins\\" + skinStem + L".json";
    const bool loaded = theme::loadFromFile(next, path);
    if (!loaded && skinStem != L"default") {
        showNotice(L"皮肤加载失败，已回退默认");
        m_theme = theme::defaultTheme();
        theme::loadFromFile(m_theme, exeDir() + L"\\skins\\default.json");
        if (persist)
            m_controller.setSkinName(L"default");
    } else {
        m_theme = next;
        if (persist)
            m_controller.setSkinName(skinStem);
    }
    m_formatsDirty = true;  // 字体可能变
    m_coverKey.clear();     // 背景贴图可能变
    layoutSearchEdit();     // 搜索框字体/底色随 Theme
    invalidate();
}

void JTApp::openPanel(Panel panel)
{
    m_panel = panel;
    m_panelDragAction = 0;
    if (panel == Panel::Settings)
        refreshSkinList();
    if (m_searchEdit)
        ::ShowWindow(m_searchEdit, SW_HIDE); // 子窗口会压在浮层上
    applyWindowRegion(); // 面板打开：临时矩形，面板四角不被猫形裁掉
    layoutPanelEdit();
    if (panel == Panel::OnlineSearch && m_panelEdit) {
        ::SetFocus(m_panelEdit); // 打开即输入关键词
        if (text::trim(panelEditText()).empty() && !m_onlineSearching)
            doOnlineSearch(1); // 搜索框为空：显示该平台热歌 Top50
    }
    invalidate();
}

void JTApp::closePanel()
{
    m_panel = Panel::None;
    m_panelDragAction = 0;
    m_panelHoverAction = 0;
    layoutPanelEdit(); // 面板关 -> 隐藏面板输入框
    refreshSearchEditVisibility(); // 猫形保持隐藏，经典恢复搜索框
    applyWindowRegion();           // 关面板恢复猫形轮廓
    invalidate();
}

D2D1_RECT_F JTApp::panelRect() const
{
    const D2D1_RECT_F client = m_layout.client;
    const float wantW = dip(m_panel == Panel::Eq ? 680.0
                            : m_panel == Panel::OnlineSearch ? 880.0
                                                             : 700.0);
    const float wantH = dip(m_panel == Panel::Eq ? 440.0
                            : m_panel == Panel::OnlineSearch ? 660.0
                                                             : 740.0);
    const float width = std::min(wantW, std::max(dip(320.0),
                                                 rectWidth(client) - dip(32.0)));
    const float height = std::min(wantH, std::max(dip(320.0),
                                                  rectHeight(client) - dip(32.0)));
    const float left = client.left + (rectWidth(client) - width) * 0.5f;
    const float top = client.top + (rectHeight(client) - height) * 0.5f;
    return D2D1::RectF(left, top, left + width, top + height);
}

JTApp::SettingsRows JTApp::settingsRows() const
{
    // 通用页四类：播放 / 歌词 / 界面 / 关于。类标题 22dip、行距 34dip、
    // 控件高 28dip，整页塞进 700dip 面板（状态行在 repo 下方）。
    SettingsRows r;
    r.playHeader = 90.0f;
    r.autoPlay = 114.0f;
    r.volume = 148.0f;
    r.repeat = 182.0f;
    r.eq = 216.0f;
    r.lyricsHeader = 252.0f;
    r.font = 276.0f;
    r.color = 310.0f;
    r.offset = 344.0f;
    r.online = 378.0f;
    r.bg = 412.0f;
    r.uiHeader = 448.0f;
    r.skin = 472.0f;
    r.uiMode = 506.0f;
    r.tray = 540.0f;
    r.aboutHeader = 576.0f;
    r.aboutLine1 = 598.0f;
    r.repo = 624.0f;
    return r;
}

std::vector<JTApp::PanelHit> JTApp::buildPanelHits() const
{
    std::vector<PanelHit> hits;
    if (m_panel == Panel::None)
        return hits;
    const D2D1_RECT_F panel = panelRect();
    const float padX = dip(24.0);
    auto add = [&](D2D1_RECT_F rect, int action, int arg = 0) {
        PanelHit hit;
        hit.rect = rect;
        hit.action = action;
        hit.arg = arg;
        hits.push_back(hit);
    };
    // 关闭按钮（右上角）
    add(D2D1::RectF(panel.right - dip(48.0), panel.top + dip(6.0),
                    panel.right - dip(12.0), panel.top + dip(42.0)),
        kPanelClose);

    if (m_panel == Panel::Eq) {
        // 预设行：9 档
        const float presetY = panel.top + dip(56.0);
        const float presetW =
            (rectWidth(panel) - padX * 2 - dip(6.0) * 8) / 9.0f;
        for (int i = 0; i < 9; ++i) {
            const float left = panel.left + padX + i * (presetW + dip(6.0));
            add(D2D1::RectF(left, presetY, left + presetW,
                            presetY + dip(34.0)),
                kPanelEqPreset, i);
        }
        // 9 段竖滑杆（左侧留 dB 刻度区）
        const float sliderTop = panel.top + dip(122.0);
        const float sliderBottom = panel.top + dip(352.0);
        const float colW = (rectWidth(panel) - dip(88.0)) / 9.0f;
        for (int i = 0; i < eq::kBandCount; ++i) {
            const float left = panel.left + dip(64.0) + i * colW;
            add(D2D1::RectF(left, sliderTop, left + colW, sliderBottom),
                kPanelEqBand, i);
        }
        // 底行：EQ 开关 / VOCAL / 关闭
        const float rowY = panel.bottom - dip(48.0);
        add(D2D1::RectF(panel.left + padX, rowY,
                        panel.left + padX + dip(118.0), rowY + dip(34.0)),
            kPanelEqToggle);
        add(D2D1::RectF(panel.left + padX + dip(130.0), rowY,
                        panel.left + padX + dip(248.0), rowY + dip(34.0)),
            kPanelVocalToggle);
        add(D2D1::RectF(panel.right - padX - dip(90.0), rowY,
                        panel.right - padX, rowY + dip(34.0)),
            kPanelClose);
        return hits;
    }

    if (m_panel == Panel::OnlineSearch) {
        // 平台页签：酷我 / 网易云 / QQ
        for (int i = 0; i < 3; ++i) {
            const float left = panel.left + padX + i * dip(110.0);
            add(D2D1::RectF(left, panel.top + dip(50.0), left + dip(102.0),
                            panel.top + dip(82.0)),
                kPanelOnlinePlatform, i);
        }
        add(D2D1::RectF(panel.right - padX - dip(200.0), panel.top + dip(50.0),
                        panel.right - padX, panel.top + dip(82.0)),
            kPanelOpenSources);
        // 关键词框（EDIT 本体在 panelEditRect）+ 搜索按钮
        add(D2D1::RectF(panel.right - padX - dip(120.0), panel.top + dip(96.0),
                        panel.right - padX, panel.top + dip(138.0)),
            kPanelOnlineSearchGo);
        // 结果行：试听/下载按钮先加（命中共用先匹配），再整行选中
        const D2D1_RECT_F listRect = onlineListRect(panel);
        const float rowH = dip(44.0);
        const int count = static_cast<int>(m_onlineResults.size());
        for (int i = 0; i < count; ++i) {
            const float y = listRect.top + i * rowH -
                            static_cast<float>(m_onlineScrollY);
            if (y + rowH < listRect.top || y > listRect.bottom)
                continue;
            add(D2D1::RectF(listRect.right - dip(168.0), y + dip(6.0),
                            listRect.right - dip(92.0), y + rowH - dip(6.0)),
                kPanelOnlinePreview, i);
            add(D2D1::RectF(listRect.right - dip(84.0), y + dip(6.0),
                            listRect.right - dip(8.0), y + rowH - dip(6.0)),
                kPanelOnlineDownload, i);
        }
        for (int i = 0; i < count; ++i) {
            const float y = listRect.top + i * rowH -
                            static_cast<float>(m_onlineScrollY);
            if (y + rowH < listRect.top || y > listRect.bottom)
                continue;
            add(D2D1::RectF(listRect.left, std::max(y, listRect.top),
                            listRect.right,
                            std::min(y + rowH, listRect.bottom)),
                kPanelOnlineRow, i);
        }
        // 底行：上一页/下一页 + 停止试听
        const float rowY = panel.bottom - dip(52.0);
        add(D2D1::RectF(panel.left + padX, rowY,
                        panel.left + padX + dip(100.0), rowY + dip(36.0)),
            kPanelOnlinePrevPage);
        add(D2D1::RectF(panel.left + padX + dip(112.0), rowY,
                        panel.left + padX + dip(212.0), rowY + dip(36.0)),
            kPanelOnlineNextPage);
        if (m_controller.previewActive())
            add(D2D1::RectF(panel.right - padX - dip(160.0), rowY,
                            panel.right - padX, rowY + dip(36.0)),
                kPanelOnlineStopPreview);
        return hits;
    }

    // 设置面板页签：通用 / 音源
    for (int i = 0; i < 2; ++i) {
        const float left = panel.left + padX + i * dip(110.0);
        add(D2D1::RectF(left, panel.top + dip(50.0), left + dip(102.0),
                        panel.top + dip(82.0)),
            kPanelSettingsTab, i);
    }
    if (m_settingsTab == 1) {
        // 音源页：导入按钮 + 音源列表（最多显示 6 个）+ 下载设置
        add(D2D1::RectF(panel.left + padX, panel.top + dip(98.0),
                        panel.left + padX + dip(180.0),
                        panel.top + dip(132.0)),
            kPanelSourceImport);
        add(D2D1::RectF(panel.left + padX + dip(192.0), panel.top + dip(98.0),
                        panel.left + padX + dip(372.0),
                        panel.top + dip(132.0)),
            kPanelSourceImportUrl);
        add(D2D1::RectF(panel.left + padX + dip(384.0), panel.top + dip(98.0),
                        panel.left + padX + dip(564.0),
                        panel.top + dip(132.0)),
            kPanelSourceUpdateAll);
        const double listTop = m_urlImportMode ? 192.0 : 146.0;
        if (m_urlImportMode)
            add(D2D1::RectF(panel.right - padX - dip(160.0),
                            panel.top + dip(144.0), panel.right - padX,
                            panel.top + dip(186.0)),
                kPanelSourceImportUrlGo);
        const int sourceCount = std::min<int>(
            static_cast<int>(m_controller.sourceEngine()->sources().size()),
            6);
        for (int i = 0; i < sourceCount; ++i) {
            const float y = panel.top + dip(listTop + i * 46.0);
            const float btnY = y + dip(2.0);
            const float right = panel.right - padX;
            add(D2D1::RectF(right - dip(288.0), btnY, right - dip(216.0),
                            btnY + dip(32.0)),
                kPanelSourceToggle, i);
            add(D2D1::RectF(right - dip(208.0), btnY, right - dip(160.0),
                            btnY + dip(32.0)),
                kPanelSourceUp, i);
            add(D2D1::RectF(right - dip(152.0), btnY, right - dip(104.0),
                            btnY + dip(32.0)),
                kPanelSourceDown, i);
            add(D2D1::RectF(right - dip(96.0), btnY, right,
                            btnY + dip(32.0)),
                kPanelSourceRemove, i);
        }
        const float dlY = panel.top + dip(listTop + 6 * 46.0 + 10.0);
        add(D2D1::RectF(panel.left + dip(150.0), dlY,
                        panel.left + dip(310.0), dlY + dip(34.0)),
            kPanelDownloadDir);
        for (int i = 0; i < 4; ++i) {
            const float left = panel.left + dip(150.0) + i * dip(122.0);
            add(D2D1::RectF(left, dlY + dip(46.0), left + dip(114.0),
                            dlY + dip(80.0)),
                kPanelDownloadQuality, i);
        }
        return hits;
    }

    // 设置面板（通用页）：播放 / 歌词 / 界面 / 关于四类，
    // 标签列 24..140，控件从 150 起，行 Y 见 settingsRows()
    const SettingsRows rows = settingsRows();
    const float ctrlX = panel.left + dip(150.0);
    const float sliderRight = panel.left + dip(500.0);
    const float ctrlH = dip(28.0);
    auto rowTop = [&](float row) { return panel.top + dip(row); };
    auto sliderHit = [&](float row, int action) {
        add(D2D1::RectF(ctrlX, rowTop(row), sliderRight,
                        rowTop(row) + ctrlH),
            action);
    };
    auto buttonHit = [&](float row, double width, int action, int arg = 0) {
        add(D2D1::RectF(ctrlX, rowTop(row), ctrlX + dip(width),
                        rowTop(row) + ctrlH),
            action, arg);
    };
    // 播放：打开播放 / 音量 / 循环模式 / 均衡器
    buttonHit(rows.autoPlay, 118.0, kPanelAutoPlayToggle);
    sliderHit(rows.volume, kPanelVolumeSlider);
    for (int i = 0; i < 3; ++i) {
        const float left = ctrlX + i * dip(122.0);
        add(D2D1::RectF(left, rowTop(rows.repeat), left + dip(114.0),
                        rowTop(rows.repeat) + ctrlH),
            kPanelRepeatMode, i);
    }
    buttonHit(rows.eq, 160.0, kPanelOpenEq);
    // 歌词：字号 / 当前行颜色 / 偏移 / 在线歌词
    sliderHit(rows.font, kPanelFontSlider);
    for (int i = 0; i < kLyricsColorPresetCount; ++i) {
        const float left = ctrlX + i * dip(44.0);
        add(D2D1::RectF(left, rowTop(rows.color) + dip(1.0),
                        left + dip(36.0), rowTop(rows.color) + dip(27.0)),
            kPanelColorSwatch, i);
    }
    add(D2D1::RectF(ctrlX + dip(272.0), rowTop(rows.color),
                    ctrlX + dip(356.0), rowTop(rows.color) + ctrlH),
        kPanelColorCustom);
    sliderHit(rows.offset, kPanelOffsetSlider);
    buttonHit(rows.online, 118.0, kPanelOnlineToggle);
    // 背景封面开关 + 自定义文件夹轮播（选择/清除）
    buttonHit(rows.bg, 118.0, kPanelLyricsBgToggle);
    add(D2D1::RectF(ctrlX + dip(130.0), rowTop(rows.bg),
                    ctrlX + dip(290.0), rowTop(rows.bg) + ctrlH),
        kPanelLyricsBgDir);
    add(D2D1::RectF(ctrlX + dip(302.0), rowTop(rows.bg),
                    ctrlX + dip(386.0), rowTop(rows.bg) + ctrlH),
        kPanelLyricsBgClear);
    // 界面：皮肤（一行最多 4 个）/ 界面模式 / 关闭到托盘
    const int skinCount =
        std::min<int>(static_cast<int>(m_skinStems.size()), 4);
    for (int i = 0; i < skinCount; ++i) {
        const float left = ctrlX + i * dip(122.0);
        add(D2D1::RectF(left, rowTop(rows.skin), left + dip(114.0),
                        rowTop(rows.skin) + ctrlH),
            kPanelSkinChoice, i);
    }
    for (int i = 0; i < 2; ++i) {
        const float left = ctrlX + i * dip(122.0);
        add(D2D1::RectF(left, rowTop(rows.uiMode), left + dip(114.0),
                        rowTop(rows.uiMode) + ctrlH),
            kPanelUiMode, i);
    }
    buttonHit(rows.tray, 118.0, kPanelCloseToTrayToggle);
    // 关于：GitHub 仓库链接 + 检查更新图标
    add(D2D1::RectF(ctrlX, rowTop(rows.repo), ctrlX + dip(300.0),
                    rowTop(rows.repo) + ctrlH),
        kPanelRepoLink);
    add(D2D1::RectF(ctrlX + dip(312.0), rowTop(rows.repo),
                    ctrlX + dip(348.0), rowTop(rows.repo) + ctrlH),
        kPanelCheckUpdate);
    return hits;
}

const JTApp::PanelHit *JTApp::panelHitAt(float x, float y) const
{
    for (const PanelHit &hit : m_panelHits) {
        if (contains(hit.rect, x, y))
            return &hit;
    }
    return nullptr;
}

void JTApp::drawPanelButton(const D2D1_RECT_F &rect,
                            const std::wstring &label, bool active,
                            bool hover)
{
    fillRoundRect(rect,
                  active ? m_theme.colors.accent : m_theme.colors.panelAlt);
    strokeRoundRect(rect,
                    hover ? m_theme.colors.buttonHover : m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));
    drawText(label, insetRect(rect, dip(4.0), 0.0f),
             m_formats.smallCenter.Get(), m_theme.colors.ink);
}

void JTApp::drawHSlider(const D2D1_RECT_F &track, double ratio)
{
    ratio = std::clamp(ratio, 0.0, 1.0);
    const float cy = (track.top + track.bottom) * 0.5f;
    D2D1_RECT_F bar = D2D1::RectF(track.left, cy - dip(3.0), track.right,
                                  cy + dip(3.0));
    fillRoundRect(bar, m_theme.colors.waveformUnplayed);
    D2D1_RECT_F filled = bar;
    filled.right = bar.left + rectWidth(bar) * static_cast<float>(ratio);
    fillRoundRect(filled, m_theme.colors.signal);
    m_brush->SetColor(toD2D(m_theme.colors.ink));
    m_renderTarget->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(filled.right, cy), dip(8.0), dip(8.0)),
        m_brush.Get());
}

void JTApp::drawPanel()
{
    if (m_panel == Panel::None)
        return;
    m_panelHits = buildPanelHits();
    // 遮罩压暗主界面（浮层绘制时遮罩已由主层画，见 onPaint）
    if (!m_drawingOverlayLayer)
        fillRect(m_layout.client, m_theme.colors.bg, 0.62f);
    const D2D1_RECT_F panel = panelRect();
    fillRoundRect(panel, m_theme.colors.panel);
    strokeRoundRect(panel, m_theme.colors.line,
                    std::max(1.0f, dip(m_theme.metrics.borderWidth)));
    drawText(m_panel == Panel::Eq ? L"均衡器 EQ"
             : m_panel == Panel::OnlineSearch ? L"在线搜索"
                                              : L"设置",
             D2D1::RectF(panel.left + dip(24.0), panel.top + dip(6.0),
                         panel.right - dip(60.0), panel.top + dip(42.0)),
             m_formats.titleLeft.Get(), m_theme.colors.ink);
    // 关闭 ×
    for (const PanelHit &hit : m_panelHits) {
        if (hit.action == kPanelClose &&
            hit.rect.top < panel.top + dip(48.0)) {
            const bool hover = m_panelHoverAction == kPanelClose;
            if (hover)
                fillRoundRect(hit.rect, m_theme.colors.accent);
            const float cx = (hit.rect.left + hit.rect.right) * 0.5f;
            const float cy = (hit.rect.top + hit.rect.bottom) * 0.5f;
            const float g = dip(6.0);
            const float stroke = std::max(1.0f, dip(1.4));
            drawLine(cx - g, cy - g, cx + g, cy + g, m_theme.colors.ink,
                     stroke);
            drawLine(cx - g, cy + g, cx + g, cy - g, m_theme.colors.ink,
                     stroke);
        }
    }
    if (m_panel == Panel::Eq)
        drawEqPanel(panel);
    else if (m_panel == Panel::OnlineSearch)
        drawOnlineSearchPanel(panel);
    else
        drawSettingsPanel(panel);
}

void JTApp::drawEqPanel(const D2D1_RECT_F &panel)
{
    PlayerEngine *player = m_controller.player();
    const bool enabled = player->eqEnabled();
    auto hovered = [&](int action, int arg) {
        return m_panelHoverAction == action && m_panelHoverArg == arg;
    };
    for (const PanelHit &hit : m_panelHits) {
        switch (hit.action) {
        case kPanelEqPreset: {
            const auto &preset = eq::presets()[hit.arg];
            drawPanelButton(hit.rect,
                            widenLabel(preset.label) + L" " +
                                widenLabel(preset.name),
                            enabled && player->eqPreset() == hit.arg,
                            hovered(hit.action, hit.arg));
            break;
        }
        case kPanelEqToggle:
            drawPanelButton(hit.rect, enabled ? L"EQ 开" : L"EQ 关", enabled,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelVocalToggle: {
            const bool vocal = enabled &&
                player->eqPreset() == eq::vocalPresetIndex();
            drawPanelButton(hit.rect, L"VOCAL 人声", vocal,
                            hovered(hit.action, hit.arg));
            break;
        }
        case kPanelClose:
            if (hit.rect.top > panel.top + dip(48.0))
                drawPanelButton(hit.rect, L"关闭", false,
                                hovered(hit.action, hit.arg));
            break;
        default:
            break;
        }
    }
    if (!player->eqAvailable()) {
        drawText(L"bass_fx.dll 缺失，EQ 不可用",
                 D2D1::RectF(panel.left + dip(24.0), panel.top + dip(94.0),
                             panel.right - dip(24.0), panel.top + dip(118.0)),
                 m_formats.smallLeft.Get(), m_theme.colors.accent);
    }
    // dB 刻度线 + 标签
    const float sliderTop = panel.top + dip(122.0);
    const float sliderBottom = panel.top + dip(352.0);
    const int dbMarks[] = {12, 6, 0, -6, -12};
    for (int db : dbMarks) {
        const float y = sliderBottom -
            static_cast<float>((db + 12) / 24.0) *
                (sliderBottom - sliderTop);
        drawLine(panel.left + dip(64.0), y, panel.right - dip(24.0), y,
                 db == 0 ? m_theme.colors.muted : m_theme.colors.line,
                 dip(m_theme.metrics.borderWidth), db == 0 ? 0.7f : 0.4f);
        wchar_t buf[16] = {};
        swprintf_s(buf, L"%+d", db);
        drawText(buf,
                 D2D1::RectF(panel.left + dip(16.0), y - dip(11.0),
                             panel.left + dip(58.0), y + dip(11.0)),
                 m_formats.monoRight.Get(), m_theme.colors.muted);
    }
    // 9 段竖滑杆：增益值在上、频点在下
    for (const PanelHit &hit : m_panelHits) {
        if (hit.action != kPanelEqBand)
            continue;
        const int band = hit.arg;
        const double gain = player->eqGain(band);
        const float cx = (hit.rect.left + hit.rect.right) * 0.5f;
        const float top = hit.rect.top;
        const float bottom = hit.rect.bottom;
        const float midY = (top + bottom) * 0.5f;
        const float knobY = bottom -
            static_cast<float>((gain + 12.0) / 24.0) * (bottom - top);
        // 轨道 + 从 0dB 到当前值的填充
        fillRoundRect(D2D1::RectF(cx - dip(3.0), top, cx + dip(3.0), bottom),
                      m_theme.colors.waveformUnplayed);
        fillRoundRect(D2D1::RectF(cx - dip(3.0), std::min(midY, knobY),
                                  cx + dip(3.0), std::max(midY, knobY)),
                      enabled ? m_theme.colors.signal
                              : m_theme.colors.disabled);
        m_brush->SetColor(toD2D(enabled ? m_theme.colors.ink
                                        : m_theme.colors.disabled));
        m_renderTarget->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(cx, knobY), dip(9.0), dip(9.0)),
            m_brush.Get());
        wchar_t gainBuf[16] = {};
        swprintf_s(gainBuf, L"%+.1f", gain);
        drawText(gainBuf,
                 D2D1::RectF(hit.rect.left, top - dip(28.0), hit.rect.right,
                             top - dip(4.0)),
                 m_formats.monoCenter.Get(),
                 enabled ? m_theme.colors.signal : m_theme.colors.muted);
        drawText(widenLabel(eq::bandLabels()[band]),
                 D2D1::RectF(hit.rect.left, bottom + dip(4.0), hit.rect.right,
                             bottom + dip(28.0)),
                 m_formats.monoCenter.Get(), m_theme.colors.muted);
    }
    drawText(L"拖动滑杆实时生效，改动自动存为自定义预设",
             D2D1::RectF(panel.left + dip(270.0), panel.bottom - dip(48.0),
                         panel.right - dip(130.0), panel.bottom - dip(14.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
}

void JTApp::drawSettingsPanel(const D2D1_RECT_F &panel)
{
    // 页签：通用 / 音源
    for (const PanelHit &hit : m_panelHits) {
        if (hit.action != kPanelSettingsTab)
            continue;
        drawPanelButton(hit.rect, hit.arg == 0 ? L"通用" : L"音源",
                        m_settingsTab == hit.arg,
                        m_panelHoverAction == hit.action &&
                            m_panelHoverArg == hit.arg);
    }
    if (m_settingsTab == 1) {
        drawSourcesTab(panel);
        return;
    }
    PlayerEngine *player = m_controller.player();
    auto hovered = [&](int action, int arg) {
        return m_panelHoverAction == action && m_panelHoverArg == arg;
    };
    const SettingsRows rows = settingsRows();
    // 分类标题：小字强调色 + 横线，与下方行区分开
    auto sectionHeader = [&](const wchar_t *title, float row) {
        const float y = panel.top + dip(row);
        drawText(title,
                 D2D1::RectF(panel.left + dip(24.0), y,
                             panel.left + dip(140.0), y + dip(22.0)),
                 m_formats.smallLeft.Get(), m_theme.colors.signal);
        drawLine(panel.left + dip(150.0), y + dip(11.0),
                 panel.right - dip(24.0), y + dip(11.0),
                 m_theme.colors.line, dip(m_theme.metrics.borderWidth),
                 0.6f);
    };
    sectionHeader(L"播放", rows.playHeader);
    sectionHeader(L"歌词", rows.lyricsHeader);
    sectionHeader(L"界面", rows.uiHeader);
    sectionHeader(L"关于", rows.aboutHeader);
    const struct {
        const wchar_t *label;
        float row;
    } rowLabels[] = {
        {L"打开播放", rows.autoPlay}, {L"音量", rows.volume},
        {L"循环模式", rows.repeat},   {L"均衡器", rows.eq},
        {L"歌词字号", rows.font},     {L"当前行颜色", rows.color},
        {L"歌词偏移", rows.offset},   {L"在线歌词", rows.online},
        {L"背景封面", rows.bg},
        {L"皮肤", rows.skin},         {L"界面模式", rows.uiMode},
        {L"关闭到托盘", rows.tray},
    };
    for (const auto &item : rowLabels) {
        const float y = panel.top + dip(item.row);
        drawText(item.label,
                 D2D1::RectF(panel.left + dip(24.0), y,
                             panel.left + dip(140.0), y + dip(28.0)),
                 m_formats.baseLeft.Get(), m_theme.colors.ink);
    }
    const float valueX = panel.left + dip(514.0);
    for (const PanelHit &hit : m_panelHits) {
        switch (hit.action) {
        case kPanelAutoPlayToggle:
            drawPanelButton(
                hit.rect, m_controller.autoPlayOnOpen() ? L"开" : L"关",
                m_controller.autoPlayOnOpen(),
                hovered(hit.action, hit.arg));
            drawText(L"启动时自动续播上次曲目",
                     D2D1::RectF(hit.rect.right + dip(14.0), hit.rect.top,
                                 panel.right - dip(24.0), hit.rect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            break;
        case kPanelFontSlider: {
            drawHSlider(hit.rect,
                        (m_controller.lyricsFontSize() - 14) / 46.0);
            drawText(std::to_wstring(m_controller.lyricsFontSize()) + L" px",
                     D2D1::RectF(valueX, hit.rect.top, panel.right - dip(24.0),
                                 hit.rect.bottom),
                     m_formats.monoLeft.Get(), m_theme.colors.signal);
            break;
        }
        case kPanelColorSwatch: {
            theme::Color swatch = m_theme.colors.signal;
            theme::parseColor(kLyricsColorPresets[hit.arg], swatch);
            fillRoundRect(hit.rect, swatch);
            const bool current =
                m_controller.lyricsColor() == kLyricsColorPresets[hit.arg];
            strokeRoundRect(hit.rect,
                            current ? m_theme.colors.ink
                                    : m_theme.colors.line,
                            current ? dip(2.0)
                                    : dip(m_theme.metrics.borderWidth));
            break;
        }
        case kPanelColorCustom: {
            theme::Color current = m_theme.colors.signal;
            theme::parseColor(m_controller.lyricsColor(), current);
            fillRoundRect(D2D1::RectF(hit.rect.left, hit.rect.top + dip(2.0),
                                      hit.rect.left + dip(30.0),
                                      hit.rect.bottom - dip(2.0)),
                          current);
            strokeRoundRect(hit.rect,
                            hovered(hit.action, hit.arg)
                                ? m_theme.colors.buttonHover
                                : m_theme.colors.line,
                            dip(m_theme.metrics.borderWidth));
            drawText(L"自定义",
                     D2D1::RectF(hit.rect.left + dip(34.0), hit.rect.top,
                                 hit.rect.right, hit.rect.bottom),
                     m_formats.smallCenter.Get(), m_theme.colors.ink);
            break;
        }
        case kPanelOffsetSlider: {
            drawHSlider(hit.rect,
                        (m_controller.lyricsOffsetMs() + 3000) / 6000.0);
            wchar_t buf[24] = {};
            swprintf_s(buf, L"%+d ms", m_controller.lyricsOffsetMs());
            drawText(buf,
                     D2D1::RectF(valueX, hit.rect.top, panel.right - dip(24.0),
                                 hit.rect.bottom),
                     m_formats.monoLeft.Get(), m_theme.colors.signal);
            break;
        }
        case kPanelOnlineToggle:
            drawPanelButton(
                hit.rect,
                m_controller.onlineLyricsEnabled() ? L"开" : L"关",
                m_controller.onlineLyricsEnabled(),
                hovered(hit.action, hit.arg));
            drawText(L"本地/内嵌无歌词时搜网易云→QQ",
                     D2D1::RectF(hit.rect.right + dip(14.0), hit.rect.top,
                                 panel.right - dip(24.0), hit.rect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            break;
        case kPanelVolumeSlider: {
            drawHSlider(hit.rect, player->volume());
            wchar_t buf[16] = {};
            swprintf_s(buf, L"%d%%",
                       static_cast<int>(std::llround(player->volume() * 100)));
            drawText(buf,
                     D2D1::RectF(valueX, hit.rect.top, panel.right - dip(24.0),
                                 hit.rect.bottom),
                     m_formats.monoLeft.Get(), m_theme.colors.signal);
            break;
        }
        case kPanelRepeatMode: {
            const wchar_t *const labels[] = {L"列表循环", L"单曲循环",
                                             L"随机播放"};
            drawPanelButton(
                hit.rect, labels[hit.arg],
                static_cast<int>(m_controller.repeatMode()) == hit.arg,
                hovered(hit.action, hit.arg));
            break;
        }
        case kPanelSkinChoice: {
            const std::wstring stem = m_skinStems[hit.arg];
            drawPanelButton(hit.rect, stem,
                            m_controller.skinName() == stem,
                            hovered(hit.action, hit.arg));
            break;
        }
        case kPanelCloseToTrayToggle:
            drawPanelButton(
                hit.rect, m_controller.closeToTray() ? L"开" : L"关",
                m_controller.closeToTray(), hovered(hit.action, hit.arg));
            drawText(L"点关闭按钮时隐藏到系统托盘继续播放",
                     D2D1::RectF(hit.rect.right + dip(14.0), hit.rect.top,
                                 panel.right - dip(24.0), hit.rect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            break;
        case kPanelUiMode: {
            const wchar_t *const labels[] = {L"经典", L"猫形"};
            const bool current =
                (m_controller.uiMode() == L"cat") == (hit.arg == 1);
            drawPanelButton(hit.rect, labels[hit.arg], current,
                            hovered(hit.action, hit.arg));
            if (hit.arg == 1)
                drawText(L"大猫脸异形窗，最大化时恢复经典",
                         D2D1::RectF(hit.rect.right + dip(14.0), hit.rect.top,
                                     panel.right - dip(24.0), hit.rect.bottom),
                         m_formats.smallLeft.Get(), m_theme.colors.muted);
            break;
        }
        case kPanelLyricsBgToggle:
            drawPanelButton(
                hit.rect, m_controller.lyricsCoverBg() ? L"开" : L"关",
                m_controller.lyricsCoverBg(),
                hovered(hit.action, hit.arg));
            break;
        case kPanelLyricsBgDir:
            drawPanelButton(hit.rect, L"选择文件夹", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelLyricsBgClear: {
            drawPanelButton(hit.rect, L"清除", false,
                            hovered(hit.action, hit.arg));
            const std::wstring dir = m_controller.lyricsBgDir();
            drawText(dir.empty() ? L"未选文件夹，用封面"
                                 : L"轮播 " +
                                       std::to_wstring(m_bgImages.size()) +
                                       L" 张",
                     D2D1::RectF(hit.rect.right + dip(14.0), hit.rect.top,
                                 panel.right - dip(24.0), hit.rect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            break;
        }
        case kPanelOpenEq:
            drawPanelButton(hit.rect, L"打开 EQ 面板", false,
                            hovered(hit.action, hit.arg));
            drawText(L"9 段均衡 · 9 预设",
                     D2D1::RectF(hit.rect.right + dip(14.0), hit.rect.top,
                                 panel.right - dip(24.0), hit.rect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
            break;
        default:
            break;
        }
    }
    // 关于：标题行右侧版本号，下方两行引擎说明
    drawText(L"JT Player " JT_WIDEN(JT_PLAYER_VERSION)
             L" · 免费分发",
             D2D1::RectF(panel.left + dip(150.0),
                         panel.top + dip(rows.aboutHeader),
                         panel.right - dip(24.0),
                         panel.top + dip(rows.aboutHeader) + dip(22.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
    drawText(L"BASS / BASS_FX（非商业免费）· FFmpeg（LGPL 动态链接）",
             D2D1::RectF(panel.left + dip(150.0),
                         panel.top + dip(rows.aboutLine1),
                         panel.right - dip(24.0),
                         panel.top + dip(rows.aboutLine1) + dip(24.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
    // 最下方：GitHub 仓库链接 + 检查更新图标 + 更新状态
    const float repoY = panel.top + dip(rows.repo);
    drawText(L"GitHub",
             D2D1::RectF(panel.left + dip(24.0), repoY,
                         panel.left + dip(140.0), repoY + dip(28.0)),
             m_formats.baseLeft.Get(), m_theme.colors.ink);
    for (const PanelHit &hit : m_panelHits) {
        if (hit.action == kPanelRepoLink) {
            const bool hover = hovered(hit.action, hit.arg);
            drawText(updater::repoUrl(), hit.rect,
                     m_formats.smallLeft.Get(), m_theme.colors.signal,
                     hover ? 1.0f : 0.85f);
            if (hover) { // 悬停下划线：与文字实测宽度等宽
                float textWidth = rectWidth(hit.rect);
                Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
                if (m_dwriteFactory &&
                    SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                        updater::repoUrl(),
                        static_cast<UINT32>(
                            std::char_traits<wchar_t>::length(
                                updater::repoUrl())),
                        m_formats.smallLeft.Get(), rectWidth(hit.rect),
                        rectHeight(hit.rect), &layout)) &&
                    layout) {
                    DWRITE_TEXT_METRICS metrics{};
                    if (SUCCEEDED(layout->GetMetrics(&metrics)))
                        textWidth = std::min(metrics.width, textWidth);
                }
                drawLine(hit.rect.left, hit.rect.bottom - dip(6.0),
                         hit.rect.left + textWidth,
                         hit.rect.bottom - dip(6.0), m_theme.colors.signal,
                         dip(m_theme.metrics.borderWidth));
            }
        } else if (hit.action == kPanelCheckUpdate) {
            const bool hover = hovered(hit.action, hit.arg);
            fillRoundRect(hit.rect, m_theme.colors.panelAlt);
            strokeRoundRect(hit.rect,
                            hover ? m_theme.colors.buttonHover
                                  : m_theme.colors.line,
                            dip(m_theme.metrics.borderWidth));
            // 更新图标：270° 圆弧 + 箭头（自绘，不依赖字体字形）。
            // 旧画法用单个大弧段连接正上方与正右方两点，D2D 推导出的
            // 圆心并不在按钮中心，图标实际偏上。改为逐点生成以按钮
            // 中心为圆心的弧线；缺口在正上方，箭头在左上端沿顺时针
            // 切线指向右上。含描边与箭头的包围盒约为中心 ±dip(9)，
            // cy 下移 dip(0.1) 抵消箭头尖端多出的约 dip(0.2)。
            const float cx = (hit.rect.left + hit.rect.right) * 0.5f;
            const float cy =
                (hit.rect.top + hit.rect.bottom) * 0.5f + dip(0.1);
            const float r = dip(8.0);
            const theme::Color iconColor =
                m_updateBusy ? m_theme.colors.muted : m_theme.colors.signal;
            constexpr double kPi = 3.141592653589793;
            auto arcPoint = [&](double degrees) {
                const double rad = degrees * kPi / 180.0;
                return D2D1::Point2F(
                    cx + r * static_cast<float>(std::cos(rad)),
                    cy + r * static_cast<float>(std::sin(rad)));
            };
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> arc;
            if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&arc))) {
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(arc->Open(&sink))) {
                    // 右上 -45° 起顺时针 270° 到左上 225°，逐点连线
                    // 保证圆心恒为 (cx, cy)，不靠弧段参数反推圆心。
                    constexpr int kSegments = 64;
                    sink->BeginFigure(arcPoint(-45.0),
                                      D2D1_FIGURE_BEGIN_HOLLOW);
                    for (int i = 1; i <= kSegments; ++i) {
                        sink->AddLine(
                            arcPoint(-45.0 + 270.0 * i / kSegments));
                    }
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    m_brush->SetColor(toD2D(iconColor));
                    m_renderTarget->DrawGeometry(arc.Get(), m_brush.Get(),
                                                 dip(2.0));
                }
            }
            // 箭头：弧线末端（左上 225°）沿顺时针切线方向的折线箭头。
            // 切线 t=(√2/2,-√2/2)，径向 n=(-√2/2,-√2/2)；
            // 尖端、翼尖均收在中心 ±dip(9) 的包围盒内。
            const D2D1_POINT_2F end = arcPoint(225.0);
            const float diag = 0.70710678f;
            const D2D1_POINT_2F tip =
                D2D1::Point2F(end.x + dip(3.6) * diag,
                              end.y - dip(3.6) * diag);
            const D2D1_POINT_2F base =
                D2D1::Point2F(tip.x - dip(4.2) * diag,
                              tip.y + dip(4.2) * diag);
            drawLine(base.x - dip(2.8) * diag, base.y - dip(2.8) * diag,
                     tip.x, tip.y, iconColor, dip(2.0));
            drawLine(base.x + dip(2.8) * diag, base.y + dip(2.8) * diag,
                     tip.x, tip.y, iconColor, dip(2.0));
            // 图标右侧显示当前版本号（与关于区同源，CMake 注入）。
            drawText(L"v" JT_WIDEN(JT_PLAYER_VERSION),
                     D2D1::RectF(hit.rect.right + dip(8.0), hit.rect.top,
                                 panel.right - dip(24.0), hit.rect.bottom),
                     m_formats.smallLeft.Get(), m_theme.colors.muted);
        }
    }
    if (!m_updateStatus.empty()) {
        std::wstring status = m_updateStatus;
        if (m_updatePercent >= 0)
            status += L" " + std::to_wstring(m_updatePercent) + L"%";
        drawText(status,
                 D2D1::RectF(panel.left + dip(150.0), repoY + dip(30.0),
                             panel.right - dip(24.0), repoY + dip(54.0)),
                 m_formats.smallLeft.Get(), m_theme.colors.muted);
    }
}


void JTApp::drawSourcesTab(const D2D1_RECT_F &panel)
{
    auto hovered = [&](int action, int arg) {
        return m_panelHoverAction == action && m_panelHoverArg == arg;
    };
    const auto sources = m_controller.sourceEngine()->sources();
    for (const PanelHit &hit : m_panelHits) {
        switch (hit.action) {
        case kPanelSourceImport:
            drawPanelButton(hit.rect, L"导入音源文件", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelSourceImportUrl:
            drawPanelButton(hit.rect, L"从 URL 导入", m_urlImportMode,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelSourceUpdateAll:
            drawPanelButton(hit.rect,
                            m_sourceUpdating ? L"更新中…" : L"一键更新音源",
                            false, hovered(hit.action, hit.arg));
            break;
        case kPanelSourceImportUrlGo:
            drawPanelButton(hit.rect,
                            m_urlImporting ? L"导入中…" : L"下载并导入",
                            false, hovered(hit.action, hit.arg));
            break;
        case kPanelSourceToggle:
            if (hit.arg < int(sources.size()))
                drawPanelButton(
                    hit.rect, sources[size_t(hit.arg)].enabled ? L"已启用" : L"已禁用",
                    sources[size_t(hit.arg)].enabled,
                    hovered(hit.action, hit.arg));
            break;
        case kPanelSourceUp:
            drawPanelButton(hit.rect, L"上移", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelSourceDown:
            drawPanelButton(hit.rect, L"下移", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelSourceRemove: {
            // 删除红色高亮（同播放列表右键菜单）
            fillRoundRect(hit.rect, m_theme.colors.panelAlt);
            strokeRoundRect(hit.rect,
                            hovered(hit.action, hit.arg)
                                ? m_theme.colors.accent
                                : m_theme.colors.line,
                            dip(m_theme.metrics.borderWidth));
            drawText(L"删除", hit.rect, m_formats.smallCenter.Get(),
                     m_theme.colors.accent);
            break;
        }
        case kPanelDownloadDir:
            drawPanelButton(hit.rect, L"选择下载目录", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelDownloadQuality: {
            const wchar_t *const labels[] = {L"128K", L"320K", L"FLAC",
                                             L"FLAC 24bit"};
            const wchar_t *const values[] = {L"128k", L"320k", L"flac",
                                             L"flac24bit"};
            drawPanelButton(hit.rect, labels[hit.arg],
                            m_controller.downloadQuality() == values[hit.arg],
                            hovered(hit.action, hit.arg));
            break;
        }
        default:
            break;
        }
    }
    const double listTop = m_urlImportMode ? 192.0 : 146.0;
    if (m_urlImportMode) {
        // URL 输入框衬底（EDIT 本体在 panelEditRect 内缩区域）
        fillRoundRect(D2D1::RectF(panel.left + dip(24.0), panel.top + dip(144.0),
                                  panel.right - dip(196.0),
                                  panel.top + dip(186.0)),
                      m_theme.colors.panelAlt);
        strokeRoundRect(D2D1::RectF(panel.left + dip(24.0),
                                    panel.top + dip(144.0),
                                    panel.right - dip(196.0),
                                    panel.top + dip(186.0)),
                        m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    }
    if (sources.empty()) {
        drawText(L"尚未导入音源。软件不内置音源，请自行导入音源文件。",
                 D2D1::RectF(panel.left + dip(24.0),
                             panel.top + dip(listTop + 14.0),
                             panel.right - dip(24.0),
                             panel.top + dip(listTop + 54.0)),
                 m_formats.baseLeft.Get(), m_theme.colors.muted);
    }
    const int shown = std::min<int>(static_cast<int>(sources.size()), 6);
    for (int i = 0; i < shown; ++i) {
        const auto &source = sources[size_t(i)];
        const float y = panel.top + dip(listTop + i * 46.0);
        // 音源列表只显示名字（版本/作者/平台/路径/链接都不显示）
        drawText(source.name,
                 D2D1::RectF(panel.left + dip(24.0), y + dip(6.0),
                             panel.right - dip(312.0), y + dip(36.0)),
                 m_formats.baseLeft.Get(),
                 source.enabled ? m_theme.colors.ink : m_theme.colors.muted);
    }
    if (int(sources.size()) > shown) {
        drawText(L"仅显示前 6 个音源（共 " +
                     std::to_wstring(sources.size()) + L" 个）",
                 D2D1::RectF(panel.left + dip(24.0),
                             panel.top + dip(listTop + 6 * 46.0 - 20.0),
                             panel.right - dip(24.0),
                             panel.top + dip(listTop + 6 * 46.0)),
                 m_formats.smallLeft.Get(), m_theme.colors.muted);
    }
    const float dlY = panel.top + dip(listTop + 6 * 46.0 + 10.0);
    drawText(L"下载目录",
             D2D1::RectF(panel.left + dip(24.0), dlY, panel.left + dip(140.0),
                         dlY + dip(34.0)),
             m_formats.baseLeft.Get(), m_theme.colors.ink);
    drawText(m_controller.downloadDir().empty()
                 ? L"默认（音乐 / JT Player）"
                 : m_controller.downloadDir(),
             D2D1::RectF(panel.left + dip(322.0), dlY,
                         panel.right - dip(24.0), dlY + dip(34.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
    drawText(L"默认音质",
             D2D1::RectF(panel.left + dip(24.0), dlY + dip(46.0),
                         panel.left + dip(140.0), dlY + dip(80.0)),
             m_formats.baseLeft.Get(), m_theme.colors.ink);
    drawText(L"音源脚本在沙箱中运行，仅可发网络请求；请遵守当地版权法规。",
             D2D1::RectF(panel.left + dip(24.0), panel.bottom - dip(36.0),
                         panel.right - dip(24.0), panel.bottom - dip(8.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
}

void JTApp::drawOnlineSearchPanel(const D2D1_RECT_F &panel)
{
    auto hovered = [&](int action, int arg) {
        return m_panelHoverAction == action && m_panelHoverArg == arg;
    };
    const wchar_t *platformNames[] = {L"酷我", L"网易云", L"QQ音乐"};
    for (const PanelHit &hit : m_panelHits) {
        switch (hit.action) {
        case kPanelOnlinePlatform:
            drawPanelButton(hit.rect, platformNames[hit.arg],
                            m_onlinePlatform == hit.arg,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelOpenSources:
            drawPanelButton(hit.rect, L"音源管理", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelOnlineSearchGo:
            drawPanelButton(hit.rect, m_onlineSearching ? L"搜索中…" : L"搜索",
                            false, hovered(hit.action, hit.arg));
            break;
        case kPanelOnlinePrevPage:
            drawPanelButton(hit.rect, L"上一页", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelOnlineNextPage:
            drawPanelButton(hit.rect, L"下一页", false,
                            hovered(hit.action, hit.arg));
            break;
        case kPanelOnlineStopPreview:
            drawPanelButton(hit.rect, L"停止试听", true,
                            hovered(hit.action, hit.arg));
            break;
        default:
            break;
        }
    }
    // 关键词框衬底（EDIT 本体在 panelEditRect 内缩区域）
    fillRoundRect(D2D1::RectF(panel.left + dip(24.0), panel.top + dip(96.0),
                              panel.right - dip(176.0), panel.top + dip(138.0)),
                  m_theme.colors.panelAlt);
    strokeRoundRect(D2D1::RectF(panel.left + dip(24.0), panel.top + dip(96.0),
                                panel.right - dip(176.0),
                                panel.top + dip(138.0)),
                    m_theme.colors.line, dip(m_theme.metrics.borderWidth));
    // 状态行：音源数 / 搜索状态 / 下载进度
    const int enabled = m_controller.sourceEngine()->enabledCount();
    std::wstring status = m_onlineStatus;
    if (status.empty()) {
        status = enabled > 0
            ? L"已启用 " + std::to_wstring(enabled) +
                  L" 个音源，下载音质：" +
                  qualityLabel(text::wideToUtf8(
                      m_controller.downloadQuality())) +
                  L"（设置→音源可改，徽章为可用音质）。"
            : L"尚未导入音源：先到「音源管理」导入第三方音源文件。";
    }
    if (m_downloading) {
        status = L"下载中：" + m_downloadName +
                 (m_downloadQualityLabel.empty()
                      ? std::wstring()
                      : L"（" + m_downloadQualityLabel + L"）") +
                 (m_downloadPercent >= 0
                      ? L"  " + std::to_wstring(m_downloadPercent) + L"%"
                      : L"  取链中…");
        if (!m_downloadQueue.empty())
            status += L"（队列 " +
                      std::to_wstring(m_downloadQueue.size()) + L" 首）";
    }
    drawText(status,
             D2D1::RectF(panel.left + dip(24.0), panel.top + dip(144.0),
                         panel.right - dip(24.0), panel.top + dip(178.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
    // 结果列表
    const D2D1_RECT_F listRect = onlineListRect(panel);
    fillRoundRect(listRect, m_theme.colors.bg, 0.55f);
    strokeRoundRect(listRect, m_theme.colors.line,
                    dip(m_theme.metrics.borderWidth));
    if (m_onlineResults.empty()) {
        drawText(m_onlineSearching ? L"加载中…"
                                   : L"空=热歌Top50，粘贴歌单链接显示歌单歌曲",
                 listRect, m_formats.baseCenter.Get(), m_theme.colors.muted);
    }
    const float rowH = dip(44.0);
    const int count = static_cast<int>(m_onlineResults.size());
    m_renderTarget->PushAxisAlignedClip(listRect,
                                       D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (int i = 0; i < count; ++i) {
        const float y = listRect.top + i * rowH -
                        static_cast<float>(m_onlineScrollY);
        if (y + rowH < listRect.top || y > listRect.bottom)
            continue;
        const auto &track = m_onlineResults[size_t(i)];
        const D2D1_RECT_F row = D2D1::RectF(listRect.left, y, listRect.right,
                                            y + rowH);
        const bool isPreview = m_controller.previewActive() &&
                               i == m_previewIndex;
        const bool isSelected = i == m_onlineSelectedIndex;
        if (isPreview)
            fillRect(row, m_theme.colors.accent, 0.22f);
        else if (isSelected) {
            fillRect(row, m_theme.colors.signal, 0.16f);
            fillRect(D2D1::RectF(row.left, row.top, row.left + dip(3.0),
                                 row.bottom),
                     m_theme.colors.signal);
        } else if (hovered(kPanelOnlineRow, i))
            fillRect(row, m_theme.colors.panelAlt, 0.8f);
        drawText(std::to_wstring(i + 1),
                 D2D1::RectF(row.left + dip(8.0), row.top,
                             row.left + dip(44.0), row.bottom),
                 m_formats.monoCenter.Get(), m_theme.colors.muted);
        drawText(track.name,
                 D2D1::RectF(row.left + dip(48.0), row.top + dip(2.0),
                             row.right - dip(490.0), row.top + dip(24.0)),
                 m_formats.baseLeft.Get(),
                 isPreview || isSelected ? m_theme.colors.signal
                                        : m_theme.colors.ink);
        std::wstring sub = track.singer;
        if (!track.albumName.empty())
            sub += L" · " + track.albumName;
        drawText(sub,
                 D2D1::RectF(row.left + dip(48.0), row.top + dip(23.0),
                             row.right - dip(490.0), row.bottom),
                 m_formats.smallLeft.Get(), m_theme.colors.muted);
        // 音质徽章（高到低，最多 4 个）
        float badgeRight = row.right - dip(256.0);
        for (int q = static_cast<int>(track.qualities.size()) - 1; q >= 0;
             --q) {
            const std::string &type = track.qualities[size_t(q)].first;
            const std::wstring label =
                type == "flac24bit" ? L"24bit"
                : type == "flac"    ? L"FLAC"
                : type == "320k"    ? L"320K"
                                    : L"128K";
            const float w = dip(type == "flac24bit" ? 52.0 : 46.0);
            const D2D1_RECT_F badge = D2D1::RectF(
                badgeRight - w, row.top + dip(11.0), badgeRight,
                row.top + dip(33.0));
            strokeRoundRect(badge,
                            type == "flac" || type == "flac24bit"
                                ? m_theme.colors.gold
                                : m_theme.colors.line,
                            dip(m_theme.metrics.borderWidth));
            drawText(label, badge, m_formats.monoCenter.Get(),
                     type == "flac" || type == "flac24bit"
                         ? m_theme.colors.gold
                         : m_theme.colors.muted);
            badgeRight -= w + dip(6.0);
        }
        drawText(formatTime(track.intervalSec),
                 D2D1::RectF(row.right - dip(248.0), row.top,
                             row.right - dip(176.0), row.bottom),
                 m_formats.monoCenter.Get(), m_theme.colors.muted);
        drawPanelButton(
            D2D1::RectF(row.right - dip(168.0), y + dip(6.0),
                        row.right - dip(92.0), y + rowH - dip(6.0)),
            isPreview ? L"试听中" : L"试听", isPreview,
            hovered(kPanelOnlinePreview, i));
        const bool isDownloading = m_downloading && i == m_downloadIndex;
        drawPanelButton(
            D2D1::RectF(row.right - dip(84.0), y + dip(6.0),
                        row.right - dip(8.0), y + rowH - dip(6.0)),
            isDownloading
                ? (m_downloadPercent >= 0
                       ? std::to_wstring(m_downloadPercent) + L"%"
                       : L"取链中")
                : L"下载",
            isDownloading, hovered(kPanelOnlineDownload, i));
    }
    m_renderTarget->PopAxisAlignedClip();
    // 页码（歌单/Top50 整表不分页，显示标题+首数）
    const int totalPages =
        m_onlineTotal > 0 ? (m_onlineTotal + 29) / 30 : 1;
    drawText(m_onlineListMode
                 ? m_onlineListTitle + L" · 共 " +
                       std::to_wstring(m_onlineResults.size()) + L" 首"
                 : L"第 " + std::to_wstring(m_onlinePage) + L" / " +
                       std::to_wstring(std::max(1, totalPages)) + L" 页" +
                       (m_onlineTotal > 0
                            ? L" · 共 " + std::to_wstring(m_onlineTotal) +
                                  L" 首"
                            : L""),
             D2D1::RectF(panel.left + dip(240.0), panel.bottom - dip(52.0),
                         panel.right - dip(190.0), panel.bottom - dip(16.0)),
             m_formats.smallLeft.Get(), m_theme.colors.muted);
}

void JTApp::importSourcesDialog()
{
    std::vector<wchar_t> buffer(65536, L'\0');
    static const wchar_t filter[] =
        L"音源文件 (*.js)\0*.js\0所有文件\0*.*\0";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.lpstrTitle = L"导入音源文件";
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST |
                OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn))
        return;
    std::vector<std::wstring> paths;
    const wchar_t *p = buffer.data();
    std::wstring first(p);
    p += first.size() + 1;
    if (*p == L'\0') {
        paths.push_back(first);
    } else {
        while (*p != L'\0') {
            std::wstring name(p);
            paths.push_back(first + L"\\" + name);
            p += name.size() + 1;
        }
    }
    int imported = 0;
    std::wstring lastError;
    for (const std::wstring &path : paths) {
        std::wstring error;
        if (m_controller.sourceEngine()->importSource(path, &error))
            ++imported;
        else
            lastError = error;
    }
    if (imported > 0)
        showNotice(L"已导入 " + std::to_wstring(imported) + L" 个音源");
    else if (!lastError.empty())
        showNotice(lastError);
    invalidate();
}

void JTApp::chooseDownloadDir()
{
    BROWSEINFOW bi = {};
    bi.hwndOwner = m_hwnd;
    bi.lpszTitle = L"选择下载目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl)
        return;
    wchar_t path[MAX_PATH] = {};
    const bool ok = SHGetPathFromIDListW(pidl, path) != FALSE;
    CoTaskMemFree(pidl);
    if (ok)
        m_controller.setDownloadDir(path);
    invalidate();
}

void JTApp::chooseLyricsBgDir()
{
    BROWSEINFOW bi = {};
    bi.hwndOwner = m_hwnd;
    bi.lpszTitle = L"选择歌词背景轮播文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl)
        return;
    wchar_t path[MAX_PATH] = {};
    const bool ok = SHGetPathFromIDListW(pidl, path) != FALSE;
    CoTaskMemFree(pidl);
    if (ok) {
        m_controller.setLyricsBgDir(path);
        m_controller.setLyricsCoverBg(true); // 选了文件夹即开启背景
        m_bgScannedDir.clear();              // 强制重扫
        m_bgIndex = 0;
        m_bgNextMs = 0;
        refreshLyricsBgImages();
        if (m_bgImages.empty())
            showNotice(L"该文件夹没有图片，歌词背景仍用封面");
        else
            showNotice(L"歌词背景轮播 " +
                       std::to_wstring(m_bgImages.size()) + L" 张");
    }
    invalidate();
}

void JTApp::refreshLyricsBgImages()
{
    const std::wstring dir = m_controller.lyricsBgDir();
    if (dir == m_bgScannedDir)
        return;
    m_bgScannedDir = dir;
    m_bgImages.clear();
    m_bgIndex = 0;
    m_bgBitmap.Reset();
    m_bgKey.clear();
    ++m_bgGeneration;
    if (dir.empty())
        return;
    WIN32_FIND_DATAW fd = {};
    const std::wstring pattern = dir + L"\\*.*";
    HANDLE find = ::FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
        return;
    auto isImage = [](const std::wstring &name) {
        const size_t dot = name.rfind(L'.');
        if (dot == std::wstring::npos)
            return false;
        std::wstring ext = name.substr(dot + 1);
        for (wchar_t &c : ext)
            c = static_cast<wchar_t>(::towlower(c));
        return ext == L"jpg" || ext == L"jpeg" || ext == L"png" ||
               ext == L"bmp" || ext == L"webp" || ext == L"gif";
    };
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        const std::wstring name = fd.cFileName;
        if (isImage(name))
            m_bgImages.push_back(dir + L"\\" + name);
    } while (::FindNextFileW(find, &fd) && m_bgImages.size() < 500);
    ::FindClose(find);
    std::sort(m_bgImages.begin(), m_bgImages.end());
}

void JTApp::ensureLyricsBgBitmap()
{
    if (!m_renderTarget || !m_wicFactory || m_bgImages.empty())
        return;
    if (m_bgIndex >= m_bgImages.size())
        m_bgIndex = 0;
    const std::wstring path = m_bgImages[m_bgIndex];
    if (path == m_bgKey)
        return;
    m_bgKey = path;
    // 不清旧图：新图解码完再替换，轮播不闪底色
    const int generation = ++m_bgGeneration;
    HWND hwnd = m_hwnd;
    std::thread([hwnd, generation, path] {
        auto *result = new CoverResult();
        result->isBg = true;
        result->generation = generation;
        result->key = path;
        const HRESULT comHr =
            ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                         CLSCTX_INPROC_SERVER,
                                         IID_PPV_ARGS(&wic)))) {
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            wic->CreateDecoderFromFilename(
                path.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnDemand, &decoder);
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (decoder && SUCCEEDED(decoder->GetFrame(0, &frame))) {
                UINT width = 0, height = 0;
                if (SUCCEEDED(frame->GetSize(&width, &height)) &&
                    width > 0 && height > 0) {
                    const UINT maxSide = 1280;
                    if (width > maxSide || height > maxSide) {
                        const double ratio =
                            static_cast<double>(maxSide) /
                            static_cast<double>(std::max(width, height));
                        width = std::max(1u, static_cast<UINT>(std::llround(
                                                 width * ratio)));
                        height = std::max(1u, static_cast<UINT>(std::llround(
                                                  height * ratio)));
                    }
                    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
                    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
                    if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
                        SUCCEEDED(scaler->Initialize(
                            frame.Get(), width, height,
                            WICBitmapInterpolationModeFant)) &&
                        SUCCEEDED(wic->CreateFormatConverter(&converter)) &&
                        SUCCEEDED(converter->Initialize(
                            scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                            WICBitmapDitherTypeNone, nullptr, 0.0,
                            WICBitmapPaletteTypeCustom))) {
                        result->width = width;
                        result->height = height;
                        result->pixels.resize(
                            static_cast<size_t>(width) * height * 4);
                        if (FAILED(converter->CopyPixels(
                                nullptr, width * 4,
                                static_cast<UINT>(result->pixels.size()),
                                result->pixels.data()))) {
                            result->width = 0;
                            result->pixels.clear();
                        }
                    }
                }
            }
        }
        if (SUCCEEDED(comHr))
            ::CoUninitialize();
        if (!::PostMessageW(hwnd, kCoverReadyMsg, 0,
                            reinterpret_cast<LPARAM>(result)))
            delete result;
    }).detach();
}

void JTApp::drawLyricsBackground(const D2D1_RECT_F &rect)
{
    ensureLyricsBgBitmap();
    fillRect(rect, m_theme.colors.panelAlt);
    if (m_bgBitmap) {
        // 自定义图拉伸铺满整个歌词区：不裁剪、不留边（宽高各自拉到区域尺寸）
        m_renderTarget->DrawBitmap(m_bgBitmap.Get(), rect, 1.0f,
                                   D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    fillRect(rect, m_theme.colors.bg, 0.72f); // 同封面背景压暗保歌词可读
}


// ---- 在线搜索/试听/下载（S1-S3） ----
namespace {
const char *kOnlinePlatformIds[] = {"kw", "wy", "tx"};
} // namespace

void JTApp::doOnlineSearch(int page)
{
    std::wstring keyword = text::trim(panelEditText());
    const HWND hwnd = m_hwnd;
    auto postSearch = [hwnd](int generation, online::SearchResult result) {
        auto *event = new OnlineEvent();
        event->kind = OnlineEvent::SearchDone;
        event->generation = generation;
        event->search = std::move(result);
        if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                            reinterpret_cast<LPARAM>(event)))
            delete event;
    };
    if (page > 1) {
        // 翻页只走关键词搜索（歌单/Top50 整表不分页）
        if (m_onlineListMode || m_onlineKeyword.empty())
            return;
        m_onlineSearching = true;
        const int generation = ++m_onlineGeneration;
        online::searchAsync(kOnlinePlatformIds[m_onlinePlatform],
                            m_onlineKeyword, page,
                            [postSearch, generation](
                                online::SearchResult result) {
                                postSearch(generation, std::move(result));
                            });
        invalidate();
        return;
    }
    m_onlineSearching = true;
    const int generation = ++m_onlineGeneration;
    if (keyword.empty()) {
        // 搜索框为空：显示该平台热歌 Top50
        m_onlineListMode = true;
        m_onlineListTitle = online::platformLabel(
                                kOnlinePlatformIds[m_onlinePlatform]) +
                            L"热歌 Top50";
        m_onlineKeyword.clear();
        m_onlineStatus = L"正在加载" + m_onlineListTitle + L"…";
        online::fetchTop50Async(
            kOnlinePlatformIds[m_onlinePlatform],
            [postSearch, generation](online::SearchResult result) {
                postSearch(generation, std::move(result));
            });
        invalidate();
        return;
    }
    const online::PlaylistRef ref = online::parsePlaylistLink(keyword);
    if (!ref.platform.empty()) {
        // 输入的是歌单链接/ID：显示歌单歌曲（平台按链接识别）
        for (int i = 0; i < 3; ++i)
            if (ref.platform == kOnlinePlatformIds[i])
                m_onlinePlatform = i;
        m_onlineListMode = true;
        m_onlineListTitle = L"歌单";
        m_onlineKeyword.clear();
        m_onlineStatus = L"正在加载歌单…";
        online::fetchPlaylistAsync(
            keyword, [postSearch, generation](
                         online::PlaylistResult playlist) {
                online::SearchResult result;
                result.page = 1;
                result.ok = playlist.ok;
                result.error = playlist.error;
                result.title = playlist.name;
                result.tracks = std::move(playlist.tracks);
                result.total = int(result.tracks.size());
                postSearch(generation, std::move(result));
            });
        invalidate();
        return;
    }
    m_onlineListMode = false;
    m_onlineListTitle.clear();
    m_onlineKeyword = keyword;
    m_onlineStatus = L"正在" +
                     online::platformLabel(kOnlinePlatformIds[m_onlinePlatform]) +
                     L"搜索「" + m_onlineKeyword + L"」…";
    online::searchAsync(
        kOnlinePlatformIds[m_onlinePlatform], m_onlineKeyword, 1,
        [postSearch, generation](online::SearchResult result) {
            postSearch(generation, std::move(result));
        });
    invalidate();
}

void JTApp::previewOnlineTrack(int index)
{
    if (index < 0 || index >= static_cast<int>(m_onlineResults.size()))
        return;
    if (m_controller.sourceEngine()->enabledCount() == 0) {
        m_onlineStatus = L"尚未导入音源，先到「音源管理」导入第三方音源文件。";
        invalidate();
        return;
    }
    m_previewIndex = index;
    m_previewTrack = m_onlineResults[size_t(index)];
    const int generation = ++m_onlineGeneration;
    m_onlineStatus = L"取链中：" + m_onlineResults[size_t(index)].name + L"…";
    resolveAndPlay(index, 0, generation);
    invalidate();
}

namespace {
// 播放列表在线曲目 -> 在线曲目（取链播放/下载共用）
online::OnlineTrack onlineTrackFromPlaylist(const Track &t)
{
    online::OnlineTrack track;
    track.platform = t.onlinePlatform;
    track.name = t.title;
    track.singer = t.artist;
    track.albumName = t.album;
    track.albumId = t.albumId;
    track.songmid = t.songmid;
    track.strMediaMid = t.strMediaMid;
    track.intervalSec = int(t.duration);
    track.imgUrl = t.imgUrl;
    track.musicInfoJson = t.musicInfoJson;
    return track;
}
} // namespace

void JTApp::playOnlineListTrack(int sourceIndex)
{
    const Track t = m_controller.playlist()->trackAt(sourceIndex);
    if (!t.isOnline())
        return;
    if (m_controller.sourceEngine()->enabledCount() == 0) {
        showNotice(L"尚未导入音源，先到「音源管理」导入第三方音源文件");
        invalidate();
        return;
    }
    const online::OnlineTrack track = onlineTrackFromPlaylist(t);
    m_previewIndex = -1;
    m_previewTrack = track;
    m_controller.playlist()->setCurrentIndex(sourceIndex);
    showNotice(L"取链中：" + t.title + L"…");
    resolveAndPlay(-1, 0, ++m_onlineGeneration);
    invalidate();
}

void JTApp::importPlaylist(const std::wstring &targetList)
{
    // 自绘输入浮层（随皮肤），确定后 confirmPrompt 调 doImportPlaylist
    openPrompt(PromptKind::ImportPlaylist, L"导入歌单",
               L"粘贴QQ音乐/网易云/酷我歌单分享链接：",
               L"粘贴歌单分享链接，回车导入",
               targetList.empty() ? PlaylistModel::localListName()
                                  : targetList);
}

void JTApp::doImportPlaylist(const std::wstring &targetList,
                             const std::wstring &link)
{
    m_importTargetList = targetList.empty()
        ? PlaylistModel::localListName()
        : targetList;
    showNotice(L"正在导入歌单…");
    const HWND hwnd = m_hwnd;
    online::fetchPlaylistAsync(
        link, [hwnd](online::PlaylistResult result) {
            auto *event = new OnlineEvent();
            event->kind = OnlineEvent::PlaylistImportDone;
            event->playlist = std::move(result);
            if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                reinterpret_cast<LPARAM>(event)))
                delete event;
        });
    invalidate();
}

std::wstring JTApp::onlineCachePath(const online::OnlineTrack &track,
                                    const std::string &quality,
                                    const std::wstring &ext) const
{
    const std::wstring dir =
        text::joinPath(text::appDataDir(), L"online-cache");
    const std::wstring name = online::sanitizeFileName(
        std::wstring(track.platform.begin(), track.platform.end()) + L"_" +
        track.songmid + L"_" +
        std::wstring(quality.begin(), quality.end()) + L"." + ext);
    return text::joinPath(dir, name);
}

std::wstring JTApp::findOnlineCache(
    const online::OnlineTrack &track,
    const std::vector<std::string> &chain) const
{
    static const wchar_t *kExts[] = {L"flac", L"mp3", L"m4a",
                                     L"ogg",  L"wav", L"ape"};
    for (const std::string &quality : chain) {
        for (const wchar_t *ext : kExts) {
            const std::wstring path = onlineCachePath(track, quality, ext);
            WIN32_FILE_ATTRIBUTE_DATA data = {};
            if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard,
                                       &data) &&
                (data.nFileSizeHigh > 0 || data.nFileSizeLow > 65536))
                return path;
        }
    }
    return std::wstring();
}

void JTApp::pruneOnlineCache()
{
    const std::wstring dir =
        text::joinPath(text::appDataDir(), L"online-cache");
    struct Entry {
        std::wstring path;
        std::uint64_t size = 0;
        FILETIME modified = {};
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    WIN32_FIND_DATAW found = {};
    HANDLE find = ::FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE)
        return;
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        Entry entry;
        entry.path = text::joinPath(dir, found.cFileName);
        entry.size = (std::uint64_t(found.nFileSizeHigh) << 32) |
                     found.nFileSizeLow;
        entry.modified = found.ftLastWriteTime;
        total += entry.size;
        entries.push_back(std::move(entry));
    } while (::FindNextFileW(find, &found));
    ::FindClose(find);
    constexpr std::uint64_t kCapBytes = 500ull * 1024 * 1024;
    if (total <= kCapBytes)
        return;
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) {
                  return ::CompareFileTime(&a.modified, &b.modified) < 0;
              });
    for (const Entry &entry : entries) {
        if (total <= kCapBytes)
            break;
        if (::DeleteFileW(entry.path.c_str()))
            total -= entry.size;
    }
}

void JTApp::clearOnlineCache(bool all)
{
    std::vector<std::wstring> prefixes;
    if (!all) {
        // 只清选中在线曲目的缓存（各音质/扩展名都算）
        PlaylistModel *playlist = m_controller.playlist();
        for (int selected : m_selectedRows) {
            const int source = playlist->sourceIndexAtRow(selected);
            if (source >= 0 && playlist->trackAt(source).isOnline()) {
                const Track &track = playlist->trackAt(source);
                prefixes.push_back(
                    onlineCachePrefix(track.onlinePlatform, track.songmid));
            }
        }
        if (prefixes.empty()) {
            showNotice(L"选中无在线歌曲");
            invalidate();
            return;
        }
    }
    ++m_onlineCacheGeneration; // 后台正在下载的缓存不再写回
    unsigned long long freed = 0;
    int removed = 0;
    int failed = 0;
    for (const OnlineCacheFile &file : listOnlineCacheFiles()) {
        if (!cacheFileMatches(file, prefixes))
            continue;
        if (::DeleteFileW(file.path.c_str())) {
            freed += file.size;
            ++removed;
        } else {
            ++failed; // 正在播放的缓存文件删不掉，停播后再清
        }
    }
    if (removed == 0 && failed == 0)
        showNotice(all ? L"在线缓存为空" : L"选中歌曲没有缓存");
    else if (failed > 0)
        showNotice(L"已清缓存 " + compactFileSize(freed) + L"， " +
                   std::to_wstring(failed) + L" 个使用中");
    else
        showNotice((all ? L"已清除在线缓存 " : L"已清选中缓存 ") +
                   compactFileSize(freed));
    invalidate();
}

bool JTApp::openCacheForTrack(const Track &track)
{
    const std::wstring prefix =
        onlineCachePrefix(track.onlinePlatform, track.songmid);
    std::wstring best;
    unsigned long long bestSize = 0;
    for (const OnlineCacheFile &file : listOnlineCacheFiles()) {
        if (file.name.rfind(prefix, 0) != 0)
            continue;
        if (file.name.size() > 5
            && file.name.compare(file.name.size() - 5, 5, L".part") == 0)
            continue; // 下载中的半成品不算缓存
        if (file.size > bestSize) { // 多音质缓存取最大的那份
            bestSize = file.size;
            best = file.path;
        }
    }
    if (best.empty())
        return false;
    PIDLIST_ABSOLUTE pidl = ::ILCreateFromPathW(best.c_str());
    if (!pidl)
        return false;
    ::SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ::ILFree(pidl);
    return true;
}

void JTApp::locateOnlineCache(bool all)
{
    if (all) {
        const std::wstring dir =
            text::joinPath(text::appDataDir(), L"online-cache");
        text::ensureDir(dir); // 没缓存也打开空目录，位置一目了然
        if (reinterpret_cast<INT_PTR>(::ShellExecuteW(
                m_hwnd, L"open", dir.c_str(), nullptr, nullptr,
                SW_SHOWNORMAL))
            <= 32)
            showNotice(L"缓存目录：" + dir);
        invalidate();
        return;
    }
    PlaylistModel *playlist = m_controller.playlist();
    for (int selected : m_selectedRows) {
        const int source = playlist->sourceIndexAtRow(selected);
        if (source >= 0 && playlist->trackAt(source).isOnline()
            && openCacheForTrack(playlist->trackAt(source))) {
            invalidate();
            return; // 定位第一首有缓存的选中曲目
        }
    }
    showNotice(L"选中歌曲没有缓存，播放或下载后才有");
    invalidate();
}

void JTApp::cacheOnlineTrack(const online::OnlineTrack &track,
                             const std::string &quality,
                             const std::wstring &url)
{
    if (track.songmid.empty() ||
        (url.rfind(L"https://", 0) != 0 && url.rfind(L"http://", 0) != 0))
        return;
    if (!findOnlineCache(track, {quality}).empty())
        return; // 已缓存
    std::wstring ext = online::guessExtension(url, std::wstring());
    if (ext.empty())
        ext = quality.rfind("flac", 0) == 0 ? L"flac" : L"mp3";
    const std::wstring path = onlineCachePath(track, quality, ext);
    // 后台下载整首存本地（播放走直链不等待）；失败静默，下次再试
    const int generation = m_onlineCacheGeneration;
    online::fetchBytesAsync(
        url, 96u << 20,
        [this, path, generation](bool ok, std::vector<std::uint8_t> bytes,
                                 std::wstring) {
            if (!ok || bytes.size() < 65536 ||
                generation != m_onlineCacheGeneration)
                return; // 已清缓存：这次下载不写回
            text::ensureDir(text::dirName(path));
            const std::wstring part = path + L".part";
            if (!text::writeFileBytes(part, bytes))
                return;
            if (::MoveFileExW(part.c_str(), path.c_str(),
                              MOVEFILE_REPLACE_EXISTING |
                                  MOVEFILE_WRITE_THROUGH))
                pruneOnlineCache();
            else
                ::DeleteFileW(part.c_str());
        });
}

void JTApp::resolveAndPlay(int index, int qualityPos, int generation)
{
    const auto &track = m_previewTrack;
    const std::string requested =
        m_controller.downloadQuality() == L"128k" ? "128k"
        : m_controller.downloadQuality() == L"320k" ? "320k"
        : m_controller.downloadQuality() == L"flac24bit" ? "flac24bit"
                                                          : "flac";
    const std::vector<std::string> chain =
        online::qualityFallbackChain(track, requested);
    if (qualityPos == 0) {
        // 在线缓存本地：有缓存直接播本地，免取链
        const std::wstring cached = findOnlineCache(track, chain);
        if (!cached.empty()) {
            if (m_controller.playPreview(track, cached)) {
                m_onlineStatus = L"本地缓存播放：" + track.name + L" - " +
                                 track.singer;
                showNotice(m_onlineStatus);
                invalidate();
                return;
            }
            ::DeleteFileW(cached.c_str()); // 缓存损坏，删掉走在线
        }
    }
    if (qualityPos >= static_cast<int>(chain.size())) {
        m_onlineStatus = L"试听失败：所有音质取链都失败，换个音源试试。";
        m_previewIndex = -1;
        if (m_controller.previewActive())
            m_controller.stopPreview();
        invalidate();
        return;
    }
    const HWND hwnd = m_hwnd;
    m_controller.sourceEngine()->resolveMusicUrl(
        track.platform, chain[size_t(qualityPos)], track.musicInfoJson,
        [hwnd, generation, index, qualityPos,
         quality = chain[size_t(qualityPos)]](online::ResolveResult result) {
            auto *event = new OnlineEvent();
            event->kind = OnlineEvent::PreviewResolved;
            event->quality = quality;
            event->generation = generation;
            event->index = index;
            event->qualityPos = qualityPos;
            event->ok = result.ok;
            event->url = result.url;
            event->text = result.error;
            if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                reinterpret_cast<LPARAM>(event)))
                delete event;
        });
}

void JTApp::downloadOnlineTrack(int index)
{
    if (index < 0 || index >= static_cast<int>(m_onlineResults.size()))
        return;
    if (m_controller.sourceEngine()->enabledCount() == 0) {
        m_onlineStatus = L"尚未导入音源，先到「音源管理」导入第三方音源文件。";
        invalidate();
        return;
    }
    DownloadTask task;
    task.track = m_onlineResults[size_t(index)];
    task.resultIndex = index;
    const std::string requested =
        m_controller.downloadQuality() == L"128k" ? "128k"
        : m_controller.downloadQuality() == L"320k" ? "320k"
        : m_controller.downloadQuality() == L"flac24bit" ? "flac24bit"
                                                          : "flac";
    task.chain = online::qualityFallbackChain(task.track, requested);
    m_downloadQueue.push_back(std::move(task));
    m_onlineStatus = L"已加入下载队列：" +
                     m_onlineResults[size_t(index)].name;
    startNextDownload();
    invalidate();
}

void JTApp::queuePlaylistDownloads(const std::vector<int> &sourceIndices)
{
    if (sourceIndices.empty()) {
        showNotice(L"没有可下载的在线歌曲");
        invalidate();
        return;
    }
    if (m_controller.sourceEngine()->enabledCount() == 0) {
        showNotice(L"尚未导入音源，先到「音源管理」导入第三方音源文件");
        invalidate();
        return;
    }
    const std::string requested =
        m_controller.downloadQuality() == L"128k" ? "128k"
        : m_controller.downloadQuality() == L"320k" ? "320k"
        : m_controller.downloadQuality() == L"flac24bit" ? "flac24bit"
                                                          : "flac";
    int queued = 0;
    int skipped = 0;
    for (int source : sourceIndices) {
        const Track t = m_controller.playlist()->trackAt(source);
        if (!t.isOnline())
            continue;
        // 已在下载队列的同一首不重复排队
        bool already = false;
        for (const DownloadTask &queuedTask : m_downloadQueue) {
            if (queuedTask.track.platform == t.onlinePlatform
                && queuedTask.track.songmid == t.songmid) {
                already = true;
                break;
            }
        }
        if (already) {
            ++skipped;
            continue;
        }
        DownloadTask task;
        task.track = onlineTrackFromPlaylist(t);
        task.resultIndex = -1;
        task.fromPlaylist = true;
        task.chain = online::qualityFallbackChain(task.track, requested);
        m_downloadQueue.push_back(std::move(task));
        ++queued;
    }
    if (queued > 0) {
        m_onlineStatus = L"已加入下载队列 " + std::to_wstring(queued)
                         + L" 首";
        showNotice(m_onlineStatus
                   + (skipped > 0
                          ? L"（" + std::to_wstring(skipped)
                                + L" 首已在队列）"
                          : std::wstring()));
        startNextDownload();
    } else {
        showNotice(L"已在下载队列中");
    }
    invalidate();
}

void JTApp::startNextDownload()
{
    if (m_downloading || m_downloadQueue.empty())
        return;
    m_downloading = true;
    m_downloadPercent = -1;
    DownloadTask &task = m_downloadQueue.front();
    m_downloadIndex = task.resultIndex;
    m_downloadName = task.track.name;
    m_downloadQualityLabel =
        task.chain.empty() ? std::wstring()
                           : qualityLabel(task.chain[size_t(task.qualityPos)]);
    const HWND hwnd = m_hwnd;
    const int qualityPos = task.qualityPos;
    m_controller.sourceEngine()->resolveMusicUrl(
        task.track.platform, task.chain[size_t(qualityPos)],
        task.track.musicInfoJson,
        [hwnd, qualityPos](online::ResolveResult result) {
            // 取链回调在工作线程：下载也在这里接力，进度/结果投递 UI
            if (!result.ok) {
                auto *event = new OnlineEvent();
                event->kind = OnlineEvent::DownloadDone;
                event->ok = false;
                event->qualityPos = qualityPos;
                event->text = result.error;
                if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                    reinterpret_cast<LPARAM>(event)))
                    delete event;
                return;
            }
            // 任务数据在 UI 线程队列里，这里只带走直链；
            // 真正下载由 UI 线程收到 DownloadDone(ok,url) 后启动，
            // 避免跨线程碰队列。
            auto *event = new OnlineEvent();
            event->kind = OnlineEvent::DownloadDone;
            event->ok = true;
            event->qualityPos = qualityPos;
            event->url = result.url;
            if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                reinterpret_cast<LPARAM>(event)))
                delete event;
        });
}

void JTApp::updateAllSources()
{
    if (m_sourceUpdating)
        return;
    struct Target {
        std::wstring path;
        std::wstring url;
        std::wstring name;
    };
    std::vector<Target> targets;
    int skipped = 0;
    for (const auto &source : m_controller.sourceEngine()->sources()) {
        // URL 导入的按本地保存的导入链接更新；文件导入的用脚本 @updateUrl
        const std::wstring url = online::sourceUpdateUrl(source);
        if (url.rfind(L"https://", 0) == 0 ||
            url.rfind(L"http://", 0) == 0)
            targets.push_back({source.path, url, source.name});
        else
            ++skipped;
    }
    if (targets.empty()) {
        showNotice(L"没有可更新的音源（需从 URL 导入或脚本带 @updateUrl）");
        return;
    }
    m_sourceUpdating = true;
    showNotice(L"正在更新音源（" + std::to_wstring(targets.size()) +
               L" 个）…");
    struct State {
        std::vector<Target> targets;
        std::size_t index = 0;
        int updated = 0;
        int unchanged = 0;
        int failed = 0;
        int skipped = 0;
        std::wstring firstError;
    };
    auto state = std::make_shared<State>();
    state->targets = std::move(targets);
    state->skipped = skipped;
    const HWND hwnd = m_hwnd;
    // 逐个顺序更新：下载 -> 沙箱校验 -> 原子替换，失败保留旧版
    auto step = std::make_shared<std::function<void()>>();
    *step = [this, hwnd, state, step] {
        if (state->index >= state->targets.size()) {
            auto *event = new OnlineEvent();
            event->kind = OnlineEvent::SourceUpdateDone;
            event->ok = state->failed == 0;
            event->text = L"音源更新完成：更新 " +
                          std::to_wstring(state->updated) + L" 个，已是最新 " +
                          std::to_wstring(state->unchanged) + L" 个";
            if (state->failed > 0)
                event->text += L"，失败 " +
                               std::to_wstring(state->failed) + L" 个（" +
                               state->firstError + L"）";
            if (state->skipped > 0)
                event->text += L"，无链接跳过 " +
                               std::to_wstring(state->skipped) + L" 个";
            if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                reinterpret_cast<LPARAM>(event)))
                delete event;
            return;
        }
        const Target target = state->targets[state->index++];
        online::fetchBytesAsync(
            target.url, 4u << 20,
            [this, state, step, target](bool ok,
                                        std::vector<std::uint8_t> bytes,
                                        std::wstring error) {
                if (!ok) {
                    ++state->failed;
                    if (state->firstError.empty())
                        state->firstError = target.name + L" 下载失败";
                } else {
                    bool unchanged = false;
                    std::wstring updateError;
                    if (m_controller.sourceEngine()->updateSource(
                            target.path, bytes, &updateError, &unchanged)) {
                        if (unchanged)
                            ++state->unchanged;
                        else
                            ++state->updated;
                    } else {
                        ++state->failed;
                        if (state->firstError.empty())
                            state->firstError =
                                target.name + L" " + updateError;
                    }
                }
                (*step)();
            });
    };
    (*step)();
    invalidate();
}

void JTApp::importSourceFromUrl()
{
    if (m_urlImporting)
        return;
    std::wstring url = panelEditText();
    const std::size_t b = url.find_first_not_of(L" \t\r\n");
    const std::size_t e = url.find_last_not_of(L" \t\r\n");
    url = b == std::wstring::npos ? std::wstring() : url.substr(b, e - b + 1);
    if (url.rfind(L"https://", 0) != 0 && url.rfind(L"http://", 0) != 0) {
        showNotice(L"请输入 http/https 开头的音源链接");
        return;
    }
    m_urlImporting = true;
    showNotice(L"正在下载音源…");
    const HWND hwnd = m_hwnd;
    online::fetchBytesAsync(
        url, 4u << 20,
        [this, hwnd, url](bool ok, std::vector<std::uint8_t> bytes,
                          std::wstring error) {
            auto *event = new OnlineEvent();
            event->kind = OnlineEvent::SourceImportDone;
            event->ok = false;
            if (!ok) {
                event->text = L"音源下载失败：" + error;
            } else {
                // 保存到 appDataDir/sources/<文件名>，再走沙箱校验导入
                std::wstring name = url;
                const std::size_t q = name.find(L'?');
                if (q != std::wstring::npos)
                    name.resize(q);
                const std::size_t slash = name.find_last_of(L'/');
                name = slash == std::wstring::npos
                           ? L"source.js"
                           : name.substr(slash + 1);
                if (name.size() < 3 ||
                    name.substr(name.size() - 3) != L".js")
                    name += L".js";
                name = online::sanitizeFileName(name);
                const std::wstring dir =
                    text::joinPath(text::appDataDir(), L"sources");
                text::ensureDir(dir);
                std::wstring path = text::joinPath(dir, name);
                // 同一 URL 重复导入复用原条目文件，不产生重复音源；
                // 先备份旧内容，校验失败恢复，不毁掉原音源
                bool reused = false;
                std::vector<std::uint8_t> oldBytes;
                for (const auto &existing :
                     m_controller.sourceEngine()->sources()) {
                    if (existing.url == url) {
                        path = existing.path;
                        reused = true;
                        text::readFileBytes(path, oldBytes);
                        break;
                    }
                }
                if (!reused) {
                    for (int i = 1; text::fileExists(path); ++i) {
                        path = text::joinPath(
                            dir, name.substr(0, name.size() - 3) + L" (" +
                                     std::to_wstring(i) + L").js");
                    }
                }
                if (!text::writeFileBytes(path, bytes)) {
                    event->text = L"音源保存失败";
                } else {
                    std::wstring importError;
                    if (m_controller.sourceEngine()->importSource(
                            path, &importError, url)) {
                        event->ok = true;
                        event->text = L"音源导入成功";
                    } else if (reused) {
                        if (!oldBytes.empty())
                            text::writeFileBytes(path, oldBytes);
                        event->text = L"音源校验失败，已保留原音源：" +
                                      importError;
                    } else {
                        ::DeleteFileW(path.c_str()); // 校验失败不留文件
                        event->text = L"音源校验失败：" + importError;
                    }
                }
            }
            if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                reinterpret_cast<LPARAM>(event)))
                delete event;
        });
    invalidate();
}

void JTApp::handleOnlineEvent(void *eventPtr)
{
    std::unique_ptr<OnlineEvent> event(
        static_cast<OnlineEvent *>(eventPtr));
    switch (event->kind) {
    case OnlineEvent::PlaylistImportDone: {
        if (!event->playlist.ok) {
            showNotice(event->playlist.error.empty()
                           ? L"歌单导入失败"
                           : event->playlist.error);
            break;
        }
        std::vector<Track> tracks;
        for (const online::OnlineTrack &ot : event->playlist.tracks) {
            Track t;
            t.path = L"online://" +
                     std::wstring(ot.platform.begin(), ot.platform.end()) +
                     L"/" + ot.songmid;
            t.title = ot.name;
            t.artist = ot.singer;
            t.album = ot.albumName;
            t.duration = ot.intervalSec;
            t.onlinePlatform = ot.platform;
            t.songmid = ot.songmid;
            t.strMediaMid = ot.strMediaMid;
            t.albumId = ot.albumId;
            t.imgUrl = ot.imgUrl;
            t.musicInfoJson = ot.musicInfoJson;
            tracks.push_back(std::move(t));
        }
        const int added = m_controller.playlist()->addOnlineTracks(
            tracks, m_importTargetList);
        showNotice(L"歌单「" + event->playlist.name + L"」导入 " +
                   std::to_wstring(event->playlist.tracks.size()) +
                   L" 首（新增 " + std::to_wstring(added) + L"）到" +
                   m_importTargetList);
        break;
    }
    case OnlineEvent::SearchDone: {
        if (event->generation != m_onlineGeneration)
            return;
        m_onlineSearching = false;
        if (!event->search.ok) {
            m_onlineStatus = event->search.error;
        } else {
            if (m_onlineListMode && !event->search.title.empty())
                m_onlineListTitle = L"歌单「" + event->search.title + L"」";
            m_onlineResults = std::move(event->search.tracks);
            m_onlineTotal = event->search.total;
            m_onlinePage = event->search.page;
            m_onlineScrollY = 0.0;
            m_onlineSelectedIndex = -1;
            m_previewIndex = -1;
            m_onlineStatus =
                m_onlineResults.empty()
                    ? L"没有找到相关歌曲，换个关键词试试。"
                    : m_onlineListMode
                          ? m_onlineListTitle + L"共 " +
                                std::to_wstring(m_onlineResults.size()) +
                                L" 首，单击选中，点「试听」播放、「下载」保存。"
                          : online::platformLabel(
                                kOnlinePlatformIds[m_onlinePlatform]) +
                                L"找到 " +
                                std::to_wstring(m_onlineResults.size()) +
                                L" 首，单击选中，点「试听」播放、「下载」保存。";
        }
        break;
    }
    case OnlineEvent::PreviewResolved: {
        if (event->generation != m_onlineGeneration)
            return;
        const auto &track = m_previewTrack;
        if (event->ok &&
            m_controller.playPreview(track, event->url)) {
            m_onlineStatus = L"在线播放：" + track.name + L" - " +
                             track.singer;
            showNotice(m_onlineStatus);
            cacheOnlineTrack(track, event->quality, event->url);
        } else {
            // 取链失败或直链打不开：降一档音质重试
            resolveAndPlay(event->index, event->qualityPos + 1,
                           event->generation);
            return;
        }
        break;
    }
    case OnlineEvent::DownloadProgress:
        // 进度只变状态行+行内按钮百分比：百分比没变不重绘，
        // 变了也只失效在线面板区域，不再全窗 invalidate
        // （逐块全窗重绘+Present 是下载屏闪主因）。
        if (event->percent == m_downloadPercent)
            return;
        m_downloadPercent = event->percent;
        if (m_panel == Panel::OnlineSearch)
            invalidateRect(panelRect());
        return;
    case OnlineEvent::DownloadDone: {
        if (m_downloadQueue.empty()) {
            m_downloading = false;
            break;
        }
        DownloadTask &task = m_downloadQueue.front();
        if (!event->ok && event->url.empty()) {
            // 取链失败：降音质重试，链尽则放弃本首
            if (task.qualityPos + 1 < static_cast<int>(task.chain.size())) {
                const std::wstring from =
                    qualityLabel(task.chain[size_t(task.qualityPos)]);
                ++task.qualityPos;
                m_onlineStatus = from + L" 取链失败，降为 " +
                                 qualityLabel(task.chain[size_t(task.qualityPos)]) +
                                 L" 下载：" + task.track.name;
                showNotice(m_onlineStatus);
                m_downloading = false;
                startNextDownload();
            } else {
                showNotice(L"下载失败：" + task.track.name +
                           (event->text.empty() ? L"" : L"（" + event->text + L"）"));
                m_downloadQueue.erase(m_downloadQueue.begin());
                m_downloading = false;
                m_downloadIndex = -1;
                startNextDownload();
            }
            break;
        }
        if (!event->url.empty() && event->text.empty()) {
            // 取链成功：在 UI 线程启动实际下载
            const HWND hwnd = m_hwnd;
            const online::OnlineTrack track = task.track;
            online::downloadAsync(
                track, event->url, m_controller.downloadDir(),
                [hwnd](std::int64_t done, std::int64_t total) {
                    auto *progress = new OnlineEvent();
                    progress->kind = OnlineEvent::DownloadProgress;
                    progress->percent =
                        total > 0 ? int(done * 100 / total) : -1;
                    if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                        reinterpret_cast<LPARAM>(progress)))
                        delete progress;
                },
                [hwnd](online::DownloadResult result) {
                    auto *done = new OnlineEvent();
                    done->kind = OnlineEvent::DownloadDone;
                    done->ok = result.ok;
                    done->bitDepth = result.bitDepth;
                    done->text = result.ok ? result.path : result.error;
                    done->url = L"done"; // 标记下载阶段完成
                    if (!::PostMessageW(hwnd, kOnlineEventMsg, 0,
                                        reinterpret_cast<LPARAM>(done)))
                        delete done;
                });
            break;
        }
        // 下载阶段完成
        if (event->ok) {
            // 下载完成入本地列表（在线列表已取消）
            if (!task.fromPlaylist)
                m_controller.playlist()->addPaths({event->text});
            // 下载完成顺手入在线缓存，下次试听直接播本地
            {
                const std::string quality =
                    task.chain.empty()
                        ? std::string("flac")
                        : task.chain[size_t(std::min(
                              task.qualityPos,
                              static_cast<int>(task.chain.size()) - 1))];
                if (findOnlineCache(task.track, {quality}).empty()) {
                    std::wstring ext =
                        online::guessExtension(event->text, std::wstring());
                    if (ext.empty())
                        ext = quality.rfind("flac", 0) == 0 ? L"flac"
                                                            : L"mp3";
                    const std::wstring cachePath =
                        onlineCachePath(task.track, quality, ext);
                    text::ensureDir(text::dirName(cachePath));
                    if (::CopyFileW(event->text.c_str(), cachePath.c_str(),
                                    FALSE))
                        pruneOnlineCache();
                }
            }
            const std::string gotQuality =
                task.chain.empty()
                    ? std::string()
                    : task.chain[size_t(std::min(
                          task.qualityPos,
                          static_cast<int>(task.chain.size()) - 1))];
            if (gotQuality == "flac24bit" && event->bitDepth > 0 &&
                event->bitDepth < 24) {
                // 请求 24bit 但音源实际返回低位深：明示，不冒充 24bit
                m_onlineStatus = L"下载完成，但音源返回 " +
                                 std::to_wstring(event->bitDepth) +
                                 L"bit（非 24bit）：" + event->text;
                showNotice(L"音源返回 " +
                           std::to_wstring(event->bitDepth) +
                           L"bit，非 24bit，换个音源试试");
            } else if (m_downloadQueue.size() > 1) {
                // 整表/批量下载：报剩余数，不逐首刷完成提示
                showNotice(L"下载完成：" + task.track.name + L"，剩余 "
                           + std::to_wstring(m_downloadQueue.size() - 1)
                           + L" 首");
                m_onlineStatus = L"下载完成（" + qualityLabel(gotQuality)
                                 + L"）：" + event->text;
            } else {
                showNotice(task.fromPlaylist ? L"下载完成："
                                                  + task.track.name
                                             : L"下载完成，已加入本地列表");
                m_onlineStatus = L"下载完成（" + qualityLabel(gotQuality) +
                                 (event->bitDepth > 0
                                      ? L" · " +
                                            std::to_wstring(event->bitDepth) +
                                            L"bit"
                                      : std::wstring()) +
                                 L"）：" + event->text;
            }
        } else {
            showNotice(L"下载失败：" + event->text);
        }
        m_downloadQueue.erase(m_downloadQueue.begin());
        m_downloading = false;
        m_downloadIndex = -1;
        m_downloadPercent = -1;
        startNextDownload();
        break;
    }
    case OnlineEvent::SourceImportDone:
        m_urlImporting = false;
        showNotice(event->text);
        break;
    case OnlineEvent::SourceUpdateDone:
        m_sourceUpdating = false;
        showNotice(event->text);
        break;
    }
    invalidate();
}

void JTApp::checkForUpdate()
{
    if (m_updateBusy)
        return;
    m_updateBusy = true;
    m_updatePercent = -1;
    m_updateStatus = L"正在检查更新…";
    const HWND hwnd = m_hwnd;
    updater::checkAsync(
        JT_WIDEN(JT_PLAYER_VERSION),
        [hwnd](updater::ReleaseInfo info) {
            auto *event = new UpdateEvent();
            event->kind = UpdateEvent::Checked;
            event->release = std::move(info);
            if (!::PostMessageW(hwnd, kUpdateEventMsg, 0,
                                reinterpret_cast<LPARAM>(event)))
                delete event;
        });
    invalidate();
}

void JTApp::handleUpdateEvent(void *eventPtr)
{
    std::unique_ptr<UpdateEvent> event(
        static_cast<UpdateEvent *>(eventPtr));
    const HWND hwnd = m_hwnd;
    switch (event->kind) {
    case UpdateEvent::Checked: {
        if (!event->release.hasUpdate) {
            // 已是最新 / 尚无 Release / 网络失败：状态行明确提示
            m_updateBusy = false;
            m_updateStatus = event->release.message;
            break;
        }
        const updater::ReleaseInfo release = event->release;
        m_updateStatus = release.message;
        invalidate();
        const std::wstring prompt =
            L"发现新版 v" + release.version + L"（当前 v" +
            JT_WIDEN(JT_PLAYER_VERSION) +
            L"）。\n下载更新包并安装？完成后自动重启播放器。";
        if (::MessageBoxW(m_hwnd, prompt.c_str(), L"JT Player 在线更新",
                          MB_YESNO | MB_ICONQUESTION) != IDYES) {
            m_updateBusy = false;
            m_updateStatus = release.message + L"，已取消更新";
            break;
        }
        m_updateStatus = L"正在下载更新包 v" + release.version + L"…";
        m_updatePercent = 0;
        updater::downloadAndStageAsync(
            release,
            [hwnd](std::int64_t done, std::int64_t total) {
                auto *progress = new UpdateEvent();
                progress->kind = UpdateEvent::Progress;
                progress->percent =
                    total > 0 ? int(done * 100 / total) : -1;
                if (!::PostMessageW(hwnd, kUpdateEventMsg, 0,
                                    reinterpret_cast<LPARAM>(progress)))
                    delete progress;
            },
            [hwnd](updater::StageResult stage) {
                auto *done = new UpdateEvent();
                done->kind = UpdateEvent::Staged;
                done->stage = std::move(stage);
                if (!::PostMessageW(hwnd, kUpdateEventMsg, 0,
                                    reinterpret_cast<LPARAM>(done)))
                    delete done;
            });
        break;
    }
    case UpdateEvent::Progress:
        if (event->percent == m_updatePercent)
            return;
        m_updatePercent = event->percent;
        if (m_panel == Panel::Settings)
            invalidateRect(panelRect());
        return;
    case UpdateEvent::Staged: {
        m_updatePercent = -1;
        if (!event->stage.ok) {
            m_updateBusy = false;
            m_updateStatus = event->stage.message;
            break;
        }
        m_updateStatus = L"下载完成，正在安装…";
        const std::wstring stagedDir = event->stage.stagedDir;
        const std::wstring dir = exeDir();
        std::thread([hwnd, stagedDir, dir] {
            auto *applied = new UpdateEvent();
            applied->kind = UpdateEvent::Applied;
            std::wstring error;
            applied->ok =
                updater::applyStagedUpdate(stagedDir, dir, error);
            applied->text = error;
            if (!::PostMessageW(hwnd, kUpdateEventMsg, 0,
                                reinterpret_cast<LPARAM>(applied)))
                delete applied;
        }).detach();
        break;
    }
    case UpdateEvent::Applied: {
        m_updateBusy = false;
        if (!event->ok) {
            m_updateStatus = L"更新失败：" + event->text +
                             L"（现有版本不受影响）";
            break;
        }
        m_updateStatus = L"更新完成，正在重启…";
        // 启动新版（带标记等旧进程释放单实例互斥体），再退出旧进程；
        // WM_DESTROY 里 saveState，播放位置/设置不丢
        wchar_t exePath[MAX_PATH] = {};
        if (::GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
            ::ShellExecuteW(nullptr, L"open", exePath, L"--jt-updated",
                            exeDir().c_str(), SW_SHOWNORMAL);
        }
        m_exiting = true; // 绕过关闭到托盘
        ::DestroyWindow(m_hwnd);
        return;
    }
    }
    invalidate();
}

bool JTApp::panelMouseDown(float x, float y)
{
    m_layout = computeLayout();
    m_panelHits = buildPanelHits();
    const PanelHit *hit = panelHitAt(x, y);
    if (!hit) {
        if (!contains(panelRect(), x, y))
            closePanel(); // 点面板外关闭
        return true;      // 面板打开时吞掉所有点击
    }
    const PanelHit hitCopy = *hit;
    switch (hitCopy.action) {
    case kPanelEqBand:
    case kPanelFontSlider:
    case kPanelOffsetSlider:
    case kPanelVolumeSlider:
        m_panelDragAction = hitCopy.action;
        m_panelDragArg = hitCopy.arg;
        ::SetCapture(m_hwnd);
        panelDragTo(x, y);
        break;
    default:
        activatePanelHit(hitCopy);
        break;
    }
    invalidate();
    return true;
}

void JTApp::panelDragTo(float x, float y)
{
    m_panelHits = buildPanelHits();
    for (const PanelHit &hit : m_panelHits) {
        if (hit.action != m_panelDragAction || hit.arg != m_panelDragArg)
            continue;
        if (hit.action == kPanelEqBand) {
            const double ratio = std::clamp(
                static_cast<double>((hit.rect.bottom - y) /
                                    std::max(1.0f, rectHeight(hit.rect))),
                0.0, 1.0);
            const double gain = std::round((-12.0 + ratio * 24.0) * 2.0) / 2.0;
            m_controller.player()->setEqGain(hit.arg, gain); // 实时生效
        } else {
            const double ratio = std::clamp(
                static_cast<double>((x - hit.rect.left) /
                                    std::max(1.0f, rectWidth(hit.rect))),
                0.0, 1.0);
            if (hit.action == kPanelFontSlider)
                m_controller.setLyricsFontSize(
                    static_cast<int>(std::llround(14.0 + ratio * 46.0)));
            else if (hit.action == kPanelOffsetSlider)
                m_controller.setLyricsOffsetMs(static_cast<int>(
                    std::llround((-3000.0 + ratio * 6000.0) / 50.0) * 50));
            else if (hit.action == kPanelVolumeSlider)
                m_controller.player()->setVolume(ratio);
        }
        break;
    }
    // 拖滑杆只刷面板（字号滑杆另刷歌词区、音量另刷底栏）
    invalidateRect(panelRect());
    invalidateRect(m_layout.lyricsStage);
    invalidateRect(m_layout.bottomBar);
}

void JTApp::activatePanelHit(const PanelHit &hit)
{
    PlayerEngine *player = m_controller.player();
    switch (hit.action) {
    case kPanelClose:
        closePanel();
        break;
    case kPanelEqPreset:
        player->setEqPreset(hit.arg);
        break;
    case kPanelEqToggle:
        player->setEqEnabled(!player->eqEnabled());
        break;
    case kPanelVocalToggle:
        player->toggleVocal();
        break;
    case kPanelColorSwatch:
        m_controller.setLyricsColor(kLyricsColorPresets[hit.arg]);
        break;
    case kPanelColorCustom:
        chooseCustomLyricsColor();
        break;
    case kPanelOnlineToggle:
        m_controller.setOnlineLyricsEnabled(
            !m_controller.onlineLyricsEnabled());
        break;
    case kPanelLyricsBgToggle:
        m_controller.setLyricsCoverBg(!m_controller.lyricsCoverBg());
        break;
    case kPanelLyricsBgDir:
        chooseLyricsBgDir();
        break;
    case kPanelLyricsBgClear:
        m_controller.setLyricsBgDir(L"");
        m_bgImages.clear();
        m_bgScannedDir.clear();
        m_bgBitmap.Reset();
        m_bgKey.clear();
        ++m_bgGeneration;
        break;
    case kPanelRepeatMode:
        m_controller.setRepeatMode(
            static_cast<AppController::RepeatMode>(hit.arg));
        break;
    case kPanelSkinChoice:
        if (hit.arg >= 0 &&
            hit.arg < static_cast<int>(m_skinStems.size()))
            applySkin(m_skinStems[hit.arg], true); // 即时重载全窗重绘
        break;
    case kPanelOpenEq:
        openPanel(Panel::Eq);
        break;
    case kPanelAutoPlayToggle:
        m_controller.setAutoPlayOnOpen(!m_controller.autoPlayOnOpen());
        break;
    case kPanelCloseToTrayToggle:
        m_controller.setCloseToTray(!m_controller.closeToTray());
        break;
    case kPanelUiMode:
        applyUiMode(hit.arg == 1 ? L"cat" : L"classic"); // 立即生效并落盘
        break;
    case kPanelRepoLink:
        ::ShellExecuteW(m_hwnd, L"open", updater::repoUrl(), nullptr,
                        nullptr, SW_SHOWNORMAL);
        break;
    case kPanelCheckUpdate:
        checkForUpdate();
        break;
    case kPanelSettingsTab:
        m_settingsTab = hit.arg;
        layoutPanelEdit();
        break;
    case kPanelSourceImport:
        importSourcesDialog();
        break;
    case kPanelSourceToggle: {
        const auto sources = m_controller.sourceEngine()->sources();
        if (hit.arg >= 0 && hit.arg < int(sources.size()))
            m_controller.sourceEngine()->setEnabled(
                hit.arg, !sources[size_t(hit.arg)].enabled);
        break;
    }
    case kPanelSourceUp:
        m_controller.sourceEngine()->moveSource(hit.arg, -1);
        break;
    case kPanelSourceDown:
        m_controller.sourceEngine()->moveSource(hit.arg, 1);
        break;
    case kPanelSourceRemove:
        m_controller.sourceEngine()->removeSource(hit.arg);
        break;
    case kPanelDownloadDir:
        chooseDownloadDir();
        break;
    case kPanelDownloadQuality: {
        const wchar_t *const values[] = {L"128k", L"320k", L"flac",
                                         L"flac24bit"};
        if (hit.arg >= 0 && hit.arg < 4)
            m_controller.setDownloadQuality(values[hit.arg]);
        break;
    }
    case kPanelOpenSources:
        m_settingsTab = 1;
        openPanel(Panel::Settings);
        break;
    case kPanelSourceImportUrl:
        m_urlImportMode = !m_urlImportMode;
        layoutPanelEdit();
        if (m_urlImportMode && m_panelEdit)
            ::SetFocus(m_panelEdit);
        break;
    case kPanelSourceImportUrlGo:
        importSourceFromUrl();
        break;
    case kPanelSourceUpdateAll:
        updateAllSources();
        break;
    case kPanelOnlinePlatform:
        if (m_onlinePlatform != hit.arg) {
            m_onlinePlatform = hit.arg;
            doOnlineSearch(1); // 空=该平台Top50，链接=歌单，否则搜索
        }
        break;
    case kPanelOnlineSearchGo:
        doOnlineSearch(1);
        break;
    case kPanelOnlineRow:
        m_onlineSelectedIndex = hit.arg; // 单击只选中，不直接试听
        break;
    case kPanelOnlinePreview:
        m_onlineSelectedIndex = hit.arg;
        previewOnlineTrack(hit.arg);
        break;
    case kPanelOnlineDownload:
        m_onlineSelectedIndex = hit.arg;
        downloadOnlineTrack(hit.arg);
        break;
    case kPanelOnlinePrevPage:
        if (!m_onlineListMode && m_onlinePage > 1)
            doOnlineSearch(m_onlinePage - 1);
        break;
    case kPanelOnlineNextPage:
        if (!m_onlineListMode &&
            (m_onlineTotal == 0 || m_onlinePage * 30 < m_onlineTotal))
            doOnlineSearch(m_onlinePage + 1);
        break;
    case kPanelOnlineStopPreview:
        ++m_onlineGeneration;
        m_previewIndex = -1;
        m_controller.stopPreview();
        m_onlineStatus = L"已停止试听，回到本地播放。";
        break;
    default:
        break;
    }
    invalidate();
}

void JTApp::chooseCustomLyricsColor()
{
    theme::Color current = m_theme.colors.signal;
    theme::parseColor(m_controller.lyricsColor(), current);
    static COLORREF customColors[16] = {};
    CHOOSECOLORW choose = {};
    choose.lStructSize = sizeof(choose);
    choose.hwndOwner = m_hwnd;
    choose.rgbResult = RGB(current.r, current.g, current.b);
    choose.lpCustColors = customColors;
    choose.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (::ChooseColorW(&choose)) {
        wchar_t buf[16] = {};
        swprintf_s(buf, L"#%02X%02X%02X", GetRValue(choose.rgbResult),
                   GetGValue(choose.rgbResult), GetBValue(choose.rgbResult));
        m_controller.setLyricsColor(buf);
    }
}


// ---- W5 系统集成 ----
// 图标不依赖 .rc 资源：按 Theme token 逐像素光栅化（4x 超采样抗锯齿），
// 托盘图标随皮肤 accent/ink 变色，缩略图按钮为 ink 色字形。
HICON JTApp::makeGlyphIcon(int kind, int sizePx) const
{
    const int n = sizePx;
    std::vector<uint32_t> pixels(static_cast<size_t>(n) * n, 0);
    const theme::Color accent = m_theme.colors.accent;
    const theme::Color ink = m_theme.colors.ink;
    // 归一化坐标（0..1）形状判定；返回覆盖颜色，alpha=0 表示透明
    auto sample = [&](double x, double y, theme::Color &out) {
        const double dx = x - 0.5, dy = y - 0.5;
        auto inTriangle = [](double px, double py, double x0, double y0,
                             double x1, double y1, double x2, double y2) {
            const double d = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2);
            const double a = ((y1 - y2) * (px - x2) + (x2 - x1) * (py - y2)) / d;
            const double b = ((y2 - y0) * (px - x2) + (x0 - x2) * (py - y2)) / d;
            const double c = 1.0 - a - b;
            return a >= 0.0 && b >= 0.0 && c >= 0.0;
        };
        switch (kind) {
        case kGlyphTray:
            if (dx * dx + dy * dy > 0.48 * 0.48)
                return false;
            out = inTriangle(x, y, 0.40, 0.32, 0.40, 0.68, 0.70, 0.50) ? ink
                                                                        : accent;
            return true;
        case kGlyphPlay:
            out = ink;
            return inTriangle(x, y, 0.30, 0.22, 0.30, 0.78, 0.76, 0.50);
        case kGlyphPause:
            out = ink;
            return y >= 0.24 && y <= 0.76 &&
                   ((x >= 0.28 && x <= 0.44) || (x >= 0.56 && x <= 0.72));
        case kGlyphPrevious:
            out = ink;
            return (x >= 0.20 && x <= 0.32 && y >= 0.24 && y <= 0.76) ||
                   inTriangle(x, y, 0.82, 0.24, 0.82, 0.76, 0.38, 0.50);
        case kGlyphNext:
            out = ink;
            return (x >= 0.68 && x <= 0.80 && y >= 0.24 && y <= 0.76) ||
                   inTriangle(x, y, 0.18, 0.24, 0.18, 0.76, 0.62, 0.50);
        default:
            return false;
        }
    };
    constexpr int kSub = 4;
    for (int py = 0; py < n; ++py) {
        for (int px = 0; px < n; ++px) {
            double r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < kSub; ++sy) {
                for (int sx = 0; sx < kSub; ++sx) {
                    theme::Color c;
                    if (sample((px + (sx + 0.5) / kSub) / n,
                               (py + (sy + 0.5) / kSub) / n, c)) {
                        r += c.r;
                        g += c.g;
                        b += c.b;
                        a += 255.0;
                    }
                }
            }
            const double total = kSub * kSub;
            if (a > 0.0) {
                const double covered = a / 255.0;
                pixels[static_cast<size_t>(py) * n + px] =
                    (static_cast<uint32_t>(a / total) << 24) |
                    (static_cast<uint32_t>(r / covered) << 16) |
                    (static_cast<uint32_t>(g / covered) << 8) |
                    static_cast<uint32_t>(b / covered);
            }
        }
    }
    BITMAPV5HEADER header = {};
    header.bV5Size = sizeof(header);
    header.bV5Width = n;
    header.bV5Height = -n; // 自上而下
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00FF0000;
    header.bV5GreenMask = 0x0000FF00;
    header.bV5BlueMask = 0x000000FF;
    header.bV5AlphaMask = 0xFF000000;
    void *bits = nullptr;
    HDC dc = ::GetDC(nullptr);
    HBITMAP colorBmp = ::CreateDIBSection(
        dc, reinterpret_cast<BITMAPINFO *>(&header), DIB_RGB_COLORS, &bits,
        nullptr, 0);
    ::ReleaseDC(nullptr, dc);
    if (!colorBmp || !bits)
        return nullptr;
    std::memcpy(bits, pixels.data(), pixels.size() * sizeof(uint32_t));
    // 全 0 掩码：透明度完全由 alpha 通道决定
    HBITMAP maskBmp = ::CreateBitmap(n, n, 1, 1, nullptr);
    ICONINFO info = {};
    info.fIcon = TRUE;
    info.hbmColor = colorBmp;
    info.hbmMask = maskBmp;
    HICON icon = ::CreateIconIndirect(&info);
    ::DeleteObject(colorBmp);
    if (maskBmp)
        ::DeleteObject(maskBmp);
    return icon;
}

void JTApp::setupTray()
{
    if (m_trayAdded || !m_hwnd)
        return;
    if (!m_trayIcon)
        m_trayIcon = loadAppIcon(32);
    if (!m_trayIcon)
        m_trayIcon = makeGlyphIcon(kGlyphTray, 32);
    NOTIFYICONDATAW data = {};
    data.cbSize = sizeof(data);
    data.hWnd = m_hwnd;
    data.uID = kTrayIconId;
    data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    data.uCallbackMessage = kTrayMsg;
    data.hIcon = m_trayIcon;
    m_trayTip = L"JT Player";
    wcsncpy_s(data.szTip, m_trayTip.c_str(), _TRUNCATE);
    m_trayAdded = ::Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (m_trayAdded)
        updateTrayTip();
}

void JTApp::removeTray()
{
    if (!m_trayAdded)
        return;
    NOTIFYICONDATAW data = {};
    data.cbSize = sizeof(data);
    data.hWnd = m_hwnd;
    data.uID = kTrayIconId;
    ::Shell_NotifyIconW(NIM_DELETE, &data);
    m_trayAdded = false;
}

void JTApp::updateTrayTip()
{
    if (!m_trayAdded)
        return;
    const std::wstring title = m_controller.currentTitle();
    const std::wstring artist = m_controller.currentArtist();
    std::wstring tip = L"JT Player";
    if (!title.empty()) {
        tip = title;
        if (!artist.empty())
            tip += L" - " + artist;
    }
    if (tip == m_trayTip)
        return;
    m_trayTip = tip;
    NOTIFYICONDATAW data = {};
    data.cbSize = sizeof(data);
    data.hWnd = m_hwnd;
    data.uID = kTrayIconId;
    data.uFlags = NIF_TIP;
    wcsncpy_s(data.szTip, m_trayTip.c_str(), _TRUNCATE);
    ::Shell_NotifyIconW(NIM_MODIFY, &data);
}

void JTApp::showTrayMenu()
{
    HMENU menu = ::CreatePopupMenu();
    if (!menu)
        return;
    const bool playing = m_controller.player()->playing();
    ::AppendMenuW(menu, MF_STRING, kMenuPlayPause,
                  playing ? L"暂停" : L"播放");
    ::AppendMenuW(menu, MF_STRING, kMenuPrevious, L"上一首");
    ::AppendMenuW(menu, MF_STRING, kMenuNext, L"下一首");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kMenuShow, L"显示主窗口");
    ::AppendMenuW(menu,
                  MF_STRING | (m_controller.closeToTray() ? MF_CHECKED : 0),
                  kMenuCloseToTray, L"关闭时最小化到托盘");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kMenuExit, L"退出");
    ::SetMenuDefaultItem(menu, kMenuShow, FALSE);
    POINT cursor = {};
    ::GetCursorPos(&cursor);
    // 托盘菜单标准套路：先前台化，菜单外点击才能正常关闭
    ::SetForegroundWindow(m_hwnd);
    ::TrackPopupMenu(menu, TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, m_hwnd,
                     nullptr);
    ::PostMessageW(m_hwnd, WM_NULL, 0, 0);
    ::DestroyMenu(menu);
}

void JTApp::hideToTray()
{
    setupTray(); // 托盘图标不在时先补上，避免窗口隐藏后无入口
    ::ShowWindow(m_hwnd, SW_HIDE);
    releaseOverlayResources();
    trimGraphicsMemory();
    trimWorkingSet();
}

void JTApp::ensureOnScreen()
{
    RECT rect = {};
    if (!::GetWindowRect(m_hwnd, &rect))
        return;
    // 窗口与任一显示器工作区有交集就不用动；整窗落在屏外才拉回主屏
    if (::MonitorFromRect(&rect, MONITOR_DEFAULTTONULL))
        return;
    RECT work = {};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    ::SetWindowPos(m_hwnd, nullptr,
                   work.left + std::max(0L, (work.right - work.left - width) / 2),
                   work.top + std::max(0L, (work.bottom - work.top - height) / 2),
                   0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

void JTApp::restoreFromTray()
{
    ensureOnScreen();
    if (::IsIconic(m_hwnd))
        ::ShowWindow(m_hwnd, SW_RESTORE);
    else
        ::ShowWindow(m_hwnd, SW_SHOW);
    ::SetForegroundWindow(m_hwnd);
    ::SetFocus(m_hwnd);
    invalidate();
}

void JTApp::registerMediaKeys()
{
    // 全局媒体键：被其他程序占用时 RegisterHotKey 失败，静默降级为
    // 仅 WM_APPCOMMAND（窗口收到系统媒体命令时仍可响应）
    ::RegisterHotKey(m_hwnd, kHotKeyPlayPause, MOD_NOREPEAT,
                     VK_MEDIA_PLAY_PAUSE);
    ::RegisterHotKey(m_hwnd, kHotKeyPrevious, MOD_NOREPEAT,
                     VK_MEDIA_PREV_TRACK);
    ::RegisterHotKey(m_hwnd, kHotKeyNext, MOD_NOREPEAT, VK_MEDIA_NEXT_TRACK);
    ::RegisterHotKey(m_hwnd, kHotKeyStop, MOD_NOREPEAT, VK_MEDIA_STOP);
}

void JTApp::unregisterMediaKeys()
{
    ::UnregisterHotKey(m_hwnd, kHotKeyPlayPause);
    ::UnregisterHotKey(m_hwnd, kHotKeyPrevious);
    ::UnregisterHotKey(m_hwnd, kHotKeyNext);
    ::UnregisterHotKey(m_hwnd, kHotKeyStop);
}

void JTApp::handleMediaCommand(int command)
{
    switch (command) {
    case 0:
        m_controller.togglePlayPause();
        break;
    case 1:
        m_controller.playPrevious();
        break;
    case 2:
        m_controller.playNext();
        break;
    case 3:
        if (m_controller.previewActive()) {
            ++m_onlineGeneration;
            m_previewIndex = -1;
            m_controller.stopPreview();
        } else {
            m_controller.player()->stop();
        }
        break;
    default:
        return;
    }
    invalidate();
}

void JTApp::setupTaskbar()
{
    if (!m_taskbar) {
        Microsoft::WRL::ComPtr<ITaskbarList3> taskbar;
        if (FAILED(::CoCreateInstance(CLSID_TaskbarList, nullptr,
                                      CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&taskbar))))
            return;
        if (FAILED(taskbar->HrInit()))
            return;
        m_taskbar = taskbar;
    }
    if (m_thumbButtonsAdded || !m_hwnd)
        return;
    // 缩略图按钮图标列表：上一首/播放/暂停/下一首（播放暂停共用一钮换图标）
    if (!m_thumbImages) {
        m_thumbIcons = {makeGlyphIcon(kGlyphPrevious, 32),
                        makeGlyphIcon(kGlyphPlay, 32),
                        makeGlyphIcon(kGlyphPause, 32),
                        makeGlyphIcon(kGlyphNext, 32)};
        HIMAGELIST images =
            ::ImageList_Create(32, 32, ILC_COLOR32, 4, 0);
        if (!images)
            return;
        for (HICON icon : m_thumbIcons)
            ::ImageList_AddIcon(images, icon);
        m_thumbImages = images;
    }
    auto *taskbar = static_cast<ITaskbarList3 *>(m_taskbar.Get());
    if (FAILED(taskbar->ThumbBarSetImageList(
            m_hwnd, static_cast<HIMAGELIST>(m_thumbImages))))
        return;
    const bool playing = m_controller.player()->playing();
    THUMBBUTTON buttons[3] = {};
    buttons[0].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
    buttons[0].iId = kMenuPrevious;
    buttons[0].iBitmap = 0;
    wcsncpy_s(buttons[0].szTip, L"上一首", _TRUNCATE);
    buttons[0].dwFlags = THBF_ENABLED;
    buttons[1] = buttons[0];
    buttons[1].iId = kMenuPlayPause;
    buttons[1].iBitmap = playing ? 2 : 1;
    wcsncpy_s(buttons[1].szTip, playing ? L"暂停" : L"播放", _TRUNCATE);
    buttons[2] = buttons[0];
    buttons[2].iId = kMenuNext;
    buttons[2].iBitmap = 3;
    wcsncpy_s(buttons[2].szTip, L"下一首", _TRUNCATE);
    if (SUCCEEDED(taskbar->ThumbBarAddButtons(m_hwnd, 3, buttons))) {
        m_thumbButtonsAdded = true;
        m_thumbPlayState = playing ? 1 : 0;
    }
    updateTaskbar(true);
}

void JTApp::updateTaskbar(bool force)
{
    if (!m_taskbar || !m_hwnd)
        return;
    auto *taskbar = static_cast<ITaskbarList3 *>(m_taskbar.Get());
    PlayerEngine *player = m_controller.player();
    const double duration = player->duration();
    const bool playing = player->playing();
    // 进度条：百分比变化才更新，避免 20fps tick 里刷 COM 调用
    const int percent = duration > 0.0
        ? static_cast<int>(std::clamp(player->positionNow() / duration, 0.0,
                                      1.0) *
                           1000.0)
        : -1;
    if (force || percent != m_taskbarPercent ||
        playing != !m_taskbarPaused) {
        m_taskbarPercent = percent;
        m_taskbarPaused = !playing;
        if (percent < 0) {
            taskbar->SetProgressState(m_hwnd, TBPF_NOPROGRESS);
        } else {
            taskbar->SetProgressState(m_hwnd,
                                      playing ? TBPF_NORMAL : TBPF_PAUSED);
            taskbar->SetProgressValue(m_hwnd,
                                      static_cast<ULONGLONG>(percent), 1000);
        }
    }
    // 缩略图播放/暂停图标随状态切换
    const int playState = playing ? 1 : 0;
    if (m_thumbButtonsAdded && playState != m_thumbPlayState) {
        m_thumbPlayState = playState;
        THUMBBUTTON button = {};
        button.dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
        button.iId = kMenuPlayPause;
        button.iBitmap = playing ? 2 : 1;
        wcsncpy_s(button.szTip, playing ? L"暂停" : L"播放", _TRUNCATE);
        button.dwFlags = THBF_ENABLED;
        taskbar->ThumbBarUpdateButtons(m_hwnd, 1, &button);
    }
}

bool JTApp::forwardToExistingInstance(
    const std::vector<std::wstring> &paths)
{
    // 已有实例可能还在启动（窗口未建）：短暂重试找窗口
    HWND existing = nullptr;
    for (int attempt = 0; attempt < 30 && !existing; ++attempt) {
        existing = ::FindWindowW(kWindowClass, nullptr);
        if (!existing)
            ::Sleep(100);
    }
    if (!existing)
        return false;
    ::AllowSetForegroundWindow(ASFW_ANY);
    if (!paths.empty()) {
        std::wstring payload;
        for (const std::wstring &path : paths) {
            if (!payload.empty())
                payload += L'\n';
            payload += path;
        }
        COPYDATASTRUCT data = {};
        data.dwData = kCopyDataMagic;
        data.cbData =
            static_cast<DWORD>((payload.size() + 1) * sizeof(wchar_t));
        data.lpData = const_cast<wchar_t *>(payload.c_str());
        ::SendMessageW(existing, WM_COPYDATA, 0,
                       reinterpret_cast<LPARAM>(&data));
    } else {
        // 无文件参数：只唤醒已有窗口
        COPYDATASTRUCT data = {};
        data.dwData = kCopyDataMagic;
        data.cbData = sizeof(wchar_t);
        wchar_t empty = L'\0';
        data.lpData = &empty;
        ::SendMessageW(existing, WM_COPYDATA, 0,
                       reinterpret_cast<LPARAM>(&data));
    }
    return true;
}

LRESULT JTApp::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    // 动态注册消息不能进 switch：任务栏按钮就绪 / Explorer 重启后
    // 缩略图按钮与托盘图标都要重建
    if (msg != 0 && msg == m_taskbarCreatedMsg) {
        m_thumbButtonsAdded = false;
        m_taskbarPercent = -1;
        setupTaskbar();
        return 0;
    }
    if (msg != 0 && msg == m_explorerRestartMsg) {
        m_trayAdded = false;
        setupTray();
        m_thumbButtonsAdded = false;
        setupTaskbar();
        return 0;
    }
    switch (msg) {
    case WM_TIMER:
        if (wp == kTickTimerId) {
            const ULONGLONG nowMs = GetTickCount64();
            const double dt = m_lastTickMs > 0
                ? static_cast<double>(nowMs - m_lastTickMs) / 1000.0
                : 0.05;
            m_lastTickMs = nowMs;
            // 拖动缩放节流期间尺寸停住时，由 tick 补上待应用尺寸
            if (m_hasPendingResize &&
                nowMs - m_lastResizeApplyMs >= 33)
                applyPendingResize();
            m_controller.tick();
            // 歌词背景轮播：10 秒换一张（仅开关开且选了文件夹）
            if (m_controller.lyricsCoverBg() &&
                !m_controller.lyricsBgDir().empty()) {
                refreshLyricsBgImages();
                if (m_bgImages.size() > 1 && nowMs >= m_bgNextMs) {
                    m_bgIndex = (m_bgIndex + 1) % m_bgImages.size();
                    m_bgNextMs = nowMs + 10000;
                    m_layout = computeLayout();
                    invalidateRect(m_layout.lyricsStage);
                } else if (m_bgNextMs == 0) {
                    m_bgNextMs = nowMs + 10000;
                }
            }
            syncVideo();
            ensureWaveformScan();
            updateTrayTip();   // 曲名变化才真正发 NIM_MODIFY
            updateTaskbar();   // 百分比/播放状态变化才更新
            const int current = m_controller.lyrics()->currentIndex();
            const double target = std::max(0, current);
            if (m_lyricsDisplayIndex < 0.0 ||
                std::abs(m_lyricsDisplayIndex - target) > 12.0) {
                m_lyricsDisplayIndex = target;
            } else {
                m_lyricsDisplayIndex += (target - m_lyricsDisplayIndex) * 0.28;
                if (std::abs(m_lyricsDisplayIndex - target) < 0.002)
                    m_lyricsDisplayIndex = target;
            }
            // 仪表 20fps 局部重绘：仅播放（或暂停后回落未停）且窗口可见时；
            // 隐藏/最小化时停刷省 CPU，控制器 tick 不受影响（切歌照常）。
            const bool visible = ::IsWindowVisible(hwnd) && !::IsIconic(hwnd);
            const bool playing = m_controller.player()->playing();
            // 拖动缩放中暂停仪表局部刷新，避免与 resize 全窗重绘叠加
            if (visible && !m_inSizeMove && (playing || !metersSettled())) {
                updateMeters(dt);
                m_layout = computeLayout();
                invalidateRect(m_layout.vuMeters);
                invalidateRect(m_layout.waveform);
                invalidateRect(m_layout.rightMeters);
                invalidateRect(m_layout.spectrum);
                invalidateRect(m_layout.rightCover); // 旋转碟
                // 底栏时间只在秒变化时刷，不随 20fps tick 整栏重绘
                const int bottomSecond = static_cast<int>(
                    m_controller.player()->positionNow());
                if (bottomSecond != m_lastBottomSecond) {
                    m_lastBottomSecond = bottomSecond;
                    invalidateRect(m_layout.bottomBar);
                }
                if (current != m_lastLyricsIndex ||
                    std::abs(m_lyricsDisplayIndex - target) > 0.002)
                    invalidateRect(m_layout.lyricsStage);
            }
            m_lastLyricsIndex = current;
            if (!m_notice.empty() && nowMs >= m_noticeUntil) {
                m_notice.clear();
                invalidate();
            }
        }
        return 0;
    case kWaveformReadyMsg:
        // 扫描线程投递：回 UI 线程后才读 peaks 并拷贝持有
        if (m_waveScanner.currentPath() == m_wavePath) {
            m_wavePeaks = m_waveScanner.peaks();
            m_waveScanning = m_waveScanner.scanning();
            invalidateRect(m_layout.waveform);
        }
        return 0;
    case kOnlineEventMsg:
        handleOnlineEvent(reinterpret_cast<void *>(lp));
        return 0;
    case kCoverReadyMsg:
        handleCoverReady(reinterpret_cast<void *>(lp));
        return 0;
    case kUpdateEventMsg:
        handleUpdateEvent(reinterpret_cast<void *>(lp));
        return 0;
    case kTrayMsg:
        if (lp == WM_LBUTTONDBLCLK) {
            restoreFromTray();
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            showTrayMenu();
        }
        return 0;
    case WM_CLOSE:
        // 关闭到托盘（设置可选）：隐藏窗口继续播放，托盘菜单退出
        if (m_controller.closeToTray() && !m_exiting) {
            hideToTray();
            return 0;
        }
        ::DestroyWindow(hwnd);
        return 0;
    case WM_COPYDATA: {
        // 单实例转发：第二个实例的命令行文件（换行分隔）在此播放
        const auto *data = reinterpret_cast<const COPYDATASTRUCT *>(lp);
        if (data && data->dwData == kCopyDataMagic && data->lpData &&
            data->cbData >= sizeof(wchar_t)) {
            const std::wstring payload(
                static_cast<const wchar_t *>(data->lpData),
                data->cbData / sizeof(wchar_t));
            std::vector<std::wstring> paths;
            size_t begin = 0;
            while (begin < payload.size()) {
                const size_t end = payload.find(L'\n', begin);
                std::wstring path = payload.substr(
                    begin, end == std::wstring::npos ? std::wstring::npos
                                                     : end - begin);
                if (!path.empty() && path.back() == L'\0')
                    path.pop_back();
                if (!path.empty())
                    paths.push_back(path);
                if (end == std::wstring::npos)
                    break;
                begin = end + 1;
            }
            restoreFromTray();
            if (!paths.empty())
                m_controller.addPathsAndPlay(paths);
            invalidate();
            return TRUE;
        }
        return FALSE;
    }
    case WM_HOTKEY:
        switch (wp) {
        case kHotKeyPlayPause:
            handleMediaCommand(0);
            break;
        case kHotKeyPrevious:
            handleMediaCommand(1);
            break;
        case kHotKeyNext:
            handleMediaCommand(2);
            break;
        case kHotKeyStop:
            handleMediaCommand(3);
            break;
        default:
            break;
        }
        return 0;
    case WM_APPCOMMAND: {
        // 系统媒体命令（热键被占用时的降级路径、键盘媒体键转发）
        const int command = GET_APPCOMMAND_LPARAM(lp);
        switch (command) {
        case APPCOMMAND_MEDIA_PLAY_PAUSE:
        case APPCOMMAND_MEDIA_PLAY:
        case APPCOMMAND_MEDIA_PAUSE:
            // PLAY/PAUSE 为明确语义：已在该状态则不翻转
            if (command == APPCOMMAND_MEDIA_PLAY &&
                m_controller.player()->playing())
                return TRUE;
            if (command == APPCOMMAND_MEDIA_PAUSE &&
                !m_controller.player()->playing())
                return TRUE;
            handleMediaCommand(0);
            return TRUE;
        case APPCOMMAND_MEDIA_PREVIOUSTRACK:
            handleMediaCommand(1);
            return TRUE;
        case APPCOMMAND_MEDIA_NEXTTRACK:
            handleMediaCommand(2);
            return TRUE;
        case APPCOMMAND_MEDIA_STOP:
            handleMediaCommand(3);
            return TRUE;
        default:
            break;
        }
        break;
    }
    case WM_DISPLAYCHANGE:
        // 显示器插拔/分辨率变化：DPI 由 WM_DPICHANGED 跟进，这里
        // 只确保窗口没落在已消失的显示器上并全窗重绘
        ensureOnScreen();
        invalidate();
        return 0;
    case WM_NCCALCSIZE:
        if (wp) {
            auto *params = reinterpret_cast<NCCALCSIZE_PARAMS *>(lp);
            const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
            if (style & WS_MAXIMIZE) {
                // 最大化时窗口矩形比工作区大一圈帧厚，客户区内缩回来，
                // 内容正好落在工作区，不遮任务栏、不出屏。
                const UINT dpi = ::GetDpiForWindow(hwnd);
                const int frameX =
                    ::GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
                    ::GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                const int frameY =
                    ::GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) +
                    ::GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                params->rgrc[0].left += frameX;
                params->rgrc[0].right -= frameX;
                params->rgrc[0].top += frameY;
                params->rgrc[0].bottom -= frameY;
            }
            return 0; // 客户区 = 整个窗口（最大化时为工作区）
        }
        break;
    case WM_NCHITTEST:
        return hitTestFrame(hwnd, lp);
    case WM_NCACTIVATE:
        m_windowActive = wp != 0;
        invalidateRect(m_layout.topBar);
        return TRUE; // 阻止系统重绘已去掉的非客户区边框
    case WM_ACTIVATE:
        m_windowActive = LOWORD(wp) != WA_INACTIVE;
        invalidateRect(m_layout.topBar);
        break;
    case WM_DWMCOMPOSITIONCHANGED:
        m_frameShapedState = -1; // 合成重启后强制重应用帧样式
        applyFrameStyle();
        invalidate();
        return 0;
    case WM_ENTERSIZEMOVE:
        m_inSizeMove = true;
        return 0;
    case WM_EXITSIZEMOVE:
        m_inSizeMove = false;
        applyPendingResize(); // 松手立即落到最终尺寸并全窗重绘
        return 0;
    case WM_SIZE:
        onResize(LOWORD(lp), HIWORD(lp));
        if (wp == SIZE_MINIMIZED) {
            releaseOverlayResources();
            trimGraphicsMemory();
            trimWorkingSet();
        }
        return 0;
    case WM_DPICHANGED:
        onDpiChanged(HIWORD(wp), reinterpret_cast<const RECT *>(lp));
        return 0;
    case WM_GETMINMAXINFO: {
        auto *info = reinterpret_cast<MINMAXINFO *>(lp);
        const bool cat = m_controller.uiMode() == L"cat";
        info->ptMinTrackSize.x =
            static_cast<LONG>((cat ? 920 : 1024) * m_dpiScale);
        info->ptMinTrackSize.y =
            static_cast<LONG>((cat ? 780 : 640) * m_dpiScale);
        return 0;
    }
    case WM_PAINT:
        onPaint();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_DROPFILES:
        handleDroppedFiles(reinterpret_cast<HDROP>(wp));
        return 0;
    case WM_COMMAND:
        // 托盘菜单 / 任务栏缩略图按钮共用命令 id
        switch (LOWORD(wp)) {
        case kMenuPlayPause:
            handleMediaCommand(0);
            return 0;
        case kMenuPrevious:
            handleMediaCommand(1);
            return 0;
        case kMenuNext:
            handleMediaCommand(2);
            return 0;
        case kMenuShow:
            restoreFromTray();
            return 0;
        case kMenuCloseToTray:
            m_controller.setCloseToTray(!m_controller.closeToTray());
            invalidate();
            return 0;
        case kMenuExit:
            m_exiting = true;
            ::DestroyWindow(hwnd);
            return 0;
        default:
            break;
        }
        if (LOWORD(wp) == kSearchEditId && HIWORD(wp) == EN_CHANGE &&
            reinterpret_cast<HWND>(lp) == m_searchEdit) {
            const int len = GetWindowTextLengthW(m_searchEdit);
            std::vector<wchar_t> buf(static_cast<size_t>(len) + 1, L'\0');
            ::GetWindowTextW(m_searchEdit, buf.data(), len + 1);
            m_controller.playlist()->setFilter(buf.data());
            m_selectedRows.clear();
            m_focusRow = -1;
            m_anchorRow = -1;
            m_listScrollY = 0.0;
            // 输入中只刷列表区，不全窗重绘，避免反复覆盖搜索 EDIT
            invalidateRect(m_layout.list);
            invalidateRect(m_layout.listTitle);
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT:
        if (reinterpret_cast<HWND>(lp) == m_searchEdit ||
            reinterpret_cast<HWND>(lp) == m_panelEdit) {
            HDC dc = reinterpret_cast<HDC>(wp);
            const theme::Color ink = m_theme.colors.ink;
            const theme::Color bg = m_theme.colors.panelAlt;
            SetTextColor(dc, RGB(ink.r, ink.g, ink.b));
            SetBkColor(dc, RGB(bg.r, bg.g, bg.b));
            return reinterpret_cast<LRESULT>(m_searchBrush);
        }
        break;
    case WM_MOUSEMOVE: {
        const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
        const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
        if (!m_mouseTracking) {
            TRACKMOUSEEVENT tme = {};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            ::TrackMouseEvent(&tme);
            m_mouseTracking = true;
        }
        if (m_overlay != Overlay::None) {
            m_overlayHits = buildOverlayHits();
            int hover = 0;
            for (const PanelHit &hit : m_overlayHits) {
                if (contains(hit.rect, x, y))
                    hover = hit.action;
            }
            if (hover != m_overlayHover) {
                m_overlayHover = hover;
                invalidateRect(overlayRect());
            }
            return 0;
        }
        if (m_panelDragAction != 0) {
            panelDragTo(x, y);
            return 0;
        }
        if (m_panel != Panel::None) {
            m_panelHits = buildPanelHits();
            const PanelHit *hit = panelHitAt(x, y);
            const int hoverAction = hit ? hit->action : 0;
            const int hoverArg = hit ? hit->arg : -1;
            if (hoverAction != m_panelHoverAction ||
                hoverArg != m_panelHoverArg) {
                m_panelHoverAction = hoverAction;
                m_panelHoverArg = hoverArg;
                invalidateRect(panelRect());
            }
            return 0;
        }
        if (m_draggingVolume) {
            setVolumeFromX(x);
            return 0;
        }
        if (m_draggingWaveform) {
            previewWaveformAt(x); // 拖动中只预览，不 seek
            return 0;
        }
        // 波形悬停预览线 + 时间
        {
            double hoverRatio = -1.0;
            if (contains(m_layout.waveform, x, y) &&
                m_controller.player()->duration() > 0.0) {
                const float pad = dip(m_theme.metrics.padding);
                const float left = m_layout.waveform.left + pad;
                const float width =
                    std::max(1.0f, rectWidth(m_layout.waveform) - pad * 2);
                hoverRatio = std::clamp(
                    static_cast<double>((x - left) / width), 0.0, 1.0);
            }
            if (std::abs(hoverRatio - m_waveHoverRatio) > 0.0015) { // 约 1px 量化
                m_waveHoverRatio = hoverRatio;
                invalidateRect(m_layout.waveform);
            }
        }
        if (m_draggingScrollbar) {
            const float rowH = dip(m_theme.metrics.rowHeight);
            const double contentH = displayRowCount() *
                                    static_cast<double>(rowH);
            const double viewportH = rectHeight(m_layout.list) - rowH;
            const float thumbH = std::max(
                dip(28.0), static_cast<float>(viewportH * viewportH /
                                              std::max(1.0, contentH)));
            const double trackRange = std::max(1.0, viewportH - thumbH);
            const double ratio = std::clamp(
                static_cast<double>((y - m_scrollbarGrabOffset -
                                     m_layout.list.top - rowH)
                                    / trackRange),
                0.0, 1.0);
            m_listScrollY = ratio * std::max(0.0, contentH - viewportH);
            invalidateRect(m_layout.list); // 拖滚动条只刷列表
            return 0;
        }
        const Button *button = buttonAt(x, y);
        const ButtonId hover = button && button->enabled ? button->id : ButtonId::None;
        if (hover != m_hoverButton) {
            // 只刷旧/新按钮矩形，不全窗重绘
            for (const Button &b : m_buttons) {
                if (b.id == m_hoverButton || b.id == hover)
                    invalidateRect(b.rect);
            }
            m_hoverButton = hover;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        m_mouseTracking = false;
        // 只刷原 hover 区域，不全窗重绘
        for (const Button &b : m_buttons) {
            if (b.id == m_hoverButton)
                invalidateRect(b.rect);
        }
        m_hoverButton = ButtonId::None;
        if (m_overlayHover != 0)
            invalidateRect(overlayRect());
        m_overlayHover = 0;
        if (m_panelHoverAction != 0)
            invalidateRect(panelRect());
        m_panelHoverAction = 0;
        m_panelHoverArg = -1;
        if (m_waveHoverRatio >= 0.0) {
            m_waveHoverRatio = -1.0;
            invalidateRect(m_layout.waveform);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        ::SetFocus(hwnd);
        if (m_overlay != Overlay::None) {
            overlayMouseDown(static_cast<float>(static_cast<short>(LOWORD(lp))),
                             static_cast<float>(static_cast<short>(HIWORD(lp))));
            return 0;
        }
        if (m_panel != Panel::None) {
            const float px = static_cast<float>(static_cast<short>(LOWORD(lp)));
            const float py = static_cast<float>(static_cast<short>(HIWORD(lp)));
            panelMouseDown(px, py);
            return 0;
        }
        const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
        const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
        m_layout = computeLayout();
        m_buttons = buildButtons(m_layout);
        if (const Button *button = buttonAt(x, y)) {
            if (button->enabled) {
                m_pressedButton = button->id;
                ::SetCapture(hwnd);
                invalidate();
            }
            return 0;
        }
        D2D1_RECT_F volumeHit = insetRect(m_layout.volumeTrack, 0.0f, -dip(12.0));
        if (contains(volumeHit, x, y)) {
            m_draggingVolume = true;
            ::SetCapture(hwnd);
            setVolumeFromX(x);
            return 0;
        }
        const float rowH = dip(m_theme.metrics.rowHeight);
        const double contentH = displayRowCount() *
                                static_cast<double>(rowH);
        const double listViewportH = rectHeight(m_layout.list) - rowH;
        if (contains(m_layout.list, x, y) &&
            y >= m_layout.list.top + rowH &&
            x >= m_layout.list.right - dip(10.0) &&
            contentH > listViewportH) {
            const float thumbH = std::max(
                dip(28.0),
                static_cast<float>(listViewportH * listViewportH / contentH));
            const float maxScroll = static_cast<float>(
                contentH - listViewportH);
            const float thumbTop = m_layout.list.top + rowH +
                (static_cast<float>(listViewportH) - thumbH) *
                    static_cast<float>(m_listScrollY / std::max(1.0f, maxScroll));
            m_scrollbarGrabOffset = y >= thumbTop && y <= thumbTop + thumbH
                ? y - thumbTop : thumbH * 0.5f;
            m_draggingScrollbar = true;
            ::SetCapture(hwnd);
            ::SendMessageW(hwnd, WM_MOUSEMOVE, wp, lp);
            return 0;
        }
        const int row = listRowAt(x, y);
        if (row >= 0) {
            if (m_controller.playlist()->isCategoryRow(row)) {
                selectRow(row, false, false, false);
                if (isPinnedRootRow(row)
                    && x >= m_layout.list.left + dip(30.0)) {
                    // 点吸顶根名称：展开并滚到该列表开头（+/- 框才收起）
                    const PlaylistModel::Row *rootRow =
                        m_controller.playlist()->rowAt(row);
                    if (rootRow && !rootRow->expanded)
                        m_controller.playlist()->toggleCategoryAtRow(row);
                    int next = -1;
                    for (int r = row + 1;
                         r < m_controller.playlist()->count(); ++r) {
                        if (!isPinnedRootRow(r)) {
                            next = r;
                            break;
                        }
                    }
                    const int display = displayIndexOfRow(next);
                    m_listScrollY = display >= 0
                        ? display * static_cast<double>(rowH)
                        : 1e9; // 空列表滚到底，clamp 收尾
                    clampListScroll();
                } else {
                    // 点分类行（+/-）展开/收起
                    m_controller.playlist()->toggleCategoryAtRow(row);
                    clampListScroll();
                }
            } else {
                selectRow(row, (wp & MK_CONTROL) != 0,
                          (wp & MK_SHIFT) != 0);
            }
            invalidate();
            return 0;
        }
        // 点击 CD 碟面：定位当前歌（居中滚动 + 选中）
        if (!catModeActive()) {
            const float pad = dip(m_theme.metrics.padding);
            const float discSize =
                std::clamp(rectHeight(m_layout.rightCover) - dip(68.0),
                           dip(64.0), dip(104.0));
            const float discCx =
                m_layout.rightCover.left + pad + discSize * 0.5f;
            const float discCy =
                m_layout.rightCover.top + dip(32.0) + discSize * 0.5f;
            const float dx = x - discCx;
            const float dy = y - discCy;
            if (dx * dx + dy * dy <= discSize * discSize * 0.25f) {
                auto *playlist = m_controller.playlist();
                if (playlist->currentIndex() >= 0) {
                    if (playlist->currentRow() < 0) {
                        // 当前曲被搜索过滤掉：先清过滤再定位
                        if (m_searchEdit)
                            ::SetWindowTextW(m_searchEdit, L"");
                        playlist->setFilter(L"");
                    }
                    const int currentRow = playlist->currentRow();
                    if (currentRow >= 0) {
                        selectRow(currentRow, false, false, false);
                        const int display = displayIndexOfRow(currentRow);
                        if (display >= 0) {
                            m_listScrollY =
                                display * static_cast<double>(rowH) -
                                (rectHeight(m_layout.list) - rowH * 2.0)
                                    * 0.5;
                            clampListScroll();
                        } // 当前曲在收起的根列表里：吸顶已可见
                    }
                }
                invalidate();
                return 0;
            }
        }
        // 点击歌词不 seek：误触会跳进度，定位只走波形/进度条
        if (contains(m_layout.waveform, x, y) &&
            m_controller.player()->duration() > 0.0) {
            m_draggingWaveform = true;
            ::SetCapture(hwnd);
            seekWaveformAt(x);
            return 0;
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (m_panelDragAction != 0) {
            m_panelDragAction = 0;
            ::ReleaseCapture();
            invalidate();
            return 0;
        }
        const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
        const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
        if (m_draggingWaveform) {
            m_draggingWaveform = false;
            ::ReleaseCapture();
            seekWaveformAt(x); // 松手落最终位置
            invalidate();
            return 0;
        }
        if (m_draggingVolume || m_draggingScrollbar) {
            m_draggingVolume = false;
            m_draggingScrollbar = false;
            ::ReleaseCapture();
            invalidate();
            return 0;
        }
        if (m_pressedButton != ButtonId::None) {
            const Button *button = buttonAt(x, y);
            const ButtonId pressed = m_pressedButton;
            m_pressedButton = ButtonId::None;
            ::ReleaseCapture();
            if (button && button->id == pressed && button->enabled)
                activateButton(pressed);
            invalidate();
            return 0;
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
        const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
        if (m_panel == Panel::OnlineSearch &&
            m_overlay == Overlay::None) {
            m_layout = computeLayout();
            m_panelHits = buildPanelHits();
            const PanelHit *hit = panelHitAt(x, y);
            if (hit && hit->action == kPanelOnlineRow) {
                m_onlineSelectedIndex = hit->arg;
                previewOnlineTrack(hit->arg); // 双击行试听
                invalidate();
            }
            return 0;
        }
        if (m_panel != Panel::None || m_overlay != Overlay::None)
            return 0;
        const int row = listRowAt(x, y);
        if (row >= 0
            && !m_controller.playlist()->isCategoryRow(row)) {
            selectRow(row, false, false);
            const int source =
                m_controller.playlist()->sourceIndexAtRow(row);
            if (source >= 0
                && m_controller.playlist()->trackAt(source).isOnline())
                playOnlineListTrack(source);
            else
                m_controller.playAtRow(row);
            invalidate();
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        if (m_panel != Panel::None)
            return 0;
        if (m_overlay == Overlay::Properties ||
            m_overlay == Overlay::ConfirmDelete ||
            m_overlay == Overlay::Prompt)
            return 0; // 模态浮层打开时右键不响应
        const float x = static_cast<float>(static_cast<short>(LOWORD(lp)));
        const float y = static_cast<float>(static_cast<short>(HIWORD(lp)));
        const int row = listRowAt(x, y);
        if (row < 0) {
            if (m_overlay != Overlay::None)
                closeOverlay();
            return 0;
        }
        if (m_controller.playlist()->isCategoryRow(row)) {
            // 列表行右键：本地导入文件夹，在线导入歌单/下载
            selectRow(row, false, false, false);
            openContextMenu(row, x, y);
            return 0;
        }
        if (m_selectedRows.count(row) == 0)
            selectRow(row, false, false); // 右键未选中行先单选它
        openContextMenu(row, x, y);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (m_panel == Panel::OnlineSearch) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            const D2D1_RECT_F listRect = onlineListRect(panelRect());
            const double contentH =
                m_onlineResults.size() * static_cast<double>(dip(44.0));
            const double maxScroll =
                std::max(0.0, contentH - rectHeight(listRect));
            m_onlineScrollY = std::clamp(
                m_onlineScrollY - delta / 120.0 * dip(44.0) * 3.0, 0.0,
                maxScroll);
            invalidateRect(panelRect());
            return 0;
        }
        if (m_panel != Panel::None || m_overlay != Overlay::None)
            return 0;
        POINT pt = {static_cast<short>(LOWORD(lp)),
                    static_cast<short>(HIWORD(lp))};
        ::ScreenToClient(hwnd, &pt);
        const int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (catModeActive()) {
            m_controller.player()->setVolume(
                m_controller.player()->volume() + (delta > 0 ? 0.05 : -0.05));
            invalidateRect(D2D1::RectF(m_layout.volumeTrack.left - dip(10.0), m_layout.volumeTrack.top - dip(28.0), m_layout.volumeTrack.right + dip(10.0), m_layout.volumeTrack.bottom + dip(28.0))); // 猫形音量区
            return 0;
        }
        if (contains(m_layout.list, static_cast<float>(pt.x),
                     static_cast<float>(pt.y))) {
            m_listScrollY -= delta / 120.0 * dip(m_theme.metrics.rowHeight) * 3.0;
            clampListScroll();
            invalidateRect(m_layout.list); // 滚轮只刷列表
            return 0;
        }
        if (contains(m_layout.bottomBar, static_cast<float>(pt.x),
                     static_cast<float>(pt.y))) {
            m_controller.player()->setVolume(
                m_controller.player()->volume() + (delta > 0 ? 0.05 : -0.05));
            invalidateRect(m_layout.bottomBar); // 滚轮调音量只刷底栏
            return 0;
        }
        return 0;
    }
    case WM_KEYDOWN: {
        if (m_overlay != Overlay::None) {
            if (wp == VK_ESCAPE)
                closeOverlay(); // Esc 关闭菜单/属性，确认框等于取消
            else if (wp == VK_RETURN &&
                     m_overlay == Overlay::ConfirmDelete)
                confirmDelete();
            else if (wp == VK_RETURN && m_overlay == Overlay::Prompt)
                confirmPrompt();
            return 0;
        }
        if (m_panel != Panel::None) {
            if (wp == VK_ESCAPE)
                closePanel();
            return 0;
        }
        if (::GetFocus() == m_searchEdit)
            break;
        if (catModeActive()) {
            // 猫形无列表：只保留播放/快进快退，列表键不误操作隐藏列表
            if (wp == VK_SPACE)
                m_controller.togglePlayPause();
            else if (wp == VK_LEFT)
                m_controller.player()->seek(std::max(
                    0.0, m_controller.player()->positionNow() - 5.0));
            else if (wp == VK_RIGHT)
                m_controller.player()->seek(std::min(
                    m_controller.player()->duration(),
                    m_controller.player()->positionNow() + 5.0));
            else
                return ::DefWindowProcW(hwnd, msg, wp, lp);
            invalidate();
            return 0;
        }
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const int count = m_controller.playlist()->count();
        switch (wp) {
        case VK_SPACE:
            m_controller.togglePlayPause();
            break;
        case VK_DELETE:
            deleteSelectedRows();
            break;
        case VK_RETURN:
            if (m_focusRow >= 0
                && m_controller.playlist()->isCategoryRow(m_focusRow)) {
                m_controller.playlist()->toggleCategoryAtRow(m_focusRow);
                clampListScroll();
            } else if (m_focusRow >= 0) {
                const int source =
                    m_controller.playlist()->sourceIndexAtRow(m_focusRow);
                if (source >= 0
                    && m_controller.playlist()->trackAt(source).isOnline())
                    playOnlineListTrack(source);
                else
                    m_controller.playAtRow(m_focusRow);
            }
            break;
        case VK_OEM_PLUS:
        case VK_OEM_MINUS:
        case VK_ADD:
        case VK_SUBTRACT:
            if (m_focusRow >= 0
                && m_controller.playlist()->isCategoryRow(m_focusRow)) {
                m_controller.playlist()->toggleCategoryAtRow(m_focusRow);
                clampListScroll();
            }
            break;
        case VK_LEFT:
            if (m_focusRow >= 0
                && m_controller.playlist()->isCategoryRow(m_focusRow)) {
                const PlaylistModel::Row *r =
                    m_controller.playlist()->rowAt(m_focusRow);
                if (r && r->expanded) {
                    m_controller.playlist()->toggleCategoryAtRow(m_focusRow);
                    clampListScroll();
                }
            } else {
                m_controller.player()->seek(
                    std::max(0.0, m_controller.player()->positionNow() - 5.0));
            }
            break;
        case VK_RIGHT:
            if (m_focusRow >= 0
                && m_controller.playlist()->isCategoryRow(m_focusRow)) {
                const PlaylistModel::Row *r =
                    m_controller.playlist()->rowAt(m_focusRow);
                if (r && !r->expanded) {
                    m_controller.playlist()->toggleCategoryAtRow(m_focusRow);
                    clampListScroll();
                }
            } else {
                m_controller.player()->seek(
                    std::min(m_controller.player()->duration(),
                             m_controller.player()->positionNow() + 5.0));
            }
            break;
        case VK_UP:
            if (count > 0)
                selectRow(m_focusRow < 0 ? 0 : m_focusRow - 1, ctrl, shift);
            break;
        case VK_DOWN:
            if (count > 0)
                selectRow(m_focusRow < 0 ? 0 : m_focusRow + 1, ctrl, shift);
            break;
        case VK_HOME:
            if (count > 0)
                selectRow(0, ctrl, shift);
            break;
        case VK_END:
            if (count > 0)
                selectRow(count - 1, ctrl, shift);
            break;
        case VK_PRIOR:
        case VK_NEXT: {
            if (count > 0) {
                const int page = std::max(
                    1, static_cast<int>(rectHeight(m_layout.list) /
                                        dip(m_theme.metrics.rowHeight))
                           - 1); // 扣吸顶一行
                selectRow((m_focusRow < 0 ? 0 : m_focusRow) +
                              (wp == VK_NEXT ? page : -page),
                          ctrl, shift);
            }
            break;
        }
        case 'A':
            if (ctrl && count > 0) {
                m_selectedRows.clear();
                for (int i = 0; i < count; ++i) {
                    if (!m_controller.playlist()->isCategoryRow(i))
                        m_selectedRows.insert(i);
                }
                if (m_focusRow < 0)
                    m_focusRow = 0;
                m_anchorRow = m_focusRow;
            }
            break;
        case 'F':
            if (ctrl && m_searchEdit) {
                ::SetFocus(m_searchEdit);
                ::SendMessageW(m_searchEdit, EM_SETSEL, 0, -1);
            }
            break;
        default:
            return ::DefWindowProcW(hwnd, msg, wp, lp);
        }
        invalidate();
        return 0;
    }
    case WM_DESTROY:
        ::KillTimer(hwnd, kTickTimerId);
        unregisterMediaKeys();
        removeTray();
        ::DragAcceptFiles(hwnd, FALSE);
        m_controller.saveState();
        ::PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}
