#include <drogon/JsonValue.h>
#include <drogon/utils/JsonBinding.h>
#include <drogon/utils/JsonSerialize.h>

#include "../lib/src/SimdJsonBridge.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_checks;                                                     \
        if (!(cond))                                                    \
        {                                                               \
            ++g_failures;                                               \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__         \
                      << "  " << #cond << "\n";                         \
        }                                                               \
    } while (0)

using drogon::JsonValue;

static std::string nestedArray(std::size_t depth)
{
    std::string text;
    text.append(depth, '[');
    text.push_back('1');
    text.append(depth, ']');
    return text;
}

struct BindingPoint
{
    int x{};
    int y{};
};
struct BindingLookupPoint
{
    int x{};
    int y{};
};
struct BindingLine
{
    BindingPoint a{};
    BindingPoint b{};
    std::string name;
};

namespace drogon::detail
{
template <>
struct JsonDeserializeTraits<BindingPoint>
{
    static bool read(JsonReader &reader, BindingPoint &out)
    {
        if (!reader.enterObject())
            return false;
        BindingPoint tmp{};
        bool hasX = false;
        bool hasY = false;
        while (reader.nextObjectField())
        {
            const std::string name{reader.fieldName()};
            if (name == "x")
                hasX = JsonDeserializeTraits<int>::read(reader, tmp.x);
            else if (name == "y")
                hasY = JsonDeserializeTraits<int>::read(reader, tmp.y);
            if (reader.failed())
                return false;
        }
        if (reader.failed() || !reader.leaveObject())
            return false;
        if (!hasX)
            return reader.failWith("json binding: missing field x");
        if (!hasY)
            return reader.failWith("json binding: missing field y");
        out = tmp;
        return true;
    }
};
template <>
struct JsonDeserializeTraits<BindingLookupPoint>
{
    static bool read(JsonReader &reader, BindingLookupPoint &out)
    {
        BindingLookupPoint tmp{};
        bool hasX = false;
        bool hasY = false;
        if (reader.findField("x"))
        {
            hasX = JsonDeserializeTraits<int>::read(reader, tmp.x);
            if (!reader.leaveField())
                return false;
        }
        else if (reader.failed())
        {
            return false;
        }
        if (reader.findField("y"))
        {
            hasY = JsonDeserializeTraits<int>::read(reader, tmp.y);
            if (!reader.leaveField())
                return false;
        }
        else if (reader.failed())
        {
            return false;
        }
        if (!hasX)
            return reader.failWith("json binding: missing field x");
        if (!hasY)
            return reader.failWith("json binding: missing field y");
        out = tmp;
        return true;
    }
};
template <>
struct JsonDeserializeTraits<BindingLine>
{
    static bool read(JsonReader &reader, BindingLine &out)
    {
        if (!reader.enterObject())
            return false;
        BindingLine tmp{};
        bool hasA = false;
        bool hasB = false;
        bool hasName = false;
        while (reader.nextObjectField())
        {
            const std::string name{reader.fieldName()};
            if (name == "a")
                hasA = JsonDeserializeTraits<BindingPoint>::read(reader,
                                                                 tmp.a);
            else if (name == "b")
                hasB = JsonDeserializeTraits<BindingPoint>::read(reader,
                                                                 tmp.b);
            else if (name == "name")
                hasName =
                    JsonDeserializeTraits<std::string>::read(reader,
                                                             tmp.name);
            if (reader.failed())
                return false;
        }
        if (reader.failed() || !reader.leaveObject())
            return false;
        if (!hasA || !hasB || !hasName)
            return reader.failWith("json binding: missing field");
        out = tmp;
        return true;
    }
};
}  // namespace drogon::detail

