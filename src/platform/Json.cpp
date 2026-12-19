#include "platform/Json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "platform/Text.h"

#if defined(__has_include) && __has_include(<charconv>) \
    && defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
#include <charconv>
#define JT_HAVE_TO_CHARS 1
#endif

namespace json {
namespace {

constexpr int kMaxDepth = 512;

struct Parser {
    const char *p;
    const char *end;
    const char *begin;
    std::string *error = nullptr;

    bool fail(const char *msg)
    {
        if (error && error->empty())
            *error = "offset " + std::to_string(std::size_t(p - begin))
                + ": " + msg;
        return false;
    }
    void skipWs()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n'
                           || *p == '\r'))
            ++p;
    }
    bool consume(char c)
    {
        if (p < end && *p == c) {
            ++p;
            return true;
        }
        return false;
    }
    bool consumeLit(const char *lit)
    {
        const std::size_t n = std::char_traits<char>::length(lit);
        if (std::size_t(end - p) >= n
            && std::char_traits<char>::compare(p, lit, n) == 0) {
            p += n;
            return true;
        }
        return false;
    }

    bool parseValue(Value &out, int depth)
    {
        if (depth > kMaxDepth)
            return fail("nesting too deep");
        skipWs();
        if (p >= end)
            return fail("unexpected end");
        switch (*p) {
        case 'n':
            if (!consumeLit("null"))
                return fail("bad literal");
            out = Value::null();
            return true;
        case 't':
            if (!consumeLit("true"))
                return fail("bad literal");
            out = Value::boolean(true);
            return true;
        case 'f':
            if (!consumeLit("false"))
                return fail("bad literal");
            out = Value::boolean(false);
            return true;
        case '"': {
            std::wstring s;
            if (!parseString(s))
                return false;
            out = Value::string(std::move(s));
            return true;
        }
        case '[': {
            ++p;
            Value::Array arr;
            skipWs();
            if (consume(']')) {
                out = Value::array(std::move(arr));
                return true;
            }
            for (;;) {
                Value elem;
                if (!parseValue(elem, depth + 1))
                    return false;
                arr.push_back(std::move(elem));
                skipWs();
                if (consume(']'))
                    break;
                if (!consume(','))
                    return fail("expected ',' or ']'");
            }
            out = Value::array(std::move(arr));
            return true;
        }
        case '{': {
            ++p;
            Value obj = Value::object();
            skipWs();
            if (consume('}')) {
                out = std::move(obj);
                return true;
            }
            for (;;) {
                skipWs();
                if (p >= end || *p != '"')
                    return fail("expected object key");
                std::wstring key;
                if (!parseString(key))
                    return false;
                skipWs();
                if (!consume(':'))
                    return fail("expected ':'");
                Value elem;
                if (!parseValue(elem, depth + 1))
                    return false;
                obj.set(key, std::move(elem)); // 重复 key 覆盖
                skipWs();
                if (consume('}'))
                    break;
                if (!consume(','))
                    return fail("expected ',' or '}'");
            }
            out = std::move(obj);
            return true;
        }
        default:
            return parseNumber(out);
        }
    }

    bool parseHex4(std::uint32_t &cp)
    {
        if (end - p < 4)
            return fail("bad \\u escape");
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = *p++;
            cp <<= 4;
            if (c >= '0' && c <= '9')
                cp |= std::uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f')
                cp |= std::uint32_t(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                cp |= std::uint32_t(c - 'A' + 10);
            else
                return fail("bad \\u escape");
        }
        return true;
    }

    static void appendCp(std::wstring &out, std::uint32_t cp)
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

    // p 指向开引号
    bool parseString(std::wstring &out)
    {
        ++p; // "
        out.clear();
        std::string raw; // 未转义的 UTF-8 片段，攒批解码
        auto flushRaw = [&]() -> bool {
            if (raw.empty())
                return true;
            std::wstring w;
            if (!text::tryUtf8ToWide(raw, w))
                return fail("invalid utf-8 in string");
            out += w;
            raw.clear();
            return true;
        };
        for (;;) {
            if (p >= end)
                return fail("unterminated string");
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c == '"') {
                ++p;
                return flushRaw();
            }
            if (c < 0x20)
                return fail("control char in string");
            if (c != '\\') {
                raw.push_back(char(c));
                ++p;
                continue;
            }
            if (!flushRaw())
                return false;
            ++p; // backslash
            if (p >= end)
                return fail("unterminated escape");
            const char e = *p++;
            switch (e) {
            case '"': out.push_back(L'"'); break;
            case '\\': out.push_back(L'\\'); break;
            case '/': out.push_back(L'/'); break;
            case 'b': out.push_back(L'\b'); break;
            case 'f': out.push_back(L'\f'); break;
            case 'n': out.push_back(L'\n'); break;
            case 'r': out.push_back(L'\r'); break;
            case 't': out.push_back(L'\t'); break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!parseHex4(cp))
                    return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    // 高代理：尝试吃低代理 \uDC00-\uDFFF
                    if (end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        const char *save = p;
                        p += 2;
                        std::uint32_t lo = 0;
                        if (parseHex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10)
                                + (lo - 0xDC00);
                        } else {
                            p = save; // 不是低代理，回退，孤立高代理 -> FFFD
                            cp = 0xFFFD;
                        }
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD; // 孤立低代理
                }
                appendCp(out, cp);
                break;
            }
            default:
                return fail("bad escape");
            }
        }
    }

    bool parseNumber(Value &out)
    {
        const char *start = p;
        if (p < end && *p == '-')
            ++p;
        if (p >= end)
            return fail("bad number");
        if (*p == '0') {
            ++p;
        } else if (*p >= '1' && *p <= '9') {
            while (p < end && *p >= '0' && *p <= '9')
                ++p;
        } else {
            return fail("bad number");
        }
        if (p < end && *p == '.') {
            ++p;
            if (p >= end || *p < '0' || *p > '9')
                return fail("bad number fraction");
            while (p < end && *p >= '0' && *p <= '9')
                ++p;
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            ++p;
            if (p < end && (*p == '+' || *p == '-'))
                ++p;
            if (p >= end || *p < '0' || *p > '9')
                return fail("bad number exponent");
            while (p < end && *p >= '0' && *p <= '9')
                ++p;
        }
        const std::string num(start, std::size_t(p - start));
        out = Value::number(std::strtod(num.c_str(), nullptr));
        return true;
    }
};

