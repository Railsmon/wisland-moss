#include "config.h"

#include <windows.h>
#include <bcrypt.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace {

std::wstring exeDir() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    std::wstring p = buf;
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? p : p.substr(0, slash);
}

std::wstring parentDir(const std::wstring& p) {
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring fileNameOf(const std::wstring& p) {
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? p : p.substr(slash + 1);
}

std::string readFile(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return data;
}

std::wstring pathFromEnv() {
    const wchar_t* env = _wgetenv(L"WISLAND_CONFIG");
    if (env && *env) return env;
    // 与原版「灵动moss」共用同一份 config.json：主题/皮肤/形状/位置/紧凑视图/天气/启动台/Dock 等完全一致
    wchar_t buf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) {
        std::wstring py = std::wstring(buf) + L"\\Programs\\Wisland\\config.json";
        if (GetFileAttributesW(py.c_str()) != INVALID_FILE_ATTRIBUTES) return py;
    }
    return exeDir() + L"\\config.json";
}

bool pathExists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

void ensureDir(const std::wstring& dir) {
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == L'\\' || dir[i] == L'/') {
            if (cur.size() > 1 && cur.back() != L':') CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    if (!cur.empty()) CreateDirectoryW(cur.c_str(), nullptr);
}

std::string randHex(int bytes) {
    unsigned char buf[16]{};
    if (bytes > (int)sizeof(buf)) bytes = (int)sizeof(buf);
    bool ok = BCryptGenRandom(nullptr, buf, (ULONG)bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
    if (!ok) {
        ULONGLONG seed = GetTickCount64() ^ ((ULONGLONG)GetCurrentProcessId() << 16) ^
                         ((ULONGLONG)GetCurrentThreadId() << 32);
        for (int i = 0; i < bytes; ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = (unsigned char)(seed >> 56);
        }
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < bytes; ++i) {
        out.push_back(hex[buf[i] >> 4]);
        out.push_back(hex[buf[i] & 0xF]);
    }
    return out;
}

std::wstring widenAscii(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

bool writeAll(HANDLE h, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        DWORD chunk = (DWORD)((std::min)((size_t)1 << 20, data.size() - off));
        DWORD wrote = 0;
        if (!WriteFile(h, data.data() + off, chunk, &wrote, nullptr) || wrote == 0) return false;
        off += wrote;
    }
    return true;
}

// 原子写：同目录唯一临时文件 + 写穿 + 原子替换；对 WinError 5/32 退避重试 5 次
bool atomicWrite(const std::wstring& target, const std::string& text) {
    std::wstring dir = parentDir(target);
    std::wstring base = fileNameOf(target);
    for (int attempt = 0; attempt < 5; ++attempt) {
        std::wstring tmp;
        HANDLE h = INVALID_HANDLE_VALUE;
        for (int nameTry = 0; nameTry < 8; ++nameTry) {
            tmp = dir + L"\\." + base + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                  std::to_wstring(GetTickCount64()) + L"." + widenAscii(randHex(4)) + L".tmp";
            h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) break;
            if (GetLastError() != ERROR_FILE_EXISTS) return false;
        }
        if (h == INVALID_HANDLE_VALUE) return false;
        bool ok = writeAll(h, text);
        if (ok) ok = FlushFileBuffers(h) != 0;
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        if (MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
        DWORD e = GetLastError();
        DeleteFileW(tmp.c_str());
        if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION) {
            Sleep(30 * (attempt + 1));
            continue;
        }
        return false;
    }
    return false;
}

unsigned long long fileTimeU64(const FILETIME& ft) {
    return ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

void pruneBackups(const std::wstring& dir, int keep = 12) {
    struct Item {
        std::wstring name;
        unsigned long long t;
    };
    std::vector<Item> items;
    WIN32_FIND_DATAW fd{};
    std::wstring pat = dir + L"\\config-*.json";
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        items.push_back({fd.cFileName, fileTimeU64(fd.ftLastWriteTime)});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if ((int)items.size() <= keep) return;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.t > b.t; });
    for (size_t i = (size_t)keep; i < items.size(); ++i)
        DeleteFileW((dir + L"\\" + items[i].name).c_str());
}

