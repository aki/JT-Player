#include "lyrics/OnlineLyrics.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

#include "online/OnlineSearch.h"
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
#include <winhttp.h>
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif
#endif

namespace {

bool containsWide(const std::wstring &haystack, const std::wstring &needle)
{
    return haystack.find(needle) != std::wstring::npos;
}

// URL query 值编码：UTF-8 字节 percent-encode，unreserved 字符直通，空格 %20
std::wstring urlEncode(const std::wstring &value)
{
    static const char kHex[] = "0123456789ABCDEF";
    const std::string utf8 = text::wideToUtf8(value);
    std::wstring out;
    out.reserve(utf8.size());
    for (unsigned char b : utf8) {
        const bool unreserved = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')
            || (b >= '0' && b <= '9') || b == '-' || b == '_' || b == '.'
            || b == '~';
        if (unreserved) {
            out.push_back(wchar_t(b));
        } else {
            out.push_back(L'%');
            out.push_back(wchar_t(kHex[b >> 4]));
            out.push_back(wchar_t(kHex[b & 0xF]));
        }
    }
    return out;
}

// ---- JSON 取值小助手（platform/Json.h 约定：find 返回指针，缺失为 nullptr） ----

const json::Value *child(const json::Value *v, const wchar_t *key)
{
    return v ? v->find(key) : nullptr;
}

std::wstring stringField(const json::Value &v, const wchar_t *key)
{
    const json::Value *p = v.find(key);
    return p ? p->asString() : std::wstring();
}

// 歌手名空格拼接（同 QStringList::join）；hasAny 表示数组非空（哪怕名字为空）
std::wstring joinArtistNames(const json::Value *artists, bool *hasAny = nullptr)
{
    std::wstring joined;
    bool first = true;
    if (hasAny)
        *hasAny = false;
    if (!artists)
        return joined;
    for (const json::Value &v : artists->asArray()) {
        if (hasAny)
            *hasAny = true;
        if (!first)
            joined.push_back(L' ');
        first = false;
        joined += stringField(v, L"name");
    }
    return joined;
}

// 旧版匹配打分：名次越靠前越高，歌名/歌手包含再加分
int matchScore(int rank, const std::wstring &songName,
               const std::wstring &songArtist, const std::wstring &title,
               const std::wstring &artist)
{
    const std::wstring t = text::toLower(title);
    const std::wstring a = text::toLower(artist);
    const std::wstring st = text::toLower(songName);
    const std::wstring sa = text::toLower(songArtist);
    int score = 10 - rank;
    if (!t.empty() && containsWide(st, t))
        score += 20;
    if (!a.empty() && !sa.empty() && containsWide(sa, a))
        score += 15;
    if (!t.empty() && !st.empty() && containsWide(t, st))
        score += 8;
    return score;
}

// QQ 接口可能返回 callback({...}); 包裹，去掉再解析
std::string stripCallback(std::string body)
{
    const std::size_t begin = body.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return std::string();
    const std::size_t end = body.find_last_not_of(" \t\r\n");
    body = body.substr(begin, end - begin + 1);
    if (body.rfind("callback(", 0) == 0) {
        body.erase(0, 9);
        if (!body.empty() && body.back() == ';')
            body.pop_back();
        if (!body.empty() && body.back() == ')')
            body.pop_back();
    }
    return body;
}

// 连续 3 个以上换行压成 2 个，再去首尾空白（同 Qt 版 cleanLrc）
std::wstring cleanLrc(const std::wstring &lrc)
{
    std::wstring out;
    out.reserve(lrc.size());
    int newlineRun = 0;
    for (wchar_t c : lrc) {
        if (c == L'\n') {
            if (++newlineRun > 2)
                continue;
        } else {
            newlineRun = 0;
        }
        out.push_back(c);
    }
    return text::trim(out);
}

std::wstring lyricOrEmpty(const std::wstring &lrc)
{
    return text::trim(lrc).size() < 8 ? std::wstring() : cleanLrc(lrc);
}

// ---- HTTPS GET（WinHTTP 同步版，只在后台线程调用；失败返回空串） ----

#ifdef _WIN32
struct WinHttpHandle {
    HINTERNET h = nullptr;
    ~WinHttpHandle()
    {
        if (h)
            WinHttpCloseHandle(h);
    }
    WinHttpHandle() = default;
    WinHttpHandle(const WinHttpHandle &) = delete;
    WinHttpHandle &operator=(const WinHttpHandle &) = delete;
    explicit operator bool() const { return h != nullptr; }
};
#endif

std::string httpRequest(const std::wstring &host,
                        const std::wstring &pathAndQuery,
                        const std::wstring &referer,
                        const std::wstring &method = L"GET",
                        const std::string &postBody = std::string())
{
#ifdef _WIN32
    WinHttpHandle session;
    session.h = WinHttpOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        L"(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        return std::string();

    WinHttpHandle connect;
    connect.h = WinHttpConnect(session.h, host.c_str(),
                               INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!connect)
        return std::string();

    WinHttpHandle request;
    request.h = WinHttpOpenRequest(connect.h, method.c_str(),
                                   pathAndQuery.c_str(), nullptr,
                                   WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   WINHTTP_FLAG_SECURE);
    if (!request)
        return std::string();

    // 解析/连接 5 秒，发送/接收 12 秒（对应 Qt 版 12 秒传输超时）
    WinHttpSetTimeouts(request.h, 5000, 5000, 12000, 12000);

    std::wstring headers = L"Referer: " + referer
        + L"\r\nAccept: application/json,text/plain,*/*\r\n";
    if (method == L"POST")
        headers += L"Content-Type: application/json;charset=utf-8\r\n";
    const void *bodyPtr = postBody.empty() ? WINHTTP_NO_REQUEST_DATA
                                           : postBody.data();
    if (!WinHttpSendRequest(request.h, headers.c_str(),
                            DWORD(headers.size()),
                            const_cast<void *>(bodyPtr),
                            DWORD(postBody.size()), DWORD(postBody.size()), 0)
        || !WinHttpReceiveResponse(request.h, nullptr))
        return std::string();

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.h,
                             WINHTTP_QUERY_STATUS_CODE
                                 | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status,
                             &statusSize, WINHTTP_NO_HEADER_INDEX)
        || status != 200)
        return std::string();

    std::string body;
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available))
            return std::string();
        if (available == 0)
            break;
        const std::size_t offset = body.size();
        body.resize(offset + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, &body[offset], available, &read))
            return std::string();
        body.resize(offset + read);
        if (body.size() > 4 * 1024 * 1024) // 歌词响应远小于此，防异常大响应
            return std::string();
    }
    return body;
