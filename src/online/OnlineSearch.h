#pragma once
// 在线搜索与下载（S1/S3）：酷我(kw)/网易云(wy)/QQ(tx) 三平台搜索、
// 直链下载、下载文件写标签。搜索只拿歌曲元信息，播放/下载直链由
// SourceEngine 的第三方音源脚本取链（软件不内置音源）。
//
// 线程模型：searchAsync/downloadAsync/fetchBytesAsync 都在内部工作线程
// 执行，回调也在该线程触发，调用方（UI）须自行切回 UI 线程。
// 解析函数为纯逻辑，可在非 Windows 平台单测；网络部分非 Windows 直接失败。
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace online {

struct OnlineTrack {
    std::string platform;     // kw / wy / tx
    std::wstring name;
    std::wstring singer;
    std::wstring albumName;
    std::wstring albumId;     // kw/wy 数字 id，tx 为 albumMid
    std::wstring songmid;     // kw/wy 数字 id，tx 为 mid
    std::wstring strMediaMid; // 仅 tx
    int intervalSec = 0;
    std::wstring imgUrl;      // 专辑封面
    // 可用音质（高到低）：type 为 128k/320k/flac/flac24bit，size 为展示文本
    std::vector<std::pair<std::string, std::wstring>> qualities;
    std::string musicInfoJson; // 洛雪 musicInfo（UTF-8），取链时原样传给音源
};

struct SearchResult {
    bool ok = false;
    std::vector<OnlineTrack> tracks;
    int total = 0;
    int page = 1;
    std::wstring error;
    std::wstring title; // 歌单名（歌单模式），搜索/Top50 为空
};

// 平台展示名：kw 酷我 / wy 网易云 / tx QQ音乐
std::wstring platformLabel(const std::string &platform);

// 纯解析（供测试）：输入接口原始响应 UTF-8，失败返回 ok=false。
SearchResult parseKuwoSearch(const std::string &body, int page);
SearchResult parseNeteaseSearch(const std::string &body, int page);
SearchResult parseQqSearch(const std::string &body, int page);
// QQ smartbox 联想接口解析（签名搜索无结果时的兜底，只有歌名/歌手/mid）
SearchResult parseQqSmartbox(const std::string &body, int page);
// QQ 签名搜索请求体（musics.fcg，DoSearchForQQMusicDesktop）与 zzc 签名：
// 旧 client_search_cp 接口已返回 500，无签名 musicu 搜索返回空列表，
// 必须带 sign 才能拿到结果。纯逻辑，供测试与歌词搜索共用。
std::string qqSearchPayload(const std::wstring &keyword, int page,
                            int perPage);
std::string qqZzcSign(const std::string &payload);
// 按平台分发解析
SearchResult parseSearch(const std::string &platform, const std::string &body,
                         int page);

// 音质降级顺序：从 requested 起向下，过滤曲目实际可用音质；
// 曲目音质未知（qualities 空）时返回 requested 起的全部降级链。
std::vector<std::string> qualityFallbackChain(const OnlineTrack &track,
                                              const std::string &requested);

// 歌单导入（QQ音乐/网易云/酷我）：链接 -> 歌单名 + 曲目
// （在线搜索框粘贴链接时显示歌单歌曲）。按链接域名识别平台。
struct PlaylistResult {
    bool ok = false;
    std::wstring name;
    std::vector<OnlineTrack> tracks;
    std::wstring error;
    int total = 0; // 歌单总首数（接口给出时，分页/补全用）
    // 网易云 trackIds 全量（tracks 可能被接口截断，拉取时按此补全）
    std::vector<std::wstring> allTrackIds;
};
struct PlaylistRef {
    std::string platform; // tx / wy / kw，空 = 没认出
    std::wstring id;      // 歌单 ID，短链可能为空（拉取时抓页面兜底）
};
// 识别歌单链接（纯逻辑）：qq.com -> tx、163.com -> wy、kuwo.cn -> kw；
// 纯数字 ID 按 QQ（旧行为）。没认出 platform 为空。
PlaylistRef parsePlaylistLink(const std::wstring &link);
// 从 QQ 歌单链接提取 disstid（纯逻辑）：支持 y.qq.com/.../playlist/<id>、
// disstid=<id>、id=<id>、纯数字 ID；提取不到返回空（短链走页面兜底）。
std::wstring extractQqPlaylistId(const std::wstring &link);
PlaylistResult parseQqPlaylist(const std::string &body);
PlaylistResult parseNeteasePlaylist(const std::string &body);
std::vector<OnlineTrack> parseNeteaseSongDetail(const std::string &body);
PlaylistResult parseKuwoPlaylist(const std::string &body);
// 按链接平台分发拉取（QQ/网易云/酷我），回调在工作线程触发。
void fetchPlaylistAsync(const std::wstring &link,
                        std::function<void(PlaylistResult)> callback);
void fetchQqPlaylistAsync(const std::wstring &link,
                          std::function<void(PlaylistResult)> callback);

// 平台热歌 Top50（在线搜索框为空时显示）：酷我热歌榜/网易云热歌榜/
// QQ巅峰榜·热歌。回调在工作线程触发，结果同 SearchResult。
void fetchTop50Async(const std::string &platform,
                     std::function<void(SearchResult)> callback);
// QQ 巅峰榜解析（纯逻辑，供测试）：songlist[].data 形状
SearchResult parseQqTopList(const std::string &body);

// 搜索（每页 30 条，page 从 1 起）。回调在工作线程触发。
void searchAsync(const std::string &platform, const std::wstring &keyword,
                 int page, std::function<void(SearchResult)> callback);

struct DownloadResult {
    bool ok = false;
    std::wstring path;  // 最终文件路径（成功时）
    std::wstring error;
    int bitDepth = 0; // FLAC 实际位深（STREAMINFO），非 FLAC/未知为 0
};

// FLAC 头部字节解析位深（纯逻辑，供测试）：非 FLAC/截断返回 0。
int flacBitDepthFromBytes(const std::uint8_t *data, std::size_t size);

// 下载直链到 destDir：文件名「歌手 - 歌名.扩展名」，同名自动加 (1)(2)；
// 先写 .part 临时文件，成功后改名；完成后写标签（mp3/flac，含封面）。
// progress(bytesDone, bytesTotal) 在工作线程触发，total 未知为 0。
void downloadAsync(const OnlineTrack &track, const std::wstring &url,
                   const std::wstring &destDir,
                   std::function<void(std::int64_t, std::int64_t)> progress,
                   std::function<void(DownloadResult)> callback);
// 同步版（下载 worker 线程用，4 worker 并行下文件）：阻塞到完成。
DownloadResult downloadSync(
    const OnlineTrack &track, const std::wstring &url,
    const std::wstring &destDir,
    const std::function<void(std::int64_t, std::int64_t)> &progress);
// 目标目录已有同名音频文件（歌手 - 歌名.*）返回其路径，否则空。
// 含目录扫描，只能在 worker 线程调用。
std::wstring findDownloadedFile(const OnlineTrack &track,
                                const std::wstring &destDir);

// 通用抓取（封面、音源脚本导入）：限制最大字节数，回调在工作线程。
void fetchBytesAsync(const std::wstring &url, std::size_t maxBytes,
                     std::function<void(bool, std::vector<std::uint8_t>,
                                        std::wstring)> callback);

// ---- 纯逻辑小工具（供测试） ----
// 文件名清洗：非法字符换 _，去首尾空格/点，空回退「未知歌曲」
std::wstring sanitizeFileName(const std::wstring &name);
// 由直链/响应类型推断扩展名（小写无点），推不出返回空
std::wstring guessExtension(const std::wstring &url,
                            const std::wstring &contentType);
// 给已下载文件写标签：mp3 写 ID3v2.3，flac 写 Vorbis Comment + 封面；
// 其他格式返回 false（不改文件）。cover 可空。
bool writeTags(const std::wstring &path, const std::wstring &title,
               const std::wstring &artist, const std::wstring &album,
               const std::vector<std::uint8_t> &cover);

} // namespace online
