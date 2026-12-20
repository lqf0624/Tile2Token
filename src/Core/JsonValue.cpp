#include "Core/JsonValue.h"

#include <cctype>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

template <typename T> const T *find_if_type(const JsonObject &object, const std::string &key) {
    const auto it = object.find(key);
    if (it == object.end()) {
        return nullptr;
    }
    return std::get_if<T>(&it->second.value);
}

int hex_digit_value(const char character) {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    throw std::runtime_error("invalid unicode json escape");
}

uint16_t parse_unicode_code_unit(const std::string &text, std::size_t &position) {
    if (position + 4U > text.size()) {
        throw std::runtime_error("truncated unicode json escape");
    }
    uint16_t result = 0U;
    for (std::size_t index = 0; index < 4U; ++index) {
        result = static_cast<uint16_t>((result << 4U) | hex_digit_value(text[position++]));
    }
    return result;
}

void append_utf8(std::string &output, const uint32_t code_point) {
    if (code_point <= 0x7FU) {
        output.push_back(static_cast<char>(code_point));
        return;
    }
    if (code_point <= 0x7FFU) {
        output.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
        output.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        return;
    }
    if (code_point <= 0xFFFFU) {
        output.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
        output.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
        output.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        return;
    }
    output.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
    output.push_back(static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU)));
    output.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
    output.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
}

} // namespace

bool JsonValue::is_null() const noexcept {
    return std::holds_alternative<std::nullptr_t>(value);
}

bool JsonValue::is_bool() const noexcept {
    return std::holds_alternative<bool>(value);
}

bool JsonValue::is_number() const noexcept {
    return std::holds_alternative<double>(value);
}

bool JsonValue::is_string() const noexcept {
    return std::holds_alternative<std::string>(value);
}

bool JsonValue::is_array() const noexcept {
    return std::holds_alternative<JsonArray>(value);
}

bool JsonValue::is_object() const noexcept {
    return std::holds_alternative<JsonObject>(value);
}

bool JsonValue::as_bool() const {
    return std::get<bool>(value);
}

double JsonValue::as_number() const {
    return std::get<double>(value);
}

const std::string &JsonValue::as_number_token() const {
    static_cast<void>(std::get<double>(value));
    return source_number_token;
}

const std::string &JsonValue::as_string() const {
    return std::get<std::string>(value);
}

const JsonArray &JsonValue::as_array() const {
    return std::get<JsonArray>(value);
}

const JsonObject &JsonValue::as_object() const {
    return std::get<JsonObject>(value);
}

JsonParser::JsonParser(const std::string &text) : text_(text) {}

JsonValue JsonParser::parse() {
    skip_whitespace();
    JsonValue parsed = parse_value();
    skip_whitespace();
    if (position_ != text_.size()) {
        throw std::runtime_error("unexpected trailing json content");
    }
    return parsed;
}

JsonValue JsonParser::parse_value() {
    skip_whitespace();
    if (position_ >= text_.size()) {
        throw std::runtime_error("unexpected end of json");
    }

    const char current = text_[position_];
    if (current == '{') {
        return JsonValue{parse_object()};
    }
    if (current == '[') {
        return JsonValue{parse_array()};
    }
    if (current == '"') {
        return JsonValue{parse_string()};
    }
    if (std::isdigit(static_cast<unsigned char>(current)) || current == '-') {
        return parse_number();
    }
    if (match("true")) {
        return JsonValue{true};
    }
    if (match("false")) {
        return JsonValue{false};
    }
    if (match("null")) {
        return JsonValue{nullptr};
    }
    throw std::runtime_error("invalid json token");
}

JsonObject JsonParser::parse_object() {
    JsonObject object;
    expect('{');
    skip_whitespace();
    if (peek('}')) {
        expect('}');
        return object;
    }

    while (true) {
        const std::string key = parse_string();
        skip_whitespace();
        expect(':');
        if (!object.emplace(key, parse_value()).second) {
            throw std::runtime_error("duplicate json object key: " + key);
        }
        skip_whitespace();
        if (peek('}')) {
            expect('}');
            return object;
        }
        expect(',');
    }
}

JsonArray JsonParser::parse_array() {
    JsonArray array;
    expect('[');
    skip_whitespace();
    if (peek(']')) {
        expect(']');
        return array;
    }

    while (true) {
        array.push_back(parse_value());
        skip_whitespace();
        if (peek(']')) {
            expect(']');
            return array;
        }
        expect(',');
    }
}

