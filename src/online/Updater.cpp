#include "online/Updater.h"

#include <algorithm>
#include <cstring>
#include <thread>

#include "platform/Json.h"
#include "platform/Text.h"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

namespace updater {
namespace {

// ---------------------------------------------------------------------------
// 版本比较
// ---------------------------------------------------------------------------
std::vector<long long> versionParts(const std::wstring &version)
{
    std::wstring s = text::trim(version);
    if (!s.empty() && (s[0] == L'v' || s[0] == L'V'))
        s.erase(s.begin());
    const std::size_t dash = s.find(L'-');
    if (dash != std::wstring::npos)
        s.resize(dash); // 预发布后缀不参与比较
    std::vector<long long> parts;
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t dot = s.find(L'.', pos);
        const std::wstring seg =
            s.substr(pos, dot == std::wstring::npos ? std::wstring::npos
                                                    : dot - pos);
        long long value = 0;
        bool any = false;
        for (wchar_t c : seg) {
            if (c < L'0' || c > L'9')
                break;
            value = value * 10 + (c - L'0');
            any = true;
        }
        parts.push_back(any ? value : 0);
        if (dot == std::wstring::npos)
            break;
        pos = dot + 1;
    }
    return parts;
}

std::wstring normalizeVersion(const std::wstring &version)
{
    std::wstring s = text::trim(version);
    if (!s.empty() && (s[0] == L'v' || s[0] == L'V'))
        s.erase(s.begin());
    return s;
}

} // namespace

int compareVersions(const std::wstring &a, const std::wstring &b)
{
    const std::vector<long long> pa = versionParts(a);
    const std::vector<long long> pb = versionParts(b);
    const std::size_t n = std::max(pa.size(), pb.size());
    for (std::size_t i = 0; i < n; ++i) {
        const long long va = i < pa.size() ? pa[i] : 0;
        const long long vb = i < pb.size() ? pb[i] : 0;
        if (va != vb)
            return va < vb ? -1 : 1;
    }
    return 0;
}

ReleaseInfo parseLatestRelease(const std::string &bodyUtf8,
                               const std::wstring &currentVersion)
{
    ReleaseInfo info;
    const auto doc = json::parse(bodyUtf8);
    if (!doc || !doc->isObject()) {
        info.message = L"更新信息解析失败";
        return info;
    }
    const json::Value *tag = doc->find(L"tag_name");
    if (!tag || tag->asString().empty()) {
        info.message = L"更新信息缺少版本号";
        return info;
    }
    info.tag = tag->asString();
    info.version = normalizeVersion(info.tag);
    info.ok = true;
    if (compareVersions(info.version, currentVersion) <= 0) {
        info.message = L"已是最新版本（v" + normalizeVersion(currentVersion) +
                       L"）";
        return info;
    }
    // 找更新包资产：优先 x64 名，其次旧名，再任意 .zip
    const json::Value *assets = doc->find(L"assets");
    const json::Value *legacy = nullptr;
    const json::Value *fallback = nullptr;
    const json::Value *chosen = nullptr;
    if (assets && assets->isArray()) {
        for (const json::Value &asset : assets->asArray()) {
            const json::Value *name = asset.find(L"name");
            const json::Value *url = asset.find(L"browser_download_url");
            if (!name || !url || url->asString().empty())
                continue;
            if (name->asString() == assetName()) {
                chosen = &asset;
                break;
            }
            if (!legacy && name->asString() == legacyAssetName())
                legacy = &asset;
            if (!fallback &&
                text::extensionLower(name->asString()) == L"zip")
                fallback = &asset;
        }
    }
    if (!chosen)
        chosen = legacy ? legacy : fallback;
    if (!chosen) {
        info.message = L"发现新版 v" + info.version +
                       L"，但 Release 里没有更新包，请到仓库手动下载";
        return info;
    }
    info.assetUrl = chosen->find(L"browser_download_url")->asString();
    const json::Value *size = chosen->find(L"size");
    info.assetSize = size ? std::int64_t(size->asNumber()) : 0;
    info.hasUpdate = true;
    info.message = L"发现新版 v" + info.version;
    return info;
}

