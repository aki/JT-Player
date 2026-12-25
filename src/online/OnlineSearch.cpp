#include "online/OnlineSearch.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <thread>
#include <utility>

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

namespace online {
namespace {

// ---------- JSON 取值小助手 ----------
const json::Value *child(const json::Value *v, const wchar_t *key)
{
    return v ? v->find(key) : nullptr;
}
std::wstring strField(const json::Value &v, const wchar_t *key)
{
    const json::Value *p = v.find(key);
    if (!p)
        return std::wstring();
    if (p->isString())
        return p->asString();
    if (p->isNumber()) { // id 类字段接口有时给数字
        const double n = p->asNumber();
        if (n == std::floor(n) && std::abs(n) < 9e15)
            return std::to_wstring(static_cast<long long>(n));
    }
    return std::wstring();
}
double numField(const json::Value &v, const wchar_t *key, double fallback = 0)
{
    const json::Value *p = v.find(key);
    if (!p)
        return fallback;
    if (p->isNumber())
        return p->asNumber();
    if (p->isString()) {
        try {
            return std::stod(text::wideToUtf8(p->asString()));
        } catch (...) {
            return fallback;
        }
    }
    return fallback;
}
std::wstring joinNames(const json::Value *arr)
{
    std::wstring out;
    if (!arr)
        return out;
    for (const json::Value &v : arr->asArray()) {
        const std::wstring name = strField(v, L"name");
        if (name.empty())
            continue;
        if (!out.empty())
            out += L"、";
        out += name;
    }
    return out;
}
std::wstring sizeText(double bytes)
{
    if (bytes <= 0)
        return std::wstring();
    wchar_t buf[32] = {};
    std::swprintf(buf, 32, L"%.1fMB", bytes / 1048576.0);
    return buf;
}
bool allDigits(const std::wstring &s)
{
    return !s.empty() &&
           std::all_of(s.begin(), s.end(),
                       [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}
std::wstring intervalText(int sec)
{
    wchar_t buf[16] = {};
    std::swprintf(buf, 16, L"%02d:%02d", sec / 60, sec % 60);
    return buf;
}

// 音质排序权重（高到低）
int qualityRank(const std::string &q)
{
    if (q == "flac24bit")
        return 4;
    if (q == "flac")
        return 3;
    if (q == "320k")
        return 2;
    if (q == "128k")
        return 1;
    return 0;
}
void addQuality(OnlineTrack &t, const std::string &type,
                const std::wstring &size)
{
    for (auto &q : t.qualities) {
        if (q.first == type) {
            if (q.second.empty())
                q.second = size;
            return;
        }
    }
    t.qualities.emplace_back(type, size);
}
void sortQualities(OnlineTrack &t)
{
    std::sort(t.qualities.begin(), t.qualities.end(),
              [](const auto &a, const auto &b) {
                  return qualityRank(a.first) > qualityRank(b.first);
              });
}

// 组装洛雪 musicInfo：字段命名与洛雪桌面版搜索结果一致，
// 音源脚本按 songmid/strMediaMid/albumId 等取链。
void buildMusicInfo(OnlineTrack &t)
{
    json::Value info = json::Value::object();
    info.set(L"name", json::Value(t.name));
    info.set(L"singer", json::Value(t.singer));
    info.set(L"source", json::Value(text::utf8ToWide(t.platform)));
    if (allDigits(t.songmid))
        info.set(L"songmid", json::Value(std::stoll(text::wideToUtf8(t.songmid))));
    else
        info.set(L"songmid", json::Value(t.songmid));
    if (allDigits(t.albumId))
        info.set(L"albumId", json::Value(std::stoll(text::wideToUtf8(t.albumId))));
    else
        info.set(L"albumId", json::Value(t.albumId));
    info.set(L"albumName", json::Value(t.albumName));
    info.set(L"interval", json::Value(intervalText(t.intervalSec)));
    info.set(L"img", json::Value(t.imgUrl));
    if (!t.strMediaMid.empty())
        info.set(L"strMediaMid", json::Value(t.strMediaMid));
    if (t.platform == "tx")
        info.set(L"albumMid", json::Value(t.albumId));
    json::Value types = json::Value::array();
    json::Value typeMap = json::Value::object();
    for (const auto &q : t.qualities) {
        json::Value item = json::Value::object();
        item.set(L"type", json::Value(text::utf8ToWide(q.first)));
        item.set(L"size", json::Value(q.second));
        types.push(item);
        json::Value entry = json::Value::object();
        entry.set(L"size", json::Value(q.second));
        typeMap.set(text::utf8ToWide(q.first), entry);
    }
    info.set(L"types", types);
    info.set(L"_types", typeMap);
    t.musicInfoJson = json::stringifyCompact(info);
}

std::string stripCallback(std::string body)
{
    const std::size_t begin = body.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return std::string();
    const std::size_t end = body.find_last_not_of(" \t\r\n");
    body = body.substr(begin, end - begin + 1);
    if (!body.empty() && body.front() != '{') {
        // JSONP 包裹：callback({...}) / MusicJsonCallbacktoplist({...})
        const std::size_t brace = body.find('{');
        if (brace != std::string::npos) {
            body.erase(0, brace);
            if (!body.empty() && body.back() == ';')
                body.pop_back();
            if (!body.empty() && body.back() == ')')
                body.pop_back();
        }
    }
    return body;
}

// ---------- HTTP（WinHTTP 同步，只在工作线程调用） ----------
struct HttpResponse {
    bool ok = false;
    int status = 0;
    std::wstring contentType;
    std::vector<std::uint8_t> body;
    std::wstring error;
};

std::wstring urlEncode(const std::wstring &value)
{
    static const char kHex[] = "0123456789ABCDEF";
    const std::string utf8 = text::wideToUtf8(value);
    std::wstring out;
    for (unsigned char b : utf8) {
        const bool unreserved = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') ||
                                (b >= '0' && b <= '9') || b == '-' || b == '_' ||
                                b == '.' || b == '~';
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

// 通用请求：sink 非空时流式回调（下载），body 不再累积；
// maxBytes>0 时超限中止。重定向由 WinHTTP 默认跟随。
HttpResponse httpRequest(const std::wstring &url, const std::wstring &method,
                         const std::string &postBody,
                         const std::wstring &referer, std::size_t maxBytes,
                         const std::function<bool(const std::uint8_t *,
                                                  std::size_t, std::int64_t,
                                                  std::int64_t)> &sink,
                         const std::wstring &contentType = std::wstring())
{
    HttpResponse resp;
    URL_COMPONENTSW parts = {};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256] = {};
    wchar_t path[8192] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 8192;
    wchar_t extra[8192] = {};
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = 8192;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) {
        resp.error = L"链接格式不正确";
        return resp;
    }
    const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    std::wstring pathAndQuery(path, parts.dwUrlPathLength);
    pathAndQuery.append(extra, parts.dwExtraInfoLength);
    if (pathAndQuery.empty())
        pathAndQuery = L"/";

    WinHttpHandle session;
    session.h = WinHttpOpen(
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        L"(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        resp.error = L"网络初始化失败";
        return resp;
    }
    WinHttpHandle connect;
    connect.h = WinHttpConnect(session.h, host, parts.nPort, 0);
    if (!connect) {
        resp.error = L"无法连接服务器";
        return resp;
    }
    WinHttpHandle request;
    request.h = WinHttpOpenRequest(connect.h, method.c_str(),
                                   pathAndQuery.c_str(), nullptr,
                                   WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   secure ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        resp.error = L"网络请求创建失败";
        return resp;
    }
    WinHttpSetTimeouts(request.h, 8000, 8000, 20000, 30000);
    std::wstring headers = L"Accept: application/json,text/plain,*/*\r\n";
    if (!referer.empty())
        headers += L"Referer: " + referer + L"\r\n";
    if (method == L"POST")
        headers += L"Content-Type: " +
                   (contentType.empty()
                        ? std::wstring(L"application/x-www-form-urlencoded")
                        : contentType) +
                   L"\r\n";
    const void *bodyPtr = postBody.empty() ? WINHTTP_NO_REQUEST_DATA
                                           : postBody.data();
    if (!WinHttpSendRequest(request.h, headers.c_str(),
                            DWORD(headers.size()), const_cast<void *>(bodyPtr),
                            DWORD(postBody.size()), DWORD(postBody.size()), 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        resp.error = L"网络请求失败（错误码 " +
                     std::to_wstring(GetLastError()) + L"）";
        return resp;
    }
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    WinHttpQueryHeaders(request.h,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                        WINHTTP_NO_HEADER_INDEX);
    resp.status = int(status);
    wchar_t typeBuf[256] = {};
    DWORD typeSize = sizeof(typeBuf);
    if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_TYPE,
                            WINHTTP_HEADER_NAME_BY_INDEX, typeBuf, &typeSize,
                            WINHTTP_NO_HEADER_INDEX))
        resp.contentType = typeBuf;
    std::int64_t total = 0;
    DWORD lenNum = 0;
    DWORD lenSize = sizeof(lenNum);
    if (WinHttpQueryHeaders(request.h,
                            WINHTTP_QUERY_CONTENT_LENGTH |
                                WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &lenNum, &lenSize,
                            WINHTTP_NO_HEADER_INDEX))
        total = lenNum;

    std::int64_t done = 0;
    std::vector<std::uint8_t> chunk(65536);
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) {
            resp.error = L"读取响应失败";
            return resp;
        }
        if (avail == 0)
            break;
        DWORD read = 0;
        const DWORD want = std::min<DWORD>(avail, DWORD(chunk.size()));
        if (!WinHttpReadData(request.h, chunk.data(), want, &read) || read == 0) {
            resp.error = L"读取响应失败";
            return resp;
        }
        done += read;
        if (maxBytes > 0 && done > std::int64_t(maxBytes)) {
            resp.error = L"响应过大，已中止";
            return resp;
        }
        if (sink) {
            if (!sink(chunk.data(), read, done, total)) {
                resp.error = L"写入失败或已取消";
                return resp;
            }
        } else {
            resp.body.insert(resp.body.end(), chunk.data(),
                             chunk.data() + read);
        }
    }
    resp.ok = status >= 200 && status < 300;
    if (!resp.ok)
        resp.error = L"服务器返回 " + std::to_wstring(status);
    return resp;
}
#else
HttpResponse httpRequest(const std::wstring &, const std::wstring &,
                         const std::string &, const std::wstring &,
                         std::size_t,
                         const std::function<bool(const std::uint8_t *,
                                                  std::size_t, std::int64_t,
                                                  std::int64_t)> &,
                         const std::wstring & = std::wstring())
{
    HttpResponse resp;
    resp.error = L"当前平台不支持网络请求";
    return resp;
}
#endif

std::wstring defaultDownloadDir()
{
#ifdef _WIN32
    wchar_t buf[MAX_PATH] = {};
    // 音乐库目录：%USERPROFILE%\Music\JT Player
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
        return std::wstring(buf) + L"\\Music\\JT Player";
#endif
    return text::joinPath(text::appDataDir(), L"downloads");
}

// 酷我 N_MINFO/MINFO: level:ff,bitrate:2000,format:flac,size:34.55Mb;...
void addKuwoMinfoQualities(OnlineTrack &t, const std::wstring &minfo)
{
    std::size_t begin = 0;
    while (begin < minfo.size()) {
        const std::size_t end = minfo.find(L';', begin);
        const std::wstring entry = minfo.substr(
            begin, end == std::wstring::npos ? std::wstring::npos
                                             : end - begin);
        auto field = [&](const wchar_t *key) {
            const std::wstring needle = std::wstring(key) + L":";
            const std::size_t at = entry.find(needle);
            if (at == std::wstring::npos)
                return std::wstring();
            const std::size_t from = at + needle.size();
            const std::size_t to = entry.find(L',', from);
            return entry.substr(from, to == std::wstring::npos
                                          ? std::wstring::npos
                                          : to - from);
        };
        const std::wstring format = field(L"format");
        const std::wstring bitrate = field(L"bitrate");
        std::wstring size = field(L"size");
        if (size == L"zpMb")
            size.clear();
        if (format == L"mflac" || format == L"mgg")
            addQuality(t, "flac24bit", size);
        else if (format == L"flac")
            addQuality(t, "flac", size);
        else if (bitrate == L"320")
            addQuality(t, "320k", size);
        else if (bitrate == L"128")
            addQuality(t, "128k", size);
        if (end == std::wstring::npos)
            break;
        begin = end + 1;
    }
}

// 网易云一首歌（搜索/歌单/歌曲详情共用，兼容新旧字段名）
OnlineTrack neteaseTrack(const json::Value &item)
{
    OnlineTrack t;
    t.platform = "wy";
    t.name = strField(item, L"name");
    t.songmid = strField(item, L"id");
    t.singer = joinNames(child(&item, L"ar"));
    if (t.singer.empty())
        t.singer = joinNames(child(&item, L"artists"));
    const json::Value *album = child(&item, L"al");
    if (!album)
        album = child(&item, L"album");
    if (album) {
        t.albumName = strField(*album, L"name");
        t.albumId = strField(*album, L"id");
        t.imgUrl = strField(*album, L"picUrl");
    }
    const double dt = numField(item, L"dt");
    t.intervalSec = int((dt > 0 ? dt : numField(item, L"duration")) / 1000.0);
    auto quality = [&](const wchar_t *key, const char *type) {
        const json::Value *q = child(&item, key);
        if (q && (numField(*q, L"br") > 0 || numField(*q, L"bitrate") > 0))
            addQuality(t, type, sizeText(numField(*q, L"size")));
    };
    quality(L"hr", "flac24bit");
    quality(L"sq", "flac");
    quality(L"h", "320k");
    quality(L"l", "128k");
    // 旧歌曲详情字段
    quality(L"hMusic", "320k");
    quality(L"mMusic", "128k");
    quality(L"lMusic", "128k");
    if (t.qualities.empty() && child(&item, L"m"))
        addQuality(t, "128k", sizeText(numField(*child(&item, L"m"), L"size")));
    sortQualities(t);
    buildMusicInfo(t);
    return t;
}

} // namespace

