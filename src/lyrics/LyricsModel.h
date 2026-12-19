#pragma once

#include <QAbstractListModel>
#include <QString>
#include <QVector>

// 本地歌词模型（基础版，提前到界面重构阶段）：
// 歌曲同名 .lrc 解析（多时间标签、[offset:]、ti/ar/al 元信息），
// 按播放位置滚动高亮。在线歌词（网易云/QQ）阶段5再接，届时只换数据源。
// 暴露给 QML 为 `lyrics`，delegate 角色：text / time / isCurrent。
class LyricsModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(bool hasLyrics READ hasLyrics NOTIFY lyricsChanged)
    Q_PROPERTY(int currentIndex READ currentIndex NOTIFY currentIndexChanged)
    Q_PROPERTY(int lineCount READ lineCount NOTIFY lyricsChanged)
    Q_PROPERTY(QString sourceLabel READ sourceLabel NOTIFY lyricsChanged)
    Q_PROPERTY(QString title READ title NOTIFY lyricsChanged)
    Q_PROPERTY(QString artist READ artist NOTIFY lyricsChanged)
    Q_PROPERTY(QString album READ album NOTIFY lyricsChanged)

public:
    enum Roles {
        TextRole = Qt::UserRole + 1,
        TimeRole,
        CurrentRole,
    };
    Q_ENUM(Roles)

    struct Line {
        double time = 0.0; // 秒
        QString text;
    };

    explicit LyricsModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    bool hasLyrics() const { return !m_lines.isEmpty(); }
    int currentIndex() const { return m_current; }
    int lineCount() const { return int(m_lines.size()); }
    QString sourceLabel() const { return m_sourceLabel; }
    QString title() const { return m_title; }
    QString artist() const { return m_artist; }
    QString album() const { return m_album; }
    const QVector<Line> &lines() const { return m_lines; }

    // 位置（秒）对应的当前行（-1 = 第一行之前），纯逻辑供测试
    int indexAt(double seconds) const;

public slots:
    // 按歌曲路径找同名 .lrc（同目录、同主名，大小写扩展名都试），找不到清空
    bool loadForTrack(const QString &trackPath);
    // 直接解析 LRC 文本（测试与后续在线歌词共用）
    bool loadFromText(const QString &text, const QString &sourceLabel = QString());
    void clear();
    // 无歌词时的状态标签（如「搜索歌词…」「未找到歌词」），界面左上显示
    void setStatusLabel(const QString &label);
    // 播放位置更新（秒）：只在当前行变化时发信号，30fps 调用也便宜
    void setPosition(double seconds);

signals:
    void lyricsChanged();
    void currentIndexChanged();

private:
    QVector<Line> m_lines;
    int m_current = -1;
    QString m_sourceLabel;
    QString m_title;
    QString m_artist;
    QString m_album;
};
