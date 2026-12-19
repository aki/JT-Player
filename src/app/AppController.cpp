#include "app/AppController.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QVector>
#include <QStandardPaths>

AppController::AppController(QObject *parent)
    : QObject(parent)
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    m_statePath = dir + QStringLiteral("/state.json");

    connect(&m_player, &PlayerEngine::playbackFinished,
            this, &AppController::onPlaybackFinished);
    // 标签后台回填会逐首触发 tracksChanged，防抖 2 秒再落盘，避免频繁写 JSON
    m_saveDebounce.setSingleShot(true);
    m_saveDebounce.setInterval(2000);
    connect(&m_saveDebounce, &QTimer::timeout, this, [this] { saveState(); });
    connect(&m_playlist, &PlaylistModel::tracksChanged, this,
            [this] { m_saveDebounce.start(); });
    connect(&m_playlist, &PlaylistModel::currentIndexChanged, this, [this] {
        emit currentChanged();
        saveState();
    });
    connect(&m_player, &PlayerEngine::volumeChanged, this, [this] { saveState(); });
    connect(&m_player, &PlayerEngine::eqChanged, this,
            [this] { m_saveDebounce.start(); }); // 拖滑杆频繁，防抖落盘
    // 在线歌词结果：填入模型并按当前进度定位；失败降级占位
    connect(&m_onlineLyrics, &OnlineLyrics::lyricsReady, this,
            [this](const QString &lrc, const QString &label) {
                if (m_lyrics.loadFromText(lrc, label))
                    applyLyricsPosition();
                else
                    m_lyrics.setStatusLabel(QStringLiteral("未找到歌词"));
            });
    connect(&m_onlineLyrics, &OnlineLyrics::lyricsFailed, this, [this] {
        if (!m_lyrics.hasLyrics())
            m_lyrics.setStatusLabel(QStringLiteral("未找到歌词"));
    });
    // 歌词跟随曲目：本地 .lrc > 内嵌歌词 > 在线搜索（网易云/QQ，带缓存）
    connect(&m_player, &PlayerEngine::fileChanged, this, [this] {
        // 引擎读到的真实标签回填列表（标题/歌手/专辑/时长）
        m_playlist.updateTrackTags(m_player.currentPath(), m_player.title(),
                                   m_player.artist(), m_player.album(),
                                   m_player.duration());
        loadLyricsForCurrent();
        emit currentChanged();
    });
    connect(&m_player, &PlayerEngine::positionChanged, this,
            [this] { applyLyricsPosition(); });

    // 播放中每 5 秒存一次断点，崩溃/强退也不丢太多
    m_saveTimer.setInterval(5000);
    connect(&m_saveTimer, &QTimer::timeout, this, [this] {
        if (m_player.playing())
            saveState();
    });
    m_saveTimer.start();
}

AppController::~AppController()
{
    saveState();
}

QString AppController::currentTitle() const
{
    // 优先 FFmpeg 标签标题，其次列表标题（可能已回填），最后文件名
    if (!m_player.title().isEmpty())
        return m_player.title();
    const Track t = m_playlist.trackAt(m_playlist.currentIndex());
    return t.title.isEmpty() && !m_player.fileName().isEmpty()
        ? QFileInfo(m_player.fileName()).completeBaseName() : t.title;
}

QString AppController::currentArtist() const
{
    if (!m_player.artist().isEmpty())
        return m_player.artist();
    const Track t = m_playlist.trackAt(m_playlist.currentIndex());
    return t.artist.isEmpty() ? m_lyrics.artist() : t.artist;
}

QString AppController::currentAlbum() const
{
    if (!m_player.album().isEmpty())
        return m_player.album();
    const Track t = m_playlist.trackAt(m_playlist.currentIndex());
    return t.album.isEmpty() ? m_lyrics.album() : t.album;
}

void AppController::setRepeatMode(RepeatMode mode)
{
    if (m_repeat == mode)
        return;
    m_repeat = mode;
    emit repeatModeChanged();
    saveState();
}

void AppController::cycleRepeatMode()
{
    switch (m_repeat) {
    case RepeatMode::ListLoop: setRepeatMode(RepeatMode::RepeatOne); break;
    case RepeatMode::RepeatOne: setRepeatMode(RepeatMode::Shuffle); break;
    case RepeatMode::Shuffle: setRepeatMode(RepeatMode::ListLoop); break;
    }
}

