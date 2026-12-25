#include "online/SourceEngine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <utility>

#include "platform/Text.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")
#endif
#endif

#include "quickjs.h"

namespace online {
namespace {

// ---------------------------------------------------------------------------
// 编码小工具
// ---------------------------------------------------------------------------

const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const uint8_t *data, size_t len)
{
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        const size_t remain = std::min<size_t>(3, len - i);
        uint32_t v = uint32_t(data[i]) << 16;
        if (remain > 1)
            v |= uint32_t(data[i + 1]) << 8;
        if (remain > 2)
            v |= data[i + 2];
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(remain > 1 ? kB64[(v >> 6) & 63] : '=');
        out.push_back(remain > 2 ? kB64[v & 63] : '=');
    }
    return out;
}

std::string base64Encode(const std::vector<uint8_t> &data)
{
    return base64Encode(data.data(), data.size());
}

bool base64Decode(const std::string &text, std::vector<uint8_t> &out)
{
    out.clear();
    int table[256];
    for (int i = 0; i < 256; ++i)
        table[i] = -1;
    for (int i = 0; i < 64; ++i)
        table[static_cast<unsigned char>(kB64[i])] = i;
    uint32_t acc = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t')
            continue;
        const int v = table[static_cast<unsigned char>(c)];
        if (v < 0)
            return false;
        acc = (acc << 6) | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t((acc >> bits) & 0xFF));
        }
    }
    return true;
}

std::string hexEncode(const uint8_t *data, size_t len)
{
    static const char *kHex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

bool hexDecode(const std::string &text, std::vector<uint8_t> &out)
{
    out.clear();
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    std::string clean;
    for (char c : text)
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t')
            clean.push_back(c);
    if (clean.size() % 2 != 0)
        return false;
    for (size_t i = 0; i < clean.size(); i += 2) {
        const int hi = val(clean[i]);
        const int lo = val(clean[i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out.push_back(uint8_t((hi << 4) | lo));
    }
    return true;
}

// ---------------------------------------------------------------------------
// zlib：deflate 用存储块（合法 zlib 流），inflate 自带实现（puff 思路）。
// 音源脚本的 zlib 用途是解平台返回的压缩数据，体积都不大。
// ---------------------------------------------------------------------------

uint32_t adler32(const uint8_t *data, size_t len)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

std::vector<uint8_t> zlibDeflateStore(const uint8_t *data, size_t len)
{
    std::vector<uint8_t> out;
    out.push_back(0x78);
    out.push_back(0x01); // zlib 头：32K 窗口，无预置字典，校验位已对齐
    size_t pos = 0;
    do {
        const size_t chunk = std::min<size_t>(65535, len - pos);
        const bool last = pos + chunk >= len;
        out.push_back(last ? 0x01 : 0x00); // BFINAL + BTYPE=00（存储块，字节对齐）
        out.push_back(uint8_t(chunk & 0xFF));
        out.push_back(uint8_t((chunk >> 8) & 0xFF));
        const uint16_t nlen = uint16_t(~uint16_t(chunk));
        out.push_back(uint8_t(nlen & 0xFF));
        out.push_back(uint8_t((nlen >> 8) & 0xFF));
        out.insert(out.end(), data + pos, data + pos + chunk);
        pos += chunk;
    } while (pos < len);
    const uint32_t adler = adler32(data, len);
    out.push_back(uint8_t((adler >> 24) & 0xFF));
    out.push_back(uint8_t((adler >> 16) & 0xFF));
    out.push_back(uint8_t((adler >> 8) & 0xFF));
    out.push_back(uint8_t(adler & 0xFF));
    return out;
}

struct BitReader {
    const uint8_t *data;
    size_t len;
    size_t pos = 0; // 字节位置
    uint32_t bitbuf = 0;
    int bitcnt = 0;
    bool ok = true;

    int bits(int need)
    {
        while (bitcnt < need) {
            if (pos >= len) {
                ok = false;
                return 0;
            }
            bitbuf |= uint32_t(data[pos++]) << bitcnt;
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
};

struct Huffman {
    // 规范 Huffman：counts[len] 个码长为 len 的符号，symbols 按码序排列
    uint16_t counts[16] = {};
    std::vector<uint16_t> symbols;

    bool build(const uint8_t *lengths, int n)
    {
        for (int i = 0; i < 16; ++i)
            counts[i] = 0;
        for (int i = 0; i < n; ++i)
            counts[lengths[i]]++;
        if (counts[0] == n)
            return false; // 无符号
        int left = 1;
        for (int len = 1; len < 16; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0)
                return false; // 过订阅
        }
        uint16_t offsets[16] = {};
        offsets[1] = 0;
        for (int len = 1; len < 15; ++len)
            offsets[len + 1] = offsets[len] + counts[len];
        symbols.assign(size_t(n - counts[0]), 0);
        for (int i = 0; i < n; ++i)
            if (lengths[i] != 0)
                symbols[offsets[lengths[i]]++] = uint16_t(i);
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
                return symbols[size_t(index + (code - first))];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        return -1;
    }
};

bool inflateBlock(BitReader &br, const Huffman &lit, const Huffman &dist,
                  std::vector<uint8_t> &out)
{
    static const int kLenBase[] = {3,  4,  5,  6,  7,   8,   9,   10,  11,
                                   13, 15, 17, 19, 23,  27,  31,  35,  43,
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
            out.push_back(uint8_t(sym));
            continue;
        }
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
        size_t from = out.size() - size_t(distance);
        for (int i = 0; i < length; ++i)
            out.push_back(out[from++]);
        if (out.size() > 64u * 1024u * 1024u)
            return false; // 防解压炸弹
    }
}

bool zlibInflate(const uint8_t *data, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    if (len < 2)
        return false;
    // zlib 头 2 字节；也容忍裸 deflate（无头）与 gzip 头
    size_t start = 0;
    if (len >= 18 && data[0] == 0x1F && data[1] == 0x8B) {
        // gzip：跳过头（粗略处理 FLG 扩展字段）
        const uint8_t flg = data[3];
        size_t p = 10;
        if (flg & 0x04) {
            if (p + 2 > len)
                return false;
            p += 2 + (data[p] | (data[p + 1] << 8));
        }
        if (flg & 0x08)
            while (p < len && data[p++] != 0) {}
        if (flg & 0x10)
            while (p < len && data[p++] != 0) {}
        if (flg & 0x02)
            p += 2;
        if (p >= len)
            return false;
        start = p;
    } else if ((data[0] & 0x0F) == 8 &&
               ((uint32_t(data[0]) << 8) + data[1]) % 31 == 0) {
        start = 2;
        if (data[1] & 0x20)
            start += 4; // 预置字典（不支持校验，直接跳过字典 id）
    }
    BitReader br{data + start, len - start};
    for (;;) {
        const int bfinal = br.bits(1);
        const int btype = br.bits(2);
        if (!br.ok)
            return false;
        if (btype == 0) {
            br.alignByte();
            // 存储块：LEN/NLEN 在字节流里（bitbuf 里可能还剩整字节）
            auto nextByte = [&]() -> int {
                if (br.bitcnt >= 8) {
                    const int v = int(br.bitbuf & 0xFF);
                    br.bitbuf >>= 8;
                    br.bitcnt -= 8;
                    return v;
                }
                if (br.pos >= br.len) {
                    br.ok = false;
                    return 0;
                }
                return br.data[br.pos++];
            };
            const int lenLo = nextByte(), lenHi = nextByte();
            const int nlenLo = nextByte(), nlenHi = nextByte();
            const int blockLen = lenLo | (lenHi << 8);
            if (!br.ok || ((nlenLo | (nlenHi << 8)) != (blockLen ^ 0xFFFF)))
                return false;
            for (int i = 0; i < blockLen; ++i)
                out.push_back(uint8_t(nextByte()));
            if (!br.ok)
                return false;
        } else if (btype == 1 || btype == 2) {
            Huffman lit, dist;
            if (btype == 1) {
                uint8_t litLen[288], distLen[32];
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
                uint8_t codeLen[19] = {};
                for (int i = 0; i < hclen; ++i)
                    codeLen[kOrder[i]] = uint8_t(br.bits(3));
                Huffman codeHuff;
                if (!br.ok || !codeHuff.build(codeLen, 19))
                    return false;
                uint8_t lengths[288 + 32] = {};
                const int total = hlit + hdist;
                int i = 0;
                while (i < total) {
                    const int sym = codeHuff.decode(br);
                    if (sym < 0)
                        return false;
                    if (sym < 16) {
                        lengths[i++] = uint8_t(sym);
                    } else if (sym == 16) {
                        if (i == 0)
                            return false;
                        const int repeat = 3 + br.bits(2);
                        for (int k = 0; k < repeat && i < total; ++k) {
                            lengths[i] = lengths[i - 1];
                            ++i;
                        }
                    } else if (sym == 17) {
                        const int repeat = 3 + br.bits(3);
                        i = std::min(total, i + repeat);
                    } else {
                        const int repeat = 11 + br.bits(7);
                        i = std::min(total, i + repeat);
                    }
                }
                if (!br.ok || !lit.build(lengths, hlit) ||
                    !dist.build(lengths + hlit, hdist))
                    return false;
            }
            if (!inflateBlock(br, lit, dist, out))
                return false;
        } else {
            return false;
        }
        if (bfinal)
            return true;
    }
}

// ---------------------------------------------------------------------------
// BCrypt 加密（md5 / aes / rsa / randomBytes）
// ---------------------------------------------------------------------------

#ifdef _WIN32
struct AlgHandle {
    BCRYPT_ALG_HANDLE h = nullptr;
    ~AlgHandle()
    {
        if (h)
            BCryptCloseAlgorithmProvider(h, 0);
    }
};
struct KeyHandle {
    BCRYPT_KEY_HANDLE h = nullptr;
    ~KeyHandle()
    {
        if (h)
            BCryptDestroyKey(h);
    }
};
struct HashHandle {
    BCRYPT_HASH_HANDLE h = nullptr;
    ~HashHandle()
    {
        if (h)
            BCryptDestroyHash(h);
    }
};
#endif

#ifndef _WIN32
namespace {
// 非 Windows 平台 MD5 兜底（Linux 本地单测用；Windows 走 BCrypt）
void md5Fallback(const uint8_t *data, size_t len, uint8_t digest[16])
{
    static const uint32_t kTable[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf,
        0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af,
        0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e,
        0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6,
        0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
        0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039,
        0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97,
        0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
        0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int kShift[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    std::vector<uint8_t> msg(data, data + len);
    const uint64_t bitLen = uint64_t(len) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56)
        msg.push_back(0);
    for (int i = 0; i < 8; ++i)
        msg.push_back(uint8_t((bitLen >> (8 * i)) & 0xFF));
    uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe,
             d0 = 0x10325476;
    auto rotl = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
    for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(msg[chunk + i * 4]) |
                   (uint32_t(msg[chunk + i * 4 + 1]) << 8) |
                   (uint32_t(msg[chunk + i * 4 + 2]) << 16) |
                   (uint32_t(msg[chunk + i * 4 + 3]) << 24);
        uint32_t a = a0, b = b0, c = c0, d = d0;
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) % 16;
            }
            const uint32_t tmp = d;
            d = c;
            c = b;
            b = b + rotl(a + f + kTable[i] + w[g], kShift[i]);
            a = tmp;
        }
        a0 += a;
        b0 += b;
        c0 += c;
        d0 += d;
    }
    const uint32_t words[4] = {a0, b0, c0, d0};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            digest[i * 4 + j] = uint8_t((words[i] >> (8 * j)) & 0xFF);
}
} // namespace
#endif

