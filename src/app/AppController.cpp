#include "app/AppController.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "audio/EqSettings.h"
#include "platform/Json.h"
#include "platform/Text.h"
#include "playlist/Track.h"

namespace {

std::wstring widenAscii(const char *s)
{
    std::wstring out;
    if (s) {
        for (const char *p = s; *p; ++p)
            out.push_back(wchar_t(static_cast<unsigned char>(*p)));
    }
    return out;
}

std::string narrowAscii(const std::wstring &s)
{
    std::string out;
    out.reserve(s.size());
    for (wchar_t c : s)
        out.push_back(c >= 0 && c < 128 ? char(c) : '?');
    return out;
}

// ---- state.json 取值（缺失/类型不符回退默认值，同 Qt 版 toInt/toDouble 语义） ----

double numberField(const json::Value &root, const wchar_t *key, double fallback)
{
    const json::Value *v = root.find(key);
    return v ? v->asNumber() : fallback;
}

int intField(const json::Value &root, const wchar_t *key, int fallback)
{
    const json::Value *v = root.find(key);
    return v ? int(v->asNumber()) : fallback;
}

bool boolField(const json::Value &root, const wchar_t *key, bool fallback)
{
    const json::Value *v = root.find(key);
    return v ? v->asBool() : fallback;
}

std::wstring stringField(const json::Value &root, const wchar_t *key)
{
    const json::Value *v = root.find(key);
    return v ? v->asString() : std::wstring();
}

} // namespace

AppController::AppController()
    : m_lastPeriodicSave(std::chrono::steady_clock::now()),
      m_rng(std::random_device{}()
            ^ unsigned(std::chrono::steady_clock::now()
                           .time_since_epoch()
                           .count()))
{
    m_statePath = text::appDataDir() + L"/state.json";

    PlayerEngine::Events playerEvents;
    playerEvents.onPlaybackFinished = [this] { onPlaybackFinished(); };
    // 引擎读到的真实标签回填列表（标题/歌手/专辑/时长），歌词跟随曲目：
    // 本地 .lrc > 内嵌歌词 > 在线搜索（网易云/QQ，带缓存）
    playerEvents.onFileChanged = [this] {
        if (!m_previewActive) // 试听不入列表，不回填标签
            m_playlist.updateTrackTags(m_player.currentPath(), m_player.title(),
                                       m_player.artist(), m_player.album(),
                                       m_player.duration());
        loadLyricsForCurrent();
        if (m_events.onCurrentChanged)
            m_events.onCurrentChanged();
    };
    playerEvents.onPositionChanged = [this] { applyLyricsPosition(); };
    playerEvents.onOpenFinished = [this](std::uint64_t id, bool ok) {
        onOpenFinished(id, ok);
    };
    playerEvents.onVolumeChanged = [this] { scheduleSaveDebounce(); };
    // 拖 EQ 滑杆频繁，防抖落盘
    playerEvents.onEqChanged = [this] { scheduleSaveDebounce(); };
    m_player.setEvents(std::move(playerEvents));

    PlaylistModel::Events playlistEvents;
    // 标签后台回填会逐首触发 tracksChanged，防抖 2 秒再落盘，避免频繁写 JSON
    playlistEvents.onTracksChanged = [this] { scheduleSaveDebounce(); };
    playlistEvents.onCurrentChanged = [this] {
        if (m_events.onCurrentChanged)
            m_events.onCurrentChanged();
        saveState();
    };
    // 后台标签扫描线程回调：只置标志，tick() 在调用方线程真正回填
    playlistEvents.onTagUpdatesPending = [this] {
        m_tagUpdatesPending.store(true, std::memory_order_release);
    };
    m_playlist.setEvents(std::move(playlistEvents));

    // 在线歌词结果在后台线程触发：只暂存，tick() 时在调用方线程填入模型
    OnlineLyrics::Events onlineEvents;
    onlineEvents.onReady = [this](const std::wstring &lrc,
                                  const std::wstring &label) {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pendingLyrics = std::make_pair(lrc, label);
        m_pendingSeq = m_onlineSeq.load(std::memory_order_acquire);
        m_pendingFailed = false;
    };
    onlineEvents.onFailed = [this] {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pendingLyrics.reset();
        m_pendingSeq = m_onlineSeq.load(std::memory_order_acquire);
        m_pendingFailed = true;
    };
    m_onlineLyrics.setEvents(std::move(onlineEvents));

    // 音源列表变化（导入/启停/排序/删除）落盘
    m_sourceEngine.setChangedCallback([this] { scheduleSaveDebounce(); });
    m_lyricsThread = std::thread([this] { lyricsWorkerLoop(); });
}

