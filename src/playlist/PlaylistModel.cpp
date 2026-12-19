#include "playlist/PlaylistModel.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QStandardPaths>

#include <algorithm>

#include "audio/PlayerEngine.h"

PlaylistModel::PlaylistModel(QObject *parent)
    : QAbstractListModel(parent)
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    m_storagePath = dir + QStringLiteral("/playlist.json");
}

int PlaylistModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_visible.size());
}

QVariant PlaylistModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_visible.size())
        return {};
    const int src = m_visible.at(index.row());
    const Track &t = m_tracks.at(src);
    switch (role) {
    case TitleRole: return t.title;
    case ArtistRole: return t.artist;
    case PathRole: return t.path;
    case DurationRole: return t.duration;
    case CurrentRole: return src == m_current;
    case SourceIndexRole: return src;
    case Qt::DisplayRole: return t.title;
    default: return {};
    }
}

QHash<int, QByteArray> PlaylistModel::roleNames() const
{
    return {
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {PathRole, "path"},
        {DurationRole, "duration"},
        {CurrentRole, "isCurrent"},
        {SourceIndexRole, "sourceIndex"},
    };
}

int PlaylistModel::currentRow() const
{
    return int(m_visible.indexOf(m_current));
}

Track PlaylistModel::trackAt(int sourceIndex) const
{
    if (sourceIndex < 0 || sourceIndex >= m_tracks.size())
        return {};
    return m_tracks.at(sourceIndex);
}

int PlaylistModel::sourceIndexAtRow(int row) const
{
    if (row < 0 || row >= m_visible.size())
        return -1;
    return m_visible.at(row);
}

void PlaylistModel::setCurrentIndex(int sourceIndex)
{
    if (sourceIndex < -1 || sourceIndex >= m_tracks.size())
        sourceIndex = -1;
    if (m_current == sourceIndex)
        return;
    const int oldRow = currentRow();
    m_current = sourceIndex;
    const int newRow = currentRow();
    if (oldRow >= 0)
        emit dataChanged(index(oldRow), index(oldRow), {CurrentRole});
    if (newRow >= 0)
        emit dataChanged(index(newRow), index(newRow), {CurrentRole});
    emit currentIndexChanged();
}

void PlaylistModel::setFilter(const QString &filter)
{
    if (m_filter == filter)
        return;
    m_filter = filter;
    beginResetModel();
    rebuildVisible();
    endResetModel();
    emit filterChanged();
    emit countChanged();
    emit currentIndexChanged(); // currentRow 可能变化
}

bool PlaylistModel::matches(const Track &t) const
{
    if (m_filter.isEmpty())
        return true;
    return t.title.contains(m_filter, Qt::CaseInsensitive)
        || t.artist.contains(m_filter, Qt::CaseInsensitive)
        || t.path.contains(m_filter, Qt::CaseInsensitive);
}

void PlaylistModel::rebuildVisible()
{
    m_visible.clear();
    for (int i = 0; i < m_tracks.size(); ++i) {
        if (matches(m_tracks.at(i)))
            m_visible.append(i);
    }
}

Track PlaylistModel::makeTrack(const QString &path)
{
    Track t;
    t.path = QDir::cleanPath(path);
    t.title = QFileInfo(path).completeBaseName();
    return t;
}

int PlaylistModel::addPaths(const QStringList &paths)
{
    QSet<QString> existing;
    for (const Track &t : m_tracks)
        existing.insert(t.path.toLower());

    QList<Track> fresh;
    for (const QString &p : paths) {
        if (!PlayerEngine::isSupportedFile(p))
            continue;
        Track t = makeTrack(p);
        if (existing.contains(t.path.toLower()))
            continue;
        existing.insert(t.path.toLower());
        fresh.append(t);
    }
    if (fresh.isEmpty())
        return 0;

    m_tracks.append(fresh);
    beginResetModel();
    rebuildVisible();
    endResetModel();
    emit countChanged();
    emit tracksChanged();
    return int(fresh.size());
}

int PlaylistModel::addFiles(const QList<QUrl> &urls)
{
    QStringList paths;
    for (const QUrl &u : urls) {
        if (u.isLocalFile())
            paths.append(u.toLocalFile());
    }
    return addPaths(paths);
}

int PlaylistModel::addFolderPath(const QString &dirPath)
{
    QStringList found;
    QDirIterator it(dirPath, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        if (PlayerEngine::isSupportedFile(p))
            found.append(p);
    }
    std::sort(found.begin(), found.end(),
              [](const QString &a, const QString &b) {
                  return QString::compare(a, b, Qt::CaseInsensitive) < 0;
              });
    return addPaths(found);
}