bool cryptoMd5(const uint8_t *data, size_t len, std::vector<uint8_t> &out)
{
#ifdef _WIN32
    AlgHandle alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_MD5_ALGORITHM, nullptr,
                                    0) != 0)
        return false;
    HashHandle hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0, nullptr, 0, 0) != 0)
        return false;
    if (BCryptHashData(hash.h, const_cast<PUCHAR>(data), ULONG(len), 0) != 0)
        return false;
    out.assign(16, 0);
    return BCryptFinishHash(hash.h, out.data(), 16, 0) == 0;
#else
    out.assign(16, 0);
    md5Fallback(data, len, out.data());
    return true;
#endif
}

bool cryptoRandom(size_t len, std::vector<uint8_t> &out)
{
    out.assign(len, 0);
#ifdef _WIN32
    return BCryptGenRandom(nullptr, out.data(), ULONG(len),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    std::random_device rd;
    for (auto &b : out)
        b = uint8_t(rd());
    return true;
#endif
}

// mode 形如 aes-128-cbc / aes-256-ecb（洛雪 crypto.aesEncrypt 的 mode）
bool cryptoAesEncrypt(const std::vector<uint8_t> &data,
                      const std::string &mode,
                      const std::vector<uint8_t> &key,
                      const std::vector<uint8_t> &iv,
                      std::vector<uint8_t> &out)
{
#ifdef _WIN32
    const bool cbc = mode.find("cbc") != std::string::npos;
    const bool ecb = mode.find("ecb") != std::string::npos;
    if (!cbc && !ecb)
        return false;
    AlgHandle alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_AES_ALGORITHM, nullptr,
                                    0) != 0)
        return false;
    const wchar_t *chain = cbc ? BCRYPT_CHAIN_MODE_CBC
                                : BCRYPT_CHAIN_MODE_ECB;
    if (BCryptSetProperty(alg.h, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(chain)),
                          ULONG((wcslen(chain) + 1) * sizeof(wchar_t)),
                          0) != 0)
        return false;
    KeyHandle keyHandle;
    if (BCryptGenerateSymmetricKey(alg.h, &keyHandle.h, nullptr, 0,
                                   const_cast<PUCHAR>(key.data()),
                                   ULONG(key.size()), 0) != 0)
        return false;
    std::vector<uint8_t> ivCopy = iv;
    ULONG resultLen = 0;
    PUCHAR ivPtr = cbc && !ivCopy.empty() ? ivCopy.data() : nullptr;
    const ULONG ivLen = cbc ? ULONG(ivCopy.size()) : 0;
    if (BCryptEncrypt(keyHandle.h, const_cast<PUCHAR>(data.data()),
                      ULONG(data.size()), nullptr, ivPtr, ivLen, nullptr, 0,
                      &resultLen, BCRYPT_BLOCK_PADDING) != 0)
        return false;
    out.assign(resultLen, 0);
    // BCryptEncrypt 会改写 iv 缓冲，第二次调用前恢复
    ivCopy = iv;
    ivPtr = cbc && !ivCopy.empty() ? ivCopy.data() : nullptr;
    return BCryptEncrypt(keyHandle.h, const_cast<PUCHAR>(data.data()),
                         ULONG(data.size()), nullptr, ivPtr, ivLen,
                         out.data(), ULONG(out.size()), &resultLen,
                         BCRYPT_BLOCK_PADDING) == 0;
#else
    (void)data; (void)mode; (void)key; (void)iv; (void)out;
    return false;
#endif
}