static void depthHistoryTests()
{
    // Fresh thread: thread-local parser history starts empty here.
    std::thread worker([]() {
        const std::string shallow =
            "\"" + std::string(200, 'a') + "\"";
        drogon::JsonValueParseOptions shallowOptions;
        shallowOptions.maxDepth = 2;
        JsonValue out;
        CHECK(JsonValue::tryParse(shallow, out, nullptr, shallowOptions));
        drogon::JsonValueParseOptions deepOptions;
        deepOptions.maxDepth = 512;
        const std::string nested = nestedArray(40);
        CHECK(JsonValue::tryParse(nested, out, nullptr, deepOptions));
        CHECK(JsonValue::tryParseOnDemand(shallow, out, nullptr,
                                          shallowOptions));
        CHECK(JsonValue::tryParseOnDemand(nested, out, nullptr,
                                          deepOptions));
    });
    worker.join();
}

static void capTests()
{
    drogon::JsonValueParseOptions tinyBytes;
    tinyBytes.maxBytes = 16;
    JsonValue out;
    CHECK(!JsonValue::tryParse("{\"a\":123456789012345}", out, nullptr,
                               tinyBytes));
    CHECK(!JsonValue::tryParseOnDemand("{\"a\":123456789012345}", out,
                                       nullptr, tinyBytes));
    CHECK(JsonValue::tryParse("{\"a\":1}", out, nullptr, tinyBytes));
    CHECK(JsonValue::tryParseOnDemand("{\"a\":1}", out, nullptr,
                                      tinyBytes));

    drogon::JsonValueParseOptions depthOk;
    depthOk.maxDepth = 2;
    CHECK(JsonValue::tryParse("[[1]]", out, nullptr, depthOk));
    CHECK(JsonValue::tryParseOnDemand("[[1]]", out, nullptr, depthOk));
    drogon::JsonValueParseOptions depthBad;
    depthBad.maxDepth = 1;
    CHECK(!JsonValue::tryParse("[[1]]", out, nullptr, depthBad));
    CHECK(!JsonValue::tryParseOnDemand("[[1]]", out, nullptr, depthBad));
    drogon::JsonValueParseOptions depth40;
    depth40.maxDepth = 10;
    CHECK(!JsonValue::tryParse(nestedArray(40), out, nullptr, depth40));
    CHECK(!JsonValue::tryParseOnDemand(nestedArray(40), out, nullptr,
                                       depth40));

    drogon::JsonValueParseOptions elementsOk;
    elementsOk.maxElements = 4;
    CHECK(JsonValue::tryParse("[1,2,3]", out, nullptr, elementsOk));
    CHECK(JsonValue::tryParseOnDemand("[1,2,3]", out, nullptr,
                                      elementsOk));
    drogon::JsonValueParseOptions elementsBad;
    elementsBad.maxElements = 3;
    CHECK(!JsonValue::tryParse("[1,2,3]", out, nullptr, elementsBad));
    CHECK(!JsonValue::tryParseOnDemand("[1,2,3]", out, nullptr,
                                       elementsBad));
}

static void retainedTests()
{
    const std::string big = "\"" + std::string(8192, 'b') + "\"";
    drogon::JsonValueParseOptions ceiling;
    ceiling.maxRetainedBytes = 1024;
    JsonValue out;
    CHECK(JsonValue::tryParse(big, out, nullptr, ceiling));
    CHECK(drogon::detail::simdjsonDomParserRetainedCapacity() <= 1024);
    CHECK(JsonValue::tryParse("{\"a\":1}", out, nullptr, ceiling));
    CHECK(JsonValue::tryParse(big, out, nullptr, ceiling));
    CHECK(drogon::detail::simdjsonDomParserRetainedCapacity() <= 1024);

    CHECK(JsonValue::tryParseOnDemand(big, out, nullptr, ceiling));
    CHECK(drogon::detail::simdjsonOnDemandParserRetainedCapacity() <=
          1024);
    CHECK(JsonValue::tryParseOnDemand("{\"a\":1}", out, nullptr, ceiling));
    CHECK(JsonValue::tryParseOnDemand(big, out, nullptr, ceiling));
    CHECK(drogon::detail::simdjsonOnDemandParserRetainedCapacity() <=
          1024);

    drogon::JsonValueParseOptions unlimited;
    unlimited.maxRetainedBytes = 0;
    CHECK(JsonValue::tryParse(big, out, nullptr, unlimited));
    CHECK(drogon::detail::simdjsonDomParserRetainedCapacity() >= 4096);
}

