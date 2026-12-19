#include "visual/VisualItems.h"

#include <QColor>
#include <QFont>
#include <QLinearGradient>
#include <QRadialGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QtMath>
#include <algorithm>
#include <cmath>

// DESIGN.md 色板（与 Theme.qml 一致）
namespace {
const QColor kBg(0x09, 0x0A, 0x0C);
const QColor kPanel(0x12, 0x14, 0x1A);
const QColor kPanel2(0x1A, 0x1D, 0x24);
const QColor kLine(0x2A, 0x2E, 0x38);
const QColor kInk(0xEC, 0xEA, 0xE6);
const QColor kMuted(0x8B, 0x90, 0x9A);
const QColor kAccent(0xD4, 0x2B, 0x3A);
const QColor kSignal(0x3D, 0xDB, 0xD9);
const QColor kGold(0xD4, 0xA8, 0x4B);

void insetPanel(QPainter *p, const QRectF &r)
{
    p->setPen(QPen(kLine, 1));
    p->setBrush(kPanel2);
    p->drawRect(r.adjusted(0.5, 0.5, -0.5, -0.5));
    p->setPen(QPen(QColor(0, 0, 0, 120), 1));
    p->drawLine(r.topLeft() + QPointF(1, 1), r.topRight() + QPointF(-1, 1));
}
} // namespace

// ---------------------------------------------------------------- LevelMeter
LevelMeterItem::LevelMeterItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
}
void LevelMeterItem::setLevelL(double v)
{
    m_l = std::clamp(v, 0.0, 1.0);
    m_peakL.update(visual::levelToNormalized(m_l));
    emit levelChanged();
    update();
}
void LevelMeterItem::setLevelR(double v)
{
    m_r = std::clamp(v, 0.0, 1.0);
    m_peakR.update(visual::levelToNormalized(m_r));
    emit levelChanged();
    update();
}
void LevelMeterItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    insetPanel(p, r);
    const double labelW = 20.0;
    const double scaleH = 16.0;
    const QRectF area = r.adjusted(8, 6, -8, -6 - scaleH);
    const double barH = (area.height() - 6) / 2.0;
    const double x0 = area.left() + labelW;
    const double w = area.width() - labelW;
    const double levels[2] = {m_l, m_r};
    const visual::PeakHold *peaks[2] = {&m_peakL, &m_peakR};
    const char *names[2] = {"L", "R"};
    QFont font(QStringLiteral("Consolas"), 10);
    p->setFont(font);
    for (int i = 0; i < 2; ++i) {
        const double y = area.top() + i * (barH + 6);
        p->setPen(kMuted);
        p->drawText(QRectF(area.left(), y, labelW, barH), Qt::AlignCenter,
                    QString::fromLatin1(names[i]));
        // 底槽 + 分段刻度
        p->setPen(Qt::NoPen);
        p->setBrush(kBg);
        p->drawRect(QRectF(x0, y, w, barH));
        const double norm = visual::levelToNormalized(levels[i]);
        QLinearGradient grad(x0, 0, x0 + w, 0);
        grad.setColorAt(0.0, kSignal);
        grad.setColorAt(0.72, kSignal);
        grad.setColorAt(0.86, kGold);
        grad.setColorAt(1.0, kAccent);
        p->setBrush(grad);
        p->drawRect(QRectF(x0, y, w * norm, barH));
        // 分段缝
        p->setPen(QPen(kPanel2, 1));
        for (int s = 1; s < 40; ++s) {
            const double sx = x0 + w * s / 40.0;
            p->drawLine(QPointF(sx, y), QPointF(sx, y + barH));
        }
        // 峰值保持线
        const double px = x0 + w * peaks[i]->peak;
        p->setPen(QPen(peaks[i]->peak > 0.92 ? kAccent : kInk, 2));
        p->drawLine(QPointF(px, y), QPointF(px, y + barH));
    }
    // dB 刻度
    p->setPen(kMuted);
    const int ticks[] = {-40, -30, -20, -10, -6, -3, 0};
    for (int db : ticks) {
        const double x = x0 + w * visual::dbToNormalized(db);
        p->drawLine(QPointF(x, area.bottom() + 2), QPointF(x, area.bottom() + 5));
        p->drawText(QRectF(x - 14, area.bottom() + 5, 28, scaleH),
                    Qt::AlignHCenter, QString::number(db));
    }
}