// 原子占位一个备份文件名：CREATE_NEW(O_EXCL 等价) + 随机后缀，不会和别的线程/同秒备份撞名
std::wstring uniqueBackupPath(const std::wstring& dir, const std::wstring& tag) {
    ensureDir(dir);
    std::string safe;
    for (wchar_t c : tag) {
        bool ok = (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
                  c == L'_' || c == L'-';
        safe.push_back(ok ? (char)c : '-');
    }
    if (safe.empty()) safe = "backup";
    if (safe.size() > 24) safe.resize(24);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t ts[32]{};
    swprintf(ts, 32, L"%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond);
    for (int i = 0; i < 200; ++i) {
        std::wstring p = dir + L"\\config-" + widenAscii(safe) + L"-" + ts + L"-" +
                         widenAscii(randHex(3)) + L".json";
        HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            return p;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) break;
    }
    return L"";
}

js::Value defaultRoot() {
    return js::Value::parse(R"({
  "island": {
    "edge": "top",
    "pos": 0.5,
    "theme": "dark",
    "shape": "capsule",
    "scale": 1.0,
    "blur": true,
    "glass_enabled": true,
    "hover_expand_ms": 120,
    "collapse_delay_ms": 320,
    "show_time": true,
    "last_tab": "home"
  },
  "camera": {
    "enabled": true,
    "show_in_compact": true,
    "notify_on_start": true,
    "show_app_name": false
  },
  "notify": {
    "dnd": false,
    "dnd_start": "",
    "dnd_end": "",
    "merge": true,
    "merge_window_s": 4.0,
    "dedupe_window_s": 8.0,
    "muted_apps": []
  },
  "apps": {
    "restore_hotkey": {
      "weixin.exe": "Ctrl+Alt+W",
      "wechat.exe": "Ctrl+Alt+W",
      "qq.exe": "Ctrl+Alt+Z",
      "qqnt.exe": "Ctrl+Alt+Z",
      "tim.exe": "Ctrl+Alt+Z"
    }
  },
  "mail": {
    "interval_s": 120,
    "auto_copy_code": true,
    "imap": []
  }
})");
}

}  // namespace

std::wstring Config::backupDir() const {
    return parentDir(path) + L"\\data\\config_backups";
}

int Config::version() const {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    return version_;
}