std::string formatNumber(double v)
{
    if (!std::isfinite(v))
        return "null";
    if (v == 0.0)
        return "0"; // 含 -0.0，Qt 输出 0
    // 整数值且在精确整数范围内：不带小数（对齐 QJsonDocument）
    if (v == std::trunc(v) && std::fabs(v) <= 9007199254740991.0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld",
                      static_cast<long long>(v));
        return buf;
    }
#ifdef JT_HAVE_TO_CHARS
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    if (res.ec == std::errc())
        return std::string(buf, res.ptr);
#endif
    // 兜底：找能精确往返的最短 %.*g
    for (int prec = 1; prec <= 17; ++prec) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.*g", prec, v);
        if (std::strtod(buf, nullptr) == v)
            return buf;
    }
    char buf2[64];
    std::snprintf(buf2, sizeof(buf2), "%.17g", v);
    return buf2;
}

void writeString(const std::wstring &s, std::string &out)
{
    out.push_back('"');
    // 逐码点转义后整体转 UTF-8：先在 wstring 层处理转义字符
    std::wstring esc;
    esc.reserve(s.size());
    for (wchar_t c : s) {
        switch (c) {
        case L'"': esc += L"\\\""; break;
        case L'\\': esc += L"\\\\"; break;
        case L'\b': esc += L"\\b"; break;
        case L'\f': esc += L"\\f"; break;
        case L'\n': esc += L"\\n"; break;
        case L'\r': esc += L"\\r"; break;
        case L'\t': esc += L"\\t"; break;
        default:
            if (c < 0x20) {
                wchar_t buf[8];
                std::swprintf(buf, sizeof(buf) / sizeof(wchar_t),
                              L"\\u%04x", unsigned(c));
                esc += buf;
            } else {
                esc.push_back(c);
            }
            break;
        }
    }
    out += text::wideToUtf8(esc);
    out.push_back('"');
}

