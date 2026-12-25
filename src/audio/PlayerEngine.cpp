#include "audio/PlayerEngine.h"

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
#include <thread>
#include <utility>

#include "audio/FormatRoute.h"
#include "platform/Text.h"
#include "visual/VisualMath.h"

#include "bass.h"
#include "bass_fx.h"

namespace {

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
        buf.resize(buf.size() * 2);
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

std::int64_t fileSizeOf(const std::wstring &path)
{
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        return 0;
    return (std::int64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

} // namespace

PlayerEngine::PlayerEngine()
{
    // 播放线程启动后先 initOnThread（BASS 初始化也在播放线程），
    // 之后才消费命令队列，UI 线程构造不阻塞。
    m_thread = std::thread([this] { playbackLoop(); });
}

PlayerEngine::~PlayerEngine()
{
    m_queue.close(); // 排空已入队命令后播放线程自行退出
    if (m_thread.joinable())
        m_thread.join();
}

void PlayerEngine::enqueue(Command cmd)
{
    cmd.id = cmd.id ? cmd.id : m_nextId.fetch_add(1);
    ++m_enqueuedSeq;
    if (!m_queue.push(std::move(cmd)))
        ++m_completedSeq; // 已关闭：不让 flush 永久等待
}

std::uint64_t PlayerEngine::openPath(const std::wstring &path, bool autoplay)
{
    Command cmd;
    cmd.kind = Command::Kind::OpenPath;
    cmd.id = m_nextId.fetch_add(1);
    cmd.path = path;
    cmd.flag = autoplay;
    { // 乐观快照：标题/路径立即跟随，打开结果以事件为准修正
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.state = State::Loading;
        m_snapshot.currentPath = path;
        m_snapshot.fileName = text::fileName(path);
        m_snapshot.position = 0.0;
        m_snapshot.error.clear();
    }
    const std::uint64_t id = cmd.id;
    enqueue(std::move(cmd));
    return id;
}

std::uint64_t PlayerEngine::openUrl(const std::wstring &url,
                                    const std::wstring &title,
                                    const std::wstring &artist,
                                    const std::wstring &album,
                                    int durationSec)
{
    Command cmd;
    cmd.kind = Command::Kind::OpenUrl;
    cmd.id = m_nextId.fetch_add(1);
    const std::uint64_t id = cmd.id;
    cmd.path = url;
    cmd.title = title;
    cmd.artist = artist;
    cmd.album = album;
    cmd.intValue = durationSec;
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.state = State::Loading;
        m_snapshot.currentPath = url;
        m_snapshot.fileName = title;
        m_snapshot.title = title;
        m_snapshot.artist = artist;
        m_snapshot.album = album;
        m_snapshot.duration = durationSec > 0 ? durationSec : 0.0;
        m_snapshot.position = 0.0;
        m_snapshot.error.clear();
    }
    enqueue(std::move(cmd));
    return id;
}

void PlayerEngine::setCoverData(std::vector<std::uint8_t> data)
{
    Command cmd;
    cmd.kind = Command::Kind::SetCover;
    cmd.cover = std::move(data);
    enqueue(std::move(cmd));
}
void PlayerEngine::play()
{
    Command cmd; cmd.kind = Command::Kind::Play; enqueue(std::move(cmd));
}
void PlayerEngine::pause()
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        if (m_snapshot.state == State::Playing)
            m_snapshot.state = State::Paused;
    }
    Command cmd; cmd.kind = Command::Kind::Pause; enqueue(std::move(cmd));
}
void PlayerEngine::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.state = State::Stopped;
        m_snapshot.position = 0.0;
    }
    Command cmd; cmd.kind = Command::Kind::Stop; enqueue(std::move(cmd));
}
void PlayerEngine::seek(double seconds)
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        const double dur = m_snapshot.duration;
        m_snapshot.position =
            dur > 0 ? std::clamp(seconds, 0.0, dur) : std::max(0.0, seconds);
    }
    Command cmd; cmd.kind = Command::Kind::Seek;
    cmd.doubleValue = seconds; enqueue(std::move(cmd));
}
void PlayerEngine::setEqState(
    bool enabled, int presetIndex,
    const std::array<double, eq::kBandCount> &gains)
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.eqEnabled = enabled;
        m_snapshot.eqPreset = presetIndex;
        for (int i = 0; i < eq::kBandCount; ++i)
            m_snapshot.eqGains[size_t(i)] = eq::clampGain(gains[size_t(i)]);
    }
    Command cmd; cmd.kind = Command::Kind::SetEqState;
    cmd.flag = enabled; cmd.intValue = presetIndex; cmd.gains = gains;
    enqueue(std::move(cmd));
}