std::wstring platformLabel(const std::string &platform)
{
    if (platform == "kw")
        return L"酷我";
    if (platform == "wy")
        return L"网易云";
    if (platform == "tx")
        return L"QQ音乐";
    return text::utf8ToWide(platform);
}

SearchResult parseKuwoSearch(const std::string &body, int page)
{
    SearchResult result;
    result.page = page;
    const auto doc = json::parse(body);
    if (!doc) {
        result.error = L"酷我搜索响应解析失败";
        return result;
    }
    result.total = int(numField(*doc, L"TOTAL"));
    const json::Value *list = child(&*doc, L"abslist");
    if (list) {
        for (const json::Value &item : list->asArray()) {
            OnlineTrack t;
            t.platform = "kw";
            t.name = strField(item, L"SONGNAME");
            if (t.name.empty())
                t.name = strField(item, L"NAME");
            t.singer = strField(item, L"ARTIST");
            t.albumName = strField(item, L"ALBUM");
            t.albumId = strField(item, L"ALBUMID");
            std::wstring rid = strField(item, L"MUSICRID");
            const std::size_t pos = rid.rfind(L'_');
            t.songmid = pos == std::wstring::npos ? rid : rid.substr(pos + 1);
            t.intervalSec = int(numField(item, L"DURATION"));
            const std::wstring pic = strField(item, L"web_albumpic_short");
            if (!pic.empty())
                t.imgUrl = L"https://img1.kuwo.cn/star/albumcover/" + pic;
            else
                t.imgUrl = strField(item, L"hts_MVPIC");
            addKuwoMinfoQualities(
                t, strField(item, L"N_MINFO").empty()
                       ? strField(item, L"MINFO")
                       : strField(item, L"N_MINFO"));
            if (t.name.empty() || t.songmid.empty())
                continue;
            sortQualities(t);
            buildMusicInfo(t);
            result.tracks.push_back(std::move(t));
        }
    }
    result.ok = true;
    return result;
}

SearchResult parseNeteaseSearch(const std::string &body, int page)
{
    SearchResult result;
    result.page = page;
    const auto doc = json::parse(body);
    if (!doc) {
        result.error = L"网易云搜索响应解析失败";
        return result;
    }
    const json::Value *res = child(&*doc, L"result");
    result.total = res ? int(numField(*res, L"songCount")) : 0;
    const json::Value *songs = child(res, L"songs");
    if (songs) {
        for (const json::Value &item : songs->asArray()) {
            OnlineTrack t = neteaseTrack(item);
            if (t.name.empty() || t.songmid.empty())
                continue;
            result.tracks.push_back(std::move(t));
        }
    }
    result.ok = true;
    return result;
}

