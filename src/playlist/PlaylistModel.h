#pragma once

#include <QAbstractListModel>
#include <QList>
#include <QString>
#include <QUrl>
#include <QVariantList>
#include <atomic>
#include <thread>

#include "playlist/Track.h"

// 播放列表模型：增删、文件夹递归扫描、搜索过滤、拖拽排序、JSON 持久化。
// 内部保存全部曲目（source 索引），搜索时 row 是过滤后的可见索引；
// currentIndex 始终指 source 索引，currentRow 是它在当前过滤下的可见行（-1 不可见）。
class PlaylistModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY countChanged)
    Q_PROPERTY(int currentIndex READ currentIndex WRITE setCurrentIndex NOTIFY currentIndexChanged)
    Q_PROPERTY(int currentRow READ currentRow NOTIFY currentIndexChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)

public:
    enum Roles {
        TitleRole = Qt::UserRole + 1,
        ArtistRole,
        PathRole,
        DurationRole,
        CurrentRole,
        SourceIndexRole,
    };
    Q_ENUM(Roles)

    explicit PlaylistModel(QObject *parent = nullptr);
    ~PlaylistModel() override;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return int(m_visible.size()); }      // 过滤后可见数
    int totalCount() const { return int(m_tracks.size()); }  // 全部曲目数
    int currentIndex() const { return m_current; }
    int currentRow() const;
    QString filter() const { return m_filter; }

    const QList<Track> &tracks() const { return m_tracks; }
    Track trackAt(int sourceIndex) const;
    int sourceIndexAtRow(int row) const;

    // 持久化文件路径（默认 AppDataLocation/playlist.json，测试可改临时文件）
    void setStoragePath(const QString &path) { m_storagePath = path; }
    QString storagePath() const { return m_storagePath; }

public slots:
    void setCurrentIndex(int sourceIndex);
    void setFilter(const QString &filter);

    // 添加文件（去重：同路径已存在则跳过），返回新增数
    int addFiles(const QList<QUrl> &urls);
    int addPaths(const QStringList &paths);
    // 文件夹递归扫描支持的音频文件并添加，返回新增数
    int addFolder(const QUrl &url);
    int addFolderPath(const QString &dirPath);

    // 按可见行删除（多选删除）；删除当前曲时 currentIndex 置 -1
    void removeRowsAt(const QVariantList &rows);
    void removeSourceIndices(const QList<int> &indices);
    void clear();

    // 拖拽排序：可见行 from 移到 to（过滤状态下同样可用，按可见序列重排）
    void moveRow(int fromRow, int toRow);

    bool save() const;
    bool load();

    // 后台标签扫描结果回填（按路径匹配，标题/歌手/专辑/时长）
    void updateTrackTags(const QString &path, const QString &title,
                         const QString &artist, const QString &album,
                         double duration);

signals:
    void countChanged();
    void currentIndexChanged();
    void filterChanged();
    void tracksChanged();

private:
    void rebuildVisible();
    void queueTagScan(const QStringList &paths);
    bool matches(const Track &t) const;
    static Track makeTrack(const QString &path);

    QList<Track> m_tracks;
    QList<int> m_visible; // 可见行 -> source 索引
    int m_current = -1;
    QString m_filter;
    QString m_storagePath;
    std::thread m_tagThread;
    std::atomic<bool> m_tagStop{false};
    std::atomic<unsigned> m_tagGeneration{0};
};
