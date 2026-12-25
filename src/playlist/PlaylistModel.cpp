#include "playlist/PlaylistModel.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <set>
#include <system_error>

#include "audio/FfmpegDecoder.h"
#include "audio/FormatRoute.h"
#include "platform/Json.h"
#include "platform/Text.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

PlaylistModel::PlaylistModel()
    : m_storagePath(text::appDataDir() + L"/playlist.json")
{
    rebuildVisible(); // 无根行：空播放列表就是空
}

PlaylistModel::~PlaylistModel()
{
    m_tagStop.store(true);
    ++m_tagGeneration;
    if (m_tagThread.joinable())
        m_tagThread.join();
}

// 后台逐首读 FFmpeg 标签（不取封面省内存），结果入待处理队列，
// 由 UI 线程 processPendingTagUpdates() 回填（对应 Qt 版 QueuedConnection）。
// 串行单线程：加一整个文件夹也不抢 CPU；新一批扫描会取代旧批次。
// 调用前查 ffmpeg::available() 防 delay-load 崩溃（同 Qt 版）。
void PlaylistModel::queueTagScan(const std::vector<std::wstring> &paths)
{
    if (paths.empty() || !ffmpeg::available())
        return;
    const unsigned gen = ++m_tagGeneration;
    if (m_tagThread.joinable())
        m_tagThread.join(); // 上一批靠 generation 检查快速退出
    m_tagThread = std::thread([this, paths, gen] {
        // 批次结束（正常/被新批次取代/停止）后卸载 FFmpeg 还工作集；
        // 新批次若已在读标签，active>0 时 releaseIfIdle 自动跳过。
        struct ReleaseOnExit {
            ~ReleaseOnExit() { ffmpeg::releaseIfIdle(); }
        } releaseOnExit;
        for (const std::wstring &path : paths) {
            if (m_tagStop.load() || gen != m_tagGeneration.load())
                return;
            TrackTags tags;
            if (!ffmpeg::readTags(path, tags, false))
                continue;
            if (tags.title.empty() && tags.artist.empty()
                && tags.album.empty() && tags.duration <= 0)
                continue;
            std::function<void()> notify;
            {
                std::lock_guard<std::mutex> lock(m_pendingMutex);
                m_pending.push_back(PendingTags{path, tags.title, tags.artist,
                                                tags.album, tags.duration});
                notify = m_events.onTagUpdatesPending;
            }
            if (notify)
                notify(); // 扫描线程回调：只能投递到 UI 线程
        }
    });
}

void PlaylistModel::processPendingTagUpdates()
{
    std::vector<PendingTags> pending;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        pending.swap(m_pending);
    }
    for (const PendingTags &p : pending)
        updateTrackTags(p.path, p.title, p.artist, p.album, p.duration);
}

void PlaylistModel::updateTrackTags(const std::wstring &path,
                                    const std::wstring &title,
                                    const std::wstring &artist,
                                    const std::wstring &album,
                                    double duration)
{
    const std::wstring pathLower = text::toLower(path);
    for (Track &t : m_tracks) {
        if (text::toLower(t.path) != pathLower)
            continue;
        bool changed = false;
        if (!title.empty() && t.title != title) { t.title = title; changed = true; }
        if (!artist.empty() && t.artist != artist) { t.artist = artist; changed = true; }
        if (!album.empty() && t.album != album) { t.album = album; changed = true; }
        if (duration > 0 && std::fabs(t.duration - duration) > 0.5) {
            t.duration = duration;
            changed = true;
        }
        if (!changed)
            return;
        // 与 Qt 版一致：不重建可见表（过滤命中变化等下次 setFilter 生效），
        // 只通知曲目内容变化（UI 重绘 + 防抖落盘）
        fireTracks();
        return;
    }
}

int PlaylistModel::currentRow() const
{
    for (int i = 0; i < int(m_rows.size()); ++i) {
        if (m_rows[size_t(i)].sourceIndex == m_current)
            return i;
    }
    return -1; // 被搜索过滤掉
}

Track PlaylistModel::trackAt(int sourceIndex) const
{
    if (sourceIndex < 0 || sourceIndex >= int(m_tracks.size()))
        return Track();
    return m_tracks[std::size_t(sourceIndex)];
}