namespace {

// ---------------------------------------------------------------------------
// CRC32（zip 校验）
// ---------------------------------------------------------------------------
const std::uint32_t *crcTable()
{
    static std::uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    return table;
}

// ---------------------------------------------------------------------------
// inflate（裸 deflate，puff 思路，与 SourceEngine 同源实现，
// 上限按 zip 条目声明的解压大小放宽，avcodec.dll 解压后约 93MB）
// ---------------------------------------------------------------------------
struct BitReader {
    const std::uint8_t *data;
    std::size_t len;
    std::size_t pos = 0;
    std::uint32_t bitbuf = 0;
    int bitcnt = 0;
    bool ok = true;

    int bits(int need)
    {
        while (bitcnt < need) {
            if (pos >= len) {
                ok = false;
                return 0;
            }
            bitbuf |= std::uint32_t(data[pos++]) << bitcnt;
            bitcnt += 8;
        }
        const int v = int(bitbuf & ((1u << need) - 1u));
        bitbuf >>= need;
        bitcnt -= need;
        return v;
    }
    void alignByte()
    {
        const int drop = bitcnt % 8;
        bitbuf >>= drop;
        bitcnt -= drop;
    }
    int nextByte()
    {
        if (bitcnt >= 8) {
            const int v = int(bitbuf & 0xFF);
            bitbuf >>= 8;
            bitcnt -= 8;
            return v;
        }
        if (pos >= len) {
            ok = false;
            return 0;
        }
        return data[pos++];
    }
};

struct Huffman {
    std::uint16_t counts[16] = {};
    std::vector<std::uint16_t> symbols;

    bool build(const std::uint8_t *lengths, int n)
    {
        for (int i = 0; i < 16; ++i)
            counts[i] = 0;
        for (int i = 0; i < n; ++i)
            counts[lengths[i]]++;
        if (counts[0] == n)
            return false;
        int left = 1;
        for (int len = 1; len < 16; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0)
                return false;
        }
        std::uint16_t offsets[16] = {};
        offsets[1] = 0;
        for (int len = 1; len < 15; ++len)
            offsets[len + 1] = offsets[len] + counts[len];
        symbols.assign(std::size_t(n - counts[0]), 0);
        for (int i = 0; i < n; ++i)
            if (lengths[i] != 0)
                symbols[offsets[lengths[i]]++] = std::uint16_t(i);
        return true;
    }

    int decode(BitReader &br) const
    {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len) {
            code |= br.bits(1);
            if (!br.ok)
                return -1;
            const int count = counts[len];
            if (code - first < count)
                return symbols[std::size_t(index + (code - first))];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        return -1;
    }
};

bool inflateBlock(BitReader &br, const Huffman &lit, const Huffman &dist,
                  std::vector<std::uint8_t> &out, std::size_t maxOut)
{
    static const int kLenBase[] = {3,  4,  5,  6,  7,   8,   9,   10, 11,
                                   13, 15, 17, 19, 23,  27,  31,  35, 43,
                                   51, 59, 67, 83, 99,  115, 131, 163, 195,
                                   227, 258};
    static const int kLenExtra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                    1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                    4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int kDistBase[] = {1,    2,    3,    4,    5,    7,
                                    9,    13,   17,   25,   33,   49,
                                    65,   97,   129,  193,  257,  385,
                                    513,  769,  1025, 1537, 2049, 3073,
                                    4097, 6145, 8193, 12289, 16385, 24577};
    static const int kDistExtra[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3,
                                     4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
                                     9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        const int sym = lit.decode(br);
        if (sym < 0)
            return false;
        if (sym == 256)
            return true;
        if (sym < 256) {
            out.push_back(std::uint8_t(sym));
        } else {
            const int idx = sym - 257;
            if (idx >= 29)
                return false;
            const int length = kLenBase[idx] + br.bits(kLenExtra[idx]);
            const int dsym = dist.decode(br);
            if (dsym < 0 || dsym >= 30 || !br.ok)
                return false;
            const int distance = kDistBase[dsym] + br.bits(kDistExtra[dsym]);
            if (!br.ok || distance > int(out.size()))
                return false;
            std::size_t from = out.size() - std::size_t(distance);
            for (int i = 0; i < length; ++i)
                out.push_back(out[from++]);
        }
        if (out.size() > maxOut)
            return false; // 超出声明大小：损坏或解压炸弹
    }
}

