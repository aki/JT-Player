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
    : m_storagePath(text::appDataDir() + L"/playlist.json"),
      m_lists{localListName(), onlineListName()}
{
    rebuildVisible(); // 空列表也显示本地/在线两行
}

const std::wstring &PlaylistModel::localListName()
{
    static const std::wstring name = L"本地列表";
    return name;
}

const std::wstring &PlaylistModel::onlineListName()
{
    static const std::wstring name = L"在线列表";
    return name;
}

bool PlaylistModel::isDefaultList(const std::wstring &name) const
{
    return name == localListName() || name == onlineListName();
}

namespace {
// 列表路径层级：本地列表=0，本地列表/摇滚=1
int listDepth(const std::wstring &path)
{
    return int(std::count(path.begin(), path.end(), L'/'));
}
bool isUnderList(const std::wstring &path, const std::wstring &parent)
{
    return path == parent
        || (path.size() > parent.size()
            && path.compare(0, parent.size(), parent) == 0
            && path[parent.size()] == L'/');
}
std::wstring cleanListName(std::wstring name)
{
    name = text::trim(name);
    for (wchar_t &c : name)
        if (c == L'/')
            c = L'／'; // 名字里的 / 是层级分隔符，换全角防误分级
    return text::trim(name);
}
} // namespace

bool PlaylistModel::addList(const std::wstring &name)
{
    const std::wstring clean = cleanListName(name);
    if (clean.empty()
        || std::find(m_lists.begin(), m_lists.end(), clean) != m_lists.end())
        return false;
    m_lists.push_back(clean);
    rebuildVisible();
    fireCount();
    fireTracks(); // 防抖落盘
    return true;
}

bool PlaylistModel::addSubList(const std::wstring &parent,
                               const std::wstring &name)
{
    const std::wstring clean = cleanListName(name);
    if (clean.empty()
        || std::find(m_lists.begin(), m_lists.end(), parent) == m_lists.end())
        return false;
    const std::wstring path = parent + L"/" + clean;
    if (std::find(m_lists.begin(), m_lists.end(), path) != m_lists.end())
        return false;
    // 插到父列表子树末尾，保持树状顺序
    size_t pos = 0;
    while (pos < m_lists.size() && !isUnderList(m_lists[pos], parent))
        ++pos;
    while (pos < m_lists.size() && isUnderList(m_lists[pos], parent))
        ++pos;
    m_lists.insert(m_lists.begin() + int(pos), path);
    m_collapsed.erase(parent); // 加了子列表就展开父级看得见
    rebuildVisible();
    fireCount();
    fireTracks();
    return true;
}

bool PlaylistModel::removeList(const std::wstring &name)
{
    if (isDefaultList(name)
        || std::find(m_lists.begin(), m_lists.end(), name) == m_lists.end())
        return false;
    // 删列表+子列表+其中曲目（只移出列表，不动磁盘文件）
    std::vector<int> drop;
    for (int i = 0; i < int(m_tracks.size()); ++i)
        if (isUnderList(m_tracks[size_t(i)].category, name))
            drop.push_back(i);
    m_lists.erase(std::remove_if(m_lists.begin(), m_lists.end(),
                                 [&](const std::wstring &l) {
                                     return isUnderList(l, name);
                                 }),
                  m_lists.end());
    for (auto it = m_collapsed.begin(); it != m_collapsed.end();) {
        it = isUnderList(*it, name) ? m_collapsed.erase(it) : std::next(it);
    }
    if (!drop.empty()) {
        // 复用删除逻辑（会 rebuild+通知）；先摘掉再删曲目避免分类残留
        removeSourceIndices(drop);
    } else {
        rebuildVisible();
        fireCount();
        fireTracks();
    }
    return true;
}