void AppController::lyricsWorkerLoop()
{
    for (;;) {
        std::optional<LyricsJob> job =
            m_lyricsQueue.popWait(std::chrono::milliseconds(200));
        if (!job) {
            if (m_lyricsQueue.closed())
                break;
            continue;
        }
        LyricsResult result;
        result.seq = job->seq;
        result.embedded = job->embedded;
        result.title = job->title;
        result.artist = job->artist;
        result.hasLocal = LyricsModel::readLocalLyricsText(
            job->path, result.localText);
        std::lock_guard<std::mutex> lock(m_localLyricsMutex);
        m_pendingLocalLyrics = std::move(result);
    }
}

void AppController::drainPendingLocalLyrics()
{
    std::optional<LyricsResult> result;
    {
        std::lock_guard<std::mutex> lock(m_localLyricsMutex);
        result = std::move(m_pendingLocalLyrics);
        m_pendingLocalLyrics.reset();
    }
    if (!result || result->seq != m_onlineSeq.load(std::memory_order_acquire))
        return; // 已切歌，旧结果丢弃
    if (result->hasLocal
        && m_lyrics.loadFromText(result->localText, L"本地歌词 · .lrc")) {
        applyLyricsPosition();
        return;
    }
    if (!text::trim(result->embedded).empty()
        && m_lyrics.loadFromText(result->embedded, L"内嵌歌词")) {
        applyLyricsPosition();
        return;
    }
    m_lyrics.clear();
    if (m_onlineLyricsEnabled) {
        m_lyrics.setStatusLabel(L"搜索歌词…");
        m_onlineLyrics.fetch(result->title, result->artist);
    } else {
        m_lyrics.setStatusLabel(L"在线歌词已关闭");
    }
    applyLyricsPosition();
}

AppController::~AppController()
{
    // 有序关闭：本地歌词队列 -> 在线歌词线程 -> 存断点；
    // 播放线程随 m_player 析构关队列并 join
    m_lyricsQueue.close();
    if (m_lyricsThread.joinable())
        m_lyricsThread.join();
    m_onlineLyrics.shutdown();
    saveState();
}

void AppController::tick()
{
    m_player.tick(); // 引擎位置更新/结束检测（可能同步触发上面接的事件）
    if (m_tagUpdatesPending.exchange(false, std::memory_order_acquire))
        m_playlist.processPendingTagUpdates(); // 后台标签结果回填
    drainPendingLocalLyrics();
    drainPendingOnlineLyrics();
    { // 试听封面后台结果填入（序号防串曲）
        std::optional<std::vector<std::uint8_t>> cover;
        {
            std::lock_guard<std::mutex> lock(m_coverMutex);
            if (m_pendingCover &&
                m_pendingCoverSeq == m_coverSeq.load(std::memory_order_acquire))
                cover = std::move(m_pendingCover);
            m_pendingCover.reset();
        }
        if (cover && m_previewActive) {
            m_player.setCoverData(std::move(*cover));
            if (m_events.onCurrentChanged)
                m_events.onCurrentChanged();
        }
    }
    applyLyricsPosition();

    const auto now = std::chrono::steady_clock::now();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now.time_since_epoch())
                           .count();
    if (m_savePending.load() && nowMs >= m_saveDeadlineMs.load()) {
        m_savePending.store(false);
        saveState();
    }
    // 播放中每 5 秒存一次断点，崩溃/强退也不丢太多（Qt 版 m_saveTimer）
    if (now - m_lastPeriodicSave >= std::chrono::seconds(5)) {
        m_lastPeriodicSave = now;
        if (m_player.playing())
            saveState();
    }
}

