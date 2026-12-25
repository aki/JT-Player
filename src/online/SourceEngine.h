#pragma once
// 在线音源引擎（S0）：第三方音源脚本（洛雪 LX Music .js 格式）的
// 管理与 musicUrl 取链。脚本在 QuickJS 沙箱里执行：
// - 每音源每次取链新建独立 runtime/context，用完即销毁，崩溃/泄漏隔离；
// - 内存上限 32MB、栈上限、单次取链总超时（默认 20s）；
// - 脚本只能通过 lx.request 发 HTTP 请求，无文件/进程/DLL 访问；
// - lx.utils.crypto 走 BCrypt（md5/aes/rsa/randomBytes），zlib 自带实现。
// 软件不内置任何音源，音源文件由用户在设置「音源」页自行导入。
//
// 线程模型：resolveMusicUrl 在内部工作线程执行，回调也在该线程触发，
// 调用方（UI）需自行切回 UI 线程。管理接口（增删/排序/启停）可在
// UI 线程调用，与取链并发安全（内部加锁，取链开始时快照音源列表）。
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace online {

struct SourceInfo {
    std::wstring path;        // .js 文件路径（导入时原路径，不拷贝）
    std::wstring name;        // 脚本头 @name，缺失时用文件名
    std::wstring version;     // @version
    std::wstring author;      // @author
    std::wstring description; // @description
    bool enabled = true;
    std::wstring url;       // URL 导入时的链接（本地保存，一键更新优先用它）
    std::wstring updateUrl; // 脚本头 @updateUrl（无导入链接时兜底）
    // 脚本 inited 声明支持的平台（kw/kg/tx/wy/mg），导入校验时填充；
    // 未校验/校验失败为空，error 记录原因。
    std::vector<std::string> platforms;
    std::wstring error;
};

// 一键更新取哪个链接：URL 导入的用本地保存的导入链接，
// 文件导入的才用脚本头 @updateUrl。非 http(s) 视为无链接。
inline std::wstring sourceUpdateUrl(const SourceInfo &source)
{
    auto isHttp = [](const std::wstring &u) {
        return u.rfind(L"https://", 0) == 0 || u.rfind(L"http://", 0) == 0;
    };
    if (isHttp(source.url))
        return source.url;
    if (isHttp(source.updateUrl))
        return source.updateUrl;
    return {};
}

struct ResolveResult {
    bool ok = false;
    std::wstring url;        // 成功时的直链
    std::wstring sourceName; // 成功音源名
    std::wstring error;      // 失败原因（给用户看的中文）
};

class SourceEngine {
public:
    using ResolveCallback = std::function<void(ResolveResult)>;
    using ChangedCallback = std::function<void()>;

    SourceEngine() = default;
    ~SourceEngine();
    SourceEngine(const SourceEngine &) = delete;
    SourceEngine &operator=(const SourceEngine &) = delete;

    void setChangedCallback(ChangedCallback cb)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_changed = std::move(cb);
    }

    std::vector<SourceInfo> sources() const;
    bool hasEnabledSource() const;
    int enabledCount() const;

    // 导入音源文件：读脚本头 + 沙箱试运行校验（注册 handler 并 inited）。
    // 成功加入列表并返回 true；失败返回 false 且 error 填原因（不加入）。
    // 同路径重复导入视为更新（替换原条目，保留启用状态与位置）。
    bool importSource(const std::wstring &path, std::wstring *error,
                      const std::wstring &url = std::wstring());
    // 一键更新：新脚本先沙箱校验，通过才原子替换文件并刷新条目
    // （保留启用状态/位置/导入 URL）；校验/写入失败旧文件不动。
    // 内容与现有文件相同返回 true 且 *unchanged=true。
    bool updateSource(const std::wstring &path,
                      const std::vector<std::uint8_t> &bytes,
                      std::wstring *error, bool *unchanged = nullptr);
    // 从持久化恢复（不校验，平台信息等首次取链/导入时再补）
    void restoreSources(std::vector<SourceInfo> sources);
    void removeSource(int index);
    void setEnabled(int index, bool enabled);
    void moveSource(int index, int delta); // delta -1 上移 / +1 下移

    // musicUrl 取链：按启用顺序逐个音源尝试，失败换下一个。
    // source 为平台 id（kw/kg/tx/wy/mg），quality 为 128k/320k/flac/flac24bit，
    // musicInfoJson 为 UTF-8 JSON 对象字符串（洛雪 musicInfo 结构）。
    // 无启用音源时立即回调失败并给出导入提示。
    void resolveMusicUrl(const std::string &source,
                         const std::string &quality,
                         const std::string &musicInfoJson,
                         ResolveCallback callback);

    // 同步版（测试/后台线程用）：阻塞直到取链完成或超时。
    ResolveResult resolveMusicUrlSync(const std::string &source,
                                      const std::string &quality,
                                      const std::string &musicInfoJson,
                                      int timeoutMs = 20000);

private:
    void notifyChanged();

    mutable std::mutex m_mutex;
    // 取链串行化：试听/下载/连点并发时只跑一个会话，避免多音源
    // 多会话同时在不同线程跑 QuickJS/WinHTTP 把窗口拖崩
    std::mutex m_resolveMutex;
    std::vector<SourceInfo> m_sources;
    ChangedCallback m_changed;
};

// 解析脚本头注释（@name/@version/@author/@description），供导入与测试用。
SourceInfo parseScriptHeader(const std::wstring &path,
                             const std::string &scriptUtf8);

} // namespace online
