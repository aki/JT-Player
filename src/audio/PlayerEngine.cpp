#include "audio/PlayerEngine.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <chrono>
#include <thread>
#include <vector>

#include "audio/FormatRoute.h"
#include "visual/VisualMath.h"

#include "bass.h"
#include "bass_fx.h"

PlayerEngine::PlayerEngine(QObject *parent)
    : QObject(parent)
{
    if (BASS_Init(-1, 44100, 0, nullptr, nullptr)) {
        m_bassReady = true;
        const QString pluginPath = QCoreApplication::applicationDirPath()
            + QStringLiteral("/bassflac.dll");
        m_flacPlugin = BASS_PluginLoad(
            reinterpret_cast<const char *>(pluginPath.utf16()), BASS_UNICODE);
    } else {
        setError(QStringLiteral("BASS 初始化失败，错误码 %1（无可用音频设备？）")
                     .arg(BASS_ErrorGetCode()));
        m_state = State::Error;
    }
    m_timer.setInterval(250);
    connect(&m_timer, &QTimer::timeout, this, &PlayerEngine::updatePosition);
}

PlayerEngine::~PlayerEngine()
{
    releaseStream();
    if (m_flacPlugin)
        BASS_PluginFree(m_flacPlugin);
    if (m_bassReady)
        BASS_Free();
}

QStringList PlayerEngine::supportedExtensions()
{
    return formatroute::supportedExtensions();
}

bool PlayerEngine::isSupportedFile(const QString &path)
{
    return formatroute::isSupportedFile(path);
}

bool PlayerEngine::openFile(const QUrl &url)
{
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    return openPath(path, true);
}

void PlayerEngine::applyTagsAndTelemetry(const QString &path)
{
    // 标签先行：标题/歌手/专辑/内嵌封面/时长/码率（FFmpeg 缺失时全空走兜底）
    m_tags = TrackTags{};
    ffmpeg::readTags(path, m_tags, true);
    const QString ext = QFileInfo(path).suffix().toLower();
    m_formatName = ext.toUpper();
    m_lossless = m_tags.lossless || formatroute::isLosslessExtension(ext);
    m_sampleRate = m_tags.sampleRate;
    m_channels = m_tags.channels;
    m_bitDepth = m_tags.bitDepth;
    m_duration = m_tags.duration;
    m_bitrateKbps = m_tags.bitrateKbps;
    if (m_bitrateKbps <= 0 && m_duration > 0)
        m_bitrateKbps = int(QFileInfo(path).size() * 8.0 / m_duration / 1000.0);
    // 封面文件兜底：同名图片，其次同目录 cover/folder/front
    m_coverPath.clear();
    const QFileInfo fi(path);
    const QStringList coverCandidates = {
        fi.dir().filePath(fi.completeBaseName() + ".jpg"),
        fi.dir().filePath(fi.completeBaseName() + ".png"),
        fi.dir().filePath("cover.jpg"), fi.dir().filePath("cover.png"),
        fi.dir().filePath("folder.jpg"), fi.dir().filePath("folder.png"),
        fi.dir().filePath("front.jpg"), fi.dir().filePath("front.png"),
    };
    for (const QString &cand : coverCandidates) {
        if (QFileInfo::exists(cand)) {
            m_coverPath = cand;
            break;
        }
    }
}

