#include "lyrics/OnlineLyrics.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>

namespace onlinelyrics {

QString cacheKey(const QString &artist, const QString &title)
{
    static const QRegularExpression illegal(QStringLiteral(R"([\\/:*?"<>|]+)"));
    QString key = artist.trimmed() + QStringLiteral("___") + title.trimmed();
    key.replace(illegal, QStringLiteral("_"));
    return key.left(120);
}

QString sourceLabel(const QString &source, bool cached)
{
    QString label = source == QStringLiteral("qq")
        ? QStringLiteral("QQ音乐歌词") : QStringLiteral("网易云歌词");
    if (cached)
        label += QStringLiteral(" · 缓存");
    return label;
}

namespace {

// 旧版匹配打分：名次越靠前越高，歌名/歌手包含再加分
int matchScore(int rank, const QString &songName, const QString &songArtist,
               const QString &title, const QString &artist)
{
    const QString t = title.toLower();
    const QString a = artist.toLower();
    const QString st = songName.toLower();
    const QString sa = songArtist.toLower();
    int score = 10 - rank;
    if (!t.isEmpty() && st.contains(t))
        score += 20;
    if (!a.isEmpty() && !sa.isEmpty() && sa.contains(a))
        score += 15;
    if (!t.isEmpty() && !st.isEmpty() && t.contains(st))
        score += 8;
    return score;
}

QJsonObject jsonObject(const QByteArray &body)
{
    const QJsonDocument doc = QJsonDocument::fromJson(body);
    return doc.isObject() ? doc.object() : QJsonObject();
}

// QQ 接口可能返回 callback({...}); 包裹，去掉再解析
QByteArray stripCallback(QByteArray body)
{
    body = body.trimmed();
    if (body.startsWith("callback(")) {
        body.remove(0, 9);
        if (body.endsWith(';'))
            body.chop(1);
        if (body.endsWith(')'))
            body.chop(1);
    }
    return body;
}

QString cleanLrc(QString lrc)
{
    static const QRegularExpression blankLines(QStringLiteral("\n{3,}"));
    lrc.replace(blankLines, QStringLiteral("\n\n"));
    return lrc.trimmed();
}

} // namespace

QString parseNeteaseSearch(const QByteArray &body, const QString &title,
                           const QString &artist)
{
    const QJsonArray songs = jsonObject(body)
        .value(QStringLiteral("result")).toObject()
        .value(QStringLiteral("songs")).toArray();
    QString bestId;
    int bestScore = -1;
    for (int i = 0; i < songs.size(); ++i) {
        const QJsonObject s = songs.at(i).toObject();
        QStringList names;
        const QJsonArray artists = s.contains(QStringLiteral("artists"))
            ? s.value(QStringLiteral("artists")).toArray()
            : s.value(QStringLiteral("ar")).toArray();
        for (const QJsonValue &v : artists)
            names << v.toObject().value(QStringLiteral("name")).toString();
        const int score = matchScore(i, s.value(QStringLiteral("name")).toString(),
                                     names.join(QLatin1Char(' ')), title, artist);
        if (score > bestScore) {
            bestScore = score;
            const QJsonValue id = s.value(QStringLiteral("id"));
            bestId = id.isDouble() ? QString::number(qint64(id.toDouble()))
                                   : id.toString();
        }
    }
    return bestId;
}

QString parseNeteaseLyric(const QByteArray &body)
{
    const QString lrc = jsonObject(body)
        .value(QStringLiteral("lrc")).toObject()
        .value(QStringLiteral("lyric")).toString();
    return lrc.trimmed().size() < 8 ? QString() : cleanLrc(lrc);
}

QString parseQqSearch(const QByteArray &body, const QString &title,
                      const QString &artist)
{
    const QJsonArray list = jsonObject(stripCallback(body))
        .value(QStringLiteral("data")).toObject()
        .value(QStringLiteral("song")).toObject()
        .value(QStringLiteral("list")).toArray();
    QString bestMid;
    int bestScore = -1;
    for (int i = 0; i < list.size(); ++i) {
        const QJsonObject s = list.at(i).toObject();
        QStringList names;
        for (const QJsonValue &v : s.value(QStringLiteral("singer")).toArray())
            names << v.toObject().value(QStringLiteral("name")).toString();
        const QString name = s.contains(QStringLiteral("songname"))
            ? s.value(QStringLiteral("songname")).toString()
            : s.value(QStringLiteral("name")).toString();
        const QString singer = names.isEmpty()
            ? s.value(QStringLiteral("singername")).toString()
            : names.join(QLatin1Char(' '));
        const int score = matchScore(i, name, singer, title, artist);
        if (score > bestScore) {
            bestScore = score;
            bestMid = s.contains(QStringLiteral("songmid"))
                ? s.value(QStringLiteral("songmid")).toString()
                : s.value(QStringLiteral("mid")).toString();
        }
    }
    return bestMid;
}

QString parseQqLyric(const QByteArray &body)
{
    const QString lrc = jsonObject(stripCallback(body))
        .value(QStringLiteral("lyric")).toString();
    return lrc.trimmed().size() < 8 ? QString() : cleanLrc(lrc);
}

} // namespace onlinelyrics

