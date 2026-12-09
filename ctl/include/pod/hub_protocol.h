// Hub pipe protocol (\\.\pipe\PodHD500xOpen.Hub): UTF-8 JSON, one object
// per line. Requests carry "op" and optionally "id"; replies echo "id";
// events have no "id". Only flat objects are needed, so this is a small,
// strict parser for {"key": string | number | true | false | null, ...}.
// Pure C++, unit-tested in tests/.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <variant>

namespace pod::ctl {

struct JsonValue {
    std::variant<std::monostate, bool, double, std::string> v;
    bool isString() const { return std::holds_alternative<std::string>(v); }
    bool isNumber() const { return std::holds_alternative<double>(v); }
    bool isBool() const { return std::holds_alternative<bool>(v); }
};
using JsonObject = std::map<std::string, JsonValue>;

// Parses one flat JSON object. Returns nullopt (and sets `error`) on
// anything else, including nested objects or arrays.
std::optional<JsonObject> parseFlatJson(const std::string& text, std::string* error = nullptr);

std::optional<std::string> getString(const JsonObject& o, const std::string& key);
std::optional<double> getNumber(const JsonObject& o, const std::string& key);
std::optional<bool> getBool(const JsonObject& o, const std::string& key);

// Builds one JSON line ("{...}\n") field by field, in insertion order.
class JsonWriter {
public:
    JsonWriter& str(const std::string& key, const std::string& value);
    JsonWriter& num(const std::string& key, double value);
    JsonWriter& integer(const std::string& key, long long value);
    JsonWriter& boolean(const std::string& key, bool value);
    JsonWriter& null(const std::string& key);
    // Copies an "id" from a request, if it has one (string or number).
    JsonWriter& id(const JsonObject& request);
    std::string line() const { return "{" + body_ + "}\n"; }

private:
    void key(const std::string& k);
    std::string body_;
};

std::string jsonEscape(const std::string& s);

}  // namespace pod::ctl
