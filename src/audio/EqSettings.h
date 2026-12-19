#pragma once
// 5 段参数 EQ 纯逻辑（无 BASS/Qt 依赖，供引擎与测试共用）。
// 频点 60Hz–14kHz，增益 ±12dB。9 档预设由旧 JS 版 10 段预设
// （31/62/125/250/500/1k/2k/4k/8k/16k）映射：60≈62、250、1k、4k、
// 14k≈(8k+16k)/2，VOCAL 即旧版人声预设。
#include <array>
#include <algorithm>
#include <cmath>

namespace eq {

constexpr int kBandCount = 5;
constexpr double kMinGainDb = -12.0;
constexpr double kMaxGainDb = 12.0;

inline const std::array<double, kBandCount> &bandFreqs()
{
    static const std::array<double, kBandCount> freqs = {
        60.0, 250.0, 1000.0, 4000.0, 14000.0};
    return freqs;
}
inline const std::array<const char *, kBandCount> &bandLabels()
{
    static const std::array<const char *, kBandCount> labels = {
        "60", "250", "1k", "4k", "14k"};
    return labels;
}

inline double clampGain(double db)
{
    if (std::isnan(db))
        return 0.0;
    return std::clamp(db, kMinGainDb, kMaxGainDb);
}

struct Preset {
    const char *name;   // 英文名（持久化用）
    const char *label;  // 界面显示
    std::array<double, kBandCount> gains;
};

inline const std::array<Preset, 9> &presets()
{
    // 旧版 10 段值：FLAT 全 0；VOCAL [-3,-1,1,3,4,3,2,1,0,-1]；
    // CLASSIC [-2,-1,0,1,1,2,3,3,2,1]；JAZZ [2,1,0,1,2,1,1,2,3,3]；
    // ROCK [4,3,1,-1,-1,1,2,3,4,4]；HEADPHONE [2,1,0,0,1,2,3,3,4,5]；
    // BASS [6,5,3,1,0,0,0,0,1,1]；TREBLE [-1,-1,0,0,0,1,2,4,5,6]；
    // CUSTOM 全 0（用户改滑杆后落到此档，增益单独持久化）。
    static const std::array<Preset, 9> table = {{
        {"FLAT", "平直", {0, 0, 0, 0, 0}},
        {"VOCAL", "人声", {-1, 3, 3, 1, -0.5}},
        {"CLASSIC", "古典", {-1, 1, 2, 3, 1.5}},
        {"JAZZ", "爵士", {1, 1, 1, 2, 3}},
        {"ROCK", "摇滚", {3, -1, 1, 3, 4}},
        {"HEADPHONE", "耳机", {1, 0, 2, 3, 4.5}},
        {"BASS", "低音", {5, 1, 0, 0, 1}},
        {"TREBLE", "高音", {-1, 0, 1, 4, 5.5}},
        {"CUSTOM", "自定义", {0, 0, 0, 0, 0}},
    }};
    return table;
}

inline int presetIndexByName(const char *name)
{
    if (!name)
        return 0;
    const auto &table = presets();
    for (int i = 0; i < int(table.size()); ++i) {
        // 简单 ASCII 比较，避免引入 <cstring> 依赖差异
        const char *a = table[i].name;
        const char *b = name;
        bool same = true;
        while (*a && *b) {
            if (*a++ != *b++) { same = false; break; }
        }
        if (same && *a == *b)
            return i;
    }
    return 0;
}
inline int customPresetIndex() { return 8; }
inline int vocalPresetIndex() { return 1; }

} // namespace eq