void writeValue(const Value &v, std::string &out, int indent, bool compact)
{
    const std::string pad(std::size_t(indent) * 4, ' ');
    const std::string padIn(std::size_t(indent + 1) * 4, ' ');
    switch (v.type()) {
    case Value::Type::Null:
        out += "null";
        break;
    case Value::Type::Bool:
        out += v.asBool() ? "true" : "false";
        break;
    case Value::Type::Number:
        out += formatNumber(v.asNumber());
        break;
    case Value::Type::String:
        writeString(v.asString(), out);
        break;
    case Value::Type::Array: {
        const Value::Array &arr = v.asArray();
        if (arr.empty()) {
            out += "[]";
            break;
        }
        out.push_back('[');
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i > 0)
                out.push_back(',');
            if (!compact)
                out += "\n" + padIn;
            writeValue(arr[i], out, indent + 1, compact);
        }
        if (!compact)
            out += "\n" + pad;
        out.push_back(']');
        break;
    }
    case Value::Type::Object: {
        const Value::Object &obj = v.asObject();
        if (obj.empty()) {
            out += "{}";
            break;
        }
        out.push_back('{');
        for (std::size_t i = 0; i < obj.size(); ++i) {
            if (i > 0)
                out.push_back(',');
            if (!compact)
                out += "\n" + padIn;
            writeString(obj[i].first, out);
            out += compact ? ":" : ": ";
            writeValue(obj[i].second, out, indent + 1, compact);
        }
        if (!compact)
            out += "\n" + pad;
        out.push_back('}');
        break;
    }
    }
}

} // namespace

const Value *Value::find(const std::wstring &key) const
{
    if (m_type != Type::Object)
        return nullptr;
    for (const auto &kv : m_object) {
        if (kv.first == key)
            return &kv.second;
    }
    return nullptr;
}

Value *Value::find(const std::wstring &key)
{
    if (m_type != Type::Object)
        return nullptr;
    for (auto &kv : m_object) {
        if (kv.first == key)
            return &kv.second;
    }
    return nullptr;
}

void Value::set(const std::wstring &key, Value v)
{
    if (m_type != Type::Object) {
        m_type = Type::Object;
        m_object.clear();
    }
    for (auto &kv : m_object) {
        if (kv.first == key) {
            kv.second = std::move(v);
            return;
        }
    }
    m_object.emplace_back(key, std::move(v));
}

void Value::push(Value v)
{
    if (m_type != Type::Array) {
        m_type = Type::Array;
        m_array.clear();
    }
    m_array.push_back(std::move(v));
}

std::optional<Value> parse(const std::string &utf8, std::string *error)
{
    Parser parser{utf8.data(), utf8.data() + utf8.size(), utf8.data(),
                  error};
    // 容忍 UTF-8 BOM
    if (utf8.size() >= 3
        && static_cast<unsigned char>(utf8[0]) == 0xEF
        && static_cast<unsigned char>(utf8[1]) == 0xBB
        && static_cast<unsigned char>(utf8[2]) == 0xBF)
        parser.p += 3;
    Value out;
    if (!parser.parseValue(out, 0))
        return std::nullopt;
    parser.skipWs();
    if (parser.p != parser.end) {
        parser.fail("trailing content");
        return std::nullopt;
    }
    return out;
}

std::optional<Value> parse(const std::string &utf8)
{
    return parse(utf8, nullptr);
}

std::string stringify(const Value &v)
{
    std::string out;
    writeValue(v, out, 0, false);
    out.push_back('\n'); // QJsonDocument::toJson(Indented) 末尾带换行
    return out;
}

std::string stringifyCompact(const Value &v)
{
    std::string out;
    writeValue(v, out, 0, true);
    return out;
}

} // namespace json
