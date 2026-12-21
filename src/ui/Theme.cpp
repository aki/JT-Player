#include "ui/Theme.h"

#include <cwctype>

#include "platform/Json.h"
#include "platform/Text.h"

namespace theme {
namespace {

int hexVal(wchar_t c)
{
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

void applyColor(const json::Value *obj, const wchar_t *key, Color &out)
{
    if (!obj)
        return;
    const json::Value *v = obj->find(key);
    if (v)
        parseColor(v->asString(), out); // 坏值保持原样
}

void applyNumber(const json::Value *obj, const wchar_t *key, double &out,
                 double lo, double hi)
{
    if (!obj)
        return;
    const json::Value *v = obj->find(key);
    if (!v)
        return;
    const double n = v->asNumber(out);
    if (n >= lo && n <= hi)
        out = n;
}

void applyString(const json::Value *obj, const wchar_t *key, std::wstring &out)
{
    if (!obj)
        return;
    const json::Value *v = obj->find(key);
    if (v && !v->asString().empty())
        out = v->asString();
}

json::Value colorValue(const Color &c)
{
    return json::Value::string(colorToHex(c));
}

} // namespace

bool parseColor(const std::wstring &text, Color &out)
{
    std::wstring s = text::trim(text);
    if (!s.empty() && s[0] == L'#')
        s.erase(s.begin());
    if (s.size() != 6 && s.size() != 8)
        return false;
    int v[4] = {255, 0, 0, 0};
    const int parts = int(s.size()) / 2;
    for (int i = 0; i < parts; ++i) {
        const int hi = hexVal(s[i * 2]);
        const int lo = hexVal(s[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        v[parts == 3 ? i + 1 : i] = hi * 16 + lo;
    }
    out = Color{uint8_t(v[1]), uint8_t(v[2]), uint8_t(v[3]), uint8_t(v[0])};
    return true;
}

std::wstring colorToHex(const Color &c)
{
    static const wchar_t *digits = L"0123456789ABCDEF";
    std::wstring s = L"#";
    auto push = [&](uint8_t v) {
        s += digits[v >> 4];
        s += digits[v & 0xF];
    };
    if (c.a != 255)
        push(c.a);
    push(c.r);
    push(c.g);
    push(c.b);
    return s;
}

Theme defaultTheme()
{
    return Theme{};
}

bool applyJson(Theme &theme, const std::string &jsonUtf8)
{
    const auto root = json::parse(jsonUtf8);
    if (!root)
        return false;
    applyString(&*root, L"name", theme.name);

    const json::Value *colors = root->find(L"colors");
    Colors &c = theme.colors;
    applyColor(colors, L"bg", c.bg);
    applyColor(colors, L"panel", c.panel);
    applyColor(colors, L"panelAlt", c.panelAlt);
    applyColor(colors, L"line", c.line);
    applyColor(colors, L"ink", c.ink);
    applyColor(colors, L"muted", c.muted);
    applyColor(colors, L"accent", c.accent);
    applyColor(colors, L"signal", c.signal);
    applyColor(colors, L"gold", c.gold);
    applyColor(colors, L"ok", c.ok);
    applyColor(colors, L"meterLow", c.meterLow);
    applyColor(colors, L"meterMid", c.meterMid);
    applyColor(colors, L"meterHigh", c.meterHigh);
    applyColor(colors, L"waveformUnplayed", c.waveformUnplayed);
    applyColor(colors, L"lyricsNormal", c.lyricsNormal);
    applyColor(colors, L"buttonHover", c.buttonHover);
    applyColor(colors, L"buttonPressed", c.buttonPressed);
    applyColor(colors, L"disabled", c.disabled);
    applyColor(colors, L"catInnerEar", c.catInnerEar);

    const json::Value *fonts = root->find(L"fonts");
    applyString(fonts, L"family", theme.fonts.family);
    applyString(fonts, L"monoFamily", theme.fonts.monoFamily);
    applyNumber(fonts, L"baseSize", theme.fonts.baseSize, 8, 32);
    applyNumber(fonts, L"titleSize", theme.fonts.titleSize, 8, 48);
    applyNumber(fonts, L"lyricsSize", theme.fonts.lyricsSize, 12, 64);
    applyNumber(fonts, L"telemetrySize", theme.fonts.telemetrySize, 8, 32);

    const json::Value *metrics = root->find(L"metrics");
    Metrics &m = theme.metrics;
    applyNumber(metrics, L"spacing", m.spacing, 0, 64);
    applyNumber(metrics, L"padding", m.padding, 0, 64);
    applyNumber(metrics, L"cornerRadius", m.cornerRadius, 0, 32);
    applyNumber(metrics, L"borderWidth", m.borderWidth, 0, 8);
    applyNumber(metrics, L"rowHeight", m.rowHeight, 20, 96);
    applyNumber(metrics, L"leftSidebarWidth", m.leftSidebarWidth, 200, 560);
    applyNumber(metrics, L"rightSidebarWidth", m.rightSidebarWidth, 200, 560);
    applyNumber(metrics, L"topBarHeight", m.topBarHeight, 20, 96);
    applyNumber(metrics, L"bottomBarHeight", m.bottomBarHeight, 40, 160);

    const json::Value *images = root->find(L"images");
    if (images) {
        // 贴图允许显式写空字符串清除
        if (const json::Value *v = images->find(L"background"))
            theme.images.background = v->asString();
        if (const json::Value *v = images->find(L"panelTexture"))
            theme.images.panelTexture = v->asString();
        if (const json::Value *v = images->find(L"discTexture"))
            theme.images.discTexture = v->asString();
    }
    return true;
}

bool loadFromFile(Theme &theme, const std::wstring &path)
{
    std::vector<uint8_t> bytes;
    if (!text::readFileBytes(path, bytes))
        return false;
    Theme next = theme;
    const std::string utf8(bytes.begin(), bytes.end());
    if (!applyJson(next, utf8))
        return false;
    next.skinDir = text::dirName(path);
    theme = next;
    return true;
}

std::string toJson(const Theme &theme)
{
    const Colors &c = theme.colors;
    json::Value colors = json::Value::object({
        {L"bg", colorValue(c.bg)},
        {L"panel", colorValue(c.panel)},
        {L"panelAlt", colorValue(c.panelAlt)},
        {L"line", colorValue(c.line)},
        {L"ink", colorValue(c.ink)},
        {L"muted", colorValue(c.muted)},
        {L"accent", colorValue(c.accent)},
        {L"signal", colorValue(c.signal)},
        {L"gold", colorValue(c.gold)},
        {L"ok", colorValue(c.ok)},
        {L"meterLow", colorValue(c.meterLow)},
        {L"meterMid", colorValue(c.meterMid)},
        {L"meterHigh", colorValue(c.meterHigh)},
        {L"waveformUnplayed", colorValue(c.waveformUnplayed)},
        {L"lyricsNormal", colorValue(c.lyricsNormal)},
        {L"buttonHover", colorValue(c.buttonHover)},
        {L"buttonPressed", colorValue(c.buttonPressed)},
        {L"disabled", colorValue(c.disabled)},
        {L"catInnerEar", colorValue(c.catInnerEar)},
    });
    json::Value fonts = json::Value::object({
        {L"family", json::Value::string(theme.fonts.family)},
        {L"monoFamily", json::Value::string(theme.fonts.monoFamily)},
        {L"baseSize", json::Value::number(theme.fonts.baseSize)},
        {L"titleSize", json::Value::number(theme.fonts.titleSize)},
        {L"lyricsSize", json::Value::number(theme.fonts.lyricsSize)},
        {L"telemetrySize", json::Value::number(theme.fonts.telemetrySize)},
    });
    const Metrics &m = theme.metrics;
    json::Value metrics = json::Value::object({
        {L"spacing", json::Value::number(m.spacing)},
        {L"padding", json::Value::number(m.padding)},
        {L"cornerRadius", json::Value::number(m.cornerRadius)},
        {L"borderWidth", json::Value::number(m.borderWidth)},
        {L"rowHeight", json::Value::number(m.rowHeight)},
        {L"leftSidebarWidth", json::Value::number(m.leftSidebarWidth)},
        {L"rightSidebarWidth", json::Value::number(m.rightSidebarWidth)},
        {L"topBarHeight", json::Value::number(m.topBarHeight)},
        {L"bottomBarHeight", json::Value::number(m.bottomBarHeight)},
    });
    json::Value images = json::Value::object({
        {L"background", json::Value::string(theme.images.background)},
        {L"panelTexture", json::Value::string(theme.images.panelTexture)},
        {L"discTexture", json::Value::string(theme.images.discTexture)},
    });
    json::Value root = json::Value::object({
        {L"name", json::Value::string(theme.name)},
        {L"colors", colors},
        {L"fonts", fonts},
        {L"metrics", metrics},
        {L"images", images},
    });
    return json::stringify(root);
}

} // namespace theme