int PlaylistModel::sourceIndexAtRow(int row) const
{
    const Row *r = rowAt(row);
    return r ? r->sourceIndex : -1;
}

void PlaylistModel::setCurrentIndex(int sourceIndex)
{
    if (sourceIndex < -1 || sourceIndex >= int(m_tracks.size()))
        sourceIndex = -1;
    if (m_current == sourceIndex)
        return;
    m_current = sourceIndex;
    fireCurrent();
}

void PlaylistModel::setFilter(const std::wstring &filter)
{
    if (m_filter == filter)
        return;
    m_filter = filter;
    rebuildVisible();
    fireFilter();
    fireCount();
    fireCurrent(); // currentRow 可能变化
}

bool PlaylistModel::matches(const Track &t) const
{
    if (m_filter.empty())
        return true;
    const std::wstring needle = text::toLower(m_filter);
    return text::toLower(t.title).find(needle) != std::wstring::npos
        || text::toLower(t.artist).find(needle) != std::wstring::npos
        || text::toLower(t.path).find(needle) != std::wstring::npos;
}

void PlaylistModel::rebuildVisible()
{
    m_visible.clear();
    m_rows.clear();
    for (int i = 0; i < int(m_tracks.size()); ++i) {
        if (!matches(m_tracks[size_t(i)]))
            continue;
        Row row;
        row.sourceIndex = i;
        m_rows.push_back(row);
        m_visible.push_back(i);
    }
}

Track PlaylistModel::makeTrack(const std::wstring &path)
{
    Track t;
    t.path = text::cleanPath(path);
    t.title = text::baseName(path);
    return t;
}

namespace {
// 歌单文件扩展名（导入歌单用）
bool isPlaylistFile(const std::wstring &path)
{
    const std::wstring ext = text::extensionLower(path);
    return ext == L"m3u" || ext == L"m3u8" || ext == L"pls";
}

// 解析 m3u/m3u8/pls：返回曲目路径（相对路径已按歌单目录解析）
std::vector<std::wstring> parsePlaylistFile(const std::wstring &path)
{
    std::vector<std::uint8_t> raw;
    if (!text::readFileBytes(path, raw) || raw.empty())
        return {};
    std::wstring content;
    if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        // UTF-16LE BOM（Windows 记事本另存的歌单）
        for (size_t i = 2; i + 1 < raw.size(); i += 2)
            content.push_back(wchar_t(raw[i] | (raw[i + 1] << 8)));
    } else {
        const std::string bytes(raw.begin(), raw.end());
        if (!text::tryUtf8ToWide(bytes, content))
            content = text::gbkToWide(bytes); // 老歌单 GBK 兜底
    }
    const std::wstring dir = text::dirName(text::cleanPath(path));
    std::vector<std::wstring> out;
    size_t pos = 0;
    while (pos <= content.size()) {
        const size_t nl = content.find(L'\n', pos);
        std::wstring line = text::trim(content.substr(
            pos, nl == std::wstring::npos ? std::wstring::npos : nl - pos));
        pos = nl == std::wstring::npos ? content.size() + 1 : nl + 1;
        if (line.empty() || line[0] == L'#')
            continue; // 空行 / #EXTM3U / #EXTINF
        // pls 格式：File1=路径（其余 Title/Length/NumberOfEntries 跳过）
        const std::wstring lower = text::toLowerAscii(line);
        if (lower.rfind(L"file", 0) == 0) {
            const size_t eq = line.find(L'=');
            if (eq == std::wstring::npos)
                continue;
            line = text::trim(line.substr(eq + 1));
            if (line.empty())
                continue;
        } else if (lower.find(L'=') != std::wstring::npos
                   && (lower.rfind(L"title", 0) == 0
                       || lower.rfind(L"length", 0) == 0
                       || lower.rfind(L"numberofentries", 0) == 0
                       || lower.rfind(L"version", 0) == 0
                       || lower == L"[playlist]")) {
            continue;
        }
        if (line.find(L"://") != std::wstring::npos)
            continue; // 网络地址不入播放列表
        const bool absolute = line[0] == L'/' || line[0] == L'\\'
            || (line.size() > 2 && line[1] == L':'
                && (line[2] == L'/' || line[2] == L'\\'));
        out.push_back(absolute ? line : text::joinPath(dir, line));
    }
    return out;
}
} // namespace