OnlineLyrics::OnlineLyrics(QObject *parent)
    : QObject(parent), m_nam(new QNetworkAccessManager(this))
{
}

QString OnlineLyrics::cacheDir() const
{
    if (!m_cacheDir.isEmpty())
        return m_cacheDir;
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
        + QStringLiteral("/lyrics-cache");
}

bool OnlineLyrics::readCache(QString &lrc, QString &label) const
{
    QFile f(cacheDir() + QLatin1Char('/')
            + onlinelyrics::cacheKey(m_artist, m_title) + QStringLiteral(".lrc"));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QString text = QString::fromUtf8(f.readAll());
    QString source = QStringLiteral("netease");
    static const QRegularExpression header(
        QStringLiteral(R"(^\[by:jt-online:(\w+)\]\n?)"));
    const QRegularExpressionMatch m = header.match(text);
    if (m.hasMatch()) {
        source = m.captured(1);
        text.remove(0, m.capturedLength());
    }
    if (text.trimmed().size() < 8)
        return false;
    lrc = text;
    label = onlinelyrics::sourceLabel(source, true);
    return true;
}

void OnlineLyrics::writeCache(const QString &lrc, const QString &source) const
{
    QDir().mkpath(cacheDir());
    QFile f(cacheDir() + QLatin1Char('/')
            + onlinelyrics::cacheKey(m_artist, m_title) + QStringLiteral(".lrc"));
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.write((QStringLiteral("[by:jt-online:") + source
                 + QStringLiteral("]\n") + lrc).toUtf8());
}

void OnlineLyrics::cancel()
{
    ++m_generation; // 在途回调代次不符即丢弃（请求本身让它自然结束）
}

void OnlineLyrics::fetch(const QString &title, const QString &artist)
{
    m_title = title.trimmed();
    m_artist = artist.trimmed();
    const int generation = ++m_generation;
    if (m_title.isEmpty() && m_artist.isEmpty()) {
        fail(generation);
        return;
    }
    QString lrc, label;
    if (readCache(lrc, label)) {
        emit lyricsReady(lrc, label);
        return;
    }
    const QString keyword = (m_title + QLatin1Char(' ') + m_artist).trimmed();
    QUrl url(QStringLiteral("https://music.163.com/api/search/get/web"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("csrf_token"), QString());
    q.addQueryItem(QStringLiteral("s"), keyword);
    q.addQueryItem(QStringLiteral("type"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("offset"), QStringLiteral("0"));
    q.addQueryItem(QStringLiteral("total"), QStringLiteral("true"));
    q.addQueryItem(QStringLiteral("limit"), QStringLiteral("8"));
    url.setQuery(q);
    get(url, QStringLiteral("https://music.163.com/"), generation,
        &OnlineLyrics::onNeteaseSearch);
}

void OnlineLyrics::get(const QUrl &url, const QString &referer, int generation,
                       void (OnlineLyrics::*next)(const QByteArray &, int))
{
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                 "AppleWebKit/537.36 (KHTML, like Gecko) "
                                 "Chrome/120.0.0.0 Safari/537.36"));
    req.setRawHeader("Referer", referer.toUtf8());
    req.setRawHeader("Accept", "application/json,text/plain,*/*");
    req.setTransferTimeout(12000);
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, generation, next] {
                reply->deleteLater();
                if (generation != m_generation)
                    return; // 已切歌，丢弃
                const QByteArray body =
                    reply->error() == QNetworkReply::NoError
                        ? reply->readAll() : QByteArray();
                (this->*next)(body, generation);
            });
}

