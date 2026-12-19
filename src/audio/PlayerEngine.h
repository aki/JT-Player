#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>

// 阶段0最小播放引擎：BASS 初始化、打开文件、播放/暂停/停止、进度/音量。
// 后续阶段在此扩展格式路由（FFmpeg）、EQ（BASS_FX）、FFT 电平数据。
class PlayerEngine : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY stateChanged)
    Q_PROPERTY(QString fileName READ fileName NOTIFY fileChanged)
    Q_PROPERTY(double position READ position NOTIFY positionChanged)
    Q_PROPERTY(double duration READ duration NOTIFY fileChanged)
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(QString errorString READ errorString NOTIFY errorChanged)

public:
    enum class State { Stopped, Playing, Paused, Error };
    Q_ENUM(State)

    explicit PlayerEngine(QObject *parent = nullptr);
    ~PlayerEngine() override;

    State state() const { return m_state; }
    bool playing() const { return m_state == State::Playing; }
    QString fileName() const { return m_fileName; }
    double position() const { return m_position; }   // 秒
    double duration() const { return m_duration; }   // 秒
    double volume() const { return m_volume; }       // 0.0 - 1.0
    QString errorString() const { return m_error; }

    // 阶段0 BASS 原生可播的扩展名判断（不依赖音频设备，供测试与 UI 过滤用）
    static bool isSupportedFile(const QString &path);

public slots:
    bool openFile(const QUrl &url);
    void play();
    void pause();
    void togglePlayPause();
    void stop();
    void seek(double seconds);
    void setVolume(double volume);

signals:
    void stateChanged();
    void fileChanged();
    void positionChanged();
    void volumeChanged();
    void errorChanged();
    void playbackFinished();

private:
    void setState(State s);
    void setError(const QString &msg);
    void releaseStream();
    void updatePosition();
    static void __stdcall endSyncProc(unsigned long handle, unsigned long channel,
                                      unsigned long data, void *user);

    unsigned long m_stream = 0; // HSTREAM
    bool m_bassReady = false;
    State m_state = State::Stopped;
    QString m_fileName;
    QString m_error;
    double m_position = 0.0;
    double m_duration = 0.0;
    double m_volume = 0.8;
    QTimer m_timer;
};
