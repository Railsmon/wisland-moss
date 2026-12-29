#include "config.h"

#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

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

// ---------------- M-03：凭据字段 DPAPI 加密落盘 ----------------
// 磁盘形态：translate.api_key / weather.api_key / mail.imap[].password / usage.providers[].key
// 统一写成 "dpapi1:<hex>"（CryptProtectData，绑定当前 Windows 用户，禁止 UI 提示）；
// 内存态（root / snapshot）仍是明文，旧版明文配置加载时自动重写为密文，保证向后兼容。
constexpr const char* kSecretPrefix = "dpapi1:";
const char kSecretEntropy[] = "WislandMoss.config.v1";

std::string hexEncode(const unsigned char* data, size_t n) {
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(hex[data[i] >> 4]);
        out.push_back(hex[data[i] & 0xF]);
    }
    return out;
}

bool hexDecode(const std::string& s, std::vector<unsigned char>& out) {
    if (s.size() % 2 != 0) return false;
    out.clear();
    out.reserve(s.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); i += 2) {
        int hi = nib(s[i]), lo = nib(s[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((unsigned char)((hi << 4) | lo));
    }
    return true;
}

// 成功返回 "dpapi1:<hex>"；空输入返回 ""；加密失败返回 ""（调用方据此拒绝落盘，避免回退明文）
std::string dpapiProtect(const std::string& plain) {
    if (plain.empty()) return "";
    DATA_BLOB in{(DWORD)plain.size(), (BYTE*)plain.data()};
    DATA_BLOB ent{(DWORD)(sizeof(kSecretEntropy) - 1), (BYTE*)kSecretEntropy};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"Wisland config secret", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                          &out))
        return "";
    std::string res = kSecretPrefix + hexEncode(out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return res;
}

