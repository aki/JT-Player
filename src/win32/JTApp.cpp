// windows.h 必须最先（JTApp.h 内亦然），且目标版本宏由 CMake 定义
// WINVER/_WIN32_WINNT/NTDDI_VERSION=Win10，避免 SDK 头文件按低版本
// 裁掉 D2D1CreateFactory/DWriteCreateFactory 声明。
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include "win32/JTApp.h"

#include <string>

namespace {
constexpr wchar_t kWindowClass[] = L"JTPlayerWin32Main";
constexpr UINT_PTR kTickTimerId = 1;
constexpr UINT kTickIntervalMs = 100; // AppController::tick 建议 <=250ms

D2D1_COLOR_F toD2D(const theme::Color &c)
{
    return D2D1::ColorF(c.rf(), c.gf(), c.bf(), c.af());
}
} // namespace

JTApp::~JTApp() = default;

int JTApp::run(HINSTANCE instance, int showCmd)
{
    m_instance = instance;

    // 皮肤：exe 同目录 skins/default.json，读不到用内置默认。
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::wstring dir(exePath);
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            theme::loadFromFile(m_theme, dir.substr(0, slash) + L"\\skins\\default.json");
    }

    // 显式全局四参版 + GetAddressOf：不用 d2d1.h 的模板重载
    // （&ComPtr 推导不出 Factory 类型），也不依赖无限定查找。
    if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                   __uuidof(ID2D1Factory), nullptr,
                                   reinterpret_cast<void **>(m_d2dFactory.GetAddressOf()))))
        return 1;
    if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                   __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(m_dwriteFactory.GetAddressOf()))))
        return 1;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &JTApp::wndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc))
        return 1;

    m_hwnd = CreateWindowExW(0, kWindowClass, L"JT Player",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             1280, 800, nullptr, nullptr, instance, this);
    if (!m_hwnd)
        return 1;

    m_controller.restoreState();
    ShowWindow(m_hwnd, showCmd);
    UpdateWindow(m_hwnd);
    SetTimer(m_hwnd, kTickTimerId, kTickIntervalMs, nullptr);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK JTApp::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    JTApp *self = nullptr;
    if (msg == WM_NCCREATE) {
        auto *cs = reinterpret_cast<CREATESTRUCTW *>(lp);
        self = static_cast<JTApp *>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<JTApp *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self)
        return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT JTApp::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (wp == kTickTimerId)
            m_controller.tick();
        return 0;
    case WM_SIZE:
        onResize(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_PAINT:
        onPaint();
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTickTimerId);
        m_controller.saveState();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool JTApp::createDeviceResources()
{
    if (m_renderTarget)
        return true;
    RECT rc = {};
    GetClientRect(m_hwnd, &rc);
    const D2D1_SIZE_U size = D2D1::SizeU(
        static_cast<UINT32>(rc.right - rc.left),
        static_cast<UINT32>(rc.bottom - rc.top));
    if (FAILED(m_d2dFactory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(m_hwnd, size),
            &m_renderTarget)))
        return false;
    if (FAILED(m_renderTarget->CreateSolidColorBrush(toD2D(m_theme.colors.ink), &m_brush)))
        return false;
    if (!m_textFormat) {
        if (FAILED(m_dwriteFactory->CreateTextFormat(
                m_theme.fonts.family.c_str(), nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(m_theme.fonts.titleSize), L"zh-cn",
                &m_textFormat)))
            return false;
    }
    return true;
}

void JTApp::discardDeviceResources()
{
    m_brush.Reset();
    m_renderTarget.Reset();
}

void JTApp::onResize(UINT width, UINT height)
{
    if (m_renderTarget)
        m_renderTarget->Resize(D2D1::SizeU(width, height));
}

void JTApp::onPaint()
{
    PAINTSTRUCT ps = {};
    BeginPaint(m_hwnd, &ps);
    if (createDeviceResources()) {
        m_renderTarget->BeginDraw();
        m_renderTarget->Clear(toD2D(m_theme.colors.bg));
        const std::wstring title = m_controller.currentTitle().empty()
            ? L"JT Player"
            : m_controller.currentTitle();
        const D2D1_SIZE_F size = m_renderTarget->GetSize();
        m_brush->SetColor(toD2D(m_theme.colors.ink));
        m_renderTarget->DrawTextW(
            title.c_str(), static_cast<UINT32>(title.size()), m_textFormat.Get(),
            D2D1::RectF(16.0f, 12.0f, size.width - 16.0f, 48.0f), m_brush.Get());
        if (m_renderTarget->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET))
            discardDeviceResources();
    }
    EndPaint(m_hwnd, &ps);
}
