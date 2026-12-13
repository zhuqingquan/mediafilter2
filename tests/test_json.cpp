/*
 * @file    test_json.cpp
 * @brief   内置 JSON 解析器单元测试。
 */
#include <cstdint>
#include <string>

#include "test_harness.h"

#include "mediafilter2/graph/json.h"

using namespace zMedia::json;

TEST_CASE(json_parse_basic_object)
{
    JsonValue root;
    std::string error;

    CHECK(parse(R"({
        "name": "graph",
        "count": 3,
        "ratio": 0.5,
        "enabled": true,
        "none": null,
        "list": [1, 2, 3],
        "nested": { "key": "value" }
    })", root, &error));
    CHECK(error.empty());
    CHECK(root.isObject());
    CHECK_EQ(root.size(), size_t(7));

    CHECK_EQ(root.find("name")->asString(), std::string("graph"));
    CHECK_EQ(root.find("count")->asInt(), int64_t(3));
    CHECK_NEAR(root.find("ratio")->asDouble(), 0.5, 1e-9);
    CHECK(root.find("enabled")->asBool());
    CHECK(root.find("none")->isNull());
    CHECK_EQ(root.find("list")->asArray().size(), size_t(3));
    CHECK_EQ(root.find("list")->asArray()[2].asInt(), int64_t(3));
    CHECK_EQ(root.find("nested")->find("key")->asString(), std::string("value"));

    CHECK(root.find("missing") == nullptr);
    CHECK(!root.has("missing"));
    CHECK(root.has("name"));
}

TEST_CASE(json_parse_escaping)
{
    JsonValue root;
    std::string error;

    CHECK(parse(R"({"s":"a\"b\\c\/d\n\t","u":"\u4f60\u597d","emoji":"\ud83d\ude00"})",
                root, &error));
    CHECK_EQ(root.find("s")->asString(), std::string("a\"b\\c/d\n\t"));
    CHECK_EQ(root.find("u")->asString(), std::string("你好"));
    CHECK_EQ(root.find("emoji")->asString(), std::string("\xF0\x9F\x98\x80"));
}

TEST_CASE(json_parse_numbers)
{
    JsonValue root;
    std::string error;

    CHECK(parse("[-1, 0, 2147483648, 1.5e3, -2E-2]", root, &error));
    const auto& values = root.asArray();
    CHECK_EQ(values.size(), size_t(5));
    CHECK_EQ(values[0].asInt(), int64_t(-1));
    CHECK_EQ(values[1].asInt(), int64_t(0));
    CHECK_EQ(values[2].asInt(), int64_t(2147483648LL));
    CHECK_NEAR(values[3].asDouble(), 1500.0, 1e-9);
    CHECK_NEAR(values[4].asDouble(), -0.02, 1e-12);
}

TEST_CASE(json_parse_empty_containers)
{
    JsonValue root;
    std::string error;

    CHECK(parse("{\"a\":{},\"b\":[]}", root, &error));
    CHECK(root.find("a")->isObject());
    CHECK(root.find("a")->empty());
    CHECK(root.find("b")->isArray());
    CHECK(root.find("b")->empty());
}

TEST_CASE(json_parse_errors)
{
    JsonValue root;
    std::string error;

    CHECK(!parse("", root, &error));
    CHECK(!error.empty());

    CHECK(!parse("{", root, &error));
    CHECK(!parse("{\"a\":1,}", root, &error));
    CHECK(!parse("[1,2", root, &error));
    CHECK(!parse("[1,2,]", root, &error));
    CHECK(!parse("\"abc", root, &error));
    CHECK(!parse("{\"a\" 1}", root, &error));
    CHECK(!parse("true false", root, &error));
    CHECK(!parse("tru", root, &error));
    CHECK(!parse("{\"a\":1} x", root, &error));

    // 错误信息中应带有行列号
    error.clear();
    CHECK(!parse("{\n  \"a\": ?\n}", root, &error));
    CHECK(error.find("第 2 行") != std::string::npos);
}

TEST_CASE(json_parse_utf8_bom)
{
    JsonValue root;
    std::string error;
    const std::string text = "\xEF\xBB\xBF{\"ok\":true}";
    CHECK(parse(text, root, &error));
    CHECK(root.find("ok")->asBool());
}
