/*
 * @file    json.h
 * @brief   极简 JSON DOM / 解析器（零依赖）。
 *
 *          只实现 Graph 配置需要的功能：对象、数组、字符串（含 \uXXXX 转义）、
 *          整数/浮点数、bool、null。解析错误带行列号。
 *
 *          用法：
 *              zMedia::json::JsonValue root;
 *              std::string error;
 *              if (!zMedia::json::parse(text, root, &error)) { ... }
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_JSON_H_
#define MEDIAFILTER2_GRAPH_JSON_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace zMedia
{
namespace json
{

class JsonValue
{
public:
    enum class Type
    {
        Null,
        Bool,
        Int,
        Double,
        String,
        Array,
        Object,
    };

    JsonValue() = default;  // Null
    JsonValue(std::nullptr_t) {}
    JsonValue(bool value) : m_type(Type::Bool), m_bool(value) {}
    JsonValue(int value) : m_type(Type::Int), m_int(value) {}
    JsonValue(int64_t value) : m_type(Type::Int), m_int(value) {}
    JsonValue(double value) : m_type(Type::Double), m_double(value) {}
    JsonValue(std::string value) : m_type(Type::String), m_string(std::move(value)) {}
    JsonValue(const char* value) : m_type(Type::String), m_string(value ? value : "") {}

    static JsonValue makeArray()
    {
        JsonValue value;
        value.m_type = Type::Array;
        return value;
    }

    static JsonValue makeObject()
    {
        JsonValue value;
        value.m_type = Type::Object;
        return value;
    }

    Type type() const { return m_type; }

    bool isNull() const { return m_type == Type::Null; }
    bool isBool() const { return m_type == Type::Bool; }
    bool isInt() const { return m_type == Type::Int; }
    bool isDouble() const { return m_type == Type::Double; }
    bool isNumber() const { return m_type == Type::Int || m_type == Type::Double; }
    bool isString() const { return m_type == Type::String; }
    bool isArray() const { return m_type == Type::Array; }
    bool isObject() const { return m_type == Type::Object; }

    bool asBool(bool defaultValue = false) const
    {
        return m_type == Type::Bool ? m_bool : defaultValue;
    }

    int64_t asInt(int64_t defaultValue = 0) const
    {
        if (m_type == Type::Int)
            return m_int;
        if (m_type == Type::Double)
            return static_cast<int64_t>(m_double);
        return defaultValue;
    }

    double asDouble(double defaultValue = 0.0) const
    {
        if (m_type == Type::Double)
            return m_double;
        if (m_type == Type::Int)
            return static_cast<double>(m_int);
        return defaultValue;
    }

    const std::string& asString() const
    {
        static const std::string kEmpty;
        return m_type == Type::String ? m_string : kEmpty;
    }

    const std::vector<JsonValue>& asArray() const
    {
        static const std::vector<JsonValue> kEmpty;
        return m_type == Type::Array ? m_array : kEmpty;
    }

    std::vector<JsonValue>& asArray() { return m_array; }

    const std::map<std::string, JsonValue>& asObject() const
    {
        static const std::map<std::string, JsonValue> kEmpty;
        return m_type == Type::Object ? m_object : kEmpty;
    }

    std::map<std::string, JsonValue>& asObject() { return m_object; }

    bool has(const std::string& key) const
    {
        return m_type == Type::Object && m_object.find(key) != m_object.end();
    }

    /// 查找对象的字段，不存在或不是对象时返回 nullptr
    const JsonValue* find(const std::string& key) const
    {
        if (m_type != Type::Object)
            return nullptr;
        auto iter = m_object.find(key);
        return iter == m_object.end() ? nullptr : &iter->second;
    }

    size_t size() const
    {
        switch (m_type)
        {
        case Type::String: return m_string.size();
        case Type::Array:  return m_array.size();
        case Type::Object: return m_object.size();
        default:           return 0;
        }
    }

    bool empty() const { return size() == 0; }

    /// 设置对象的字段（仅当当前是 Object 时生效）
    void set(const std::string& key, JsonValue value)
    {
        if (m_type == Type::Object)
            m_object[key] = std::move(value);
    }

    /// 向数组追加元素（仅当当前是 Array 时生效）
    void push(JsonValue value)
    {
        if (m_type == Type::Array)
            m_array.push_back(std::move(value));
    }

private:
    Type        m_type   = Type::Null;
    bool        m_bool   = false;
    int64_t     m_int    = 0;
    double      m_double = 0.0;
    std::string m_string;
    std::vector<JsonValue>       m_array;
    std::map<std::string, JsonValue> m_object;
};

/**
 * @brief 解析 JSON 文本。
 * @param text   输入文本
 * @param out    解析结果
 * @param error  失败时写入错误信息（含行列号）
 * @return 是否解析成功
 */
bool parse(const std::string& text, JsonValue& out, std::string* error = nullptr);

/// 从文件读取并解析 JSON
bool parseFile(const std::string& path, JsonValue& out, std::string* error = nullptr);

} // namespace json
} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_JSON_H_
