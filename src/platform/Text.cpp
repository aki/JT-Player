#include "platform/Text.h"

#include <cwctype>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h> // SHGetKnownFolderPath / FOLDERID_RoamingAppData
#else
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__has_include)
#if __has_include(<iconv.h>)
#include <iconv.h>
#define JT_HAVE_ICONV 1
#endif
#endif
#endif

namespace text {
namespace {

bool isSep(wchar_t c) { return c == L'/' || c == L'\\'; }

// 把一个 Unicode 码点追加到 wstring（wchar_t 2 字节时拆代理对）。
void appendCodePoint(std::wstring &out, std::uint32_t cp)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        cp = 0xFFFD;
    if (sizeof(wchar_t) == 2 && cp >= 0x10000) {
        cp -= 0x10000;
        out.push_back(wchar_t(0xD800 + (cp >> 10)));
        out.push_back(wchar_t(0xDC00 + (cp & 0x3FF)));
    } else {
        out.push_back(wchar_t(cp));
    }
}

#ifndef _WIN32
// 手写严格 UTF-8 解码（Linux 单测路径；Windows 走 MultiByteToWideChar）。
bool decodeUtf8(const std::string &in, std::wstring &out)
{
    out.clear();
    const auto *p = reinterpret_cast<const unsigned char *>(in.data());
    const std::size_t n = in.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else return false;
        if (i + len > n)
            return false;
        for (std::size_t k = 1; k < len; ++k) {
            const unsigned char cc = p[i + k];
            if ((cc & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // 过长编码 / 代理项 / 超范围一律非法
        static const std::uint32_t kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < kMin[len] || cp > 0x10FFFF
            || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        appendCodePoint(out, cp);
        i += len;
    }
    return true;
}
#endif // !_WIN32

bool isSpace(wchar_t c)
{
    // 对齐 QChar::isSpace 的常用集
    if (c == L' ' || (c >= L'\t' && c <= L'\r'))
        return true;
    switch (std::uint32_t(c)) {
    case 0x00A0: case 0x1680: case 0x2000: case 0x2001: case 0x2002:
    case 0x2003: case 0x2004: case 0x2005: case 0x2006: case 0x2007:
    case 0x2008: case 0x2009: case 0x200A: case 0x2028: case 0x2029:
    case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
        return true;
    default:
        return false;
    }
}

} // namespace

bool tryUtf8ToWide(const std::string &utf8, std::wstring &out)
{
    out.clear();
    if (utf8.empty())
        return true;
#ifdef _WIN32
    const int need = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()),
        nullptr, 0);
    if (need <= 0)
        return false;
    out.resize(std::size_t(need));
    const int got = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()),
        &out[0], need);
    if (got != need) {
        out.clear();
        return false;
    }
    return true;
#else
    if (!decodeUtf8(utf8, out)) {
        out.clear();
        return false;
    }
    return true;
#endif
}

std::wstring utf8ToWide(const std::string &utf8)
{
    std::wstring out;
    tryUtf8ToWide(utf8, out);
    return out;
}

std::string wideToUtf8(const std::wstring &wide)
{
    if (wide.empty())
        return std::string();
#ifdef _WIN32
    const int need = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), int(wide.size()), nullptr, 0, nullptr,
        nullptr);
    if (need <= 0)
        return std::string();
    std::string out(std::size_t(need), '\0');
    const int got = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), int(wide.size()), &out[0], need, nullptr,
        nullptr);
    if (got != need)
        return std::string();
    return out;
