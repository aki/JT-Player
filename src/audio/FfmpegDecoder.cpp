#include "audio/FfmpegDecoder.h"

// FFmpeg 四 DLL 手动动态加载（LoadLibrary + GetProcAddress，见下方
// ffload）：只播 MP3/FLAC 且不读标签时不加载 93MB 的 avcodec，
// DLL 缺失也不崩溃。原先用 /DELAYLOAD，但 BtbN 的 .lib 是
// dlltool 生成的导入库，MSVC 链接器对它忽略 /DELAYLOAD
// （W3/W4 产物实测导入表里 FFmpeg 仍是普通导入、启动即加载），
// 故改手动加载，exe 导入表里不再出现 FFmpeg。

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <map>
#include <mutex>
#include <utility>

#include "audio/FormatRoute.h"
#include "online/Updater.h"
#include "platform/Text.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace {

// 与 CMakeLists.txt 中拷贝的 DLL 名保持一致（BtbN lgpl-shared 8.1 包）
const wchar_t *const kFfmpegDlls[] = {
    L"avcodec-62.dll", L"avformat-62.dll", L"avutil-60.dll",
    L"swresample-6.dll",
};

// exe 所在目录（不带尾部分隔符）；取不到返回空
std::wstring exeDir()
{
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(),
                                           static_cast<DWORD>(buf.size()));
        if (n == 0)
            return std::wstring();
        if (n < buf.size()) {
            std::wstring path(buf.data(), n);
            const std::size_t slash = path.find_last_of(L"\\/");
            return slash == std::wstring::npos ? std::wstring()
                                               : path.substr(0, slash);
        }
        buf.resize(buf.size() * 2); // 路径超长，扩容重试
    }
}

std::wstring toUpperW(std::wstring s)
{
    for (wchar_t &c : s)
        c = static_cast<wchar_t>(std::towupper(c));
    return s;
}

} // namespace

namespace ffload {
struct UseGuard;
UseGuard *acquire();          // 加载（若未加载）并 +1 引用，失败 nullptr
void release(UseGuard *guard); // -1 引用
void releaseIfIdle();          // active==0 时卸载四 DLL
} // namespace ffload

bool ffmpeg::available()
{
    // 只查文件头，不加载：启动恢复播放列表时 queueTagScan 会先查这里，
    // 旧实现顺带把 93MB 的 avcodec 加载进进程且永不卸载。顺带验 x64 PE
    // 完整性，截断/架构不对的 DLL 直接当不可用，不让 LoadLibrary 弹
    // 系统“损坏的映像”框（0xc000007b）。
    static const bool ok = [] {
        const std::wstring dir = exeDir();
        if (dir.empty())
            return false;
        for (const wchar_t *name : kFfmpegDlls) {
            if (!updater::isX64PeFile(dir + L'\\' + name))
                return false;
        }
        return true;
    }();
    return ok;
}

void ffmpeg::releaseIfIdle()
{
    ffload::releaseIfIdle();
}