bool rawInflate(const std::uint8_t *data, std::size_t len,
                std::vector<std::uint8_t> &out, std::size_t maxOut)
{
    out.clear();
    BitReader br{data, len};
    for (;;) {
        const int bfinal = br.bits(1);
        const int btype = br.bits(2);
        if (!br.ok)
            return false;
        if (btype == 0) {
            br.alignByte();
            const int lenLo = br.nextByte(), lenHi = br.nextByte();
            const int nlenLo = br.nextByte(), nlenHi = br.nextByte();
            const int blockLen = lenLo | (lenHi << 8);
            if (!br.ok || ((nlenLo | (nlenHi << 8)) != (blockLen ^ 0xFFFF)))
                return false;
            for (int i = 0; i < blockLen; ++i)
                out.push_back(std::uint8_t(br.nextByte()));
            if (!br.ok || out.size() > maxOut)
                return false;
        } else if (btype == 1 || btype == 2) {
            Huffman lit, dist;
            if (btype == 1) {
                std::uint8_t litLen[288], distLen[32];
                for (int i = 0; i < 144; ++i)
                    litLen[i] = 8;
                for (int i = 144; i < 256; ++i)
                    litLen[i] = 9;
                for (int i = 256; i < 280; ++i)
                    litLen[i] = 7;
                for (int i = 280; i < 288; ++i)
                    litLen[i] = 8;
                for (int i = 0; i < 32; ++i)
                    distLen[i] = 5;
                if (!lit.build(litLen, 288) || !dist.build(distLen, 32))
                    return false;
            } else {
                const int hlit = br.bits(5) + 257;
                const int hdist = br.bits(5) + 1;
                const int hclen = br.bits(4) + 4;
                static const int kOrder[] = {16, 17, 18, 0, 8, 7, 9, 6,
                                             10, 5, 11, 4, 12, 3, 13, 2,
                                             14, 1, 15};
                std::uint8_t codeLen[19] = {};
                for (int i = 0; i < hclen; ++i)
                    codeLen[kOrder[i]] = std::uint8_t(br.bits(3));
                Huffman codeHuff;
                if (!br.ok || !codeHuff.build(codeLen, 19))
                    return false;
                std::uint8_t lengths[288 + 32] = {};
                const int total = hlit + hdist;
                int i = 0;
                while (i < total) {
                    const int sym = codeHuff.decode(br);
                    if (sym < 0)
                        return false;
                    if (sym < 16) {
                        lengths[i++] = std::uint8_t(sym);
                    } else if (sym == 16) {
                        if (i == 0)
                            return false;
                        const int repeat = 3 + br.bits(2);
                        for (int k = 0; k < repeat && i < total; ++k) {
                            lengths[i] = lengths[i - 1];
                            ++i;
                        }
                    } else if (sym == 17) {
                        i = std::min(total, i + 3 + br.bits(3));
                    } else {
                        i = std::min(total, i + 11 + br.bits(7));
                    }
                }
                if (!br.ok || !lit.build(lengths, hlit) ||
                    !dist.build(lengths + hlit, hdist))
                    return false;
            }
            if (!inflateBlock(br, lit, dist, out, maxOut))
                return false;
        } else {
            return false;
        }
        if (bfinal)
            return true;
    }
}

