#include "lyrics/LyricsModel.h"

#include <algorithm>
#include <cstdlib>

#include "platform/Text.h"

namespace {

bool isDigit(wchar_t c) { return c >= L'0' && c <= L'9'; }

// 在 s[pos]=='[' 处尝试匹配时间标签 [mm:ss] / [mm:ss.xx] / [mm:ss:xx]，
// 语义对齐 Qt 版正则 \[(\d+):(\d{1,2})(?:[.:](\d{1,3}))?\]（含回溯失败情形：
// 秒/小数位数字超长、'.' 后无数字等均不匹配）。成功返回标签总长并填 seconds。
std::size_t matchTimeTag(const std::wstring &s, std::size_t pos,
                         double &seconds)
{
    const std::size_t n = s.size();
    std::size_t i = pos + 1; // 跳过 '['
    // 分钟 \d+
    if (i >= n || !isDigit(s[i]))
        return 0;
    long minutes = 0;
    while (i < n && isDigit(s[i])) {
        minutes = minutes * 10 + (s[i] - L'0');
        ++i;
    }
    if (i >= n || s[i] != L':')
        return 0;
    ++i;
    // 秒 \d{1,2}：第 3 位仍是数字则整体不匹配（正则回溯也救不回）
    if (i >= n || !isDigit(s[i]))
        return 0;
    long sec = s[i++] - L'0';
    if (i < n && isDigit(s[i])) {
        sec = sec * 10 + (s[i++] - L'0');
        if (i < n && isDigit(s[i]))
            return 0;
    }
    double t = minutes * 60.0 + double(sec);
    // 可选小数 (?:[.:](\d{1,3}))?
    if (i < n && (s[i] == L'.' || s[i] == L':')) {
        std::size_t j = i + 1;
        if (j >= n || !isDigit(s[j]))
            return 0; // '.' 后无数字：无小数分支也过不了 ']'，不匹配
        long frac = 0;
        double scale = 1.0;
        int digits = 0;
        while (j < n && isDigit(s[j]) && digits < 3) {
            frac = frac * 10 + (s[j++] - L'0');
            scale *= 10.0;
            ++digits;
        }
        if (j < n && isDigit(s[j]))
            return 0; // 小数超过 3 位，不匹配
        // 1 位=十分秒，2 位=百分秒，3 位=毫秒
        t += frac / scale;
        i = j;
    }
    if (i >= n || s[i] != L']')
        return 0;
    seconds = t;
    return i + 1 - pos;
}

// 在一行里找第一个元信息标签 \[(ti|ar|al|offset|by|length):([^\]]*)\]
// （大小写不敏感），对齐 Qt 版 metaTag 正则。命中填 key（小写）/value（trim）。
bool matchMetaTag(const std::wstring &row, std::wstring &key,
                  std::wstring &value)
{
    static const wchar_t *kKeys[] = {L"ti", L"ar", L"al",
                                     L"offset", L"by", L"length"};
    for (std::size_t pos = row.find(L'['); pos != std::wstring::npos;
         pos = row.find(L'[', pos + 1)) {
        for (const wchar_t *k : kKeys) {
            const std::size_t klen = std::char_traits<wchar_t>::length(k);
            if (pos + 1 + klen >= row.size())
                continue;
            bool same = true;
            for (std::size_t i = 0; i < klen; ++i) {
                wchar_t c = row[pos + 1 + i];
                if (c >= L'A' && c <= L'Z')
                    c = wchar_t(c - L'A' + L'a');
                if (c != k[i]) {
                    same = false;
                    break;
                }
            }
            if (!same || row[pos + 1 + klen] != L':')
                continue;
            const std::size_t valueBegin = pos + 1 + klen + 1;
            const std::size_t close = row.find(L']', valueBegin);
            if (close == std::wstring::npos)
                continue;
            key = k;
            value = text::trim(row.substr(valueBegin, close - valueBegin));
            return true;
        }
    }
    return false;
}

// 对齐 QString::toDouble：整串（trim 后）须为合法数字，否则 0
double parseDoubleStrict(const std::wstring &s)
{
    if (s.empty())
        return 0.0;
    wchar_t *end = nullptr;
    const double v = std::wcstod(s.c_str(), &end);
    if (!end || *end != L'\0')
        return 0.0;
    return v;
}

} // namespace

int LyricsModel::indexAt(double seconds) const
{
    if (m_lines.empty() || seconds < m_lines.front().time)
        return -1;
    // 最后一个 time <= seconds 的行
    const auto it = std::upper_bound(
        m_lines.begin(), m_lines.end(), seconds,
        [](double value, const Line &line) { return value < line.time; });
    return int(it - m_lines.begin()) - 1;
}

