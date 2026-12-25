#pragma once
// 播放引擎（线程分离版）：专用播放线程独占 BASS/FFmpeg 播放操作
// （打开/播放/暂停/停止/seek/音量/EQ/试听直链/结束检测/电平 FFT），
// UI 线程只经命令队列发指令、读原子快照（mutex 保护的 Snapshot 拷贝），
// 事件由 UI 线程 tick() 排空后在 UI 线程触发——UI 不直接调用任何
// 阻塞 BASS/FFmpeg 操作，播放线程不碰窗口/D2D/UI、不做下载/搜索。
// 格式路由：BASS 原生优先，M4A/AAC/Opus/WebM/MP4/WMA/APE/DSD 等走
// FFmpeg 解码喂 BASS push stream；BASS 打开失败自动回退 FFmpeg。
// 标签/内嵌封面由 FFmpeg 在播放线程读取。
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/CommandQueue.h"
#include "audio/EqSettings.h"
#include "audio/FfmpegDecoder.h"

class PlayerEngine {
public:
    enum class State { Stopped, Playing, Paused, Error, Loading };

    // 状态快照：UI 线程任意时刻拷贝读取，不触碰播放线程内部状态。
    struct Snapshot {
        State state = State::Stopped;
        std::wstring fileName;
        std::wstring currentPath;
        double position = 0.0;
        double duration = 0.0;
        double volume = 0.8;
        std::wstring error;
        bool flacPluginLoaded = false;
        bool bassReady = false;
        int sampleRate = 0;
        int channels = 0;
        int bitrateKbps = 0;
        std::wstring formatName;
        bool lossless = false;
        std::wstring coverPath;
        int bitDepth = 0;
        std::wstring title;
        std::wstring artist;
        std::wstring album;
        std::wstring codecName;
        std::wstring embeddedLyrics;
        bool usingFfmpeg = false;
        bool eqEnabled = false;
        int eqPreset = 0;
        std::array<double, eq::kBandCount> eqGains{};
        bool eqAvailable = false;
        std::array<double, 2> levels{0.0, 0.0};
        std::vector<float> fft; // 512 bin，播放线程约 20Hz 更新
    };

    // 事件回调：全部在调用 tick() 的线程（UI 线程）触发。
    // onOpenFinished(id, ok)：openPath/openUrl 的异步结果（id 为返回值）。
    struct Events {
        std::function<void()> onStateChanged;
        std::function<void()> onFileChanged;
        std::function<void()> onPositionChanged;
        std::function<void()> onVolumeChanged;
        std::function<void()> onErrorChanged;
        std::function<void()> onPlaybackFinished;
        std::function<void()> onEqChanged;
        std::function<void(std::uint64_t, bool)> onOpenFinished;
    };
    void setEvents(Events events)
    {
        std::lock_guard<std::mutex> lock(m_eventsMutex);
        m_events = std::move(events);
    }

    PlayerEngine();
    ~PlayerEngine(); // 关命令队列 -> 播放线程排空后退出 -> join
    PlayerEngine(const PlayerEngine &) = delete;
    PlayerEngine &operator=(const PlayerEngine &) = delete;

    Snapshot snapshot() const
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        return m_snapshot;
    }
    State state() const { return snapshot().state; }
    bool playing() const { return state() == State::Playing; }
    std::wstring fileName() const { return snapshot().fileName; }
    std::wstring currentPath() const { return snapshot().currentPath; }
    double position() const { return snapshot().position; }
    double duration() const { return snapshot().duration; }
    double volume() const { return snapshot().volume; }
    std::wstring errorString() const { return snapshot().error; }
    bool flacPluginLoaded() const { return snapshot().flacPluginLoaded; }
    bool bassReady() const { return snapshot().bassReady; }
    int sampleRate() const { return snapshot().sampleRate; }
    int channels() const { return snapshot().channels; }
    int bitrateKbps() const { return snapshot().bitrateKbps; }
    std::wstring formatName() const { return snapshot().formatName; }
    bool lossless() const { return snapshot().lossless; }
    std::wstring coverPath() const { return snapshot().coverPath; }
    int bitDepth() const { return snapshot().bitDepth; }
    std::wstring title() const { return snapshot().title; }
    std::wstring artist() const { return snapshot().artist; }
    std::wstring album() const { return snapshot().album; }
    std::wstring codecName() const { return snapshot().codecName; }
    std::vector<std::uint8_t> coverData() const
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        return m_coverData;
    }
    std::wstring embeddedLyrics() const { return snapshot().embeddedLyrics; }
    bool usingFfmpeg() const { return snapshot().usingFfmpeg; }
    bool eqEnabled() const { return snapshot().eqEnabled; }
    int eqPreset() const { return snapshot().eqPreset; }
    double eqGain(int band) const
    {
        const Snapshot s = snapshot();
        return (band >= 0 && band < eq::kBandCount) ? s.eqGains[band] : 0.0;
    }
    bool eqAvailable() const { return snapshot().eqAvailable; }
    std::array<double, 2> getLevels() const { return snapshot().levels; }
    std::vector<float> getFft() const
    {
        std::vector<float> fft = snapshot().fft;
        if (fft.size() != 512)
            fft.assign(512, 0.0f);
        return fft;
    }
    std::vector<double> getSpectrum(int bands = 32) const;
    double positionNow() const { return position(); }

    static bool isSupportedFile(const std::wstring &path);
    static std::vector<std::wstring> supportedExtensions();

    // 以下全部只入队不阻塞；open 返回请求 id，结果经 onOpenFinished。
    std::uint64_t openPath(const std::wstring &path, bool autoplay = true);
    // 在线试听：BASS 直链播放（不入播放列表），取链在别处异步完成，
    // 这里的直链打开（可能阻塞数秒）在播放线程执行。
    std::uint64_t openUrl(const std::wstring &url, const std::wstring &title,
                          const std::wstring &artist,
                          const std::wstring &album, int durationSec);
    void setCoverData(std::vector<std::uint8_t> data);
    void play();
    void pause();
    void togglePlayPause();
    void stop();
    void seek(double seconds);
    void setVolume(double volume);
    void setEqEnabled(bool enabled);
    void setEqPreset(int presetIndex);
    void setEqGain(int band, double db);
    void setEqState(bool enabled, int presetIndex,
                    const std::array<double, eq::kBandCount> &gains);
    void toggleVocal();

    // UI 线程节拍：排空播放线程事件并在 UI 线程触发回调。
    void tick();
    // 测试/退出用：等已入队命令全部执行完（超时返回 false）
    bool flushCommands(int timeoutMs = 5000);

