#pragma once
// 播放引擎（Win32 版，剥离自 Qt 版）：BASS 初始化 + bassflac 插件、
// 打开/播放/暂停/停止、进度/音量、电平与 FFT 数据。格式路由：BASS 原生
// 优先，M4A/AAC/Opus/WebM/MP4/WMA/APE/DSD 等走 FFmpeg 解码喂 BASS push
// stream（VU/频谱/EQ 同一条链）；BASS 打开失败自动回退 FFmpeg。
// 标签/内嵌封面由 FFmpeg 读取。内部字符串统一 std::wstring。
//
// 线程约定：除 BASS 结束同步回调外，所有方法与事件回调都在调用方线程
// （UI 线程）执行。原版 QTimer(250ms) 改为 tick()：调用方以 20–30fps
// （或至少约 4fps）调用，更新 position 并发 onPositionChanged，同时在
// tick 里处理 BASS 线程置位的“播放结束”标志（发 onPlaybackFinished），
// 因此窗口存活期间应持续调用 tick()，哪怕暂停/最小化时降频。
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "audio/EqSettings.h"
#include "audio/FfmpegDecoder.h"

class PlayerEngine {
public:
    enum class State { Stopped, Playing, Paused, Error };

    // 事件回调（原 Qt signals 的替代）；未设置的回调直接跳过。
    // 全部在调用方线程触发（onPlaybackFinished 在 tick() 里触发）。
    struct Events {
        std::function<void()> onStateChanged;
        std::function<void()> onFileChanged;
        std::function<void()> onPositionChanged;
        std::function<void()> onVolumeChanged;
        std::function<void()> onErrorChanged;
        std::function<void()> onPlaybackFinished;
        std::function<void()> onEqChanged;
    };
    void setEvents(Events events) { m_events = std::move(events); }

    PlayerEngine();
    ~PlayerEngine();
    PlayerEngine(const PlayerEngine &) = delete;
    PlayerEngine &operator=(const PlayerEngine &) = delete;

    State state() const { return m_state; }
    bool playing() const { return m_state == State::Playing; }
    const std::wstring &fileName() const { return m_fileName; }
    const std::wstring &currentPath() const { return m_currentPath; }
    double position() const { return m_position; }
    double duration() const { return m_duration; }
    double volume() const { return m_volume; }
    const std::wstring &errorString() const { return m_error; }
    bool flacPluginLoaded() const { return m_flacPlugin != 0; }
    bool bassReady() const { return m_bassReady; }
    int sampleRate() const { return m_sampleRate; }
    int channels() const { return m_channels; }
    int bitrateKbps() const { return m_bitrateKbps; }
    const std::wstring &formatName() const { return m_formatName; }
    bool lossless() const { return m_lossless; }
    const std::wstring &coverPath() const { return m_coverPath; }
    int bitDepth() const { return m_bitDepth; }
    const std::wstring &title() const { return m_tags.title; }
    const std::wstring &artist() const { return m_tags.artist; }
    const std::wstring &album() const { return m_tags.album; }
    const std::wstring &codecName() const { return m_tags.codecName; }
    const std::vector<std::uint8_t> &coverData() const { return m_tags.coverData; }
    const std::wstring &embeddedLyrics() const { return m_tags.lyrics; }
    bool usingFfmpeg() const { return m_usingFfmpeg; }
    // EQ：9 段参数 EQ，BASS_FX PEAKEQ，切歌自动重挂
    bool eqEnabled() const { return m_eqEnabled; }
    int eqPreset() const { return m_eqPreset; }
    double eqGain(int band) const
    {
        return (band >= 0 && band < eq::kBandCount) ? m_eqGains[band] : 0.0;
    }
    bool eqAvailable() const; // bass_fx.dll 是否在 exe 旁

    static bool isSupportedFile(const std::wstring &path);
    static std::vector<std::wstring> supportedExtensions();