void PlayerEngine::tickOnThread()
{
    std::vector<PendingEvent> events;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        events.swap(m_pendingEvents);
    }
    Events handlers;
    {
        std::lock_guard<std::mutex> lock(m_eventsMutex);
        handlers = m_events;
    }
    for (const PendingEvent &event : events) {
        switch (event.kind) {
        case PendingEvent::Kind::State:
            if (handlers.onStateChanged) handlers.onStateChanged();
            break;
        case PendingEvent::Kind::File:
            if (handlers.onFileChanged) handlers.onFileChanged();
            break;
        case PendingEvent::Kind::Position:
            if (handlers.onPositionChanged) handlers.onPositionChanged();
            break;
        case PendingEvent::Kind::Volume:
            if (handlers.onVolumeChanged) handlers.onVolumeChanged();
            break;
        case PendingEvent::Kind::Error:
            if (handlers.onErrorChanged) handlers.onErrorChanged();
            break;
        case PendingEvent::Kind::Finished:
            if (handlers.onPlaybackFinished) handlers.onPlaybackFinished();
            break;
        case PendingEvent::Kind::Eq:
            if (handlers.onEqChanged) handlers.onEqChanged();
            break;
        case PendingEvent::Kind::OpenFinished:
            if (handlers.onOpenFinished)
                handlers.onOpenFinished(event.id, event.ok);
            break;
        }
    }
}

bool PlayerEngine::flushCommands(int timeoutMs)
{
    const std::uint64_t target = m_enqueuedSeq.load();
    std::unique_lock<std::mutex> lock(m_flushMutex);
    return m_flushCv.wait_for(
        lock, std::chrono::milliseconds(timeoutMs),
        [this, target] { return m_completedSeq.load() >= target; });
}

void PlayerEngine::queueEvent(PendingEvent::Kind kind, std::uint64_t id,
                              bool ok)
{
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    // 位置事件约 20Hz：与上一条同类则合并，UI 忙时不积压
    if (kind == PendingEvent::Kind::Position && !m_pendingEvents.empty()
        && m_pendingEvents.back().kind == kind)
        return;
    m_pendingEvents.push_back(PendingEvent{kind, id, ok});
}

void PlayerEngine::publishSnapshot(bool includeCover)
{
    Snapshot next;
    next.state = m_state;
    next.fileName = m_fileName;
    next.currentPath = m_currentPath;
    next.position = m_position;
    next.duration = m_duration;
    next.volume = m_volume;
    next.error = m_error;
    next.flacPluginLoaded = m_flacPlugin != 0;
    next.bassReady = m_bassReady;
    next.sampleRate = m_sampleRate;
    next.channels = m_channels;
    next.bitrateKbps = m_bitrateKbps;
    next.formatName = m_formatName;
    next.lossless = m_lossless;
    next.coverPath = m_coverPath;
    next.bitDepth = m_bitDepth;
    next.title = m_tags.title;
    next.artist = m_tags.artist;
    next.album = m_tags.album;
    next.codecName = m_tags.codecName;
    next.embeddedLyrics = m_tags.lyrics;
    next.usingFfmpeg = m_usingFfmpeg;
    next.eqEnabled = m_eqEnabled;
    next.eqPreset = m_eqPreset;
    next.eqGains = m_eqGains;
    next.eqAvailable = m_eqAvailable;
    next.levels = levelsOnThread();
    next.fft.assign(512, 0.0f);
    const unsigned long stream = m_stream.load();
    if (stream && m_state == State::Playing)
        BASS_ChannelGetData(stream, next.fft.data(), BASS_DATA_FFT1024);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    // 保留 UI 乐观写入的音量/EQ 目标值若播放线程尚未执行对应命令：
    // 命令按序执行，publish 只发生在命令后，故此处以线程值为准即可；
    // 但周期 publish 可能赶在音量命令前——保留较新的乐观值由命令
    // 执行后的 publish 覆盖，中间一帧回跳可接受性差，故合并：
    if (m_queue.size() > 0) {
        next.volume = m_snapshot.volume;
        next.eqEnabled = m_snapshot.eqEnabled;
        next.eqPreset = m_snapshot.eqPreset;
        next.eqGains = m_snapshot.eqGains;
    }
    m_snapshot = std::move(next);
    if (includeCover)
        m_coverData = m_tags.coverData;
}

void PlayerEngine::playbackLoop()
{
    initOnThread();
    publishSnapshot(true);
    for (;;) {
        std::optional<Command> cmd =
            m_queue.popWait(std::chrono::milliseconds(50));
        if (cmd) {
            executeOnThread(*cmd);
            publishSnapshot(cmd->kind == Command::Kind::OpenPath
                            || cmd->kind == Command::Kind::OpenUrl
                            || cmd->kind == Command::Kind::SetCover);
            ++m_completedSeq;
            {
                std::lock_guard<std::mutex> lock(m_flushMutex);
            }
            m_flushCv.notify_all();
            continue;
        }
        if (m_queue.closed())
            break;
        tickOnThread(); // 结束检测/pending seek/位置
        publishSnapshot(false);
    }
    shutdownOnThread();
}