#else
    (void)host;
    (void)pathAndQuery;
    (void)referer;
    (void)method;
    (void)postBody;
    return std::string(); // 非 Windows 无 WinHTTP：按网络失败处理
#endif
}

std::string httpGet(const std::wstring &host,
                    const std::wstring &pathAndQuery,
                    const std::wstring &referer)
{
    return httpRequest(host, pathAndQuery, referer);
}

// ---- 缓存文件（格式同 Qt 版：首行 [by:jt-online:来源]，UTF-8 落盘） ----

std::wstring cacheFilePath(const std::wstring &dir,
                           const std::wstring &artist,
                           const std::wstring &title)
{
    return dir + L"/" + onlinelyrics::cacheKey(artist, title) + L".lrc";
}

bool readCache(const std::wstring &dir, const std::wstring &artist,
               const std::wstring &title, std::wstring &lrc,
               std::wstring &label)
{
    std::vector<std::uint8_t> bytes;
    if (!text::readFileBytes(cacheFilePath(dir, artist, title), bytes))
        return false;
    std::wstring text = text::utf8ToWide(
        std::string(bytes.begin(), bytes.end()));
    std::wstring source = L"netease";
    static const std::wstring kHeaderPrefix = L"[by:jt-online:";
    if (text.rfind(kHeaderPrefix, 0) == 0) {
        const std::size_t close = text.find(L']', kHeaderPrefix.size());
        if (close != std::wstring::npos) {
            const std::wstring word = text.substr(
                kHeaderPrefix.size(), close - kHeaderPrefix.size());
            const bool wordChars = !word.empty()
                && std::all_of(word.begin(), word.end(), [](wchar_t c) {
                       return (c >= L'a' && c <= L'z')
                           || (c >= L'A' && c <= L'Z')
                           || (c >= L'0' && c <= L'9') || c == L'_';
                   });
            if (wordChars) {
                source = word;
                std::size_t rest = close + 1;
                if (rest < text.size() && text[rest] == L'\r')
                    ++rest;
                if (rest < text.size() && text[rest] == L'\n')
                    ++rest;
                text.erase(0, rest);
            }
        }
    }
    if (text::trim(text).size() < 8)
        return false;
    lrc = text;
    label = onlinelyrics::sourceLabel(source, true);
    return true;
}

void writeCache(const std::wstring &dir, const std::wstring &artist,
                const std::wstring &title, const std::wstring &lrc,
                const std::wstring &source)
{
    text::ensureDir(dir);
    text::writeFileBytes(cacheFilePath(dir, artist, title),
                         text::wideToUtf8(L"[by:jt-online:" + source
                                          + L"]\n" + lrc));
}

} // namespace

