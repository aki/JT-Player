#include "audio/FfmpegDecoder.h"

// FFmpeg 四 DLL 必须 delay-load：只播 MP3/FLAC 时不加载 93MB 的
// avcodec，启动与内存基线才压得住。CMake 里也有 /DELAYLOAD 选项，
// 但 W3 产物实测导入表里 FFmpeg 仍是普通导入（只有 bass_fx 生效），
// 故在引用 FFmpeg 符号的本文件再用 pragma 钉死一遍（MSVC 专有，
// 链接 delayimp.lib 已在 CMake 里）。
#if defined(_MSC_VER)
#pragma comment(linker, "/DELAYLOAD:avcodec-62.dll")
#pragma comment(linker, "/DELAYLOAD:avformat-62.dll")
#pragma comment(linker, "/DELAYLOAD:avutil-60.dll")
#pragma comment(linker, "/DELAYLOAD:swresample-6.dll")
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <map>
#include <utility>

#include "audio/FormatRoute.h"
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

bool fileExists(const std::wstring &path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES
        && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring toUpperW(std::wstring s)
{
    for (wchar_t &c : s)
        c = static_cast<wchar_t>(std::towupper(c));
    return s;
}

} // namespace

bool ffmpeg::available()
{
    static const bool ok = [] {
        const std::wstring dir = exeDir();
        if (dir.empty())
            return false;
        for (const wchar_t *name : kFfmpegDlls) {
            if (!fileExists(dir + L'\\' + name))
                return false;
        }
        return true;
    }();
    return ok;
}

namespace {

void ensureQuietLog()
{
    static const bool once = [] {
        av_log_set_level(AV_LOG_QUIET);
        return true;
    }();
    (void)once;
}

struct FormatCtx {
    AVFormatContext *fmt = nullptr;
    ~FormatCtx()
    {
        if (fmt)
            avformat_close_input(&fmt);
    }
};

bool openInput(const std::wstring &path, FormatCtx &ctx, int &audioIdx)
{
    ensureQuietLog();
    const std::string utf8 = text::wideToUtf8(path);
    if (avformat_open_input(&ctx.fmt, utf8.c_str(), nullptr, nullptr) < 0)
        return false;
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
                && s->attached_pic.size <= 16 * 1024 * 1024) {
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
    if (!available())
        return false;
    FormatCtx ctx;
    int audioIdx = -1;
    if (!openInput(path, ctx, audioIdx))
        return false;
    out = TrackTags{};
    fillTags(ctx.fmt, audioIdx, path, wantCover, out);
    return true;
}

std::vector<double> ffmpeg::scanPeaks(const std::wstring &path, int buckets)
{
    std::vector<double> result;
    if (!available() || buckets <= 0)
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
}

bool FfmpegDecoder::open(const std::wstring &path, std::wstring &error)
{
    stop();
    if (!ffmpeg::available()) {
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
