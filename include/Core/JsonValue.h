#ifndef TILESIM_CORE_JSON_VALUE_H
#define TILESIM_CORE_JSON_VALUE_H

#include <cstdint>
#include <map>
#include <string>
#include <variant>
#include <vector>

namespace TileSim {
namespace Core {

struct JsonValue;
using JsonObject = std::map<std::string, JsonValue>;
using JsonArray = std::vector<JsonValue>;

struct JsonValue {
    using Value = std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject>;
    Value value;
    std::string source_number_token;

    bool is_null() const noexcept;
    bool is_bool() const noexcept;
    bool is_number() const noexcept;
    bool is_string() const noexcept;
    bool is_array() const noexcept;
    bool is_object() const noexcept;

    bool as_bool() const;
    double as_number() const;
    const std::string &as_number_token() const;
    const std::string &as_string() const;
    const JsonArray &as_array() const;
    const JsonObject &as_object() const;
};

class JsonParser {
  public:
    explicit JsonParser(const std::string &text);
    JsonValue parse();

  private:
    JsonValue parse_value();
    JsonObject parse_object();
    JsonArray parse_array();
    std::string parse_string();
    JsonValue parse_number();
    void skip_whitespace();
    bool peek(char expected) const noexcept;
    void expect(char expected);
    bool match(const char *token);

    const std::string &text_;
    std::size_t position_ = 0;
};

std::string get_string(const JsonObject &object, const std::string &key,
                       const std::string &default_value = "");
double get_number(const JsonObject &object, const std::string &key, double default_value = 0.0);
bool get_bool(const JsonObject &object, const std::string &key, bool default_value = false);
std::vector<std::string> get_string_array(const JsonObject &object, const std::string &key);
std::vector<int64_t> get_int64_array(const JsonObject &object, const std::string &key);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_JSON_VALUE_H