void AppController::scheduleSaveDebounce() const
{
    // 可从任意线程调用（音源 worker 回调）：只置原子标志，
    // tick 在 UI 线程到期落盘，避免 worker 直接写状态文件竞态
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    m_saveDeadlineMs.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline.time_since_epoch())
            .count());
    m_savePending.store(true);
}

void AppController::drainPendingOnlineLyrics()
{
    std::optional<std::pair<std::wstring, std::wstring>> ready;
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        if (m_pendingSeq != m_onlineSeq.load(std::memory_order_acquire)) {
            m_pendingLyrics.reset(); // 已切歌，旧结果丢弃
            m_pendingFailed = false;
            return;
        }
        ready = std::move(m_pendingLyrics);
        m_pendingLyrics.reset();
        failed = m_pendingFailed;
        m_pendingFailed = false;
    }
    if (ready) {
        if (m_lyrics.loadFromText(ready->first, ready->second))
            applyLyricsPosition();
        else
            m_lyrics.setStatusLabel(L"未找到歌词");
    } else if (failed && !m_lyrics.hasLyrics()) {
        m_lyrics.setStatusLabel(L"未找到歌词");
    }
}

std::wstring AppController::currentTitle() const
{
    if (m_previewActive)
        return m_previewTitle;
    // 优先引擎标签标题，其次列表标题（可能已回填），最后文件名
    if (!m_player.title().empty())
        return m_player.title();
    const Track t = m_playlist.trackAt(m_playlist.currentIndex());
    return t.title.empty() && !m_player.fileName().empty()
        ? text::baseName(m_player.fileName()) : t.title;
}

std::wstring AppController::currentArtist() const
{
    if (m_previewActive)
        return m_previewArtist;
    if (!m_player.artist().empty())
        return m_player.artist();
    const Track t = m_playlist.trackAt(m_playlist.currentIndex());
    return t.artist.empty() ? m_lyrics.artist() : t.artist;
}

std::wstring AppController::currentAlbum() const
{
    if (m_previewActive)
        return m_previewAlbum;
    if (!m_player.album().empty())
        return m_player.album();
    const Track t = m_playlist.trackAt(m_playlist.currentIndex());
    return t.album.empty() ? m_lyrics.album() : t.album;
}

void AppController::setRepeatMode(RepeatMode mode)
{
    if (m_repeat == mode)
        return;
    m_repeat = mode;
    if (m_events.onRepeatModeChanged)
        m_events.onRepeatModeChanged();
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
    m_lyrics.setPosition(m_player.positionNow() + m_lyricsOffsetMs / 1000.0);
}

void AppController::loadLyricsForCurrent()
{
    m_onlineLyrics.cancel(); // 丢弃上一首/上次的在途搜索
    m_onlineSeq.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pendingLyrics.reset();
        m_pendingFailed = false;
    }
    if (m_previewActive) { // 试听无本地文件：直接在线歌词
        m_lyrics.clear();
        if (m_onlineLyricsEnabled) {
            m_lyrics.setStatusLabel(L"搜索歌词…");
            m_onlineLyrics.fetch(m_previewTitle, m_previewArtist);
        } else {
            m_lyrics.setStatusLabel(L"在线歌词已关闭");
        }
        applyLyricsPosition();
        return;
    }
    // 本地 .lrc 读取走专用线程，结果 tick 里按 本地>内嵌>在线 决策
    LyricsJob job;
    job.seq = m_onlineSeq.load(std::memory_order_acquire);
    job.path = m_player.currentPath();
    job.embedded = m_player.embeddedLyrics();
    job.title = currentTitle();
    job.artist = currentArtist();
    m_lyricsQueue.push(std::move(job));
    applyLyricsPosition();
}

void AppController::setLyricsFontSize(int px)
{
    px = std::clamp(px, 14, 60);
    if (m_lyricsFontSize == px)
        return;
    m_lyricsFontSize = px;
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();
    scheduleSaveDebounce();
}

void AppController::setLyricsColor(const std::wstring &color)
{
    if (color.empty() || m_lyricsColor == color)
        return;
    m_lyricsColor = color;
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();
    saveState();
}