std::uint16_t read16(const std::uint8_t *p)
{
    return std::uint16_t(p[0] | (p[1] << 8));
}
std::uint32_t read32(const std::uint8_t *p)
{
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
           (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

// zip 条目名安全检查：拒绝绝对路径/盘符/.. 穿越，统一成 '/' 相对路径
bool safeEntryPath(const std::wstring &name, std::wstring &out)
{
    std::wstring s = name;
    for (wchar_t &c : s) {
        if (c == L'\\')
            c = L'/';
    }
    if (s.empty() || s[0] == L'/' ||
        (s.size() >= 2 && s[1] == L':'))
        return false;
    std::size_t pos = 0;
    while (pos < s.size()) {
        const std::size_t slash = s.find(L'/', pos);
        const std::wstring seg =
            s.substr(pos, slash == std::wstring::npos ? std::wstring::npos
                                                      : slash - pos);
        if (seg == L"..")
            return false;
        if (slash == std::wstring::npos)
            break;
        pos = slash + 1;
    }
    out = s;
    return true;
}

} // namespace

std::uint32_t crc32(const std::uint8_t *data, std::size_t len)
{
    const std::uint32_t *table = crcTable();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

namespace {

// data 只需包含 PE 头与节表；fileSize 是文件真实大小，用于查截断。
bool isX64PeImageSized(const std::uint8_t *data, std::size_t len,
                       std::uint64_t fileSize)
{
    if (!data || len < 0x40 || fileSize < len || data[0] != 'M' ||
        data[1] != 'Z')
        return false;
    const std::uint32_t peOff = read32(data + 0x3C);
    // PE 签名(4) + COFF 头(20) 必须完整落在已读范围内
    if (peOff > len || len - peOff < 24)
        return false;
    const std::uint8_t *pe = data + peOff;
    if (read32(pe) != 0x00004550u) // "PE\0\0"
        return false;
    if (read16(pe + 4) != 0x8664) // IMAGE_FILE_MACHINE_AMD64
        return false;
    const std::uint16_t sectionCount = read16(pe + 6);
    const std::uint16_t optionalSize = read16(pe + 20);
    if (sectionCount == 0 || sectionCount > 96 || optionalSize < 2)
        return false;
    const std::size_t optionalOff = std::size_t(peOff) + 24;
    if (optionalOff > len || len - optionalOff < optionalSize ||
        read16(data + optionalOff) != 0x20B) // PE32+
        return false;
    const std::size_t sectionOff = optionalOff + optionalSize;
    const std::size_t sectionBytes = std::size_t(sectionCount) * 40;
    if (sectionOff > len || len - sectionOff < sectionBytes)
        return false;
    for (std::uint16_t i = 0; i < sectionCount; ++i) {
        const std::uint8_t *section = data + sectionOff + std::size_t(i) * 40;
        const std::uint32_t rawSize = read32(section + 16);
        const std::uint32_t rawOff = read32(section + 20);
        if (rawSize == 0)
            continue;
        if (rawOff == 0 || std::uint64_t(rawOff) + rawSize > fileSize)
            return false; // 文件被截断/写坏
    }
    return true;
}

} // namespace

bool isX64PeImage(const std::uint8_t *data, std::size_t len)
{
    return isX64PeImageSized(data, len, len);
}

bool isX64PeFile(const std::wstring &path)
{
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size = {};
    std::vector<std::uint8_t> head;
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0;
    if (ok) {
        // PE 头 + 节表远小于 1MB；只读头部，避免整份读入大 DLL。
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::int64_t>(size.QuadPart, 1024 * 1024));
        head.resize(want);
        DWORD got = 0;
        ok = ReadFile(file, head.data(), DWORD(want), &got, nullptr) &&
             got == want;
    }
    CloseHandle(file);
    return ok && isX64PeImageSized(head.data(), head.size(),
                                   std::uint64_t(size.QuadPart));
#else
    (void)path;
    return false;
#endif
}

bool extractZip(const std::vector<std::uint8_t> &zip,
                const std::wstring &destDir, std::wstring &error)
{
    const std::size_t n = zip.size();
    if (n < 22) {
        error = L"更新包损坏（太小）";
        return false;
    }
    // 找 End Of Central Directory（尾部最多 64KB 注释）
    std::size_t eocd = std::wstring::npos;
    const std::size_t scan = std::min<std::size_t>(n, 22 + 65536);
    for (std::size_t i = n - 22 + 1; i-- > n - scan;) {
        if (read32(&zip[i]) == 0x06054b50u) {
            eocd = i;
            break;
        }
        if (i == 0)
            break;
    }
    if (eocd == std::wstring::npos) {
        error = L"更新包损坏（找不到目录）";
        return false;
    }
    const int entryCount = read16(&zip[eocd + 10]);
    const std::uint32_t cdSize = read32(&zip[eocd + 12]);
    const std::uint32_t cdOffset = read32(&zip[eocd + 16]);
    if (entryCount == 0xFFFF || cdSize == 0xFFFFFFFFu ||
        cdOffset == 0xFFFFFFFFu) {
        error = L"更新包为 zip64 格式，暂不支持";
        return false;
    }
    if (entryCount <= 0 || entryCount > 512 ||
        std::size_t(cdOffset) + cdSize > n) {
        error = L"更新包损坏（目录异常）";
        return false;
    }
    if (!text::ensureDir(destDir)) {
        error = L"无法创建临时目录";
        return false;
    }
    std::size_t p = cdOffset;
    std::uint64_t totalOut = 0;
    for (int i = 0; i < entryCount; ++i) {
        if (p + 46 > n || read32(&zip[p]) != 0x02014b50u) {
            error = L"更新包损坏（目录条目异常）";
            return false;
        }
        const int method = read16(&zip[p + 10]);
        const std::uint32_t crc = read32(&zip[p + 16]);
        const std::uint32_t compSize = read32(&zip[p + 20]);
        const std::uint32_t rawSize = read32(&zip[p + 24]);
        const int nameLen = read16(&zip[p + 28]);
        const int extraLen = read16(&zip[p + 30]);
        const int commentLen = read16(&zip[p + 32]);
        const std::uint32_t localOffset = read32(&zip[p + 42]);
        if (compSize == 0xFFFFFFFFu || rawSize == 0xFFFFFFFFu ||
            localOffset == 0xFFFFFFFFu) {
            error = L"更新包为 zip64 格式，暂不支持";
            return false;
        }
        if (p + 46 + nameLen + extraLen + commentLen > n) {
            error = L"更新包损坏（条目名越界）";
            return false;
        }
        const std::string nameUtf8(
            reinterpret_cast<const char *>(&zip[p + 46]),
            std::size_t(nameLen));
        p += 46 + nameLen + extraLen + commentLen;
        std::wstring rel;
        if (!safeEntryPath(text::utf8ToWide(nameUtf8), rel)) {
            error = L"更新包含非法路径，已中止";
            return false;
        }
        if (!rel.empty() && rel.back() == L'/')
            continue; // 目录条目，写文件时自动建
        totalOut += rawSize;
        if (totalOut > 1024ull * 1024 * 1024) {
            error = L"更新包解压后过大，已中止";
            return false;
        }
        // 本地头定位数据区
        if (std::size_t(localOffset) + 30 > n ||
            read32(&zip[localOffset]) != 0x04034b50u) {
            error = L"更新包损坏（本地头异常）";
            return false;
        }
        const int localNameLen = read16(&zip[localOffset + 26]);
        const int localExtraLen = read16(&zip[localOffset + 28]);
        if (std::size_t(localOffset) + 30 + localNameLen > n ||
            std::string(reinterpret_cast<const char *>(
                            &zip[localOffset + 30]),
                        std::size_t(localNameLen)) != nameUtf8) {
            error = L"更新包损坏（本地头条目名不一致）";
            return false;
        }
        const std::size_t dataPos =
            std::size_t(localOffset) + 30 + localNameLen + localExtraLen;
        if (dataPos + compSize > n) {
            error = L"更新包损坏（数据越界）";
            return false;
        }
        std::vector<std::uint8_t> raw;
        if (method == 0) {
            raw.assign(zip.begin() + std::ptrdiff_t(dataPos),
                       zip.begin() + std::ptrdiff_t(dataPos + compSize));
        } else if (method == 8) {
            if (!rawInflate(&zip[dataPos], compSize, raw, rawSize)) {
                error = L"更新包解压失败：" + rel;
                return false;
            }
        } else {
            error = L"更新包压缩方式不支持：" + rel;
            return false;
        }
        if (raw.size() != rawSize ||
            crc32(raw.data(), raw.size()) != crc) {
            error = L"更新包校验失败：" + rel;
            return false;
        }
        if (!text::writeFileBytes(text::joinPath(destDir, rel), raw)) {
            error = L"写入临时文件失败：" + rel;
            return false;
        }
    }
    return true;
}

namespace {

// ---------------------------------------------------------------------------
// WinHTTP 请求（重定向默认跟随：Release 资产直链会跳到
// release-assets.githubusercontent.com）。sink 非空时流式回调。
// ---------------------------------------------------------------------------
struct HttpResult {
    bool ok = false;
    int status = 0;
    std::vector<std::uint8_t> body;
    std::wstring error;
};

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

HttpResult httpGet(const std::wstring &url, std::size_t maxBytes,
                   const std::function<bool(const std::uint8_t *, std::size_t,
                                            std::int64_t, std::int64_t)> &sink)
{
    HttpResult resp;
    URL_COMPONENTSW parts = {};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256] = {};
    wchar_t path[8192] = {};
    wchar_t extra[8192] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 8192;
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = 8192;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) {
        resp.error = L"下载链接格式不正确";
        return resp;
    }
    const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    std::wstring pathAndQuery(path, parts.dwUrlPathLength);
    pathAndQuery.append(extra, parts.dwExtraInfoLength);
    if (pathAndQuery.empty())
        pathAndQuery = L"/";

    WinHttpHandle session;
    session.h = WinHttpOpen(L"JT Player Updater",
                            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        resp.error = L"网络初始化失败";
        return resp;
    }
    WinHttpHandle connect;
    connect.h = WinHttpConnect(session.h, host, parts.nPort, 0);
    if (!connect) {
        resp.error = L"无法连接更新服务器";
        return resp;
    }
    WinHttpHandle request;
    request.h = WinHttpOpenRequest(connect.h, L"GET", pathAndQuery.c_str(),
                                   nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   secure ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        resp.error = L"网络请求创建失败";
        return resp;
    }
    // 下载大包：接收超时放宽到 60 秒（慢网不误杀）
    WinHttpSetTimeouts(request.h, 10000, 10000, 30000, 60000);
    const wchar_t *headers =
        L"Accept: application/vnd.github+json\r\n"
        L"X-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(request.h, headers, DWORD(-1),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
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
        if (!WinHttpReadData(request.h, chunk.data(), want, &read) ||
            read == 0) {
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
                resp.error = L"写入临时文件失败";
                return resp;
            }
        } else {
            resp.body.insert(resp.body.end(), chunk.data(),
                             chunk.data() + read);
        }
    }
    resp.ok = status >= 200 && status < 300;
    if (!resp.ok && resp.error.empty())
        resp.error = L"更新服务器返回 " + std::to_wstring(status);
    return resp;
}
#else
HttpResult httpGet(const std::wstring &, std::size_t,
                   const std::function<bool(const std::uint8_t *, std::size_t,
                                            std::int64_t, std::int64_t)> &)
{
    HttpResult resp;
    resp.error = L"当前平台不支持在线更新";
    return resp;
}
#endif

