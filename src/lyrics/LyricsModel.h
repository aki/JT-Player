#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

// 本地歌词模型：歌曲同名 .lrc 解析（多时间标签、[offset:]、ti/ar/al 元信息），
// 按播放位置滚动高亮。逻辑与 Qt 版 LyricsModel 一一对应，
// QAbstractListModel/信号改为普通类 + Events 回调。
class LyricsModel {
public:
    struct Line {
        double time = 0.0; // 秒
        std::wstring text;
    };

    struct Events {
        std::function<void()> onLyricsChanged;
        std::function<void()> onCurrentChanged;
    };

    LyricsModel() = default;
    LyricsModel(const LyricsModel &) = delete;
    LyricsModel &operator=(const LyricsModel &) = delete;

    void setEvents(Events events) { m_events = std::move(events); }

    bool hasLyrics() const { return !m_lines.empty(); }
    int currentIndex() const { return m_current; }
    int lineCount() const { return int(m_lines.size()); }
    const std::wstring &sourceLabel() const { return m_sourceLabel; }
    const std::wstring &title() const { return m_title; }
    const std::wstring &artist() const { return m_artist; }
    const std::wstring &album() const { return m_album; }
    const std::vector<Line> &lines() const { return m_lines; }

    // 位置（秒）对应的当前行（-1 = 第一行之前），纯逻辑供测试
    int indexAt(double seconds) const;

    // 按歌曲路径找同名 .lrc（同目录、同主名，大小写扩展名都试），找不到清空
    bool loadForTrack(const std::wstring &trackPath);
    // 后台线程用：只读同名 .lrc 文本（不碰模型），找不到返回 false
    static bool readLocalLyricsText(const std::wstring &trackPath,
                                    std::wstring &outText);
    // 直接解析 LRC 文本（测试与在线歌词共用）
    bool loadFromText(const std::wstring &text,
                      const std::wstring &sourceLabel = L"");
    void clear();
    // 无歌词时的状态标签（如「搜索歌词…」「未找到歌词」），界面左上显示
    void setStatusLabel(const std::wstring &label);
    // 播放位置更新（秒）：只在当前行变化时回调，30fps 调用也便宜
    void setPosition(double seconds);

private:
    void fireLyrics() const { if (m_events.onLyricsChanged) m_events.onLyricsChanged(); }
    void fireCurrent() const { if (m_events.onCurrentChanged) m_events.onCurrentChanged(); }

    std::vector<Line> m_lines;
    int m_current = -1;
    std::wstring m_sourceLabel;
    std::wstring m_title;
    std::wstring m_artist;
    std::wstring m_album;
    Events m_events;
};