// ---------------------------------------------------------------------------
// FFmpeg 手动动态加载：函数指针表 + 宏把下方 av_*/swr_* 调用转到指针。
// available() 首次调用时加载四 DLL 并解析全部符号，任一失败返回 false，
// 调用方（readTags/scanPeaks/open）都先查 available()，不会空指针调用。
// av_q2d 是头文件内联函数，不在表内。
// ---------------------------------------------------------------------------
namespace ffload {

#define FF_API_LIST(X)                                                     \
    X(avformat_open_input) X(avformat_find_stream_info)                    \
    X(avformat_close_input) X(avformat_seek_file) X(av_find_best_stream)   \
    X(av_read_frame) X(avcodec_find_decoder) X(avcodec_alloc_context3)     \
    X(avcodec_free_context) X(avcodec_parameters_to_context)               \
    X(avcodec_open2) X(avcodec_descriptor_get) X(avcodec_send_packet)      \
    X(avcodec_receive_frame) X(avcodec_flush_buffers)                      \
    X(av_packet_alloc) X(av_packet_free) X(av_packet_unref)                \
    X(av_frame_alloc) X(av_frame_free) X(av_frame_unref)                   \
    X(av_channel_layout_default) X(av_channel_layout_uninit)               \
    X(av_dict_iterate) X(av_get_bytes_per_sample) X(av_log_set_level)      \
    X(av_rescale_rnd) X(av_sample_fmt_is_planar)                           \
    X(swr_alloc_set_opts2) X(swr_init) X(swr_convert) X(swr_get_delay)     \
    X(swr_free)

struct Api {
#define FF_API_FIELD(name) decltype(&name) name = nullptr;
    FF_API_LIST(FF_API_FIELD)
#undef FF_API_FIELD
};

Api api;

// 引用计数状态：active>0（有人正在读标签/解码/持有解码器）时
// releaseIfIdle 不卸载；归零后由调用方在批次结束时触发卸载，
// 把 avcodec 等四 DLL 的工作集还给系统。下次 acquire 自动重载。
std::mutex stateMutex;
HMODULE modules[4] = {};
bool loaded = false;
int active = 0;

bool loadLocked()
{
    const std::wstring dir = exeDir();
    if (dir.empty())
        return false;
    // 先验四个 DLL 全是完整 x64 PE 再加载：avcodec 会连带加载
    // avutil/swresample，任一截断/架构不对都会触发系统坏映像弹窗。
    for (const wchar_t *name : kFfmpegDlls) {
        if (!updater::isX64PeFile(dir + L'\\' + name))
            return false;
    }
    for (int i = 0; i < 4; ++i) {
        // 头校验挡不住所有损坏；抑制系统错误框，失败走正常返回。
        const UINT oldMode = ::SetErrorMode(SEM_FAILCRITICALERRORS |
                                            SEM_NOOPENFILEERRORBOX);
        modules[i] = ::LoadLibraryW((dir + L'\\' + kFfmpegDlls[i]).c_str());
        ::SetErrorMode(oldMode);
        if (!modules[i]) {
            for (int j = 0; j < i; ++j) {
                ::FreeLibrary(modules[j]);
                modules[j] = nullptr;
            }
            return false;
        }
    }
    bool ok = true;
#define FF_API_RESOLVE(name)                                               \
    do {                                                                   \
        for (HMODULE module : modules) {                                   \
            if (FARPROC proc = ::GetProcAddress(module, #name)) {          \
                api.name = reinterpret_cast<decltype(&name)>(proc);        \
                break;                                                     \
            }                                                              \
        }                                                                  \
        if (!api.name)                                                     \
            ok = false;                                                    \
    } while (0);
    FF_API_LIST(FF_API_RESOLVE)
#undef FF_API_RESOLVE
    if (!ok) {
        for (HMODULE &module : modules) {
            if (module)
                ::FreeLibrary(module);
            module = nullptr;
        }
        api = Api{};
        return false;
    }
    loaded = true;
    api.av_log_set_level(AV_LOG_QUIET); // 每次重载后都要重设
    return true;
}

struct UseGuard {
    bool held = true;
};

UseGuard *acquire()
{
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!loaded && !loadLocked())
        return nullptr;
    ++active;
    return new UseGuard{};
}

void release(UseGuard *guard)
{
    if (!guard)
        return;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (active > 0)
            --active;
    }
    delete guard;
}

void releaseIfIdle()
{
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!loaded || active > 0)
        return;
    // 逆序卸载（依赖方先走）；函数指针表清零防误用
    for (int i = 3; i >= 0; --i) {
        if (modules[i])
            ::FreeLibrary(modules[i]);
        modules[i] = nullptr;
    }
    api = Api{};
    loaded = false;
    // 扫描/解码期间堆里留下的空闲块一并回收
    ::HeapCompact(::GetProcessHeap(), 0);
}

// 函数作用域守卫（readTags/scanPeaks 用）
struct ScopedUse {
    UseGuard *guard = acquire();
    ~ScopedUse() { release(guard); }
    explicit operator bool() const { return guard != nullptr; }
};

} // namespace ffload

