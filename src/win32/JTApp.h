#pragma once
// W1 窗口骨架：Win32 主窗口 + Direct2D/DirectWrite 绘制。
// 布局/仪表/列表/歌词在 W2-W4 逐步接入；本阶段只验证窗口、
// 消息循环、AppController tick 与 Theme 皮肤加载链路。
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "app/AppController.h"
#include "ui/Theme.h"

class JTApp
{
public:
    JTApp() = default;
    ~JTApp();
    JTApp(const JTApp &) = delete;
    JTApp &operator=(const JTApp &) = delete;

    // 注册窗口类、创建主窗口并跑消息循环，返回退出码。
    int run(HINSTANCE instance, int showCmd);

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool createDeviceResources();
    void discardDeviceResources();
    void onPaint();
    void onResize(UINT width, UINT height);

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
    AppController m_controller;
    theme::Theme m_theme = theme::defaultTheme();

    Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> m_renderTarget;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brush;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_textFormat;
};