void AppController::applyLyricsPosition()
{
    m_lyrics.setPosition(m_player.position() + m_lyricsOffsetMs / 1000.0);
}

void AppController::loadLyricsForCurrent()
{
    m_onlineLyrics.cancel(); // 丢弃上一首/上次的在途搜索
    const bool local = m_lyrics.loadForTrack(m_player.currentPath());
    if (!local) {
        const QString embedded = m_player.embeddedLyrics();
        const bool hasEmbedded = !embedded.trimmed().isEmpty()
            && m_lyrics.loadFromText(embedded, QStringLiteral("内嵌歌词"));
        if (!hasEmbedded) {
            m_lyrics.clear();
            if (m_onlineLyricsEnabled) {
                m_lyrics.setStatusLabel(QStringLiteral("搜索歌词…"));
                m_onlineLyrics.fetch(currentTitle(), currentArtist());
            } else {
                m_lyrics.setStatusLabel(QStringLiteral("在线歌词已关闭"));
            }
        }
    }
    applyLyricsPosition();
}

void AppController::setLyricsFontSize(int px)
{
    px = qBound(14, px, 40);
    if (m_lyricsFontSize == px)
        return;
    m_lyricsFontSize = px;
    emit settingsChanged();
    m_saveDebounce.start();
}

void AppController::setLyricsColor(const QString &color)
{
    if (color.isEmpty() || m_lyricsColor == color)
        return;
    m_lyricsColor = color;
    emit settingsChanged();
    saveState();
}

void AppController::setLyricsOffsetMs(int ms)
{
    ms = qBound(-5000, ms, 5000);
    if (m_lyricsOffsetMs == ms)
        return;
    m_lyricsOffsetMs = ms;
    applyLyricsPosition(); // 立即按新偏移定位当前行
    emit settingsChanged();
    m_saveDebounce.start();
}

void AppController::setOnlineLyricsEnabled(bool enabled)
{
    if (m_onlineLyricsEnabled == enabled)
        return;
    m_onlineLyricsEnabled = enabled;
    emit settingsChanged();
    saveState();
    // 当前曲没歌词时立即按新开关重走一遍（开=搜索，关=取消并提示）
    if (!m_player.currentPath().isEmpty() && !m_lyrics.hasLyrics())
        loadLyricsForCurrent();
}

int AppController::nextIndex(bool manual) const
{
    const int n = m_playlist.totalCount();
    if (n == 0)
        return -1;
    const int cur = m_playlist.currentIndex();
    if (!manual && m_repeat == RepeatMode::RepeatOne && cur >= 0)
        return cur;
    if (m_repeat == RepeatMode::Shuffle && n > 1) {
        int pick = cur;
        while (pick == cur)
            pick = int(QRandomGenerator::global()->bounded(n));
        return pick;
    }
    if (cur < 0)
        return 0;
    return (cur + 1) % n;
}

int AppController::previousIndex() const
{
    const int n = m_playlist.totalCount();
    if (n == 0)
        return -1;
    const int cur = m_playlist.currentIndex();
    if (cur < 0)
        return n - 1;
    return (cur - 1 + n) % n;
}

void AppController::playAtIndex(int sourceIndex)
{
    const Track t = m_playlist.trackAt(sourceIndex);
    if (t.path.isEmpty())
        return;
    m_playlist.setCurrentIndex(sourceIndex);
    m_player.openPath(t.path, true);
}

void AppController::playAtRow(int row)
{
    playAtIndex(m_playlist.sourceIndexAtRow(row));
}

void AppController::playNext()
{
    playAtIndex(nextIndex(true));
}

void AppController::playPrevious()
{
    // 播放超过 3 秒时「上一首」先回到本曲开头（常见播放器行为）
    if (m_player.position() > 3.0 && m_playlist.currentIndex() >= 0) {
        m_player.seek(0.0);
        return;
    }
    playAtIndex(previousIndex());
}

void AppController::togglePlayPause()
{
    if (m_player.fileName().isEmpty() && m_playlist.totalCount() > 0) {
        playAtIndex(m_playlist.currentIndex() >= 0 ? m_playlist.currentIndex() : 0);
        return;
    }
    m_player.togglePlayPause();
}