// 归一化目标列表：空=本地列表；不存在则建（含祖先级），返回完整路径
std::wstring PlaylistModel::normalizeCategory(const std::wstring &category)
{
    std::wstring cat = text::trim(category);
    if (cat.empty())
        cat = localListName();
    // 逐级确保存在：本地列表/摇滚/经典 缺哪级补哪级
    size_t pos = 0;
    while (true) {
        const size_t slash = cat.find(L'/', pos);
        const std::wstring level =
            cat.substr(0, slash == std::wstring::npos ? cat.size() : slash);
        if (std::find(m_lists.begin(), m_lists.end(), level)
            == m_lists.end()) {
            if (slash == std::wstring::npos && pos == 0) {
                m_lists.push_back(level);
            } else {
                // 插到父级子树末尾
                const std::wstring parent =
                    level.substr(0, level.find_last_of(L'/'));
                size_t at = 0;
                while (at < m_lists.size() && !isUnderList(m_lists[at], parent))
                    ++at;
                while (at < m_lists.size() && isUnderList(m_lists[at], parent))
                    ++at;
                m_lists.insert(m_lists.begin() + int(at), level);
            }
        }
        if (slash == std::wstring::npos)
            break;
        pos = slash + 1;
    }
    return cat;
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
        if (!m_rows[size_t(i)].isCategory
            && m_rows[size_t(i)].sourceIndex == m_current)
            return i;
    }
    // 当前曲所在分类收起时定位到分类行（展开后即见当前曲）
    if (m_current >= 0 && m_current < int(m_tracks.size())
        && m_filter.empty()) {
        const std::wstring cat = m_tracks[size_t(m_current)].category;
        int best = -1; // 最深的可见祖先列表行
        for (int i = 0; i < int(m_rows.size()); ++i) {
            if (m_rows[size_t(i)].isCategory
                && isUnderList(cat, m_rows[size_t(i)].category))
                best = i;
        }
        if (best >= 0)
            return best;
    }
    return -1;
}

int PlaylistModel::firstTrackRow() const
{
    for (int i = 0; i < int(m_rows.size()); ++i) {
        if (!m_rows[size_t(i)].isCategory)
            return i;
    }
    return -1;
}

bool PlaylistModel::toggleCategoryAtRow(int row)
{
    const Row *r = rowAt(row);
    if (!r || !r->isCategory || !m_filter.empty())
        return false; // 搜索时强制展开，+/- 不切换
    const std::wstring cat = r->category;
    if (m_collapsed.count(cat))
        m_collapsed.erase(cat);
    else
        m_collapsed.insert(cat);
    rebuildVisible();
    fireCount();
    fireCurrent(); // currentRow 可能随展开/收起变化
    fireTracks();  // 借此防抖落盘收起状态
    return true;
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
    return r && !r->isCategory ? r->sourceIndex : -1;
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
        || text::toLower(t.category).find(needle) != std::wstring::npos
        || text::toLower(t.path).find(needle) != std::wstring::npos;
}

void PlaylistModel::rebuildVisible()
{
    m_visible.clear();
    m_rows.clear();
    const std::wstring needle = text::toLower(m_filter);
    // 每列表（过滤后）曲目；搜索命中列表名时整表显示
    std::vector<std::vector<int>> groups(m_lists.size());
    for (int i = 0; i < int(m_tracks.size()); ++i) {
        const Track &t = m_tracks[size_t(i)];
        const bool catHit = !needle.empty()
            && text::toLower(t.category).find(needle) != std::wstring::npos;
        if (!catHit && !matches(t))
            continue;
        size_t g = 0;
        while (g < m_lists.size() && m_lists[g] != t.category)
            ++g;
        if (g == m_lists.size())
            continue; // 分类已被删的残留曲目不显示（removeList 已连带删）
        groups[g].push_back(i);
    }
    // 子列表曲目数计入祖先（收起父级时看得到总数）；搜索时祖先行保留
    std::vector<int> totals(m_lists.size(), 0);
    for (size_t g = 0; g < m_lists.size(); ++g) {
        for (size_t a = 0; a < m_lists.size(); ++a)
            if (isUnderList(m_lists[g], m_lists[a]))
                totals[a] += int(groups[g].size());
    }
    for (size_t g = 0; g < m_lists.size(); ++g) {
        // 双根常显：本地/在线根列表搜索时也保留行（吸顶显示用）
        const bool pinnedRoot = m_lists[g] == localListName()
                                || m_lists[g] == onlineListName();
        if (!needle.empty() && totals[g] == 0 && !pinnedRoot)
            continue; // 搜索时空列表不占行（双根除外）
        // 祖先收起则本级整棵隐藏
        bool hidden = false;
        if (needle.empty()) {
            for (const std::wstring &c : m_collapsed) {
                if (c != m_lists[g] && isUnderList(m_lists[g], c)) {
                    hidden = true;
                    break;
                }
            }
        }
        if (hidden)
            continue;
        Row header;
        header.isCategory = true;
        header.category = m_lists[g];
        header.depth = listDepth(m_lists[g]);
        header.trackCount = totals[g];
        header.expanded = !needle.empty() || !m_collapsed.count(m_lists[g]);
        m_rows.push_back(header);
        if (!header.expanded)
            continue;
        for (int src : groups[g]) {
            Row row;
            row.sourceIndex = src;
            row.category = m_lists[g];
            row.depth = header.depth + 1;
            m_rows.push_back(row);
            m_visible.push_back(src);
        }
    }
}

