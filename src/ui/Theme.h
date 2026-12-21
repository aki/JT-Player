#pragma once
// 换肤架构（W0 落地定义，W1 起绘制层消费）：
// 所有颜色/字体/间距/圆角/贴图路径都走 Theme token，绘制代码禁止硬编码颜色。
// 皮肤 = 一个 JSON 文件（见 skins/default.json）+ 可选贴图文件（同目录相对路径）。
// 加载策略：先取 defaultTheme() 内置默认，再用皮肤 JSON 逐字段覆盖，
// 缺字段/坏值自动回退默认，皮肤文件损坏不影响启动。
// 运行时换肤：重新 loadFromFile 后通知界面重建缓存位图并全窗重绘（W1 接入）。
#include <cstdint>
#include <string>

namespace theme {

// RGBA 颜色（0-255），JSON 里写 "#RRGGBB" 或 "#AARRGGBB"
struct Color {
    uint8_t r = 0, g = 0, b = 0, a = 255;
    // Direct2D 用浮点分量
    float rf() const { return r / 255.0f; }
    float gf() const { return g / 255.0f; }
    float bf() const { return b / 255.0f; }
    float af() const { return a / 255.0f; }
    bool operator==(const Color &o) const
    {
        return r == o.r && g == o.g && b == o.b && a == o.a;
    }
};

// "#RRGGBB" / "#AARRGGBB" 解析，失败返回 false 且不改 out
bool parseColor(const std::wstring &text, Color &out);
std::wstring colorToHex(const Color &c); // "#RRGGBB"（a!=255 时 "#AARRGGBB"）

struct Colors {
    Color bg{0x09, 0x0A, 0x0C, 255};        // 窗口底
    Color panel{0x12, 0x14, 0x1A, 255};     // 面板
    Color panelAlt{0x1A, 0x1D, 0x24, 255};  // 面板凹槽/按钮底
    Color line{0x2A, 0x2E, 0x38, 255};      // 边框/分隔线
    Color ink{0xEC, 0xEA, 0xE6, 255};       // 主文字
    Color muted{0x8B, 0x90, 0x9A, 255};     // 次文字
    Color accent{0xD4, 0x2B, 0x3A, 255};    // 红：正在播放/当前行/过载
    Color signal{0x3D, 0xDB, 0xD9, 255};    // 青：仪表读数/当前歌词/已播波形
    Color gold{0xD4, 0xA8, 0x4B, 255};      // 金：HiFi 徽章/峰值帽
    Color ok{0x3E, 0xCF, 0x8E, 255};        // 绿：无损标记
    Color meterLow{0x3D, 0xDB, 0xD9, 255};  // VU 低段（默认同 signal）
    Color meterMid{0xD4, 0xA8, 0x4B, 255};  // VU 中段（默认同 gold）
    Color meterHigh{0xD4, 0x2B, 0x3A, 255}; // VU 高段（默认同 accent）
    Color waveformUnplayed{0x3A, 0x3F, 0x4A, 255};
    Color lyricsNormal{0xC9, 0xC6, 0xBE, 255};
    Color buttonHover{0x3D, 0xDB, 0xD9, 255};
    Color buttonPressed{0x12, 0x14, 0x1A, 255};
    Color disabled{0x55, 0x5A, 0x64, 255};
    Color catInnerEar{0xE8, 0x8C, 0xA0, 255}; // 猫形模式内耳/鼻子粉
};

struct Fonts {
    std::wstring family = L"Microsoft YaHei UI";
    std::wstring monoFamily = L"Consolas"; // 遥测/时间等宽
    double baseSize = 13.0;      // px（96dpi 基准，绘制时乘 DPI 缩放）
    double titleSize = 16.0;
    double lyricsSize = 27.0;    // 当前行；用户设置可覆盖
    double telemetrySize = 12.0;
};

struct Metrics {
    double spacing = 8.0;        // 面板间距
    double padding = 12.0;       // 面板内边距
    double cornerRadius = 3.0;   // 按钮/面板圆角
    double borderWidth = 1.0;
    double rowHeight = 42.0;     // 播放列表行高
    double leftSidebarWidth = 320.0;
    double rightSidebarWidth = 320.0;
    double topBarHeight = 34.0;
    double bottomBarHeight = 84.0;
};

// 可替换贴图：路径相对皮肤 JSON 所在目录，空 = 纯色绘制（默认）
struct Images {
    std::wstring background;    // 中央大屏背景（无封面时）
    std::wstring panelTexture;  // 面板贴图（九宫格拉伸，W3 接入）
    std::wstring discTexture;   // CD 碟面贴图
};

struct Theme {
    std::wstring name = L"default";
    Colors colors;
    Fonts fonts;
    Metrics metrics;
    Images images;
    std::wstring skinDir; // 皮肤文件目录（贴图相对路径基准），内置默认为空
};

// 内置默认皮肤（数值与 Qt 版 DESIGN 色板一致）
Theme defaultTheme();

// 从 JSON 文本（UTF-8）覆盖到 base 上，返回是否至少解析成功
bool applyJson(Theme &theme, const std::string &jsonUtf8);
// 从文件加载：读不到/解析失败返回 false 且 theme 保持原样
bool loadFromFile(Theme &theme, const std::wstring &path);
// 导出为 JSON 文本（UTF-8），供皮肤作者以默认皮肤为模板修改
std::string toJson(const Theme &theme);

} // namespace theme