#else
    std::string out;
    for (std::size_t i = 0; i < wide.size(); ++i) {
        std::uint32_t cp = std::uint32_t(wide[i]);
        if (sizeof(wchar_t) == 2 && cp >= 0xD800 && cp <= 0xDBFF
            && i + 1 < wide.size()) {
            const std::uint32_t lo = std::uint32_t(wide[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            cp = 0xFFFD;
        if (cp < 0x80) {
            out.push_back(char(cp));
        } else if (cp < 0x800) {
            out.push_back(char(0xC0 | (cp >> 6)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(char(0xE0 | (cp >> 12)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(char(0xF0 | (cp >> 18)));
            out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        }
    }
    return out;
#endif
}

std::wstring gbkToWide(const std::string &gbk)
{
    if (gbk.empty())
        return std::wstring();
#ifdef _WIN32
    // CP936 即简体中文 GBK；不带 MB_ERR_INVALID_CHARS，非法字节系统替换，
    // 对齐 Qt fromLocal8Bit 在中文 Windows 上的宽容行为。
    const int need = MultiByteToWideChar(
        936, 0, gbk.data(), int(gbk.size()), nullptr, 0);
    if (need <= 0)
        return std::wstring();
    std::wstring out(std::size_t(need), L'\0');
    const int got = MultiByteToWideChar(
        936, 0, gbk.data(), int(gbk.size()), &out[0], need);
    out.resize(got > 0 ? std::size_t(got) : 0);
    return out;
#elif defined(JT_HAVE_ICONV)
    iconv_t cd = iconv_open("WCHAR_T", "GBK");
    if (cd == reinterpret_cast<iconv_t>(-1))
        return std::wstring();
    std::wstring out;
    std::string in = gbk;
    char *inPtr = &in[0];
    std::size_t inLeft = in.size();
    wchar_t buf[512];
    while (inLeft > 0) {
        char *outPtr = reinterpret_cast<char *>(buf);
        std::size_t outLeft = sizeof(buf);
        const std::size_t rc = iconv(cd, &inPtr, &inLeft, &outPtr, &outLeft);
        out.append(buf, (sizeof(buf) - outLeft) / sizeof(wchar_t));
        if (rc != std::size_t(-1))
            break;
        if (errno == E2BIG)
            continue;
        // 非法/截断字节：跳过一字节放 U+FFFD，继续
        appendCodePoint(out, 0xFFFD);
        if (inLeft > 0) {
            ++inPtr;
            --inLeft;
        }
        iconv(cd, nullptr, nullptr, nullptr, nullptr);
    }
    iconv_close(cd);
    return out;
#else
    // 无 iconv 的简化实现：按 Latin-1 拓宽（仅保编译，内容不保证）
    std::wstring out;
    for (unsigned char c : gbk)
        out.push_back(wchar_t(c));
    return out;
#endif
}

std::wstring trim(const std::wstring &s)
{
    std::size_t b = 0, e = s.size();
    while (b < e && isSpace(s[b]))
        ++b;
    while (e > b && isSpace(s[e - 1]))
        --e;
    return s.substr(b, e - b);
}

std::wstring toLowerAscii(const std::wstring &s)
{
    std::wstring out = s;
    for (wchar_t &c : out) {
        if (c >= L'A' && c <= L'Z')
            c = wchar_t(c - L'A' + L'a');
    }
    return out;
}

std::wstring toLower(const std::wstring &s)
{
    std::wstring out = s;
    for (wchar_t &c : out)
        c = wchar_t(std::towlower(std::wint_t(c)));
    return out;
}

std::wstring fileName(const std::wstring &path)
{
    std::size_t end = path.size();
    while (end > 0 && isSep(path[end - 1]))
        --end;
    std::size_t begin = end;
    while (begin > 0 && !isSep(path[begin - 1]))
        --begin;
    return path.substr(begin, end - begin);
}

std::wstring dirName(const std::wstring &path)
{
    std::size_t end = path.size();
    while (end > 0 && isSep(path[end - 1]))
        --end;
    std::size_t i = end;
    while (i > 0 && !isSep(path[i - 1]))
        --i;
    if (i == 0)
        return std::wstring();
    // i-1 是分隔符位置；目录部分去掉尾部分隔符（根 "/" 保留）
    std::size_t dirEnd = i - 1;
    while (dirEnd > 1 && isSep(path[dirEnd - 1]))
        --dirEnd;
    if (dirEnd == 0)
        return L"/"; // "/a.mp3" 的父目录是根
    return path.substr(0, dirEnd);
}

std::wstring baseName(const std::wstring &path)
{
    const std::wstring name = fileName(path);
    const std::size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos)
        return name;
    return name.substr(0, dot);
}

std::wstring extensionLower(const std::wstring &path)
{
    const std::wstring name = fileName(path);
    const std::size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos || dot + 1 >= name.size())
        return std::wstring();
    return toLowerAscii(name.substr(dot + 1));
}

std::wstring joinPath(const std::wstring &dir, const std::wstring &name)
{
    if (dir.empty())
        return name;
    if (name.empty())
        return dir;
    if (isSep(dir.back()))
        return dir + name;
    return dir + L"/" + name;
}

std::wstring cleanPath(const std::wstring &path)
{
    if (path.empty())
        return path;
    std::wstring p = path;
    for (wchar_t &c : p) {
        if (c == L'\\')
            c = L'/';
    }
    // 前缀：UNC "//server/share"、盘符 "C:"、根 "/"
    std::wstring prefix;
    std::size_t pos = 0;
    bool absolute = false;
    if (p.size() >= 2 && p[0] == L'/' && p[1] == L'/') {
        prefix = L"//";
        pos = 2;
        absolute = true;
    } else if (p.size() >= 2 && p[1] == L':'
               && ((p[0] >= L'A' && p[0] <= L'Z')
                   || (p[0] >= L'a' && p[0] <= L'z'))) {
        prefix = p.substr(0, 2);
        pos = 2;
        if (pos < p.size() && p[pos] == L'/') {
            prefix += L'/';
            absolute = true;
        }
    } else if (p[0] == L'/') {
        prefix = L"/";
        pos = 1;
        absolute = true;
    }

    std::vector<std::wstring> parts;
    std::size_t i = pos;
    while (i <= p.size()) {
        std::size_t j = p.find(L'/', i);
        if (j == std::wstring::npos)
            j = p.size();
        const std::wstring seg = p.substr(i, j - i);
        if (seg == L"..") {
            if (!parts.empty() && parts.back() != L"..")
                parts.pop_back();
            else if (!absolute)
                parts.push_back(seg);
        } else if (!seg.empty() && seg != L".") {
            parts.push_back(seg);
        }
        if (j == p.size())
            break;
        i = j + 1;
    }

    std::wstring out = prefix;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k > 0)
            out += L'/';
        // 前缀直接接第一段："/a"、"//server"、"C:/a"、"C:a"（盘符相对保留）
        out += parts[k];
    }
    if (out.empty())
        return L"."; // QDir::cleanPath("") 之外，如 "." -> "."
    return out;
}

std::wstring appDataDir()
{
    // 与 Qt 版一致：<Roaming>/JT Player/JT Player（org 与 app 同名双层）
#ifdef _WIN32
    std::wstring base;
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr,
                                       &known))
        && known) {
        base = known;
        CoTaskMemFree(known);
    }
    if (base.empty()) {
        wchar_t buf[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
            base.assign(buf, n);
    }
    if (base.empty())
        base = L".";
    for (wchar_t &c : base) {
        if (c == L'\\')
            c = L'/';
    }
    return base + L"/JT Player/JT Player";
#else
    std::string base;
    if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        base = xdg;
    else if (const char *home = std::getenv("HOME"); home && *home)
        base = std::string(home) + "/.local/share";
    else
        base = ".";
    return utf8ToWide(base) + L"/JT Player/JT Player";
#endif
}