// RSA 公钥 PEM（SubjectPublicKeyInfo 或 PKCS#1）解析出 modulus/exponent，
// 拼 BCRYPT_RSAPUBLIC_BLOB 后 BCryptEncrypt PKCS#1 v1.5。
bool parseRsaPublicKeyDer(const std::vector<uint8_t> &der,
                          std::vector<uint8_t> &modulus,
                          std::vector<uint8_t> &exponent)
{
    size_t pos = 0;
    auto readLen = [&](size_t &len) -> bool {
        if (pos >= der.size())
            return false;
        const uint8_t first = der[pos++];
        if (!(first & 0x80)) {
            len = first;
            return true;
        }
        const int n = first & 0x7F;
        if (n == 0 || n > 4 || pos + size_t(n) > der.size())
            return false;
        len = 0;
        for (int i = 0; i < n; ++i)
            len = (len << 8) | der[pos++];
        return true;
    };
    std::function<bool(uint8_t, size_t &, size_t &)> readTlv =
        [&](uint8_t tag, size_t &contentPos, size_t &contentLen) -> bool {
        if (pos >= der.size() || der[pos] != tag)
            return false;
        ++pos;
        if (!readLen(contentLen))
            return false;
        contentPos = pos;
        if (pos + contentLen > der.size())
            return false;
        pos += contentLen;
        return true;
    };
    size_t seqPos = 0, seqLen = 0;
    if (!readTlv(0x30, seqPos, seqLen))
        return false;
    pos = seqPos;
    // 可能是 SPKI：SEQUENCE { SEQUENCE { OID, NULL }, BITSTRING }
    // 也可能是 PKCS#1：SEQUENCE { INTEGER n, INTEGER e }
    if (pos < der.size() && der[pos] == 0x30) {
        size_t algPos = 0, algLen = 0;
        if (!readTlv(0x30, algPos, algLen))
            return false;
        size_t bitPos = 0, bitLen = 0;
        if (!readTlv(0x03, bitPos, bitLen) || bitLen < 1)
            return false;
        // BITSTRING 首字节为未用位数，随后是 PKCS#1 SEQUENCE
        pos = bitPos + 1;
        size_t innerPos = 0, innerLen = 0;
        if (!readTlv(0x30, innerPos, innerLen))
            return false;
        pos = innerPos;
    }
    size_t nPos = 0, nLen = 0, ePos = 0, eLen = 0;
    if (!readTlv(0x02, nPos, nLen) || !readTlv(0x02, ePos, eLen))
        return false;
    auto stripLeadingZero = [&](size_t p, size_t l,
                                std::vector<uint8_t> &dst) {
        while (l > 1 && der[p] == 0) {
            ++p;
            --l;
        }
        dst.assign(der.begin() + ptrdiff_t(p),
                   der.begin() + ptrdiff_t(p + l));
    };
    stripLeadingZero(nPos, nLen, modulus);
    stripLeadingZero(ePos, eLen, exponent);
    return !modulus.empty() && !exponent.empty();
}

bool cryptoRsaEncrypt(const std::vector<uint8_t> &data,
                      const std::string &pem,
                      std::vector<uint8_t> &out)
{
#ifdef _WIN32
    std::string b64;
    bool inBody = false;
    size_t lineStart = 0;
    while (lineStart <= pem.size()) {
        const size_t nl = pem.find('\n', lineStart);
        const std::string line = pem.substr(
            lineStart, nl == std::string::npos ? std::string::npos
                                               : nl - lineStart);
        if (line.find("BEGIN") != std::string::npos)
            inBody = true;
        else if (line.find("END") != std::string::npos)
            inBody = false;
        else if (inBody)
            b64 += line;
        if (nl == std::string::npos)
            break;
        lineStart = nl + 1;
    }
    std::vector<uint8_t> der;
    if (b64.empty()) { // 无 PEM 头尾时整串当 base64
        if (!base64Decode(pem, der))
            return false;
    } else if (!base64Decode(b64, der)) {
        return false;
    }
    std::vector<uint8_t> modulus, exponent;
    if (!parseRsaPublicKeyDer(der, modulus, exponent))
        return false;

    std::vector<uint8_t> blob(sizeof(BCRYPT_RSAKEY_BLOB) + exponent.size() +
                              modulus.size());
    auto *header = reinterpret_cast<BCRYPT_RSAKEY_BLOB *>(blob.data());
    header->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    header->BitLength = ULONG(modulus.size() * 8);
    header->cbPublicExp = ULONG(exponent.size());
    header->cbModulus = ULONG(modulus.size());
    header->cbPrime1 = 0;
    header->cbPrime2 = 0;
    std::memcpy(blob.data() + sizeof(BCRYPT_RSAKEY_BLOB), exponent.data(),
                exponent.size());
    std::memcpy(blob.data() + sizeof(BCRYPT_RSAKEY_BLOB) + exponent.size(),
                modulus.data(), modulus.size());

    AlgHandle alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_RSA_ALGORITHM, nullptr,
                                    0) != 0)
        return false;
    KeyHandle keyHandle;
    if (BCryptImportKeyPair(alg.h, nullptr, BCRYPT_RSAPUBLIC_BLOB,
                            &keyHandle.h, blob.data(), ULONG(blob.size()),
                            0) != 0)
        return false;
    BCRYPT_PKCS1_PADDING_INFO padding{};
    padding.pszAlgId = nullptr; // 加密填充不需要哈希算法 id
    ULONG resultLen = 0;
    if (BCryptEncrypt(keyHandle.h, const_cast<PUCHAR>(data.data()),
                      ULONG(data.size()), &padding, nullptr, 0, nullptr, 0,
                      &resultLen, BCRYPT_PAD_PKCS1) != 0)
        return false;
    out.assign(resultLen, 0);
    return BCryptEncrypt(keyHandle.h, const_cast<PUCHAR>(data.data()),
                         ULONG(data.size()), &padding, nullptr, 0,
                         out.data(), ULONG(out.size()), &resultLen,
                         BCRYPT_PAD_PKCS1) == 0;
#else
    (void)data; (void)pem; (void)out;
    return false;
#endif
}

// ---------------------------------------------------------------------------
// HTTP（WinHTTP 同步实现，跑在独立线程，结果回事件循环）
// ---------------------------------------------------------------------------

struct HttpRequest {
    std::string url;
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<uint8_t> body;
    int timeoutMs = 15000;
};

struct HttpResponse {
    bool ok = false;
    int status = 0;
    std::string statusMessage;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<uint8_t> body;
    std::string error;
};

HttpResponse httpPerform(const HttpRequest &req)
{
    HttpResponse resp;
#ifdef _WIN32
    const std::wstring urlW = text::utf8ToWide(req.url);
    URL_COMPONENTSW parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256] = {};
    wchar_t path[4096] = {};
    wchar_t extra[4096] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 4096;
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = 4096;
    if (!WinHttpCrackUrl(urlW.c_str(), 0, 0, &parts)) {
        resp.error = "invalid url";
        return resp;
    }
    const bool https = parts.nScheme == INTERNET_SCHEME_HTTPS;
    struct Handle {
        HINTERNET h = nullptr;
        ~Handle()
        {
            if (h)
                WinHttpCloseHandle(h);
        }
    };
    Handle session;
    session.h = WinHttpOpen(L"JT Player/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.h) {
        resp.error = "WinHttpOpen failed";
        return resp;
    }
    Handle connect;
    connect.h = WinHttpConnect(session.h, host, parts.nPort, 0);
    if (!connect.h) {
        resp.error = "WinHttpConnect failed";
        return resp;
    }
    std::wstring pathAndQuery = path;
    pathAndQuery += extra;
    if (pathAndQuery.empty())
        pathAndQuery = L"/";
    const std::wstring methodW = text::utf8ToWide(req.method);
    Handle request;
    request.h = WinHttpOpenRequest(
        connect.h, methodW.c_str(), pathAndQuery.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        https ? WINHTTP_FLAG_SECURE : 0);
    if (!request.h) {
        resp.error = "WinHttpOpenRequest failed";
        return resp;
    }
    const int timeout = std::clamp(req.timeoutMs, 1000, 60000);
    WinHttpSetTimeouts(request.h, timeout, timeout, timeout, timeout);
    std::wstring headersW;
    for (const auto &h : req.headers) {
        headersW += text::utf8ToWide(h.first);
        headersW += L": ";
        headersW += text::utf8ToWide(h.second);
        headersW += L"\r\n";
    }
    const DWORD bodyLen = DWORD(req.body.size());
    if (!WinHttpSendRequest(
            request.h,
            headersW.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS
                             : headersW.c_str(),
            headersW.empty() ? 0 : DWORD(-1),
            req.body.empty() ? WINHTTP_NO_REQUEST_DATA
                             : const_cast<uint8_t *>(req.body.data()),
            bodyLen, bodyLen, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        resp.error = "request failed (" +
                     std::to_string(GetLastError()) + ")";
        return resp;
    }
    DWORD status = 0, statusSize = sizeof(status);
    WinHttpQueryHeaders(request.h,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                        WINHTTP_NO_HEADER_INDEX);
    resp.status = int(status);
    wchar_t statusText[256] = {};
    DWORD statusTextSize = sizeof(statusText);
    if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_TEXT,
                            WINHTTP_HEADER_NAME_BY_INDEX, statusText,
                            &statusTextSize, WINHTTP_NO_HEADER_INDEX))
        resp.statusMessage = text::wideToUtf8(statusText);
    // 全部响应头（CRLF 分隔，首行是状态行跳过）
    DWORD headersSize = 0;
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                        WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &headersSize,
                        WINHTTP_NO_HEADER_INDEX);
    if (headersSize > 0) {
        std::vector<wchar_t> buf(headersSize / sizeof(wchar_t) + 1, L'\0');
        if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                WINHTTP_HEADER_NAME_BY_INDEX, buf.data(),
                                &headersSize, WINHTTP_NO_HEADER_INDEX)) {
            const std::string raw = text::wideToUtf8(buf.data());
            size_t pos = raw.find("\r\n");
            pos = pos == std::string::npos ? raw.size() : pos + 2;
            while (pos < raw.size()) {
                const size_t nl = raw.find("\r\n", pos);
                const std::string line = raw.substr(
                    pos, nl == std::string::npos ? std::string::npos
                                                 : nl - pos);
                const size_t colon = line.find(':');
                if (colon != std::string::npos) {
                    std::string value = line.substr(colon + 1);
                    const size_t first = value.find_first_not_of(" \t");
                    resp.headers.emplace_back(
                        line.substr(0, colon),
                        first == std::string::npos ? std::string()
                                                   : value.substr(first));
                }
                if (nl == std::string::npos)
                    break;
                pos = nl + 2;
            }
        }
    }
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available))
            break;
        if (available == 0)
            break;
        const size_t offset = resp.body.size();
        resp.body.resize(offset + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, resp.body.data() + offset, available,
                             &read))
            break;
        resp.body.resize(offset + read);
        if (resp.body.size() > 32u * 1024u * 1024u) {
            resp.error = "response too large";
            resp.body.clear();
            return resp;
        }
        if (read == 0)
            break;
    }
    resp.ok = true;
    return resp;
