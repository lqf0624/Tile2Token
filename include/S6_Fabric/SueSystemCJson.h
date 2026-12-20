#pragma once
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include <charconv>
#include <stdexcept>
#include <utility>

namespace TileSim::Fabric::SueJson {
using Core::JsonArray;
using Core::JsonObject;
using Core::JsonValue;

// Keep the decimal token for picoseconds and counters beyond double's exact integer range.
inline JsonValue number(uint64_t n) {
    return {static_cast<double>(n), std::to_string(n)};
}

inline uint64_t unsigned_value(const JsonValue &v, const char *error = "SUE_UNSIGNED_REQUIRED") {
    if (!v.is_number())
        throw std::runtime_error(error);
    const auto &token = v.as_number_token();
    const auto *end = token.data() + token.size();
    uint64_t result = 0;
    const auto parsed = std::from_chars(token.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error(error);
    return result;
}

inline JsonValue str(std::string s) {
    return {std::move(s), {}};
}

inline JsonValue strings(const std::vector<std::string> &items) {
    JsonArray values;
    for (const auto &item : items)
        values.push_back(str(item));
    return {std::move(values), {}};
}

inline std::string quote(const std::string &s) {
    return "\"" + Core::escape_json_string(s) + "\"";
}

inline std::string dump(const JsonValue &v);

inline std::string dump(const JsonObject &obj) {
    std::string s = "{";
    for (const auto &[key, value] : obj) {
        if (s.size() > 1)
            s += ',';
        s += quote(key) + ":" + dump(value);
    }
    return s + "}";
}

inline std::string dump(const JsonValue &v) {
    if (v.is_object())
        return dump(v.as_object());
    if (v.is_string())
        return quote(v.as_string());
    if (v.is_number())
        return v.as_number_token();
    if (v.is_bool())
        return v.as_bool() ? "true" : "false";
    if (v.is_null())
        return "null";
    std::string s = "[";
    for (const auto &item : v.as_array()) {
        if (s.size() > 1)
            s += ',';
        s += dump(item);
    }
    return s + "]";
}
} // namespace TileSim::Fabric::SueJson
