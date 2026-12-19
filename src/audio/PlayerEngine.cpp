#include "audio/PlayerEngine.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QDir>
#include <QMetaObject>
#include <vector>

#include "visual/VisualMath.h"

#include "bass.h"

PlayerEngine::PlayerEngine(QObject *parent)
    : QObject(parent)
{
    // 无音频设备（如 CI runner）时初始化失败不崩溃，状态置 Error 并给出原因；
    // 格式判断、音量、列表等纯逻辑仍可用。
    if (BASS_Init(-1, 44100, 0, nullptr, nullptr)) {
        m_bassReady = true;
        // bassflac 插件：与 exe 同目录，加载后 BASS_StreamCreateFile 即可播 FLAC。
        // 加载失败不致命（FLAC 播不了，其余格式正常），只记录状态。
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
    return {
        QStringLiteral("mp3"), QStringLiteral("wav"), QStringLiteral("ogg"),
        QStringLiteral("oga"), QStringLiteral("flac"), QStringLiteral("aiff"),
        QStringLiteral("aif"), QStringLiteral("m4a"), QStringLiteral("aac"),
        QStringLiteral("opus"), QStringLiteral("wma"),
    };
}

bool PlayerEngine::isSupportedFile(const QString &path)
{
    return supportedExtensions().contains(QFileInfo(path).suffix().toLower());
}

bool PlayerEngine::openFile(const QUrl &url)
{
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    return openPath(path, true);
}

bool PlayerEngine::openPath(const QString &path, bool autoplay)
{
    if (!m_bassReady) {
        setError(QStringLiteral("音频引擎未就绪：%1").arg(m_error));
        setState(State::Error);
        return false;
    }
    releaseStream();
    const HSTREAM stream = BASS_StreamCreateFile(
        FALSE, path.utf16(), 0, 0, BASS_UNICODE | BASS_SAMPLE_FLOAT);
    if (!stream) {
        setError(QStringLiteral("无法打开文件（BASS 错误码 %1）：%2")
                     .arg(BASS_ErrorGetCode())
                     .arg(QFileInfo(path).fileName()));
        setState(State::Error);
        return false;
    }
    m_stream = stream;
    m_currentPath = path;
    m_fileName = QFileInfo(path).fileName();
    const QWORD len = BASS_ChannelGetLength(m_stream, BASS_POS_BYTE);
    m_duration = len == static_cast<QWORD>(-1)
        ? 0.0
        : BASS_ChannelBytes2Seconds(m_stream, len);
    m_position = 0.0;
    // 遥测：采样率/声道走 BASS_CHANNELINFO，码率用文件大小估算
    BASS_CHANNELINFO info = {};
    if (BASS_ChannelGetInfo(m_stream, &info)) {
        m_sampleRate = static_cast<int>(info.freq);
        m_channels = static_cast<int>(info.chans);
        // origres 为原始位深（如 16/24）；浮点源带 BASS_ORIGRES_FLOAT 标志位
        const DWORD res = info.origres & ~static_cast<DWORD>(BASS_ORIGRES_FLOAT);
        m_bitDepth = (res > 0 && res <= 64) ? static_cast<int>(res) : 0;
    } else {
        m_sampleRate = 0;
        m_channels = 0;
        m_bitDepth = 0;
    }
    const QString ext = QFileInfo(path).suffix().toLower();
    m_formatName = ext.toUpper();
    m_lossless = ext == "flac" || ext == "wav" || ext == "aiff" || ext == "aif";
    const qint64 fileSize = QFileInfo(path).size();
    m_bitrateKbps = m_duration > 0
        ? static_cast<int>(fileSize * 8.0 / m_duration / 1000.0)
        : 0;
    // 封面：同名图片优先，其次同目录 cover/folder/front（标签内嵌封面阶段3）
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
    BASS_ChannelSetAttribute(m_stream, BASS_ATTRIB_VOL, static_cast<float>(m_volume));
    BASS_ChannelSetSync(m_stream, BASS_SYNC_END, 0, &PlayerEngine::endSyncProc, this);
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
    BASS_ChannelStop(m_stream);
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
        BASS_ChannelSetAttribute(m_stream, BASS_ATTRIB_VOL, static_cast<float>(v));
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
    m_timer.stop();
    if (m_stream) {
        BASS_StreamFree(m_stream);
        m_stream = 0;
    }
}

void PlayerEngine::updatePosition()
{
    if (!m_stream)
        return;
    const QWORD pos = BASS_ChannelGetPosition(m_stream, BASS_POS_BYTE);
    if (pos == static_cast<QWORD>(-1))
        return;
    m_position = BASS_ChannelBytes2Seconds(m_stream, pos);
    emit positionChanged();
}

void __stdcall PlayerEngine::endSyncProc(unsigned long, unsigned long,
                                         unsigned long, void *user)
{
    auto *self = static_cast<PlayerEngine *>(user);
    QMetaObject::invokeMethod(self, [self] {
        self->m_timer.stop();
        self->m_position = self->m_duration;
        emit self->positionChanged();
        self->setState(State::Stopped);
        emit self->playbackFinished();
    }, Qt::QueuedConnection);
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
    out.reserve(static_cast<int>(vals.size()));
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
    return BASS_ChannelBytes2Seconds(m_stream, pos);
}
