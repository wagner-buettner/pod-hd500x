#include "pod/hub_protocol.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace pod::ctl {

namespace {

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    std::optional<JsonObject> object(std::string* error) {
        JsonObject o;
        ws();
        if (!eat('{')) return fail(error, "expected '{'");
        ws();
        if (eat('}')) return end(o, error);
        for (;;) {
            ws();
            std::string k;
            if (!string(k)) return fail(error, "expected a string key");
            ws();
            if (!eat(':')) return fail(error, "expected ':'");
            ws();
            JsonValue v;
            if (!value(v)) return fail(error, "unsupported or invalid value for \"" + k + "\"");
            o[k] = std::move(v);
            ws();
            if (eat(',')) continue;
            if (eat('}')) return end(o, error);
            return fail(error, "expected ',' or '}'");
        }
    }

private:
    std::optional<JsonObject> end(JsonObject& o, std::string* error) {
        ws();
        if (i_ != s_.size()) return fail(error, "trailing characters after the object");
        return o;
    }
    std::optional<JsonObject> fail(std::string* error, const std::string& what) {
        if (error) *error = what + " at offset " + std::to_string(i_);
        return std::nullopt;
    }
    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n')) ++i_;
    }
    bool eat(char c) {
        if (i_ < s_.size() && s_[i_] == c) {
            ++i_;
            return true;
        }
        return false;
    }
    bool literal(const char* lit) {
        const size_t n = std::char_traits<char>::length(lit);
        if (s_.compare(i_, n, lit) != 0) return false;
        i_ += n;
        return true;
    }
    static int hexDigit(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
    static void utf8(unsigned cp, std::string& out) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool hex4(unsigned& cp) {
        if (i_ + 4 > s_.size()) return false;
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            const int d = hexDigit(s_[i_++]);
            if (d < 0) return false;
            cp = cp * 16 + static_cast<unsigned>(d);
        }
        return true;
    }
    bool string(std::string& out) {
        if (!eat('"')) return false;
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i_ >= s_.size()) return false;
            const char e = s_[i_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00) {  // surrogate pair
                        unsigned lo = 0;
                        if (!eat('\\') || !eat('u') || !hex4(lo) || lo < 0xDC00 || lo >= 0xE000) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp < 0xE000) {
                        return false;
                    }
                    utf8(cp, out);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool number(double& d) {
        const size_t start = i_;
        (void)eat('-');
        if (i_ >= s_.size() || !(s_[i_] >= '0' && s_[i_] <= '9')) return false;
        while (i_ < s_.size() && ((s_[i_] >= '0' && s_[i_] <= '9') || s_[i_] == '.' || s_[i_] == 'e' ||
                                  s_[i_] == 'E' || s_[i_] == '+' || s_[i_] == '-'))
            ++i_;
        const std::string t = s_.substr(start, i_ - start);
        char* endp = nullptr;
        d = std::strtod(t.c_str(), &endp);
        return endp && *endp == '\0' && std::isfinite(d);
    }
    bool value(JsonValue& v) {
        if (i_ >= s_.size()) return false;
        const char c = s_[i_];
        if (c == '"') {
            std::string str;
            if (!string(str)) return false;
            v.v = std::move(str);
            return true;
        }
        if (literal("true")) { v.v = true; return true; }
        if (literal("false")) { v.v = false; return true; }
        if (literal("null")) { v.v = std::monostate{}; return true; }
        double d = 0;
        if (c == '-' || (c >= '0' && c <= '9')) {
            if (!number(d)) return false;
            v.v = d;
            return true;
        }
        return false;  // objects and arrays are not supported
    }

    const std::string& s_;
    size_t i_ = 0;
};

}  // namespace

std::optional<JsonObject> parseFlatJson(const std::string& text, std::string* error) {
    if (text.size() > 64 * 1024) {
        if (error) *error = "line too long";
        return std::nullopt;
    }
    return Parser(text).object(error);
}

std::optional<std::string> getString(const JsonObject& o, const std::string& key) {
    auto it = o.find(key);
    if (it == o.end() || !it->second.isString()) return std::nullopt;
    return std::get<std::string>(it->second.v);
}

std::optional<double> getNumber(const JsonObject& o, const std::string& key) {
    auto it = o.find(key);
    if (it == o.end() || !it->second.isNumber()) return std::nullopt;
    return std::get<double>(it->second.v);
}

std::optional<bool> getBool(const JsonObject& o, const std::string& key) {
    auto it = o.find(key);
    if (it == o.end() || !it->second.isBool()) return std::nullopt;
    return std::get<bool>(it->second.v);
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += b;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

void JsonWriter::key(const std::string& k) {
    if (!body_.empty()) body_ += ',';
    body_ += '"' + jsonEscape(k) + "\":";
}

JsonWriter& JsonWriter::str(const std::string& k, const std::string& value) {
    key(k);
    body_ += '"' + jsonEscape(value) + '"';
    return *this;
}

JsonWriter& JsonWriter::num(const std::string& k, double value) {
    key(k);
    if (!std::isfinite(value)) {
        body_ += "null";
        return *this;
    }
    char b[40];
    std::snprintf(b, sizeof b, "%.6g", value);
    body_ += b;
    return *this;
}

JsonWriter& JsonWriter::integer(const std::string& k, long long value) {
    key(k);
    body_ += std::to_string(value);
    return *this;
}

JsonWriter& JsonWriter::boolean(const std::string& k, bool value) {
    key(k);
    body_ += value ? "true" : "false";
    return *this;
}

JsonWriter& JsonWriter::null(const std::string& k) {
    key(k);
    body_ += "null";
    return *this;
}

JsonWriter& JsonWriter::id(const JsonObject& request) {
    auto it = request.find("id");
    if (it == request.end()) return *this;
    if (it->second.isString()) return str("id", std::get<std::string>(it->second.v));
    if (it->second.isNumber()) return num("id", std::get<double>(it->second.v));
    return *this;
}

}  // namespace pod::ctl