static void bigintTests()
{
    JsonValue out;
    CHECK(JsonValue::tryParse("{\"id\":18446744073709551616}", out));
    CHECK(out["id"].type() == JsonValue::Type::Double);
    CHECK(out["id"] == JsonValue(18446744073709551616.0));
    CHECK(JsonValue::tryParseOnDemand("{\"id\":18446744073709551616}",
                                      out));
    CHECK(out["id"].type() == JsonValue::Type::Double);
    CHECK(JsonValue::tryParseOnDemand("18446744073709551616", out));
    CHECK(out.type() == JsonValue::Type::Double);
    CHECK(out == JsonValue(18446744073709551616.0));
    CHECK(JsonValue::tryParse("{\"id\":-18446744073709551616}", out));
    CHECK(out["id"] == JsonValue(-18446744073709551616.0));
    CHECK(JsonValue::tryParseOnDemand("-18446744073709551616", out));
    CHECK(out == JsonValue(-18446744073709551616.0));

    drogon::JsonValueParseOptions strict;
    strict.bigintAsDouble = false;
    CHECK(!JsonValue::tryParse("{\"id\":18446744073709551616}", out,
                               nullptr, strict));
    CHECK(!JsonValue::tryParseOnDemand("{\"id\":18446744073709551616}",
                                       out, nullptr, strict));
    CHECK(!JsonValue::tryParseOnDemand("18446744073709551616", out,
                                       nullptr, strict));
}

static void floatWriterTests()
{
    CHECK(JsonValue(0.1).toJsonString() == "0.1");
    CHECK(JsonValue(1.0).toJsonString() == "1.0");
    CHECK(JsonValue(2.0).toJsonString() == "2.0");
    CHECK(JsonValue(-0.0).toJsonString() == "-0.0");
    CHECK(JsonValue(1e20).toJsonString() == "1e+20");
    const double inf = (std::numeric_limits<double>::infinity)();
    const double nan = std::nan("");
    CHECK(JsonValue(inf).toJsonString() == "null");
    CHECK(JsonValue(nan).toJsonString() == "null");
    CHECK(drogon::json::toJsonString(inf) == "null");
    CHECK(drogon::json::toJsonString(nan) == "null");
    CHECK(drogon::json::toJsonString(0.1) == "0.1");
    CHECK(drogon::json::toJsonString(0.1f) == "0.1");
    CHECK(drogon::json::toJsonString(2.0f) == "2.0");
    CHECK(drogon::json::toJsonString(1.5) == "1.5");
    CHECK(drogon::json::toJsonString(1e20) == "1e+20");

    const std::vector<double> values{0.1, 1.0, 2.5, -0.0, 1e20, 1e-7,
                                     123456.789};
    for (const double value : values)
    {
        CHECK(JsonValue(value).toJsonString() ==
              drogon::json::toJsonString(value));
    }

    drogon::JsonValueWriteOptions significant;
    significant.precision = 2;
    CHECK(JsonValue(1.2345).toJsonString(significant) == "1.2");
    drogon::JsonValueWriteOptions decimal;
    decimal.precisionType =
        drogon::JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces;
    decimal.precision = 2;
    CHECK(JsonValue(1.2345).toJsonString(decimal) == "1.23");
    CHECK(JsonValue(1.2).toJsonString(decimal) == "1.2");
    CHECK(JsonValue(1.0).toJsonString(decimal) == "1.0");
    CHECK(JsonValue(100.0).toJsonString(decimal) == "100.0");
    drogon::JsonValueWriteOptions decimal0;
    decimal0.precisionType =
        drogon::JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces;
    decimal0.precision = 0;
    CHECK(JsonValue(2.0).toJsonString(decimal0) == "2");

    JsonValue roundTrip;
    CHECK(JsonValue::tryParse(JsonValue(1.0).toJsonString(), roundTrip));
    CHECK(roundTrip.type() == JsonValue::Type::Double);
}