void AppController::setLyricsOffsetMs(int ms)
{
    ms = std::clamp(ms, -5000, 5000);
    if (m_lyricsOffsetMs == ms)
        return;
    m_lyricsOffsetMs = ms;
    applyLyricsPosition(); // 立即按新偏移定位当前行
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();
    scheduleSaveDebounce();
}

void AppController::setOnlineLyricsEnabled(bool enabled)
{
    if (m_onlineLyricsEnabled == enabled)
        return;
    m_onlineLyricsEnabled = enabled;
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();
    saveState();
    // 当前曲没歌词时立即按新开关重走一遍（开=搜索，关=取消并提示）
    if (!m_player.currentPath().empty() && !m_lyrics.hasLyrics())
        loadLyricsForCurrent();
}

void AppController::setSkinName(const std::wstring &name)
{
    if (name.empty() || m_skinName == name)
        return;
    m_skinName = name;
    saveState();
}

void AppController::setCloseToTray(bool enabled)
{
    if (m_closeToTray == enabled)
        return;
    m_closeToTray = enabled;
    saveState();
}

void AppController::setAutoPlayOnOpen(bool enabled)
{
    if (m_autoPlayOnOpen == enabled)
        return;
    m_autoPlayOnOpen = enabled;
    saveState();
}

void AppController::setUiMode(const std::wstring &mode)
{
    if (mode != L"classic" && mode != L"cat")
        return;
    if (m_uiMode == mode)
        return;
    m_uiMode = mode;
    saveState();
}

void AppController::setLyricsCoverBg(bool enabled)
{
    if (m_lyricsCoverBg == enabled)
        return;
    m_lyricsCoverBg = enabled;
    saveState();
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();
}

void AppController::setLyricsBgDir(const std::wstring &dir)
{
    if (m_lyricsBgDir == dir)
        return;
    m_lyricsBgDir = dir;
    saveState();
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();
}

void AppController::setDownloadDir(const std::wstring &dir)
{
    if (dir.empty() || m_downloadDir == dir)
        return;
    m_downloadDir = dir;
    saveState();
}

void AppController::setDownloadQuality(const std::wstring &quality)
{
    if (quality != L"128k" && quality != L"320k" && quality != L"flac" &&
        quality != L"flac24bit")
        return;
    if (m_downloadQuality == quality)
        return;
    m_downloadQuality = quality;
    saveState();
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
        std::uniform_int_distribution<int> pick(0, n - 1);
        int idx = cur;
        while (idx == cur)
            idx = pick(m_rng);
        return idx;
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
    if (m_repeat == RepeatMode::Shuffle) {
        // 随机上一首 = 历史里上一次播放的，不是列表上一个；
        // 跳过已删/与当前相同的历史项，无可用历史才回退列表上一首
        const std::wstring curPath =
            cur >= 0 ? m_playlist.trackAt(cur).path : std::wstring();
        for (auto it = m_playHistory.rbegin(); it != m_playHistory.rend();
             ++it) {
            if (*it == curPath)
                continue;
            for (int i = 0; i < n; ++i) {
                if (m_playlist.trackAt(i).path == *it)
                    return i;
            }
        }
    }
    if (cur < 0)
        return n - 1;
    return (cur - 1 + n) % n;
}

bool AppController::playPreview(const online::OnlineTrack &track,
                                const std::wstring &url)
{
    if (!m_previewActive) { // 记下本地现场，停止试听时恢复
        m_savedLocalIndex = m_playlist.currentIndex();
        m_savedLocalPosition = m_player.positionNow();
        m_savedLocalPlaying = m_player.playing();
    }
    m_previewActive = true;
    m_previewPlatform = online::platformLabel(track.platform);
    m_previewTitle = track.name;
    m_previewArtist = track.singer;
    m_previewAlbum = track.albumName;
    // url 为本地缓存文件路径时直接播本地（在线缓存），否则直链流播
    const bool isHttp = url.rfind(L"http://", 0) == 0 ||
                        url.rfind(L"https://", 0) == 0;
    // 打开在播放线程异步执行；失败经 onPreviewOpenFailed 通知上层
    // 降音质重试（保持试听标记，上层放弃时调 stopPreview）
    m_pendingOpen = PendingOpen::Preview;
    m_pendingOpenId = isHttp
        ? m_player.openUrl(url, track.name, track.singer,
                           track.albumName, track.intervalSec)
        : m_player.openPath(url, true);
    // 封面后台抓取，tick 里填入
    const int seq = m_coverSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!track.imgUrl.empty()) {
        online::fetchBytesAsync(
            track.imgUrl, 4u << 20,
            [this, seq](bool fetched, std::vector<std::uint8_t> bytes,
                        std::wstring) {
                if (!fetched || bytes.empty())
                    return;
                std::lock_guard<std::mutex> lock(m_coverMutex);
                m_pendingCover = std::move(bytes);
                m_pendingCoverSeq = seq;
            });
    }
    if (m_events.onCurrentChanged)
        m_events.onCurrentChanged();
    return true;
}

