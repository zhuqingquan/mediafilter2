/*
 * @file    json.cpp
 * @brief   极简 JSON 解析器实现。
 */
#include "mediafilter2/graph/json.h"

#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace zMedia
{
namespace json
{
namespace
{

constexpr int kMaxDepth = 128;

class Parser
{
public:
    Parser(const char* begin, const char* end) : m_begin(begin), m_cursor(begin), m_end(end) {}

    bool parseDocument(JsonValue& out)
    {
        // 跳过 UTF-8 BOM
        if (m_end - m_cursor >= 3
            && static_cast<unsigned char>(m_cursor[0]) == 0xEF
            && static_cast<unsigned char>(m_cursor[1]) == 0xBB
            && static_cast<unsigned char>(m_cursor[2]) == 0xBF)
        {
            m_cursor += 3;
        }

        skipWhitespace();
        if (!parseValue(out, 0))
            return false;
        skipWhitespace();
        if (m_cursor != m_end)
            return fail("文档末尾存在多余内容");
        return true;
    }

    const std::string& error() const { return m_error; }

private:
    bool parseValue(JsonValue& out, int depth)
    {
        if (depth > kMaxDepth)
            return fail("嵌套层级过深");
        if (m_cursor == m_end)
            return fail("意外的输入结束");

        switch (*m_cursor)
        {
        case '{': return parseObject(out, depth);
        case '[': return parseArray(out, depth);
        case '"':
        {
            std::string text;
            if (!parseString(text))
                return false;
            out = JsonValue(std::move(text));
            return true;
        }
        case 't': return parseLiteral("true", JsonValue(true), out);
        case 'f': return parseLiteral("false", JsonValue(false), out);
        case 'n': return parseLiteral("null", JsonValue(), out);
        default:
            return parseNumber(out);
        }
    }

    bool parseObject(JsonValue& out, int depth)
    {
        ++m_cursor;  // '{'
        JsonValue object = JsonValue::makeObject();

        skipWhitespace();
        if (m_cursor != m_end && *m_cursor == '}')
        {
            ++m_cursor;
            out = std::move(object);
            return true;
        }

        for (;;)
        {
            skipWhitespace();
            if (m_cursor == m_end || *m_cursor != '"')
                return fail("对象的 key 必须是字符串");

            std::string key;
            if (!parseString(key))
                return false;

            skipWhitespace();
            if (!expect(':'))
                return false;

            skipWhitespace();
            JsonValue value;
            if (!parseValue(value, depth + 1))
                return false;
            object.set(key, std::move(value));

            skipWhitespace();
            if (m_cursor == m_end)
                return fail("对象缺少结束的 '}'");

            if (*m_cursor == ',')
            {
                ++m_cursor;
                skipWhitespace();
                if (m_cursor != m_end && *m_cursor == '}')
                    return fail("对象中不允许出现多余的逗号");
                continue;
            }
            if (*m_cursor == '}')
            {
                ++m_cursor;
                break;
            }
            return fail("对象中缺少 ',' 或 '}'");
        }

        out = std::move(object);
        return true;
    }

    bool parseArray(JsonValue& out, int depth)
    {
        ++m_cursor;  // '['
        JsonValue array = JsonValue::makeArray();

        skipWhitespace();
        if (m_cursor != m_end && *m_cursor == ']')
        {
            ++m_cursor;
            out = std::move(array);
            return true;
        }

        for (;;)
        {
            skipWhitespace();
            JsonValue value;
            if (!parseValue(value, depth + 1))
                return false;
            array.push(std::move(value));

            skipWhitespace();
            if (m_cursor == m_end)
                return fail("数组缺少结束的 ']'");

            if (*m_cursor == ',')
            {
                ++m_cursor;
                skipWhitespace();
                if (m_cursor != m_end && *m_cursor == ']')
                    return fail("数组中不允许出现多余的逗号");
                continue;
            }
            if (*m_cursor == ']')
            {
                ++m_cursor;
                break;
            }
            return fail("数组中缺少 ',' 或 ']'");
        }

        out = std::move(array);
        return true;
    }

    bool parseString(std::string& out)
    {
        ++m_cursor;  // '"'
        out.clear();

        while (m_cursor != m_end)
        {
            const unsigned char c = static_cast<unsigned char>(*m_cursor);
            if (c == '"')
            {
                ++m_cursor;
                return true;
            }
            if (c == '\\')
            {
                ++m_cursor;
                if (!parseEscape(out))
                    return false;
                continue;
            }
            if (c < 0x20)
                return fail("字符串中不允许出现控制字符");
            out.push_back(static_cast<char>(c));
            ++m_cursor;
        }
        return fail("字符串缺少结束的双引号");
    }

    bool parseEscape(std::string& out)
    {
        if (m_cursor == m_end)
            return fail("转义序列不完整");

        const char c = *m_cursor++;
        switch (c)
        {
        case '"':  out.push_back('"');  return true;
        case '\\': out.push_back('\\'); return true;
        case '/':  out.push_back('/');  return true;
        case 'b':  out.push_back('\b'); return true;
        case 'f':  out.push_back('\f'); return true;
        case 'n':  out.push_back('\n'); return true;
        case 'r':  out.push_back('\r'); return true;
        case 't':  out.push_back('\t'); return true;
        case 'u':  return parseUnicodeEscape(out);
        default:
            return fail("非法的转义字符");
        }
    }

    bool parseUnicodeEscape(std::string& out)
    {
        uint32_t codePoint = 0;
        if (!parseHex4(codePoint))
            return false;

        // 代理对：高代理 + \uXXXX 低代理
        if (codePoint >= 0xD800 && codePoint <= 0xDBFF)
        {
            if (m_end - m_cursor < 2 || m_cursor[0] != '\\' || m_cursor[1] != 'u')
                return fail("Unicode 代理对不完整");
            m_cursor += 2;

            uint32_t low = 0;
            if (!parseHex4(low))
                return false;
            if (low < 0xDC00 || low > 0xDFFF)
                return fail("Unicode 低代理不合法");

            codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
        }
        else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF)
        {
            return fail("Unicode 低代理不能单独出现");
        }

        appendUtf8(out, codePoint);
        return true;
    }

    bool parseHex4(uint32_t& value)
    {
        value = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (m_cursor == m_end)
                return fail("\\u 转义需要 4 个十六进制数字");

            const char c = *m_cursor;
            uint32_t digit = 0;
            if (c >= '0' && c <= '9')
                digit = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                digit = static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                digit = static_cast<uint32_t>(c - 'A' + 10);
            else
                return fail("\\u 转义包含非十六进制字符");

            value = (value << 4) | digit;
            ++m_cursor;
        }
        return true;
    }

    static void appendUtf8(std::string& out, uint32_t codePoint)
    {
        if (codePoint <= 0x7F)
        {
            out.push_back(static_cast<char>(codePoint));
        }
        else if (codePoint <= 0x7FF)
        {
            out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
            out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
        }
        else if (codePoint <= 0xFFFF)
        {
            out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
            out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
            out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
        }
    }

    bool parseNumber(JsonValue& out)
    {
        const char* start = m_cursor;

        if (m_cursor != m_end && *m_cursor == '-')
            ++m_cursor;

        bool hasIntegerDigits = false;
        while (m_cursor != m_end && std::isdigit(static_cast<unsigned char>(*m_cursor)))
        {
            ++m_cursor;
            hasIntegerDigits = true;
        }
        if (!hasIntegerDigits)
            return fail("数字格式不正确");

        bool isDouble = false;
        if (m_cursor != m_end && *m_cursor == '.')
        {
            isDouble = true;
            ++m_cursor;
            bool hasFractionDigits = false;
            while (m_cursor != m_end && std::isdigit(static_cast<unsigned char>(*m_cursor)))
            {
                ++m_cursor;
                hasFractionDigits = true;
            }
            if (!hasFractionDigits)
                return fail("小数点后缺少数字");
        }

        if (m_cursor != m_end && (*m_cursor == 'e' || *m_cursor == 'E'))
        {
            isDouble = true;
            ++m_cursor;
            if (m_cursor != m_end && (*m_cursor == '+' || *m_cursor == '-'))
                ++m_cursor;
            bool hasExponentDigits = false;
            while (m_cursor != m_end && std::isdigit(static_cast<unsigned char>(*m_cursor)))
            {
                ++m_cursor;
                hasExponentDigits = true;
            }
            if (!hasExponentDigits)
                return fail("指数部分缺少数字");
        }

        const std::string token(start, m_cursor);
        if (!isDouble)
        {
            errno = 0;
            char* endPtr = nullptr;
            const long long value = std::strtoll(token.c_str(), &endPtr, 10);
            if (errno == ERANGE)
            {
                out = JsonValue(std::strtod(token.c_str(), nullptr));
                return true;
            }
            out = JsonValue(static_cast<int64_t>(value));
            return true;
        }

        out = JsonValue(std::strtod(token.c_str(), nullptr));
        return true;
    }

    bool parseLiteral(const char* literal, const JsonValue& value, JsonValue& out)
    {
        const size_t length = std::strlen(literal);
        if (static_cast<size_t>(m_end - m_cursor) < length
            || std::memcmp(m_cursor, literal, length) != 0)
        {
            return fail("非法的字面量");
        }
        m_cursor += length;
        out = value;
        return true;
    }

    void skipWhitespace()
    {
        while (m_cursor != m_end)
        {
            const char c = *m_cursor;
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                ++m_cursor;
            else
                break;
        }
    }

    bool expect(char c)
    {
        if (m_cursor == m_end || *m_cursor != c)
        {
            std::string message = "期望字符 '";
            message.push_back(c);
            message += "'";
            return fail(message);
        }
        ++m_cursor;
        return true;
    }

    bool fail(const std::string& message)
    {
        if (!m_error.empty())
            return false;

        int line = 1;
        int column = 1;
        for (const char* p = m_begin; p < m_cursor && p < m_end; ++p)
        {
            if (*p == '\n')
            {
                ++line;
                column = 1;
            }
            else
            {
                ++column;
            }
        }

        m_error = "JSON 解析错误（第 " + std::to_string(line) + " 行第 "
                + std::to_string(column) + " 列）：" + message;
        return false;
    }

private:
    const char* m_begin;
    const char* m_cursor;
    const char* m_end;
    std::string m_error;
};

} // namespace

bool parse(const std::string& text, JsonValue& out, std::string* error)
{
    Parser parser(text.data(), text.data() + text.size());
    if (!parser.parseDocument(out))
    {
        if (error != nullptr)
            *error = parser.error();
        return false;
    }
    if (error != nullptr)
        error->clear();
    return true;
}

bool parseFile(const std::string& path, JsonValue& out, std::string* error)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        if (error != nullptr)
            *error = "无法打开 JSON 文件: " + path;
        return false;
    }

    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return parse(buffer.str(), out, error);
}

} // namespace json
} // namespace zMedia
