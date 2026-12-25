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

void PlayerEngine::setVolume(double volume)
{
    const double v = std::clamp(volume, 0.0, 1.0);
    {
        std::lock_guard<std::mutex> lock(m_snapshotMutex);
        m_snapshot.volume = v; // 乐观快照，播放线程执行后确认
    }
    Command cmd; cmd.kind = Command::Kind::SetVolume;
    cmd.doubleValue = v; enqueue(std::move(cmd));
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
