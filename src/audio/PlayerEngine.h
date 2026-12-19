#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <atomic>
#include <memory>

#include "audio/EqSettings.h"
#include "audio/FfmpegDecoder.h"
#include <array>

// 播放引擎：BASS 初始化 + bassflac 插件、打开/播放/暂停/停止、进度/音量、
// 电平与 FFT 数据。阶段3格式路由：BASS 原生优先，M4A/AAC/Opus/WebM/MP4/
// WMA/APE/DSD 等走 FFmpeg 解码喂 BASS push stream（VU/频谱/EQ 同一条链）；
// BASS 打开失败自动回退 FFmpeg。标签/内嵌封面由 FFmpeg 读取。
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
    Q_PROPERTY(int sampleRate READ sampleRate NOTIFY fileChanged)
    Q_PROPERTY(int channels READ channels NOTIFY fileChanged)
    Q_PROPERTY(int bitrateKbps READ bitrateKbps NOTIFY fileChanged)
    Q_PROPERTY(QString formatName READ formatName NOTIFY fileChanged)
    Q_PROPERTY(bool lossless READ lossless NOTIFY fileChanged)
    Q_PROPERTY(QString coverPath READ coverPath NOTIFY fileChanged)
    Q_PROPERTY(QUrl coverUrl READ coverUrl NOTIFY fileChanged)
    Q_PROPERTY(int bitDepth READ bitDepth NOTIFY fileChanged)
    Q_PROPERTY(QString title READ title NOTIFY fileChanged)
    Q_PROPERTY(QString artist READ artist NOTIFY fileChanged)
    Q_PROPERTY(QString album READ album NOTIFY fileChanged)
    Q_PROPERTY(QString codecName READ codecName NOTIFY fileChanged)
    Q_PROPERTY(bool usingFfmpeg READ usingFfmpeg NOTIFY fileChanged)
    Q_PROPERTY(bool eqEnabled READ eqEnabled NOTIFY eqChanged)
    Q_PROPERTY(int eqPreset READ eqPreset NOTIFY eqChanged)

public:
    enum class State { Stopped, Playing, Paused, Error };
    Q_ENUM(State)

    explicit PlayerEngine(QObject *parent = nullptr);
    ~PlayerEngine() override;

    State state() const { return m_state; }
    bool playing() const { return m_state == State::Playing; }
    QString fileName() const { return m_fileName; }
    QString currentPath() const { return m_currentPath; }
    double position() const { return m_position; }
    double duration() const { return m_duration; }
    double volume() const { return m_volume; }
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
    QString title() const { return m_tags.title; }
    QString artist() const { return m_tags.artist; }
    QString album() const { return m_tags.album; }
    QString codecName() const { return m_tags.codecName; }
    const QByteArray &coverData() const { return m_tags.coverData; }
    QString embeddedLyrics() const { return m_tags.lyrics; }
    bool usingFfmpeg() const { return m_usingFfmpeg; }
    // EQ：9 段参数 EQ，BASS_FX PEAKEQ，切歌自动重挂
    bool eqEnabled() const { return m_eqEnabled; }
    int eqPreset() const { return m_eqPreset; }
    double eqGain(int band) const
    {
        return (band >= 0 && band < eq::kBandCount) ? m_eqGains[band] : 0.0;
    }
    bool eqAvailable() const; // bass_fx.dll 是否在 exe 旁

    static bool isSupportedFile(const QString &path);
    static QStringList supportedExtensions();

public slots:
    bool openFile(const QUrl &url);
    bool openPath(const QString &path, bool autoplay = true);
    void play();
    void pause();
    void togglePlayPause();
    void stop();
    void seek(double seconds);
    void setVolume(double volume);
    void setEqEnabled(bool enabled);
    void setEqPreset(int presetIndex);       // 应用预设增益并启用
    void setEqGain(int band, double db);     // 手动改一段 -> 自定义档
    void setEqState(bool enabled, int presetIndex,
                    const std::array<double, eq::kBandCount> &gains); // 恢复持久化
    void toggleVocal();                      // VOCAL 预设开关

    QVariantList getLevels() const;
    QVariantList getFft() const;
    QVariantList getSpectrum(int bands = 32) const;
    double positionNow() const;

signals:
    void stateChanged();
    void fileChanged();
    void positionChanged();
    void volumeChanged();
    void errorChanged();
    void playbackFinished();
    void eqChanged();

private:
    void setState(State s);
    void setError(const QString &msg);
    void releaseStream();
    void updatePosition();
    bool openBass(const QString &path);
    bool openFfmpeg(const QString &path, QString &error);
    bool startFfmpegStream(double startPos);
    void applyTagsAndTelemetry(const QString &path);
    void applyEq();        // 给当前 stream 挂/更新 9 段 PEAKEQ（无流/DLL 时只记状态）
    void detachEq();       // 释放流前清句柄（FX 随 stream 释放）
    static void __stdcall endSyncProc(unsigned long handle, unsigned long channel,
                                      unsigned long data, void *user);

    unsigned long m_stream = 0;
    unsigned long m_flacPlugin = 0;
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
    TrackTags m_tags;
    std::unique_ptr<FfmpegDecoder> m_decoder;
    bool m_usingFfmpeg = false;
    bool m_ffNeedsRestart = false;
    double m_ffBasePos = 0.0;
    std::atomic<unsigned> m_ffGeneration{0};
    QTimer m_timer;
    bool m_eqEnabled = false;
    int m_eqPreset = 0;
    std::array<double, eq::kBandCount> m_eqGains = {};
    std::array<unsigned long, eq::kBandCount> m_eqFx = {};
    unsigned long m_eqStream = 0; // FX 挂的 stream，防重复挂/挂错流
};