int PlaylistModel::addFolder(const QUrl &url)
{
    return url.isLocalFile() ? addFolderPath(url.toLocalFile()) : 0;
}

void PlaylistModel::removeSourceIndices(const QList<int> &indices)
{
    QSet<int> drop;
    for (int i : indices) {
        if (i >= 0 && i < m_tracks.size())
            drop.insert(i);
    }
    if (drop.isEmpty())
        return;

    QList<Track> kept;
    int newCurrent = -1;
    for (int i = 0; i < m_tracks.size(); ++i) {
        if (drop.contains(i))
            continue;
        if (i == m_current)
            newCurrent = int(kept.size());
        kept.append(m_tracks.at(i));
    }
    const bool currentRemoved = (m_current >= 0 && drop.contains(m_current));

    beginResetModel();
    m_tracks = kept;
    m_current = currentRemoved ? -1 : newCurrent;
    rebuildVisible();
    endResetModel();
    emit countChanged();
    emit currentIndexChanged();
    emit tracksChanged();
}

void PlaylistModel::removeRowsAt(const QVariantList &rows)
{
    QList<int> src;
    for (const QVariant &r : rows) {
        const int s = sourceIndexAtRow(r.toInt());
        if (s >= 0)
            src.append(s);
    }
    removeSourceIndices(src);
}

void PlaylistModel::clear()
{
    if (m_tracks.isEmpty())
        return;
    beginResetModel();
    m_tracks.clear();
    m_current = -1;
    rebuildVisible();
    endResetModel();
    emit countChanged();
    emit currentIndexChanged();
    emit tracksChanged();
}

void PlaylistModel::moveRow(int fromRow, int toRow)
{
    if (fromRow < 0 || fromRow >= m_visible.size()
        || toRow < 0 || toRow >= m_visible.size() || fromRow == toRow)
        return;
    const int srcFrom = m_visible.at(fromRow);
    const int srcTo = m_visible.at(toRow);

    // 在 source 序列里移动，保持 current 指向同一首
    Track moving = m_tracks.at(srcFrom);
    const QString currentPath = m_current >= 0 ? m_tracks.at(m_current).path : QString();
    beginResetModel();
    m_tracks.removeAt(srcFrom);
    int insertAt = srcTo;
    if (srcFrom < srcTo)
        insertAt = srcTo; // 移除后目标位置即原 srcTo（元素已左移一位，插到其后）
    m_tracks.insert(qBound(0, insertAt, int(m_tracks.size())), moving);
    if (!currentPath.isEmpty()) {
        m_current = -1;
        for (int i = 0; i < m_tracks.size(); ++i) {
            if (m_tracks.at(i).path == currentPath) {
                m_current = i;
                break;
            }
        }
    }
    rebuildVisible();
    endResetModel();
    emit currentIndexChanged();
    emit tracksChanged();
}

bool PlaylistModel::save() const
{
    QJsonArray arr;
    for (const Track &t : m_tracks) {
        QJsonObject o;
        o[QStringLiteral("path")] = t.path;
        o[QStringLiteral("title")] = t.title;
        o[QStringLiteral("artist")] = t.artist;
        o[QStringLiteral("duration")] = t.duration;
        arr.append(o);
    }
    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("tracks")] = arr;
    root[QStringLiteral("currentIndex")] = m_current;

    const QString dir = QFileInfo(m_storagePath).absolutePath();
    QDir().mkpath(dir);
    QFile f(m_storagePath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    return true;
}

bool PlaylistModel::load()
{
    QFile f(m_storagePath);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject())
        return false;
    const QJsonObject root = doc.object();

    QList<Track> tracks;
    for (const QJsonValue &v : root.value(QStringLiteral("tracks")).toArray()) {
        const QJsonObject o = v.toObject();
        Track t;
        t.path = o.value(QStringLiteral("path")).toString();
        if (t.path.isEmpty())
            continue;
        t.title = o.value(QStringLiteral("title")).toString();
        if (t.title.isEmpty())
            t.title = QFileInfo(t.path).completeBaseName();
        t.artist = o.value(QStringLiteral("artist")).toString();
        t.duration = o.value(QStringLiteral("duration")).toDouble();
        tracks.append(t);
    }

    beginResetModel();
    m_tracks = tracks;
    m_current = root.value(QStringLiteral("currentIndex")).toInt(-1);
    if (m_current < -1 || m_current >= m_tracks.size())
        m_current = -1;
    rebuildVisible();
    endResetModel();
    emit countChanged();
    emit currentIndexChanged();
    emit tracksChanged();
    return true;
}