void PlayerEngine::executeOnThread(const Command &cmd)
{
    switch (cmd.kind) {
    case Command::Kind::OpenPath: {
        const bool ok = openPathOnThread(cmd.path, cmd.flag);
        queueEvent(PendingEvent::Kind::OpenFinished, cmd.id, ok);
        break;
    }
    case Command::Kind::OpenUrl: {
        const bool ok = openUrlOnThread(cmd.path, cmd.title, cmd.artist,
                                        cmd.album, cmd.intValue);
        queueEvent(PendingEvent::Kind::OpenFinished, cmd.id, ok);
        break;
    }
    case Command::Kind::SetCover:
        m_tags.coverData = cmd.cover;
        break;
    case Command::Kind::Play: playImpl(); break;
    case Command::Kind::Pause: pauseImpl(); break;
    case Command::Kind::Toggle:
        if (m_state == State::Playing) pauseImpl(); else playImpl();
        break;
    case Command::Kind::Stop: stopImpl(); break;
    case Command::Kind::Seek: seekImpl(cmd.doubleValue); break;
    case Command::Kind::SetVolume: {
        const double v = std::clamp(cmd.doubleValue, 0.0, 1.0);
        if (std::fabs(m_volume - v) >= 1e-9) {
            m_volume = v;
            const unsigned long stream = m_stream.load();
            if (stream)
                BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, float(v));
            queueEvent(PendingEvent::Kind::Volume);
        }
        break;
    }
    case Command::Kind::SetEqEnabled:
        if (m_eqEnabled != cmd.flag) {
            m_eqEnabled = cmd.flag;
            applyEq();
            queueEvent(PendingEvent::Kind::Eq);
        }
        break;
    case Command::Kind::SetEqPreset: {
        const auto &table = eq::presets();
        if (cmd.intValue >= 0 && cmd.intValue < int(table.size())) {
            m_eqPreset = cmd.intValue;
            if (cmd.intValue != eq::customPresetIndex())
                m_eqGains = table[size_t(cmd.intValue)].gains;
            m_eqEnabled = true;
            applyEq();
            queueEvent(PendingEvent::Kind::Eq);
        }
        break;
    }
    case Command::Kind::SetEqGain:
        if (cmd.intValue >= 0 && cmd.intValue < eq::kBandCount) {
            m_eqGains[size_t(cmd.intValue)] = eq::clampGain(cmd.doubleValue);
            m_eqPreset = eq::customPresetIndex();
            m_eqEnabled = true;
            applyEq();
            queueEvent(PendingEvent::Kind::Eq);
        }
        break;
    case Command::Kind::SetEqState: {
        m_eqEnabled = cmd.flag;
        const auto &table = eq::presets();
        m_eqPreset = (cmd.intValue >= 0
                      && cmd.intValue < int(table.size()))
            ? cmd.intValue : 0;
        for (int i = 0; i < eq::kBandCount; ++i)
            m_eqGains[size_t(i)] = eq::clampGain(cmd.gains[size_t(i)]);
        applyEq();
        queueEvent(PendingEvent::Kind::Eq);
        break;
    }
    case Command::Kind::ToggleVocal:
        if (m_eqEnabled && m_eqPreset == eq::vocalPresetIndex()) {
            m_eqEnabled = false;
            applyEq();
            queueEvent(PendingEvent::Kind::Eq);
        } else {
            Command preset;
            preset.kind = Command::Kind::SetEqPreset;
            preset.intValue = eq::vocalPresetIndex();
            executeOnThread(preset);
        }
        break;
    case Command::Kind::Barrier:
        break;
    }
}

void PlayerEngine::initOnThread()
{
    m_eqAvailable = fileExists(exeDir() + L"\\bass_fx.dll");
    // 无音频设备（CI runner / 远程桌面无声卡）时回退 BASS 的
    // no-sound 设备（device 0）：静音播放，但打开文件、标签/封面/
    // 歌词/波形链路照常走，不再整机 ERROR。
    if (BASS_Init(-1, 44100, 0, nullptr, nullptr)
        || BASS_Init(0, 44100, 0, nullptr, nullptr)) {
        m_bassReady = true;
        const std::wstring pluginPath = exeDir() + L"\\bassflac.dll";
        m_flacPlugin = BASS_PluginLoad(pluginPath.c_str(), BASS_UNICODE);
    } else {
        setError(L"BASS 初始化失败，错误码 "
                 + std::to_wstring(BASS_ErrorGetCode())
                 + L"（无可用音频设备？）");
        m_state = State::Error;
    }
}

void PlayerEngine::shutdownOnThread()
{
    releaseStream();
    if (m_flacPlugin)
        BASS_PluginFree(m_flacPlugin);
    if (m_bassReady)
        BASS_Free();
}

std::vector<std::wstring> PlayerEngine::supportedExtensions()
{
    return formatroute::supportedExtensions();
}

bool PlayerEngine::isSupportedFile(const std::wstring &path)
{
    return formatroute::isSupportedFile(path);
}

