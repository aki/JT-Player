#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "playlist/Track.h"

// 播放列表模型：纯平铺一列歌曲（无根行/分类/子列表/树）。
// 增删、文件夹递归扫描、搜索过滤、拖拽排序、JSON 持久化。
// 旧 playlist.json（本地列表根 + 多级子列表）在 load 时按原显示顺序
// 拍平合并去重，当前曲映射，在线曲目丢弃；新存盘 version 3 只有曲目。
// 内部保存全部曲目（source 索引），row 是过滤后的可见行索引；
// currentIndex 始终指 source 索引，currentRow 是它在当前过滤下的可见行
// （-1 不可见）。
//
// 线程约定：
// - 除标签扫描线程外，所有方法应在 UI 线程调用；tracks() 返回的引用
//   也只在 UI 线程安全。文件扫描走 expandImportPaths 在 worker 展开。
// - 后台标签线程只把结果放入待处理队列并触发 Events::onTagUpdatesPending
//   （在扫描线程上回调！处理函数只能投递到 UI 线程）。
// - 其余 Events 回调都在调用方线程（即 UI 线程）同步触发。
class PlaylistModel {
public:
    struct Events {
        std::function<void()> onCountChanged;
        std::function<void()> onCurrentChanged;
        std::function<void()> onFilterChanged;
        std::function<void()> onTracksChanged;
        // 后台标签结果待回填（扫描线程回调，见上方线程约定）
        std::function<void()> onTagUpdatesPending;
    };

    PlaylistModel();
    ~PlaylistModel();
    PlaylistModel(const PlaylistModel &) = delete;
    PlaylistModel &operator=(const PlaylistModel &) = delete;

    // 建议在添加曲目/加载之前设置；与扫描线程的回调读取做了互斥保护
    void setEvents(Events events)
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_events = std::move(events);
    }

    // 可见行：平铺曲目行，sourceIndex 指向全部曲目
    struct Row {
        int sourceIndex = -1;
    };
    int count() const { return int(m_rows.size()); } // 可见行数
    int totalCount() const { return int(m_tracks.size()); }
    int currentIndex() const { return m_current; }
    int currentRow() const;
    const std::wstring &filter() const { return m_filter; }
    const std::vector<Track> &tracks() const { return m_tracks; }
    const std::vector<int> &visibleIndices() const { return m_visible; }
    const std::vector<Row> &rows() const { return m_rows; }
    const Row *rowAt(int row) const
    {
        return row >= 0 && row < int(m_rows.size()) ? &m_rows[size_t(row)]
                                                    : nullptr;
    }
    int firstTrackRow() const { return m_rows.empty() ? -1 : 0; }
    Track trackAt(int sourceIndex) const;
    int sourceIndexAtRow(int row) const;

    // 持久化文件路径（默认 appDataDir()/playlist.json，测试可改临时文件）
    void setStoragePath(const std::wstring &path) { m_storagePath = path; }
    const std::wstring &storagePath() const { return m_storagePath; }

    void setCurrentIndex(int sourceIndex);
    void setFilter(const std::wstring &filter);

    // 添加文件（去重：同路径已存在则跳过；不支持的扩展名跳过），
    // 追加到平铺列表末尾，返回新增数。.m3u/.m3u8/.pls 按歌单导入。
    int addPaths(const std::vector<std::wstring> &paths);
    // 文件夹递归扫描并追加（UI 线程应走 expandImportPaths 后台展开）
    int addFolderPath(const std::wstring &dirPath);
    // 后台线程用（不碰模型状态）：展开导入路径——文件夹递归扫描、
    // 歌单文件解析、只留支持的音频；UI 线程拿到结果再 addPaths 入列表，
    // 避免 UI 线程做文件扫描。
    static std::vector<std::wstring> expandImportPaths(
        const std::vector<std::wstring> &paths);

    // 按可见行删除（多选删除）；删除当前曲时 currentIndex 置 -1
    void removeRowsAt(const std::vector<int> &rows);
    void removeSourceIndices(const std::vector<int> &indices);
    void clear();

    // 拖拽排序：可见行 from 移到 to（过滤状态下同样可用）
    void moveRow(int fromRow, int toRow);

    bool save() const;
    bool load();

    // 标签回填（按路径匹配，标题/歌手/专辑/时长）；有变化才发 onTracksChanged
    void updateTrackTags(const std::wstring &path, const std::wstring &title,
                         const std::wstring &artist,
                         const std::wstring &album, double duration);
    // UI 线程调用：把后台扫描队列里的标签结果全部回填
    void processPendingTagUpdates();

private:
    struct PendingTags {
        std::wstring path;
        std::wstring title;
        std::wstring artist;
        std::wstring album;
        double duration = 0.0;
    };

    void rebuildVisible();
    int addPathsInternal(const std::vector<std::wstring> &paths, int depth);
    static Track makeTrack(const std::wstring &path);
    void queueTagScan(const std::vector<std::wstring> &paths);
    bool matches(const Track &t) const;

    void fireCount() const { if (m_events.onCountChanged) m_events.onCountChanged(); }
    void fireCurrent() const { if (m_events.onCurrentChanged) m_events.onCurrentChanged(); }
    void fireFilter() const { if (m_events.onFilterChanged) m_events.onFilterChanged(); }
    void fireTracks() const { if (m_events.onTracksChanged) m_events.onTracksChanged(); }

    std::vector<Track> m_tracks;
    std::vector<int> m_visible; // 可见曲目行 -> source 索引
    std::vector<Row> m_rows;    // 平铺可见行
    int m_current = -1;
    std::wstring m_filter;
    std::wstring m_storagePath;
    Events m_events;

    std::thread m_tagThread;
    std::atomic<bool> m_tagStop{false};
    std::atomic<unsigned> m_tagGeneration{0};
    std::mutex m_pendingMutex;
    std::vector<PendingTags> m_pending;
};