bool readFileBytes(const std::wstring &path, std::vector<std::uint8_t> &out)
{
    out.clear();
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0)
        out.resize(std::size_t(size.QuadPart));
    std::size_t total = 0;
    for (;;) {
        if (total == out.size())
            out.resize(out.empty() ? 65536 : out.size() * 2);
        DWORD got = 0;
        const DWORD want = DWORD(out.size() - total);
        if (!ReadFile(h, out.data() + total, want, &got, nullptr)) {
            CloseHandle(h);
            out.clear();
            return false;
        }
        if (got == 0)
            break;
        total += got;
    }
    CloseHandle(h);
    out.resize(total);
    return true;
#else
    std::FILE *f = std::fopen(wideToUtf8(path).c_str(), "rb");
    if (!f)
        return false;
    std::uint8_t buf[65536];
    for (;;) {
        const std::size_t got = std::fread(buf, 1, sizeof(buf), f);
        if (got > 0)
            out.insert(out.end(), buf, buf + got);
        if (got < sizeof(buf)) {
            const bool ok = std::feof(f) != 0;
            std::fclose(f);
            if (!ok)
                out.clear();
            return ok;
        }
    }
#endif
}

bool writeFileBytes(const std::wstring &path,
                    const std::vector<std::uint8_t> &data)
{
    const std::wstring dir = dirName(path);
    if (!dir.empty() && !ensureDir(dir))
        return false;
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    std::size_t total = 0;
    while (total < data.size()) {
        DWORD written = 0;
        const DWORD want = DWORD(data.size() - total);
        if (!WriteFile(h, data.data() + total, want, &written, nullptr)
            || written == 0) {
            CloseHandle(h);
            return false;
        }
        total += written;
    }
    CloseHandle(h);
    return true;
#else
    std::FILE *f = std::fopen(wideToUtf8(path).c_str(), "wb");
    if (!f)
        return false;
    const bool ok = data.empty()
        || std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
#endif
}

bool writeFileBytes(const std::wstring &path, const std::string &data)
{
    return writeFileBytes(
        path, std::vector<std::uint8_t>(data.begin(), data.end()));
}

bool fileExists(const std::wstring &path)
{
#ifdef _WIN32
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st {};
    return ::stat(wideToUtf8(path).c_str(), &st) == 0;
#endif
}

bool isDirectory(const std::wstring &path)
{
#ifdef _WIN32
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES
        && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st {};
    return ::stat(wideToUtf8(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool ensureDir(const std::wstring &dir)
{
    if (dir.empty() || dir == L".")
        return true;
    if (isDirectory(dir))
        return true;
    // 逐级建：先父目录再本级（根/盘符/UNC 前缀不建）
    const std::wstring parent = dirName(dir);
    if (!parent.empty() && parent != dir && !ensureDir(parent))
        return false;
#ifdef _WIN32
    if (CreateDirectoryW(dir.c_str(), nullptr))
        return true;
    return GetLastError() == ERROR_ALREADY_EXISTS && isDirectory(dir);
#else
    if (::mkdir(wideToUtf8(dir).c_str(), 0777) == 0)
        return true;
    return errno == EEXIST && isDirectory(dir);
#endif
}

} // namespace text
