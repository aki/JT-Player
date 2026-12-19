#include "audio/WaveformScanner.h"

#include <QFileInfo>
#include <QMetaObject>
#include <algorithm>
#include <cmath>
#include <thread>
#include <vector>

#include "audio/FfmpegDecoder.h"
#include "bass.h"
#include "visual/VisualMath.h"

WaveformScanner::WaveformScanner(QObject *parent)
    : QObject(parent)
{
}

static QString cacheKey(const QString &path)
{
    const QFileInfo fi(path);
    return path + QLatin1Char('|') + QString::number(fi.size()) + QLatin1Char('|')
        + QString::number(fi.lastModified().toSecsSinceEpoch());
}

// 后台线程整曲解码算峰值。BASS decode channel 与播放声道互不干扰。
static QVariantList scanFile(const QString &path)
{
    QVariantList out;
    const HSTREAM stream = BASS_StreamCreateFile(
        FALSE, path.utf16(), 0, 0,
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

    std::vector<double> peaks(static_cast<std::size_t>(WaveformScanner::kBuckets) * 2, 0.0);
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
    out.reserve(static_cast<int>(peaks.size()));
    for (double v : peaks)
        out.append(std::clamp(v, 0.0, 1.0));
    return out;
}

void WaveformScanner::scan(const QString &path)
{
    const unsigned gen = ++m_generation;
    m_currentPath = path;
    if (path.isEmpty()) {
        m_peaks.clear();
        m_scanning = false;
        emit peaksChanged();
        emit scanningChanged();
        return;
    }
    const QString key = cacheKey(path);
    const auto it = m_cache.constFind(key);
    if (it != m_cache.constEnd()) {
        m_peaks = it.value();
        m_scanning = false;
        emit peaksChanged();
        emit scanningChanged();
        return;
    }
    m_peaks.clear();
    m_scanning = true;
    emit peaksChanged();
    emit scanningChanged();
    std::thread([this, path, key, gen] {
        QVariantList result = scanFile(path);
        QMetaObject::invokeMethod(this, [this, path, key, gen, result] {
            if (gen != m_generation.load())
                return; // 已切歌，丢弃旧结果
            if (!result.isEmpty()) {
                if (!m_cache.contains(key))
                    m_cacheOrder.append(key);
                m_cache.insert(key, result);
                while (m_cacheOrder.size() > kMaxCacheEntries)
                    m_cache.remove(m_cacheOrder.takeFirst());
            }
            m_peaks = result;
            m_scanning = false;
            emit peaksChanged();
            emit scanningChanged();
        }, Qt::QueuedConnection);
    }).detach();
}