int PlaylistModel::addPaths(const std::vector<std::wstring> &paths)
{
    return addPathsInternal(paths, 0);
}

int PlaylistModel::addPathsInternal(const std::vector<std::wstring> &paths,
                                    int depth)
{
    int added = 0;
    std::vector<std::wstring> plain;
    for (const std::wstring &path : paths) {
        if (isPlaylistFile(path)) {
            if (depth >= 2)
                continue; // 歌单套歌单只跟两层，防循环引用
            added += addPathsInternal(parsePlaylistFile(path), depth + 1);
        } else {
            plain.push_back(path);
        }
    }
    if (!plain.empty()) {
        std::set<std::wstring> existing;
        for (const Track &t : m_tracks)
            // 规范化后再比：旧列表里可能是反斜杠路径，新加入是斜杠，
            // 不规范化同一文件会重复出现两次
            existing.insert(text::toLower(text::cleanPath(t.path)));

        std::vector<Track> fresh;
        for (const std::wstring &path : plain) {
            if (!formatroute::isSupportedFile(path))
                continue;
            Track t = makeTrack(path);
            const std::wstring key = text::toLower(t.path);
            if (existing.count(key))
                continue; // 平铺去重：已有曲目不搬动不重复
            existing.insert(key);
            fresh.push_back(std::move(t));
        }
        if (!fresh.empty()) {
            std::vector<std::wstring> freshPaths;
            for (const Track &t : fresh)
                freshPaths.push_back(t.path);
            added += int(fresh.size());
            m_tracks.insert(m_tracks.end(),
                            std::make_move_iterator(fresh.begin()),
                            std::make_move_iterator(fresh.end()));
            queueTagScan(freshPaths);
        }
    }
    if (added > 0) {
        rebuildVisible();
        fireCount();
        fireTracks();
    }
    return added;
}

