// Minimal JSON parser: enough for the RomM API responses we consume.
#pragma once
#include <string>
#include <vector>
#include <memory>
#include <cstdlib>
#include <stdexcept>

namespace mj {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value;
using Array = std::vector<Value>;

struct Value {
    Type type = Type::Null;
    bool b = false;
    double num = 0;
    std::string str;
    Array arr;
    std::vector<std::pair<std::string, Value>> obj;

    bool is_null()  const { return type == Type::Null; }
    const Value* find(const std::string& k) const {
        if (type != Type::Object) return nullptr;
        for (auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    std::string get_str(const std::string& k, const std::string& dflt = "") const {
        const Value* v = find(k); return (v && v->type == Type::String) ? v->str : dflt;
    }
    double get_num(const std::string& k, double dflt = 0) const {
        const Value* v = find(k); return (v && v->type == Type::Number) ? v->num : dflt;
    }
    long get_i64(const std::string& k, long dflt = 0) const {
        const Value* v = find(k); return (v && v->type == Type::Number) ? (long)v->num : dflt;
    }
    bool get_bool(const std::string& k, bool dflt = false) const {
        const Value* v = find(k); return (v && v->type == Type::Bool) ? v->b : dflt;
    }
    const Array* get_arr(const std::string& k) const {
        const Value* v = find(k); return (v && v->type == Type::Array) ? &v->arr : nullptr;
    }
    std::string dump() const; // debug helper
};

namespace detail {
struct Parser {
    const std::string& s;
    size_t i = 0;
    explicit Parser(const std::string& src) : s(src) {}

    void ws() { while (i < s.size() && (s[i]==' '||s[i]=='\t'||s[i]=='\n'||s[i]=='\r')) i++; }
    char peek() { ws(); if (i >= s.size()) throw std::runtime_error("json: eof"); return s[i]; }
    void expect(char c) { if (peek() != c) throw std::runtime_error(std::string("json: expected ") + c); i++; }

    Value parse() {
        Value v = parseValue();
        return v;
    }
    Value parseValue() {
        char c = peek();
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') { Value v; v.type = Type::String; v.str = parseString(); return v; }
        if (c == 't') { lit("true");  Value v; v.type = Type::Bool; v.b = true;  return v; }
        if (c == 'f') { lit("false"); Value v; v.type = Type::Bool; v.b = false; return v; }
        if (c == 'n') { lit("null");  Value v; v.type = Type::Null;  return v; }
        return parseNumber();
    }
    void lit(const char* w) {
        size_t n = 0; while (w[n]) { if (peek() != w[n]) throw std::runtime_error("json: literal"); i++; n++; }
    }
    Value parseNumber() {
        size_t start = i;
        if (peek() == '-' || peek() == '+') i++;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i]=='.' || s[i]=='e' || s[i]=='E' || s[i]=='+' || s[i]=='-')) i++;
        if (start == i) throw std::runtime_error("json: number");
        Value v; v.type = Type::Number; v.num = strtod(s.c_str() + start, nullptr); return v;
    }
    std::string parseString() {
        expect('"');
        std::string out;
        while (true) {
            if (i >= s.size()) throw std::runtime_error("json: string eof");
            char c = s[i++];
            if (c == '"') break;
            if (c == '\\') {
                if (i >= s.size()) throw std::runtime_error("json: esc eof");
                char e = s[i++];
                switch (e) {
                    case '"': out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    case 'u': {
                        if (i + 4 > s.size()) throw std::runtime_error("json: u esc");
                        unsigned cp = strtoul(s.c_str() + i, nullptr, 16); i += 4;
                        if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i]=='\\' && s[i+1]=='u') {
                            unsigned lo = strtoul(s.c_str() + i + 2, nullptr, 16); i += 6;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        // UTF-8 encode
                        if (cp < 0x80) out += (char)cp;
                        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                        else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                        else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                        break;
                    }
                    default: throw std::runtime_error("json: bad esc");
                }
            } else out += c;
        }
        return out;
    }
    Value parseObject() {
        expect('{');
        Value v; v.type = Type::Object;
        if (peek() == '}') { i++; return v; }
        while (true) {
            std::string k = parseString();
            expect(':');
            v.obj.emplace_back(std::move(k), parseValue());
            char c = peek();
            if (c == ',') { i++; continue; }
            expect('}');
            break;
        }
        return v;
    }
    Value parseArray() {
        expect('[');
        Value v; v.type = Type::Array;
        if (peek() == ']') { i++; return v; }
        while (true) {
            v.arr.push_back(parseValue());
            char c = peek();
            if (c == ',') { i++; continue; }
            expect(']');
            break;
        }
        return v;
    }
};
} // namespace detail

inline Value parse(const std::string& src) {
    detail::Parser p(src);
    Value v = p.parse();
    return v;
}

} // namespace mj