void AppController::addFilesAndPlay(const QList<QUrl> &urls)
{
    const int before = m_playlist.totalCount();
    m_playlist.addFiles(urls);
    if (m_playlist.totalCount() > before)
        playAtIndex(before); // 播刚加入的第一首
}

void AppController::onPlaybackFinished()
{
    const int idx = nextIndex(false);
    if (idx < 0)
        return;
    if (idx == m_playlist.currentIndex()) {
        // 单曲循环：回到开头重播
        m_player.seek(0.0);
        m_player.play();
        return;
    }
    playAtIndex(idx);
}

void AppController::saveState() const
{
    if (m_restoring)
        return; // 恢复中途的信号不能覆盖还没读完的断点
    m_playlist.save();
    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("repeatMode")] = int(m_repeat);
    root[QStringLiteral("volume")] = m_player.volume();
    root[QStringLiteral("currentPath")] = m_player.currentPath();
    root[QStringLiteral("position")] = m_player.position();
    root[QStringLiteral("eqEnabled")] = m_player.eqEnabled();
    root[QStringLiteral("eqPreset")] = QString::fromLatin1(
        eq::presets()[m_player.eqPreset()].name);
    QJsonArray gains;
    for (int i = 0; i < eq::kBandCount; ++i)
        gains.append(m_player.eqGain(i));
    root[QStringLiteral("eqGains")] = gains;
    root[QStringLiteral("lyricsFontSize")] = m_lyricsFontSize;
    root[QStringLiteral("lyricsColor")] = m_lyricsColor;
    root[QStringLiteral("lyricsOffsetMs")] = m_lyricsOffsetMs;
    root[QStringLiteral("onlineLyricsEnabled")] = m_onlineLyricsEnabled;

    QDir().mkpath(QFileInfo(m_statePath).absolutePath());
    QFile f(m_statePath);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

void AppController::restoreState()
{
    m_restoring = true;
    m_playlist.load();

    QFile f(m_statePath);
    if (!f.open(QIODevice::ReadOnly)) {
        m_restoring = false;
        return;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) {
        m_restoring = false;
        return;
    }
    const QJsonObject root = doc.object();

    const int mode = root.value(QStringLiteral("repeatMode")).toInt(0);
    if (mode >= 0 && mode <= 2) {
        m_repeat = RepeatMode(mode);
        emit repeatModeChanged();
    }
    m_player.setVolume(root.value(QStringLiteral("volume")).toDouble(0.8));
    {
        // 旧 5 段增益自动迁移到 9 段（对数频率插值）
        const QJsonArray arr = root.value(QStringLiteral("eqGains")).toArray();
        QVector<double> saved;
        for (const QJsonValue &v : arr)
            saved.append(v.toDouble(0.0));
        const std::array<double, eq::kBandCount> gains =
            eq::migrateGains(saved.constData(), int(saved.size()));
        m_player.setEqState(
            root.value(QStringLiteral("eqEnabled")).toBool(false),
            eq::presetIndexByName(
                root.value(QStringLiteral("eqPreset")).toString("FLAT")
                    .toLatin1().constData()),
            gains);
    }

    m_lyricsFontSize = qBound(14,
        root.value(QStringLiteral("lyricsFontSize")).toInt(24), 40);
    const QString color =
        root.value(QStringLiteral("lyricsColor")).toString();
    if (!color.isEmpty())
        m_lyricsColor = color;
    m_lyricsOffsetMs = qBound(-5000,
        root.value(QStringLiteral("lyricsOffsetMs")).toInt(0), 5000);
    m_onlineLyricsEnabled =
        root.value(QStringLiteral("onlineLyricsEnabled")).toBool(true);
    emit settingsChanged();

    // 断点续播：恢复当前曲并定位到上次位置，暂停状态等用户按播放
    const int cur = m_playlist.currentIndex();
    const Track t = m_playlist.trackAt(cur);
    const QString savedPath = root.value(QStringLiteral("currentPath")).toString();
    if (!t.path.isEmpty() && t.path == savedPath) {
        if (m_player.openPath(t.path, false)) {
            const double pos = root.value(QStringLiteral("position")).toDouble(0.0);
            if (pos > 0.0 && pos < m_player.duration())
                m_player.seek(pos);
        }
    }
    m_restoring = false;
    emit currentChanged();
}
