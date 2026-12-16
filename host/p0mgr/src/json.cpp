#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace p0 {

static const Json kNullJson{};

Json Json::Bool(bool v) {
    Json j;
    j.t_ = T::Bool;
    j.b_ = v;
    return j;
}
Json Json::Num(double v) {
    Json j;
    j.t_ = T::Num;
    j.num_ = v;
    return j;
}
Json Json::Str(const std::string& v) {
    Json j;
    j.t_ = T::Str;
    j.s_ = v;
    return j;
}
Json Json::Arr() {
    Json j;
    j.t_ = T::Arr;
    return j;
}
Json Json::Obj() {
    Json j;
    j.t_ = T::Obj;
    return j;
}

const Json& Json::operator[](const std::string& k) const {
    if (t_ != T::Obj) return kNullJson;
    for (const auto& kv : obj_)
        if (kv.first == k) return kv.second;
    return kNullJson;
}

std::string Json::asStr(const std::string& defv) const { return t_ == T::Str ? s_ : defv; }
double Json::asNum(double defv) const { return t_ == T::Num ? num_ : defv; }
int Json::asInt(int defv) const { return t_ == T::Num ? (int)llround(num_) : defv; }
bool Json::asBool(bool defv) const { return t_ == T::Bool ? b_ : defv; }

void Json::set(const std::string& k, Json v) {
    if (t_ != T::Obj) {
        t_ = T::Obj;
        obj_.clear();
    }
    for (auto& kv : obj_) {
        if (kv.first == k) {
            kv.second = std::move(v);
            return;
        }
    }
    obj_.emplace_back(k, std::move(v));
}

void Json::push(Json v) {
    if (t_ != T::Arr) {
        t_ = T::Arr;
        arr_.clear();
    }
    arr_.push_back(std::move(v));
}

std::string Json::esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            case '\b': o += "\\b"; break;
            case '\f': o += "\\f"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", c);
                    o += b;
                } else {
                    o.push_back((char)c);
                }
        }
    }
    return o;
}

std::string Json::dump() const {
    switch (t_) {
        case T::Null: return "null";
        case T::Bool: return b_ ? "true" : "false";
        case T::Num: {
            char b[40];
            if (num_ == (double)(long long)num_)
                snprintf(b, sizeof(b), "%lld", (long long)num_);
            else
                snprintf(b, sizeof(b), "%.17g", num_);
            return b;
        }
        case T::Str: return "\"" + esc(s_) + "\"";
        case T::Arr: {
            std::string o = "[";
            for (size_t i = 0; i < arr_.size(); ++i) {
                if (i) o += ",";
                o += arr_[i].dump();
            }
            o += "]";
            return o;
        }
        case T::Obj: {
            std::string o = "{";
            for (size_t i = 0; i < obj_.size(); ++i) {
                if (i) o += ",";
                o += "\"" + esc(obj_[i].first) + "\":" + obj_[i].second.dump();
            }
            o += "}";
            return o;
        }
    }
    return "null";
}

namespace {
struct Parser {
    const std::string& s;
    size_t i = 0;
    explicit Parser(const std::string& in) : s(in) {}

    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }
    bool lit(const char* w) {
        size_t n = strlen(w);
        if (s.compare(i, n, w) == 0) {
            i += n;
            return true;
        }
        return false;
    }
    static void appendUtf8(std::string& o, unsigned cp) {
        if (cp < 0x80) {
            o.push_back((char)cp);
        } else if (cp < 0x800) {
            o.push_back((char)(0xC0 | (cp >> 6)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            o.push_back((char)(0xE0 | (cp >> 12)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            o.push_back((char)(0xF0 | (cp >> 18)));
            o.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    bool str(std::string& out) {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        out.clear();
        while (i < s.size()) {
            unsigned char c = (unsigned char)s[i++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back((char)c);
                continue;
            }
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (i + 4 > s.size()) return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = s[i++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2;
                        unsigned lo = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s[i++];
                            lo <<= 4;
                            if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                            else return false;
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool value(Json& out) {
        ws();
        if (i >= s.size()) return false;
        char c = s[i];
        if (c == '{') {
            ++i;
            out = Json::Obj();
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return true;
            }
            while (true) {
                ws();
                std::string k;
                if (!str(k)) return false;
                ws();
                if (i >= s.size() || s[i] != ':') return false;
                ++i;
                Json v;
                if (!value(v)) return false;
                out.set(k, std::move(v));
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == '}') {
                    ++i;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++i;
            out = Json::Arr();
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
                return true;
            }
            while (true) {
                Json v;
                if (!value(v)) return false;
                out.push(std::move(v));
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == ']') {
                    ++i;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            std::string v;
            if (!str(v)) return false;
            out = Json::Str(v);
            return true;
        }
        if (lit("null")) {
            out = Json::Null();
            return true;
        }
        if (lit("true")) {
            out = Json::Bool(true);
            return true;
        }
        if (lit("false")) {
            out = Json::Bool(false);
            return true;
        }
        // 数字
        size_t st = i;
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' || s[i] == 'E' ||
                                s[i] == '-' || s[i] == '+'))
            ++i;
        if (i == st) return false;
        out = Json::Num(atof(s.substr(st, i - st).c_str()));
        return true;
    }
};
}  // namespace

bool Json::parse(const std::string& in, Json& out) {
    Parser p(in);
    if (!p.value(out)) return false;
    p.ws();
    return true;  // 允许尾部空白/多余内容
}

}  // namespace p0