std::wstring tempStageDir()
{
#ifdef _WIN32
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, buf);
    std::wstring base = n > 0 ? std::wstring(buf) : std::wstring(L"C:\\Temp\\");
    return text::joinPath(
        base, L"JTPlayer-update-" +
                  std::to_wstring(GetCurrentProcessId()) + L"-" +
                  std::to_wstring(GetTickCount64()));
#else
    return L"/tmp/JTPlayer-update";
#endif
}

} // namespace

void checkAsync(const std::wstring &currentVersion, Channel channel,
                std::function<void(ReleaseInfo)> callback)
{
    std::thread([currentVersion, channel, callback = std::move(callback)] {
        ReleaseInfo info;
        const HttpResult resp =
            httpGet(latestReleaseApiUrl(channel), 4u << 20, nullptr);
        if (!resp.ok) {
            info.message =
                resp.status == 404
                    ? L"尚无正式 Release，暂无更新（当前 v" +
                          normalizeVersion(currentVersion) + L"）"
                    : L"检查更新失败：" + resp.error;
        } else {
            info = parseLatestRelease(
                std::string(resp.body.begin(), resp.body.end()),
                currentVersion);
        }
        if (callback)
            callback(std::move(info));
    }).detach();
}

void downloadAndStageAsync(
    const ReleaseInfo &release,
    std::function<void(std::int64_t, std::int64_t)> progress,
    std::function<void(StageResult)> callback)
{
    std::thread([release, progress = std::move(progress),
                 callback = std::move(callback)] {
        StageResult result;
        const std::wstring stageDir = tempStageDir();
        const std::wstring zipPath =
            text::joinPath(stageDir, L"update.zip");
        const std::wstring partPath = zipPath + L".part";
        const std::wstring extractDir =
            text::joinPath(stageDir, L"files");
        auto finish = [&] {
            if (callback)
                callback(result);
        };
        if (!text::ensureDir(stageDir)) {
            result.message = L"无法创建临时目录";
            finish();
            return;
        }
        // 流式下载到 .part，完整后改名（断网不留半截包冒充完整）
#ifdef _WIN32
        HANDLE file = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0,
                                  nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            result.message = L"无法创建临时文件";
            finish();
            return;
        }
        std::int64_t written = 0;
        int lastPercent = -2; // 进度节流，同歌曲下载（防屏闪）
        const HttpResult resp = httpGet(
            release.assetUrl, 512u << 20,
            [&](const std::uint8_t *data, std::size_t len,
                std::int64_t done, std::int64_t total) {
                DWORD wrote = 0;
                if (!WriteFile(file, data, DWORD(len), &wrote, nullptr) ||
                    wrote != len)
                    return false;
                written += len;
                if (progress) {
                    const std::int64_t effTotal =
                        total > 0 ? total : release.assetSize;
                    const int percent =
                        effTotal > 0 ? int(done * 100 / effTotal) : -1;
                    if (percent != lastPercent) {
                        lastPercent = percent;
                        progress(done, effTotal);
                    }
                }
                return true;
            });
        CloseHandle(file);
        if (!resp.ok) {
            DeleteFileW(partPath.c_str());
            result.message = L"更新包下载失败：" + resp.error;
            finish();
            return;
        }
        if (release.assetSize > 0 && written != release.assetSize) {
            DeleteFileW(partPath.c_str());
            result.message = L"更新包大小不符，已中止（现有版本不受影响）";
            finish();
            return;
        }
        if (!MoveFileExW(partPath.c_str(), zipPath.c_str(),
                         MOVEFILE_REPLACE_EXISTING)) {
            result.message = L"临时文件改名失败";
            finish();
            return;
        }
#else
        (void)partPath;
        result.message = L"当前平台不支持在线更新";
        finish();
        return;
#endif
        std::vector<std::uint8_t> zip;
        if (!text::readFileBytes(zipPath, zip)) {
            result.message = L"读取更新包失败";
            finish();
            return;
        }
        std::wstring error;
        if (!extractZip(zip, extractDir, error)) {
            result.message = error + L"（现有版本不受影响）";
            finish();
            return;
        }
        // 完整性：必须含 x64 主程序，且 PE 节数据未被截断
        if (!isX64PeFile(text::joinPath(extractDir, L"JTPlayer.exe"))) {
            result.message = L"更新包主程序损坏或架构不符，已中止";
            finish();
            return;
        }
        result.ok = true;
        result.stagedDir = extractDir;
        result.message = L"更新包下载完成";
        finish();
    }).detach();
}

