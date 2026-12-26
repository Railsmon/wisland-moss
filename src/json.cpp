#include "json.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace js {
namespace {

struct Parser {
    // M-04：限制嵌套深度 / 节点总数 / 字符串长度，恶意 JSON 不能打爆线程栈或内存
    static constexpr int kMaxDepth = 128;
    static constexpr size_t kMaxNodes = 200000;
    static constexpr size_t kMaxStringBytes = 8u << 20;

    const char* p;
    const char* end;
    std::string err;
    size_t nodes = 0;

    void ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }

    bool fail(const std::string& m) {
        if (err.empty()) err = m;
        return false;
    }

    static int hexVal(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    bool parseString(std::string& out) {
        if (p >= end || *p != '"') return fail("期望字符串");
        ++p;
        out.clear();
        while (p < end && *p != '"') {
            if (out.size() >= kMaxStringBytes) return fail("字符串过长");
            char c = *p++;
            if (c == '\\') {
                if (p >= end) return fail("字符串转义截断");
                char e = *p++;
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
                        if (p + 4 > end) return fail("\\u 截断");
                        int v = 0;
                        for (int i = 0; i < 4; ++i) {
                            int h = hexVal(*p++);
                            if (h < 0) return fail("\\u 非法");
                            v = v * 16 + h;
                        }
                        // UTF-16 -> UTF-8（仅在代理对之外时按 UCS-2 处理）
                        if (v >= 0xD800 && v <= 0xDBFF && p + 6 <= end && p[0] == '\\' && p[1] == 'u') {
                            p += 2;
                            int lo = 0;
                            for (int i = 0; i < 4; ++i) lo = lo * 16 + hexVal(*p++);
                            int cp = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                            out.push_back((char)0xF0 | (cp >> 18));
                            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        } else if (v < 0x80) {
                            out.push_back((char)v);
                        } else if (v < 0x800) {
                            out.push_back((char)(0xC0 | (v >> 6)));
                            out.push_back((char)(0x80 | (v & 0x3F)));
                        } else {
                            out.push_back((char)(0xE0 | (v >> 12)));
                            out.push_back((char)(0x80 | ((v >> 6) & 0x3F)));
                            out.push_back((char)(0x80 | (v & 0x3F)));
                        }
                        break;
                    }
                    default: return fail("未知转义");
                }
            } else {
                out.push_back(c);
            }
        }
        if (p >= end) return fail("字符串未闭合");
        ++p;  // "
        return true;
    }

    bool parseValue(Value& v, int depth) {
        if (depth > kMaxDepth) return fail("嵌套过深");
        if (++nodes > kMaxNodes) return fail("节点过多");
        ws();
        if (p >= end) return fail("意外结尾");
        char c = *p;
        if (c == '{') {
            ++p;
            v.type = Value::Type::Obj;
            ws();
            if (p < end && *p == '}') { ++p; return true; }
            while (true) {
                ws();
                std::string key;
                if (!parseString(key)) return false;
                ws();
                if (p >= end || *p != ':') return fail("缺少冒号");
                ++p;
                Value child;
                if (!parseValue(child, depth + 1)) return false;
                v.obj.emplace_back(std::move(key), std::move(child));
                ws();
                if (p < end && *p == ',') { ++p; continue; }
                if (p < end && *p == '}') { ++p; return true; }
                return fail("对象未闭合");
            }
        }
        if (c == '[') {
            ++p;
            v.type = Value::Type::Arr;
            ws();
            if (p < end && *p == ']') { ++p; return true; }
            while (true) {
                Value child;
                if (!parseValue(child, depth + 1)) return false;
                v.arr.push_back(std::move(child));
                ws();
                if (p < end && *p == ',') { ++p; continue; }
                if (p < end && *p == ']') { ++p; return true; }
                return fail("数组未闭合");
            }
        }
        if (c == '"') {
            v.type = Value::Type::Str;
            return parseString(v.str);
        }
        if (c == 't' && p + 4 <= end) { v.type = Value::Type::Bool; v.b = true; p += 4; return true; }
        if (c == 'f' && p + 5 <= end) { v.type = Value::Type::Bool; v.b = false; p += 5; return true; }
        if (c == 'n' && p + 4 <= end) { v.type = Value::Type::Null; p += 4; return true; }
        if (c == '-' || c == '+' || (c >= '0' && c <= '9')) {
            const char* start = p;
            while (p < end && (*p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E' ||
                               (*p >= '0' && *p <= '9'))) ++p;
            std::string tok(start, p);
            v.type = Value::Type::Num;
            v.num = std::strtod(tok.c_str(), nullptr);
            return true;
        }
        return fail("无法识别的值");
    }
};

void dumpString(const std::string& s, std::string& out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    out.push_back('"');
}