void AppController::stopPreview()
{
    if (!m_previewActive)
        return;
    m_previewActive = false;
    m_coverSeq.fetch_add(1, std::memory_order_acq_rel);
    const Track t = m_playlist.trackAt(m_savedLocalIndex);
    if (!t.path.empty()) {
        m_playlist.setCurrentIndex(m_savedLocalIndex);
        m_pendingOpen = PendingOpen::RestoreLocal;
        m_pendingOpenSeek = m_savedLocalPosition;
        m_pendingOpenId = m_player.openPath(t.path, m_savedLocalPlaying);
    } else {
        m_player.stop();
        m_lyrics.clear();
    }
    if (m_events.onCurrentChanged)
        m_events.onCurrentChanged();
}

void AppController::onOpenFinished(std::uint64_t id, bool ok)
{
    if (id != m_pendingOpenId || m_pendingOpen == PendingOpen::None)
        return; // 已被更新的打开取代
    const PendingOpen kind = m_pendingOpen;
    const double seekPos = m_pendingOpenSeek;
    m_pendingOpen = PendingOpen::None;
    if (kind == PendingOpen::Preview) {
        if (!ok && m_events.onPreviewOpenFailed)
            m_events.onPreviewOpenFailed();
        return;
    }
    // 恢复本地/断点：打开成功且位置在时长内才 seek（命令队列保证顺序）
    if (ok && seekPos > 0.0 && seekPos < m_player.duration())
        m_player.seek(seekPos);
}

void AppController::playAtIndex(int sourceIndex)
{
    const Track t = m_playlist.trackAt(sourceIndex);
    if (t.path.empty())
        return;
    // 记播放历史：旧曲压栈，随机模式「上一首」据此回退；
    // 历史回退本身不压栈（否则上一首在两首间来回跳）
    const int old = m_playlist.currentIndex();
    if (!m_historyNav && old >= 0 && old != sourceIndex) {
        const std::wstring oldPath = m_playlist.trackAt(old).path;
        if (!oldPath.empty() && oldPath != t.path) {
            m_playHistory.push_back(oldPath);
            if (m_playHistory.size() > 200)
                m_playHistory.erase(m_playHistory.begin(),
                                    m_playHistory.begin() +
                                        (m_playHistory.size() - 200));
        }
    }
    m_previewActive = false; // 手动播本地曲目即退出试听（不恢复）
    m_pendingOpen = PendingOpen::None;
    m_coverSeq.fetch_add(1, std::memory_order_acq_rel);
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
    if (m_player.positionNow() > 3.0 && m_playlist.currentIndex() >= 0) {
        m_player.seek(0.0);
        return;
    }
    if (m_repeat == RepeatMode::Shuffle) {
        // 按历史回退：弹出目标及其上方失效项，连按逐首往回走
        const int target = previousIndex();
        const std::wstring targetPath =
            target >= 0 ? m_playlist.trackAt(target).path : std::wstring();
        while (!m_playHistory.empty()) {
            const std::wstring top = m_playHistory.back();
            m_playHistory.pop_back();
            if (top == targetPath)
                break;
        }
        m_historyNav = true;
        playAtIndex(target);
        m_historyNav = false;
        return;
    }
    playAtIndex(previousIndex());
}