SearchResult parseQqSearch(const std::string &body, int page)
{
    SearchResult result;
    result.page = page;
    const auto doc = json::parse(stripCallback(body));
    if (!doc) {
        result.error = L"QQ音乐搜索响应解析失败";
        return result;
    }
    // client_search_cp: data.song.list；签名搜索: search.data.body.song.list
    const json::Value *song = child(child(&*doc, L"data"), L"song");
    const json::Value *meta = nullptr;
    if (!song) {
        const json::Value *search = child(&*doc, L"search");
        if (!search)
            search = child(&*doc, L"req_0");
        const json::Value *dataNode = child(search, L"data");
        song = child(child(dataNode, L"body"), L"song");
        meta = child(dataNode, L"meta");
    }
    if (song) {
        result.total = int(numField(*song, L"totalnum"));
        if (result.total == 0)
            result.total = int(numField(*song, L"total"));
    }
    if (result.total == 0 && meta) {
        result.total = int(numField(*meta, L"estimate_sum"));
        if (result.total == 0)
            result.total = int(numField(*meta, L"sum"));
    }
    const json::Value *list = child(song, L"list");
    if (list) {
        for (const json::Value &item : list->asArray()) {
            OnlineTrack t;
            t.platform = "tx";
            t.name = strField(item, L"name");
            if (t.name.empty())
                t.name = strField(item, L"songname");
            t.songmid = strField(item, L"mid");
            if (t.songmid.empty())
                t.songmid = strField(item, L"songmid");
            t.singer = joinNames(child(&item, L"singer"));
            const json::Value *album = child(&item, L"album");
            if (album) {
                t.albumName = strField(*album, L"name");
                t.albumId = strField(*album, L"mid");
            }
            if (t.albumName.empty())
                t.albumName = strField(item, L"albumname");
            if (t.albumId.empty())
                t.albumId = strField(item, L"albummid");
            t.intervalSec = int(numField(item, L"interval"));
            const json::Value *file = child(&item, L"file");
            if (file) {
                t.strMediaMid = strField(*file, L"media_mid");
                auto quality = [&](const wchar_t *key, const char *type) {
                    const double size = numField(*file, key);
                    if (size > 0)
                        addQuality(t, type, sizeText(size));
                };
                quality(L"size_hires", "flac24bit");
                quality(L"size_flac", "flac");
                quality(L"size_320mp3", "320k");
                quality(L"size_128mp3", "128k");
            }
            if (!t.albumId.empty())
                t.imgUrl = L"https://y.gtimg.cn/music/photo_new/"
                           L"T002R300x300M000" +
                           t.albumId + L".jpg";
            if (t.name.empty() || t.songmid.empty())
                continue;
            sortQualities(t);
            buildMusicInfo(t);
            result.tracks.push_back(std::move(t));
        }
    }
    result.ok = true;
    return result;
}

SearchResult parseQqSmartbox(const std::string &body, int page)
{
    SearchResult result;
    result.page = page;
    const auto doc = json::parse(stripCallback(body));
    if (!doc) {
        result.error = L"QQ音乐搜索响应解析失败";
        return result;
    }
    const json::Value *song = child(child(&*doc, L"data"), L"song");
    const json::Value *list = child(song, L"itemlist");
    if (list) {
        for (const json::Value &item : list->asArray()) {
            OnlineTrack t;
            t.platform = "tx";
            t.name = strField(item, L"name");
            t.songmid = strField(item, L"mid");
            t.singer = strField(item, L"singer");
            if (t.name.empty() || t.songmid.empty())
                continue;
            buildMusicInfo(t);
            result.tracks.push_back(std::move(t));
        }
    }
    result.total = int(result.tracks.size());
    result.ok = true;
    return result;
}

namespace {

// SHA-1（zzc 签名用，纯逻辑无平台依赖）
void sha1Digest(const std::string &input, std::uint8_t digest[20])
{
    std::uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu,
                          0x10325476u, 0xC3D2E1F0u};
    std::vector<std::uint8_t> msg(input.begin(), input.end());
    const std::uint64_t bitLen = std::uint64_t(msg.size()) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56)
        msg.push_back(0);
    for (int i = 7; i >= 0; --i)
        msg.push_back(std::uint8_t(bitLen >> (i * 8)));
    auto rol = [](std::uint32_t v, int n) {
        return (v << n) | (v >> (32 - n));
    };
    for (std::size_t off = 0; off < msg.size(); off += 64) {
        std::uint32_t w[80] = {};
        for (int i = 0; i < 16; ++i)
            w[i] = (std::uint32_t(msg[off + i * 4]) << 24) |
                   (std::uint32_t(msg[off + i * 4 + 1]) << 16) |
                   (std::uint32_t(msg[off + i * 4 + 2]) << 8) |
                   std::uint32_t(msg[off + i * 4 + 3]);
        for (int i = 16; i < 80; ++i)
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const std::uint32_t tmp = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = tmp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    for (int i = 0; i < 5; ++i) {
        digest[i * 4] = std::uint8_t(h[i] >> 24);
        digest[i * 4 + 1] = std::uint8_t(h[i] >> 16);
        digest[i * 4 + 2] = std::uint8_t(h[i] >> 8);
        digest[i * 4 + 3] = std::uint8_t(h[i]);
    }
}

std::string base64NoPad(const std::uint8_t *data, std::size_t size)
{
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < size; i += 3) {
        const std::size_t remain = size - i;
        const std::uint32_t v = (std::uint32_t(data[i]) << 16) |
                                (remain > 1 ? std::uint32_t(data[i + 1]) << 8
                                            : 0) |
                                (remain > 2 ? data[i + 2] : 0);
        out.push_back(kTable[(v >> 18) & 63]);
        out.push_back(kTable[(v >> 12) & 63]);
        if (remain > 1)
            out.push_back(kTable[(v >> 6) & 63]);
        if (remain > 2)
            out.push_back(kTable[v & 63]);
    }
    // zzc 签名去掉 /+= 字符
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](char c) { return c == '/' || c == '+'; }),
              out.end());
    return out;
}

} // namespace

std::string qqSearchPayload(const std::wstring &keyword, int page,
                            int perPage)
{
    json::Value comm = json::Value::object();
    comm.set(L"ct", json::Value(L"19"));
    comm.set(L"cv", json::Value(L"1859"));
    comm.set(L"uin", json::Value(L"0"));
    json::Value param = json::Value::object();
    param.set(L"grp", json::Value(1));
    param.set(L"num_per_page", json::Value(perPage));
    param.set(L"page_num", json::Value(std::max(1, page)));
    param.set(L"query", json::Value(keyword));
    param.set(L"search_type", json::Value(0));
    json::Value search = json::Value::object();
    search.set(L"method", json::Value(L"DoSearchForQQMusicDesktop"));
    search.set(L"module", json::Value(L"music.search.SearchCgiService"));
    search.set(L"param", param);
    json::Value root = json::Value::object();
    root.set(L"comm", comm);
    root.set(L"search", search);
    return json::stringifyCompact(root);
}

std::string qqZzcSign(const std::string &payload)
{
    std::uint8_t digest[20] = {};
    sha1Digest(payload, digest);
    static const char kHex[] = "0123456789ABCDEF";
    std::string hex;
    for (std::uint8_t byte : digest) {
        hex.push_back(kHex[byte >> 4]);
        hex.push_back(kHex[byte & 0xF]);
    }
    static const int kPart1[] = {23, 14, 6, 36, 16, 7, 19};
    static const int kPart2[] = {16, 1, 32, 12, 19, 27, 8, 5};
    static const std::uint8_t kScramble[20] = {
        89, 39, 179, 150, 218, 82, 58, 252, 177, 52,
        186, 123, 120, 64, 242, 133, 143, 161, 121, 179};
    std::uint8_t scrambled[20] = {};
    for (int i = 0; i < 20; ++i)
        scrambled[i] = std::uint8_t(kScramble[i] ^ digest[i]);
    std::string sign = "zzc";
    for (int idx : kPart1)
        sign.push_back(hex[size_t(idx)]);
    sign += base64NoPad(scrambled, sizeof(scrambled));
    for (int idx : kPart2)
        sign.push_back(hex[size_t(idx)]);
    for (char &c : sign)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return sign;
}