Track PlaylistModel::makeTrack(const std::wstring &path,
                               const std::wstring &category)
{
    Track t;
    t.path = text::cleanPath(path);
    t.title = text::baseName(path);
    t.category = category.empty() ? localListName() : category;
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
            continue; // 网络地址不入本地列表
        const bool absolute = line[0] == L'/' || line[0] == L'\\'
            || (line.size() > 2 && line[1] == L':'
                && (line[2] == L'/' || line[2] == L'\\'));
        out.push_back(absolute ? line : text::joinPath(dir, line));
    }
    return out;
}
} // namespace

int PlaylistModel::addPaths(const std::vector<std::wstring> &paths,
                            const std::wstring &category)
{
    // 空=本地列表且不搬动已有曲目；非空=归入该列表（不存在则建）
    return addPathsInternal(
        paths, category.empty() ? category : normalizeCategory(category), 0);
}

int PlaylistModel::addOnlineTracks(const std::vector<Track> &tracks,
                                   const std::wstring &category)
{
    const std::wstring cat = normalizeCategory(
        category.empty() ? onlineListName() : category);
    int added = 0;
    bool changed = false;
    for (Track t : tracks) {
        if (t.path.empty())
            continue;
        t.category = cat;
        bool exists = false;
        for (Track &old : m_tracks) {
            if (text::toLower(old.path) == text::toLower(t.path)) {
                exists = true;
                if (old.category != cat) {
                    old.category = cat;
                    changed = true;
                }
                // 刷新在线信息（歌单重新导入时补全 musicInfo）
                old.title = t.title;
                old.artist = t.artist;
                old.album = t.album;
                old.duration = t.duration;
                old.onlinePlatform = t.onlinePlatform;
                old.songmid = t.songmid;
                old.strMediaMid = t.strMediaMid;
                old.albumId = t.albumId;
                old.imgUrl = t.imgUrl;
                old.musicInfoJson = t.musicInfoJson;
                changed = true;
                break;
            }
        }
        if (!exists) {
            m_tracks.push_back(std::move(t));
            ++added;
            changed = true;
        }
    }
    if (changed) {
        rebuildVisible();
        fireCount();
        fireTracks();
    }
    return added;
}

