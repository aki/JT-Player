#include "ui/LyricsWidget.h"
#include "lyrics/LyricsModel.h"
#include "ui/Theme.h"

#include <QMouseEvent>
#include <QPainter>
#include <algorithm>

LyricsWidget::LyricsWidget(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(360, 300);
    setAttribute(Qt::WA_OpaquePaintEvent);
}
void LyricsWidget::setModel(LyricsModel *model)
{
    m_model = model;
    if (m_model) {
        connect(m_model, &LyricsModel::lyricsChanged, this,
                QOverload<>::of(&QWidget::update));
        connect(m_model, &LyricsModel::currentIndexChanged, this,
                QOverload<>::of(&QWidget::update));
    }
}
void LyricsWidget::setCover(const QPixmap &cover)
{
    m_cover = cover;
    rebuildBackground();
    update();
}
void LyricsWidget::setPlaceholder(const QString &title, const QString &artist)
{
    m_title = title; m_artist = artist; update();
}
void LyricsWidget::setPlaying(bool playing)
{
    if (m_playing != playing) { m_playing = playing; update(); }
}
void LyricsWidget::setFontSize(int px)
{
    px = qBound(14, px, 40);
    if (m_fontSize != px) { m_fontSize = px; update(); }
}
void LyricsWidget::setCurrentColor(const QColor &color)
{
    if (color.isValid() && m_currentColor != color) {
        m_currentColor = color;
        update();
    }
}
void LyricsWidget::resizeEvent(QResizeEvent *) { rebuildBackground(); }
void LyricsWidget::rebuildBackground()
{
    if (width() <= 0 || height() <= 0)
        return;
    m_bg = QPixmap(size() * devicePixelRatioF());
    m_bg.setDevicePixelRatio(devicePixelRatioF());
    m_bg.fill(theme::bg());
    if (m_cover.isNull())
        return;
    QPainter p(&m_bg);
    // 封面铺满裁切（源图已 <=640，拉伸即模糊，不做实时滤镜）
    const QPixmap scaled = m_cover.scaled(size(), Qt::KeepAspectRatioByExpanding,
                                          Qt::SmoothTransformation);
    p.drawPixmap((width() - scaled.width()) / 2,
                 (height() - scaled.height()) / 2, scaled);
    p.fillRect(rect(), QColor(5, 6, 8, 185)); // 压暗保歌词可读
}
void LyricsWidget::paintEvent(QPaintEvent *)
{
    if (m_bg.isNull())
        rebuildBackground();
    QPainter p(this);
    p.drawPixmap(0, 0, m_bg);
    // 左上来源标签
    p.setFont(theme::uiFont(11));
    const QString src = (m_model && !m_model->sourceLabel().isEmpty())
        ? m_model->sourceLabel() : QStringLiteral("歌词");
    const QRect tag(10, 8, p.fontMetrics().horizontalAdvance(src) + 16, 20);
    p.fillRect(tag, QColor(0, 0, 0, 120));
    p.setPen(theme::gold());
    p.drawText(tag, Qt::AlignCenter, src);
    // 右下播放状态小标
    p.setPen(theme::muted());
    p.setFont(theme::monoFont(10));
    p.drawText(QRect(width() - 90, height() - 26, 80, 18),
               Qt::AlignRight, m_playing ? QStringLiteral("PLAYING")
                                         : QStringLiteral("PAUSE"));

    if (!m_model || !m_model->hasLyrics()) {
        p.setPen(theme::ink());
        p.setFont(theme::uiFont(26, true));
        p.drawText(QRect(20, height() / 2 - 44, width() - 40, 40),
                   Qt::AlignCenter,
                   m_title.isEmpty() ? QStringLiteral("JT Player") : m_title);
        p.setPen(theme::muted());
        p.setFont(theme::uiFont(15));
        p.drawText(QRect(20, height() / 2 + 4, width() - 40, 26),
                   Qt::AlignCenter, m_artist);
        return;
    }
    const auto &lines = m_model->lines();
    const int cur = (std::max)(0, m_model->currentIndex());
    const int lineH = m_fontSize + 12;
    const int visible = height() / lineH + 2;
    const int start = std::clamp(cur - visible / 2, 0,
                                 (std::max)(0, int(lines.size()) - visible));
    for (int i = start; i < int(lines.size()) && i < start + visible; ++i) {
        const int y = height() / 2 + (i - cur) * lineH - lineH / 2;
        const int dist = std::abs(i - cur);
        if (i == cur) {
            p.setPen(m_currentColor);
            p.setFont(theme::uiFont(m_fontSize, true));
        } else {
            QColor c = theme::ink();
            c.setAlpha(std::clamp(200 - dist * 28, 60, 200));
            p.setPen(c);
            p.setFont(theme::uiFont(qMax(12, m_fontSize * 2 / 3)));
        }
        p.drawText(QRect(30, y, width() - 60, lineH),
                   Qt::AlignCenter, lines[i].text);
    }
}
void LyricsWidget::mousePressEvent(QMouseEvent *e)
{
    if (!m_model || !m_model->hasLyrics())
        return;
    const int lineH = m_fontSize + 12;
    const int cur = (std::max)(0, m_model->currentIndex());
    const int idx = cur + int(std::lround(
        double(e->pos().y() - height() / 2) / lineH));
    if (idx >= 0 && idx < m_model->lineCount())
        emit seekRequested(m_model->lines()[idx].time);
}