namespace onlinelyrics {

std::wstring cacheKey(const std::wstring &artist, const std::wstring &title)
{
    std::wstring key = text::trim(artist) + L"___" + text::trim(title);
    // 非法字符连续段换成单个 _（同 Qt 版正则 [\\/:*?"<>|]+ -> _）
    std::wstring out;
    out.reserve(key.size());
    bool inIllegalRun = false;
    for (wchar_t c : key) {
        const bool illegal = c == L'\\' || c == L'/' || c == L':' || c == L'*'
            || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|';
        if (illegal) {
            if (!inIllegalRun)
                out.push_back(L'_');
            inIllegalRun = true;
        } else {
            out.push_back(c);
            inIllegalRun = false;
        }
    }
    if (out.size() > 120)
        out.resize(120);
    return out;
}

std::wstring sourceLabel(const std::wstring &source, bool cached)
{
    std::wstring label = source == L"qq" ? L"QQ音乐歌词" : L"网易云歌词";
    if (cached)
        label += L" · 缓存";
    return label;
}

std::wstring parseNeteaseSearch(const std::string &body,
                                const std::wstring &title,
                                const std::wstring &artist)
{
    const auto doc = json::parse(body);
    if (!doc)
        return std::wstring();
    const json::Value *songs =
        child(child(&*doc, L"result"), L"songs");
    if (!songs)
        return std::wstring();
    std::wstring bestId;
    int bestScore = -1;
    const auto &list = songs->asArray();
    for (std::size_t i = 0; i < list.size(); ++i) {
        const json::Value &s = list[i];
        const json::Value *artists = s.find(L"artists");
        if (!artists)
            artists = s.find(L"ar");
        const int score = matchScore(int(i), stringField(s, L"name"),
                                     joinArtistNames(artists), title, artist);
        if (score > bestScore) {
            bestScore = score;
            const json::Value *id = s.find(L"id");
            bestId.clear();
            if (id) {
                bestId = id->asString(); // 字符串 id
                if (bestId.empty() && id->asNumber() != 0.0)
                    bestId = std::to_wstring(
                        static_cast<long long>(std::llround(id->asNumber())));
            }
        }
    }
    return bestId;
}

std::wstring parseNeteaseLyric(const std::string &body)
{
    const auto doc = json::parse(body);
    if (!doc)
        return std::wstring();
    const json::Value *lrc = child(child(&*doc, L"lrc"), L"lyric");
    return lrc ? lyricOrEmpty(lrc->asString()) : std::wstring();
}

std::wstring parseQqSearch(const std::string &body, const std::wstring &title,
                           const std::wstring &artist)
{
    const auto doc = json::parse(stripCallback(body));
    if (!doc)
        return std::wstring();
    const json::Value *list =
        child(child(child(&*doc, L"data"), L"song"), L"list");
    if (!list) // 签名搜索: search.data.body.song.list
        list = child(child(child(child(&*doc, L"search"), L"data"), L"body"),
                     L"song");
    if (list && !list->isArray())
        list = child(list, L"list");
    if (!list)
        return std::wstring();
    std::wstring bestMid;
    int bestScore = -1;
    const auto &songs = list->asArray();
    for (std::size_t i = 0; i < songs.size(); ++i) {
        const json::Value &s = songs[i];
        bool hasSinger = false;
        const std::wstring singers =
            joinArtistNames(s.find(L"singer"), &hasSinger);
        const std::wstring name = s.find(L"songname")
            ? stringField(s, L"songname") : stringField(s, L"name");
        const std::wstring singer =
            hasSinger ? singers : stringField(s, L"singername");
        const int score = matchScore(int(i), name, singer, title, artist);
        if (score > bestScore) {
            bestScore = score;
            bestMid = s.find(L"songmid") ? stringField(s, L"songmid")
                                         : stringField(s, L"mid");
        }
    }
    return bestMid;
}

std::wstring parseQqLyric(const std::string &body)
{
    const auto doc = json::parse(stripCallback(body));
    if (!doc)
        return std::wstring();
    const json::Value *lrc = doc->find(L"lyric");
    return lrc ? lyricOrEmpty(lrc->asString()) : std::wstring();
}

} // namespace onlinelyrics

OnlineLyrics::~OnlineLyrics()
{
    shutdown();
}

void OnlineLyrics::shutdown()
{
    cancel(); // 先递增代次，工作线程即使完成也不再触发事件/写缓存
    for (Worker &w : m_workers) {
        if (w.thread.joinable())
            w.thread.join();
    }
    m_workers.clear();
}

void OnlineLyrics::setEvents(Events events)
{
    std::lock_guard<std::mutex> lock(m_eventsMutex);
    m_events = std::move(events);
}

std::wstring OnlineLyrics::cacheDir() const
{
    if (!m_cacheDir.empty())
        return m_cacheDir;
    return text::appDataDir() + L"/lyrics-cache";
}