// 下方所有 FFmpeg 调用走函数指针表
#define avformat_open_input ffload::api.avformat_open_input
#define avformat_find_stream_info ffload::api.avformat_find_stream_info
#define avformat_close_input ffload::api.avformat_close_input
#define avformat_seek_file ffload::api.avformat_seek_file
#define av_find_best_stream ffload::api.av_find_best_stream
#define av_read_frame ffload::api.av_read_frame
#define avcodec_find_decoder ffload::api.avcodec_find_decoder
#define avcodec_alloc_context3 ffload::api.avcodec_alloc_context3
#define avcodec_free_context ffload::api.avcodec_free_context
#define avcodec_parameters_to_context ffload::api.avcodec_parameters_to_context
#define avcodec_open2 ffload::api.avcodec_open2
#define avcodec_descriptor_get ffload::api.avcodec_descriptor_get
#define avcodec_send_packet ffload::api.avcodec_send_packet
#define avcodec_receive_frame ffload::api.avcodec_receive_frame
#define avcodec_flush_buffers ffload::api.avcodec_flush_buffers
#define av_packet_alloc ffload::api.av_packet_alloc
#define av_packet_free ffload::api.av_packet_free
#define av_packet_unref ffload::api.av_packet_unref
#define av_frame_alloc ffload::api.av_frame_alloc
#define av_frame_free ffload::api.av_frame_free
#define av_frame_unref ffload::api.av_frame_unref
#define av_channel_layout_default ffload::api.av_channel_layout_default
#define av_channel_layout_uninit ffload::api.av_channel_layout_uninit
#define av_dict_iterate ffload::api.av_dict_iterate
#define av_get_bytes_per_sample ffload::api.av_get_bytes_per_sample
#define av_log_set_level ffload::api.av_log_set_level
#define av_rescale_rnd ffload::api.av_rescale_rnd
#define av_sample_fmt_is_planar ffload::api.av_sample_fmt_is_planar
#define swr_alloc_set_opts2 ffload::api.swr_alloc_set_opts2
#define swr_init ffload::api.swr_init
#define swr_convert ffload::api.swr_convert
#define swr_get_delay ffload::api.swr_get_delay
#define swr_free ffload::api.swr_free

namespace {

struct FormatCtx {
    AVFormatContext *fmt = nullptr;
    ~FormatCtx()
    {
        if (fmt)
            avformat_close_input(&fmt);
    }
};

bool openInput(const std::wstring &path, FormatCtx &ctx, int &audioIdx,
               bool lightProbe = false)
{
    const std::string utf8 = text::wideToUtf8(path);
    if (avformat_open_input(&ctx.fmt, utf8.c_str(), nullptr, nullptr) < 0)
        return false;
    if (lightProbe) {
        // 只读标签时限制探测：默认 probesize 5MB + 分析 5 秒，
        // 批量扫列表时堆反复膨胀、空闲块滞留工作集。2MB 足够
        // 覆盖 ID3/FLAC 头部标签与内嵌封面。
        ctx.fmt->probesize = 2 * 1024 * 1024;
        ctx.fmt->max_analyze_duration = 2 * AV_TIME_BASE;
    }
    if (avformat_find_stream_info(ctx.fmt, nullptr) < 0)
        return false;
    audioIdx = av_find_best_stream(ctx.fmt, AVMEDIA_TYPE_AUDIO, -1, -1,
                                   nullptr, 0);
    return audioIdx >= 0;
}

// 标签字典：key 小写化（formatroute::pick* 的约定），值 trim 后非空才收。
// 容器级先入、流级后入覆盖（流级优先，如 MP4 的 ©nam 在容器、APE 在流）。
std::map<std::wstring, std::wstring> collectTags(AVFormatContext *fmt,
                                                 AVStream *audio)
{
    std::map<std::wstring, std::wstring> tags;
    auto merge = [&tags](AVDictionary *dict) {
        const AVDictionaryEntry *e = nullptr;
        while ((e = av_dict_iterate(dict, e)) != nullptr) {
            const std::wstring key = text::toLowerAscii(text::utf8ToWide(e->key));
            const std::wstring val = text::trim(text::utf8ToWide(e->value));
            if (!val.empty())
                tags[key] = val;
        }
    };
    merge(fmt->metadata);
    if (audio)
        merge(audio->metadata);
    return tags;
}

void fillTags(AVFormatContext *fmt, int audioIdx, const std::wstring &path,
              bool wantCover, TrackTags &out)
{
    AVStream *audio = fmt->streams[audioIdx];
    const std::map<std::wstring, std::wstring> tags = collectTags(fmt, audio);
    out.title = formatroute::pickTitle(tags);
    out.artist = formatroute::pickArtist(tags);
    out.album = formatroute::pickAlbum(tags);

    const AVCodecParameters *par = audio->codecpar;
    if (const AVCodecDescriptor *desc = avcodec_descriptor_get(par->codec_id))
        out.codecName = text::utf8ToWide(desc->name);
    const std::wstring ext = text::extensionLower(path);
    out.formatName = toUpperW(ext);
    out.sampleRate = par->sample_rate;
    out.channels = par->ch_layout.nb_channels;
    out.bitDepth = par->bits_per_raw_sample > 0 ? par->bits_per_raw_sample
                                                : par->bits_per_coded_sample;
    if (out.bitDepth > 64)
        out.bitDepth = 0;
    const std::int64_t br = fmt->bit_rate > 0 ? fmt->bit_rate : par->bit_rate;
    out.bitrateKbps = br > 0 ? int(br / 1000) : 0;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
        out.duration = double(fmt->duration) / AV_TIME_BASE;
    else if (audio->duration != AV_NOPTS_VALUE && audio->duration > 0)
        out.duration = double(audio->duration) * av_q2d(audio->time_base);
    out.lossless = formatroute::isLosslessCodec(out.codecName)
        || formatroute::isLosslessExtension(ext);

    if (wantCover)
        out.lyrics = formatroute::pickLyrics(tags); // 列表批量扫描不取，省内存
    if (wantCover) {
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            AVStream *s = fmt->streams[i];
            if ((s->disposition & AV_DISPOSITION_ATTACHED_PIC)
                && s->attached_pic.size > 0
                && s->attached_pic.size <= 4 * 1024 * 1024) {
                out.coverData.assign(
                    s->attached_pic.data,
                    s->attached_pic.data + s->attached_pic.size);
                break;
            }
        }
    }
}