// 非 dpapi1: 前缀 = 旧版明文，原样返回（兼容）；解密失败（换用户/换机器/损坏）返回空串
std::string dpapiUnprotect(const std::string& stored) {
    const size_t plen = strlen(kSecretPrefix);
    if (stored.compare(0, plen, kSecretPrefix) != 0) return stored;
    std::vector<unsigned char> raw;
    if (!hexDecode(stored.substr(plen), raw) || raw.empty()) return "";
    DATA_BLOB in{(DWORD)raw.size(), raw.data()};
    DATA_BLOB ent{(DWORD)(sizeof(kSecretEntropy) - 1), (BYTE*)kSecretEntropy};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return "";
    std::string res((const char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return res;
}

// 遍历所有已知凭据字段并应用 fn；返回是否有字段被处理
template <class Fn>
void mapSecretFields(js::Value& root, Fn fn) {
    auto applyTo = [&](js::Value& obj, const char* key) {
        if (obj.type != js::Value::Type::Obj) return;
        for (auto& kv : obj.obj) {
            if (kv.first == key && kv.second.type == js::Value::Type::Str) kv.second.str = fn(kv.second.str);
        }
    };
    if (auto* t = root.path("translate")) applyTo(*t, "api_key");
    if (auto* w = root.path("weather")) applyTo(*w, "api_key");
    if (auto* arr = root.path("mail.imap"); arr && arr->type == js::Value::Type::Arr)
        for (auto& it : arr->arr) applyTo(it, "password");
    if (auto* arr = root.path("usage.providers"); arr && arr->type == js::Value::Type::Arr)
        for (auto& it : arr->arr) applyTo(it, "key");
}

// 内存明文 root → 磁盘密文副本；任何敏感字段加密失败即整体失败（fail-closed）
bool encodeSecretsForDisk(const js::Value& memRoot, js::Value& diskOut) {
    diskOut = memRoot;
    bool fail = false;
    mapSecretFields(diskOut, [&](const std::string& plain) -> std::string {
        if (plain.empty()) return plain;
        if (plain.compare(0, strlen(kSecretPrefix), kSecretPrefix) == 0) return plain;  // 已是密文
        std::string enc = dpapiProtect(plain);
        if (enc.empty()) fail = true;
        return enc;
    });
    return !fail;
}

// 磁盘密文 root → 内存明文；hadPlaintext=true 表示检测到旧版明文或损坏密文，需要重写落盘
void decodeSecretsInMemory(js::Value& root, bool* hadPlaintext = nullptr) {
    bool migrated = false;
    mapSecretFields(root, [&](const std::string& stored) -> std::string {
        if (stored.empty()) return stored;
        if (stored.compare(0, strlen(kSecretPrefix), kSecretPrefix) != 0) {
            migrated = true;  // 旧版明文
            return stored;
        }
        std::string plain = dpapiUnprotect(stored);
        if (plain.empty()) migrated = true;  // 解密失败：清空该字段并重写，避免把密文当 Key 发送
        return plain;
    });
    if (hadPlaintext) *hadPlaintext = migrated;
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
    "compact_auto_cycle": true,
    "cycle_pet_s": 30,
    "cycle_info_s": 30,
    "last_tab": "home"
  },
  "media": {
    "lyrics_offset_ms": 0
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
        // M-03：先把磁盘上的 DPAPI 密文解回内存明文（旧版明文值原样兼容），再参与比较/迁移
        bool hadPlaintextSecret = false;
        decodeSecretsInMemory(v, &hadPlaintextSecret);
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
        // 收起态轮换从单一间隔升级为「表情 / 信息」各自独立时长；旧配置沿用原间隔
        if (!root.path("island.cycle_pet_s") || !root.path("island.cycle_info_s")) {
            double oldCyc = root.numOr("island.auto_cycle_s", 30.0);
            double defCyc = oldCyc > 0 ? oldCyc : 30.0;
            if (!root.path("island.cycle_pet_s")) root.set("island.cycle_pet_s", js::Value::number(defCyc));
            if (!root.path("island.cycle_info_s")) root.set("island.cycle_info_s", js::Value::number(defCyc));
        }
        if (!root.path("media.lyrics_offset_ms")) root.set("media.lyrics_offset_ms", js::Value::number(0));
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
        // 旧版明文凭据：置空 lastSaved_ 强制 save() 以密文重写磁盘
        lastSaved_ = hadPlaintextSecret ? std::string() : nd;
        // 页面设置迁移结果 / 凭据加密迁移立即落盘，避免用户尚未改动配置就退出时反复重新推断
        if (pagesMigratedChanged || hadPlaintextSecret) save();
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
    const std::string memText = root.dump(2);
    // 同值不写盘、不升版本（避免无意义的磁盘与刷新开销）
    if (memText == lastSaved_ && pathExists(path)) return true;
    js::Value disk;
    if (!encodeSecretsForDisk(root, disk)) return false;  // 加密失败拒绝落盘明文
    const std::string text = disk.dump(2);
    if (!atomicWrite(path, text)) return false;
    lastSaved_ = memText;
    ++version_;
    return true;
}

std::string Config::dumpEncrypted() const {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    js::Value disk;
    if (!encodeSecretsForDisk(root, disk)) return root.dump(2);
    return disk.dump(2);
}

bool Config::backup(const std::wstring& tag, std::wstring* outPath) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    if (path.empty()) path = pathFromEnv();
    js::Value disk;
    if (!encodeSecretsForDisk(root, disk)) return false;
    const std::string text = disk.dump(2);  // 备份与主配置同样只写 DPAPI 密文
    // 整个“快照 -> 写 config.json -> 写备份”动作都在锁内完成，避免并发 save() 被旧快照覆盖
    if (!atomicWrite(path, text)) return false;
    const std::string memText = root.dump(2);
    if (memText != lastSaved_) {
        lastSaved_ = memText;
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
    js::Value next = merged;
    decodeSecretsInMemory(next);  // 导入的配置可能带 DPAPI 密文，解回内存明文
    root = std::move(next);
    js::Value disk;
    if (!encodeSecretsForDisk(root, disk)) {  // 加密失败：回滚，不落盘明文
        root = old;
        lastSaved_ = oldSaved;
        return false;
    }
    const std::string memText = root.dump(2);
    if (!atomicWrite(path, disk.dump(2))) {
        root = old;          // 保存失败回滚内存，确保不破坏当前配置
        lastSaved_ = oldSaved;
        return false;
    }
    lastSaved_ = memText;
    ++version_;
    return true;
}

bool Config::setWeatherCities(const js::Value& cities) {
    std::lock_guard<std::recursive_mutex> lk(mx_);
    root.set("weather.cities", cities);
    return save();
}