SearchResult parseSearch(const std::string &platform, const std::string &body,
                         int page)
{
    if (platform == "kw")
        return parseKuwoSearch(body, page);
    if (platform == "wy")
        return parseNeteaseSearch(body, page);
    if (platform == "tx")
        return parseQqSearch(body, page);
    SearchResult result;
    result.page = page;
    result.error = L"未知平台";
    return result;
}

std::vector<std::string> qualityFallbackChain(const OnlineTrack &track,
                                              const std::string &requested)
{
    static const char *kOrder[] = {"flac24bit", "flac", "320k", "128k"};
    const int startRank = qualityRank(requested);
    std::vector<std::string> chain;
    for (const char *q : kOrder) {
        if (qualityRank(q) > startRank)
            continue;
        if (!track.qualities.empty()) {
            const bool has = std::any_of(
                track.qualities.begin(), track.qualities.end(),
                [&](const auto &item) { return item.first == q; });
            if (!has)
                continue;
        }
        chain.emplace_back(q);
    }
    if (chain.empty())
        chain.push_back(requested.empty() ? "128k" : requested);
    return chain;
}

void searchAsync(const std::string &platform, const std::wstring &keyword,
                 int page, std::function<void(SearchResult)> callback)
{
    std::thread([platform, keyword, page, callback = std::move(callback)] {
        SearchResult result;
        result.page = page;
        std::wstring url;
        std::wstring referer;
        std::wstring method = L"GET";
        std::string postBody;
        std::wstring contentType;
        const std::wstring kw = urlEncode(keyword);
        if (platform == "kw") {
            url = L"http://search.kuwo.cn/r.s?client=kt&all=" + kw +
                  L"&pn=" + std::to_wstring(std::max(0, page - 1)) +
                  L"&rn=30&uid=794762570&ver=kwplayer_ar_9.2.2.1&vipver=1"
                  L"&show_copyright_off=1&newver=1&ft=music&cluster=0"
                  L"&strategy=2012&encoding=utf8&rformat=json&vermerge=1"
                  L"&mobi=1&issubtitle=1";
        } else if (platform == "wy") {
            url = L"https://music.163.com/api/cloudsearch/pc?s=" + kw +
                  L"&type=1&offset=" +
                  std::to_wstring(std::max(0, page - 1) * 30) + L"&limit=30";
            referer = L"https://music.163.com/";
        } else if (platform == "tx") {
            // 旧 client_search_cp 已返回 500，无签名 musicu 返回空列表；
            // 改走带 zzc 签名的 musics.fcg 桌面搜索（实测可返回完整结果）
            postBody = qqSearchPayload(keyword, page, 30);
            url = L"https://u.y.qq.com/cgi-bin/musics.fcg?sign=" +
                  text::utf8ToWide(qqZzcSign(postBody));
            method = L"POST";
            contentType = L"application/json;charset=utf-8";
            referer = L"https://y.qq.com/";
        } else {
            result.error = L"未知平台";
            if (callback)
                callback(std::move(result));
            return;
        }
        const HttpResponse resp = httpRequest(url, method, postBody, referer,
                                              8u << 20, nullptr, contentType);
        if (!resp.ok) {
            result.error = platformLabel(platform) + L"搜索失败：" +
                           (resp.error.empty() ? L"网络错误" : resp.error);
        } else {
            result = parseSearch(
                platform,
                std::string(resp.body.begin(), resp.body.end()), page);
        }
        if (platform == "tx" && page <= 1 && result.tracks.empty()) {
            // 签名搜索被过滤/无结果时 smartbox 联想兜底，至少能搜到歌
            const HttpResponse box = httpRequest(
                L"https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg?key=" +
                    kw + L"&format=json",
                L"GET", std::string(), L"https://y.qq.com/", 8u << 20,
                nullptr);
            if (box.ok) {
                SearchResult fallback = parseQqSmartbox(
                    std::string(box.body.begin(), box.body.end()), page);
                if (!fallback.tracks.empty())
                    result = std::move(fallback);
            }
            if (result.tracks.empty() && result.error.empty()) {
                result.ok = false;
                result.error = L"QQ音乐没搜到，换个关键词试试";
            }
        }
        if (callback)
            callback(std::move(result));
    }).detach();
}


std::wstring extractQqPlaylistId(const std::wstring &link)
{
    const std::wstring s = text::trim(link);
    auto digitsAfter = [&](const std::wstring &key) -> std::wstring {
        const size_t pos = s.find(key);
        if (pos == std::wstring::npos)
            return std::wstring();
        size_t i = pos + key.size();
        std::wstring id;
        while (i < s.size() && s[i] >= L'0' && s[i] <= L'9')
            id.push_back(s[i++]);
        return id.size() >= 5 ? id : std::wstring();
    };
    for (const wchar_t *key :
         {L"disstid=", L"playlist/", L"playlist%2F", L"taoge/", L"id="}) {
        const std::wstring id = digitsAfter(key);
        if (!id.empty())
            return id;
    }
    if (allDigits(s) && s.size() >= 5)
        return s;
    return std::wstring();
}

