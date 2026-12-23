#pragma once
// FFmpeg 层（Win32 版，剥离自 Qt 版）：标签/封面读取 + 解码线程喂 BASS
// push stream + 波形峰值扫描。内部字符串统一 std::wstring（UTF-16），
// 传给 FFmpeg 的路径转 UTF-8（text::wideToUtf8）。
// FFmpeg DLL 动态链接且 /DELAYLOAD：只有真正调用本层时才加载，
// 纯 BASS 播放且不读标签时不占内存。调用前必须先查 available()，
// DLL 缺失时直接跳过，避免 delay-load 异常把进程带崩。
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

struct TrackTags {
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring codecName;  // FFmpeg codec 名，如 aac/alac/opus
    std::wstring formatName; // 展示用，如 M4A/OPUS（扩展名大写兜底）
    double duration = 0.0;   // 秒
    int sampleRate = 0;
    int channels = 0;
    int bitrateKbps = 0;
    int bitDepth = 0; // 原始位深，未知 0
    bool lossless = false;
    std::vector<std::uint8_t> coverData; // 内嵌封面原始字节（jpg/png），无则空
    std::wstring lyrics; // 内嵌歌词原文（USLT/©lyr/LYRICS 标签），无则空
};

namespace ffmpeg {

// FFmpeg 四个 DLL 是否都在 exe 目录。只查文件存在，不加载 DLL；
// 真正读标签/解码时才 LoadLibrary（见 cpp 的 ffload 引用计数）。
bool available();

// 无人使用 FFmpeg 时卸载四 DLL 并回收堆（avcodec 文件 93MB，
// 常驻工作集几十 MB，是内存占用的大头）。标签扫描结束、BASS
// 原生格式开播后、波形扫描后调用；FFmpeg 格式播放中调用无副作用
// （解码器持有引用，active>0 时不卸载）。下次使用自动重载。
void releaseIfIdle();

// 读标签（标题/歌手/专辑/内嵌封面/时长/采样率/码率等）。
// wantCover=false 时不取封面字节与内嵌歌词（列表批量扫描省内存）。
// 成功打开容器返回 true（标签可全空）；打不开返回 false。
bool readTags(const std::wstring &path, TrackTags &out, bool wantCover = true);

// 整曲解码算波形峰值桶（交织 [L,R,...] 0..1），失败返回空。
// 给 WaveformScanner 在 BASS 扫不了（FFmpeg 格式）时回退用。
std::vector<double> scanPeaks(const std::wstring &path, int buckets);

} // namespace ffmpeg

// 解码线程：打开文件、seek 到 startPos、解码成 float 交织 PCM，
// 通过回调把 PCM 交给调用方（PlayerEngine 写入 BASS push stream 并做缓冲节流）。
// 回调在解码线程执行，返回 false 表示停止解码（切歌/seek/缓冲策略）。
// 解码自然结束时回调 onFinished（同样在解码线程）。
class FfmpegDecoder {
public:
    // pcm: float 交织采样；frames: 帧数；channels/sampleRate 为输出规格
    using PcmCallback = std::function<bool(const float *pcm, int frames)>;
    using FinishedCallback = std::function<void()>;

    FfmpegDecoder() = default;
    ~FfmpegDecoder();
    FfmpegDecoder(const FfmpegDecoder &) = delete;
    FfmpegDecoder &operator=(const FfmpegDecoder &) = delete;

    // 同步打开并探明输出规格（采样率/声道<=2/时长/标签），不启动线程。
    // 失败返回 false 并填 error。成功后 start() 开始喂数据。
    bool open(const std::wstring &path, std::wstring &error);
    int sampleRate() const { return m_sampleRate; }
    int channels() const { return m_channels; }
    double duration() const { return m_duration; }
    const TrackTags &tags() const { return m_tags; }

    // 从 startPos 秒开始解码（后台线程）。onPcm 返回 false 或 stop() 后线程退出。
    void start(double startPos, PcmCallback onPcm, FinishedCallback onFinished);
    void stop(); // 置停止标志并 join，幂等
    bool running() const { return m_running.load(); }

private:
    // FFmpeg DLL 引用守卫（ffload::UseGuard 的不透明句柄）：open 成功后
    // 持有到析构，保证解码线程运行期间 DLL 不被 releaseIfIdle 卸载。
    void *m_ffGuard = nullptr;
    void threadMain(double startPos, PcmCallback onPcm, FinishedCallback onFinished);

    std::wstring m_path;
    TrackTags m_tags;
    int m_sampleRate = 0;
    int m_channels = 0; // 输出声道（1 或 2，多声道下混立体声）
    int m_srcChannels = 0;
    double m_duration = 0.0;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_running{false};
};

// 视频帧（BGRA，行距 width*4，alpha=255）
struct VideoFrame {
    int width = 0;
    int height = 0;
    double pts = 0.0; // 秒
    std::vector<std::uint8_t> bgra;
    bool empty() const { return width <= 0 || bgra.empty(); }
};

// 视频解码线程：与音频解码各自打开同一文件（互不干扰），只解视频流，
// 软解 + 手工 YUV->BGRA（不引入 swscale DLL），输出宽封顶 1280。
// 同步：UI 每 tick 调 setTarget(播放位置, 是否播放)；线程按 PTS 对齐，
// 超前等待、落后丢帧、位置跳变（seek/切歌）自动 seek。只保留最新帧，
// UI 用 takeFrameIfNewer 轮询。无视频流时 open 返回 false，静默无画面。
class VideoDecoder {
public:
    VideoDecoder() = default;
    ~VideoDecoder();
    VideoDecoder(const VideoDecoder &) = delete;
    VideoDecoder &operator=(const VideoDecoder &) = delete;

    // 同步探查有无视频流（跳过封面 attached_pic）；有则启动线程。
    bool start(const std::wstring &path);
    void stop();
    bool hasVideo() const { return m_hasVideo.load(); }
    void setTarget(double positionSec, bool playing)
    {
        m_targetPos.store(positionSec);
        m_playing.store(playing);
    }
    // 有比 lastPts 更新的帧时拷出并返回 true
    bool takeFrameIfNewer(double lastPts, VideoFrame &out);

private:
    void threadMain(std::wstring path);
    void *m_ffGuard = nullptr;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_hasVideo{false};
    std::atomic<double> m_targetPos{0.0};
    std::atomic<bool> m_playing{false};
    std::mutex m_frameMutex;
    VideoFrame m_latest;
};
