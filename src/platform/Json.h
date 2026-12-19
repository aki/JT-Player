#pragma once
// 轻量 JSON（Win32 移植 W0，替代 QJsonDocument/QJsonObject/QJsonArray）。
// 设计对齐原版用法：
// - 对象保序（vector<pair>），stringify 按插入顺序输出；
//   注：Qt 的 QJsonObject 实际按 key 字母序输出，播放列表存盘时
//   PlaylistModel 按字母序插入以与 Qt 版文件逐字节一致，见其 save()。
// - stringify 为 QJsonDocument::Indented 风格：4 空格缩进、": " 分隔、
//   非 ASCII 原样 UTF-8 输出、整数值数字不带小数点（1 而非 1.0）。
// - 字符串内部 std::wstring；parse/stringify 边界为 UTF-8 std::string。
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace json {

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::wstring, Value>>;

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool v) : m_type(Type::Bool), m_bool(v) {}
    Value(double v) : m_type(Type::Number), m_number(v) {}
    Value(int v) : m_type(Type::Number), m_number(v) {}
    Value(long long v) : m_type(Type::Number), m_number(double(v)) {}
    Value(const wchar_t *v) : m_type(Type::String), m_string(v ? v : L"") {}
    Value(std::wstring v) : m_type(Type::String), m_string(std::move(v)) {}

    // 命名构造（bool 是关键字，故 boolean()）
    static Value null() { return Value(); }
    static Value boolean(bool v) { return Value(v); }
    static Value number(double v) { return Value(v); }
    static Value string(const std::wstring &v) { return Value(v); }
    static Value array(Array v) {
        Value out;
        out.m_type = Type::Array;
        out.m_array = std::move(v);
        return out;
    }
    static Value array(std::initializer_list<Value> v = {}) {
        return array(Array(v));
    }
    static Value object(Object v) {
        Value out;
        out.m_type = Type::Object;
        out.m_object = std::move(v);
        return out;
    }
    static Value object(
        std::initializer_list<std::pair<std::wstring, Value>> v = {}) {
        return object(Object(v));
    }

    Type type() const { return m_type; }
    bool isNull() const { return m_type == Type::Null; }
    bool isBool() const { return m_type == Type::Bool; }
    bool isNumber() const { return m_type == Type::Number; }
    bool isString() const { return m_type == Type::String; }
    bool isArray() const { return m_type == Type::Array; }
    bool isObject() const { return m_type == Type::Object; }

    // 类型不符时返回默认值（对齐 QJsonValue::toString/toDouble/toBool 习惯）
    std::wstring asString(const std::wstring &def = L"") const {
        return m_type == Type::String ? m_string : def;
    }
    double asNumber(double def = 0.0) const {
        return m_type == Type::Number ? m_number : def;
    }
    int asInt(int def = 0) const {
        return m_type == Type::Number ? int(m_number) : def;
    }
    bool asBool(bool def = false) const {
        return m_type == Type::Bool ? m_bool : def;
    }
    const Array &asArray() const {
        static const Array kEmpty;
        return m_type == Type::Array ? m_array : kEmpty;
    }
    const Object &asObject() const {
        static const Object kEmpty;
        return m_type == Type::Object ? m_object : kEmpty;
    }

    // 对象按 key 查找（非对象/无此 key -> nullptr）
    const Value *find(const std::wstring &key) const;
    Value *find(const std::wstring &key);
    // 对象设值：已有 key 原位替换（保序），没有则追加；非对象先转为空对象
    void set(const std::wstring &key, Value v);
    // 数组追加；非数组先转为空数组
    void push(Value v);

private:
    Type m_type = Type::Null;
    bool m_bool = false;
    double m_number = 0.0;
    std::wstring m_string;
    Array m_array;
    Object m_object;
};

// 解析 UTF-8 JSON（容忍首部 BOM）。语法错误/尾随内容/非法 UTF-8 -> nullopt。
// 支持全部转义与 \uXXXX（含代理对；孤立代理项替换为 U+FFFD）。
// 重复 key 后者覆盖前者（位置保留首次出现处，对齐 QJsonObject 插入语义）。
std::optional<Value> parse(const std::string &utf8);
// 同上，失败时 error 填 "offset N: ..." 便于排查。
std::optional<Value> parse(const std::string &utf8, std::string *error);

// 输出 UTF-8。stringify = Indented 风格（4 空格，文件存盘用）；
// stringifyCompact = 无空白（网络/日志用）。NaN/Inf 输出 null（同 Qt）。
std::string stringify(const Value &v);
std::string stringifyCompact(const Value &v);

} // namespace json
