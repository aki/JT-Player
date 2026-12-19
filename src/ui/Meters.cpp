#include "ui/Meters.h"
#include "ui/Theme.h"

#include <QMouseEvent>
#include <QPainter>
#include <algorithm>
#include <cmath>

namespace { constexpr double kPi = 3.14159265358979323846; }

// ---------------- 双 VU 条 ----------------
LevelMeterWidget::LevelMeterWidget(QWidget *parent) : QWidget(parent)
{
    setMinimumHeight(44);
    setAttribute(Qt::WA_OpaquePaintEvent);
}
void LevelMeterWidget::setLevels(double l, double r)
{
    m_l = l; m_r = r;
    m_peakL.update(visual::levelToNormalized(l), 30, 0.01);
    m_peakR.update(visual::levelToNormalized(r), 30, 0.01);
    update();
}
void LevelMeterWidget::reset()
{
    m_l = m_r = 0; m_peakL.reset(); m_peakR.reset(); update();
}
void LevelMeterWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), theme::panel());
    const int labelW = 16, scaleH = 12;
    const QRect area(labelW, 2, width() - labelW - 4, height() - scaleH - 4);
    const int barH = (area.height() - 4) / 2;
    const double vals[2] = {visual::levelToNormalized(m_l),
                            visual::levelToNormalized(m_r)};
    const double peaks[2] = {m_peakL.peak, m_peakR.peak};
    QLinearGradient grad(area.left(), 0, area.right(), 0);
    grad.setColorAt(0.0, theme::signal());
    grad.setColorAt(0.75, theme::signal());
    grad.setColorAt(0.88, theme::gold());
    grad.setColorAt(1.0, theme::accent());
    p.setFont(theme::monoFont(9));
    for (int ch = 0; ch < 2; ++ch) {
        const int y = area.top() + ch * (barH + 4);
        p.setPen(theme::muted());
        p.drawText(QRect(0, y, labelW - 2, barH), Qt::AlignRight | Qt::AlignVCenter,
                   ch == 0 ? QStringLiteral("L") : QStringLiteral("R"));
        p.fillRect(QRect(area.left(), y, area.width(), barH), theme::panel2());
        const int w = int(area.width() * vals[ch]);
        if (w > 0)
            p.fillRect(QRect(area.left(), y, w, barH), QBrush(grad));
        // 分段缝
        p.setPen(theme::panel());
        for (int x = area.left() + 8; x < area.right(); x += 8)
            p.drawLine(x, y, x, y + barH);
        // 峰值保持线
        const int px = area.left() + int(area.width() * peaks[ch]);
        if (peaks[ch] > 0.01) {
            p.setPen(peaks[ch] > 0.92 ? theme::accent() : theme::gold());
            p.drawLine(px, y, px, y + barH);
        }
    }
    p.setPen(theme::muted());
    const int marks[] = {-40, -30, -20, -10, -6, -3, 0};
    for (int db : marks) {
        const double n = visual::dbToNormalized(db);
        const int x = area.left() + int(area.width() * n);
        p.drawText(QRect(x - 14, height() - scaleH, 28, scaleH),
                   Qt::AlignCenter, QString::number(db));
    }
}

