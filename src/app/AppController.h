#pragma once
// 总调度：把 PlayerEngine 与 PlaylistModel 接起来，管循环模式、上下首、
// 结束自动下一首、歌词来源（本地 > 内嵌 > 在线）、断点续播与状态持久化。
// Qt 版的 QTimer 改为 tick()：调用方（UI 消息循环/定时器）须周期调用，
// 内部依次做引擎 tick、在线歌词结果排空、歌词位置更新、
// 2 秒防抖保存与播放中每 5 秒断点保存（对应 Qt 版两个 QTimer）。
//
// 事件约定：player()/playlist() 的 Events 已被本控制器占用（播放结束、
// 切歌、音量/EQ/列表变化都要接），界面不要再 setEvents 覆盖它们，
// 否则控制器接线会断；界面刷新靠 AppController::Events + tick 后读
// 子对象状态。lyrics() 的 Events 控制器未占用，界面可自行订阅。
// OnlineLyrics 的事件在后台线程触发，控制器只把结果暂存，
// 在 tick()（调用方线程）里才填入 LyricsModel，界面无需跨线程处理。
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "audio/PlayerEngine.h"
#include "lyrics/LyricsModel.h"
#include "lyrics/OnlineLyrics.h"
#include "online/OnlineSearch.h"
#include "online/SourceEngine.h"
#include "playlist/PlaylistModel.h"

class AppController
{
public:
    enum class RepeatMode { ListLoop, RepeatOne, Shuffle }; // 值 0/1/2 落盘

    struct Events {
        std::function<void()> onRepeatModeChanged;
        std::function<void()> onCurrentChanged; // 当前曲/标题歌手专辑变化
        std::function<void()> onSettingsChanged; // 歌词字号/颜色/偏移/在线开关
    };

    AppController();
    ~AppController(); // 取消在途在线歌词并 saveState()
    AppController(const AppController &) = delete;
    AppController &operator=(const AppController &) = delete;

    void setEvents(Events events) { m_events = std::move(events); }

    PlayerEngine *player() { return &m_player; }
    PlaylistModel *playlist() { return &m_playlist; }
    LyricsModel *lyrics() { return &m_lyrics; }
    RepeatMode repeatMode() const { return m_repeat; }
    // 设置（齿轮面板）：歌词字号/当前行颜色/时间偏移/在线歌词开关
    int lyricsFontSize() const { return m_lyricsFontSize; }
    std::wstring lyricsColor() const { return m_lyricsColor; }
    int lyricsOffsetMs() const { return m_lyricsOffsetMs; }
    bool onlineLyricsEnabled() const { return m_onlineLyricsEnabled; }
    // 歌词背景：封面开关（默认开）+ 自定义文件夹轮播（空=用封面）
    bool lyricsCoverBg() const { return m_lyricsCoverBg; }
    std::wstring lyricsBgDir() const { return m_lyricsBgDir; }
    // 当前皮肤名（skins/<name>.json 的文件名主干，W4 换肤持久化；
    // Qt 版 state.json 无此字段，多出的字段互读无影响）
    std::wstring skinName() const { return m_skinName; }
    // W5：关闭按钮最小化到托盘（默认关，state.json closeToTray）
    bool closeToTray() const { return m_closeToTray; }
    // 打开播放：启动恢复断点后自动续播（默认关，state.json autoPlayOnOpen）
    bool autoPlayOnOpen() const { return m_autoPlayOnOpen; }
    // 界面模式：L"classic" 三栏机架 / L"cat" 大猫脸异形窗（state.json uiMode）
    std::wstring uiMode() const { return m_uiMode; }
    // S0 在线音源引擎（第三方音源脚本管理与取链，不内置音源）
    online::SourceEngine *sourceEngine() { return &m_sourceEngine; }
    const online::SourceEngine *sourceEngine() const { return &m_sourceEngine; }
    // 下载设置（S3 下载用，设置「音源」页可改）：目录与默认音质
    std::wstring downloadDir() const { return m_downloadDir; }
    std::wstring downloadQuality() const { return m_downloadQuality; }
    std::wstring currentTitle() const;
    std::wstring currentArtist() const;
    std::wstring currentAlbum() const;

    // 状态文件路径（默认 appDataDir()/state.json，测试可改）
    void setStatePath(const std::wstring &path) { m_statePath = path; }
    std::wstring statePath() const { return m_statePath; }
    // 下一首的 source 索引（纯逻辑，供测试）：manual=true 为手动切歌
    int nextIndex(bool manual) const;
    // 随机模式返回播放历史里上一次播放的曲目（无历史时回退列表上一首），
    // 其余模式为列表上一首
    int previousIndex() const;