void PlayerEngine::applyTagsAndTelemetry(const std::wstring &path)
{
    // 标签先行：标题/歌手/专辑/内嵌封面/时长/码率（FFmpeg 缺失时全空走兜底）
    m_tags = TrackTags{};
    ffmpeg::readTags(path, m_tags, true);
    const std::wstring ext = text::extensionLower(path);
    m_formatName = toUpperW(ext);
    m_lossless = m_tags.lossless || formatroute::isLosslessExtension(ext);
    m_sampleRate = m_tags.sampleRate;
    m_channels = m_tags.channels;
    m_bitDepth = m_tags.bitDepth;
    m_duration = m_tags.duration;
    m_bitrateKbps = m_tags.bitrateKbps;
    if (m_bitrateKbps <= 0 && m_duration > 0)
        m_bitrateKbps = int(fileSizeOf(path) * 8.0 / m_duration / 1000.0);
    // 封面文件兜底：同名图片，其次同目录 cover/folder/front
    m_coverPath.clear();
    const std::wstring dir = text::dirName(path);
    const std::wstring base = text::baseName(path);
    const std::wstring names[] = {
        base + L".jpg", base + L".png",
        L"cover.jpg",   L"cover.png",
        L"folder.jpg",  L"folder.png",
        L"front.jpg",   L"front.png",
    };
    for (const std::wstring &name : names) {
        const std::wstring cand = text::joinPath(dir, name);
        if (fileExists(cand)) {
            m_coverPath = cand;
            break;
        }
    }
}

bool PlayerEngine::openBass(const std::wstring &path)
{
    const HSTREAM stream = BASS_StreamCreateFile(
        FALSE, path.c_str(), 0, 0, BASS_UNICODE | BASS_SAMPLE_FLOAT);
    if (!stream)
        return false;
    m_stream.store(stream);
    m_usingFfmpeg = false;
    const QWORD len = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    if (len != static_cast<QWORD>(-1)) {
        const double dur = BASS_ChannelBytes2Seconds(stream, len);
        if (dur > 0)
            m_duration = dur;
    }
    BASS_CHANNELINFO info = {};
    if (BASS_ChannelGetInfo(stream, &info)) {
        if (info.freq > 0)
            m_sampleRate = int(info.freq);
        if (info.chans > 0)
            m_channels = int(info.chans);
        const DWORD res = info.origres & ~static_cast<DWORD>(BASS_ORIGRES_FLOAT);
        if (res > 0 && res <= 64)
            m_bitDepth = int(res);
    }
    if (m_bitrateKbps <= 0 && m_duration > 0)
        m_bitrateKbps = int(fileSizeOf(path) * 8.0 / m_duration / 1000.0);
    return true;
}

bool PlayerEngine::startFfmpegStream(double startPos)
{
    if (!m_decoder)
        return false;
    const unsigned gen = ++m_ffGeneration;
    const HSTREAM stream = BASS_StreamCreate(
        DWORD(m_decoder->sampleRate()), DWORD(m_decoder->channels()),
        BASS_SAMPLE_FLOAT, STREAMPROC_PUSH, nullptr);
    if (!stream)
        return false;
    m_stream.store(stream);
    m_ffBasePos = startPos;
    applyEq(); // FFmpeg push stream 同样挂 EQ
    m_ffNeedsRestart = false;
    BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, float(m_volume));
    BASS_ChannelSetSync(stream, BASS_SYNC_END, 0,
                        &PlayerEngine::endSyncProc, this);
    const int rate = m_decoder->sampleRate();
    const int chans = m_decoder->channels();
    // 解码线程回调：PCM 写入 push stream；缓冲超过约 2 秒时节流等待消费，
    // 暂停时缓冲不排空，线程在此阻塞（stop/seek 通过 generation 中止）。
    m_decoder->start(
        startPos,
        [this, stream, gen, rate, chans](const float *pcm, int frames) {
            const DWORD bytes = DWORD(frames * chans * sizeof(float));
            while (gen == m_ffGeneration.load()) {
                const DWORD avail = BASS_ChannelGetData(
                    stream, nullptr, BASS_DATA_AVAILABLE);
                if (avail == DWORD(-1)
                    || avail < DWORD(rate * chans * sizeof(float) * 2))
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (gen != m_ffGeneration.load())
                return false;
            return BASS_StreamPutData(stream, pcm, bytes) != DWORD(-1);
        },
        [this, stream, gen] {
            if (gen == m_ffGeneration.load())
                BASS_StreamPutData(stream, nullptr, BASS_STREAMPROC_END);
        });
    return true;
}

bool PlayerEngine::openFfmpeg(const std::wstring &path, std::wstring &error)
{
    auto decoder = std::make_unique<FfmpegDecoder>();
    if (!decoder->open(path, error))
        return false;
    m_decoder = std::move(decoder);
    m_usingFfmpeg = true;
    if (m_decoder->duration() > 0)
        m_duration = m_decoder->duration();
    if (m_sampleRate <= 0)
        m_sampleRate = m_decoder->sampleRate();
    if (m_channels <= 0)
        m_channels = m_decoder->channels();
    // 标签已在 applyTagsAndTelemetry 读过；此处补 decoder 探到的封面（同源）
    if (m_tags.coverData.empty())
        m_tags.coverData = m_decoder->tags().coverData;
    return startFfmpegStream(0.0);
}