namespace {
// dissname 常带 &#12345; 数字实体，解回字符
std::wstring decodeNumericEntities(std::wstring s)
{
    std::wstring out;
    for (size_t i = 0; i < s.size();) {
        if (s.compare(i, 2, L"&#") == 0) {
            size_t j = i + 2;
            long code = 0;
            bool any = false;
            while (j < s.size() && s[j] >= L'0' && s[j] <= L'9') {
                code = code * 10 + (s[j++] - L'0');
                any = true;
            }
            if (any && j < s.size() && s[j] == L';' && code > 0
                && code < 0x110000) {
                if (code >= 0x10000) { // 代理对
                    code -= 0x10000;
                    out.push_back(wchar_t(0xD800 + (code >> 10)));
                    out.push_back(wchar_t(0xDC00 + (code & 0x3FF)));
                } else {
                    out.push_back(wchar_t(code));
                }
                i = j + 1;
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}
} // namespace

PlaylistResult parseQqPlaylist(const std::string &body)
{
    PlaylistResult result;
    const auto doc = json::parse(stripCallback(body));
    const json::Value *cdlist = doc ? child(&*doc, L"cdlist") : nullptr;
    if (!cdlist || cdlist->asArray().empty()) {
        result.error = L"QQ歌单解析失败，检查链接是否公开歌单";
        return result;
    }
    const json::Value &cd = cdlist->asArray().front();
    result.name = decodeNumericEntities(strField(cd, L"dissname"));
    const json::Value *list = child(&cd, L"songlist");
    if (list) {
        for (const json::Value &item : list->asArray()) {
            OnlineTrack t;
            t.platform = "tx";
            t.name = strField(item, L"songname");
            t.songmid = strField(item, L"songmid");
            t.strMediaMid = strField(item, L"strMediaMid");
            t.singer = joinNames(child(&item, L"singer"));
            t.albumName = strField(item, L"albumname");
            t.albumId = strField(item, L"albummid");
            t.intervalSec = int(numField(item, L"interval"));
            auto quality = [&](const wchar_t *key, const char *type) {
                const double size = numField(item, key);
                if (size > 0)
                    addQuality(t, type, sizeText(size));
            };
            quality(L"sizeflac", "flac");
            quality(L"size320", "320k");
            quality(L"size128", "128k");
            if (!t.albumId.empty())
                t.imgUrl = L"https://y.gtimg.cn/music/photo_new/"
                           L"T002R300x300M000" +
                           t.albumId + L".jpg";
            if (t.name.empty() || t.songmid.empty())
                continue;
            sortQualities(t);
            buildMusicInfo(t);
            result.tracks.push_back(std::move(t));
        }
    }
    if (result.tracks.empty()) {
        result.error = L"QQ歌单里没有可导入的歌曲";
        return result;
    }
    result.ok = true;
    return result;
}

PlaylistRef parsePlaylistLink(const std::wstring &link)
{
    PlaylistRef ref;
    const std::wstring s = text::trim(link);
    const std::wstring lower = text::toLowerAscii(s);
    auto digitsAfter = [&](const std::wstring &key) -> std::wstring {
        const size_t pos = lower.find(key);
        if (pos == std::wstring::npos)
            return std::wstring();
        size_t i = pos + key.size();
        std::wstring id;
        while (i < s.size() && s[i] >= L'0' && s[i] <= L'9')
            id.push_back(s[i++]);
        return id.size() >= 4 ? id : std::wstring();
    };
    auto firstId = [&](std::initializer_list<const wchar_t *> keys) {
        for (const wchar_t *key : keys) {
            const std::wstring id = digitsAfter(key);
            if (!id.empty())
                return id;
        }
        return std::wstring();
    };
    if (lower.find(L"163.com") != std::wstring::npos ||
        lower.find(L"163cn.tv") != std::wstring::npos) {
        ref.platform = "wy";
        ref.id = firstId({L"playlist?id=", L"playlist/", L"id="});
        return ref;
    }
    if (lower.find(L"kuwo.cn") != std::wstring::npos) {
        ref.platform = "kw";
        ref.id = firstId(
            {L"playlist_detail/", L"playlist/", L"pid=", L"id="});
        return ref;
    }
    if (lower.find(L"qq.com") != std::wstring::npos) {
        ref.platform = "tx";
        ref.id = extractQqPlaylistId(s);
        return ref;
    }
    if (allDigits(s) && s.size() >= 5) {
        // 纯数字 ID 没法分平台，按旧行为当 QQ
        ref.platform = "tx";
        ref.id = s;
    }
    return ref;
}

PlaylistResult parseNeteasePlaylist(const std::string &body)
{
    PlaylistResult result;
    const auto doc = json::parse(body);
    const json::Value *pl = doc ? child(&*doc, L"playlist") : nullptr;
    if (!pl && doc)
        pl = child(&*doc, L"result"); // 旧 api/playlist/detail 形状
    if (!pl) {
        result.error = L"网易云歌单解析失败，检查链接是否公开歌单";
        return result;
    }
    result.name = strField(*pl, L"name");
    const json::Value *trackIds = child(pl, L"trackIds");
    if (trackIds) {
        for (const json::Value &item : trackIds->asArray()) {
            const std::wstring id = strField(item, L"id");
            if (!id.empty())
                result.allTrackIds.push_back(id);
        }
    }
    result.total = int(numField(*pl, L"trackCount"));
    if (result.total == 0)
        result.total = int(result.allTrackIds.size());
    const json::Value *tracks = child(pl, L"tracks");
    if (tracks) {
        for (const json::Value &item : tracks->asArray()) {
            OnlineTrack t = neteaseTrack(item);
            if (t.name.empty() || t.songmid.empty())
                continue;
            result.tracks.push_back(std::move(t));
        }
    }
    if (result.tracks.empty() && result.allTrackIds.empty()) {
        result.error = L"网易云歌单里没有可导入的歌曲";
        return result;
    }
    result.ok = true;
    return result;
}

std::vector<OnlineTrack> parseNeteaseSongDetail(const std::string &body)
{
    std::vector<OnlineTrack> tracks;
    const auto doc = json::parse(body);
    const json::Value *songs = doc ? child(&*doc, L"songs") : nullptr;
    if (songs) {
        for (const json::Value &item : songs->asArray()) {
            OnlineTrack t = neteaseTrack(item);
            if (t.name.empty() || t.songmid.empty())
                continue;
            tracks.push_back(std::move(t));
        }
    }
    return tracks;
}

PlaylistResult parseKuwoPlaylist(const std::string &body)
{
    PlaylistResult result;
    const auto doc = json::parse(body);
    if (!doc) {
        result.error = L"酷我歌单解析失败，检查链接是否公开歌单";
        return result;
    }
    // 两种形状：nplserver {title,total,musiclist:[...]} /
    // playListInfo {data:{name,total,musicList:[...]}}
    const json::Value *data = child(&*doc, L"data");
    const json::Value &root = data ? *data : *doc;
    result.name = strField(root, L"name");
    if (result.name.empty())
        result.name = strField(root, L"title");
    result.total = int(numField(root, L"total"));
    const json::Value *list = child(&root, L"musicList");
    if (!list)
        list = child(&root, L"musiclist");
    if (list) {
        for (const json::Value &item : list->asArray()) {
            OnlineTrack t;
            t.platform = "kw";
            t.name = strField(item, L"name");
            t.songmid = strField(item, L"rid");
            if (t.songmid.empty())
                t.songmid = strField(item, L"id");
            const std::size_t pos = t.songmid.rfind(L'_');
            if (pos != std::wstring::npos)
                t.songmid = t.songmid.substr(pos + 1);
            t.singer = strField(item, L"artist");
            t.albumName = strField(item, L"album");
            t.albumId = strField(item, L"albumid");
            if (t.albumId.empty())
                t.albumId = strField(item, L"albumId");
            const double dur = numField(item, L"duration");
            t.intervalSec = int(dur > 10000 ? dur / 1000.0 : dur);
            t.imgUrl = strField(item, L"pic");
            if (t.imgUrl.empty())
                t.imgUrl = strField(item, L"albumpic");
            if (t.imgUrl.rfind(L"http://", 0) == 0)
                t.imgUrl = L"https://" + t.imgUrl.substr(7);
            addKuwoMinfoQualities(
                t, strField(item, L"N_MINFO").empty()
                       ? strField(item, L"MINFO")
                       : strField(item, L"N_MINFO"));
            if (t.qualities.empty()) {
                // formats 形如 MP3H|MP3|FLAC（大小写不一）
                const std::wstring formats =
                    text::toLowerAscii(strField(item, L"formats"));
                if (formats.find(L"flac") != std::wstring::npos)
                    addQuality(t, "flac", std::wstring());
                if (formats.find(L"mp3h") != std::wstring::npos ||
                    formats.find(L"320") != std::wstring::npos)
                    addQuality(t, "320k", std::wstring());
                if (formats.find(L"mp3") != std::wstring::npos)
                    addQuality(t, "128k", std::wstring());
            }
            if (t.name.empty() || t.songmid.empty() || !allDigits(t.songmid))
                continue;
            sortQualities(t);
            buildMusicInfo(t);
            result.tracks.push_back(std::move(t));
        }
    }
    if (result.tracks.empty()) {
        result.error = L"酷我歌单里没有可导入的歌曲";
        return result;
    }
    result.ok = true;
    return result;
}

namespace {

// 分享短链兜底：抓页面（WinHTTP 跟随重定向）再按平台提取 ID
std::wstring playlistIdFromPage(const std::wstring &link,
                                const std::string &platform,
                                const std::wstring &referer)
{
    const HttpResponse page = httpRequest(text::trim(link), L"GET",
                                          std::string(), referer,
                                          8u << 20, nullptr);
    if (!page.ok)
        return std::wstring();
    const std::wstring body =
        text::utf8ToWide(std::string(page.body.begin(), page.body.end()));
    if (platform == "tx")
        return extractQqPlaylistId(body);
    // 页面里找 playlist?id= / pid= 等，复用链接识别（拼上域名标记）
    const std::wstring marked =
        (platform == "wy" ? std::wstring(L"163.com ") : std::wstring(L"kuwo.cn ")) +
        body;
    return parsePlaylistLink(marked).id;
}

PlaylistResult fetchQqPlaylistSync(const std::wstring &link,
                                   std::wstring id)
{
    PlaylistResult result;
    if (id.empty())
        id = playlistIdFromPage(link, "tx", L"https://y.qq.com/");
    if (id.empty()) {
        result.error = L"没认出QQ歌单链接，粘贴歌单分享链接";
        return result;
    }
    const HttpResponse resp = httpRequest(
        L"https://c.y.qq.com/qzone/fcg-bin/"
        L"fcg_ucc_getcdinfo_byids_cp.fcg?type=1&json=1&utf8=1&onlysong=0"
        L"&disstid=" +
            id + L"&format=json",
        L"GET", std::string(), L"https://y.qq.com/", 16u << 20, nullptr);
    if (!resp.ok) {
        result.error = L"QQ歌单拉取失败：" +
                       (resp.error.empty() ? L"网络错误" : resp.error);
    } else {
        result = parseQqPlaylist(
            std::string(resp.body.begin(), resp.body.end()));
    }
    return result;
}

PlaylistResult fetchNeteasePlaylistSync(const std::wstring &link,
                                        std::wstring id)
{
    PlaylistResult result;
    if (id.empty())
        id = playlistIdFromPage(link, "wy", L"https://music.163.com/");
    if (id.empty()) {
        result.error = L"没认出网易云歌单链接，粘贴歌单分享链接";
        return result;
    }
    const HttpResponse resp = httpRequest(
        L"https://music.163.com/api/v6/playlist/detail?id=" + id, L"GET",
        std::string(), L"https://music.163.com/", 16u << 20, nullptr);
    if (!resp.ok) {
        result.error = L"网易云歌单拉取失败：" +
                       (resp.error.empty() ? L"网络错误" : resp.error);
        return result;
    }
    result = parseNeteasePlaylist(
        std::string(resp.body.begin(), resp.body.end()));
    if (!result.ok ||
        result.allTrackIds.size() <= result.tracks.size())
        return result;
    // tracks 被接口截断：按 trackIds 分批拉歌曲详情补全（上限 5000 首）
    std::vector<OnlineTrack> full;
    const std::size_t totalIds =
        std::min<std::size_t>(result.allTrackIds.size(), 5000);
    for (std::size_t begin = 0; begin < totalIds; begin += 200) {
        std::wstring ids = L"[";
        const std::size_t end = std::min(begin + 200, totalIds);
        for (std::size_t i = begin; i < end; ++i) {
            if (i > begin)
                ids += L",";
            ids += result.allTrackIds[i];
        }
        ids += L"]";
        const HttpResponse detail = httpRequest(
            L"https://music.163.com/api/song/detail/?ids=" + urlEncode(ids),
            L"GET", std::string(), L"https://music.163.com/", 16u << 20,
            nullptr);
        if (!detail.ok)
            break;
        std::vector<OnlineTrack> batch = parseNeteaseSongDetail(
            std::string(detail.body.begin(), detail.body.end()));
        if (batch.empty())
            break;
        full.insert(full.end(), std::make_move_iterator(batch.begin()),
                    std::make_move_iterator(batch.end()));
    }
    if (full.size() > result.tracks.size())
        result.tracks = std::move(full);
    return result;
}

PlaylistResult fetchKuwoPlaylistSync(const std::wstring &link,
                                     std::wstring id)
{
    PlaylistResult result;
    if (id.empty())
        id = playlistIdFromPage(link, "kw", L"https://www.kuwo.cn/");
    if (id.empty()) {
        result.error = L"没认出酷我歌单链接，粘贴歌单分享链接";
        return result;
    }
    // nplserver 分页拉（每页 1000，上限 10 页）
    for (int pn = 0; pn < 10; ++pn) {
        const HttpResponse resp = httpRequest(
            L"http://nplserver.kuwo.cn/pl.svc?op=getlistinfo&pid=" + id +
                L"&pn=" + std::to_wstring(pn) +
                L"&rn=1000&encode=utf8&keyset=pl2012&identity=kuwo"
                L"&pcmp4=1&vipver=MUSIC_9.1.1.2_BCS2&newver=1",
            L"GET", std::string(), L"https://www.kuwo.cn/", 16u << 20,
            nullptr);
        if (!resp.ok)
            break;
        PlaylistResult page = parseKuwoPlaylist(
            std::string(resp.body.begin(), resp.body.end()));
        if (!page.ok)
            break;
        if (result.name.empty())
            result.name = page.name;
        result.total = page.total;
        const std::size_t got = page.tracks.size();
        result.tracks.insert(
            result.tracks.end(),
            std::make_move_iterator(page.tracks.begin()),
            std::make_move_iterator(page.tracks.end()));
        if (got == 0 ||
            (result.total > 0 &&
             int(result.tracks.size()) >= result.total))
            break;
    }
    if (!result.tracks.empty()) {
        result.ok = true;
        return result;
    }
    // 兜底：网页版 playListInfo
    const HttpResponse resp = httpRequest(
        L"https://www.kuwo.cn/api/www/playlist/playListInfo?pid=" + id +
            L"&pn=1&rn=1000&httpsStatus=1",
        L"GET", std::string(), L"https://www.kuwo.cn/", 16u << 20, nullptr);
    if (resp.ok)
        result = parseKuwoPlaylist(
            std::string(resp.body.begin(), resp.body.end()));
    if (!result.ok && result.error.empty())
        result.error = L"酷我歌单拉取失败，检查链接是否公开歌单";
    return result;
}

} // namespace

void fetchPlaylistAsync(const std::wstring &link,
                        std::function<void(PlaylistResult)> callback)
{
    std::thread([link, callback = std::move(callback)] {
        PlaylistResult result;
        const PlaylistRef ref = parsePlaylistLink(link);
        if (ref.platform == "tx")
            result = fetchQqPlaylistSync(link, ref.id);
        else if (ref.platform == "wy")
            result = fetchNeteasePlaylistSync(link, ref.id);
        else if (ref.platform == "kw")
            result = fetchKuwoPlaylistSync(link, ref.id);
        else
            result.error =
                L"没认出歌单链接，粘贴QQ音乐/网易云/酷我歌单分享链接";
        if (callback)
            callback(std::move(result));
    }).detach();
}

void fetchQqPlaylistAsync(const std::wstring &link,
                          std::function<void(PlaylistResult)> callback)
{
    fetchPlaylistAsync(link, std::move(callback));
}

SearchResult parseQqTopList(const std::string &body)
{
    SearchResult result;
    result.page = 1;
    const auto doc = json::parse(stripCallback(body));
    const json::Value *list = doc ? child(&*doc, L"songlist") : nullptr;
    if (list) {
        for (const json::Value &item : list->asArray()) {
            const json::Value *data = child(&item, L"data");
            if (!data)
                continue;
            OnlineTrack t;
            t.platform = "tx";
            t.name = strField(*data, L"songname");
            t.songmid = strField(*data, L"songmid");
            t.strMediaMid = strField(*data, L"strMediaMid");
            t.singer = joinNames(child(data, L"singer"));
            t.albumName = strField(*data, L"albumname");
            t.albumId = strField(*data, L"albummid");
            t.intervalSec = int(numField(*data, L"interval"));
            auto quality = [&](const wchar_t *key, const char *type) {
                const double size = numField(*data, key);
                if (size > 0)
                    addQuality(t, type, sizeText(size));
            };
            quality(L"sizeflac", "flac");
            quality(L"size320", "320k");
            quality(L"size128", "128k");
            if (!t.albumId.empty())
                t.imgUrl = L"https://y.gtimg.cn/music/photo_new/"
                           L"T002R300x300M000" +
                           t.albumId + L".jpg";
            if (t.name.empty() || t.songmid.empty())
                continue;
            sortQualities(t);
            buildMusicInfo(t);
            result.tracks.push_back(std::move(t));
            if (result.tracks.size() >= 50)
                break;
        }
    }
    result.total = int(result.tracks.size());
    result.ok = !result.tracks.empty();
    if (!result.ok)
        result.error = L"QQ音乐热歌榜拉取失败，稍后再试";
    return result;
}

void fetchTop50Async(const std::string &platform,
                     std::function<void(SearchResult)> callback)
{
    std::thread([platform, callback = std::move(callback)] {
        SearchResult result;
        result.page = 1;
        if (platform == "wy") {
            // 网易云热歌榜就是歌单 3778678，复用歌单拉取取前 50
            PlaylistResult pl =
                fetchNeteasePlaylistSync(L"", L"3778678");
            if (pl.ok) {
                result.tracks = std::move(pl.tracks);
                if (result.tracks.size() > 50)
                    result.tracks.resize(50);
                result.total = int(result.tracks.size());
                result.ok = !result.tracks.empty();
            }
            if (!result.ok)
                result.error = L"网易云热歌榜拉取失败，稍后再试";
        } else if (platform == "kw") {
            // 酷我热歌榜 bang id=16，musiclist 形状同酷我歌单
            const HttpResponse resp = httpRequest(
                L"http://kbangserver.kuwo.cn/ksong.s?from=pc&fmt=json"
                L"&pn=0&rn=50&type=bang&data=content&id=16",
                L"GET", std::string(), L"https://www.kuwo.cn/",
                8u << 20, nullptr);
            if (resp.ok) {
                PlaylistResult pl = parseKuwoPlaylist(
                    std::string(resp.body.begin(), resp.body.end()));
                if (pl.ok) {
                    result.tracks = std::move(pl.tracks);
                    if (result.tracks.size() > 50)
                        result.tracks.resize(50);
                    result.total = int(result.tracks.size());
                    result.ok = !result.tracks.empty();
                }
            }
            if (!result.ok)
                result.error = L"酷我热歌榜拉取失败，稍后再试";
        } else if (platform == "tx") {
            // QQ 巅峰榜·热歌 topid=26
            const HttpResponse resp = httpRequest(
                L"https://c.y.qq.com/v8/fcg-bin/fcg_v8_toplist_cp.fcg"
                L"?topid=26&platform=yqq.json&format=json",
                L"GET", std::string(), L"https://y.qq.com/", 8u << 20,
                nullptr);
            if (resp.ok)
                result = parseQqTopList(
                    std::string(resp.body.begin(), resp.body.end()));
            else
                result.error = L"QQ音乐热歌榜拉取失败，稍后再试";
        } else {
            result.error = L"未知平台";
        }
        if (callback)
            callback(std::move(result));
    }).detach();
}

void fetchBytesAsync(const std::wstring &url, std::size_t maxBytes,
                     std::function<void(bool, std::vector<std::uint8_t>,
                                        std::wstring)> callback)
{
    std::thread([url, maxBytes, callback = std::move(callback)] {
        const HttpResponse resp =
            httpRequest(url, L"GET", std::string(), std::wstring(), maxBytes,
                        nullptr);
        if (callback)
            callback(resp.ok, resp.body,
                     resp.ok ? std::wstring() : resp.error);
    }).detach();
}

std::wstring sanitizeFileName(const std::wstring &name)
{
    std::wstring out;
    for (wchar_t c : name) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
            c == L'"' || c == L'<' || c == L'>' || c == L'|' || c < 0x20)
            out.push_back(L'_');
        else
            out.push_back(c);
    }
    out = text::trim(out);
    while (!out.empty() && (out.back() == L'.' || out.back() == L' '))
        out.pop_back();
    if (out.size() > 120)
        out.resize(120);
    return out.empty() ? std::wstring(L"未知歌曲") : out;
}

std::wstring guessExtension(const std::wstring &url,
                            const std::wstring &contentType)
{
    std::wstring path = url;
    const std::size_t q = path.find(L'?');
    if (q != std::wstring::npos)
        path.resize(q);
    const std::wstring ext = text::extensionLower(path);
    static const wchar_t *kAudio[] = {L"mp3", L"flac", L"m4a", L"aac",
                                      L"ogg", L"wav",  L"opus", L"ape",
                                      L"wma", L"dsf",  L"dff"};
    for (const wchar_t *known : kAudio) {
        if (ext == known)
            return ext;
    }
    const std::wstring type = text::toLowerAscii(contentType);
    if (type.find(L"flac") != std::wstring::npos)
        return L"flac";
    if (type.find(L"mpeg") != std::wstring::npos ||
        type.find(L"mp3") != std::wstring::npos)
        return L"mp3";
    if (type.find(L"mp4") != std::wstring::npos ||
        type.find(L"m4a") != std::wstring::npos)
        return L"m4a";
    if (type.find(L"ogg") != std::wstring::npos)
        return L"ogg";
    if (type.find(L"aac") != std::wstring::npos)
        return L"aac";
    return std::wstring();
}

int flacBitDepthFromBytes(const std::uint8_t *data, std::size_t size)
{
    // fLaC + 首块头(4) + STREAMINFO(34)；位深-1 在 STREAMINFO 第 23..27 bit，
    // 即文件字节 20 的最低位 + 字节 21 的高 4 位。
    if (!data || size < 42 || std::memcmp(data, "fLaC", 4) != 0)
        return 0;
    if ((data[4] & 0x7F) != 0) // 首块必须是 STREAMINFO
        return 0;
    const int bpsMinus1 = ((data[20] & 0x01) << 4) | (data[21] >> 4);
    return bpsMinus1 + 1;
}

namespace {
int flacBitDepthOfFile(const std::wstring &path)
{
#ifdef _WIN32
    std::ifstream in(path, std::ios::binary);
#else
    std::ifstream in(text::wideToUtf8(path), std::ios::binary);
#endif
    std::uint8_t head[42] = {};
    if (!in.read(reinterpret_cast<char *>(head), sizeof(head)))
        return 0;
    return flacBitDepthFromBytes(head, sizeof(head));
}
} // namespace

DownloadResult downloadSync(
    const OnlineTrack &track, const std::wstring &url,
    const std::wstring &destDir,
    const std::function<void(std::int64_t, std::int64_t)> &progress)
{
DownloadResult result;
const std::wstring dir =
    destDir.empty() ? defaultDownloadDir() : destDir;
if (!text::ensureDir(dir)) {
    result.error = L"无法创建下载目录：" + dir;
    return result;
}
std::wstring ext = guessExtension(url, std::wstring());
if (ext.empty())
    ext = L"mp3"; // 内容类型在响应后才知道，先按 mp3 占位再修正
std::wstring base = sanitizeFileName(
    track.singer.empty() ? track.name
                         : track.singer + L" - " + track.name);
// 同名处理：加 (1)(2)…，不覆盖已有文件
auto uniquePath = [&](const std::wstring &extension) {
    std::wstring candidate =
        text::joinPath(dir, base + L"." + extension);
    for (int i = 1; text::fileExists(candidate); ++i) {
        candidate = text::joinPath(
            dir, base + L" (" + std::to_wstring(i) + L")." + extension);
    }
    return candidate;
};
std::wstring finalPath = uniquePath(ext);
const std::wstring partPath = finalPath + L".part";
#ifdef _WIN32
HANDLE file = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                          nullptr);
if (file == INVALID_HANDLE_VALUE) {
    result.error = L"无法创建文件：" + partPath;
    return result;
}
// 进度节流：WinHTTP 每块（可小至几 KB）都回调，若逐块
// PostMessage 到 UI 线程全窗重绘，下载时严重屏闪。只在
// 百分比变化时上报（全程至多 101 次）；总长未知时每
// 1MB 上报一次。
int lastPercent = -2;
std::int64_t lastReportBytes = 0;
const HttpResponse resp = httpRequest(
    url, L"GET", std::string(), std::wstring(), 0,
    [&](const std::uint8_t *data, std::size_t size,
        std::int64_t done, std::int64_t total) {
        DWORD written = 0;
        if (!WriteFile(file, data, DWORD(size), &written, nullptr) ||
            written != size)
            return false;
        if (progress) {
            const int percent =
                total > 0 ? int(done * 100 / total) : -1;
            const bool report =
                total > 0
                    ? percent != lastPercent
                    : done - lastReportBytes >= (1 << 20);
            if (report) {
                lastPercent = percent;
                lastReportBytes = done;
                progress(done, total);
            }
        }
        return true;
    });
CloseHandle(file);
if (!resp.ok) {
    DeleteFileW(partPath.c_str());
    result.error = L"下载失败：" +
                   (resp.error.empty() ? L"网络错误" : resp.error);
    return result;
}
// 扩展名按响应内容类型修正（直链无扩展名时）
const std::wstring realExt = guessExtension(url, resp.contentType);
if (!realExt.empty() && realExt != ext)
    finalPath = uniquePath(realExt);
if (!MoveFileExW(partPath.c_str(), finalPath.c_str(),
                 MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(partPath.c_str());
    result.error = L"下载文件保存失败";
    return result;
}
#else
(void)partPath;
result.error = L"当前平台不支持下载";
return result;
return;
#endif
// 写标签（含封面）：失败不影响下载成果
std::vector<std::uint8_t> cover;
if (!track.imgUrl.empty()) {
    const HttpResponse img = httpRequest(track.imgUrl, L"GET",
                                         std::string(), std::wstring(),
                                         4u << 20, nullptr);
    if (img.ok)
        cover = img.body;
}
writeTags(finalPath, track.name, track.singer, track.albumName, cover);
result.bitDepth = flacBitDepthOfFile(finalPath);
result.ok = true;
result.path = finalPath;
return result;
}

void downloadAsync(const OnlineTrack &track, const std::wstring &url,
                   const std::wstring &destDir,
                   std::function<void(std::int64_t, std::int64_t)> progress,
                   std::function<void(DownloadResult)> callback)
{
    std::thread([track, url, destDir, progress = std::move(progress),
                 callback = std::move(callback)] {
        DownloadResult result = downloadSync(track, url, destDir, progress);
        if (callback)
            callback(std::move(result));
    }).detach();
}

std::wstring findDownloadedFile(const OnlineTrack &track,
                                const std::wstring &destDir)
{
    const std::wstring dir =
        destDir.empty() ? defaultDownloadDir() : destDir;
    const std::wstring base = sanitizeFileName(
        track.singer.empty() ? track.name
                             : track.singer + L" - " + track.name);
    static const wchar_t *kExts[] = {L"flac", L"mp3", L"m4a", L"aac",
                                     L"ogg",  L"wav", L"opus", L"ape",
                                     L"wma",  L"dsf", L"dff"};
    for (const wchar_t *ext : kExts) {
        const std::wstring candidate =
            text::joinPath(dir, base + L"." + ext);
        if (text::fileExists(candidate))
            return candidate;
    }
    return std::wstring();
}

// ---------- 写标签 ----------
namespace {

void appendBe32(std::vector<std::uint8_t> &out, std::uint32_t v)
{
    out.push_back(std::uint8_t(v >> 24));
    out.push_back(std::uint8_t(v >> 16));
    out.push_back(std::uint8_t(v >> 8));
    out.push_back(std::uint8_t(v));
}
void appendLe32(std::vector<std::uint8_t> &out, std::uint32_t v)
{
    out.push_back(std::uint8_t(v));
    out.push_back(std::uint8_t(v >> 8));
    out.push_back(std::uint8_t(v >> 16));
    out.push_back(std::uint8_t(v >> 24));
}
bool isJpeg(const std::vector<std::uint8_t> &data)
{
    return data.size() > 2 && data[0] == 0xFF && data[1] == 0xD8;
}
bool isPng(const std::vector<std::uint8_t> &data)
{
    return data.size() > 4 && data[0] == 0x89 && data[1] == 'P' &&
           data[2] == 'N' && data[3] == 'G';
}

bool writeMp3Tags(const std::wstring &path, const std::wstring &title,
                  const std::wstring &artist, const std::wstring &album,
                  const std::vector<std::uint8_t> &cover)
{
    std::vector<std::uint8_t> data;
    if (!text::readFileBytes(path, data) || data.size() < 10)
        return false;
    std::size_t audioBegin = 0;
    if (data[0] == 'I' && data[1] == 'D' && data[2] == '3') {
        const std::size_t tagSize = (std::size_t(data[6] & 0x7F) << 21) |
                                    (std::size_t(data[7] & 0x7F) << 14) |
                                    (std::size_t(data[8] & 0x7F) << 7) |
                                    std::size_t(data[9] & 0x7F);
        audioBegin = std::min(data.size(), 10 + tagSize);
    }
    std::vector<std::uint8_t> frames;
    auto textFrame = [&](const char *id, const std::wstring &value) {
        if (value.empty())
            return;
        std::vector<std::uint8_t> payload;
        payload.push_back(1); // UTF-16LE with BOM
        payload.push_back(0xFF);
        payload.push_back(0xFE);
        for (wchar_t c : value) {
            payload.push_back(std::uint8_t(c & 0xFF));
            payload.push_back(std::uint8_t((c >> 8) & 0xFF));
        }
        frames.insert(frames.end(), id, id + 4);
        appendBe32(frames, std::uint32_t(payload.size()));
        frames.push_back(0);
        frames.push_back(0);
        frames.insert(frames.end(), payload.begin(), payload.end());
    };
    textFrame("TIT2", title);
    textFrame("TPE1", artist);
    textFrame("TALB", album);
    if (isJpeg(cover) || isPng(cover)) {
        std::vector<std::uint8_t> payload;
        payload.push_back(0); // Latin-1
        const std::string mime = isJpeg(cover) ? "image/jpeg" : "image/png";
        payload.insert(payload.end(), mime.begin(), mime.end());
        payload.push_back(0);
        payload.push_back(3); // front cover
        payload.push_back(0); // empty description
        payload.insert(payload.end(), cover.begin(), cover.end());
        frames.insert(frames.end(), {'A', 'P', 'I', 'C'});
        appendBe32(frames, std::uint32_t(payload.size()));
        frames.push_back(0);
        frames.push_back(0);
        frames.insert(frames.end(), payload.begin(), payload.end());
    }
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'I', 'D', '3', 3, 0, 0});
    const std::size_t size = frames.size();
    out.push_back(std::uint8_t((size >> 21) & 0x7F));
    out.push_back(std::uint8_t((size >> 14) & 0x7F));
    out.push_back(std::uint8_t((size >> 7) & 0x7F));
    out.push_back(std::uint8_t(size & 0x7F));
    out.insert(out.end(), frames.begin(), frames.end());
    out.insert(out.end(), data.begin() + audioBegin, data.end());
    return text::writeFileBytes(path, out);
}