private:
    struct Command {
        enum class Kind {
            OpenPath, OpenUrl, SetCover, Play, Pause, Toggle, Stop, Seek,
            SetVolume, SetEqEnabled, SetEqPreset, SetEqGain, SetEqState,
            ToggleVocal, Barrier
        } kind = Kind::Play;
        std::uint64_t id = 0;
        std::wstring path;   // OpenPath 路径 / OpenUrl 直链
        std::wstring title, artist, album;
        bool flag = false;   // autoplay / eqEnabled
        int intValue = 0;    // durationSec / preset / band
        double doubleValue = 0.0; // seek / volume / gain
        std::array<double, eq::kBandCount> gains{};
        std::vector<std::uint8_t> cover;
    };
    struct PendingEvent {
        enum class Kind {
            State, File, Position, Volume, Error, Finished, Eq, OpenFinished
        } kind = Kind::State;
        std::uint64_t id = 0;
        bool ok = false;
    };

    void enqueue(Command cmd);
    void playbackLoop();
    void executeOnThread(const Command &cmd);
    void initOnThread();
    void shutdownOnThread();
    void publishSnapshot(bool includeCover);
    void queueEvent(PendingEvent::Kind kind, std::uint64_t id = 0,
                    bool ok = false);

    // ---- 以下 *OnThread 与内部状态只在播放线程访问 ----
    bool openPathOnThread(const std::wstring &path, bool autoplay);
    bool openUrlOnThread(const std::wstring &url, const std::wstring &title,
                         const std::wstring &artist,
                         const std::wstring &album, int durationSec);
    void playOnThread();
    void pauseOnThread();
    void stopOnThread();
    void seekOnThread(double seconds);
    void tickOnThread();
    void setState(State s);
    void setError(const std::wstring &msg);
    void releaseStream();
    void updatePosition();
    bool tryPendingSeek();
    void handlePlaybackEnd();
    bool openBass(const std::wstring &path);
    bool openFfmpeg(const std::wstring &path, std::wstring &error);
    bool startFfmpegStream(double startPos);
    void applyTagsAndTelemetry(const std::wstring &path);
    void applyEq();
    void detachEq();
    bool eqAvailableOnThread() const;
    double positionNowOnThread() const;
    std::array<double, 2> levelsOnThread() const;
    static void __stdcall endSyncProc(unsigned long handle,
                                      unsigned long channel,
                                      unsigned long data, void *user);

    CommandQueue<Command> m_queue;
    std::thread m_thread;
    std::atomic<std::uint64_t> m_nextId{1};
    std::atomic<std::uint64_t> m_enqueuedSeq{0};
    std::atomic<std::uint64_t> m_completedSeq{0};
    std::mutex m_flushMutex;
    std::condition_variable m_flushCv;

    mutable std::mutex m_snapshotMutex;
    Snapshot m_snapshot;
    std::vector<std::uint8_t> m_coverData; // 与快照同锁，单独存免 20Hz 拷贝

    std::mutex m_eventsMutex;
    Events m_events;
    std::mutex m_pendingMutex;
    std::vector<PendingEvent> m_pendingEvents;

    // 播放线程内部状态（UI 线程绝不直接读）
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
    bool m_urlStream = false;
    double m_pendingSeek = -1.0;
    bool m_ffNeedsRestart = false;
    double m_ffBasePos = 0.0;
    std::atomic<unsigned> m_ffGeneration{0};
    bool m_tickActive = false;
    std::atomic<bool> m_endPending{false};
    bool m_eqEnabled = false;
    int m_eqPreset = 0;
    std::array<double, eq::kBandCount> m_eqGains = {};
    std::array<unsigned long, eq::kBandCount> m_eqFx = {};
    unsigned long m_eqStream = 0;
    bool m_eqAvailable = false;
};