static void escapeTests()
{
    const std::string tricky("a\"b\\c\nd\te\bf\fg\rh\x01i");
    const std::string trickyExpected =
        "\"a\\\"b\\\\c\\nd\\te\\bf\\fg\\rh\\u0001i\"";
    CHECK(JsonValue(tricky).toJsonString() == trickyExpected);
    CHECK(drogon::json::toJsonString(tricky) == trickyExpected);
    CHECK(drogon::json::toJsonString(JsonValue(tricky)) ==
          trickyExpected);
    CHECK(JsonValue(std::string()).toJsonString() == "\"\"");
    CHECK(drogon::json::toJsonString(std::string()) == "\"\"");

    const std::string eacute("\xC3\xA9");
    CHECK(JsonValue(eacute).toJsonString() == "\"\\u00e9\"");
    drogon::JsonValueWriteOptions utf8Options;
    utf8Options.emitUTF8 = true;
    const std::string rawEacute = "\"" + eacute + "\"";
    CHECK(JsonValue(eacute).toJsonString(utf8Options) == rawEacute);
    CHECK(drogon::json::toJsonString(eacute) == rawEacute);
    CHECK(drogon::json::toJsonString(JsonValue(eacute)) == rawEacute);

    const std::string emoji("\xF0\x9F\x98\x80");
    CHECK(JsonValue(emoji).toJsonString() ==
          "\"\\ud83d\\ude00\"");
    CHECK(drogon::json::toJsonString(emoji) == "\"" + emoji + "\"");

    const std::string invalidByte("\xFF");
    CHECK(JsonValue(invalidByte).toJsonString() == "\"\\ufffd\"");
    CHECK(drogon::json::toJsonString(invalidByte) ==
          std::string("\"\xFF\""));
    const std::string truncated("\xC3");
    CHECK(JsonValue(truncated).toJsonString() == "\"\\ufffd\"");
    const std::string overlong("\xC0\x80");
    CHECK(JsonValue(overlong).toJsonString() == "\"\\ufffd\"");
    const std::string del("\x7F");
    CHECK(JsonValue(del).toJsonString() == std::string("\"\x7F\""));
    CHECK(drogon::json::toJsonString(del) == std::string("\"\x7F\""));

    for (std::size_t prefixLen = 0; prefixLen < 8; ++prefixLen)
    {
        const std::string prefix(prefixLen, 'a');
        const std::string input = prefix + emoji + "tail\"x";
        std::string expectedDefault = "\"";
        expectedDefault += prefix;
        expectedDefault += "\\ud83d\\ude00";
        expectedDefault += "tail\\\"x\"";
        CHECK(JsonValue(input).toJsonString() == expectedDefault);
        const std::string expectedRaw =
            "\"" + prefix + emoji + "tail\\\"x\"";
        CHECK(drogon::json::toJsonString(input) == expectedRaw);
    }

    JsonValue object(JsonValue::Type::Object);
    object["a\"b"] = JsonValue(1);
    CHECK(object.toJsonString() == "{\"a\\\"b\":1}");
    CHECK(drogon::json::toJsonString(object) == "{\"a\\\"b\":1}");
}