bool PlayerEngine::openPathOnThread(const std::wstring &path, bool autoplay)
{
    if (!m_bassReady) {
        setError(L"音频引擎未就绪：" + m_error);
        setState(State::Error);
        return false;
    }
    releaseStream();
    m_currentPath = path;
    m_fileName = text::fileName(path);
    m_position = 0.0;
    applyTagsAndTelemetry(path);

    const auto route = formatroute::routeForPath(path);
    bool ok = false;
    std::wstring ffError;
    if (route == formatroute::Route::FfmpegOnly) {
        ok = openFfmpeg(path, ffError);
    } else {
        ok = openBass(path);
        if (!ok) // BASS 播不了（损坏/伪装扩展名等）回退 FFmpeg
            ok = openFfmpeg(path, ffError);
    }
    const unsigned long stream = m_stream.load();
    if (!ok) {
        setError(ffError.empty()
                     ? L"无法打开文件（BASS 错误码 "
                           + std::to_wstring(BASS_ErrorGetCode()) + L"）："
                           + m_fileName
                     : ffError);
        setState(State::Error);
        queueEvent(PendingEvent::Kind::File);
        return false;
    }
    if (!m_usingFfmpeg) {
        BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, float(m_volume));
        BASS_ChannelSetSync(stream, BASS_SYNC_END, 0,
                            &PlayerEngine::endSyncProc, this);
    }
    if (!m_usingFfmpeg)
        ffmpeg::releaseIfIdle(); // BASS 原生播放：标签读完即卸载 FFmpeg
    applyEq(); // 切歌自动重挂 EQ（BASS 原生链）
    setError(std::wstring());
    queueEvent(PendingEvent::Kind::File);
    queueEvent(PendingEvent::Kind::Position);
    if (autoplay) {
        playImpl();
    } else {
        setState(State::Paused);
    }
    return true;
}

bool PlayerEngine::openUrlOnThread(const std::wstring &url,
                           const std::wstring &title,
                           const std::wstring &artist,
                           const std::wstring &album, int durationSec)
{
    if (!m_bassReady) {
        setError(L"音频引擎未就绪：" + m_error);
        setState(State::Error);
        return false;
    }
    if (url.rfind(L"http://", 0) != 0 && url.rfind(L"https://", 0) != 0) {
        setError(L"在线试听链接无效");
        setState(State::Error);
        return false;
    }
    releaseStream();
    m_currentPath = url;
    m_fileName = title;
    m_position = 0.0;
    m_tags = TrackTags{};
    m_tags.title = title;
    m_tags.artist = artist;
    m_tags.album = album;
    m_coverPath.clear();
    m_duration = durationSec > 0 ? durationSec : 0.0;
    m_bitrateKbps = 0;
    m_sampleRate = 0;
    m_channels = 0;
    m_bitDepth = 0;
    // 格式名从直链扩展名猜（去 query），猜不出留空
    {
        std::wstring path = url;
        const std::size_t q = path.find(L'?');
        if (q != std::wstring::npos)
            path.resize(q);
        m_formatName = toUpperW(text::extensionLower(path));
        m_lossless = m_formatName == L"FLAC" || m_formatName == L"WAV" ||
                     m_formatName == L"APE";
    }
    // 不能带 BASS_STREAM_BLOCK：BASS 文档明确该模式不可 seek，
    // 试听拖进度会静默失败。无此标志时整首边下边播并保留在内存，
    // 已下载范围可直接 seek，未下载到的位置由 pending seek 等待落位。
    // 阻塞到拿到足够数据/失败为止（在播放线程执行，不卡 UI；
    // 失败返回 false 经 onOpenFinished 供上层降音质重试）。
    const HSTREAM stream = BASS_StreamCreateURL(
        url.c_str(), 0,
        // 不带 BASS_STREAM_STATUS：该标志要求 DOWNLOADPROC 接收
        // 服务器状态，这里不用状态回调，传空 proc 有被调用的风险
        BASS_UNICODE | BASS_SAMPLE_FLOAT,
        nullptr, nullptr);
    if (!stream) {
        setError(L"在线试听打开失败（BASS 错误码 " +
                 std::to_wstring(BASS_ErrorGetCode()) + L"）");
        setState(State::Error);
        queueEvent(PendingEvent::Kind::File);
        return false;
    }
    m_stream.store(stream);
    m_usingFfmpeg = false;
    m_urlStream = true;
    const QWORD len = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    if (len != static_cast<QWORD>(-1)) {
        const double dur = BASS_ChannelBytes2Seconds(stream, len);
        if (dur > 0)
            m_duration = dur;
    }
    BASS_CHANNELINFO info = {};
    if (BASS_ChannelGetInfo(stream, &info)) {
        if (info.freq > 0)
            m_sampleRate = int(info.freq);
        if (info.chans > 0)
            m_channels = int(info.chans);
        const DWORD res =
            info.origres & ~static_cast<DWORD>(BASS_ORIGRES_FLOAT);
        if (res > 0 && res <= 64)
            m_bitDepth = int(res);
        if (m_formatName.empty()) {
            if (info.ctype == BASS_CTYPE_STREAM_MP3)
                m_formatName = L"MP3";
            else if (info.ctype == BASS_CTYPE_STREAM_OGG)
                m_formatName = L"OGG";
            else if (info.ctype == BASS_CTYPE_STREAM_WAV)
                m_formatName = L"WAV";
        }
    }
    BASS_ChannelSetAttribute(stream, BASS_ATTRIB_VOL, float(m_volume));
    BASS_ChannelSetSync(stream, BASS_SYNC_END, 0, &PlayerEngine::endSyncProc,
                        this);
    ffmpeg::releaseIfIdle();
    applyEq();
    setError(std::wstring());
    queueEvent(PendingEvent::Kind::File);
    queueEvent(PendingEvent::Kind::Position);
    playImpl();
    return true;
}

