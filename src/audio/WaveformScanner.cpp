#include "audio/WaveformScanner.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include "audio/FfmpegDecoder.h"
#include "bass.h"

struct WaveformScanner::Shared {
    std::mutex mutex;
    std::map<std::wstring, std::vector<double>> cache;
    std::deque<std::wstring> cacheOrder; // 插入顺序，淘汰最旧用
    std::wstring currentPath;            // 仅 scan()（调用方线程）写
    bool scanning = false;
    // 双缓冲：写非活跃缓冲再翻转，peaks() 读到的那份不会被本次完成覆盖
    std::array<std::vector<double>, 2> buffers;
    std::atomic<int> active{0};
    std::atomic<unsigned> generation{0};
    Events events;

    // 调用前须持 mutex
    void setPeaksLocked(std::vector<double> peaks)
    {
        const int next = 1 - active.load();
        buffers[next] = std::move(peaks);
        active.store(next);
    }
};

namespace {

void fireBoth(const WaveformScanner::Events &events)
{
    if (events.onPeaksChanged)
        events.onPeaksChanged();
    if (events.onScanningChanged)
        events.onScanningChanged();
}

std::wstring cacheKey(const std::wstring &path)
{
    std::int64_t size = 0;
    std::int64_t mtime = 0; // FILETIME 原始值（100ns 单位），只作区分用
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        size = (std::int64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        mtime = (std::int64_t(data.ftLastWriteTime.dwHighDateTime) << 32)
            | data.ftLastWriteTime.dwLowDateTime;
    }
    return path + L'|' + std::to_wstring(size) + L'|' + std::to_wstring(mtime);
}

// 后台线程整曲解码算峰值。BASS decode channel 与播放声道互不干扰。
std::vector<double> scanFile(const std::wstring &path)
{
    const HSTREAM stream = BASS_StreamCreateFile(
        FALSE, path.c_str(), 0, 0,
        BASS_UNICODE | BASS_SAMPLE_FLOAT | BASS_STREAM_DECODE);
    if (!stream)
        // FFmpeg 格式（M4A/Opus/WMA/APE/DSD 等）BASS 扫不了，走 FFmpeg 解码
        return ffmpeg::scanPeaks(path, WaveformScanner::kBuckets);
    BASS_CHANNELINFO info = {};
    BASS_ChannelGetInfo(stream, &info);
    const int channels = info.chans > 0 ? static_cast<int>(info.chans) : 2;
    const QWORD lenBytes = BASS_ChannelGetLength(stream, BASS_POS_BYTE);
    const std::size_t frameBytes = sizeof(float) * static_cast<std::size_t>(channels);
    const std::size_t totalFrames = lenBytes == static_cast<QWORD>(-1)
        ? 0
        : static_cast<std::size_t>(lenBytes / frameBytes);

    std::vector<double> peaks(
        static_cast<std::size_t>(WaveformScanner::kBuckets) * 2, 0.0);
    std::vector<float> buffer(65536 * static_cast<std::size_t>(channels));
    std::size_t framePos = 0;
    for (;;) {
        const DWORD got = BASS_ChannelGetData(
            stream, buffer.data(),
            static_cast<DWORD>(buffer.size() * sizeof(float)) | BASS_DATA_FLOAT);
        if (got == static_cast<DWORD>(-1) || got == 0)
            break;
        const std::size_t frames = got / frameBytes;
        for (std::size_t f = 0; f < frames; ++f, ++framePos) {
            std::size_t bucket = totalFrames > 0
                ? framePos * WaveformScanner::kBuckets / totalFrames
                : 0;
            if (bucket >= static_cast<std::size_t>(WaveformScanner::kBuckets))
                bucket = WaveformScanner::kBuckets - 1;
            const float l = buffer[f * channels];
            const float r = channels > 1 ? buffer[f * channels + 1] : l;
            double &pl = peaks[bucket * 2];
            double &pr = peaks[bucket * 2 + 1];
            pl = (std::max)(pl, double(std::fabs(l)));
            pr = (std::max)(pr, double(std::fabs(r)));
        }
        if (got < buffer.size() * sizeof(float))
            break;
    }
    BASS_StreamFree(stream);
    for (double &v : peaks)
        v = std::clamp(v, 0.0, 1.0);
    return peaks;
}

} // namespace

WaveformScanner::WaveformScanner()
    : m_shared(std::make_shared<Shared>())
{
}

WaveformScanner::~WaveformScanner() = default;

void WaveformScanner::setEvents(Events events)
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    m_shared->events = std::move(events);
}

const std::vector<double> &WaveformScanner::peaks() const
{
    return m_shared->buffers[m_shared->active.load()];
}

bool WaveformScanner::scanning() const
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    return m_shared->scanning;
}

const std::wstring &WaveformScanner::currentPath() const
{
    return m_shared->currentPath;
}

void WaveformScanner::scan(const std::wstring &path)
{
    const std::shared_ptr<Shared> shared = m_shared;
    const unsigned gen = ++shared->generation;
    const std::wstring key = path.empty() ? std::wstring() : cacheKey(path);

    Events events;
    bool needScan = false;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->currentPath = path;
        events = shared->events;
        if (path.empty()) {
            shared->setPeaksLocked(std::vector<double>());
            shared->scanning = false;
        } else {
            const auto it = shared->cache.find(key);
            if (it != shared->cache.end()) {
                shared->setPeaksLocked(it->second);
                shared->scanning = false;
            } else {
                shared->setPeaksLocked(std::vector<double>());
                shared->scanning = true;
                needScan = true;
            }
        }
    }
    fireBoth(events); // 调用方线程同步触发（开始扫描/缓存命中/清空）
    if (!needScan)
        return; // 空路径或缓存命中，已出结果
    if (gen != shared->generation.load())
        return; // 事件回调里已切到别的歌，本次扫描作废

    std::thread([shared, path, key, gen] {
        std::vector<double> result = scanFile(path);
        ffmpeg::releaseIfIdle(); // FFmpeg 回退扫描用完即卸载
        Events doneEvents;
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            if (gen != shared->generation.load())
                return; // 已切歌，丢弃旧结果（不入缓存、不发事件）
            if (!result.empty()) {
                if (shared->cache.find(key) == shared->cache.end())
                    shared->cacheOrder.push_back(key);
                shared->cache[key] = result;
                while (int(shared->cacheOrder.size()) > kMaxCacheEntries) {
                    shared->cache.erase(shared->cacheOrder.front());
                    shared->cacheOrder.pop_front();
                }
            }
            shared->setPeaksLocked(std::move(result));
            shared->scanning = false;
            doneEvents = shared->events;
        }
        // 注意：在扫描线程触发，调用方需切回 UI 线程（见头文件约定）
        fireBoth(doneEvents);
    }).detach();
}
