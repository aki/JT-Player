#pragma once
// 在线更新：查 GitHub 最新 Release，与当前版本比较；有新版则下载
// JT-Player-x64.zip 到临时目录、校验（大小/CRC/含 JTPlayer.exe）
// 解压暂存，再替换程序目录文件（旧文件先改名 .old，失败回滚），
// 最后由界面层启动新 exe 并退出旧进程完成重启。
//
// 线程模型：checkAsync/downloadAndStageAsync 在内部工作线程执行，
// 回调也在该线程触发，调用方（UI）须自行切回 UI 线程。
// 版本比较/Release 解析/zip 解压为纯逻辑，可在非 Windows 平台单测；
// 网络与文件替换部分非 Windows 直接失败。
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace updater {

// 更新通道：GitHub（aki/JT-Player）/ Gitee（afo/JT-Player 镜像），
// 设置「关于」可切换，默认 GitHub。两边 Release 资产约定一致。
enum class Channel { GitHub, Gitee };
inline const wchar_t *channelName(Channel c)
{
    return c == Channel::Gitee ? L"Gitee" : L"GitHub";
}
inline const wchar_t *repoUrl(Channel c = Channel::GitHub)
{
    return c == Channel::Gitee ? L"https://gitee.com/afo/JT-Player"
                               : L"https://github.com/aki/JT-Player";
}
inline const wchar_t *latestReleaseApiUrl(Channel c = Channel::GitHub)
{
    return c == Channel::Gitee
               ? L"https://gitee.com/api/v5/repos/afo/JT-Player/releases/latest"
               : L"https://api.github.com/repos/aki/JT-Player/releases/latest";
}
inline const wchar_t *assetName() { return L"JT-Player-x64.zip"; }
// 旧版资产名（内容同为 x64），新 Release 仍附带以兼容旧版更新器。
inline const wchar_t *legacyAssetName() { return L"JT-Player-Win32.zip"; }

struct ReleaseInfo {
    bool ok = false;        // 检查本身成功（拿到并解析了 Release）
    bool hasUpdate = false; // 最新版高于当前版且有更新包
    std::wstring version;   // 最新版本号（去 v 前缀，如 1.1.0）
    std::wstring tag;       // Release tag 原样（如 v1.1.0）
    std::wstring assetUrl;  // 更新包下载直链（browser_download_url）
    std::int64_t assetSize = 0;
    std::wstring message;   // 可直接展示的状态/错误文本
};

// 版本比较：容忍 v 前缀与 -后缀，按点分数字段逐段比（缺段按 0）。
// 返回 -1（a<b）/ 0（相等）/ 1（a>b）。
int compareVersions(const std::wstring &a, const std::wstring &b);

// 解析 releases/latest 响应（UTF-8 JSON），与 currentVersion 比较。
// 只认 JT-Player-x64.zip 与旧名 JT-Player-Win32.zip，
// 不退到任意 .zip（Gitee 源码包不能当更新包）。
ReleaseInfo parseLatestRelease(const std::string &bodyUtf8,
                               const std::wstring &currentVersion);

// 查最新 Release（404 = 尚无正式 Release，message 说明）。回调在工作线程。
void checkAsync(const std::wstring &currentVersion, Channel channel,
                std::function<void(ReleaseInfo)> callback);

struct StageResult {
    bool ok = false;
    std::wstring stagedDir; // 解压暂存目录（成功时）
    std::wstring message;
};

// 下载更新包到临时目录并解压暂存、校验完整性；不触碰程序目录。
// progress(bytesDone, bytesTotal) 在工作线程触发，total 未知为 0。
void downloadAndStageAsync(
    const ReleaseInfo &release,
    std::function<void(std::int64_t, std::int64_t)> progress,
    std::function<void(StageResult)> callback);

// 把暂存文件替换进程序目录：旧文件先改名加 .old 后缀再拷入新文件，
// 任一步失败回滚已替换文件，现有安装保持可用。成功后尽力删 .old
//（运行中 exe/已加载 DLL 的 .old 删不掉，留待新版启动时清理）。
bool applyStagedUpdate(const std::wstring &stagedDir,
                       const std::wstring &exeDir, std::wstring &error);

// 启动时清理上次更新遗留的 *.old（程序目录与 skins 子目录）。
void cleanupOldFiles(const std::wstring &exeDir);

// ---- 纯逻辑小工具（供测试） ----
// zip 解压（store/deflate，逐文件校验 CRC 与大小，拒绝路径穿越与 zip64）。
bool extractZip(const std::vector<std::uint8_t> &zip,
                const std::wstring &destDir, std::wstring &error);
std::uint32_t crc32(const std::uint8_t *data, std::size_t len);
// PE 完整性：MZ/PE 签名、AMD64 machine、PE32+，且节表与各节原始数据
// 都不越过文件尾（截断的 DLL 在 LoadLibrary 前就能拦下）。
bool isX64PeImage(const std::uint8_t *data, std::size_t len);
// 只读文件头校验上项，不把 93MB 的 avcodec 整份读进内存。非 Windows 返回 false。
bool isX64PeFile(const std::wstring &path);

} // namespace updater