void PlayerEngine::playImpl()
{
    if (!m_stream.load())
        return;
    if (m_usingFfmpeg && m_ffNeedsRestart) {
        // stop/播完后重播：重建 push stream 从头解码（保留 m_usingFfmpeg 标志）
        ++m_ffGeneration;
        if (m_decoder)
            m_decoder->stop();
        detachEq();
        const unsigned long old = m_stream.exchange(0);
        if (old)
            BASS_StreamFree(old);
        m_endPending.store(false);
        if (!startFfmpegStream(0.0)) {
            setError(L"FFmpeg 流重建失败");
            setState(State::Error);
            return;
        }
        m_position = 0.0;
        queueEvent(PendingEvent::Kind::Position);
    }
    if (m_pendingSeek >= 0.0) {
        // 在线流还没下载到拖动位置：先记播放态，等 tick 落位后自动续播，
        // 不能直接 ChannelPlay，否则会从旧位置出声。
        setState(State::Playing);
        m_tickActive = true;
        tryPendingSeek();
        return;
    }
    if (BASS_ChannelPlay(m_stream.load(), FALSE)) {
        setState(State::Playing);
        m_tickActive = true; // 原 QTimer 在此启动
    } else {
        setError(L"播放失败，BASS 错误码 "
                 + std::to_wstring(BASS_ErrorGetCode()));
        setState(State::Error);
    }
}

void PlayerEngine::pauseImpl()
{
    const unsigned long stream = m_stream.load();
    if (!stream)
        return;
    BASS_ChannelPause(stream);
    setState(State::Paused);
    updatePosition(); // 原 timer 暂停期间不停，tickActive 保持
}

void PlayerEngine::togglePlayPause()
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        if (m_snapshot.state == State::Playing)
            m_snapshot.state = State::Paused;
        else if (m_snapshot.state == State::Paused)
            m_snapshot.state = State::Playing;
    }
    Command cmd; cmd.kind = Command::Kind::Toggle; enqueue(std::move(cmd));
}

void PlayerEngine::stopImpl()
{
    const unsigned long stream = m_stream.load();
    if (!stream)
        return;
    if (m_usingFfmpeg) {
        ++m_ffGeneration; // 中止解码回调
        if (m_decoder)
            m_decoder->stop();
        m_ffNeedsRestart = true;
    }
    BASS_ChannelStop(stream);
    bool resetOk = true;
    if (!m_usingFfmpeg)
        resetOk = BASS_ChannelSetPosition(stream, 0, BASS_POS_BYTE) != FALSE;
    m_tickActive = false;
    m_endPending.store(false);
    // 在线流回零也可能要等下载落位，下次 play 时由 pending 完成
    m_pendingSeek = (m_urlStream && !resetOk) ? 0.0 : -1.0;
    m_position = 0.0;
    queueEvent(PendingEvent::Kind::Position);
    setState(State::Stopped);
}

void PlayerEngine::seekImpl(double seconds)
{
    const unsigned long stream = m_stream.load();
    if (!stream || m_duration <= 0)
        return;
    const double target = std::clamp(seconds, 0.0, m_duration);
    m_endPending.store(false);
    if (m_usingFfmpeg) {
        m_pendingSeek = -1.0;
        // push stream 不能原地 seek：停解码、换新流、从目标点重新解码
        const bool wasPlaying = (m_state == State::Playing);
        ++m_ffGeneration;
        if (m_decoder)
            m_decoder->stop();
        detachEq();
        const unsigned long old = m_stream.exchange(0);
        if (old)
            BASS_StreamFree(old);
        if (!startFfmpegStream(target)) {
            setError(L"FFmpeg seek 失败");
            setState(State::Error);
            return;
        }
        m_position = target;
        queueEvent(PendingEvent::Kind::Position);
        if (wasPlaying)
            playImpl();
        else
            setState(State::Paused);
        return;
    }
    const QWORD bytes = BASS_ChannelSeconds2Bytes(stream, target);
    const DWORD mode = BASS_POS_BYTE
        | (m_urlStream ? BASS_POS_FLUSH : 0);
    if (bytes != static_cast<QWORD>(-1)
        && BASS_ChannelSetPosition(stream, bytes, mode)) {
        m_pendingSeek = -1.0;
        m_position = target;
        if ((m_state == State::Playing))
            BASS_ChannelPlay(stream, FALSE); // pending 期间被暂停的流续播
    } else if (m_urlStream) {
        // 还没下载到目标位置：暂停旧位置出声，UI 先停在目标处，
        // tick 里反复重试，下载到达后自动落位续播。
        m_pendingSeek = target;
        m_position = target;
        BASS_ChannelPause(stream);
        m_tickActive = true;
    } else {
        m_pendingSeek = -1.0;
        m_position = positionNowOnThread(); // 本地 seek 失败不假报已落位
    }
    queueEvent(PendingEvent::Kind::Position);
}