static void structuredWriterTests()
{
    const int64_t intMin = (std::numeric_limits<int64_t>::min)();
    const uint64_t uintMax = (std::numeric_limits<uint64_t>::max)();
    CHECK(JsonValue(intMin).toJsonString() == "-9223372036854775808");
    CHECK(JsonValue(uintMax).toJsonString() == "18446744073709551615");
    CHECK(drogon::json::toJsonString(intMin) ==
          "-9223372036854775808");
    CHECK(drogon::json::toJsonString(uintMax) ==
          "18446744073709551615");

    JsonValue root(JsonValue::Type::Object);
    root["i"] = JsonValue(intMin);
    root["u"] = JsonValue(uintMax);
    root["d"] = JsonValue(2.5);
    root["s"] = JsonValue("hello");
    root["b"] = JsonValue(true);
    root["n"] = JsonValue();
    JsonValue array(JsonValue::Type::Array);
    array.append(JsonValue(1));
    array.append(JsonValue("x"));
    root["a"] = std::move(array);
    CHECK(root.toJsonString() == drogon::json::toJsonString(root));

    std::string out = "pre:";
    JsonValue single(JsonValue::Type::Object);
    single["a"] = JsonValue(1);
    single.writeToString(out);
    CHECK(out == "pre:{\"a\":1}");
    drogon::JsonValueWriteOptions newline =
        drogon::JsonValueWriteOptions::fastWriterDefaults();
    std::string withNewline;
    single.writeToString(withNewline, newline);
    CHECK(withNewline == "{\"a\":1}\n");
    CHECK(JsonValue(1.0).toStyledString().find("1.0") !=
          std::string::npos);
}

static void retainedKnobTests()
{
    CHECK(drogon::defaultJsonMaxRetainedBytes() == 8 * 1024 * 1024);
    drogon::setDefaultJsonMaxRetainedBytes(1024);
    CHECK(drogon::defaultJsonMaxRetainedBytes() == 1024);
    const std::string big = "\"" + std::string(8192, 'b') + "\"";
    JsonValue out;
    const drogon::JsonValueParseOptions sentinelOptions;
    CHECK(JsonValue::tryParse(big, out, nullptr, sentinelOptions));
    CHECK(drogon::detail::simdjsonDomParserRetainedCapacity() <= 1024);
    drogon::JsonValueParseOptions zeroOptions;
    zeroOptions.maxRetainedBytes = 0;
    CHECK(JsonValue::tryParse(big, out, nullptr, zeroOptions));
    CHECK(drogon::detail::simdjsonDomParserRetainedCapacity() >= 4096);
    drogon::setDefaultJsonMaxRetainedBytes(8 * 1024 * 1024);
    CHECK(drogon::defaultJsonMaxRetainedBytes() == 8 * 1024 * 1024);
}

