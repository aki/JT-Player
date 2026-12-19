#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVariantList>

// 播放引擎：BASS 初始化 + bassflac 插件、打开/播放/暂停/停止、进度/音量、
// 电平与 FFT 数据（阶段2 VU/频谱用）。格式路由（FFmpeg）与 EQ（BASS_FX）后续阶段接入。
class PlayerEngine : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY stateChanged)
    Q_PROPERTY(QString fileName READ fileName NOTIFY fileChanged)
    Q_PROPERTY(QString currentPath READ currentPath NOTIFY fileChanged)
    Q_PROPERTY(double position READ position NOTIFY positionChanged)
    Q_PROPERTY(double duration READ duration NOTIFY fileChanged)
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(QString errorString READ errorString NOTIFY errorChanged)
    Q_PROPERTY(bool flacPluginLoaded READ flacPluginLoaded NOTIFY fileChanged)
    // 遥测读数（阶段2中央舱体）：采样率/声道/码率/格式/无损/封面路径
    Q_PROPERTY(int sampleRate READ sampleRate NOTIFY fileChanged)
    Q_PROPERTY(int channels READ channels NOTIFY fileChanged)
    Q_PROPERTY(int bitrateKbps READ bitrateKbps NOTIFY fileChanged)
    Q_PROPERTY(QString formatName READ formatName NOTIFY fileChanged)
    Q_PROPERTY(bool lossless READ lossless NOTIFY fileChanged)
    Q_PROPERTY(QString coverPath READ coverPath NOTIFY fileChanged)
    Q_PROPERTY(QUrl coverUrl READ coverUrl NOTIFY fileChanged)
    Q_PROPERTY(int bitDepth READ bitDepth NOTIFY fileChanged)

public:
    enum class State { Stopped, Playing, Paused, Error };
    Q_ENUM(State)

    explicit PlayerEngine(QObject *parent = nullptr);
    ~PlayerEngine() override;

    State state() const { return m_state; }
    bool playing() const { return m_state == State::Playing; }
    QString fileName() const { return m_fileName; }
    QString currentPath() const { return m_currentPath; }
    double position() const { return m_position; }   // 秒
    double duration() const { return m_duration; }   // 秒
    double volume() const { return m_volume; }       // 0.0 - 1.0
    QString errorString() const { return m_error; }
    bool flacPluginLoaded() const { return m_flacPlugin != 0; }
    bool bassReady() const { return m_bassReady; }
    int sampleRate() const { return m_sampleRate; }
    int channels() const { return m_channels; }
    int bitrateKbps() const { return m_bitrateKbps; }
    QString formatName() const { return m_formatName; }
    bool lossless() const { return m_lossless; }
    QString coverPath() const { return m_coverPath; }
    QUrl coverUrl() const
    {
        return m_coverPath.isEmpty() ? QUrl() : QUrl::fromLocalFile(m_coverPath);
    }
    int bitDepth() const { return m_bitDepth; }

    // 支持的扩展名判断（不依赖音频设备，供列表扫描与 UI 过滤用）
    static bool isSupportedFile(const QString &path);
    static QStringList supportedExtensions();

public slots:
    bool openFile(const QUrl &url);
    // 打开本地路径；autoplay=false 时只加载不播放（断点续播恢复用）
    bool openPath(const QString &path, bool autoplay = true);
    void play();
    void pause();
    void togglePlayPause();
    void stop();
    void seek(double seconds);
    void setVolume(double volume);

    // 阶段2可视化数据接口：左右电平 [L,R]（0.0-1.0），无声道时 [0,0]
    QVariantList getLevels() const;
    // FFT 幅度数组（1024 点 FFT 的前 512 个 bin，0.0-1.0 左右），无声道时全 0
    QVariantList getFft() const;
    // 32 段对数频谱（0..1），阶段2 SpectrumItem 用
    QVariantList getSpectrum(int bands = 32) const;
    // 实时进度（秒，不等 250ms 定时器），波形播放头刷新用
    double positionNow() const;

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

    unsigned long m_stream = 0;     // HSTREAM
    unsigned long m_flacPlugin = 0; // HPLUGIN
    bool m_bassReady = false;
    State m_state = State::Stopped;
    QString m_fileName;
    QString m_currentPath;
    QString m_error;
    double m_position = 0.0;
    double m_duration = 0.0;
    double m_volume = 0.8;
    int m_sampleRate = 0;
    int m_channels = 0;
    int m_bitrateKbps = 0;
    QString m_formatName;
    bool m_lossless = false;
    QString m_coverPath;
    int m_bitDepth = 0;
    QTimer m_timer;
};