// ----------------------------------------------------------------- AnalogVu
AnalogVuItem::AnalogVuItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
}
void AnalogVuItem::setLevel(double v)
{
    m_level = std::clamp(v, 0.0, 1.0);
    // 量程 -40..+3dB，0dB 在约 93% 处，右侧红色过载区
    const double target = visual::dbToNormalized(visual::levelToDb(m_level, -40.0),
                                                  -40.0, 3.0);
    m_needle.step(target, 1.0 / 60.0);
    emit levelChanged();
    update();
}
void AnalogVuItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    insetPanel(p, r);
    const QPointF center(r.center().x(), r.bottom() - 18);
    const double radius = (std::min)(r.width() * 0.42, r.height() * 0.78);
    const double startDeg = 215.0; // 左下
    const double sweepDeg = 110.0; // 到右下偏上
    auto pointAt = [&](double norm, double rad) {
        const double radAngle = qDegreesToRadians(startDeg - sweepDeg * norm);
        return center + QPointF(std::cos(radAngle) * rad, -std::sin(radAngle) * rad);
    };
    // 刻度弧（正常青、过载红）
    p->setBrush(Qt::NoBrush);
    const double zeroNorm = visual::dbToNormalized(0.0, -40.0, 3.0);
    p->setPen(QPen(kSignal, 2));
    p->drawArc(QRectF(center.x() - radius, center.y() - radius, radius * 2, radius * 2),
               static_cast<int>(startDeg * 16),
               static_cast<int>(-sweepDeg * zeroNorm * 16));
    p->setPen(QPen(kAccent, 3));
    p->drawArc(QRectF(center.x() - radius, center.y() - radius, radius * 2, radius * 2),
               static_cast<int>((startDeg - sweepDeg * zeroNorm) * 16),
               static_cast<int>(-sweepDeg * (1.0 - zeroNorm) * 16));
    // 刻度 + 数字
    QFont font(QStringLiteral("Consolas"), 10);
    p->setFont(font);
    const int ticks[] = {-40, -30, -20, -10, -6, -3, 0, 3};
    for (int db : ticks) {
        const double norm = visual::dbToNormalized(db, -40.0, 3.0);
        p->setPen(QPen(db >= 0 ? kAccent : kMuted, 1));
        p->drawLine(pointAt(norm, radius - 6), pointAt(norm, radius + 2));
        const QPointF tp = pointAt(norm, radius + 12);
        p->drawText(QRectF(tp.x() - 14, tp.y() - 7, 28, 14), Qt::AlignCenter,
                    QString::number(db));
    }
    // 指针
    const double norm = std::clamp(m_needle.angle, 0.0, 1.0);
    p->setPen(QPen(norm > zeroNorm ? kAccent : kInk, 2));
    p->drawLine(center, pointAt(norm, radius - 4));
    p->setPen(Qt::NoPen);
    p->setBrush(kGold);
    p->drawEllipse(center, 5, 5);
    p->setPen(kMuted);
    QFont label(QStringLiteral("Consolas"), 11, QFont::Bold);
    p->setFont(label);
    p->drawText(QRectF(r.left(), center.y() - radius * 0.45, r.width(), 16),
                Qt::AlignHCenter, QStringLiteral("VU"));
}