namespace {

#ifdef _WIN32
// 递归列出目录下全部文件（相对路径，'/' 分隔）
void listFilesRecursive(const std::wstring &root, const std::wstring &rel,
                        std::vector<std::wstring> &out)
{
    const std::wstring dir =
        rel.empty() ? root : text::joinPath(root, rel);
    WIN32_FIND_DATAW findData = {};
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE)
        return;
    do {
        const std::wstring name(findData.cFileName);
        if (name == L"." || name == L"..")
            continue;
        const std::wstring childRel =
            rel.empty() ? name : rel + L"/" + name;
        if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            listFilesRecursive(root, childRel, out);
        else
            out.push_back(childRel);
    } while (FindNextFileW(find, &findData));
    FindClose(find);
}

bool isPeRelPath(const std::wstring &rel)
{
    const std::wstring ext = text::extensionLower(rel);
    return ext == L"exe" || ext == L"dll";
}

// 流式算文件大小 + CRC32（avcodec 约 93MB，不整份读入内存）
bool fileSizeCrc(const std::wstring &path, std::uint64_t &size,
                 std::uint32_t &crc)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    const std::uint32_t *table = crcTable();
    std::vector<std::uint8_t> buf(1024 * 1024);
    size = 0;
    crc = 0xFFFFFFFFu;
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file, buf.data(), DWORD(buf.size()), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0)
            break;
        size += got;
        for (DWORD i = 0; i < got; ++i)
            crc = table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    }
    CloseHandle(file);
    crc ^= 0xFFFFFFFFu;
    return ok;
}