std::string JsonParser::parse_string() {
    expect('"');
    std::string output;
    while (position_ < text_.size()) {
        const char current = text_[position_++];
        if (current == '"') {
            return output;
        }
        if (current != '\\') {
            if (static_cast<unsigned char>(current) < 0x20U) {
                throw std::runtime_error("unescaped control character in json string");
            }
            output.push_back(current);
            continue;
        }
        if (position_ >= text_.size()) {
            throw std::runtime_error("unterminated json escape");
        }

        const char escaped = text_[position_++];
        switch (escaped) {
        case '"':
            output.push_back('"');
            break;
        case '\\':
            output.push_back('\\');
            break;
        case '/':
            output.push_back('/');
            break;
        case 'b':
            output.push_back('\b');
            break;
        case 'f':
            output.push_back('\f');
            break;
        case 'n':
            output.push_back('\n');
            break;
        case 'r':
            output.push_back('\r');
            break;
        case 't':
            output.push_back('\t');
            break;
        case 'u': {
            uint32_t code_point = parse_unicode_code_unit(text_, position_);
            if (code_point >= 0xD800U && code_point <= 0xDBFFU) {
                if (position_ + 2U > text_.size() || text_[position_] != '\\' ||
                    text_[position_ + 1U] != 'u') {
                    throw std::runtime_error("high surrogate without low surrogate");
                }
                position_ += 2U;
                const uint32_t low_surrogate = parse_unicode_code_unit(text_, position_);
                if (low_surrogate < 0xDC00U || low_surrogate > 0xDFFFU) {
                    throw std::runtime_error("invalid unicode surrogate pair");
                }
                code_point = 0x10000U + ((code_point - 0xD800U) << 10U) + (low_surrogate - 0xDC00U);
            } else if (code_point >= 0xDC00U && code_point <= 0xDFFFU) {
                throw std::runtime_error("low surrogate without high surrogate");
            }
            append_utf8(output, code_point);
            break;
        }
        default:
            throw std::runtime_error("invalid json escape");
        }
    }
    throw std::runtime_error("unterminated json string");
}

JsonValue JsonParser::parse_number() {
    const std::size_t start = position_;
    if (text_[position_] == '-') {
        ++position_;
    }
    if (position_ >= text_.size() || !std::isdigit(static_cast<unsigned char>(text_[position_]))) {
        throw std::runtime_error("invalid json number");
    }
    if (text_[position_] == '0') {
        ++position_;
        if (position_ < text_.size() &&
            std::isdigit(static_cast<unsigned char>(text_[position_]))) {
            throw std::runtime_error("json numbers must not contain leading zeros");
        }
    } else {
        while (position_ < text_.size() &&
               std::isdigit(static_cast<unsigned char>(text_[position_]))) {
            ++position_;
        }
    }
    if (position_ < text_.size() && text_[position_] == '.') {
        ++position_;
        if (position_ >= text_.size() ||
            !std::isdigit(static_cast<unsigned char>(text_[position_]))) {
            throw std::runtime_error("invalid json fraction");
        }
        while (position_ < text_.size() &&
               std::isdigit(static_cast<unsigned char>(text_[position_]))) {
            ++position_;
        }
    }
    if (position_ < text_.size() && (text_[position_] == 'e' || text_[position_] == 'E')) {
        ++position_;
        if (position_ < text_.size() && (text_[position_] == '+' || text_[position_] == '-')) {
            ++position_;
        }
        if (position_ >= text_.size() ||
            !std::isdigit(static_cast<unsigned char>(text_[position_]))) {
            throw std::runtime_error("invalid json exponent");
        }
        while (position_ < text_.size() &&
               std::isdigit(static_cast<unsigned char>(text_[position_]))) {
            ++position_;
        }
    }
    const std::string token = text_.substr(start, position_ - start);
    const double number = std::stod(token);
    if (!std::isfinite(number)) {
        throw std::runtime_error("json number must be finite");
    }
    return JsonValue{number, token};
}

void JsonParser::skip_whitespace() {
    while (position_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[position_]))) {
        ++position_;
    }
}

bool JsonParser::peek(const char expected) const noexcept {
    return position_ < text_.size() && text_[position_] == expected;
}

void JsonParser::expect(const char expected) {
    skip_whitespace();
    if (position_ >= text_.size() || text_[position_] != expected) {
        throw std::runtime_error(std::string("expected json character: ") + expected);
    }
    ++position_;
}

bool JsonParser::match(const char *token) {
    const std::size_t length = std::char_traits<char>::length(token);
    if (text_.compare(position_, length, token) != 0) {
        return false;
    }
    position_ += length;
    return true;
}

std::string get_string(const JsonObject &object, const std::string &key,
                       const std::string &default_value) {
    if (const auto *value = find_if_type<std::string>(object, key)) {
        return *value;
    }
    return default_value;
}

double get_number(const JsonObject &object, const std::string &key, const double default_value) {
    if (const auto *value = find_if_type<double>(object, key)) {
        return *value;
    }
    return default_value;
}

bool get_bool(const JsonObject &object, const std::string &key, const bool default_value) {
    if (const auto *value = find_if_type<bool>(object, key)) {
        return *value;
    }
    return default_value;
}

std::vector<std::string> get_string_array(const JsonObject &object, const std::string &key) {
    std::vector<std::string> values;
    const auto it = object.find(key);
    if (it == object.end() || !it->second.is_array()) {
        return values;
    }
    for (const auto &item : it->second.as_array()) {
        if (item.is_string()) {
            values.push_back(item.as_string());
        }
    }
    return values;
}

std::vector<int64_t> get_int64_array(const JsonObject &object, const std::string &key) {
    std::vector<int64_t> values;
    const auto it = object.find(key);
    if (it == object.end() || !it->second.is_array()) {
        return values;
    }
    for (const auto &item : it->second.as_array()) {
        if (item.is_number()) {
            values.push_back(static_cast<int64_t>(item.as_number()));
        }
    }
    return values;
}

} // namespace Core
} // namespace TileSim