// ---------------- 模拟表盘 ----------------
AnalogVuWidget::AnalogVuWidget(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(110, 84);
    setAttribute(Qt::WA_OpaquePaintEvent);
}
void AnalogVuWidget::setLevel(double v)
{
    m_level = v;
    m_needle.step(visual::levelToNormalized(v, -40.0, 3.0), 0.05);
    update();
}
void AnalogVuWidget::reset() { m_level = 0; m_needle.reset(); update(); }
void AnalogVuWidget::resizeEvent(QResizeEvent *) { rebuildFace(); }
void AnalogVuWidget::rebuildFace()
{
    if (width() <= 0 || height() <= 0)
        return;
    m_face = QPixmap(size() * devicePixelRatioF());
    m_face.setDevicePixelRatio(devicePixelRatioF());
    m_face.fill(theme::panel());
    QPainter p(&m_face);
    p.setRenderHint(QPainter::Antialiasing);
    const QPointF c(width() / 2.0, height() * 0.92);
    const double radius = (std::min)(width() * 0.44, height() * 0.82);
    // 刻度弧 -40..+3 dB，角度 -50..+50 度
    auto angleFor = [](double db) {
        return -50.0 + 100.0 * visual::dbToNormalized(db, -40.0, 3.0);
    };
    p.setPen(QPen(theme::signal(), 2));
    p.drawArc(QRectF(c.x() - radius, c.y() - radius, radius * 2, radius * 2),
              int((90 + 50) * 16), int(-100 * 16));
    p.setPen(QPen(theme::accent(), 2));
    const double redStart = angleFor(0.0);
    p.drawArc(QRectF(c.x() - radius, c.y() - radius, radius * 2, radius * 2),
              int((90 - redStart) * 16), int(-(50 - redStart) * 16));
    p.setFont(theme::monoFont(9));
    const int marks[] = {-40, -20, -10, -6, -3, 0, 3};
    for (int db : marks) {
        const double a = (angleFor(db) - 90.0) * kPi / 180.0;
        const QPointF p1(c.x() + radius * 0.92 * std::cos(a),
                         c.y() + radius * 0.92 * std::sin(a));
        const QPointF p2(c.x() + radius * 1.0 * std::cos(a),
                         c.y() + radius * 1.0 * std::sin(a));
        p.setPen(db >= 0 ? theme::accent() : theme::muted());
        p.drawLine(p1, p2);
        const QPointF tp(c.x() + radius * 1.13 * std::cos(a),
                         c.y() + radius * 1.13 * std::sin(a));
        p.drawText(QRectF(tp.x() - 14, tp.y() - 7, 28, 14),
                   Qt::AlignCenter, QString::number(db));
    }
    p.setPen(theme::muted());
    p.setFont(theme::monoFont(10, true));
    p.drawText(QRectF(c.x() - 20, c.y() - radius * 0.45, 40, 16),
               Qt::AlignCenter, QStringLiteral("VU"));
}
void AnalogVuWidget::paintEvent(QPaintEvent *)
{
    if (m_face.isNull())
        rebuildFace();
    QPainter p(this);
    p.drawPixmap(0, 0, m_face);
    p.setRenderHint(QPainter::Antialiasing);
    const QPointF c(width() / 2.0, height() * 0.92);
    const double radius = (std::min)(width() * 0.44, height() * 0.82);
    const double deg = -50.0 + 100.0 * std::clamp(m_needle.angle, -0.02, 1.05);
    const double a = (deg - 90.0) * kPi / 180.0;
    const QPointF tip(c.x() + radius * 0.95 * std::cos(a),
                      c.y() + radius * 0.95 * std::sin(a));
    p.setPen(QPen(theme::ink(), 2));
    p.drawLine(c, tip);
    p.setBrush(theme::gold());
    p.setPen(Qt::NoPen);
    p.drawEllipse(c, 5, 5);
}