bool sameFileContent(const std::wstring &a, const std::wstring &b)
{
    std::uint64_t sizeA = 0, sizeB = 0;
    std::uint32_t crcA = 0, crcB = 0;
    return fileSizeCrc(a, sizeA, crcA) && fileSizeCrc(b, sizeB, crcB) &&
           sizeA == sizeB && crcA == crcB;
}

void cleanupOldInDir(const std::wstring &dir)
{
    WIN32_FIND_DATAW findData = {};
    HANDLE find = FindFirstFileW((dir + L"\\*.old").c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!(findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            DeleteFileW(
                text::joinPath(dir, findData.cFileName).c_str());
    } while (FindNextFileW(find, &findData));
    FindClose(find);
}
#endif

} // namespace

bool applyStagedUpdate(const std::wstring &stagedDir,
                       const std::wstring &exeDir, std::wstring &error)
{
#ifdef _WIN32
    std::vector<std::wstring> files;
    listFilesRecursive(stagedDir, L"", files);
    if (files.empty()) {
        error = L"暂存目录为空";
        return false;
    }
    // 主程序最后替换：中途失败时旧 exe 仍在原地
    std::sort(files.begin(), files.end(),
              [](const std::wstring &a, const std::wstring &b) {
                  const bool aExe = text::toLowerAscii(a) == L"jtplayer.exe";
                  const bool bExe = text::toLowerAscii(b) == L"jtplayer.exe";
                  if (aExe != bExe)
                      return bExe;
                  return a < b;
              });
    // 动现有安装前先验暂存包：exe/DLL 必须全是完整 x64 PE，
    // 架构混杂或截断的包直接中止，旧版本原样保留。
    for (const std::wstring &rel : files) {
        if (isPeRelPath(rel) &&
            !isX64PeFile(text::joinPath(stagedDir, rel))) {
            error = L"更新包文件损坏或架构不符：" + rel + L"（已中止）";
            return false;
        }
    }
    struct Done {
        std::wstring dest;
        std::wstring backup; // 空 = 原本不存在
    };
    std::vector<Done> done;
    auto rollback = [&] {
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            DeleteFileW(it->dest.c_str());
            if (!it->backup.empty())
                MoveFileExW(it->backup.c_str(), it->dest.c_str(),
                            MOVEFILE_REPLACE_EXISTING);
        }
    };
    for (const std::wstring &rel : files) {
        const std::wstring src = text::joinPath(stagedDir, rel);
        const std::wstring dest = text::joinPath(exeDir, rel);
        const std::wstring parent = text::dirName(dest);
        if (!parent.empty() && !text::ensureDir(parent)) {
            error = L"无法创建目录：" + parent;
            rollback();
            return false;
        }
        Done entry;
        entry.dest = dest;
        if (text::fileExists(dest)) {
            entry.backup = dest + L".old";
            DeleteFileW(entry.backup.c_str()); // 上次遗留先清
            // 运行中 exe/已加载 DLL 改名允许，覆盖不允许，故先改名
            if (!MoveFileExW(dest.c_str(), entry.backup.c_str(),
                             MOVEFILE_REPLACE_EXISTING)) {
                error = L"无法备份旧文件：" + rel +
                        L"（程序目录可能无写权限）";
                rollback();
                return false;
            }
        }
        if (!CopyFileW(src.c_str(), dest.c_str(), FALSE)) {
            error = L"替换文件失败：" + rel;
            // 本文件备份先还原，再回滚之前的
            if (!entry.backup.empty())
                MoveFileExW(entry.backup.c_str(), dest.c_str(),
                            MOVEFILE_REPLACE_EXISTING);
            rollback();
            return false;
        }
        // CopyFile 返回成功不等于落盘内容完整（杀软/磁盘异常可截断，
        // 截断的 avcodec 会在下次启动报 0xc000007b）。逐文件比大小+CRC，
        // exe/DLL 再验 x64 PE；不符就删坏文件、还原备份并整体回滚。
        if (!sameFileContent(src, dest) ||
            (isPeRelPath(rel) && !isX64PeFile(dest))) {
            error = L"替换后校验失败：" + rel + L"（已回滚旧版本）";
            DeleteFileW(dest.c_str());
            if (!entry.backup.empty())
                MoveFileExW(entry.backup.c_str(), dest.c_str(),
                            MOVEFILE_REPLACE_EXISTING);
            rollback();
            return false;
        }
        done.push_back(std::move(entry));
    }
    // 成功：尽力删备份（锁定的留待新版启动清理）
    for (const Done &entry : done) {
        if (!entry.backup.empty())
            DeleteFileW(entry.backup.c_str());
    }
    return true;
#else
    (void)stagedDir;
    (void)exeDir;
    error = L"当前平台不支持在线更新";
    return false;
#endif
}

void cleanupOldFiles(const std::wstring &exeDir)
{
#ifdef _WIN32
    if (exeDir.empty())
        return;
    cleanupOldInDir(exeDir);
    cleanupOldInDir(text::joinPath(exeDir, L"skins"));
#else
    (void)exeDir;
#endif
}

} // namespace updater
