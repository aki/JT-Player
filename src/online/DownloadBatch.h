#pragma once
// 一键下载/批量下载的队列状态机（纯逻辑，可离线单测）：
// - 固定并发上限（默认 4 worker）：active 永不超过上限；
// - 同 key（平台+songmid）重复入队跳过计数，已下载跳过计数；
// - 失败只计数汇总，不中断整批；进度 = 已处理/总数。
// 本类只管状态，不做网络/文件 IO；实际取链（串行锁）与文件下载
// （并行）在 JTApp 的 download worker 线程里执行。
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace online {

struct DownloadBatchStats {
    int total = 0;             // 本批尝试入队总数（含跳过）
    int queued = 0;            // 等待中
    int active = 0;            // 进行中（<= 并发上限）
    int done = 0;              // 成功
    int failed = 0;            // 失败（汇总，不中断）
    int skippedQueued = 0;     // 已在队列/进行中，重复点击跳过
    int skippedDownloaded = 0; // 已下载跳过
    int processed() const
    {
        return done + failed + skippedQueued + skippedDownloaded;
    }
    bool idle() const { return queued == 0 && active == 0; }
};

class DownloadBatch {
public:
    static constexpr int kMaxWorkers = 4; // 固定 4 并行下载
    explicit DownloadBatch(int maxWorkers = kMaxWorkers)
        : m_maxWorkers(maxWorkers < 1 ? 1 : maxWorkers)
    {
    }
    int maxWorkers() const { return m_maxWorkers; }
    const DownloadBatchStats &stats() const { return m_stats; }

    enum class Enqueue { Added, Duplicate, AlreadyDownloaded };
    // alreadyDownloaded: 调用方已知的已下载（播放列表已有/本次会话完成/
    // worker 查到目标文件时用 markSkippedDownloaded 补记）。
    Enqueue enqueue(const std::string &key, bool alreadyDownloaded = false)
    {
        if (m_stats.idle() && m_stats.total > 0 && m_batchClosed) {
            m_stats = DownloadBatchStats{}; // 新一批重新计数
            m_batchClosed = false;
        }
        ++m_stats.total;
        if (alreadyDownloaded || m_downloadedKeys.count(key)) {
            ++m_stats.skippedDownloaded;
            return Enqueue::AlreadyDownloaded;
        }
        if (m_states.count(key)) {
            ++m_stats.skippedQueued;
            return Enqueue::Duplicate;
        }
        m_states[key] = State::Queued;
        ++m_stats.queued;
        return Enqueue::Added;
    }
    // 有空位且该 key 在排队时转入进行中，返回是否成功启动
    bool tryStart(const std::string &key)
    {
        auto it = m_states.find(key);
        if (it == m_states.end() || it->second != State::Queued)
            return false;
        if (m_stats.active >= m_maxWorkers)
            return false;
        it->second = State::Active;
        --m_stats.queued;
        ++m_stats.active;
        return true;
    }
    bool canStartMore() const
    {
        return m_stats.active < m_maxWorkers && m_stats.queued > 0;
    }
    void finish(const std::string &key, bool ok)
    {
        auto it = m_states.find(key);
        if (it == m_states.end())
            return;
        if (it->second == State::Active)
            --m_stats.active;
        else if (it->second == State::Queued)
            --m_stats.queued;
        m_states.erase(it);
        if (ok) {
            ++m_stats.done;
            m_downloadedKeys.insert(key); // 本会话内再点直接跳过
        } else {
            ++m_stats.failed;
        }
        if (m_stats.idle())
            m_batchClosed = true;
    }
    // worker 查到目标文件已存在：按已下载跳过收尾（不算失败）
    void markSkippedDownloaded(const std::string &key)
    {
        auto it = m_states.find(key);
        if (it == m_states.end())
            return;
        if (it->second == State::Active)
            --m_stats.active;
        else if (it->second == State::Queued)
            --m_stats.queued;
        m_states.erase(it);
        ++m_stats.skippedDownloaded;
        m_downloadedKeys.insert(key);
        if (m_stats.idle())
            m_batchClosed = true;
    }
    bool contains(const std::string &key) const
    {
        return m_states.count(key) != 0;
    }
    bool downloaded(const std::string &key) const
    {
        return m_downloadedKeys.count(key) != 0;
    }
    // 退出时丢弃未启动的排队项（进行中的由 worker 收尾）
    void cancelQueued()
    {
        for (auto it = m_states.begin(); it != m_states.end();) {
            if (it->second == State::Queued) {
                it = m_states.erase(it);
                --m_stats.queued;
            } else {
                ++it;
            }
        }
        if (m_stats.idle())
            m_batchClosed = true;
    }

private:
    enum class State { Queued, Active };
    int m_maxWorkers;
    DownloadBatchStats m_stats;
    bool m_batchClosed = false;
    std::unordered_map<std::string, State> m_states;
    std::unordered_set<std::string> m_downloadedKeys;
};

// 下载失败标记（纯逻辑，可离线单测）：按下载键（平台+songmid）
// 记录真失败的歌曲，供在线面板把歌名标红。标记随当前结果集
// 生命周期：滚动/切页回来/关面板再开都不丢（键匹配，不串歌）；
// 重试入队或成功/已下载跳过时清除，加载新结果时整表清除。
class FailedDownloadMarks {
public:
    void markFailed(const std::string &key) { m_keys.insert(key); }
    void clear(const std::string &key) { m_keys.erase(key); }
    void clearAll() { m_keys.clear(); }
    bool failed(const std::string &key) const
    {
        return m_keys.count(key) != 0;
    }
    std::size_t size() const { return m_keys.size(); }

private:
    std::unordered_set<std::string> m_keys;
};

// 下载 UI 更新合并节流（纯逻辑，可离线单测）：
// 4 个 worker 的进度/完成事件只置脏标志，UI 以固定节奏批量刷新，
// 避免每首/每百分比都触发整帧绘制+Present 把呈现队列打满闪烁。
// 状态计数保存在 DownloadBatch 里，节流只延迟刷新不丢最终计数；
// 整批结束时调用方 force 刷新，汇总立即显示。
class DownloadUiCoalescer {
public:
    static constexpr std::uint64_t kIntervalMs = 150;
    explicit DownloadUiCoalescer(std::uint64_t intervalMs = kIntervalMs)
        : m_intervalMs(intervalMs)
    {
    }
    void markDirty() { m_dirty = true; }
    bool dirty() const { return m_dirty; }
    bool shouldFlush(std::uint64_t nowMs, bool force = false) const
    {
        if (!m_dirty)
            return false;
        if (force || m_lastFlushMs == 0)
            return true;
        return nowMs >= m_lastFlushMs + m_intervalMs;
    }
    void flushed(std::uint64_t nowMs)
    {
        m_dirty = false;
        m_lastFlushMs = nowMs;
    }

private:
    std::uint64_t m_intervalMs;
    std::uint64_t m_lastFlushMs = 0;
    bool m_dirty = false;
};

} // namespace online