bool writeFlacTags(const std::wstring &path, const std::wstring &title,
                   const std::wstring &artist, const std::wstring &album,
                   const std::vector<std::uint8_t> &cover)
{
    std::vector<std::uint8_t> data;
    if (!text::readFileBytes(path, data) || data.size() < 8 ||
        std::memcmp(data.data(), "fLaC", 4) != 0)
        return false;
    struct Block {
        std::uint8_t type;
        std::vector<std::uint8_t> payload;
    };
    std::vector<Block> blocks;
    std::size_t pos = 4;
    bool last = false;
    while (!last && pos + 4 <= data.size()) {
        last = (data[pos] & 0x80) != 0;
        const std::uint8_t type = data[pos] & 0x7F;
        const std::size_t len = (std::size_t(data[pos + 1]) << 16) |
                                (std::size_t(data[pos + 2]) << 8) |
                                std::size_t(data[pos + 3]);
        if (pos + 4 + len > data.size())
            return false;
        if (type != 4 && type != 6) // 丢弃旧注释/封面块
            blocks.push_back(
                {type, std::vector<std::uint8_t>(data.begin() + pos + 4,
                                                 data.begin() + pos + 4 + len)});
        pos += 4 + len;
    }
    if (blocks.empty() || blocks[0].type != 0)
        return false;
    // Vorbis Comment
    std::vector<std::uint8_t> comment;
    const std::string vendor = "JT Player";
    appendLe32(comment, std::uint32_t(vendor.size()));
    comment.insert(comment.end(), vendor.begin(), vendor.end());
    std::vector<std::string> fields;
    auto field = [&](const char *key, const std::wstring &value) {
        if (!value.empty())
            fields.push_back(std::string(key) + "=" +
                             text::wideToUtf8(value));
    };
    field("TITLE", title);
    field("ARTIST", artist);
    field("ALBUM", album);
    appendLe32(comment, std::uint32_t(fields.size()));
    for (const std::string &f : fields) {
        appendLe32(comment, std::uint32_t(f.size()));
        comment.insert(comment.end(), f.begin(), f.end());
    }
    blocks.insert(blocks.begin() + 1, {4, comment});
    if (isJpeg(cover) || isPng(cover)) {
        std::vector<std::uint8_t> picture;
        appendBe32(picture, 3); // front cover
        const std::string mime = isJpeg(cover) ? "image/jpeg" : "image/png";
        appendBe32(picture, std::uint32_t(mime.size()));
        picture.insert(picture.end(), mime.begin(), mime.end());
        appendBe32(picture, 0); // description
        appendBe32(picture, 0); // width
        appendBe32(picture, 0); // height
        appendBe32(picture, 0); // depth
        appendBe32(picture, 0); // colors
        appendBe32(picture, std::uint32_t(cover.size()));
        picture.insert(picture.end(), cover.begin(), cover.end());
        blocks.insert(blocks.begin() + 2, {6, picture});
    }
    std::vector<std::uint8_t> out = {'f', 'L', 'a', 'C'};
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const bool isLast = i + 1 == blocks.size();
        out.push_back(std::uint8_t((isLast ? 0x80 : 0) | blocks[i].type));
        const std::size_t len = blocks[i].payload.size();
        out.push_back(std::uint8_t(len >> 16));
        out.push_back(std::uint8_t(len >> 8));
        out.push_back(std::uint8_t(len));
        out.insert(out.end(), blocks[i].payload.begin(),
                   blocks[i].payload.end());
    }
    out.insert(out.end(), data.begin() + pos, data.end());
    return text::writeFileBytes(path, out);
}

} // namespace

bool writeTags(const std::wstring &path, const std::wstring &title,
               const std::wstring &artist, const std::wstring &album,
               const std::vector<std::uint8_t> &cover)
{
    const std::wstring ext = text::extensionLower(path);
    if (ext == L"mp3")
        return writeMp3Tags(path, title, artist, album, cover);
    if (ext == L"flac")
        return writeFlacTags(path, title, artist, album, cover);
    return false;
}

} // namespace online