// 输出采样率上限：DSD 原生 2.8MHz+ 不能直接喂 BASS，降到 <=192kHz 的整数分频
int outputSampleRate(int srcRate)
{
    int rate = srcRate > 0 ? srcRate : 44100;
    while (rate > 192000)
        rate /= 2;
    return rate;
}

struct DecoderCore {
    FormatCtx ctx;
    AVCodecContext *codec = nullptr;
    SwrContext *swr = nullptr;
    AVPacket *pkt = nullptr;
    AVFrame *frame = nullptr;
    int audioIdx = -1;
    int outRate = 44100;
    int outChannels = 2;
    ~DecoderCore()
    {
        if (frame)
            av_frame_free(&frame);
        if (pkt)
            av_packet_free(&pkt);
        if (swr)
            swr_free(&swr);
        if (codec)
            avcodec_free_context(&codec);
    }
};

bool openDecoder(const std::wstring &path, DecoderCore &d, std::wstring &error)
{
    if (!openInput(path, d.ctx, d.audioIdx)) {
        error = L"FFmpeg 无法打开文件：" + text::fileName(path);
        return false;
    }
    AVStream *audio = d.ctx.fmt->streams[d.audioIdx];
    const AVCodec *dec = avcodec_find_decoder(audio->codecpar->codec_id);
    if (!dec) {
        error = L"FFmpeg 无此编码解码器：" + text::fileName(path);
        return false;
    }
    d.codec = avcodec_alloc_context3(dec);
    if (!d.codec
        || avcodec_parameters_to_context(d.codec, audio->codecpar) < 0
        || avcodec_open2(d.codec, dec, nullptr) < 0) {
        error = L"FFmpeg 解码器初始化失败：" + text::fileName(path);
        return false;
    }
    d.outChannels = d.codec->ch_layout.nb_channels == 1 ? 1 : 2;
    d.outRate = outputSampleRate(d.codec->sample_rate);
    AVChannelLayout outLayout = {};
    av_channel_layout_default(&outLayout, d.outChannels);
    const int swrRet = swr_alloc_set_opts2(
        &d.swr, &outLayout, AV_SAMPLE_FMT_FLT, d.outRate,
        &d.codec->ch_layout, d.codec->sample_fmt, d.codec->sample_rate,
        0, nullptr);
    av_channel_layout_uninit(&outLayout);
    if (swrRet < 0 || !d.swr || swr_init(d.swr) < 0) {
        error = L"FFmpeg 重采样初始化失败：" + text::fileName(path);
        return false;
    }
    d.pkt = av_packet_alloc();
    d.frame = av_frame_alloc();
    return d.pkt && d.frame;
}