// ----------------------------------------------------------------- Spectrum
SpectrumItem::SpectrumItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
}
void SpectrumItem::setValues(const QVariantList &v)
{
    m_values = v;
    if (m_caps.size() != static_cast<std::size_t>(v.size()))
        m_caps.assign(static_cast<std::size_t>(v.size()), visual::PeakHold{});
    for (int i = 0; i < v.size(); ++i)
        m_caps[static_cast<std::size_t>(i)].update(v[i].toDouble(), 30, 0.006);
    emit valuesChanged();
    update();
}
void SpectrumItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    insetPanel(p, r);
    const QRectF area = r.adjusted(8, 8, -8, -8);
    const int n = m_values.size();
    if (n == 0)
        return;
    const double gap = 2.0;
    const double barW = (area.width() - gap * (n - 1)) / n;
    for (int i = 0; i < n; ++i) {
        const double v = std::clamp(m_values[i].toDouble(), 0.0, 1.0);
        const double x = area.left() + i * (barW + gap);
        const double h = area.height() * v;
        QLinearGradient grad(0, area.bottom(), 0, area.top());
        grad.setColorAt(0.0, kSignal);
        grad.setColorAt(0.75, kSignal);
        grad.setColorAt(1.0, kGold);
        p->setPen(Qt::NoPen);
        p->setBrush(grad);
        p->drawRect(QRectF(x, area.bottom() - h, barW, h));
        // 峰值帽
        const double capY = area.bottom() - area.height()
            * m_caps[static_cast<std::size_t>(i)].peak;
        p->setBrush(kGold);
        p->drawRect(QRectF(x, capY - 2, barW, 2));
    }
}

// ----------------------------------------------------------------- Waveform
WaveformItem::WaveformItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
    setAcceptedMouseButtons(Qt::LeftButton);
}
void WaveformItem::setPeaks(const QVariantList &v)
{
    m_peaks = v;
    emit peaksChanged();
    update();
}
void WaveformItem::setProgress(double v)
{
    m_progress = std::clamp(v, 0.0, 1.0);
    emit progressChanged();
    update();
}
void WaveformItem::setScanning(bool v)
{
    m_scanning = v;
    emit scanningChanged();
    update();
}
void WaveformItem::emitSeek(const QPointF &pos)
{
    if (width() <= 0)
        return;
    m_dragRatio = std::clamp(pos.x() / width(), 0.0, 1.0);
    emit seekRequested(m_dragRatio);
    update();
}
void WaveformItem::mousePressEvent(QMouseEvent *e)
{
    m_dragging = true;
    emitSeek(e->position());
}
void WaveformItem::mouseMoveEvent(QMouseEvent *e)
{
    if (m_dragging)
        emitSeek(e->position());
}
void WaveformItem::mouseReleaseEvent(QMouseEvent *)
{
    m_dragging = false;
    m_dragRatio = -1.0;
    update();
}
void WaveformItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    insetPanel(p, r);
    const QRectF area = r.adjusted(6, 6, -6, -6);
    const double midY = area.center().y();
    const int buckets = m_peaks.size() / 2;
    if (buckets == 0) {
        p->setPen(kMuted);
        QFont font(QStringLiteral("Microsoft YaHei UI"), 11);
        p->setFont(font);
        p->drawText(area, Qt::AlignCenter,
                    m_scanning ? QStringLiteral("波形扫描中…")
                               : QStringLiteral("波形"));
        // 无波形时也画进度线，保证可拖拽定位
        p->setPen(QPen(kLine, 2));
        p->drawLine(QPointF(area.left(), midY), QPointF(area.right(), midY));
    } else {
        const double barW = area.width() / buckets;
        const double halfH = area.height() / 2.0 - 2;
        const double playedX = area.left() + area.width()
            * (m_dragging && m_dragRatio >= 0 ? m_dragRatio : m_progress);
        for (int i = 0; i < buckets; ++i) {
            const double x = area.left() + i * barW;
            const double pl = std::clamp(m_peaks[i * 2].toDouble(), 0.0, 1.0);
            const double pr = std::clamp(m_peaks[i * 2 + 1].toDouble(), 0.0, 1.0);
            p->setPen(Qt::NoPen);
            p->setBrush(x <= playedX ? kSignal : QColor(0x3A, 0x3F, 0x4A));
            const double w = (std::max)(1.0, barW - 0.5);
            p->drawRect(QRectF(x, midY - halfH * pl, w,
                               (std::max)(1.0, halfH * pl)));
            p->drawRect(QRectF(x, midY, w, (std::max)(1.0, halfH * pr)));
        }
    }
    // 播放头
    const double ratio = m_dragging && m_dragRatio >= 0 ? m_dragRatio : m_progress;
    const double hx = area.left() + area.width() * ratio;
    p->setPen(QPen(kAccent, 2));
    p->drawLine(QPointF(hx, area.top()), QPointF(hx, area.bottom()));
}

