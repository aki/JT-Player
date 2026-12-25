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

// 播放列表模型：增删、文件夹递归扫描、搜索过滤、拖拽排序、JSON 持久化。
// 列表为树状：一级列表行（+/- 展开/收起）+ 列表下曲目行。
// 只有「本地列表」一个根列表（在线列表已取消，在线改到在线搜索：
// 空=平台热歌Top50，粘贴歌单链接显示歌单歌曲）；列表可多级嵌套
// （路径以 / 分隔，如 本地列表/摇滚），右键列表行可增加子列表/
// 导入文件夹/删除列表。
// 内部保存全部曲目（source 索引），row 是树状可见行索引（含分类行）；
// currentIndex 始终指 source 索引，currentRow 是它在当前过滤下的可见行
// （-1 不可见）。逻辑与 Qt 版 PlaylistModel 一一对应，去掉
// QAbstractListModel，信号改为 Events 回调。
//
// 线程约定（对应 Qt 版的 QueuedConnection 回填）：
// - 除标签扫描线程外，所有方法应在 UI 线程调用；tracks() 返回的引用
//   也只在 UI 线程安全。
// - 后台标签线程只把结果放入待处理队列并触发 Events::onTagUpdatesPending
//   （在扫描线程上回调！处理函数只能 PostMessage 之类投递到 UI 线程，
//   不要直接调模型方法）。UI 线程收到通知后调 processPendingTagUpdates()
//   真正回填并触发 onTracksChanged。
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

    // 树状可见行：分类行 sourceIndex=-1，曲目行指向 source 索引
    struct Row {
        bool isCategory = false;
        int sourceIndex = -1;
        std::wstring category;
        int trackCount = 0;   // 分类行：该分类（过滤后）曲目数
        bool expanded = true; // 分类行：是否展开（搜索时强制展开）
        int depth = 0;        // 多级列表层级（根列表 0）
    };
    int count() const { return int(m_rows.size()); } // 树状可见行数（含分类行）
    int totalCount() const { return int(m_tracks.size()); }  // 全部曲目数
    int currentIndex() const { return m_current; }
    int currentRow() const;
    const std::wstring &filter() const { return m_filter; }

    const std::vector<Track> &tracks() const { return m_tracks; }
    // 可见行 -> source 索引表（UI 绘制可直接遍历）
    const std::vector<int> &visibleIndices() const { return m_visible; }
    const std::vector<Row> &rows() const { return m_rows; }
    const Row *rowAt(int row) const
    {
        return row >= 0 && row < int(m_rows.size()) ? &m_rows[size_t(row)]
                                                    : nullptr;
    }
    bool isCategoryRow(int row) const
    {
        const Row *r = rowAt(row);
        return r && r->isCategory;
    }
    int firstTrackRow() const; // 第一条曲目行，-1 无
    // 列表（分类）：默认只有本地列表，右键可增删自建列表
    static const std::wstring &localListName();
    static const std::wstring &onlineListName();
    const std::vector<std::wstring> &lists() const { return m_lists; }
    bool isDefaultList(const std::wstring &name) const;
    bool addList(const std::wstring &name);    // 顶层新列表，重名/空名返回 false
    // 在 parent 列表下加子列表（多级）；parent 不存在/重名返回 false
    bool addSubList(const std::wstring &parent, const std::wstring &name);
    // 删列表及其子列表与其中曲目（不动文件）；本地根列表不可删
    bool removeList(const std::wstring &name);
    // 点分类行 +/-：展开/收起该分类（搜索过滤时强制展开，不切换）
    bool toggleCategoryAtRow(int row);
    Track trackAt(int sourceIndex) const;
    int sourceIndexAtRow(int row) const;

    // 持久化文件路径（默认 appDataDir()/playlist.json，测试可改临时文件）
    void setStoragePath(const std::wstring &path) { m_storagePath = path; }
    const std::wstring &storagePath() const { return m_storagePath; }

    void setCurrentIndex(int sourceIndex);
    void setFilter(const std::wstring &filter);

    // 添加文件（去重：同路径已存在则跳过；不支持的扩展名跳过），返回新增数。
    // .m3u/.m3u8/.pls 按歌单导入（相对路径按歌单所在目录解析）；
    // category 空=本地列表，非空归入该列表（不存在则新建），已有曲目改归该列表。
    int addPaths(const std::vector<std::wstring> &paths,
                 const std::wstring &category = L"");
    // 文件夹递归扫描支持的音频文件并添加，返回新增数；
    // category 空=本地列表，非空归入该列表（本地子列表右键导入文件夹）
    int addFolderPath(const std::wstring &dirPath,
                      const std::wstring &category = L"");
    // 在线曲目入列表：在线列表已取消，恒返回 0（保留接口兼容）
    int addOnlineTracks(const std::vector<Track> &tracks,
                        const std::wstring &category);

    // 按可见行删除（多选删除）；删除当前曲时 currentIndex 置 -1
    void removeRowsAt(const std::vector<int> &rows);
    void removeSourceIndices(const std::vector<int> &indices);
    void clear();

    // 拖拽排序：可见行 from 移到 to（过滤状态下同样可用，按可见序列重排）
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
    int addPathsInternal(const std::vector<std::wstring> &paths,
                         const std::wstring &category, int depth);
    std::wstring normalizeCategory(const std::wstring &category);
    static Track makeTrack(const std::wstring &path,
                           const std::wstring &category);
    void queueTagScan(const std::vector<std::wstring> &paths);
    bool matches(const Track &t) const;

    void fireCount() const { if (m_events.onCountChanged) m_events.onCountChanged(); }
    void fireCurrent() const { if (m_events.onCurrentChanged) m_events.onCurrentChanged(); }
    void fireFilter() const { if (m_events.onFilterChanged) m_events.onFilterChanged(); }
    void fireTracks() const { if (m_events.onTracksChanged) m_events.onTracksChanged(); }

    std::vector<Track> m_tracks;
    std::vector<int> m_visible; // 可见曲目行 -> source 索引
    std::vector<Row> m_rows;    // 树状可见行（分类行 + 展开的曲目行）
    std::vector<std::wstring> m_lists;  // 列表顺序（持久化），默认只有本地
    std::set<std::wstring> m_collapsed; // 收起的列表名（持久化）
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