void LyricsModel::setPosition(double seconds)
{
    const int idx = indexAt(seconds);
    if (idx == m_current)
        return;
    m_current = idx;
    fireCurrent();
}

void LyricsModel::clear()
{
    if (m_lines.empty() && m_current < 0 && m_sourceLabel.empty())
        return;
    m_lines.clear();
    m_current = -1;
    m_sourceLabel.clear();
    m_title.clear();
    m_artist.clear();
    m_album.clear();
    fireLyrics();
    fireCurrent();
}

void LyricsModel::setStatusLabel(const std::wstring &label)
{
    if (m_sourceLabel == label)
        return;
    m_sourceLabel = label;
    fireLyrics();
}

bool LyricsModel::readLocalLyricsText(const std::wstring &trackPath,
                                      std::wstring &outText)
{
    if (trackPath.empty())
        return false;
    const std::wstring dir = text::dirName(trackPath);
    const std::wstring base = text::baseName(trackPath);
    const std::wstring candidates[2] = {
        text::joinPath(dir, base + L".lrc"),
        text::joinPath(dir, base + L".LRC"),
    };
    for (const std::wstring &path : candidates) {
        std::vector<std::uint8_t> raw;
        if (!text::readFileBytes(path, raw))
            continue;
        const std::string bytes(raw.begin(), raw.end());
        if (!text::tryUtf8ToWide(bytes, outText))
            outText = text::gbkToWide(bytes); // 老歌词文件常见 GBK
        return true;
    }
    return false;
}

bool LyricsModel::loadForTrack(const std::wstring &trackPath)
{
    std::wstring text;
    if (!readLocalLyricsText(trackPath, text)) {
        clear();
        return false;
    }
    return loadFromText(text, L"本地歌词 · .lrc");
}

bool LyricsModel::loadFromText(const std::wstring &textIn,
                               const std::wstring &sourceLabel)
{
    std::wstring text = textIn;
    if (!text.empty() && text[0] == L'\uFEFF')
        text.erase(0, 1); // UTF-8 BOM 解码残留（QStringDecoder 会剥掉）

    std::vector<Line> lines;
    std::wstring title, artist, album;
    double offsetSec = 0.0;

    std::size_t rowBegin = 0;
    while (rowBegin <= text.size()) {
        std::size_t rowEnd = text.find(L'\n', rowBegin);
        if (rowEnd == std::wstring::npos)
            rowEnd = text.size();
        std::wstring row = text.substr(rowBegin, rowEnd - rowBegin);
        if (!row.empty() && row.back() == L'\r')
            row.pop_back();
        rowBegin = rowEnd + 1;

        // 一行可多个时间标签（副歌重复），全局扫描
        std::vector<double> times;
        std::wstring lyric;
        lyric.reserve(row.size());
        for (std::size_t i = 0; i < row.size();) {
            double t = 0.0;
            const std::size_t tagLen =
                row[i] == L'[' ? matchTimeTag(row, i, t) : 0;
            if (tagLen > 0) {
                times.push_back(t);
                i += tagLen;
            } else {
                lyric.push_back(row[i]);
                ++i;
            }
        }
        if (!times.empty()) {
            lyric = text::trim(lyric);
            if (lyric.empty())
                continue; // 纯时间标签的空行不占行
            for (double t : times)
                lines.push_back(Line{t, lyric});
            continue;
        }

        std::wstring key, value;
        if (matchMetaTag(row, key, value)) {
            if (key == L"ti")
                title = value;
            else if (key == L"ar")
                artist = value;
            else if (key == L"al")
                album = value;
            else if (key == L"offset")
                offsetSec = parseDoubleStrict(value) / 1000.0; // 毫秒，正值歌词提前
            // by/length 解析但不用（同 Qt 版）
        }
        if (rowEnd == text.size())
            break;
    }

    if (lines.empty()) {
        clear();
        return false;
    }
    if (offsetSec != 0.0) {
        for (Line &line : lines)
            line.time = (std::max)(0.0, line.time - offsetSec);
    }
    std::stable_sort(lines.begin(), lines.end(),
                     [](const Line &a, const Line &b) { return a.time < b.time; });

    m_lines = std::move(lines);
    m_current = -1;
    m_sourceLabel = sourceLabel;
    m_title = title;
    m_artist = artist;
    m_album = album;
    fireLyrics();
    fireCurrent();
    return true;
}