// ------------------------------------------------------------------ DiscBay
DiscBayItem::DiscBayItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
}
void DiscBayItem::setCoverPath(const QString &v)
{
    if (m_coverPath == v)
        return;
    m_coverPath = v;
    m_cover = v.isEmpty() ? QImage() : QImage(v);
    emit coverPathChanged();
    update();
}
void DiscBayItem::setAngle(double v)
{
    m_angle = v;
    emit angleChanged();
    update();
}
void DiscBayItem::setSpinning(bool v)
{
    m_spinning = v;
    emit spinningChanged();
    update();
}
void DiscBayItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    const QPointF center = r.center();
    const double radius = (std::min)(r.width(), r.height()) / 2.0 - 4;
    // 舱体外圈
    p->setPen(QPen(kLine, 1));
    p->setBrush(kPanel);
    p->drawEllipse(center, radius + 3, radius + 3);
    p->save();
    p->translate(center);
    p->rotate(m_angle);
    // 碟面
    QRadialGradient disc(0, 0, radius);
    disc.setColorAt(0.0, QColor(0x22, 0x25, 0x2E));
    disc.setColorAt(0.7, QColor(0x10, 0x12, 0x16));
    disc.setColorAt(1.0, QColor(0x1C, 0x1F, 0x27));
    p->setPen(Qt::NoPen);
    p->setBrush(disc);
    p->drawEllipse(QPointF(0, 0), radius, radius);
    if (!m_cover.isNull()) {
        // 封面圆形裁切（占碟面内圈）
        const double coverR = radius * 0.72;
        QPainterPath clip;
        clip.addEllipse(QPointF(0, 0), coverR, coverR);
        p->save();
        p->setClipPath(clip);
        p->drawImage(QRectF(-coverR, -coverR, coverR * 2, coverR * 2), m_cover);
        p->restore();
    }
    // 同心纹
    p->setBrush(Qt::NoBrush);
    for (double f = 0.78; f < 0.99; f += 0.05) {
        p->setPen(QPen(QColor(255, 255, 255, 14), 1));
        p->drawEllipse(QPointF(0, 0), radius * f, radius * f);
    }
    // 高光弧
    p->setPen(QPen(QColor(255, 255, 255, 36), 6));
    p->drawArc(QRectF(-radius * 0.9, -radius * 0.9, radius * 1.8, radius * 1.8),
               30 * 16, 50 * 16);
    // 中心标
    p->setPen(QPen(kGold, 1));
    p->setBrush(kPanel2);
    p->drawEllipse(QPointF(0, 0), radius * 0.16, radius * 0.16);
    if (m_cover.isNull()) {
        p->setPen(kGold);
        QFont font(QStringLiteral("Microsoft YaHei UI"),
                   static_cast<int>(radius * 0.11), QFont::Bold);
        p->setFont(font);
        p->drawText(QRectF(-radius * 0.16, -radius * 0.08, radius * 0.32,
                           radius * 0.16),
                    Qt::AlignCenter, QStringLiteral("JT"));
    }
    p->restore();
    // 中心轴点（不随碟转）
    p->setPen(Qt::NoPen);
    p->setBrush(m_spinning ? kSignal : kMuted);
    p->drawEllipse(center, 3, 3);
}
