#pragma once
// 平台文本/路径/文件基础层（Win32 移植 W0）。
// 内部字符串统一 std::wstring（Windows 上即 UTF-16）；与外界（JSON 文件、
// FFmpeg 标签等）交换时用 UTF-8。Windows 上走 Win32 API；非 Windows
// 给等价实现，使纯逻辑能在 Linux 上编译/单测。
#include <cstdint>
#include <string>
#include <vector>

namespace text {

// UTF-8 -> wstring。严格校验：非法序列返回空串（输入非空时可据此判断失败；
// 需要区分“空输入”与“解码失败”时用 tryUtf8ToWide）。
std::wstring utf8ToWide(const std::string &utf8);
bool tryUtf8ToWide(const std::string &utf8, std::wstring &out);
// wstring -> UTF-8。孤立代理项编码为 U+FFFD。
std::string wideToUtf8(const std::wstring &wide);
// GBK（CP936）-> wstring，老 .lrc 文件兜底。非法字节由系统替换，不失败。
std::wstring gbkToWide(const std::string &gbk);

// 去首尾空白（对齐 QString::trimmed 的 Unicode 空白集，含全角空格/BOM）。
std::wstring trim(const std::wstring &s);
// 仅 ASCII A-Z 小写化（扩展名、codec 名、标签 key 用）。
std::wstring toLowerAscii(const std::wstring &s);
// 宽字符小写化（路径/过滤比较用，对齐 Qt::CaseInsensitive 的近似；
// Windows 默认 C locale 下实际只处理 ASCII + 系统 towlower 映射）。
std::wstring toLower(const std::wstring &s);

// 路径拆分：分隔符 '/' 与 '\\' 都认（Qt 存盘路径是 '/'，Win32 两者都接受）。
// extensionLower: 文件名最后一个 '.' 之后的小写扩展名（无点/点在末尾 -> 空），
//   对齐 QFileInfo::suffix().toLower()；目录名里的点不算。
// fileName: 最后一段（对齐 QFileInfo::fileName，尾部分隔符先剥掉）。
// dirName: 父目录（无目录部分 -> 空串；"C:\\a.mp3" -> "C:"，拼回用 joinPath）。
// baseName: 文件名去掉最后一个扩展名（对齐 QFileInfo::completeBaseName，
//   "a.tar.mp3" -> "a.tar"，无扩展名 -> fileName）。
std::wstring extensionLower(const std::wstring &path);
std::wstring fileName(const std::wstring &path);
std::wstring dirName(const std::wstring &path);
std::wstring baseName(const std::wstring &path);
// 拼路径：dir 为空返回 name；dir 以分隔符结尾直接接；否则补 '/'。
std::wstring joinPath(const std::wstring &dir, const std::wstring &name);
// 对齐 QDir::cleanPath：分隔符统一 '/'、合并重复分隔符、词法解析 '.'/'..'
// （不越过根/盘符，相对路径开头的 '..' 保留）、去尾部分隔符（根除外）。
// Qt 版播放列表存盘路径即 cleanPath 形式，移植版保持一致。
std::wstring cleanPath(const std::wstring &path);

// 应用数据目录，与 Qt 版 QStandardPaths::AppDataLocation 完全兼容：
// Qt 在 Windows 上是 %APPDATA%（Roaming）后依次追加 organizationName 与
// applicationName；原版 main.cpp 两者都设为 "JT Player"，故实际路径为
//   %APPDATA%/JT Player/JT Player
// （双层同名，不是单层）。这样 Win32 版直接读到 Qt 版的
// playlist.json / state.json / lyrics-cache。返回 '/' 分隔形式（同 Qt）。
std::wstring appDataDir();

// 文件读写（二进制）。writeFileBytes 截断/新建，并自动建父目录。
bool readFileBytes(const std::wstring &path, std::vector<std::uint8_t> &out);
bool writeFileBytes(const std::wstring &path,
                    const std::vector<std::uint8_t> &data);
bool writeFileBytes(const std::wstring &path, const std::string &data);
// 路径存在（文件或目录均算，对齐 QFile::exists）。
bool fileExists(const std::wstring &path);
bool isDirectory(const std::wstring &path);
// 递归建目录（对齐 QDir().mkpath），已存在视为成功。
bool ensureDir(const std::wstring &dir);

} // namespace text