static void bindingTests()
{
    bool flag = false;
    CHECK(drogon::tryParseJsonAs("true", flag));
    CHECK(flag);
    CHECK(drogon::tryParseJsonAs("false", flag));
    CHECK(!flag);
    int64_t i64 = 0;
    CHECK(drogon::tryParseJsonAs("-5", i64));
    CHECK(i64 == -5);
    uint64_t u64 = 0;
    CHECK(drogon::tryParseJsonAs("18446744073709551615", u64));
    CHECK(u64 == (std::numeric_limits<uint64_t>::max)());
    double dbl = 0.0;
    CHECK(drogon::tryParseJsonAs("2.5", dbl));
    CHECK(dbl == 2.5);
    CHECK(drogon::tryParseJsonAs("2", dbl));
    CHECK(dbl == 2.0);
    float flt = 0.0F;
    CHECK(drogon::tryParseJsonAs("2.5", flt));
    CHECK(flt == 2.5F);
    std::string str;
    CHECK(drogon::tryParseJsonAs("\"hi\\n\"", str));
    CHECK(str == std::string("hi\n"));
    JsonValue materialized;
    CHECK(drogon::tryParseJsonAs("{\"a\":[1,true,null]}", materialized));
    JsonValue expected;
    CHECK(JsonValue::tryParse("{\"a\":[1,true,null]}", expected));
    CHECK(materialized == expected);
    JsonValue scalarValue;
    CHECK(drogon::tryParseJsonAs("\"scalar\"", scalarValue));
    CHECK(scalarValue == JsonValue("scalar"));

    std::vector<int> ints;
    CHECK(drogon::tryParseJsonAs("[1,2,3]", ints));
    CHECK(ints.size() == 3 && ints[0] == 1 && ints[1] == 2 && ints[2] == 3);
    std::vector<std::string> strings;
    CHECK(drogon::tryParseJsonAs("[\"a\",\"b\"]", strings));
    CHECK(strings.size() == 2 && strings[0] == "a" && strings[1] == "b");
    std::vector<std::vector<int>> nested;
    CHECK(drogon::tryParseJsonAs("[[1],[2,3]]", nested));
    CHECK(nested.size() == 2 && nested[1].size() == 2 && nested[1][1] == 3);
    std::map<std::string, int> mapping;
    CHECK(drogon::tryParseJsonAs("{\"b\":2,\"a\":1}", mapping));
    CHECK(mapping.size() == 2 && mapping.at("a") == 1 &&
          mapping.at("b") == 2);
    CHECK(drogon::tryParseJsonAs("{\"a\":1,\"a\":2}", mapping));
    CHECK(mapping.size() == 1 && mapping.at("a") == 2);
    std::unordered_map<std::string, double> unordered;
    CHECK(drogon::tryParseJsonAs("{\"x\":1.5}", unordered));
    CHECK(unordered.at("x") == 1.5);
    std::optional<int> maybeInt;
    CHECK(drogon::tryParseJsonAs("null", maybeInt));
    CHECK(!maybeInt.has_value());
    CHECK(drogon::tryParseJsonAs("7", maybeInt));
    CHECK(maybeInt.has_value() && *maybeInt == 7);
    std::optional<std::vector<int>> maybeVector;
    CHECK(drogon::tryParseJsonAs("null", maybeVector));
    CHECK(!maybeVector.has_value());
    CHECK(drogon::tryParseJsonAs("[1]", maybeVector));
    CHECK(maybeVector.has_value() && maybeVector->size() == 1);

    BindingPoint point{};
    CHECK(drogon::tryParseJsonAs(
        "{\"y\":2,\"extra\":{\"deep\":[1,2]},\"x\":1}", point));
    CHECK(point.x == 1 && point.y == 2);
    point = BindingPoint{9, 9};
    std::string bindError;
    CHECK(!drogon::tryParseJsonAs("{\"x\":1}", point, nullptr, &bindError));
    CHECK(!bindError.empty());
    CHECK(point.x == 9 && point.y == 9);
    CHECK(!drogon::tryParseJsonAs("{\"x\":\"no\",\"y\":2}", point));
    CHECK(point.x == 9 && point.y == 9);
    BindingLookupPoint lookup{};
    CHECK(drogon::tryParseJsonAs("{\"y\":4,\"x\":3}", lookup));
    CHECK(lookup.x == 3 && lookup.y == 4);
    lookup = BindingLookupPoint{8, 8};
    CHECK(!drogon::tryParseJsonAs("{\"x\":3}", lookup));
    CHECK(lookup.x == 8 && lookup.y == 8);
    BindingLine line{};
    CHECK(drogon::tryParseJsonAs(
        "{\"name\":\"l\",\"a\":{\"x\":1,\"y\":2},\"b\":{\"x\":3,\"y\":4}}",
        line));
    CHECK(line.name == "l" && line.a.x == 1 && line.b.y == 4);

    double bigDouble = 0.0;
    CHECK(drogon::tryParseJsonAs("18446744073709551616", bigDouble));
    CHECK(bigDouble == 18446744073709551616.0);
    int64_t bigInt = 77;
    CHECK(!drogon::tryParseJsonAs("18446744073709551616", bigInt));
    CHECK(bigInt == 77);
    std::vector<double> bigVector;
    CHECK(drogon::tryParseJsonAs("[18446744073709551616]", bigVector));
    CHECK(bigVector.size() == 1 &&
          bigVector[0] == 18446744073709551616.0);
    drogon::JsonValueParseOptions strict;
    strict.bigintAsDouble = false;
    CHECK(!drogon::tryParseJsonAs("18446744073709551616", bigDouble,
                                  &strict));
    std::map<std::string, double> strictMap;
    CHECK(!drogon::tryParseJsonAs("{\"id\":18446744073709551616}",
                                  strictMap, &strict));

    drogon::JsonValueParseOptions tinyBytes;
    tinyBytes.maxBytes = 16;
    std::string capError;
    CHECK(!drogon::tryParseJsonAs("[1,2,3,4,5,6,7,8,9]", ints, &tinyBytes,
                                  &capError));
    CHECK(!capError.empty());
    CHECK(drogon::tryParseJsonAs("[1]", ints, &tinyBytes));
    drogon::JsonValueParseOptions depthBad;
    depthBad.maxDepth = 1;
    CHECK(!drogon::tryParseJsonAs("[[1]]", nested, &depthBad));
    drogon::JsonValueParseOptions depthOk;
    depthOk.maxDepth = 2;
    CHECK(drogon::tryParseJsonAs("[[1]]", nested, &depthOk));
    drogon::JsonValueParseOptions elementsBad;
    elementsBad.maxElements = 3;
    CHECK(!drogon::tryParseJsonAs("[1,2,3]", ints, &elementsBad));
    drogon::JsonValueParseOptions elementsOk;
    elementsOk.maxElements = 4;
    CHECK(drogon::tryParseJsonAs("[1,2,3]", ints, &elementsOk));

    int presetInt = 77;
    CHECK(!drogon::tryParseJsonAs("\"x\"", presetInt));
    CHECK(presetInt == 77);
    int64_t preset64 = 77;
    CHECK(!drogon::tryParseJsonAs("2.5", preset64));
    CHECK(preset64 == 77);
    bool presetBool = true;
    CHECK(!drogon::tryParseJsonAs("1", presetBool));
    CHECK(presetBool);
    int16_t sixteen = 7;
    CHECK(!drogon::tryParseJsonAs("40000", sixteen));
    CHECK(sixteen == 7);
    uint8_t small = 0;
    CHECK(drogon::tryParseJsonAs("255", small));
    CHECK(small == 255);
    std::vector<int> presetVector{9};
    CHECK(!drogon::tryParseJsonAs("[1,2] garbage", presetVector));
    CHECK(presetVector.size() == 1 && presetVector[0] == 9);
    CHECK(!drogon::tryParseJsonAs("{\"a\":1}", ints));
    CHECK(ints.size() == 3);

    {
        drogon::detail::JsonReader reader;
        const drogon::JsonValueParseOptions readerOptions;
        CHECK(drogon::detail::openJsonReader("{\"b\":2,\"a\":1}",
                                             readerOptions, reader,
                                             nullptr));
        drogon::detail::JsonReader nestedReader;
        CHECK(!drogon::detail::openJsonReader("1", readerOptions,
                                              nestedReader, nullptr));
        int64_t value = 0;
        CHECK(reader.findField("a"));
        CHECK(reader.asInt64(value));
        CHECK(value == 1);
        CHECK(reader.leaveField());
        CHECK(!reader.findField("missing"));
        CHECK(!reader.failed());
        CHECK(reader.findField("b"));
        CHECK(reader.asInt64(value));
        CHECK(value == 2);
        CHECK(reader.leaveField());
        CHECK(reader.finish());
    }
    CHECK(drogon::tryParseJsonAs("[5]", ints));
    CHECK(ints.size() == 1 && ints[0] == 5);
}

int main()
{
    depthHistoryTests();
    capTests();
    retainedTests();
    retainedKnobTests();
    bigintTests();
    floatWriterTests();
    escapeTests();
    structuredWriterTests();
    bindingTests();
    std::cout << "phase_b42_m6_tests: " << g_checks << " checks, "
              << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