    void setRepeatMode(RepeatMode mode);
    void cycleRepeatMode();
    void setLyricsFontSize(int px);                    // 钳制 14..60
    void setLyricsColor(const std::wstring &color);    // L"#RRGGBB"
    void setLyricsOffsetMs(int ms);                    // 钳制 -5000..5000
    void setOnlineLyricsEnabled(bool enabled);
    void setLyricsCoverBg(bool enabled);
    void setLyricsBgDir(const std::wstring &dir); // 空=清除轮播文件夹
    void setSkinName(const std::wstring &name); // 落盘，界面负责重载 Theme
    void setCloseToTray(bool enabled);
    void setAutoPlayOnOpen(bool enabled);
    void setUiMode(const std::wstring &mode); // 仅 classic/cat，落盘
    void setDownloadDir(const std::wstring &dir);
    void setDownloadQuality(const std::wstring &quality); // 128k/320k/flac/flac24bit
    // 在线试听（S2）：不入播放列表；停止/播完回到试听前的本地曲目与位置
    bool previewActive() const { return m_previewActive; }
    std::wstring previewPlatform() const { return m_previewPlatform; }
    bool playPreview(const online::OnlineTrack &track,
                     const std::wstring &url); // 直链打开失败返回 false
    void stopPreview(); // 回到本地播放（恢复位置，原在播放则继续播）
    void playAtRow(int row);          // 双击列表行（可见行）
    void playAtIndex(int sourceIndex);
    void playNext();
    void playPrevious();              // 播放 >3 秒时先回到本曲开头
    void togglePlayPause();
    void addPathsAndPlay(const std::vector<std::wstring> &paths);
    void restoreState();              // 启动时恢复列表+断点（打开播放开则续播）
    void saveState() const;
    // 调用方周期调用（建议 <=250ms，与 Qt 版引擎位置定时器同频）：
    // 引擎 tick、在线歌词结果排空、歌词位置、防抖/断点保存
    void tick();

private:
    void onPlaybackFinished();
    void loadLyricsForCurrent(); // 本地 > 内嵌 > 在线（开关关则不搜）
    void applyLyricsPosition();  // 播放位置 + 用户偏移 -> 歌词当前行
    void scheduleSaveDebounce() const; // 2 秒防抖（标签回填/EQ 拖动等高频变化）
    void drainPendingOnlineLyrics();   // tick 里把后台歌词结果填入模型

    // 同步/暂存成员声明在子对象之前：析构时后销毁，
    // 后台线程（在线歌词/列表标签扫描）回调不会碰到已销毁的 mutex/atomic
    mutable bool m_savePending = false; // saveState 为 const 故 mutable
    mutable std::chrono::steady_clock::time_point m_saveDeadline{};
    std::chrono::steady_clock::time_point m_lastPeriodicSave{};
    mutable std::mt19937 m_rng; // Shuffle 用
    std::atomic<bool> m_tagUpdatesPending{false}; // 列表后台标签待回填
    // 在线歌词后台结果暂存：序号防切歌后旧结果落到新曲上
    std::atomic<int> m_onlineSeq{0};
    std::mutex m_pendingMutex;
    std::optional<std::pair<std::wstring, std::wstring>> m_pendingLyrics;
    int m_pendingSeq = -1;
    bool m_pendingFailed = false;

    PlayerEngine m_player;
    PlaylistModel m_playlist;
    LyricsModel m_lyrics;
    OnlineLyrics m_onlineLyrics; // 声明在 lyrics 之后：析构先 join 其线程
    online::SourceEngine m_sourceEngine;
    Events m_events;
    RepeatMode m_repeat = RepeatMode::ListLoop;
    std::wstring m_statePath;
    bool m_restoring = false;
    int m_lyricsFontSize = 24;
    std::wstring m_lyricsColor = L"#3DDBD9"; // theme::signal
    int m_lyricsOffsetMs = 0;
    bool m_onlineLyricsEnabled = true;
    bool m_lyricsCoverBg = true;
    std::wstring m_lyricsBgDir;
    std::wstring m_skinName = L"default";
    bool m_closeToTray = false;
    bool m_autoPlayOnOpen = false;
    std::wstring m_uiMode = L"classic";
    std::wstring m_downloadDir; // 空=默认（音乐/JT Player），restore 时填充
    std::wstring m_downloadQuality = L"flac24bit"; // 默认最高档：搜索显示 24bit 时下载也先取 24bit
    // 在线试听状态：进入时记下本地曲目/位置/播放态，停止时恢复
    bool m_previewActive = false;
    std::wstring m_previewPlatform;
    std::wstring m_previewTitle;
    std::wstring m_previewArtist;
    std::wstring m_previewAlbum;
    // 播放历史（路径栈，back=当前曲之前播的那首）：切歌时压入旧曲，
    // 随机模式「上一首」按历史回退而非列表顺序；存路径免列表增删错位
    mutable std::vector<std::wstring> m_playHistory;
    bool m_historyNav = false; // 历史回退切歌时不把当前曲再压回栈顶
    int m_savedLocalIndex = -1;
    double m_savedLocalPosition = 0.0;
    bool m_savedLocalPlaying = false;
    // 试听封面后台抓取结果暂存（tick 里填入引擎，序号防串曲）
    std::atomic<int> m_coverSeq{0};
    std::mutex m_coverMutex;
    std::optional<std::vector<std::uint8_t>> m_pendingCover;
    int m_pendingCoverSeq = -1;
};
