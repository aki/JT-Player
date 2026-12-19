#pragma once
// Widgets 自绘仪表：双 VU 条 / 模拟表盘 / 频谱 / 波形 / 旋转碟。
// 静态层缓存 QPixmap，20fps 局部 update，只重绘仪表区（接近 AIMP 的低占用路线）。
#include <QPixmap>
#include <QVariantList>
#include <QWidget>
#include <vector>

#include "visual/VisualMath.h"

class LevelMeterWidget : public QWidget
{
    Q_OBJECT
public:
    explicit LevelMeterWidget(QWidget *parent = nullptr);
    void setLevels(double l, double r);
    void reset();
protected:
    void paintEvent(QPaintEvent *) override;
private:
    double m_l = 0, m_r = 0;
    visual::PeakHold m_peakL, m_peakR;
};

class AnalogVuWidget : public QWidget
{
    Q_OBJECT
public:
    explicit AnalogVuWidget(QWidget *parent = nullptr);
    void setLevel(double v); // 内部推进指针阻尼一步
    void reset();
protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
private:
    void rebuildFace();
    double m_level = 0;
    visual::Needle m_needle;
    QPixmap m_face; // 刻度静态层，尺寸变化才重建
};

class SpectrumWidget : public QWidget
{
    Q_OBJECT
public:
    explicit SpectrumWidget(QWidget *parent = nullptr);
    void setValues(const QVariantList &v);
    void reset();
protected:
    void paintEvent(QPaintEvent *) override;
private:
    std::vector<double> m_vals;
    std::vector<visual::PeakHold> m_caps;
};

class WaveformWidget : public QWidget
{
    Q_OBJECT
public:
    explicit WaveformWidget(QWidget *parent = nullptr);
    void setPeaks(const QVariantList &peaks);
    void setProgress(double ratio);
    void setScanning(bool v);
signals:
    void seekRequested(double ratio);
protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
private:
    void rebuildCache();
    void emitSeek(const QPoint &pos);
    QVariantList m_peaks;
    double m_progress = 0;
    bool m_scanning = false;
    bool m_dragging = false;
    double m_dragRatio = -1;
    QPixmap m_dim, m_bright; // 未播/已播静态层
    bool m_dirty = true;
};

class DiscWidget : public QWidget
{
    Q_OBJECT
public:
    explicit DiscWidget(QWidget *parent = nullptr);
    void advance(double deg); // 播放时由 20fps 定时器推进
    void setSpinning(bool v);
protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
private:
    void rebuildDisc();
    double m_angle = 0;
    bool m_spinning = false;
    QPixmap m_disc; // 碟面静态层，旋转靠 drawPixmap 变换，不重画纹路
};