void AppController::togglePlayPause()
{
    if (m_previewActive) {
        m_player.togglePlayPause();
        return;
    }
    if (m_player.fileName().empty() && m_playlist.totalCount() > 0) {
        playAtIndex(m_playlist.currentIndex() >= 0 ? m_playlist.currentIndex()
                                                   : 0);
        return;
    }
    m_player.togglePlayPause();
}

void AppController::addPathsAndPlay(const std::vector<std::wstring> &paths)
{
    const int before = m_playlist.totalCount();
    m_playlist.addPaths(paths);
    if (m_playlist.totalCount() > before)
        playAtIndex(before); // 播刚加入的第一首
}

void AppController::onPlaybackFinished()
{
    if (m_previewActive) { // 试听播完回到本地（暂停在原位置）
        m_savedLocalPlaying = false;
        stopPreview();
        return;
    }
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

    // 字段与 Qt 版 state.json 一致（version 1），旧文件可直接互读
    json::Value root = json::Value::object();
    root.set(L"version", json::Value(1));
    root.set(L"repeatMode", json::Value(int(m_repeat)));
    root.set(L"volume", json::Value(m_player.volume()));
    // 试听中落盘本地断点，不把直链写进 state
    const Track savedLocal = m_playlist.trackAt(m_savedLocalIndex);
    root.set(L"currentPath",
             json::Value(m_previewActive ? savedLocal.path
                                         : m_player.currentPath()));
    root.set(L"position", json::Value(m_previewActive
                                          ? m_savedLocalPosition
                                          : m_player.positionNow()));
    root.set(L"eqEnabled", json::Value(m_player.eqEnabled()));
    const int preset = std::clamp(m_player.eqPreset(), 0,
                                  int(eq::presets().size()) - 1);
    root.set(L"eqPreset", json::Value(widenAscii(eq::presets()[preset].name)));
    json::Value gains = json::Value::array();
    for (int i = 0; i < eq::kBandCount; ++i)
        gains.push(json::Value(m_player.eqGain(i)));
    root.set(L"eqGains", gains);
    root.set(L"lyricsFontSize", json::Value(m_lyricsFontSize));
    root.set(L"lyricsColor", json::Value(m_lyricsColor));
    root.set(L"lyricsOffsetMs", json::Value(m_lyricsOffsetMs));
    root.set(L"onlineLyricsEnabled", json::Value(m_onlineLyricsEnabled));
    root.set(L"lyricsCoverBg", json::Value(m_lyricsCoverBg));
    root.set(L"lyricsBgDir", json::Value(m_lyricsBgDir));
    root.set(L"skin", json::Value(m_skinName)); // W4 换肤，Qt 版忽略此字段
    root.set(L"closeToTray", json::Value(m_closeToTray)); // W5，Qt 版忽略
    root.set(L"autoPlayOnOpen", json::Value(m_autoPlayOnOpen));
    root.set(L"uiMode", json::Value(m_uiMode)); // 经典/猫形，Qt 版忽略
    // S0 在线音源（路径+启用状态，顺序即取链顺序）与下载设置
    json::Value sources = json::Value::array();
    for (const auto &source : m_sourceEngine.sources()) {
        json::Value item = json::Value::object();
        item.set(L"path", json::Value(source.path));
        item.set(L"enabled", json::Value(source.enabled));
        if (!source.url.empty())
            item.set(L"url", json::Value(source.url));
        sources.push(item);
    }
    root.set(L"sources", sources);
    root.set(L"downloadDir", json::Value(m_downloadDir));
    root.set(L"downloadQuality", json::Value(m_downloadQuality));

    // writeFileBytes 自动建父目录
    text::writeFileBytes(m_statePath, json::stringify(root));
}