    bool openPath(const std::wstring &path, bool autoplay = true);
    // 在线试听：BASS 直链播放（不入播放列表）。标题/歌手/专辑由调用方
    // 给定（搜索结果元信息），封面随后 setCoverData 补上。
    bool openUrl(const std::wstring &url, const std::wstring &title,
                 const std::wstring &artist, const std::wstring &album,
                 int durationSec);
    void setCoverData(std::vector<std::uint8_t> data)
    {
        m_tags.coverData = std::move(data);
    }
    void play();
    void pause();
    void togglePlayPause();
    void stop();
    void seek(double seconds);
    void setVolume(double volume);
    void setEqEnabled(bool enabled);
    void setEqPreset(int presetIndex);   // 应用预设增益并启用
    void setEqGain(int band, double db); // 手动改一段 -> 自定义档
    void setEqState(bool enabled, int presetIndex,
                    const std::array<double, eq::kBandCount> &gains); // 恢复持久化
    void toggleVocal();                  // VOCAL 预设开关

    // 调用方节拍（替代原 QTimer）：处理播放结束标志；播放/暂停期间
    // （原 timer 运行期间）刷新 position 并发 onPositionChanged。
    void tick();

    std::array<double, 2> getLevels() const;
    std::vector<float> getFft() const; // 512 个 FFT 幅度 bin
    std::vector<double> getSpectrum(int bands = 32) const;
    double positionNow() const;

private:
    void setState(State s);
    void setError(const std::wstring &msg);
    void releaseStream();
    void updatePosition();
    bool tryPendingSeek(); // 在线流下载到目标位置后完成拖动 seek
    void handlePlaybackEnd(); // tick() 内处理 BASS 结束同步
    bool openBass(const std::wstring &path);
    bool openFfmpeg(const std::wstring &path, std::wstring &error);
    bool startFfmpegStream(double startPos);
    void applyTagsAndTelemetry(const std::wstring &path);
    void applyEq();   // 给当前 stream 挂/更新 9 段 PEAKEQ（无流/DLL 时只记状态）
    void detachEq();  // 释放流前清句柄（FX 随 stream 释放）
    // BASS 同步回调在 BASS 线程执行：只置原子标志，真正的结束处理在 tick()。
    static void __stdcall endSyncProc(unsigned long handle, unsigned long channel,
                                      unsigned long data, void *user);

    Events m_events;
    // 原子：endSyncProc 在 BASS 线程读它核对是否仍是当前流
    std::atomic<unsigned long> m_stream{0};
    unsigned long m_flacPlugin = 0;
    bool m_bassReady = false;
    State m_state = State::Stopped;
    std::wstring m_fileName;
    std::wstring m_currentPath;
    std::wstring m_error;
    double m_position = 0.0;
    double m_duration = 0.0;
    double m_volume = 0.8;
    int m_sampleRate = 0;
    int m_channels = 0;
    int m_bitrateKbps = 0;
    std::wstring m_formatName;
    bool m_lossless = false;
    std::wstring m_coverPath;
    int m_bitDepth = 0;
    TrackTags m_tags;
    std::unique_ptr<FfmpegDecoder> m_decoder;
    bool m_usingFfmpeg = false;
    bool m_urlStream = false; // 在线试听直链流（可 seek，下载未到时挂起）
    double m_pendingSeek = -1.0; // >=0：等在线流下载到该秒数再落位
    bool m_ffNeedsRestart = false;
    double m_ffBasePos = 0.0;
    std::atomic<unsigned> m_ffGeneration{0};
    bool m_tickActive = false; // 原 QTimer 是否在跑（play 后至 stop/结束/切歌）
    std::atomic<bool> m_endPending{false};
    bool m_eqEnabled = false;
    int m_eqPreset = 0;
    std::array<double, eq::kBandCount> m_eqGains = {};
    std::array<unsigned long, eq::kBandCount> m_eqFx = {};
    unsigned long m_eqStream = 0; // FX 挂的 stream，防重复挂/挂错流
};