#else
    (void)req;
    resp.error = "http unsupported on this platform";
    return resp;
#endif
}

// ---------------------------------------------------------------------------
// QuickJS 会话：一个音源脚本的一次运行（导入校验或一次取链）
// ---------------------------------------------------------------------------

// shared_ptr 所有权：HTTP 工作线程持有会话引用，会话活到线程结束；
// 取链线程超时/先 settle 时直接返回，不再等 HTTP 线程，也不会
// 出现线程触碰已销毁 session 的 use-after-free（多音源逐个尝试时
// 前一个源的慢请求最容易踩中）。
struct JsSession : std::enable_shared_from_this<JsSession> {
    JSRuntime *rt = nullptr;
    JSContext *ctx = nullptr;
    JSValue handler = JS_UNDEFINED; // lx.on('request') 注册的函数
    bool inited = false;
    std::string initedJson;         // lx.send('inited', data) 的 JSON
    std::string scriptName;
    std::chrono::steady_clock::time_point deadline;

    // 异步回调队列（HTTP 完成 / 定时器），事件循环里逐个调用
    struct Callback {
        JSValue fn;
        std::vector<std::string> argsJson; // 每项为 JSON 文本，null 表示 null
        std::chrono::steady_clock::time_point due;
    };
    std::mutex queueMutex;
    std::vector<Callback> queue;
    std::atomic<int> pendingHttp{0};

    ~JsSession()
    {
        // HTTP 工作线程持有 shared_ptr，本析构只在最后一个线程
        // 结束后运行，ctx/rt 释放时不会再有线程触碰会话。
        if (ctx) {
            for (auto &cb : queue)
                JS_FreeValue(ctx, cb.fn);
            JS_FreeValue(ctx, handler);
            JS_FreeContext(ctx);
        }
        if (rt)
            JS_FreeRuntime(rt);
    }