// 解码主循环：从 startPos 秒开始，把 float 交织 PCM 交给 onPcm。
// onPcm 返回 false 或 stopFlag 置位时提前退出（返回 false 表示被中止）。
// 自然解码到 EOF 返回 true。
bool decodeLoop(DecoderCore &d, double startPos,
                const std::atomic<bool> *stopFlag,
                const std::function<bool(const float *, int)> &onPcm)
{
    AVStream *audio = d.ctx.fmt->streams[d.audioIdx];
    if (startPos > 0.0) {
        const std::int64_t ts = std::int64_t(startPos / av_q2d(audio->time_base));
        avformat_seek_file(d.ctx.fmt, d.audioIdx, INT64_MIN, ts, ts, 0);
        avcodec_flush_buffers(d.codec);
    }
    std::vector<float> outBuf;
    bool aborted = false;
    bool eof = false;

    auto emitFrame = [&](AVFrame *frame) -> bool {
        // 按帧 pts 裁剪 seek 点之前的采样，保证进度对齐
        int skipFrames = 0;
        if (startPos > 0.0 && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
            const double pts = double(frame->best_effort_timestamp)
                * av_q2d(audio->time_base);
            const double frameDur = d.codec->sample_rate > 0
                ? double(frame->nb_samples) / d.codec->sample_rate : 0.0;
            if (pts + frameDur <= startPos)
                return true; // 整帧在 seek 点之前，丢弃
            if (pts < startPos && d.codec->sample_rate > 0)
                skipFrames = int((startPos - pts) * d.codec->sample_rate);
        }
        const int inFrames = frame->nb_samples - skipFrames;
        if (inFrames <= 0)
            return true;
        const std::int64_t delay = swr_get_delay(d.swr, d.codec->sample_rate);
        const int outCap = int(av_rescale_rnd(delay + inFrames, d.outRate,
                                              d.codec->sample_rate,
                                              AV_ROUND_UP)) + 64;
        outBuf.resize(std::size_t(outCap) * d.outChannels);
        std::uint8_t *outPtr = reinterpret_cast<std::uint8_t *>(outBuf.data());
        // planar/交织统一走 swr：输入指针按格式取（planar 时每声道一个指针）
        const std::uint8_t **inPtrs =
            const_cast<const std::uint8_t **>(frame->extended_data);
        std::vector<const std::uint8_t *> shifted;
        if (skipFrames > 0) {
            const bool planar = av_sample_fmt_is_planar(d.codec->sample_fmt);
            const int bps = av_get_bytes_per_sample(d.codec->sample_fmt);
            const int ch = d.codec->ch_layout.nb_channels;
            shifted.resize(std::size_t(ch));
            for (int c = 0; c < ch; ++c) {
                const std::uint8_t *base = planar ? frame->extended_data[c]
                                                  : frame->extended_data[0];
                shifted[std::size_t(c)] = base + std::size_t(skipFrames)
                    * bps * (planar ? 1 : ch);
            }
            inPtrs = shifted.data();
        }
        const int got = swr_convert(d.swr, &outPtr, outCap, inPtrs, inFrames);
        if (got > 0)
            return onPcm(outBuf.data(), got);
        return true;
    };

    while (!eof && !aborted) {
        if (stopFlag && stopFlag->load())
            return false;
        const int readRet = av_read_frame(d.ctx.fmt, d.pkt);
        if (readRet < 0) {
            eof = true;
            avcodec_send_packet(d.codec, nullptr); // 冲刷解码器尾巴
        } else if (d.pkt->stream_index != d.audioIdx) {
            av_packet_unref(d.pkt);
            continue;
        } else {
            if (avcodec_send_packet(d.codec, d.pkt) < 0) {
                av_packet_unref(d.pkt);
                continue;
            }
            av_packet_unref(d.pkt);
        }
        for (;;) {
            const int recvRet = avcodec_receive_frame(d.codec, d.frame);
            if (recvRet == AVERROR(EAGAIN) || recvRet == AVERROR_EOF)
                break;
            if (recvRet < 0)
                break;
            const bool keep = emitFrame(d.frame);
            av_frame_unref(d.frame);
            if (!keep) {
                aborted = true;
                break;
            }
            if (stopFlag && stopFlag->load())
                return false;
        }
    }
    if (aborted)
        return false;
    // 冲刷重采样器残留
    for (;;) {
        outBuf.resize(std::size_t(8192) * d.outChannels);
        std::uint8_t *outPtr = reinterpret_cast<std::uint8_t *>(outBuf.data());
        const int got = swr_convert(d.swr, &outPtr, 8192, nullptr, 0);
        if (got <= 0)
            break;
        if (!onPcm(outBuf.data(), got))
            return false;
    }
    return true;
}

} // namespace

bool ffmpeg::readTags(const std::wstring &path, TrackTags &out, bool wantCover)
{
    ffload::ScopedUse use;
    if (!use)
        return false;
    FormatCtx ctx;
    int audioIdx = -1;
    if (!openInput(path, ctx, audioIdx, true))
        return false;
    out = TrackTags{};
    fillTags(ctx.fmt, audioIdx, path, wantCover, out);
    return true;
}