int PlaylistModel::addPathsInternal(const std::vector<std::wstring> &paths,
                                    const std::wstring &category, int depth)
{
    int added = 0;
    bool recategorized = false;
    std::vector<std::wstring> plain;
    for (const std::wstring &path : paths) {
        if (isPlaylistFile(path)) {
            if (depth >= 2)
                continue; // 歌单套歌单只跟两层，防循环引用
            // 导入歌单文件：进目标列表（默认本地列表），不再按歌单名细分
            added += addPathsInternal(parsePlaylistFile(path), category,
                                      depth + 1);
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
            Track t = makeTrack(path, category);
            const std::wstring key = text::toLower(t.path);
            if (existing.count(key)) {
                // 导入歌单/文件夹时已有曲目改归该分类（同一文件仍只一条）
                if (!category.empty()) {
                    for (Track &old : m_tracks) {
                        if (text::toLower(text::cleanPath(old.path)) == key
                            && old.category != category) {
                            old.category = category;
                            recategorized = true;
                        }
                    }
                }
                continue;
            }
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
    if (added > 0 || recategorized) {
        rebuildVisible();
        fireCount();
        fireTracks();
    }
    return added;
}

int PlaylistModel::addFolderPath(const std::wstring &dirPath,
                                 const std::wstring &category)
{
    std::vector<std::wstring> found;
    std::error_code ec;
    // 不跟随目录符号链接（对齐 QDirIterator 默认）；无权限目录跳过
    fs::recursive_directory_iterator it(
        fs::path(dirPath), fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code ec2;
        if (!it->is_regular_file(ec2) || ec2)
            continue;
#ifdef _WIN32
        // 对齐 QDir::Files（未设 Hidden/System 时隐藏/系统文件不列出）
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
    // 导入文件夹进目标列表（默认本地列表），不再按文件夹名细分
    return addPaths(found, category);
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
    // 清掉已不存在列表的收起记录（空列表保留，收起状态也保留）
    for (auto it = m_collapsed.begin(); it != m_collapsed.end();) {
        const bool alive = std::find(m_lists.begin(), m_lists.end(), *it)
                           != m_lists.end();
        it = alive ? std::next(it) : m_collapsed.erase(it);
    }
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
    m_collapsed.clear(); // 列表本身保留，只清曲目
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
        return; // 分类行不可拖动排序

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
            {L"category", json::Value::string(t.category)},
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
    json::Value collapsed = json::Value::array();
    for (const std::wstring &cat : m_collapsed)
        collapsed.push(json::Value::string(cat));
    json::Value lists = json::Value::array();
    for (const std::wstring &l : m_lists)
        lists.push(json::Value::string(l));
    json::Value root = json::Value::object({
        {L"collapsedCategories", std::move(collapsed)},
        {L"currentIndex", json::Value::number(m_current)},
        {L"lists", std::move(lists)},
        {L"tracks", std::move(arr)},
        {L"version", json::Value::number(1)},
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

    // 列表：默认本地+在线在前，自建/子列表按存盘顺序跟后
    m_lists = {localListName(), onlineListName()};
    if (const json::Value *arr = doc->find(L"lists")) {
        for (const json::Value &v : arr->asArray()) {
            const std::wstring name = text::trim(v.asString());
            if (!name.empty()
                && std::find(m_lists.begin(), m_lists.end(), name)
                       == m_lists.end())
                m_lists.push_back(name);
        }
    }
    std::vector<Track> tracks;
    std::set<std::wstring> seen;
    int loadedCurrent = -1;
    if (const json::Value *p = doc->find(L"currentIndex"))
        loadedCurrent = p->asInt(-1);
    int newCurrent = -1;
    int rawIndex = -1;
    if (const json::Value *arr = doc->find(L"tracks")) {
        for (const json::Value &v : arr->asArray()) {
            ++rawIndex;
            Track t;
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
                t.category = p->asString();
            if (const json::Value *p = v.find(L"onlinePlatform"))
                t.onlinePlatform = text::wideToUtf8(p->asString());
            if (const json::Value *p = v.find(L"songmid"))
                t.songmid = p->asString();
            if (const json::Value *p = v.find(L"strMediaMid"))
                t.strMediaMid = p->asString();
            if (const json::Value *p = v.find(L"albumId"))
                t.albumId = p->asString();
            if (const json::Value *p = v.find(L"imgUrl"))
                t.imgUrl = p->asString();
            if (const json::Value *p = v.find(L"musicInfoJson"))
                t.musicInfoJson = text::wideToUtf8(p->asString());
            // 旧版按文件夹分的分类迁移：不在列表表里的归本地（在线曲目归在线）
            if (std::find(m_lists.begin(), m_lists.end(), t.category)
                == m_lists.end())
                t.category = t.isOnline() ? onlineListName() : localListName();
            // 加载即去重：同一文件只保留第一条（旧 playlist.json
            // 里已有的重复项重启后自动消失），current 跟随映射
            const std::wstring key =
                text::toLower(text::cleanPath(t.path));
            if (seen.count(key)) {
                if (rawIndex == loadedCurrent && newCurrent < 0) {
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
            if (rawIndex == loadedCurrent)
                newCurrent = int(tracks.size());
            tracks.push_back(std::move(t));
        }
    }

    m_tracks = std::move(tracks);
    m_collapsed.clear();
    if (const json::Value *arr = doc->find(L"collapsedCategories")) {
        for (const json::Value &v : arr->asArray()) {
            if (!v.asString().empty())
                m_collapsed.insert(v.asString());
        }
    }
    m_current = newCurrent;
    if (m_current < -1 || m_current >= int(m_tracks.size()))
        m_current = -1;
    rebuildVisible();
    fireCount();
    fireCurrent();
    fireTracks();
    std::vector<std::wstring> needTags;
    for (const Track &t : m_tracks) {
        if (!t.isOnline() && t.artist.empty() && t.duration <= 0)
            needTags.push_back(t.path);
    }
    queueTagScan(needTags);
    return true;
}
