#pragma once

#include <QObject>
#include <QString>
#include <QTimer>

#include "audio/PlayerEngine.h"
#include "lyrics/LyricsModel.h"
#include "lyrics/OnlineLyrics.h"
#include "playlist/PlaylistModel.h"

// 总调度：把 PlayerEngine 与 PlaylistModel 接起来，管循环模式、上下首、
// 结束自动下一首、断点续播与状态持久化。暴露给 QML 为 `app`，
// 另有 `player`（引擎）与 `playlist`（列表模型）两个上下文对象。
class AppController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(RepeatMode repeatMode READ repeatMode WRITE setRepeatMode NOTIFY repeatModeChanged)
    Q_PROPERTY(QString currentTitle READ currentTitle NOTIFY currentChanged)
    Q_PROPERTY(QString currentArtist READ currentArtist NOTIFY currentChanged)
    Q_PROPERTY(QString currentAlbum READ currentAlbum NOTIFY currentChanged)

public:
    enum class RepeatMode { ListLoop, RepeatOne, Shuffle };
    Q_ENUM(RepeatMode)

    explicit AppController(QObject *parent = nullptr);
    ~AppController() override;

    PlayerEngine *player() { return &m_player; }
    PlaylistModel *playlist() { return &m_playlist; }
    LyricsModel *lyrics() { return &m_lyrics; }
    RepeatMode repeatMode() const { return m_repeat; }
    // 设置（齿轮面板）：歌词字号/当前行颜色/时间偏移/在线歌词开关
    int lyricsFontSize() const { return m_lyricsFontSize; }
    QString lyricsColor() const { return m_lyricsColor; }
    int lyricsOffsetMs() const { return m_lyricsOffsetMs; }
    bool onlineLyricsEnabled() const { return m_onlineLyricsEnabled; }
    QString currentTitle() const;
    QString currentArtist() const;
    QString currentAlbum() const;

    // 状态文件路径（默认 AppDataLocation/state.json，测试可改）
    void setStatePath(const QString &path) { m_statePath = path; }
    // 下一首的 source 索引（纯逻辑，供测试）：manual=true 为手动切歌
    int nextIndex(bool manual) const;
    int previousIndex() const;

public slots:
    void setRepeatMode(RepeatMode mode);
    void cycleRepeatMode();
    void setLyricsFontSize(int px);
    void setLyricsColor(const QString &color); // "#RRGGBB"
    void setLyricsOffsetMs(int ms);
    void setOnlineLyricsEnabled(bool enabled);
    void playAtRow(int row);          // 双击列表行
    void playAtIndex(int sourceIndex);
    void playNext();
    void playPrevious();
    void togglePlayPause();
    void addFilesAndPlay(const QList<QUrl> &urls);
    void restoreState();              // 启动时恢复列表+断点（不自动播放）
    void saveState() const;

signals:
    void repeatModeChanged();
    void currentChanged();
    void settingsChanged();

private slots:
    void onPlaybackFinished();

private:
    void loadLyricsForCurrent(); // 本地 > 内嵌 > 在线（开关关则不搜）
    void applyLyricsPosition();  // 播放位置 + 用户偏移 -> 歌词当前行

    PlayerEngine m_player;
    PlaylistModel m_playlist;
    LyricsModel m_lyrics;
    OnlineLyrics m_onlineLyrics;
    RepeatMode m_repeat = RepeatMode::ListLoop;
    QString m_statePath;
    QTimer m_saveTimer;
    QTimer m_saveDebounce;
    bool m_restoring = false;
    int m_lyricsFontSize = 24;
    QString m_lyricsColor = QStringLiteral("#3DDBD9"); // theme::signal
    int m_lyricsOffsetMs = 0;
    bool m_onlineLyricsEnabled = true;
};