namespace {
// 文件夹递归扫描支持的音频（后台线程可调，不碰模型）
std::vector<std::wstring> scanFolderPaths(const std::wstring &dirPath)
{
    std::vector<std::wstring> found;
    std::error_code ec;
    fs::recursive_directory_iterator it(
        fs::path(dirPath), fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code ec2;
        if (!it->is_regular_file(ec2) || ec2)
            continue;
#ifdef _WIN32
        const DWORD attr = GetFileAttributesW(it->path().c_str());
        if (attr != INVALID_FILE_ATTRIBUTES
            && (attr & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            continue;
#endif
        std::wstring p = it->path().wstring();
        if (formatroute::isSupportedFile(p))
            found.push_back(std::move(p));
    }
    std::sort(found.begin(), found.end(),
              [](const std::wstring &a, const std::wstring &b) {
                  return text::toLower(a) < text::toLower(b);
              });
    return found;
}
bool isDirectoryPath(const std::wstring &path)
{
    std::error_code ec;
    return fs::is_directory(fs::path(path), ec) && !ec;
}
} // namespace

std::vector<std::wstring> PlaylistModel::expandImportPaths(
    const std::vector<std::wstring> &paths)
{
    std::vector<std::wstring> out;
    std::function<void(const std::vector<std::wstring> &, int)> expand =
        [&](const std::vector<std::wstring> &items, int depth) {
            for (const std::wstring &path : items) {
                if (isDirectoryPath(path)) {
                    for (std::wstring &found : scanFolderPaths(path))
                        out.push_back(std::move(found));
                } else if (isPlaylistFile(path)) {
                    if (depth < 2)
                        expand(parsePlaylistFile(path), depth + 1);
                } else if (formatroute::isSupportedFile(path)) {
                    out.push_back(path);
                }
            }
        };
    expand(paths, 0);
    return out;
}

int PlaylistModel::addFolderPath(const std::wstring &dirPath)
{
    // 注：本函数含扫描，UI 线程应走 expandImportPaths 后台展开再 addPaths。
    return addPaths(scanFolderPaths(dirPath));
}

void PlaylistModel::removeSourceIndices(const std::vector<int> &indices)
{
    std::set<int> drop;
    for (int i : indices) {
        if (i >= 0 && i < int(m_tracks.size()))
            drop.insert(i);
    }
    if (drop.empty())
        return;

    std::vector<Track> kept;
    kept.reserve(m_tracks.size());
    int newCurrent = -1;
    for (int i = 0; i < int(m_tracks.size()); ++i) {
        if (drop.count(i))
            continue;
        if (i == m_current)
            newCurrent = int(kept.size());
        kept.push_back(m_tracks[std::size_t(i)]);
    }
    const bool currentRemoved = (m_current >= 0 && drop.count(m_current) > 0);

    m_tracks = std::move(kept);
    m_current = currentRemoved ? -1 : newCurrent;
    rebuildVisible();
    fireCount();
    fireCurrent();
    fireTracks();
}

void PlaylistModel::removeRowsAt(const std::vector<int> &rows)
{
    std::vector<int> src;
    for (int r : rows) {
        const int s = sourceIndexAtRow(r);
        if (s >= 0)
            src.push_back(s);
    }
    removeSourceIndices(src);
}

void PlaylistModel::clear()
{
    if (m_tracks.empty())
        return;
    m_tracks.clear();
    m_current = -1;
    rebuildVisible();
    fireCount();
    fireCurrent();
    fireTracks();
}

void PlaylistModel::moveRow(int fromRow, int toRow)
{
    const int srcFrom = sourceIndexAtRow(fromRow);
    const int srcTo = sourceIndexAtRow(toRow);
    if (srcFrom < 0 || srcTo < 0 || fromRow == toRow)
        return;

    // 在 source 序列里移动，保持 current 指向同一首
    Track moving = m_tracks[std::size_t(srcFrom)];
    const std::wstring currentPath =
        m_current >= 0 ? m_tracks[std::size_t(m_current)].path : std::wstring();
    m_tracks.erase(m_tracks.begin() + srcFrom);
    // 移除后目标位置即原 srcTo（srcFrom<srcTo 时元素已左移一位，插到其后）
    const int insertAt =
        std::max(0, std::min(srcTo, int(m_tracks.size())));
    m_tracks.insert(m_tracks.begin() + insertAt, std::move(moving));
    if (!currentPath.empty()) {
        m_current = -1;
        for (int i = 0; i < int(m_tracks.size()); ++i) {
            if (m_tracks[std::size_t(i)].path == currentPath) {
                m_current = i;
                break;
            }
        }
    }
    rebuildVisible();
    fireCurrent();
    fireTracks();
}

bool PlaylistModel::save() const
{
    // 字段与 Qt 版 playlist.json 完全一致；key 按字母序插入，
    // 使输出与 QJsonObject（字母序）逐字节一致，Qt 版可直接读回。
    json::Value arr = json::Value::array();
    for (const Track &t : m_tracks) {
        json::Value o = json::Value::object({
            {L"album", json::Value::string(t.album)},
            {L"artist", json::Value::string(t.artist)},
            {L"duration", json::Value::number(t.duration)},
            {L"path", json::Value::string(t.path)},
            {L"title", json::Value::string(t.title)},
        });
        if (t.isOnline()) {
            o.set(L"onlinePlatform",
                  json::Value::string(text::utf8ToWide(t.onlinePlatform)));
            o.set(L"songmid", json::Value::string(t.songmid));
            o.set(L"strMediaMid", json::Value::string(t.strMediaMid));
            o.set(L"albumId", json::Value::string(t.albumId));
            o.set(L"imgUrl", json::Value::string(t.imgUrl));
            o.set(L"musicInfoJson",
                  json::Value::string(text::utf8ToWide(t.musicInfoJson)));
        }
        arr.push(std::move(o));
    }
    json::Value root = json::Value::object({
        {L"currentIndex", json::Value::number(m_current)},
        {L"tracks", std::move(arr)},
        {L"version", json::Value::number(3)}, // v3: 纯平铺，无分类
    });

    const std::wstring dir = text::dirName(m_storagePath);
    if (!dir.empty() && !text::ensureDir(dir))
        return false;
    return text::writeFileBytes(m_storagePath, json::stringify(root));
}

bool PlaylistModel::load()
{
    std::vector<std::uint8_t> raw;
    if (!text::readFileBytes(m_storagePath, raw))
        return false;
    const std::string utf8(raw.begin(), raw.end());
    const std::optional<json::Value> doc = json::parse(utf8);
    if (!doc || !doc->isObject())
        return false;

    // 旧版拍平：lists 给出原显示顺序（本地根 -> 其子列表 -> 自建列表），
    // 曲目按所属列表在 lists 中的位置稳定排序合并；无 lists 时按
    // tracks 原顺序。本地根/在线根曲目排最前，在线曲目丢弃，
    // 同路径去重保留拍平后第一条，当前曲按原索引映射。
    std::vector<std::wstring> legacyOrder;
    if (const json::Value *arr = doc->find(L"lists")) {
        for (const json::Value &v : arr->asArray()) {
            const std::wstring name = text::trim(v.asString());
            if (!name.empty()
                && std::find(legacyOrder.begin(), legacyOrder.end(), name)
                       == legacyOrder.end())
                legacyOrder.push_back(name);
        }
    }
    auto rankOf = [&legacyOrder](const std::wstring &category) {
        if (category.empty() || category == L"本地列表"
            || category == L"在线列表")
            return 0;
        for (size_t i = 0; i < legacyOrder.size(); ++i)
            if (legacyOrder[i] == category)
                return int(i) + 1;
        return int(legacyOrder.size()) + 1; // 不在表里的旧分类排最后
    };

    struct Loaded {
        Track track;
        int rawIndex = -1;
        int rank = 0;
    };
    std::vector<Loaded> loaded;
    int loadedCurrent = -1;
    if (const json::Value *p = doc->find(L"currentIndex"))
        loadedCurrent = p->asInt(-1);
    int rawIndex = -1;
    if (const json::Value *arr = doc->find(L"tracks")) {
        for (const json::Value &v : arr->asArray()) {
            ++rawIndex;
            Track t;
            std::wstring category;
            if (const json::Value *p = v.find(L"path"))
                t.path = p->asString();
            if (t.path.empty())
                continue;
            if (const json::Value *p = v.find(L"title"))
                t.title = p->asString();
            if (t.title.empty())
                t.title = text::baseName(t.path);
            if (const json::Value *p = v.find(L"artist"))
                t.artist = p->asString();
            if (const json::Value *p = v.find(L"album"))
                t.album = p->asString();
            if (const json::Value *p = v.find(L"duration"))
                t.duration = p->asNumber();
            if (const json::Value *p = v.find(L"category"))
                category = text::trim(p->asString());
            if (const json::Value *p = v.find(L"onlinePlatform"))
                t.onlinePlatform = text::wideToUtf8(p->asString());
            if (t.isOnline())
                continue; // 在线曲目丢弃（在线搜索里试听/下载）
            loaded.push_back(Loaded{std::move(t), rawIndex,
                                    rankOf(category)});
        }
    }
    std::stable_sort(loaded.begin(), loaded.end(),
                     [](const Loaded &a, const Loaded &b) {
                         return a.rank < b.rank;
                     });
    std::vector<Track> tracks;
    std::set<std::wstring> seen;
    int newCurrent = -1;
    for (Loaded &item : loaded) {
        const std::wstring key =
            text::toLower(text::cleanPath(item.track.path));
        if (seen.count(key)) {
            if (item.rawIndex == loadedCurrent && newCurrent < 0) {
                for (int i = 0; i < int(tracks.size()); ++i) {
                    if (text::toLower(text::cleanPath(
                            tracks[size_t(i)].path)) == key) {
                        newCurrent = i;
                        break;
                    }
                }
            }
            continue;
        }
        seen.insert(key);
        if (item.rawIndex == loadedCurrent)
            newCurrent = int(tracks.size());
        tracks.push_back(std::move(item.track));
    }

    m_tracks = std::move(tracks);
    m_current = newCurrent;
    if (m_current < -1 || m_current >= int(m_tracks.size()))
        m_current = -1;
    rebuildVisible();
    fireCount();
    fireCurrent();
    fireTracks();
    std::vector<std::wstring> needTags;
    for (const Track &t : m_tracks) {
        if (t.artist.empty() && t.duration <= 0)
            needTags.push_back(t.path);
    }
    queueTagScan(needTags);
    return true;
}
