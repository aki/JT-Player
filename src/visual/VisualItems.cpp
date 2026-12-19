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
    setRenderTarget(QQuickPaintedItem::FramebufferObject);
}
void LevelMeterItem::setLevelL(double v)
{
    v = std::clamp(v, 0.0, 1.0);
    if (v == m_l && m_peakL.peak <= visual::levelToNormalized(v))
        return; // 静音/暂停归零后不再触发重绘
    m_l = v;
    m_peakL.update(visual::levelToNormalized(m_l), 24, 0.008);
    emit levelChanged();
    update();
}
void LevelMeterItem::setLevelR(double v)
{
    v = std::clamp(v, 0.0, 1.0);
    if (v == m_r && m_peakR.peak <= visual::levelToNormalized(v))
        return;
    m_r = v;
    m_peakR.update(visual::levelToNormalized(m_r), 24, 0.008);
    emit levelChanged();
    update();
}
void LevelMeterItem::reset()
{
    m_l = m_r = 0.0;
    m_peakL.reset();
    m_peakR.reset();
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
    QLinearGradient grad(x0, 0, x0 + w, 0);
    grad.setColorAt(0.0, kSignal);
    grad.setColorAt(0.72, kSignal);
    grad.setColorAt(0.86, kGold);
    grad.setColorAt(1.0, kAccent);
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
    setRenderTarget(QQuickPaintedItem::FramebufferObject);
}
void AnalogVuItem::setLevel(double v)
{
    m_level = std::clamp(v, 0.0, 1.0);
    // 量程 -40..+3dB，0dB 在约 93% 处，右侧红色过载区
    const double target = visual::dbToNormalized(visual::levelToDb(m_level, -40.0),
                                                  -40.0, 3.0);
    m_needle.step(target, 1.0 / 30.0);
    if (target == 0.0 && std::abs(m_needle.angle) < 0.001
        && std::abs(m_needle.velocity) < 0.001)
        return; // 指针已归零静止，不再重绘
    emit levelChanged();
    update();
}
void AnalogVuItem::reset()
{
    m_level = 0.0;
    m_needle.reset();
    emit levelChanged();
    update();
}
void AnalogVuItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    const QSize sz = r.size().toSize();
    if (sz.isEmpty())
        return;
    // 表盘静态层缓存：面板/刻度弧/数字只在尺寸变化时重画，
    // 每帧只合成缓存 + 指针，避免 30fps 全量重绘文字与弧线。
    if (m_faceCache.size() != sz) {
        m_faceCache = QImage(sz, QImage::Format_ARGB32_Premultiplied);
        m_faceCache.fill(Qt::transparent);
        QPainter fp(&m_faceCache);
        fp.setRenderHint(QPainter::Antialiasing);
        insetPanel(&fp, r);
        const QPointF center(r.center().x(), r.bottom() - 14);
        const double radius = (std::min)(r.width() * 0.42, r.height() * 0.80);
        const double startDeg = 215.0;
        const double sweepDeg = 110.0;
        auto pointAt = [&](double norm, double rad) {
            const double radAngle = qDegreesToRadians(startDeg - sweepDeg * norm);
            return center + QPointF(std::cos(radAngle) * rad,
                                    -std::sin(radAngle) * rad);
        };
        fp.setBrush(Qt::NoBrush);
        const double zeroNorm = visual::dbToNormalized(0.0, -40.0, 3.0);
        fp.setPen(QPen(kSignal, 2));
        fp.drawArc(QRectF(center.x() - radius, center.y() - radius,
                          radius * 2, radius * 2),
                   static_cast<int>(startDeg * 16),
                   static_cast<int>(-sweepDeg * zeroNorm * 16));
        fp.setPen(QPen(kAccent, 3));
        fp.drawArc(QRectF(center.x() - radius, center.y() - radius,
                          radius * 2, radius * 2),
                   static_cast<int>((startDeg - sweepDeg * zeroNorm) * 16),
                   static_cast<int>(-sweepDeg * (1.0 - zeroNorm) * 16));
        QFont font(QStringLiteral("Consolas"), 9);
        fp.setFont(font);
        const int ticks[] = {-40, -30, -20, -10, -6, -3, 0, 3};
        for (int db : ticks) {
            const double norm = visual::dbToNormalized(db, -40.0, 3.0);
            fp.setPen(QPen(db >= 0 ? kAccent : kMuted, 1));
            fp.drawLine(pointAt(norm, radius - 5), pointAt(norm, radius + 2));
            const QPointF tp = pointAt(norm, radius + 11);
            fp.drawText(QRectF(tp.x() - 14, tp.y() - 7, 28, 14),
                        Qt::AlignCenter, QString::number(db));
        }
        fp.setPen(kMuted);
        QFont label(QStringLiteral("Consolas"), 10, QFont::Bold);
        fp.setFont(label);
        fp.drawText(QRectF(r.left(), center.y() - radius * 0.42, r.width(), 14),
                    Qt::AlignHCenter, QStringLiteral("VU"));
    }
    p->drawImage(QPointF(0, 0), m_faceCache);
    const QPointF center(r.center().x(), r.bottom() - 14);
    const double radius = (std::min)(r.width() * 0.42, r.height() * 0.80);
    const double startDeg = 215.0;
    const double sweepDeg = 110.0;
    const double norm = std::clamp(m_needle.angle, 0.0, 1.0);
    const double radAngle = qDegreesToRadians(startDeg - sweepDeg * norm);
    const QPointF tip = center + QPointF(std::cos(radAngle) * (radius - 4),
                                         -std::sin(radAngle) * (radius - 4));
    const double zeroNorm = visual::dbToNormalized(0.0, -40.0, 3.0);
    p->setPen(QPen(norm > zeroNorm ? kAccent : kInk, 2));
    p->drawLine(center, tip);
    p->setPen(Qt::NoPen);
    p->setBrush(kGold);
    p->drawEllipse(center, 4, 4);
}

