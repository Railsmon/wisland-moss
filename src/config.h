#pragma once
#include <mutex>
#include <string>
#include "json.h"

struct Config {
    js::Value root;
    std::wstring path;

    bool load();
    bool save();
    js::Value snapshot() const {
        std::lock_guard<std::recursive_mutex> lk(mx_);
        return root;
    }

    // 配置事务（对齐原版 core/config.py）：
    //  - 所有读写/备份都在同一把递归锁内完成，多线程并发保存不会互相覆盖 .tmp
    //  - 临时文件唯一命名 + 写穿 + 原子替换，对 WinError 5/32 退避重试 5 次
    //  - backup() 先把当前生效配置落盘，再原子写出一份随机后缀的唯一备份，并只保留最近 12 份
    bool backup(const std::wstring& tag, std::wstring* outPath = nullptr);
    bool backupRawFile(const std::wstring& tag, std::wstring* outPath = nullptr);
    bool applyValidated(const js::Value& merged);
    // M-03：返回可安全写入磁盘/导出的 JSON 文本（敏感字段为 DPAPI 密文）
    std::string dumpEncrypted() const;
    bool setWeatherCities(const js::Value& cities);
    int version() const;
    std::wstring backupDir() const;

    double scale() const { return root.numOr("island.scale", 1.0); }
    std::string shape() const { return root.strOr("island.shape", "capsule"); }
    std::string themeName() const { return root.strOr("island.theme", "dark"); }
    std::string lastTab() const {
        std::string s = root.strOr("island.last_tab", "");
        if (!s.empty()) return s;
        s = root.strOr("island.default_tab", "");
        return s.empty() ? "home" : s;
    }
    bool blur() const { return root.boolOr("island.blur", true); }
    double expandMs() const { return root.numOr("island.hover_expand_ms", 120); }
    double collapseMs() const { return root.numOr("island.collapse_delay_ms", 320); }
    bool showClock() const { return root.boolOr("island.show_time", true); }

    void setLastTab(const std::string& v) {
        std::lock_guard<std::recursive_mutex> lk(mx_);
        const js::Value* cur = root.path("island.last_tab");
        if (cur && cur->type == js::Value::Type::Str && cur->str == v) return;  // 同值不写盘
        root.set("island.last_tab", js::Value::string(v));
        save();
    }

private:
    mutable std::recursive_mutex mx_;
    std::string lastSaved_;
    int version_ = 0;
};