#pragma once
#include <string>
#include <vector>
#include <utility>

namespace js {

struct Value {
    enum class Type { Null, Bool, Num, Str, Arr, Obj } type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;                                  // UTF-8
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;   // 保序，写回时保持原顺序

    static Value parse(const std::string& text, std::string* err = nullptr);
    std::string dump(int indent = 2) const;

    Value* find(const std::string& key);
    const Value* find(const std::string& key) const;

    // "a.b.c" 路径取值，缺失返回 nullptr
    Value* path(const std::string& dotted);
    const Value* path(const std::string& dotted) const;

    double numOr(const std::string& dotted, double def) const;
    bool boolOr(const std::string& dotted, bool def) const;
    std::string strOr(const std::string& dotted, const std::string& def) const;

    void set(const std::string& dotted, const Value& v);
    static Value number(double v) { Value r; r.type = Type::Num; r.num = v; return r; }
    static Value boolean(bool v) { Value r; r.type = Type::Bool; r.b = v; return r; }
    static Value string(std::string v) { Value r; r.type = Type::Str; r.str = std::move(v); return r; }
};

}  // namespace js
