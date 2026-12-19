#pragma once
// 9 段参数 EQ 纯逻辑（无 BASS/Qt 依赖，供引擎与测试共用）。
// 频点 62Hz–16kHz（旧 JS 版 10 段 31/62/125/250/500/1k/2k/4k/8k/16k
// 去掉 31Hz 取 9 段），增益 ±12dB。9 档预设直接沿用旧版对应频点值。
// 旧 5 段持久化增益（60/250/1k/4k/14k）经 migrateGains 按对数频率插值迁移。
#include <array>
#include <algorithm>
#include <cmath>

namespace eq {

constexpr int kBandCount = 9;
constexpr double kMinGainDb = -12.0;
constexpr double kMaxGainDb = 12.0;

inline const std::array<double, kBandCount> &bandFreqs()
{
    static const std::array<double, kBandCount> freqs = {
        62.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0};
    return freqs;
}
inline const std::array<const char *, kBandCount> &bandLabels()
{
    static const std::array<const char *, kBandCount> labels = {
        "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"};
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
    // 旧 JS 版 10 段值（31/62/125/250/500/1k/2k/4k/8k/16k）去掉 31Hz：
    // VOCAL [-3,-1,1,3,4,3,2,1,0,-1]；CLASSIC [-2,-1,0,1,1,2,3,3,2,1]；
    // JAZZ [2,1,0,1,2,1,1,2,3,3]；ROCK [4,3,1,-1,-1,1,2,3,4,4]；
    // HEADPHONE [2,1,0,0,1,2,3,3,4,5]；BASS [6,5,3,1,0,0,0,0,1,1]；
    // TREBLE [-1,-1,0,0,0,1,2,4,5,6]；
    // CUSTOM 全 0（用户改滑杆后落到此档，增益单独持久化）。
    static const std::array<Preset, 9> table = {{
        {"FLAT", "平直", {0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {"VOCAL", "人声", {-1, 1, 3, 4, 3, 2, 1, 0, -1}},
        {"CLASSIC", "古典", {-1, 0, 1, 1, 2, 3, 3, 2, 1}},
        {"JAZZ", "爵士", {1, 0, 1, 2, 1, 1, 2, 3, 3}},
        {"ROCK", "摇滚", {3, 1, -1, -1, 1, 2, 3, 4, 4}},
        {"HEADPHONE", "耳机", {1, 0, 0, 1, 2, 3, 3, 4, 5}},
        {"BASS", "低音", {5, 3, 1, 0, 0, 0, 0, 1, 1}},
        {"TREBLE", "高音", {-1, 0, 0, 0, 1, 2, 4, 5, 6}},
        {"CUSTOM", "自定义", {0, 0, 0, 0, 0, 0, 0, 0, 0}},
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

// 持久化增益迁移到 9 段：
// - 9 个值：原样（钳制）；
// - 旧 5 段（60/250/1k/4k/14k）：按对数频率线性插值，端点外取端点值；
// - 其他长度：前 min(count,9) 个原样，其余 0。
inline std::array<double, kBandCount> migrateGains(const double *values, int count)
{
    std::array<double, kBandCount> out = {};
    if (!values || count <= 0)
        return out;
    if (count == 5) {
        static const std::array<double, 5> oldFreqs = {
            60.0, 250.0, 1000.0, 4000.0, 14000.0};
        const auto &freqs = bandFreqs();
        for (int i = 0; i < kBandCount; ++i) {
            const double lf = std::log(freqs[i]);
            if (lf <= std::log(oldFreqs.front())) {
                out[i] = clampGain(values[0]);
                continue;
            }
            if (lf >= std::log(oldFreqs.back())) {
                out[i] = clampGain(values[4]);
                continue;
            }
            for (int j = 0; j < 4; ++j) {
                const double lo = std::log(oldFreqs[j]);
                const double hi = std::log(oldFreqs[j + 1]);
                if (lf >= lo && lf <= hi) {
                    const double t = (lf - lo) / (hi - lo);
                    out[i] = clampGain(values[j] + (values[j + 1] - values[j]) * t);
                    break;
                }
            }
        }
        return out;
    }
    for (int i = 0; i < kBandCount && i < count; ++i)
        out[i] = clampGain(values[i]);
    return out;
}

} // namespace eq