bool Config::load() {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    path = pathFromEnv();
    // 首次运行且本机有 Python 版时，直接继承它的 config.json（schema 一致）
    if (!pathExists(path)) {
        wchar_t buf[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) {
            std::wstring py = std::wstring(buf) + L"\\Programs\\Wisland\\config.json";
            if (pathExists(py)) CopyFileW(py.c_str(), path.c_str(), FALSE);
        }
    }
    const bool existed = pathExists(path);
    const std::string text = readFile(path);
    const std::string prevDump = root.type == js::Value::Type::Obj ? root.dump(2) : std::string();
    std::string err;
    bool pagesMigratedChanged = false;
    bool parseError = true;
    js::Value v;
    if (!text.empty()) {
        v = js::Value::parse(text, &err);
        if (v.type == js::Value::Type::Obj) parseError = false;
    }
    if (!parseError) {
        const std::string nd = v.dump(2);
        if (nd != prevDump) ++version_;  // 只有内容真的变了才升版本
        root = std::move(v);
        // 对齐原版 config.py 兼容升级：老用户已有配置但缺少 ui.onboarded 时视为已完成引导；
        // 只有真正没有配置文件的新安装（解析失败/空文件分支）才进入首次向导。
        if (!root.path("ui.onboarded")) root.set("ui.onboarded", js::Value::boolean(true));
        // 旧版收起态视图与新增默认展示项同步（仅在旧配置缺少新键时）
        if (!root.path("island.compact_default_view")) {
            std::string cv = root.strOr("island.compact_view", "clock");
            root.set("island.compact_default_view", js::Value::string(cv.empty() ? "clock" : cv));
        }
        if (!root.path("island.compact_auto_cycle"))
            root.set("island.compact_auto_cycle", js::Value::boolean(root.numOr("island.auto_cycle_s", 30.0) > 0));
        if (!root.path("island.compact_cycle_items")) {
            js::Value arr;
            arr.type = js::Value::Type::Arr;
            arr.arr.push_back(js::Value::string("clock"));
            arr.arr.push_back(js::Value::string("pet"));
            root.set("island.compact_cycle_items", arr);
        }
        // 旧配置没有 camera 段：补齐原版默认值（检测与提醒默认开启），让设置页开关显示正确
        {
            struct Def { const char* k; bool v; };
            static const Def kCam[] = {{"camera.enabled", true},
                                       {"camera.show_in_compact", true},
                                       {"camera.notify_on_start", true},
                                       {"camera.show_app_name", false}};
            for (const auto& d : kCam)
                if (!root.path(d.k)) root.set(d.k, js::Value::boolean(d.v));
            // 旧配置没有 stocks / usage 新键：补齐原版默认值
            if (!root.path("stocks.alert_enabled")) root.set("stocks.alert_enabled", js::Value::boolean(true));
            if (!root.path("usage.show_codex")) root.set("usage.show_codex", js::Value::boolean(true));
            if (!root.path("usage.show_deepseek")) root.set("usage.show_deepseek", js::Value::boolean(true));
            if (!root.path("usage.low_alert")) root.set("usage.low_alert", js::Value::boolean(true));
            if (!root.path("usage.alert_threshold")) root.set("usage.alert_threshold", js::Value::number(10));
            if (!root.path("usage.providers")) {
                js::Value arr;
                arr.type = js::Value::Type::Arr;
                root.set("usage.providers", arr);
            }
            // 旧配置没有 notify 段：补齐通知反馈/免打扰默认值
            if (!root.path("notify.dnd")) root.set("notify.dnd", js::Value::boolean(false));
            if (!root.path("notify.merge")) root.set("notify.merge", js::Value::boolean(true));
            if (!root.path("notify.dnd_start")) root.set("notify.dnd_start", js::Value::string(""));
            if (!root.path("notify.dnd_end")) root.set("notify.dnd_end", js::Value::string(""));
            if (!root.path("notify.muted_apps")) {
                js::Value arr;
                arr.type = js::Value::Type::Arr;
                root.set("notify.muted_apps", arr);
            }
            // 旧配置没有 mail 段：补齐 IMAP 邮件检查默认值
            if (!root.path("mail.interval_s")) root.set("mail.interval_s", js::Value::number(120));
            if (!root.path("mail.auto_copy_code")) root.set("mail.auto_copy_code", js::Value::boolean(true));
            if (!root.path("mail.imap")) {
                js::Value arr;
                arr.type = js::Value::Type::Arr;
                root.set("mail.imap", arr);
            }
            // 旧配置没有 dock.enabled 时按关闭处理，避免升级后自动弹出 Dock 栏
            if (!root.path("dock.enabled")) {
                root.set("dock.enabled", js::Value::boolean(false));
            }
            // 旧配置可能没有 launcher 段：补齐为数组（默认含资源管理器），否则快速启动页拖入和「添加」都会静默失败
            const js::Value* ladder = root.path("launcher");
            if (!ladder || ladder->type != js::Value::Type::Arr) {
                js::Value defs = defaultRoot();
                const js::Value* dl = defs.path("launcher");
                if (dl && dl->type == js::Value::Type::Arr) {
                    root.set("launcher", *dl);
                } else {
                    js::Value arr;
                    arr.type = js::Value::Type::Arr;
                    root.set("launcher", arr);
                }
            }
            // 旧版本（C++ 移植早期 / Python 旧版）的 island.tab_order 只记录了当时启用的页面，
            // 升级后 buildNavOrder 会把缺失的页面按默认列表补回，导致“所有页面都被塞进灵动岛”。
            // 首次加载旧配置时，把 tab_order 中未出现的已知页面并入 hidden_pages，保留旧版的页面设置；
            // 迁移后写入 ui.pages_migrated，之后用户手动启用页面不会再被重复隐藏。
            if (!root.path("ui.pages_migrated")) {
                static const char* kAllPages[] = {"home", "launch", "ctl", "msg", "weather", "clip", "trans",
                                                  "perf", "todo", "schedule", "focus", "stock", "usage"};
                const js::Value* tv = root.path("island.tab_order");
                if (tv && tv->type == js::Value::Type::Arr && !tv->arr.empty()) {
                    std::vector<std::string> listed;
                    for (const auto& it : tv->arr)
                        if (it.type == js::Value::Type::Str) listed.push_back(it.str);
                    if (!listed.empty()) {
                        js::Value hid;
                        hid.type = js::Value::Type::Arr;
                        auto hasHid = [&](const std::string& s) {
                            for (const auto& h : hid.arr)
                                if (h.str == s) return true;
                            return false;
                        };
                        if (const js::Value* hv = root.path("island.hidden_pages"))
                            if (hv->type == js::Value::Type::Arr)
                                for (const auto& it : hv->arr)
                                    if (it.type == js::Value::Type::Str && !hasHid(it.str))
                                        hid.arr.push_back(js::Value::string(it.str));
                        for (const char* page : kAllPages) {
                            if (std::string(page) == "home") continue;
                            if (std::find(listed.begin(), listed.end(), page) != listed.end()) continue;
                            if (!hasHid(page)) hid.arr.push_back(js::Value::string(page));
                        }
                        root.set("island.hidden_pages", hid);
                    }
                }
                root.set("ui.pages_migrated", js::Value::boolean(true));
                pagesMigratedChanged = true;
            }
        }
        lastSaved_ = nd;
        // 页面设置迁移结果立即落盘，避免用户尚未改动配置就退出时反复重新推断
        if (pagesMigratedChanged) save();
    } else {
        // 磁盘上有配置但解析失败：先原样备份一份（不覆盖用户原文件），再回退默认值
        if (existed && !text.empty()) backupRawFile(L"invalid");
        root = defaultRoot();
        if (existed) root.set("ui.onboarded", js::Value::boolean(true));  // 损坏的旧配置不强制重新走首次引导
        lastSaved_.clear();
        ++version_;
        if (!existed) save();  // 仅全新安装写回默认值；已有但损坏的文件保持原样
    }
    return true;
}

