#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace ogd {

struct Json {
    using Object = std::map<std::string, Json, std::less<>>;
    using Array  = std::vector<Json>;
    using Value  = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

    Value v = nullptr;

    Json() = default;
    Json(std::nullptr_t) : v(nullptr) {}
    Json(bool b) : v(b) {}
    Json(int n) : v(static_cast<double>(n)) {}
    Json(int64_t n) : v(static_cast<double>(n)) {}
    Json(uint32_t n) : v(static_cast<double>(n)) {}
    Json(double d) : v(d) {}
    Json(const char* s) : v(std::string(s ? s : "")) {}
    Json(std::string s) : v(std::move(s)) {}
    Json(std::string_view s) : v(std::string(s)) {}
    Json(Array a) : v(std::move(a)) {}
    Json(Object o) : v(std::move(o)) {}

    static Json object() { return Json(Object{}); }
    static Json array() { return Json(Array{}); }

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(v); }
    bool is_bool() const { return std::holds_alternative<bool>(v); }
    bool is_number() const { return std::holds_alternative<double>(v); }
    bool is_string() const { return std::holds_alternative<std::string>(v); }
    bool is_array() const { return std::holds_alternative<Array>(v); }
    bool is_object() const { return std::holds_alternative<Object>(v); }

    bool as_bool(bool def = false) const {
        if (auto* p = std::get_if<bool>(&v)) return *p;
        return def;
    }
    double as_double(double def = 0.0) const {
        if (auto* p = std::get_if<double>(&v)) return *p;
        if (auto* s = std::get_if<std::string>(&v)) {
            char* end = nullptr;
            double d = std::strtod(s->c_str(), &end);
            if (end != s->c_str()) return d;
        }
        return def;
    }
    int as_int(int def = 0) const {
        if (auto* p = std::get_if<double>(&v)) return static_cast<int>(*p);
        if (auto* s = std::get_if<std::string>(&v)) return std::atoi(s->c_str());
        return def;
    }
    int64_t as_i64(int64_t def = 0) const {
        if (auto* p = std::get_if<double>(&v)) return static_cast<int64_t>(*p);
        if (auto* s = std::get_if<std::string>(&v)) return std::atoll(s->c_str());
        return def;
    }
    std::string as_string(std::string_view def = {}) const {
        if (auto* p = std::get_if<std::string>(&v)) return *p;
        return std::string(def);
    }
    const Array& as_array() const {
        static const Array empty{};
        if (auto* p = std::get_if<Array>(&v)) return *p;
        return empty;
    }
    const Object& as_object() const {
        static const Object empty{};
        if (auto* p = std::get_if<Object>(&v)) return *p;
        return empty;
    }
    Array& mut_array() {
        if (!is_array()) v = Array{};
        return std::get<Array>(v);
    }
    Object& mut_object() {
        if (!is_object()) v = Object{};
        return std::get<Object>(v);
    }

    const Json* find(std::string_view key) const {
        auto* o = std::get_if<Object>(&v);
        if (!o) return nullptr;
        auto it = o->find(key);
        return it == o->end() ? nullptr : &it->second;
    }

    const Json& get(std::string_view key) const {
        static const Json null_json{};
        if (auto* p = find(key)) return *p;
        return null_json;
    }

    Json& operator[](const std::string& key) {
        return mut_object()[key];
    }

    static void append_escaped(std::string& out, std::string_view s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
        out.push_back('"');
    }

    void dump_to(std::string& out) const {
        if (is_null()) {
            out += "null";
        } else if (is_bool()) {
            out += std::get<bool>(v) ? "true" : "false";
        } else if (is_number()) {
            double d = std::get<double>(v);
            if (!std::isfinite(d)) {
                out += "null";
            } else {
                double intpart = 0.0;
                if (std::modf(d, &intpart) == 0.0 && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(d));
                    out += buf;
                } else {
                    char buf[48];
                    std::snprintf(buf, sizeof(buf), "%.6g", d);
                    out += buf;
                }
            }
        } else if (is_string()) {
            append_escaped(out, std::get<std::string>(v));
        } else if (is_array()) {
            out.push_back('[');
            const auto& a = std::get<Array>(v);
            for (size_t i = 0; i < a.size(); ++i) {
                if (i) out.push_back(',');
                a[i].dump_to(out);
            }
            out.push_back(']');
        } else if (is_object()) {
            out.push_back('{');
            const auto& o = std::get<Object>(v);
            bool first = true;
            for (const auto& [k, val] : o) {
                if (!first) out.push_back(',');
                first = false;
                append_escaped(out, k);
                out.push_back(':');
                val.dump_to(out);
            }
            out.push_back('}');
        }
    }

    std::string dump() const {
        std::string out;
        out.reserve(128);
        dump_to(out);
        return out;
    }

    static bool parse(std::string_view input, Json& out) {
        size_t pos = 0;
        skip_ws(input, pos);
        if (!parse_value(input, pos, out, 0)) return false;
        skip_ws(input, pos);
        return pos == input.size();
    }

