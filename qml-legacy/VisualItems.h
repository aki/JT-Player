#pragma once

// 自绘仪表（QQuickPaintedItem）：双 VU 条、模拟表盘、32 段频谱、波形、碟舱。
// 数据由 QML 30fps 定时器喂入（仅播放且窗口可见时跑，暂停/隐藏即停）。
// 性能：全部 FramebufferObject 渲染；波形/表盘静态层缓存成 QImage，
// 每帧只合成缓存 + 动态元素，不再逐帧重画 900 桶波形与刻度。
#include <QImage>
#include <QQuickPaintedItem>
#include <QVariantList>
#include <vector>

#include "visual/VisualMath.h"

class LevelMeterItem : public QQuickPaintedItem
{
    Q_OBJECT
    Q_PROPERTY(double levelL READ levelL WRITE setLevelL NOTIFY levelChanged)
    Q_PROPERTY(double levelR READ levelR WRITE setLevelR NOTIFY levelChanged)
public:
    explicit LevelMeterItem(QQuickItem *parent = nullptr);
    double levelL() const { return m_l; }
    double levelR() const { return m_r; }
    void setLevelL(double v);
    void setLevelR(double v);
    Q_INVOKABLE void reset(); // 暂停时归零（含峰值保持），之后定时器停、无重绘
    void paint(QPainter *p) override;
signals:
    void levelChanged();
private:
    double m_l = 0.0, m_r = 0.0;
    visual::PeakHold m_peakL, m_peakR;
};

class AnalogVuItem : public QQuickPaintedItem
{
    Q_OBJECT
    Q_PROPERTY(double level READ level WRITE setLevel NOTIFY levelChanged)
public:
    explicit AnalogVuItem(QQuickItem *parent = nullptr);
    double level() const { return m_level; }
    void setLevel(double v);
    Q_INVOKABLE void reset();
    void paint(QPainter *p) override;
signals:
    void levelChanged();
private:
    double m_level = 0.0;
    visual::Needle m_needle;
    QImage m_faceCache; // 表盘静态层（面板/刻度弧/数字），尺寸变化才重建
};

class SpectrumItem : public QQuickPaintedItem
{
    Q_OBJECT
    Q_PROPERTY(QVariantList values READ values WRITE setValues NOTIFY valuesChanged)
public:
    explicit SpectrumItem(QQuickItem *parent = nullptr);
    QVariantList values() const { return m_values; }
    void setValues(const QVariantList &v);
    Q_INVOKABLE void reset();
    void paint(QPainter *p) override;
signals:
    void valuesChanged();
private:
    QVariantList m_values;
    std::vector<visual::PeakHold> m_caps;
};

class WaveformItem : public QQuickPaintedItem
{
    Q_OBJECT
    Q_PROPERTY(QVariantList peaks READ peaks WRITE setPeaks NOTIFY peaksChanged)
    Q_PROPERTY(double progress READ progress WRITE setProgress NOTIFY progressChanged)
    Q_PROPERTY(bool scanning READ scanning WRITE setScanning NOTIFY scanningChanged)
public:
    explicit WaveformItem(QQuickItem *parent = nullptr);
    QVariantList peaks() const { return m_peaks; }
    void setPeaks(const QVariantList &v);
    double progress() const { return m_progress; }
    void setProgress(double v);
    bool scanning() const { return m_scanning; }
    void setScanning(bool v);
    void paint(QPainter *p) override;
signals:
    void peaksChanged();
    void progressChanged();
    void scanningChanged();
    void seekRequested(double ratio); // 0..1
protected:
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
private:
    void emitSeek(const QPointF &pos);
    void rebuildCache(const QSize &size);
    QVariantList m_peaks;
    double m_progress = 0.0;
    bool m_scanning = false;
    bool m_dragging = false;
    double m_dragRatio = -1.0;
    // 静态层缓存：未播（暗）/已播（青）两张，peaks 或尺寸变化才重建
    QImage m_dimCache;
    QImage m_brightCache;
    bool m_cacheDirty = true;
};

class DiscBayItem : public QQuickPaintedItem
{
    Q_OBJECT
    Q_PROPERTY(QString coverPath READ coverPath WRITE setCoverPath NOTIFY coverPathChanged)
    Q_PROPERTY(double angle READ angle WRITE setAngle NOTIFY angleChanged)
    Q_PROPERTY(bool spinning READ spinning WRITE setSpinning NOTIFY spinningChanged)
public:
    explicit DiscBayItem(QQuickItem *parent = nullptr);
    QString coverPath() const { return m_coverPath; }
    void setCoverPath(const QString &v);
    double angle() const { return m_angle; }
    void setAngle(double v);
    bool spinning() const { return m_spinning; }
    void setSpinning(bool v);
    void paint(QPainter *p) override;
signals:
    void coverPathChanged();
    void angleChanged();
    void spinningChanged();
private:
    QString m_coverPath; // 仅保留属性兼容；封面在 QML 里碟旁方形显示，不再入碟解码
    double m_angle = 0.0;
    bool m_spinning = false;
};