bool PlayerEngine::tryPendingSeek()
{
    const unsigned long stream = m_stream.load();
    if (!stream || !m_urlStream || m_pendingSeek < 0.0)
        return false;
    const double target = m_pendingSeek;
    const QWORD bytes = BASS_ChannelSeconds2Bytes(stream, target);
    if (bytes == static_cast<QWORD>(-1)
        || !BASS_ChannelSetPosition(stream, bytes,
                                    BASS_POS_BYTE | BASS_POS_FLUSH)) {
        // 整首已下载完仍落不了位（格式不支持 seek 等）：放弃挂起，
        // 回到实际位置续播，不让进度永久卡在目标处无声。
        const QWORD downloaded =
            BASS_StreamGetFilePosition(stream, BASS_FILEPOS_DOWNLOAD);
        const QWORD fileEnd =
            BASS_StreamGetFilePosition(stream, BASS_FILEPOS_END);
        if (downloaded != static_cast<QWORD>(-1)
            && fileEnd != static_cast<QWORD>(-1) && fileEnd > 0
            && downloaded >= fileEnd) {
            m_pendingSeek = -1.0;
            m_position = positionNowOnThread();
            if ((m_state == State::Playing))
                BASS_ChannelPlay(stream, FALSE);
            queueEvent(PendingEvent::Kind::Position);
        }
        return false; // 下载还没到，下一 tick 再试
    }
    m_pendingSeek = -1.0;
    m_position = target;
    if ((m_state == State::Playing))
        BASS_ChannelPlay(stream, FALSE);
    queueEvent(PendingEvent::Kind::Position);
    return true;
}

void PlayerEngine::setVolume(double volume)
{
    const double v = std::clamp(volume, 0.0, 1.0);
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.volume = v;
    }
    Command cmd; cmd.kind = Command::Kind::SetVolume;
    cmd.doubleValue = v; enqueue(std::move(cmd));
}

std::array<double, 2> PlayerEngine::levelsOnThread() const
{
    float levels[2] = {0.0f, 0.0f};
    const unsigned long stream = m_stream.load();
    if (stream && m_state == State::Playing)
        BASS_ChannelGetLevelEx(stream, levels, 0.05f, BASS_LEVEL_STEREO);
    return {double(levels[0]), double(levels[1])};
}

void PlayerEngine::setState(State s)
{
    if (m_state == s)
        return;
    m_state = s;
    queueEvent(PendingEvent::Kind::State);
}

void PlayerEngine::setError(const std::wstring &msg)
{
    if (m_error == msg)
        return;
    m_error = msg;
    queueEvent(PendingEvent::Kind::Error);
}

void PlayerEngine::releaseStream()
{
    detachEq();
    m_tickActive = false;
    m_endPending.store(false);
    ++m_ffGeneration;
    if (m_decoder)
        m_decoder->stop(); // 先停解码线程再释放流，避免回调写已释放的 stream
    m_decoder.reset(); // 释放 FFmpeg 引用守卫与标签封面，切歌不残留
    const unsigned long old = m_stream.exchange(0);
    if (old)
        BASS_StreamFree(old);
    m_usingFfmpeg = false;
    m_urlStream = false;
    m_pendingSeek = -1.0;
    m_ffNeedsRestart = false;
    m_ffBasePos = 0.0;
}

void PlayerEngine::updatePosition()
{
    if (!m_stream.load())
        return;
    m_position = positionNowOnThread();
    queueEvent(PendingEvent::Kind::Position);
}

void PlayerEngine::tick()
{
    // 播放结束优先处理（原版经 QueuedConnection 回 UI 线程，语义相同）
    if (m_endPending.exchange(false)) {
        handlePlaybackEnd();
        return;
    }
    tryPendingSeek();
    if (m_tickActive)
        updatePosition();
}

void PlayerEngine::handlePlaybackEnd()
{
    m_tickActive = false;
    m_pendingSeek = -1.0;
    m_position = m_duration;
    if (m_usingFfmpeg)
        m_ffNeedsRestart = true;
    queueEvent(PendingEvent::Kind::Position);
    setState(State::Stopped);
    queueEvent(PendingEvent::Kind::Finished);
}

void __stdcall PlayerEngine::endSyncProc(unsigned long, unsigned long channel,
                                         unsigned long, void *user)
{
    // BASS 线程：只置标志（原版 QMetaObject::invokeMethod 排队回 UI 线程）。
    // 核对 channel 仍是当前流，避免切歌后旧流的结束同步误触发新曲。
    auto *self = static_cast<PlayerEngine *>(user);
    if (channel != 0 && channel == self->m_stream.load())
        self->m_endPending.store(true);
}