void AppController::restoreState()
{
    m_restoring = true;
    m_playlist.load();

    std::vector<std::uint8_t> bytes;
    if (!text::readFileBytes(m_statePath, bytes)) {
        m_restoring = false;
        return;
    }
    const auto doc =
        json::parse(std::string(bytes.begin(), bytes.end()));
    if (!doc) {
        m_restoring = false;
        return;
    }
    const json::Value &root = *doc;

    const int mode = intField(root, L"repeatMode", 0);
    if (mode >= 0 && mode <= 2) {
        m_repeat = RepeatMode(mode);
        if (m_events.onRepeatModeChanged)
            m_events.onRepeatModeChanged();
    }
    m_player.setVolume(numberField(root, L"volume", 0.8));
    {
        // 旧 5 段增益自动迁移到 9 段（对数频率插值）
        std::vector<double> saved;
        if (const json::Value *arr = root.find(L"eqGains")) {
            for (const json::Value &v : arr->asArray())
                saved.push_back(v.asNumber());
        }
        const std::array<double, eq::kBandCount> gains =
            eq::migrateGains(saved.data(), int(saved.size()));
        std::wstring presetName = stringField(root, L"eqPreset");
        if (presetName.empty())
            presetName = L"FLAT";
        m_player.setEqState(boolField(root, L"eqEnabled", false),
                            eq::presetIndexByName(
                                narrowAscii(presetName).c_str()),
                            gains);
    }

    m_lyricsFontSize =
        std::clamp(intField(root, L"lyricsFontSize", 24), 14, 60);
    const std::wstring color = stringField(root, L"lyricsColor");
    if (!color.empty())
        m_lyricsColor = color;
    m_lyricsOffsetMs =
        std::clamp(intField(root, L"lyricsOffsetMs", 0), -5000, 5000);
    m_onlineLyricsEnabled = boolField(root, L"onlineLyricsEnabled", true);
    m_lyricsCoverBg = boolField(root, L"lyricsCoverBg", true);
    m_lyricsBgDir = stringField(root, L"lyricsBgDir");
    {
        const std::wstring skin = stringField(root, L"skin");
        if (!skin.empty())
            m_skinName = skin;
    }
    m_closeToTray = boolField(root, L"closeToTray", false);
    m_autoPlayOnOpen = boolField(root, L"autoPlayOnOpen", false);
    {
        const std::wstring mode = stringField(root, L"uiMode");
        if (mode == L"classic" || mode == L"cat")
            m_uiMode = mode;
    }
    {
        std::vector<online::SourceInfo> restored;
        if (const json::Value *arr = root.find(L"sources")) {
            for (const json::Value &item : arr->asArray()) {
                const std::wstring path = stringField(item, L"path");
                if (path.empty())
                    continue;
                online::SourceInfo info;
                info.path = path;
                info.name = text::baseName(path);
                info.enabled = boolField(item, L"enabled", true);
                info.url = stringField(item, L"url"); // 导入链接本地保存
                // 读脚本头补名称等信息（不试运行，取链时再校验）
                std::vector<uint8_t> bytes;
                if (text::readFileBytes(path, bytes)) {
                    const std::string script(bytes.begin(), bytes.end());
                    online::SourceInfo parsed =
                        online::parseScriptHeader(path, script);
                    parsed.enabled = info.enabled;
                    parsed.url = info.url;
                    info = parsed;
                } else {
                    info.error = L"文件不存在";
                }
                restored.push_back(info);
            }
        }
        m_sourceEngine.restoreSources(std::move(restored));
    }
    m_downloadDir = stringField(root, L"downloadDir");
    {
        const std::wstring quality = stringField(root, L"downloadQuality");
        if (quality == L"128k" || quality == L"320k" || quality == L"flac" ||
            quality == L"flac24bit")
            m_downloadQuality = quality;
    }
    if (m_events.onSettingsChanged)
        m_events.onSettingsChanged();

    // 断点续播：恢复当前曲并定位到上次位置；打开播放开则直接续播，
    // 关则暂停状态等用户按播放
    const int cur = m_playlist.currentIndex();
    const Track t = m_playlist.trackAt(cur);
    const std::wstring savedPath = stringField(root, L"currentPath");
    if (!t.path.empty() && t.path == savedPath) {
        m_pendingOpen = PendingOpen::RestoreState;
        m_pendingOpenSeek = numberField(root, L"position", 0.0);
        m_pendingOpenId = m_player.openPath(t.path, m_autoPlayOnOpen);
    }
    m_restoring = false;
    if (m_events.onCurrentChanged)
        m_events.onCurrentChanged();
}