// ---------------- 频谱 ----------------
SpectrumWidget::SpectrumWidget(QWidget *parent) : QWidget(parent)
{
    setMinimumHeight(90);
    setAttribute(Qt::WA_OpaquePaintEvent);
}
void SpectrumWidget::setValues(const QVariantList &v)
{
    m_vals.resize(v.size());
    if (m_caps.size() != v.size())
        m_caps.assign(v.size(), visual::PeakHold{});
    for (int i = 0; i < v.size(); ++i) {
        m_vals[i] = v[i].toDouble();
        m_caps[i].update(m_vals[i], 24, 0.012);
    }
    update();
}
void SpectrumWidget::reset()
{
    std::fill(m_vals.begin(), m_vals.end(), 0.0);
    for (auto &c : m_caps) c.reset();
    update();
}
void SpectrumWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), theme::panel());
    if (m_vals.empty())
        return;
    const int n = int(m_vals.size());
    const double slot = double(width()) / n;
    const double barW = (std::max)(2.0, slot - 2);
    QLinearGradient grad(0, height(), 0, 0);
    grad.setColorAt(0.0, QColor(0x1E, 0x7A, 0x78));
    grad.setColorAt(0.7, theme::signal());
    grad.setColorAt(1.0, theme::gold());
    for (int i = 0; i < n; ++i) {
        const double x = i * slot + (slot - barW) / 2;
        const double h = m_vals[i] * (height() - 6);
        if (h > 1)
            p.fillRect(QRectF(x, height() - h, barW, h), QBrush(grad));
        const double capY = height() - m_caps[i].peak * (height() - 6);
        if (m_caps[i].peak > 0.02)
            p.fillRect(QRectF(x, capY - 2, barW, 2), theme::gold());
    }
}

// ---------------- 波形 ----------------
WaveformWidget::WaveformWidget(QWidget *parent) : QWidget(parent)
{
    setMinimumHeight(64);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setCursor(Qt::PointingHandCursor);
}
void WaveformWidget::setPeaks(const QVariantList &peaks)
{
    m_peaks = peaks; m_dirty = true; update();
}
void WaveformWidget::setProgress(double ratio)
{
    if (m_dragging)
        return;
    if (std::fabs(ratio - m_progress) * width() < 0.5)
        return; // 播放头没动半像素不重绘
    m_progress = ratio;
    update();
}
void WaveformWidget::setScanning(bool v) { m_scanning = v; update(); }
void WaveformWidget::resizeEvent(QResizeEvent *) { m_dirty = true; }
void WaveformWidget::rebuildCache()
{
    m_dirty = false;
    if (width() <= 0 || height() <= 0)
        return;
    auto make = [this](const QColor &col) {
        QPixmap pm(size() * devicePixelRatioF());
        pm.setDevicePixelRatio(devicePixelRatioF());
        pm.fill(theme::panel());
        QPainter p(&pm);
        const int buckets = m_peaks.size() / 2;
        if (buckets <= 0)
            return pm;
        const double mid = height() / 2.0;
        const double slot = double(width()) / buckets;
        p.setPen(col);
        for (int i = 0; i < buckets; ++i) {
            const double l = m_peaks[i * 2].toDouble();
            const double r = m_peaks[i * 2 + 1].toDouble();
            const double x = i * slot + slot / 2;
            p.drawLine(QPointF(x, mid - l * (mid - 3)),
                       QPointF(x, mid + r * (mid - 3)));
        }
        return pm;
    };
    m_dim = make(QColor(0x3A, 0x3F, 0x4A));
    m_bright = make(theme::signal());
}
void WaveformWidget::paintEvent(QPaintEvent *)
{
    if (m_dirty)
        rebuildCache();
    QPainter p(this);
    if (m_peaks.isEmpty()) {
        p.fillRect(rect(), theme::panel());
        p.setPen(theme::muted());
        p.setFont(theme::uiFont(12));
        p.drawText(rect(), Qt::AlignCenter,
                   m_scanning ? QStringLiteral("波形扫描中…")
                              : QStringLiteral("无波形"));
        return;
    }
    const double ratio = m_dragging ? m_dragRatio : m_progress;
    const int splitX = int(width() * std::clamp(ratio, 0.0, 1.0));
    p.drawPixmap(0, 0, m_dim);
    if (splitX > 0) {
        const double dpr = devicePixelRatioF();
        p.drawPixmap(QRect(0, 0, splitX, height()), m_bright,
                     QRect(0, 0, int(splitX * dpr), int(height() * dpr)));
    }
    p.setPen(theme::accent());
    p.drawLine(splitX, 0, splitX, height());
}
void WaveformWidget::emitSeek(const QPoint &pos)
{
    m_dragRatio = std::clamp(double(pos.x()) / (std::max)(1, width()), 0.0, 1.0);
    update();
}
void WaveformWidget::mousePressEvent(QMouseEvent *e)
{
    if (e->button() == Qt::LeftButton) { m_dragging = true; emitSeek(e->pos()); }
}
void WaveformWidget::mouseMoveEvent(QMouseEvent *e)
{
    if (m_dragging) emitSeek(e->pos());
}
void WaveformWidget::mouseReleaseEvent(QMouseEvent *)
{
    if (m_dragging && m_dragRatio >= 0) {
        m_progress = m_dragRatio;
        emit seekRequested(m_dragRatio);
    }
    m_dragging = false; m_dragRatio = -1; update();
}

