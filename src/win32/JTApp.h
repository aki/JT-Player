#pragma once
// W2 界面：Win32 主窗口 + Direct2D/DirectWrite 自绘三栏布局。
// 左栏封面卡 + 虚拟滚动播放列表，中央歌词大屏（WIC 封面压暗背景），
// 右栏属性区与仪表占位，底栏播放键居中。仪表/EQ/设置面板在 W3/W4 接入。
// 绘制颜色、字体与主要尺寸全部读取 Theme token，不硬编码颜色。
#include <windows.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <shellapi.h>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "app/AppController.h"
#include "ui/Theme.h"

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
        Vocal,
        Eq,
        Previous,
        PlayPause,
        Next,
        Repeat,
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
        D2D1_RECT_F coverCard{};
        D2D1_RECT_F listHeader{};
        D2D1_RECT_F list{};
        D2D1_RECT_F search{};
        D2D1_RECT_F listButtons{};
        D2D1_RECT_F lyricsStage{};
        D2D1_RECT_F meterPlaceholder{};
        D2D1_RECT_F waveformPlaceholder{};
        D2D1_RECT_F rightCover{};
        D2D1_RECT_F metadata{};
        D2D1_RECT_F rightMeters{};
        D2D1_RECT_F volumeTrack{};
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
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleSearchMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool createDeviceResources();
    void discardDeviceResources();
    bool ensureTextFormats(bool force = false);
    void onPaint();
    void onResize(UINT width, UINT height);
    void onDpiChanged(UINT dpi, const RECT *suggested);
    void layoutSearchEdit();
    Layout computeLayout() const;
    std::vector<Button> buildButtons(const Layout &layout);

    float scale() const { return m_dpiScale; }
    float dip(double value) const { return static_cast<float>(value * m_dpiScale); }

    void drawTopBar(const Layout &layout);
    void drawLeftPanel(const Layout &layout);
    void drawCenterPanel(const Layout &layout);
    void drawRightPanel(const Layout &layout);
    void drawBottomBar(const Layout &layout, const std::vector<Button> &buttons);
    void drawButton(const Button &button);
    void drawPlaceholder(const D2D1_RECT_F &rect, const std::wstring &title,
                         const std::wstring &detail);
    void drawCover(const D2D1_RECT_F &rect, bool darkened);
    void ensureCoverBitmap();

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

    const Button *buttonAt(float x, float y) const;
    int listRowAt(float x, float y);
    void activateButton(ButtonId id);
    void selectRow(int row, bool ctrl, bool shift, bool ensureVisible = true);
    void ensureRowVisible(int row);
    void clampListScroll();
    void deleteSelectedRows();
    void addFilesDialog();
    void addFolderDialog();
    void handleDroppedFiles(HDROP drop);
    void setVolumeFromX(float x);
    void showNotice(const std::wstring &text);
    void invalidate() const;

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
    HWND m_searchEdit = nullptr;
    WNDPROC m_searchEditOldProc = nullptr;
    HFONT m_searchFont = nullptr;
    HBRUSH m_searchBrush = nullptr;
    float m_dpiScale = 1.0f;

    AppController m_controller;
    theme::Theme m_theme = theme::defaultTheme();
    Layout m_layout{};
    std::vector<Button> m_buttons;

    Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    Microsoft::WRL::ComPtr<IWICImagingFactory> m_wicFactory;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> m_renderTarget;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brush;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_coverBitmap;
    std::wstring m_coverKey;
    TextFormats m_formats;
    bool m_formatsDirty = true;

    ButtonId m_hoverButton = ButtonId::None;
    ButtonId m_pressedButton = ButtonId::None;
    bool m_mouseTracking = false;
    bool m_draggingVolume = false;
    bool m_draggingScrollbar = false;
    float m_scrollbarGrabOffset = 0.0f;

    std::set<int> m_selectedRows;
    int m_anchorRow = -1;
    int m_focusRow = -1;
    double m_listScrollY = 0.0; // 物理像素
    double m_lyricsDisplayIndex = -1.0;
    std::wstring m_notice;
    ULONGLONG m_noticeUntil = 0;
};
