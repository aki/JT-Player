#pragma once
// 在线歌词（阶段5）：无本地 .lrc、无内嵌歌词时，网易云优先、QQ 音乐兜底
// 搜索歌词（接口与匹配策略沿用旧 JS 版 main.js），结果缓存到
// AppDataLocation/lyrics-cache/<歌手___歌名>.lrc（首行 [by:jt-online:来源]）。
// 全异步：fetch() 立即返回，成功发 lyricsReady，失败发 lyricsFailed；
// 切歌再 fetch/cancel 后旧请求结果直接丢弃（代次计数）。
#include <QObject>
#include <QString>
#include <QUrl>

class QNetworkAccessManager;
class QNetworkReply;

namespace onlinelyrics {

// 缓存文件名 key：歌手___歌名，非法字符换 _，截 120（同旧版）
QString cacheKey(const QString &artist, const QString &title);
// 来源 id -> 界面标签（netease/qq，cached 时加「缓存」后缀）
QString sourceLabel(const QString &source, bool cached);

// 以下解析函数纯逻辑供测试：输入接口原始响应，输出 id/mid 或 LRC 文本，失败空
QString parseNeteaseSearch(const QByteArray &body, const QString &title,
                           const QString &artist);
QString parseNeteaseLyric(const QByteArray &body);
QString parseQqSearch(const QByteArray &body, const QString &title,
                      const QString &artist);
QString parseQqLyric(const QByteArray &body);

} // namespace onlinelyrics

class OnlineLyrics : public QObject
{
    Q_OBJECT
public:
    explicit OnlineLyrics(QObject *parent = nullptr);

    void setCacheDir(const QString &dir) { m_cacheDir = dir; } // 测试注入
    QString cacheDir() const;

    // 搜索歌词：先查缓存（命中同步发 lyricsReady），再网易云 -> QQ
    void fetch(const QString &title, const QString &artist);
    void cancel(); // 切歌/已有本地歌词时调用，丢弃在途结果

signals:
    void lyricsReady(const QString &lrcText, const QString &sourceLabel);
    void lyricsFailed();

private:
    void get(const QUrl &url, const QString &referer, int generation,
             void (OnlineLyrics::*next)(const QByteArray &, int));
    void onNeteaseSearch(const QByteArray &body, int generation);
    void onNeteaseLyric(const QByteArray &body, int generation);
    void onQqSearch(const QByteArray &body, int generation);
    void onQqLyric(const QByteArray &body, int generation);
    void startQq(int generation);
    void succeed(const QString &lrc, const QString &source, int generation);
    void fail(int generation);
    bool readCache(QString &lrc, QString &label) const;
    void writeCache(const QString &lrc, const QString &source) const;

    QNetworkAccessManager *m_nam = nullptr;
    QString m_cacheDir;
    QString m_title;
    QString m_artist;
    int m_generation = 0;
};