bool Config::save() {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    if (path.empty()) path = pathFromEnv();
    const std::string text = root.dump(2);
    // 同值不写盘、不升版本（避免无意义的磁盘与刷新开销）
    if (text == lastSaved_ && pathExists(path)) return true;
    if (!atomicWrite(path, text)) return false;
    lastSaved_ = text;
    ++version_;
    return true;
}

bool Config::backup(const std::wstring& tag, std::wstring* outPath) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    if (path.empty()) path = pathFromEnv();
    const std::string text = root.dump(2);
    // 整个“快照 -> 写 config.json -> 写备份”动作都在锁内完成，避免并发 save() 被旧快照覆盖
    if (!atomicWrite(path, text)) return false;
    if (text != lastSaved_) {
        lastSaved_ = text;
        ++version_;
    }
    const std::wstring dir = backupDir();
    std::wstring dest = uniqueBackupPath(dir, tag);
    if (dest.empty()) return false;
    if (!atomicWrite(dest, text)) {
        DeleteFileW(dest.c_str());
        return false;
    }
    pruneBackups(dir, 12);
    if (outPath) *outPath = dest;
    return true;
}

bool Config::backupRawFile(const std::wstring& tag, std::wstring* outPath) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    const std::string text = readFile(path);
    if (text.empty()) return false;
    const std::wstring dir = backupDir();
    std::wstring dest = uniqueBackupPath(dir, tag);
    if (dest.empty()) return false;
    if (!atomicWrite(dest, text)) {
        DeleteFileW(dest.c_str());
        return false;
    }
    pruneBackups(dir, 12);
    if (outPath) *outPath = dest;
    return true;
}

bool Config::applyValidated(const js::Value& merged) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    if (path.empty()) path = pathFromEnv();
    js::Value old = root;
    std::string oldSaved = lastSaved_;
    root = merged;
    const std::string text = root.dump(2);
    if (!atomicWrite(path, text)) {
        root = old;          // 保存失败回滚内存，确保不破坏当前配置
        lastSaved_ = oldSaved;
        return false;
    }
    lastSaved_ = text;
    ++version_;
    return true;
}

bool Config::setWeatherCities(const js::Value& cities) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    root.set("weather.cities", cities);
    return save();
}