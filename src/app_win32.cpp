// JT Player Win32+D2D 入口（W2 列表+歌词界面）。
#include <windows.h>

#include "win32/JTApp.h"

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd)
{
    // Per-Monitor V2：跨屏/缩放变化时收到 WM_DPICHANGED，布局按 DPI 重算。
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    JTApp app;
    return app.run(instance, showCmd);
}