bool PlayerEngine::eqAvailableOnThread() const
{
    static const bool ok = fileExists(exeDir() + L"\\bass_fx.dll");
    return ok;
}

void PlayerEngine::detachEq()
{
    m_eqFx.fill(0);
    m_eqStream = 0;
}

void PlayerEngine::applyEq()
{
    const unsigned long stream = m_stream.load();
    if (!stream || !m_eqEnabled || !eqAvailableOnThread()) {
        if (!m_eqEnabled && stream && m_eqStream == stream) {
            // 关闭 EQ：摘掉当前流上的效果
            for (unsigned long fx : m_eqFx)
                if (fx)
                    BASS_ChannelRemoveFX(stream, fx);
            detachEq();
        }
        return;
    }
    // 首次真正用 EQ 才触发 delay-load bass_fx.dll（保持低占用）
    static const bool fxLoaded = [] {
        return BASS_FX_GetVersion() != 0;
    }();
    if (!fxLoaded)
        return;
    if (m_eqStream != stream) {
        detachEq();
        m_eqStream = stream;
    }
    for (int i = 0; i < eq::kBandCount; ++i) {
        if (!m_eqFx[i])
            m_eqFx[i] = BASS_ChannelSetFX(stream, BASS_FX_BFX_PEAKEQ, 0);
        if (!m_eqFx[i])
            continue;
        BASS_BFX_PEAKEQ params = {};
        params.lBand = i;
        params.fBandwidth = 1.0f; // 9 段间隔 1 倍频程，带宽取 1 倍频程
        params.fQ = 0.0f;
        params.fCenter = float(eq::bandFreqs()[i]);
        params.fGain = float(m_eqGains[i]);
        params.lChannel = BASS_BFX_CHANALL;
        BASS_FXSetParameters(m_eqFx[i], &params);
    }
}

void PlayerEngine::setEqEnabled(bool enabled)
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.eqEnabled = enabled;
    }
    Command cmd; cmd.kind = Command::Kind::SetEqEnabled;
    cmd.flag = enabled; enqueue(std::move(cmd));
}

void PlayerEngine::setEqPreset(int presetIndex)
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        const auto &table = eq::presets();
        if (presetIndex >= 0 && presetIndex < int(table.size())) {
            m_snapshot.eqPreset = presetIndex;
            if (presetIndex != eq::customPresetIndex())
                m_snapshot.eqGains = table[size_t(presetIndex)].gains;
            m_snapshot.eqEnabled = true;
        }
    }
    Command cmd; cmd.kind = Command::Kind::SetEqPreset;
    cmd.intValue = presetIndex; enqueue(std::move(cmd));
}

void PlayerEngine::setEqGain(int band, double db)
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        if (band >= 0 && band < eq::kBandCount) {
            m_snapshot.eqGains[size_t(band)] = eq::clampGain(db);
            m_snapshot.eqPreset = eq::customPresetIndex();
            m_snapshot.eqEnabled = true;
        }
    }
    Command cmd; cmd.kind = Command::Kind::SetEqGain;
    cmd.intValue = band; cmd.doubleValue = db; enqueue(std::move(cmd));
}

void PlayerEngine::toggleVocal()
{
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        if (m_snapshot.eqEnabled
            && m_snapshot.eqPreset == eq::vocalPresetIndex()) {
            m_snapshot.eqEnabled = false;
        } else {
            const auto &table = eq::presets();
            const int idx = eq::vocalPresetIndex();
            m_snapshot.eqPreset = idx;
            if (idx >= 0 && idx < int(table.size())
                && idx != eq::customPresetIndex())
                m_snapshot.eqGains = table[size_t(idx)].gains;
            m_snapshot.eqEnabled = true;
        }
    }
    Command cmd; cmd.kind = Command::Kind::ToggleVocal;
    enqueue(std::move(cmd));
}

std::vector<double> PlayerEngine::getSpectrum(int bands) const
{
    float fft[512] = {};
    const unsigned long stream = m_stream.load();
    if (stream)
        BASS_ChannelGetData(stream, fft, BASS_DATA_FFT1024);
    const std::vector<float> bins(fft, fft + 512);
    const double rate = m_sampleRate > 0 ? m_sampleRate : 44100;
    return visual::spectrumBands(bins, rate, bands);
}

double PlayerEngine::positionNowOnThread() const
{
    if (m_pendingSeek >= 0.0)
        return m_pendingSeek; // 等下载落位期间进度停在拖动目标，不弹回
    const unsigned long stream = m_stream.load();
    if (!stream)
        return m_position;
    const QWORD pos = BASS_ChannelGetPosition(stream, BASS_POS_BYTE);
    if (pos == static_cast<QWORD>(-1))
        return m_position;
    const double played = BASS_ChannelBytes2Seconds(stream, pos);
    // push stream 的 position 是已消费字节换算的秒数，加上流起点偏移
    return m_usingFfmpeg
        ? (std::min)(m_ffBasePos + played,
                     m_duration > 0 ? m_duration : m_ffBasePos + played)
        : played;
}