    void enqueue(JSValue fn, std::vector<std::string> argsJson,
                 std::chrono::steady_clock::time_point due =
                     std::chrono::steady_clock::now())
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        queue.push_back({fn, std::move(argsJson), due});
    }

    std::string exceptionText()
    {
        JSValue exc = JS_GetException(ctx);
        const char *str = JS_ToCString(ctx, exc);
        std::string out = str ? str : "unknown error";
        if (str)
            JS_FreeCString(ctx, str);
        // 附带 stack（若有）
        JSValue stack = JS_GetPropertyStr(ctx, exc, "stack");
        if (!JS_IsUndefined(stack) && !JS_IsException(stack)) {
            const char *s = JS_ToCString(ctx, stack);
            if (s) {
                out += "\n";
                out += s;
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, stack);
        JS_FreeValue(ctx, exc);
        return out;
    }

    // 跑事件循环直到 cond() 为真或超时；返回 false 表示超时/异常堆积
    bool pumpUntil(const std::function<bool()> &cond)
    {
        for (;;) {
            // 执行 Promise 任务
            for (;;) {
                JSContext *jobCtx = nullptr;
                const int r = JS_ExecutePendingJob(rt, &jobCtx);
                if (r == 0)
                    break;
                if (r < 0) {
                    // 未捕获的 Promise 拒绝等：取走异常避免堆积
                    (void)exceptionText();
                    break;
                }
            }
            if (cond())
                return true;
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            // 到期回调
            std::vector<Callback> due;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                const auto now = std::chrono::steady_clock::now();
                for (auto it = queue.begin(); it != queue.end();) {
                    if (it->due <= now) {
                        due.push_back(std::move(*it));
                        it = queue.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            if (due.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            for (auto &cb : due) {
                std::vector<JSValue> args;
                for (const std::string &json : cb.argsJson) {
                    JSValue v = JS_ParseJSON(ctx, json.c_str(), json.size(),
                                             "<callback>");
                    args.push_back(JS_IsException(v) ? JS_NULL : v);
                    if (JS_IsException(v))
                        (void)exceptionText();
                }
                JSValue ret = JS_Call(ctx, cb.fn, JS_UNDEFINED,
                                      int(args.size()), args.data());
                if (JS_IsException(ret))
                    (void)exceptionText();
                JS_FreeValue(ctx, ret);
                for (JSValue v : args)
                    JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, cb.fn);
            }
        }
    }
};

JsSession *sessionOf(JSContext *ctx)
{
    return static_cast<JsSession *>(JS_GetContextOpaque(ctx));
}

std::string jsToStdString(JSContext *ctx, JSValueConst v)
{
    const char *str = JS_ToCString(ctx, v);
    std::string out = str ? str : "";
    if (str)
        JS_FreeCString(ctx, str);
    return out;
}

std::string jsonEscape(const std::string &s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(char(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

// ---- 原生函数（__jt_*），JS bootstrap 在其上搭 lx 对象 ----

JSValue nativeOnRequest(JSContext *ctx, JSValueConst, int argc,
                        JSValueConst *argv)
{
    JsSession *session = sessionOf(ctx);
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        JS_FreeValue(ctx, session->handler);
        session->handler = JS_DupValue(ctx, argv[0]);
    }
    return JS_UNDEFINED;
}

JSValue nativeSendInited(JSContext *ctx, JSValueConst, int argc,
                         JSValueConst *argv)
{
    JsSession *session = sessionOf(ctx);
    session->inited = true;
    if (argc >= 1)
        session->initedJson = jsToStdString(ctx, argv[0]);
    return JS_UNDEFINED;
}

// __jt_http(url, method, headersJson, bodyBase64, timeoutMs, callback)
// callback(errJsonOrNull, respJson)；resp.bodyBase64 为原始字节
JSValue nativeHttp(JSContext *ctx, JSValueConst, int argc,
                   JSValueConst *argv)
{
    JsSession *session = sessionOf(ctx);
    if (argc < 6 || !JS_IsFunction(ctx, argv[5]))
        return JS_UNDEFINED;
    HttpRequest req;
    req.url = jsToStdString(ctx, argv[0]);
    req.method = jsToStdString(ctx, argv[1]);
    const std::string headersJson = jsToStdString(ctx, argv[2]);
    // headersJson 是 [[name,value],...]，简单解析（bootstrap 保证格式）
    {
        size_t pos = 0;
        auto parseString = [&]() -> std::string {
            std::string out;
            if (pos >= headersJson.size() || headersJson[pos] != '"')
                return out;
            ++pos;
            while (pos < headersJson.size() && headersJson[pos] != '"') {
                if (headersJson[pos] == '\\' && pos + 1 < headersJson.size()) {
                    ++pos;
                    const char e = headersJson[pos];
                    if (e == 'n') out.push_back('\n');
                    else if (e == 'r') out.push_back('\r');
                    else if (e == 't') out.push_back('\t');
                    else if (e == 'u' && pos + 4 < headersJson.size()) {
                        // \uXXXX：只处理 ASCII，其余替换 '?'
                        unsigned code = 0;
                        for (int i = 1; i <= 4; ++i) {
                            const char h = headersJson[pos + i];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code += unsigned(h - '0');
                            else if (h >= 'a' && h <= 'f') code += unsigned(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code += unsigned(h - 'A' + 10);
                        }
                        pos += 4;
                        out.push_back(code < 0x80 ? char(code) : '?');
                    } else {
                        out.push_back(e);
                    }
                    ++pos;
                } else {
                    out.push_back(headersJson[pos++]);
                }
            }
            ++pos; // closing quote
            return out;
        };
        while (pos < headersJson.size()) {
            if (headersJson[pos] == '"') {
                std::string name = parseString();
                while (pos < headersJson.size() && headersJson[pos] != '"')
                    ++pos;
                std::string value = parseString();
                if (!name.empty())
                    req.headers.emplace_back(name, value);
            } else {
                ++pos;
            }
        }
    }
    base64Decode(jsToStdString(ctx, argv[3]), req.body);
    int32_t timeout = 15000;
    JS_ToInt32(ctx, &timeout, argv[4]);
    // 钳到会话剩余时间（+1s 宽限），保证析构等待 HTTP 线程有界，
    // 也避免脚本给超大 timeout 把取链线程拖死
    const auto remainMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              session->deadline -
                              std::chrono::steady_clock::now())
                              .count();
    timeout = int(std::clamp<int64_t>(timeout, 1000,
                                  std::max<int64_t>(1000, remainMs + 1000)));
    req.timeoutMs = int(timeout);
    JSValue callback = JS_DupValue(ctx, argv[5]);
    session->pendingHttp++;
    std::thread([session = session->shared_from_this(), req, callback]() {
        HttpResponse resp = httpPerform(req);
        std::vector<std::string> args;
        if (!resp.ok) {
            args.push_back(jsonEscape(resp.error));
            args.push_back("null");
        } else {
            args.push_back("null");
            std::string json = "{\"statusCode\":" +
                               std::to_string(resp.status) +
                               ",\"statusMessage\":" +
                               jsonEscape(resp.statusMessage) +
                               ",\"headers\":{";
            bool first = true;
            for (const auto &h : resp.headers) {
                if (!first)
                    json += ",";
                first = false;
                std::string lower = h.first;
                for (char &c : lower)
                    c = char(std::tolower(static_cast<unsigned char>(c)));
                json += jsonEscape(lower);
                json += ":";
                json += jsonEscape(h.second);
            }
            json += "},\"bodyBase64\":\"";
            json += base64Encode(resp.body);
            json += "\"}";
            args.push_back(std::move(json));
        }
        session->enqueue(callback, std::move(args));
        session->pendingHttp--;
    }).detach();
    return JS_UNDEFINED;
}

JSValue nativeSetTimeout(JSContext *ctx, JSValueConst, int argc,
                         JSValueConst *argv)
{
    JsSession *session = sessionOf(ctx);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_NewInt32(ctx, 0);
    int32_t ms = 0;
    if (argc >= 2)
        JS_ToInt32(ctx, &ms, argv[1]);
    ms = std::clamp(ms, 0, 60000);
    session->enqueue(JS_DupValue(ctx, argv[0]), {},
                     std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(ms));
    return JS_NewInt32(ctx, 1);
}

std::vector<uint8_t> jsBytesArg(JSContext *ctx, JSValueConst v)
{
    std::vector<uint8_t> out;
    size_t size = 0;
    uint8_t *data = JS_GetUint8Array(ctx, &size, v);
    if (data) {
        out.assign(data, data + size);
        return out;
    }
    JS_FreeValue(ctx, JS_GetException(ctx)); // 清掉异常
    data = JS_GetArrayBuffer(ctx, &size, v);
    if (data)
        out.assign(data, data + size);
    return out;
}

JSValue jsBytesResult(JSContext *ctx, const std::vector<uint8_t> &bytes)
{
    // 返回 Uint8Array（bootstrap 的 Buffer 包装在此之上）
    return JS_NewUint8ArrayCopy(ctx, bytes.data(), bytes.size());
}

JSValue nativeMd5(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)
{
    const std::string input = argc >= 1 ? jsToStdString(ctx, argv[0]) : "";
    std::vector<uint8_t> digest;
    if (!cryptoMd5(reinterpret_cast<const uint8_t *>(input.data()),
                   input.size(), digest))
        return JS_ThrowInternalError(ctx, "md5 failed");
    return JS_NewString(ctx, hexEncode(digest.data(), digest.size()).c_str());
}

JSValue nativeAesEncrypt(JSContext *ctx, JSValueConst, int argc,
                         JSValueConst *argv)
{
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "aesEncrypt(buffer, mode, key, iv)");
    const auto data = jsBytesArg(ctx, argv[0]);
    const std::string mode = jsToStdString(ctx, argv[1]);
    const auto key = jsBytesArg(ctx, argv[2]);
    const auto iv = jsBytesArg(ctx, argv[3]);
    std::vector<uint8_t> out;
    if (!cryptoAesEncrypt(data, mode, key, iv, out))
        return JS_ThrowInternalError(ctx, "aesEncrypt failed");
    return jsBytesResult(ctx, out);
}

JSValue nativeRsaEncrypt(JSContext *ctx, JSValueConst, int argc,
                         JSValueConst *argv)
{
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "rsaEncrypt(buffer, key)");
    const auto data = jsBytesArg(ctx, argv[0]);
    const std::string pem = jsToStdString(ctx, argv[1]);
    std::vector<uint8_t> out;
    if (!cryptoRsaEncrypt(data, pem, out))
        return JS_ThrowInternalError(ctx, "rsaEncrypt failed");
    return jsBytesResult(ctx, out);
}

JSValue nativeRandomBytes(JSContext *ctx, JSValueConst, int argc,
                          JSValueConst *argv)
{
    int32_t n = 0;
    if (argc >= 1)
        JS_ToInt32(ctx, &n, argv[0]);
    n = std::clamp(n, 0, 65536);
    std::vector<uint8_t> out;
    if (!cryptoRandom(size_t(n), out))
        return JS_ThrowInternalError(ctx, "randomBytes failed");
    return jsBytesResult(ctx, out);
}

// __jt_zlib(data, inflate bool, callback(err, base64))
JSValue nativeZlib(JSContext *ctx, JSValueConst, int argc,
                   JSValueConst *argv)
{
    JsSession *session = sessionOf(ctx);
    if (argc < 3 || !JS_IsFunction(ctx, argv[2]))
        return JS_UNDEFINED;
    const auto data = jsBytesArg(ctx, argv[0]);
    const bool inflate = JS_ToBool(ctx, argv[1]) != 0;
    JSValue callback = JS_DupValue(ctx, argv[2]);
    std::vector<std::string> args;
    if (inflate) {
        std::vector<uint8_t> out;
        if (zlibInflate(data.data(), data.size(), out)) {
            args.push_back("null");
            args.push_back(jsonEscape(base64Encode(out)));
        } else {
            args.push_back(jsonEscape("inflate failed"));
            args.push_back("null");
        }
    } else {
        args.push_back("null");
        args.push_back(jsonEscape(base64Encode(
            zlibDeflateStore(data.data(), data.size()))));
    }
    session->enqueue(callback, std::move(args));
    return JS_UNDEFINED;
}

// __jt_bufferFrom(text, encoding) / __jt_bufToString(bytes, encoding)
JSValue nativeBufferFrom(JSContext *ctx, JSValueConst, int argc,
                         JSValueConst *argv)
{
    const std::string text = argc >= 1 ? jsToStdString(ctx, argv[0]) : "";
    const std::string enc = argc >= 2 ? jsToStdString(ctx, argv[1]) : "utf-8";
    std::vector<uint8_t> bytes;
    if (enc == "base64") {
        if (!base64Decode(text, bytes))
            return JS_ThrowTypeError(ctx, "invalid base64");
    } else if (enc == "hex") {
        if (!hexDecode(text, bytes))
            return JS_ThrowTypeError(ctx, "invalid hex");
    } else { // utf-8 / utf8 / latin1 近似
        bytes.assign(text.begin(), text.end());
    }
    return jsBytesResult(ctx, bytes);
}

JSValue nativeBufToString(JSContext *ctx, JSValueConst, int argc,
                          JSValueConst *argv)
{
    if (argc < 1)
        return JS_NewString(ctx, "");
    const auto bytes = jsBytesArg(ctx, argv[0]);
    const std::string enc = argc >= 2 ? jsToStdString(ctx, argv[1]) : "utf-8";
    if (enc == "base64")
        return JS_NewString(ctx, base64Encode(bytes).c_str());
    if (enc == "hex")
        return JS_NewString(ctx, hexEncode(bytes.data(), bytes.size()).c_str());
    return JS_NewStringLen(ctx,
                           reinterpret_cast<const char *>(bytes.data()),
                           bytes.size());
}

int interruptHandler(JSRuntime *, void *opaque)
{
    auto *session = static_cast<JsSession *>(opaque);
    return std::chrono::steady_clock::now() > session->deadline ? 1 : 0;
}

// JS bootstrap：搭 lx 对象与 Buffer 包装。脚本只能看到 lx 与标准 JS，
// 没有 require/process/fs。currentScriptInfo 由原生侧注入 JSON。
const char *kBootstrap = R"JS(
'use strict';
const __jt = globalThis.__jt;
delete globalThis.__jt;
class JTBuffer extends Uint8Array {
  toString(encoding) { return __jt.bufToString(this, encoding || 'utf-8'); }
  static from(data, encoding) {
    if (typeof data === 'string') {
      const bytes = __jt.bufferFrom(data, encoding || 'utf-8');
      const buf = new JTBuffer(bytes.length);
      buf.set(bytes);
      return buf;
    }
    if (data instanceof Uint8Array) {
      const buf = new JTBuffer(data.length);
      buf.set(data);
      return buf;
    }
    if (Array.isArray(data)) return new JTBuffer(data);
    return new JTBuffer(0);
  }
  static concat(list) {
    let total = 0;
    for (const b of list) total += b.length;
    const out = new JTBuffer(total);
    let pos = 0;
    for (const b of list) { out.set(b, pos); pos += b.length; }
    return out;
  }
}
const wrapBytes = (bytes) => {
  if (!bytes) return bytes;
  const buf = new JTBuffer(bytes.length);
  buf.set(bytes);
  return buf;
};
globalThis.Buffer = JTBuffer;
globalThis.console = { log() {}, info() {}, warn() {}, error() {}, debug() {} };
globalThis.setTimeout = (fn, ms, ...args) =>
  __jt.setTimeout(() => fn(...args), ms || 0);
globalThis.clearTimeout = () => {};
globalThis.setInterval = () => 0;
globalThis.clearInterval = () => {};
const lx = {
  version: '2.0.0',
  env: 'desktop',
  currentScriptInfo: __jt.scriptInfo,
  EVENT_NAMES: { request: 'request', inited: 'inited', updateAlert: 'updateAlert' },
  on(eventName, handler) {
    if (eventName === 'request') __jt.onRequest(handler);
  },
  send(eventName, data) {
    if (eventName === 'inited') __jt.sendInited(JSON.stringify(data || {}));
  },
  request(url, options, callback) {
    if (typeof options === 'function') { callback = options; options = {}; }
    options = options || {};
    const method = (options.method || 'GET').toUpperCase();
    const headers = [];
    let hasContentType = false;
    for (const [k, v] of Object.entries(options.headers || {})) {
      headers.push([k, String(v)]);
      if (k.toLowerCase() === 'content-type') hasContentType = true;
    }
    let bodyB64 = '';
    if (options.body != null) {
      if (typeof options.body === 'string') {
        bodyB64 = __jt.bufToString(__jt.bufferFrom(options.body, 'utf-8'), 'base64');
      } else if (options.body instanceof Uint8Array) {
        bodyB64 = __jt.bufToString(options.body, 'base64');
      } else {
        bodyB64 = __jt.bufToString(
          __jt.bufferFrom(JSON.stringify(options.body), 'utf-8'), 'base64');
        if (!hasContentType) headers.push(['Content-Type', 'application/json']);
      }
    } else if (options.form) {
      const parts = [];
      for (const [k, v] of Object.entries(options.form))
        parts.push(encodeURIComponent(k) + '=' + encodeURIComponent(String(v)));
      bodyB64 = __jt.bufToString(__jt.bufferFrom(parts.join('&'), 'utf-8'), 'base64');
      if (!hasContentType)
        headers.push(['Content-Type', 'application/x-www-form-urlencoded']);
    }
    __jt.http(String(url), method, JSON.stringify(headers), bodyB64,
      options.timeout || 15000, (err, resp) => {
        if (err) { callback(new Error(err), null); return; }
        const raw = wrapBytes(__jt.bufferFrom(resp.bodyBase64, 'base64'));
        let body = raw.toString('utf-8');
        try { body = JSON.parse(body); } catch (e) { /* 非 JSON 保持文本 */ }
        callback(null, {
          statusCode: resp.statusCode,
          statusMessage: resp.statusMessage,
          headers: resp.headers,
          body,
          raw,
        });
      });
    return () => {};
  },
  utils: {
    buffer: {
      from: (data, encoding) => JTBuffer.from(data, encoding),
      bufToString: (buf, encoding) => __jt.bufToString(buf, encoding || 'utf-8'),
    },
    crypto: {
      md5: (str) => __jt.md5(String(str)),
      aesEncrypt: (buf, mode, key, iv) =>
        wrapBytes(__jt.aesEncrypt(buf, mode, key, iv)),
      rsaEncrypt: (buf, key) => wrapBytes(__jt.rsaEncrypt(buf, key)),
      randomBytes: (size) => wrapBytes(__jt.randomBytes(size)),
    },
    zlib: {
      inflate: (buf, callback) => __jt.zlib(buf, true, (err, b64) =>
        callback(err ? new Error(err) : null,
                 b64 ? wrapBytes(__jt.bufferFrom(b64, 'base64')) : null)),
      deflate: (buf, callback) => __jt.zlib(buf, false, (err, b64) =>
        callback(err ? new Error(err) : null,
                 b64 ? wrapBytes(__jt.bufferFrom(b64, 'base64')) : null)),
    },
  },
};
globalThis.lx = lx;
)JS";

bool startSession(JsSession &session, const SourceInfo &info,
                  const std::string &scriptUtf8, int timeoutMs,
                  std::string &error)
{
    session.deadline = std::chrono::steady_clock::now() +
                       std::chrono::milliseconds(timeoutMs);
    session.rt = JS_NewRuntime();
    if (!session.rt) {
        error = "JS runtime 创建失败";
        return false;
    }
    JS_SetMemoryLimit(session.rt, 32u * 1024u * 1024u);
    JS_SetMaxStackSize(session.rt, 1024u * 1024u);
    JS_SetInterruptHandler(session.rt, interruptHandler, &session);
    session.ctx = JS_NewContext(session.rt);
    if (!session.ctx) {
        error = "JS context 创建失败";
        return false;
    }
    JS_SetContextOpaque(session.ctx, &session);

    // 注入 __jt 原生表
    JSValue global = JS_GetGlobalObject(session.ctx);
    JSValue jt = JS_NewObject(session.ctx);
    auto addFn = [&](const char *name, JSCFunction *fn, int argc) {
        JS_SetPropertyStr(session.ctx, jt, name,
                          JS_NewCFunction(session.ctx, fn, name, argc));
    };
    addFn("onRequest", nativeOnRequest, 1);
    addFn("sendInited", nativeSendInited, 1);
    addFn("http", nativeHttp, 6);
    addFn("setTimeout", nativeSetTimeout, 2);
    addFn("md5", nativeMd5, 1);
    addFn("aesEncrypt", nativeAesEncrypt, 4);
    addFn("rsaEncrypt", nativeRsaEncrypt, 2);
    addFn("randomBytes", nativeRandomBytes, 1);
    addFn("zlib", nativeZlib, 3);
    addFn("bufferFrom", nativeBufferFrom, 2);
    addFn("bufToString", nativeBufToString, 2);
    const std::string infoJson =
        "{\"name\":" + jsonEscape(text::wideToUtf8(info.name)) +
        ",\"description\":" + jsonEscape(text::wideToUtf8(info.description)) +
        ",\"author\":" + jsonEscape(text::wideToUtf8(info.author)) +
        ",\"homepage\":\"\",\"version\":" +
        jsonEscape(text::wideToUtf8(info.version)) +
        ",\"rawScript\":" + jsonEscape(scriptUtf8) + "}";
    JSValue infoValue = JS_ParseJSON(session.ctx, infoJson.c_str(),
                                     infoJson.size(), "<scriptInfo>");
    JS_SetPropertyStr(session.ctx, jt, "scriptInfo",
                      JS_IsException(infoValue) ? JS_NewObject(session.ctx)
                                                : infoValue);
    if (JS_IsException(infoValue))
        (void)session.exceptionText();
    JS_SetPropertyStr(session.ctx, global, "__jt", jt);
    JS_FreeValue(session.ctx, global);

    JSValue boot = JS_Eval(session.ctx, kBootstrap, std::strlen(kBootstrap),
                           "<lx-bootstrap>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(boot)) {
        error = "lx 兼容层初始化失败: " + session.exceptionText();
        JS_FreeValue(session.ctx, boot);
        return false;
    }
    JS_FreeValue(session.ctx, boot);

    const std::string filename = text::wideToUtf8(info.path);
    JSValue result = JS_Eval(session.ctx, scriptUtf8.c_str(),
                             scriptUtf8.size(), filename.c_str(),
                             JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) {
        error = session.exceptionText();
        JS_FreeValue(session.ctx, result);
        return false;
    }
    JS_FreeValue(session.ctx, result);
    // 等 inited（脚本可能异步初始化/发请求），handler 注册即可继续
    const bool ready = session.pumpUntil([&] {
        return session.inited && JS_IsFunction(session.ctx, session.handler);
    });
    if (!ready) {
        if (!JS_IsFunction(session.ctx, session.handler))
            error = "音源脚本未注册 request 处理器（lx.on）";
        else
            error = "音源脚本初始化超时（未发送 inited）";
        return false;
    }
    return true;
}

// inited JSON 里提取平台 id 列表：{"sources":{"kw":{...},"wy":{...}}}
std::vector<std::string> platformsFromInited(const std::string &json)
{
    std::vector<std::string> out;
    for (const char *id : {"kw", "kg", "tx", "wy", "mg"}) {
        if (json.find(std::string("\"") + id + "\"") != std::string::npos)
            out.emplace_back(id);
    }
    return out;
}

// 单个音源取链；成功返回直链，失败 error 填原因
bool resolveWithSource(const SourceInfo &info, const std::string &scriptUtf8,
                       const std::string &source, const std::string &quality,
                       const std::string &musicInfoJson, int timeoutMs,
                       std::wstring &url, std::string &error)
{
    auto sessionPtr = std::make_shared<JsSession>();
    JsSession &session = *sessionPtr;
    if (!startSession(session, info, scriptUtf8, timeoutMs, error))
        return false;
    // 平台过滤：inited 声明了平台且不含目标平台则跳过
    const auto platforms = platformsFromInited(session.initedJson);
    if (!platforms.empty() &&
        std::find(platforms.begin(), platforms.end(), source) ==
            platforms.end()) {
        error = "不支持平台 " + source;
        return false;
    }
    const std::string argJson = "{\"action\":\"musicUrl\",\"source\":" +
                                jsonEscape(source) + ",\"info\":{\"type\":" +
                                jsonEscape(quality) + ",\"musicInfo\":" +
                                (musicInfoJson.empty() ? "{}" : musicInfoJson) +
                                "}}";
    JSValue arg = JS_ParseJSON(session.ctx, argJson.c_str(), argJson.size(),
                               "<musicUrl>");
    if (JS_IsException(arg)) {
        error = "musicInfo JSON 无效";
        (void)session.exceptionText();
        JS_FreeValue(session.ctx, arg);
        return false;
    }
    JSValue ret = JS_Call(session.ctx, session.handler, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(session.ctx, arg);
    if (JS_IsException(ret)) {
        error = session.exceptionText();
        JS_FreeValue(session.ctx, ret);
        return false;
    }
    // handler 可返回 string 或 Promise<string>
    bool settled = false;
    bool rejected = false;
    std::string value;
    if (JS_IsString(ret)) {
        value = jsToStdString(session.ctx, ret);
        settled = true;
    } else {
        const bool done = session.pumpUntil([&] {
            const JSPromiseStateEnum state = JS_PromiseState(session.ctx, ret);
            if (state == JS_PROMISE_FULFILLED || state == JS_PROMISE_REJECTED) {
                JSValue result = JS_PromiseResult(session.ctx, ret);
                if (state == JS_PROMISE_FULFILLED) {
                    value = JS_IsString(result)
                                ? jsToStdString(session.ctx, result)
                                : "";
                } else {
                    rejected = true;
                    value = jsToStdString(session.ctx, result);
                    JSValue message =
                        JS_GetPropertyStr(session.ctx, result, "message");
                    if (JS_IsString(message))
                        value = jsToStdString(session.ctx, message);
                    JS_FreeValue(session.ctx, message);
                }
                JS_FreeValue(session.ctx, result);
                settled = true;
                return true;
            }
            if (state == JS_PROMISE_NOT_A_PROMISE) {
                settled = true; // 非 Promise 非字符串：视为无结果
                return true;
            }
            return false;
        });
        if (!done) {
            error = "取链超时";
            JS_FreeValue(session.ctx, ret);
            return false;
        }
    }
    JS_FreeValue(session.ctx, ret);
    if (!settled || rejected || value.empty() ||
        value.rfind("http", 0) != 0) {
        error = value.empty() ? "音源未返回播放链接" : value;
        return false;
    }
    url = text::utf8ToWide(value);
    return true;
}

std::string readScriptUtf8(const std::wstring &path, bool &ok)
{
    std::vector<uint8_t> bytes;
    ok = text::readFileBytes(path, bytes);
    if (!ok)
        return {};
    std::string script(bytes.begin(), bytes.end());
    // 去 BOM
    if (script.size() >= 3 &&
        static_cast<unsigned char>(script[0]) == 0xEF &&
        static_cast<unsigned char>(script[1]) == 0xBB &&
        static_cast<unsigned char>(script[2]) == 0xBF)
        script.erase(0, 3);
    return script;
}

} // namespace

// ---------------------------------------------------------------------------
// 脚本头解析与音源管理
// ---------------------------------------------------------------------------

SourceInfo parseScriptHeader(const std::wstring &path,
                             const std::string &scriptUtf8)
{
    SourceInfo info;
    info.path = path;
    info.name = text::baseName(path);
    // 只看文件头 4KB 的注释块
    const std::string head = scriptUtf8.substr(0, 4096);
    auto field = [&](const char *tag) -> std::wstring {
        const std::string needle = std::string("@") + tag;
        size_t pos = head.find(needle);
        if (pos == std::string::npos)
            return {};
        pos += needle.size();
        while (pos < head.size() &&
               (head[pos] == ' ' || head[pos] == '\t' || head[pos] == ':'))
            ++pos;
        size_t end = head.find('\n', pos);
        if (end == std::string::npos)
            end = head.size();
        std::string value = head.substr(pos, end - pos);
        // 去掉注释尾巴 */ 与首尾空白/星号
        const size_t commentEnd = value.find("*/");
        if (commentEnd != std::string::npos)
            value.erase(commentEnd);
        while (!value.empty() &&
               (value.back() == ' ' || value.back() == '\t' ||
                value.back() == '\r' || value.back() == '*'))
            value.pop_back();
        return text::utf8ToWide(value);
    };
    const std::wstring name = field("name");
    if (!name.empty())
        info.name = name;
    info.version = field("version");
    info.updateUrl = field("updateUrl");
    if (info.updateUrl.empty())
        info.updateUrl = field("updateurl");
    info.author = field("author");
    info.description = field("description");
    return info;
}

SourceEngine::~SourceEngine() = default;

std::vector<SourceInfo> SourceEngine::sources() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sources;
}

