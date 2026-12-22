// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal dependency-free JSON parser for installer CLI output.
#pragma once
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<Json> arr;
    std::map<std::string, Json> obj;

    bool isObject() const { return type == Object; }
    bool isArray() const { return type == Array; }
    bool isString() const { return type == String; }
    bool empty() const {
        if (type == Object) return obj.empty();
        if (type == Array) return arr.empty();
        if (type == String) return s.empty();
        return type == Null;
    }
    const Json &operator[](const std::string &k) const {
        static const Json nullv;
        auto it = obj.find(k);
        return it == obj.end() ? nullv : it->second;
    }
    bool has(const std::string &k) const { return obj.find(k) != obj.end(); }
    std::string str(const std::string &k = "", const std::string &def = "") const {
        if (k.empty()) return type == String ? s : def;
        const Json &v = (*this)[k];
        return v.type == String ? v.s : def;
    }
    long long integer(const std::string &k = "", long long def = 0) const {
        const Json *v = k.empty() ? this : &(*this)[k];
        if (v->type == Number) return (long long)v->n;
        if (v->type == String) return std::atoll(v->s.c_str());
        return def;
    }
    double number(const std::string &k = "", double def = 0.0) const {
        const Json *v = k.empty() ? this : &(*this)[k];
        return v->type == Number ? v->n : def;
    }
    bool boolean(const std::string &k = "", bool def = false) const {
        const Json *v = k.empty() ? this : &(*this)[k];
        if (v->type == Bool) return v->b;
        return def;
    }
    const std::vector<Json> &items() const {
        static const std::vector<Json> emptyv;
        return type == Array ? arr : emptyv;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &text) : t_(text) {}
    bool parse(Json &out) {
        p_ = 0;
        skip();
        if (!value(out)) return false;
        skip();
        return p_ == t_.size();
    }
private:
    const std::string &t_;
    size_t p_ = 0;
    void skip() {
        while (p_ < t_.size() &&
               (t_[p_] == ' ' || t_[p_] == '\t' || t_[p_] == '\r' || t_[p_] == '\n'))
            p_++;
    }
    bool eat(char c) {
        skip();
        if (p_ < t_.size() && t_[p_] == c) { p_++; return true; }
        return false;
    }
    bool lit(const char *s) {
        size_t n = strlen(s);
        if (t_.compare(p_, n, s) == 0) { p_ += n; return true; }
        return false;
    }
    static void appendUtf8(std::string &out, unsigned cp) {
        if (cp <= 0x7F) out.push_back((char)cp);
        else if (cp <= 0x7FF) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    bool hex4(unsigned &cp) {
        if (p_ + 4 > t_.size()) return false;
        cp = 0;
        for (int i = 0; i < 4; i++) {
            char h = t_[p_++];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool string(std::string &out) {
        skip();
        if (p_ >= t_.size() || t_[p_] != '"') return false;
        p_++;
        out.clear();
        while (p_ < t_.size()) {
            char c = t_[p_++];
            if (c == '"') return true;
            if (c != '\\') { out.push_back(c); continue; }
            if (p_ >= t_.size()) return false;
            char e = t_[p_++];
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
                    unsigned cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (p_ + 2 > t_.size() || t_[p_] != '\\' || t_[p_ + 1] != 'u')
                            return false;
                        p_ += 2;
                        unsigned lo = 0;
                        if (!hex4(lo)) return false;
                        if (lo < 0xDC00 || lo > 0xDFFF) return false;
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return false;
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool value(Json &out, int depth = 0) {
        static const int kMaxDepth = 128;
        if (depth > kMaxDepth) return false;
        skip();
        if (p_ >= t_.size()) return false;
        char c = t_[p_];
        if (c == '{') {
            p_++;
            out = Json();
            out.type = Json::Object;
            skip();
            if (eat('}')) return true;
            for (;;) {
                std::string k;
                if (!string(k)) return false;
                if (!eat(':')) return false;
                Json v;
                if (!value(v, depth + 1)) return false;
                out.obj[k] = std::move(v);
                skip();
                if (eat('}')) return true;
                if (!eat(',')) return false;
            }
        }
        if (c == '[') {
            p_++;
            out = Json();
            out.type = Json::Array;
            skip();
            if (eat(']')) return true;
            for (;;) {
                Json v;
                if (!value(v, depth + 1)) return false;
                out.arr.push_back(std::move(v));
                skip();
                if (eat(']')) return true;
                if (!eat(',')) return false;
            }
        }
        if (c == '"') {
            out = Json();
            out.type = Json::String;
            return string(out.s);
        }
        if (lit("true")) { out = Json(); out.type = Json::Bool; out.b = true; return true; }
        if (lit("false")) { out = Json(); out.type = Json::Bool; out.b = false; return true; }
        if (lit("null")) { out = Json(); out.type = Json::Null; return true; }
        char *end = nullptr;
        double num = std::strtod(t_.c_str() + p_, &end);
        if (end && end != t_.c_str() + p_) {
            p_ = (size_t)(end - t_.c_str());
            out = Json();
            out.type = Json::Number;
            out.n = num;
            return true;
        }
        return false;
    }
};

inline bool jsonParse(const std::string &text, Json &out) {
    JsonParser p(text);
    return p.parse(out);
}