// ----------------------------------------------------------------- Spectrum
SpectrumItem::SpectrumItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
    setRenderTarget(QQuickPaintedItem::FramebufferObject);
}
void SpectrumItem::setValues(const QVariantList &v)
{
    m_values = v;
    if (m_caps.size() != static_cast<std::size_t>(v.size()))
        m_caps.assign(static_cast<std::size_t>(v.size()), visual::PeakHold{});
    for (int i = 0; i < v.size(); ++i)
        m_caps[static_cast<std::size_t>(i)].update(v[i].toDouble(), 15, 0.012);
    emit valuesChanged();
    update();
}
void SpectrumItem::reset()
{
    m_values = QVariantList(32, 0.0);
    for (auto &cap : m_caps)
        cap.reset();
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
    QLinearGradient grad(0, area.bottom(), 0, area.top());
    grad.setColorAt(0.0, kSignal);
    grad.setColorAt(0.75, kSignal);
    grad.setColorAt(1.0, kGold);
    for (int i = 0; i < n; ++i) {
        const double v = std::clamp(m_values[i].toDouble(), 0.0, 1.0);
        const double x = area.left() + i * (barW + gap);
        const double h = area.height() * v;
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
    setRenderTarget(QQuickPaintedItem::FramebufferObject);
    setAcceptedMouseButtons(Qt::LeftButton);
}
void WaveformItem::setPeaks(const QVariantList &v)
{
    m_peaks = v;
    m_cacheDirty = true;
    emit peaksChanged();
    update();
}
void WaveformItem::setProgress(double v)
{
    v = std::clamp(v, 0.0, 1.0);
    // 播放头移动不足半像素不重绘（30fps 下长曲目尤其省）
    if (!m_dragging && width() > 0 && std::abs(v - m_progress) * width() < 0.5) {
        m_progress = v;
        return;
    }
    m_progress = v;
    emit progressChanged();
    update();
}
void WaveformItem::setScanning(bool v)
{
    if (m_scanning == v)
        return;
    m_scanning = v;
    m_cacheDirty = true;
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

// 静态层：900 桶双声道柱只画进缓存图（暗/青两版），
// 每帧 paint 只做两次 drawImage（青版按播放头裁剪）+ 播放头线。
void WaveformItem::rebuildCache(const QSize &size)
{
    m_dimCache = QImage(size, QImage::Format_ARGB32_Premultiplied);
    m_brightCache = QImage(size, QImage::Format_ARGB32_Premultiplied);
    m_dimCache.fill(Qt::transparent);
    m_brightCache.fill(Qt::transparent);
    const QRectF r(QPointF(0, 0), QSizeF(size));
    const QRectF area = r.adjusted(6, 6, -6, -6);
    const double midY = area.center().y();
    const int buckets = m_peaks.size() / 2;
    QPainter dim(&m_dimCache);
    QPainter bright(&m_brightCache);
    insetPanel(&dim, r);
    if (buckets == 0) {
        dim.setPen(kMuted);
        QFont font(QStringLiteral("Microsoft YaHei UI"), 11);
        dim.setFont(font);
        dim.drawText(area, Qt::AlignCenter,
                     m_scanning ? QStringLiteral("波形扫描中…")
                                : QStringLiteral("波形"));
        dim.setPen(QPen(kLine, 2));
        dim.drawLine(QPointF(area.left(), midY), QPointF(area.right(), midY));
        dim.end(); // 先结束 dim 绘制再读缓存图
        bright.drawImage(QPointF(0, 0), m_dimCache);
    } else {
        const double barW = area.width() / buckets;
        const double halfH = area.height() / 2.0 - 2;
        dim.setPen(Qt::NoPen);
        bright.setPen(Qt::NoPen);
        dim.setBrush(QColor(0x3A, 0x3F, 0x4A));
        bright.setBrush(kSignal);
        for (int i = 0; i < buckets; ++i) {
            const double x = area.left() + i * barW;
            const double pl = std::clamp(m_peaks[i * 2].toDouble(), 0.0, 1.0);
            const double pr = std::clamp(m_peaks[i * 2 + 1].toDouble(), 0.0, 1.0);
            const double w = (std::max)(1.0, barW - 0.5);
            const QRectF top(x, midY - halfH * pl, w, (std::max)(1.0, halfH * pl));
            const QRectF bottom(x, midY, w, (std::max)(1.0, halfH * pr));
            dim.drawRect(top);
            dim.drawRect(bottom);
            bright.drawRect(top);
            bright.drawRect(bottom);
        }
    }
    m_cacheDirty = false;
}

void WaveformItem::paint(QPainter *p)
{
    const QRectF r = boundingRect();
    const QSize sz = r.size().toSize();
    if (sz.isEmpty())
        return;
    if (m_cacheDirty || m_dimCache.size() != sz)
        rebuildCache(sz);
    const QRectF area = r.adjusted(6, 6, -6, -6);
    const double ratio = m_dragging && m_dragRatio >= 0 ? m_dragRatio : m_progress;
    const double hx = area.left() + area.width() * ratio;
    p->drawImage(QPointF(0, 0), m_dimCache);
    if (hx > area.left()) {
        p->save();
        p->setClipRect(QRectF(r.left(), r.top(), hx - r.left(), r.height()));
        p->drawImage(QPointF(0, 0), m_brightCache);
        p->restore();
    }
    p->setPen(QPen(kAccent, 2));
    p->drawLine(QPointF(hx, area.top()), QPointF(hx, area.bottom()));
}

// ------------------------------------------------------------------ DiscBay
DiscBayItem::DiscBayItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
    setRenderTarget(QQuickPaintedItem::FramebufferObject);
}
void DiscBayItem::setCoverPath(const QString &v)
{
    if (m_coverPath == v)
        return;
    m_coverPath = v;
    emit coverPathChanged();
    update();
}
void DiscBayItem::setAngle(double v)
{
    if (v == m_angle)
        return;
    m_angle = v;
    emit angleChanged();
    update();
}
void DiscBayItem::setSpinning(bool v)
{
    if (m_spinning == v)
        return;
    m_spinning = v;
    emit spinningChanged();
    update();
}
void DiscBayItem::paint(QPainter *p)
{
    // JS 版 CD-CHAMBER：深红碟面 + 放射纹，播放时旋转；封面在碟旁方形显示。
    const QRectF r = boundingRect();
    const QPointF center = r.center();
    const double radius = (std::min)(r.width(), r.height()) / 2.0 - 2;
    if (radius <= 0)
        return;
    p->setPen(QPen(kLine, 1));
    p->setBrush(kPanel2);
    p->drawEllipse(center, radius + 1, radius + 1);
    p->save();
    p->translate(center);
    p->rotate(m_angle);
    QRadialGradient disc(0, 0, radius);
    disc.setColorAt(0.0, QColor(0x5A, 0x0E, 0x16));
    disc.setColorAt(0.55, QColor(0x8E, 0x14, 0x22));
    disc.setColorAt(0.85, QColor(0x4A, 0x0A, 0x12));
    disc.setColorAt(1.0, QColor(0x2A, 0x06, 0x0A));
    p->setPen(Qt::NoPen);
    p->setBrush(disc);
    p->drawEllipse(QPointF(0, 0), radius, radius);
    // 放射纹（随碟转，观感上能看出旋转）
    p->setPen(QPen(QColor(0, 0, 0, 90), 2));
    for (int i = 0; i < 24; ++i) {
        const double a = qDegreesToRadians(i * 15.0);
        p->drawLine(QPointF(std::cos(a) * radius * 0.22,
                            std::sin(a) * radius * 0.22),
                    QPointF(std::cos(a) * radius * 0.97,
                            std::sin(a) * radius * 0.97));
    }
    // 高光弧
    p->setPen(QPen(QColor(255, 255, 255, 40), 5));
    p->drawArc(QRectF(-radius * 0.88, -radius * 0.88, radius * 1.76, radius * 1.76),
               25 * 16, 45 * 16);
    // 中心黑孔 + 红轴
    p->setPen(Qt::NoPen);
    p->setBrush(QColor(0x0A, 0x0A, 0x0C));
    p->drawEllipse(QPointF(0, 0), radius * 0.20, radius * 0.20);
    p->setBrush(kAccent);
    p->drawEllipse(QPointF(0, 0), radius * 0.07, radius * 0.07);
    p->restore();
    if (!m_spinning) {
        p->setPen(Qt::NoPen);
        p->setBrush(QColor(0, 0, 0, 90));
        p->drawEllipse(center, radius, radius);
    }
}