bool SourceEngine::hasEnabledSource() const
{
    return enabledCount() > 0;
}

int SourceEngine::enabledCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    int count = 0;
    for (const auto &s : m_sources)
        if (s.enabled)
            ++count;
    return count;
}

void SourceEngine::notifyChanged()
{
    ChangedCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cb = m_changed;
    }
    if (cb)
        cb();
}

bool SourceEngine::importSource(const std::wstring &path,
                                std::wstring *error,
                                const std::wstring &url)
{
    bool ok = false;
    const std::string script = readScriptUtf8(path, ok);
    if (!ok) {
        if (error)
            *error = L"无法读取音源文件";
        return false;
    }
    if (script.size() > 4u * 1024u * 1024u) {
        if (error)
            *error = L"音源文件过大（超过 4MB）";
        return false;
    }
    SourceInfo info = parseScriptHeader(path, script);
    info.url = url;
    // 沙箱试运行校验：能注册 handler 并 inited 才算有效音源
    {
        auto sessionPtr = std::make_shared<JsSession>();
        JsSession &session = *sessionPtr;
        std::string sessionError;
        if (!startSession(session, info, script, 10000, sessionError)) {
            if (error)
                *error = L"音源校验失败：" + text::utf8ToWide(sessionError);
            return false;
        }
        info.platforms = platformsFromInited(session.initedJson);
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        bool replaced = false;
        for (auto &existing : m_sources) {
            if (existing.path == path) {
                info.enabled = existing.enabled;
                if (info.url.empty())
                    info.url = existing.url;
                existing = info;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            m_sources.push_back(info);
    }
    // notifyChanged 内部再锁 m_mutex：必须在锁外调用，
    // 否则重复导入同一音源（多选含重复/再次导入）直接死锁卡窗
    notifyChanged();
    return true;
}

bool SourceEngine::updateSource(const std::wstring &path,
                                const std::vector<std::uint8_t> &bytes,
                                std::wstring *error, bool *unchanged)
{
    if (unchanged)
        *unchanged = false;
    if (bytes.empty() || bytes.size() > 4u * 1024u * 1024u) {
        if (error)
            *error = L"音源文件为空或过大（超过 4MB）";
        return false;
    }
    std::vector<std::uint8_t> old;
    if (text::readFileBytes(path, old) && old == bytes) {
        if (unchanged)
            *unchanged = true;
        return true; // 已是最新，不动文件
    }
    const std::string script(bytes.begin(), bytes.end());
    SourceInfo info = parseScriptHeader(path, script);
    // 先沙箱校验新脚本，通过才替换，失败保留旧版
    {
        auto sessionPtr = std::make_shared<JsSession>();
        JsSession &session = *sessionPtr;
        std::string sessionError;
        if (!startSession(session, info, script, 10000, sessionError)) {
            if (error)
                *error = L"新版音源校验失败，已保留旧版：" +
                         text::utf8ToWide(sessionError);
            return false;
        }
        info.platforms = platformsFromInited(session.initedJson);
    }
    // 写临时文件再原子替换，避免写一半损坏旧版
    const std::wstring tmp = path + L".update.tmp";
    if (!text::writeFileBytes(tmp, bytes)) {
        if (error)
            *error = L"音源更新写入失败，已保留旧版";
        return false;
    }
    bool moved = false;
#ifdef _WIN32
    moved = ::MoveFileExW(tmp.c_str(), path.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
            != FALSE;
    if (!moved)
        ::DeleteFileW(tmp.c_str());
#else
    moved = std::rename(text::wideToUtf8(tmp).c_str(),
                        text::wideToUtf8(path).c_str()) == 0;
    if (!moved)
        std::remove(text::wideToUtf8(tmp).c_str());
#endif
    if (!moved) {
        if (error)
            *error = L"音源更新替换失败，已保留旧版";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &existing : m_sources) {
            if (existing.path == path) {
                info.enabled = existing.enabled;
                info.url = existing.url;
                existing = info;
                break;
            }
        }
    }
    notifyChanged();
    return true;
}

void SourceEngine::restoreSources(std::vector<SourceInfo> sources)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sources = std::move(sources);
    }
    notifyChanged();
}

