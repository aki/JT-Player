#pragma once
// 在线歌词：无本地 .lrc、无内嵌歌词时，网易云优先、QQ 音乐兜底搜索歌词
// （接口与匹配策略沿用旧 JS 版 main.js / Qt 版），结果缓存到
// appDataDir()/lyrics-cache/<歌手___歌名>.lrc（首行 [by:jt-online:来源]，UTF-8）。
//
// 线程模型（与 Qt 版信号槽不同，调用方务必注意）：
// - fetch() 立即返回，缓存读取与 WinHTTP 同步请求都在 std::thread 后台执行；
// - Events::onReady / onFailed 在后台线程触发，回调里不要直接碰 UI /
//   非线程安全的模型，须自行投递回 UI 线程（AppController 用 tick() 排空）；
// - 再次 fetch() 或 cancel() 会递增代次计数，旧代次结果在每一步请求后、
//   写缓存前、触发事件前都会被丢弃（在途的单次 HTTP 请求本身不中断，
//   最长等到 12 秒超时）；
// - 析构递增代次并 join 全部工作线程，可能阻塞至在途请求超时为止。
// 非 Windows 平台无 WinHTTP：网络请求直接失败（走 onFailed），缓存仍可用，
// 便于在 Linux 上做解析/缓存的语法与逻辑检查。
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace onlinelyrics {

// 缓存文件名 key：歌手___歌名，非法字符换 _，截 120 字符（同旧版）
std::wstring cacheKey(const std::wstring &artist, const std::wstring &title);
// 来源 id -> 界面标签（netease/qq，cached 时加「缓存」后缀；未知来源按网易云）
std::wstring sourceLabel(const std::wstring &source, bool cached);

// 以下解析函数纯逻辑供测试：输入接口原始响应（UTF-8），输出 id/mid 或
// LRC 文本，失败返回空串。匹配打分同旧版：名次越靠前越高，歌名/歌手包含加分。
std::wstring parseNeteaseSearch(const std::string &body,
                                const std::wstring &title,
                                const std::wstring &artist);
std::wstring parseNeteaseLyric(const std::string &body);
std::wstring parseQqSearch(const std::string &body, const std::wstring &title,
                           const std::wstring &artist);
std::wstring parseQqLyric(const std::string &body);

} // namespace onlinelyrics

class OnlineLyrics
{
public:
    struct Events {
        // 成功：lrcText 为 LRC 全文，label 如「网易云歌词」/「QQ音乐歌词 · 缓存」
        std::function<void(const std::wstring &lrcText,
                           const std::wstring &label)> onReady;
        std::function<void()> onFailed; // 两家都没找到 / 网络失败 / 标题歌手皆空
    };

    OnlineLyrics() = default;
    ~OnlineLyrics(); // 递增代次并 join 工作线程（见文件头注释）
    OnlineLyrics(const OnlineLyrics &) = delete;
    OnlineLyrics &operator=(const OnlineLyrics &) = delete;

    void setEvents(Events events);
    void setCacheDir(const std::wstring &dir) { m_cacheDir = dir; } // 测试注入
    std::wstring cacheDir() const; // 默认 text::appDataDir() + L"/lyrics-cache"

    // 搜索歌词：先查缓存，再网易云 -> QQ。异步，事件在后台线程触发。
    // fetch/setCacheDir/cacheDir 约定只在调用方（UI）线程调用；cancel 可跨线程。
    void fetch(const std::wstring &title, const std::wstring &artist);
    void cancel(); // 切歌/已有本地歌词时调用，丢弃在途结果（递增代次）
    // 递增代次并 join 全部工作线程（析构自动调用；显式调用后对象仍可再 fetch）。
    // 持有者析构时应先 shutdown，确保后台回调不再触碰其成员。
    void shutdown();

private:
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    void runFetch(int generation, std::wstring title, std::wstring artist,
                  std::wstring cacheDir);
    bool isStale(int generation) const
    {
        return generation != m_generation.load(std::memory_order_acquire);
    }
    void fireReady(int generation, const std::wstring &lrc,
                   const std::wstring &label);
    void fireFailed(int generation);
    void pruneWorkers(); // join 已结束的工作线程（fetch 时顺手清理）

    std::wstring m_cacheDir;
    std::atomic<int> m_generation{0};
    std::mutex m_eventsMutex;
    Events m_events;
    std::vector<Worker> m_workers; // 仅调用方线程访问（析构除外，须无并发 fetch）
};