// ---------------- 旋转碟 ----------------
DiscWidget::DiscWidget(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(120, 120);
    setAttribute(Qt::WA_OpaquePaintEvent);
}
void DiscWidget::advance(double deg)
{
    if (!m_spinning)
        return;
    m_angle = std::fmod(m_angle + deg, 360.0);
    update();
}
void DiscWidget::setSpinning(bool v) { m_spinning = v; update(); }
void DiscWidget::resizeEvent(QResizeEvent *) { rebuildDisc(); }
void DiscWidget::rebuildDisc()
{
    const int side = (std::min)(width(), height());
    if (side <= 0)
        return;
    m_disc = QPixmap(QSize(side, side) * devicePixelRatioF());
    m_disc.setDevicePixelRatio(devicePixelRatioF());
    m_disc.fill(Qt::transparent);
    QPainter p(&m_disc);
    p.setRenderHint(QPainter::Antialiasing);
    const QPointF c(side / 2.0, side / 2.0);
    const double r = side / 2.0 - 2;
    p.setBrush(QColor(0x14, 0x0E, 0x10));
    p.setPen(QPen(theme::line(), 1));
    p.drawEllipse(c, r, r);
    // 红色放射纹
    p.setPen(QPen(QColor(0x8E, 0x1B, 0x26), 2));
    for (int i = 0; i < 36; ++i) {
        const double a = i * 10.0 * kPi / 180.0;
        p.drawLine(QPointF(c.x() + r * 0.28 * std::cos(a), c.y() + r * 0.28 * std::sin(a)),
                   QPointF(c.x() + r * 0.92 * std::cos(a), c.y() + r * 0.92 * std::sin(a)));
    }
    p.setPen(QPen(QColor(0x2E, 0x32, 0x3C), 1));
    for (double f : {0.45, 0.62, 0.79, 0.95}) {
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(c, r * f, r * f);
    }
    // 高光弧
    p.setPen(QPen(QColor(255, 255, 255, 60), 6));
    p.drawArc(QRectF(c.x() - r * 0.8, c.y() - r * 0.8, r * 1.6, r * 1.6),
              100 * 16, 50 * 16);
    // 中心标
    p.setBrush(theme::accent());
    p.setPen(Qt::NoPen);
    p.drawEllipse(c, r * 0.16, r * 0.16);
    p.setBrush(theme::bg());
    p.drawEllipse(c, r * 0.05, r * 0.05);
}
void DiscWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), theme::panel());
    if (m_disc.isNull())
        rebuildDisc();
    const int side = (std::min)(width(), height());
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.translate(width() / 2.0, height() / 2.0);
    p.rotate(m_angle);
    p.drawPixmap(QRectF(-side / 2.0, -side / 2.0, side, side), m_disc,
                 QRectF(m_disc.rect()));
    if (m_spinning) {
        p.resetTransform();
        p.setBrush(theme::signal());
        p.setPen(Qt::NoPen);
        p.drawEllipse(QPointF(width() / 2.0, height() / 2.0), 3, 3);
    }
}