void SourceEngine::removeSource(int index)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (index < 0 || index >= int(m_sources.size()))
            return;
        m_sources.erase(m_sources.begin() + index);
    }
    notifyChanged();
}

void SourceEngine::setEnabled(int index, bool enabled)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (index < 0 || index >= int(m_sources.size()) ||
            m_sources[size_t(index)].enabled == enabled)
            return;
        m_sources[size_t(index)].enabled = enabled;
    }
    notifyChanged();
}

void SourceEngine::moveSource(int index, int delta)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int target = index + delta;
        if (index < 0 || index >= int(m_sources.size()) || target < 0 ||
            target >= int(m_sources.size()))
            return;
        std::swap(m_sources[size_t(index)], m_sources[size_t(target)]);
    }
    notifyChanged();
}

ResolveResult SourceEngine::resolveMusicUrlSync(
    const std::string &source, const std::string &quality,
    const std::string &musicInfoJson, int timeoutMs)
{
    // 串行取链：并发调用（试听+下载/连点）排队，不同时跑多会话
    std::lock_guard<std::mutex> resolveLock(m_resolveMutex);
    ResolveResult result;
    const std::vector<SourceInfo> snapshot = sources();
    std::vector<SourceInfo> enabled;
    for (const auto &s : snapshot)
        if (s.enabled)
            enabled.push_back(s);
    if (enabled.empty()) {
        result.error = L"尚未导入音源，请到设置「音源」页导入音源文件";
        return result;
    }
    const auto start = std::chrono::steady_clock::now();
    std::wstring lastError;
    for (const auto &info : enabled) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
        const int remain = timeoutMs - int(elapsed);
        if (remain <= 0)
            break;
        bool ok = false;
        const std::string script = readScriptUtf8(info.path, ok);
        if (!ok) {
            lastError = info.name + L"：无法读取音源文件";
            continue;
        }
        std::wstring url;
        std::string error;
        if (resolveWithSource(info, script, source, quality, musicInfoJson,
                              remain, url, error)) {
            result.ok = true;
            result.url = url;
            result.sourceName = info.name;
            return result;
        }
        lastError = info.name + L"：" + text::utf8ToWide(error);
    }
    result.error = lastError.empty() ? L"取链失败" : lastError;
    return result;
}

void SourceEngine::resolveMusicUrl(const std::string &source,
                                   const std::string &quality,
                                   const std::string &musicInfoJson,
                                   ResolveCallback callback)
{
    std::thread([this, source, quality, musicInfoJson,
                 callback = std::move(callback)]() {
        ResolveResult result =
            resolveMusicUrlSync(source, quality, musicInfoJson);
        if (callback)
            callback(std::move(result));
    }).detach();
}

} // namespace online