void dumpValue(const Value& v, std::string& out, int indent, int level) {
    auto pad = [&](int n) {
        for (int i = 0; i < n; ++i) out += "  ";
    };
    switch (v.type) {
        case Value::Type::Null: out += "null"; break;
        case Value::Type::Bool: out += v.b ? "true" : "false"; break;
        case Value::Type::Num: {
            char buf[48];
            if (std::fabs(v.num) <= 1e15 && v.num == (double)(long long)v.num) {
                std::snprintf(buf, sizeof buf, "%lld", (long long)v.num);
            } else {
                // 尽量保留完整 double 精度（时间戳等），不能用 %.6g 截断
                std::snprintf(buf, sizeof buf, "%.15g", v.num);
                if (std::strtod(buf, nullptr) != v.num) std::snprintf(buf, sizeof buf, "%.17g", v.num);
            }
            out += buf;
            break;
        }
        case Value::Type::Str: dumpString(v.str, out); break;
        case Value::Type::Arr: {
            if (v.arr.empty()) { out += "[]"; break; }
            bool flat = true;
            for (const auto& e : v.arr) if (e.type == Value::Type::Obj || e.type == Value::Type::Arr) { flat = false; break; }
            out += "[";
            if (flat) {
                for (size_t i = 0; i < v.arr.size(); ++i) {
                    if (i) out += ", ";
                    dumpValue(v.arr[i], out, indent, level);
                }
            } else {
                out += "\n";
                for (size_t i = 0; i < v.arr.size(); ++i) {
                    pad(level + 1);
                    dumpValue(v.arr[i], out, indent, level + 1);
                    if (i + 1 < v.arr.size()) out += ",";
                    out += "\n";
                }
                pad(level);
            }
            out += "]";
            break;
        }
        case Value::Type::Obj: {
            if (v.obj.empty()) { out += "{}"; break; }
            out += "{\n";
            for (size_t i = 0; i < v.obj.size(); ++i) {
                pad(level + 1);
                dumpString(v.obj[i].first, out);
                out += ": ";
                dumpValue(v.obj[i].second, out, indent, level + 1);
                if (i + 1 < v.obj.size()) out += ",";
                out += "\n";
            }
            pad(level);
            out += "}";
            break;
        }
    }
}

std::vector<std::string> splitPath(const std::string& dotted) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : dotted) {
        if (c == '.') { parts.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    parts.push_back(cur);
    return parts;
}

}  // namespace

Value Value::parse(const std::string& text, std::string* err) {
    Parser ps{text.data(), text.data() + text.size(), {}, 0};
    Value v;
    if (!ps.parseValue(v, 0)) {
        if (err) *err = ps.err;
        return Value();
    }
    if (err) *err = ps.err;
    return v;
}

std::string Value::dump(int indent) const {
    std::string out;
    dumpValue(*this, out, indent, 0);
    out += "\n";
    return out;
}

Value* Value::find(const std::string& key) {
    for (auto& kv : obj) if (kv.first == key) return &kv.second;
    return nullptr;
}

const Value* Value::find(const std::string& key) const {
    for (const auto& kv : obj) if (kv.first == key) return &kv.second;
    return nullptr;
}

Value* Value::path(const std::string& dotted) {
    Value* cur = this;
    for (const auto& part : splitPath(dotted)) {
        if (cur->type != Type::Obj) return nullptr;
        cur = cur->find(part);
        if (!cur) return nullptr;
    }
    return cur;
}

const Value* Value::path(const std::string& dotted) const {
    const Value* cur = this;
    for (const auto& part : splitPath(dotted)) {
        if (cur->type != Type::Obj) return nullptr;
        cur = cur->find(part);
        if (!cur) return nullptr;
    }
    return cur;
}

double Value::numOr(const std::string& dotted, double def) const {
    const Value* v = path(dotted);
    return (v && v->type == Type::Num) ? v->num : def;
}

bool Value::boolOr(const std::string& dotted, bool def) const {
    const Value* v = path(dotted);
    return (v && v->type == Type::Bool) ? v->b : def;
}

std::string Value::strOr(const std::string& dotted, const std::string& def) const {
    const Value* v = path(dotted);
    return (v && v->type == Type::Str) ? v->str : def;
}

void Value::set(const std::string& dotted, const Value& v) {
    auto parts = splitPath(dotted);
    Value* cur = this;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        if (cur->type != Type::Obj) { cur->type = Type::Obj; cur->obj.clear(); }
        Value* next = cur->find(parts[i]);
        if (!next) {
            cur->obj.emplace_back(parts[i], Value());
            next = &cur->obj.back().second;
        }
        cur = next;
    }
    if (cur->type != Type::Obj) { cur->type = Type::Obj; cur->obj.clear(); }
    if (Value* slot = cur->find(parts.back())) { *slot = v; return; }
    cur->obj.emplace_back(parts.back(), v);
}

}  // namespace js