std::vector<double> ffmpeg::scanPeaks(const std::wstring &path, int buckets)
{
    std::vector<double> result;
    ffload::ScopedUse use;
    if (!use || buckets <= 0)
        return result;
    DecoderCore d;
    std::wstring error;
    if (!openDecoder(path, d, error))
        return result;
    TrackTags tags;
    fillTags(d.ctx.fmt, d.audioIdx, path, false, tags);
    const double totalFrames = tags.duration * d.outRate;
    std::vector<double> peaks(std::size_t(buckets) * 2, 0.0);
    std::size_t framePos = 0;
    const int ch = d.outChannels;
    decodeLoop(d, 0.0, nullptr, [&](const float *pcm, int frames) {
        for (int f = 0; f < frames; ++f, ++framePos) {
            std::size_t bucket = totalFrames > 0
                ? std::size_t(double(framePos) * buckets / totalFrames) : 0;
            if (bucket >= std::size_t(buckets))
                bucket = std::size_t(buckets) - 1;
            const float l = pcm[std::size_t(f) * ch];
            const float r = ch > 1 ? pcm[std::size_t(f) * ch + 1] : l;
            double &pl = peaks[bucket * 2];
            double &pr = peaks[bucket * 2 + 1];
            pl = (std::max)(pl, double(std::fabs(l)));
            pr = (std::max)(pr, double(std::fabs(r)));
        }
        return true;
    });
    result.reserve(peaks.size());
    for (double v : peaks)
        result.push_back(std::clamp(v, 0.0, 1.0));
    return result;
}

FfmpegDecoder::~FfmpegDecoder()
{
    stop();
    ffload::release(static_cast<ffload::UseGuard *>(m_ffGuard));
    m_ffGuard = nullptr;
}

bool FfmpegDecoder::open(const std::wstring &path, std::wstring &error)
{
    stop();
    if (!m_ffGuard)
        m_ffGuard = ffload::acquire(); // 持有到析构，播放期间不卸载
    if (!m_ffGuard) {
        error = L"FFmpeg DLL 缺失，无法播放此格式：" + text::fileName(path);
        return false;
    }
    FormatCtx ctx;
    int audioIdx = -1;
    if (!openInput(path, ctx, audioIdx)) {
        error = L"FFmpeg 无法打开文件：" + text::fileName(path);
        return false;
    }
    m_path = path;
    m_tags = TrackTags{};
    fillTags(ctx.fmt, audioIdx, path, true, m_tags);
    m_srcChannels = m_tags.channels;
    m_channels = m_srcChannels == 1 ? 1 : 2;
    m_sampleRate = outputSampleRate(m_tags.sampleRate);
    m_duration = m_tags.duration;
    return true;
}

void FfmpegDecoder::start(double startPos, PcmCallback onPcm,
                          FinishedCallback onFinished)
{
    stop();
    m_stop.store(false);
    m_running.store(true);
    m_thread = std::thread(&FfmpegDecoder::threadMain, this, startPos,
                           std::move(onPcm), std::move(onFinished));
}

void FfmpegDecoder::stop()
{
    m_stop.store(true);
    if (m_thread.joinable())
        m_thread.join();
    m_running.store(false);
}

void FfmpegDecoder::threadMain(double startPos, PcmCallback onPcm,
                               FinishedCallback onFinished)
{
    DecoderCore d;
    std::wstring error;
    bool finishedNaturally = false;
    if (openDecoder(m_path, d, error)) {
        finishedNaturally = decodeLoop(d, startPos, &m_stop, onPcm);
    }
    m_running.store(false);
    if (finishedNaturally && !m_stop.load() && onFinished)
        onFinished();
}