bool PlayerEngine::openBass(const QString &path)
{
    const HSTREAM stream = BASS_StreamCreateFile(
        FALSE, path.utf16(), 0, 0, BASS_UNICODE | BASS_SAMPLE_FLOAT);
    if (!stream)
        return false;
    m_stream = stream;
    m_usingFfmpeg = false;
    const QWORD len = BASS_ChannelGetLength(m_stream, BASS_POS_BYTE);
    if (len != static_cast<QWORD>(-1)) {
        const double dur = BASS_ChannelBytes2Seconds(m_stream, len);
        if (dur > 0)
            m_duration = dur;
    }
    BASS_CHANNELINFO info = {};
    if (BASS_ChannelGetInfo(m_stream, &info)) {
        if (info.freq > 0)
            m_sampleRate = int(info.freq);
        if (info.chans > 0)
            m_channels = int(info.chans);
        const DWORD res = info.origres & ~static_cast<DWORD>(BASS_ORIGRES_FLOAT);
        if (res > 0 && res <= 64)
            m_bitDepth = int(res);
    }
    if (m_bitrateKbps <= 0 && m_duration > 0)
        m_bitrateKbps = int(QFileInfo(path).size() * 8.0 / m_duration / 1000.0);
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
    m_stream = stream;
    m_ffBasePos = startPos;
    applyEq(); // FFmpeg push stream 同样挂 EQ
    m_ffNeedsRestart = false;
    BASS_ChannelSetAttribute(m_stream, BASS_ATTRIB_VOL, float(m_volume));
    BASS_ChannelSetSync(m_stream, BASS_SYNC_END, 0,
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

bool PlayerEngine::openFfmpeg(const QString &path, QString &error)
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
    if (m_tags.coverData.isEmpty())
        m_tags.coverData = m_decoder->tags().coverData;
    return startFfmpegStream(0.0);
}

bool PlayerEngine::openPath(const QString &path, bool autoplay)
{
    if (!m_bassReady) {
        setError(QStringLiteral("音频引擎未就绪：%1").arg(m_error));
        setState(State::Error);
        return false;
    }
    releaseStream();
    m_currentPath = path;
    m_fileName = QFileInfo(path).fileName();
    m_position = 0.0;
    applyTagsAndTelemetry(path);

    const auto route = formatroute::routeForPath(path);
    bool ok = false;
    QString ffError;
    if (route == formatroute::Route::FfmpegOnly) {
        ok = openFfmpeg(path, ffError);
    } else {
        ok = openBass(path);
        if (!ok) // BASS 播不了（损坏/伪装扩展名等）回退 FFmpeg
            ok = openFfmpeg(path, ffError);
    }
    if (!ok) {
        setError(ffError.isEmpty()
                     ? QStringLiteral("无法打开文件（BASS 错误码 %1）：%2")
                           .arg(BASS_ErrorGetCode()).arg(m_fileName)
                     : ffError);
        setState(State::Error);
        emit fileChanged();
        return false;
    }
    if (!m_usingFfmpeg) {
        BASS_ChannelSetAttribute(m_stream, BASS_ATTRIB_VOL, float(m_volume));
        BASS_ChannelSetSync(m_stream, BASS_SYNC_END, 0,
                            &PlayerEngine::endSyncProc, this);
    }
    applyEq(); // 切歌自动重挂 EQ（BASS 原生链）
    setError(QString());
    emit fileChanged();
    emit positionChanged();
    if (autoplay) {
        play();
    } else {
        setState(State::Paused);
    }
    return true;
}

void PlayerEngine::play()
{
    if (!m_stream)
        return;
    if (m_usingFfmpeg && m_ffNeedsRestart) {
        // stop/播完后重播：重建 push stream 从头解码（保留 m_usingFfmpeg 标志）
        ++m_ffGeneration;
        if (m_decoder)
            m_decoder->stop();
        detachEq();
        if (m_stream) {
            BASS_StreamFree(m_stream);
            m_stream = 0;
        }
        if (!startFfmpegStream(0.0)) {
            setError(QStringLiteral("FFmpeg 流重建失败"));
            setState(State::Error);
            return;
        }
        m_position = 0.0;
        emit positionChanged();
    }
    if (BASS_ChannelPlay(m_stream, FALSE)) {
        setState(State::Playing);
        m_timer.start();
    } else {
        setError(QStringLiteral("播放失败，BASS 错误码 %1").arg(BASS_ErrorGetCode()));
        setState(State::Error);
    }
}

void PlayerEngine::pause()
{
    if (!m_stream)
        return;
    BASS_ChannelPause(m_stream);
    setState(State::Paused);
    updatePosition();
}

void PlayerEngine::togglePlayPause()
{
    if (playing())
        pause();
    else
        play();
}

void PlayerEngine::stop()
{
    if (!m_stream)
        return;
    if (m_usingFfmpeg) {
        ++m_ffGeneration; // 中止解码回调
        if (m_decoder)
            m_decoder->stop();
        m_ffNeedsRestart = true;
    }
    BASS_ChannelStop(m_stream);
    if (!m_usingFfmpeg)
        BASS_ChannelSetPosition(m_stream, 0, BASS_POS_BYTE);
    m_timer.stop();
    m_position = 0.0;
    emit positionChanged();
    setState(State::Stopped);
}

void PlayerEngine::seek(double seconds)
{
    if (!m_stream || m_duration <= 0)
        return;
    const double target = qBound(0.0, seconds, m_duration);
    if (m_usingFfmpeg) {
        // push stream 不能原地 seek：停解码、换新流、从目标点重新解码
        const bool wasPlaying = playing();
        ++m_ffGeneration;
        if (m_decoder)
            m_decoder->stop();
        detachEq();
        if (m_stream) {
            BASS_StreamFree(m_stream);
            m_stream = 0;
        }
        if (!startFfmpegStream(target)) {
            setError(QStringLiteral("FFmpeg seek 失败"));
            setState(State::Error);
            return;
        }
        m_position = target;
        emit positionChanged();
        if (wasPlaying)
            play();
        else
            setState(State::Paused);
        return;
    }
    BASS_ChannelSetPosition(m_stream,
                            BASS_ChannelSeconds2Bytes(m_stream, target),
                            BASS_POS_BYTE);
    m_position = target;
    emit positionChanged();
}

void PlayerEngine::setVolume(double volume)
{
    const double v = qBound(0.0, volume, 1.0);
    if (qFuzzyCompare(m_volume, v))
        return;
    m_volume = v;
    if (m_stream)
        BASS_ChannelSetAttribute(m_stream, BASS_ATTRIB_VOL, float(v));
    emit volumeChanged();
}

QVariantList PlayerEngine::getLevels() const
{
    float levels[2] = {0.0f, 0.0f};
    if (m_stream)
        BASS_ChannelGetLevelEx(m_stream, levels, 0.05f, BASS_LEVEL_STEREO);
    return {double(levels[0]), double(levels[1])};
}

QVariantList PlayerEngine::getFft() const
{
    float fft[512] = {};
    if (m_stream)
        BASS_ChannelGetData(m_stream, fft, BASS_DATA_FFT1024);
    QVariantList out;
    out.reserve(512);
    for (float v : fft)
        out.append(double(v));
    return out;
}

void PlayerEngine::setState(State s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit stateChanged();
}

void PlayerEngine::setError(const QString &msg)
{
    if (m_error == msg)
        return;
    m_error = msg;
    emit errorChanged();
}

void PlayerEngine::releaseStream()
{
    detachEq();
    m_timer.stop();
    ++m_ffGeneration;
    if (m_decoder)
        m_decoder->stop(); // 先停解码线程再释放流，避免回调写已释放的 stream
    if (m_stream) {
        BASS_StreamFree(m_stream);
        m_stream = 0;
    }
    m_usingFfmpeg = false;
    m_ffNeedsRestart = false;
    m_ffBasePos = 0.0;
}

void PlayerEngine::updatePosition()
{
    if (!m_stream)
        return;
    m_position = positionNow();
    emit positionChanged();
}

void __stdcall PlayerEngine::endSyncProc(unsigned long, unsigned long,
                                         unsigned long, void *user)
{
    auto *self = static_cast<PlayerEngine *>(user);
    QMetaObject::invokeMethod(self, [self] {
        self->m_timer.stop();
        self->m_position = self->m_duration;
        if (self->m_usingFfmpeg)
            self->m_ffNeedsRestart = true;
        emit self->positionChanged();
        self->setState(State::Stopped);
        emit self->playbackFinished();
    }, Qt::QueuedConnection);
}


bool PlayerEngine::eqAvailable() const
{
    static const bool ok = QFileInfo::exists(
        QCoreApplication::applicationDirPath() + QStringLiteral("/bass_fx.dll"));
    return ok;
}

void PlayerEngine::detachEq()
{
    m_eqFx.fill(0);
    m_eqStream = 0;
}

void PlayerEngine::applyEq()
{
    if (!m_stream || !m_eqEnabled || !eqAvailable()) {
        if (!m_eqEnabled && m_stream && m_eqStream == m_stream) {
            // 关闭 EQ：摘掉当前流上的效果
            for (unsigned long fx : m_eqFx)
                if (fx)
                    BASS_ChannelRemoveFX(m_stream, fx);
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
    if (m_eqStream != m_stream) {
        detachEq();
        m_eqStream = m_stream;
    }
    for (int i = 0; i < eq::kBandCount; ++i) {
        if (!m_eqFx[i])
            m_eqFx[i] = BASS_ChannelSetFX(m_stream, BASS_FX_BFX_PEAKEQ, 0);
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
    if (m_eqEnabled == enabled)
        return;
    m_eqEnabled = enabled;
    applyEq();
    emit eqChanged();
}

void PlayerEngine::setEqPreset(int presetIndex)
{
    const auto &table = eq::presets();
    if (presetIndex < 0 || presetIndex >= int(table.size()))
        return;
    m_eqPreset = presetIndex;
    if (presetIndex != eq::customPresetIndex())
        m_eqGains = table[presetIndex].gains;
    m_eqEnabled = true;
    applyEq();
    emit eqChanged();
}

void PlayerEngine::setEqGain(int band, double db)
{
    if (band < 0 || band >= eq::kBandCount)
        return;
    m_eqGains[band] = eq::clampGain(db);
    m_eqPreset = eq::customPresetIndex();
    m_eqEnabled = true;
    applyEq();
    emit eqChanged();
}

void PlayerEngine::setEqState(bool enabled, int presetIndex,
                              const std::array<double, eq::kBandCount> &gains)
{
    m_eqEnabled = enabled;
    const auto &table = eq::presets();
    m_eqPreset = (presetIndex >= 0 && presetIndex < int(table.size()))
        ? presetIndex : 0;
    for (int i = 0; i < eq::kBandCount; ++i)
        m_eqGains[i] = eq::clampGain(gains[i]);
    applyEq();
    emit eqChanged();
}

void PlayerEngine::toggleVocal()
{
    if (m_eqEnabled && m_eqPreset == eq::vocalPresetIndex())
        setEqEnabled(false);
    else
        setEqPreset(eq::vocalPresetIndex());
}

QVariantList PlayerEngine::getSpectrum(int bands) const
{
    float fft[512] = {};
    if (m_stream)
        BASS_ChannelGetData(m_stream, fft, BASS_DATA_FFT1024);
    const std::vector<float> bins(fft, fft + 512);
    const double rate = m_sampleRate > 0 ? m_sampleRate : 44100;
    const std::vector<double> vals = visual::spectrumBands(bins, rate, bands);
    QVariantList out;
    out.reserve(int(vals.size()));
    for (double v : vals)
        out.append(v);
    return out;
}

double PlayerEngine::positionNow() const
{
    if (!m_stream)
        return m_position;
    const QWORD pos = BASS_ChannelGetPosition(m_stream, BASS_POS_BYTE);
    if (pos == static_cast<QWORD>(-1))
        return m_position;
    const double played = BASS_ChannelBytes2Seconds(m_stream, pos);
    // push stream 的 position 是已消费字节换算的秒数，加上流起点偏移
    return m_usingFfmpeg ? qMin(m_ffBasePos + played,
                                 m_duration > 0 ? m_duration : m_ffBasePos + played)
                         : played;
}