private:
    static void skip_ws(std::string_view s, size_t& pos) {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n'))
            ++pos;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    static bool parse_hex4(std::string_view s, size_t& pos, uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[pos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }

    static bool parse_string(std::string_view s, size_t& pos, std::string& out) {
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) return false;
                char esc = s[pos++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(s, pos, cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                            pos += 2;
                            uint32_t lo = 0;
                            if (!parse_hex4(s, pos, lo)) return false;
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    static bool parse_value(std::string_view s, size_t& pos, Json& out, int depth) {
        if (depth > 64 || pos >= s.size()) return false;
        skip_ws(s, pos);
        if (pos >= s.size()) return false;
        char c = s[pos];
        if (c == '"') {
            std::string str;
            if (!parse_string(s, pos, str)) return false;
            out = Json(std::move(str));
            return true;
        }
        if (c == '{') {
            ++pos;
            Object obj;
            skip_ws(s, pos);
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                out = Json(std::move(obj));
                return true;
            }
            while (pos < s.size()) {
                skip_ws(s, pos);
                std::string key;
                if (!parse_string(s, pos, key)) return false;
                skip_ws(s, pos);
                if (pos >= s.size() || s[pos] != ':') return false;
                ++pos;
                Json val;
                if (!parse_value(s, pos, val, depth + 1)) return false;
                obj.insert_or_assign(std::move(key), std::move(val));
                skip_ws(s, pos);
                if (pos >= s.size()) return false;
                if (s[pos] == '}') {
                    ++pos;
                    out = Json(std::move(obj));
                    return true;
                }
                if (s[pos] != ',') return false;
                ++pos;
            }
            return false;
        }
        if (c == '[') {
            ++pos;
            Array arr;
            skip_ws(s, pos);
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                out = Json(std::move(arr));
                return true;
            }
            while (pos < s.size()) {
                Json val;
                if (!parse_value(s, pos, val, depth + 1)) return false;
                arr.push_back(std::move(val));
                skip_ws(s, pos);
                if (pos >= s.size()) return false;
                if (s[pos] == ']') {
                    ++pos;
                    out = Json(std::move(arr));
                    return true;
                }
                if (s[pos] != ',') return false;
                ++pos;
            }
            return false;
        }
        if (s.substr(pos, 4) == "true") { pos += 4; out = Json(true); return true; }
        if (s.substr(pos, 5) == "false") { pos += 5; out = Json(false); return true; }
        if (s.substr(pos, 4) == "null") { pos += 4; out = Json(nullptr); return true; }

        // Number
        size_t start = pos;
        if (s[pos] == '-') ++pos;
        if (pos >= s.size() || (s[pos] < '0' || s[pos] > '9')) return false;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        std::string num(s.substr(start, pos - start));
        char* end = nullptr;
        double d = std::strtod(num.c_str(), &end);
        if (end == num.c_str()) return false;
        out = Json(d);
        return true;
    }
};

} // namespace ogd
