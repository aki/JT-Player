#pragma once

// 可视化纯函数：dB 映射、频谱分频、波形峰值下采样、峰值保持/回落、指针阻尼。
// 不依赖 Qt Quick / BASS，供自绘组件与单元测试共用。
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace visual {

// 线性幅度（0..1，1 = 0dBFS）转 dB，下限钳到 floorDb
inline double levelToDb(double level, double floorDb = -60.0)
{
    if (level <= 0.0)
        return floorDb;
    return (std::max)(floorDb, 20.0 * std::log10(level));
}

// dB 映射到 0..1 显示比例，量程 [floorDb, ceilDb]
inline double dbToNormalized(double db, double floorDb = -40.0, double ceilDb = 0.0)
{
    if (ceilDb <= floorDb)
        return 0.0;
    return std::clamp((db - floorDb) / (ceilDb - floorDb), 0.0, 1.0);
}

inline double levelToNormalized(double level, double floorDb = -40.0, double ceilDb = 0.0)
{
    return dbToNormalized(levelToDb(level, floorDb), floorDb, ceilDb);
}

// Accuphase 式功率表刻度：-60..+3 dB 非线性分布（右端密、左端疏）。
// 位置按原图实测：表窗内数字横向占比 - 11.5% / 60 21.1% / 40 30.0% /
// 30 41.7% / 20 52.3% / 10 62.2% / 5 68.5% / 0 76.6% / 3 83.8% / + 87.4%，
// 下表为以 -60(21.1%) 为 0、+3(83.8%) 为 1 归一后的刻度点位置。
// 分段线性插值，刻度点位置与绘制端共用，保证针位与刻度严格对齐。
inline double powerMeterDbToNormalized(double db)
{
    static const double kDb[] = {-60, -40, -30, -20, -10, -5, 0, 3};
    static const double kPos[] = {0.000, 0.142, 0.329, 0.498,
                                  0.656, 0.756, 0.885, 1.000};
    if (db <= kDb[0])
        return 0.0;
    for (int i = 1; i < 8; ++i) {
        if (db <= kDb[i]) {
            const double t = (db - kDb[i - 1]) / (kDb[i] - kDb[i - 1]);
            return kPos[i - 1] + t * (kPos[i] - kPos[i - 1]);
        }
    }
    return 1.0;
}

// FFT 幅度数组（binCount 个 bin，覆盖 0..sampleRate/2）按对数频率分成 bands 段，
// 每段取峰值幅度，映射为 0..1（-60dB..0dB 量程，频谱观感）。freqRange 20Hz..16kHz。
inline std::vector<double> spectrumBands(const std::vector<float> &fft,
                                         double sampleRate, int bands = 32,
                                         double minFreq = 20.0, double maxFreq = 16000.0)
{
    std::vector<double> out;
    if (bands <= 0)
        return out;
    out.assign(static_cast<std::size_t>(bands), 0.0);
    if (fft.empty() || sampleRate <= 0)
        return out;
    const double nyquist = sampleRate / 2.0;
    maxFreq = (std::min)(maxFreq, nyquist);
    if (maxFreq <= minFreq)
        return out;
    const double binHz = nyquist / static_cast<double>(fft.size());
    for (int b = 0; b < bands; ++b) {
        const double f0 = minFreq * std::pow(maxFreq / minFreq,
                                             double(b) / bands);
        const double f1 = minFreq * std::pow(maxFreq / minFreq,
                                             double(b + 1) / bands);
        int i0 = static_cast<int>(f0 / binHz);
        int i1 = static_cast<int>(std::ceil(f1 / binHz));
        i0 = std::clamp(i0, 0, static_cast<int>(fft.size()) - 1);
        i1 = std::clamp(i1, i0 + 1, static_cast<int>(fft.size()));
        float peak = 0.0f;
        for (int i = i0; i < i1; ++i)
            peak = (std::max)(peak, fft[static_cast<std::size_t>(i)]);
        // BASS FFT 幅度约 0..1 对应满幅正弦，量程放宽到 -60dB 让弱信号可见
        out[static_cast<std::size_t>(b)] = levelToNormalized(peak, -60.0, 0.0);
    }
    return out;
}

// 交织 float 采样（channels 声道）下采样为 buckets 个峰值，输出交织 [L,R,L,R...]
// （单声道时 L=R）。峰值取绝对值最大值，钳到 0..1。
inline std::vector<double> waveformPeaks(const std::vector<float> &samples,
                                         int channels, int buckets)
{
    std::vector<double> out;
    if (channels <= 0 || buckets <= 0)
        return out;
    out.assign(static_cast<std::size_t>(buckets) * 2, 0.0);
    const std::size_t frames = samples.size() / static_cast<std::size_t>(channels);
    if (frames == 0)
        return out;
    for (int b = 0; b < buckets; ++b) {
        const std::size_t f0 = frames * static_cast<std::size_t>(b) / buckets;
        std::size_t f1 = frames * static_cast<std::size_t>(b + 1) / buckets;
        if (f1 <= f0)
            f1 = (std::min)(frames, f0 + 1);
        double peakL = 0.0, peakR = 0.0;
        for (std::size_t f = f0; f < f1; ++f) {
            const float l = samples[f * channels];
            const float r = channels > 1 ? samples[f * channels + 1] : l;
            peakL = (std::max)(peakL, double(std::fabs(l)));
            peakR = (std::max)(peakR, double(std::fabs(r)));
        }
        out[static_cast<std::size_t>(b) * 2] = std::clamp(peakL, 0.0, 1.0);
        out[static_cast<std::size_t>(b) * 2 + 1] = std::clamp(peakR, 0.0, 1.0);
    }
    return out;
}

// 峰值保持：新值超过峰值则更新并重置保持帧数；保持期过后按 decayPerFrame 线性回落。
struct PeakHold {
    double peak = 0.0;
    int holdLeft = 0;
    void update(double value, int holdFrames = 45, double decayPerFrame = 0.004)
    {
        if (value >= peak) {
            peak = value;
            holdLeft = holdFrames;
        } else if (holdLeft > 0) {
            --holdLeft;
        } else {
            peak = (std::max)(value, peak - decayPerFrame);
        }
    }
    void reset() { peak = 0.0; holdLeft = 0; }
};

// 模拟表指针阻尼：弹簧-阻尼积分一步，dt 秒。返回新角度状态经引用更新。
struct Needle {
    double angle = 0.0;    // 当前值（归一化 0..1 量程，允许过冲到 ~1.05）
    double velocity = 0.0;
    void step(double target, double dt)
    {
        if (dt <= 0.0)
            return;
        dt = (std::min)(dt, 0.05); // 防卡顿后大步长发散
        const double stiffness = 90.0;
        const double damping = 11.0; // 略欠阻尼，指针有模拟表摆动感
        const double accel = stiffness * (target - angle) - damping * velocity;
        velocity += accel * dt;
        angle += velocity * dt;
        angle = std::clamp(angle, -0.02, 1.08);
    }
    void reset() { angle = 0.0; velocity = 0.0; }
};

} // namespace visual
