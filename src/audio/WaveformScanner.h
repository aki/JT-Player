#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <atomic>

// 波形预扫描：后台线程用 BASS decode channel 整曲解码，算峰值桶给 WaveformItem。
// 结果按 路径+大小+修改时间 缓存（内存），切歌回来不用重扫。
// 暴露给 QML 为 `waveform`。
class WaveformScanner : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList peaks READ peaks NOTIFY peaksChanged) // 交织 [L,R,...] 0..1
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    Q_PROPERTY(QString currentPath READ currentPath NOTIFY peaksChanged)

public:
    static constexpr int kBuckets = 900;

    explicit WaveformScanner(QObject *parent = nullptr);

    QVariantList peaks() const { return m_peaks; }
    bool scanning() const { return m_scanning; }
    QString currentPath() const { return m_currentPath; }

public slots:
    // 扫描指定文件（空路径清空）；已缓存则直接出结果
    void scan(const QString &path);

signals:
    void peaksChanged();
    void scanningChanged();

private:
    QVariantList m_peaks;
    QString m_currentPath;
    bool m_scanning = false;
    QHash<QString, QVariantList> m_cache;
    std::atomic<unsigned> m_generation{0};
};