void OnlineLyrics::onNeteaseSearch(const QByteArray &body, int generation)
{
    const QString id = onlinelyrics::parseNeteaseSearch(body, m_title, m_artist);
    if (id.isEmpty()) {
        startQq(generation);
        return;
    }
    QUrl url(QStringLiteral("https://music.163.com/api/song/lyric"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("id"), id);
    q.addQueryItem(QStringLiteral("lv"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("kv"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("tv"), QStringLiteral("-1"));
    url.setQuery(q);
    get(url, QStringLiteral("https://music.163.com/"), generation,
        &OnlineLyrics::onNeteaseLyric);
}

void OnlineLyrics::onNeteaseLyric(const QByteArray &body, int generation)
{
    const QString lrc = onlinelyrics::parseNeteaseLyric(body);
    if (lrc.isEmpty())
        startQq(generation);
    else
        succeed(lrc, QStringLiteral("netease"), generation);
}

void OnlineLyrics::startQq(int generation)
{
    const QString keyword = (m_title + QLatin1Char(' ') + m_artist).trimmed();
    QUrl url(QStringLiteral("https://c.y.qq.com/soso/fcgi-bin/client_search_cp"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("w"), keyword);
    q.addQueryItem(QStringLiteral("p"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("n"), QStringLiteral("8"));
    q.addQueryItem(QStringLiteral("format"), QStringLiteral("json"));
    q.addQueryItem(QStringLiteral("cr"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("g_tk"), QStringLiteral("5381"));
    url.setQuery(q);
    get(url, QStringLiteral("https://y.qq.com/"), generation,
        &OnlineLyrics::onQqSearch);
}

void OnlineLyrics::onQqSearch(const QByteArray &body, int generation)
{
    const QString mid = onlinelyrics::parseQqSearch(body, m_title, m_artist);
    if (mid.isEmpty()) {
        fail(generation);
        return;
    }
    QUrl url(QStringLiteral(
        "https://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("songmid"), mid);
    q.addQueryItem(QStringLiteral("format"), QStringLiteral("json"));
    q.addQueryItem(QStringLiteral("nobase64"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("g_tk"), QStringLiteral("5381"));
    url.setQuery(q);
    get(url, QStringLiteral("https://y.qq.com/portal/player.html"), generation,
        &OnlineLyrics::onQqLyric);
}

void OnlineLyrics::onQqLyric(const QByteArray &body, int generation)
{
    const QString lrc = onlinelyrics::parseQqLyric(body);
    if (lrc.isEmpty())
        fail(generation);
    else
        succeed(lrc, QStringLiteral("qq"), generation);
}

void OnlineLyrics::succeed(const QString &lrc, const QString &source,
                           int generation)
{
    if (generation != m_generation)
        return;
    writeCache(lrc, source);
    emit lyricsReady(lrc, onlinelyrics::sourceLabel(source, false));
}

void OnlineLyrics::fail(int generation)
{
    if (generation == m_generation)
        emit lyricsFailed();
}