// ---------------------------------------------------------------------------
// VideoDecoder：视频流软解 -> BGRA 最新帧（歌词区呈现）
// ---------------------------------------------------------------------------
namespace {

inline std::uint8_t clampByte(int v)
{
    return static_cast<std::uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// YUV -> BGRA（BT.601，limited/full 按格式名 j 前缀区分），
// 最近邻降采样到 maxW。支持常见软解输出格式，其余返回 false。
bool frameToBgra(AVFrame *f, VideoFrame &out, int maxW)
{
    const int sw = f->width, sh = f->height;
    if (sw <= 0 || sh <= 0)
        return false;
    const int dw = sw > maxW ? maxW : sw;
    const int dh = sw > maxW ? std::max(1, sh * maxW / sw) : sh;
    out.width = dw;
    out.height = dh;
    out.bgra.assign(std::size_t(dw) * dh * 4, 255);
    const AVPixelFormat fmt = static_cast<AVPixelFormat>(f->format);
    const bool full = fmt == AV_PIX_FMT_YUVJ420P
        || fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUVJ444P;
    auto putYuv = [&](int dx, int dy, int y, int u, int v) {
        int yy, uu, vv;
        if (full) {
            yy = y; uu = u - 128; vv = v - 128;
            const int r = yy + ((359 * vv) >> 8);
            const int g = yy - ((88 * uu + 183 * vv) >> 8);
            const int b = yy + ((454 * uu) >> 8);
            std::uint8_t *px = &out.bgra[(std::size_t(dy) * dw + dx) * 4];
            px[0] = clampByte(b); px[1] = clampByte(g); px[2] = clampByte(r);
        } else {
            yy = std::max(0, y - 16) * 76309 >> 16; // 255/219 定点
            uu = u - 128; vv = v - 128;
            const int r = yy + ((104597 * vv) >> 16);
            const int g = yy - ((25675 * uu + 53279 * vv) >> 16);
            const int b = yy + ((132252 * uu) >> 16);
            std::uint8_t *px = &out.bgra[(std::size_t(dy) * dw + dx) * 4];
            px[0] = clampByte(b); px[1] = clampByte(g); px[2] = clampByte(r);
        }
    };
    for (int dy = 0; dy < dh; ++dy) {
        const int sy = dy * sh / dh;
        for (int dx = 0; dx < dw; ++dx) {
            const int sx = dx * sw / dw;
            std::uint8_t *px = &out.bgra[(std::size_t(dy) * dw + dx) * 4];
            switch (fmt) {
            case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P:
                putYuv(dx, dy, f->data[0][sy * f->linesize[0] + sx],
                       f->data[1][(sy / 2) * f->linesize[1] + sx / 2],
                       f->data[2][(sy / 2) * f->linesize[2] + sx / 2]);
                break;
            case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P:
                putYuv(dx, dy, f->data[0][sy * f->linesize[0] + sx],
                       f->data[1][sy * f->linesize[1] + sx / 2],
                       f->data[2][sy * f->linesize[2] + sx / 2]);
                break;
            case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P:
                putYuv(dx, dy, f->data[0][sy * f->linesize[0] + sx],
                       f->data[1][sy * f->linesize[1] + sx],
                       f->data[2][sy * f->linesize[2] + sx]);
                break;
            case AV_PIX_FMT_NV12: case AV_PIX_FMT_NV21: {
                const std::uint8_t *uv = f->data[1]
                    + (sy / 2) * f->linesize[1] + (sx / 2) * 2;
                const int u = fmt == AV_PIX_FMT_NV12 ? uv[0] : uv[1];
                const int v = fmt == AV_PIX_FMT_NV12 ? uv[1] : uv[0];
                putYuv(dx, dy, f->data[0][sy * f->linesize[0] + sx], u, v);
                break;
            }
            case AV_PIX_FMT_GRAY8: {
                const std::uint8_t y = f->data[0][sy * f->linesize[0] + sx];
                px[0] = px[1] = px[2] = y;
                break;
            }
            case AV_PIX_FMT_BGRA: case AV_PIX_FMT_BGR0: {
                const std::uint8_t *src = f->data[0] + sy * f->linesize[0] + sx * 4;
                px[0] = src[0]; px[1] = src[1]; px[2] = src[2];
                break;
            }
            case AV_PIX_FMT_RGBA: case AV_PIX_FMT_RGB0: {
                const std::uint8_t *src = f->data[0] + sy * f->linesize[0] + sx * 4;
                px[0] = src[2]; px[1] = src[1]; px[2] = src[0];
                break;
            }
            case AV_PIX_FMT_BGR24: {
                const std::uint8_t *src = f->data[0] + sy * f->linesize[0] + sx * 3;
                px[0] = src[0]; px[1] = src[1]; px[2] = src[2];
                break;
            }
            case AV_PIX_FMT_RGB24: {
                const std::uint8_t *src = f->data[0] + sy * f->linesize[0] + sx * 3;
                px[0] = src[2]; px[1] = src[1]; px[2] = src[0];
                break;
            }
            default:
                return false;
            }
        }
    }
    return true;
}

} // namespace

VideoDecoder::~VideoDecoder()
{
    stop();
    ffload::release(static_cast<ffload::UseGuard *>(m_ffGuard));
    m_ffGuard = nullptr;
}

bool VideoDecoder::start(const std::wstring &path)
{
    stop();
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        m_latest = VideoFrame{};
    }
    m_hasVideo.store(false);
    if (path.empty() || !ffmpeg::available())
        return false;
    if (!m_ffGuard)
        m_ffGuard = ffload::acquire();
    if (!m_ffGuard)
        return false;
    m_stop.store(false);
    m_targetPos.store(0.0);
    m_thread = std::thread(&VideoDecoder::threadMain, this, path);
    return true;
}

