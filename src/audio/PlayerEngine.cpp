#include "audio/PlayerEngine.h"

#include <QFileInfo>
#include <QMetaObject>

#include "bass.h"

PlayerEngine::PlayerEngine(QObject *parent)
    : QObject(parent)
{
    // 无音频设备（如 CI runner）时初始化失败不崩溃，状态置 Error 并给出原因；
    // 格式判断、音量等纯逻辑仍可用。
    if (BASS_Init(-1, 44100, 0, nullptr, nullptr)) {
        m_bassReady = true;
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
    if (m_bassReady)
        BASS_Free();
}

bool PlayerEngine::isSupportedFile(const QString &path)
{
    static const QStringList exts = {
        QStringLiteral("mp3"), QStringLiteral("wav"), QStringLiteral("ogg"),
        QStringLiteral("oga"), QStringLiteral("flac"), QStringLiteral("aiff"),
        QStringLiteral("aif"), QStringLiteral("m4a"), QStringLiteral("aac"),
        QStringLiteral("opus"), QStringLiteral("wma"),
    };
    return exts.contains(QFileInfo(path).suffix().toLower());
}

bool PlayerEngine::openFile(const QUrl &url)
{
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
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
    m_fileName = QFileInfo(path).fileName();
    const QWORD len = BASS_ChannelGetLength(m_stream, BASS_POS_BYTE);
    m_duration = len == static_cast<QWORD>(-1)
        ? 0.0
        : BASS_ChannelBytes2Seconds(m_stream, len);
    m_position = 0.0;
    BASS_ChannelSetAttribute(m_stream, BASS_ATTRIB_VOL, static_cast<float>(m_volume));
    BASS_ChannelSetSync(m_stream, BASS_SYNC_END, 0, &PlayerEngine::endSyncProc, this);
    setError(QString());
    emit fileChanged();
    emit positionChanged();
    play();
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