void OnlineLyrics::cancel()
{
    // 在途回调代次不符即丢弃（请求本身让它自然结束/超时）
    m_generation.fetch_add(1, std::memory_order_acq_rel);
}

void OnlineLyrics::pruneWorkers()
{
    for (auto it = m_workers.begin(); it != m_workers.end();) {
        if (it->done->load(std::memory_order_acquire)) {
            if (it->thread.joinable())
                it->thread.join();
            it = m_workers.erase(it);
        } else {
            ++it;
        }
    }
}

void OnlineLyrics::fetch(const std::wstring &title,
                         const std::wstring &artist)
{
    const int generation =
        m_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    pruneWorkers();
    Worker worker;
    worker.done = std::make_shared<std::atomic<bool>>(false);
    const auto done = worker.done;
    // 标题/歌手/缓存目录按值捕获，下一首 fetch 改状态不影响在途线程
    worker.thread = std::thread(
        [this, generation, title = text::trim(title),
         artist = text::trim(artist), dir = cacheDir(), done] {
            runFetch(generation, title, artist, dir);
            done->store(true, std::memory_order_release);
        });
    m_workers.push_back(std::move(worker));
}

void OnlineLyrics::fireReady(int generation, const std::wstring &lrc,
                             const std::wstring &label)
{
    if (isStale(generation))
        return;
    Events events;
    {
        std::lock_guard<std::mutex> lock(m_eventsMutex);
        events = m_events; // 拷贝后在锁外触发，回调里可再 fetch/cancel
    }
    if (events.onReady)
        events.onReady(lrc, label); // 后台线程触发，见文件头注释
}

void OnlineLyrics::fireFailed(int generation)
{
    if (isStale(generation))
        return;
    Events events;
    {
        std::lock_guard<std::mutex> lock(m_eventsMutex);
        events = m_events;
    }
    if (events.onFailed)
        events.onFailed(); // 后台线程触发，见文件头注释
}

void OnlineLyrics::runFetch(int generation, std::wstring title,
                            std::wstring artist, std::wstring dir)
{
    if (isStale(generation))
        return;
    if (title.empty() && artist.empty()) {
        fireFailed(generation);
        return;
    }
    std::wstring lrc, label;
    if (readCache(dir, artist, title, lrc, label)) {
        fireReady(generation, lrc, label);
        return;
    }

    const std::wstring keyword = text::trim(title + L" " + artist);

    // 网易云：搜索 -> 歌词
    const std::string netSearch = httpGet(
        L"music.163.com",
        L"/api/search/get/web?csrf_token=&s=" + urlEncode(keyword)
            + L"&type=1&offset=0&total=true&limit=8",
        L"https://music.163.com/");
    if (isStale(generation))
        return;
    const std::wstring netId =
        onlinelyrics::parseNeteaseSearch(netSearch, title, artist);
    if (!netId.empty()) {
        const std::string netLyric = httpGet(
            L"music.163.com",
            L"/api/song/lyric?id=" + urlEncode(netId) + L"&lv=1&kv=1&tv=-1",
            L"https://music.163.com/");
        if (isStale(generation))
            return;
        const std::wstring netLrc = onlinelyrics::parseNeteaseLyric(netLyric);
        if (!netLrc.empty()) {
            if (isStale(generation))
                return;
            writeCache(dir, artist, title, netLrc, L"netease");
            fireReady(generation, netLrc,
                      onlinelyrics::sourceLabel(L"netease", false));
            return;
        }
    }

    // QQ 音乐兜底：签名搜索（旧 client_search_cp 已返回 500）-> 歌词
    const std::string qqPayload = online::qqSearchPayload(keyword, 1, 8);
    const std::string qqSearch = httpRequest(
        L"u.y.qq.com",
        L"/cgi-bin/musics.fcg?sign="
            + text::utf8ToWide(online::qqZzcSign(qqPayload)),
        L"https://y.qq.com/", L"POST", qqPayload);
    if (isStale(generation))
        return;
    const std::wstring qqMid =
        onlinelyrics::parseQqSearch(qqSearch, title, artist);
    if (qqMid.empty()) {
        fireFailed(generation);
        return;
    }
    const std::string qqLyric = httpGet(
        L"c.y.qq.com",
        L"/lyric/fcgi-bin/fcg_query_lyric_new.fcg?songmid=" + urlEncode(qqMid)
            + L"&format=json&nobase64=1&g_tk=5381",
        L"https://y.qq.com/portal/player.html");
    if (isStale(generation))
        return;
    const std::wstring qqLrc = onlinelyrics::parseQqLyric(qqLyric);
    if (qqLrc.empty()) {
        fireFailed(generation);
        return;
    }
    if (isStale(generation))
        return;
    writeCache(dir, artist, title, qqLrc, L"qq");
    fireReady(generation, qqLrc, onlinelyrics::sourceLabel(L"qq", false));
}
