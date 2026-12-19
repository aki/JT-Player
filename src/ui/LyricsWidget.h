#pragma once
// 中央歌词大屏：封面压暗背景（缓存 QPixmap，尺寸/封面变化才重建）+
// 歌词居中滚动高亮，点击行跳转。只在当前行变化时重绘。
#include <QColor>
#include <QPixmap>
#include <QWidget>

class LyricsModel;

class LyricsWidget : public QWidget
{
    Q_OBJECT
public:
    explicit LyricsWidget(QWidget *parent = nullptr);
    void setModel(LyricsModel *model);
    void setCover(const QPixmap &cover); // 已缩放封面，可为空
    void setPlaceholder(const QString &title, const QString &artist);
    void setPlaying(bool playing);
    void setFontSize(int px);          // 当前行字号（邻行按比例）
    void setCurrentColor(const QColor &color);
signals:
    void seekRequested(double seconds);
protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void mousePressEvent(QMouseEvent *e) override;
private:
    void rebuildBackground();
    LyricsModel *m_model = nullptr;
    QPixmap m_cover;
    QPixmap m_bg; // 压暗背景缓存
    QString m_title, m_artist;
    bool m_playing = false;
    int m_fontSize = 24;
    QColor m_currentColor = QColor(0x3D, 0xDB, 0xD9);
};