void VideoDecoder::stop()
{
    m_stop.store(true);
    if (m_thread.joinable())
        m_thread.join();
    m_hasVideo.store(false);
}

bool VideoDecoder::takeFrameIfNewer(double lastPts, VideoFrame &out)
{
    std::lock_guard<std::mutex> lock(m_frameMutex);
    if (m_latest.empty() || m_latest.pts <= lastPts)
        return false;
    out = m_latest; // 拷贝一份，UI 建位图期间线程可继续写下一帧
    return true;
}

void VideoDecoder::threadMain(std::wstring path)
{
    FormatCtx ctx;
    const std::string utf8 = text::wideToUtf8(path);
    if (avformat_open_input(&ctx.fmt, utf8.c_str(), nullptr, nullptr) < 0)
        return;
    if (avformat_find_stream_info(ctx.fmt, nullptr) < 0)
        return;
    int videoIdx = -1;
    for (unsigned i = 0; i < ctx.fmt->nb_streams; ++i) {
        AVStream *st = ctx.fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO
            && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)
            && st->codecpar->width > 0) {
            videoIdx = int(i);
            break;
        }
    }
    if (videoIdx < 0)
        return; // 纯音频：无画面
    AVStream *video = ctx.fmt->streams[videoIdx];
    const AVCodec *dec = avcodec_find_decoder(video->codecpar->codec_id);
    if (!dec)
        return;
    AVCodecContext *codec = avcodec_alloc_context3(dec);
    if (!codec
        || avcodec_parameters_to_context(codec, video->codecpar) < 0) {
        if (codec)
            avcodec_free_context(&codec);
        return;
    }
    codec->thread_count = 2; // 软解限 2 线程，省 CPU/内存
    if (avcodec_open2(codec, dec, nullptr) < 0) {
        avcodec_free_context(&codec);
        return;
    }
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    if (!pkt || !frame) {
        if (pkt) av_packet_free(&pkt);
        if (frame) av_frame_free(&frame);
        avcodec_free_context(&codec);
        return;
    }
    m_hasVideo.store(true);
    const double tb = av_q2d(video->time_base);
    double lastTarget = -1.0;
    bool eof = false;
    while (!m_stop.load()) {
        const double target = m_targetPos.load();
        // seek 检测：目标位置与上次相差 >1.5s（拖进度/切歌回零）
        if (lastTarget >= 0.0 && std::abs(target - lastTarget) > 1.5) {
            const std::int64_t ts = std::int64_t(target / tb);
            avformat_seek_file(ctx.fmt, videoIdx, INT64_MIN, ts, ts,
                               AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(codec);
            eof = false;
        }
        lastTarget = target;
        if (eof) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        const int readRet = av_read_frame(ctx.fmt, pkt);
        if (readRet < 0) {
            eof = true;
            avcodec_send_packet(codec, nullptr);
        } else if (pkt->stream_index != videoIdx) {
            av_packet_unref(pkt);
            continue;
        } else {
            avcodec_send_packet(codec, pkt);
            av_packet_unref(pkt);
        }
        for (;;) {
            if (m_stop.load())
                break;
            const int recvRet = avcodec_receive_frame(codec, frame);
            if (recvRet == AVERROR(EAGAIN) || recvRet == AVERROR_EOF)
                break;
            if (recvRet < 0)
                break;
            const double pts = frame->best_effort_timestamp == AV_NOPTS_VALUE
                ? target
                : double(frame->best_effort_timestamp) * tb;
            const double now = m_targetPos.load();
            if (pts < now - 0.6) { // 落后太多：丢帧追赶
                av_frame_unref(frame);
                continue;
            }
            // 超前：等播放位置追上来（暂停时停在当前帧）
            while (!m_stop.load() && pts > m_targetPos.load() + 0.25) {
                if (std::abs(m_targetPos.load() - lastTarget) > 1.5)
                    break; // seek 了，外层处理
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (std::abs(m_targetPos.load() - lastTarget) > 1.5) {
                av_frame_unref(frame);
                break;
            }
            VideoFrame vf;
            vf.pts = pts;
            if (frameToBgra(frame, vf, 1280)) {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                m_latest = std::move(vf);
            }
            av_frame_unref(frame);
        }
    }
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&codec);
    m_hasVideo.store(false);
}
