#include "lyrics/LyricsModel.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStringDecoder>

#include <algorithm>

LyricsModel::LyricsModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int LyricsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_lines.size());
}

QVariant LyricsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_lines.size())
        return {};
    const Line &line = m_lines.at(index.row());
    switch (role) {
    case TextRole: return line.text;
    case TimeRole: return line.time;
    case CurrentRole: return index.row() == m_current;
    case Qt::DisplayRole: return line.text;
    default: return {};
    }
}

QHash<int, QByteArray> LyricsModel::roleNames() const
{
    return {
        {TextRole, "text"},
        {TimeRole, "time"},
        {CurrentRole, "isCurrent"},
    };
}

int LyricsModel::indexAt(double seconds) const
{
    if (m_lines.isEmpty() || seconds < m_lines.first().time)
        return -1;
    // 最后一个 time <= seconds 的行
    const auto it = std::upper_bound(
        m_lines.begin(), m_lines.end(), seconds,
        [](double value, const Line &line) { return value < line.time; });
    return int(it - m_lines.begin()) - 1;
}

void LyricsModel::setPosition(double seconds)
{
    const int idx = indexAt(seconds);
    if (idx == m_current)
        return;
    const int old = m_current;
    m_current = idx;
    if (old >= 0)
        emit dataChanged(index(old), index(old), {CurrentRole});
    if (idx >= 0)
        emit dataChanged(index(idx), index(idx), {CurrentRole});
    emit currentIndexChanged();
}

void LyricsModel::clear()
{
    if (m_lines.isEmpty() && m_current < 0 && m_sourceLabel.isEmpty())
        return;
    beginResetModel();
    m_lines.clear();
    m_current = -1;
    m_sourceLabel.clear();
    m_title.clear();
    m_artist.clear();
    m_album.clear();
    endResetModel();
    emit lyricsChanged();
    emit currentIndexChanged();
}

void LyricsModel::setStatusLabel(const QString &label)
{
    if (m_sourceLabel == label)
        return;
    m_sourceLabel = label;
    emit lyricsChanged();
}

bool LyricsModel::loadForTrack(const QString &trackPath)
{
    if (trackPath.isEmpty()) {
        clear();
        return false;
    }
    const QFileInfo fi(trackPath);
    const QStringList candidates = {
        fi.dir().filePath(fi.completeBaseName() + QStringLiteral(".lrc")),
        fi.dir().filePath(fi.completeBaseName() + QStringLiteral(".LRC")),
    };
    for (const QString &path : candidates) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray raw = f.readAll();
        // 优先 UTF-8；解码出错（老歌词文件常见 GBK）退回本地编码（中文 Windows 即 GBK）
        QStringDecoder utf8(QStringConverter::Utf8);
        QString text = utf8.decode(raw);
        if (utf8.hasError())
            text = QString::fromLocal8Bit(raw);
        return loadFromText(text, QStringLiteral("本地歌词 · .lrc"));
    }
    clear();
    return false;
}

bool LyricsModel::loadFromText(const QString &text, const QString &sourceLabel)
{
    // 时间标签 [mm:ss] / [mm:ss.xx] / [mm:ss:xx]，一行可多个（副歌重复）
    static const QRegularExpression timeTag(
        QStringLiteral(R"(\[(\d+):(\d{1,2})(?:[.:](\d{1,3}))?\])"));
    static const QRegularExpression metaTag(
        QStringLiteral(R"(\[(ti|ar|al|offset|by|length):([^\]]*)\])"),
        QRegularExpression::CaseInsensitiveOption);

    QVector<Line> lines;
    QString title, artist, album;
    double offsetSec = 0.0;

    const QStringList rows = text.split(QLatin1Char('\n'));
    for (QString row : rows) {
        if (row.endsWith(QLatin1Char('\r')))
            row.chop(1);

        QVector<double> times;
        auto it = timeTag.globalMatch(row);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            double t = m.captured(1).toInt() * 60.0 + m.captured(2).toInt();
            const QString frac = m.captured(3);
            if (!frac.isEmpty()) {
                // 1 位=十分秒，2 位=百分秒，3 位=毫秒
                double scale = 1.0;
                for (int i = 0; i < frac.size(); ++i)
                    scale *= 10.0;
                t += frac.toInt() / scale;
            }
            times.append(t);
        }
        if (!times.isEmpty()) {
            QString lyric = row;
            lyric.remove(timeTag);
            lyric = lyric.trimmed();
            if (lyric.isEmpty())
                continue; // 纯时间标签的空行不占行
            for (double t : times)
                lines.append({t, lyric});
            continue;
        }

        const QRegularExpressionMatch meta = metaTag.match(row);
        if (meta.hasMatch()) {
            const QString key = meta.captured(1).toLower();
            const QString value = meta.captured(2).trimmed();
            if (key == QStringLiteral("ti"))
                title = value;
            else if (key == QStringLiteral("ar"))
                artist = value;
            else if (key == QStringLiteral("al"))
                album = value;
            else if (key == QStringLiteral("offset"))
                offsetSec = value.toDouble() / 1000.0; // 毫秒，正值歌词提前
        }
    }

    if (lines.isEmpty()) {
        clear();
        return false;
    }
    if (offsetSec != 0.0) {
        for (Line &line : lines)
            line.time = (std::max)(0.0, line.time - offsetSec);
    }
    std::stable_sort(lines.begin(), lines.end(),
                     [](const Line &a, const Line &b) { return a.time < b.time; });

    beginResetModel();
    m_lines = lines;
    m_current = -1;
    m_sourceLabel = sourceLabel;
    m_title = title;
    m_artist = artist;
    m_album = album;
    endResetModel();
    emit lyricsChanged();
    emit currentIndexChanged();
    return true;
}
