// JT Player Win32+D2D 入口（W1 窗口骨架）。
#include <windows.h>

#include "win32/JTApp.h"

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd)
{
    JTApp app;
    return app.run(instance, showCmd);
}
