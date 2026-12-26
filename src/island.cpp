#include <winsock2.h>

#include "island.h"
#include "ipc.h"
#include "settings.h"
#include "redact.h"
#include "urlpolicy.h"
#include "proc_util.h"
#include "styled_menu.h"
#include "theme.h"
#include "task_pool.h"

#include <d2d1helper.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <windowsx.h>
#include <wininet.h>
#include <winhttp.h>

#pragma comment(lib, "iphlpapi.lib")

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <wincodec.h>
#include <wincrypt.h>

#pragma comment(lib, "shell32.lib")

static class Island* g_mouseHookIsland = nullptr;
static class Island* g_kbdHookIsland = nullptr;

// 全局 UI 设计规范：所有页面共用同一套圆角/按钮/图标尺寸
namespace ui {
constexpr float kPagePadX = 12.0f;
constexpr float kPageTop = 54.0f;
constexpr float kCardR = 16.0f;          // 主要卡片、面板
constexpr float kRowR = 14.0f;           // 列表行、输入框、次级容器
constexpr float kPillH = 30.0f;          // 标准胶囊按钮 / 页签高度
constexpr float kPillR = kPillH * 0.5f;  // 胶囊全圆角
constexpr float kIconBtnR = 14.0f;       // 28×28 顶级图标按钮
constexpr float kInlineBtnR = 11.0f;     // 22×22 行内紧凑图标按钮
constexpr float kSmallBtnR = 12.0f;      // 24px 次级胶囊
}  // namespace ui

// 顶级圆形图标按钮的标准底：常驻浅色圆底，悬停加深（与刷新按钮一致）
static void drawIconButtonBg(Gfx& gfx, float cx, float cy, float alpha, bool hov) {
    gfx.fillCircle(cx, cy, ui::kIconBtnR, theme().hover_c(alpha * (hov ? 1.0f : 0.72f)));
}

// 岛内全局后台任务（无线扫描 / AI 用量 / 股票）：统一有界线程池，退出时先统一发停止信号再 join。
// g_islandBgStop 同时让这些任务里的 WinHTTP 请求在分块/下一请求前尽快退出。
static std::atomic<bool> g_islandBgStop{false};
static TaskPool& wirelessPool() {
    static TaskPool p(1, 2);
    return p;
}
static TaskPool& usagePool() {
    static TaskPool p(2, 8);
    return p;
}
static TaskPool& stockPool() {
    static TaskPool p(2, 4);
    return p;
}
static void islandBgBeginShutdown() {
    g_islandBgStop.store(true);
    wirelessPool().beginShutdown();
    usagePool().beginShutdown();
    stockPool().beginShutdown();
}
static void islandBgJoin() {
    wirelessPool().join();
    usagePool().join();
    stockPool().join();
}

// 无线设备电量后台扫描（避免 SetupAPI/HID 枚举阻塞界面线程）
static std::mutex g_wlMx;
static std::vector<WDev> g_wlPending;
static std::atomic<bool> g_wlBusy{false};
static std::atomic<bool> g_wlHas{false};
static void startWirelessScan() {
    if (g_wlBusy.exchange(true)) return;
    if (!wirelessPool().submit([] {
            std::vector<WDev> r = wireless::scan();
            {
                std::lock_guard<std::mutex> lk(g_wlMx);
                g_wlPending = std::move(r);
            }
            g_wlBusy = false;
            g_wlHas = true;
        })) {
        g_wlBusy = false;
    }
}

// ---------------------------------------------------------------------------
// 股票 / AI 用量 后台服务（真实网络 / 本机数据，不阻塞 UI）
// ---------------------------------------------------------------------------
namespace {

std::wstring trimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == std::wstring::npos ? L"" : s.substr(a, b - a + 1);
}

std::string trimA(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::wstring asciiLowerW(std::wstring s) {
    for (wchar_t& c : s)
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    return s;
}

std::wstring asciiUpperW(std::wstring s) {
    for (wchar_t& c : s)
        if (c >= L'a' && c <= L'z') c = (wchar_t)(c - L'a' + L'A');
    return s;
}

std::wstring normStockCode(const std::wstring& raw) {
    std::wstring c = trimW(raw);
    if (c.size() > 2) {
        std::wstring p = asciiLowerW(c.substr(0, 2));
        if (p == L"sh" || p == L"sz" || p == L"bj" || p == L"hk" || p == L"us") {
            c = p + c.substr(2);
            if (p == L"us") {
                size_t dot = c.find(L'.');
                if (dot != std::wstring::npos) c = c.substr(0, dot);
                c = L"us" + asciiUpperW(c.substr(2));
            }
            return c;
        }
    }
    if (c.size() == 6) {
        wchar_t d = c[0];
        if (d == L'6' || d == L'9') return L"sh" + c;
        if (d == L'0' || d == L'2' || d == L'3') return L"sz" + c;
        if (d == L'4' || d == L'8') return L"bj" + c;
    }
    if (c.size() == 5) return L"hk" + c;
    if (!c.empty() && c.find_first_not_of(L"0123456789") != std::wstring::npos && c.size() <= 6)
        return L"us" + asciiUpperW(c);
    return L"";
}

std::string urlEncUtf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string u((size_t)n, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), u.data(), n, nullptr, nullptr);
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char ch : u) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' ||
            ch == '_' || ch == '.' || ch == '~')
            out.push_back((char)ch);
        else {
            out.push_back('%');
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 15]);
        }
    }
    return out;
}

std::wstring gbkToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(936, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) {
        n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        if (n <= 0) return L"";
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
        return w;
    }
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(936, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring utf8ToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

// 带自定义请求头 / 超时的 HTTP GET（WinHTTP，规避 WinINet 在 HTTPS 上的证书吊销阻塞）
std::string httpGetEx(const std::wstring& url, const std::wstring& headers, DWORD* statusOut = nullptr,
                      int timeoutMs = 7000) {
    if (statusOut) *statusOut = 0;
    std::string out;
    if (g_islandBgStop.load()) return out;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{}, extra[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return out;
    bool https = (url.size() >= 8 && (url.compare(0, 8, L"https://") == 0 || url.compare(0, 8, L"HTTPS://") == 0));
    HINTERNET ses = WinHttpOpen(L"Wisland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return out;
    int connMs = (std::min)(timeoutMs, 4000);
    WinHttpSetTimeouts(ses, connMs, connMs, connMs, timeoutMs);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (con) {
        std::wstring fullPath = std::wstring(path) + extra;
        // L-04：默认保留证书吊销检查；只有遇到“吊销服务器不可达”的明确失败码才放宽重试一次
        auto attempt = [&](bool relaxRevocation, DWORD& lastErr) -> bool {
            lastErr = 0;
            HINTERNET req = WinHttpOpenRequest(con, L"GET", fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
            if (!req) {
                lastErr = GetLastError();
                return false;
            }
            if (relaxRevocation) {
                DWORD sec = SECURITY_FLAG_IGNORE_REVOCATION;
                WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
            }
            std::wstring hdr = headers;
            while (!hdr.empty() && (hdr.back() == L'\r' || hdr.back() == L'\n')) hdr.pop_back();
            if (g_islandBgStop.load()) {
                WinHttpCloseHandle(req);
                return false;
            }
            bool ok = false;
            if (WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(),
                                   hdr.empty() ? 0 : (DWORD)hdr.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                ok = true;
                DWORD st = 0, sl = sizeof(st);
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &st, &sl, WINHTTP_NO_HEADER_INDEX)) {
                    if (statusOut) *statusOut = st;
                }
                char buf[4096];
                DWORD rd = 0;
                while (!g_islandBgStop.load() && WinHttpReadData(req, buf, sizeof(buf), &rd) && rd > 0) {
                    out.append(buf, rd);
                    if (out.size() > 512 * 1024) break;
                }
            } else {
                lastErr = GetLastError();
            }
            WinHttpCloseHandle(req);
            return ok;
        };
        DWORD e = 0;
        bool sent = attempt(false, e);
        if (!sent && https && e == 12175 /* ERROR_WINHTTP_SECURE_CERT_REV_FAILED */) {
            out.clear();
            sent = attempt(true, e);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return out;
}

struct RawStock {
    std::wstring code, name, sym;
    double price = 0, prev = 0, chg = 0, pct = 0, open = 0, high = 0, low = 0;
    bool ok = false;
};

std::mutex g_stockMx;
std::vector<RawStock> g_stockPending;
std::vector<std::wstring> g_stockWatchPending;
std::wstring g_stockMsgPending;
std::atomic<bool> g_stockBusy{false};
std::atomic<bool> g_stockHas{false};
std::mutex g_stockSearchMx;
std::vector<std::pair<std::wstring, std::wstring>> g_stockSearchPending;
std::wstring g_stockSearchPendingQ;
std::atomic<bool> g_stockSearchHas{false};

void runStockSearchWorker(std::wstring query) {
    std::vector<std::pair<std::wstring, std::wstring>> res;
    std::string body = httpGetEx(L"https://smartbox.gtimg.cn/s3/?v=2&q=" + utf8ToW(urlEncUtf8(query)), L"", nullptr, 4000);
    if (!body.empty()) {
        size_t eq = body.find('=');
        std::string val = eq == std::string::npos ? body : body.substr(eq + 1);
        val = trimA(val);
        if (!val.empty() && val.back() == ';') val.pop_back();
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
        std::wstring hint = gbkToW(val);
        for (auto& ch : hint)
            if (ch == L'\\' || ch == L'"') ch = L' ';
        size_t pos = 0;
        while (pos <= hint.size() && hint.size()) {
            size_t caret = hint.find(L'^', pos);
            std::wstring item = hint.substr(pos, caret == std::wstring::npos ? std::wstring::npos : caret - pos);
            std::vector<std::wstring> f;
            size_t p = 0;
            while (true) {
                size_t t = item.find(L'~', p);
                f.push_back(item.substr(p, t == std::wstring::npos ? std::wstring::npos : t - p));
                if (t == std::wstring::npos) break;
                p = t + 1;
            }
            if (f.size() >= 3) {
                std::wstring mk = asciiLowerW(f[0]);
                if (mk == L"sh" || mk == L"sz" || mk == L"bj" || mk == L"hk" || mk == L"us") {
                    std::wstring code = normStockCode(mk + f[1]);
                    bool dup = false;
                    for (auto& e : res) if (e.first == code) { dup = true; break; }
                    if (!code.empty() && !dup) res.push_back({code, f[2].empty() ? code : f[2]});
                    if (res.size() >= 20) break;
                }
            }
            if (caret == std::wstring::npos) break;
            pos = caret + 1;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_stockSearchMx);
        g_stockSearchPending = std::move(res);
        g_stockSearchPendingQ = query;
    }
    g_stockSearchHas = true;
}

void runStockWorker(std::vector<std::wstring> watch, std::wstring query) {
    std::wstring msg;
    if (!query.empty()) {
        std::wstring code = normStockCode(query);
        if (code.empty()) {
            // smartbox 名称 / 拼音搜索，取第一条有效证券
            std::string body = httpGetEx(L"https://smartbox.gtimg.cn/s3/?v=2&q=" + utf8ToW(urlEncUtf8(query)), L"",
                                         nullptr, 4000);
            if (body.empty()) {
                msg = L"搜索失败，请检查网络或直接输入代码";
            } else {
                std::string gb = gbkToW(body).empty() ? body : body;  // 原响应为 GBK，由下面 gbkToW 统一解码
                size_t eq = gb.find('=');
                std::string val = eq == std::string::npos ? gb : gb.substr(eq + 1);
                val = trimA(val);
                if (!val.empty() && val.back() == ';') val.pop_back();
                if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
                std::wstring hint = gbkToW(val);
                for (auto& ch : hint) {
                    if (ch == L'\\' || ch == L'"') ch = L' ';
                }
                size_t pos = 0;
                while (pos < hint.size() && code.empty()) {
                    size_t caret = hint.find(L'^', pos);
                    std::wstring item = hint.substr(pos, caret == std::wstring::npos ? std::wstring::npos : caret - pos);
                    std::vector<std::wstring> f;
                    size_t p = 0;
                    while (true) {
                        size_t t = item.find(L'~', p);
                        f.push_back(item.substr(p, t == std::wstring::npos ? std::wstring::npos : t - p));
                        if (t == std::wstring::npos) break;
                        p = t + 1;
                    }
                    if (f.size() >= 3) {
                        std::wstring mk = asciiLowerW(f[0]);
                        if (mk == L"sh" || mk == L"sz" || mk == L"bj" || mk == L"hk" || mk == L"us") {
                            code = normStockCode(mk + f[1]);
                            if (!code.empty()) msg = L"已添加 " + f[2];
                        }
                    }
                    if (caret == std::wstring::npos) break;
                    pos = caret + 1;
                }
                if (code.empty()) msg = L"未找到匹配的股票";
            }
        }
        if (!code.empty()) {
            bool exists = false;
            for (const auto& w : watch)
                if (asciiLowerW(w) == asciiLowerW(code)) exists = true;
            if (!exists) watch.push_back(code);
            if (msg.empty()) msg = exists ? L"已在自选中" : L"已添加 " + code;
        }
    }
    std::vector<RawStock> res;
    if (!watch.empty()) {
        std::wstring url = L"https://qt.gtimg.cn/q=";
        for (size_t i = 0; i < watch.size(); ++i) {
            if (i) url += L",";
            url += watch[i];
        }
        std::string body = httpGetEx(url, L"", nullptr, 5000);
        std::wstring wt = gbkToW(body);
        struct Q { RawStock q; bool has = false; };
        std::vector<Q> parsed(watch.size());
        size_t pos = 0;
        while (pos < wt.size()) {
            size_t end = wt.find(L';', pos);
            std::wstring line = trimW(wt.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos));
            pos = end == std::wstring::npos ? wt.size() : end + 1;
            if (line.rfind(L"v_", 0) != 0) continue;
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring key = asciiLowerW(trimW(line.substr(2, eq - 2)));
            std::wstring val = line.substr(eq + 1);
            val = trimW(val);
            if (!val.empty() && val.back() == L';') val.pop_back();
            if (val.size() >= 2 && val.front() == L'"' && val.back() == L'"') val = val.substr(1, val.size() - 2);
            std::vector<std::wstring> f;
            size_t p = 0;
            while (true) {
                size_t t = val.find(L'~', p);
                f.push_back(val.substr(p, t == std::wstring::npos ? std::wstring::npos : t - p));
                if (t == std::wstring::npos) break;
                p = t + 1;
            }
            if (f.size() < 35) continue;
            auto num = [&](size_t idx) -> double {
                if (idx >= f.size() || f[idx].empty()) return 0;
                return _wtof(f[idx].c_str());
            };
            RawStock q;
            q.code = key;
            q.name = f[1].empty() ? key : f[1];
            q.sym = f[2];
            q.price = num(3);
            q.prev = num(4);
            q.open = num(5);
            q.chg = num(31);
            q.pct = num(32);
            q.high = num(33);
            q.low = num(34);
            if (q.prev == 0 && q.price != 0) q.chg = q.pct = 0;
            q.ok = q.price > 0 || q.prev > 0;
            for (size_t i = 0; i < watch.size(); ++i) {
                if (asciiLowerW(watch[i]) == key) {
                    parsed[i].q = q;
                    parsed[i].has = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < watch.size(); ++i) {
            if (parsed[i].has) {
                res.push_back(parsed[i].q);
            } else {
                RawStock q;
                q.code = asciiLowerW(watch[i]);
                q.name = watch[i];
                res.push_back(q);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_stockMx);
        g_stockPending = std::move(res);
        g_stockWatchPending = std::move(watch);
        g_stockMsgPending = msg;
    }
    g_stockBusy = false;
    g_stockHas = true;
}

std::wstring utf8toW(const std::string& s);

// ---- 对齐原版 services/usage.py + ui/pages/usage.py：每个字段一个独立后台任务，逐个回填 ----
struct UsageJob {
    std::wstring key;
    int kind = 0;  // 0 tokens / 1 balance / 2 session / 3 limits / 4 custom provider
    bool lowAlert = true;
    double threshold = 10;
    std::string baseUrl, apiKey;   // balance
    struct Prov { std::wstring name, url, key; };
    Prov prov;                     // custom
};
struct UsageResult {
    std::wstring key, text;
};
std::mutex g_usageMx;
std::vector<UsageResult> g_usageResults;
std::atomic<bool> g_usageBusy{false};

std::string uWtoUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring uComma(long long v) {
    std::wstring d = std::to_wstring(v), out;
    int cnt = 0;
    for (auto it = d.rbegin(); it != d.rend(); ++it) {
        out.insert(out.begin(), *it);
        if (++cnt % 3 == 0 && it + 1 != d.rend()) out.insert(out.begin(), L',');
    }
    return out;
}

std::wstring usageDataDir() {
    wchar_t b[512]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", b, 512);
    std::wstring base = (n > 0 && n < 512) ? std::wstring(b, n) : L".";
    return base + L"\\Programs\\Wisland\\data";
}

// 动态加载系统 winsqlite3.dll（与 learn.cpp 相同做法），用于读写 usage.sqlite3
struct UsageSq {
    HMODULE mod = nullptr;
    int (*open_v2)(const char*, void**, int, const char*) = nullptr;
    int (*close)(void*) = nullptr;
    int (*exec)(void*, const char*, void*, void*, char**) = nullptr;
    int (*prepare_v2)(void*, const char*, int, void**, const char**) = nullptr;
    int (*step)(void*) = nullptr;
    int (*finalize)(void*) = nullptr;
    int (*col_int64)(void*, int) = nullptr;
    int (*bind_int64)(void*, int, long long) = nullptr;
    int type = 0;
    bool load() {
        if (mod) return true;
        wchar_t sys[MAX_PATH]{};
        GetSystemDirectoryW(sys, MAX_PATH);
        mod = LoadLibraryW((std::wstring(sys) + L"\\winsqlite3.dll").c_str());
        if (!mod) return false;
        open_v2 = (decltype(open_v2))GetProcAddress(mod, "sqlite3_open_v2");
        close = (decltype(close))GetProcAddress(mod, "sqlite3_close");
        exec = (decltype(exec))GetProcAddress(mod, "sqlite3_exec");
        prepare_v2 = (decltype(prepare_v2))GetProcAddress(mod, "sqlite3_prepare_v2");
        step = (decltype(step))GetProcAddress(mod, "sqlite3_step");
        finalize = (decltype(finalize))GetProcAddress(mod, "sqlite3_finalize");
        col_int64 = (decltype(col_int64))GetProcAddress(mod, "sqlite3_column_int64");
        bind_int64 = (decltype(bind_int64))GetProcAddress(mod, "sqlite3_bind_int64");
        return open_v2 && close && exec && prepare_v2 && step && finalize && col_int64 && bind_int64;
    }
};
UsageSq& usageSq() {
    static UsageSq sq;
    sq.load();
    return sq;
}

bool usageReadTotals(long long& in, long long& out) {
    in = out = 0;
    std::wstring path = usageDataDir() + L"\\usage.sqlite3";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return true;  // 尚无记录 = 0,0
    UsageSq& sq = usageSq();
    if (!sq.mod) return false;
    void* db = nullptr;
    if (sq.open_v2(uWtoUtf8(path).c_str(), &db, 1 /*SQLITE_OPEN_READONLY*/, nullptr) != 0) {
        if (db) sq.close(db);
        return false;
    }
    bool ok = true;
    void* st = nullptr;
    if (sq.prepare_v2(db, "SELECT input, output FROM totals WHERE id=1", -1, &st, nullptr) != 0) {
        ok = false;
    } else {
        int rc = sq.step(st);
        if (rc == 100) { in = sq.col_int64(st, 0); out = sq.col_int64(st, 1); }
        else if (rc != 101) ok = false;
        sq.finalize(st);
    }
    sq.close(db);
    return ok;
}

// 对齐 services/usage.py record_usage：仅官方 DeepSeek 地址，把官方返回的 token 用量累加进 usage.sqlite3
void usageRecord(const std::string& inBase, long long input, long long output) {
    std::string b = trimA(inBase);
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b != "https://api.deepseek.com" && b != "https://api.deepseek.com/v1") return;
    if (input < 0 || output < 0) return;
    std::wstring dir = usageDataDir();
    CreateDirectoryW((std::wstring(dir.begin(), dir.begin() + dir.find_last_of(L'\\'))).c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    UsageSq& sq = usageSq();
    if (!sq.mod) return;
    void* db = nullptr;
    if (sq.open_v2(uWtoUtf8(dir + L"\\usage.sqlite3").c_str(), &db, 6 /*READWRITE|CREATE*/, nullptr) != 0) {
        if (db) sq.close(db);
        return;
    }
    sq.exec(db,
            "CREATE TABLE IF NOT EXISTS totals (id INTEGER PRIMARY KEY, input INTEGER, output INTEGER)",
            nullptr, nullptr, nullptr);
    void* st = nullptr;
    if (sq.prepare_v2(db,
                      "INSERT INTO totals VALUES (1, ?, ?) ON CONFLICT(id) DO UPDATE SET input=input+excluded.input, "
                      "output=output+excluded.output",
                      -1, &st, nullptr) == 0) {
        sq.bind_int64(st, 1, input);
        sq.bind_int64(st, 2, output);
        sq.step(st);
        sq.finalize(st);
    }
    sq.close(db);
}

std::wstring uFormatG(double v) {
    wchar_t b[64];
    swprintf(b, 64, L"%g", v);
    return b;
}
std::wstring uFmt2(double v) {
    wchar_t b[64];
    swprintf(b, 64, L"%.2f", v);
    return b;
}

// services/usage.py _reset：timestamp 秒 → " · MM-DD HH:MM 重置"
std::wstring usageResetStr(const js::Value* ts) {
    if (!ts || ts->type != js::Value::Type::Num || ts->num <= 0) return L"";
    time_t t = (time_t)ts->num;
    std::tm tm{};
    localtime_s(&tm, &t);
    wchar_t b[64];
    swprintf(b, 64, L" · %02d-%02d %02d:%02d 重置", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    return b;
}

// services/usage.py format_limits
std::wstring formatCodexLimits(const js::Value& result) {
    std::vector<std::wstring> rows;
    const js::Value* ord = result.find("ordinaryUsageAllowed");
    if (ord && ord->type == js::Value::Type::Bool && !ord->b) rows.push_back(L"当前账户的套餐用量受限");
    std::vector<std::pair<std::string, const js::Value*>> buckets;
    const js::Value* by = result.find("rateLimitsByLimitId");
    if (by && by->type == js::Value::Type::Obj && !by->obj.empty()) {
        for (const auto& kv : by->obj) buckets.push_back({kv.first, &kv.second});
    } else {
        const js::Value* rl = result.find("rateLimits");
        buckets.push_back({"codex", rl});
    }
    for (const auto& b : buckets) {
        const js::Value* lim = b.second;
        if (!lim || lim->type != js::Value::Type::Obj) continue;
        std::wstring prefix = utf8toW(b.first);
        if (const js::Value* ln = lim->find("limitName"); ln && ln->type == js::Value::Type::Str && !ln->str.empty())
            prefix = utf8toW(ln->str);
        std::wstring row = prefix;
        if (const js::Value* pl = lim->find("planType"); pl && pl->type == js::Value::Type::Str && !pl->str.empty())
            row += L" · " + utf8toW(pl->str);
        rows.push_back(row);
        std::vector<std::wstring> details;
        const char* slots[2] = {"primary", "secondary"};
        const wchar_t* fallback[2] = {L"主窗口", L"次窗口"};
        for (int si = 0; si < 2; ++si) {
            const js::Value* w = lim->find(slots[si]);
            if (!w || w->type != js::Value::Type::Obj) w = nullptr;
            const js::Value* used = w ? w->find("usedPercent") : nullptr;
            if (!used || used->type != js::Value::Type::Num) continue;
            std::wstring label = fallback[si];
            const js::Value* mins = w->find("windowDurationMins");
            if (mins && mins->type == js::Value::Type::Num && mins->num > 0) {
                long long m = (long long)mins->num;
                if (m % 1440 == 0) label = std::to_wstring(m / 1440) + L" 天";
                else if (m % 60 == 0) label = std::to_wstring(m / 60) + L" 小时";
                else label = std::to_wstring(m) + L" 分钟";
            }
            double remain = 100.0 - used->num;
            if (remain < 0) remain = 0;
            details.push_back(label + L"额度剩余 " + uFormatG(remain) + L"%" + usageResetStr(w->find("resetsAt")));
        }
        if (const js::Value* sp = lim->find("individualLimit"); sp && sp->type == js::Value::Type::Obj) {
            if (const js::Value* rp = sp->find("remainingPercent"); rp && rp->type == js::Value::Type::Num)
                details.push_back(L"个人额度剩余 " + uFormatG(rp->num) + L"%" + usageResetStr(sp->find("resetsAt")));
        }
        if (const js::Value* cr = lim->find("credits"); cr && cr->type == js::Value::Type::Obj) {
            const js::Value* un = cr->find("unlimited");
            const js::Value* bal = cr->find("balance");
            if (un && un->type == js::Value::Type::Bool && un->b) details.push_back(L"点数不限");
            else if (bal && bal->type == js::Value::Type::Num) details.push_back(L"剩余点数 " + uFormatG(bal->num));
        }
        if (details.empty()) details.push_back(L"账户未返回剩余额度");
        rows.insert(rows.end(), details.begin(), details.end());
    }
    std::wstring out;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (i) out += L"\n";
        out += rows[i];
    }
    if (out.empty()) out = L"账户未返回剩余额度";
    return out;
}

// 运行命令行并捕获 stdout（CREATE_NO_WINDOW，超时杀进程树）
bool runCapture(const std::wstring& cmd, DWORD timeoutMs, std::string& out) {
    return runCaptureCommand(cmd, timeoutMs, out);
}

// services/usage.py _codex_executable
std::wstring codexExecutable() {
    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"codex", nullptr, MAX_PATH, found, nullptr)) return found;
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring ps = std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::string out;
    if (!runCapture(L"\"" + ps +
                        L"\" -NoProfile -NonInteractive -Command \"[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
                        L"(Get-AppxPackage -Name OpenAI.Codex | Select-Object -First 1).InstallLocation\"",
                    8000, out))
        return L"";
    std::wstring loc = trimW(utf8ToW(out));
    if (loc.empty()) return L"";
    std::wstring c = loc + L"\\app\\resources\\codex.exe";
    if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
    return L"";
}

// services/usage.py _codex_executable + codex_limits：启动 codex app-server 走 JSON-RPC 读额度
std::wstring codexLimitsText(std::wstring& errOut) {
    std::wstring exe = codexExecutable();
    if (exe.empty()) {
        errOut = L"找不到 Codex CLI，请安装并登录后刷新";
        return L"";
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
    if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0)) {
        if (inR) CloseHandle(inR);
        if (inW) CloseHandle(inW);
        if (outR) CloseHandle(outR);
        if (outW) CloseHandle(outW);
        errOut = L"找不到 Codex CLI，请安装并登录后刷新";
        return L"";
    }
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = inR;
    si.hStdOutput = outW;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" app-server";
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(inR);
    CloseHandle(outW);
    if (!ok) {
        CloseHandle(inW);
        CloseHandle(outR);
        errOut = L"找不到 Codex CLI，请安装并登录后刷新";
        return L"";
    }
    std::mutex mx;
    std::condition_variable cv;
    std::string buf;
    bool eof = false;
    std::thread rd([&] {
        char tmp[4096];
        DWORD n = 0;
        while (ReadFile(outR, tmp, sizeof(tmp), &n, nullptr) && n > 0) {
            std::lock_guard<std::mutex> lk(mx);
            buf.append(tmp, n);
            cv.notify_all();
        }
        std::lock_guard<std::mutex> lk(mx);
        eof = true;
        cv.notify_all();
    });
    auto sendLine = [&](const std::string& s) {
        std::string line = s + "\n";
        DWORD wr = 0;
        WriteFile(inW, line.data(), (DWORD)line.size(), &wr, nullptr);
    };
    auto waitId = [&](int want, std::string& lineOut) -> bool {
        auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        std::unique_lock<std::mutex> lk(mx);
        for (;;) {
            size_t nl = buf.find('\n');
            if (nl != std::string::npos) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                js::Value v = js::Value::parse(line, nullptr);
                const js::Value* idv = v.find("id");
                if (idv && idv->type == js::Value::Type::Num && (int)idv->num == want) {
                    lineOut = line;
                    return true;
                }
                continue;
            }
            if (eof) return false;
            if (cv.wait_until(lk, dl) == std::cv_status::timeout) return false;
        }
    };
    auto stopProc = [&] {
        DWORD a = GetTickCount64();
        (void)a;
        TerminateProcess(pi.hProcess, 1);
        // npm .cmd 包装会额外拉起 node/codex 子进程，连同子进程一起结束
        wchar_t sys[MAX_PATH]{};
        GetSystemDirectoryW(sys, MAX_PATH);
        std::string out;
        runCapture(L"\"" + std::wstring(sys) + L"\\taskkill.exe\" /T /F /PID " + std::to_wstring(pi.dwProcessId), 3000,
                   out);
        CloseHandle(inW);
        CloseHandle(outR);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (rd.joinable()) rd.join();
    };
    sendLine("{\"id\":1,\"method\":\"initialize\",\"params\":{\"clientInfo\":{\"name\":\"wisland\",\"version\":\"1\"}}}");
    std::string reply;
    std::wstring result;
    if (!waitId(1, reply)) {
        stopProc();
        errOut = L"Codex 查询超时或进程已退出";
        return L"";
    }
    js::Value v1 = js::Value::parse(reply, nullptr);
    if (v1.find("error")) {
        stopProc();
        errOut = L"额度查询失败，请检查 Codex 登录状态和网络";
        return L"";
    }
    sendLine("{\"method\":\"initialized\"}");
    sendLine("{\"id\":2,\"method\":\"account/rateLimits/read\",\"params\":{}}");
    if (!waitId(2, reply)) {
        stopProc();
        errOut = L"Codex 查询超时或进程已退出";
        return L"";
    }
    js::Value v2 = js::Value::parse(reply, nullptr);
    if (v2.find("error")) {
        stopProc();
        errOut = L"额度查询失败，请检查 Codex 登录状态和网络";
        return L"";
    }
    const js::Value* res = v2.find("result");
    if (res && res->type == js::Value::Type::Obj) {
        // format_limits 接收的是 result 本身，不是包装后的 result.result
        result = formatCodexLimits(*res);
    } else {
        errOut = L"额度查询失败，请检查 Codex 登录状态和网络";
    }
    stopProc();
    return result;
}

// services/usage.py latest_session_tokens
long long latestSessionTokens(bool& ok) {
    ok = true;
    std::wstring home;
    wchar_t b[512]{};
    DWORD n = GetEnvironmentVariableW(L"CODEX_HOME", b, 512);
    if (n > 0 && n < 512) home = std::wstring(b, n);
    else {
        n = GetEnvironmentVariableW(L"USERPROFILE", b, 512);
        if (n == 0 || n >= 512) return -1;
        home = std::wstring(b, n) + L"\\.codex";
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path root = fs::path(home) / L"sessions";
    if (!fs::exists(root, ec)) return -1;
    fs::path newest;
    fs::file_time_type best{};
    bool any = false;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2)) continue;
        std::wstring fn = it->path().filename().wstring();
        if (fn.rfind(L"rollout-", 0) != 0 || it->path().extension() != L".jsonl") continue;
        auto mt = it->last_write_time(e2);
        if (e2) continue;
        if (!any || mt > best) { best = mt; newest = it->path(); any = true; }
    }
    if (!any) return -1;
    std::ifstream f(newest, std::ios::binary);
    if (!f) return -1;
    f.seekg(0, std::ios::end);
    long long end = (long long)f.tellg();
    std::string tail;
    while (end > 0) {
        long long start = (std::max)(0LL, end - 65536);
        f.seekg(start, std::ios::beg);
        std::string chunk((size_t)(end - start), '\0');
        f.read(chunk.data(), (std::streamsize)chunk.size());
        chunk += tail;
        std::vector<std::string> lines;
        // 对齐 services/usage.py：从后往前读，开头未完整的那一行拼到上一块再解析
        size_t firstNl = chunk.find('\n');
        if (start > 0) {
            if (firstNl == std::string::npos) {
                tail = chunk;
                end = start;
                if (end == 0) break;
                continue;
            }
            tail = chunk.substr(0, firstNl);
            std::string rest = chunk.substr(firstNl + 1);
            size_t p = 0;
            while (p <= rest.size()) {
                size_t nl = rest.find('\n', p);
                if (nl == std::string::npos) {
                    if (p < rest.size()) lines.push_back(rest.substr(p));
                    break;
                }
                lines.push_back(rest.substr(p, nl - p));
                p = nl + 1;
            }
        } else {
            tail.clear();
            size_t p = 0;
            while (p < chunk.size()) {
                size_t nl = chunk.find('\n', p);
                lines.push_back(nl == std::string::npos ? chunk.substr(p) : chunk.substr(p, nl - p));
                if (nl == std::string::npos) break;
                p = nl + 1;
            }
        }
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            const std::string& line = *it;
            if (line.find("\"token_count\"") == std::string::npos) continue;
            js::Value ev = js::Value::parse(line, nullptr);
            if (ev.type != js::Value::Type::Obj) continue;
            if (ev.strOr("type", "") != "event_msg") continue;
            const js::Value* pl = ev.find("payload");
            if (!pl || pl->type != js::Value::Type::Obj || pl->strOr("type", "") != "token_count") continue;
            const js::Value* count = pl->path("info.total_token_usage.total_tokens");
            if (count && count->type == js::Value::Type::Num) return (long long)count->num;
        }
        end = start;
    }
    (void)ok;
    return -1;
}

// services/usage.py balance_text
void usageBalanceJob(const UsageJob& job, std::wstring& out) {
    std::string base = trimA(job.baseUrl);
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base != "https://api.deepseek.com" && base != "https://api.deepseek.com/v1") {
        out = L"自定义服务地址，请到服务商后台查看余额";
        return;
    }
    std::string key = trimA(job.apiKey);
    if (key.empty()) {
        out = L"请先在 config.json 的 translate.api_key 填写 DeepSeek 密钥";
        return;
    }
    DWORD st = 0;
    std::string body = httpGetEx(L"https://api.deepseek.com/user/balance",
                                 L"Authorization: Bearer " + utf8ToW(key) + L"\r\nAccept: application/json\r\n", &st,
                                 10000);
    if (st >= 400) {
        if (st == 401) out = L"请检查 DeepSeek API Key";
        else out = L"余额查询失败（HTTP " + std::to_wstring(st) + L"）";
        return;
    }
    if (st < 200 || st >= 300 || body.empty()) {
        out = L"无法读取余额，请检查网络后刷新";
        return;
    }
    js::Value v = js::Value::parse(body, nullptr);
    std::wstring amounts;
    const js::Value* infos = v.find("balance_infos");
    if (infos && infos->type == js::Value::Type::Arr) {
        for (const auto& it : infos->arr) {
            if (it.type != js::Value::Type::Obj) continue;
            const js::Value* tb = it.find("total_balance");
            const js::Value* cu = it.find("currency");
            if (!tb || tb->type == js::Value::Type::Null || !cu || cu->type != js::Value::Type::Str || cu->str.empty())
                continue;
            std::wstring val;
            if (tb->type == js::Value::Type::Str) val = utf8toW(tb->str);
            else if (tb->type == js::Value::Type::Num) {
                wchar_t nb[64];
                swprintf(nb, 64, L"%.10g", tb->num);
                val = nb;
            }
            if (val.empty()) continue;
            if (!amounts.empty()) amounts += L" · ";
            amounts += val + L" " + utf8toW(cu->str);
        }
    }
    out = amounts.empty() ? L"接口未返回账户余额" : (L"账户余额  " + amounts);
}

// pages/usage.py _probe_custom_provider
std::wstring probeCustomProvider(const UsageJob& job) {
    std::wstring uw = trimW(job.prov.url);
    std::string url = trimA(uWtoUtf8(uw));
    while (!url.empty() && url.back() == '/') url.pop_back();
    std::string key = trimA(uWtoUtf8(trimW(job.prov.key)));
    if (url.empty() || key.empty()) return L"未配置地址或 Key";
    // M-01：自定义额度接口同样只允许 HTTPS；本机回环 http 可用但不发送 Key
    urlpolicy::Kind uk = urlpolicy::classify(url);
    if (uk == urlpolicy::Kind::Insecure || uk == urlpolicy::Kind::Invalid)
        return L"接口地址必须使用 HTTPS（明文 HTTP 会泄露 API Key），请修改服务地址";
    bool sendAuth = urlpolicy::maySendCredentials(uk);
    for (const char* ep : {"/user/balance", "/dashboard/billing/credit_grants"}) {
        DWORD st = 0;
        std::string hdr;
        if (sendAuth) hdr += "Authorization: Bearer " + key + "\r\n";
        hdr += "User-Agent: wisland-moss/0.1.0\r\nAccept: application/json\r\n";
        std::string body = httpGetEx(utf8toW(url + ep), utf8toW(hdr), &st, 4000);
        if (st < 200 || st >= 300 || body.empty()) continue;
        js::Value d = js::Value::parse(body, nullptr);
        if (d.type != js::Value::Type::Obj) continue;
        const js::Value* infos = d.find("balance_infos");
        if (infos && infos->type == js::Value::Type::Arr && !infos->arr.empty() &&
            infos->arr[0].type == js::Value::Type::Obj) {
            const js::Value* tb = infos->arr[0].find("total_balance");
            double bal = 0;
            if (tb) bal = tb->type == js::Value::Type::Num ? tb->num : atof(tb->str.c_str());
            std::string cur = "CNY";
            if (const js::Value* cu = infos->arr[0].find("currency"); cu && cu->type == js::Value::Type::Str && !cu->str.empty())
                cur = cu->str;
            bool warn = job.lowAlert && bal <= job.threshold;
            return L"余额：" + uFmt2(bal) + L" " + utf8toW(cur) + (warn ? L" ⚠低于预警" : L"");
        }
        const js::Value* ta = d.find("total_available");
        if (ta && ta->type != js::Value::Type::Null) {
            double bal = ta->type == js::Value::Type::Num ? ta->num : atof(ta->str.c_str());
            bool warn = job.lowAlert && bal <= job.threshold;
            return L"可用额度：" + uFmt2(bal) + (warn ? L" ⚠低于预警" : L"");
        }
    }
    DWORD st = 0;
    if (sendAuth && url.find("generativelanguage.googleapis.com") != std::string::npos) {
        httpGetEx(utf8toW(url + "/v1beta/models?key=" + key), L"User-Agent: wisland-moss/0.1.0\r\n", &st, 4000);
    } else {
        std::wstring hdr = sendAuth ? (L"Authorization: Bearer " + utf8toW(key) +
                                        L"\r\nUser-Agent: wisland-moss/0.1.0\r\nAccept: application/json\r\n")
                                     : std::wstring(L"User-Agent: wisland-moss/0.1.0\r\nAccept: application/json\r\n");
        httpGetEx(utf8toW(url + "/models"), hdr, &st, 4000);
    }
    if (st >= 200 && st < 400) return L"接口正常（HTTP " + std::to_wstring(st) + L"）";
    return st ? (L"查询失败：HTTP " + std::to_wstring(st)) : L"查询失败：网络不可达";
}

void startUsageJob(UsageJob job) {
    bool queued = usagePool().submit([job]() {
        std::wstring text;
        if (job.kind == 0) {
            long long in = 0, out = 0;
            if (!usageReadTotals(in, out)) {
                text = L"本地用量记录读取失败";
            } else {
                text = L"Wisland 已记录 " + uComma(in + out) + L" tokens · 输入 " + uComma(in) + L" · 输出 " +
                       uComma(out);
            }
        } else if (job.kind == 1) {
            usageBalanceJob(job, text);
        } else if (job.kind == 2) {
            bool ok = true;
            long long cnt = latestSessionTokens(ok);
            if (!ok) text = L"本机会话记录读取失败";
            else if (cnt < 0) text = L"最近本机会话暂无 token 记录";
            else text = L"最近本机会话累计 " + uComma(cnt) + L" tokens";
        } else if (job.kind == 3) {
            std::wstring err;
            text = codexLimitsText(err);
            if (text.empty()) text = err.empty() ? L"无法读取 Codex 额度，请检查 CLI 和登录状态" : err;
        } else {
            text = probeCustomProvider(job);
        }
        {
            std::lock_guard<std::mutex> lk(g_usageMx);
            g_usageResults.push_back({job.key, text});
        }
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(g_usageMx);
        g_usageResults.push_back({job.key, L"后台任务队列已满，请稍后重试"});
    }
}

}  // namespace

// dock.cpp 里的图标加载（被匿名 namespace 包着，这里用 wrapper 暴露）
HICON loadIconShared(const std::wstring& path, bool folder);

namespace {

const wchar_t* kClass = L"WislandCppIsland";
const float MARGIN = 28.0f;      // 阴影 / 抗锯齿余量（逻辑像素）

struct DpiApi {
    UINT(WINAPI* getForWindow)(HWND) = nullptr;
};

DpiApi& dpiApi() {
    static DpiApi api;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        HMODULE u = GetModuleHandleW(L"user32.dll");
        api.getForWindow = (UINT(WINAPI*)(HWND))GetProcAddress(u, "GetDpiForWindow");
    }
    return api;
}

std::wstring fmtBytes(unsigned long long n, bool rate = false) {
    const wchar_t* u[] = {L"B", L"K", L"M", L"G", L"T"};
    double v = (double)n;
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    wchar_t buf[64];
    if (v >= 100 || i == 0) swprintf(buf, 64, L"%.0f%s", v, u[i]);
    else swprintf(buf, 64, L"%.1f%s", v, u[i]);
    std::wstring s = buf;
    if (rate) s += L"/s";
    return s;
}

std::wstring fmtPct(double v) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%.0f%%", v);
    return buf;
}

std::wstring utf8toW(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string wToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

float lerpf(float a, float b, float t) { return a + (b - a) * t; }

bool insideRounded(float px, float py, float x, float y, float w, float h, float r) {
    if (px < x || py < y || px > x + w || py > y + h) return false;
    float cx = px < x + r ? x + r : (px > x + w - r ? x + w - r : px);
    float cy = py < y + r ? y + r : (py > y + h - r ? y + h - r : py);
    float dx = px - cx, dy = py - cy;
    if (dx == 0 && dy == 0) return true;
    return dx * dx + dy * dy <= r * r;
}

const wchar_t* kPageTitles[PAGE_COUNT] = {L"主页", L"快速启动", L"控制", L"消息", L"天气",
                                         L"剪贴板", L"翻译", L"性能", L"待办", L"日程",
                                         L"专注", L"股票", L"用量"};
const char* kPageKeys[PAGE_COUNT] = {"home", "launch", "ctl",    "msg", "weather", "clip",
                                    "trans", "perf",  "todo",   "schedule", "focus", "stock", "usage"};
// 对齐原版 app.py pages 声明顺序（home, launch, focus, msg, stock, weather, ctl, clip, trans, usage, perf, todo, schedule）
const char* kDefaultNavKeys[PAGE_COUNT] = {"home", "launch", "focus", "msg", "stock", "weather", "ctl",
                                           "clip", "trans",  "usage", "perf", "todo", "schedule"};

void drawNote(Gfx& g, float cx, float cy, float size, Color c) {
    g.fillEllipse(cx - size * 0.16f, cy + size * 0.30f, size * 0.30f, size * 0.24f, c);
    std::vector<D2D1_POINT_2F> stem;
    stem.push_back(D2D1::Point2F(cx + size * 0.13f, cy + size * 0.28f));
    stem.push_back(D2D1::Point2F(cx + size * 0.13f, cy - size * 0.44f));
    g.strokePath(stem, size * 0.10f, c);
    std::vector<D2D1_POINT_2F> flag;
    flag.push_back(D2D1::Point2F(cx + size * 0.13f, cy - size * 0.44f));
    flag.push_back(D2D1::Point2F(cx + size * 0.40f, cy - size * 0.30f));
    flag.push_back(D2D1::Point2F(cx + size * 0.44f, cy - size * 0.08f));
    g.strokePath(flag, size * 0.16f, c);
}

// 主页四个快捷操作的图标（kind: 0 悬停展开 1 可穿透 2 静音 3 实时字幕）
void drawActionIcon(Gfx& g, int kind, float cx, float cy, Color c) {
    if (kind == 0) {
        g.fillCircle(cx, cy - 5.0f, 4.2f, c);
        g.fillRounded(cx - 1.3f, cy - 2.0f, 2.6f, 10.0f, 1.3f, c);
        std::vector<D2D1_POINT_2F> bar;
        bar.push_back(D2D1::Point2F(cx - 5.5f, cy + 7.0f));
        bar.push_back(D2D1::Point2F(cx + 5.5f, cy + 7.0f));
        g.strokePath(bar, 1.5f, c);
    } else if (kind == 1) {
        g.strokeRounded(cx - 5.5f, cy - 8.5f, 11.0f, 16.0f, 5.5f, 1.5f, c);
        std::vector<D2D1_POINT_2F> ln;
        ln.push_back(D2D1::Point2F(cx, cy - 6.5f));
        ln.push_back(D2D1::Point2F(cx, cy - 1.0f));
        g.strokePath(ln, 1.4f, c);
    } else if (kind == 2) {
        g.fillRounded(cx - 9.0f, cy - 3.0f, 4.5f, 6.0f, 1.2f, c);
        std::vector<D2D1_POINT_2F> tri;
        tri.push_back(D2D1::Point2F(cx - 4.0f, cy - 7.0f));
        tri.push_back(D2D1::Point2F(cx + 1.5f, cy - 9.0f));
        tri.push_back(D2D1::Point2F(cx + 1.5f, cy + 9.0f));
        tri.push_back(D2D1::Point2F(cx - 4.0f, cy + 7.0f));
        g.fillPolygon(tri, c);
        std::vector<D2D1_POINT_2F> arc;
        for (int i = 0; i <= 8; ++i) {
            float u = (float)i / 8.0f;
            float ang = -0.9f + u * 1.8f;
            arc.push_back(D2D1::Point2F(cx + 4.2f + 2.6f * std::cos(ang), cy + 4.2f * std::sin(ang)));
        }
        g.strokePath(arc, 1.4f, c);
        std::vector<D2D1_POINT_2F> arc2;
        for (int i = 0; i <= 8; ++i) {
            float u = (float)i / 8.0f;
            float ang = -0.9f + u * 1.8f;
            arc2.push_back(D2D1::Point2F(cx + 6.0f + 4.4f * std::cos(ang), cy + 6.6f * std::sin(ang)));
        }
        g.strokePath(arc2, 1.4f, c);
    } else {
        g.strokeRounded(cx - 9.5f, cy - 6.5f, 19.0f, 13.0f, 4.5f, 1.5f, c);
        std::vector<D2D1_POINT_2F> l1;
        l1.push_back(D2D1::Point2F(cx - 5.0f, cy - 2.0f));
        l1.push_back(D2D1::Point2F(cx + 5.0f, cy - 2.0f));
        g.strokePath(l1, 1.4f, c);
        std::vector<D2D1_POINT_2F> l2;
        l2.push_back(D2D1::Point2F(cx - 5.0f, cy + 2.2f));
        l2.push_back(D2D1::Point2F(cx + 1.5f, cy + 2.2f));
        g.strokePath(l2, 1.4f, c);
    }
}

// 设置齿轮（导航栏最右侧独立按钮，原版 IconButton(G.GEAR, 30, 13)）
void drawGearIcon(Gfx& g, float cx, float cy, float px, Color c) {
    g.icon(L"\uE713", cx, cy, px, c);
}

// 顶部导航 11 个图标：直接用原版 theme.py G 里的 Segoe Fluent Icons 码位（与 ui/nav.py 的 drawText(glyph) 一致）
static const wchar_t* kNavGlyph[PAGE_COUNT] = {
    L"\uE80F",  // 0 主页 HOME
    L"\uECA5",  // 1 快速启动 APPS
    L"\uE9E9",  // 2 控制 SLIDERS
    L"\uE8BD",  // 3 消息 MESSAGE
    L"\uE753",  // 4 天气 CLOUD
    L"\uE77F",  // 5 剪贴板 CLIP
    L"\uF2B7",  // 6 翻译 TRANSLATE
    L"\uE950",  // 7 性能 CPU
    L"\uE9D5",  // 8 待办 TASKS
    L"\uE787",  // 9 日程 CALENDAR
    L"\uE916",  // 10 专注 TIMER
    L"\uEAFC",  // 11 股票 STOCK
    L"\uE9D9",  // 12 用量 PULSE
};

void drawTabIcon(Gfx& g, int kind, float cx, float cy, Color c, float px) {
    if (kind < 0 || kind >= PAGE_COUNT) return;
    g.icon(kNavGlyph[kind], cx, cy, px, c);
}

// 旧的纯矢量手绘版（已不再调用，保留备用）
void drawTabIconVector(Gfx& g, int kind, float cx, float cy, Color c) {
    const float sw = 1.4f;
    auto line = [&](float x0, float y0, float x1, float y1) {
        std::vector<D2D1_POINT_2F> p;
        p.push_back(D2D1::Point2F(cx + x0, cy + y0));
        p.push_back(D2D1::Point2F(cx + x1, cy + y1));
        g.strokePath(p, sw, c);
    };
    switch (kind) {
        case 0:  // 主页：房子
            line(-7.0f, -0.5f, 0, -7.0f);
            line(0, -7.0f, 7.0f, -0.5f);
            line(-4.6f, 0.5f, -4.6f, 6.6f);
            line(4.6f, 0.5f, 4.6f, 6.6f);
            line(-4.6f, 6.6f, 4.6f, 6.6f);
            break;
        case 1:  // 启动：四宫格
            g.strokeRounded(cx - 7.4f, cy - 7.4f, 6.4f, 6.4f, 1.6f, sw, c);
            g.strokeRounded(cx + 1.0f, cy - 7.4f, 6.4f, 6.4f, 1.6f, sw, c);
            g.strokeRounded(cx - 7.4f, cy + 1.0f, 6.4f, 6.4f, 1.6f, sw, c);
            g.strokeRounded(cx + 1.0f, cy + 1.0f, 6.4f, 6.4f, 1.6f, sw, c);
            break;
        case 2:  // 控制：三根滑块
            line(-7.0f, -4.4f, 7.0f, -4.4f);
            line(-7.0f, 0.0f, 7.0f, 0.0f);
            line(-7.0f, 4.4f, 7.0f, 4.4f);
            g.fillCircle(cx - 1.6f, cy - 4.4f, 2.1f, c);
            g.fillCircle(cx + 3.0f, cy, 2.1f, c);
            g.fillCircle(cx - 4.2f, cy + 4.4f, 2.1f, c);
            break;
        case 3:  // 消息：气泡
            g.strokeRounded(cx - 8.0f, cy - 6.6f, 16.0f, 11.6f, 4.0f, sw, c);
            line(-4.0f, 5.0f, -1.6f, 8.2f);
            line(-1.6f, 8.2f, 1.4f, 5.0f);
            break;
        case 4: {  // 天气：太阳 + 云
            g.strokeCircle(cx - 2.4f, cy - 2.6f, 3.4f, sw, c);
            for (int i = 0; i < 8; ++i) {
                float a = (float)i * 3.14159f / 4.0f;
                float r0 = 5.4f, r1 = 7.4f;
                line(-2.4f + std::cos(a) * r0, -2.6f + std::sin(a) * r0,
                     -2.4f + std::cos(a) * r1, -2.6f + std::sin(a) * r1);
            }
            break;
        }
        case 5:  // 剪贴：写字板
            g.strokeRounded(cx - 6.4f, cy - 5.6f, 12.8f, 13.4f, 3.0f, sw, c);
            g.strokeRounded(cx - 3.2f, cy - 7.6f, 6.4f, 3.6f, 1.2f, sw, c);
            line(-3.4f, -0.4f, 3.4f, -0.4f);
            line(-3.4f, 3.6f, 3.4f, 3.6f);
            break;
        case 6:  // 翻译：文 + A
            line(-7.6f, -5.0f, 1.0f, -5.0f);
            line(-3.3f, -7.4f, -3.3f, -5.0f);
            line(-5.6f, -0.2f, -3.3f, 5.4f);
            line(-1.0f, -0.2f, -3.3f, 5.4f);
            line(-5.0f, 2.6f, -1.6f, 2.6f);
            line(2.4f, 5.4f, 4.8f, -3.4f);
            line(4.8f, -3.4f, 7.2f, 5.4f);
            line(3.4f, 1.6f, 6.2f, 1.6f);
            break;
        case 7:  // 性能：芯片
            g.strokeRounded(cx - 5.6f, cy - 5.6f, 11.2f, 11.2f, 2.2f, sw, c);
            g.strokeRounded(cx - 2.0f, cy - 2.0f, 4.0f, 4.0f, 0.8f, sw, c);
            for (int i = 0; i < 3; ++i) {
                float d = -3.4f + i * 3.4f;
                line(d, -8.4f, d, -5.6f);
                line(d, 5.6f, d, 8.4f);
                line(-8.4f, d, -5.6f, d);
                line(5.6f, d, 8.4f, d);
            }
            break;
        case 8:  // 待办：清单
            line(-2.6f, -5.6f, 7.4f, -5.6f);
            line(-2.6f, 0.0f, 7.4f, 0.0f);
            line(-2.6f, 5.6f, 7.4f, 5.6f);
            for (int i = -1; i <= 1; ++i) {
                float y = (float)i * 5.6f;
                line(-7.4f, y, -6.0f, y + 1.4f);
                line(-6.0f, y + 1.4f, -4.4f, y - 1.6f);
            }
            break;
        case 9:  // 日程：日历
            g.strokeRounded(cx - 7.0f, cy - 6.2f, 14.0f, 12.8f, 2.8f, sw, c);
            line(-7.0f, -2.4f, 7.0f, -2.4f);
            line(-3.4f, -8.4f, -3.4f, -5.2f);
            line(3.4f, -8.4f, 3.4f, -5.2f);
            break;
        default:  // 专注：番茄钟
            g.strokeCircle(cx, cy + 0.8f, 6.2f, sw, c);
            line(0.0f, 0.8f, 0.0f, -3.0f);
            line(0.0f, 0.8f, 3.2f, 2.2f);
            line(-2.0f, -7.0f, 2.0f, -7.0f);
            break;
    }
}

void mediaKey(WORD vk) {
    keybd_event(vk, 0, 0, 0);
    keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
}


}  // namespace

float Island::contentHeight() const {
    switch (page_) {
        case PAGE_HOME: return 176.0f;
        case PAGE_LAUNCH: {
            int n = launchLoaded_ ? (int)launchItems_.size() : 0;
            if (!launchLoaded_ && cfg_) {
                const js::Value* a = cfg_->root.path("launcher");
                if (a && a->type == js::Value::Type::Arr) n = (int)a->arr.size();
            }
            int rows = (std::max)(1, (n + 3) / 4);
            return clampf(46.0f + rows * 92.0f, 176.0f, 350.0f);
        }
        case PAGE_CTL: return ctlSub_ ? 308.0f : (clash_.state().ok ? 200.0f : 180.0f);
        case PAGE_MSG: return 270.0f;
        case PAGE_WEATHER: return 366.0f;
        case PAGE_CLIP: return clipContentHeight();
        case PAGE_TRANS: return 330.0f;
        case PAGE_PERF: {
            auto ion = [&](const char* k) {
                std::string key = std::string("perf.item.") + k;
                return cfgB(key.c_str(), true);
            };
            bool cpuChips = ion("freq") || ion("cpu_temp");
            bool cpuHint = ion("cpu_temp");
            bool gpuChips = ion("gpu_temp") || ion("gpu_fan") || ion("gpu_power") || ion("gpu_vram");
            bool netCard = ion("net") || ion("disk");
            float h = (86.0f + (cpuChips ? 28.0f : 0.0f) + (cpuHint ? 20.0f : 0.0f)) + 86.0f +
                      (86.0f + (gpuChips ? 28.0f : 0.0f)) + (netCard ? 40.0f : 0.0f) + 13.0f;
            h += netCard ? 4.0f * 8.0f : 3.0f * 8.0f;
            return h;
        }
        case PAGE_TODO: return 300.0f;
        case PAGE_SCHEDULE: return schedContentHeight();
        case PAGE_FOCUS: return focusPresetOpen_ ? 372.0f : 252.0f;
        case PAGE_STOCK: return stockContentHeight();
        case PAGE_USAGE: return usageContentHeight();
        default: return 300.0f;
    }
}

float Island::collapsedW() const {
    // 对齐原版 compact.size_hint()：宽度按 mode()（compact_priority 选出的实际内容）计算，
    // 而不是只看 capView_。时钟/表情视图播放音乐时 mode 为 media，也必须按歌词宽度展开。
    const int ck = compactPriorityKind();
    const int nb = (notifyCounts_.qq > 0 ? 1 : 0) + (notifyCounts_.wechat > 0 ? 1 : 0) +
                   (notifyCounts_.mail > 0 ? 1 : 0);
    if (ck == 1) {
        // 活动提示（音量/亮度为 280；通知/翻译按标题+副标题宽度）
        if (act_.kind == 1) return 280.0f;
        float tw = gfx_.textWidth(act_.title, 13.0f, 600);
        float sw = act_.sub.empty() ? 0.0f : gfx_.textWidth(act_.sub, 12.0f, 400);
        return clampf(70.0f + tw + sw + 24.0f, 220.0f, 460.0f);
    }
    if (ck == 2) {
        // 摄像头刚开启时先在岛内显示一行文字（对齐原版 size_hint camera 分支）
        if (isVertical()) return 42.0f;
        std::wstring lab = cameraUnknown_ ? L"状态未知" : L"摄像头已启用";
        return clampf(gfx_.textWidth(lab, 12.5f, 500) + 46.0f + nb * 12.0f, 118.0f, 280.0f);
    }
    if (ck == 3) {
        if (isVertical()) return 42.0f;
        return 640.0f + nb * 12.0f;   // SUB_W
    }
    // 左右停靠为竖向胶囊：宽固定 42（W_VERT），高度随内容项堆叠
    if (isVertical()) return 42.0f;
    const int view = ck == 4 ? 2 : (ck == 5 ? 0 : capView_);
    if (view == 2) {
        // 原版 compact.size_hint 横向音乐分支：
        // 未播放且无标题按 190；有标题/播放中按 max(300, _lyr_w) + 34（_lyr_w 最少 640）。
        bool playing = mediaSt_.has && mediaSt_.playing;
        bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
        if (!playing && !hasTitle) return 190.0f + nb * 12.0f;
        return (std::max)(300.0f, lyrW_) + 34.0f + nb * 12.0f;
    }
    if (view == 1) return 150.0f + nb * 14.0f;
    IdleInfo it = idleInfo();
    float w = 24.0f;
    if (it.time) w += 56.0f;
    if (it.date) w += 36.0f;
    if (it.weather) w += 58.0f;
    w += (float)it.devs.size() * 54.0f;
    if (it.pc) w += 52.0f;
    if (it.pomo) w += 62.0f;
    if (it.perf) w += 92.0f;
    if (it.camera) w += cameraItemW();
    w += nb * 14.0f;
    return (std::max)(92.0f, w);
}

bool Island::cfgB(const char* key, bool def) const { return cfg_ ? cfg_->root.boolOr(key, def) : def; }
int Island::cfgI(const char* key, int def) const {
    if (!cfg_) return def;
    const js::Value* v = cfg_->root.path(key);
    return (v && v->type == js::Value::Type::Num) ? (int)std::lround(v->num) : def;
}
double Island::cfgD(const char* key, double def) const {
    if (!cfg_) return def;
    const js::Value* v = cfg_->root.path(key);
    return (v && v->type == js::Value::Type::Num) ? v->num : def;
}

Island::IdleInfo Island::idleInfo() const {
    IdleInfo it;
    it.time = cfgB("island.show_time", true);
    it.date = it.time && cfgB("island.show_date", true);
    it.weather = cfgB("island.show_weather", true) && capWOk_;
    it.temp = capWTemp_;
    it.code = capWCode_;
    it.isDay = capWIsDay_;
    // 无线设备电量徽章：对齐原版 _idle_items（show_wireless / headset_first 排序 / count 截断 1..3）
    if (cfgB("island.show_wireless", true) && !capDevs_.empty()) {
        std::vector<WDev> list = capDevs_;
        if (cfgB("island.wireless_headset_first", true)) {
            std::stable_sort(list.begin(), list.end(),
                             [](const WDev& a, const WDev& b) { return (a.kind == "headset") > (b.kind == "headset"); });
        }
        int cnt = cfgI("island.wireless_count", 3);
        cnt = (std::max)(1, (std::min)(3, cnt));
        for (auto& d : list) {
            if ((int)it.devs.size() >= cnt) break;
            IdleInfo::Dev od;
            od.pct = d.pct;
            od.charging = d.charging;
            if (d.kind == "headset") od.glyph = 2;
            else if (d.kind == "mouse") od.glyph = 3;
            else if (d.kind == "keyboard") od.glyph = 4;
            else if (d.kind == "gamepad") od.glyph = 5;
            else od.glyph = 1;
            it.devs.push_back(od);
        }
    }
    it.pc = cfgB("island.show_pc_battery", true) && capPcPresent_;
    it.pcPct = capPcPct_;
    it.pcCharging = capPcCharging_;
    it.pomo = cfgB("island.show_pomodoro", true) && (focusPhase_ != 0 || fakeIdlePomo_);
    it.pomoPhase = focusPhase_ != 0 ? focusPhase_ : 1;
    it.pomoSec = focusPhase_ != 0 ? (std::max)(0, focusRemaining_) : 832;
    it.perf = cfgB("island.show_perf", false);
    it.cpuPct = capCpu_;
    it.memPct = capMem_;
    it.camera = cameraOn_;
    return it;
}

// ---------------- 摄像头隐私提醒（对齐原版 camera_monitor.py + app.on_camera + compact camera） ----------------
static void drawCamIcon(Gfx& g, float cx, float cy, float s, Color col) {
    // 原版 compact._paint_camera_mark：G.CAMERA（Segoe Fluent Icons E722）
    g.icon(L"\uE722", cx, cy, s * 1.05f, col);
}

std::wstring Island::cameraLabel() const {
    if (!cameraOn_) return L"";
    if (GetTickCount64() >= cameraTextUntil_) return L"";
    if (cameraUnknown_) return L"状态未知";
    return L"摄像头已启用";
}

float Island::cameraItemW() const {
    if (!cameraOn_) return 0.0f;
    std::wstring label = cameraLabel();
    if (!label.empty()) {
        float tw = (std::min)(96.0f, const_cast<Gfx&>(gfx_).textWidth(label, 11.5f, 500));
        return tw + 14.0f;
    }
    return 26.0f + 6.0f;
}

void Island::drawCameraMark(float cx, float cy, float a, float radius) {
    // 原版 compact._paint_camera_mark：0.16 透明圆底 + G.CAMERA(E722) 码位，字号 radius*1.15
    const char* sem = cameraUnknown_ ? "warn" : "danger";
    gfx_.fillCircle(cx, cy, radius, theme().sem(sem, 0.16f * a));
    gfx_.icon(L"\uE722", cx, cy, radius * 1.15f, theme().sem(sem, a));
}

void Island::drawCameraText(float left, float top, float w, float h, float a) {
    ULONGLONG ms = GetTickCount64();
    float u = clampf((float)(ms - cameraModeStart_) / 280.0f, 0.0f, 1.0f);
    float fade = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
    float aa = a * fade;
    std::wstring label = cameraUnknown_ ? L"状态未知" : L"摄像头已启用";
    if (isVertical()) {
        std::vector<std::wstring> lines;
        if (gfx_.textWidth(label, 9.5f, 500) > w - 8.0f && label.size() > 3) {
            lines.push_back(label.substr(0, 3));
            lines.push_back(label.substr(3));
        } else {
            lines.push_back(label);
        }
        const float lh = 14.0f;
        float y0 = top + h / 2.0f - lh * (float)lines.size() / 2.0f;
        for (size_t i = 0; i < lines.size(); ++i)
            gfx_.text(lines[i], left, y0 + (float)i * lh, w, lh, 9.5f, 500, theme().text(0.94f * aa), 1, 1);
        return;
    }
    float ww = (std::max)(10.0f, w - 36.0f);
    gfx_.text(label, left + 18.0f, top, ww, h, 12.5f, 500, theme().text(0.95f * aa), 1, 1);
}

void Island::drawCapSubtitle(float left, float top, float w, float h, double now, float a) {
    (void)now;
    std::wstring jp = liveSubJp(), zh = liveSubZh();
    if (jp.empty() && zh.empty()) return;
    float maxW = (std::max)(40.0f, w - 48.0f);
    float y1 = top + (h - 34.0f) / 2.0f;
    if (!jp.empty()) {
        std::wstring j = elideLeft(jp, maxW, 12.5f, false);
        gfx_.text(j, left + 24.0f, y1, maxW, 24.0f, 12.5f, 400, theme().text(0.62f * a), 1, 1);
    }
    if (!zh.empty()) {
        std::wstring z = elideLeft(zh, maxW, 15.5f, false);
        gfx_.text(z, left + 24.0f, y1 + 24.0f, maxW, 26.0f, 15.5f, 600, theme().text(0.96f * a), 1, 1);
    }
}

void Island::cameraOnUpdate(const CameraSnapshot& d) {
    cameraSt_ = d;
    bool inUse = (d.state == L"in_use");
    bool was = cameraInUse_;
    bool enabled = cfgB("camera.enabled", true);
    bool showCompact = cfgB("camera.show_in_compact", true);
    bool showApp = cfgB("camera.show_app_name", true);
    std::wstring appName = showApp ? d.appName : L"";
    // 收起态：正在使用（或使用后状态未知）时持续显示；检测不可用不常驻打扰
    bool on = inUse || (d.state == L"unknown" && was);
    if (on && !enabled) on = false;
    if (on && !showCompact) on = false;
    if (appName.size() > 32) appName.resize(32);

    bool wasOn = cameraOn_;
    cameraOn_ = on;
    cameraApp_ = appName;
    cameraUnknown_ = !inUse;
    ULONGLONG ms = GetTickCount64();
    if (cameraOn_ && !wasOn) {
        // 开始使用时先在岛内短暂显示一行文字（3.2s），之后收成纯图标常驻
        cameraTextUntil_ = ms + 3200;
        cameraModeStart_ = ms;
        cameraTextShown_ = false;
        geomDirty_ = true;
        cycleLast_ = nowSeconds();
    } else if (!cameraOn_) {
        cameraTextUntil_ = 0;
        if (wasOn) {
            cameraTextShown_ = false;
            geomDirty_ = true;
        }
    }

    if (inUse && !was && enabled && cfgB("camera.notify_on_start", true) && !showCompact) {
        int cnt = d.activeCount;
        std::wstring sub;
        if (!appName.empty()) {
            sub = appName + L" 正在使用摄像头";
            if (cnt > 1) sub = appName + L" 等 " + std::to_wstring(cnt) + L" 个应用正在使用摄像头";
        } else {
            sub = cnt <= 1 ? L"有应用正在使用摄像头"
                           : L"有 " + std::to_wstring(cnt) + L" 个应用正在使用摄像头";
        }
        Color danger = theme().sem("danger");
        showActivity(5, L"摄像头正在使用", sub, 4.0, 0.0f, false, &danger, L"\uE722");
    }
    cameraInUse_ = inUse;
    geomDirty_ = true;
}

void Island::cameraTick() {
    if (camera::takeRefresh()) camera_.refreshNow();
    unsigned long long sq = camera_.seq();
    if (sq != cameraSeq_) {
        cameraSeq_ = sq;
        cameraOnUpdate(camera_.snapshot());
    }
    ULONGLONG ms = GetTickCount64();
    bool camText = cameraOn_ && ms < cameraTextUntil_;
    if (camText && !cameraTextShown_) {
        cameraTextShown_ = true;
        if (cameraModeStart_ == 0) cameraModeStart_ = ms;
        geomDirty_ = true;
    } else if (!camText && cameraTextShown_) {
        cameraTextShown_ = false;
        geomDirty_ = true;
    }
}

// ============================================================================
// 消息提醒（对齐原版 services/notify.py + app.on_notified/on_counts + pages/home.py MessagesPage）
// ============================================================================
static unsigned notifyTint(const std::wstring& kind) {
    if (kind == L"qq") return 0x12B7F5;
    if (kind == L"wechat") return 0x07C160;
    if (kind == L"mail") return 0xFF9F0A;
    return 0x8E8E93;
}

void Island::drawNotifyBadges(float right, float cy, float a) {
    // 原版 compact._badges：从右往左 邮件 / 微信 / QQ 圆点（颜色用 KIND_COLORS）
    float x = right;
    const wchar_t* order[3] = {L"mail", L"wechat", L"qq"};
    for (int i = 0; i < 3; ++i) {
        int n = 0;
        if (i == 0) n = notifyCounts_.mail;
        else if (i == 1) n = notifyCounts_.wechat;
        else n = notifyCounts_.qq;
        if (n <= 0) continue;
        gfx_.fillCircle(x - 4.0f, cy, 4.0f, rgba(notifyTint(order[i]), a));
        x -= 13.0f;
    }
}

void Island::drawNotifyBadgesVertical(float cx, float cy, float a) {
    struct B { const wchar_t* kind; int n; };
    B all[3] = {{L"mail", notifyCounts_.mail}, {L"wechat", notifyCounts_.wechat}, {L"qq", notifyCounts_.qq}};
    std::vector<const wchar_t*> active;
    for (auto& b : all)
        if (b.n > 0) active.push_back(b.kind);
    if (active.empty()) return;
    float span = (float)(active.size() - 1) * 9.0f;
    float x0 = cx - span / 2.0f;
    for (size_t i = 0; i < active.size(); ++i)
        gfx_.fillCircle(x0 + (float)i * 9.0f, cy, 3.2f, rgba(notifyTint(active[i]), a));
}

void Island::notifyTick() {
    NotifyCounts nc = notify_.counts();
    if (nc != notifyCounts_) {
        notifyCounts_ = nc;
        geomDirty_ = true;
    }
    NotifyEntry ev;
    int n = 0;
    while (n < 8 && notify_.popEvent(ev)) {
        ++n;
        unsigned rgb = notifyTint(ev.kind);
        int kind = 0;  // 0 = 默认铃铛
        if (ev.kind == L"mail") kind = 6;
        else if (ev.kind == L"qq") kind = 7;
        else if (ev.kind == L"wechat") kind = 8;
        Color c = rgba(rgb, 1.0f);
        std::wstring sub = ev.kind == L"mail" ? L"新邮件" : (ev.sender.empty() ? L"新消息" : ev.sender);
        if (ev.count > 1) sub += L" ×" + std::to_wstring(ev.count);
        const wchar_t* evGlyph = ev.kind == L"mail" ? L"\uE715"
                              : ev.kind == L"qq" ? L"\uE8F2"
                              : ev.kind == L"wechat" ? L"\uE8BD" : L"\uEA8F";
        showActivity(kind, ev.name.empty() ? L"新消息" : ev.name, sub, 4.0, 0.0f, false, &c, evGlyph, true);
    }
    // IMAP 验证码：按设置自动复制到剪贴板，并在灵动岛放大显示 6 秒
    VerifyEvent ve;
    int vn = 0;
    while (vn < 4 && notify_.popVerify(ve)) {
        ++vn;
        bool copy = cfg_ ? cfg_->root.boolOr("mail.auto_copy_code", true) : true;
        std::wstring sub;
        if (copy) {
            if (copyClipboardText(ve.code))
                sub = L"已复制到剪贴板，直接粘贴";
            else
                sub = L"复制失败，点击重试";
        } else {
            sub = L"点击复制到剪贴板";
        }
        Color c = rgba(notifyTint(L"mail"), 1.0f);
        std::wstring title = L"验证码 " + ve.code;
        showActivity(6, title, sub, 6.0, 0.0f, false, &c, L"\uE715", true);
        if (act_.active && act_.title == title) act_.copyCode = ve.code;
    }
}

void Island::msgLayout(const Box& b, float* tileX, float* tileY, float& tileW, float& tileH,
                       float& clearX, float& clearY, float& clearW, float& clearH,
                       float& listX, float& listY, float& listW, float& listH) const {
    const float lx = b.x + ui::kPagePadX, top = b.y + ui::kPageTop;
    const float gap = 8.0f;
    tileW = (b.w - ui::kPagePadX * 2.0f - gap * 2.0f) / 3.0f;
    tileH = 84.0f;
    if (tileX)
        for (int i = 0; i < 3; ++i) tileX[i] = lx + (float)i * (tileW + gap);
    if (tileY) *tileY = top;
    clearW = 104.0f;
    clearH = ui::kPillH;
    clearX = b.x + b.w - ui::kPagePadX - clearW;
    clearY = top + tileH + 8.0f;
    listX = lx;
    listY = clearY + clearH + 8.0f;
    listW = b.w - ui::kPagePadX * 2.0f;
    listH = (std::max)(0.0f, b.y + b.h - 12.0f - listY);
}

void Island::msgClearAll() {
    notify_.clearAll();
    notifyCounts_ = notify_.counts();
    geomDirty_ = true;
    if (expanded_ && page_ == PAGE_MSG) paint();
}

std::wstring Island::diagSummary() const {
    std::wstring s = L"状态=运行 · 页面=";
    s += (page_ >= 0 && page_ < PAGE_COUNT) ? kPageTitles[page_] : L"—";
    s += L" · 展开=";
    s += expanded_ ? L"是" : L"否";
    s += L" · 穿透=";
    s += clickThrough_ ? L"开" : L"关";
    s += L" · 定时器=运行";
    return s;
}

std::wstring Island::notifySummary() {
    NotifyCounts c = notify_.counts();
    size_t h = notify_.history().size();
    bool dnd = cfg_ ? cfg_->root.boolOr("notify.dnd", false) : false;
    int muted = 0;
    if (cfg_) {
        const js::Value* mv = cfg_->root.path("notify.muted_apps");
        if (mv && mv->type == js::Value::Type::Arr) muted = (int)mv->arr.size();
    }
    wchar_t buf[200];
    swprintf(buf, 200, L"免打扰=%ls · 历史 %zu 条 · 静音应用 %d 个 · 未读 QQ/微信/邮件=%d/%d/%d",
             dnd ? L"开" : L"关", h, muted, c.qq, c.wechat, c.mail);
    return std::wstring(buf) + L" · " + notify_.mailSummary();
}

void Island::persistCompactView() {
    if (!cfg_) return;
    const char* nm = capView_ == 1 ? "pet" : (capView_ == 2 ? "music" : "clock");
    cfg_->root.set("island.compact_view", js::Value::string(nm));
    cfg_->save();
}

void Island::cycleCompactView(int step) {
    // 对齐原版 compact.cycle_view：只在 island.compact_cycle_items 勾选的视图间轮换；
    // step=+1 下一个 / -1 上一个（滚轮向下一格）。
    std::vector<int> items;
    if (cfg_) {
        const js::Value* arr = cfg_->root.path("island.compact_cycle_items");
        if (arr && arr->type == js::Value::Type::Arr) {
            for (const auto& v : arr->arr) {
                if (v.type != js::Value::Type::Str) continue;
                int id = v.str == "pet" ? 1 : (v.str == "music" ? 2 : (v.str == "clock" ? 0 : -1));
                if (id >= 0 && std::find(items.begin(), items.end(), id) == items.end()) items.push_back(id);
            }
        }
    }
    if (items.empty()) items = {0, 1, 2};
    int idx = 0;
    auto it = std::find(items.begin(), items.end(), capView_);
    if (it == items.end()) {
        items.insert(items.begin(), capView_);
        idx = 0;
    } else {
        idx = (int)(it - items.begin());
    }
    int n = (int)items.size();
    int next = items[((idx + step) % n + n) % n];
    if (next == capView_) return;
    capView_ = next;
    mediaPrevCap_ = -1;
    mediaBackAt_ = 0;
    mediaCapScroll_ = 0.0f;
    mediaCapLastMs_ = 0;
    persistCompactView();
    geomDirty_ = true;
    relayout();
}

// 每秒刷新一次：天气 / 电脑电池 / 性能采样 + 收起态视图轮换（对齐原版 app.py auto_cycle）
void Island::tickIdle(double now) {
    ULONGLONG nowMs = GetTickCount64();
    if (idleTickMs_ && nowMs - idleTickMs_ < 900) return;
    idleTickMs_ = nowMs;
    if (cycleLast_ <= 0.0) cycleLast_ = now;

    auto l = weather_.snapshotAll();
    if (cfg_) weather_.flushConfig(cfg_);  // 后台添加城市完成后的持久化在 UI 线程进行
    if (!l.empty() && l[0].ok) {
        capWOk_ = true;
        capWTemp_ = l[0].temp;
        capWCode_ = l[0].code;
        capWIsDay_ = l[0].isDay;
    } else {
        capWOk_ = false;
    }

    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps) && ps.BatteryFlag != 128 && ps.BatteryLifePercent != 255) {
        capPcPresent_ = true;
        capPcPct_ = ps.BatteryLifePercent;
        capPcCharging_ = ps.ACLineStatus == 1 && ps.BatteryFlag != 8;
    } else {
        capPcPresent_ = false;
    }

    if (cfgB("island.show_perf", false) || (expanded_ && page_ == PAGE_PERF)) {
        metrics_.start();  // 仅在收起态性能徽标或性能页真正需要时启动（含 NVML 初始化）
        Sample s = metrics_.sample();
        capCpu_ = s.cpu;
        capMem_ = s.memPct;
    }

    // 无线设备电量周期扫描（默认 15s，原版 wireless.interval_s）
    {
        int iv = cfgI("wireless.interval_s", 15);
        iv = (std::max)(5, (std::min)(600, iv));
        if (!devScanInit_ || nowMs - devScanMs_ >= (ULONGLONG)iv * 1000ULL) {
            devScanInit_ = true;
            devScanMs_ = nowMs;
            startWirelessScan();
        }
        if (g_wlHas.exchange(false)) {
            std::vector<WDev> r;
            {
                std::lock_guard<std::mutex> lk(g_wlMx);
                r = std::move(g_wlPending);
            }
            // 对齐原版 WirelessService._on_done：隐藏列表 / 别名 / 低电量提醒阈值
            std::vector<WDev> devs;
            {
                std::unordered_set<std::wstring> hiddenSet;
                if (cfg_) {
                    if (const js::Value* hv = cfg_->root.path("wireless.hidden"); hv && hv->type == js::Value::Type::Arr) {
                        for (const auto& v : hv->arr)
                            if (v.type == js::Value::Type::Str) hiddenSet.insert(asciiLowerW(utf8toW(v.str)));
                    }
                }
                const js::Value* aliasesV = cfg_ ? cfg_->root.path("wireless.aliases") : nullptr;
                auto lookupAlias = [&](const std::wstring& k) -> std::wstring {
                    if (!aliasesV || aliasesV->type != js::Value::Type::Obj || k.empty()) return L"";
                    std::string ku = wToUtf8(k);
                    for (const auto& kv : aliasesV->obj) {
                        if (kv.first == ku && kv.second.type == js::Value::Type::Str && !kv.second.str.empty())
                            return utf8toW(kv.second.str);
                    }
                    return L"";
                };
                for (auto& d : r) {
                    std::wstring keySrc = !d.addr.empty() ? d.addr : d.name;
                    std::wstring keyL = asciiLowerW(keySrc);
                    std::wstring trimKey = trimW(keySrc);
                    if (hiddenSet.count(keyL) || hiddenSet.count(asciiLowerW(trimKey))) continue;
                    std::wstring al = lookupAlias(d.addr);
                    if (al.empty()) al = lookupAlias(d.name);
                    if (al.empty()) al = lookupAlias(trimKey);
                    if (!al.empty()) d.name = al;
                    devs.push_back(d);
                }
                if (cfgB("wireless.low_alert", true)) {
                    int thDefault = cfgI("wireless.low_pct", 20);
                    if (thDefault <= 0) thDefault = 20;
                    const js::Value* thV = cfg_ ? cfg_->root.path("wireless.thresholds") : nullptr;
                    auto thresholdFor = [&](const WDev& d) -> int {
                        if (thV && thV->type == js::Value::Type::Obj) {
                            for (const std::wstring& cand : {d.addr, d.name}) {
                                if (cand.empty()) continue;
                                std::string ku = wToUtf8(cand);
                                for (const auto& kv : thV->obj) {
                                    if (kv.first == ku && kv.second.type == js::Value::Type::Num) {
                                        int v = (int)std::lround(kv.second.num);
                                        if (v != 0) return v;
                                    }
                                }
                            }
                        }
                        return thDefault;
                    };
                    std::unordered_set<std::wstring> active;
                    for (const auto& d : devs) {
                        std::wstring key = asciiLowerW(!d.addr.empty() ? d.addr : d.name);
                        active.insert(key);
                        int th = thresholdFor(d);
                        if (d.pct <= th && !wlAlerted_.count(key)) {
                            wlAlerted_.insert(key);
                            Color c = theme().sem("danger", 1.0f);
                            std::wstring title = (d.name.empty() ? L"无线设备" : d.name) + L" 电量低";
                            std::wstring sub = L"剩余 " + std::to_wstring(d.pct) + L"%";
                            showActivity(0, title, sub, 4.5, 0.0f, false, &c, L"\uE83F");
                        }
                    }
                    for (auto it = wlAlerted_.begin(); it != wlAlerted_.end();) {
                        if (!active.count(*it)) it = wlAlerted_.erase(it);
                        else ++it;
                    }
                }
            }
            bool diff = devs.size() != capDevs_.size();
            if (!diff) {
                for (size_t i = 0; i < devs.size(); ++i) {
                    if (devs[i].pct != capDevs_[i].pct || devs[i].charging != capDevs_[i].charging ||
                        devs[i].name != capDevs_[i].name || devs[i].kind != capDevs_[i].kind) {
                        diff = true;
                        break;
                    }
                }
            }
            if (diff) {
                capDevs_ = std::move(devs);
                geomDirty_ = true;
            }
        }
    }

    // 股票行情 / AI 额度后台结果回收 + 定时刷新
    if (g_stockHas.exchange(false)) {
        std::vector<RawStock> r;
        std::vector<std::wstring> nw;
        std::wstring msg;
        {
            std::lock_guard<std::mutex> lk(g_stockMx);
            r = std::move(g_stockPending);
            nw = std::move(g_stockWatchPending);
            msg = g_stockMsgPending;
        }
        bool watchChanged = (nw != stockWatch_);
        if (watchChanged) {
            stockWatch_ = nw;
            stockSaveWatch();
        }
        stockQuotes_.clear();
        for (const auto& x : r) {
            StockQuote q;
            q.code = x.code; q.name = x.name; q.sym = x.sym;
            q.price = x.price; q.prev = x.prev; q.chg = x.chg; q.pct = x.pct;
            q.open = x.open; q.high = x.high; q.low = x.low; q.ok = x.ok;
            stockQuotes_.push_back(q);
        }
        stockCheckAlerts();
        if (!msg.empty()) {
            stockStatus_ = msg;
            stockStatusAt_ = GetTickCount64();
        }
        if (expanded_ && page_ == PAGE_STOCK) {
            if (watchChanged) relayout();
            paint();
        }
    }
    if (g_stockSearchHas.exchange(false)) {
        std::vector<std::pair<std::wstring, std::wstring>> rr;
        std::wstring rq;
        {
            std::lock_guard<std::mutex> lk(g_stockSearchMx);
            rr = std::move(g_stockSearchPending);
            rq = g_stockSearchPendingQ;
        }
        if (stockAddMode_ && trimW(stockAddText_) == rq) {
            stockSearchRes_ = std::move(rr);
            stockSearching_ = false;
            if (expanded_ && page_ == PAGE_STOCK) paint();
        }
    }
    if (expanded_ && page_ == PAGE_STOCK && stockAddMode_) {
        std::wstring q = trimW(stockAddText_);
        if (!q.empty() && stockSearchTypedAt_ && GetTickCount64() - stockSearchTypedAt_ >= 350) {
            stockSearchTypedAt_ = 0;
            stockDoSearch();
        }
    }
    // AI 用量页：逐个字段回收后台结果（对应 Python _done(key,value)）
    {
        std::vector<UsageResult> rr;
        {
            std::lock_guard<std::mutex> lk(g_usageMx);
            if (!g_usageResults.empty()) rr.swap(g_usageResults);
        }
        bool changed = false;
        for (auto& r : rr) {
            for (auto& c : usageCards_) {
                for (auto& f : c.fields) {
                    if (f.key == r.key) {
                        f.text = r.text;
                        changed = true;
                    }
                }
            }
            if (usagePending_ > 0) --usagePending_;
            if (usagePending_ == 0) {
                usageUpdatedAt_ = (ULONGLONG)time(nullptr);
                g_usageBusy = false;
            }
        }
        if (changed && expanded_ && page_ == PAGE_USAGE) paint();
    }
    if (expanded_ && page_ == PAGE_STOCK && !stockAddMode_ && stockLoaded_) stockRefresh(false);

    // 调试：WISLAND_FAKE_IDLE 含 B=电脑电量(含 C 为充电中) P=番茄钟 W=天气
    if (const char* tm = getenv("WISLAND_TRANSMODE")) {
        int m = atoi(tm);
        if (m >= 0 && m <= 2) transMode_ = m;
        if (transMode_ == 2) wbReload();
    }
    if (const wchar_t* fe = _wgetenv(L"WISLAND_FAKE_IDLE")) {
        if (wcschr(fe, L'B')) {
            capPcPresent_ = true;
            capPcPct_ = 37;
            capPcCharging_ = wcschr(fe, L'C') != nullptr;
        }
        fakeIdlePomo_ = wcschr(fe, L'P') != nullptr;
        if (wcschr(fe, L'D')) {
            static const WDev kFake[3] = {{L"WH-1000XM5", 82, false, "headset"},
                                          {L"MX Master 3S", 45, true, "mouse"},
                                          {L"Keychron K3", 60, false, "keyboard"}};
            capDevs_.assign(kFake, kFake + 3);
            geomDirty_ = true;
        }
        if (wcschr(fe, L'W')) {
            capWOk_ = true;
            capWTemp_ = 23;
            capWCode_ = 1;
            capWIsDay_ = true;
        }
    }

    if (expanded_ || clickThrough_) {
        cycleLast_ = now;
    } else if (cfgB("island.always_show_pet", false) || cfgB("island.always_show_info", false)) {
        cycleLast_ = now;
        int want = cfgB("island.always_show_pet", false) ? 1 : 0;
        if (capView_ != want) {
            capView_ = want;
            mediaPrevCap_ = -1;
            mediaBackAt_ = 0;
            geomDirty_ = true;
        }
    } else if (act_.active) {
        // 活动提示显示期间不轮换视图（原版 mode() 中 activity 优先）
        cycleLast_ = now;
    } else {
        // 对齐原版 compact.auto_cycle_enabled / next_cycle_view：
        // 受 island.compact_auto_cycle 开关控制，只在 compact_cycle_items 勾选的视图间轮播（默认 clock/pet/music）
        const bool autoOn = !cfg_ || cfg_->root.boolOr("island.compact_auto_cycle", true);
        int cyc = cfgI("island.auto_cycle_s", 30);
        if (!autoOn || cyc <= 0) {
            cycleLast_ = now;
        } else if (now - cycleLast_ >= (double)cyc) {
            cycleLast_ = now;
            std::vector<int> items;
            if (cfg_) {
                const js::Value* arr = cfg_->root.path("island.compact_cycle_items");
                if (arr && arr->type == js::Value::Type::Arr && !arr->arr.empty()) {
                    for (const auto& v : arr->arr) {
                        if (v.type != js::Value::Type::Str) continue;
                        int id = v.str == "pet" ? 1 : (v.str == "music" ? 2 : (v.str == "clock" ? 0 : -1));
                        if (id >= 0 && std::find(items.begin(), items.end(), id) == items.end()) items.push_back(id);
                    }
                }
            }
            if (items.empty()) items = {0, 1, 2};
            int next = -1;
            auto it = std::find(items.begin(), items.end(), capView_);
            if (it == items.end()) next = items[0];
            else next = items[(int)(it - items.begin() + 1) % (int)items.size()];
            if (next != capView_) {
                capView_ = next;
                geomDirty_ = true;
            }
        }
    }
    // 待办 / 日程到期提醒（原版各 30s 定时器；这里约每秒轻量检查一次，已提醒集合去重）
    todoReminderTick();
    schedReminderTick();
}

void Island::applyDisplayAffinity() {
    if (!hwnd_) return;
    bool skip = GetEnvironmentVariableW(L"WISLAND_CAPTURABLE", nullptr, 0) != 0;
    bool wantEx = !skip && cfgB("island.exclude_from_capture", false);
    if (wantEx) excludeSet_ = SetWindowDisplayAffinity(hwnd_, 0x00000011 /* WDA_EXCLUDEFROMCAPTURE */) != 0;
    else {
        SetWindowDisplayAffinity(hwnd_, 0 /* WDA_NONE */);
        excludeSet_ = false;
    }
    // 对齐 apply_capture_mode：不参与截图时安装键盘钩子，微信/QQ 截屏快捷键前先藏窗口
    if (!skip && cfgB("island.exclude_from_capture", false)) installCaptureGuard();
    else removeCaptureGuard();
}

// 解析 "Ctrl+Alt+I" 形式的热键（1:1 对照原版 ui/island.py parse_hotkey）
static bool parseHotkey(const std::wstring& s, UINT& mods, UINT& vk) {
    mods = 0;
    vk = 0;
    bool haveVk = false;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(L'+', i);
        if (j == std::wstring::npos) j = s.size();
        std::wstring x = s.substr(i, j - i);
        size_t a = x.find_first_not_of(L" \t\r\n");
        size_t b = x.find_last_not_of(L" \t\r\n");
        x = (a == std::wstring::npos) ? L"" : x.substr(a, b - a + 1);
        for (wchar_t& c : x) c = (wchar_t)towlower(c);
        if (!x.empty()) {
            if (x == L"alt") mods |= MOD_ALT;
            else if (x == L"ctrl" || x == L"control") mods |= MOD_CONTROL;
            else if (x == L"shift") mods |= MOD_SHIFT;
            else if (x == L"win") mods |= MOD_WIN;
            else if (x == L"space") {
                if (haveVk) return false;
                vk = VK_SPACE;
                haveVk = true;
            } else if (x.size() == 1 && iswalnum(x[0])) {
                if (haveVk) return false;
                vk = (UINT)towupper(x[0]);
                haveVk = true;
            } else if (x.size() >= 2 && x[0] == L'f' &&
                       x.find_first_not_of(L"0123456789", 1) == std::wstring::npos) {
                int n = _wtoi(x.substr(1).c_str());
                if (haveVk || n < 1 || n > 24) return false;
                vk = VK_F1 + (UINT)(n - 1);
                haveVk = true;
            } else {
                return false;
            }
        }
        if (j == s.size()) break;
        i = j + 1;
    }
    return haveVk;
}

void Island::registerHotkeys() {
    if (!hwnd_ || !cfg_) return;
    unregisterHotkeys();
    static const char* kKeys[3] = {"toggle", "translate", "clipboard"};
    struct Failure { std::wstring name, spec, reason; };
    std::vector<Failure> failures;
    std::vector<std::pair<UINT, std::wstring>> seen;
    for (int i = 0; i < 3; ++i) {
        const js::Value* hv = cfg_->root.path(std::string("hotkeys.") + kKeys[i]);
        if (!hv || hv->type != js::Value::Type::Str) continue;
        std::wstring ws = utf8toW(hv->str);
        std::wstring name = utf8toW(kKeys[i]);
        UINT mods = 0, vk = 0;
        if (!parseHotkey(ws, mods, vk)) {
            failures.push_back({name, ws, L"快捷键格式无效"});
            continue;
        }
        UINT combo = mods | ((UINT)vk << 8);
        bool dup = false;
        std::wstring prevName;
        for (auto& kv : seen) {
            if (kv.first == combo) {
                dup = true;
                prevName = kv.second;
                break;
            }
        }
        if (dup) {
            failures.push_back({name, ws, L"与 " + prevName + L" 重复，仅注册前一个"});
            continue;
        }
        int id = i + 1;
        SetLastError(0);
        if (RegisterHotKey(hwnd_, id, MOD_NOREPEAT | mods, vk)) {
            hkId_[i] = id;
            seen.push_back({combo, name});
        } else {
            DWORD err = GetLastError();
            std::wstring reason;
            if (err == 1409) reason = L"已被其他程序占用";
            else if (err == 5) reason = L"权限不足或被系统保留";
            else reason = L"系统拒绝注册（错误码 " + std::to_wstring(err) + L"）";
            failures.push_back({name, ws, reason});
        }
    }
    if (!failures.empty()) {
        const Failure& f = failures[0];
        std::wstring title = L"热键 " + f.spec + L" " + f.reason;
        if (failures.size() > 1) title += L" 等 " + std::to_wstring(failures.size()) + L" 个";
        showActivity(0, title, L"请在 设置 → 通用 → 全局快捷键 中更换组合键", 5.5, 0.0f, false, nullptr, L"\uE713");
    }
}

void Island::unregisterHotkeys() {
    if (!hwnd_) return;
    for (int i = 0; i < 3; ++i) {
        if (hkId_[i]) {
            UnregisterHotKey(hwnd_, hkId_[i]);
            hkId_[i] = 0;
        }
    }
}

void Island::onHotkey(int id) {
    if (id == 1) {
        // 展开 / 收起（对齐原版 app.py on_hotkey / island.toggle()：展开时加 pin 锁，常驻时先解钉）
        togglePage(-1);
    } else if (id == 2) {
        // 翻译剪贴板：不强制展开，结果以收起态活动提示呈现（原版 translate_clipboard）
        transTranslateClipboard();
    } else if (id == 3) {
        // 打开的剪贴板页（对齐原版 island.toggle("clip")）
        togglePage(PAGE_CLIP);
    }
}

bool Island::fullscreenForeground() const {
    // 对齐原版 0.5.2 services/system.foreground_is_fullscreen：
    // 排除外壳 / 过渡界面 / 工具窗口 / 外壳进程 / 被 DWM 隐藏的窗口，避免 Alt+Tab、任务视图、开始菜单被误判成全屏应用
    HWND fg = GetForegroundWindow();
    if (!fg || fg == hwnd_ || fg == GetShellWindow()) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    wchar_t cls[96]{};
    GetClassNameW(fg, cls, 96);
    static const wchar_t* kShell[] = {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"};
    static const wchar_t* kTransient[] = {L"XamlExplorerHostIslandWindow", L"MultitaskingViewFrame",
                                          L"ForegroundStaging", L"Windows.UI.Core.CoreWindow",
                                          L"Shell_InputSwitchTopLevelWindow", L"CEF-OSC-WIDGET"};
    for (auto* c : kShell)
        if (wcscmp(cls, c) == 0) return false;
    for (auto* c : kTransient)
        if (wcscmp(cls, c) == 0) return false;
    // Windows 用户通知状态：D3D 独占全屏游戏 / 全屏应用 / 演示模式即使窗口样式特殊（如带工具窗口扩展样式）也按全屏处理
    {
        QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)) &&
            (quns == QUNS_BUSY || quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE))
            return true;
    }
    // 工具窗口 / 无激活覆盖层（Alt+Tab 切换器、截图遮罩、游戏内覆盖…）都不是用户正在用的全屏应用
    LONG_PTR ex = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return false;
    // 外壳进程（explorer / 开始菜单 / 搜索 / 输入体验 / 锁屏）
    {
        wchar_t path[MAX_PATH]{};
        DWORD n = 0;
        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            n = MAX_PATH;
            if (!QueryFullProcessImageNameW(hp, 0, path, &n)) n = 0;
            CloseHandle(hp);
        }
        if (n > 0) {
            const wchar_t* base = wcsrchr(path, L'\\');
            base = base ? base + 1 : path;
            wchar_t low[MAX_PATH]{};
            for (int i = 0; base[i] && i < MAX_PATH - 1; ++i) low[i] = (wchar_t)towlower(base[i]);
            static const wchar_t* kShellExes[] = {L"explorer.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe",
                                                  L"textinputhost.exe", L"searchhost.exe", L"searchapp.exe", L"lockapp.exe"};
            for (auto* e : kShellExes)
                if (wcscmp(low, e) == 0) return false;
        }
    }
    // 被 DWM 隐藏（最小化 / 在别的虚拟桌面 / 挂起的 UWP）的窗口不可能真的铺在眼前
    {
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    }
    LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    // 普通的最大化窗口（带标题栏）不算全屏；任务栏自动隐藏时它也会铺满整个显示器
    if ((style & WS_MAXIMIZE) && (style & WS_CAPTION) == WS_CAPTION) return false;
    RECT r{};
    if (!GetWindowRect(fg, &r)) return false;
    HMONITOR hm = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!hm || !GetMonitorInfoW(hm, &mi)) return false;
    const RECT& m = mi.rcMonitor;
    return r.left <= m.left && r.top <= m.top && r.right >= m.right && r.bottom >= m.bottom;
}

// 对齐原版 ui/compact.py mode()：按 island.compact_priority 顺序选择收起态内容
// 返回 1=activity/notification 2=camera 3=subtitle 4=media 0=idle/pet/clock
int Island::compactPriorityKind() const {
    const bool haveAct = act_.active;
    const bool haveCam = cameraTextMode();
    const bool haveSub = liveSubActive(t_);
    const bool haveMedia = mediaSt_.has && mediaSt_.playing && !mediaSt_.title.empty();
    std::vector<std::string> prio;
    if (cfg_) {
        const js::Value* arr = cfg_->root.path("island.compact_priority");
        if (arr && arr->type == js::Value::Type::Arr) {
            for (const auto& v : arr->arr)
                if (v.type == js::Value::Type::Str) prio.push_back(v.str);
        }
    }
    if (prio.empty()) {
        prio = {"notification", "camera", "subtitle", "media", "focus", "idle"};
    } else if (std::find(prio.begin(), prio.end(), "camera") == prio.end()) {
        auto it = std::find(prio.begin(), prio.end(), "notification");
        if (it != prio.end()) prio.insert(it + 1, "camera");
        else prio.insert(prio.begin(), "camera");
    }
    for (const auto& p : prio) {
        if (p == "notification" && haveAct) return 1;
        if (p == "camera" && haveCam) return 2;
        if (p == "subtitle" && haveSub) return 3;
        if (p == "media" && (haveMedia || capView_ == 2)) return 4;
        if (p == "focus") {
            // 原版 mode() 在专注进行时选中 focus；size_hint / paint 都把 focus 映射为 idle 内容视图
            if (focusPhase_ != 0 && (focusRunning_ || focusRemaining_ > 0)) return 5;
            continue;
        }
        if (p == "idle") return 0;
        if (p == "pet" && capView_ == 1) return 0;
        if (p == "clock" && capView_ != 1) return 0;
    }
    return 0;
}

float Island::collapsedH() const {
    const int ck = compactPriorityKind();
    if (ck == 1) return 40.0f;   // H_ACT
    if (ck == 2) return isVertical() ? 44.0f : 34.0f;
    if (ck == 3) return 60.0f;   // SUB_H
    const int view = ck == 4 ? 2 : (ck == 5 ? 0 : capView_);
    const int nb = (notifyCounts_.qq > 0 ? 1 : 0) + (notifyCounts_.wechat > 0 ? 1 : 0) +
                   (notifyCounts_.mail > 0 ? 1 : 0);
    if (isVertical()) {
        // 原版 compact.size_hint 竖向分支
        if (view == 2) return ((mediaSt_.has && !mediaSt_.title.empty()) ? 96.0f : 70.0f) + nb * 14.0f;
        if (view == 1) return 78.0f + nb * 14.0f;
        IdleInfo it = idleInfo();
        float h = 16.0f;
        if (it.time) h += 36.0f;
        if (it.date) h += 14.0f;
        if (it.weather) h += 36.0f;
        h += (float)it.devs.size() * 36.0f;
        if (it.pc) h += 36.0f;
        if (it.pomo) h += 36.0f;
        if (it.perf) h += 36.0f;
        if (it.camera) h += 36.0f;
        if (nb) h += 14.0f;
        return (std::max)(56.0f, h);
    }
    return view == 2 ? 36.0f : 34.0f;
}

__declspec(noinline) void Island::initHomeAnim() {
    // 主页交互弹簧（与原版 MediaCard / Hoverable 同参数）
    mediaHovSpring_ = Spring(0.0f, 260.0f, 0.6f, 0.004f);
    mediaBtnHov_[0] = Spring(0.0f, 420.0f, 1.0f, 0.01f);
    mediaBtnHov_[1] = Spring(0.0f, 420.0f, 1.0f, 0.01f);
    mediaBtnHov_[2] = Spring(0.0f, 420.0f, 1.0f, 0.01f);
    mediaBtnPress_[0] = Spring(0.0f, 600.0f, 0.7f, 0.01f);
    mediaBtnPress_[1] = Spring(0.0f, 600.0f, 0.7f, 0.01f);
    mediaBtnPress_[2] = Spring(0.0f, 600.0f, 0.7f, 0.01f);
    for (int i = 0; i < 4; ++i) {
        homeActHov_[i] = Spring(0.0f, 420.0f, 1.0f, 0.01f);
        homeActPress_[i] = Spring(0.0f, 600.0f, 0.7f, 0.01f);
    }
}

bool Island::create(HINSTANCE inst, Config* cfg) {    inst_ = inst;
    cfg_ = cfg;
    if (!gfx_.init()) return false;
    initHomeAnim();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &Island::proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!RegisterClassExW(&wc)) return false;

    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kClass,
                            L"Wisland", WS_POPUP, 0, 0, 200, 40, nullptr, nullptr, inst, this);
    if (!hwnd_) return false;
    DragAcceptFiles(hwnd_, TRUE);
    // 以管理员身份运行或更高完整性级别时，仍允许从普通权限的资源管理器拖入文件/文件夹
    ChangeWindowMessageFilterEx(hwnd_, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd_, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd_, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);

    // 调试：WISLAND_CAP=pet/music 指定收起态视图
    if (char* cap = getenv("WISLAND_CAP")) {
        std::string v = cap;
        if (v == "pet") capView_ = 1;
        else if (v == "music") capView_ = 2;
    } else {
        // 对齐原版 app.py：启动时优先读默认展示内容 compact_default_view
        std::string cv = cfg_ ? cfg_->root.strOr("island.compact_default_view", "") : "";
        if (cv.empty() && cfg_) cv = cfg_->root.strOr("island.compact_view", "clock");
        if (cv.empty()) cv = "clock";
        if (cv == "pet") capView_ = 1;
        else if (cv == "music") capView_ = 2;
        else capView_ = 0;
    }

    if (char* th = getenv("WISLAND_THEME")) g_theme.set(th);
    else if (cfg_) applyThemeFromConfig(*cfg_);

    // 从配置恢复上次页签
    std::string last = cfg_ ? cfg_->lastTab() : "home";
    for (int i = 0; i < PAGE_COUNT; ++i) {
        if (last == kPageKeys[i]) {
            page_ = i;
            break;
        }
    }
    buildNavOrder();

    // 调试开关：WISLAND_EXPAND=1 直接展开；WISLAND_TAB=页名 指定页签
    if (GetEnvironmentVariableW(L"WISLAND_EXPAND", nullptr, 0)) {
        forceExpand_ = true;
    }
    if (GetEnvironmentVariableW(L"WISLAND_TAB", nullptr, 0)) {
        std::wstring tab(128, L'\0');
        DWORD n = GetEnvironmentVariableW(L"WISLAND_TAB", tab.data(), 128);
        tab.resize(n);
        for (int i = 0; i < PAGE_COUNT; ++i) {
            std::wstring key = utf8toW(kPageKeys[i]);
            if (tab == key) page_ = i;
        }
    }

    if (wchar_t lkDbg[128]{}; GetEnvironmentVariableW(L"WISLAND_LOOKUP", lkDbg, 128)) {
        // 调试：WISLAND_LOOKUP=词 直接打开查词弹窗
        std::wstring w = lkDbg;
        openLookup(w, w, L"", L"", L"", L"", 450.0f, 300.0f);
    }

    // 截图 / 录屏中是否隐藏：由 island.exclude_from_capture 决定（默认出现在截图里，取背景时临时排除自己）
    applyDisplayAffinity();
    // 可穿透模式（island.passthrough）：鼠标穿过岛体
    if (cfgB("island.passthrough", false)) {
        clickThrough_ = true;
        applyClickThrough();
        if (capView_ != 1) capView_ = 1;
    }

    SetTimer(hwnd_, 1, 8, nullptr);
    SetTimer(hwnd_, 2, 1000, nullptr);
    AddClipboardFormatListener(hwnd_);
    // ShellHook：捕获任务栏闪烁 HSHELL_FLASH，交给消息提醒按进程名映射（对齐原版 island.py nativeEvent）
    shellHookMsg_ = RegisterWindowMessageW(L"SHELLHOOK");
    RegisterShellHookWindow(hwnd_);

    icon_ = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                              GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!icon_) icon_ = LoadIconW(nullptr, IDI_APPLICATION);
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = trayId_;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP + 1;
    nid.hIcon = icon_;
    wcscpy_s(nid.szTip, L"灵动moss 灵动岛");
    Shell_NotifyIconW(NIM_ADD, &nid);

    audio_.init();
    radio_.start();
    clash_.start(cfg_);
    camera_.start();
    notify_.setFocusChecker([this]() { return focusingForNotify_.load(); });
    notify_.start(cfg_);
    // 调试：WISLAND_FAKE_NOTIFY=qq,wechat,mail 注入新消息（验证活动提示 / 角标 / 消息页）
    if (const char* fn = getenv("WISLAND_FAKE_NOTIFY")) {
        std::string f = fn;
        size_t p = 0;
        while (p <= f.size()) {
            size_t c = f.find(',', p);
            std::string k = f.substr(p, c == std::string::npos ? std::string::npos : c - p);
            if (k == "qq") notify_.inject(L"qq", L"QQ", L"测试群聊");
            else if (k == "wechat") notify_.inject(L"wechat", L"微信", L"文件传输助手");
            else if (k == "mail") notify_.inject(L"mail", L"邮件", L"");
            if (c == std::string::npos) break;
            p = c + 1;
        }
        notifyCounts_ = notify_.counts();
    }
    registerHotkeys();
    born_ = GetTickCount64();
    weather_.start(cfg_);
    weather_.request();
    // 调试：WISLAND_MEDIA_DEMO=1 注入一条假播放状态（配合 WISLAND_MEDIA_COVER=图片路径）
    if (getenv("WISLAND_MEDIA_DEMO")) {
        mediaDemo_ = true;
        mediaSt_.has = true;
        mediaSt_.appId = L"cloudmusic.exe";
        mediaSt_.appName = L"网易云音乐";
        mediaSt_.title = L"晴天";
        mediaSt_.artist = L"周杰伦";
        mediaSt_.album = L"叶惠美";
        mediaSt_.playing = true;
        mediaSt_.pos = 83.0;
        mediaSt_.dur = 269.0;
        if (const wchar_t* v = _wgetenv(L"WISLAND_MEDIA_DEMO_TITLE"); v && *v) mediaSt_.title = v;
        if (const wchar_t* v = _wgetenv(L"WISLAND_MEDIA_DEMO_ARTIST"); v && *v) mediaSt_.artist = v;
        if (const wchar_t* v = _wgetenv(L"WISLAND_MEDIA_DEMO_ALBUM"); v && *v) mediaSt_.album = v;
        if (const wchar_t* v = _wgetenv(L"WISLAND_MEDIA_DEMO_POS"); v && *v) mediaSt_.pos = _wtof(v);
        if (const wchar_t* v = _wgetenv(L"WISLAND_MEDIA_DEMO_DUR"); v && *v) mediaSt_.dur = _wtof(v);
        if (const wchar_t* v = _wgetenv(L"WISLAND_MEDIA_DEMO_SID"); v && *v) mediaSt_.songId = v;
        mediaSt_.canPrev = mediaSt_.canNext = true;
        mediaSt_.stampMs = GetTickCount64();
        if (const wchar_t* cp = _wgetenv(L"WISLAND_MEDIA_COVER"); cp && *cp) {
            mediaDemoCover_ = cp;
        }
    } else {
        media_.attachConfig(cfg_);
        // 对齐原版 life.start("media")：媒体服务随应用常驻启动。
        // 收起态 auto_show 依赖它监听播放事件切到音乐胶囊，不能等主页或音乐视图打开后才启动。
        media_.start();
    }
    live_.attachConfig(cfg_);
    learn_.attachConfig(cfg_);
    // 悬浮字幕默认未启用时不创建窗口与渲染上下文（启用后 reload 会按需创建）
    if ((cfg_ && cfg_->root.boolOr("live.overlay.enabled", true)) || getenv("WISLAND_OVERLAY_PREVIEW"))
        overlay_.create(cfg_);
    // 调试：WISLAND_OVERLAY_PREVIEW=1 直接预览悬浮字幕样例
    if (getenv("WISLAND_OVERLAY_PREVIEW")) overlay_.preview();
    if (getenv("WISLAND_LIVE_AUTO")) liveToggle();
    loadTodo();
    loadSchedule();
    schedSetToday();
    schedBuildWeeks();
    focusInit();
    loadClips();
    trans_ = std::make_shared<TransCtx>();

    // 毛玻璃采样后台线程：自拍排除等待/截屏/模糊全部离开 UI 线程
    bgRun_ = true;
    bgThread_ = std::thread([this]() { backdropLoop(); });
    // 垂直同步帧节拍线程（音乐胶囊滚动/动画时启用）
    paceRun_ = true;
    paceOn_ = false;
    paceReset_ = true;
    if (!paceWake_) paceWake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!paceTimer_) {
        paceTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!paceTimer_) paceTimer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    paceThread_ = std::thread([this]() { paceLoop(); });

    initGeometry();
    // 调试：WISLAND_FAKE_ACT=vol|trans|msg 直接弹出活动提示
    if (const char* fa = getenv("WISLAND_FAKE_ACT")) {
        std::string f = fa;
        if (f == "vol") showActivity(1, L"", L"", 30.0, 0.62f, false);
        else if (f == "mute") showActivity(1, L"", L"", 30.0, 0.0f, true);
        else if (f == "trans") showActivity(2, L"这是一条用于验证排版的翻译结果示例文字，可能会比较长。", L"", 30.0, 0.0f, false, nullptr, L"\uF2B7");
        else if (f == "mail") {
            Color c = rgba(0x3B82F6, 1.0f);
            showActivity(0, L"邮件", L"新邮件", 30.0, 0.0f, false, &c, L"\uE715");
        } else showActivity(4, L"剪贴板里没有文字", L"", 30.0, 0.0f, false, nullptr, L"\uF2B7");
    }
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    relayout();
    // 对齐原版 init 末尾：启动 1.5 秒后依次交代三个看不见的手势
    firstTipsAtMs_ = nowSeconds() + 1.5;
    hintsOnPrev_ = cfgB("island.hints", true);
    return true;
}

static bool stockMarketMatch(const std::wstring& code, int market);
namespace {
int edgeFromName(const std::string& s);
const char* edgeName(int e);
}

void Island::reload(const std::vector<std::string>& changed) {
    if (!cfg_) return;
    cfg_->load();
    redact::clearSecrets();
    redact::registerFromConfig(*cfg_);
    applyThemeFromConfig(*cfg_);

    // 显示屏 / 贴边方向热切换：重新挑显示器并立刻把岛迁移过去
    {
        std::string newScreen = cfg_->root.strOr("island.screen_name", "");
        int newEdge = edgeFromName(cfg_->root.strOr("island.edge", edgeName(edge_)));
        bool monCh = (newScreen != screenName_);
        bool edgeCh = (newEdge != edge_);
        if (monCh || edgeCh) {
            if (monCh) {
                screenName_ = newScreen;
                pickMonitorForAnchored();
                refreshDpi();
            }
            edge_ = newEdge;
            if (mode_ == 0) neckEdge_ = shapeNotch_ ? edge_ : -1;
            mode_ = 0;
            dragging_ = pressed_ = false;
            if (hwnd_ && GetCapture() == hwnd_) ReleaseCapture();
            posX_ = -1;
            geomDirty_ = true;
            float cw = targetCompactW(), ch = targetCompactH();
            sw_.snap(expanded_ ? expandedW() : cw);
            sh_.snap(expanded_ ? expandedH() : ch);
            along_.snap(anchorAlong(expanded_ ? expandedW() : cw, expanded_ ? expandedH() : ch));
            gap_.snap(anchoredGap());
        }
    }

    // 形状（胶囊/刘海）热切换：原版 set_shape 驱动 shape_mix 弹簧，间距与凹角随形状插值
    bool notch = cfg_->shape() == "notch";
    if (notch != shapeNotch_) {
        shapeNotch_ = notch;
        shapeMix_.to(notch ? 1.0f : 0.0f, 430, 0.92f);
        if (notch) {
            // 贴边液桥强度到位（胶囊态它被 breakNeck 置 0，这里补回）
            neckS_.to(1.0f, 520, 1.0f);
            if (mode_ == 0) neckEdge_ = edge_;
        } else {
            neckEdge_ = -1;
        }
        geomDirty_ = true;
    }
    bool newStrip = cfg_->root.boolOr("island.edge_strip", false);
    if (newStrip != edgeStripCfg_) {
        edgeStripCfg_ = newStrip;
        poke_.snap(0.0f);
        poke_.to(0.0f);
        if (!expanded_) {
            sw_.to(targetCompactW(), 300, 0.55f);
            sh_.to(targetCompactH(), 300, 0.55f);
        }
        geomDirty_ = true;
    }

    // 截图 / 录屏中隐藏（island.exclude_from_capture）实时生效
    applyDisplayAffinity();

    // 可穿透模式：设置里改后立刻同步；开启时按原版直接显示小形象
    {
        bool pt = cfgB("island.passthrough", false);
        if (pt != clickThrough_) {
            clickThrough_ = pt;
            applyClickThrough();
            if (pt && !expanded_) {
                capView_ = 1;
                mediaPrevCap_ = -1;
                mediaBackAt_ = 0;
                geomDirty_ = true;
            }
        }
    }

    // 沿边位置：设置页滑杆 / 微调按钮写 island.pos_frac（或 island.pos），立即同步
    {
        double pf = cfgD("island.pos_frac", cfgD("island.pos", posFrac_));
        float pfc = clampf((float)pf, 0.0f, 1.0f);
        if (std::fabs(pfc - posFrac_) > 0.001f) {
            posFrac_ = pfc;
            if (mode_ == 0) {
                geomDirty_ = true;
                if (!expanded_) along_.to(anchorAlong(targetCompactW(), targetCompactH()), 220, 0.74f);
            }
        }
    }
    buildNavOrder();
    registerHotkeys();   // 热键设置改动后重新注册
    relayout();

    // 按变动的配置段精确刷新服务（原版 life.reload(changed)）：没变的服务保持原样，不打断正在跑的任务；
    // 传空表示未知变动，保守全部刷新。天气/无线重复请求不会重复启动线程（服务内部提前返回）。
    auto has = [&](const char* sec) {
        for (const auto& c : changed)
            if (c == sec) return true;
        return false;
    };
    if (changed.empty() || has("weather")) {
        weather_.applyConfig(cfg_);
        weather_.request();
    }
    if (changed.empty() || has("wireless")) devScanInit_ = false;   // 下一拍立即重扫无线设备
    // 原版 LyricsService 不随 media 配置段变化清空缓存：歌词开关与显示模式在绘制时实时读取，
    // 切换「仅原文 / 原文 + 翻译 / 仅翻译」不应让当前歌词消失、胶囊宽度塌缩并重新联网取词。
    if (changed.empty() || has("camera")) {
        if (!cameraSt_.state.empty()) cameraOnUpdate(camera_.snapshot());
        camera_.refreshNow();
    }
    if (changed.empty() || has("stocks")) {
        stockLoadWatch();
        stockRefresh(true);
    }
    if (changed.empty() || has("usage")) usageRebuildCards();
    if (changed.empty() || has("usage") || has("translate")) usageRefresh(true);
    if (!overlay_.created() && cfg_->root.boolOr("live.overlay.enabled", true))
        overlay_.create(cfg_);
    overlay_.applyCfg();
    if (has("live") || has("translate")) {
        overlay_.preview();
        livePreflightDone_ = false;
        if (live_.running()) {
            live_.stop();
            liveToggle();
        }
    }
}

void Island::attachSettings(Settings* s) {
    settings_ = s;
    overlay_.onOpenSettings = [this]() {
        // 对齐 app.py：悬浮字幕右键「字幕字体与颜色…」直接打开 翻译与代理 设置页
        openSettingsTab("trans_net");
    };
}

void Island::beginShutdown() {
    if (trans_) trans_->alive = false;
    g_islandBgStop.store(true);
    notify_.beginShutdown();
    lyrics_.beginShutdown();
    learn_.beginShutdown();
    transPoolBeginShutdown();
    wirelessPool().beginShutdown();
    usagePool().beginShutdown();
    stockPool().beginShutdown();
}

void Island::destroy() {
    beginShutdown();
    {
        std::lock_guard<std::mutex> lk(bgMtx_);
        bgRun_ = false;
    }
    bgCv_.notify_all();
    paceRun_ = false;
    paceOn_ = false;
    if (paceWake_) SetEvent(paceWake_);
    if (paceThread_.joinable()) paceThread_.join();
    if (paceWake_) {
        CloseHandle(paceWake_);
        paceWake_ = nullptr;
    }
    if (paceTimer_) {
        CloseHandle(paceTimer_);
        paceTimer_ = nullptr;
    }
    if (bgThread_.joinable()) bgThread_.join();
    // 后台任务池的停止信号已在 beginShutdown() 发出，这里统一 join 回收
    lyrics_.shutdown();
    transPoolShutdown();
    islandBgJoin();
    learn_.shutdown();
    overlay_.destroy();
    live_.shutdown();
    media_.stop();
    if (mediaCover_) {
        bool shared = false;
        for (auto& kv : clipThumbs_)
            if (kv.second == mediaCover_) shared = true;
        if (!shared) mediaCover_->Release();
        mediaCover_ = nullptr;
    }
    weather_.stop();
    if (cfg_) weather_.flushConfig(cfg_);
    radio_.shutdown();
    clash_.shutdown();
    audio_.shutdown();
    camera_.stop();
    notify_.stop();
    if (hwnd_) DeregisterShellHookWindow(hwnd_);
    metrics_.stop();
    for (auto& kv : clipThumbs_) if (kv.second) kv.second->Release();
    clipThumbs_.clear();
    RemoveClipboardFormatListener(hwnd_);
    unregisterHotkeys();
    removeMouseHook();
    removeCaptureGuard();
    hint_.destroy();
    KillTimer(hwnd_, 1);
    KillTimer(hwnd_, 2);
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = trayId_;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    if (chromeBmp_) { chromeBmp_->Release(); chromeBmp_ = nullptr; }
    if (bgBmp_) { bgBmp_->Release(); bgBmp_ = nullptr; }
    if (memDC_) DeleteDC(memDC_);
    gfx_.shutdown();
    if (hwnd_) {
        // 生产者线程均已 join：回收尚未处理的自定义堆消息，避免销毁窗口时载荷泄漏或交给销毁后的窗口
        drainOwnedMessages<std::wstring>(hwnd_, WM_APP + 77);
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
}

// ============================================================================
// 液态形变 / 弹簧几何（对齐原版 ui/island.py + ui/shape.py + ui/anim.py）
// ============================================================================
namespace {
constexpr float WIN_W_DIP = 900.0f;
constexpr float WIN_H_DIP = 680.0f;
constexpr float FILLET_D = 13.0f;      // 贴边内凹圆角
constexpr float BREAK_D = 64.0f;       // 液桥拉断距离
constexpr float JOIN_D = 30.0f;        // 靠近到这个距离液桥伸出
constexpr float EDGE_MARGIN_D = 6.0f;  // 沿边活动留边
constexpr float STRIP_DEPTH_D = 4.0f;

int edgeFromName(const std::string& s) {
    if (s == "bottom") return EDGE_BOTTOM;
    if (s == "left") return EDGE_LEFT;
    if (s == "right") return EDGE_RIGHT;
    return EDGE_TOP;
}
const char* edgeName(int e) {
    static const char* n[4] = {"top", "bottom", "left", "right"};
    return n[e & 3];
}
struct MonoCtx {
    const std::string* name;
    HMONITOR found;
};
BOOL CALLBACK monEnumProc(HMONITOR mon, HDC, LPRECT, LPARAM lp) {
    MonoCtx* c = (MonoCtx*)lp;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        char dev[64]{};
        WideCharToMultiByte(CP_UTF8, 0, mi.szDevice, -1, dev, 64, nullptr, nullptr);
        if (*c->name == dev) {
            c->found = mon;
            return FALSE;
        }
    }
    return TRUE;
}
}  // namespace

double Island::nowSeconds() const {
    static LARGE_INTEGER freq{};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
}

void Island::refreshDpi() {
    if (dpiApi().getForWindow && hwnd_) {
        UINT d = dpiApi().getForWindow(hwnd_);
        if (d > 0) dpi_ = (float)d / 96.0f;
    }
}

void Island::pickMonitorForAnchored() {
    HMONITOR mon = nullptr;
    if (cfg_) {
        std::string nm = cfg_->root.strOr("island.screen_name", "");
        screenName_ = nm;
        if (!nm.empty()) {
            MonoCtx ctx{&nm, nullptr};
            EnumDisplayMonitors(nullptr, nullptr, monEnumProc, (LPARAM)&ctx);
            mon = ctx.found;
        }
    }
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        monWork_ = mi.rcWork;
        monRect_ = mi.rcMonitor;
    } else {
        monWork_ = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        monRect_ = monWork_;
    }
    monInit_ = true;
}

bool Island::ensureMonitorForPoint(float gxDIP, float gyDIP) {
    (void)gxDIP;
    (void)gyDIP;
    POINT cur;
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
    if (monInit_ && mi.rcWork.left == monWork_.left && mi.rcWork.top == monWork_.top &&
        mi.rcWork.right == monWork_.right && mi.rcWork.bottom == monWork_.bottom)
        return false;
    monWork_ = mi.rcWork;
    monRect_ = mi.rcMonitor;
    monInit_ = true;
    return true;
}

void Island::availDip(float& l, float& t, float& r, float& b) const {
    l = (float)monWork_.left / dpi_;
    t = (float)monWork_.top / dpi_;
    r = (float)monWork_.right / dpi_;
    b = (float)monWork_.bottom / dpi_;
}

float Island::lineFor(int edge) const {
    float l, t, r, b;
    availDip(l, t, r, b);
    switch (edge) {
        case EDGE_TOP: return t;
        case EDGE_BOTTOM: return b + 1.0f;
        case EDGE_LEFT: return l;
        default: return r + 1.0f;
    }
}

void Island::alongRange(int edge, float w, float h, float& lo, float& hi) const {
    float l, t, r, b;
    availDip(l, t, r, b);
    if (edge == EDGE_TOP || edge == EDGE_BOTTOM) {
        float half = w / 2.0f + FILLET_D + EDGE_MARGIN_D;
        lo = l + half;
        hi = r + 1.0f - half;
    } else {
        float half = h / 2.0f + FILLET_D + EDGE_MARGIN_D;
        lo = t + half;
        hi = b + 1.0f - half;
    }
}

float Island::anchorAlong(float w, float h) const {
    float l, t, r, b;
    availDip(l, t, r, b);
    float a = (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) ? l + posFrac_ * (r - l) : t + posFrac_ * (b - t);
    float lo, hi;
    alongRange(edge_, w, h, lo, hi);
    return lo <= hi ? clampf(a, lo, hi) : (lo + hi) * 0.5f;
}

void Island::centerOnEdge(int edge, float along, float gap, float w, float h, float& cx, float& cy) const {
    float line = lineFor(edge);
    switch (edge) {
        case EDGE_TOP: cx = along; cy = line + gap + h / 2.0f; break;
        case EDGE_BOTTOM: cx = along; cy = line - gap - h / 2.0f; break;
        case EDGE_LEFT: cx = line + gap + w / 2.0f; cy = along; break;
        default: cx = line - gap - w / 2.0f; cy = along; break;
    }
}

float Island::gapToEdge(int edge, float cx, float cy, float w, float h) const {
    float line = lineFor(edge);
    switch (edge) {
        case EDGE_TOP: return (cy - h / 2.0f) - line;
        case EDGE_BOTTOM: return line - (cy + h / 2.0f);
        case EDGE_LEFT: return (cx - w / 2.0f) - line;
        default: return line - (cx + w / 2.0f);
    }
}

float Island::scaleClamp() const {
    float s = cfg_ ? (float)cfg_->scale() : 1.0f;
    return clampf(s, 0.7f, 1.5f);
}
float Island::targetCompactW() const {
    // 极简细边：收起态固定 96×4 贴边细条（竖向 4×96），拖动中恢复普通胶囊（对齐原版 target_size）
    if (edgeStripCfg_ && mode_ != 1)
        return (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) ? 96.0f : 4.0f;
    return collapsedW() * scaleClamp();
}
float Island::targetCompactH() const {
    if (edgeStripCfg_ && mode_ != 1)
        return (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) ? 4.0f : 96.0f;
    return collapsedH() * scaleClamp();
}
float Island::shapeT() const { return clampf(shapeMix_.x, 0.0f, 1.0f); }
float Island::anchoredGap() const { return 8.0f * (1.0f - shapeT()); }

bool Island::insideShape(float gx, float gy) const {
    float lx = gx - (bodyCx_ - bodyW_ / 2.0f), ly = gy - (bodyCy_ - bodyH_ / 2.0f);
    if (edgeStripCfg_ && !expanded_ && mode_ == 0) {
        // 极简细边：只认细条本体，避免 4px 细条被 ±4 容差放大成很宽的触发区
        return lx >= -0.5f && ly >= -0.5f && lx <= bodyW_ + 0.5f && ly <= bodyH_ + 0.5f;
    }
    if (lx >= -4.0f && ly >= -4.0f && lx <= bodyW_ + 4.0f && ly <= bodyH_ + 4.0f) return true;
    return false;
}

void Island::initGeometry() {
    t0_ = nowSeconds();
    lastTick_ = t0_;
    shapeNotch_ = cfg_ && cfg_->shape() == "notch";
    edgeStripCfg_ = cfg_ && cfg_->root.boolOr("island.edge_strip", false);
    edge_ = edgeFromName(cfg_ ? cfg_->root.strOr("island.edge", "top") : "top");
    posFrac_ = clampf((float)(cfg_ ? cfg_->root.numOr("island.pos_frac", cfg_->root.numOr("island.pos", 0.5)) : 0.5), 0.0f, 1.0f);
    refreshDpi();
    pickMonitorForAnchored();
    float cw = targetCompactW(), ch = targetCompactH();
    sw_.init(cw, 300, 0.62f, 0.2f);
    sh_.init(ch, 300, 0.62f, 0.2f);
    fx_.init(0, 900, 0.78f, 0.2f);
    fy_.init(0, 900, 0.78f, 0.2f);
    along_.init(0, 260, 0.72f, 0.2f);
    gap_.init(shapeNotch_ ? 0.0f : 8.0f, 320, 0.40f, 0.2f);
    // 原版 neck_s 初值恒为 1：胶囊态 neck_edge=-1 不绘制，切刘海时液桥/凹角才能平滑过渡
    neckS_.init(1.0f, 520, 1.0f, 0.01f);
    contentA_.init(0, 700, 1.0f, 0.01f);
    compactA_.init(1, 700, 1.0f, 0.01f);
    poke_.init(0, 380, 0.55f, 0.004f);
    hoverAnim_.init(0, 150, 0.82f, 0.001f);
    shapeMix_.init(shapeNotch_ ? 1.0f : 0.0f, 430, 0.92f, 0.004f);
    mode_ = 0;
    pinned_ = (expandModeStr() == "always");
    expanded_ = forceExpand_ || pinned_;
    if (expanded_) {
        contentA_.snap(1.0f);
        compactA_.snap(0.0f);
        sw_.snap(expandedW());
        sh_.snap(expandedH());
        neckEdge_ = edge_;
        t_ = 1.0;
    } else {
        neckEdge_ = shapeNotch_ ? edge_ : -1;
        t_ = 0.0;
    }
    computeGeometry();
    if (expanded_) pageOnShow(page_);  // 初始即展开（always / 调试 WISLAND_EXPAND）时也要触达当前页 on_show
    if (onExpandedChanged_) onExpandedChanged_(expanded_);
}

std::string Island::expandModeStr() const {
    std::string m = cfg_ ? cfg_->root.strOr("island.expand_mode", "") : "";
    if (m != "hover" && m != "always" && m != "never")
        m = (cfg_ && cfg_->root.boolOr("island.pinned", false)) ? "always" : "hover";
    return m;
}

void Island::setExpandMode(const std::string& mode) {
    if (mode != "hover" && mode != "always" && mode != "never") return;
    if (cfg_) {
        cfg_->root.set("island.expand_mode", js::Value::string(mode));
        cfg_->root.set("island.pinned", js::Value::boolean(mode == "always"));
        cfg_->save();
    }
    pinned_ = (mode == "always");
    if (mode == "always") {
        expandIsland();
    } else if (expanded_) {
        // 对齐原版 set_expand_mode：光标在岛内时保留到移出后由 poll_hover 收起
        POINT cur{};
        if (GetCursorPos(&cur)) {
            float gx = (float)cur.x / dpi_, gy = (float)cur.y / dpi_;
            if (!insideShape(gx, gy)) collapseIsland();
        }
    }
    geomDirty_ = true;
}

void Island::toggleLongOff() {
    std::string nw = (expandModeStr() == "never") ? "hover" : "never";
    setExpandMode(nw);
    if (nw == "never" && expanded_) {
        // 对齐原版 toggle_long_off：清 pin 锁后立即收起
        hotkeyPin_ = false;
        forceExpand_ = false;
        pinUntil_ = 0.0;
        collapseIsland();
    }
    geomDirty_ = true;
}

bool Island::onPlayButton(float lx, float ly) const {
    if (expanded_ || mode_ != 0 || edgeStripCfg_ || capView_ != 2) return false;
    if (!(mediaSt_.has && !mediaSt_.title.empty())) return false;
    float left = bodyCx_ - ox_ - bodyW_ / 2.0f;
    float top = bodyCy_ - oy_ - bodyH_ / 2.0f;
    if (isVertical()) {
        // 竖向：封面 26 + 32、律动条 + 18，播放键 26×26 居中
        float pCx = left + bodyW_ / 2.0f, pCy = top + 8.0f + 32.0f + 18.0f + 13.0f;
        return std::fabs(lx - pCx) <= 19.0f && std::fabs(ly - pCy) <= 19.0f;
    }
    float pCx = left + bodyW_ - 22.0f, pCy = top + bodyH_ / 2.0f;
    // 原版 play_rect ±13，adjusted(-6,-8,6,8)
    return std::fabs(lx - pCx) <= 19.0f && std::fabs(ly - pCy) <= 21.0f;
}

void Island::releaseClipThumbs() {
    // 对齐 services/clipboard.py release_thumbs：离开剪贴板页释放缩略图缓存，原图仍在磁盘，下次进入再加载
    for (auto& kv : clipThumbs_)
        if (kv.second) kv.second->Release();
    clipThumbs_.clear();
}

void Island::pageOnHide(int idx) {
    // 对齐原版各页面 on_hide（switch_page / collapse / begin_drag / fullscreen_hidden 统一由 cancelPageInteractions 触发）
    switch (idx) {
        case PAGE_HOME:
            mediaHoverHome_ = false;
            mediaHoverBtn_ = -1;
            hoverCell_ = -1;
            mediaPressBtn_ = -1;
            homeActPressIdx_ = -1;
            break;
        case PAGE_CTL:
            ctlSub_ = 0;
            ctlSubScroll_ = 0;
            ctlRowHover_ = -1;
            ctlHintOverride_.clear();
            ctlHintUntil_ = 0;
            break;
        case PAGE_WEATHER:
            addCityMode_ = false;
            addCityText_.clear();
            break;
        case PAGE_STOCK:
            stockAddMode_ = false;
            stockAddText_.clear();
            stockSearchRes_.clear();
            stockSearching_ = false;
            stockSearchTypedAt_ = 0;
            break;
        case PAGE_CLIP:
            releaseClipThumbs();
            break;
        case PAGE_FOCUS:
            focusPresetEndNameFocus();
            focusPresetOpen_ = false;
            focusPresetEdit_ = -1;
            focusPresetEditRow_ = -1;
            focusPresetHoverRow_ = -1;
            focusPresetHoverBtn_ = 0;
            focusPresetBackHot_ = false;
            focusPresetAddHot_ = false;
            focusPresetBarHot_ = false;
            focusHover_ = -1;
            break;
        case PAGE_PERF:
            metrics_.removeWatcher();
            break;
        default:
            break;
    }
}

void Island::pageOnShow(int idx) {
    // 对齐原版 pages/*.py 的 on_show（Island._defer_show 在当前页面切换/展开后调用）
    switch (idx) {
        case PAGE_CTL:
            ctlRefreshDisplay(true);
            ctlRefreshBright();
            radio_.refresh();
            ctlBtGen_ = radio_.btGen();
            ctlWifiGen_ = radio_.wifiGen();
            break;
        case PAGE_WEATHER: {
            std::vector<WeatherData> l = weatherList();
            if (citySel_ >= (int)l.size()) citySel_ = (int)l.size() - 1;
            if (citySel_ < 0) citySel_ = 0;
            break;
        }
        case PAGE_PERF:
            metrics_.addWatcher();
            metrics_.start();
            {
                Sample s = metrics_.sample();
                capCpu_ = s.cpu;
                capMem_ = s.memPct;
            }
            break;
        case PAGE_TODO:
            todoClampScroll();
            break;
        case PAGE_SCHEDULE:
            if (!schedInit_) {
                schedSetToday();
                schedInit_ = true;
            }
            schedBuildWeeks();
            break;
        case PAGE_FOCUS:
            // 对齐原版 FocusService 单例：首次显示才初始化，切页回来不能重置进行中的专注
            if (!focusInit_) focusInit();
            focusTick();
            break;
        case PAGE_STOCK:
            stockRefresh(false);
            break;
        case PAGE_USAGE: {
            // 对齐 UsagePage.on_show：未刷新过或距上次完成超过 60 秒才调用 refresh()
            time_t nowS = time(nullptr);
            if (!usageUpdatedAt_ || (ULONGLONG)nowS - usageUpdatedAt_ > 60) usageRefresh(false);
            break;
        }
        default:
            break;
    }
}

void Island::cancelPageInteractions() {
    // 对齐原版 release_focus / clear_hint / 各页 on_hide：集中结束所有页内编辑与弹出层
    pageOnHide(page_);
    styledMenu().close();
    clearHint();
    petPressing_ = false;
    petHome_.setPressed(false);
    if (todoEdit_ >= 0) todoEndEdit();
    if (schedEdit_ >= 0) schedEndEdit();
    if (transEditing_) transEndEdit();
    bool restoreNoAct = false;
    if (addCityMode_) {
        addCityMode_ = false;
        addCityText_.clear();
        restoreNoAct = true;
    }
    if (stockAddMode_) {
        stockAddMode_ = false;
        stockAddText_.clear();
        stockSearchRes_.clear();
        stockSearching_ = false;
        stockSearchTypedAt_ = 0;
        restoreNoAct = true;
    }
    if (launchRenaming_) {
        launchRenaming_ = false;
        launchRenameIdx_ = -1;
        launchRenameFresh_ = false;
        restoreNoAct = true;
    }
    if (restoreNoAct) releaseFocus();
    if (focusPresetEdit_ >= 0) focusPresetEndNameFocus();
    focusPresetOpen_ = false;
    focusPresetEdit_ = -1;
    focusPresetHoverRow_ = -1;
    focusPresetHoverBtn_ = 0;
    focusPresetBackHot_ = false;
    focusPresetAddHot_ = false;
    focusPresetBarHot_ = false;
    focusHover_ = -1;
    navEdit_ = false;
    navDragFrom_ = -1;
    capClickPending_ = false;
    playDown_ = false;
    pressed_ = false;
    pressHeld_ = 0.0f;
}

void Island::requestFocus() {
    if (!hwnd_) return;
    // 对齐 ui/island.py request_focus：记录此前前台窗口，临时去掉 NOACTIVATE，
    // 通过 AttachThreadInput 绕过前台锁抢到输入焦点（输入法候选词才能进入岛窗口），并加 focus 锁
    HWND fg = GetForegroundWindow();
    if (fg && fg != hwnd_) prevFg_ = fg;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex & ~WS_EX_NOACTIVATE);
    DWORD cur = GetCurrentThreadId();
    DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    if (fgTid && fgTid != cur) AttachThreadInput(cur, fgTid, TRUE);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    if (fgTid && fgTid != cur) AttachThreadInput(cur, fgTid, FALSE);
    focusLock_ = true;
    focusLostAt_ = 0;
}

void Island::releaseFocus() {
    // 对齐 ui/island.py release_focus：恢复 NOACTIVATE，结束 focus 锁并把前台归还给进入输入前的窗口
    bool had = focusLock_;
    focusLock_ = false;
    focusLostAt_ = 0;
    if (hwnd_) {
        LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
        if (!(ex & WS_EX_NOACTIVATE)) SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
    }
    HWND pf = prevFg_;
    prevFg_ = nullptr;
    if (had && pf && IsWindow(pf) && pf != hwnd_) SetForegroundWindow(pf);
}

void Island::expandIsland() {
    if (mode_ != 0 || fsHidden_) return;
    if (!expanded_) {
        if (!edgeStripCfg_ && hoverAnim_.x > 0.001f) {
            // 悬停预膨胀的量先并进尺寸，弹簧再从当前值出发（避免跳变）
            float hv = hoverAnim_.x;
            if (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) {
                sw_.x *= 1.0f + 0.075f * hv;
                sh_.x *= 1.0f + 0.11f * hv;
            } else {
                sw_.x *= 1.0f + 0.11f * hv;
                sh_.x *= 1.0f + 0.075f * hv;
            }
        }
        hoverAnim_.snap(0.0f);
        hoverOn_ = false;
        hoverSince_ = -1.0;
        outSince_ = -1.0;
        expanded_ = true;
        if (onExpandedChanged_) onExpandedChanged_(true);
        compactA_.to(0.0f, 280, 1.0f);
        poke_.snap(0.0f);
        sw_.to(expandedW(), 165, 0.80f);
        sh_.to(expandedH(), 150, 0.80f);
        contentA_.snap(0.0f);
        geomDirty_ = true;
        pageOnShow(page_);
    }
}

void Island::collapseIsland() {
    if (!expanded_) return;
    if (pinned_ || forceExpand_) return;
    styledMenu().close();
    hotkeyPin_ = false;   // 显式收起（点外部/托盘/再次热键）释放热键 pin
    hoverSince_ = -1.0;
    outSince_ = -1.0;
    cancelPageInteractions();
    expanded_ = false;
    if (onExpandedChanged_) onExpandedChanged_(false);
    contentA_.snap(0.0f);
    t_ = 0.0;
    ctlSub_ = 0;
    ctlSubScroll_ = 0;
    ctlRowHover_ = -1;
    ctlHintOverride_.clear();
    if (cfg_) cfg_->setLastTab(kPageKeys[page_]);
    sw_.to(targetCompactW(), 200, 0.86f);
    sh_.to(targetCompactH(), 200, 0.86f);
    compactA_.to(1.0f, 240, 1.0f);
    geomDirty_ = true;
}

Island::Box Island::islandBox() const {
    // 页面内容面板（窗口局部 DIP），对齐原版 _content_rect：以本体中心横向居中，贴边的一侧对齐
    float tw = expandedW(), th = expandedH();
    float lc = bodyCx_ - ox_;
    float ltop = bodyCy_ - oy_ - bodyH_ / 2.0f;
    float bx = std::round(lc - tw / 2.0f);
    float by = ltop;
    if (edge_ == EDGE_BOTTOM && mode_ == 0) {
        // 底边吸附：面板贴底，页面上移（让出底部导航行 36+间距），导航画到最下方（对齐原版 _place_nav）
        by = (bodyCy_ - oy_ + bodyH_ / 2.0f) - th - 42.0f;
    }
    return Box{bx, std::round(by), tw, th};
}

float Island::navRowY(Box b) const {
    return (edge_ == EDGE_BOTTOM && mode_ == 0) ? (b.y + b.h - 4.0f) : (b.y + 10.0f);
}

void Island::startDrag() {
    if (clickThrough_ || dragging_) return;
    POINT cur;
    GetCursorPos(&cur);
    pressScreen_ = cur;
    pressed_ = true;
    SetCapture(hwnd_);
}

void Island::dragTo(POINT screenPt) {
    if (!pressed_ || dragging_) return;
    int dx = screenPt.x - pressScreen_.x, dy = screenPt.y - pressScreen_.y;
    if (std::abs(dx) + std::abs(dy) > 4.0 * dpi_) beginDrag();
}

void Island::beginDrag() {
    if (dragging_ || clickThrough_) return;
    dragging_ = true;
    POINT cur;
    GetCursorPos(&cur);
    float gx = (float)cur.x / dpi_, gy = (float)cur.y / dpi_;
    float cx = bodyCx_, cy = bodyCy_;
    // 对齐原版 begin_drag 的状态清理：结束编辑 / 收弹层 / 清悬停计时与热键 pin 锁
    cancelPageInteractions();
    hoverAnim_.snap(0.0f);
    hoverOn_ = false;
    hoverSince_ = -1.0;
    outSince_ = -1.0;
    hotkeyPin_ = false;
    if (expanded_) {
        // 展开时按住拖动：立刻收成胶囊，中心向鼠标靠拢（对齐原版 begin_drag）
        expanded_ = false;
        if (onExpandedChanged_) onExpandedChanged_(false);
        pinUntil_ = 0.0;
        contentA_.snap(0.0f);
        t_ = 0.0;
        cx = gx;
        cy = gy;
    }
    compactA_.to(1.0f, 500, 1.0f);
    mode_ = 1;
    sw_.to(targetCompactW(), 300, 0.55f);
    sh_.to(targetCompactH(), 300, 0.55f);
    fx_.snap(cx);
    fy_.snap(cy);
    dragOffX_ = cx - gx;
    dragOffY_ = cy - gy;
    // 鼠标点不在本体内 → 本体中心直接跟手
    float lx = gx - (bodyCx_ - bodyW_ / 2.0f), ly = gy - (bodyCy_ - bodyH_ / 2.0f);
    if (!(lx >= 0 && ly >= 0 && lx <= bodyW_ && ly <= bodyH_)) {
        dragOffX_ = 0.0f;
        dragOffY_ = 0.0f;
    }
    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
    geomDirty_ = true;
}

void Island::breakNeck() {
    if (neckEdge_ < 0) return;
    int e = neckEdge_;
    bool horiz = e == EDGE_TOP || e == EDGE_BOTTOM;
    Drip d;
    d.edge = e;
    d.line = lineFor(e);
    d.c = horiz ? bodyCx_ : bodyCy_;
    d.r.init(7.5f, 160, 0.45f, 0.05f);
    d.r.to(0.0f);
    drips_.push_back(d);
    neckEdge_ = -1;
    neckS_.snap(0.0f);
}

void Island::endDragSnap() {
    capClickPending_ = false;
    playDown_ = false;
    pressHeld_ = 0.0f;
    POINT cur;
    GetCursorPos(&cur);
    float gx = (float)cur.x / dpi_, gy = (float)cur.y / dpi_;
    ensureMonitorForPoint(gx, gy);
    float cx = gx + dragOffX_, cy = gy + dragOffY_;
    float Rl, Rt, Rr, Rb;
    availDip(Rl, Rt, Rr, Rb);
    float w = sw_.target, h = sh_.target;
    float gaps[4] = {(cy - h / 2.0f) - Rt, (Rb + 1.0f) - (cy + h / 2.0f), (cx - w / 2.0f) - Rl,
                     (Rr + 1.0f) - (cx + w / 2.0f)};
    static const float weights[4] = {1.0f, 1.0f, 1.35f, 1.35f};
    int e = 0;
    for (int i = 1; i < 4; ++i)
        if (gaps[i] * weights[i] < gaps[e] * weights[e]) e = i;
    edge_ = e;
    bool horiz = e == EDGE_TOP || e == EDGE_BOTTOM;
    float along0 = horiz ? cx : cy;
    float vAlong = horiz ? fx_.v : fy_.v;
    float vToward = (e == EDGE_TOP) ? -fy_.v : (e == EDGE_BOTTOM) ? fy_.v : (e == EDGE_LEFT) ? -fx_.v : fx_.v;
    along_.snap(along0);
    along_.v = vAlong;
    float lo, hi;
    alongRange(e, w, h, lo, hi);
    if (lo <= hi) along_.to(clampf(along0, lo, hi), 240, 0.74f);
    gap_.snap((std::max)(-4.0f, gaps[e]));
    gap_.v = -vToward;
    gap_.to(edgeStripCfg_ ? 0.0f : anchoredGap(), 300, 0.38f);
    mode_ = 2;
    if (edgeStripCfg_) {
        // 启用极简细边时松手即向 96×4 细条收拢（对齐原版 target_size 在非拖动状态即细条尺寸）
        sw_.to(targetCompactW(), 300, 0.55f);
        sh_.to(targetCompactH(), 300, 0.55f);
    }
    // 换了吸附边：旧液桥断开 → 变成残留小水滴
    if (neckEdge_ >= 0 && neckEdge_ != e) breakNeck();
    geomDirty_ = true;
}

void Island::endDrag() {
    if (dragging_) {
        endDragSnap();
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
    pressed_ = false;
    dragging_ = false;
    playDown_ = false;
    pressHeld_ = 0.0f;
    capClickPending_ = false;
    if (GetCapture() == hwnd_) ReleaseCapture();
}

void Island::computeGeometry() {
    bool strip = edgeStripCfg_ && mode_ == 0 && !expanded_;
    float w = (std::max)(strip ? STRIP_DEPTH_D : 40.0f, sw_.x);
    float h = (std::max)(strip ? STRIP_DEPTH_D : 24.0f, sh_.x);
    float vx = 0, vy = 0, cx = 0, cy = 0;
    if (mode_ == 0) {
        if (!strip && !expanded_) {
            // 悬停按压：沿边方向压扁（poke）
            float pk = clampf(poke_.x, -0.5f, 1.2f);
            if (std::fabs(pk) > 0.002f) {
                if (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) {
                    h *= 1.0f - 0.16f * pk;
                    w *= 1.0f + 0.05f * pk;
                } else {
                    w *= 1.0f - 0.16f * pk;
                    h *= 1.0f + 0.05f * pk;
                }
            }
        }
        if (!expanded_ && !strip && hoverAnim_.x > 0.001f) {
            // 悬停预膨胀
            float hv = hoverAnim_.x;
            if (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) {
                w *= 1.0f + 0.075f * hv;
                h *= 1.0f + 0.11f * hv;
            } else {
                w *= 1.0f + 0.11f * hv;
                h *= 1.0f + 0.075f * hv;
            }
        }
        float a = anchorAlong(w, h);
        centerOnEdge(edge_, a, strip ? 0.0f : anchoredGap(), w, h, cx, cy);
        if (strip && edge_ == EDGE_BOTTOM) cy -= 1.0f;
        else if (strip && edge_ == EDGE_RIGHT) cx -= 1.0f;
        neckEdge_ = (shapeT() > 0.6f && !strip) ? edge_ : -1;
        if (neckEdge_ >= 0 && neckS_.target < 1.0f) neckS_.to(1.0f, 520, 1.0f);
    } else if (mode_ == 2) {
        float g = gap_.x;
        if (g < 0.0f) {
            // 吸附回弹：把压进去的那部分挤成横向/纵向铺开
            float squash = -g;
            g = 0.0f;
            if (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) {
                float h2 = (std::max)(h * 0.62f, h - squash);
                w += squash * 1.1f;
                h = h2;
            } else {
                float w2 = (std::max)(w * 0.62f, w - squash);
                h += squash * 1.1f;
                w = w2;
            }
        }
        centerOnEdge(edge_, along_.x, g, w, h, cx, cy);
        float va = along_.v, vg = gap_.v;
        if (edge_ == EDGE_TOP) { vx = va; vy = vg; }
        else if (edge_ == EDGE_BOTTOM) { vx = va; vy = -vg; }
        else if (edge_ == EDGE_LEFT) { vx = vg; vy = va; }
        else { vx = -vg; vy = va; }
        if (neckEdge_ < 0 && g < JOIN_D) {
            neckEdge_ = edge_;
            neckS_.snap(0.0f);
            neckS_.to(1.0f, 520, 1.0f);
        }
    } else {
        cx = fx_.x;
        cy = fy_.x;
        vx = fx_.v;
        vy = fy_.v;
    }
    bodyCx_ = cx;
    bodyCy_ = cy;
    bodyW_ = w;
    bodyH_ = h;
    velX_ = vx;
    velY_ = vy;
    if (mode_ == 1) {
        if (neckEdge_ >= 0) {
            if (gapToEdge(neckEdge_, cx, cy, w, h) > BREAK_D) breakNeck();
        }
        if (neckEdge_ < 0) {
            float g0 = (cy - h / 2.0f) - lineFor(EDGE_TOP);
            float g1 = lineFor(EDGE_BOTTOM) - (cy + h / 2.0f);
            float g2 = (cx - w / 2.0f) - lineFor(EDGE_LEFT);
            float g3 = lineFor(EDGE_RIGHT) - (cx + w / 2.0f);
            float best = g0;
            int be = EDGE_TOP;
            if (g1 < best) { best = g1; be = EDGE_BOTTOM; }
            if (g2 < best) { best = g2; be = EDGE_LEFT; }
            if (g3 < best) { best = g3; be = EDGE_RIGHT; }
            if (best < JOIN_D) {
                neckEdge_ = be;
                neckS_.snap(0.0f);
                neckS_.to(1.0f, 520, 1.0f);
            }
        }
    }

    // ---- 窗口尺寸与位置 ----
    bool compactSettled = (mode_ == 0 && !expanded_ && sw_.rest() && sh_.rest() && !hoverOn_ && hoverAnim_.rest() &&
                           hoverAnim_.x < 0.01f && contentA_.x < 0.01f && drips_.empty() && neckS_.rest() &&
                           shapeMix_.rest());
    float winW, winH;
    if (compactSettled) {
        winW = (std::min)(WIN_W_DIP, (std::max)((edge_ == EDGE_LEFT || edge_ == EDGE_RIGHT) ? 120.0f : 240.0f,
                                                std::ceil(w) + 84.0f));
        winH = (std::min)(WIN_H_DIP, (std::max)(88.0f, std::ceil(h) + 64.0f));
    } else {
        winW = WIN_W_DIP;
        winH = WIN_H_DIP;
    }
    float sgl = (float)monRect_.left / dpi_, sgt = (float)monRect_.top / dpi_;
    float sgr = (float)monRect_.right / dpi_, sgb = (float)monRect_.bottom / dpi_;
    float wx, wy;
    if (mode_ == 0) {
        // 吸附态：窗口钉在吸附边（展开 / 收起 / 切页都不移动窗口）
        float Rl, Rt, Rr, Rb;
        availDip(Rl, Rt, Rr, Rb);
        float line = lineFor(edge_);
        float cxw, cyw;
        if (edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM) {
            cxw = Rl + posFrac_ * (Rr - Rl);
            cyw = (edge_ == EDGE_TOP) ? (line - 4.0f + winH / 2.0f) : (line + 4.0f - winH / 2.0f);
        } else {
            cyw = Rt + posFrac_ * (Rb - Rt);
            cxw = (edge_ == EDGE_LEFT) ? (line - 4.0f + winW / 2.0f) : (line + 4.0f - winW / 2.0f);
        }
        wx = std::clamp(std::round(cxw - winW / 2.0f), sgl, (std::max)(sgl, sgr + 1.0f - winW));
        wy = std::clamp(std::round(cyw - winH / 2.0f), sgt, (std::max)(sgt, sgb + 1.0f - winH));
    } else {
        wx = std::clamp(std::round(cx - winW / 2.0f), sgl, (std::max)(sgl, sgr + 1.0f - winW));
        wy = std::clamp(std::round(cy - winH / 2.0f), sgt, (std::max)(sgt, sgb + 1.0f - winH));
    }
    winWDip_ = winW;
    winHDip_ = winH;
    ox_ = wx;
    oy_ = wy;
    winW_ = (int)std::lround(winW * dpi_);
    winH_ = (int)std::lround(winH * dpi_);
    posX_ = std::round(wx * dpi_);
    posY_ = std::round(wy * dpi_);
    geomDirty_ = false;
}

void Island::relayout() {
    refreshDpi();
    geomDirty_ = true;
    // 展开态页面切换 / 页内内容高度变化（快速启动增删项、专注预设列表开合等）时，
    // 让本体弹簧跟随目标宽高重新伸缩，避免切到较矮的页面后底部残留一大块空白玻璃
    if (expanded_ && mode_ == 0) {
        // 对齐原版 page_size_changed：展开中改目标用 520ms/1.0 平滑过渡；已完全展开则直接到位
        float th = expandedH();
        if (std::fabs(sh_.target - th) > 0.5f) {
            if (!sh_.rest()) sh_.to(th, 520, 1.0f);
            else { sh_.snap(th); geomDirty_ = true; }
        } else if (sh_.rest() && std::fabs(sh_.x - th) > 0.5f) {
            sh_.snap(th);
            geomDirty_ = true;
        }
    }
    computeGeometry();
    ULONGLONG now = GetTickCount64();
    bool settled = (mode_ == 0 && sw_.rest() && sh_.rest() && poke_.rest() && hoverAnim_.rest() && contentA_.rest() &&
                    compactA_.rest() && drips_.empty() && neckS_.rest());
    // 毛玻璃总开关（island.glass_enabled，0.5.2 新增）：关闭时不再截屏与模糊，画轻量半透明底
    // 全局玻璃透明度 skin.glass_alpha：<=0.002（0%）时与原版一致——不截屏、不模糊，只画内容
    float gAlpha = theme().glassAlpha();
    if (!cfgB("island.glass_enabled", true) || gAlpha <= 0.002f) {
        if (!blur_.empty() || bgBmp_) {
            blur_.clear();
            blurW_ = blurH_ = 0;
            bgLum_ = 0.5f;
            ++blurVer_;
            if (bgBmp_) {
                bgBmp_->Release();
                bgBmp_ = nullptr;
            }
        }
    } else {
        // 背景刷新间隔由 island.blur_fps 决定（原版默认 8fps）；几何静止（含展开态眨眼这类只重绘内容）时降为最多 1s 一次，
        // 避免每次眨眼 60fps 重绘都跟着捉一次全窗背景
        const bool glassDyn = cfgB("island.glass_dynamic", true);
        const double blurFps = (std::max)(2.0, (std::min)(30.0, cfgD("island.blur_fps", 8.0)));
        ULONGLONG capGap = (ULONGLONG)(1000.0 / blurFps);
        // 静止时对齐原版 island.py：展开态 idle_expanded=clamp(blur_fps,4..10)（默认 8fps，最高 10fps），
        // 收起态 idle_compact=clamp(round(blur_fps*0.6),3..6)（默认 5fps）；区域已缩小到岛体，开销可控。
        if (settled) {
            if (expanded_) {
                double ip = (std::min)(10.0, (std::max)(4.0, blurFps));
                capGap = (std::max)(capGap, (ULONGLONG)(1000.0 / ip));
            } else {
                double ic = (std::min)(6.0, (std::max)(3.0, std::round(blurFps * 0.6)));
                capGap = (std::max)(capGap, (ULONGLONG)(1000.0 / ic));
            }
        }
        int cx = (int)std::lround(posX_), cy = (int)std::lround(posY_);
        // 对齐原版 island.py _request_backdrop：只截取岛体包围盒 + 90px 内边距（收起静止仅 28px），
        // 按 16px 网格对齐，不再每次采样整个 900x680 窗口，显著降低截屏/模糊/纹理上传开销。
        float bcx = bodyCx_ - ox_, bcy = bodyCy_ - oy_;
        float bx0 = bcx - bodyW_ * 0.5f, bx1 = bcx + bodyW_ * 0.5f;
        float by0 = bcy - bodyH_ * 0.5f, by1 = bcy + bodyH_ * 0.5f;
        float pad = 90.0f;
        if (!expanded_ && mode_ == 0) {
            bool prewarm = (hoverOn_ || hoverSince_ >= 0.0 || !sw_.rest() || !sh_.rest());
            if (!prewarm) {
                pad = 28.0f;
            } else {
                // 悬停预展开：顺带把展开面板区域并进采样，打开第一帧不缺背景
                float ew = expandedW(), eh = expandedH();
                float a = anchorAlong(ew, eh), ex = 0, ey = 0;
                centerOnEdge(edge_, a, anchoredGap(), ew, eh, ex, ey);
                bx0 = (std::min)(bx0, ex - ox_ - ew * 0.5f);
                bx1 = (std::max)(bx1, ex - ox_ + ew * 0.5f);
                by0 = (std::min)(by0, ey - oy_ - eh * 0.5f);
                by1 = (std::max)(by1, ey - oy_ + eh * 0.5f);
            }
        }
        const float q = 16.0f;
        float dx0 = (std::max)(0.0f, std::floor((bx0 - pad) / q) * q);
        float dy0 = (std::max)(0.0f, std::floor((by0 - pad) / q) * q);
        float dx1 = (std::min)(winWDip_, std::ceil((bx1 + pad) / q) * q);
        float dy1 = (std::min)(winHDip_, std::ceil((by1 + pad) / q) * q);
        if (dx1 - dx0 < 8.0f || dy1 - dy0 < 8.0f) { dx0 = 0; dy0 = 0; dx1 = winWDip_; dy1 = winHDip_; }
        float dxw = dx1 - dx0, dyh = dy1 - dy0;
        int bpx = posX_ + (int)std::lround(dx0 * dpi_), bpy = posY_ + (int)std::lround(dy0 * dpi_);
        int bpw = (int)std::lround(dxw * dpi_), bph = (int)std::lround(dyh * dpi_);
        bool movedOrResized = (blurCapW_ != bpw || blurCapH_ != bph || blurX_ != bpx || blurY_ != bpy ||
                               bgDstX_ != dx0 || bgDstY_ != dy0 || bgDstW_ != dxw || bgDstH_ != dyh);
        // 对齐原版 island.glass_dynamic：关闭时只在展开/切页/换形状等尺寸或位置变化时采一帧，
        // 不随 blur_fps 周期刷新，省掉后台持续截屏与模糊开销
        if ((blur_.empty() || movedOrResized || (glassDyn && now - lastCapture_ >= capGap)) &&
            !styledMenuCaptureBlocked()) {
            requestBackdrop(bpx, bpy, bpw, bph, dx0, dy0, dxw, dyh);
            lastCapture_ = now;
            blurX_ = bpx;
            blurY_ = bpy;
            blurCapW_ = bpw;
            blurCapH_ = bph;
        }
    }
    // 用 SetWindowPos 移动/置顶窗口，UpdateLayeredWindow 只更新表面，
    // 避免表面位置和窗口位置不同步（会被别的置顶窗口压住或停在旧位置）
    static int lastX = -99999, lastY = -99999, lastW2 = 0, lastH2 = 0;
    if (lastX != (int)posX_ || lastY != (int)posY_ || lastW2 != winW_ || lastH2 != winH_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, (int)posX_, (int)posY_, winW_, winH_, SWP_NOACTIVATE);
        lastX = (int)posX_;
        lastY = (int)posY_;
        lastW2 = winW_;
        lastH2 = winH_;
    }
    paint();
}

void Island::setFullscreenHidden(bool hidden) {
    if (hidden == fsHidden_) return;
    fsHidden_ = hidden;
    if (hidden) {
        // 对齐原版 set_fullscreen_hidden(True)：结束拖动 / 按压、清空所有锁与弹出层，
        // 未常驻展开则收起，然后隐藏窗口
        if (mode_ != 0) {
            mode_ = 0;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        }
        dragging_ = false;
        cancelPageInteractions();
        hoverSince_ = outSince_ = -1.0;
        hoverOn_ = false;
        hoverAnim_.snap(0.0f);
        hotkeyPin_ = false;
        pinUntil_ = 0.0;
        forceExpand_ = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
        pinned_ = (expandModeStr() == "always");
        if (expanded_ && !pinned_) collapseIsland();
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        hoverSince_ = outSince_ = -1.0;
        hoverOn_ = false;
        hoverAnim_.snap(0.0f);
        pressed_ = false;
        dragging_ = false;
        mode_ = 0;
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        relayout();
    }
}

void Island::pollHover() {
    if (!hwnd_) return;
    if (!IsWindowVisible(hwnd_)) {
        hoverSince_ = outSince_ = -1;
        if (hoverOn_) {
            hoverOn_ = false;
            hoverAnim_.to(0.0f, 190, 0.82f);
        }
        return;
    }
    // 对齐原版 _poll_hover 的输入焦点看护：切到别的窗口 450ms 后释放 focus 锁并归还前台，
    // 避免输入框一直挂着焦点导致面板无法自动收起
    if (focusLock_) {
        if (GetForegroundWindow() != hwnd_) {
            ULONGLONG nowF = GetTickCount64();
            if (!focusLostAt_) focusLostAt_ = nowF;
            else if (nowF - focusLostAt_ > 450) {
                focusLostAt_ = 0;
                releaseFocus();
            }
        } else {
            focusLostAt_ = 0;
        }
    }
    if (mode_ != 0) {
        hoverSince_ = outSince_ = -1;
        if (hoverOn_) {
            hoverOn_ = false;
            hoverAnim_.to(0.0f, 190, 0.82f);
        }
        return;
    }
    POINT cur;
    GetCursorPos(&cur);
    // 对齐原版 poll_hover：可穿透模式下鼠标视为不在岛上（仍继续检查已展开面板的离场收起）
    float gx = (float)cur.x / dpi_, gy = (float)cur.y / dpi_;
    bool inside = !clickThrough_ && insideShape(gx, gy);
    double now = nowSeconds();
    bool lmbDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    bool strip = edgeStripCfg_ && !expanded_;
    // 收起态音乐胶囊播放键：悬停柔光平滑 + 停在播放键上不展开（对齐原版 _poll_hover）
    bool onBtn = inside && onPlayButton(gx - ox_, gy - oy_);
    {
        float hv = onBtn ? 1.0f : 0.0f;
        if (std::fabs(mediaHoverCap_ - hv) > 0.01f) {
            mediaHoverCap_ += (hv - mediaHoverCap_) * 0.5f;
        }
    }
    if (!expanded_ && !strip) {
        // 悬停按压：光标越靠中心压得越深（对齐原版 poke = depth^1.4）
        float lx = gx - (bodyCx_ - bodyW_ / 2.0f), ly = gy - (bodyCy_ - bodyH_ / 2.0f);
        if (lx >= 0 && ly >= 0 && lx <= bodyW_ && ly <= bodyH_) {
            float nx = (lx - bodyW_ / 2.0f) / (std::max)(1.0f, bodyW_ / 2.0f);
            float ny = (ly - bodyH_ / 2.0f) / (std::max)(1.0f, bodyH_ / 2.0f);
            float depth = 1.0f - (std::min)(1.0f, std::hypot(nx, ny));
            float target = std::pow(depth, 1.4f);
            pokePtX_ = gx;
            pokePtY_ = gy;
            if (std::fabs(poke_.target - target) > 0.01f) poke_.to(target, 260, 0.75f);
        } else if (poke_.target != 0.0f) {
            poke_.to(0.0f, 300, 0.22f);
        }
        // 调试：WISLAND_PK="pk,rel" 强制按压态（pk 0..1.2，rel 为按压点沿边相对中心 -1..1）
        if (char* pkEnv = getenv("WISLAND_PK")) {
            float pk = 0.9f, rel = 0.0f;
            if (sscanf(pkEnv, "%f,%f", &pk, &rel) >= 1) {
                poke_.x = poke_.target = pk;
                poke_.v = 0.0f;
                pokeSmX_ = bodyCx_ + rel * (bodyW_ / 2.0f);
                pokeSmY_ = bodyCy_ + rel * (bodyH_ / 2.0f);
                pokeSmInit_ = true;
            }
        }
    }
    bool hoverCfg = !cfg_ || cfg_->root.boolOr("island.hover_anim", true);
    bool wantHover = hoverCfg && inside && !expanded_ && !strip;
    if (wantHover != hoverOn_) {
        hoverOn_ = wantHover;
        hoverAnim_.to(wantHover ? 1.0f : 0.0f, wantHover ? 140 : 190, 0.82f);
    }
    double expandDelay = 0.200, collapseDelay = 0.450;
    if (cfg_) {
        if (const js::Value* v = cfg_->root.path("island.hover_expand_ms"))
            if (v->type == js::Value::Type::Num) expandDelay = (std::max)(0.0, v->num) / 1000.0;
        if (const js::Value* v = cfg_->root.path("island.collapse_delay_ms"))
            if (v->type == js::Value::Type::Num) collapseDelay = (std::max)(0.0, v->num) / 1000.0;
    }
    if (!expanded_) {
        outSince_ = -1;
        bool canHoverExpand = (expandModeStr() != "never");
        if (inside && !dragging_ && !pressed_ && !onBtn && canHoverExpand) {
            if (hoverSince_ < 0) hoverSince_ = now;
            // 鼠标一直停在岛上却迟迟不展开（左键状态读错等），3 秒后强制展开兜底
            if (now - hoverSince_ >= expandDelay && (!lmbDown || now - hoverSince_ > 3.0)) {
                hoverSince_ = -1;
                expandIsland();
            }
        } else {
            hoverSince_ = -1;
        }
    } else {
        hoverSince_ = -1;
        if (inside) {
            outSince_ = -1;
            return;
        }
        bool hardPinned = pinned_ || forceExpand_;
        bool locked = hardPinned || hotkeyPin_ || focusLock_ || addCityMode_ || stockAddMode_ || todoEdit_ >= 0 ||
                      schedEdit_ >= 0 || transEditing_ || navEdit_ || focusPresetEdit_ >= 0 ||
                      now < pinUntil_ || petPressing_ || styledMenu().isOpen();
        if (locked) {
            // 对齐原版 poll_hover：锁一直不释放则离开 4 秒后兜底清锁收起（常驻展开 / 调试强制展开除外）
            if (outSince_ < 0)
                outSince_ = now;
            else if (!hardPinned && now - outSince_ > 4.0) {
                outSince_ = -1.0;
                hotkeyPin_ = false;
                pinUntil_ = 0.0;
                cancelPageInteractions();
                collapseIsland();
            }
            return;
        }
        if (outSince_ < 0)
            outSince_ = now;
        else if (now - outSince_ >= collapseDelay) {
            outSince_ = -1;
            collapseIsland();
        }
    }
}

void Island::lyricsTick(double now) {
    // 收起态音乐胶囊歌词：按当前曲目取缓存/后台抓取；有歌词时按整首最长一句定胶囊宽度
    bool enabled = cfgB("media.lyrics", true);
    bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
    if (!enabled || !hasTitle) {
        if (lyrData_ || lyrIdx_ != -2 || lyrW_ > 0.0f) {
            lyrData_.reset();
            lyrKey_.clear();
            lyrW_ = 0.0f;
            lyrIdx_ = -2;
            lyrPrev_.clear();
            lyrCur_.clear();
            lyrT_ = now;
            geomDirty_ = true;
        }
        return;
    }
    long long ds = (long long)std::llrint(mediaSt_.dur);
    // 对齐原版 LyricsService.key + app.py update_lyrics：网易云日志来源带 song_id 时按 id 取词
    bool hasSid = !mediaSt_.songId.empty();
    std::wstring key = hasSid ? (L"id:" + mediaSt_.songId)
                              : (L"q:" + mediaSt_.title + L"\x1f" + mediaSt_.artist + L"\x1f" + mediaSt_.album +
                                 L"\x1f" + std::to_wstring(ds));
    bool fresh = lyrics_.pollFresh();
    auto recompute = [&]() {
        lyrIdx_ = -2;
        lyrPrev_.clear();
        lyrCur_.clear();
        lyrT_ = now;
        lyrW_ = 0.0f;
        if (lyrData_ && !lyrData_->empty()) {
            float widest = 0.0f;
            for (auto& ln : lyrData_->lines) widest = (std::max)(widest, gfx_.textWidth(ln, 13.0f, 500));
            lyrW_ = clampf(widest + 160.0f, 640.0f, 760.0f);
        }
        geomDirty_ = true;
    };
    if (key != lyrKey_) {
        lyrKey_ = key;
        lyrData_ = lyrics_.get(mediaSt_.title, mediaSt_.artist, mediaSt_.album, mediaSt_.dur, mediaSt_.songId);
        recompute();
    } else if (fresh) {
        auto d = lyrics_.get(mediaSt_.title, mediaSt_.artist, mediaSt_.album, mediaSt_.dur, mediaSt_.songId);
        if (d != lyrData_) {
            lyrData_ = d;
            recompute();
        }
    }
}

void Island::paceLoop() {
    // 关键：本机实测 DwmFlush 在虚拟显示/多屏桌面下返回间隔 1~24ms 极不稳定，WM_TIMER 又会被
    // 15.6ms 系统拍量化；使用高精度可等待定时器 + QPC 锚定目标帧点，才能得到稳定的 16.67/33.33ms 节拍。
    using clk = std::chrono::steady_clock;
    auto msNow = [] { return std::chrono::duration<double, std::milli>(clk::now().time_since_epoch()).count(); };
    double anchor = 0.0;
    while (paceRun_.load()) {
        if (!paceOn_.load()) {
            WaitForSingleObject(paceWake_, INFINITE);  // 空闲时不周期性唤醒，启用/退出时由事件唤醒
            anchor = 0.0;
            continue;
        }
        if (!paceTimer_) {
            Sleep(5);
            continue;
        }
        double interval = (double)paceIntervalUs_.load() / 1000.0;
        if (interval <= 0.0) interval = 1000.0 / 30.0;
        double now = msNow();
        if (paceReset_.exchange(false) || anchor <= 0.0) anchor = now;
        double due = anchor + interval;
        double waitMs = due - now;
        if (waitMs > 0.2) {
            LARGE_INTEGER li{};
            li.QuadPart = -(LONGLONG)std::llround(waitMs * 10000.0);
            SetWaitableTimer(paceTimer_, &li, 0, nullptr, nullptr, FALSE);
            DWORD wr = WaitForSingleObject(paceTimer_, (DWORD)std::llround(waitMs + 50.0));
            if (!paceRun_.load()) break;
            if (wr != WAIT_OBJECT_0) continue;
        }
        if (!paceOn_.load()) {
            anchor = 0.0;
            continue;
        }
        if (paceReset_.exchange(false)) {
            anchor = msNow();  // 等待期间目标帧率/启用状态重置：按新间隔重新起算
            continue;
        }
        double after = msNow();
        if (after + 0.3 < due) continue;  // 定时器提前醒：继续等同一帧点
        if (hwnd_ && IsWindow(hwnd_)) PostMessageW(hwnd_, WM_APP + 131, 0, 0);
        anchor = due;
        if (anchor < after - interval * 0.5) anchor = after;  // 长时间阻塞后不补帧
    }
}

void Island::tick(bool fromPace) {
    double now = nowSeconds();
    float dt = (float)(now - lastTick_);
    lastTick_ = now;
    if (dt <= 0.0f) dt = 1.0f / 120.0f;
    dt = clampf(dt, 1.0f / 240.0f, 1.0f / 30.0f);
    const float f = dt / 0.0167f;
    // 截图守卫结束恢复（按住 Esc 在钩子里提前恢复）
    if (captureHidden_ && captureRestoreAt_ && GetTickCount64() >= captureRestoreAt_) setCaptureHidden(false);
    // 系统输出峰值表（原版 AudioService.peak + compact._peak 平滑）
    audio_.tick();
    // 峰值表是 COM 调用：静止态 32ms 轮询没必要每次问，限制到最多 25Hz
    {
        static ULONGLONG lastPeakPollMs = 0;
        ULONGLONG pkNow = GetTickCount64();
        if (pkNow - lastPeakPollMs >= 40 || lastPeakPollMs == 0) {
            lastPeakPollMs = pkNow;
            audioPeakRaw_ = audio_.peak();
        }
    }
    audioPeakSm_ = audioPeakSm_ * 0.6f + audioPeakRaw_ * 0.4f;
    cameraTick();
    focusingForNotify_.store(focusRunning_ && focusPhase_ == 1);
    notifyTick();
    focusTick();
    clipTick();
    transTick();
    wbTick();
    liveTick();
    {
        float k = clampf(dt * 14.0f, 0.0f, 1.0f);
        liveLvlSm_ += (liveLvlRaw_ - liveLvlSm_) * k;
    }
    mediaTick();
    tickIdle(now);
    // 控制页无线开关 / 子页面后台结果同步（对齐原版 RadioService 轮询与回调刷新）
    if (expanded_ && page_ == PAGE_CTL) {
        ULONGLONG ms = GetTickCount64();
        static ULONGLONG lastRadioPull = 0;
        if (ms - lastRadioPull > 3000) {
            lastRadioPull = ms;
            radio_.refresh();
        }
        if (ctlScanAt_ && ms >= ctlScanAt_) {
            ctlScanAt_ = 0;
            if (ctlSub_ == 2) radio_.wifiScan();
        }
        if (ms - ctlLastPoll_ > 450) {
            ctlLastPoll_ = ms;
            bool needPaint = false;
            if (ctlSub_ == 1) {
                int g = radio_.btGen();
                if (g != ctlBtGen_) {
                    ctlBtGen_ = g;
                    needPaint = true;
                }
            } else if (ctlSub_ == 2) {
                int g = radio_.wifiGen();
                if (g != ctlWifiGen_) {
                    ctlWifiGen_ = g;
                    ctlHintOverride_.clear();
                    needPaint = true;
                }
            } else if (ctlSub_ == 3) {
                if (ms - mixerAt_ >= 900) {
                    mixerRefresh(true);
                    needPaint = true;
                }
            } else {
                auto st = radio_.state();
                static bool pw = false, pb = false, pwa = false, pba = false;
                if (st.wifiOn != pw || st.btOn != pb || st.wifiAvailable != pwa || st.btAvailable != pba) {
                    pw = st.wifiOn;
                    pb = st.btOn;
                    pwa = st.wifiAvailable;
                    pba = st.btAvailable;
                    needPaint = true;
                }
                ClashSnapshot cs = clash_.state();
                static bool lastClashOk = false;
                static ULONGLONG lastClashPaint = 0;
                if (cs.ok) {
                    int mi = cs.mode == L"global" ? 1 : (cs.mode == L"direct" ? 2 : 0);
                    if (ctlMode_ != mi) {
                        ctlMode_ = mi;
                        needPaint = true;
                    }
                }
                if (cs.ok != lastClashOk) {
                    lastClashOk = cs.ok;
                    relayout();
                    needPaint = true;
                } else if (ms - lastClashPaint > 900) {
                    lastClashPaint = ms;
                    needPaint = true;
                }
            }
            if (needPaint && t_ > 0.5) paint();
        }
    }
    lyricsTick(now);
    // 活动提示到期（原版 compact.mode 按 until 清除）
    {
        ULONGLONG ms = GetTickCount64();
        if (act_.active && ms >= act_.until) {
            bool wasNotice = act_.wasNotice;
            act_.active = false;
            // 对齐原版 compact.mode：临时通知结束后若 compact_restore == "default" 回到默认展示内容
            if (wasNotice && cfg_ && cfg_->root.strOr("island.compact_restore", "previous") == "default") {
                std::string def = cfg_->root.strOr("island.compact_default_view", "clock");
                int nv = def == "pet" ? 1 : (def == "music" ? 2 : 0);
                if (capView_ != nv) capView_ = nv;
            }
            act_.wasNotice = false;
            geomDirty_ = true;
        }
        if (ms - volPollMs_ >= 200) {
            volPollMs_ = ms;
            pollVolume();
        }
    }
    pinned_ = (expandModeStr() == "always");
    // 单击展开延迟到双击间隔之后（双击 = 切长关，对齐原版 _click_timer）
    if (capClickPending_ && GetTickCount64() >= capClickAt_) {
        capClickPending_ = false;
        if (!expanded_ && mode_ == 0 && !pressed_ && !dragging_) {
            expandIsland();
            pinUntil_ = nowSeconds() + 0.6;
        }
    }

    // ---- 拖动：本体中心以弹簧跟手；左键松开即进入吸附 ----
    if (mode_ == 1) {
        if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
            endDrag();
        } else {
            POINT cur;
            GetCursorPos(&cur);
            float gx = (float)cur.x / dpi_, gy = (float)cur.y / dpi_;
            float tx = gx + dragOffX_, ty = gy + dragOffY_;
            if (ensureMonitorForPoint(gx, gy)) {
                // 跨屏：液桥断开、清掉水滴，避免跨 DPI 穿过无逻辑坐标区
                neckEdge_ = -1;
                neckS_.snap(0.0f);
                drips_.clear();
                fx_.snap(tx);
                fy_.snap(ty);
            }
            fx_.to(tx);
            fy_.to(ty);
        }
    }

    if (!expanded_ && mode_ == 0) {
        float cw = targetCompactW(), ch = targetCompactH();
        if (std::fabs(sw_.target - cw) > 0.5f || std::fabs(sh_.target - ch) > 0.5f) {
            if (contentA_.x < 0.12f) {
                sw_.to(cw, 220, 0.88f);
                sh_.to(ch, 220, 0.88f);
                if (compactA_.target < 1.0f) compactA_.to(1.0f, 240, 1.0f);
            }
        }
    } else if (expanded_) {
        float w = expandedW(), h = expandedH();
        // 形状长到目标的 78% 时开始显露内容，形成顺滑过渡
        if (sh_.x >= h * 0.78f && sw_.x >= w * 0.78f && contentA_.target < 1.0f) {
            contentA_.snap(0.0f);
            contentA_.to(1.0f, 180, 1.0f);
        }
    }

    sw_.step(dt);
    sh_.step(dt);
    fx_.step(dt);
    fy_.step(dt);
    along_.step(dt);
    gap_.step(dt);
    neckS_.step(dt);
    contentA_.step(dt);
    compactA_.step(dt);
    poke_.step(dt);
    hoverAnim_.step(dt);
    shapeMix_.step(dt);
    if (std::fabs(poke_.x) > 0.01f || poke_.target != 0.0f) {
        if (!pokeSmInit_) {
            pokeSmX_ = pokePtX_;
            pokeSmY_ = pokePtY_;
            pokeSmInit_ = true;
        }
        pokeSmX_ += (pokePtX_ - pokeSmX_) * 0.3f;
        pokeSmY_ += (pokePtY_ - pokeSmY_) * 0.3f;
    }
    if (expanded_) {
        // 展开：内容不能比本体大，回落到目标以下时贴住（保留过冲）
        Spring* sps[2] = {&sw_, &sh_};
        for (int i = 0; i < 2; ++i) {
            Spring* sp = sps[i];
            if (floorT_[i] != sp->target) {
                floorT_[i] = sp->target;
                floorOn_[i] = sp->x >= sp->target;
            }
            if (sp->x >= sp->target) {
                floorOn_[i] = true;
            } else if (floorOn_[i]) {
                sp->x = sp->target;
                sp->v = 0.0f;
            }
        }
    }
    for (auto& d : drips_) d.r.step(dt);
    drips_.erase(std::remove_if(drips_.begin(), drips_.end(),
                                [](const Drip& d) { return d.r.rest() || (d.r.x < 0.3f && d.r.v < 0.0f); }),
                 drips_.end());
    if (mode_ == 2 && along_.rest() && gap_.rest()) {
        mode_ = 0;
        float Rl, Rt, Rr, Rb;
        availDip(Rl, Rt, Rr, Rb);
        bool horiz = edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM;
        posFrac_ = clampf(horiz ? (along_.x - Rl) / (std::max)(1.0f, Rr - Rl) : (along_.x - Rt) / (std::max)(1.0f, Rb - Rt),
                          0.0f, 1.0f);
        if (cfg_) {
            cfg_->root.set("island.edge", js::Value::string(edgeName(edge_)));
            cfg_->root.set("island.pos", js::Value::number(std::round(posFrac_ * 10000.0) / 10000.0));
        cfg_->root.set("island.pos_frac", js::Value::number(std::round(posFrac_ * 10000.0) / 10000.0));
            cfg_->save();
            lastSnapCfg_ = GetTickCount64();
        }
        neckEdge_ = edge_;
        neckS_.snap(0.0f);
        neckS_.to(1.0f, 520, 1.0f);
        geomDirty_ = true;
    }
    t_ = clampf(contentA_.x, 0.0f, 1.0f);
    // 常驻展开（always）：拖动 / 收成胶囊后自动重新展开
    if (pinned_ && !expanded_ && mode_ == 0 && sw_.rest() && sh_.rest() && contentA_.x < 0.01f && !pressed_ && !dragging_)
        expandIsland();
    // 全屏时隐藏（对齐原版 0.5.2 app.check_fullscreen）：120ms 探测一次，状态需持续 0.25s 才生效（去抖），
    // 切换窗口时 Alt+Tab / 任务视图这类过渡界面不会再让岛藏一下又冒出来
    {
        ULONGLONG fsNow = GetTickCount64();
        if (!cfgB("island.hide_fullscreen", false)) {
            fsProbe_ = -1;
            if (fsHidden_) setFullscreenHidden(false);
        } else if (fsNow - lastFsMs_ >= 120) {
            lastFsMs_ = fsNow;
            int full = fullscreenForeground() ? 1 : 0;
            if (fsProbe_ != full) {
                fsProbe_ = full;
                fsProbeSince_ = fsNow;
            } else if (fsNow - fsProbeSince_ >= 250) {
                bool wantHide = (full == 1);
                if (wantHide != fsHidden_) setFullscreenHidden(wantHide);
            }
        }
    }
    pollHover();
    tickHints();
    if (!expanded_ && contentA_.x < 0.05f) contentA_.snap(0.0f);

    // 页签胶囊 / 悬停弹簧（只在展开时推进）
    bool navMoving = false;
    {
        const float ICON_W = 29.0f;
        for (int k = 0; k < navCount_; ++k) {
            int i = navOrder_[k];
            float tw = ICON_W;
            if (i == page_) tw = ICON_W + gfx_.textWidth(kPageTitles[i], 12.5f, 600) + 34.0f;
            if (std::fabs(navW_[i] - tw) > 0.05f || std::fabs(navWV_[i]) > 0.3f) navMoving = true;
            float ht = (navHover_ == i) ? 1.f : 0.f;
            if (std::fabs(navHov_[i] - ht) > 0.01f || std::fabs(navHovV_[i]) > 0.3f) navMoving = true;
            if (std::fabs(navShift_[i]) > 0.05f || std::fabs(navShiftV_[i]) > 0.3f) navMoving = true;
        }
        if (std::fabs(gearHov_ - (navHover_ == -1 ? 1.f : 0.f)) > 0.01f || std::fabs(gearHovV_) > 0.3f)
            navMoving = true;
        if (!navInit_) navMoving = true;
        if (!expanded_) navMoving = false;   // 收起态导航栏不显示，弹簧不推进，不能当作还在动
        if (navMoving) stepNav(dt);
    }

    // 悬停淡底的弹簧（导航 / 快速启动卡）
    bool homeHoverAnim = false;
    {
        bool moving = false;
        if (page_ == PAGE_LAUNCH) {
            const int total = (int)launchItems_.size();
            for (int i = 0; i < 64; ++i) {
                float tgt = (i == launchCell_) ? 1.f : 0.f;
                if (std::fabs(launchHoverA_[i] - tgt) < 0.01f) {
                    launchHoverA_[i] = tgt;
                    continue;
                }
                launchHoverA_[i] += (tgt - launchHoverA_[i]) * clampf(dt * 16.f, 0.f, 1.f);
                moving = true;
            }
            if (launchCell_ >= total) { launchCell_ = -1; launchDelHot_ = false; }
        }
        // 主页音乐卡悬停弹簧：对齐原版 MediaCard Spring(0,260,0.6,0.004) / 离开 (0,220,0.8)
        {
            bool homeOn = expanded_ && page_ == PAGE_HOME;
            float tgt = (homeOn && mediaHoverHome_) ? 1.f : 0.f;
            if (mediaHovSpring_.target != tgt) {
                if (tgt > 0.5f) mediaHovSpring_.to(1.0f, 260.0f, 0.6f);
                else mediaHovSpring_.to(0.0f, 220.0f, 0.8f);
            }
            mediaHovSpring_.step(dt);
            if (mediaHovSpring_.rest()) mediaHovSpring_.x = mediaHovSpring_.target;
            mediaHov_ = mediaHovSpring_.x;
            homeHoverAnim = homeHoverAnim || !mediaHovSpring_.rest();
        }
        // 音乐控制 IconButton / 快捷操作 Action 的 Hoverable 悬停 + 按压弹簧（直接展开，避免 lambda 触发 MSVC C1001）
        for (int i = 0; i < 3; ++i) {
            bool hOn = expanded_ && page_ == PAGE_HOME && mediaHoverBtn_ == i;
            bool pOn = expanded_ && page_ == PAGE_HOME && mediaPressBtn_ == i;
            float ht = hOn ? 1.f : 0.f, pt = pOn ? 1.f : 0.f;
            if (mediaBtnHov_[i].target != ht) mediaBtnHov_[i].to(ht);
            if (mediaBtnPress_[i].target != pt) mediaBtnPress_[i].to(pt);
            mediaBtnHov_[i].step(dt);
            mediaBtnPress_[i].step(dt);
            if (mediaBtnHov_[i].rest()) mediaBtnHov_[i].x = mediaBtnHov_[i].target;
            if (mediaBtnPress_[i].rest()) mediaBtnPress_[i].x = mediaBtnPress_[i].target;
            homeHoverAnim = homeHoverAnim || !mediaBtnHov_[i].rest() || !mediaBtnPress_[i].rest();
        }
        for (int i = 0; i < 4; ++i) {
            bool hOn = expanded_ && page_ == PAGE_HOME && hoverCell_ == i;
            bool pOn = expanded_ && page_ == PAGE_HOME && homeActPressIdx_ == i;
            float ht = hOn ? 1.f : 0.f, pt = pOn ? 1.f : 0.f;
            if (homeActHov_[i].target != ht) homeActHov_[i].to(ht);
            if (homeActPress_[i].target != pt) homeActPress_[i].to(pt);
            homeActHov_[i].step(dt);
            homeActPress_[i].step(dt);
            if (homeActHov_[i].rest()) homeActHov_[i].x = homeActHov_[i].target;
            if (homeActPress_[i].rest()) homeActPress_[i].x = homeActPress_[i].target;
            homeHoverAnim = homeHoverAnim || !homeActHov_[i].rest() || !homeActPress_[i].rest();
        }
        (void)moving;
        // 音乐胶囊标题滚动计时
        if (t_ <= 0.02 && capView_ == 2) {
            ULONGLONG nowMs = GetTickCount64();
            if (mediaCapLastMs_) mediaCapScroll_ += (float)(nowMs - mediaCapLastMs_) / 1000.0f;
            mediaCapLastMs_ = nowMs;
        }
        // 暂停 8s 后音乐胶囊回原视图（对齐原版 app.py on_media）
        if (mediaBackAt_ && GetTickCount64() >= mediaBackAt_) {
            mediaBackAt_ = 0;
            bool playingNow = mediaSt_.has && mediaSt_.playing && !mediaSt_.title.empty();
            if (capView_ == 2 && mediaPrevCap_ >= 0 && !playingNow) {
                capView_ = mediaPrevCap_;
                mediaPrevCap_ = -1;
                geomDirty_ = true;
            } else {
                mediaPrevCap_ = -1;
            }
        }
    }

    // 帧调度（对齐原版 _frame_ms）：活跃 fps_active / 播放 fps_media / 空闲 fps_idle
    const bool capMusicAnim = t_ <= 0.02 && capView_ == 2 && mediaSt_.playing && mediaSt_.has && !mediaSt_.title.empty();
    bool shapeAnim = (mode_ != 0 || !sw_.rest() || !sh_.rest() || !poke_.rest() || !hoverAnim_.rest() ||
                      !drips_.empty() || !shapeMix_.rest() || !compactA_.rest() || geomDirty_ ||
                      (expanded_ && !contentA_.rest()) || !gap_.rest() || !neckS_.rest() || !along_.rest());
    ULONGLONG nowMs = GetTickCount64();
    const bool camTxt = cameraOn_ && nowMs < cameraTextUntil_;
    const bool camTxtFade = camTxt && (nowMs - cameraModeStart_ < 360);
    // 帧节拍必须用 QPC 高精度时钟：GetTickCount64 即便 timeBeginPeriod(1) 仍可能按 15.6ms 系统拍量化，
    // 会把 30fps 的 33.3ms 帧间隔抖成 32/46/32ms，滚动文字就会出现明显的“一顿一顿”。
    const double nowMsHi = now * 1000.0;
    static double lastFrameMs = 0.0;
    const int fpsActive = (int)clampf((float)cfgD("island.fps_active", 60.0), 15.0f, 144.0f);
    const int fpsIdle = (int)clampf((float)cfgD("island.fps_idle", 24.0), 5.0f, 60.0f);
    const int fpsMedia = (int)clampf((float)cfgD("island.fps_media", 30.0), 5.0f, 144.0f);
    bool activeFps = expanded_ || shapeAnim || navMoving || hoverOn_ || (std::fabs(poke_.x) > 0.01f) ||
                     (expanded_ && ((page_ == PAGE_HOME && petHome_.busy()) || todoEdit_ >= 0 || addCityMode_ || stockAddMode_ || schedEdit_ >= 0 || transEditing_ ||
                                    focusPresetEdit_ >= 0 || transBusy_ || (clipFlashId_ >= 0))) || (act_.active && !expanded_) || camTxtFade ||
                     (page_ == PAGE_TRANS && transMode_ == 1 && expanded_ &&
                      (liveSt_.running || liveSt_.downloading || live_.hasDirty()));
    // 实时字幕胶囊到期自动收起
    if (!expanded_ && liveSubActive(now) && !liveSt_.running) {
        ULONGLONG age = GetTickCount64() > liveSt_.subStampMs ? GetTickCount64() - liveSt_.subStampMs : 0;
        if (age >= 7000) geomDirty_ = true;
    }
    // ---- 跳帧（对齐原版 compact.needs_frame + island._tick 的 repaint 判定）----
    // 静止时不再按 fps_idle / fps_active 持续整窗重绘：只有动画在动 / 活动提示 / 小形象眨眼或视线变化 / 展开页有实时内容时才画
    bool animBusy = (mode_ != 0 || !sw_.rest() || !sh_.rest() || !poke_.rest() || !hoverAnim_.rest() ||
                     !drips_.empty() || !shapeMix_.rest() || !gap_.rest() || !neckS_.rest() || !along_.rest() ||
                     !compactA_.rest() || !contentA_.rest());
    // 每 8ms 检查性能采样线程是否有新数据；首次打开性能页时无需等待 1s 兜底帧就能立即刷新
    bool perfFresh = false;
    if (expanded_ && page_ == PAGE_PERF) {
        unsigned long long pv = metrics_.version();
        if (pv != perfSampleVer_) {
            perfSampleVer_ = pv;
            Sample ps = metrics_.sample();
            capCpu_ = ps.cpu;
            capMem_ = ps.memPct;
            if (pv != 0) perfFresh = true;
        }
    }
    bool repaint = false;
    bool liteFrame = false;
    bool expandedLive = false;
    const bool weatherBusyNow = expanded_ && page_ == PAGE_WEATHER && weather_.refreshing();
    const bool weatherBusyDone = weatherWasBusy_ && !weatherBusyNow;
    weatherWasBusy_ = weatherBusyNow;
    const bool stockBusyNow = expanded_ && page_ == PAGE_STOCK && !stockAddMode_ && g_stockBusy.load();
    const bool stockBusyDone = stockWasBusy_ && !stockBusyNow;
    stockWasBusy_ = stockBusyNow;
    const bool usageBusyNow = expanded_ && page_ == PAGE_USAGE && usagePending_ > 0;
    const bool usageBusyDone = usageWasBusy_ && !usageBusyNow;
    usageWasBusy_ = usageBusyNow;
    if (animBusy || geomDirty_ || navMoving || (act_.active && !expanded_)) {
        repaint = true;
    } else if (expanded_) {
        // 展开态：对齐原版 _needs_frames/_tick——静止时不按 fps_active 连续空转。
        // 小形象眨眼/表情 ≈30fps（PetWidget 33ms），主页播放进度 ≈2fps（MediaCard 500ms），
        // 只有输入框/编辑等需要光标跟手的交互才维持 60fps。
        bool editLive = todoEdit_ >= 0 || schedEdit_ >= 0 || transEditing_ || focusPresetEdit_ >= 0 || transBusy_ ||
                        clipFlashId_ >= 0 || addCityMode_ || stockAddMode_ || navEdit_ || navDragFrom_ >= 0 ||
                        (page_ == PAGE_TRANS && transMode_ == 1 &&
                         (liveSt_.running || liveSt_.downloading || live_.hasDirty()));
        bool live = editLive;
        expandedLive = live;
        bool petLive = (page_ == PAGE_HOME && petHome_.busy());
        bool mediaLive = (mediaSt_.playing && mediaSt_.has && page_ == PAGE_HOME);
        bool mediaDue = mediaLive && lastPaint_ > 0 && (now - lastPaint_ >= 0.48);
        repaint = live || petLive || mediaDue || homeHoverAnim || perfFresh || weatherBusyNow || weatherBusyDone ||
                  stockBusyNow || stockBusyDone || usageBusyNow || usageBusyDone ||
                  (now - lastPaint_ >= 1.0);
        liteFrame = !live;   // 内容帧：不重算几何/不触发捉屏，直接用已缓存玻璃层贴背景
    } else if (camTxt) {
        // 摄像头文字提示：只播放 0.28s 入场淡入，之后静态常驻；到期由 cameraTick 触发 geomDirty 切回
        repaint = camTxtFade;
    } else if (liveSubActive(now)) {
        ULONGLONG age = GetTickCount64() > liveSt_.subStampMs ? GetTickCount64() - liveSt_.subStampMs : 0;
        repaint = liveSt_.running || live_.hasDirty() || (age >= 6500 && age < 7000);
        liteFrame = repaint;
    } else if (capView_ == 2) {
        // 原版 compact.needs_frame()：音乐视图（播放或暂停、有/无标题）都保持 fps_media 连续重绘，
        // 律动条、标题滚动、播放键悬停都由该帧率驱动。
        repaint = true;
        liteFrame = true;
    } else if (capView_ == 1) {
        // 小形象视图：眨眼 / 表情弹簧运动，或视线相对上次变化超过阈值（原版 compact.look 判定）
        float pcx = bodyCx_, pcy = bodyCy_ - 1.0f;
        POINT cur{};
        GetCursorPos(&cur);
        float lookX = (float)cur.x / dpi_ - pcx;
        float lookY = (float)cur.y / dpi_ - pcy;
        bool isNearNow = std::fabs(lookX) < 46.0f && std::fabs(lookY) < 40.0f;
        if (std::fabs(lookX - petLookLastX_) > 0.6f || std::fabs(lookY - petLookLastY_) > 0.6f ||
            isNearNow != petNearLast_ || petCap_.busy()) {
            repaint = true;
        }
        petLookLastX_ = lookX;
        petLookLastY_ = lookY;
        petNearLast_ = isNearNow;
    } else {
        // 信息视图：每秒刷新一次时间 / 电量等（原版 needs_frame 非小形象视图至少每秒一帧）
        repaint = (now - lastPaint_ >= 1.0);
    }
    const bool capMusicShown = (t_ <= 0.02f && capView_ == 2);
    const double targetInterval = 1000.0 / (double)(activeFps ? fpsActive : (capMusicShown ? fpsMedia : fpsIdle));
    // 帧节拍容差：垂直同步消息(pacer)本身就是按 targetInterval 投递的整拍，不再二次用 QPC 差值卡掉
    // （否则 vblank 几毫秒的正常抖动会把整拍误判成“提前”，隔一拍才画，反而形成 66ms 大停顿）
    const bool allowPaint = fromPace || !paceOn_.load();
    const bool frameDue = fromPace || ((nowMsHi - lastFrameMs) + 2.0 >= targetInterval);
    if (allowPaint && repaint && frameDue) {
        lastFrameMs = nowMsHi;
        lastSchedFrameAt_ = now;
        // 内容帧兜底：玻璃静态缓存帧只发 paint；背景按原版 idle 刷新率（展开 4~10fps / 收起 3~6fps）触发一次轻量 relayout 请求
        const double bgFpsCfg = (std::max)(2.0, (std::min)(30.0, cfgD("island.blur_fps", 8.0)));
        const double bgEvery = expanded_ ? 1.0 / (std::min)(10.0, (std::max)(4.0, bgFpsCfg))
                                         : 1.0 / (std::min)(6.0, (std::max)(3.0, std::round(bgFpsCfg * 0.6)));
        if (liteFrame && now - lastBgRefresh_ < bgEvery) {
            paint();
        } else {
            if (liteFrame) lastBgRefresh_ = now;
            relayout();
        }
    }
    // ---- 自适应主定时器（省电优化）----
    // 动画在动 / 展开页有实时内容 / 悬停 / 按住拖动 / 摄像头文字 / 字幕 / 音乐胶囊播放 / 小形象忙：8ms 全速；
    // 静止收起态和静止展开面板：32ms 轮询，CPU 唤醒次数降为 1/4，交互由窗口消息直接响应
    // （对齐原版 _needs_frames：静止展开态不跑动画帧；常驻服务检查仍保留但不再 125Hz 空转）
    const bool petBusyCap = (capView_ == 1 && petCap_.busy());
    const bool musicPlayCap = (t_ <= 0.02f && capView_ == 2);
    bool needFastTick = animBusy || geomDirty_ || navMoving || hoverOn_ || mode_ != 0 || (act_.active && !expanded_) ||
                        pressed_ || dragging_ || camTxt || liveSubActive(now) || petBusyCap || musicPlayCap ||
                        expandedLive || homeHoverAnim || mediaPressBtn_ >= 0 || homeActPressIdx_ >= 0;
    int wantTickMs = needFastTick ? (fpsActive >= 90 ? 4 : 8) : 32;
    if (wantTickMs != tickMs_) {
        tickMs_ = wantTickMs;
        SetTimer(hwnd_, 1, (UINT)wantTickMs, nullptr);
    }
    // ---- 垂直同步帧节拍（仅连续动画/滚动时启用）----
    int wantPaceUs = (int)std::lround(targetInterval * 1000.0);
    int oldPaceUs = paceIntervalUs_.exchange(wantPaceUs);
    if (oldPaceUs != wantPaceUs) paceReset_.store(true);
    bool visibleNow = hwnd_ && IsWindowVisible(hwnd_);
    bool wantPace = visibleNow && (animBusy || geomDirty_ || navMoving || (act_.active && !expanded_) ||
                                   (!expanded_ && capView_ == 2) || expandedLive || camTxtFade || homeHoverAnim ||
                                   pressed_ || dragging_ || mode_ != 0 || petBusyCap ||
                                   (liveSubActive(now) && (liveSt_.running || live_.hasDirty())) ||
                                   mediaPressBtn_ >= 0 || homeActPressIdx_ >= 0);
    if (paceWake_) {
        bool prevPace = paceOn_.exchange(wantPace);
        if (wantPace && !prevPace) {
            paceReset_.store(true);
            SetEvent(paceWake_);
        }
    }
    (void)f;
}
void Island::setPassthrough(bool on) {
    // 对齐原版 Island.set_passthrough + app.py on_pt
    if (cfg_) {
        cfg_->root.set("island.passthrough", js::Value::boolean(on));
        cfg_->save();
    }
    clickThrough_ = on;
    hoverSince_ = outSince_ = -1.0;
    pressed_ = false;
    pressHeld_ = 0.0f;
    playDown_ = false;
    styledMenu().close();
    if (on) {
        if (expanded_ && !pinned_) collapseIsland();
        // 穿透时直接显示小形象
        capView_ = 1;
        mediaPrevCap_ = -1;
        mediaBackAt_ = 0;
        mediaCapScroll_ = 0.0f;
        mediaCapLastMs_ = 0;
        geomDirty_ = true;
    }
    applyClickThrough();
    if (!on) cancelPageInteractions();
    relayout();
}

void Island::applyClickThrough() {
    LONG ex = GetWindowLongW(hwnd_, GWL_EXSTYLE);
    if (clickThrough_) {
        ex |= WS_EX_TRANSPARENT | WS_EX_LAYERED;
    } else {
        ex &= ~WS_EX_TRANSPARENT;
    }
    SetWindowLongW(hwnd_, GWL_EXSTYLE, ex);
    // 对齐原版 _apply_passthrough：穿透时安装低级鼠标钩子，只截获落在岛体上的滚轮 / 右键
    if (clickThrough_) installMouseHook();
    else removeMouseHook();
}

void Island::installMouseHook() {
    if (mouseHook_ || !hwnd_) return;
    g_mouseHookIsland = this;
    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, &Island::mouseHookProc, GetModuleHandleW(nullptr), 0);
    if (!mouseHook_ && g_mouseHookIsland == this) g_mouseHookIsland = nullptr;
}

void Island::removeMouseHook() {
    if (mouseHook_) {
        UnhookWindowsHookEx(mouseHook_);
        mouseHook_ = nullptr;
    }
    if (g_mouseHookIsland == this) g_mouseHookIsland = nullptr;
}

LRESULT CALLBACK Island::mouseHookProc(int code, WPARAM wp, LPARAM lp) {
    Island* isl = g_mouseHookIsland;
    if (isl) return isl->handleMouseHook(code, wp, lp);
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT Island::handleMouseHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && hwnd_ && clickThrough_ && IsWindowVisible(hwnd_)) {
        if (wp == WM_MOUSEWHEEL || wp == WM_RBUTTONDOWN || wp == WM_RBUTTONUP) {
            const MSLLHOOKSTRUCT* info = (const MSLLHOOKSTRUCT*)lp;
            float gx = (float)info->pt.x / dpi_, gy = (float)info->pt.y / dpi_;
            if (insideShape(gx, gy)) {
                if (wp == WM_MOUSEWHEEL) {
                    if (!expanded_) {
                        short delta = (short)HIWORD(info->mouseData);
                        PostMessageW(hwnd_, WM_APP + 120, delta > 0 ? 1 : 0, 0);
                        return 1;
                    }
                } else {
                    // 右键按下 / 松开都吞掉，松开时弹菜单（对齐原版 _RightClickHook）
                    if (wp == WM_RBUTTONUP) PostMessageW(hwnd_, WM_APP + 121, 0, 0);
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(mouseHook_, code, wp, lp);
}

// ============================================================================
// 提示气泡 / 首次运行手势提示（对齐 ui/island.py Hint + _first_tips + _on_nav_hint）
// ============================================================================
void Island::showHint(const std::wstring& text, int ms, bool hasAnchor, int anchorX, int anchorY) {
    if (!cfgB("island.hints", true)) {
        hint_.hideText();
        return;
    }
    if (text.empty()) {
        hint_.hideText();
        return;
    }
    if (!hasAnchor) {
        anchorX = (int)std::lround(bodyCx_ * dpi_);
        anchorY = expanded_ ? (int)std::lround(posY_) : (int)std::lround((bodyCy_ + bodyH_ / 2.0f) * dpi_);
    }
    hint_.showText(text, anchorX, anchorY, ms);
}

void Island::clearHint() {
    navTipIdx_ = -2;
    navTipLabel_.clear();
    navTipAt_ = 0.0;
    navTipShown_ = false;
    hint_.hideText();
}

void Island::startFirstTips() {
    if (tipsDone_) return;
    tipsDone_ = true;
    if (!cfg_ || !hwnd_) return;
    if (!cfgB("island.hints", true)) return;
    if (cfg_->root.boolOr("island.hints_seen", false)) return;
    cfg_->root.set("island.hints_seen", js::Value::boolean(true));
    cfg_->save();
    tipsSeq_ = 0;
    tipsNextAt_ = GetTickCount64();
}

void Island::tickHints() {
    ULONGLONG nowMs = GetTickCount64();
    double now = nowSeconds();
    // “功能提示”总开关关闭时立即收掉当前气泡
    bool hOn = cfgB("island.hints", true);
    if (hintsOnPrev_ && !hOn) clearHint();
    hintsOnPrev_ = hOn;

    if (firstTipsAtMs_ > 0.0 && now >= firstTipsAtMs_) {
        firstTipsAtMs_ = 0.0;
        startFirstTips();
    }
    if (tipsSeq_ >= 0 && nowMs >= tipsNextAt_) {
        static const wchar_t* seq[3] = {
            L"悬停或单击灵动岛 → 打开面板",
            L"双击灵动岛 → 在「悬停展开」和「长关」之间切换",
            L"按住岛体可拖动位置，在导航栏滚动滚轮可切页",
        };
        if (tipsSeq_ >= 3 || !hwnd_ || !IsWindowVisible(hwnd_)) {
            tipsSeq_ = -1;
        } else {
            showHint(seq[tipsSeq_], 2400);
            ++tipsSeq_;
            tipsNextAt_ = nowMs + 2700;
        }
    }
    // 导航图标悬停 420ms 后显示页名气泡（位置跟随鼠标）
    if (navTipIdx_ >= 0 && !navTipShown_ && navTipAt_ > 0.0 && now >= navTipAt_ && expanded_ && mode_ == 0 &&
        t_ > 0.5 && hwnd_ && IsWindowVisible(hwnd_)) {
        navTipShown_ = true;
        POINT cur{};
        GetCursorPos(&cur);
        showHint(navTipLabel_, 1600, true, cur.x, cur.y);
    }
}

// ============================================================================
// 截图守卫（对齐 ui/captureguard.py）：微信/QQ 按下截屏快捷键即冻结整屏，
// 低级键盘钩子只监听不拦截，PrintScreen / Alt+A 命中时先把灵动岛从屏幕上摘掉。
// ============================================================================
static std::wstring captureForegroundExeLower() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (!pid) return L"";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[1024]{};
    DWORD sz = 1024;
    std::wstring name;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
        std::wstring full(buf, sz);
        size_t p = full.find_last_of(L"\\/");
        name = p == std::wstring::npos ? full : full.substr(p + 1);
        for (auto& c : name)
            if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    }
    CloseHandle(h);
    return name;
}

void Island::installCaptureGuard() {
    if (kbdHook_) return;
    g_kbdHookIsland = this;
    kbdHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &Island::kbdHookProc, GetModuleHandleW(nullptr), 0);
    if (!kbdHook_ && g_kbdHookIsland == this) g_kbdHookIsland = nullptr;
}

void Island::removeCaptureGuard() {
    if (kbdHook_) {
        UnhookWindowsHookEx(kbdHook_);
        kbdHook_ = nullptr;
    }
    if (g_kbdHookIsland == this) g_kbdHookIsland = nullptr;
    if (captureHidden_) setCaptureHidden(false);
}

void Island::setCaptureVisible(bool on) {
    if (cfg_) {
        cfg_->root.set("island.exclude_from_capture", js::Value::boolean(!on));
        cfg_->save();
    }
    applyDisplayAffinity();
}

void Island::setCaptureHidden(bool on) {
    if (on == captureHidden_) return;
    captureHidden_ = on;
    if (!hwnd_) return;
    if (on) {
        if (IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_HIDE);
        captureRestoreAt_ = GetTickCount64() + 1600;
    } else {
        captureRestoreAt_ = 0;
        if (!fsHidden_) {
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            geomDirty_ = true;
            relayout();
        }
    }
}

LRESULT CALLBACK Island::kbdHookProc(int code, WPARAM wp, LPARAM lp) {
    Island* isl = g_kbdHookIsland;
    if (isl) return isl->handleKbdHook(code, wp, lp);
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT Island::handleKbdHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
        const KBDLLHOOKSTRUCT* info = (const KBDLLHOOKSTRUCT*)lp;
        DWORD vk = info->vkCode;
        if (vk == VK_ESCAPE && captureHidden_) {
            setCaptureHidden(false);
        } else if (vk == VK_SNAPSHOT) {
            setCaptureHidden(true);
            DwmFlush();
        } else if (vk == 'A' &&
                   ((info->flags & LLKHF_ALTDOWN) || (GetAsyncKeyState(VK_MENU) & 0x8000))) {
            std::wstring exe = captureForegroundExeLower();
            if (exe == L"wechat.exe" || exe == L"weixin.exe" || exe == L"wxwork.exe" ||
                exe == L"qq.exe" || exe == L"qqnt.exe" || exe == L"tim.exe") {
                setCaptureHidden(true);
                DwmFlush();
            }
        }
    }
    return CallNextHookEx(kbdHook_, code, wp, lp);
}

void Island::openSettingsTab(const std::string& key) {
    clearHint();
    navHover_ = -2;
    if (settings_) settings_->showTab(key);
}

static bool islandAutostartEnabled() {
    wchar_t buf[2048]{};
    DWORD sz = sizeof(buf), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"wisland",
                     RRF_RT_REG_SZ, &type, buf, &sz) != ERROR_SUCCESS)
        return false;
    return buf[0] != 0;
}

static void setIslandAutostart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        wchar_t exe[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
        RegSetValueExW(k, L"wisland", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"wisland");
    }
    RegCloseKey(k);
}

void Island::islandMenuAt() {
    if (!cfg_) return;
    POINT pt{};
    GetCursorPos(&pt);
    std::vector<StyledMenuItem> items;
    auto add = [&](const std::wstring& text, std::function<void()> fn, bool disabled = false) {
        StyledMenuItem it;
        it.text = text;
        it.disabled = disabled;
        it.action = std::move(fn);
        items.push_back(std::move(it));
    };
    auto addSub = [&](const std::wstring& text, std::vector<StyledMenuItem> sub) {
        StyledMenuItem it;
        it.text = text;
        it.submenu = std::move(sub);
        items.push_back(std::move(it));
    };
    auto sep = [&]() {
        StyledMenuItem it;
        it.separator = true;
        items.push_back(std::move(it));
    };
    add(L"打开设置…", [this]() { openSettingsTab("general"); });

    // 显示页面子菜单（主页固定显示，不列入）
    {
        std::vector<std::string> hidden;
        if (const js::Value* hv = cfg_->root.path("island.hidden_pages"))
            if (hv->type == js::Value::Type::Arr)
                for (const auto& it : hv->arr)
                    if (it.type == js::Value::Type::Str) hidden.push_back(it.str);
        std::vector<StyledMenuItem> sub;
        for (int i = 1; i < PAGE_COUNT; ++i) {
            std::string key = kPageKeys[i];
            bool on = std::find(hidden.begin(), hidden.end(), key) == hidden.end();
            StyledMenuItem it;
            it.text = (on ? L"✓  " : L"    ") + std::wstring(kPageTitles[i]);
            int pageIdx = i;
            it.action = [this, key, pageIdx, on]() {
                if (!cfg_) return;
                std::vector<std::string> hid;
                if (const js::Value* hv = cfg_->root.path("island.hidden_pages"))
                    if (hv->type == js::Value::Type::Arr)
                        for (const auto& v : hv->arr)
                            if (v.type == js::Value::Type::Str && v.str != key) hid.push_back(v.str);
                if (!on) hid.push_back(key);
                js::Value arr;
                arr.type = js::Value::Type::Arr;
                for (const auto& k : hid) arr.arr.push_back(js::Value::string(k));
                cfg_->root.set("island.hidden_pages", arr);
                cfg_->save();
                int oldPage = page_;
                buildNavOrder();
                if (page_ != oldPage) cancelPageInteractions();
                geomDirty_ = true;
                relayout();
                paint();
                (void)pageIdx;
            };
            sub.push_back(std::move(it));
        }
        addSub(L"显示页面", std::move(sub));
    }

    // 主题子菜单
    {
        static const struct { const char* key; const wchar_t* label; } kThemes[] = {
            {"auto", L"跟随背景自动"}, {"light", L"浅色毛玻璃"}, {"dark", L"深色毛玻璃"},
            {"rouge", L"胭脂撞色"},    {"sky", L"晴空渐变"},    {"custom", L"自定义"},
        };
        std::string cur = cfg_->root.strOr("island.theme", "dark");
        std::vector<StyledMenuItem> sub;
        for (const auto& th : kThemes) {
            StyledMenuItem it;
            it.text = (cur == th.key ? L"✓  " : L"    ") + std::wstring(th.label);
            std::string mode = th.key;
            it.action = [this, mode]() {
                if (!cfg_) return;
                cfg_->root.set("island.theme", js::Value::string(mode));
                cfg_->save();
                applyThemeFromConfig(*cfg_);
                if (settings_) settings_->applyTheme();
                geomDirty_ = true;
                paint();
            };
            sub.push_back(std::move(it));
        }
        addSub(L"主题", std::move(sub));
    }

    // 展开方式子菜单
    {
        const std::string curMode = expandModeStr();
        std::vector<StyledMenuItem> sub;
        auto addMode = [&](const char* key, const wchar_t* label) {
            StyledMenuItem it;
            it.text = (curMode == key ? L"✓  " : L"    ") + std::wstring(label);
            std::string m = key;
            it.action = [this, m]() { setExpandMode(m); };
            sub.push_back(std::move(it));
        };
        addMode("hover", L"悬停展开");
        addMode("always", L"常驻展开");
        addMode("never", L"长关");
        addSub(L"展开方式", std::move(sub));
    }

    add((edgeStripCfg_ ? L"✓  " : L"    ") + std::wstring(L"收起时显示极简细边"), [this]() {
        bool on = !edgeStripCfg_;
        if (cfg_) {
            cfg_->root.set("island.edge_strip", js::Value::boolean(on));
            cfg_->save();
        }
        reload({"island"});
    });
    add((clickThrough_ ? L"✓  " : L"    ") + std::wstring(L"可穿透"), [this]() {
        setPassthrough(!clickThrough_);
    });
    bool captureVisible = !cfgB("island.exclude_from_capture", false);
    add((captureVisible ? L"✓  " : L"    ") + std::wstring(L"参与截图"), [this, captureVisible]() {
        setCaptureVisible(!captureVisible);
    });
    bool autostart = islandAutostartEnabled();
    add((autostart ? L"✓  " : L"    ") + std::wstring(L"开机自启"),
        [autostart]() { setIslandAutostart(!autostart); });
    add(L"位置与停靠…", [this]() { openSettingsTab("position"); });
    add(L"Dock 栏设置…", [this]() { openSettingsTab("dock"); });
    sep();
    add(L"退出 灵动moss", [this]() { if (hwnd_) DestroyWindow(hwnd_); });
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}

namespace {
struct BackdropOut {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    float lum = 0.5f;
};

// 后台线程专用：把身后屏幕区域缩成 1/5 小图 → 盒式模糊 → 饱和度回补（对齐 glass.py 后台采样线程）
bool grabBackdropTiny(HWND hwnd, bool excludeSet, int px, int py, int pw, int ph, BackdropOut& out) {
    if (pw <= 0 || ph <= 0) return false;
    if (styledMenuCaptureBlocked()) return false;
    int tw = (std::max)(2, pw / 5), th = (std::max)(2, ph / 5);
    static HBITMAP capBmp = nullptr;
    static void* capBits = nullptr;
    static HDC capDc = nullptr;
    static int capW = 0, capH = 0;
    if (!capDc) capDc = CreateCompatibleDC(nullptr);
    if (capW != tw || capH != th) {
        if (capBmp) {
            DeleteObject(capBmp);
            capBmp = nullptr;
            capBits = nullptr;
        }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = tw;
        bi.bmiHeader.biHeight = -th;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        capBmp = CreateDIBSection(capDc, &bi, DIB_RGB_COLORS, &capBits, nullptr, 0);
        SelectObject(capDc, capBmp);
        capW = tw;
        capH = th;
    }
    // 自拍排除：等待 DWM 生效只在后台线程，主线程动画/渲染不再被 30ms 阻塞
    bool tmpEx = !excludeSet && hwnd;
    if (tmpEx) { SetWindowDisplayAffinity(hwnd, 0x00000011 /* WDA_EXCLUDEFROMCAPTURE */); Sleep(30); }
    if (styledMenuCaptureBlocked()) {
        if (tmpEx) SetWindowDisplayAffinity(hwnd, 0 /* WDA_NONE */);
        return false;
    }
    HDC screen = GetDC(nullptr);
    SetStretchBltMode(capDc, HALFTONE);
    SetBrushOrgEx(capDc, 0, 0, nullptr);
    BOOL ok = StretchBlt(capDc, 0, 0, tw, th, screen, px, py, pw, ph, SRCCOPY);
    ReleaseDC(nullptr, screen);
    if (tmpEx) SetWindowDisplayAffinity(hwnd, 0 /* WDA_NONE */);
    if (!ok || !capBits) return false;

    std::vector<uint8_t> sml((size_t)tw * th * 4, 0);
    memcpy(sml.data(), capBits, (size_t)tw * th * 4);
    for (int i = 0; i < tw * th; ++i) sml[(size_t)i * 4 + 3] = 255;

    int rad = 3 + (((std::min)(tw, th) >= 42) ? 1 : 0);
    std::vector<uint8_t> tmp(sml.size());
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < th; ++y) {
            const uint8_t* row = &sml[(size_t)y * tw * 4];
            uint8_t* dst = &tmp[(size_t)y * tw * 4];
            for (int x = 0; x < tw; ++x) {
                int x0 = (std::max)(0, x - rad), x1 = (std::min)(tw - 1, x + rad);
                int sr = 0, sg = 0, sb = 0;
                for (int xx = x0; xx <= x1; ++xx) {
                    const uint8_t* p = row + (size_t)xx * 4;
                    sb += p[0]; sg += p[1]; sr += p[2];
                }
                int n = x1 - x0 + 1;
                dst[x * 4 + 0] = (uint8_t)((sb + n / 2) / n);
                dst[x * 4 + 1] = (uint8_t)((sg + n / 2) / n);
                dst[x * 4 + 2] = (uint8_t)((sr + n / 2) / n);
                dst[x * 4 + 3] = 255;
            }
        }
        for (int x = 0; x < tw; ++x) {
            for (int y = 0; y < th; ++y) {
                int y0 = (std::max)(0, y - rad), y1 = (std::min)(th - 1, y + rad);
                int sr = 0, sg = 0, sb = 0;
                for (int yy = y0; yy <= y1; ++yy) {
                    const uint8_t* p = &tmp[((size_t)yy * tw + x) * 4];
                    sb += p[0]; sg += p[1]; sr += p[2];
                }
                int n = y1 - y0 + 1;
                uint8_t* d = &sml[((size_t)y * tw + x) * 4];
                d[0] = (uint8_t)((sb + n / 2) / n);
                d[1] = (uint8_t)((sg + n / 2) / n);
                d[2] = (uint8_t)((sr + n / 2) / n);
                d[3] = 255;
            }
        }
    }
    const float K = 1.38f;
    for (int i = 0; i < tw * th; ++i) {
        uint8_t* p = &sml[(size_t)i * 4];
        float b = p[0], g = p[1], r = p[2];
        float gray = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        r = clampf(gray + (r - gray) * K, 0.0f, 255.0f);
        g = clampf(gray + (g - gray) * K, 0.0f, 255.0f);
        b = clampf(gray + (b - gray) * K, 0.0f, 255.0f);
        p[0] = (uint8_t)(b + 0.5f);
        p[1] = (uint8_t)(g + 0.5f);
        p[2] = (uint8_t)(r + 0.5f);
    }
    double sum = 0;
    const size_t n = (size_t)tw * th;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = &sml[i * 4];
        sum += 0.0722 * p[0] + 0.7152 * p[1] + 0.2126 * p[2];
    }
    out.lum = (float)(n ? sum / n / 255.0 : 0.5);
    out.w = tw;
    out.h = th;
    out.px = std::move(sml);
    return true;
}
}  // namespace

void Island::requestBackdrop(int px, int py, int pw, int ph, float dx, float dy, float dw, float dh) {
    if (!bgRun_) return;
    {
        std::lock_guard<std::mutex> lk(bgMtx_);
        bgReqX_ = px; bgReqY_ = py; bgReqW_ = pw; bgReqH_ = ph;
        bgReqDx_ = dx; bgReqDy_ = dy; bgReqDw_ = dw; bgReqDh_ = dh;
        bgHasReq_ = true;
    }
    bgCv_.notify_one();
}

void Island::backdropLoop() {
    using namespace std::chrono;
    auto last = steady_clock::now() - milliseconds(1000);
    for (;;) {
        int rx = 0, ry = 0, rw = 0, rh = 0;
        float rdx = 0, rdy = 0, rdw = 900, rdh = 680;
        {
            std::unique_lock<std::mutex> lk(bgMtx_);
            bgCv_.wait(lk, [&] { return !bgRun_ || (bgHasReq_ && !bgBusy_); });
            if (!bgRun_) break;
            rx = bgReqX_; ry = bgReqY_; rw = bgReqW_; rh = bgReqH_;
            rdx = bgReqDx_; rdy = bgReqDy_; rdw = bgReqDw_; rdh = bgReqDh_;
            bgHasReq_ = false;
            bgBusy_ = true;
        }
        // 对齐 glass.py：两次截图之间至少隔 1/45s，避免拖动/缩放动画期间占满 CPU
        long long gapMs = duration_cast<milliseconds>(steady_clock::now() - last).count();
        if (gapMs < 22) std::this_thread::sleep_for(milliseconds(22 - gapMs));
        last = steady_clock::now();
        BackdropOut out;
        bool ok = grabBackdropTiny(hwnd_, excludeSet_.load(), rx, ry, rw, rh, out);
        {
            std::lock_guard<std::mutex> lk(bgMtx_);
            bgBusy_ = false;
            if (ok) {
                bgRes_ = std::move(out.px);
                bgResW_ = out.w; bgResH_ = out.h; bgResLum_ = out.lum;
                bgResDx_ = rdx; bgResDy_ = rdy; bgResDw_ = rdw; bgResDh_ = rdh;
                bgHasRes_ = true;
            }
        }
        if (ok && hwnd_) PostMessageW(hwnd_, WM_APP + 130, 0, 0);
    }
}

void Island::applyBackdropResult() {
    bool got = false;
    {
        std::lock_guard<std::mutex> lk(bgMtx_);
        if (bgHasRes_) {
            blur_ = std::move(bgRes_);
            blurW_ = bgResW_; blurH_ = bgResH_;
            bgLum_ = bgResLum_;
            bgDstX_ = bgResDx_; bgDstY_ = bgResDy_; bgDstW_ = bgResDw_; bgDstH_ = bgResDh_;
            bgHasRes_ = false;
            ++blurVer_;
            got = true;
        }
    }
    if (!got) return;
    theme().feedLuminance(bgLum_);
    // 对齐原版 _on_backdrop：新背景只触发一帧重绘；静态兜底按 blur_fps 节流（默认 8fps），
    // 动画/滚动期间由 tick 的固定帧节拍在下一次重绘时消费新底图，这里不再插入额外帧，
    // 避免背景刷新（异步、非整拍）把滚动/动画节奏打乱成一顿一顿。
    double fps = clampf((float)cfgD("island.blur_fps", 8.0), 1.0f, 30.0f);
    double nowT = nowSeconds();
    bool loopDriving = lastSchedFrameAt_ > 0.0 && nowT - lastSchedFrameAt_ < 0.12;
    if (!loopDriving && nowT - lastPaint_ >= 1.0 / (fps + 0.5)) {
        if (hwnd_ && IsWindowVisible(hwnd_)) paint();
    }
}
static int weatherKind(int c);
static void drawWeatherIcon(Gfx& g, int code, bool day, float cx, float cy, float s, Color c);
static void iconSpeaker(Gfx& g, float x, float y, float s, Color c);
static void iconGlobe(Gfx& g, float x, float y, float s, Color c);

void Island::drawBatteryRing(float x, float y, float size, int pct, int glyph, float a, bool charging) {
    // 紧凑圆形电量环（对齐原版 compact.draw_battery_ring）：中心图标 + 外圈进度弧
    pct = (std::max)(0, (std::min)(100, pct));
    float cx = x + size / 2.0f, cy = y + size / 2.0f, r = size / 2.0f - 1.5f;
    gfx_.strokeCircle(cx, cy, r, 2.0f, theme().track_c(a));
    if (pct > 0) {
        Color col;
        if (charging) col = theme().sem("ok", a);
        else if (pct <= 20) col = theme().sem("danger", a);
        else if (pct <= 50) col = theme().sem("warn", a);
        else col = theme().sem("ok", a);
        gfx_.ring(cx, cy, r, 2.0f, pct / 100.0f, col);
    }
    Color ic = theme().text(0.92f * a);
    // 对齐原版 compact.draw_battery_ring：中心直接画 Fluent 图标（电池/耳机/鼠标/键盘/手柄/蓝牙）
    const wchar_t* gl = L"\uE702";   // 通用无线设备 → BT
    if (glyph == 0) gl = L"\uE83F";        // BATTERY
    else if (glyph == 2) gl = L"\uE7F6";   // HEADSET
    else if (glyph == 3) gl = L"\uE962";   // MOUSE
    else if (glyph == 4) gl = L"\uE765";   // KEYBOARD
    else if (glyph == 5) gl = L"\uE7FC";   // GAME
    gfx_.icon(gl, cx, cy, (std::max)(8.0f, std::round(size * 0.44f)), ic);
    if (charging) {
        float rr = (std::max)(3.6f, size * 0.19f);
        float ccx = x + size - rr - 0.2f, ccy = y + rr + 0.2f;
        gfx_.fillCircle(ccx, ccy, rr, theme().sem("ok", a));
        gfx_.icon(L"\uE945", ccx, ccy, (std::max)(6.0f, std::round(size * 0.30f)), white(0.92f * a));   // BOLT
    }
}

// 左右停靠的竖向收起胶囊（对齐原版 compact.py _paint_idle_vertical / _paint_media_vertical / _paint_pet 竖向分支）
void Island::drawCapVertical(float left, float top, float w, float h, float a, const SYSTEMTIME& stm) {
    float cx = left + w / 2.0f;
    if (capView_ == 1) {
        // 小形象：居中；被按住时整颗随岛压扁、朝没被按的一侧偏移，两眼外扩并向外倾斜（对齐原版 _paint_pet 竖向分支）
        bool hasBadges = notifyCounts_.qq > 0 || notifyCounts_.wechat > 0 || notifyCounts_.mail > 0;
        float pcy = top + h / 2.0f - (hasBadges ? 7.0f : 0.0f);
        POINT cur{};
        GetCursorPos(&cur);
        float lookX = (float)cur.x / dpi_ - (ox_ + cx);
        float lookY = (float)cur.y / dpi_ - (oy_ + pcy);
        bool isNear = std::fabs(lookX) < 11 * 2 * 0.72f + 24 && std::fabs(lookY) < 8 * 2 * 0.72f + 24;
        float pkAmt = (mode_ == 0 && !expanded_) ? clampf(poke_.x, -0.5f, 1.2f) : 0.0f;
        float amount = clampf(pkAmt, 0.0f, 1.2f);
        float rel = 0.0f;
        if (pkAmt > 0.005f) {
            float cu = top + h / 2.0f + oy_, half = (std::max)(1.0f, h / 2.0f);
            rel = clampf((pokeSmY_ - cu) / half, -1.0f, 1.0f);
        }
        float sideW = std::fabs(rel);
        float lean = -rel * (std::min)(1.0f, amount * 1.6f);
        petCap_.setSpreadTilt(amount * (1.0f - sideW) * 9.0f, amount * (1.0f - sideW) * 14.0f);
        float sx = 1.0f - 0.16f * pkAmt, sy = 1.0f + 0.05f * pkAmt;
        bool xf = std::fabs(lean) > 0.002f || std::fabs(pkAmt) > 0.003f;
        if (xf) {
            D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Translation(-cx, -pcy) *
                                  D2D1::Matrix3x2F::Translation(0.0f, lean * 14.0f) *
                                  D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(cx, pcy);
            gfx_.xform(m);
        }
        petCap_.draw(gfx_, cx, pcy - 1.0f, 0.72f, a, lookX, lookY, isNear);
        if (xf) gfx_.xformReset();
        drawNotifyBadgesVertical(cx, top + h - 10.0f, a);
        return;
    }
    if (capView_ == 2) {
        // 竖向音乐：封面 26 → 律动条（仅标题存在时）→ 播放/暂停键，全部居中
        bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
        float y = top + 8.0f;
        float crx = cx - 13.0f;
        if (mediaCover_) {
            gfx_.pushRoundedClip(crx, y, 26, 26, 7);
            gfx_.drawBitmap(mediaCover_, crx, y, 26, 26, a);
            gfx_.popRoundedClip();
        } else {
            gfx_.fillRounded(crx, y, 26, 26, 7, theme().card(1.4f * a));
            gfx_.icon(L"\uE8D6", cx, y + 13.0f, 13.0f, theme().text(0.8f * a));
        }
        y += 32.0f;
        if (hasTitle) {
            // 竖向音乐：律动条跟随系统输出峰值（pk = clamp(平滑峰值 * 1.6, 0, 1)）
            double tt2 = GetTickCount64() / 1000.0;
            float bx = cx - 10.0f;
            float pk = clampf(audioPeakSm_ * 1.6f, 0.0f, 1.0f);
            for (int i = 0; i < 4; ++i) {
                double sv = std::sin(tt2 * (7.3 + i * 2.1) + i * 1.7);
                float target = 0.2f + pk * (0.55f + 0.45f * (float)(sv * sv));
                capBars_[i] += (target - capBars_[i]) * 0.35f;
                float bh2 = 3.0f + 11.0f * capBars_[i];
                gfx_.fillRounded(bx + i * 5.5f, y + 7.0f - bh2 / 2.0f, 3.0f, bh2, 1.5f, theme().text(0.85f * a));
            }
            y += 18.0f;
        }
        float pCy = y + 13.0f;
        if (mediaHoverCap_ > 0.01f) gfx_.fillCircle(cx, pCy, ui::kIconBtnR, theme().hover_c(a * mediaHoverCap_));
        if (mediaSt_.playing) {
            gfx_.fillRounded(cx - 4.6f, pCy - 6.5f, 3.2f, 13.0f, 1.2f, theme().text(a));
            gfx_.fillRounded(cx + 1.4f, pCy - 6.5f, 3.2f, 13.0f, 1.2f, theme().text(a));
        } else {
            std::vector<D2D1_POINT_2F> tri;
            tri.push_back(D2D1::Point2F(cx - 3.5f, pCy - 6.5f));
            tri.push_back(D2D1::Point2F(cx + 6.5f, pCy));
            tri.push_back(D2D1::Point2F(cx - 3.5f, pCy + 6.5f));
            gfx_.fillPolygon(tri, theme().text(a));
        }
        drawNotifyBadgesVertical(cx, top + h - 9.0f, a);
        return;
    }
    // 竖向信息视图：时间上下两行 → 日期 → 天气 → 无线设备电量 → 电脑电量 → 番茄钟 → CPU/内存
    IdleInfo it = idleInfo();
    float y = top + 8.0f;
    if (it.time) {
        wchar_t hh[8], mm[8], ds[16];
        swprintf(hh, 8, L"%02d", stm.wHour);
        swprintf(mm, 8, L"%02d", stm.wMinute);
        gfx_.text(hh, left, y, w, 16.0f, 13.5f, 700, theme().text(a), 1, 1);
        gfx_.text(mm, left, y + 15.0f, w, 16.0f, 13.5f, 700, theme().text(a), 1, 1);
        y += 36.0f;
        if (it.date) {
            swprintf(ds, 16, L"%02d/%02d", stm.wMonth, stm.wDay);
            gfx_.text(ds, left, y, w, 12.0f, 9.5f, 500, theme().text2(a), 1, 1);
            y += 14.0f;
        }
    }
    if (it.weather) {
        drawWeatherIcon(gfx_, it.code, it.isDay, cx, y + 9.0f, 14.0f, theme().text(0.92f * a));
        wchar_t tb[16];
        swprintf(tb, 16, L"%.0f°", it.temp);
        gfx_.text(tb, left, y + 18.0f, w, 14.0f, 11.0f, 500, theme().text2(a), 1, 1);
        y += 36.0f;
    }
    for (const auto& dv : it.devs) {
        drawBatteryRing(cx - 10.0f, y, 20.0f, dv.pct, dv.glyph, a, dv.charging);
        wchar_t db[16];
        swprintf(db, 16, L"%d%%", dv.pct);
        gfx_.text(db, left, y + 21.0f, w, 13.0f, 10.0f, 600, theme().text2(a), 1, 1);
        y += 36.0f;
    }
    if (it.pc) {
        drawBatteryRing(cx - 10.0f, y, 20.0f, it.pcPct, 0, a, it.pcCharging);
        wchar_t pb[16];
        swprintf(pb, 16, L"%d%%", it.pcPct);
        gfx_.text(pb, left, y + 21.0f, w, 13.0f, 10.0f, 600, theme().text2(a), 1, 1);
        y += 36.0f;
    }
    if (it.pomo) {
        float r = 6.5f, pcy2 = y + 8.0f;
        gfx_.fillEllipse(cx, pcy2 + r * 0.1f, r, r * 0.88f, theme().sem("danger", a));
        Color leaf = theme().sem("ok", a);
        gfx_.fillEllipse(cx, pcy2 - r * 0.95f, r * 0.44f, r * 0.21f, leaf);
        gfx_.fillEllipse(cx - r * 0.48f, pcy2 - r * 0.66f, r * 0.30f, r * 0.17f, leaf);
        gfx_.fillEllipse(cx + r * 0.48f, pcy2 - r * 0.66f, r * 0.30f, r * 0.17f, leaf);
        wchar_t mb[16];
        swprintf(mb, 16, L"%02d:%02d", it.pomoSec / 60, it.pomoSec % 60);
        Color mc = it.pomoPhase == 1 ? theme().sem("danger", a) : theme().sem("ok", a);
        gfx_.text(mb, left, y + 19.0f, w, 13.0f, 10.0f, 600, mc, 1, 1);
        y += 36.0f;
    }
    if (it.perf) {
        wchar_t cb[32];
        swprintf(cb, 32, L"CPU %.0f%%", it.cpuPct);
        gfx_.text(cb, left, y, w, 15.0f, 10.5f, 600, theme().text(a), 1, 1);
        swprintf(cb, 32, L"内存 %.0f%%", it.memPct);
        gfx_.text(cb, left, y + 16.0f, w, 14.0f, 10.5f, 600, theme().text2(a), 1, 1);
        y += 36.0f;
    }
    if (it.camera) {
        // 摄像头隐私标识：文字提示期显示文字，过期后只留圆形警示图标
        std::wstring lab = cameraLabel();
        if (!lab.empty()) {
            gfx_.text(lab, left + 2.0f, y + 4.0f, w - 4.0f, 28.0f, 9.5f, 500, theme().text(0.94f * a), 1, 1);
        } else {
            drawCameraMark(cx, y + 10.0f, a, 10.0f);
        }
        y += 36.0f;
    }
    drawNotifyBadgesVertical(cx, top + h - 10.0f, a);
}

// 活动提示文本超长省略（原版 QFontMetrics.elidedText）
static std::wstring actEllipsis(Gfx& g, const std::wstring& s, float maxW, float px, int weight) {
    if (maxW <= 0.0f || g.textWidth(s, px, weight) <= maxW) return s;
    std::wstring e = s;
    while (!e.empty() && g.textWidth(e + L"…", px, weight) > maxW) e.pop_back();
    return e + L"…";
}

void Island::showActivity(int kind, const std::wstring& title, const std::wstring& sub,
                          double dur, float value, bool muted, const Color* color,
                          const wchar_t* glyph, bool notice) {
    // 对齐原版 compact.show_activity：普通通知受「通知临时覆盖」开关控制；操作反馈不受影响
    if (notice) {
        bool allow = cfg_ ? cfg_->root.boolOr("island.compact_notice_override", true) : true;
        if (!allow) return;
    }
    ULONGLONG ms = GetTickCount64();
    // 连续音量变化不重新播放入场动画（原版 update_activity 保留 start）
    bool sameVol = act_.active && act_.kind == 1 && kind == 1;
    if (!sameVol) act_.start = ms;
    act_.active = true;
    act_.kind = kind;
    act_.glyph = glyph ? glyph : L"";
    act_.title = title;
    act_.sub = sub;
    act_.until = ms + (ULONGLONG)(dur * 1000.0);
    act_.value = value;
    act_.muted = muted;
    if (color) { act_.hasColor = true; act_.color = *color; }
    else act_.hasColor = false;
    act_.wasNotice = notice;
    act_.copyCode.clear();
    geomDirty_ = true;
    if (!expanded_) compactA_.to(1.0f, 200, 1.0f);
}

void Island::pollVolume() {
    if (!audio_.ok()) { lastVol_ = -1.0f; return; }
    float v = audio_.volume();
    bool m = audio_.muted();
    if (lastVol_ >= 0.0f && !expanded_ &&
        (std::fabs(v - lastVol_) > 0.005f || m != lastMuted_)) {
        showActivity(1, L"", L"", 1.8, v, m);
    }
    lastVol_ = v;
    lastMuted_ = m;
}

void Island::drawActivity(float x, float y, float w, float h, float a) {
    const float cy = y + h / 2.0f;
    const float d = 26.0f;
    const float cx = x + 9.0f + d / 2.0f;
    Color ic = theme().text(a);
    if (act_.hasColor) {
        Color cc = act_.color;
        cc.a = a;
        gfx_.fillCircle(cx, cy, d / 2.0f, cc);
        ic = white(a);
    }
    // 左侧图标
    if (!act_.glyph.empty()) {
        // 原版 compact._paint_activity：有底色圆时 13px，无底色时 16px，Segoe Fluent 码位居中
        gfx_.icon(act_.glyph, cx, cy, act_.hasColor ? 13.0f : 16.0f, ic);
    } else if (act_.kind == 1) {
        // 原版 app.py：静音 G.MUTE(E74F)，否则 G.VOLUME(E767)，无底色 16px
        gfx_.icon(act_.muted ? L"\uE74F" : L"\uE767", cx, cy, 16.0f, ic);
    } else if (act_.kind == 2) {
        iconGlobe(gfx_, cx, cy, 13.0f, ic);
    } else if (act_.kind == 3) {
        std::vector<D2D1_POINT_2F> ck = {D2D1::Point2F(cx - 5.0f, cy + 0.2f),
                                          D2D1::Point2F(cx - 1.4f, cy + 3.8f),
                                          D2D1::Point2F(cx + 5.4f, cy - 3.6f)};
        gfx_.strokePath(ck, 2.0f, ic);
    } else if (act_.kind == 4) {
        gfx_.strokeRounded(cx - 6.0f, cy - 4.6f, 12.0f, 9.0f, 3.0f, 1.5f, ic);
        std::vector<D2D1_POINT_2F> tail = {D2D1::Point2F(cx - 2.0f, cy + 4.2f),
                                          D2D1::Point2F(cx - 3.4f, cy + 7.0f),
                                          D2D1::Point2F(cx + 1.2f, cy + 4.4f)};
        gfx_.fillPolygon(tail, ic);
    } else if (act_.kind == 5) {
        drawCamIcon(gfx_, cx, cy + 0.2f, 13.0f, ic);
    } else if (act_.kind == 6) {
        // 邮件：信封
        gfx_.strokeRounded(cx - 6.6f, cy - 4.4f, 13.2f, 8.8f, 1.8f, 1.4f, ic);
        gfx_.strokePath({{cx - 6.2f, cy - 3.4f}, {cx, cy + 1.2f}, {cx + 6.2f, cy - 3.4f}}, 1.4f, ic);
    } else if (act_.kind == 7 || act_.kind == 8) {
        // QQ / 微信：聊天气泡（微信画双气泡）
        gfx_.strokeRounded(cx - 6.4f, cy - 5.6f, 12.8f, 9.6f, 3.2f, 1.4f, ic);
        gfx_.fillPolygon({{cx - 3.4f, cy + 3.8f}, {cx - 2.0f, cy + 6.8f}, {cx + 1.0f, cy + 3.9f}}, ic);
        if (act_.kind == 7) {
            gfx_.fillCircle(cx - 3.0f, cy - 0.8f, 1.0f, ic);
            gfx_.fillCircle(cx, cy - 0.8f, 1.0f, ic);
            gfx_.fillCircle(cx + 3.0f, cy - 0.8f, 1.0f, ic);
        } else {
            gfx_.fillCircle(cx - 2.6f, cy - 0.8f, 1.0f, ic);
            gfx_.fillCircle(cx + 2.6f, cy - 0.8f, 1.0f, ic);
        }
    } else {
        gfx_.strokeCircle(cx, cy, 6.2f, 1.5f, ic);
        gfx_.fillCircle(cx, cy - 2.6f, 1.1f, ic);
        gfx_.fillRounded(cx - 0.7f, cy - 0.6f, 1.4f, 4.0f, 0.7f, ic);
    }

    const float tx = x + 9.0f + d + 10.0f;
    if (act_.kind == 1) {
        // 音量条（对齐原版 _paint_activity volume 分支）
        float enterK = clampf((GetTickCount64() - act_.start) / 350.0f, 0.0f, 1.0f);
        float enter = 1.0f - (1.0f - enterK) * (1.0f - enterK);
        float bw = x + w - 52.0f - tx;
        gfx_.fillRounded(tx, cy - 3.0f, bw, 6.0f, 3.0f, theme().track_c(a));
        float v = clampf(act_.value, 0.0f, 1.0f);
        gfx_.fillRounded(tx, cy - 3.0f, (std::max)(6.0f, bw * v * enter), 6.0f, 3.0f,
                         theme().text(a));
        std::wstring pct = act_.muted ? L"静音" : std::to_wstring((int)std::lround(v * 100.0f));
        gfx_.text(pct, x + w - 48.0f, y, 34.0f, h, 12.5f, 600, theme().text(a), 2, 1);
        return;
    }

    // 标题 + 副标题
    float avail = x + w - 14.0f - tx;
    std::wstring title = actEllipsis(gfx_, act_.title, avail, 13.0f, 600);
    float tw = gfx_.textWidth(title, 13.0f, 600);
    gfx_.text(title, tx, y, (std::min)(tw + 2.0f, avail), h, 13.0f, 600, theme().text(a), 0, 1);
    if (!act_.sub.empty() && tw + 10.0f < avail) {
        std::wstring sub = actEllipsis(gfx_, act_.sub, avail - tw - 10.0f, 12.0f, 400);
        gfx_.text(sub, tx + tw + 10.0f, y, avail - tw - 10.0f, h, 12.0f, 400,
                  theme().text2(a), 0, 1);
    }
}

void Island::paint() {
    if (chromeBmp_ && (chromeBmpW_ != winW_ || chromeBmpH_ != winH_ || chromeBmpDpi_ != dpi_)) {
        chromeBmp_->Release();
        chromeBmp_ = nullptr;
        chromeKey_ = 0;
    }
    if (!gfx_.beginFrame(winW_, winH_, dpi_)) return;
    ID2D1Factory* fac = gfx_.d2d;
    if (!fac) return;
    double now = nowSeconds();
    float tt = (float)(now - t0_);
    bool strip = edgeStripCfg_ && mode_ == 0 && !expanded_;

    // 本体（窗口局部 DIP）
    float lx = bodyCx_ - ox_ - bodyW_ / 2.0f;
    float ly = bodyCy_ - oy_ - bodyH_ / 2.0f;
    float w = bodyW_, h = bodyH_;

    // ---- 形状参数（对齐原版 _update_geometry）----
    float st = shapeT();
    bool big = expanded_ || h > 60.0f;
    float cap = lerpf(big ? 26.0f : 30.0f, big ? 13.0f : 7.5f, st);
    float fillet = lerpf(FILLET_D, expanded_ ? 9.0f : 6.5f, st);
    if (mode_ == 0) fillet *= 1.0f + 0.07f * std::sin(tt * 1.7f);  // 圆角呼吸
    fillet += (std::min)(12.0f, (std::fabs(sw_.v) + std::fabs(sh_.v)) * 0.012f);

    float baseR = (std::min)(cap, (std::min)(h, w) / 2.0f);
    float radii[4] = {baseR, baseR, baseR, baseR};

    float speed = std::hypot(velX_, velY_);
    bool waveOn = (mode_ == 0 && !expanded_ && !strip && capView_ == 2 && mediaSt_.has && mediaSt_.playing &&
                   !mediaSt_.title.empty());
    // 液桥律动幅度跟随系统输出峰值：pk = clamp(瞬时峰值 * 1.5, 0, 1)（对齐原版 playing_wave）
    float wavePk = waveOn ? clampf(audioPeakRaw_ * 1.5f, 0.0f, 1.0f) : 0.0f;
    float pk = clampf(poke_.x, -0.6f, 1.2f);
    bool poking = (mode_ == 0 && !expanded_ && !strip && std::fabs(pk) > 0.002f);

    bool anchoredFit = (mode_ == 0 && neckEdge_ == edge_ && st > 0.6f && !strip &&
                        gapToEdge(edge_, bodyCx_, bodyCy_, w, h) <= 0.5f);

    // 液桥（neck）：贴边的凹圆角插值 + 沙漏形液桥
    ID2D1PathGeometry* neckGeo = nullptr;
    float cornerR = baseR;
    if (neckEdge_ >= 0 && !strip && neckS_.x > 0.01f) {
        int ne = neckEdge_;
        bool horiz = ne == EDGE_TOP || ne == EDGE_BOTTOM;
        float gapN = gapToEdge(ne, bodyCx_, bodyCy_, w, h);
        float tt01 = clampf(gapN / BREAK_D, 0.0f, 1.0f);
        cornerR = baseR * smoothf(tt01 * 1.8f);
        cornerR = lerpf(baseR, cornerR, neckS_.x);
        bool ec[4];
        edgeCorners(ne, ec);
        for (int i = 0; i < 4; ++i) radii[i] = ec[i] ? cornerR : baseR;
        float lineL = lineFor(ne) - (horiz ? oy_ : ox_);
        float alongC = horiz ? (lx + w / 2.0f) : (ly + h / 2.0f);
        float length = horiz ? w : h;
        if (!anchoredFit)
            neckGeo = makeNeckPath(fac, ne, lineL, alongC, length, gapN, tt01, neckS_.x, fillet, cornerR);
    }

    // 本体：静止用圆角矩形；拖动（速度拖尾）/ 音乐律动 / 悬停按压 用形变多边形
    ID2D1PathGeometry* bodyGeo = nullptr;
    bool deformOn = (speed > 2600.0f * 0.004f) || wavePk > 0.001f || poking;
    if (deformOn) {
        auto pts = bodyPoints(lx, ly, w, h, radii, 4.0f);
        std::vector<Pt> loc;
        loc.reserve(pts.size());
        for (const Pt& p : pts) loc.push_back(Pt{p.x - lx, p.y - ly});
        float halfExt = (std::max)(w, h) / 2.0f;
        loc = deformPts(loc, w / 2.0f, h / 2.0f, velX_, velY_, halfExt, wavePk, (wavePk > 0.001f) ? edge_ : -1,
                        (double)tt);
        if (poking) {
            bool horiz = edge_ == EDGE_TOP || edge_ == EDGE_BOTTOM;
            float amp = pk * 8.0f;
            float u0 = horiz ? (pokeSmX_ - ox_ - lx) : (pokeSmY_ - oy_ - ly);
            float sig = (std::max)(24.0f, (horiz ? w : h) * 0.42f);
            float depth = horiz ? h : w;
            float nearLine = (edge_ == EDGE_TOP || edge_ == EDGE_LEFT) ? 0.0f : depth;
            pokePts(loc, amp, edge_, u0, sig, nearLine, depth);
        }
        for (Pt& p : loc) {
            p.x += lx;
            p.y += ly;
        }
        bodyGeo = makePolyPath(fac, loc);
    } else {
        bodyGeo = makeBodyPath(fac, lx, ly, w, h, radii);
    }

    // 合成最终外轮廓（并集）
    ID2D1PathGeometry* path = nullptr;
    if (anchoredFit) {
        path = makeAnchoredPath(fac, lx, ly, w, h, edge_, fillet, baseR);
        if (bodyGeo) { bodyGeo->Release(); bodyGeo = nullptr; }
        if (neckGeo) { neckGeo->Release(); neckGeo = nullptr; }
    } else if (neckGeo) {
        if (bodyGeo) {
            path = geoUnion(fac, bodyGeo, neckGeo);
            bodyGeo->Release();
            neckGeo->Release();
            bodyGeo = neckGeo = nullptr;
        }
    } else {
        path = bodyGeo;
        bodyGeo = nullptr;
    }
    // 拉断的液桥残留：小水滴慢慢缩回边缘
    for (const Drip& d : drips_) {
        if (d.r.x <= 0.4f) continue;
        bool horiz = d.edge == EDGE_TOP || d.edge == EDGE_BOTTOM;
        float lineL = d.line - (horiz ? oy_ : ox_);
        float cL = d.c - (horiz ? ox_ : oy_);
        ID2D1PathGeometry* dg = makeDripPath(fac, d.edge, lineL, cL, d.r.x);
        if (!dg) continue;
        if (!path) {
            path = dg;
        } else {
            ID2D1PathGeometry* u = geoUnion(fac, path, dg);
            dg->Release();
            path->Release();
            path = u;
        }
    }
    if (!path) {
        gfx_.endFrame();
        return;
    }

    // 极简细边完全收拢时（对齐原版）：只画毛玻璃底 + 轮廓/高光，不画阴影、流光与内容
    bool stripThin = strip && (std::min)(w, h) <= STRIP_DEPTH_D + 0.6f;

    // 全局玻璃透明度 ga（skin.glass_alpha，对齐原版 _paint_shadow/_paint_rest/_fill_glass）：
    // 0% 时完全不画阴影、底色、毛玻璃、色调、光泽、描边与流光，只保留内容
    const float ga = theme().glassAlpha();

    // 展开态玻璃层拆分缓存：阴影 + 主题色调 + 光泽 + 轮廓烘焙为「透明叠加层」缓存位图，
    // 毛玻璃底图每帧单独实时铺底。这样背景按 blur_fps 刷新时无需重画整套玻璃，静态展开 + 动态毛玻璃也能保持低 CPU。
    bool canCache = expanded_ && mode_ == 0 && !strip && !stripThin && ga > 0.002f && !blur_.empty() &&
                    cfgB("island.glass_enabled", true) && drips_.empty() && neckS_.rest() && gap_.rest() &&
                    sw_.rest() && sh_.rest() && contentA_.rest();
    unsigned long long ckey = 1469598103934665603ULL;
    if (canCache) {
        auto mixI = [&](unsigned long long v) { ckey ^= v; ckey *= 1099511628211ULL; };
        auto mixF = [&](float v) { mixI((unsigned long long)(long long)llround((double)v * 100.0)); };
        mixI((unsigned long long)winW_); mixI((unsigned long long)winH_); mixF(dpi_);
        mixF(lx); mixF(ly); mixF(w); mixF(h); mixI((unsigned long long)(edge_ & 7));
        mixF(st); mixF(shapeMix_.x); mixF(neckS_.x); mixF(gap_.x);
        const Palette& pe = theme().p;
        mixI(pe.dark ? 1 : 2); mixI(pe.has_tint2 ? 1 : 2);
        mixF(pe.tint.r); mixF(pe.tint.g); mixF(pe.tint.b); mixF(pe.tint.a);
        mixF(pe.tint2.r); mixF(pe.tint2.g); mixF(pe.tint2.b); mixF(pe.tint2.a);
        mixF(ga);
        mixI((unsigned long long)std::hash<std::string>{}(theme().name));
        mixI((unsigned long long)std::hash<std::string>{}(theme().semName));
    }
    bool chromeHit = canCache && chromeBmp_ && chromeKey_ == ckey;
    auto drawShadowL = [&]() {
        // 阴影：三层描边（对齐原版 _paint_shadow，乘 ga）
        if (!stripThin && ga > 0.002f) {
            gfx_.xform(D2D1::Matrix3x2F::Translation(0.0f, 1.5f));
            for (int k = 0; k < 3; ++k) {
                float swd = (k == 0 ? 14.0f : (k == 1 ? 8.0f : 4.0f));
                float a = (k == 0 ? 5.0f : (k == 1 ? 9.0f : 14.0f)) / 255.0f * ga;
                gfx_.strokeGeo(path, swd, rgba(0x000000, a));
            }
            gfx_.xformReset();
        }
    };
    auto drawGlassBgL = [&]() {
        // 毛玻璃底（对齐原版 0.5.2 _fill_glass）：开启且已有采样 → 铺模糊小图；
        // 关闭毛玻璃或首帧尚未采样 → 轻量半透明底（仍能透出桌面，不再铺不透明灰块）
        bool glassOn = cfgB("island.glass_enabled", true);
        if (!glassOn) {
            if (!blur_.empty() || bgBmp_) {
                blur_.clear();
                blurW_ = blurH_ = 0;
                bgLum_ = 0.5f;
                ++blurVer_;
                if (bgBmp_) {
                    bgBmp_->Release();
                    bgBmp_ = nullptr;
                }
            }
        }
        if (ga <= 0.002f) {
            // 玻璃透明度 0%：不铺任何底色/毛玻璃/光泽/描边
        } else if (glassOn && !blur_.empty()) {
            if (!bgBmp_ || bgVer_ != blurVer_) {
                if (bgBmp_) { bgBmp_->Release(); bgBmp_ = nullptr; }
                bgBmp_ = gfx_.bitmapFromPixels(blur_.data(), blurW_, blurH_);
                bgVer_ = blurVer_;
            }
            if (bgBmp_) gfx_.fillGeoBitmap(path, bgBmp_, bgDstX_, bgDstY_, bgDstW_, bgDstH_, ga);
        } else {
            Color gs = theme().p.tint;
            float floorA = theme().dark ? 150.0f / 255.0f : 190.0f / 255.0f;
            gs.a = (std::min)(235.0f / 255.0f, (std::max)(gs.a, floorA)) * ga;
            gfx_.fillGeo(path, gs);
        }
    };
    auto drawGlassOverlayL = [&]() {
        if (ga <= 0.002f) return;
        // 玻璃：主题色调 + 顶部光泽（乘 ga）；渐变主题（sky / 自定义渐变）按原版 tint_brush 对角渐变
        if (theme().has_tint2()) {
            gfx_.fillGeoLinGrad(path, lx, ly, lx + w * 0.25f, ly + h, theme().tint_c(ga), theme().tint2_c(ga));
        } else {
            gfx_.fillGeo(path, theme().tint_c(ga));
        }
        Color g1 = white((theme().dark ? 14.0f / 255.0f : 26.0f / 255.0f) * ga);
        Color g2 = white(10.0f / 255.0f * ga);
        gfx_.fillGeoGrad(path, ly, ly + h, g1, 0.5f, white(0.0f), g2);
        // 轮廓：外描边 + 内高光
        gfx_.strokeGeo(path, 1.6f, theme().outline_c(ga));
        gfx_.strokeGeoGrad(path, ly, ly + h, theme().rim_top(ga), theme().rim_bottom(ga), 1.0f);
        // 常态：边缘流光（收起态，乘 ga）
        if (!expanded_ && !strip) {
            float ph = (float)(std::sin(tt * 0.55f) * 0.5 + 0.5);
            float fxp, fyp;
            if (edge_ == EDGE_LEFT || edge_ == EDGE_RIGHT) {
                fxp = (edge_ == EDGE_LEFT) ? (lx + w) : lx;
                fyp = ly + h * ph;
            } else {
                fxp = lx + w * ph;
                fyp = (edge_ == EDGE_BOTTOM) ? ly : (ly + h);
            }
            float rad = (std::max)(60.0f, w * 0.35f);
            gfx_.strokeGeoRadial(path, fxp, fyp, rad, white((theme().dark ? 55.0f : 80.0f) / 255.0f * ga), white(0.0f), 1.0f);
        }
        // 悬停柔光：跟着光标
        if (!expanded_ && !strip && hoverAnim_.x > 0.004f) {
            float hl = clampf(hoverAnim_.x, 0.0f, 1.0f);
            POINT cur{};
            GetCursorPos(&cur);
            float plx = (float)cur.x / dpi_ - ox_, ply = (float)cur.y / dpi_ - oy_;
            float ccx = lx + w / 2.0f, ccy = ly + h / 2.0f;
            float gx0 = ccx + (plx - ccx) * 0.5f, gy0 = ccy + (ply - ccy) * 0.5f;
            float rad = (std::max)(60.0f, w * 0.5f);
            gfx_.strokeGeoRadial(path, gx0, gy0, rad, white((theme().dark ? 58.0f : 80.0f) / 255.0f * hl * ga), white(0.0f),
                                 1.4f);
        }
    };

    if (canCache) {
        if (!chromeHit) {
            // 透明底上烘焙「阴影 + 色调 + 光泽 + 轮廓」叠加层
            drawShadowL();
            drawGlassOverlayL();
            std::vector<uint8_t> snap;
            if (gfx_.snapshotPixels(snap)) {
                if (chromeBmp_) { chromeBmp_->Release(); chromeBmp_ = nullptr; }
                chromeBmp_ = gfx_.bitmapFromPremulPixels(snap.data(), winW_, winH_);
                if (chromeBmp_) {
                    chromeKey_ = ckey;
                    chromeBmpW_ = winW_; chromeBmpH_ = winH_; chromeBmpDpi_ = dpi_;
                }
            }
            // 清空后按正确顺序合成：实时毛玻璃底 → 叠加层缓存
            gfx_.xformReset();
            if (gfx_.rt) gfx_.rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            chromeHit = chromeBmp_ != nullptr;
        }
        drawGlassBgL();
        if (chromeHit && chromeBmp_) {
            gfx_.drawBitmap(chromeBmp_, 0.0f, 0.0f, winW_ / dpi_, winH_ / dpi_, 1.0f);
        } else {
            drawShadowL();
            drawGlassOverlayL();
        }
    } else {
        drawShadowL();
        drawGlassBgL();
        // 极简细边：只保留毛玻璃底 + 细腻外线/顶高光，不叠主题色、不画流光与内容
        if (stripThin && ga > 0.002f) {
            gfx_.strokeGeo(path, 1.0f, theme().outline_c(ga));
            gfx_.strokeGeoGrad(path, ly, ly + h, theme().rim_top(ga), theme().rim_bottom(ga), 0.8f);
        }
        if (!stripThin) drawGlassOverlayL();
    }

    // 展开面板：导航 + 当前页
    if (expanded_ && contentA_.x > 0.01f) {
        Box cb = islandBox();
        if (edge_ == EDGE_BOTTOM && mode_ == 0) cb.y += 42.0f;   // 裁剪仍用整块面板范围（不做底部翻折偏移）
        // 内容裁剪：本体矩形 ∩ 内容面板矩形（对齐原版 mask）
        float cx0 = (std::max)(lx, cb.x), cy0 = (std::max)(ly, cb.y);
        float cx1 = (std::min)(lx + w, cb.x + cb.w), cy1 = (std::min)(ly + h, cb.y + cb.h);
        if (cx1 > cx0 + 1.0f && cy1 > cy0 + 1.0f) {
            float cA = clampf(contentA_.x, 0.0f, 1.0f);
            gfx_.pushClip(cx0, cy0, cx1 - cx0, cy1 - cy0);
            drawNav(cA);
            switch (page_) {
                case PAGE_HOME: drawHome(cA); break;
                case PAGE_LAUNCH: drawLaunch(cA); break;
                case PAGE_CTL: drawCtl(cA); break;
                case PAGE_MSG: drawMsg(cA); break;
                case PAGE_WEATHER: drawWeather(cA); break;
                case PAGE_CLIP: drawClip(cA); break;
                case PAGE_TRANS: drawTrans(cA); break;
                case PAGE_PERF: drawPerf(cA); break;
                case PAGE_TODO: drawTodo(cA); break;
                case PAGE_SCHEDULE: drawSchedule(cA); break;
                case PAGE_FOCUS: drawFocus(cA); break;
                case PAGE_STOCK: drawStock(cA); break;
                case PAGE_USAGE: drawUsage(cA); break;
                default: break;
            }
            gfx_.popClip();
        }
    }

    // 收起胶囊内容（按形状裁剪；compact_a 弹簧淡入淡出）
    if (compactA_.x > 0.005f && (!strip || mode_ == 1)) {
        float a = clampf(compactA_.x, 0.0f, 1.0f);
        gfx_.pushGeoClip(path);
        float left = lx, top = ly;
        SYSTEMTIME stm{};
        GetLocalTime(&stm);
        const int compactKind = compactPriorityKind();
        const int drawView = compactKind == 4 ? 2 : (compactKind == 5 ? 0 : capView_);
        if (compactKind == 1) {
            // 活动提示（音量条 / 翻译结果 / 通知），按 compact_priority 优先级显示
            drawActivity(left, top, w, h, a);
        } else if (compactKind == 2) {
            // 摄像头刚开启：3.2s 一行短提示（之后收成 idle 行里的纯图标）
            drawCameraText(left, top, w, h, a);
        } else if (compactKind == 3) {
            drawCapSubtitle(left, top, w, h, t_, a);
        } else if (isVertical()) {
            // 左右停靠竖向收起胶囊（对齐原版 compact._paint_idle_vertical / _paint_media_vertical）
            int savedView = capView_;
            if (drawView != capView_) capView_ = drawView;
            drawCapVertical(left, top, w, h, a, stm);
            capView_ = savedView;
        } else if (drawView == 0) {
            // 收起态信息视图（对齐原版 compact.py _paint_idle）：日期 时间 天气 电脑电量 番茄钟 CPU/内存
            IdleInfo it = idleInfo();
            float cy = top + h / 2.0f;
            float x = left + 14.0f;
            if (it.time) {
                if (it.date) {
                    wchar_t dbuf[16];
                    swprintf(dbuf, 16, L"%02d/%02d", stm.wMonth, stm.wDay);
                    gfx_.text(dbuf, x, top, 34, h, 11.0f, 500, theme().text2(a), 0, 1);
                    x += 36.0f;
                }
                wchar_t tbuf[16];
                swprintf(tbuf, 16, L"%02d:%02d", stm.wHour, stm.wMinute);
                gfx_.text(tbuf, x, top, 50, h, 15.0f, 600, theme().text(a), 0, 1);
                x += 54.0f;
            }
            if (it.weather) {
                drawWeatherIcon(gfx_, it.code, it.isDay, x + 9.0f, cy, 13.0f, theme().text2(a));
                wchar_t tb[16];
                swprintf(tb, 16, L"%.0f°", it.temp);
                float tw = gfx_.textWidth(tb, 13.0f, 500);
                gfx_.text(tb, x + 20.0f, top, tw + 4.0f, h, 13.0f, 500, theme().text(a), 0, 1);
                x += 26.0f + tw;
            }
            for (const auto& dv : it.devs) {
                drawBatteryRing(x, cy - 10.0f, 20.0f, dv.pct, dv.glyph, a, dv.charging);
                wchar_t db[16];
                swprintf(db, 16, L"%d%%", dv.pct);
                gfx_.text(db, x + 22.0f, top, 30.0f, h, 11.5f, 600, theme().text2(a), 0, 1);
                x += 54.0f;
            }
            if (it.pc) {
                drawBatteryRing(x, cy - 10.0f, 20.0f, it.pcPct, 0, a, it.pcCharging);
                wchar_t pb[16];
                swprintf(pb, 16, L"%d%%", it.pcPct);
                gfx_.text(pb, x + 22.0f, top, 30.0f, h, 11.5f, 600, theme().text2(a), 0, 1);
                x += 52.0f;
            }
            if (it.pomo) {
                // 小番茄：红色果身 + 三片绿叶
                gfx_.fillEllipse(x + 8.0f, cy + 0.7f, 7.0f, 6.16f, theme().sem("danger", a));
                Color leaf = theme().sem("ok", a);
                gfx_.fillEllipse(x + 8.0f, cy - 5.2f, 2.8f, 1.5f, leaf);
                gfx_.fillEllipse(x + 5.5f, cy - 4.3f, 2.0f, 1.2f, leaf);
                gfx_.fillEllipse(x + 10.5f, cy - 4.3f, 2.0f, 1.2f, leaf);
                wchar_t mb[16];
                swprintf(mb, 16, L"%02d:%02d", it.pomoSec / 60, it.pomoSec % 60);
                Color mc = it.pomoPhase == 1 ? theme().sem("danger", a) : theme().sem("ok", a);
                gfx_.text(mb, x + 18.0f, top, 44.0f, h, 12.0f, 600, mc, 0, 1);
                x += 62.0f;
            }
            if (it.perf) {
                // CPU 芯片图标 + 占用率
                Color ic2 = theme().text2(a);
                gfx_.strokeRounded(x + 2.0f, cy - 4.6f, 8.0f, 8.0f, 1.4f, 1.1f, ic2);
                gfx_.fillRounded(x + 4.6f, cy - 2.0f, 2.8f, 2.8f, 0.6f, ic2);
                for (int k = 0; k < 3; ++k) {
                    gfx_.fillRect(x + 3.6f + k * 2.4f, cy - 6.6f, 1.0f, 2.0f, ic2);
                    gfx_.fillRect(x + 3.6f + k * 2.4f, cy + 4.6f, 1.0f, 2.0f, ic2);
                }
                wchar_t cb[16];
                swprintf(cb, 16, L"%.0f%%", it.cpuPct);
                gfx_.text(cb, x + 16.0f, top, 34.0f, h, 11.5f, 600, theme().text(a), 0, 1);
                // 内存条图标 + 占用率
                gfx_.fillRounded(x + 50.0f, cy - 3.4f, 11.0f, 6.4f, 1.2f, ic2);
                for (int k = 0; k < 3; ++k) gfx_.fillRect(x + 51.5f + k * 3.4f, cy + 3.0f, 1.6f, 1.8f, ic2);
                swprintf(cb, 16, L"%.0f%%", it.memPct);
                gfx_.text(cb, x + 66.0f, top, 34.0f, h, 11.5f, 600, theme().text(a), 0, 1);
                x += 92.0f;
            }
            if (it.camera) {
                // 摄像头隐私标识：文字提示期显示文字，过期后只留圆形警示图标
                std::wstring lab = cameraLabel();
                if (!lab.empty()) {
                    float cw = (std::min)(96.0f, gfx_.textWidth(lab, 11.5f, 500));
                    if (cw > 3.0f)
                        gfx_.text(lab, x, top, cw + 2.0f, h, 11.5f, 500, theme().text(0.94f * a), 0, 1);
                } else {
                    drawCameraMark(x + 10.0f, cy, a, 10.0f);
                    x += 24.0f;
                }
            }
            drawNotifyBadges(left + w - 14.0f, cy, a);
        } else if (drawView == 1) {
            float pcx = left + w / 2.0f, pcy = top + h / 2.0f - 1.0f;
            POINT cur{};
            GetCursorPos(&cur);
            float lookX = (float)cur.x / dpi_ - (ox_ + pcx);
            float lookY = (float)cur.y / dpi_ - (oy_ + pcy);
            bool isNear = std::fabs(lookX) < 11 * 2 + 24 && std::fabs(lookY) < 8 * 2 + 24;
            // 被按住（悬停按压）：整岛被压扁时表情一起压扁，向没被按的一侧偏移并旋转，两眼外扩并向两侧倾斜
            float pkAmt = (mode_ == 0 && !expanded_) ? clampf(poke_.x, -0.5f, 1.2f) : 0.0f;
            float amount = clampf(pkAmt, 0.0f, 1.2f);
            float ccx = left + w / 2.0f, ccy = top + h / 2.0f;
            float rel = 0.0f;
            if (pkAmt > 0.005f) {
                float cu = ccx + ox_, half = (std::max)(1.0f, w / 2.0f);
                rel = clampf((pokeSmX_ - cu) / half, -1.0f, 1.0f);
            }
            float sideW = std::fabs(rel);
            float lean = -rel * (std::min)(1.0f, amount * 1.6f);
            petCap_.setSpreadTilt(amount * (1.0f - sideW) * 9.0f, amount * (1.0f - sideW) * 14.0f);
            float sx = 1.0f + 0.05f * pkAmt, sy = 1.0f - 0.16f * pkAmt;
            bool xf = std::fabs(lean) > 0.002f || std::fabs(pkAmt) > 0.003f;
            if (xf) {
                D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Translation(-ccx, -ccy) *
                                      D2D1::Matrix3x2F::Translation(lean * 24.0f, 0.0f) *
                                      D2D1::Matrix3x2F::Rotation(lean * 18.0f) *
                                      D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(ccx, ccy);
                gfx_.xform(m);
            }
            petCap_.draw(gfx_, pcx, pcy, 1.0f, a, lookX, lookY, isNear);
            if (xf) gfx_.xformReset();
            drawNotifyBadges(left + w - 14.0f, top + h / 2.0f, a);
        } else {
            // 音乐胶囊（对齐原版 compact.py _paint_media：封面 + 律动条 + 标题·歌手 + 播放键）
            bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
            float cy = top + h / 2.0f;
            float crx = left + 8.0f, cry = cy - 13.0f;
            if (mediaCover_) {
                gfx_.pushRoundedClip(crx, cry, 26, 26, 7);
                gfx_.drawBitmap(mediaCover_, crx, cry, 26, 26, a);
                gfx_.popRoundedClip();
            } else {
                gfx_.fillRounded(crx, cry, 26, 26, 7, theme().card(1.4f * a));
                gfx_.icon(L"\uE8D6", crx + 13, cy, 13.0f, theme().text(0.8f * a));
            }
            float pCx = left + w - 22.0f, pCy = cy;
            {
                int nb = (notifyCounts_.qq > 0 ? 1 : 0) + (notifyCounts_.wechat > 0 ? 1 : 0) +
                         (notifyCounts_.mail > 0 ? 1 : 0);
                if (nb > 0) {
                    drawNotifyBadges(left + w - 14.0f, cy, a);
                    // 原版 _paint_media：先按点占位，播放键整体左移
                    pCx = left + w - 32.0f - 13.0f * (float)nb;
                }
            }
            if (mediaHoverCap_ > 0.01f) gfx_.fillCircle(pCx, pCy, ui::kIconBtnR, theme().hover_c(a * mediaHoverCap_));
            if (mediaSt_.playing) {
                gfx_.fillRounded(pCx - 4.6f, pCy - 6.5f, 3.2f, 13.0f, 1.2f, theme().text(a));
                gfx_.fillRounded(pCx + 1.4f, pCy - 6.5f, 3.2f, 13.0f, 1.2f, theme().text(a));
            } else {
                std::vector<D2D1_POINT_2F> tri;
                tri.push_back(D2D1::Point2F(pCx - 3.5f, pCy - 6.5f));
                tri.push_back(D2D1::Point2F(pCx + 6.5f, pCy));
                tri.push_back(D2D1::Point2F(pCx - 3.5f, pCy + 6.5f));
                gfx_.fillPolygon(tri, theme().text(a));
            }
            float barsW = 26.0f, bx = pCx - 14.0f - 6.0f - barsW;
            if (hasTitle) {
                // 横向音乐：律动条跟随系统输出峰值（pk = clamp(平滑峰值 * 1.6, 0, 1)）
                double tt2 = GetTickCount64() / 1000.0;
                float pk = clampf(audioPeakSm_ * 1.6f, 0.0f, 1.0f);
                for (int i = 0; i < 4; ++i) {
                    double sv = std::sin(tt2 * (7.3 + i * 2.1) + i * 1.7);
                    float target = 0.18f + pk * (0.55f + 0.45f * (float)(sv * sv));
                    capBars_[i] += (target - capBars_[i]) * 0.35f;
                    float bh2 = 4.0f + 14.0f * capBars_[i];
                    gfx_.fillRounded(bx + i * 7.0f, cy - bh2 / 2, 3.6f, bh2, 1.8f, theme().text(0.85f * a));
                }
            }
            float tx = crx + 26.0f + 10.0f;
            float tw = (hasTitle ? bx - 10.0f : pCx - 14.0f - 8.0f) - tx;
            if (tw > 10.0f) {
                // 中间：当前歌词（有歌词时）或 标题 · 歌手；换行时旧行上移淡出、新行自下方淡入；过长 34px/s 滚动
                double nowP = nowSeconds();
                double pos = mediaCurPos();   // 对齐原版 media_pos()：播放中按时长外推，并钳制到 [0, duration]
                int idx = -1;
                std::wstring line, tr;
                if (lyrData_ && mediaSt_.has && hasTitle) idx = lyrData_->at(pos, line, tr);
                std::wstring ttext = hasTitle ? mediaSt_.title : L"未在播放";
                if (hasTitle && !mediaSt_.artist.empty()) ttext += L"  ·  " + mediaSt_.artist;
                bool lineMode = hasTitle && !line.empty();
                if (lineMode) {
                    std::string lm = cfg_ ? cfg_->root.strOr("media.lyrics_mode", "orig") : "orig";
                    if (lm == "trans" && !tr.empty()) ttext = tr;
                    else if (lm == "both" && !tr.empty()) ttext = line + L"  ·  " + tr;
                    else ttext = line;
                }
                if (idx != lyrIdx_) {
                    lyrPrev_ = lyrIdx_ != -2 ? lyrCur_ : L"";
                    lyrIdx_ = idx;
                    lyrT_ = nowP;
                }
                lyrCur_ = ttext;
                float u = clampf((float)((nowP - lyrT_) / 0.32), 0.0f, 1.0f);
                float k = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
                float fullW = gfx_.textWidth(ttext, 13.0f, 500);
                gfx_.pushClip(tx, top, tw, h);
                bool hasPrev = !lyrPrev_.empty();
                if (k < 1.0f && hasPrev) {
                    // 原版旧行按 tw 做 ElideRight（fm.elidedText）
                    std::wstring prevShow = actEllipsis(gfx_, lyrPrev_, tw, 13.0f, 500);
                    gfx_.text(prevShow, tx, top - 9.0f * k, tw, h, 13.0f, 500, theme().text(a * (1.0f - k)), lineMode ? 1 : 0, 1);
                }
                float ty = top + (hasPrev ? 9.0f * (1.0f - k) : 0.0f);
                float ta = a * (hasPrev ? k : 1.0f);
                double tLine = nowP - lyrT_;
                if (fullW <= tw) {
                    gfx_.text(ttext, tx, ty, tw, h, 13.0f, 500, theme().text(ta), lineMode ? 1 : 0, 1);
                } else {
                    float gap = 40.0f;
                    float period = (fullW + gap) / 34.0f;
                    float ph = (float)std::fmod(tLine, (double)(period + 2.0f));
                    float off = ph < 2.0f ? 0.0f : (ph - 2.0f) * 34.0f;
                    gfx_.text(ttext, tx - off, ty, fullW + 4, h, 13.0f, 500, theme().text(ta), 0, 1);
                    gfx_.text(ttext, tx - off + fullW + gap, ty, fullW + 4, h, 13.0f, 500, theme().text(ta), 0, 1);
                }
                gfx_.popClip();
            }
        }
        gfx_.popGeoClip();
    }
    if (expanded_ && lkOpen_) drawLookup();
    path->Release();

    gfx_.endFrame();
    lastPaint_ = nowSeconds();

    // 直接渲染结果拷进分层窗口 DIB（单次整窗拷贝；原实现经过 readPixels vector + comp_ + DIB 三次拷贝）
    if (!memDC_) memDC_ = CreateCompatibleDC(nullptr);
    static HBITMAP dib = nullptr;
    static void* dibBits = nullptr;
    static int dibW = 0, dibH = 0;
    if (dibW != winW_ || dibH != winH_) {
        if (dib) DeleteObject(dib);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = winW_;
        bi.bmiHeader.biHeight = -winH_;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(memDC_, &bi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
        SelectObject(memDC_, dib);
        dibW = winW_;
        dibH = winH_;
    }
    if (!dibBits || !gfx_.copyTo(dibBits, winW_ * 4)) return;

    const wchar_t* dumpPath = _wgetenv(L"WISLAND_DUMP");
    if (dumpPath && *dumpPath) {
        std::ofstream of(dumpPath, std::ios::binary | std::ios::trunc);
        if (of) {
            const size_t imgBytes = (size_t)winW_ * winH_ * 4;
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            ih.biSize = sizeof(BITMAPINFOHEADER);
            ih.biWidth = winW_;
            ih.biHeight = winH_;
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            ih.biCompression = BI_RGB;
            ih.biSizeImage = (DWORD)imgBytes;
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
            fh.bfSize = fh.bfOffBits + (DWORD)imgBytes;
            of.write((const char*)&fh, sizeof(fh));
            of.write((const char*)&ih, sizeof(ih));
            for (int y = winH_ - 1; y >= 0; --y) {
                of.write((const char*)dibBits + (size_t)y * winW_ * 4, (size_t)winW_ * 4);
            }
        }
    }

    POINT dst{(int)std::lround(posX_), (int)std::lround(posY_)};
    SIZE size{winW_, winH_};
    POINT srcPt{0, 0};
    HDC screen = GetDC(nullptr);
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, screen, &dst, &size, memDC_, &srcPt, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
    // 部分环境下列表面首次设置后窗口仍需再"显示"一次才会被合成
    if (!shownOnce_) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd_, HWND_TOPMOST, dst.x, dst.y, winW_, winH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        shownOnce_ = true;
    }
}
void Island::buildNavOrder() {
    std::vector<std::string> hidden, listed;
    if (cfg_) {
        if (const js::Value* hv = cfg_->root.path("island.hidden_pages"))
            if (hv->type == js::Value::Type::Arr)
                for (const auto& it : hv->arr)
                    if (it.type == js::Value::Type::Str) hidden.push_back(it.str);
        if (const js::Value* tv = cfg_->root.path("island.tab_order"))
            if (tv->type == js::Value::Type::Arr)
                for (const auto& it : tv->arr)
                    if (it.type == js::Value::Type::Str) listed.push_back(it.str);
    }
    navCount_ = 0;
    navOrder_[navCount_++] = PAGE_HOME;  // 主页固定在最左
    auto addKey = [&](const std::string& k) {
        if (k == "home" || navCount_ >= PAGE_COUNT) return;
        int idx = -1;
        for (int i = 0; i < PAGE_COUNT; ++i)
            if (k == kPageKeys[i]) idx = i;
        if (idx < 0) return;
        for (int i = 0; i < navCount_; ++i)
            if (navOrder_[i] == idx) return;
        for (auto& hk : hidden)
            if (hk == k) return;
        navOrder_[navCount_++] = idx;
    };
    for (auto& k : listed) addKey(k);
    for (int i = 1; i < PAGE_COUNT; ++i) addKey(kDefaultNavKeys[i]);

    bool visible = false;
    for (int i = 0; i < navCount_; ++i)
        if (navOrder_[i] == page_) visible = true;
    if (!visible) page_ = PAGE_HOME;
}

// ---------- 导航栏栏位顺序：右键菜单 + 编辑态拖放换位 / 恢复默认顺序（对齐原版 nav.py / island.py） ----------
void Island::saveNavOrder() {
    if (!cfg_) return;
    js::Value v;
    v.type = js::Value::Type::Arr;
    for (int k = 0; k < navCount_; ++k) v.arr.push_back(js::Value::string(kPageKeys[navOrder_[k]]));
    cfg_->root.set("island.tab_order", v);
    cfg_->save();
}

void Island::reorderNav(int from, int to) {
    if (from <= 0 || to <= 0 || from >= navCount_ || to >= navCount_ || from == to) return;  // 主页固定最左
    Box b = islandBox();
    float xs0[PAGE_COUNT], ws0[PAGE_COUNT];
    navLayout(b, xs0, ws0);
    float oldX[PAGE_COUNT];
    for (int i = 0; i < PAGE_COUNT; ++i) oldX[i] = -1000.0f;
    for (int k = 0; k < navCount_; ++k) oldX[navOrder_[k]] = xs0[k];
    int tmp = navOrder_[from];
    navOrder_[from] = navOrder_[to];
    navOrder_[to] = tmp;
    float xs1[PAGE_COUNT], ws1[PAGE_COUNT];
    navLayout(b, xs1, ws1);
    for (int k = 0; k < navCount_; ++k) {
        int i = navOrder_[k];
        if (oldX[i] > -500.0f && std::fabs(oldX[i] - xs1[k]) > 0.5f) {
            navShift_[i] = oldX[i] - xs1[k];
            navShiftV_[i] = 0.f;
        }
    }
    saveNavOrder();
}

void Island::resetNavOrder() {
    if (!cfg_) return;
    Box b = islandBox();
    float xs0[PAGE_COUNT], ws0[PAGE_COUNT];
    navLayout(b, xs0, ws0);
    float oldX[PAGE_COUNT];
    for (int i = 0; i < PAGE_COUNT; ++i) oldX[i] = -1000.0f;
    for (int k = 0; k < navCount_; ++k) oldX[navOrder_[k]] = xs0[k];

    // 默认顺序 = 原版 pages 声明顺序（home 打头）；隐藏页仍保持隐藏
    js::Value v;
    v.type = js::Value::Type::Arr;
    for (int i = 0; i < PAGE_COUNT; ++i) v.arr.push_back(js::Value::string(kDefaultNavKeys[i]));
    cfg_->root.set("island.tab_order", v);
    cfg_->save();

    buildNavOrder();
    navInit_ = false;  // 宽度直接贴到目标，只让位移弹簧平滑
    for (int i = 0; i < PAGE_COUNT; ++i) {
        navShift_[i] = 0.f;
        navShiftV_[i] = 0.f;
    }
    float xs1[PAGE_COUNT], ws1[PAGE_COUNT];
    navLayout(b, xs1, ws1);
    for (int k = 0; k < navCount_; ++k) {
        int i = navOrder_[k];
        if (oldX[i] > -500.0f && std::fabs(oldX[i] - xs1[k]) > 0.5f) navShift_[i] = oldX[i] - xs1[k];
    }
    paint();
}

void Island::navMenu() {
    if (addCityMode_) endAddCity();
    if (todoEdit_ >= 0) todoEndEdit();
    if (schedEdit_ >= 0) schedEndEdit();
    if (transEditing_) transEndEdit();
    std::vector<StyledMenuItem> items;
    {
        StyledMenuItem it;
        it.text = navEdit_ ? L"完成调整" : L"调整栏位顺序";
        it.action = [this]() {
            navEdit_ = !navEdit_;
            navDragFrom_ = -1;
            SetCursor(LoadCursorW(nullptr, navEdit_ ? IDC_HAND : IDC_ARROW));
            paint();
        };
        items.push_back(std::move(it));
    }
    {
        StyledMenuItem it;
        it.text = L"恢复默认顺序";
        it.action = [this]() {
            navDragFrom_ = -1;
            resetNavOrder();
        };
        items.push_back(std::move(it));
    }
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}

void Island::switchPage(int idx) {
    // 对齐原版 Island.show_page：仅允许导航中已启用的页面
    if (idx < 0 || idx >= PAGE_COUNT || idx == page_) return;
    bool allowed = false;
    for (int k = 0; k < navCount_; ++k)
        if (navOrder_[k] == idx) {
            allowed = true;
            break;
        }
    if (!allowed) return;
    cancelPageInteractions();
    clipHoverN_ = -1;
    transHover_ = -1;
    stockHover_ = -1;
    usageHover_ = -1;
    wbHoverRow_ = -1;
    wbDelHot_ = false;
    launchCell_ = -1;
    launchDelHot_ = false;
    focusHover_ = -1;
    msgScroll_ = 0.0f;
    msgHover_ = -1;
    page_ = idx;
    ctlSub_ = 0;
    ctlSubScroll_ = 0;
    ctlRowHover_ = -1;
    ctlHintOverride_.clear();
    if (expanded_) pageOnShow(idx);
    if (cfg_ && cfg_->root.strOr("island.last_tab", "") != kPageKeys[idx]) cfg_->setLastTab(kPageKeys[idx]);
    if (expanded_ && mode_ == 0) {
        // 宽度直接到位；高度差 ≤0.5 吸附，否则 420ms/0.96 无回弹阻尼过渡
        float tw = expandedW(), th = expandedH();
        sw_.snap(tw);
        if (std::fabs(sh_.x - th) <= 0.5f) sh_.snap(th);
        else sh_.to(th, 420, 0.96f);
        geomDirty_ = true;
    }
    relayout();
}

void Island::togglePage(int idx) {
    // 对齐原版 Island.toggle(page)：已展开且目标为当前页/未指定 → 收起；否则切页展开并加 pin 锁
    int target = idx;
    if (target >= 0 && target < PAGE_COUNT && target == page_) {
        if (expanded_) {
            if (pinned_) setExpandMode("hover");
            hotkeyPin_ = false;
            forceExpand_ = false;
            pinUntil_ = 0.0;
            collapseIsland();
            return;
        }
    } else if (expanded_) {
        // 已展开但要求别的页面：原版 expand(page) 会 show_page(page)，随后加 pin 锁
        if (target >= 0) switchPage(target);
        expandIsland();
        hotkeyPin_ = true;
        relayout();
        return;
    }
    if (target >= 0 && target < PAGE_COUNT && target != page_) switchPage(target);
    expandIsland();
    if (expanded_) hotkeyPin_ = true;
    relayout();
}

void Island::openPage(const char* key) {
    if (mode_ != 0 || fsHidden_) return;
    int idx = -1;
    for (int i = 0; i < PAGE_COUNT; ++i) {
        if (std::string(key) == kPageKeys[i]) {
            idx = i;
            break;
        }
    }
    // 对齐原版 expand(page)：先切页再展开；不设置永久 forceExpand_（旧实现导致托盘打开后永不自动收起）
    if (!expanded_) {
        if (idx >= 0 && idx != page_) switchPage(idx);
        expandIsland();
    } else if (idx >= 0 && idx != page_) {
        switchPage(idx);
    }
    relayout();
}

void Island::navLayout(Box b, float xs[PAGE_COUNT], float ws[PAGE_COUNT]) {
    const float PAD = 12.0f, ICON_W = 29.0f, GEAR_W = 34.0f;
    float navX = b.x + PAD;
    float navW = b.w - PAD * 2 - GEAR_W;
    if (navCount_ <= 0) return;
    // 宽度取弹簧动画值；未初始化时先算目标并直接贴位
    if (!navInit_) {
        for (int k = 0; k < navCount_; ++k) {
            int i = navOrder_[k];
            float target = ICON_W;
            if (i == page_) target = ICON_W + gfx_.textWidth(kPageTitles[i], 12.5f, 600) + 34.0f;
            navW_[i] = target;
            navWV_[i] = 0.f;
            navHov_[i] = 0.f;
            navHovV_[i] = 0.f;
        }
        navInit_ = true;
    }
    float total = 0;
    for (int k = 0; k < navCount_; ++k) {
        int i = navOrder_[k];
        ws[k] = (std::max)(ICON_W * 0.7f, navW_[i]);
        total += ws[k];
    }
    // 对齐原版 nav.py _rects()：原版 anchor_fn 实际取不到锚点（主页没有 anchor_widget），
    // 走整组居中分支 —— gap = min(10, max(4,(W - right - 12 - total)/(n-1)))，整组在导航区居中
    float gap = (navCount_ > 1)
                    ? (std::min)(10.0f, (std::max)(4.0f, (navW - 12.0f - total) / (float)(navCount_ - 1)))
                    : 0.0f;
    float left = navX + (navW - (total + gap * (float)(navCount_ - 1))) / 2.0f;
    float x = (std::max)(navX + 2.0f, left);
    for (int k = 0; k < navCount_; ++k) {
        xs[k] = x;
        x += ws[k] + gap;
    }
    for (int k = navCount_; k < PAGE_COUNT; ++k) {
        xs[k] = -1000.0f;
        ws[k] = 0.0f;
    }
}

// 页签宽度 / 悬停高亮的弹簧推进（欠阻尼，切换时胶囊像水一样流过去）
void Island::stepNav(float dt) {
    if (navCount_ <= 0) return;
    const float ICON_W = 29.0f;
    const int steps = (std::max)(1, (int)std::ceil(dt / 0.004f));
    const float h = dt / steps;
    for (int k = 0; k < navCount_; ++k) {
        int i = navOrder_[k];
        float target = ICON_W;
        if (i == page_) target = ICON_W + gfx_.textWidth(kPageTitles[i], 12.5f, 600) + 34.0f;
        // k = 260, ratio = 0.56 -> c = 2 * 0.56 * sqrt(260)
        const float kw = 260.f, cw = 18.06f;
        for (int s = 0; s < steps; ++s) {
            float a = (target - navW_[i]) * kw - navWV_[i] * cw;
            navWV_[i] += a * h;
            navW_[i] += navWV_[i] * h;
        }
        if (std::fabs(target - navW_[i]) < 0.05f && std::fabs(navWV_[i]) < 0.3f) {
            navW_[i] = target;
            navWV_[i] = 0.f;
        }
        // 悬停：k = 400, ratio = 1.0 -> c = 40
        const float ht = (navHover_ == i) ? 1.f : 0.f;
        for (int s = 0; s < steps; ++s) {
            float a = (ht - navHov_[i]) * 400.f - navHovV_[i] * 40.f;
            navHovV_[i] += a * h;
            navHov_[i] += navHovV_[i] * h;
        }
        navHov_[i] = clampf(navHov_[i], 0.f, 1.f);
        // 栏位重排后的平滑让位：k = 320, ratio = 0.78 -> c = 2 * 0.78 * sqrt(320) ≈ 27.9
        const float ks = 320.f, cs = 27.9f;
        for (int s = 0; s < steps; ++s) {
            float a = -navShift_[i] * ks - navShiftV_[i] * cs;
            navShiftV_[i] += a * h;
            navShift_[i] += navShiftV_[i] * h;
        }
        if (std::fabs(navShift_[i]) < 0.05f && std::fabs(navShiftV_[i]) < 0.3f) {
            navShift_[i] = 0.f;
            navShiftV_[i] = 0.f;
        }
    }
    // 齿轮悬停弹簧
    const float gt = (navHover_ == -1) ? 1.f : 0.f;
    for (int s = 0; s < steps; ++s) {
        float a = (gt - gearHov_) * 400.f - gearHovV_ * 40.f;
        gearHovV_ += a * h;
        gearHov_ += gearHovV_ * h;
    }
    gearHov_ = clampf(gearHov_, 0.f, 1.f);
}

// 命中当前鼠标所在的页签：返回 -1 表示命中齿轮，-2 表示没命中
int Island::navHit(float lx, float ly) const {
    Box b = islandBox();
    const float navY = navRowY(b) + 2.0f, navH = 32.0f;
    if (ly < navY || ly > navY + navH) return -2;
    float xs[PAGE_COUNT], ws[PAGE_COUNT];
    const_cast<Island*>(this)->navLayout(b, xs, ws);
    for (int k = 0; k < navCount_; ++k)
        if (lx >= xs[k] && lx <= xs[k] + ws[k]) return navOrder_[k];
    const float gx = b.x + b.w - 12.f - 34.f;
    if (lx >= gx && lx <= gx + 34.f) return -1;
    return -2;
}

// 圆角矩形虚线框（编辑态给每个页签画原版同款 DashLine 轮廓）
static void dashedRounded(Gfx& g, float x, float y, float w, float h, float rad, float sw, Color c) {
    if (rad > h / 2.0f) rad = h / 2.0f;
    if (rad > w / 2.0f) rad = w / 2.0f;
    const float HP = 1.5707963f;
    std::vector<D2D1_POINT_2F> pts;
    auto arc = [&](float cx, float cy, float a0) {
        for (int i = 1; i <= 6; ++i) {
            float a = a0 + (float)i * (HP / 6.0f);
            pts.push_back({cx + std::cos(a) * rad, cy + std::sin(a) * rad});
        }
    };
    pts.push_back({x + rad, y});
    pts.push_back({x + w * 0.5f, y});
    pts.push_back({x + w - rad, y});
    arc(x + w - rad, y + rad, -HP);
    pts.push_back({x + w, y + h * 0.5f});
    pts.push_back({x + w, y + h - rad});
    arc(x + w - rad, y + h - rad, 0.0f);
    pts.push_back({x + w * 0.5f, y + h});
    pts.push_back({x + rad, y + h});
    arc(x + rad, y + h - rad, HP);
    pts.push_back({x, y + h * 0.5f});
    pts.push_back({x, y + rad});
    arc(x + rad, y + rad, 3.1415926f);
    pts.push_back({x + rad, y});
    // 按弧长切 4 实 3 虚
    std::vector<D2D1_POINT_2F> seg;
    float dist = 0.f;
    for (size_t i = 1; i < pts.size(); ++i) {
        D2D1_POINT_2F a = pts[i - 1], b = pts[i];
        float len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
        if (len < 1e-4f) continue;
        float t = 0.f;
        while (t < len) {
            float rem = len - t;
            float phase = std::fmod(dist, 7.0f);
            if (phase < 4.0f) {
                float take = (std::min)(rem, 4.0f - phase);
                float t1 = t + take;
                if (seg.empty()) seg.push_back({a.x + (b.x - a.x) * t / len, a.y + (b.y - a.y) * t / len});
                seg.push_back({a.x + (b.x - a.x) * t1 / len, a.y + (b.y - a.y) * t1 / len});
                if (take >= rem - 1e-4f) {
                    if (seg.size() > 1) g.polyline(seg, sw, c);
                    seg.clear();
                }
                t = t1;
                dist += take;
            } else {
                float skip = (std::min)(rem, 7.0f - phase);
                if (seg.size() > 1) g.polyline(seg, sw, c);
                seg.clear();
                t += skip;
                dist += skip;
            }
        }
    }
    if (seg.size() > 1) g.polyline(seg, sw, c);
}

void Island::drawNav(float alpha) {
    // 对齐原版 nav.py：无背景顶栏；当前项展开成「图标 + 文字」胶囊，其余只留图标；
    // 悬停项加一层淡底，切换时宽度由弹簧驱动
    Box b = islandBox();
    const float PAD = 12.0f, NAV_H = 36.0f, ICON_W = 29.0f;
    float navY = navRowY(b);
    float xs[PAGE_COUNT], ws[PAGE_COUNT];
    navLayout(b, xs, ws);
    // 原版图标自定义：icon.size 80%–130%、icon.style 圆形/药丸浅底、icon.glyphs 逐页换 Fluent 符号
    const float iconScale = clampf((float)cfgD("icon.size", 1.0), 0.8f, 1.3f);
    const std::string iconStyle = cfg_ ? cfg_->root.strOr("icon.style", "none") : "none";
    const js::Value* glyphs = cfg_ ? cfg_->root.path("icon.glyphs") : nullptr;
    if (glyphs && glyphs->type != js::Value::Type::Obj) glyphs = nullptr;

    for (int k = 0; k < navCount_; ++k) {
        int i = navOrder_[k];
        bool active = (i == page_);
        float rw = ws[k];
        float ry = navY + 2.0f, rh = NAV_H - 4.0f;
        float sx = xs[k] + navShift_[i];
        if (navHov_[i] > 0.01f && !active)
            gfx_.fillRounded(sx, ry, rw, rh, rh / 2.0f, theme().hover_c(alpha * 0.8f * (std::min)(1.0f, navHov_[i])));
        // 图标底块（原版 nav.py：非当前项垫一层浅底，圆形直径 d=13.5*scale+11，药丸再加宽 3px 每侧）
        if (!active && iconStyle != "none" && iconStyle != "无底" && iconStyle != "") {
            float cix = sx + ICON_W / 2.0f, ciy = ry + rh / 2.0f;
            float d = 13.5f * iconScale + 11.0f;
            Color hc = theme().hover_c(alpha * 0.9f);
            if (iconStyle == "pill") gfx_.fillRounded(cix - d / 2.0f - 3.0f, ciy - d / 2.0f, d + 6.0f, d, d / 2.0f, hc);
            else gfx_.fillCircle(cix, ciy, d / 2.0f, hc);
        }
        if (active) {
            if (theme().grad_fill()) gfx_.fillRoundedLinGrad(sx, ry, rw, rh, rh / 2.0f, sx, ry, sx + rw, ry + rh, theme().active_pill(alpha), theme().pill2_c(alpha));
            else gfx_.fillRounded(sx, ry, rw, rh, rh / 2.0f, theme().active_pill(alpha));
        }
        float iconA = active ? 1.0f : (0.55f + 0.4f * (std::min)(1.0f, navHov_[i]));
        Color ic = active ? theme().pill_text(alpha) : theme().text(iconA * alpha);
        std::wstring gw = kNavGlyph[i];
        bool drewImg = false;
        if (glyphs) {
            if (const js::Value* gv = glyphs->find(kPageKeys[i]);
                gv && gv->type == js::Value::Type::Str && !gv->str.empty()) {
                if (gv->str.rfind("img:", 0) == 0) {
                    // 用户自备图标：<LOCALAPPDATA>\Programs\Wisland\data\icons\<文件名>，缩放进图标框并按比例居中
                    std::wstring fn;
                    {
                        int n = MultiByteToWideChar(CP_UTF8, 0, gv->str.c_str() + 4, (int)gv->str.size() - 4, nullptr, 0);
                        if (n > 0) { fn.resize((size_t)n); MultiByteToWideChar(CP_UTF8, 0, gv->str.c_str() + 4, (int)gv->str.size() - 4, fn.data(), n); }
                    }
                    wchar_t la[MAX_PATH]{};
                    if (!fn.empty() && GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) {
                        std::wstring p = std::wstring(la) + L"\\Programs\\Wisland\\data\\icons\\" + fn;
                        WIN32_FILE_ATTRIBUTE_DATA fad{};
                        ULONGLONG mt = GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)
                                           ? (((ULONGLONG)fad.ftLastWriteTime.dwHighDateTime << 32) |
                                              fad.ftLastWriteTime.dwLowDateTime)
                                           : 0;
                        if (mt) {
                            NavImg& ni = navImg_[p];
                            if (ni.bmp && (ni.rt != (void*)gfx_.rt || ni.mtime != mt)) {
                                ni.bmp->Release();
                                ni.bmp = nullptr;
                                if (ni.tintBmp) { ni.tintBmp->Release(); ni.tintBmp = nullptr; }
                                ni.tintRgb = 0;
                            }
                            if (!ni.bmp) {
                                ni.bmp = gfx_.bitmapFromFile(p);
                                ni.rt = (void*)gfx_.rt;
                                ni.mtime = mt;
                            }
                            if (ni.bmp) {
                                // 原版 nav.py _draw_icon：自定义图片按 SourceIn 染成当前图标色
                                unsigned rgb = ((unsigned)std::lround(clampf(ic.r, 0, 1) * 255) << 16) |
                                               ((unsigned)std::lround(clampf(ic.g, 0, 1) * 255) << 8) |
                                               (unsigned)std::lround(clampf(ic.b, 0, 1) * 255);
                                if (!ni.tintBmp || ni.tintRgb != rgb) {
                                    if (ni.tintBmp) ni.tintBmp->Release();
                                    ni.tintBmp = gfx_.bitmapFromFileTinted(p, rgb);
                                    ni.tintRgb = rgb;
                                }
                                ID2D1Bitmap* use = ni.tintBmp ? ni.tintBmp : ni.bmp;
                                float box = 28.0f * iconScale;
                                UINT32 bw = use->GetPixelSize().width, bh = use->GetPixelSize().height;
                                float sc = (bw > 0 && bh > 0) ? (std::min)(box / (float)bw, box / (float)bh) : 1.0f;
                                float dw = (float)bw * sc, dh = (float)bh * sc;
                                gfx_.drawBitmap(use, sx + ICON_W / 2.0f - dw / 2.0f, ry + rh / 2.0f - dh / 2.0f, dw,
                                                dh, ic.a);
                                drewImg = true;
                            }
                        }
                    }
                } else {
                    int gn = MultiByteToWideChar(CP_UTF8, 0, gv->str.c_str(), (int)gv->str.size(), nullptr, 0);
                    if (gn > 0) {
                        std::wstring t((size_t)gn, L'\0');
                        MultiByteToWideChar(CP_UTF8, 0, gv->str.c_str(), (int)gv->str.size(), t.data(), gn);
                        if (!t.empty()) gw = t;
                    }
                }
            }
        }
        if (!drewImg) gfx_.icon(gw, sx + ICON_W / 2.0f, ry + rh / 2.0f, 15.0f * iconScale, ic);
        if (rw > ICON_W + 6.0f) {
            float ta = clampf((rw - ICON_W) / 26.0f, 0.f, 1.f);
            gfx_.text(kPageTitles[i], sx + ICON_W - 4.0f, ry, rw - ICON_W + 8.0f, rh, 12.5f, 600,
                      theme().pill_text(alpha * ta), 0, 1);
        }
        // 未读消息小红点（对齐原版 nav.py set_badge：未读时在页签图标右上角画 3.2 半径圆点）
        if (i == PAGE_MSG && notifyCounts_.total() > 0)
            gfx_.fillCircle(sx + ICON_W / 2.0f + 7.0f, ry + 8.0f, 3.2f, theme().sem("danger", alpha));
        if (navEdit_) {
            bool drag = (k == navDragFrom_);
            dashedRounded(gfx_, sx + 1.0f, ry + 1.0f, rw - 2.0f, rh - 2.0f, (rh - 2.0f) / 2.0f, 1.0f,
                          theme().text((drag ? 0.85f : 0.5f) * alpha));
        }
    }

    // 右侧设置齿轮（不属于页签组，位置固定）
    {
        const float gx = b.x + b.w - 12.f - 34.f;
        float gy = navY + 2.0f, gh = NAV_H - 4.0f;
        // 原版 IconButton(30×30, glyph 13)：悬停时半透明白底圆形，图标恒为 text(0.9)
        float gcx = gx + 17.f, gcy = gy + gh / 2.0f;
        if (gearHov_ > 0.01f)
            gfx_.fillCircle(gcx, gcy, 14.0f, theme().hover_c(alpha * (std::min)(1.0f, gearHov_)));
        drawGearIcon(gfx_, gcx, gcy, 13.0f, theme().text(0.9f * alpha));
    }
}

// ---------------- 主页音乐卡（对齐原版 pages/home.py MediaCard + services/media.py） ----------------

static std::wstring glyphElide(Gfx& g, const std::wstring& s, float px, int weight, float maxW);
static std::wstring wbElideRight(Gfx& g, const std::wstring& s, float px, int weight, float maxW);

std::wstring Island::fmtTime(double sec) {
    int s = (int)(sec < 0 ? 0 : sec);
    wchar_t buf[32];
    swprintf(buf, 32, L"%d:%02d", s / 60, s % 60);
    return buf;
}

// 原版 HomePage（pages/home.py）：516×176 页面，左侧 MediaCard 144×156 垂直居中（y=10），
// 中间形象 188×176，右侧快捷操作 grid 150×176 右留 10；展开岛内容区绝对原点 pageX=b.x+12, pageY=b.y+54。
Island::HomeLayout Island::homeLayout(Box b) const {
    HomeLayout H;
    H.pageX = b.x + 12.0f;
    H.pageY = b.y + 54.0f;
    H.pageW = 516.0f;
    H.pageH = 176.0f;
    H.media.cx0 = H.pageX;
    H.media.cy0 = H.pageY + 10.0f;
    H.media.cw = 144.0f;
    H.media.ch = 156.0f;
    H.media.ccx = H.media.cx0 + 72.0f;
    H.media.tx0 = H.media.cx0 + 10.0f;
    H.media.tw = 124.0f;
    H.media.barCy = H.media.cy0 + 94.0f;
    H.media.btnCx = H.media.ccx;
    H.media.btnCy = H.media.cy0 + 130.0f;
    H.petX = H.pageX + 156.0f;
    H.petY = H.pageY;
    H.petW = 188.0f;
    H.petH = 176.0f;
    H.petCx = H.petX + 94.0f;
    H.petCy = H.petY + 88.0f;
    H.gridX = H.pageX + 356.0f;
    H.gridY = H.pageY;
    return H;
}

Island::MediaLayout Island::mediaLayout(Box b) {
    HomeLayout H = homeLayout(b);
    MediaLayout L = H.media;
    float h = mediaHov_;
    if (!(h > 0.0f)) h = 0.0f;
    L.coverSize = 58.0f * (1.0f + 0.07f * h);
    L.coverCy = L.cy0 + 39.0f - 2.5f * h;
    return L;
}

double Island::mediaCurPos() const {
    if (!mediaSt_.has) return 0.0;
    double p = mediaSt_.pos;
    if (mediaSt_.playing) p += (double)(GetTickCount64() - mediaSt_.stampMs) / 1000.0;
    if (mediaSt_.dur > 0) p = (std::min)(p, mediaSt_.dur);
    return (std::max)(0.0, p);
}

void Island::mediaDecodeCover(const std::vector<uint8_t>& bytes) {
    if (mediaCover_) {
        mediaCover_->Release();
        mediaCover_ = nullptr;
    }
    mediaGlow_ = 0x808080;
    if (bytes.empty() || !gfx_.wic) return;
    IStream* st = SHCreateMemStream(bytes.data(), (UINT)bytes.size());
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    if (st && SUCCEEDED(gfx_.wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(gfx_.wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom))) {
        if (gfx_.rt) gfx_.rt->CreateBitmapFromWicBitmap(conv, nullptr, &mediaCover_);
    }
    // 封面平均色 → 悬停柔光色（hsv：s*1.4+40，v≥170，对齐原版）
    if (frame) {
        IWICBitmapScaler* sc = nullptr;
        if (SUCCEEDED(gfx_.wic->CreateBitmapScaler(&sc)) && sc) {
            if (SUCCEEDED(sc->Initialize(frame, 1, 1, WICBitmapInterpolationModeFant))) {
                uint8_t px[4]{};
                if (SUCCEEDED(sc->CopyPixels(nullptr, 4, 4, px))) {
                    float b = px[0] / 255.0f, g = px[1] / 255.0f, r = px[2] / 255.0f;
                    float mx = (std::max)(r, (std::max)(g, b)), mn = (std::min)(r, (std::min)(g, b));
                    float v = mx, s = mx > 0.0001f ? (mx - mn) / mx : 0.0f;
                    float hh = 0.0f;
                    if (mx > mn) {
                        if (mx == r) hh = (g - b) / (mx - mn) / 6.0f;
                        else if (mx == g) hh = (2.0f + (b - r) / (mx - mn)) / 6.0f;
                        else hh = (4.0f + (r - g) / (mx - mn)) / 6.0f;
                        if (hh < 0) hh += 1.0f;
                    }
                    s = (std::min)(1.0f, s * 1.4f + 40.0f / 255.0f);
                    v = (std::max)(170.0f / 255.0f, v);
                    // hsv → rgb
                    float i = std::floor(hh * 6.0f), f = hh * 6.0f - i;
                    float p = v * (1 - s), q = v * (1 - f * s), t = v * (1 - (1 - f) * s);
                    float rr = 0, gg = 0, bb = 0;
                    switch (((int)i) % 6) {
                        case 0: rr = v; gg = t; bb = p; break;
                        case 1: rr = q; gg = v; bb = p; break;
                        case 2: rr = p; gg = v; bb = t; break;
                        case 3: rr = p; gg = q; bb = v; break;
                        case 4: rr = t; gg = p; bb = v; break;
                        default: rr = v; gg = p; bb = q; break;
                    }
                    auto cl = [](float x) { return (unsigned)(std::lround(clampf(x, 0.0f, 1.0f) * 255.0f)); };
                    mediaGlow_ = (cl(rr) << 16) | (cl(gg) << 8) | cl(bb);
                }
            }
            sc->Release();
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (st) st->Release();
}

void Island::mediaCommand(int which) {
    if (mediaDemo_) {
        if (which == 1) {
            if (mediaSt_.playing) {
                mediaSt_.pos = mediaCurPos();
                mediaSt_.playing = false;
                mediaSt_.stampMs = GetTickCount64();
            } else {
                mediaSt_.playing = true;
                mediaSt_.stampMs = GetTickCount64();
            }
        } else {
            mediaSt_.pos = 0.0;
            mediaSt_.stampMs = GetTickCount64();
        }
        paint();
        return;
    }
    if (which == 0) media_.prev();
    else if (which == 1) media_.playPause();
    else media_.next();
}

// 自动切到音乐胶囊 / 暂停 8s 后回原视图（对齐原版 app.py on_media）
void Island::mediaAutoCheck() {
    bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
    bool playing = hasTitle && mediaSt_.playing;
    std::wstring key = mediaSt_.appId + L"\x1f" + mediaSt_.title + L"\x1f" + mediaSt_.artist;
    bool autoShow = cfg_ ? cfg_->root.boolOr("media.auto_show", true) : true;
    if (autoShow) {
        if (playing && (!mediaPrevPlaying_ || key != mediaPrevKey_)) {
            mediaBackAt_ = 0;
            if (capView_ == 0 || capView_ == 1) {
                mediaPrevCap_ = capView_;
                capView_ = 2;
                mediaCapScroll_ = 0.f;
                mediaCapLastMs_ = 0;
                relayout();
            }
        } else if (!playing && mediaPrevPlaying_) {
            if (capView_ == 2 && mediaPrevCap_ >= 0) mediaBackAt_ = GetTickCount64() + 8000;
        }
    }
    mediaPrevPlaying_ = playing;
    mediaPrevKey_ = key;
}

void Island::mediaTick() {
    if (mediaDemo_) {
        if (!mediaDemoCover_.empty() && mediaCoverSeq_ == 0) {
            mediaCoverSeq_ = 1;
            mediaCover_ = clipThumb(mediaDemoCover_);
        }
        mediaAutoCheck();
        return;
    }
    if (!mediaDemo_) media_.start();
    MediaSnapshot snap;
    bool changed = media_.read(snap);
    int seq = media_.coverSeq();
    if (seq != mediaCoverSeq_) {
        mediaCoverSeq_ = seq;
        mediaDecodeCover(media_.coverBytes());
        changed = true;
    }
    if (!changed) return;
    mediaSt_ = snap;
    mediaAutoCheck();
    paint();
}

void Island::drawHome(float alpha) {
    Box b = islandBox();
    HomeLayout H = homeLayout(b);

    // ---- 播放卡（原版 MediaCard：144×156，页面内 x=0,y=10；不画底板，直接嵌在玻璃上）----
    MediaLayout L = mediaLayout(b);
    float hh = (std::max)(0.0f, mediaHov_);   // 原版 h = max(0, _hov.x)，不做上钳制
    float hs = hh;
    bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
    bool playing = hasTitle && mediaSt_.playing;
    float cov = L.coverSize;
    float bx0 = L.ccx - cov / 2, by0 = L.coverCy - cov / 2;

    // 悬停时封面身后透出主色柔光（径向中心 mean+6、椭圆 adjusted(-10,-6,10,14)，半径 0.8*封面宽）
    if (hh > 0.01f && mediaCover_) {
        unsigned rgb = mediaGlow_ & 0xFFFFFF;
        gfx_.fillGlow(L.ccx, L.coverCy + 4.0f, cov / 2 + 10.0f, cov / 2 + 10.0f, cov * 0.8f,
                      rgba(rgb, 150.0f / 255.0f * hh * alpha), rgba(rgb, 0.0f), 0.0f, 2.0f);
    }
    if (mediaCover_) {
        float rad = 13.0f * (cov / 58.0f);
        gfx_.pushRoundedClip(bx0, by0, cov, cov, rad);
        gfx_.drawBitmap(mediaCover_, bx0, by0, cov, cov, alpha);
        gfx_.popRoundedClip();
    } else {
        float rad = 13.0f * (cov / 58.0f);
        gfx_.fillRounded(bx0, by0, cov, cov, rad, theme().card(alpha * 1.6f));
        gfx_.icon(L"\uE8D6", L.ccx, L.coverCy, 22.0f * (cov / 58.0f), theme().text(0.6f * alpha));
    }

    // 标题压在封面下沿居中，向两侧延伸（限 CoverTitle 宽 124 内，elide 限宽 88），四向阴影垫底
    {
        std::wstring ttext = hasTitle ? mediaSt_.title : L"未在播放";
        if (hasTitle && !mediaSt_.artist.empty()) ttext += L"  ·  " + mediaSt_.artist;
        float maxw = L.tw - 16.0f - 20.0f;
        float twpx = gfx_.textWidth(ttext, 13.5f, 600);
        std::wstring shown = twpx > maxw ? glyphElide(gfx_, ttext, 13.5f, 600, maxw) : ttext;
        float ty = by0 + cov - 12.0f;
        float th_ = 28.0f;
        Color sh = theme().dark ? rgba(0x000000, 120.0f / 255.0f * alpha) : rgba(0xFFFFFF, 170.0f / 255.0f * alpha);
        gfx_.text(shown, L.tx0, ty + 1.0f, L.tw, th_, 13.5f, 600, sh, 1, 1);
        gfx_.text(shown, L.tx0 + 1.0f, ty, L.tw, th_, 13.5f, 600, sh, 1, 1);
        gfx_.text(shown, L.tx0 - 1.0f, ty, L.tw, th_, 13.5f, 600, sh, 1, 1);
        gfx_.text(shown, L.tx0, ty - 1.0f, L.tw, th_, 13.5f, 600, sh, 1, 1);
        gfx_.text(shown, L.tx0, ty, L.tw, th_, 13.5f, 600, theme().text(alpha), 1, 1);
    }

    // 进度条 + 时间（Progress 124×22：条心卡顶+94，文字区卡顶+98..110）
    float curPos = (float)mediaCurPos();
    float dur = hasTitle ? (float)mediaSt_.dur : 0.0f;
    float th = 4.0f + 3.0f * hs;
    gfx_.fillRounded(L.tx0, L.barCy - th / 2, L.tw, th, th / 2, theme().track_c(alpha));
    if (dur > 0) {
        float fw = (std::min)(L.tw, (std::max)(th, L.tw * (curPos / dur)));
        gfx_.fillRounded(L.tx0, L.barCy - th / 2, fw, th, th / 2, theme().text((0.85f + 0.15f * hs) * alpha));
    }
    gfx_.text(fmtTime(curPos), L.tx0, L.cy0 + 98, 60, 12, 10.5f, 400, theme().text3(alpha), 0, 0);
    if (dur > 0) gfx_.text(fmtTime(dur), L.tx0 + L.tw - 60, L.cy0 + 98, 60, 12, 10.5f, 400, theme().text3(alpha), 2, 0);

    // 播放控制（原版 IconButton Hoverable：prev/play/next 中心 page(27/72/117,140) → ccx±45、btnCy；含 hover/press 弹簧）
    float ccx = L.ccx, by = L.btnCy;
    for (int bi = 0; bi < 3; ++bi) {
        int idx = bi == 0 ? 1 : (bi == 1 ? 0 : 2);
        bool filled = idx == 1;
        float bcx = ccx + (idx == 0 ? -45.0f : (idx == 2 ? 45.0f : 0.0f));
        const wchar_t* glyph = idx == 1 ? (playing ? L"\uE769" : L"\uE768") : (idx == 0 ? L"\uE892" : L"\uE893");
        float iconPx = idx == 1 ? 18.0f : 15.0f;
        float sc = 1.0f - 0.06f * mediaBtnPress_[idx].x;
        if (filled) {
            gfx_.fillCircle(bcx, by, 19.0f * sc, theme().card(alpha));
        } else {
            float hv = mediaBtnHov_[idx].x;
            if (hv > 0.01f) gfx_.fillCircle(bcx, by, 16.0f * sc, theme().hover_c(alpha * hv));
        }
        gfx_.icon(glyph, bcx, by, iconPx * sc, theme().text(0.9f * alpha));
    }

    // ---- 小形象（页面内 x=156, y=0, 188×176，中心 = 页面原点 + (250,88)；paint 点为中心 -4）----
    float petCx = H.petCx;
    float petCy = H.petCy;
    POINT cur{};
    GetCursorPos(&cur);
    // 真实窗口原点（控制中心/贴边/拖动后都正确），而不是假设主屏水平居中
    float winX0 = posX_ / dpi_, winY0 = posY_ / dpi_;
    float curDx = (float)cur.x / dpi_, curDy = (float)cur.y / dpi_;
    float lookX = curDx - (winX0 + petCx);
    float lookY = curDy - (winY0 + petCy);
    // 原版：self._pressing or self.rect().adjusted(-24,-24,24,24).contains(global cursor)
    bool isNear = petPressing_ || (curDx >= winX0 + H.petX - 24.0f && curDx <= winX0 + H.petX + H.petW + 24.0f &&
                                   curDy >= winY0 + H.petY - 24.0f && curDy <= winY0 + H.petY + H.petH + 24.0f);
    petHome_.draw(gfx_, petCx, petCy - 4.0f, 2.3f, alpha, lookX, lookY, isNear);

    // ---- 四个快捷操作（页面内 grid x=356, y=0, 150×176；2×2 Action 72/71×58，x 偏移 0/79，y 偏移 17/99）----
    bool mutedNow = audio_.ok() && audio_.muted();
    const wchar_t* glyphs[4] = {pinned_ ? L"\uE77A" : L"\uE718", L"\uE8B0",
                                mutedNow ? L"\uE74F" : L"\uE767", L"\uE720"};
    const wchar_t* labels[4] = {L"保持展开", L"可穿透", mutedNow ? L"开启声音" : L"静音",
                                live_.running() ? L"聆听中" : L"实时字幕"};
    bool states[4] = {pinned_, clickThrough_, mutedNow, live_.running()};
    for (int i = 0; i < 4; ++i) {
        float aw = H.actW[i], ah = H.actH[i];
        float ax = H.gridX + H.actX[i];
        float ay = H.gridY + H.actY[i];
        float sc = 1.0f - 0.06f * homeActPress_[i].x;
        float hov = homeActHov_[i].x;
        float rcX = ax + 1.0f, rcY = ay + 1.0f, rcW = aw - 2.0f, rcH = ah - 2.0f;
        float cxm = ax + aw / 2.0f, cym = ay + ah / 2.0f;
        // 原版 Action：r=rect().adjusted(1,1,-1,-1) 绕 r.center 按 press_scale 缩放
        if (hov > 0.01f) {
            gfx_.fillRounded(cxm - rcW * sc / 2.0f, cym - rcH * sc / 2.0f, rcW * sc, rcH * sc, 16.0f * sc,
                             theme().hover_c(alpha * hov));
        }
        gfx_.icon(glyphs[i], cxm, cym - 9.0f * sc, 18.0f * sc,
                  states[i] ? theme().on_color(alpha) : theme().text(0.9f * alpha));
        gfx_.text(labels[i], cxm - (rcW * sc) / 2.0f, cym + 13.0f * sc - 9.0f * sc, rcW * sc, 18.0f * sc,
                  11.5f * sc, states[i] ? 600 : 500,
                  states[i] ? theme().on_color(alpha) : theme().text2(alpha), 1, 1);
    }
}
// ---------------- 快速启动页 ----------------

void Island::loadLauncher() {
    launchLoaded_ = true;
    for (auto& e : launchItems_) {
        if (e.bmp) { e.bmp->Release(); e.bmp = nullptr; }
        if (e.ico) { DestroyIcon(e.ico); e.ico = nullptr; }
    }
    launchItems_.clear();
    launchHover_ = -1;
    launchCell_ = -1;
    launchDelHot_ = false;
    if (!cfg_) return;

    const js::Value* ln = cfg_->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr) return;
    for (const auto& o : ln->arr) {
        const std::string ps = o.strOr("path", "");
        if (ps.empty()) continue;
        std::wstring p = utf8toW(ps);
        while (!p.empty() && (p.front() == L'"' || p.front() == L' ')) p.erase(p.begin());
        while (!p.empty() && (p.back() == L'"' || p.back() == L' ')) p.pop_back();
        if (p.empty()) continue;
        // Win32 Shell API（SHGetFileInfo / ExtractIconEx）不认正斜杠，原版 _win_norm 同样处理
        if (p.rfind(L"shell:", 0) != 0 && p.rfind(L"::", 0) != 0)
            for (auto& c : p) if (c == L'/') c = L'\\';

        LaunchEntry e;
        e.path = p;
        e.name = utf8toW(o.strOr("name", ""));
        if (e.name.empty()) {
            size_t s = p.find_last_of(L"\\/");
            std::wstring base = s == std::wstring::npos ? p : p.substr(s + 1);
            size_t d = base.find_last_of(L'.');
            e.name = (d != std::wstring::npos && d > 0) ? base.substr(0, d) : base;
        }
        DWORD attr = GetFileAttributesW(p.c_str());
        e.folder = o.strOr("kind", "") == "folder" || (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
        std::wstring ic = utf8toW(o.strOr("icon", ""));
        if (!ic.empty() && GetFileAttributesW(ic.c_str()) != INVALID_FILE_ATTRIBUTES)
            e.ico = loadIconShared(ic, false);
        std::wstring ex = utf8toW(o.strOr("exe", ""));
        if (!e.ico && !ex.empty() && GetFileAttributesW(ex.c_str()) != INVALID_FILE_ATTRIBUTES)
            e.ico = loadIconShared(ex, false);
        if (!e.ico) e.ico = loadIconShared(p, e.folder);
        launchItems_.push_back(e);
    }
    launchScroll_ = 0;
    if (_wgetenv(L"WISLAND_LAUNCHDBG")) {
        std::ofstream f("D:\\wisland-cpp\\shots\\launch_dbg.txt");
        for (const auto& e : launchItems_)
            f << wToUtf8(e.name) << " | " << wToUtf8(e.path) << " | folder=" << e.folder
              << " | ico=" << (void*)e.ico << "\n";
        f.close();
    }
}

void Island::launchItem(int idx) {
    if (idx < 0 || idx >= (int)launchItems_.size()) return;
    const LaunchEntry& e = launchItems_[idx];
    if (e.path.empty()) return;
    ShellExecuteW(hwnd_, L"open", e.path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void Island::removeLauncherItem(int idx) {
    if (!cfg_ || idx < 0) return;
    js::Value* ln = cfg_->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr || idx >= (int)ln->arr.size()) return;
    ln->arr.erase(ln->arr.begin() + idx);
    cfg_->save();
    loadLauncher();
    if (onLauncherChanged_) onLauncherChanged_();
}

// 原版 ui/pages/launch.py：vbox(hbox(count, None, dock_btn, dock_cfg_btn, add_app_btn, add_dir_btn, spacing=6), grid, spacing=8)
// 工具条高 28，网格 4 列、间距 8、卡片高 84、左右各留 12、滚动区右侧再留 4，下方留 8
Island::LaunchUi Island::launchUi(Box b) const {
    LaunchUi L;
    L.x0 = b.x + 12.0f;
    L.x1 = b.x + b.w - 12.0f;
    L.top = b.y + 54.0f;
    L.toolbarH = ui::kPillH;
    L.gap = 8.0f;
    L.ch = 84.0f;
    L.dockOn = cfgB("dock.enabled", false);
    L.dockLabel = L.dockOn ? L"底部 Dock · 开" : L"开启底部 Dock";
    // PillButton：宽 = textWidth(12.5 Medium) + 26 + (glyph ? 20 : 0)
    L.dockW = gfx_.textWidth(L.dockLabel, 12.5f, 500) + 46.0f;
    L.addAppW = gfx_.textWidth(L"添加应用", 12.5f, 500) + 46.0f;
    L.addDirW = gfx_.textWidth(L"添加文件夹", 12.5f, 500) + 46.0f;
    L.addDirX = L.x1 - L.addDirW;
    L.addAppX = L.addDirX - 6.0f - L.addAppW;
    L.gearX = L.addAppX - 6.0f - 28.0f;
    L.dockX = L.gearX - 6.0f - L.dockW;
    L.gridX = L.x0;
    L.gridY = L.top + L.toolbarH + 8.0f;
    L.cw = (L.x1 - 4.0f - L.gridX - L.gap * 3.0f) / 4.0f;
    L.viewH = (std::max)(84.0f, contentHeight() - L.toolbarH - 10.0f);
    return L;
}

void Island::launchAddPath(const std::wstring& npIn, bool folderIn) {
    launchAddPaths({npIn});
}

void Island::launchAddPaths(const std::vector<std::wstring>& paths) {
    if (paths.empty() || !cfg_) return;
    js::Value* ln = cfg_->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr) {
        js::Value a;
        a.type = js::Value::Type::Arr;
        cfg_->root.set("launcher", a);
        ln = cfg_->root.path("launcher");
        if (!ln) return;
    }
    auto normKey = [](const std::wstring& p) {
        std::wstring s = p;
        for (auto& c : s) {
            if (c == L'/') c = L'\\';
            if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        }
        while (s.size() > 1 && s.back() == L'\\') s.pop_back();
        return s;
    };
    std::unordered_map<std::wstring, bool> existing;
    for (const auto& o : ln->arr) existing[normKey(utf8toW(o.strOr("path", "")))] = true;
    int added = 0;
    for (const auto& npRaw : paths) {
        if (npRaw.empty()) continue;
        DWORD attr = GetFileAttributesW(npRaw.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) continue;
        bool folder = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        std::wstring key = normKey(npRaw);
        if (existing.count(key)) continue;
        existing[key] = true;
        js::Value o;
        o.type = js::Value::Type::Obj;
        std::wstring base = npRaw;
        while (base.size() > 1 && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
        std::wstring bn = base;
        size_t s = bn.find_last_of(L"\\/");
        if (s != std::wstring::npos) bn = bn.substr(s + 1);
        std::wstring nm = bn;
        std::wstring low = bn;
        for (auto& c : low) c = (wchar_t)towlower(c);
        if (!folder) {
            size_t d = nm.find_last_of(L'.');
            bool stripExt = d != std::wstring::npos && d > 0 &&
                            (low.size() > d && (low.substr(d) == L".lnk" || low.substr(d) == L".url" ||
                                                low.substr(d) == L".exe" || low.substr(d) == L".bat" ||
                                                low.substr(d) == L".cmd"));
            if (stripExt) nm = nm.substr(0, d);
            if (low.size() >= 4 && low.substr(low.size() - 4) == L".exe")
                o.set("exe", js::Value::string(wToUtf8(bn)));
        }
        o.set("name", js::Value::string(wToUtf8(nm)));
        o.set("path", js::Value::string(wToUtf8(npRaw)));
        if (folder) o.set("kind", js::Value::string("folder"));
        ln->arr.push_back(o);
        ++added;
    }
    if (!added) return;
    cfg_->save();
    launchScroll_ = 0;
    loadLauncher();
    if (onLauncherChanged_) onLauncherChanged_();
    paint();
}

void Island::launchAddApps() {
    OPENFILENAMEW ofn{};
    wchar_t buf[4096]{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"应用与快捷方式\0*.exe;*.lnk;*.url;*.bat;*.cmd\0所有文件\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 4096;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    if (!GetOpenFileNameW(&ofn)) return;
    // 多选时 buf 为「目录\0文件1\0文件2\0…」
    const wchar_t* p = buf;
    std::wstring dir = p;
    p += dir.size() + 1;
    if (*p == 0) {
        launchAddPath(dir, false);
        return;
    }
    while (*p) {
        std::wstring f = p;
        p += f.size() + 1;
        if (!dir.empty() && dir.back() != L'\\') dir += L'\\';
        launchAddPath(dir + f, false);
    }
}

void Island::launchAddFolder() {
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd_;
    bi.lpszTitle = L"选择要添加到快速启动的文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH]{};
    BOOL ok = SHGetPathFromIDListW(pidl, path);
    CoTaskMemFree(pidl);
    if (ok && path[0]) launchAddPaths({path});
}

void Island::launchReveal(int idx) {
    if (idx < 0 || idx >= (int)launchItems_.size()) return;
    std::wstring p = launchItems_[idx].path;
    if (p.empty()) return;
    DWORD attr = GetFileAttributesW(p.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        std::wstring args = L"/select,\"" + p + L"\"";
        ShellExecuteW(hwnd_, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        size_t s = p.find_last_of(L"\\/");
        if (s != std::wstring::npos) {
            std::wstring dir = p.substr(0, s);
            if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES)
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
}

void Island::launchMoveFirst(int idx) {
    if (!cfg_ || idx <= 0) return;
    js::Value* ln = cfg_->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr || idx >= (int)ln->arr.size()) return;
    js::Value v = ln->arr[idx];
    ln->arr.erase(ln->arr.begin() + idx);
    ln->arr.insert(ln->arr.begin(), v);
    cfg_->save();
    loadLauncher();
    if (onLauncherChanged_) onLauncherChanged_();
    paint();
}

void Island::launchRenameBegin(int idx) {
    if (idx < 0 || idx >= (int)launchItems_.size()) return;
    launchRenaming_ = true;
    launchRenameIdx_ = idx;
    launchRenameText_ = launchItems_[idx].name;
    launchRenameFresh_ = true;
    expandIsland();
    requestFocus();
    paint();
}

void Island::launchRenameCommit() {
    if (!launchRenaming_) return;
    std::wstring name = launchRenameText_;
    size_t a = name.find_first_not_of(L" \t"), b = name.find_last_not_of(L" \t");
    name = a == std::wstring::npos ? L"" : name.substr(a, b - a + 1);
    int idx = launchRenameIdx_;
    launchRenaming_ = false;
    launchRenameIdx_ = -1;
    launchRenameFresh_ = false;
    releaseFocus();
    if (!name.empty() && cfg_) {
        js::Value* ln = cfg_->root.path("launcher");
        if (ln && ln->type == js::Value::Type::Arr && idx >= 0 && idx < (int)ln->arr.size()) {
            ln->arr[idx].set("name", js::Value::string(wToUtf8(name)));
            cfg_->save();
            loadLauncher();
            if (onLauncherChanged_) onLauncherChanged_();
        }
    }
    paint();
}

void Island::launchRenameCancel() {
    if (!launchRenaming_) return;
    launchRenaming_ = false;
    launchRenameIdx_ = -1;
    launchRenameFresh_ = false;
    releaseFocus();
    paint();
}

void Island::launchTileMenu(int idx) {
    if (idx < 0 || idx >= (int)launchItems_.size()) return;
    POINT pt{};
    GetCursorPos(&pt);
    std::vector<StyledMenuItem> items;
    {
        StyledMenuItem it;
        it.text = launchItems_[idx].folder ? L"打开文件夹" : L"启动";
        it.action = [this, idx]() { launchItem(idx); };
        items.push_back(std::move(it));
    }
    {
        StyledMenuItem it;
        it.text = L"在资源管理器中显示";
        it.action = [this, idx]() { launchReveal(idx); };
        items.push_back(std::move(it));
    }
    if (idx > 0) {
        StyledMenuItem it;
        it.text = L"移到最前";
        it.action = [this, idx]() { launchMoveFirst(idx); };
        items.push_back(std::move(it));
    }
    {
        StyledMenuItem it;
        it.text = L"重命名";
        it.action = [this, idx]() { launchRenameBegin(idx); };
        items.push_back(std::move(it));
    }
    {
        StyledMenuItem sep;
        sep.separator = true;
        items.push_back(std::move(sep));
    }
    {
        StyledMenuItem it;
        it.text = L"移除";
        it.action = [this, idx]() { removeLauncherItem(idx); };
        items.push_back(std::move(it));
    }
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}

void Island::drawLaunch(float alpha) {
    if (!launchLoaded_) loadLauncher();
    Box b = islandBox();
    LaunchUi L = launchUi(b);
    const float gap = L.gap, ch = L.ch, cw = L.cw;
    const int n = (int)launchItems_.size();
    const Color t1 = theme().text(alpha), t3 = theme().text3(alpha);

    // ---------- 顶部工具条 ----------
    {
        const float by = L.top, bh = L.toolbarH;
        auto pill = [&](float x, float w, const std::wstring& text, int glyph, bool primary, bool hot) {
            Color bg = primary ? theme().fill_c(alpha) : theme().card((1.0f + 0.6f * (hot ? 1.0f : 0.0f)) * alpha);
            Color fg;
            if (primary) {
                float lum = 0.299f * bg.r + 0.587f * bg.g + 0.114f * bg.b;
                fg = (lum > 0.62f) ? rgba(0x141418, alpha) : rgba(0xFFFFFF, alpha);
            } else {
                fg = theme().text(0.92f * alpha);
            }
            gfx_.fillRounded(x, by, w, bh, ui::kPillR, bg);
            float tx = x + 1.0f + 13.0f;
            const float cy = by + bh * 0.5f;
            if (glyph == 0) {  // apps：PillButton icon_font(13) G.APPS
                gfx_.icon(L"\uECA5", tx + 8.0f, cy, 13.0f, fg);
                tx += 20.0f;
            } else if (glyph == 1) {  // plus G.ADD
                gfx_.icon(L"\uE710", tx + 8.0f, cy, 13.0f, fg);
                tx += 20.0f;
            } else if (glyph == 2) {  // folder G.FOLDER
                gfx_.icon(L"\uE8B7", tx + 8.0f, cy, 13.0f, fg);
                tx += 20.0f;
            }
            float tw = x + w - 1.0f - tx - 11.0f;
            if (tw > 4.0f) gfx_.text(wbElideRight(gfx_, text, 12.5f, 500, tw), tx, by, tw, bh, 12.5f, 500, fg, 0, 1);
        };
        // 计数文字（左）
        std::wstring cnt = n > 0 ? (L"共 " + std::to_wstring(n) + L" 项 · 支持拖放应用与文件夹")
                                 : std::wstring(L"拖放应用图标或文件夹即可启动");
        float cntW = (std::max)(0.0f, L.dockX - 6.0f - L.x0);
        if (cntW > 10.0f)
            gfx_.text(wbElideRight(gfx_, cnt, 11.5f, 400, cntW), L.x0, by, cntW, bh, 11.5f, 400, t3, 0, 1);
        // 底部 Dock 开关（主按钮：开启时白底深字）
        pill(L.dockX, L.dockW, L.dockLabel, 0, L.dockOn, launchHover_ == 0);
        // Dock 设置齿轮（IconButton 28×28，glyph 12）
        {
            float cx = L.gearX + 14.0f, cy = by + bh * 0.5f;
            if (launchHover_ == 1) drawIconButtonBg(gfx_, cx, cy, alpha, true);
            else drawIconButtonBg(gfx_, cx, cy, alpha, false);
            drawGearIcon(gfx_, cx, cy, 12.0f, theme().text(0.9f * alpha));
        }
        pill(L.addAppX, L.addAppW, L"添加应用", 1, false, launchHover_ == 2);
        pill(L.addDirX, L.addDirW, L"添加文件夹", 2, false, launchHover_ == 3);
    }

    // ---------- 应用网格 ----------
    const float gridTop = L.gridY;
    const float viewH = L.viewH;
    const int rows = (n + 3) / 4;
    const float contentH = rows > 0 ? rows * ch + (rows - 1) * gap : 0.0f;
    const float maxScroll = (std::max)(0.0f, contentH - viewH);
    if ((float)launchScroll_ > maxScroll) launchScroll_ = (int)maxScroll;
    if (launchScroll_ < 0) launchScroll_ = 0;

    gfx_.pushClip(L.gridX - 4.0f, gridTop - 2.0f, cw * 4 + gap * 3 + 12.0f, viewH + 4.0f);
    for (int i = 0; i < n; ++i) {
        int col = i % 4, row = i / 4;
        float x = L.gridX + col * (cw + gap);
        float y = gridTop + row * (ch + gap) - launchScroll_;
        if (y + ch < gridTop - 6.0f || y > gridTop + viewH + 6.0f) continue;
        float hv = launchHoverA_[i % 64];
        // 卡片底：圆角 14，常驻 card(0.7)，悬停增亮 +0.7
        float tx = x + 1.0f, ty = y + 1.0f, tw = cw - 2.0f, th = ch - 2.0f;
        gfx_.fillRounded(tx, ty, tw, th, ui::kCardR, theme().card((0.7f + 0.7f * hv) * alpha));
        LaunchEntry& e = launchItems_[i];
        if (!e.bmp && e.ico) e.bmp = gfx_.iconBitmap(e.ico, 96);
        const float ic = 38.0f;
        float icx = x + cw * 0.5f - ic * 0.5f, icy = ty + 9.0f;
        if (e.bmp) {
            gfx_.drawBitmap(e.bmp, icx, icy, ic, ic, alpha);
        } else {
            gfx_.fillRounded(icx, icy, ic, ic, 10.0f, theme().card(alpha));
            std::wstring one = e.name.empty() ? L"?" : e.name.substr(0, 1);
            gfx_.text(one, icx, icy, ic, ic, 17.0f, 600, theme().text(0.9f * alpha), 1, 1);
        }
        // 名称：12px Medium，theme.text()，居中，超宽省略
        float nx = tx + 6.0f, nw = tw - 12.0f;
        std::wstring nm = wbElideRight(gfx_, e.name, 12.0f, 500, nw);
        gfx_.text(nm, nx, ty + th - 28.0f, nw, 22.0f, 12.0f, 500, t1, 1, 1);
        if (launchRenaming_ && launchRenameIdx_ == i) {
            float fx = tx + 5.0f, fy = ty + th - 32.0f, fw = tw - 10.0f, fh = 26.0f;
            gfx_.fillRounded(fx, fy, fw, fh, 7.0f, theme().card(alpha));
            gfx_.strokeRounded(fx, fy, fw, fh, 7.0f, 1.4f, theme().fill_c(alpha));
            std::wstring shown = launchRenameText_;
            float textW = gfx_.textWidth(shown, 12.0f, 500);
            float useW = (std::max)(0.0f, fw - 12.0f);
            std::wstring vis = shown;
            while (!vis.empty() && gfx_.textWidth(vis, 12.0f, 500) > useW) vis.erase(vis.begin());
            float vw = gfx_.textWidth(vis, 12.0f, 500);
            gfx_.text(vis, fx + 6.0f, fy, useW, fh, 12.0f, 500, t1, 0, 1);
            float cx = fx + 6.0f + vw + 1.0f;
            if (cx < fx + fw - 5.0f)
                gfx_.fillRect(cx, fy + 6.0f, 1.3f, fh - 12.0f, theme().text(0.85f * alpha));
            (void)textW;
        }
        // 悬停时右上角删除钮：(width-24, 5, 19, 19)
        if (hv > 0.06f) {
            float dx = tx + tw - 24.0f, dy = ty + 5.0f;
            float cx = dx + 9.5f, cy = dy + 9.5f;
            bool hot = (launchCell_ == i) && launchDelHot_;
            float da = clampf((hv - 0.06f) / 0.5f, 0.f, 1.f);
            if (hot) gfx_.fillCircle(cx, cy, 9.5f, theme().hover_c(alpha));
            else gfx_.fillCircle(cx, cy, 9.5f, theme().card(0.9f * da * alpha));
            Color xc = theme().text((hot ? 0.95f : 0.55f * da) * alpha);
            gfx_.polyline({{cx - 3.3f, cy - 3.3f}, {cx + 3.3f, cy + 3.3f}}, 1.5f, xc);
            gfx_.polyline({{cx + 3.3f, cy - 3.3f}, {cx - 3.3f, cy + 3.3f}}, 1.5f, xc);
        }
    }
    gfx_.popClip();

    if (n == 0) {
        float gw = cw * 4 + gap * 3;
        gfx_.text(L"将桌面应用图标、快捷方式或文件夹拖放到此处", L.gridX, gridTop + viewH * 0.30f, gw, 44.0f,
                  13.0f, 400, t3, 1, 1, true);
    }
}


// ---------------- 控制页图标 ----------------
// 屏幕亮度（Dxva2，动态加载），失败返回 -1
struct PhysMon {
    HANDLE h;
    wchar_t desc[128];
};
static BOOL CALLBACK collectMonProc(HMONITOR m, HDC, LPRECT, LPARAM lp) {
    ((std::vector<HMONITOR>*)lp)->push_back(m);
    return TRUE;
}
static std::vector<HMONITOR> allDisplayMonitors() {
    std::vector<HMONITOR> v;
    EnumDisplayMonitors(nullptr, nullptr, collectMonProc, (LPARAM)&v);
    return v;
}
// 原版 BrightnessService：硬件亮度不可用时用 GDI GammaRamp 软件调光兜底
static int g_gammaBright = 100;
static bool g_brightHardware = true;
static bool gammaSetBrightness(int pct) {
    HDC hdc = GetDC(nullptr);
    if (!hdc) return false;
    double scale = 0.35 + 0.65 * ((double)(std::max)(0, (std::min)(100, pct)) / 100.0);
    WORD ramp[256 * 3];
    for (int i = 0; i < 256; ++i) {
        int v = (int)((double)i * 257.0 * scale);
        if (v < 0) v = 0;
        if (v > 65535) v = 65535;
        ramp[i] = (WORD)v;
        ramp[256 + i] = (WORD)v;
        ramp[512 + i] = (WORD)v;
    }
    BOOL ok = SetDeviceGammaRamp(hdc, ramp);
    ReleaseDC(nullptr, hdc);
    return ok != FALSE;
}

static int metricBrightness() {
    static HMODULE dll = nullptr;
    static BOOL(WINAPI * pCount)(HMONITOR, LPDWORD) = nullptr;
    static BOOL(WINAPI * pGet)(HMONITOR, DWORD, PhysMon*) = nullptr;
    static BOOL(WINAPI * pBright)(HANDLE, LPDWORD, LPDWORD, LPDWORD) = nullptr;
    static BOOL(WINAPI * pVcpGet)(HANDLE, BYTE, LPDWORD, LPDWORD, LPDWORD) = nullptr;
    static BOOL(WINAPI * pFree)(DWORD, PhysMon*) = nullptr;
    if (!dll) {
        dll = LoadLibraryExW(L"dxva2.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dll) {
            pCount = (BOOL(WINAPI*)(HMONITOR, LPDWORD))GetProcAddress(dll, "GetNumberOfPhysicalMonitorsFromHMONITOR");
            pGet = (BOOL(WINAPI*)(HMONITOR, DWORD, PhysMon*))GetProcAddress(dll, "GetPhysicalMonitorsFromHMONITOR");
            pBright = (BOOL(WINAPI*)(HANDLE, LPDWORD, LPDWORD, LPDWORD))GetProcAddress(dll, "GetMonitorBrightness");
            pVcpGet = (BOOL(WINAPI*)(HANDLE, BYTE, LPDWORD, LPDWORD, LPDWORD))GetProcAddress(dll, "GetVCPFeatureAndVCPFeatureReply");
            pFree = (BOOL(WINAPI*)(DWORD, PhysMon*))GetProcAddress(dll, "DestroyPhysicalMonitors");
        }
    }
    if (!pCount || !pGet || !pBright) return -1;
    int sum = 0, n = 0;
    for (HMONITOR mon : allDisplayMonitors()) {
        DWORD cnt = 0;
        if (!pCount(mon, &cnt) || cnt == 0) continue;
        std::vector<PhysMon> ms(cnt);
        if (!pGet(mon, cnt, ms.data())) continue;
        for (DWORD i = 0; i < cnt; ++i) {
            DWORD lo = 0, hi = 0, cur = 0;
            bool got = false;
            int val = 0;
            if (pBright(ms[i].h, &lo, &cur, &hi) && hi > lo) {
                val = (int)((cur - lo) * 100 / (hi - lo));
                got = true;
            } else if (pVcpGet) {
                DWORD ct = 0, cmax = 0;
                if (pVcpGet(ms[i].h, 0x10, &ct, &cur, &cmax) && cmax > 0) {
                    val = (int)((DWORD)((unsigned long long)cur * 100 / cmax));
                    got = true;
                }
            }
            if (got) {
                sum += val;
                ++n;
            }
        }
        if (pFree) pFree(cnt, ms.data());
    }
    g_brightHardware = n > 0;
    return g_brightHardware ? sum / n : g_gammaBright;
}

// 对齐原版 ctx.brightness.set(None, v)：优先 Twinkle Tray（若运行且已配置），否则直连物理亮度
static std::wstring twinkleExe(Config* cfg);
static bool twinkleRunning();
static bool twinkleRun(const std::wstring& exe, const std::wstring& args, bool launchApp = false);
static bool twinkleLaunched = false;
static bool metricSetBrightness(int pct, Config* cfg) {
    int v100 = (std::max)(0, (std::min)(100, pct));
    std::wstring tex = twinkleExe(cfg);
    if (!tex.empty() && twinkleRunning()) {
        if (twinkleRun(tex, L"--All --Set=" + std::to_wstring(v100))) return true;
    }
    static HMODULE dll = nullptr;
    static BOOL(WINAPI * pCount)(HMONITOR, LPDWORD) = nullptr;
    static BOOL(WINAPI * pGet)(HMONITOR, DWORD, PhysMon*) = nullptr;
    static BOOL(WINAPI * pSet)(HANDLE, DWORD) = nullptr;
    static BOOL(WINAPI * pVcpSet)(HANDLE, BYTE, DWORD) = nullptr;
    static BOOL(WINAPI * pFree)(DWORD, PhysMon*) = nullptr;
    if (!dll) {
        dll = LoadLibraryExW(L"dxva2.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dll) {
            pCount = (BOOL(WINAPI*)(HMONITOR, LPDWORD))GetProcAddress(dll, "GetNumberOfPhysicalMonitorsFromHMONITOR");
            pGet = (BOOL(WINAPI*)(HMONITOR, DWORD, PhysMon*))GetProcAddress(dll, "GetPhysicalMonitorsFromHMONITOR");
            pSet = (BOOL(WINAPI*)(HANDLE, DWORD))GetProcAddress(dll, "SetMonitorBrightness");
            pVcpSet = (BOOL(WINAPI*)(HANDLE, BYTE, DWORD))GetProcAddress(dll, "SetVCPFeature");
            pFree = (BOOL(WINAPI*)(DWORD, PhysMon*))GetProcAddress(dll, "DestroyPhysicalMonitors");
        }
    }
    if (!pCount || !pGet || !pSet) {
        g_brightHardware = false;
        g_gammaBright = v100;
        gammaSetBrightness(v100);
        return true;
    }
    bool any = false, hw = false;
    typedef BOOL(WINAPI * GetBrightProc)(HANDLE, LPDWORD, LPDWORD, LPDWORD);
    static GetBrightProc pGetB = nullptr;
    if (!pGetB) pGetB = (GetBrightProc)GetProcAddress(dll, "GetMonitorBrightness");
    for (HMONITOR mon : allDisplayMonitors()) {
        DWORD cnt = 0;
        if (!pCount(mon, &cnt) || cnt == 0) continue;
        std::vector<PhysMon> ms(cnt);
        if (!pGet(mon, cnt, ms.data())) continue;
        DWORD lo = 0, hi = 0, cur = 0;
        for (DWORD i = 0; i < cnt; ++i) {
            if (pGetB && pGetB(ms[i].h, &lo, &cur, &hi) && hi > lo) {
                hw = true;
                DWORD v = lo + (DWORD)((hi - lo) * (DWORD)v100 / 100);
                if (pSet(ms[i].h, v)) any = true;
            } else if (pVcpSet) {
                hw = true;
                if (pVcpSet(ms[i].h, 0x10, (DWORD)v100)) any = true;
            }
        }
        if (pFree) pFree(cnt, ms.data());
    }
    if (hw) return any;
    // 硬件不支持时与原版一致回退到 GDI GammaRamp 软件调光，并尝试一次拉起 Twinkle Tray
    g_brightHardware = false;
    g_gammaBright = v100;
    if (!tex.empty() && !twinkleLaunched) {
        twinkleLaunched = true;
        twinkleRun(tex, L"", true);
    }
    gammaSetBrightness(v100);
    return true;
}
// 对齐原版 services/audio.py：Twinkle Tray 集成（brightness.twinkle）
static std::wstring expandEnvPathW(std::wstring p) {
    if (p.empty()) return L"";
    for (auto& c : p)
        if (c == L'/') c = L'\\';
    wchar_t buf[4096]{};
    DWORD n = ExpandEnvironmentStringsW(p.c_str(), buf, 4096);
    if (n > 0 && n < 4096) p = buf;
    return p;
}
static bool twinkleRunning() {
    static ULONGLONG lastAt = 0;
    static bool lastVal = false;
    ULONGLONG now = GetTickCount64();
    if (lastAt && now - lastAt < 10000) return lastVal;
    lastAt = now;
    lastVal = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                std::wstring nm = pe.szExeFile;
                for (auto& c : nm) c = (wchar_t)towlower(c);
                if (nm.find(L"twinkle") != std::wstring::npos) {
                    lastVal = true;
                    break;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    return lastVal;
}
static std::wstring twinkleExe(Config* cfg) {
    if (!cfg) return L"";
    std::wstring p = expandEnvPathW(utf8toW(cfg->snapshot().strOr("brightness.twinkle", "")));
    if (!p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    return L"";
}
static bool twinkleRun(const std::wstring& exe, const std::wstring& args, bool launchApp) {
    if (exe.empty()) return false;
    std::wstring cmd = L"\"" + exe + L"\"";
    if (!args.empty()) cmd += L" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring cwd = exe;
    size_t sl = cwd.find_last_of(L'\\');
    if (sl != std::wstring::npos) cwd = cwd.substr(0, sl);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd.c_str(), &si, &pi)) return false;
    if (launchApp) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    DWORD wr = WaitForSingleObject(pi.hProcess, 250);
    if (wr == WAIT_OBJECT_0) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    // 不让亮度滑块/热键卡在 Twinkle CLI 上：超时后由后台线程按原版 5s 上限结束进程并回收句柄。
    // 生命周期安全论证：该线程只按值持有 OS 进程/线程 HANDLE，不访问任何全局对象、配置或 UI；
    // 最坏 5 秒后关闭句柄，若进程先行退出则由 OS 回收线程与句柄，因此保留 detached 且不进入退出协调器等待。
    std::thread([hp = pi.hProcess, ht = pi.hThread]() {
        if (WaitForSingleObject(hp, 4750) == WAIT_TIMEOUT) TerminateProcess(hp, 1);
        CloseHandle(hp);
        CloseHandle(ht);
    }).detach();
    return false;
}

// 护眼模式（夜间模式）注册表读写，对照原版 system.py _night_light_get/_night_light_toggle。
// Windows 11 26H2（Build 26300）起开启态的 CloudStore Data 布局已变化：
// 旧版为 ...0E 15 00 13 43 42 01 00 D0 0A...（在 18 处插入 15 00），
// 26H2 为 ...0E 15 43 42 01 00 10 00 D0 0A...（直接改写 18 处状态字节，并在内层头 43 42 01 00 后插入 10 00）。
// 继续写旧布局时系统设置页仍显示关闭且不会真正生效，因此按系统版本选择正确布局，并兼容读取/关闭旧布局。
static const wchar_t* kNightKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\CloudStore\\Store\\DefaultAccount\\Current\\"
    L"default$windows.data.bluelightreduction.bluelightreductionstate\\"
    L"windows.data.bluelightreduction.bluelightreductionstate";
static bool nightLightModernLayout() {
    static int cached = -1;
    if (cached < 0) {
        cached = 0;
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        auto fn = nt ? (RtlGetVersionFn)(void*)GetProcAddress(nt, "RtlGetVersion") : nullptr;
        OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof(vi);
        if (fn && fn(&vi) == 0 &&
            (vi.dwMajorVersion > 10 || (vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 26300)))
            cached = 1;
    }
    return cached == 1;
}
static bool nightLightGet() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kNightKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    DWORD typ = 0, sz = 0;
    bool on = false;
    if (RegQueryValueExW(k, L"Data", nullptr, &typ, nullptr, &sz) == ERROR_SUCCESS && typ == REG_BINARY && sz > 18) {
        std::vector<BYTE> data(sz);
        if (RegQueryValueExW(k, L"Data", nullptr, &typ, data.data(), &sz) == ERROR_SUCCESS) on = data[18] == 0x15;
    }
    RegCloseKey(k);
    return on;
}
static bool nightLightToggle() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kNightKey, 0, KEY_READ | KEY_WRITE, &k) != ERROR_SUCCESS) return false;
    DWORD typ = 0, sz = 0;
    bool ok = false;
    if (RegQueryValueExW(k, L"Data", nullptr, &typ, nullptr, &sz) == ERROR_SUCCESS && typ == REG_BINARY && sz >= 25) {
        std::vector<BYTE> b(sz);
        if (RegQueryValueExW(k, L"Data", nullptr, &typ, b.data(), &sz) == ERROR_SUCCESS && sz >= 25) {
            bool on = b[18] == 0x15;
            // 识别 26H2 开启态布局：15 43 42 01 00 10 00；旧版开启态为 15 00 13 43 42 01 00
            bool modernOn = on && b.size() >= 25 && b[19] == 0x43 && b[20] == 0x42 && b[21] == 0x01 &&
                            b[22] == 0x00 && b[23] == 0x10 && b[24] == 0x00;
            std::vector<BYTE> nb;
            if (on) {
                if (modernOn) {
                    nb.insert(nb.end(), b.begin(), b.begin() + 23);
                    nb.insert(nb.end(), b.begin() + 25, b.end());
                    nb[18] = 0x13;
                } else {
                    nb.insert(nb.end(), b.begin(), b.begin() + 18);
                    nb.insert(nb.end(), b.begin() + 20, b.end());
                    nb[18] = 0x13;
                }
            } else if (nightLightModernLayout()) {
                nb.insert(nb.end(), b.begin(), b.begin() + 23);
                nb.push_back(0x10);
                nb.push_back(0x00);
                nb.insert(nb.end(), b.begin() + 23, b.end());
                nb[18] = 0x15;
            } else {
                nb.insert(nb.end(), b.begin(), b.begin() + 18);
                nb.push_back(0x15);
                nb.push_back(0x00);
                nb.insert(nb.end(), b.begin() + 18, b.end());
                nb[18] = 0x15;
            }
            for (int i = 10; i < 15 && i < (int)nb.size(); ++i) {
                nb[i] = (BYTE)((nb[i] + 1) & 0xFF);
                if (nb[i] != 0) break;
            }
            ok = RegSetValueExW(k, L"Data", 0, typ, nb.data(), (DWORD)nb.size()) == ERROR_SUCCESS;
        }
    }
    RegCloseKey(k);
    return ok;
}

// HDR 主显示器读写，对齐原版 system.py _hdr_primary_target/_hdr_get/_hdr_set
static bool hdrPrimaryTarget(LUID& adapterId, UINT32& targetId) {
    UINT32 nPaths = 0, nModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS || !nPaths) return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes((std::max)(1u, nModes));
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, paths.data(), &nModes, modes.data(), nullptr) !=
        ERROR_SUCCESS)
        return false;
    if (!nPaths) return false;
    adapterId = paths[0].targetInfo.adapterId;
    targetId = paths[0].targetInfo.id;
    return true;
}
static void hdrGet(bool& supported, bool& enabled) {
    supported = enabled = false;
    LUID aid{};
    UINT32 tid = 0;
    if (!hdrPrimaryTarget(aid, tid)) return;
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info{};
    info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    info.header.size = sizeof(info);
    info.header.adapterId = aid;
    info.header.id = tid;
    if (DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS) return;
    supported = info.advancedColorSupported != 0;
    enabled = info.advancedColorEnabled != 0;
}
static bool hdrSet(bool enable) {
    LUID aid{};
    UINT32 tid = 0;
    if (!hdrPrimaryTarget(aid, tid)) return false;
    DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE st{};
    st.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
    st.header.size = sizeof(st);
    st.header.adapterId = aid;
    st.header.id = tid;
    st.enableAdvancedColor = enable ? 1 : 0;
    return DisplayConfigSetDeviceInfo(&st.header) == ERROR_SUCCESS;
}

// 是否有已连接的网卡（近似 WLAN/网络在线状态）
static bool metricNetUp() {
    ULONG size = 16 * 1024;
    std::vector<BYTE> buf(size);
    auto* aa = (IP_ADAPTER_ADDRESSES*)buf.data();
    ULONG flags = GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST;
    ULONG ret = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, aa, &size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        aa = (IP_ADAPTER_ADDRESSES*)buf.data();
        ret = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, aa, &size);
    }
    if (ret != NO_ERROR) return false;
    for (auto* p = aa; p; p = p->Next) {
        if (p->OperStatus == IfOperStatusUp && p->IfType != IF_TYPE_SOFTWARE_LOOPBACK) return true;
    }
    return false;
}

// 系统代理（IE/系统设置里的代理）
static bool readProxy(std::wstring& server) {
    HKEY k = nullptr;
    server.clear();
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", 0,
                      KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD en = 0, sz = sizeof(en);
    RegQueryValueExW(k, L"ProxyEnable", nullptr, nullptr, (LPBYTE)&en, &sz);
    wchar_t buf[512]{};
    DWORD bs = sizeof(buf) - sizeof(wchar_t);
    if (RegQueryValueExW(k, L"ProxyServer", nullptr, nullptr, (LPBYTE)buf, &bs) == ERROR_SUCCESS)
        server = buf;
    RegCloseKey(k);
    return en != 0;
}

static void iconWifi(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE701", x, y, s * 1.1f, c);   // G.WIFI
}

static void iconBluetooth(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE702", x, y, s * 1.1f, c);   // G.BT
}

static void iconGlobe(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE774", x, y, s * 1.1f, c);   // G.GLOBE
}

static void iconBolt(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE945", x, y, s * 1.1f, c);   // G.BOLT
}

static void iconMoon(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE708", x, y, s * 1.1f, c);   // 护眼模式（原版 "\uE708"）
}

static void iconSun(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE706", x, y, s * 1.1f, c);   // G.SUN
}

static void iconSpeaker(Gfx& g, float x, float y, float s, Color c) {
    g.icon(L"\uE767", x, y, s * 1.15f, c);  // G.VOLUME
}

static int g_ctlBright = -1;
static ULONGLONG g_ctlBrightAt = 0;

void Island::ctlRefreshAudio(bool force) {
    ULONGLONG now = GetTickCount64();
    if (!force && ctlDevAt_ && now - ctlDevAt_ < 8000) return;
    ctlDevAt_ = now;
    for (int flow = 0; flow < 2; ++flow) {
        std::vector<AudioDevice> devs = audio_.listDevices(flow == 0);
        std::wstring def = audio_.defaultDeviceId(flow == 0);
        std::wstring nm;
        for (const auto& d : devs)
            if (d.id == def) { nm = d.name; break; }
        if (flow == 0) { ctlOutId_ = def; ctlOutName_ = nm; }
        else { ctlInId_ = def; ctlInName_ = nm; }
    }
}

void Island::ctlAudioMenu(int flow) {
    ctlRefreshAudio(true);
    bool render = flow == 0;
    std::vector<AudioDevice> devs = audio_.listDevices(render);
    std::wstring cur = render ? ctlOutId_ : ctlInId_;
    std::vector<StyledMenuItem> items;
    if (devs.empty()) {
        StyledMenuItem it;
        it.text = L"未检测到可用设备";
        it.disabled = true;
        items.push_back(std::move(it));
    }
    for (size_t i = 0; i < devs.size(); ++i) {
        StyledMenuItem it;
        it.text = (devs[i].id == cur ? L"✓ " : L"   ") + devs[i].name;
        std::wstring devId = devs[i].id, devName = devs[i].name;
        it.action = [this, render, devId, devName]() {
            bool ok = audio_.setDefaultDevice(devId);
            if (ok) {
                if (render) { ctlOutId_ = devId; ctlOutName_ = devName; }
                else { ctlInId_ = devId; ctlInName_ = devName; }
                showActivity(0, render ? L"已切换输出设备" : L"已切换输入设备", devName, 2.6, 0.f, false, nullptr,
                             render ? L"\uE767" : L"\uE720");
            } else {
                showActivity(0, L"切换没有生效", L"请到 设置 → 系统 → 声音 里手动选择", 3.2, 0.f, false, nullptr,
                             L"\uE713");
            }
            paint();
        };
        items.push_back(std::move(it));
    }
    // 对齐原版 _audio_menu：m.exec(btn.mapToGlobal(QPoint(0, btn.height()+4)))，锚在设备胶囊左下方 +4px
    Box b = islandBox();
    float dw = (220.0f - 6.0f) / 2.0f;
    float dx = b.x + 12.0f + (flow ? dw + 6.0f : 0.0f);
    float dy = b.y + 54.0f + 42.0f + 26.0f + 4.0f;
    int sx = (int)std::lround(posX_ + dx * dpi_);
    int sy = (int)std::lround(posY_ + dy * dpi_);
    styledMenu().open(hwnd_, std::move(items), sx, sy);
}

void Island::ctlNodeMenu() {
    ClashSnapshot cs = clash_.state();
    if (cs.nodes.empty()) return;
    auto shortNode = [](const std::wstring& n) {
        size_t p = n.find(L'@');
        if (p != std::wstring::npos) return n.substr(p + 1, 5);
        return n;
    };
    std::vector<StyledMenuItem> items;
    size_t n = (std::min)(cs.nodes.size(), (size_t)60);
    std::wstring group = cs.group;
    for (size_t i = 0; i < n; ++i) {
        const auto& nm = cs.nodes[i];
        std::wstring label = (nm == cs.node ? L"✓  " : L"    ") + shortNode(nm);
        size_t at = nm.find(L'@');
        if (at != std::wstring::npos) label += L"    " + nm.substr(0, at);
        StyledMenuItem it;
        it.text = label;
        std::wstring nodeName = nm;
        it.action = [this, group, nodeName]() {
            clash_.select(group, nodeName);
            paint();
        };
        items.push_back(std::move(it));
    }
    StyledMenuItem sep;
    sep.separator = true;
    items.push_back(std::move(sep));
    StyledMenuItem testIt;
    testIt.text = L"    测试当前节点延迟";
    std::wstring curNode = cs.node;
    testIt.action = [this, curNode]() {
        if (!curNode.empty()) clash_.testDelay(curNode);
        paint();
    };
    items.push_back(std::move(testIt));
    POINT pt{};
    GetCursorPos(&pt);
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}

void Island::ctlRefreshDisplay(bool force) {
    ULONGLONG now = GetTickCount64();
    if (!force && ctlDispAt_ && now - ctlDispAt_ < 10000) return;
    ctlDispAt_ = now;
    ctlNight_ = nightLightGet();
    hdrGet(ctlHdrSup_, ctlHdrOn_);
}

void Island::ctlRefreshBright() {
    // 对齐原版 CTLPage.on_show -> ctx.brightness.refresh()
    g_ctlBrightAt = GetTickCount64();
    g_ctlBright = metricBrightness();
    if (!g_brightHardware) {
        // 对齐原版 _on_read：所有硬件调光方式不可用时，尝试把 Twinkle Tray 启动到托盘（只尝试一次）
        std::wstring tex = twinkleExe(cfg_);
        if (!tex.empty() && !twinkleLaunched && !twinkleRunning()) {
            twinkleLaunched = true;
            twinkleRun(tex, L"", true);
        }
    }
}

void Island::ctlSetVolumeAt(float lx) {
    float x0 = islandBox().x + 12.0f, tw = 220.0f - 6.0f - 30.0f;
    if (tw < 10.0f) return;
    float v = clampf((lx - x0) / tw, 0.0f, 1.0f);
    audio_.setVolume(v);
    if (v > 0.001f && audio_.muted()) audio_.setMuted(false);
    paint();
}

void Island::ctlSetBrightAt(float lx) {
    float x0 = islandBox().x + 12.0f, tw = 220.0f;
    if (tw < 10.0f) return;
    int v = (int)std::lround(clampf((lx - x0) / tw, 0.0f, 1.0f) * 100.0f);
    if (metricSetBrightness(v, cfg_)) {
        g_ctlBright = v;
        g_ctlBrightAt = GetTickCount64();
    }
    paint();
}

// ======================= 控制页子页面：蓝牙 / WLAN =======================
static std::wstring ctlNormName(const std::wstring& s) {
    std::wstring out;
    for (wchar_t c : s) {
        if (c >= L'0' && c <= L'9') out.push_back(c);
        else if (c >= L'a' && c <= L'z') out.push_back(c);
        else if (c >= L'A' && c <= L'Z') out.push_back((wchar_t)(c - L'A' + L'a'));
        else if (c >= 0x4e00 && c <= 0x9fff) out.push_back(c);
    }
    return out;
}

static const wchar_t* btGlyphFor(const std::wstring& name) {
    std::wstring n;
    for (wchar_t c : name) n.push_back((wchar_t)towlower(c));
    auto has = [&](const wchar_t* k) { return n.find(k) != std::wstring::npos; };
    if (has(L"airpods") || has(L"headset") || has(L"耳机") || has(L"buds") || has(L"free") || has(L"wh-") ||
        has(L"wf-") || has(L"无线") || has(L"wireless") || has(L"g2") || has(L"音箱") || has(L"speaker") ||
        has(L"soundbar"))
        return L"\uE7F6";
    if (has(L"mouse") || has(L"鼠标") || has(L"master") || has(L"g pro") || has(L"g502") || has(L"g903"))
        return L"\uE962";
    if (has(L"keyboard") || has(L"键盘") || has(L"keychron") || has(L"k2") || has(L"k8") || has(L"mx keys"))
        return L"\uE765";
    if (has(L"phone") || has(L"手机") || has(L"iphone") || has(L"pixel") || has(L"galaxy") || has(L"mi ") ||
        has(L"redmi") || has(L"huawei") || has(L"mate") || has(L"android"))
        return L"\uE717";
    return L"\uE772";
}

void Island::ctlOpenSub(int kind) {
    ctlSub_ = kind;
    ctlSubScroll_ = 0;
    ctlRowHover_ = -1;
    ctlHintOverride_.clear();
    ctlHintUntil_ = 0;
    radio_.refresh();
    if (kind == 1) {
        auto st = radio_.state();
        ctlBtGen_ = radio_.btGen();
        if (st.btAvailable && st.btOn) radio_.loadPaired();
    } else if (kind == 2) {
        auto st = radio_.state();
        ctlWifiGen_ = radio_.wifiGen();
        if (st.wifiAvailable && st.wifiOn) radio_.wifiScan();
    } else if (kind == 3) {
        mixerRows_.clear();
        mixerAt_ = 0;
        mixerRefresh(true);
    }
    relayout();
    paint();
}

void Island::ctlCloseSub() {
    if (!ctlSub_) return;
    ctlSub_ = 0;
    ctlSubScroll_ = 0;
    ctlRowHover_ = -1;
    relayout();
    paint();
}

void Island::ctlBuildRows(std::vector<CtlRow>& rows, std::wstring& hint) {
    rows.clear();
    hint.clear();
    auto st = radio_.state();
    if (ctlSub_ == 1) {
        if (!st.btAvailable) {
            hint = L"未检测到蓝牙适配器";
            CtlRow r;
            r.glyph = L"\uE946";
            r.title = L"未检测到蓝牙适配器";
            r.sub = L"点下面的「更多蓝牙设置」查看";
            r.h = 44.0f;
            rows.push_back(r);
            return;
        }
        if (!st.btOn) {
            hint = L"蓝牙已关闭，打开右上角开关后可查看设备";
            CtlRow r;
            r.glyph = L"\uE702";
            r.title = L"蓝牙已关闭";
            r.sub = L"打开右上角开关后可查看设备";
            r.h = 44.0f;
            rows.push_back(r);
            return;
        }
        auto paired = radio_.paired();
        auto nearby = radio_.nearby();
        bool busy = radio_.btBusy();
        std::wstring svcHint = radio_.btHint();
        if (busy && !svcHint.empty()) hint = svcHint;
        else hint = paired.empty() ? L"还没有配对设备" : (L"已配对 " + std::to_wstring(paired.size()) + L" 个设备");
        if (busy && svcHint.find(L"扫描") == std::wstring::npos && svcHint.find(L"配对") != std::wstring::npos)
            hint = svcHint;
        if (!busy && svcHint.find(L"发现") != std::wstring::npos) hint = svcHint;
        if (!busy && svcHint.find(L"没有发现") != std::wstring::npos) hint = svcHint;
        if (!busy && svcHint.find(L"配对未完成") != std::wstring::npos) hint = svcHint;
        if (!busy && svcHint.find(L"配对成功") != std::wstring::npos) {
            // 配对完成后 loadPaired 会把 hint 改成“已配对 N 个设备”，成功提示短暂展示交给 override
        }
        if (!paired.empty()) {
            CtlRow sec;
            sec.kind = -1;
            sec.title = L"你的设备";
            sec.h = 22.0f;
            rows.push_back(sec);
            for (const auto& d : paired) {
                CtlRow r;
                r.kind = 2;
                r.glyph = btGlyphFor(d.name);
                r.title = d.name;
                r.id = d.id;
                r.accent = d.connected;
                r.right = d.connected ? L"已连接" : L"未连接";
                std::wstring sub = L"已配对";
                std::wstring key = ctlNormName(d.name);
                for (const auto& wd : capDevs_) {
                    if (wd.pct < 0) continue;
                    std::wstring dn = ctlNormName(wd.name);
                    if (!dn.empty() && !key.empty() &&
                        (dn == key || (dn.size() >= key.size() && dn.rfind(key, 0) == 0) ||
                         (key.size() >= dn.size() && key.rfind(dn, 0) == 0))) {
                        sub = L"电量 " + std::to_wstring(wd.pct) + L"%";
                        break;
                    }
                }
                r.sub = sub;
                r.h = 40.0f;
                rows.push_back(r);
            }
        }
        {
            CtlRow sec;
            sec.kind = -1;
            sec.title = L"新设备";
            sec.h = 22.0f;
            rows.push_back(sec);
        }
        if (busy) {
            CtlRow r;
            r.kind = 7;
            r.glyph = L"\uE72C";
            r.title = L"正在扫描附近设备…";
            r.sub = L"请让耳机 / 键鼠进入配对模式";
            r.h = 40.0f;
            rows.push_back(r);
        } else if (!nearby.empty()) {
            for (const auto& d : nearby) {
                CtlRow r;
                r.kind = 3;
                r.glyph = btGlyphFor(d.name);
                r.title = d.name;
                r.sub = L"点击配对";
                r.right = L"可配对";
                r.id = d.id;
                r.h = 40.0f;
                rows.push_back(r);
            }
        } else {
            CtlRow r;
            r.kind = 4;
            r.glyph = L"\uE710";
            r.title = L"添加设备";
            r.sub = L"扫描附近处于配对模式的设备";
            r.h = 40.0f;
            rows.push_back(r);
        }
        return;
    }

    // WLAN
    if (!st.wifiAvailable) {
        hint = L"未检测到无线网卡";
        CtlRow r;
        r.glyph = L"\uE946";
        r.title = L"未检测到无线网卡";
        r.sub = L"点下面的「更多网络设置」查看";
        r.h = 44.0f;
        rows.push_back(r);
        return;
    }
    if (!st.wifiOn) {
        hint = L"WLAN 已关闭，打开右上角开关后自动刷新";
        CtlRow r;
        r.glyph = L"\uE701";
        r.title = L"WLAN 已关闭";
        r.sub = L"打开右上角开关后可查看网络";
        r.h = 44.0f;
        rows.push_back(r);
        return;
    }
    WifiScanResult res = radio_.wifiResult();
    bool loading = radio_.wifiLoading();
    if (!ctlHintOverride_.empty() && GetTickCount64() < ctlHintUntil_) hint = ctlHintOverride_;
    if (loading && res.nets.empty()) {
        if (hint.empty()) hint = L"正在读取可用网络…";
        CtlRow r;
        r.kind = 7;
        r.glyph = L"\uE72C";
        r.title = L"正在读取可用网络…";
        r.h = 40.0f;
        rows.push_back(r);
        return;
    }
    if (res.needLocation) {
        CtlRow loc;
        loc.kind = 5;
        loc.glyph = L"\uE946";
        loc.title = L"开启位置服务可看到附近全部网络";
        loc.sub = res.message.empty() ? L"只显示已保存的网络" : res.message;
        loc.right = L"去开启";
        loc.h = 40.0f;
        rows.push_back(loc);
        int n = (int)res.nets.size();
        if (hint.empty() || hint == L"正在读取可用网络…")
            hint = n ? (L"以上 " + std::to_wstring(n) + L" 个是已保存的网络，点击可连接；开启位置服务后才显示附近所有网络")
                     : L"位置服务关闭，且没有已保存的网络";
        if (!res.nets.empty()) {
            CtlRow sec;
            sec.kind = -1;
            sec.title = L"已保存的网络";
            sec.h = 22.0f;
            rows.push_back(sec);
        }
    } else if (!res.ok) {
        if (!res.message.empty()) hint = res.message;
        else if (hint.empty()) hint = L"读取 Wi-Fi 列表失败";
        CtlRow r;
        r.glyph = L"\uE701";
        r.title = L"没有找到可用网络";
        r.sub = L"点右上角刷新重试";
        r.h = 40.0f;
        rows.push_back(r);
        return;
    } else if (!loading) {
        if (hint.empty()) hint = L"共 " + std::to_wstring(res.nets.size()) + L" 个可用网络，点击即可连接 / 断开";
        if (res.nets.empty()) {
            CtlRow r;
            r.glyph = L"\uE701";
            r.title = L"没有找到可用网络";
            r.sub = L"点右上角刷新重试";
            r.h = 40.0f;
            rows.push_back(r);
            return;
        }
    }
    for (const auto& n : res.nets) {
        CtlRow r;
        r.kind = 6;
        r.glyph = L"\uE701";
        r.title = n.ssid;
        r.id = n.ssid;
        r.accent = n.connected;
        if (res.needLocation) {
            r.sub = n.connected ? L"已连接" : L"已保存";
            r.right = n.connected ? (n.hasSignal && n.signal > 0 ? std::to_wstring(n.signal) + L"%" : L"已连接") : L"";
        } else {
            std::wstring auth = n.auth.empty() ? L"开放网络" : n.auth;
            bool secured = !n.auth.empty() && n.auth.find(L"开放") == std::wstring::npos && n.auth.find(L"Open") == std::wstring::npos;
            r.sub = n.connected ? L"已连接" : (secured ? auth + L" · 已加密" : auth);
            r.right = std::to_wstring(n.signal) + L"%";
        }
        r.h = 40.0f;
        rows.push_back(r);
    }
}

void Island::mixerRefresh(bool force) {
    ULONGLONG now = GetTickCount64();
    if (!force && now - mixerAt_ < 900) return;
    mixerAt_ = now;
    mixerRows_ = audio_.mixerSessions();
    if (!mixerRows_.empty() || ctlSub_ == 3) {
        // 无会话时保持空状态绘制
    }
}

static float mixerPillW(float rowW) {
    return (std::min)(196.0f, (std::max)(120.0f, rowW * 0.46f));
}

void Island::mixerSetAt(float lx) {
    if (!mixerDragPid_) return;
    Box b = islandBox();
    float x = b.x + 12.0f, w = b.w - 24.0f;
    float rowW = w - 4.0f;
    float pw = mixerPillW(rowW);
    float px = (x + w - 2.0f) - pw - 8.0f;
    float v = clampf((lx - px) / (std::max)(1.0f, pw), 0.0f, 1.0f);
    for (auto& r : mixerRows_) {
        if (r.pid == mixerDragPid_) {
            r.volume = v;
            break;
        }
    }
    audio_.mixerSetVolume(mixerDragPid_, v);
    paint();
}

void Island::drawCtlMixer(float alpha) {
    Box b = islandBox();
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    const float x = b.x + 12.0f, w = b.w - 24.0f, top = b.y + 54.0f;
    const float listY = top + 36.0f, listH = 206.0f;
    const float hintY = listY + listH + 6.0f;

    // 顶栏：返回 / 标题 / 右侧提示
    {
        float cx = x + 15.0f, cy = top + 15.0f;
        if (ctlRowHover_ == -2) gfx_.fillCircle(cx, cy, 14.0f, theme().hover_c(alpha));
        gfx_.polyline({{cx + 2.0f, cy - 5.0f}, {cx - 3.0f, cy}, {cx + 2.0f, cy + 5.0f}}, 1.8f, theme().text(0.9f * alpha));
        gfx_.text(L"音量合成器", x + 38.0f, top, w - 38.0f - 120.0f, 30.0f, 14.5f, 600, t1, 0, 1);
        gfx_.text(L"点击应用图标静音", x + w - 150.0f, top, 146.0f, 30.0f, 11.5f, 400, t3, 2, 1);
    }

    gfx_.pushClip(x, listY, w, listH);
    if (mixerRows_.empty()) {
        float ry = listY;
        gfx_.fillRounded(x + 2.0f, ry + 1.0f, w - 4.0f, 42.0f, 11.0f, theme().card(0.55f * alpha));
        gfx_.icon(L"\uE767", x + 25.0f, ry + 22.0f, 15.0f, theme().text(0.55f * alpha));
        float tx = x + 2.0f + 10.0f + 26.0f + 10.0f;
        float tw = (x + w - 2.0f) - tx - 10.0f;
        gfx_.text(L"没有正在播放的应用", tx, ry + 5.0f, tw, 18.0f, 12.5f, 500, t1, 0, 1);
        gfx_.text(L"播放音乐或视频后会自动出现在这里", tx, ry + 22.0f, tw, 16.0f, 11.0f, 400, t3, 0, 1);
    } else {
        const float rowW = w - 4.0f;
        const float pw = mixerPillW(rowW);
        const float px = (x + w - 2.0f) - pw - 8.0f;
        float y = listY - (float)ctlSubScroll_;
        int idx = 0;
        for (const auto& r : mixerRows_) {
            if (y + 40.0f >= listY - 1.0f && y <= listY + listH + 1.0f) {
                bool hov = (ctlRowHover_ == idx) || (mixerDragPid_ && mixerDragPid_ == r.pid);
                if (hov) gfx_.fillRounded(x + 2.0f, y + 1.0f, w - 4.0f, 38.0f, 11.0f, theme().hover_c(alpha));
                float cy = y + 20.0f;
                float icx = x + 25.0f;
                Color ic = theme().text((r.muted ? 0.38f : 0.82f) * alpha);
                gfx_.icon(L"\uE767", icx, cy, 15.0f, ic);
                if (r.muted) {
                    float bx = icx + 9.0f, by = cy + 9.0f;
                    gfx_.fillCircle(bx, by, 6.5f, theme().card(alpha * 1.6f));
                    gfx_.icon(L"\uE74F", bx, by, 8.0f, theme().sem("danger", alpha));
                }
                float tx = icx + 13.0f + 10.0f;
                float tw = px - tx - 10.0f;
                if (tw > 8.0f) {
                    std::wstring nm = wbElideRight(gfx_, r.name, 12.5f, 500, tw);
                    gfx_.text(nm, tx, y, tw, 40.0f, 12.5f, 500,
                              r.muted ? theme().text(0.45f * alpha) : t1, 0, 1);
                }
                float v = clampf(r.volume, 0.0f, 1.0f);
                float py = cy - 13.0f;
                gfx_.fillRounded(px, py, pw, 26.0f, 13.0f, theme().track_c(alpha));
                if (v > 0.01f) {
                    float fw = (std::max)(26.0f, pw * v);
                    if (fw > pw) fw = pw;
                    gfx_.fillRounded(px, py, fw, 26.0f, 13.0f, theme().fill_c(alpha));
                }
                wchar_t vb[16];
                swprintf(vb, 16, L"%d", (int)std::lround(v * 100.0f));
                gfx_.text(vb, px, py, pw - 12.0f, 26.0f, 11.5f, 500,
                          v > 0.9f ? rgba(0x1E1E22, 0.67f) : t2, 2, 1);
            }
            y += 40.0f;
            ++idx;
        }
    }
    gfx_.popClip();

    std::wstring hint = mixerRows_.empty() ? L"没有正在播放声音的应用"
                                           : (L"共 " + std::to_wstring(mixerRows_.size()) + L" 个正在播放的应用");
    gfx_.text(wbElideRight(gfx_, hint, 11.5f, 400, w - 20.0f), x + 10.0f, hintY, w - 20.0f, 16.0f, 11.5f, 400, t3,
              0, 1);
}

void Island::drawCtlSub(float alpha) {
    if (ctlSub_ == 3) {
        drawCtlMixer(alpha);
        return;
    }
    Box b = islandBox();
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    const float x = b.x + 12.0f, w = b.w - 24.0f, top = b.y + 54.0f;
    const float listY = top + 36.0f, listH = 206.0f;
    const float hintY = listY + listH + 6.0f;
    const float moreY = hintY + 22.0f;
    auto st = radio_.state();
    bool avail = ctlSub_ == 1 ? st.btAvailable : st.wifiAvailable;
    bool on = ctlSub_ == 1 ? st.btOn : st.wifiOn;

    // ---- 顶栏：返回 / 标题 / 刷新(WLAN) / 开关 ----
    {
        float cx = x + 15.0f, cy = top + 15.0f;
        if (ctlRowHover_ == -2) gfx_.fillCircle(cx, cy, 14.0f, theme().hover_c(alpha));
        gfx_.polyline({{cx + 2.0f, cy - 5.0f}, {cx - 3.0f, cy}, {cx + 2.0f, cy + 5.0f}}, 1.8f, theme().text(0.9f * alpha));
        gfx_.text(ctlSub_ == 1 ? L"蓝牙" : L"WLAN", x + 38.0f, top, w - 38.0f - 96.0f, 30.0f, 14.5f, 600, t1, 0, 1);
        float swW = 44.0f, swH = 24.0f;
        float swX = x + w - swW, swY = top + 3.0f;
        if (ctlSub_ == 2) {
            float rcx = swX - 6.0f - 15.0f, rcy = top + 15.0f;
            if (ctlRowHover_ == -4) gfx_.fillCircle(rcx, rcy, 14.0f, theme().hover_c(alpha));
            gfx_.icon(L"\uE72C", rcx, rcy, 13.0f, avail ? theme().text(0.85f * alpha) : theme().text3(0.5f * alpha));
        }
        Color swBg = !avail ? theme().track_c(0.5f * alpha) : (on ? theme().fill_c(alpha) : theme().track_c(alpha));
        gfx_.fillRounded(swX, swY, swW, swH, swH / 2.0f, swBg);
        float kx = on ? swX + swW - swH / 2.0f : swX + swH / 2.0f;
        gfx_.fillCircle(kx, swY + swH / 2.0f, swH / 2.0f - 3.0f, white((avail ? 0.96f : 0.55f) * alpha));
    }

    // ---- 列表 ----
    std::vector<CtlRow> rows;
    std::wstring hint;
    ctlBuildRows(rows, hint);
    float total = 0.0f;
    for (const auto& r : rows) total += r.h;
    float maxS = (std::max)(0.0f, total - listH);
    if ((float)ctlSubScroll_ > maxS) ctlSubScroll_ = (int)maxS;
    if (ctlSubScroll_ < 0) ctlSubScroll_ = 0;

    gfx_.pushClip(x, listY, w, listH);
    float y = listY - (float)ctlSubScroll_;
    int idx = 0;
    for (const auto& r : rows) {
        float ry = y;
        if (ry + r.h >= listY - 1.0f && ry <= listY + listH + 1.0f) {
            if (r.kind == -1) {
                gfx_.text(r.title, x + 10.0f, ry, w - 18.0f, r.h, 11.5f, 500, t3, 0, 1);
            } else {
                bool hov = (ctlRowHover_ == idx) && r.kind != 0 && r.kind != 7;
                if (hov) gfx_.fillRounded(x + 2.0f, ry + 1.0f, w - 4.0f, r.h - 2.0f, 11.0f, theme().hover_c(alpha));
                float cy = ry + r.h * 0.5f;
                Color ic = r.accent ? theme().fill_c(alpha) : theme().text(0.82f * alpha);
                gfx_.icon(r.glyph, x + 2.0f + 8.0f + 12.0f, cy, 15.0f, ic);
                float tx = x + 2.0f + 8.0f + 24.0f + 10.0f;
                float rw = 0.0f;
                if (!r.right.empty()) {
                    rw = gfx_.textWidth(r.right, 11.5f, 500) + 6.0f;
                    gfx_.text(r.right, x + w - 2.0f - rw - 8.0f, ry, rw, r.h, 11.5f, 500,
                              r.accent ? theme().fill_c(alpha) : t2, 2, 1);
                }
                float tw = (x + w - 2.0f) - tx - rw - 12.0f;
                if (!r.sub.empty()) {
                    std::wstring tt = wbElideRight(gfx_, r.title, 12.5f, 500, tw);
                    gfx_.text(tt, tx, ry + 5.0f, tw, r.h * 0.5f - 3.0f, 12.5f, 500, t1, 0, 2);
                    std::wstring ss = wbElideRight(gfx_, r.sub, 11.0f, 400, tw);
                    gfx_.text(ss, tx, cy + 1.0f, tw, r.h * 0.5f - 5.0f, 11.0f, 400, t3, 0, 1);
                } else {
                    std::wstring tt = wbElideRight(gfx_, r.title, 12.5f, 500, tw);
                    gfx_.text(tt, tx, ry, tw, r.h, 12.5f, 500, t1, 0, 1);
                }
            }
        }
        y += r.h;
        ++idx;
    }
    gfx_.popClip();

    // ---- 提示 + 更多设置 ----
    if (!hint.empty()) gfx_.text(wbElideRight(gfx_, hint, 11.5f, 400, w - 20.0f), x + 10.0f, hintY, w - 20.0f, 16.0f,
                                11.5f, 400, t3, 0, 1);
    {
        bool hov = ctlRowHover_ == -5;
        if (hov) gfx_.fillRounded(x + 2.0f, moreY + 1.0f, w - 4.0f, 34.0f, 11.0f, theme().hover_c(alpha));
        gfx_.icon(L"\uE713", x + 2.0f + 8.0f + 12.0f, moreY + 18.0f, 15.0f, theme().text(0.82f * alpha));
        float tx = x + 2.0f + 8.0f + 24.0f + 10.0f;
        float tw = (x + w - 2.0f) - tx - 12.0f;
        gfx_.text(wbElideRight(gfx_, ctlSub_ == 1 ? L"更多蓝牙设置" : L"更多网络设置", 12.5f, 500, tw), tx, moreY, tw,
                  36.0f, 12.5f, 500, t1, 0, 1);
    }
}

bool Island::ctlSubHeaderClick(float lx, float ly) {
    Box b = islandBox();
    const float x = b.x + 12.0f, w = b.w - 24.0f, top = b.y + 54.0f;
    if (ly < top || ly > top + 30.0f) return false;
    auto st = radio_.state();
    bool avail = ctlSub_ == 1 ? st.btAvailable : st.wifiAvailable;
    bool on = ctlSub_ == 1 ? st.btOn : st.wifiOn;
    float cx = x + 15.0f, cy = top + 15.0f;
    if ((lx - cx) * (lx - cx) + (ly - cy) * (ly - cy) <= 16.0f * 16.0f) {
        ctlCloseSub();
        return true;
    }
    float swW = 44.0f, swX = x + w - swW;
    if (lx >= swX - 4.0f && lx <= x + w + 4.0f) {
        if (!avail) {
            ShellExecuteW(nullptr, L"open", ctlSub_ == 1 ? L"ms-settings:bluetooth" : L"ms-settings:network-wifi",
                          nullptr, nullptr, SW_SHOWNORMAL);
            return true;
        }
        if (ctlSub_ == 1) radio_.setBt(!on);
        else {
            radio_.setWifi(!on);
            ctlHintOverride_ = (!on) ? L"正在打开 WLAN…" : L"正在关闭 WLAN…";
            ctlHintUntil_ = GetTickCount64() + 2500;
        }
        ctlRowHover_ = -1;
        paint();
        return true;
    }
    if (ctlSub_ == 2 && lx >= swX - 6.0f - 34.0f && lx <= swX - 6.0f && avail && on) {
        ctlHintOverride_.clear();
        ctlHintUntil_ = 0;
        ctlSubScroll_ = 0;
        radio_.wifiScan();
        paint();
        return true;
    }
    return true;  // 顶栏区域消费点击
}

bool Island::ctlSubClick(float lx, float ly) {
    Box b = islandBox();
    const float x = b.x + 12.0f, w = b.w - 24.0f, top = b.y + 54.0f;
    if (ctlSub_ == 3) {
        if (ly >= top && ly <= top + 30.0f) {
            float cx = x + 15.0f, cy = top + 15.0f;
            if ((lx - cx) * (lx - cx) + (ly - cy) * (ly - cy) <= 16.0f * 16.0f) ctlCloseSub();
        }
        return true;
    }
    if (ly >= top && ly <= top + 30.0f) return ctlSubHeaderClick(lx, ly);
    if (lx < x || lx > x + w) return false;
    const float listY = top + 36.0f, listH = 206.0f;
    if (ly >= listY && ly <= listY + listH) {
        std::vector<CtlRow> rows;
        std::wstring hint;
        ctlBuildRows(rows, hint);
        float y = listY - (float)ctlSubScroll_;
        for (const auto& r : rows) {
            if (ly >= y && ly < y + r.h) {
                if (r.kind == 3) {
                    ctlHintOverride_.clear();
                    radio_.pairBt(r.id);
                } else if (r.kind == 4) {
                    ctlHintOverride_.clear();
                    radio_.scanBt();
                } else if (r.kind == 5) {
                    ShellExecuteW(nullptr, L"open", L"ms-settings:privacy-location", nullptr, nullptr, SW_SHOWNORMAL);
                } else if (r.kind == 6) {
                    WifiScanResult res = radio_.wifiResult();
                    bool connected = false;
                    for (const auto& n : res.nets)
                        if (n.ssid == r.id) connected = n.connected;
                    ctlHintOverride_ = connected ? L"正在断开…" : (L"正在连接「" + r.id + L"」…");
                    ctlHintUntil_ = GetTickCount64() + 8000;
                    if (connected) radio_.wifiDisconnect();
                    else radio_.wifiConnect(r.id);
                    ctlScanAt_ = GetTickCount64() + 1600;
                    paint();
                }
                return true;
            }
            y += r.h;
        }
        return true;
    }
    const float hintY = listY + listH + 6.0f, moreY = hintY + 22.0f;
    if (ly >= moreY && ly <= moreY + 36.0f) {
        ShellExecuteW(nullptr, L"open", ctlSub_ == 1 ? L"ms-settings:bluetooth" : L"ms-settings:network-wifi",
                      nullptr, nullptr, SW_SHOWNORMAL);
        return true;
    }
    return false;
}

static void ctlVisibleTiles(bool clashOk, int outIds[6], int& count) {
    const int all[6] = {0, 1, 2, 3, 4, 5};
    count = 0;
    for (int i = 0; i < 6; ++i) {
        if ((all[i] == 2 || all[i] == 3) && !clashOk) continue;
        outIds[count++] = all[i];
    }
}
static void ctlTilePos(float bx, float by, bool clashOk, int visIdx, float& x, float& y) {
    const float top = by + 54.0f, lx = bx + 12.0f, leftW = 220.0f;
    const float rx = lx + leftW + 10.0f;
    const float cardW = (286.0f - 8.0f) / 2.0f;
    int outIds[6], count = 0;
    ctlVisibleTiles(clashOk, outIds, count);
    int rows = (count + 1) / 2;
    float gridH = rows * 52.0f + (rows - 1) * 8.0f;
    float mainH = clashOk ? 200.0f : 180.0f;
    float gy = top + (mainH - gridH) * 0.5f;
    x = rx + (visIdx % 2) * (cardW + 8.0f);
    y = gy + (visIdx / 2) * 60.0f;
}

void Island::drawCtl(float alpha) {
    if (ctlSub_) {
        drawCtlSub(alpha);
        return;
    }
    Box b = islandBox();
    const float top = b.y + 54.0f;
    const float lx = b.x + 12.0f;
    const float leftW = 220.0f;
    const float rx = lx + leftW + 10.0f;
    const float cardW = (286.0f - 8.0f) / 2.0f;
    ClashSnapshot cs = clash_.state();
    const float mainH = cs.ok ? 200.0f : 180.0f;

    ctlRefreshAudio(false);
    const bool okVol = audio_.ok();
    const int vol = okVol ? (int)std::lround(audio_.volume() * 100) : 0;
    const bool muted = okVol && audio_.muted();
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    Color card = theme().card(alpha);
    Color onBg = theme().on_color(alpha);
    Color onFg = theme().on_fg(alpha);
    auto chevron = [&](float x, float y, float s, Color c) {
        std::vector<D2D1_POINT_2F> p;
        p.push_back(D2D1::Point2F(x - s * 0.35f, y - s * 0.5f));
        p.push_back(D2D1::Point2F(x + s * 0.3f, y));
        p.push_back(D2D1::Point2F(x - s * 0.35f, y + s * 0.5f));
        gfx_.strokePath(p, s * 0.16f, c);
    };
    auto darkText = [&](float a) { return rgba(0x1E1E22, a * alpha); };

    // ---- 音量 Slider（34 高胶囊）+ MixerChip ----
    float vy = top;
    const float volW = leftW - 6.0f - 30.0f;
    {
        float pr = clampf((float)vol / 100.0f, 0.0f, 1.0f);
        float h = 34.0f, rad = 17.0f;
        gfx_.fillRounded(lx, vy, volW, h, rad, theme().track_c(alpha));
        if (pr > 0.0f) {
            float fw = (std::max)(h, volW * pr);
            if (fw > volW) fw = volW;
            gfx_.fillRounded(lx, vy, fw, h, rad, theme().fill_c(alpha));
        }
        bool darkIcon = pr * volW > h * 0.8f;
        Color ic = darkIcon ? darkText(1.0f) : theme().text(0.85f * alpha);
        gfx_.icon(muted ? L"\uE74F" : (vol < 34 ? L"\uE995" : L"\uE767"), lx + h * 0.525f, vy + h * 0.5f,
                  14.0f, ic);
        std::wstring txt = muted ? L"静音" : std::to_wstring(vol);
        Color tc = pr > 0.9f ? darkText(0.67f) : t2;
        gfx_.text(txt, lx, vy, volW - 12.0f, h, 11.5f, 500, tc, 2, 1);
    }
    {
        float mx = lx + volW + 6.0f, my = vy;
        bool hov = (ctlHover_ == -8);
        gfx_.fillRounded(mx, my, 30.0f, 34.0f, 10.0f, hov ? theme().hover_c(alpha) : card);
        chevron(mx + 15.0f, my + 17.0f, 11.0f, theme().text((hov ? 0.88f : 0.72f) * alpha));
    }

    // ---- 输出 / 输入设备胶囊 ----
    const std::wstring devLabels[2] = {
        ctlOutName_.empty() ? std::wstring(L"输出设备")
                            : L"输出 · " + (ctlOutName_.size() > 12 ? ctlOutName_.substr(0, 11) + L"…" : ctlOutName_),
        ctlInName_.empty() ? std::wstring(L"输入设备")
                           : L"输入 · " + (ctlInName_.size() > 12 ? ctlInName_.substr(0, 11) + L"…" : ctlInName_)};
    for (int i = 0; i < 2; ++i) {
        float dw = (leftW - 6.0f) / 2.0f;
        float dx = lx + i * (dw + 6.0f);
        float dy = vy + 42.0f;
        gfx_.fillRounded(dx, dy, dw, 26.0f, 13.0f, card);
        gfx_.icon(i == 0 ? L"\uE767" : L"\uE720", dx + 16.0f, dy + 13.0f, 12.0f, t2);
        std::wstring lb = wbElideRight(gfx_, devLabels[i], 11.0f, 500, dw - 30.0f);
        gfx_.text(lb, dx + 27.0f, dy, dw - 31.0f, 26.0f, 11.0f, 500, t2, 0, 1);
    }

    // ---- 亮度 Slider ----
    if (GetTickCount64() - g_ctlBrightAt > 4000 || g_ctlBright < 0) {
        g_ctlBrightAt = GetTickCount64();
        g_ctlBright = metricBrightness();
    }
    const int bright = g_ctlBright;
    {
        float by = vy + 76.0f, h = 34.0f, rad = 17.0f;
        float pr = bright < 0 ? 0.0f : clampf((float)bright / 100.0f, 0.0f, 1.0f);
        gfx_.fillRounded(lx, by, leftW, h, rad, theme().track_c(alpha));
        if (pr > 0.0f) {
            float fw = (std::max)(h, leftW * pr);
            if (fw > leftW) fw = leftW;
            gfx_.fillRounded(lx, by, fw, h, rad, theme().fill_c(alpha));
        }
        bool darkIcon = pr * leftW > h * 0.8f;
        iconSun(gfx_, lx + h * 0.525f, by + h * 0.5f, 14.0f,
                darkIcon ? darkText(1.0f) : theme().text(0.85f * alpha));
        std::wstring txt = bright < 0 ? L"不支持" : std::to_wstring(bright);
        Color tc = pr > 0.9f ? darkText(0.67f) : t2;
        gfx_.text(txt, lx, by, leftW - 12.0f, h, 11.5f, 500, tc, 2, 1);
    }

    // ---- Clash 卡片（仅 Clash Verge 运行时显示）----
    if (cs.ok) {
        float cy = vy + 118.0f;
        gfx_.fillRounded(lx, cy, leftW, 82.0f, ui::kCardR, card);
        const std::wstring ct = L"Clash Verge";
        gfx_.text(ct, lx + 14.0f, cy + 10.0f, 100.0f, 28.0f, 13.0f, 600, t1, 0, 1);
        // 速度（标题与打开按钮之间，随宽度右对齐省略，不再和标题重叠）
        float spX = lx + 14.0f + gfx_.textWidth(ct, 13.0f, 600) + 6.0f;
        float spR = lx + leftW - 10.0f - 28.0f - 6.0f;
        std::wstring sp = L"↑ " + fmtBytes((unsigned long long)cs.up, true) + L"  ↓ " +
                          fmtBytes((unsigned long long)cs.down, true);
        bool openHov = ctlHover_ == 9;
        if (openHov) gfx_.fillRounded(lx + leftW - 10.0f - 28.0f, cy + 10.0f, 28.0f, 28.0f, 8.0f,
                                      theme().hover_c(alpha));
        gfx_.icon(L"\uE8A7", lx + leftW - 10.0f - 14.0f, cy + 10.0f + 14.0f, 12.0f, theme().text(0.82f * alpha));
        if (spR > spX + 4.0f)
            gfx_.text(wbElideRight(gfx_, sp, 11.5f, 500, spR - spX), spX, cy + 10.0f, spR - spX, 28.0f, 11.5f, 500,
                      t2, 2, 1);
        // 模式 Segmented（宽 128，高 28）
        float my = cy + 10.0f + 28.0f + 6.0f;
        float mx0 = lx + 14.0f, mw = 128.0f / 3.0f;
        for (int i = 0; i < 3; ++i) {
            bool on = (i == ctlMode_);
            if (on) gfx_.fillRounded(mx0 + i * mw + 1.0f, my + 1.0f, mw - 2.0f, 26.0f, 9.0f, white(0.20f * alpha));
            const wchar_t* nm = i == 0 ? L"规则" : (i == 1 ? L"全局" : L"直连");
            gfx_.text(nm, mx0 + i * mw, my, mw, 28.0f, 11.5f, on ? 600 : 500, on ? t1 : t3, 1, 1);
        }
        // 节点胶囊（剩余宽度，最大 60）
        float nx = mx0 + 128.0f + 8.0f, nw = lx + leftW - 10.0f - nx, nh = 28.0f;
        gfx_.fillRounded(nx, my, nw, nh, 14.0f, theme().track_c(alpha));
        gfx_.icon(L"\uE774", nx + 15.0f, my + 14.0f, 11.0f, t2);
        std::wstring sn = cs.node;
        size_t at = sn.find(L'@');
        if (at != std::wstring::npos) sn = sn.substr(at + 1, 5);
        if (sn.empty()) sn = L"—";
        if (cs.delay > 0) sn += L" " + std::to_wstring(cs.delay) + L"ms";
        gfx_.text(wbElideRight(gfx_, sn, 10.5f, 500, nw - 30.0f), nx + 26.0f, my, nw - 30.0f, nh, 10.5f, 500, t2,
                  0, 1);
    }

    // ---- 右列磁贴 ----
    ctlRefreshDisplay(false);
    RadioSnapshot rs = radio_.state();
    std::wstring proxySub = cs.sysproxy ? L"127.0.0.1" : L"已关闭";
    struct TileData {
        std::wstring title, sub;
        int icon;
        bool on, enabled, split;
    };
    TileData all[6];
    auto wifiSub = rs.wifiAvailable
                       ? (rs.wifiOn ? (rs.wifiSsid.empty() ? std::wstring(L"已开启")
                                                           : rs.wifiSsid +
                                                                 (rs.wifiSignal > 0 ? L" · " + std::to_wstring(rs.wifiSignal) + L"%" : L""))
                                    : std::wstring(L"已关闭"))
                       : std::wstring(L"未检测到 · 点击打开设置");
    all[0] = {L"WLAN", wifiSub, 0, rs.wifiOn, rs.wifiAvailable, true};
    all[1] = {L"蓝牙", rs.btAvailable ? (rs.btOn ? L"已开启" : L"已关闭") : L"未检测到 · 点击打开设置", 1, rs.btOn,
              rs.btAvailable, true};
    all[2] = {L"系统代理", proxySub, 2, cs.sysproxy, cs.ok, false};
    all[3] = {L"TUN 模式", cs.tun ? L"已开启" : L"已关闭", 3, cs.tun, cs.ok, false};
    all[4] = {L"护眼模式", ctlNight_ ? L"已开启" : L"已关闭", 4, ctlNight_, true, false};
    all[5] = {L"HDR", ctlHdrSup_ ? (ctlHdrOn_ ? L"已开启" : L"已关闭") : L"不支持", 5, ctlHdrOn_, ctlHdrSup_,
              false};
    int visIds[6], visCount = 0;
    ctlVisibleTiles(cs.ok, visIds, visCount);
    for (int vi = 0; vi < visCount; ++vi) {
        int id = visIds[vi];
        const TileData& d = all[id];
        float x, y;
        ctlTilePos(b.x, b.y, cs.ok, vi, x, y);
        float tw = cardW, th = 52.0f;
        bool hov = (ctlHover_ == id);
        if (d.split && d.on) {
            gfx_.fillRounded(x, y, tw, th, 16.0f, hov ? theme().on_color(alpha) : onBg);
            if (ctlMoreHover_ == id) {
                float mrX = x + cardW - 1.0f - 30.0f;
                gfx_.fillRounded(mrX + 3.0f, y + 3.0f, 24.0f, th - 6.0f, 12.0f, white(46.0f / 255.0f * alpha));
            }
        } else {
            gfx_.fillRounded(x, y, tw, th, 16.0f, hov ? theme().hover_c(alpha) : card);
            if (d.split && ctlMoreHover_ == id) {
                float mrX = x + cardW - 1.0f - 30.0f;
                gfx_.fillRounded(mrX + 3.0f, y + 3.0f, 24.0f, th - 6.0f, 12.0f, theme().hover_c(alpha));
            }
        }
        bool splitOn = d.split && d.on;
        // 图标圆（d=36）
        float cr = 36.0f, ccx = x + 1.0f + 8.0f + cr * 0.5f, ccy = y + 26.0f;
        if (splitOn) {
            // 整块已用强调色，白图标直接放圆区
        } else {
            gfx_.fillCircle(ccx, ccy, cr * 0.5f, d.on ? theme().on_color(alpha) : theme().track_c(alpha));
        }
        Color fg = splitOn ? onFg : (d.on ? onFg : theme().text((d.enabled ? 1.0f : 0.45f) * alpha));
        Color fg2 = splitOn ? theme().on_fg(0.78f * alpha) : theme().text2((d.enabled ? 1.0f : 0.45f) * alpha);
        if (splitOn) fg = theme().on_fg((d.enabled ? 1.0f : 0.45f) * alpha);
        Color ic = d.on ? (d.split ? fg : onFg) : theme().text((d.enabled ? 0.85f : 0.45f * 0.85f) * alpha);
        switch (d.icon) {
            case 0: iconWifi(gfx_, ccx, ccy - 1.0f, 15.0f, ic); break;
            case 1: iconBluetooth(gfx_, ccx, ccy, 15.0f, ic); break;
            case 2: iconGlobe(gfx_, ccx, ccy, 15.0f, ic); break;
            case 3: iconBolt(gfx_, ccx, ccy, 15.0f, ic); break;
            case 4: iconMoon(gfx_, ccx, ccy, 15.0f, ic); break;
            default: iconSun(gfx_, ccx, ccy, 14.0f, ic); break;
        }
        float tx = x + 1.0f + 8.0f + 36.0f + 9.0f;
        float availW = d.split ? (x + cardW - 1.0f - 30.0f - tx - 4.0f) : (x + cardW - 1.0f - tx - 6.0f);
        if (!d.sub.empty()) {
            gfx_.text(wbElideRight(gfx_, d.title, 12.5f, 600, availW), tx, y + 4.0f, availW, 21.0f, 12.5f, 600, fg, 0, 2);
            gfx_.text(wbElideRight(gfx_, d.sub, 11.0f, 400, availW), tx, y + 25.0f, availW, 19.0f, 11.0f, 400, fg2,
                      0, 1);
        } else {
            gfx_.text(wbElideRight(gfx_, d.title, 12.5f, 600, availW), tx, y, availW, th, 12.5f, 600, fg, 0, 1);
        }
        if (d.split) {
            float mrX = x + cardW - 1.0f - 30.0f;
            gfx_.strokePath({{mrX, y + 12.0f}, {mrX, y + th - 12.0f}}, 1.0f,
                            splitOn ? white(60.0f / 255.0f * alpha) : theme().text(0.14f * alpha));
            gfx_.icon(L"\uE76C", mrX + 15.0f, y + 26.0f, 12.0f,
                      splitOn ? theme().on_fg(0.9f * alpha) : theme().text(0.72f * alpha));
        }
    }
    (void)rx;
    (void)mainH;
}

void Island::drawMsg(float alpha) {
    Box b = islandBox();
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    float tileX[3], tileY;
    float tileW, tileH, clearX, clearY, clearW, clearH, listX, listY, listW, listH;
    msgLayout(b, tileX, &tileY, tileW, tileH, clearX, clearY, clearW, clearH, listX, listY, listW, listH);
    const NotifyCounts cnt = notifyCounts_;
    const auto hist = notify_.history();

    const wchar_t* kinds[3] = {L"qq", L"wechat", L"mail"};
    const wchar_t* names[3] = {L"QQ", L"微信", L"邮件"};
    // 原版 AppTile 使用 Fluent 图标：qq=G.CHAT(E8F2) / wechat=G.MESSAGE(E8BD) / mail=G.MAIL(E715)
    const wchar_t* glyphs[3] = {L"\uE8F2", L"\uE8BD", L"\uE715"};
    int counts[3] = {cnt.qq, cnt.wechat, cnt.mail};

    // 三张应用卡（对齐原版 AppTile：高 84 / 圆角 18 / 左上彩色圆 30 + 名称 / 大号未读数 / 最近时间）
    for (int i = 0; i < 3; ++i) {
        float x = tileX[i], y = tileY;
        bool hov = (msgHover_ == i);
        gfx_.fillRounded(x, y, tileW, tileH, ui::kCardR, theme().card(alpha * (1.0f + (hov ? 0.6f : 0.0f))));
        unsigned tint = notifyTint(kinds[i]);
        gfx_.fillCircle(x + 27, y + 27, 15, rgba(tint, alpha));
        gfx_.icon(glyphs[i], x + 27, y + 27, 14.0f, white(alpha));
        gfx_.text(names[i], x + 50, y + 16, tileW - 58, 22, 13.0f, 700, t1, 0, 1);
        wchar_t nb[16];
        swprintf(nb, 16, L"%d", counts[i]);
        Color cnum = counts[i] > 0 ? rgba(tint, alpha) : t3;
        gfx_.text(nb, x + 14, y + 46, tileW - 28, 30, 22.0f, 700, cnum, 0, 1);
        std::wstring when;
        for (const auto& h : hist) {
            if (h.kind == kinds[i]) {
                time_t tt = (time_t)h.time;
                struct tm lt{};
                localtime_s(&lt, &tt);
                wchar_t wb[16];
                swprintf(wb, 16, L"%02d:%02d", lt.tm_hour, lt.tm_min);
                when = wb;
                break;
            }
        }
        if (!when.empty())
            gfx_.text(when, x + 14, y + 52, tileW - 26, 24, 11.0f, 400, t3, 2, 1);
    }

    // 全部已读按钮（标准胶囊：高 30，12.5 Medium）
    {
        bool hov = (msgHover_ == 3);
        gfx_.fillRounded(clearX, clearY, clearW, clearH, ui::kPillR, theme().hover_c(alpha * (hov ? 1.3f : 1.0f)));
        Color tc = t2;
        gfx_.icon(L"\uE73E", clearX + 20.0f, clearY + clearH / 2.0f, 11.0f, tc);
        gfx_.text(L"全部已读", clearX + 32.0f, clearY, clearW - 42.0f, clearH, 12.5f, 500, tc, 0, 1);
    }

    // 历史列表（每行 30px）：彩色圆点 + 应用名 + 描述 + HH:MM（对齐原版 HistoryList）
    gfx_.pushClip(listX, listY, listW, listH);
    if (hist.empty()) {
        gfx_.text(L"暂无", listX, listY, listW, (std::min)(listH, 30.0f), 12.0f, 400, t3, 1, 1);
    } else {
        float total = (float)hist.size() * 30.0f;
        float maxS = (std::max)(0.0f, total - listH);
        if (msgScroll_ > maxS) msgScroll_ = maxS;
        if (msgScroll_ < 0.0f) msgScroll_ = 0.0f;
        for (size_t i = 0; i < hist.size(); ++i) {
            float y = listY + (float)i * 30.0f - msgScroll_;
            if (y + 30.0f < listY || y > listY + listH) continue;
            const NotifyEntry& r = hist[i];
            gfx_.fillEllipse(listX + 10.0f, y + 15.0f, 4.0f, 4.0f, rgba(notifyTint(r.kind), alpha));
            gfx_.text(r.name, listX + 24.0f, y, 76.0f, 30.0f, 12.5f, 500, t1, 0, 1);
            std::wstring desc = r.kind == L"mail"
                                    ? (!r.code.empty() ? L"验证码 " + r.code + L" · 点击复制" : L"新邮件")
                                    : (!r.sender.empty() ? r.sender + L" 发来消息" : L"新消息");
            float dw = listW - 170.0f;
            desc = actEllipsis(gfx_, desc, dw, 12.5f, 400);
            gfx_.text(desc, listX + 100.0f, y, dw, 30.0f, 12.5f, 400, t2, 0, 1);
            time_t tt = (time_t)r.time;
            struct tm lt{};
            localtime_s(&lt, &tt);
            wchar_t wb[16];
            swprintf(wb, 16, L"%02d:%02d", lt.tm_hour, lt.tm_min);
            gfx_.text(wb, listX + listW - 60.0f, y, 60.0f, 30.0f, 11.5f, 400, t3, 2, 1);
        }
    }
    gfx_.popClip();
}

// WMO 天气码 → 图标种类 / 中文描述（0 晴 1 少云 2 阴 3 雾 4 雨 5 雪 6 雷）
static int weatherKind(int c) {
    if (c == 0) return 0;
    if (c == 1 || c == 2) return 1;
    if (c == 3) return 2;
    if (c == 45 || c == 48) return 3;
    if ((c >= 51 && c <= 67) || (c >= 80 && c <= 82)) return 4;
    if ((c >= 71 && c <= 77) || c == 85 || c == 86) return 5;
    if (c >= 95) return 6;
    return 1;
}

static const wchar_t* weatherDesc(int c) {
    if (c == 0) return L"晴";
    if (c == 1) return L"晴间多云";
    if (c == 2) return L"多云";
    if (c == 3) return L"阴";
    if (c == 45 || c == 48) return L"雾";
    if (c >= 51 && c <= 57) return L"毛毛雨";
    if (c == 66 || c == 67) return L"冻雨";
    if ((c >= 61 && c <= 65) || (c >= 80 && c <= 82)) return L"雨";
    if ((c >= 71 && c <= 77) || c == 85 || c == 86) return L"雪";
    if (c >= 95) return L"雷阵雨";
    return L"多云";
}

// 天气图标（kind: 0 晴 1 少云 2 阴 3 雾 4 雨 5 雪 6 雷；moon 用来画夜间月亮）
static void drawCloud(Gfx& g, float cx, float cy, float s, Color c) {
    g.fillCircle(cx - s * 0.22f, cy + s * 0.02f, s * 0.20f, c);
    g.fillCircle(cx + s * 0.02f, cy - s * 0.10f, s * 0.26f, c);
    g.fillCircle(cx + s * 0.26f, cy + s * 0.04f, s * 0.19f, c);
    g.fillRounded(cx - s * 0.24f, cy + s * 0.02f, s * 0.50f, s * 0.20f, s * 0.10f, c);
}

static void drawWeatherIcon(Gfx& g, int code, bool day, float cx, float cy, float s, Color c) {
    // 对齐原版 services/weather.py _wmo + _SYMBOL + weather_glyph：
    // 晴(日) ☀ / 晴(夜) Fluent 月亮 E708 / 少云(日) 🌤 / 少云(夜) 与阴 ☁ /
    // 雾 🌫 / 阵雨 🌧 / 小中大雨(日) 🌦 夜 🌧 / 冻雨与雪 ❄ / 雷 🌩，全部以 Segoe UI Symbol 单色绘制
    static const wchar_t* kSym = L"Segoe UI Symbol";
    auto sym = [&](const wchar_t* glyph) { g.iconIn(kSym, glyph, cx, cy, s, c); };
    if (code == 0) {
        if (!day) { g.icon(L"\uE708", cx, cy, s, c); return; }
        sym(L"\u2600");  // ☀
        return;
    }
    if (code == 1 || code == 2) {
        if (day) sym(L"\U0001F324");  // 🌤
        else sym(L"\u2601");          // 夜间少云 → ☁
        return;
    }
    if (code == 3) { sym(L"\u2601"); return; }
    if (code == 45 || code == 48) { sym(L"\U0001F32B"); return; }  // 🌫
    if ((code >= 51 && code <= 57) || (code >= 80 && code <= 82)) { sym(L"\U0001F327"); return; }  // 🌧
    if (code >= 61 && code <= 65) {
        if (day) sym(L"\U0001F326");  // 🌦 晴间雨
        else sym(L"\U0001F327");      // 🌧
        return;
    }
    if ((code >= 66 && code <= 67) || (code >= 71 && code <= 77) || code == 85 || code == 86) {
        sym(L"\u2744");  // ❄（原版 66/67 冻雨也映射 13 → ❄）
        return;
    }
    if (code >= 95) { sym(L"\U0001F329"); return; }  // 🌩
    sym(L"\u2601");
}

std::vector<WeatherData> Island::weatherList() {
    auto l = weather_.snapshotAll();
    if (l.empty()) {
        WeatherData d;
        d.city = utf8toW(cfg_ ? cfg_->root.strOr("weather.city", "萍乡") : "萍乡");
        l.push_back(d);
    }
    return l;
}

static std::wstring elideChipName(Gfx& g, const std::wstring& name, float maxW) {
    if (g.textWidth(name, 11.5f, 600) <= maxW) return name;
    std::wstring s = name;
    while (s.size() > 1 && g.textWidth(s + L"…", 11.5f, 600) > maxW) s.pop_back();
    return s + L"…";
}

Island::WeatherHead Island::weatherHeadLayout(float bx, float bw, float top, const std::vector<WeatherData>& list) {
    (void)top;
    WeatherHead h;
    float x = bx + 12.0f;
    const float refreshX = bx + bw - 30.0f;
    const float limit = refreshX - 22.0f;
    for (size_t i = 0; i < list.size(); ++i) {
        const WeatherData& w = list[i];
        std::wstring name = elideChipName(gfx_, w.city.empty() ? L"城市" : w.city, 96.0f);
        wchar_t tb[16];
        if (w.ok) swprintf(tb, 16, L"%.0f°", w.temp);
        else wcscpy_s(tb, L"--°");
        float nw = gfx_.textWidth(name, 11.5f, 600), tw = gfx_.textWidth(tb, 11.0f, 500);
        float cw = 29.0f + nw + 6.0f + tw + 14.0f + (i == 0 ? 8.0f : 0.0f);
        if (i > 0 && x + cw + 4.0f + h.addW > limit) break;
        h.cx.push_back(x);
        h.cw.push_back(cw);
        x += cw + 4.0f;
    }
    h.addX = x;
    x += h.addW + 4.0f;
    h.editX = x;
    const float editLimit = refreshX - 10.0f;
    h.editW = clampf(editLimit - h.editX, 110.0f, 220.0f);
    if (addCityMode_) x += h.editW + 6.0f;
    h.msgX = x;
    h.refreshX = refreshX;
    return h;
}

void Island::beginAddCity() {
    addCityMode_ = true;
    addCityText_.clear();
    expandIsland();
    // 对齐原版天气页 _start_add：request_focus 取前台输入焦点（输入法候选词才能送进来）
    requestFocus();
    paint();
}

void Island::endAddCity() {
    bool was = addCityMode_;
    addCityMode_ = false;
    addCityText_.clear();
    releaseFocus();
    if (was && hwnd_) paint();
}

void Island::submitAddCity() {
    std::wstring q = addCityText_;
    size_t a = q.find_first_not_of(L" \t");
    if (a == std::wstring::npos) {
        weather_.addCity(L"");  // 提示「请输入城市名」
        endAddCity();
        return;
    }
    weather_.addCity(q);
    endAddCity();
}

void Island::weatherChipMenu(int idx) {
    POINT pt{};
    GetCursorPos(&pt);
    std::vector<WeatherData> list = weatherList();
    std::vector<StyledMenuItem> items;
    if (idx > 0) {
        StyledMenuItem it;
        it.text = L"设为默认";
        it.action = [this, idx]() {
            weather_.makeDefault(idx);
            citySel_ = 0;
            paint();
        };
        items.push_back(std::move(it));
    }
    {
        StyledMenuItem it;
        it.text = L"删除该城市";
        it.disabled = list.size() <= 1;
        it.action = [this, idx]() {
            if (citySel_ >= idx && citySel_ > 0) --citySel_;
            weather_.removeCity(idx);
            paint();
        };
        items.push_back(std::move(it));
    }
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}

// 天气 / 股票 / 额度共用的右上角刷新按钮：圆形浅底 + 开口环形箭头，刷新时持续旋转
static void drawRefreshButton(Gfx& gfx_, float cx, float cy, float alpha, bool hov, bool busy,
                              ULONGLONG& spinAt) {
    Theme& th = theme();
    // 圆形按钮底：常驻浅色圆底，悬停时加深
    drawIconButtonBg(gfx_, cx, cy, alpha, hov);
    float ang = 0.0f;
    if (busy) {
        ULONGLONG nowMs = GetTickCount64();
        if (!spinAt) spinAt = nowMs;
        ang = (float)((nowMs - spinAt) % 900ULL) / 900.0f * 6.28318530718f;
    } else {
        spinAt = 0;
    }
    Color rc = th.text(alpha);
    const float iR = 8.2f, iSw = 1.65f;
    // 开口环形箭头（圆环留出右上缺口 + 顺时针箭头），刷新时整体持续旋转
    const float a0 = 0.56f + ang;   // 约 32°，右下
    const float a1 = 5.72f + ang;   // 约 328°，右上，缺口约 64°
    std::vector<D2D1_POINT_2F> arc;
    arc.reserve(44);
    for (int i = 0; i <= 40; ++i) {
        float t = (float)i / 40.0f;
        float a = a0 + (a1 - a0) * t;
        arc.push_back(D2D1_POINT_2F{cx + iR * std::cos(a), cy + iR * std::sin(a)});
    }
    gfx_.strokePath(arc, iSw, rc);
    // 箭头：沿弧终点切线方向，尖端朝顺时针方向
    const float cs = std::cos(a1), sn = std::sin(a1);
    const float tx = -sn, ty = cs;
    const float nx = cs, ny = sn;
    const float ex = cx + iR * cs, ey = cy + iR * sn;
    D2D1_POINT_2F tip{ex + tx * 4.6f, ey + ty * 4.6f};
    D2D1_POINT_2F b1{ex - tx * 0.8f + nx * 3.2f, ey - ty * 0.8f + ny * 3.2f};
    D2D1_POINT_2F b2{ex - tx * 0.8f - nx * 3.2f, ey - ty * 0.8f - ny * 3.2f};
    gfx_.fillPolygon({tip, b1, b2}, rc);
}

void Island::drawWeather(float alpha) {
    Box b = islandBox();
    const float lx = b.x + ui::kPagePadX, top = b.y + ui::kPageTop;
    const float leftW = 250.0f;
    const float rx = lx + leftW + 12.0f;
    const float rightW = b.w - 24.0f - leftW - 12.0f;
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);

    std::vector<WeatherData> list = weatherList();
    if (citySel_ >= (int)list.size()) citySel_ = (int)list.size() - 1;
    if (citySel_ < 0) citySel_ = 0;
    WeatherData w = list[citySel_];
    WeatherHead hd = weatherHeadLayout(b.x, b.w, top, list);

    // 顶部：城市胶囊 + 添加 / 输入框 + 刷新
    for (size_t i = 0; i < list.size() && i < hd.cx.size(); ++i) {
        const WeatherData& c = list[i];
        float x = hd.cx[i], cw = hd.cw[i];
        bool sel = (int)i == citySel_;
        if (sel) {
            gfx_.fillRounded(x, top, cw, ui::kPillH, ui::kPillR, theme().active_pill(alpha));
        } else if (weatherHover_ == (int)i)
            gfx_.fillRounded(x, top, cw, ui::kPillH, ui::kPillR, theme().hover_c(alpha));
        std::wstring name = elideChipName(gfx_, c.city.empty() ? L"城市" : c.city, 96.0f);
        wchar_t tb[16];
        if (c.ok) swprintf(tb, 16, L"%.0f°", c.temp);
        else wcscpy_s(tb, L"--°");
        drawWeatherIcon(gfx_, c.ok ? c.code : 3, c.ok ? c.isDay : true, x + 17.0f, top + 15.0f, 16.0f, sel ? t1 : t2);
        float nw = gfx_.textWidth(name, 11.5f, 600);
        gfx_.text(name, x + 27.0f, top, nw + 4.0f, ui::kPillH, 11.5f, 600,
                  sel ? theme().pill_text(alpha) : theme().text(0.86f * alpha), 0, 1);
        gfx_.text(tb, x + 27.0f + nw + 5.0f, top, 44.0f, ui::kPillH, 11.0f, 500, sel ? t2 : t3, 0, 1);
        if (i == 0) gfx_.fillCircle(x + cw - 9.0f, top + 8.0f, 2.4f, theme().on_color(alpha));
    }
    if (addCityMode_) {
        gfx_.fillRounded(hd.editX, top, hd.editW, 30.0f, 15.0f, white(0.10f * alpha));
        gfx_.strokeRounded(hd.editX + 0.5f, top + 0.5f, hd.editW - 1.0f, 29.0f, 14.5f, 1.0f,
                           rgba(0x6FA8FF, 0.75f * alpha));
        const float tx = hd.editX + 14.0f;
        if (addCityText_.empty())
            gfx_.text(L"输入城市名", tx, top, hd.editW - 24.0f, 30.0f, 11.5f, 400, t3, 0, 1);
        else
            gfx_.text(addCityText_, tx, top, hd.editW - 24.0f, 30.0f, 11.5f, 500, t1, 0, 1);
        float cxp = tx + gfx_.textWidth(addCityText_, 11.5f, 500) + 1.0f;
        if (((GetTickCount64() / 500) % 2) == 0)
            gfx_.fillRounded(cxp, top + 8.0f, 1.5f, 14.0f, 0.75f, white(0.9f * alpha));
    } else {
        float ax = hd.addX + 14.0f, ay = top + 15.0f;
        bool hov = weatherHover2_ == 1;
        drawIconButtonBg(gfx_, ax, ay, alpha, hov);
        gfx_.strokePath({{ax - 5.0f, ay}, {ax + 5.0f, ay}}, 1.6f, hov ? t1 : t2);
        gfx_.strokePath({{ax, ay - 5.0f}, {ax, ay + 5.0f}}, 1.6f, hov ? t1 : t2);
    }
    {
        float rcx = hd.refreshX, rcy = top + 15.0f;
        drawRefreshButton(gfx_, rcx, rcy, alpha, weatherHover2_ == 2, weather_.refreshing(), weatherSpinAt_);
    }
    // 状态提示（「正在查找 X…」/「已添加 X」/「找不到城市」），显示 5 秒，占底部一行
    {
        int ver = 0;
        std::wstring m = weather_.message(&ver);
        if (ver != weatherMsgVer_) {
            weatherMsgVer_ = ver;
            weatherMsgAt_ = GetTickCount64();
        }
        bool showMsg = !m.empty() && GetTickCount64() - weatherMsgAt_ < 5000;
        std::wstring line = showMsg ? m : ((w.ok && !w.error.empty()) ? (L"更新失败：" + w.error) : L"");
        if (!line.empty())
            gfx_.text(line, b.x + 12.0f, top + 345.0f, b.w - 24.0f, 18.0f, 10.5f, 400, t3, 1, 1);
    }

    if (!w.ok) {
        drawWeatherIcon(gfx_, 3, true, lx + 40, top + 84, 44.0f, t3);
        gfx_.text(w.error.empty() ? L"正在获取天气…" : w.error, lx + 76, top + 66, 260, 26, 14.0f, 600, t2, 0, 1);
        gfx_.text(w.error.empty() ? L"需要联网（open-meteo）" : L"点击右上角刷新重试", lx + 76, top + 92, 260, 20,
                  10.5f, 400, t3, 0, 1);
        return;
    }

    // 左：大图标 + 温度
    const int kind = weatherKind(w.code);
    const wchar_t* desc = weatherDesc(w.code);
    drawWeatherIcon(gfx_, w.code, w.isDay, lx + 30, top + 62, 52.0f, t1);
    {
        wchar_t tb[16];
        swprintf(tb, 16, L"%.0f°", w.temp);
        gfx_.text(tb, lx + 68, top + 34, 160, 56, 44.0f, 300, t1, 0, 1);
    }
    gfx_.text(desc, lx + 2, top + 96, 160, 22, 15.0f, 600, t1, 0, 1);
    {
        wchar_t sb[80];
        swprintf(sb, 80, L"%s  最低 %.0f° 最高 %.0f°", w.city.c_str(), w.tmin, w.tmax);
        gfx_.text(sb, lx + 2, top + 118, 240, 20, 10.5f, 400, t3, 0, 1);
    }

    // 左：4×2 指标
    {
        struct M { const wchar_t* k; std::wstring v; };
        wchar_t v1[32], v2[32], v3[32], v4[32], v5[32], v6[32];
        swprintf(v1, 32, L"%.0f°", w.feels);
        swprintf(v2, 32, L"%.0f%%", w.humidity);
        const wchar_t* dirName = L"北";
        {
            const double d = w.windDir;
            if (d >= 22.5 && d < 67.5) dirName = L"东北";
            else if (d >= 67.5 && d < 112.5) dirName = L"东";
            else if (d >= 112.5 && d < 157.5) dirName = L"东南";
            else if (d >= 157.5 && d < 202.5) dirName = L"南";
            else if (d >= 202.5 && d < 247.5) dirName = L"西南";
            else if (d >= 247.5 && d < 292.5) dirName = L"西";
            else if (d >= 292.5 && d < 337.5) dirName = L"西北";
        }
        swprintf(v3, 32, L"%s风 %.2fm/s", dirName, w.wind);
        swprintf(v4, 32, L"%.0fkm", w.vis);
        swprintf(v5, 32, L"%.0f%%", w.cloud);
        swprintf(v6, 32, L"%.1fhPa", w.pressure);
        const wchar_t* keys[8] = {L"体感", L"湿度", L"风", L"能见度", L"云量", L"气压", L"日出", L"日落"};
        std::wstring vals[8] = {v1, v2, v3, v4, v5, v6, L"--:--", L"--:--"};
        if (w.sunriseMin >= 0) {
            wchar_t sr[16];
            swprintf(sr, 16, L"%02d:%02d", w.sunriseMin / 60, w.sunriseMin % 60);
            vals[6] = sr;
        }
        if (w.sunsetMin >= 0) {
            wchar_t ss[16];
            swprintf(ss, 16, L"%02d:%02d", w.sunsetMin / 60, w.sunsetMin % 60);
            vals[7] = ss;
        }
        const float cw2 = (leftW - 8.0f) / 2.0f;
        for (int i = 0; i < 8; ++i) {
            int col = i % 2, row = i / 2;
            float x = lx + col * (cw2 + 8.0f);
            float y = top + 146.0f + row * 26.0f;
            gfx_.text(keys[i], x, y, 52, 20, 10.0f, 400, t3, 0, 1);
            gfx_.text(vals[i], x + 40, y, cw2 - 40, 20, 10.5f, 600, t2, 0, 1);
        }
    }

    // 右：7 天
    if (!w.daily.empty()) {
        const wchar_t* wd[7] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
        SYSTEMTIME st{};
        GetLocalTime(&st);
        int todayIdx = st.wDayOfWeek;
        double gmin = 1e9, gmax = -1e9;
        for (auto& d : w.daily) {
            gmin = (std::min)(gmin, d.tmin);
            gmax = (std::max)(gmax, d.tmax);
        }
        if (gmax - gmin < 1) gmax = gmin + 1;
        const float rowH = 29.0f;
        for (size_t i = 0; i < w.daily.size() && i < 7; ++i) {
            const WeatherDay& d = w.daily[i];
            float y = top + 42.0f + (float)i * rowH;
            std::wstring label = (i == 0) ? L"今天" : wd[(todayIdx + (int)i) % 7];
            gfx_.text(label, rx, y, 46, 22, 11.0f, i == 0 ? 700 : 500, i == 0 ? t1 : t2, 0, 1);
            int kk = 1;
            kk = weatherKind(d.code);
            (void)kk;
            drawWeatherIcon(gfx_, d.code, true, rx + 62, y + 11, 17.0f, t2);
            wchar_t pb[16];
            swprintf(pb, 16, L"%.0f%%", d.pop);
            gfx_.text(pb, rx + 74, y, 40, 22, 10.0f, 400, t3, 0, 1);
            // 温度条
            float barX = rx + 112.0f, barW = rightW - 112.0f - 64.0f;
            gfx_.fillRounded(barX, y + 9.0f, barW, 4.0f, 2.0f, white(0.10f * alpha));
            float x0 = barX + (float)((d.tmin - gmin) / (gmax - gmin)) * barW;
            float x1 = barX + (float)((d.tmax - gmin) / (gmax - gmin)) * barW;
            gfx_.fillRounded(x0, y + 9.0f, (std::max)(4.0f, x1 - x0), 4.0f, 2.0f,
                             rgba(0x7FB6FF, 0.85f * alpha));
            wchar_t tb[32];
            swprintf(tb, 32, L"%.0f°  %.0f°", d.tmin, d.tmax);
            gfx_.text(tb, rx + rightW - 60, y, 60, 22, 10.5f, 500, t2, 2, 1);
        }
    }

    // 底：逐小时
    if (!w.hourly.empty()) {
        const int n = (int)w.hourly.size();
        const float cellW = (b.w - 24.0f) / 8.0f;
        float y = top + 252.0f;
        for (int i = 0; i < n && i < 8; ++i) {
            const WeatherHour& h = w.hourly[i];
            float x = lx + (float)i * cellW;
            wchar_t hb[16];
            swprintf(hb, 16, L"%d时", h.hour);
            gfx_.text(hb, x, y, cellW, 18, 10.0f, 400, t3, 1, 1);
            int kk = 1;
            kk = weatherKind(h.code);
            (void)kk;
            drawWeatherIcon(gfx_, h.code, h.isDay, x + cellW / 2, y + 36, 20.0f, t2);
            wchar_t tb[16];
            swprintf(tb, 16, L"%.0f°", h.temp);
            gfx_.text(tb, x, y + 52, cellW, 18, 11.0f, 600, t1, 1, 1);
            if (h.pop > 0.5) {
                wchar_t pb[16];
                swprintf(pb, 16, L"%.0f%%", h.pop);
                gfx_.text(pb, x, y + 70, cellW, 16, 9.0f, 400, rgba(0x7FB6FF, alpha), 1, 1);
            }
        }
    }
}


// ===================== 剪贴板 / 翻译页 字形与排版辅助 =====================
static void drawPinGlyph(Gfx& g, float cx, float cy, float s, Color c);
static void drawTrashGlyph(Gfx& g, float cx, float cy, float s, Color c);
static void drawXGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.CLOSE（E711）
    g.icon(L"\uE711", cx, cy, (std::max)(8.0f, s * 1.6f), c);
}

static void drawCopyGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.COPY（E8C8）
    g.icon(L"\uE8C8", cx, cy, (std::max)(9.0f, s * 2.0f), c);
}

static void drawClipboardGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.CLIP（E77F）
    g.icon(L"\uE77F", cx, cy, (std::max)(9.0f, s * 1.8f), c);
}

static void drawTranslateGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.TRANSLATE（F2B7）
    g.icon(L"\uF2B7", cx, cy, (std::max)(9.0f, s * 2.0f), c);
}

static bool strAllBlank(const std::wstring& s) {
    for (wchar_t ch : s) {
        if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n' && ch != 0x3000 && ch != 0x00A0) return false;
    }
    return true;
}

static std::wstring strStrip(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n' || s[a] == 0x3000)) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n' || s[b - 1] == 0x3000)) --b;
    return s.substr(a, b - a);
}

static std::wstring strCollapseWs(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size());
    bool sp = false;
    for (wchar_t ch : s) {
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == 0x3000 || ch == 0x00A0) {
            if (!o.empty()) sp = true;
        } else {
            if (sp) { o.push_back(L' '); sp = false; }
            o.push_back(ch);
        }
    }
    return o;
}

static std::wstring glyphElide(Gfx& g, const std::wstring& s, float px, int weight, float maxW) {
    if (maxW <= 6.0f) return L"";
    if (g.textWidth(s, px, weight) <= maxW) return s;
    std::wstring t = s;
    while (t.size() > 1 && g.textWidth(t + L"…", px, weight) > maxW) t.pop_back();
    return t + L"…";
}

// 按宽贪心折行（逐字符测宽，结果由调用方缓存）
static std::vector<std::wstring> wrapByChar(Gfx& g, const std::wstring& text, float px, int weight, float maxW,
                                            int maxLines, bool& truncated) {
    truncated = false;
    std::vector<std::wstring> out;
    if (maxW <= 6.0f || text.empty()) return out;
    // 快路径：不需要折行
    if (text.find(L'\n') == std::wstring::npos && g.textWidth(text, px, weight) <= maxW) {
        out.push_back(text);
        return out;
    }
    std::wstring cur;
    float cw = 0.0f;
    for (size_t i = 0; i < text.size(); ++i) {
        wchar_t ch = text[i];
        if (ch == L'\n') {
            out.push_back(cur);
            cur.clear();
            cw = 0.0f;
            if (maxLines > 0 && (int)out.size() > maxLines) break;
            continue;
        }
        float w = g.textWidth(std::wstring(1, ch), px, weight);
        if (cw + w > maxW && !cur.empty()) {
            out.push_back(cur);
            cur.clear();
            cw = 0.0f;
            if (maxLines > 0 && (int)out.size() > maxLines) break;
            if (ch == L' ') continue;
        }
        cur.push_back(ch);
        cw += w;
    }
    if (!cur.empty()) {
        if (!(maxLines > 0 && (int)out.size() > maxLines)) out.push_back(cur);
    }
    if (maxLines > 0 && (int)out.size() > maxLines) {
        truncated = true;
        out.resize(maxLines);
    }
    return out;
}

void Island::drawClip(float alpha) {
    Box b = islandBox();
    clipClampScroll();
    ClipLayout L = clipLayout(b);
    std::vector<int> order = clipOrdered();
    int n = (int)order.size();
    if (n == 0) {
        gfx_.text(L"暂无剪贴板记录", b.x, L.top + 20.0f, b.w, 22.0f, 12.5f, 400, theme().text3(alpha), 1, 1);
        gfx_.text(L"复制文字或图片后会自动出现在这里", b.x, L.top + 44.0f, b.w, 20.0f, 11.0f, 400, theme().text3(alpha * 0.8f), 1, 1);
        return;
    }
    // 右上「清空」
    {
        bool hov = (clipHoverN_ == -2);
        Color bg = theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
        gfx_.fillRounded(L.clearX, L.clearY, L.clearW, L.clearH, ui::kPillR, bg);
        drawTrashGlyph(gfx_, L.clearX + 21.0f, L.clearY + L.clearH * 0.5f, 8.0f, theme().text(0.92f * alpha));
        gfx_.text(L"清空", L.clearX + 34.0f, L.clearY, L.clearW - 44.0f, L.clearH, 12.5f, 500,
                  theme().text(0.92f * alpha), 0, 1);
    }
    float viewBottom = L.areaY + L.areaH;
    ULONGLONG now = GetTickCount64();
    gfx_.pushClip(b.x + 1.0f, L.areaY - 1.0f, b.w - 2.0f, L.areaH + 2.0f);
    for (int i = 0; i < n; ++i) {
        int row = i / 2, col = i % 2;
        float x = L.listX + col * (L.colW + 22.0f);
        float y = L.areaY + 2.0f - clipScroll_ + row * (L.rowH + 20.0f);
        if (y + L.rowH < L.areaY - 1.0f || y > viewBottom + 1.0f) continue;
        const ClipItem& it = clips_[order[i]];
        bool hov = (clipHoverN_ == i);
        bool flash = (clipFlashId_ == it.id && now < clipFlashUntil_);
        float w = L.colW, h = L.rowH;
        Color bg = flash ? theme().active_pill(alpha) : theme().card((hov ? 1.55f : 0.75f) * alpha);
        gfx_.fillRounded(x, y, w, h, ui::kCardR, bg);
        float rx = x + 1.0f, ry = y + 1.0f, rw = w - 2.0f, rh = h - 2.0f;
        float bx = rx + 12.0f, by = ry + 12.0f, bw = rw - 24.0f, bh = rh - 48.0f;
        if (flash) {
            gfx_.text(L"已复制", bx, by, bw, bh, 14.0f, 600, theme().pill_text(alpha), 1, 1);
        } else if (it.image) {
            gfx_.fillRounded(bx, by, bw, bh, 10.0f, theme().track_c(alpha));
            ID2D1Bitmap* bmp = clipThumb(it.imagePath);
            if (bmp) {
                D2D1_SIZE_U sz = bmp->GetPixelSize();
                float iw = (float)sz.width, ih = (float)sz.height;
                if (iw > 0 && ih > 0) {
                    float sc = (std::min)(bw / iw, bh / ih);
                    float dw = iw * sc, dh = ih * sc;
                    gfx_.pushClip(bx + 0.5f, by + 0.5f, bw - 1.0f, bh - 1.0f);
                    gfx_.drawBitmap(bmp, bx + (bw - dw) * 0.5f, by + (bh - dh) * 0.5f, dw, dh, alpha);
                    gfx_.popClip();
                }
            }
        } else {
            const float px = 12.5f, lh = 18.5f;
            int maxLines = (std::max)(1, (int)(bh / lh));
            auto cacheIt = clipWrapCache_.find(it.id);
            if (cacheIt == clipWrapCache_.end() || std::fabs(cacheIt->second.w - bw) > 0.5f) {
                ClipWrap cw;
                cw.w = bw;
                std::wstring flat = strCollapseWs(it.text);
                if (flat.size() > 600) flat.resize(600);
                cw.lines = wrapByChar(gfx_, flat, px, 400, bw, maxLines, cw.trunc);
                if (cw.trunc && !cw.lines.empty()) {
                    cw.lines.back() = glyphElide(gfx_, cw.lines.back() + L"…", px, 400, bw);
                }
                cacheIt = clipWrapCache_.insert_or_assign(it.id, std::move(cw)).first;
            }
            const auto& lines = cacheIt->second.lines;
            for (size_t li = 0; li < lines.size(); ++li) {
                float ly = by + (float)li * lh;
                if (ly + lh > by + bh + 2.0f) break;
                gfx_.text(lines[li], bx, ly, bw, lh, px, 400, theme().text(alpha), 0, 1);
            }
        }
        // 底栏：时间
        if (!flash) {
            wchar_t tb[16];
            time_t tt = (time_t)it.timeSec;
            tm lt{};
            localtime_s(&lt, &tt);
            swprintf(tb, 16, L"%02d:%02d", lt.tm_hour, lt.tm_min);
            gfx_.text(tb, x + 15.0f, y + h - 35.0f, 80.0f, 30.0f, 10.5f, 400, theme().text3(alpha), 0, 1);

            bool hovPin = hov && clipHoverPart_ == 1;
            bool hovDel = hov && clipHoverPart_ == 2;
            float pcx = x + w - 53.0f, dcx = x + w - 23.0f, cy2 = y + h - 21.0f;
            if (hovPin) gfx_.fillCircle(pcx, cy2, 13.0f, theme().hover_c(alpha));
            if (hovDel) gfx_.fillCircle(dcx, cy2, 13.0f, theme().hover_c(alpha));
            Color pinC = it.pinned ? theme().sem("info", (hovPin ? 1.0f : 0.95f) * alpha)
                                   : theme().text((hovPin ? 1.0f : 0.4f) * alpha);
            // 原版剪贴板卡片：置顶用 G.PIN(E718)，未置顶用 G.UNPIN(E77A)，不再叠加手绘斜线
            gfx_.icon(it.pinned ? L"\uE718" : L"\uE77A", pcx, cy2, 11.0f, pinC);
            drawXGlyph(gfx_, dcx, cy2, 6.2f, theme().text((hovDel ? 1.0f : 0.4f) * alpha));
        }
    }
    gfx_.popClip();
    // 细滚动条
    int rows = (n + 1) / 2;
    float contentH = 2.0f + rows * L.rowH + (rows - 1) * 20.0f + 10.0f;
    if (contentH > L.areaH + 0.5f) {
        float trackY = L.areaY + 4.0f, trackH = L.areaH - 8.0f;
        float thumbH = (std::max)(24.0f, trackH * L.areaH / contentH);
        float maxS = contentH - L.areaH;
        float ty = trackY + (trackH - thumbH) * (maxS > 0.5f ? clipScroll_ / maxS : 0.0f);
        gfx_.fillRounded(b.x + b.w - 9.0f, ty, 3.5f, thumbH, 1.75f, theme().text(0.25f * alpha));
    }
}

// ---------- 文本翻译目标语言 ----------
struct TransLangOption {
    const char* code;
    const wchar_t* label;
    const char* promptName;  // nullptr = 自动（中文→英文，其他→简体中文）
};
static const TransLangOption kTransLangOptions[] = {
    {"auto", L"自动（中↔英）", nullptr},
    {"zh-CN", L"简体中文", "简体中文"},
    {"zh-TW", L"繁體中文", "繁体中文（繁體中文）"},
    {"en", L"English", "英语（English）"},
    {"ja", L"日本語", "日语（日本語）"},
    {"ko", L"한국어", "韩语（한국어）"},
    {"fr", L"Français", "法语（Français）"},
    {"de", L"Deutsch", "德语（Deutsch）"},
    {"es", L"Español", "西班牙语（Español）"},
    {"ru", L"Русский", "俄语（Русский）"},
};
static const TransLangOption& transLangOption(const std::string& code) {
    for (const auto& o : kTransLangOptions)
        if (code == o.code) return o;
    return kTransLangOptions[0];
}

// ---------- 翻译页布局 ----------
Island::TransLayout Island::transLayout(Box b) {
    TransLayout L;
    L.x = b.x + 12.0f;
    L.w = b.w - 24.0f;
    L.top = b.y + 54.0f;
    L.segX = L.x;
    L.segY = L.top;
    L.segW = 240.0f;
    L.segH = ui::kPillH;
    L.bodyY = L.top + L.segH + 8.0f;
    L.bodyH = (std::max)(120.0f, 330.0f - L.segH - 8.0f);
    L.inX = L.x;
    L.inY = L.bodyY;
    L.inW = L.w;
    L.inH = 86.0f;
    L.inClearX = L.inX + L.inW - 24.0f - 8.0f;
    L.inClearY = L.inY + 6.0f;
    L.btnH = 30.0f;
    L.goY = L.inY + L.inH + 8.0f;
    L.goW = gfx_.textWidth(L"翻译", 12.5f, 500) + 46.0f;
    L.goX = L.x;
    L.clipW = gfx_.textWidth(L"翻译剪贴板", 12.5f, 500) + 46.0f;
    L.clipX = L.goX + L.goW + 6.0f;
    {
        std::string curLang = cfg_ ? cfg_->root.strOr("translate.target_lang", "auto") : "auto";
        std::wstring langText = std::wstring(L"译为：") + transLangOption(curLang).label;
        L.langW = (std::min)(gfx_.textWidth(langText, 12.0f, 500) + 38.0f, L.w * 0.55f);
        L.langX = L.x + L.w - L.langW;
        L.langY = L.goY;
        L.langH = L.btnH;
    }
    L.cardX = L.x;
    L.cardY = L.goY + L.btnH + 8.0f;
    L.cardW = L.w;
    L.cardH = (std::max)(40.0f, L.bodyY + L.bodyH - L.cardY);
    L.copyX = L.cardX + L.cardW - 8.0f - 30.0f;
    L.copyY = L.cardY + 6.0f;
    L.outX = L.cardX + 14.0f;
    L.outY = L.cardY + 6.0f + 32.0f;
    L.outW = L.cardW - 28.0f;
    L.outH = (std::max)(20.0f, L.cardY + L.cardH - 10.0f - L.outY);
    // 实时字幕页几何
    L.lvStartX = L.x;
    L.lvStartY = L.bodyY + 8.0f;
    L.lvStartH = 28.0f;
    bool lvRunning = live_.running() || liveSt_.running;
    bool lvDown = liveSt_.downloading;
    L.lvStartW = gfx_.textWidth(lvDown ? L"取消下载" : (lvRunning ? L"停止聆听" : L"开始聆听"), 12.5f, 500) + 46.0f;
    bool lvNeedModel = liveSt_.modelCheck.find(L"缺少") != std::wstring::npos ||
                       liveSt_.status.find(L"失败") != std::wstring::npos;
    bool lvFailed = liveSt_.status.find(L"失败") != std::wstring::npos;
    L.lvShowProg = lvDown;
    L.lvShowDl = lvNeedModel && !L.lvShowProg && !lvRunning;
    L.lvDlY = L.lvStartY;
    L.lvDlH = 28.0f;
    L.lvDlW = gfx_.textWidth(lvFailed ? L"重试下载" : L"下载模型", 12.5f, 500) + 40.0f;
    L.lvDlX = L.lvStartX + L.lvStartW + 8.0f;
    L.lvBarX = (L.lvShowDl ? L.lvDlX + L.lvDlW : L.lvStartX + L.lvStartW) + 10.0f;
    L.lvBarY = L.lvStartY + 10.0f;
    L.lvBarW = 46.0f;
    L.lvBarH = 8.0f;
    L.lvClearS = 26.0f;
    L.lvClearX = L.x + L.w - L.lvClearS;
    L.lvClearY = L.lvStartY + 1.0f;
    L.lvCheckW = gfx_.textWidth(L"检查环境", 12.5f, 500) + 40.0f;
    L.lvCheckH = 28.0f;
    L.lvCheckX = L.lvClearX - 8.0f - L.lvCheckW;
    L.lvCheckY = L.lvStartY;
    // 悬浮字幕开关（对齐 tools.py ovl_btn：悬浮字幕：开/关）
    bool lvOvlOn = cfg_ ? cfg_->root.boolOr("live.overlay.enabled", true) : true;
    std::wstring ovlLbl = lvOvlOn ? L"悬浮字幕：开" : L"悬浮字幕：关";
    L.lvOvlW = gfx_.textWidth(ovlLbl, 12.5f, 500) + 46.0f;
    L.lvOvlH = 28.0f;
    L.lvOvlX = L.lvCheckX - 8.0f - L.lvOvlW;
    L.lvOvlY = L.lvStartY;
    float row2 = L.lvStartY + 28.0f + 10.0f;
    L.lvSrcX = L.x;
    L.lvSrcY = row2;
    L.lvSrcW = 188.0f;
    L.lvSrcH = 28.0f;
    L.lvDevX = L.lvSrcX + L.lvSrcW + 8.0f;
    L.lvDevY = row2;
    L.lvDevW = (std::max)(80.0f, L.x + L.w - L.lvDevX);
    L.lvDevH = 28.0f;
    L.lvDiagY = row2 + 28.0f + 7.0f;
    L.lvProgX = L.x;
    L.lvProgW = L.w;
    L.lvProgH = 4.0f;
    L.lvProgY = L.lvDiagY + 18.0f;
    L.lvCardX = L.x;
    L.lvCardY = L.lvDiagY + (L.lvShowProg ? (18.0f + 4.0f + 6.0f) : 22.0f);
    L.lvCardW = L.w;
    L.lvCardH = (std::max)(40.0f, L.bodyY + L.bodyH - L.lvCardY);
    L.lvJumpW = gfx_.textWidth(L"↓ 回到最新", 11.0f, 500) + 24.0f;
    L.lvJumpH = 22.0f;
    L.lvJumpX = L.lvCardX + (L.lvCardW - L.lvJumpW) / 2.0f;
    L.lvJumpY = L.lvCardY + L.lvCardH - L.lvJumpH - 8.0f;
    // 单词本页几何：搜索框 / 按钮行（同步到 Anki、导出 .apkg、自动同步：开/关 + 计数）/ 列表
    {
        float y = L.bodyY;
        L.wbSearchX = L.x;
        L.wbSearchY = y;
        L.wbSearchW = L.w;
        L.wbSearchH = 32.0f;
        y += L.wbSearchH + 8.0f;
        L.wbRowY = y;
        L.wbRowH2 = 30.0f;
        const float px = 12.5f, wt = 500, pad = 12.0f + 8.0f + 8.0f;  // 左内边距 + 图标 + 间距
        L.wbSyncW = gfx_.textWidth(L"同步到 Anki", px, wt) + 34.0f;
        L.wbExportW = gfx_.textWidth(L"导出 .apkg", px, wt) + 34.0f;
        float aOn = gfx_.textWidth(L"自动同步：开", px, wt), aOff = gfx_.textWidth(L"自动同步：关", px, wt);
        L.wbAutoW = (std::max)(aOn, aOff) + 34.0f;
        (void)pad;
        L.wbSyncX = L.x;
        L.wbExportX = L.wbSyncX + L.wbSyncW + 6.0f;
        L.wbAutoX = L.wbExportX + L.wbExportW + 6.0f;
        L.wbCountX = L.wbAutoX + L.wbAutoW + 6.0f;
        L.wbCountW = (std::max)(0.0f, L.x + L.w - L.wbCountX);
        y += L.wbRowH2 + 8.0f;
        L.wbListX = L.x;
        L.wbListY = y;
        L.wbListW = L.w - 4.0f;
        L.wbListH = (std::max)(60.0f, L.bodyY + L.bodyH - y);
    }
    return L;
}

void Island::drawTrans(float alpha) {
    Box b = islandBox();
    TransLayout L = transLayout(b);
    Color t1 = theme().text(alpha), t3 = theme().text3(alpha);
    // 模式切换 Segmented
    {
        const wchar_t* items[3] = {L"文本", L"实时字幕", L"单词本"};
        float cw = L.segW / 3.0f;
        float sx = L.segX + cw * (float)transMode_ + 2.0f;
        gfx_.fillRounded(sx, L.segY + 2.0f, cw - 4.0f, L.segH - 4.0f, (L.segH - 4.0f) / 2.0f, theme().active_pill(alpha));
        for (int i = 0; i < 3; ++i) {
            bool sel = (i == transMode_);
            gfx_.text(items[i], L.segX + cw * (float)i, L.segY, cw, L.segH, 11.5f, 600,
                      sel ? theme().pill_text(alpha) : theme().text(0.6f * alpha), 1, 1);
        }
    }
    if (transMode_ == 1) {
        drawTransLive(L, alpha);
        return;
    }
    if (transMode_ == 2) {
        drawTransWordbook(L, alpha);
        return;
    }
    // 输入框
    gfx_.fillRounded(L.inX, L.inY, L.inW, L.inH, 16.0f, theme().card(alpha));
    if (transEditing_) {
        gfx_.strokeRounded(L.inX + 0.5f, L.inY + 0.5f, L.inW - 1.0f, L.inH - 1.0f, 15.5f, 1.0f,
                           rgba(0x6FA8FF, 0.8f * alpha));
    }
    bool hasIn = !strAllBlank(transInput_);
    {
        const float px = 14.0f, lh = 21.0f;
        float tx = L.inX + 10.0f, tw = L.inW - 20.0f;
        int maxLines = (std::max)(1, (int)((L.inH - 14.0f) / lh));
        if (!hasIn && !transEditing_) {
            gfx_.text(L"输入要翻译的文字", tx, L.inY + 8.0f, tw, lh, px, 400, t3, 0, 1);
        } else {
            bool blink = transEditing_ && ((GetTickCount64() / 530ULL) % 2 == 0);
            std::wstring shown = transInput_;
            if (blink) shown += L"▌";
            std::vector<std::wstring> lines;
            bool trunc = false;
            if (shown.find(L'\n') == std::wstring::npos && gfx_.textWidth(shown, px, 400) <= tw) {
                lines.push_back(shown);
            } else {
                lines = wrapByChar(gfx_, shown, px, 400, tw, 0, trunc);
            }
            int start = (std::max)(0, (int)lines.size() - maxLines);
            for (int li = start; li < (int)lines.size(); ++li) {
                gfx_.text(lines[li], tx, L.inY + 8.0f + (float)(li - start) * lh, tw, lh, px, 400, t1, 0, 1);
            }
        }
    }
    // 输入框清空按钮
    if (hasIn) {
        bool hov = transHover_ == 7;
        float ccx = L.inClearX + 12.0f, ccy = L.inClearY + 12.0f;
        drawIconButtonBg(gfx_, ccx, ccy, alpha, hov);
        drawXGlyph(gfx_, ccx, ccy, 5.8f, theme().text((hov ? 0.95f : 0.55f) * alpha));
    }
    // 按钮行
    auto pill = [&](float x, float w, const wchar_t* label, int gkind, bool primary, int hoverId, bool enabled) {
        bool hov = (transHover_ == hoverId) && enabled;
        float a = enabled ? alpha : alpha * 0.4f;
        Color bg = primary ? theme().fill_c(a) : theme().card(a * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
        gfx_.fillRounded(x, L.goY, w, L.btnH, L.btnH / 2.0f, bg);
        bool customFg = (theme().name == "custom" || theme().name == "rouge");
        Color fg = primary ? (customFg ? theme().on_fg(enabled ? 1.0f : 0.5f) : rgba(0x141418, enabled ? 1.0f : 0.5f))
                           : theme().text(0.92f * a);
        float gx = x + 13.0f + 8.0f, gy = L.goY + L.btnH * 0.5f;
        if (gkind == 1) drawTranslateGlyph(gfx_, gx, gy, 6.0f, fg);
        else if (gkind == 2) drawClipboardGlyph(gfx_, gx, gy, 6.2f, fg);
        gfx_.text(label, x + 33.0f, L.goY, w - 44.0f, L.btnH, 12.5f, 500, fg, 0, 1);
    };
    pill(L.goX, L.goW, L"翻译", 1, true, 4, !transBusy_);
    pill(L.clipX, L.clipW, L"翻译剪贴板", 2, false, 5, true);
    // 目标语言下拉开关
    {
        bool hov = transHover_ == 8;
        std::string curLang = cfg_ ? cfg_->root.strOr("translate.target_lang", "auto") : "auto";
        std::wstring lbl = std::wstring(L"译为：") + transLangOption(curLang).label;
        gfx_.fillRounded(L.langX, L.langY, L.langW, L.langH, L.langH / 2.0f,
                         theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f))));
        gfx_.text(lbl, L.langX + 13.0f, L.langY, L.langW - 34.0f, L.langH, 12.0f, 500,
                  theme().text((hov ? 0.98f : 0.86f) * alpha), 0, 1);
        gfx_.text(L"▾", L.langX + L.langW - 22.0f, L.langY, 14.0f, L.langH, 10.0f, 500,
                  theme().text((hov ? 0.9f : 0.6f) * alpha), 1, 1);
    }
    // 结果卡片
    gfx_.fillRounded(L.cardX, L.cardY, L.cardW, L.cardH, 16.0f, theme().card(alpha));
    gfx_.text(transState_, L.cardX + 14.0f, L.cardY + 6.0f, L.cardW - 14.0f - 8.0f - 30.0f - 8.0f, 32.0f, 11.0f,
              400, t3, 0, 1);
    {
        bool hov = transHover_ == 6;
        float ccx = L.copyX + 15.0f, ccy = L.copyY + 15.0f;
        drawIconButtonBg(gfx_, ccx, ccy, alpha, hov);
        drawCopyGlyph(gfx_, ccx, ccy, 6.0f, theme().text((hov ? 0.98f : 0.72f) * alpha));
    }
    // 译文
    const float lh = 22.0f;
    if (transLinesSrc_ != transOut_ || std::fabs(transLinesW_ - L.outW) > 0.5f) {
        bool tr = false;
        transLines_ = wrapByChar(gfx_, transOut_, 15.0f, 500, L.outW, 0, tr);
        transLinesSrc_ = transOut_;
        transLinesW_ = L.outW;
    }
    transClampScroll();
    gfx_.pushClip(L.outX - 2.0f, L.outY - 2.0f, L.outW + 4.0f, L.outH + 4.0f);
    for (size_t i = 0; i < transLines_.size(); ++i) {
        float ly = L.outY - transScroll_ + (float)i * lh;
        if (ly + lh < L.outY - 2.0f) continue;
        if (ly > L.outY + L.outH + 2.0f) break;
        gfx_.text(transLines_[i], L.outX, ly, L.outW, lh, 15.0f, 500, t1, 0, 1);
    }
    gfx_.popClip();
    float contentH = (float)transLines_.size() * lh;
    if (contentH > L.outH + 0.5f) {
        float trackY = L.outY, trackH = L.outH;
        float thumbH = (std::max)(20.0f, trackH * L.outH / contentH);
        float maxS = contentH - L.outH;
        float ty = trackY + (trackH - thumbH) * (maxS > 0.5f ? transScroll_ / maxS : 0.0f);
        gfx_.fillRounded(L.cardX + L.cardW - 8.0f, ty, 3.5f, thumbH, 1.75f, theme().text(0.25f * alpha));
    }
}

static void drawCheckGlyph(Gfx& g, float cx, float cy, float s, Color c);
static void drawRefreshGlyph(Gfx& g, float cx, float cy, float r, Color c);
static std::wstring wbElideRight(Gfx& g, const std::wstring& s, float px, int weight, float maxW) {
    if (maxW <= 0 || s.empty()) return L"";
    if (g.textWidth(s, px, weight) <= maxW) return s;
    std::wstring r = s;
    while (!r.empty() && g.textWidth(r + L"…", px, weight) > maxW) r.pop_back();
    return r + L"…";
}

static void drawExportGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.OPEN（E8A7）
    g.icon(L"\uE8A7", cx, cy, (std::max)(9.0f, s * 1.9f), c);
}

std::string Island::learnCfgStr(const char* key, const char* def) const {
    return cfg_ ? cfg_->root.strOr(key, def ? def : "") : std::string(def ? def : "");
}

void Island::wbClampScroll() {
    int n = (std::min)((int)wbCards_.size(), 200);
    float content = (float)n * 56.0f - 6.0f;
    Box b = islandBox();
    TransLayout L = transLayout(b);
    float maxS = (std::max)(0.0f, content - L.wbListH);
    wbScroll_ = clampf(wbScroll_, 0.0f, maxS);
}

void Island::wbReload() {
    wbDirty_ = false;
    wbCards_ = learn_.cards(wbSearch_);
    int n = (std::min)((int)wbCards_.size(), 200);
    wbRowAnim_.assign((size_t)n, 0.0f);
    wbStatus_.clear();
    wbCount_ = std::to_wstring(wbCards_.size()) + L" 个词 · 待同步 " + std::to_wstring(learn_.unsyncedAnkiCount());
    wbHoverRow_ = -1;
    wbDelHot_ = false;
    wbClampScroll();
}

void Island::wbExport() {
    if (transEditing_) transEndEdit();
    // 默认路径 ~/Desktop/wisland单词本_YYYYMMDD_HHMM.apkg
    wchar_t prof[MAX_PATH]{};
    DWORD pn = GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
    std::wstring desk = (pn > 0 && pn < MAX_PATH) ? std::wstring(prof, pn) + L"\\Desktop" : L".";
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t nm[128];
    swprintf(nm, 128, L"wisland单词本_%04d%02d%02d_%02d%02d.apkg", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    std::wstring defPath = desk + L"\\" + nm;
    std::vector<wchar_t> buf(2048, L'\0');
    wcsncpy_s(buf.data(), buf.size(), defPath.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"Anki 卡组 (*.apkg)\0*.apkg\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = (DWORD)buf.size();
    ofn.lpstrTitle = L"导出 Anki 卡组";
    ofn.lpstrDefExt = L"apkg";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetSaveFileNameW(&ofn)) return;
    std::wstring path = buf.data();
    if (path.empty()) return;
    bool ok = false;
    std::wstring err;
    int n = learn_.exportApkg(path, learnCfgStr("learn.deck", "Default"), &ok, &err);
    wbStatus_ = ok ? (L"已导出 " + std::to_wstring(n) + L" 张") : (L"导出失败：" + err);
    wbDirty_ = true;
    wbReload();
    wbStatus_ = ok ? (L"已导出 " + std::to_wstring(n) + L" 张") : (L"导出失败：" + err);
    paint();
    // （wbReload 会重置计数文案，这里在重载后写回导出结果）
}

void Island::wbTick() {
    ULONGLONG ms = GetTickCount64();
    if (!wbAutoArmed_) {
        wbAutoArmed_ = true;
        wbNextAutoMs_ = ms + 5000;
    }
    if (ms >= wbNextAutoMs_) {
        wbNextAutoMs_ = ms + 20000;
        if (cfg_ && cfg_->root.boolOr("learn.auto_sync", false)) {
            learn_.autoSync(learnCfgStr("learn.ankiconnect_url", ""), learnCfgStr("learn.deck", "Default"));
        }
    }
    bool needPaint = false;
    if (learn_.takeChanged()) {
        if (page_ == PAGE_TRANS && transMode_ == 2) {
            std::wstring keep = wbStatus_;
            wbReload();
            if (!keep.empty()) wbStatus_.clear();
            needPaint = true;
        } else {
            wbDirty_ = true;
        }
    }
    std::wstring nt = learn_.takeNotice();
    if (!nt.empty()) {
        showActivity(2, nt, L"", 4.5, 0.0f, false, nullptr, L"\uE73E");
        needPaint = true;
    }
    const bool wbActive = expanded_ && page_ == PAGE_TRANS && transMode_ == 2 && t_ > 0.3f;
    if (wbActive) {
        // 搜索框光标闪烁
        if (transEditing_) needPaint = true;
        // 行悬停动画
        float k = 0.22f;
        for (size_t i = 0; i < wbRowAnim_.size(); ++i) {
            float target = ((int)i == wbHoverRow_) ? 1.0f : 0.0f;
            float d = target - wbRowAnim_[i];
            if (std::fabs(d) > 0.004f) {
                wbRowAnim_[i] += d * k;
                needPaint = true;
            } else if (wbRowAnim_[i] != target) {
                wbRowAnim_[i] = target;
                needPaint = true;
            }
        }
        if (learn_.syncing() && wbStatus_.rfind(L"同步中", 0) == 0) needPaint = true;
        if (needPaint) paint();
    }
}

void Island::drawTransWordbook(const TransLayout& L, float alpha) {
    if (wbDirty_) wbReload();
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    // ---- 搜索框 ----
    {
        gfx_.fillRounded(L.wbSearchX, L.wbSearchY, L.wbSearchW, L.wbSearchH, 16.0f, theme().card(alpha));
        if (transEditing_) {
            gfx_.strokeRounded(L.wbSearchX + 0.5f, L.wbSearchY + 0.5f, L.wbSearchW - 1.0f, L.wbSearchH - 1.0f, 15.5f,
                               1.0f, rgba(0x6FA8FF, 0.8f * alpha));
        }
        const float px = 13.0f, tx = L.wbSearchX + 12.0f, tw = L.wbSearchW - 24.0f;
        if (wbSearch_.empty() && !transEditing_) {
            gfx_.text(L"搜索单词本 · 回车查词", tx, L.wbSearchY, tw, L.wbSearchH, px, 400, t3, 0, 1);
        } else {
            bool blink = transEditing_ && ((GetTickCount64() / 530ULL) % 2 == 0);
            std::wstring shown = wbSearch_;
            if (blink) shown += L"▌";
            gfx_.text(shown, tx, L.wbSearchY, tw, L.wbSearchH, px, 400, t1, 0, 1);
        }
    }
    // ---- 按钮行 ----
    auto pill = [&](float x, float w, const std::wstring& label, int glyph, bool primary, bool hov) {
        Color bg = primary ? theme().fill_c(alpha) : theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
        gfx_.fillRounded(x, L.wbRowY, w, L.wbRowH2, L.wbRowH2 / 2.0f, bg);
        bool customFg = (theme().name == "custom" || theme().name == "rouge");
        Color fg = primary ? (customFg ? theme().on_fg(1.0f) : rgba(0x141418, 1.0f)) : theme().text(0.92f * alpha);
        float gx = x + 13.0f + 7.0f, gy = L.wbRowY + L.wbRowH2 * 0.5f;
        if (glyph == 1) drawRefreshGlyph(gfx_, gx, gy, 5.6f, fg);
        else if (glyph == 2) drawExportGlyph(gfx_, gx, gy, 6.0f, fg);
        else if (glyph == 3) drawCheckGlyph(gfx_, gx, gy, 5.0f, fg);
        else if (glyph == 4) drawXGlyph(gfx_, gx, gy, 4.8f, fg);
        gfx_.text(label, x + 31.0f, L.wbRowY, w - 38.0f, L.wbRowH2, 12.5f, 500, fg, 0, 1);
    };
    pill(L.wbSyncX, L.wbSyncW, L"同步到 Anki", 1, true, transHover_ == 11);
    pill(L.wbExportX, L.wbExportW, L"导出 .apkg", 2, false, transHover_ == 12);
    bool autoOn = cfg_ && cfg_->root.boolOr("learn.auto_sync", false);
    pill(L.wbAutoX, L.wbAutoW, autoOn ? L"自动同步：开" : L"自动同步：关", autoOn ? 3 : 4, false, transHover_ == 13);
    gfx_.text(wbStatus_.empty() ? wbCount_ : wbStatus_, L.wbCountX, L.wbRowY, L.wbCountW, L.wbRowH2, 11.5f, 400,
              wbStatus_.rfind(L"导出失败", 0) == 0 ? rgba(0xFF6B6B, alpha) : t3, 2, 1);

    // ---- 列表 ----
    gfx_.pushClip(L.wbListX, L.wbListY, L.wbListW, L.wbListH);
    const int n = (std::min)((int)wbCards_.size(), 200);
    if (n == 0) {
        gfx_.text(L"空", L.wbListX, L.wbListY + L.wbListH * 0.5f - 12.0f, L.wbListW, 24.0f, 12.5f, 400, t3, 1, 1);
    }
    int start = (std::max)(0, (int)(wbScroll_ / 56.0f));
    for (int i = start; i < n; ++i) {
        float y = L.wbListY + (float)i * 56.0f - wbScroll_;
        if (y > L.wbListY + L.wbListH) break;
        if (y + 50.0f < L.wbListY) continue;
        const LearnCard& c = wbCards_[i];
        float hov = (i < (int)wbRowAnim_.size()) ? wbRowAnim_[i] : 0.0f;
        float rx = L.wbListX + 1.0f, ry = y + 1.0f, rw = L.wbListW - 2.0f, rh = 48.0f;
        gfx_.fillRounded(rx, ry, rw, rh, 14.0f, theme().card((0.7f + 0.8f * hov) * alpha));
        float x = rx + 14.0f;
        gfx_.text(c.word, x, ry, 200.0f, rh, 15.0f, 600, t1, 0, 1);
        x += gfx_.textWidth(c.word, 15.0f, 600) + 6.0f;
        if (!c.reading.empty() && c.reading != c.word) {
            std::wstring rd = L"【" + c.reading + L"】";
            gfx_.text(rd, x, ry, 200.0f, rh, 12.0f, 400, theme().on_color(alpha), 0, 1);
            x += gfx_.textWidth(rd, 12.0f, 400) + 8.0f;
        }
        std::wstring status = c.exported >= 2 ? L"Anki ✓" : (c.exported == 1 ? L"已导出" : L"待同步");
        float sw = gfx_.textWidth(status, 11.0f, 400) + 4.0f;
        float tw = rx + rw - 44.0f - sw - x;
        std::wstring meaning = c.meaning;
        size_t nl = meaning.find(L'\n');
        if (nl != std::wstring::npos) meaning = meaning.substr(0, nl);
        if (!meaning.empty() && tw > 4.0f) {
            std::wstring el = wbElideRight(gfx_, meaning, 12.5f, 400, tw);
            gfx_.text(el, x, ry, (std::max)(0.0f, tw), rh, 12.5f, 400, t2, 0, 1);
        }
        gfx_.text(status, rx + rw - 40.0f - sw, ry, sw, rh, 11.0f, 400,
                  c.exported >= 2 ? theme().on_color(alpha) : t3, 2, 1);
        if (hov > 0.05f) {
            float dcx = rx + rw - 19.0f, dcy = ry + rh * 0.5f;
            bool delHot = (i == wbHoverRow_) && wbDelHot_;
            if (delHot) gfx_.fillCircle(dcx, dcy, 13.0f, theme().hover_c(alpha));
            drawXGlyph(gfx_, dcx, dcy, 4.6f, theme().text((delHot ? 0.9f : 0.45f) * alpha));
        }
    }
    gfx_.popClip();
}

// ============================== 查词弹窗（对齐原版 ui/lookup.py） ==============================
namespace {
constexpr float LK_W = 380.0f;
constexpr float LK_H = 340.0f;
constexpr float LK_PAD = 18.0f;
constexpr float LK_QUERY_Y = 64.0f;
constexpr float LK_QUERY_H = 30.0f;
constexpr float LK_BODY_Y = 104.0f;
constexpr float LK_BODY_H = LK_H - LK_BODY_Y - 54.0f;
constexpr float LK_BTN_ADD_W = 104.0f;
constexpr float LK_BTN_SYNC_W = 142.0f;
constexpr float LK_BTN_H = 30.0f;
constexpr float LK_BTN_Y = LK_H - 46.0f;

bool lkPointIn(float px, float py, float x, float y, float w, float h) {
    return px >= x && px <= x + w && py >= y && py <= y + h;
}
}  // namespace

std::vector<std::wstring> Island::lookupWrap(const std::wstring& s, float px, int weight, float maxW) const {
    std::vector<std::wstring> out;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t nl = s.find(L'\n', pos);
        std::wstring seg = (nl == std::wstring::npos) ? s.substr(pos) : s.substr(pos, nl - pos);
        pos = (nl == std::wstring::npos) ? s.size() : nl + 1;
        if (seg.empty()) {
            out.push_back(L"");
            continue;
        }
        std::wstring cur;
        for (size_t i = 0; i < seg.size(); ++i) {
            cur.push_back(seg[i]);
            if (gfx_.textWidth(cur, px, weight) > maxW && cur.size() > 1) {
                cur.pop_back();
                if (!cur.empty()) out.push_back(cur);
                cur.assign(1, seg[i]);
            }
        }
        if (!cur.empty()) out.push_back(cur);
    }
    if (out.empty()) out.push_back(L"");
    return out;
}

bool Island::lookupInPopup(float x, float y) const {
    return lkOpen_ && lkPointIn(x, y, lkX_, lkY_, LK_W, LK_H);
}

void Island::closeLookup() {
    if (!lkOpen_) return;
    lkOpen_ = false;
    if (lkEdit_) {
        lkEdit_ = false;
        releaseFocus();
    }
    liveTokHover_ = -1;
}

void Island::runLookupQuery(const std::wstring& q) {
    std::wstring query = q;
    while (!query.empty() && (query.front() == L' ' || query.front() == 0x3000)) query.erase(query.begin());
    while (!query.empty() && (query.back() == L' ' || query.back() == 0x3000)) query.pop_back();
    lkQuery_ = query;
    lkWord_ = query;
    lkSurface_ = query;
    lkPos_.clear();
    lkSentence_.clear();
    lkSentenceZh_.clear();
    lkSid_.clear();
    lkEntries_.clear();
    lkError_.clear();
    lkScroll_ = 0.0f;
    lkSyncing_ = false;
    lkSearched_ = true;
    if (!query.empty()) {
        lkEntries_ = LearnService::lookupDict(query);
        if (!lkEntries_.empty() && !lkEntries_[0].reading.empty()) lkReading_ = lkEntries_[0].reading;
    }
    lkAdded_ = !query.empty() && learn_.hasWord(query);
    lkStatus_ = lkAdded_ ? L"已在单词本" : L"";
}

void Island::openLookup(const std::wstring& word, const std::wstring& surface, const std::wstring& reading,
                        const std::wstring& pos, const std::wstring& sentence, const std::wstring& sentenceZh,
                        float cx, float cy, const std::wstring& sid) {
    std::wstring w = word.empty() ? surface : word;
    if (w.empty()) return;
    lkOpen_ = true;
    lkSid_ = sid;
    lkWord_ = w;
    lkSurface_ = surface.empty() ? w : surface;
    lkReading_ = reading;
    lkPos_ = pos;
    lkSentence_ = sentence;
    lkSentenceZh_ = sentenceZh;
    lkQuery_ = w;
    lkQueryFresh_ = true;
    lkEdit_ = false;
    lkError_.clear();
    lkEntries_.clear();
    lkScroll_ = 0.0f;
    lkSyncing_ = false;
    lkSearched_ = true;
    lkEntries_ = LearnService::lookupDict(w);
    if (lkReading_.empty() && !lkEntries_.empty()) lkReading_ = lkEntries_[0].reading;
    lkAdded_ = learn_.hasWord(w);
    lkStatus_ = lkAdded_ ? L"已在单词本" : L"";
    // 显示在鼠标附近（优先下移 18px，超出底部则上移）
    float x = clampf(cx - LK_W * 0.5f, 8.0f, WIN_W_DIP - LK_W - 8.0f);
    float y = cy + 18.0f;
    if (y + LK_H > WIN_H_DIP - 8.0f) y = cy - LK_H - 18.0f;
    y = clampf(y, 8.0f, WIN_H_DIP - LK_H - 8.0f);
    lkX_ = std::round(x);
    lkY_ = std::round(y);
    lkHoverBtn_ = -1;
}

void Island::lookupAddCard(bool syncAnki) {
    long long newId = 0;
    if (!lkAdded_ && !lkWord_.empty()) {
        std::wstring meaning = LearnService::meaningForCard(lkEntries_, 3);
        std::vector<float> audio;
        if (!lkSid_.empty()) audio = live_.clipAudio(lkSid_);
        newId = learn_.addCard(lkWord_, lkReading_, meaning, lkSentence_, lkSentenceZh_, audio);
        if (newId <= 0) {
            lkStatus_ = L"加入失败";
            return;
        }
        lkAdded_ = true;
        lkStatus_ = L"已在单词本";
        wbDirty_ = true;
    }
    if (syncAnki) {
        std::vector<long long> ids;
        if (newId > 0) ids.push_back(newId);
        else if (lkAdded_) {
            // 已经在单词本：同步该词对应的待同步卡片
            auto all = learn_.cards(lkWord_);
            for (auto& c : all)
                if (c.word == lkWord_ && c.exported < 2) ids.push_back(c.id);
        }
        if (!ids.empty()) {
            learn_.syncAsync(ids, learnCfgStr("learn.ankiconnect_url", ""), learnCfgStr("learn.deck", "Default"),
                             false);
            lkSyncing_ = true;
            lkSyncAt_ = GetTickCount64();
            lkStatus_ = L"同步中…";
        } else {
            lkStatus_ = L"没有待同步的词";
        }
    }
}

void Island::lookupClick(float x, float y) {
    if (!lkOpen_) return;
    float rx = lkX_, ry = lkY_;
    // 关闭按钮
    if (lkPointIn(x, y, rx + LK_W - 42.0f, ry + 12.0f, 28.0f, 28.0f)) {
        closeLookup();
        paint();
        return;
    }
    // 查词输入框
    if (lkPointIn(x, y, rx + LK_PAD, ry + LK_QUERY_Y, LK_W - LK_PAD * 2.0f, LK_QUERY_H)) {
        if (!lkEdit_) {
            lkEdit_ = true;
            lkQueryFresh_ = true;
            requestFocus();
        }
        paint();
        return;
    }
    if (lkEdit_) {
        lkEdit_ = false;
        releaseFocus();
    }
    // 底部按钮行
    if (lkPointIn(x, y, rx + LK_PAD, ry + LK_BTN_Y, LK_BTN_ADD_W, LK_BTN_H)) {
        if (!lkAdded_) {
            lookupAddCard(false);
            paint();
        }
        return;
    }
    if (lkPointIn(x, y, rx + LK_PAD + LK_BTN_ADD_W + 8.0f, ry + LK_BTN_Y, LK_BTN_SYNC_W, LK_BTN_H)) {
        lookupAddCard(true);
        paint();
        return;
    }
    paint();
}

void Island::drawLookup() {
    if (!lkOpen_) return;
    bool dk = theme().dark;
    Color bg = dk ? Color{0.115f, 0.12f, 0.135f, 0.985f} : Color{0.972f, 0.973f, 0.98f, 0.99f};
    Color tx = dk ? Color{0.95f, 0.96f, 0.98f, 1} : Color{0.10f, 0.11f, 0.13f, 1};
    Color t2 = dk ? Color{0.75f, 0.78f, 0.83f, 1} : Color{0.34f, 0.37f, 0.42f, 1};
    Color t3 = dk ? Color{0.54f, 0.57f, 0.63f, 1} : Color{0.50f, 0.53f, 0.58f, 1};
    Color accent = dk ? rgba(0x7FB0FF) : rgba(0x2563EB);
    Color inputBg = dk ? Color{0.19f, 0.20f, 0.23f, 1} : Color{1, 1, 1, 1};
    Color border = dk ? Color{1, 1, 1, 0.12f} : Color{0, 0, 0, 0.10f};
    Color hoverBg = dk ? Color{1, 1, 1, 0.10f} : Color{0, 0, 0, 0.06f};
    float x0 = lkX_, y0 = lkY_;
    // 弹窗底
    gfx_.fillRounded(x0, y0, LK_W, LK_H, ui::kCardR, bg);
    gfx_.strokeRounded(x0, y0, LK_W, LK_H, 18.0f, 1.0f, border);
    // header
    float wordW = (std::min)(LK_W - 120.0f, gfx_.textWidth(lkWord_, 22.0f, 600));
    std::wstring wordShow = lkWord_;
    if (gfx_.textWidth(wordShow, 22.0f, 600) > LK_W - 120.0f) {
        while (wordShow.size() > 1 && gfx_.textWidth(wordShow + L"…", 22.0f, 600) > LK_W - 120.0f) wordShow.pop_back();
        wordShow += L"…";
        wordW = gfx_.textWidth(wordShow, 22.0f, 600);
    }
    gfx_.text(wordShow, x0 + LK_PAD, y0 + 12.0f, wordW + 2.0f, 30.0f, 22.0f, 600, tx, 0, 1);
    if (!lkReading_.empty()) {
        std::wstring rd = L"【" + lkReading_ + L"】";
        float rw = gfx_.textWidth(rd, 14.0f, 500);
        float rx = x0 + LK_PAD + wordW + 8.0f;
        if (rx + rw > x0 + LK_W - 50.0f) rw = (std::max)(0.0f, x0 + LK_W - 50.0f - rx);
        if (rw > 8.0f) gfx_.text(rd, rx, y0 + 16.0f, rw, 24.0f, 14.0f, 500, accent, 0, 1);
    }
    // 副行：原文 surface · pos
    {
        std::wstring sub;
        if (!lkSurface_.empty() && lkSurface_ != lkWord_) sub = L"原文 " + lkSurface_;
        if (!lkPos_.empty()) {
            if (!sub.empty()) sub += L" · ";
            sub += lkPos_;
        }
        if (!sub.empty()) gfx_.text(sub, x0 + LK_PAD, y0 + 42.0f, LK_W - 72.0f, 16.0f, 11.0f, 400, t3, 0, 1);
    }
    // 关闭按钮
    {
        float cx = x0 + LK_W - 28.0f, cy = y0 + 26.0f;
        if (lkHoverBtn_ == 0) gfx_.fillRounded(cx - 14.0f, cy - 14.0f, 28.0f, 28.0f, 8.0f, hoverBg);
        gfx_.icon(L"\uE8BB", cx, cy, 11.0f, tx);
    }
    // 查词输入框
    {
        float fx = x0 + LK_PAD, fy = y0 + LK_QUERY_Y, fw = LK_W - LK_PAD * 2.0f;
        gfx_.fillRounded(fx, fy, fw, LK_QUERY_H, 8.0f, inputBg);
        gfx_.strokeRounded(fx, fy, fw, LK_QUERY_H, 8.0f, lkEdit_ ? 1.5f : 1.0f, lkEdit_ ? accent : border);
        float tx0 = fx + 10.0f;
        if (lkQuery_.empty() && !lkEdit_) {
            gfx_.text(L"查词", tx0, fy, fw - 20.0f, LK_QUERY_H, 13.0f, 400, t3, 0, 1);
        } else {
            float qw = gfx_.textWidth(lkQuery_, 13.0f, 400);
            float maxW = fw - 20.0f;
            std::wstring shown = lkQuery_;
            // 过长时保留尾部（正在输入的部分）
            if (qw > maxW) {
                size_t cut = 0;
                while (cut + 1 < shown.size() && gfx_.textWidth(shown.substr(cut), 13.0f, 400) > maxW) ++cut;
                shown = shown.substr(cut);
                qw = gfx_.textWidth(shown, 13.0f, 400);
            }
            gfx_.text(shown, tx0, fy, maxW, LK_QUERY_H, 13.0f, 400, tx, 0, 1);
            if (lkEdit_ && ((GetTickCount64() / 500) & 1)) {
                float cx = (std::min)(tx0 + qw + 1.0f, fx + fw - 10.0f);
                gfx_.fillRect(cx, fy + 7.0f, 1.5f, LK_QUERY_H - 14.0f, tx);
            }
        }
        if (lkHoverBtn_ == 3 && !lkEdit_) gfx_.strokeRounded(fx, fy, fw, LK_QUERY_H, 8.0f, 1.0f, accent);
    }
    // 释义正文
    {
        float bx = x0 + LK_PAD, by = y0 + LK_BODY_Y, bw = LK_W - LK_PAD * 2.0f, bh = LK_BODY_H;
        struct Item {
            int kind;  // 0 dict title / 1 term / 2 gloss / 3 blank / 4 hint
            std::wstring text;
            float y, dx, w, h, px;
            int weight;
            Color col;
        };
        std::vector<Item> items;
        float cy = 0.0f;
        auto push = [&](int kind, const std::wstring& s, float dx, float h, float px, int weight, Color col) {
            Item it{kind, s, cy, dx, bw - dx, h, px, weight, col};
            items.push_back(std::move(it));
            cy += h;
        };
        if (!lkError_.empty()) {
            push(4, lkError_, 0, 22.0f, 13.0f, 400, theme().down_c(0.95f));
        } else if (lkEntries_.empty()) {
            if (!lkQuery_.empty())
                push(4, L"未找到「" + lkWord_ + L"」的释义", 0, 24.0f, 13.0f, 500, tx);
            else
                push(4, L"输入日语词语后回车查询", 0, 24.0f, 13.0f, 400, t3);
            push(4, L"当前没有可用词典：请在原版「灵动moss」导入 Yomitan 词典包（.zip），导入后这里会自动读取。",
                 0, 18.0f, 11.0f, 400, t3);
            // 说明行换行
            if (items.size() >= 2) {
                std::wstring hint = items.back().text;
                items.pop_back();
                cy -= 18.0f;
                auto hl = lookupWrap(hint, 11.0f, 400, bw);
                for (auto& h : hl) push(4, h, 0, 17.0f, 11.0f, 400, t3);
            }
        } else {
            std::wstring lastDict;
            int shown = 0;
            for (auto& e : lkEntries_) {
                if (shown >= 8) break;
                ++shown;
                if (e.dictTitle != lastDict) {
                    if (!items.empty()) cy += 6.0f;
                    push(0, e.dictTitle, 0, 18.0f, 11.0f, 500, t3);
                    lastDict = e.dictTitle;
                }
                // 词条头：term（粗体）+ 【reading】（主色）
                {
                    float tw = gfx_.textWidth(e.term, 14.5f, 600);
                    push(1, e.term, 0, 22.0f, 14.5f, 600, tx);
                    if (!e.reading.empty()) {
                        std::wstring rd = L"【" + e.reading + L"】";
                        Item rit{1, rd, items.back().y, tw + 6.0f, (std::max)(10.0f, bw - tw - 6.0f), 22.0f, 12.5f, 500,
                                 accent};
                        items.push_back(std::move(rit));
                    }
                }
                for (auto& g : e.glosses) {
                    auto gl = lookupWrap(g, 12.5f, 400, bw - 4.0f);
                    for (auto& l : gl) push(2, l, 4.0f, 19.0f, 12.5f, 400, t2);
                }
                cy += 8.0f;
            }
        }
        lkContentH_ = cy;
        float maxScroll = (std::max)(0.0f, lkContentH_ - bh);
        lkScroll_ = clampf(lkScroll_, 0.0f, maxScroll);
        gfx_.pushClip(bx, by, bw, bh);
        float oy = by - lkScroll_;
        for (auto& it : items) {
            if (it.y + it.h + oy < by - 2.0f || it.y + oy > by + bh + 2.0f) continue;
            gfx_.text(it.text, bx + it.dx, oy + it.y, it.w, it.h, it.px, it.weight, it.col, 0, 1);
        }
        gfx_.popClip();
        // 滚动条
        if (lkContentH_ > bh + 0.5f) {
            float th = (std::max)(22.0f, bh * bh / lkContentH_);
            float ty = by + (bh - th) * (maxScroll > 0.5f ? lkScroll_ / maxScroll : 0.0f);
            gfx_.fillRounded(x0 + LK_W - 8.0f, ty, 3.5f, th, 1.75f, dk ? Color{1, 1, 1, 0.20f} : Color{0, 0, 0, 0.16f});
        }
    }
    // 底部按钮行
    {
        float btnY = y0 + LK_BTN_Y;
        float ax = x0 + LK_PAD;
        // 加入单词本（主按钮）
        {
            bool hov = lkHoverBtn_ == 1;
            Color bcol = lkAdded_ ? (dk ? Color{1, 1, 1, 0.08f} : Color{0, 0, 0, 0.05f})
                                  : (hov ? Color{0.55f, 0.72f, 1.0f, 1} : accent);
            gfx_.fillRounded(ax, btnY, LK_BTN_ADD_W, LK_BTN_H, 8.0f, bcol);
            std::wstring lbl = lkAdded_ ? L"✓ 已加入" : L"加入单词本";
            Color tc = lkAdded_ ? t3 : (dk ? Color{0.06f, 0.09f, 0.16f, 1} : Color{1, 1, 1, 1});
            if (!dk && !lkAdded_) tc = Color{1, 1, 1, 1};
            gfx_.text(lbl, ax, btnY, LK_BTN_ADD_W, LK_BTN_H, 12.5f, 500, tc, 1, 1);
        }
        // 加入并同步 Anki
        float sx = ax + LK_BTN_ADD_W + 8.0f;
        {
            bool hov = lkHoverBtn_ == 2;
            gfx_.fillRounded(sx, btnY, LK_BTN_SYNC_W, LK_BTN_H, 8.0f,
                             hov ? (dk ? Color{1, 1, 1, 0.12f} : Color{0, 0, 0, 0.08f})
                                 : (dk ? Color{1, 1, 1, 0.06f} : Color{0, 0, 0, 0.04f}));
            gfx_.strokeRounded(sx, btnY, LK_BTN_SYNC_W, LK_BTN_H, 8.0f, 1.0f, border);
            gfx_.text(L"加入并同步 Anki", sx, btnY, LK_BTN_SYNC_W, LK_BTN_H, 12.5f, 500, tx, 1, 1);
        }
        // 右侧状态
        float stx = sx + LK_BTN_SYNC_W + 10.0f;
        float stw = x0 + LK_W - LK_PAD - stx;
        if (!lkStatus_.empty() && stw > 12.0f) {
            std::wstring st = lkStatus_;
            while (st.size() > 1 && gfx_.textWidth(st + L"…", 11.0f, 400) > stw) st.pop_back();
            if (st != lkStatus_) st += L"…";
            gfx_.text(st, stx, btnY, stw, LK_BTN_H, 11.0f, 400, t2, 0, 1);
        }
    }
}

void Island::drawTransLive(const TransLayout& L, float alpha) {
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    bool running = live_.running() || liveSt_.running;
    bool downloading = liveSt_.downloading;
    // 开始/停止/取消下载
    {
        bool hov = liveHover_ == 0;
        float a = alpha;
        Color bg = theme().fill_c(a * (hov ? 1.0f : 0.94f));
        gfx_.fillRounded(L.lvStartX, L.lvStartY, L.lvStartW, L.lvStartH, L.lvStartH / 2.0f, bg);
        bool customFg = (theme().name == "custom" || theme().name == "rouge");
        Color startFg = customFg ? theme().on_fg(a) : rgba(0x141418, a);
        const wchar_t* startLbl = downloading ? L"取消下载" : (running ? L"停止聆听" : L"开始聆听");
        gfx_.text(startLbl, L.lvStartX, L.lvStartY, L.lvStartW, L.lvStartH, 12.5f, 500,
                  startFg, 1, 1);
    }
    // 下载模型（仅缺模型且未在下载/聆听时显示；失败后显示「重试下载」）
    if (L.lvShowDl) {
        bool hov = liveHover_ == 7;
        gfx_.fillRounded(L.lvDlX, L.lvDlY, L.lvDlW, L.lvDlH, L.lvDlH / 2.0f,
                         hov ? theme().hover_c(alpha) : theme().card(alpha));
        bool failed = liveSt_.status.find(L"失败") != std::wstring::npos;
        gfx_.text(failed ? L"重试下载" : L"下载模型", L.lvDlX, L.lvDlY, L.lvDlW, L.lvDlH, 12.5f, 500,
                  theme().text(0.92f * alpha), 1, 1);
    }
    // 音量电平条
    {
        float r = L.lvBarH / 2.0f;
        gfx_.fillRounded(L.lvBarX, L.lvBarY, L.lvBarW, L.lvBarH, r, theme().track_c(alpha));
        if (running) {
            float lv = clampf(liveLvlSm_, 0.0f, 1.0f);
            float bw = (std::max)(8.0f, L.lvBarW * (std::min)(1.0f, lv * 1.6f));
            gfx_.fillRounded(L.lvBarX, L.lvBarY, bw, L.lvBarH, r, theme().fill_c(0.88f * alpha));
        }
    }
    // 状态文字
    {
        float sx = L.lvBarX + L.lvBarW + 10.0f;
        float sw = L.lvOvlX - 8.0f - sx;
        std::wstring st = liveSt_.status.empty() ? L"就绪" : liveSt_.status;
        if (sw > 12.0f) gfx_.text(st, sx, L.lvStartY, sw, L.lvStartH, 12.0f, 400, t3, 0, 1);
    }
    // 悬浮字幕：开/关
    {
        bool hov = liveHover_ == 8;
        bool on = cfg_ ? cfg_->root.boolOr("live.overlay.enabled", true) : true;
        gfx_.fillRounded(L.lvOvlX, L.lvOvlY, L.lvOvlW, L.lvOvlH, L.lvOvlH / 2.0f,
                         hov ? theme().hover_c(alpha) : theme().card(alpha));
        gfx_.text(on ? L"悬浮字幕：开" : L"悬浮字幕：关", L.lvOvlX, L.lvOvlY, L.lvOvlW, L.lvOvlH, 12.5f, 500,
                  theme().text(0.92f * alpha), 1, 1);
    }
    // 检查环境
    {
        bool hov = liveHover_ == 2;
        Color bg = hov ? theme().hover_c(alpha) : theme().card(alpha);
        gfx_.fillRounded(L.lvCheckX, L.lvCheckY, L.lvCheckW, L.lvCheckH, L.lvCheckH / 2.0f, bg);
        gfx_.text(L"检查环境", L.lvCheckX, L.lvCheckY, L.lvCheckW, L.lvCheckH, 12.5f, 500,
                  theme().text(0.92f * alpha), 1, 1);
    }
    // 清空记录
    {
        bool hov = liveHover_ == 1;
        float ccx = L.lvClearX + L.lvClearS * 0.5f, ccy = L.lvClearY + L.lvClearS * 0.5f;
        if (hov) gfx_.fillCircle(ccx, ccy, L.lvClearS * 0.5f, theme().hover_c(alpha));
        drawXGlyph(gfx_, ccx, ccy, 5.8f, theme().text((hov ? 0.95f : 0.55f) * alpha));
    }
    // 声音来源
    {
        gfx_.text(L"声音来源", L.lvSrcX, L.lvSrcY, 62.0f, L.lvSrcH, 11.5f, 400, t3, 0, 1);
        float segX = L.lvSrcX + 66.0f;
        float segW = L.lvSrcW - 66.0f;
        float half = segW * 0.5f;
        std::string src = (cfg_ ? cfg_->root.strOr("live.audio.source", "loopback") : std::string("loopback"));
        int sel = (src == "mic") ? 1 : 0;
        gfx_.fillRounded(segX, L.lvSrcY, segW, L.lvSrcH, L.lvSrcH / 2.0f, theme().track_c(alpha));
        gfx_.fillRounded(segX + half * (float)sel + 2.0f, L.lvSrcY + 2.0f, half - 4.0f, L.lvSrcH - 4.0f,
                         (L.lvSrcH - 4.0f) / 2.0f, theme().active_pill(alpha));
        const wchar_t* items[2] = {L"系统声音", L"麦克风"};
        for (int i = 0; i < 2; ++i) {
            bool on = (i == sel);
            gfx_.text(items[i], segX + half * (float)i, L.lvSrcY, half, L.lvSrcH, 11.5f, 500,
                      on ? theme().pill_text(alpha) : theme().text(0.6f * alpha), 1, 1);
        }
    }
    // 设备下拉（点击循环切换）
    {
        bool hov = liveHover_ == 5;
        gfx_.fillRounded(L.lvDevX, L.lvDevY, L.lvDevW, L.lvDevH, L.lvDevH / 2.0f,
                         hov ? theme().hover_c(alpha) : theme().card(alpha));
        std::wstring name;
        std::string devSrc = liveCfgStr("live.audio.source", "loopback");
        if (devSrc != "mic") devSrc = "loopback";
        const char* devKey = devSrc == "mic" ? "live.audio.mic_device" : "live.audio.device";
        std::wstring cur = utf8toW(liveCfgStr(devKey, ""));
        if (!cur.empty()) {
            for (const auto& d : liveDevs_) {
                if (d.name == cur || d.id == wToUtf8(cur)) { name = d.name; break; }
            }
        }
        if (name.empty()) {
            // 跟随当前系统默认输出（本地软件音频）/ 默认输入
            size_t p = liveSt_.audioCheck.find(L"就绪（");
            size_t e = liveSt_.audioCheck.rfind(L"）");
            if (p != std::wstring::npos && e != std::wstring::npos && e > p + 3) {
                std::wstring inner = liveSt_.audioCheck.substr(p + 3, e - (p + 3));
                const std::wstring pfOut = L"跟随系统输出 · ", pfIn = L"跟随系统输入 · ";
                if (inner.rfind(pfOut, 0) == 0) inner = inner.substr(pfOut.size());
                else if (inner.rfind(pfIn, 0) == 0) inner = inner.substr(pfIn.size());
                if (!inner.empty()) {
                    name = (devSrc == "mic" ? L"跟随系统输入 · " : L"跟随系统输出 · ") + inner;
                }
            }
            if (name.empty()) name = devSrc == "mic" ? L"跟随系统输入" : L"跟随系统输出";
        }
        float tw = L.lvDevW - 34.0f;
        std::wstring shown = name;
        if (gfx_.textWidth(shown, 12.0f, 400) > tw) {
            while (shown.size() > 1 && gfx_.textWidth(shown + L"…", 12.0f, 400) > tw) shown.pop_back();
            shown += L"…";
        }
        gfx_.text(shown, L.lvDevX + 12.0f, L.lvDevY, tw, L.lvDevH, 12.0f, 400, theme().text(0.86f * alpha), 0, 1);
        gfx_.text(L"▾", L.lvDevX + L.lvDevW - 26.0f, L.lvDevY, 18.0f, L.lvDevH, 11.0f, 500, t3, 1, 1);
    }
    // 环境诊断行
    {
        std::wstring diag = L"声音：" + liveSt_.audioCheck + L" · 模型：" + liveSt_.modelCheck +
                            L" · 翻译：" + liveSt_.transCheck + L" · " + liveSt_.queueText;
        gfx_.text(diag, L.x + 4.0f, L.lvDiagY, L.w - 8.0f, 16.0f, 10.5f, 400, t3, 0, 1);
    }
    // 下载进度条（4px，圆角）
    if (L.lvShowProg) {
        gfx_.fillRounded(L.lvProgX, L.lvProgY, L.lvProgW, L.lvProgH, L.lvProgH / 2.0f, theme().track_c(alpha));
        float pr = clampf((float)liveSt_.progress / 1000.0f, 0.0f, 1.0f);
        if (pr > 0.0f) {
            float pw = (std::max)(2.0f, L.lvProgW * pr);
            gfx_.fillRounded(L.lvProgX, L.lvProgY, pw, L.lvProgH, L.lvProgH / 2.0f, theme().fill_c(0.9f * alpha));
        }
    }
    // 字幕卡片
    gfx_.fillRounded(L.lvCardX, L.lvCardY, L.lvCardW, L.lvCardH, 16.0f, theme().card(alpha));
    float padX = 18.0f;
    float textW = (std::max)(40.0f, L.lvCardW - padX * 2.0f - 6.0f);
    float viewH = (std::max)(24.0f, L.lvCardH - 28.0f);
    struct TokDraw {
        JpToken tok;
        float x = 0;
    };
    struct Line {
        std::wstring text;
        float size, lh;
        int weight;
        Color col;
        float gapAfter;
        bool isJp = false;
        std::vector<TokDraw> toks;
        std::wstring jpCtx, zhCtx, sidCtx;
        bool clickableCtx = false;
    };
    std::vector<Line> lines;
    liveTokHits_.clear();
    auto addWrapped = [&](const std::wstring& s, float size, int weight, Color col, float lh, double a, bool gapAfter) {
        if (s.empty()) return;
        bool trunc = false;
        std::vector<std::wstring> ls;
        if (s.find(L'\n') == std::wstring::npos && gfx_.textWidth(s, size, weight) <= textW) ls.push_back(s);
        else ls = wrapByChar(gfx_, s, size, weight, textW, 0, trunc);
        (void)a;
        for (size_t i = 0; i < ls.size(); ++i) {
            Line ln;
            ln.text = ls[i];
            ln.size = size;
            ln.weight = weight;
            ln.col = col;
            ln.lh = lh;
            ln.gapAfter = (i + 1 == ls.size() && gapAfter) ? 12.0f : 0.0f;
            lines.push_back(std::move(ln));
        }
    };
    // 日语原文按词元排版（可点击词带下划线，悬停高亮），支持查词弹窗联动
    auto addJp = [&](const std::wstring& s, float size, int weight, Color col, float lh, bool clickable,
                     const std::wstring& zhCtx, const std::wstring& sidCtx) {
        if (s.empty()) return;
        auto toks = LearnService::tokenizeJp(s);
        Line cur;
        cur.isJp = true;
        cur.size = size;
        cur.weight = weight;
        cur.col = col;
        cur.lh = lh;
        cur.gapAfter = 0.0f;
        cur.jpCtx = s;
        cur.zhCtx = zhCtx;
        cur.sidCtx = sidCtx;
        cur.clickableCtx = clickable;
        float curW = 0.0f;
        auto flush = [&]() {
            if (!cur.toks.empty()) {
                lines.push_back(cur);
                cur.toks.clear();
            }
            curW = 0.0f;
        };
        for (auto& tk : toks) {
            float tw = gfx_.textWidth(tk.surface, size, weight);
            if (curW > 0.5f && curW + tw > textW) flush();
            if (curW <= 0.5f && !tk.clickable && tk.surface.size() == 1 &&
                (tk.surface[0] == L' ' || tk.surface[0] == 0x3000))
                continue;
            TokDraw d;
            d.tok = tk;
            d.x = curW;
            cur.toks.push_back(std::move(d));
            curW += tw;
        }
        flush();
    };
    for (const auto& r : liveSt_.rows) {
        addJp(r.jp, 12.5f, 400, theme().text(0.66f * alpha), 18.0f, true, r.zh, r.sid);
        if (!r.zh.empty()) {
            addWrapped(r.zh, 16.0f, 500, r.final ? theme().text(0.96f * alpha) : theme().text(0.78f * alpha),
                       24.0f, alpha, true);
        } else {
            if (!lines.empty()) lines.back().gapAfter = 12.0f;
        }
    }
    if (!liveSt_.partial.empty()) {
        addJp(liveSt_.partial, 12.5f, 400, theme().text(0.56f * alpha), 18.0f, false, liveSt_.partialZh, L"");
        if (!liveSt_.partialZh.empty())
            addWrapped(liveSt_.partialZh, 16.0f, 500, theme().text(0.76f * alpha), 24.0f, alpha, true);
        else if (!lines.empty())
            lines.back().gapAfter = 12.0f;
    }
    float total = 0.0f;
    for (const auto& ln : lines) total += ln.lh + ln.gapAfter;
    bool showEmpty = lines.empty();
    float maxScroll = (std::max)(0.0f, total - viewH);
    liveScroll_ = clampf(liveScroll_, 0.0f, maxScroll);
    gfx_.pushClip(L.lvCardX + 2.0f, L.lvCardY + 2.0f, L.lvCardW - 4.0f, L.lvCardH - 4.0f);
    if (showEmpty) {
        std::wstring msg;
        Color mc = t3;
        if (!liveSt_.error.empty()) {
            msg = liveSt_.error;
            mc = theme().down_c(0.92f * alpha);
        } else if (liveSt_.downloading) {
            msg = L"正在下载识别模型…";
        } else if (liveSt_.modelCheck == L"缺少") {
            msg = L"缺少识别模型";
        } else if (running) {
            msg = L"正在聆听…";
        } else {
            msg = L"播放日语视频后点「开始聆听」";
        }
        float wrapW = L.lvCardW - 48.0f;
        bool trunc = false;
        auto ls = wrapByChar(gfx_, msg, 13.0f, 400, wrapW, 4, trunc);
        float lh = 21.0f;
        float y0 = L.lvCardY + L.lvCardH * 0.5f - lh * (float)ls.size() * 0.5f;
        for (size_t i = 0; i < ls.size(); ++i)
            gfx_.text(ls[i], L.lvCardX + 24.0f, y0 + (float)i * lh, wrapW, lh, 13.0f, 400, mc, 1, 1);
    } else {
        float y = L.lvCardY + 14.0f + (maxScroll - liveScroll_);
        for (const auto& ln : lines) {
            float top = y;
            float bottom = y + ln.lh;
            if (bottom >= L.lvCardY && top <= L.lvCardY + L.lvCardH) {
                if (ln.isJp && !ln.toks.empty()) {
                    for (const auto& d : ln.toks) {
                        float tw = gfx_.textWidth(d.tok.surface, ln.size, ln.weight);
                        float tx = L.lvCardX + padX + d.x;
                        bool click = ln.clickableCtx && d.tok.clickable;
                        int myHit = -1;
                        if (click) {
                            myHit = (int)liveTokHits_.size();
                            LiveTokHit h;
                            h.x = tx - 1.0f;
                            h.y = top;
                            h.w = tw + 2.0f;
                            h.h = ln.lh;
                            h.surface = d.tok.surface;
                            h.lemma = d.tok.lemma.empty() ? d.tok.surface : d.tok.lemma;
                            h.reading = d.tok.reading;
                            h.pos = d.tok.pos;
                            h.jp = ln.jpCtx;
                            h.zh = ln.zhCtx;
                            h.sid = ln.sidCtx;
                            liveTokHits_.push_back(std::move(h));
                        }
                        bool hovTok = click && myHit == liveTokHover_;
                        if (hovTok)
                            gfx_.fillRounded(tx - 2.0f, top + 1.0f, tw + 4.0f, ln.lh - 2.0f, 4.0f,
                                             theme().hover_c(alpha * 0.9f));
                        gfx_.text(d.tok.surface, tx, top, tw + 2.0f, ln.lh, ln.size, ln.weight,
                                  hovTok ? theme().text(alpha) : ln.col, 0, 1);
                        if (click)
                            gfx_.fillRect(tx, top + ln.lh - 4.0f, (std::max)(2.0f, tw - 0.5f), 1.0f,
                                          theme().text((hovTok ? 0.60f : 0.30f) * alpha));
                    }
                } else {
                    gfx_.text(ln.text, L.lvCardX + padX, y, textW, ln.lh, ln.size, ln.weight, ln.col, 0, 1);
                }
            }
            y += ln.lh + ln.gapAfter;
        }
    }
    gfx_.popClip();
    if (total > viewH + 0.5f) {
        float trackY = L.lvCardY + 10.0f, trackH = L.lvCardH - 20.0f;
        float thumbH = (std::max)(20.0f, trackH * viewH / total);
        float ty = trackY + (trackH - thumbH) * (maxScroll > 0.5f ? (maxScroll - liveScroll_) / maxScroll : 1.0f);
        gfx_.fillRounded(L.lvCardX + L.lvCardW - 8.0f, ty, 3.5f, thumbH, 1.75f, theme().text(0.22f * alpha));
    }
    if (!showEmpty && liveScroll_ > 4.0f) {
        bool hov = liveHover_ == 6;
        gfx_.fillRounded(L.lvJumpX, L.lvJumpY, L.lvJumpW, L.lvJumpH, L.lvJumpH / 2.0f,
                         hov ? theme().hover_c(alpha * 1.4f) : theme().card(alpha * 1.4f));
        gfx_.text(L"↓ 回到最新", L.lvJumpX, L.lvJumpY, L.lvJumpW, L.lvJumpH, 11.0f, 500,
                  theme().text(0.9f * alpha), 1, 1);
    }
}

void Island::drawPerf(float alpha) {
    // 对齐原版 pages/perf.py：Gauge(56) + Sparkline(44) + Chips(26) + 提示行 + 网络/磁盘卡
    Box b = islandBox();
    Sample s = metrics_.sample();
    std::vector<float> hc = metrics_.histCpu();
    std::vector<float> hm = metrics_.histMem();
    std::vector<float> hg = metrics_.histGpu();

    auto itemOn = [&](const char* k) {
        std::string key = std::string("perf.item.") + k;
        return cfgB(key.c_str(), true);
    };
    const bool hist = itemOn("history");
    const bool fFreq = itemOn("freq"), fCpuT = itemOn("cpu_temp");
    const bool fGpuT = itemOn("gpu_temp"), fFan = itemOn("gpu_fan");
    const bool fPw = itemOn("gpu_power"), fVram = itemOn("gpu_vram");
    const bool fNet = itemOn("net"), fDisk = itemOn("disk");
    const bool cpuChips = fFreq || fCpuT;
    const bool gpuChips = fGpuT || fFan || fPw || fVram;
    const bool netCard = fNet || fDisk;
    const float gap = 8.0f;
    const float x = b.x + 12.0f;
    const float w = b.w - 24.0f;
    float y = b.y + 46.0f;
    // 原版 perf.py：ROW_H=86 / CHIP_H=26 / HINT_H=18 / NET_H=40 / ERR_H=13 / GAP=8
    const float hCpu = 86.0f + (cpuChips ? 28.0f : 0.0f) + (fCpuT ? 20.0f : 0.0f);
    const float hMem = 86.0f;
    const float hGpu = 86.0f + (gpuChips ? 28.0f : 0.0f);

    struct Chip {
        std::wstring name, val;
        Color col;
    };
    auto tempCol = [&](double t, bool known) {
        if (!known) return theme().text(0.9f * alpha);
        if (t < 65) return theme().sem("ok", alpha);
        if (t < 85) return theme().sem("warn", alpha);
        return theme().sem("danger", alpha);
    };
    auto drawChips = [&](const std::vector<Chip>& items, float cx, float cy, float cw) {
        if (items.empty()) return;
        const int n = (int)items.size();
        const bool even = n >= 4;
        const float seg = cw / (float)(std::max)(1, n);
        float px = cx;
        for (int i = 0; i < n; ++i) {
            const Chip& it = items[i];
            float room = 200.0f;
            if (even) {
                px = cx + seg * i;
                room = (std::max)(10.0f, seg - 8.0f);
            }
            gfx_.text(it.name, px, cy, 140.0f, 26.0f, 10.5f, 400, theme().text3(alpha), 0, 1);
            float w1 = gfx_.textWidth(it.name, 10.5f, 400);
            gfx_.text(it.val, px + w1 + 6.0f, cy, room - w1 - 8.0f, 26.0f, 11.5f, 600, it.col, 0, 1);
            if (!even) {
                float w2 = gfx_.textWidth(it.val, 11.5f, 600);
                px += w1 + 6.0f + w2 + 22.0f;
            }
        }
    };

    auto drawDevice = [&](float ry, float rh, const wchar_t* title, bool known, double pct,
                          const std::wstring& sub, const std::vector<float>& hv, Color col,
                          const std::vector<Chip>& chips, const std::wstring& hint) {
        gfx_.fillRounded(x, ry, w, rh, 16.0f, theme().card(alpha));
        // 原版卡片双重边距：Card vbox(12,8,12,8) + 内层 hbox(12,8,12,6)，Gauge 位于 (24,16)
        const float ringR = 28.0f;
        const float cx = x + 24.0f + ringR;
        const float cy = ry + 16.0f + ringR;
        gfx_.fillCircle(cx, cy, ringR, theme().track_c(alpha));
        if (known) {
            Color c = col;
            c.a *= alpha;
            gfx_.ring(cx, cy, ringR - 4.0f, 5.0f, (float)(pct / 100.0), c);
        }
        std::wstring pctText = known ? fmtPct(pct) : L"--";
        gfx_.text(pctText, cx - ringR, cy - 12.0f, ringR * 2.0f, 24.0f, 14.0f, 600, theme().text(alpha), 1, 1);

        const float tx = x + 24.0f + 56.0f + 10.0f;
        gfx_.text(title, tx, ry + 16.0f + 2.0f, 86.0f, 17.0f, 12.0f, 500, theme().text(alpha), 0, 1);
        if (!sub.empty()) {
            gfx_.text(sub, tx, ry + 16.0f + 21.0f, 86.0f, 30.0f, 10.5f, 400, theme().text3(alpha), 0, 0, true);
        }

        if (hist) {
            float sx = x + 24.0f + 152.0f + 10.0f + 1.0f;
            float sw = w - 24.0f - 24.0f - 152.0f - 10.0f - 2.0f;
            float sy = ry + 22.0f + 2.0f;
            float sh = 44.0f - 4.0f;
            if (sw > 8.0f && hv.size() >= 2) {
                std::vector<D2D1_POINT_2F> pts;
                pts.reserve(hv.size());
                for (size_t k = 0; k < hv.size(); ++k) {
                    float fx = sx + sw * (float)k / (float)(hv.size() - 1);
                    float fy = sy + sh - sh * clampf(hv[k] / 100.0f, 0.0f, 1.0f);
                    pts.push_back(D2D1::Point2F(fx, fy));
                }
                std::vector<D2D1_POINT_2F> fill = pts;
                fill.push_back(D2D1::Point2F(sx + sw, sy + sh));
                fill.push_back(D2D1::Point2F(sx, sy + sh));
                Color fc = col;
                fc.a = 70.0f / 255.0f * alpha;
                Color ft = col;
                ft.a = 0.0f;
                gfx_.fillPolygonGrad(fill, sy, sy + sh, fc, ft);
                Color lc = col;
                lc.a = alpha;
                gfx_.polyline(pts, 1.6f, lc);
            }
        }
        if (!chips.empty()) drawChips(chips, x + 12.0f, ry + 80.0f, w - 24.0f);
        if (!hint.empty()) {
            float hy = ry + 80.0f + (chips.empty() ? 0.0f : 28.0f);
            gfx_.text(hint, x + 12.0f, hy, w - 24.0f, 18.0f, 10.5f, 400, theme().text3(alpha), 0, 1);
        }
    };

    const Color cInfo = theme().sem("info"), cWarn = theme().sem("warn"), cPurple = theme().sem("purple");

    // CPU
    wchar_t sub1[64];
    swprintf(sub1, 64, L"%d 核", s.cpuCores);
    std::vector<Chip> cpuChipsV;
    if (fFreq) {
        wchar_t vb[48];
        if (s.cpuFreqMHz > 0) swprintf(vb, 48, L"%.2f GHz", s.cpuFreqMHz / 1000.0);
        else wcscpy_s(vb, L"--");
        cpuChipsV.push_back({L"频率", vb, theme().text(0.9f * alpha)});
    }
    if (fCpuT) {
        wchar_t vb[32];
        if (s.cpuTempOk) swprintf(vb, 32, L"%.0f°", s.cpuTemp);
        else wcscpy_s(vb, L"--");
        cpuChipsV.push_back({L"温度", vb, tempCol(s.cpuTemp, s.cpuTempOk)});
    }
    std::wstring hint1 = (fCpuT && !s.cpuTempOk)
                             ? L"CPU 温度可在 设置 → 性能 中下载并启动 LibreHardwareMonitor 后显示"
                             : L"";
    drawDevice(y, hCpu, L"CPU", true, s.cpu, sub1, hc, cInfo, cpuChipsV, hint1);
    y += hCpu + gap;

    // 内存
    std::wstring sub2 = fmtBytes(s.memUsed) + L" / " + fmtBytes(s.memTotal);
    drawDevice(y, hMem, L"内存", true, s.memPct, sub2, hm, cWarn, {}, L"");
    y += hMem + gap;

    // 显卡
    std::wstring sub3;
    // 对齐原版 perf.py：显卡副标题显示 PDH GPU Adapter Memory 专用占用（没有则为空）
    if (s.gpuMemDedicatedOk && s.gpuMemDedicated > 0) sub3 = fmtBytes(s.gpuMemDedicated);
    std::vector<Chip> gpuChipsV;
    if (fGpuT) {
        wchar_t vb[32];
        if (s.gpuTempOk) swprintf(vb, 32, L"%.0f°", s.gpuTemp); else wcscpy_s(vb, L"--");
        gpuChipsV.push_back({L"温度", vb, tempCol(s.gpuTemp, s.gpuTempOk)});
    }
    if (fFan) {
        wchar_t vb[32];
        if (s.gpuFanOk) swprintf(vb, 32, L"%.0f%%", s.gpuFan); else wcscpy_s(vb, L"--");
        gpuChipsV.push_back({L"风扇", vb, theme().text(0.9f * alpha)});
    }
    if (fPw) {
        wchar_t vb[48];
        if (s.gpuPowerOk) {
            if (s.gpuPowerLimit > 0) swprintf(vb, 48, L"%.0f W/%.0f", s.gpuPower, s.gpuPowerLimit);
            else swprintf(vb, 48, L"%.0f W", s.gpuPower);
        } else wcscpy_s(vb, L"--");
        gpuChipsV.push_back({L"功耗", vb, theme().text(0.9f * alpha)});
    }
    if (fVram) {
        wchar_t vb[64];
        if (s.vramOk) {
            if (s.vramTotal > 0) {
                swprintf(vb, 64, L"%.1f/%.1f GB", s.vramUsed / 1073741824.0, s.vramTotal / 1073741824.0);
            } else swprintf(vb, 64, L"%.1f GB", s.vramUsed / 1073741824.0);
        } else wcscpy_s(vb, L"--");
        gpuChipsV.push_back({L"显存", vb, theme().text(0.9f * alpha)});
    }
    drawDevice(y, hGpu, L"显卡", s.gpu, s.gpuUtil, sub3, hg, cPurple, gpuChipsV, L"");
    y += hGpu + gap;

    // 网络与磁盘
    if (netCard) {
        gfx_.fillRounded(x, y, w, 40.0f, ui::kCardR, theme().card(alpha));
        std::vector<Chip> chips;
        if (fNet) {
            chips.push_back({L"下载", fmtBytes((unsigned long long)s.netDown, true), theme().text(0.9f * alpha)});
            chips.push_back({L"上传", fmtBytes((unsigned long long)s.netUp, true), theme().text(0.9f * alpha)});
        }
        if (fDisk) {
            chips.push_back({L"磁盘读", fmtBytes((unsigned long long)s.diskRead, true), theme().text(0.9f * alpha)});
            chips.push_back({L"磁盘写", fmtBytes((unsigned long long)s.diskWrite, true), theme().text(0.9f * alpha)});
        }
        drawChips(chips, x + 12.0f, y + 7.0f, w - 24.0f);
        y += 40.0f + gap;
    }

    // 底部采集状态
    if (s.cpuCores == 0 && s.memTotal == 0) {
        gfx_.text(L"正在采集性能数据…", x, y, w, 13.0f, 10.5f, 400, theme().text3(alpha), 1, 1);
    }
}

// ---------- 待办页（对齐原版 pages/todo.py + services/todo.py） ----------
static std::wstring todoNowStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t b[32];
    swprintf(b, 32, L"%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return b;
}

// 「12-05 18:00」这类简写补全当年 → 「2026-12-05 18:00」；其他写法原样保留
static std::wstring todoNormDue(const std::wstring& raw) {
    size_t a = raw.find_first_not_of(L" \t");
    if (a == std::wstring::npos) return L"";
    size_t b = raw.find_last_not_of(L" \t");
    std::wstring s = raw.substr(a, b - a + 1);
    int mo = 0, d = 0, hh = 0, mm = 0;
    int n = swscanf_s(s.c_str(), L"%d-%d %d:%d", &mo, &d, &hh, &mm);
    if (n != 4) n = swscanf_s(s.c_str(), L"%d-%d", &mo, &d);
    if (n == 4 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31 && hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t out[32];
        swprintf(out, 32, L"%04d-%02d-%02d %02d:%02d", st.wYear, mo, d, hh, mm);
        return out;
    }
    if (n == 2 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t out[32];
        swprintf(out, 32, L"%04d-%02d-%02d 00:00", st.wYear, mo, d);
        return out;
    }
    return s;
}

static std::wstring todoElide(Gfx& g, const std::wstring& s, float px, int weight, float maxW) {
    if (maxW <= 4.0f) return L"";
    if (g.textWidth(s, px, weight) <= maxW) return s;
    std::wstring t = s;
    while (t.size() > 1 && g.textWidth(t + L"…", px, weight) > maxW) t.pop_back();
    return t + L"…";
}

static void drawCheckGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.CHECK（E73E）
    g.icon(L"\uE73E", cx, cy, (std::max)(8.0f, s * 1.2f), c);
}

static void drawPinGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.PIN（E718）
    g.icon(L"\uE718", cx, cy, (std::max)(8.0f, s * 1.3f), c);
}

static void drawTrashGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.TRASH（E74D）
    g.icon(L"\uE74D", cx, cy, (std::max)(8.0f, s * 1.3f), c);
}

static void drawPlusGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.ADD（E710）
    g.icon(L"\uE710", cx, cy, (std::max)(8.0f, s * 1.25f), c);
}

static void drawClock12Glyph(Gfx& g, float cx, float cy, float r, Color c) {
    // 原版 G.CLOCK（E823）
    g.icon(L"\uE823", cx, cy, (std::max)(8.0f, r * 1.6f), c);
}

Island::TodoLayout Island::todoLayout(Box b) {
    TodoLayout L;
    const float pageTop = b.y + 54.0f;
    L.x = b.x + 14.0f;
    L.w = b.w - 28.0f;
    L.y = pageTop + 12.0f;
    L.cardY = L.y;
    L.cardH = 48.0f;
    L.btnW = gfx_.textWidth(L"添加", 12.5f, 500) + 26.0f + 20.0f;
    L.btnX = L.x + L.w - 10.0f - L.btnW;
    L.dueW = 120.0f;
    L.dueX = L.btnX - 6.0f - L.dueW;
    L.edX = L.x + 10.0f;
    L.edW = (std::max)(60.0f, L.dueX - 6.0f - L.edX);
    L.listY = L.cardY + L.cardH + 8.0f;
    L.footH = 28.0f;
    L.footY = pageTop + 300.0f - 12.0f - L.footH;
    L.listH = (std::max)(40.0f, L.footY - 8.0f - L.listY);
    L.clearW = gfx_.textWidth(L"清除已完成", 12.5f, 500) + 26.0f;
    L.clearX = L.x + L.w - L.clearW;
    return L;
}

float Island::todoContentHeight() const {
    std::vector<int> order = todoSorted();
    float h = 0.0f;
    for (size_t i = 0; i < order.size(); ++i) {
        h += todoRowHeight(todos_[order[i]]);
        if (i + 1 < order.size()) h += 6.0f;
    }
    return h;
}

void Island::todoClampScroll() {
    Box b = islandBox();
    TodoLayout L = todoLayout(b);
    float maxS = (std::max)(0.0f, todoContentHeight() - L.listH);
    todoScroll_ = clampf(todoScroll_, 0.0f, maxS);
}

// 排序：未完成在前（置顶优先、到期早优先、创建早优先）；已完成按创建时间倒序
std::vector<int> Island::todoSorted() const {
    std::vector<int> pending, done;
    for (int i = 0; i < (int)todos_.size(); ++i) (todos_[i].done ? done : pending).push_back(i);
    std::stable_sort(pending.begin(), pending.end(), [&](int a, int b) {
        const TodoItem& A = todos_[a];
        const TodoItem& B = todos_[b];
        if (A.pinned != B.pinned) return A.pinned;
        std::wstring da = A.due.empty() ? L"9999" : A.due;
        std::wstring db = B.due.empty() ? L"9999" : B.due;
        if (da != db) return da < db;
        return A.created < B.created;
    });
    std::stable_sort(done.begin(), done.end(),
                     [&](int a, int b) { return todos_[a].created > todos_[b].created; });
    pending.insert(pending.end(), done.begin(), done.end());
    return pending;
}

void Island::drawTodo(float alpha) {
    Box b = islandBox();
    TodoLayout L = todoLayout(b);
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    // 让期间数据变化时滚动位置不越界
    const_cast<Island*>(this)->todoClampScroll();

    // ---- 输入卡片：文本输入 + 到期输入 + 添加按钮 ----
    gfx_.fillRounded(L.x, L.cardY, L.w, L.cardH, 16.0f, theme().card(alpha));
    auto drawEdit = [&](float ex, float ew, int which, const wchar_t* ph, const std::wstring& val) {
        float ey = L.cardY + 8.0f, eh = 32.0f;
        bool focus = (todoEdit_ == which);
        if (focus) {
            gfx_.fillRounded(ex, ey, ew, eh, 16.0f, white(0.10f * alpha));
            gfx_.strokeRounded(ex + 0.5f, ey + 0.5f, ew - 1.0f, eh - 1.0f, 15.5f, 1.0f,
                               rgba(0x6FA8FF, 0.75f * alpha));
        }
        const float tx = ex + 14.0f, tw = ew - 28.0f;
        if (val.empty()) {
            gfx_.text(ph, tx, ey, tw, eh, 13.0f, 400, t3, 0, 1);
        } else {
            std::wstring shown = todoElide(gfx_, val, 13.0f, 400, tw - 2.0f);
            gfx_.text(shown, tx, ey, tw, eh, 13.0f, 400, t1, 0, 1);
        }
        if (focus && ((GetTickCount64() / 500) % 2) == 0) {
            float cw = (std::min)(gfx_.textWidth(val, 13.0f, 400), tw - 4.0f);
            gfx_.fillRect(tx + cw + 1.0f, ey + 8.0f, 1.4f, eh - 16.0f, theme().on_color(0.85f * alpha));
        }
    };
    drawEdit(L.edX, L.edW, 0, L"写一个待办…", todoText_);
    drawEdit(L.dueX, L.dueW, 1, L"到期(可选)", todoDue_);
    {
        float by = L.cardY + 8.0f, bh = 32.0f;
        Color bg = theme().fill_c(alpha);
        if (todoHover2_ == 0) bg = theme().fill_c(alpha);
        gfx_.fillRounded(L.btnX, by, L.btnW, bh, bh / 2.0f, bg);
        Color fg = rgba(0x141418, alpha);
        drawPlusGlyph(gfx_, L.btnX + 20.0f, by + bh / 2.0f, 11.0f, fg);
        gfx_.text(L"添加", L.btnX + 31.0f, by, L.btnW - 42.0f, bh, 12.5f, 500, fg, 0, 1);
    }

    // ---- 列表区 ----
    std::vector<int> order = todoSorted();
    int nPending = 0, nDone = 0;
    for (auto& it : todos_) (it.done ? nDone : nPending)++;
    gfx_.pushClip(b.x + 2.0f, L.listY - 2.0f, b.w - 4.0f, L.listH + 4.0f);
    if (order.empty()) {
        gfx_.text(L"还没有待办，输入内容后点「添加」", L.x + 4.0f, L.listY + 20.0f, L.w - 8.0f, 22.0f, 12.5f,
                  400, t3, 0, 0);
    } else {
        float y = L.listY - todoScroll_;
        for (size_t row = 0; row < order.size(); ++row) {
            const TodoItem& it = todos_[order[row]];
            float rh = todoRowHeight(it);
            if (y + rh >= L.listY - 2.0f && y <= L.listY + L.listH + 2.0f) {
                gfx_.fillRounded(L.x, y, L.w, rh, 14.0f, theme().card(alpha));
                // 勾选按钮（24）
                float ccx = L.x + 8.0f + 12.0f, ccy = y + rh / 2.0f;
                bool hovChk = (todoHover_ == (int)row * 4 + 0);
                if (it.done) {
                    gfx_.fillCircle(ccx, ccy, 12.0f, theme().fill_c(alpha));
                    drawCheckGlyph(gfx_, ccx, ccy, 11.0f, rgba(0x141418, alpha));
                } else {
                    gfx_.fillCircle(ccx, ccy, 12.0f, hovChk ? white(0.16f * alpha) : white(0.06f * alpha));
                    drawCheckGlyph(gfx_, ccx, ccy, 10.0f, theme().text((hovChk ? 0.85f : 0.42f) * alpha));
                }
                // 置顶 / 删除 / 专注（原版 G.TIMER 按钮，位于文字与置顶之间，完成时禁用）
                float trashCx = L.x + L.w - 6.0f - 11.0f, pinCx = trashCx - 4.0f - 22.0f;
                float timerCx = pinCx - 4.0f - 22.0f;
                bool hovPin = (todoHover_ == (int)row * 4 + 1);
                bool hovRm = (todoHover_ == (int)row * 4 + 2);
                bool hovTimer = (todoHover_ == (int)row * 4 + 3);
                if (hovPin) gfx_.fillCircle(pinCx, ccy, ui::kInlineBtnR, theme().hover_c(alpha));
                if (hovRm) gfx_.fillCircle(trashCx, ccy, ui::kInlineBtnR, theme().hover_c(alpha));
                if (hovTimer && !it.done) gfx_.fillCircle(timerCx, ccy, ui::kInlineBtnR, theme().hover_c(alpha));
                if (it.pinned) gfx_.fillCircle(pinCx, ccy, ui::kInlineBtnR, theme().fill_c(alpha));
                drawPinGlyph(gfx_, pinCx, ccy, 8.0f,
                             it.pinned ? rgba(0x141418, alpha) : theme().text((hovPin ? 0.85f : 0.42f) * alpha));
                drawTrashGlyph(gfx_, trashCx, ccy, 8.5f, theme().text((hovRm ? 0.9f : 0.42f) * alpha));
                gfx_.icon(L"\uE916", timerCx, ccy, 11.5f,
                          theme().text((it.done ? 0.22f : (hovTimer ? 0.9f : 0.52f)) * alpha));
                // 文字 / 到期
                float tx = L.x + 8.0f + 24.0f + 6.0f;
                float tw = timerCx - 11.0f - tx - 4.0f;
                bool hasDue = !it.due.empty();
                if (hasDue) {
                    gfx_.text(todoElide(gfx_, it.text, 13.0f, it.done ? 400 : 500, tw), tx, y + 6.0f, tw, 20.0f,
                              13.0f, it.done ? 400 : 500, it.done ? t3 : t1, 0, 0);
                    drawClock12Glyph(gfx_, tx + 5.0f, y + 33.0f, 5.2f, t3);
                    std::wstring dl = todoElide(gfx_, it.due, 10.5f, 400, tw - 18.0f);
                    gfx_.text(dl, tx + 14.0f, y + 24.0f, tw - 14.0f, 18.0f, 10.5f, 400, t3, 0, 0);
                } else {
                    gfx_.text(todoElide(gfx_, it.text, 13.0f, it.done ? 400 : 500, tw), tx, y, tw, rh,
                              13.0f, it.done ? 400 : 500, it.done ? t3 : t1, 0, 1);
                }
            }
            y += rh + 6.0f;
        }
    }
    gfx_.popClip();
    // 细滚动条
    {
        float totalH = todoContentHeight();
        if (totalH > L.listH + 0.5f) {
            float trackH = L.listH - 8.0f;
            float thumbH = (std::max)(24.0f, trackH * L.listH / totalH);
            float maxS = totalH - L.listH;
            float ty = L.listY + 4.0f + (trackH - thumbH) * (maxS > 0 ? todoScroll_ / maxS : 0.0f);
            gfx_.fillRounded(b.x + b.w - 9.0f, ty, 3.5f, thumbH, 1.75f, theme().text(0.25f * alpha));
        }
    }

    // ---- 底栏：计数 + 清除已完成 ----
    wchar_t cb[96];
    if (nDone > 0) swprintf(cb, 96, L"%d 项待办 · %d 项已完成", nPending, nDone);
    else swprintf(cb, 96, L"%d 项待办", nPending);
    gfx_.text(cb, L.x + 2.0f, L.footY, 260.0f, L.footH, 11.5f, 400, t3, 0, 1);
    {
        bool en = nDone > 0;
        float a2 = alpha * (en ? 1.0f : 0.4f);
        Color bg = theme().card(alpha * (1.0f + 0.6f * (todoHover2_ == 1 && en ? 1.0f : 0.0f)));
        gfx_.fillRounded(L.clearX, L.footY, L.clearW, L.footH, L.footH / 2.0f, bg);
        gfx_.text(L"清除已完成", L.clearX, L.footY, L.clearW, L.footH, 12.5f, 500, theme().text(0.92f * a2), 1, 1);
    }
}

// ---------- 日程页（对齐原版 pages/schedule.py + services/schedule.py） ----------
static const wchar_t* kSchedWeek[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};

static int SchedDaysInMonth(int y, int m) {
    static const int d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2) return ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 29 : 28;
    return d[(m - 1 + 12) % 12];
}

// 某天是周几：0=周一 … 6=周日
static int SchedWeekday(int y, int m, int d) {
    int yy = y, mm = m;
    if (mm < 3) {
        mm += 12;
        yy -= 1;
    }
    int k = yy % 100, j = yy / 100;
    int h = (d + (13 * (mm + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;  // 0=周六
    int wdSun0 = (h + 6) % 7;
    return (wdSun0 + 6) % 7;
}

Island::SchedLayout Island::schedLayout(Box b) {
    SchedLayout L;
    const float pageTop = b.y + 54.0f;
    L.x = b.x + 14.0f;
    L.w = b.w - 28.0f;
    L.y = pageTop + 12.0f;
    L.headY = L.y;
    L.headH = 40.0f;
    wchar_t mb[32];
    swprintf(mb, 32, L"%d 年 %d 月", calYear_ ? calYear_ : 2026, calMonth_ ? calMonth_ : 1);
    L.lblW = gfx_.textWidth(mb, 14.0f, 600) + 2.0f;
    L.prevX = L.x + 10.0f;
    L.lblX = L.prevX + 28.0f + 6.0f;
    L.nextX = L.lblX + L.lblW + 6.0f;
    L.pillH = 26.0f;
    L.icsW = (std::max)(94.0f, gfx_.textWidth(L"导入 .ics", 12.5f, 500) + 26.0f);
    L.icsX = L.x + L.w - 10.0f - L.icsW;
    L.todayW = gfx_.textWidth(L"今天", 12.5f, 500) + 26.0f;
    L.todayX = L.icsX - 6.0f - L.todayW;
    L.calY = L.headY + L.headH + 8.0f;
    L.calH = 196.0f;
    L.gridX = L.x + 10.0f;
    L.gridW = L.w - 20.0f;
    L.gridY = L.calY + 6.0f;
    L.evLblY = L.calY + L.calH + 8.0f;
    L.evLblH = 18.0f;
    L.listY = L.evLblY + L.evLblH + 8.0f;
    L.listH = 96.0f;
    L.formY = L.listY + L.listH + 8.0f;
    L.formH = 48.0f;
    // 表单内：标题 / 日期(110) / 时间(70) / 添加
    L.addW = gfx_.textWidth(L"添加", 12.5f, 500) + 26.0f + 20.0f;
    L.addX = L.x + L.w - 10.0f - L.addW;
    L.edTimeW = 70.0f;
    L.edTimeX = L.addX - 6.0f - L.edTimeW;
    L.edDateW = 110.0f;
    L.edDateX = L.edTimeX - 6.0f - L.edDateW;
    L.edTitleX = L.x + 10.0f;
    L.edTitleW = (std::max)(60.0f, L.edDateX - 6.0f - L.edTitleX);
    return L;
}

float Island::schedContentHeight() const {
    // 页内顶部 12 + 内容 430 + 底部 12
    return 12.0f + 40.0f + 8.0f + 196.0f + 8.0f + 18.0f + 8.0f + 96.0f + 8.0f + 48.0f + 12.0f;
}

void Island::schedSetToday() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    calYear_ = st.wYear;
    calMonth_ = st.wMonth;
    calSelY_ = st.wYear;
    calSelM_ = st.wMonth;
    calSelD_ = st.wDay;
    if (schedDate_.empty()) {
        wchar_t db[32];
        swprintf(db, 32, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
        schedDate_ = db;
    }
    if (schedTime_.empty()) schedTime_ = L"09:00";
}

void Island::schedBuildWeeks() {
    for (int r = 0; r < 6; ++r)
        for (int c = 0; c < 7; ++c) {
            calWeeks_[r][c] = 0;
            calGhost_[r][c] = 0;
        }
    int first = SchedWeekday(calYear_, calMonth_, 1);
    int dim = SchedDaysInMonth(calYear_, calMonth_);
    for (int i = 0; i < 42; ++i) {
        int d = i - first + 1;
        if (d >= 1 && d <= dim) calWeeks_[i / 7][i % 7] = d;
    }
    int prevM = calMonth_ - 1, prevY = calYear_;
    if (prevM < 1) {
        prevM = 12;
        prevY--;
    }
    int prevDim = SchedDaysInMonth(prevY, prevM);
    for (int i = 0; i < 42; ++i) {
        int r = i / 7, c = i % 7;
        if (calWeeks_[r][c]) continue;
        int d = i - first + 1;
        calGhost_[r][c] = d < 1 ? prevDim + d : d - dim;
    }
}

int Island::schedCellDay(float lx, float ly) const {
    Box b = islandBox();
    SchedLayout L = const_cast<Island*>(this)->schedLayout(b);
    const float HEAD = 20.0f, ROWH = 27.0f;
    if (ly < L.gridY + HEAD || ly >= L.gridY + HEAD + 6 * ROWH) return 0;
    int r = (int)((ly - (L.gridY + HEAD)) / ROWH);
    int c = (int)((lx - L.gridX) / (L.gridW / 7.0f));
    if (r < 0 || r >= 6 || c < 0 || c >= 7) return 0;
    return calWeeks_[r][c];
}

std::vector<int> Island::schedEventsOnSel() const {
    std::vector<int> out;
    wchar_t key[16];
    swprintf(key, 16, L"%04d-%02d-%02d", calSelY_, calSelM_, calSelD_);
    for (int i = 0; i < (int)events_.size(); ++i)
        if (events_[i].start.rfind(key, 0) == 0) out.push_back(i);
    // 对齐原版 events()：按 start 字符串升序
    std::stable_sort(out.begin(), out.end(), [&](int a, int b) { return events_[a].start < events_[b].start; });
    return out;
}

void Island::schedClampScroll() {
    Box b = islandBox();
    SchedLayout L = schedLayout(b);
    std::vector<int> evs = schedEventsOnSel();
    float total = 0;
    for (size_t i = 0; i < evs.size(); ++i) total += 36.0f + (i + 1 < evs.size() ? 6.0f : 0.0f);
    float maxS = (std::max)(0.0f, total - L.listH);
    schedScroll_ = clampf(schedScroll_, 0.0f, maxS);
}

void Island::schedShiftMonth(int delta) {
    int m = calMonth_ + delta, y = calYear_;
    while (m < 1) {
        m += 12;
        y--;
    }
    while (m > 12) {
        m -= 12;
        y++;
    }
    calYear_ = y;
    calMonth_ = m;
    schedBuildWeeks();
    schedScroll_ = 0.f;
    paint();
}

void Island::schedGoToday() {
    schedSetToday();
    schedBuildWeeks();
    schedScroll_ = 0.f;
    paint();
}

void Island::schedBeginEdit(int which) {
    schedEdit_ = which;
    expandIsland();
    requestFocus();
    paint();
}

void Island::schedEndEdit() {
    if (schedEdit_ < 0) return;
    schedEdit_ = -1;
    releaseFocus();
    if (hwnd_) paint();
}

void Island::schedAdd() {
    std::wstring t = schedTitle_;
    size_t a = t.find_first_not_of(L" \t");
    if (a == std::wstring::npos) return;
    size_t b = t.find_last_not_of(L" \t");
    t = t.substr(a, b - a + 1);
    auto trim = [](const std::wstring& s) {
        size_t p = s.find_first_not_of(L" \t");
        if (p == std::wstring::npos) return std::wstring();
        size_t q = s.find_last_not_of(L" \t");
        return s.substr(p, q - p + 1);
    };
    std::wstring d = trim(schedDate_);
    if (d.empty()) {
        wchar_t db[32];
        swprintf(db, 32, L"%04d-%02d-%02d", calSelY_, calSelM_, calSelD_);
        d = db;
    }
    std::wstring tm = trim(schedTime_);
    if (tm.empty()) tm = L"09:00";
    // 时间写「全天 / all」时只记日期
    std::wstring tml = tm;
    for (auto& ch : tml) ch = (wchar_t)towlower(ch);
    bool allDay = (tml.rfind(L"全", 0) == 0 || tml.rfind(L"all", 0) == 0);
    SchedEvent ev;
    SYSTEMTIME st;
    GetLocalTime(&st);
    static unsigned seq = 0;
    wchar_t idb[64];
    swprintf(idb, 64, L"ev%08x%02x%04x", (unsigned)GetTickCount(), (unsigned)((st.wMilliseconds + (++seq) * 17) & 0xff),
             (unsigned)(GetCurrentThreadId() & 0xffff));
    ev.id = wToUtf8(idb);
    ev.title = t;
    ev.start = allDay ? d : (d + L" " + tm);
    events_.push_back(ev);
    saveSchedule();
    schedTitle_.clear();
    // 选中日期尽量跳到新日程那天
    int yy = 0, mm = 0, dd = 0;
    if (swscanf_s(d.c_str(), L"%d-%d-%d", &yy, &mm, &dd) == 3 && yy > 1900 && mm >= 1 && mm <= 12 && dd >= 1 &&
        dd <= 31) {
        calSelY_ = yy;
        calSelM_ = mm;
        calSelD_ = dd;
        calYear_ = yy;
        calMonth_ = mm;
        schedBuildWeeks();
    }
    schedEdit_ = 0;
    schedScroll_ = 0.f;
    schedClampScroll();
    paint();
}

int Island::schedImportIcs(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return 0;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto lower = [](std::string s) {
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        return s;
    };
    auto findField = [&](const std::string& block, const std::string& key) -> std::string {
        size_t p = 0;
        std::string lb = lower(block);
        while (true) {
            size_t i = lb.find(key, p);
            if (i == std::string::npos) return "";
            bool lineStart = (i == 0 || lb[i - 1] == '\n');
            size_t after = i + key.size();
            if (lineStart && after < lb.size() && (lb[after] == ':' || lb[after] == ';')) {
                size_t colon = block.find(':', after);
                if (colon == std::string::npos) return "";
                size_t eol = block.find('\n', colon);
                std::string v = block.substr(colon + 1, eol == std::string::npos ? std::string::npos : eol - colon - 1);
                while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
                return v;
            }
            p = after;
        }
    };
    // ics 日期时间 → "YYYY-MM-DD HH:MM"
    auto icsDt = [](const std::string& s0, std::wstring& out) -> bool {
        std::string s = s0;
        while (!s.empty() && (s.back() == 'Z' || s.back() == 'z' || s.back() == ' ' || s.back() == '\r')) s.pop_back();
        if (s.size() < 8) return false;
        int y = 0, mo = 0, d = 0;
        if (sscanf_s(s.c_str(), "%4d%2d%2d", &y, &mo, &d) != 3) return false;
        int hh = 0, mi = 0;
        if (s.size() >= 13 && (s[8] == 'T' || s[8] == 't')) sscanf_s(s.substr(9).c_str(), "%2d%2d", &hh, &mi);
        wchar_t b[32];
        swprintf(b, 32, L"%04d-%02d-%02d %02d:%02d", y, mo, d, hh, mi);
        out = b;
        return true;
    };
    int added = 0;
    std::string lt = lower(text);
    size_t p = 0;
    while (true) {
        size_t b = lt.find("begin:vevent", p);
        if (b == std::string::npos) break;
        size_t e = lt.find("end:vevent", b);
        if (e == std::string::npos) break;
        std::string block = text.substr(b, e - b);
        p = e + 10;
        std::string st = findField(block, "dtstart");
        std::wstring start;
        if (!icsDt(st, start)) continue;
        std::string sm = findField(block, "summary");
        SchedEvent ev;
        SYSTEMTIME now;
        GetLocalTime(&now);
        static unsigned seq = 0;
        wchar_t idb[64];
        swprintf(idb, 64, L"ev%08x%02x%04x", (unsigned)GetTickCount(), (unsigned)((now.wMilliseconds + (++seq) * 19) & 0xff),
                 (unsigned)(GetCurrentThreadId() & 0xffff));
        ev.id = wToUtf8(idb);
        ev.title = sm.empty() ? L"日程" : utf8toW(sm);
        ev.start = start;
        std::string en = findField(block, "dtend");
        std::wstring end;
        if (icsDt(en, end)) ev.end = end;
        events_.push_back(ev);
        added++;
    }
    if (added > 0) {
        saveSchedule();
        schedBuildWeeks();
        schedClampScroll();
        paint();
    }
    return added;
}

void Island::drawSchedule(float alpha) {
    Box b = islandBox();
    SchedLayout L = schedLayout(b);
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    Color accent = theme().on_color(alpha);
    Color onFg = theme().on_fg(alpha);

    // ---- 顶部卡片：上月 / 年月 / 下月 / 今天 / 导入 .ics ----
    gfx_.fillRounded(L.x, L.headY, L.w, L.headH, 16.0f, theme().card(alpha));
    const float cy = L.headY + L.headH / 2.0f;
    auto chevron = [&](float cx, bool right, Color c) {
        float s = 4.6f;
        std::vector<D2D1_POINT_2F> p;
        if (right) p = {{cx - s * 0.5f, cy - s}, {cx + s * 0.5f, cy}, {cx - s * 0.5f, cy + s}};
        else p = {{cx + s * 0.5f, cy - s}, {cx - s * 0.5f, cy}, {cx + s * 0.5f, cy + s}};
        gfx_.polyline(p, 1.6f, c);
    };
    drawIconButtonBg(gfx_, L.prevX + 14.0f, cy, alpha, schedHoverBtn_ == 0);
    drawIconButtonBg(gfx_, L.nextX + 14.0f, cy, alpha, schedHoverBtn_ == 1);
    chevron(L.prevX + 14.0f, false, theme().text(0.9f * alpha));
    chevron(L.nextX + 14.0f, true, theme().text(0.9f * alpha));
    {
        wchar_t mb[32];
        swprintf(mb, 32, L"%d 年 %d 月", calYear_, calMonth_);
        gfx_.text(mb, L.lblX, L.headY, L.lblW + 4.0f, L.headH, 14.0f, 600, t1, 0, 1);
    }
    auto pill = [&](float px, float pw, const wchar_t* label, bool hov) {
        Color bg = theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
        gfx_.fillRounded(px, cy - L.pillH / 2.0f, pw, L.pillH, L.pillH / 2.0f, bg);
        gfx_.text(label, px, cy - L.pillH / 2.0f, pw, L.pillH, 12.5f, 500, theme().text(0.92f * alpha), 1, 1);
    };
    pill(L.todayX, L.todayW, L"今天", schedHoverBtn_ == 2);
    pill(L.icsX, L.icsW, L"导入 .ics", schedHoverBtn_ == 3);

    // ---- 月历卡片 ----
    gfx_.fillRounded(L.x, L.calY, L.w, L.calH, 16.0f, theme().card(alpha));
    const float cw = L.gridW / 7.0f;
    const float HEAD = 20.0f, ROWH = 27.0f;
    for (int i = 0; i < 7; ++i) {
        Color wc = i >= 5 ? theme().text3(alpha) : theme().text3(0.85f * alpha);
        gfx_.text(kSchedWeek[i], L.gridX + i * cw, L.gridY, cw, HEAD, 10.5f, 500, wc, 1, 1);
    }
    SYSTEMTIME nowSt;
    GetLocalTime(&nowSt);
    bool sameMonthToday = (nowSt.wYear == calYear_ && nowSt.wMonth == calMonth_);
    bool sameMonthSel = (calSelY_ == calYear_ && calSelM_ == calMonth_);
    for (int r = 0; r < 6; ++r) {
        for (int c = 0; c < 7; ++c) {
            float rx = L.gridX + c * cw + 2.0f;
            float ry = L.gridY + HEAD + r * ROWH + 1.5f;
            float rw = cw - 4.0f, rh = ROWH - 3.0f;
            int day = calWeeks_[r][c];
            if (!day) {
                if (calGhost_[r][c]) {
                    wchar_t gb[8];
                    swprintf(gb, 8, L"%d", calGhost_[r][c]);
                    gfx_.text(gb, rx, ry, rw, rh, 12.5f, 500, theme().text3(0.55f * alpha), 1, 1);
                }
                continue;
            }
            bool isSel = sameMonthSel && calSelD_ == day;
            bool isToday = sameMonthToday && nowSt.wDay == day;
            bool isHov = (calHoverR_ == r && calHoverC_ == c);
            if (isSel) gfx_.fillRounded(rx, ry, rw, rh, rh / 2.0f, accent);
            else if (isHov) gfx_.fillRounded(rx, ry, rw, rh, rh / 2.0f, theme().hover_c(alpha));
            else if (isToday) gfx_.fillRounded(rx, ry, rw, rh, rh / 2.0f, theme().on_color(0.18f * alpha));
            Color dc = isSel ? onFg : (isToday ? accent : (c >= 5 ? t2 : theme().text(0.9f * alpha)));
            wchar_t db[8];
            swprintf(db, 8, L"%d", day);
            gfx_.text(db, rx, ry, rw, rh, 12.5f, 500, dc, 1, 1);
            wchar_t prefix[16];
            swprintf(prefix, 16, L"%04d-%02d-%02d", calYear_, calMonth_, day);
            bool hasEv = false;
            for (auto& ev : events_)
                if (ev.start.rfind(prefix, 0) == 0) {
                    hasEv = true;
                    break;
                }
            if (hasEv)
                gfx_.fillCircle(rx + rw / 2.0f, ry + rh - 3.2f, 2.0f, isSel ? theme().on_fg(0.85f * alpha) : accent);
        }
    }

    // ---- 选中日期标题 + 事件列表 ----
    std::vector<int> evs = schedEventsOnSel();
    {
        wchar_t eb[128];
        swprintf(eb, 128, L"%02d 月 %02d 日 · 周%s · %d 个日程", calSelM_, calSelD_,
                 kSchedWeek[SchedWeekday(calSelY_, calSelM_, calSelD_)], (int)evs.size());
        gfx_.text(eb, L.x, L.evLblY, L.w, L.evLblH, 12.5f, 600, t1, 0, 1);
    }
    gfx_.pushClip(b.x + 2.0f, L.listY - 2.0f, b.w - 4.0f, L.listH + 4.0f);
    if (evs.empty()) {
        gfx_.text(L"这一天没有日程", L.x + 4.0f, L.listY + 12.0f, L.w - 8.0f, 20.0f, 12.5f, 400, t3, 0, 0);
    } else {
        float y = L.listY - schedScroll_;
        for (size_t row = 0; row < evs.size(); ++row) {
            const SchedEvent& ev = events_[evs[row]];
            const float rh = 36.0f;
            if (y + rh >= L.listY - 2.0f && y <= L.listY + L.listH + 2.0f) {
                gfx_.fillRounded(L.x, y, L.w, rh, 14.0f, theme().card(alpha));
                std::wstring tm = ev.start.size() >= 16 ? ev.start.substr(11, 5) : L"全天";
                gfx_.text(tm, L.x + 10.0f, y, 44.0f, rh, 12.0f, 600, accent, 0, 1);
                float tx = L.x + 10.0f + 44.0f + 6.0f;
                float trCx = L.x + L.w - 6.0f - 11.0f;
                float tw = trCx - 11.0f - 4.0f - tx;
                gfx_.text(todoElide(gfx_, ev.title, 13.0f, 500, tw), tx, y, tw, rh, 13.0f, 500, t1, 0, 1);
                bool hovRm = (schedHoverBtn_ == 5 + (int)row);
                if (hovRm) gfx_.fillCircle(trCx, y + rh / 2.0f, ui::kInlineBtnR, theme().hover_c(alpha));
                drawTrashGlyph(gfx_, trCx, y + rh / 2.0f, 8.5f, theme().text((hovRm ? 0.9f : 0.42f) * alpha));
            }
            y += rh + 6.0f;
        }
    }
    gfx_.popClip();
    // 细滚动条
    {
        float totalH = 0;
        for (size_t i = 0; i < evs.size(); ++i) totalH += 36.0f + (i + 1 < evs.size() ? 6.0f : 0.0f);
        if (totalH > L.listH + 0.5f) {
            float trackH = L.listH - 8.0f;
            float thumbH = (std::max)(24.0f, trackH * L.listH / totalH);
            float maxS = totalH - L.listH;
            float ty = L.listY + 4.0f + (trackH - thumbH) * (maxS > 0 ? schedScroll_ / maxS : 0.0f);
            gfx_.fillRounded(b.x + b.w - 9.0f, ty, 3.5f, thumbH, 1.75f, theme().text(0.25f * alpha));
        }
    }

    // ---- 新增表单卡片：标题 / 日期 / 时间 / 添加 ----
    gfx_.fillRounded(L.x, L.formY, L.w, L.formH, 16.0f, theme().card(alpha));
    auto drawEdit = [&](float ex, float ew, int which, const wchar_t* ph, const std::wstring& val) {
        float ey = L.formY + 8.0f, eh = 32.0f;
        bool focus = (schedEdit_ == which);
        if (focus) {
            gfx_.fillRounded(ex, ey, ew, eh, 16.0f, white(0.10f * alpha));
            gfx_.strokeRounded(ex + 0.5f, ey + 0.5f, ew - 1.0f, eh - 1.0f, 15.5f, 1.0f,
                               rgba(0x6FA8FF, 0.75f * alpha));
        }
        const float tx = ex + 14.0f, tw = ew - 28.0f;
        if (val.empty()) {
            gfx_.text(ph, tx, ey, tw, eh, 13.0f, 400, t3, 0, 1);
        } else {
            gfx_.text(todoElide(gfx_, val, 13.0f, 400, tw - 2.0f), tx, ey, tw, eh, 13.0f, 400, t1, 0, 1);
        }
        if (focus && ((GetTickCount64() / 500) % 2) == 0) {
            float cxt = (std::min)(gfx_.textWidth(val, 13.0f, 400), tw - 4.0f);
            gfx_.fillRect(tx + cxt + 1.0f, ey + 8.0f, 1.4f, eh - 16.0f, theme().on_color(0.85f * alpha));
        }
    };
    drawEdit(L.edTitleX, L.edTitleW, 0, L"事件标题", schedTitle_);
    drawEdit(L.edDateX, L.edDateW, 1, L"日期", schedDate_);
    drawEdit(L.edTimeX, L.edTimeW, 2, L"时间", schedTime_);
    {
        float by = L.formY + 8.0f, bh = 32.0f;
        gfx_.fillRounded(L.addX, by, L.addW, bh, bh / 2.0f, theme().fill_c(alpha));
        Color fg = rgba(0x141418, alpha);
        drawPlusGlyph(gfx_, L.addX + 20.0f, by + bh / 2.0f, 11.0f, fg);
        gfx_.text(L"添加", L.addX + 31.0f, by, L.addW - 42.0f, bh, 12.5f, 500, fg, 0, 1);
    }
}

// ---------- 专注与健康页（对齐原版 pages/focus.py + services/focus.py） ----------
static long long focusMs() { return (long long)GetTickCount64(); }

static std::wstring focusDateStr() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t b[16];
    swprintf(b, 16, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return b;
}

// 喝水水滴（cubicPath 采样成多边形填充，对齐原版 _draw_drop）
static void drawDropShape(Gfx& g, float cx, float cy, float r, Color c) {
    auto cubic = [](float p0, float p1, float p2, float p3, float t) {
        float u = 1.0f - t;
        return u * u * u * p0 + 3 * u * u * t * p1 + 3 * u * t * t * p2 + t * t * t * p3;
    };
    std::vector<D2D1_POINT_2F> pts;
    for (int i = 0; i <= 16; ++i) {
        float t = i / 16.0f;
        pts.push_back(D2D1::Point2F(cubic(cx, cx + r * 0.9f, cx + r * 0.85f, cx, t),
                                    cubic(cy - r, cy - r * 0.05f, cy + r * 0.9f, cy + r * 0.9f, t)));
    }
    for (int i = 1; i <= 16; ++i) {
        float t = i / 16.0f;
        pts.push_back(D2D1::Point2F(cubic(cx, cx - r * 0.85f, cx - r * 0.9f, cx, t),
                                    cubic(cy + r * 0.9f, cy + r * 0.9f, cy - r * 0.05f, cy - r, t)));
    }
    g.fillPolygon(pts, c);
}

// 小番茄（对齐原版 draw_tomato）
static void drawTomatoIcon(Gfx& g, float cx, float cy, float r, float alpha) {
    g.fillEllipse(cx, cy + r * 0.1f, r, r * 0.88f, theme().sem("danger", alpha));
    auto quad = [](float p0, float p1, float p2, float t) {
        float u = 1.0f - t;
        return u * u * p0 + 2 * u * t * p1 + t * t * p2;
    };
    auto addQ = [&](std::vector<D2D1_POINT_2F>& pts, float x0, float y0, float x1, float y1, float x2, float y2, bool skipFirst) {
        for (int i = skipFirst ? 1 : 0; i <= 10; ++i) {
            float t = i / 10.0f;
            pts.push_back(D2D1::Point2F(quad(x0, x1, x2, t), quad(y0, y1, y2, t)));
        }
    };
    std::vector<D2D1_POINT_2F> pts;
    float ax = cx, ay = cy - r * 0.72f;
    pts.push_back(D2D1::Point2F(ax, ay));
    addQ(pts, ax, ay, cx - r * 0.55f, cy - r * 1.15f, cx - r * 0.48f, cy - r * 0.55f, true);
    addQ(pts, cx - r * 0.48f, cy - r * 0.55f, cx, cy - r * 0.65f, cx + r * 0.48f, cy - r * 0.55f, true);
    addQ(pts, cx + r * 0.48f, cy - r * 0.55f, cx + r * 0.55f, cy - r * 1.15f, ax, ay, true);
    g.fillPolygon(pts, theme().sem("ok", alpha));
}

static void drawPlayGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.PLAY（E768）
    g.icon(L"\uE768", cx, cy, (std::max)(9.0f, s * 2.1f), c);
}

static void drawPauseGlyph(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.PAUSE（E769）
    g.icon(L"\uE769", cx, cy, (std::max)(9.0f, s * 2.1f), c);
}

static void drawChevronRight(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.CHEVRON_RIGHT（E76C）
    g.icon(L"\uE76C", cx, cy, (std::max)(8.0f, s * 1.7f), c);
}

static void drawChevronLeft(Gfx& g, float cx, float cy, float s, Color c) {
    // 原版 G.CHEVRON_LEFT（E76B）
    g.icon(L"\uE76B", cx, cy, (std::max)(8.0f, s * 1.7f), c);
}

static void drawClockGlyph(Gfx& g, float cx, float cy, float r, Color c) {
    // 原版 G.CLOCK（E823）
    g.icon(L"\uE823", cx, cy, (std::max)(8.0f, r * 1.6f), c);
}

static void drawRefreshGlyph(Gfx& g, float cx, float cy, float r, Color c) {
    // 原版 G.REFRESH（E72C）
    g.icon(L"\uE72C", cx, cy, (std::max)(9.0f, r * 1.8f), c);
}

int Island::focusCfgInt(const char* key, int def) const {
    if (!cfg_) return def;
    double v = cfg_->root.numOr(key, def);
    return (int)v;
}

bool Island::focusCfgBool(const char* key, bool def) const {
    if (!cfg_) return def;
    return cfg_->root.boolOr(key, def);
}

int Island::focusFocusSecs() const {
    int m = focusCfgInt("focus.focus_min", 25);
    if (m <= 0) m = 25;
    return m * 60;
}

int Island::focusBreakSecs() const {
    int m = focusCfgInt("focus.break_min", 5);
    if (m <= 0) m = 5;
    return m * 60;
}

void Island::focusInit() {
    focusInit_ = true;
    long long now = focusMs();
    focusToday_ = focusDateStr();
    focusWaterMl_ = 0;
    focusPomodoros_ = 0;
    focusLoadDaily();
    focusTotal_ = focusFocusSecs();
    focusRemaining_ = focusTotal_;
    focusPhase_ = 0;
    focusRunning_ = false;
    focusLastWaterMs_ = now;
    focusLastSitMs_ = now;
    focusSitSnoozeMs_ = 0;
    focusDeferredWater_ = false;
    focusDeferredSit_ = false;
    focusLastTickMs_ = now;
    focusLastHealthMs_ = now;
    focusWOnPrev_ = focusCfgBool("health.water_enabled", true);
    focusSOnPrev_ = focusCfgBool("health.sit_enabled", true);
    focusHover_ = -1;
    focusPresetOpen_ = false;
    focusPresetEdit_ = -1;
    focusPresetHoverBtn_ = 0;
    focusPresetBarHot_ = false;
    focusPresetHoverRow_ = focusPresetEditRow_ = -1;
    focusPresetBackHot_ = focusPresetAddHot_ = false;
    if (_wgetenv(L"WISLAND_FOCUS_LIST")) focusPresetOpen_ = true;  // 调试/截图钩子：直接打开番茄钟预设列表
    if (const wchar_t* fe = _wgetenv(L"WISLAND_FOCUS_EDIT")) {  // 调试：直接打开新建/编辑页（new 或序号）
        focusPresetOpen_ = true;
        focusPresetEdit_ = wcscmp(fe, L"new") == 0 ? -2 : _wtoi(fe);
        auto ps = focusPresets();
        if (focusPresetEdit_ >= 0 && focusPresetEdit_ < (int)ps.size()) {
            fpeName_ = ps[focusPresetEdit_].name;
            fpeFocus_ = ps[focusPresetEdit_].focus;
            fpeBreak_ = ps[focusPresetEdit_].brk;
        } else {
            focusPresetEdit_ = -2;
            fpeName_ = L"预设 " + std::to_wstring(ps.size() + 1);
            fpeFocus_ = 25; fpeBreak_ = 5;
        }
    }
}

void Island::focusLoadDaily() {
    wchar_t buf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return;
    std::wstring path = std::wstring(buf) + L"\\Programs\\Wisland\\data\\health.json";
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    js::Value v = js::Value::parse(text);
    if (v.type != js::Value::Type::Obj) return;
    if (v.strOr("date", "") == wToUtf8(focusToday_)) {
        focusWaterMl_ = (int)v.numOr("water_ml", 0);
        focusPomodoros_ = (int)v.numOr("pomodoros", 0);
    }
}

void Island::focusSaveDaily() {
    wchar_t buf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return;
    std::wstring dir = std::wstring(buf) + L"\\Programs\\Wisland\\data";
    CreateDirectoryW((std::wstring(buf) + L"\\Programs\\Wisland").c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    std::string out = "{\"date\": \"" + wToUtf8(focusToday_) + "\", \"water_ml\": " + std::to_string(focusWaterMl_) +
                      ", \"pomodoros\": " + std::to_string(focusPomodoros_) + "}";
    std::wstring path = dir + L"\\health.json";
    std::wstring tmp = dir + L"\\health.tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(out.data(), (std::streamsize)out.size());
    }
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void Island::focusRollover() {
    std::wstring cur = focusDateStr();
    if (cur != focusToday_) {
        focusToday_ = cur;
        focusWaterMl_ = 0;
        focusPomodoros_ = 0;
        focusSaveDaily();
    }
}

void Island::focusStartPhase(int phase) {
    focusPhase_ = phase;
    focusTotal_ = phase == 1 ? focusFocusSecs() : focusBreakSecs();
    focusRemaining_ = focusTotal_;
    focusRunning_ = true;
    focusLastTickMs_ = (ULONGLONG)focusMs();
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::focusToggle() {
    if (focusRunning_) {
        focusRunning_ = false;
        focusLastTickMs_ = (ULONGLONG)focusMs();
        if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
        return;
    }
    if (focusPhase_ == 0) {
        focusStartPhase(1);
    } else {
        focusRunning_ = true;
        focusLastTickMs_ = (ULONGLONG)focusMs();
        if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
    }
}

void Island::focusReset() {
    focusRunning_ = false;
    focusPhase_ = 0;
    focusTotal_ = focusFocusSecs();
    focusRemaining_ = focusTotal_;
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::focusSkip() {
    if (focusPhase_ == 1) focusStartPhase(2);
    else focusStartPhase(1);
}

void Island::focusFlushDeferred() {
    if (focusInQuietTime()) {
        focusDeferredWater_ = focusDeferredSit_ = false;
        return;
    }
    if (focusDeferredWater_) {
        focusDeferredWater_ = false;
        focusFireWater();
    }
    if (focusDeferredSit_) {
        focusDeferredSit_ = false;
        focusFireSit();
    }
}

void Island::focusPomoFinish() {
    int finished = focusPhase_;
    focusRollover();
    bool soundOn = focusCfgBool("focus.sound", true);
    if (soundOn) MessageBeep(MB_OK);
    if (finished == 1) {
        focusPomodoros_++;
        focusSaveDaily();
        // 记录本轮结果（原版 FocusService.last_session），关联待办等用户确认完成
        focusLastSessValid_ = true;
        focusLastSessTodoId_ = focusLinkedTodoId_;
        focusLastSessTodoText_ = focusLinkedTodoText_;
        focusLastSessFocusS_ = focusTotal_;
        focusLastSessTodoDone_ = false;
        focusStartPhase(2);
        // 原版信号顺序：session_finished（3.2s）随后被 pomodoro_alert（5.0s）覆盖
        {
            int mins = (std::max)(1, (int)llround((double)focusTotal_ / 60.0));
            std::wstring sub = L"专注 " + std::to_wstring(mins) + L" 分钟";
            if (!focusLastSessTodoText_.empty()) {
                std::wstring t = focusLastSessTodoText_;
                if (t.size() > 24) t.resize(24);
                sub += L" · 关联待办：" + t;
            }
            Color okc = theme().sem("ok", 1.0f);
            showActivity(0, L"本次专注完成", sub, 3.2, 0.0f, false, &okc, L"\uE916");
        }
        {
            int bm = focusCfgInt("focus.break_min", 5);
            if (bm <= 0) bm = 5;
            Color dc = theme().sem("danger", 1.0f);
            showActivity(0, L"番茄专注完成", L"休息 " + std::to_wstring(bm) + L" 分钟", 5.0, 0.0f, false, &dc, L"\uE916");
        }
        focusFlushDeferred();
    } else {
        focusReset();
        Color okc = theme().sem("ok", 1.0f);
        showActivity(0, L"休息结束", L"可以开始下一轮专注", 5.0, 0.0f, false, &okc, L"\uE916");
    }
}

bool Island::focusInQuietTime() const {
    SYSTEMTIME st;
    GetLocalTime(&st);
    int cur = st.wHour * 60 + st.wMinute;
    int sh = focusCfgInt("health.start_hour", 9) * 60;
    int eh = focusCfgInt("health.end_hour", 22) * 60;
    sh = (std::max)(0, (std::min)(23, sh / 60)) * 60;
    eh = (std::max)(0, (std::min)(23, eh / 60)) * 60;
    if (sh <= eh) {
        if (!(sh <= cur && cur < eh)) return true;
    } else {
        if (eh <= cur && cur < sh) return true;
    }
    if (focusCfgBool("health.lunch_quiet", true)) {
        auto parseHHMM = [&](const char* key, const char* def, int defMin) {
            std::string s = cfg_ ? cfg_->root.strOr(key, def) : std::string(def);
            size_t p = s.find(':');
            if (p == std::string::npos) return defMin;
            int h = atoi(s.substr(0, p).c_str()), m = atoi(s.substr(p + 1).c_str());
            h = (std::max)(0, (std::min)(23, h));
            m = (std::max)(0, (std::min)(59, m));
            return h * 60 + m;
        };
        int ls = parseHHMM("health.lunch_start", "12:00", 12 * 60);
        int le = parseHHMM("health.lunch_end", "13:30", 13 * 60 + 30);
        if (ls <= cur && cur < le) return true;
    }
    return false;
}

void Island::focusFireWater() {
    if (focusCfgBool("focus.sound", true)) MessageBeep(MB_OK);
    focusLastWaterMs_ = (ULONGLONG)focusMs();
    focusDeferredWater_ = false;
    int goal = focusCfgInt("health.water_goal_ml", 2000);
    if (goal <= 0) goal = 2000;
    int cup = focusCfgInt("health.water_cup_ml", 250);
    if (cup <= 0) cup = 250;
    std::wstring sub = L"今日 " + std::to_wstring(focusWaterMl_) + L"/" + std::to_wstring(goal) + L" ml · +" +
                       std::to_wstring(cup) + L"ml";
    Color c = theme().sem("info", 1.0f);
    showActivity(0, L"该喝水啦", sub, 5.5, 0.0f, false, &c, L"\uE823");
}

void Island::focusFireSit() {
    if (focusCfgBool("focus.sound", true)) MessageBeep(MB_OK);
    focusLastSitMs_ = (ULONGLONG)focusMs();
    focusDeferredSit_ = false;
    int mins = focusCfgInt("health.sit_interval_min", 60);
    if (mins <= 0) mins = 60;
    std::wstring sub = L"已连续坐 " + std::to_wstring(mins) + L" 分钟，起身活动一下";
    Color c = theme().sem("warn", 1.0f);
    showActivity(0, L"久坐提醒", sub, 5.5, 0.0f, false, &c, L"\uE823");
}

void Island::focusHealthTick() {
    bool wOn = focusCfgBool("health.water_enabled", true);
    bool sOn = focusCfgBool("health.sit_enabled", true);
    if (!wOn && !sOn) {
        focusSitSnoozeMs_ = 0;
        focusDeferredSit_ = false;
        focusDeferredWater_ = false;
        return;
    }
    focusRollover();
    ULONGLONG now = (ULONGLONG)focusMs();
    if (!sOn) {
        focusLastSitMs_ = now;
        focusSitSnoozeMs_ = 0;
        focusDeferredSit_ = false;
    }
    if (!wOn) focusDeferredWater_ = false;
    if (focusInQuietTime()) return;
    bool focusing = focusRunning_ && focusPhase_ == 1;
    if (wOn) {
        int goal = focusCfgInt("health.water_goal_ml", 2000);
        if (goal <= 0) goal = 2000;
        int ivMin = focusCfgInt("health.water_interval_min", 45);
        if (ivMin <= 0) ivMin = 45;
        if (ivMin < 1) ivMin = 1;
        ULONGLONG iv = (ULONGLONG)ivMin * 60000ULL;
        if (focusWaterMl_ < goal && now - focusLastWaterMs_ >= iv) {
            if (focusing) focusDeferredWater_ = true;
            else focusFireWater();
        }
    }
    if (sOn && now >= focusSitSnoozeMs_) {
        int ivMin = focusCfgInt("health.sit_interval_min", 60);
        if (ivMin <= 0) ivMin = 60;
        if (ivMin < 1) ivMin = 1;
        ULONGLONG iv = (ULONGLONG)ivMin * 60000ULL;
        if (now - focusLastSitMs_ >= iv) {
            if (focusing) focusDeferredSit_ = true;
            else focusFireSit();
        }
    }
}

void Island::focusDrinkWater() {
    focusRollover();
    int cup = focusCfgInt("health.water_cup_ml", 250);
    if (cup <= 0) cup = 250;
    focusWaterMl_ += (std::max)(10, cup);
    focusLastWaterMs_ = (ULONGLONG)focusMs();
    focusDeferredWater_ = false;
    focusSaveDaily();
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::focusStandUp() {
    focusLastSitMs_ = (ULONGLONG)focusMs();
    focusSitSnoozeMs_ = 0;
    focusDeferredSit_ = false;
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::focusSnoozeSit(int minutes) {
    focusSitSnoozeMs_ = (ULONGLONG)focusMs() + (ULONGLONG)(std::max)(1, minutes) * 60000ULL;
    focusDeferredSit_ = false;
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::focusTick() {
    if (!focusInit_) focusInit();
    ULONGLONG now = (ULONGLONG)focusMs();
    bool changed = false;
    bool wOn = focusCfgBool("health.water_enabled", true);
    bool sOn = focusCfgBool("health.sit_enabled", true);
    if (wOn != focusWOnPrev_ || sOn != focusSOnPrev_) {
        // 对齐 refresh_health：关掉或重新打开都从当前时刻起算，避免一开就弹提醒
        if (!wOn || !focusWOnPrev_) {
            focusLastWaterMs_ = now;
            focusDeferredWater_ = false;
        }
        if (!sOn || !focusSOnPrev_) {
            focusLastSitMs_ = now;
            focusSitSnoozeMs_ = 0;
            focusDeferredSit_ = false;
        }
        focusWOnPrev_ = wOn;
        focusSOnPrev_ = sOn;
        changed = true;
    }
    if (focusRunning_ && focusPhase_ != 0) {
        if (now - focusLastTickMs_ >= 1000) {
            int d = (int)((now - focusLastTickMs_) / 1000);
            focusLastTickMs_ += (ULONGLONG)d * 1000ULL;
            focusRemaining_ = (std::max)(0, focusRemaining_ - d);
            changed = true;
            if (focusRemaining_ <= 0) {
                focusPomoFinish();
                // 阶段切换后计时基准重置
            }
        }
    } else {
        focusLastTickMs_ = now;
        if (focusPhase_ == 0) {
            int want = focusFocusSecs();
            if (focusTotal_ != want) {
                focusTotal_ = want;
                focusRemaining_ = want;
                changed = true;
            }
        }
    }
    if (now - focusLastHealthMs_ >= 15000) {
        focusLastHealthMs_ = now;
        focusHealthTick();
        changed = true;
    }
    if (changed && t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

Island::FocusLayout Island::focusLayout(Box b) {
    FocusLayout L;
    L.x0 = b.x + 12.0f;
    L.top = b.y + 54.0f;
    L.h = 252.0f;
    L.pomoX = L.x0;
    L.pomoW = 226.0f;
    // 原版左卡纵向布局：圆环 124 + 按钮 30 + 计数 16 + 关联待办按钮 24 + 预设条 30（间距 6，上下留白 10）
    L.ringCx = L.pomoX + L.pomoW * 0.5f;
    L.ringCy = L.top + 64.0f;
    L.ringR = 54.0f;
    L.btnY = L.top + 124.0f;
    const wchar_t* tl = focusRunning_ ? L"暂停" : (focusPhase_ == 0 ? L"开始专注" : L"继续");
    L.btnToggleW = gfx_.textWidth(tl, 12.5f, 500) + 26.0f + 20.0f;
    float rowW = L.btnToggleW + 6.0f + 30.0f + 6.0f + 30.0f;
    L.btnToggleX = L.ringCx - rowW * 0.5f;
    L.btnResetX = L.btnToggleX + L.btnToggleW + 6.0f;
    L.btnSkipX = L.btnResetX + 30.0f + 6.0f;
    L.countY = L.top + 160.0f;
    L.doneH = 24.0f;
    L.doneY = L.top + 180.0f;
    L.doneW = (std::min)(202.0f, gfx_.textWidth(focusDoneTodoLabel(), 12.5f, 500) + 26.0f + 20.0f);
    L.doneX = L.pomoX + (L.pomoW - L.doneW) * 0.5f;
    L.presetX = L.pomoX + 12.0f;
    L.presetW = L.pomoW - 24.0f;
    L.presetH = 30.0f;
    L.presetY = L.top + L.h - 10.0f - L.presetH;
    L.rightX = L.x0 + 226.0f + 10.0f;
    L.rightW = (b.x + b.w - 12.0f) - L.rightX;
    L.waterY = L.top;
    L.waterH = (L.h - 8.0f) * 0.5f;
    L.sitY = L.waterY + L.waterH + 8.0f;
    L.sitH = L.waterH;
    int cup = focusCfgInt("health.water_cup_ml", 250);
    if (cup <= 0) cup = 250;
    wchar_t wb[48];
    swprintf(wb, 48, L"+%d ml 喝一杯", cup);
    L.wBtnW = gfx_.textWidth(wb, 12.5f, 500) + 26.0f;
    L.wBtnX = L.rightX + L.rightW - 14.0f - L.wBtnW;
    float wExtra = (std::max)(0.0f, L.waterH - 88.0f);
    L.wBtnY = L.waterY + 50.0f + wExtra * 0.75f;
    float sExtra = (std::max)(0.0f, L.sitH - 88.0f);
    L.sBtnY = L.sitY + 50.0f + sExtra * 0.75f;
    L.sStandW = gfx_.textWidth(L"起身了", 12.5f, 500) + 26.0f + 20.0f;
    L.sSnoozeW = gfx_.textWidth(L"延后 10 分", 12.5f, 500) + 26.0f;
    L.sStandX = L.rightX + L.rightW - 14.0f - L.sStandW;
    L.sSnoozeX = L.sStandX - 6.0f - L.sSnoozeW;
    return L;
}

// 原版 G.SLIDERS（滑杆图标）：三条横线 + 小旋钮
static void drawSlidersGlyphF(Gfx& g, float cx, float cy, float s, Color c) {
    const float hs = s * 0.62f;
    for (int i = -1; i <= 1; ++i) {
        float y = cy + (float)i * hs;
        std::vector<D2D1_POINT_2F> pts = {{cx - s, y}, {cx + s, y}};
        g.polyline(pts, 1.25f, c);
    }
    g.fillCircle(cx + s * 0.34f, cy - hs, 1.75f, c);
    g.fillCircle(cx - s * 0.30f, cy, 1.75f, c);
    g.fillCircle(cx + s * 0.12f, cy + hs, 1.75f, c);
}

static void drawChevronLeftG(Gfx& g, float cx, float cy, float s, Color c) {
    std::vector<D2D1_POINT_2F> pts = {{cx + s * 0.55f, cy - s}, {cx - s * 0.45f, cy}, {cx + s * 0.55f, cy + s}};
    g.polyline(pts, 1.6f, c);
}

std::vector<Island::FocusPreset> Island::focusPresets() const {
    std::vector<FocusPreset> out;
    if (cfg_) {
        const js::Value* arr = cfg_->root.path("focus.presets");
        if (arr && arr->type == js::Value::Type::Arr) {
            for (const auto& it : arr->arr) {
                if (it.type != js::Value::Type::Obj) continue;
                FocusPreset p;
                std::string nm = it.strOr("name", "");
                p.name = nm.empty() ? utf8toW("预设 " + std::to_string(out.size() + 1)) : utf8toW(nm);
                int f = (int)it.numOr("focus", 25), b = (int)it.numOr("break", 5);
                p.focus = (std::max)(1, (std::min)(180, f));
                p.brk = (std::max)(1, (std::min)(60, b));
                out.push_back(p);
                if (out.size() >= 6) break;
            }
        }
    }
    if (out.empty()) {
        out.push_back({L"标准番茄", 25, 5});
        out.push_back({L"深度工作", 50, 10});
        out.push_back({L"短休息", 15, 3});
        out.push_back({L"长专注", 45, 15});
    }
    return out;
}

int Island::focusActivePreset() const {
    auto ps = focusPresets();
    int a = cfg_ ? (int)cfg_->root.numOr("focus.active_preset", 0) : 0;
    return (std::max)(0, (std::min)((int)ps.size() - 1, a));
}

void Island::focusSelectPreset(int idx) {
    auto ps = focusPresets();
    if (ps.empty()) return;
    idx = (std::max)(0, (std::min)((int)ps.size() - 1, idx));
    if (cfg_) {
        cfg_->root.set("focus.active_preset", js::Value::number(idx));
        cfg_->root.set("focus.focus_min", js::Value::number(ps[idx].focus));
        cfg_->root.set("focus.break_min", js::Value::number(ps[idx].brk));
        cfg_->save();
    }
    if (focusPhase_ == 0 && !focusRunning_) {
        focusTotal_ = focusFocusSecs();
        focusRemaining_ = focusTotal_;
    }
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::focusCyclePreset(int delta) {
    int n = (int)focusPresets().size();
    if (n <= 1) return;
    focusSelectPreset((focusActivePreset() + delta % n + n) % n);
}

void Island::drawFocusPresetList(float alpha, Box b) {
    auto ps = focusPresets();
    int ai = focusActivePreset();
    Color t1 = theme().text(alpha), t3 = theme().text3(alpha);
    const float x0 = b.x + 12.0f, w = b.w - 24.0f;
    const float y0 = b.y + 54.0f;
    const float x1 = x0 + w;
    // 头部：返回 + 标题
    drawIconButtonBg(gfx_, x0 + 14.0f, y0 + 14.0f, alpha, focusPresetBackHot_);
    drawChevronLeftG(gfx_, x0 + 14.0f, y0 + 14.0f, 5.0f, theme().text(0.9f * alpha));
    gfx_.text(L"番茄钟预设", x0 + 32.0f, y0, w - 32.0f, 28.0f, 14.5f, 600, t1, 0, 1);
    // 底部：添加按钮 + 说明
    const float addY = y0 + 372.0f - 10.0f - 30.0f;
    const bool canAdd = ps.size() < 6;
    const std::wstring addLabel = canAdd ? L"添加新预设" : L"已达最多 6 组";
    const float addW = gfx_.textWidth(addLabel, 12.5f, 500) + 26.0f + 20.0f;
    gfx_.text(L"点击预设即可切换，右侧按钮可编辑", x0, addY - 5.0f - 16.0f, w, 16.0f, 10.5f, 400, t3, 0, 1);
    {
        Color bg = (focusPresetAddHot_ && canAdd) ? theme().hover_c(alpha) : theme().card((canAdd ? 1.0f : 0.5f) * alpha);
        gfx_.fillRounded(x0, addY, addW, 30.0f, 15.0f, bg);
        Color fg = theme().text((canAdd ? 0.95f : 0.38f) * alpha);
        drawPlusGlyph(gfx_, x0 + 13.0f + 5.0f, addY + 15.0f, 4.2f, fg);
        gfx_.text(addLabel, x0 + 13.0f + 16.0f, addY, addW - 26.0f - 16.0f, 30.0f, 12.5f, 500, fg, 0, 1);
    }
    // 预设列表行
    const float rowsY = y0 + 28.0f + 5.0f;
    const float hintTop = addY - 5.0f - 16.0f;
    for (size_t i = 0; i < ps.size(); ++i) {
        float y = rowsY + (float)i * 44.0f;
        if (y + 42.0f > hintTop - 4.0f) break;
        int idx = (int)i;
        if (idx == focusPresetHoverRow_) gfx_.fillRounded(x0, y + 1.0f, w, 40.0f, 11.0f, theme().hover_c(alpha));
        drawClockGlyph(gfx_, x0 + 22.0f, y + 21.0f, 6.6f, theme().text(0.88f * alpha));
        const float rightPad = 34.0f;
        float tw = 0.0f;
        if (idx == ai) tw = gfx_.textWidth(L"使用中", 10.5f, 500) + 16.0f;
        const float nx = x0 + 42.0f;
        const float nw = (std::max)(30.0f, w - 42.0f - rightPad - tw - 6.0f);
        gfx_.text(wbElideRight(gfx_, ps[i].name, 12.5f, 600, nw), nx, y + 4.0f, nw, 18.0f, 12.5f, 600, theme().text(0.96f * alpha), 0, 1);
        wchar_t sb[64];
        swprintf(sb, 64, L"专注 %d 分钟 · 休息 %d 分钟", ps[i].focus, ps[i].brk);
        gfx_.text(sb, nx, y + 21.0f, nw, 16.0f, 10.5f, 400, theme().text(0.62f * alpha), 0, 1);
        if (idx == ai)
            gfx_.text(L"使用中", x1 - rightPad - tw, y, tw, 42.0f, 10.5f, 500, theme().text(0.75f * alpha), 2, 1);
        if (idx == focusPresetEditRow_)
            gfx_.fillRounded(x1 - 30.0f, y + 8.0f, 26.0f, 26.0f, 13.0f, theme().hover_c(alpha));
        drawSlidersGlyphF(gfx_, x1 - 17.0f, y + 21.0f, 8.0f, theme().text((idx == focusPresetEditRow_ ? 0.72f : 0.48f) * alpha));
    }
}

// ---- 番茄钟预设编辑页（对齐原版 focus.py PresetEditView / MiniStepper / LineEdit）----
struct FpeLayout {
    float x0 = 0, y0 = 0, w = 0;
    float hdrY = 0;
    float formX = 0, formY = 0, formW = 0, formH = 150.0f;
    float fieldX = 0, fieldY = 0, fieldW = 0, fieldH = 32.0f;
    float row1Y = 0, row2Y = 0;
    float stepX = 0, stepW = 126.0f, stepH = 30.0f;
    float btnY = 0, delX = 0, delW = 76.0f, saveX = 0, saveW = 82.0f;
};
static FpeLayout fpeLayout(float bx, float by, float bw) {
    FpeLayout l;
    l.x0 = bx + 12.0f;
    l.w = bw - 24.0f;
    l.y0 = by + 54.0f;
    l.hdrY = l.y0;
    l.formX = l.x0;
    l.formW = l.w;
    l.formY = l.hdrY + 28.0f + 8.0f;
    l.fieldX = l.formX + 12.0f;
    l.fieldW = l.formW - 24.0f;
    l.fieldY = l.formY + 10.0f + 16.0f + 7.0f;
    l.row1Y = l.fieldY + l.fieldH + 7.0f;
    l.row2Y = l.row1Y + l.stepH + 7.0f;
    l.stepX = l.formX + l.formW - 12.0f - l.stepW;
    l.btnY = l.formY + l.formH + 8.0f;
    l.delX = l.x0;
    l.saveX = l.x0 + l.w - l.saveW;
    return l;
}

void Island::focusPresetEndNameFocus() {
    if (!fpeNameFocus_) return;
    fpeNameFocus_ = false;
    if (hwnd_) releaseFocus();
}

void Island::focusPresetBeginEdit(int idx) {
    auto ps = focusPresets();
    focusPresetEndNameFocus();
    if (idx >= 0 && idx < (int)ps.size()) {
        focusPresetEdit_ = idx;
        fpeName_ = ps[idx].name;
        fpeFocus_ = ps[idx].focus;
        fpeBreak_ = ps[idx].brk;
    } else {
        focusPresetEdit_ = -2;
        fpeName_ = L"预设 " + std::to_wstring(ps.size() + 1);
        fpeFocus_ = 25;
        fpeBreak_ = 5;
    }
    focusPresetHoverBtn_ = 0;
    focusPresetOpen_ = true;
    focusPresetHoverRow_ = focusPresetEditRow_ = -1;
    focusPresetBackHot_ = focusPresetAddHot_ = false;
    geomDirty_ = true;
}

void Island::focusSavePresetsToCfg(const std::vector<FocusPreset>& out, int active) {
    if (out.empty()) return;
    active = (std::max)(0, (std::min)((int)out.size() - 1, active));
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    for (const auto& p : out) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("name", js::Value::string(wToUtf8(p.name)));
        o.set("focus", js::Value::number(p.focus));
        o.set("break", js::Value::number(p.brk));
        arr.arr.push_back(o);
    }
    if (cfg_) {
        cfg_->root.set("focus.presets", arr);
        cfg_->root.set("focus.active_preset", js::Value::number(active));
        cfg_->root.set("focus.focus_min", js::Value::number(out[active].focus));
        cfg_->root.set("focus.break_min", js::Value::number(out[active].brk));
        cfg_->save();
    }
    if (focusPhase_ == 0 && !focusRunning_) {
        focusTotal_ = focusFocusSecs();
        focusRemaining_ = focusTotal_;
    }
    geomDirty_ = true;
}

void Island::focusPresetSave() {
    auto ps = focusPresets();
    std::wstring nm = fpeName_;
    size_t a = nm.find_first_not_of(L" \t");
    size_t b = nm.find_last_not_of(L" \t");
    nm = (a == std::wstring::npos) ? L"" : nm.substr(a, b - a + 1);
    const bool isNew = focusPresetEdit_ < 0;
    if (nm.empty()) {
        nm = isNew ? (L"预设 " + std::to_wstring(ps.size() + 1))
                   : (L"预设 " + std::to_wstring(focusPresetEdit_ + 1));
    }
    if (nm.size() > 12) nm.resize(12);
    FocusPreset item;
    item.name = nm;
    item.focus = (std::max)(1, (std::min)(180, fpeFocus_));
    item.brk = (std::max)(1, (std::min)(60, fpeBreak_));
    auto out = ps;
    int active = focusActivePreset();
    if (focusPresetEdit_ >= 0 && focusPresetEdit_ < (int)out.size()) {
        out[focusPresetEdit_] = item;
    } else {
        if ((int)out.size() >= 6) out.resize(5);
        out.push_back(item);
        if (out.size() == 1) active = 0;
    }
    focusSavePresetsToCfg(out, active);
    focusPresetEndNameFocus();
    focusPresetEdit_ = -1;
    focusPresetHoverBtn_ = 0;
    if (t_ > 0.5) paint();
}

void Island::focusPresetDelete() {
    auto ps = focusPresets();
    if (focusPresetEdit_ < 0 || focusPresetEdit_ >= (int)ps.size()) return;
    ps.erase(ps.begin() + focusPresetEdit_);
    int active = focusActivePreset();
    if (active >= (int)ps.size()) active = (std::max)(0, (int)ps.size() - 1);
    else if (active > focusPresetEdit_) --active;
    if (ps.empty()) {
        // 原版 normalize_presets：空列表回落到默认 4 组
        ps = {{L"标准番茄", 25, 5}, {L"深度工作", 50, 10}, {L"短休息", 15, 3}, {L"长专注", 45, 15}};
        active = 0;
    }
    focusSavePresetsToCfg(ps, active);
    focusPresetEndNameFocus();
    focusPresetEdit_ = -1;
    focusPresetHoverBtn_ = 0;
    if (t_ > 0.5) paint();
}

static void drawMiniStepper(Gfx& g, float x, float y, float w, float h, int val, int lo, int hi,
                            const wchar_t* suffix, int hoverBtn, int idMinus, int idPlus, float alpha) {
    auto& th = theme();
    g.fillRounded(x, y, w, h, 10.0f, th.track_c(alpha));
    g.strokeRounded(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 10.0f, 1.0f, th.text(0.18f * alpha));
    const bool canMinus = val > lo, canPlus = val < hi;
    const float mw = 26.0f, mh = h - 4.0f;
    const float rx[2] = {x + 2.0f, x + w - 28.0f};
    const int hoverIds[2] = {idMinus, idPlus};
    const bool cans[2] = {canMinus, canPlus};
    const wchar_t* glyphs[2] = {L"\uE738", L"\uE710"};
    for (int i = 0; i < 2; ++i) {
        if (hoverBtn == hoverIds[i] && cans[i])
            g.fillRounded(rx[i], y + 2.0f, mw, mh, 8.0f, th.hover_c(alpha));
        g.icon(glyphs[i], rx[i] + mw / 2.0f, y + h / 2.0f, 11.0f, th.text((cans[i] ? 0.85f : 0.28f) * alpha));
    }
    wchar_t tb[32];
    swprintf(tb, 32, L"%d %s", val, suffix);
    g.text(tb, x + 26.0f, y, w - 52.0f, h, 12.0f, 600, th.text(0.95f * alpha), 1, 1);
}

void Island::drawFocusPresetEdit(float alpha, Box b) {
    FpeLayout L = fpeLayout(b.x, b.y, b.w);
    Color t1 = theme().text(alpha), t3 = theme().text3(alpha);
    const bool isNew = focusPresetEdit_ < 0;
    // 头部：返回 + 标题
    drawIconButtonBg(gfx_, L.x0 + 14.0f, L.hdrY + 14.0f, alpha, focusPresetHoverBtn_ == 1);
    drawChevronLeftG(gfx_, L.x0 + 14.0f, L.hdrY + 14.0f, 5.0f, theme().text(0.9f * alpha));
    gfx_.text(isNew ? L"新建预设" : L"编辑预设", L.x0 + 32.0f, L.hdrY, L.w - 32.0f, 28.0f, 14.5f, 600, t1, 0, 1);
    // 表单卡片
    gfx_.fillRounded(L.formX, L.formY, L.formW, L.formH, ui::kCardR, theme().card(alpha));
    gfx_.text(L"名称", L.fieldX, L.formY + 10.0f, L.fieldW, 16.0f, 10.5f, 400, t3, 0, 1);
    // 名称输入框（LineEdit：圆角 16、高 32、内边距 14）
    gfx_.fillRounded(L.fieldX, L.fieldY, L.fieldW, L.fieldH, 16.0f, theme().card(alpha * 1.6f));
    if (fpeNameFocus_)
        gfx_.strokeRounded(L.fieldX + 0.5f, L.fieldY + 0.5f, L.fieldW - 1.0f, L.fieldH - 1.0f, 16.0f, 1.0f,
                           theme().on_color(0.75f * alpha));
    {
        float tw = gfx_.textWidth(fpeName_, 13.0f, 400);
        float avail = L.fieldW - 28.0f;
        std::wstring shown = fpeName_;
        if (tw > avail) {
            while (shown.size() > 1 && gfx_.textWidth(shown, 13.0f, 400) > avail - 10.0f) shown.erase(shown.begin());
        }
        gfx_.text(shown, L.fieldX + 14.0f, L.fieldY, L.fieldW - 28.0f, L.fieldH, 13.0f, 400, t1, 0, 1);
        if (fpeNameFocus_ && ((GetTickCount64() / 530) % 2) == 0) {
            float cw = gfx_.textWidth(shown, 13.0f, 400);
            float cx = L.fieldX + 14.0f + (cw > avail ? avail - 2.0f : cw + 1.0f);
            gfx_.fillRect(cx, L.fieldY + 8.0f, 1.5f, 16.0f, theme().on_color(0.9f * alpha));
        }
    }
    // 专注时长 / 休息时长
    gfx_.text(L"专注时长", L.fieldX, L.row1Y, 160.0f, L.stepH, 12.0f, 400, t1, 0, 1);
    drawMiniStepper(gfx_, L.stepX, L.row1Y, L.stepW, L.stepH, fpeFocus_, 1, 180, L"分钟", focusPresetHoverBtn_, 4, 5, alpha);
    gfx_.text(L"休息时长", L.fieldX, L.row2Y, 160.0f, L.stepH, 12.0f, 400, t1, 0, 1);
    drawMiniStepper(gfx_, L.stepX, L.row2Y, L.stepW, L.stepH, fpeBreak_, 1, 60, L"分钟", focusPresetHoverBtn_, 6, 7, alpha);
    // 底部按钮：删除（仅编辑已有预设时可见） + 保存主按钮
    if (!isNew) {
        bool hv = focusPresetHoverBtn_ == 2;
        gfx_.fillRounded(L.delX, L.btnY, L.delW, 30.0f, 15.0f, hv ? theme().hover_c(alpha) : theme().card(alpha * 1.6f));
        gfx_.icon(L"\uE74D", L.delX + 19.0f, L.btnY + 15.0f, 12.0f, theme().text(0.92f * alpha));
        gfx_.text(L"删除", L.delX + 31.0f, L.btnY, L.delW - 37.0f, 30.0f, 12.5f, 500, theme().text(0.92f * alpha), 0, 1);
    }
    {
        gfx_.fillRounded(L.saveX, L.btnY, L.saveW, 30.0f, 15.0f, theme().fill_c(alpha));
        Color fg = rgba(0x141418, alpha);
        gfx_.icon(L"\uE73E", L.saveX + 19.0f, L.btnY + 15.0f, 12.0f, fg);
        gfx_.text(L"保存", L.saveX + 31.0f, L.btnY, L.saveW - 37.0f, 30.0f, 12.5f, 500, fg, 0, 1);
    }
}

void Island::drawFocus(float alpha) {
    Box b = islandBox();
    if (focusPresetOpen_) {
        if (focusPresetEdit_ != -1) drawFocusPresetEdit(alpha, b);
        else drawFocusPresetList(alpha, b);
        return;
    }
    FocusLayout L = focusLayout(b);
    Color t1 = theme().text(alpha), t3 = theme().text3(alpha);
    ULONGLONG nowMs = (ULONGLONG)focusMs();

    // ---- 左：番茄钟卡片 ----
    gfx_.fillRounded(L.pomoX, L.top, L.pomoW, L.h, ui::kCardR, theme().card(alpha));
    gfx_.strokeCircle(L.ringCx, L.ringCy, L.ringR, 6.0f, theme().track_c(alpha));
    float frac = 0.0f;
    if (focusPhase_ != 0) frac = 1.0f - (float)focusRemaining_ / (float)(std::max)(1, focusTotal_);
    frac = clampf(frac, 0.0f, 1.0f);
    if (frac > 0.001f) {
        Color col = focusPhase_ == 1 ? theme().sem("danger", alpha) : theme().sem("ok", alpha);
        gfx_.ring(L.ringCx, L.ringCy, L.ringR, 6.0f, frac, col);
        const float kPi = 3.14159265f;
        float a0 = -kPi / 2.0f, a1 = a0 + frac * 2.0f * kPi;
        gfx_.fillCircle(L.ringCx + L.ringR * std::cos(a0), L.ringCy + L.ringR * std::sin(a0), 3.0f, col);
        if (frac < 0.999f)
            gfx_.fillCircle(L.ringCx + L.ringR * std::cos(a1), L.ringCy + L.ringR * std::sin(a1), 3.0f, col);
    }
    drawTomatoIcon(gfx_, L.ringCx, L.ringCy - 26.0f, 7.5f, alpha);
    int sec = (std::max)(0, focusRemaining_);
    {
        wchar_t tb[16];
        swprintf(tb, 16, L"%02d:%02d", sec / 60, sec % 60);
        gfx_.text(tb, L.ringCx - 62.0f, L.ringCy - 10.0f, 124.0f, 28.0f, 22.0f, 700, t1, 1, 1);
    }
    {
        const wchar_t* st;
        if (focusPhase_ == 1) st = focusRunning_ ? L"专注中" : L"专注暂停";
        else if (focusPhase_ == 2) st = focusRunning_ ? L"休息中" : L"休息暂停";
        else st = L"准备专注";
        gfx_.text(st, L.ringCx - 62.0f, L.ringCy + 20.0f, 124.0f, 16.0f, 11.0f, 500, t3, 1, 1);
    }
    // 按钮行：主按钮 + 重置 + 切换阶段
    {
        const float by = L.btnY, bh = 30.0f, bcy = by + 15.0f;
        gfx_.fillRounded(L.btnToggleX, by, L.btnToggleW, bh, 15.0f, theme().fill_c(alpha));
        Color fg = rgba(0x141418, alpha);
        float gx = L.btnToggleX + 13.0f + 6.0f;
        if (focusRunning_) drawPauseGlyph(gfx_, gx, bcy, 4.6f, fg);
        else drawPlayGlyph(gfx_, gx, bcy, 4.8f, fg);
        gfx_.text(focusRunning_ ? L"暂停" : (focusPhase_ == 0 ? L"开始专注" : L"继续"), L.btnToggleX + 13.0f + 20.0f, by,
                  L.btnToggleW - 26.0f - 20.0f, bh, 12.5f, 500, fg, 0, 1);
        // 重置
        drawIconButtonBg(gfx_, L.btnResetX + 15.0f, bcy, alpha, focusHover_ == 1);
        drawRefreshGlyph(gfx_, L.btnResetX + 15.0f, bcy, 4.6f, theme().text(0.9f * alpha));
        // 切换专注/休息
        drawIconButtonBg(gfx_, L.btnSkipX + 15.0f, bcy, alpha, focusHover_ == 2);
        {
            // 原版 G.NEXT：向右箭头 + 竖杠（下一阶段）
            Color sc = theme().text(0.9f * alpha);
            gfx_.icon(L"\uE893", L.btnSkipX + 12.2f, bcy, 11.0f, sc);
            std::vector<D2D1_POINT_2F> bar = {{L.btnSkipX + 15.0f + 4.6f, bcy - 4.6f}, {L.btnSkipX + 15.0f + 4.6f, bcy + 4.6f}};
            gfx_.polyline(bar, 1.5f, sc);
        }
        // 今日完成 + 上次专注 + 关联待办（对齐原版 FocusPage.set_data 计数文本）
        {
            std::wstring ct = L"今日已完成 " + std::to_wstring(focusPomodoros_) + L" 个番茄";
            if (focusLastSessValid_ && focusLastSessFocusS_ > 0) {
                int mins = (std::max)(1, (int)llround((double)focusLastSessFocusS_ / 60.0));
                ct += L" · 上次专注 " + std::to_wstring(mins) + L" 分钟";
            }
            if (!focusLinkedTodoText_.empty()) {
                std::wstring t = focusLinkedTodoText_;
                if (t.size() > 12) t.resize(12);
                ct += L" · 待办：" + t;
            }
            gfx_.text(wbElideRight(gfx_, ct, 11.5f, 400, L.pomoW - 8.0f), L.pomoX + 4.0f, L.countY, L.pomoW - 8.0f,
                      16.0f, 11.5f, 400, t3, 1, 0);
        }
        // 标记关联待办完成（原版 btn_done_todo，仅关联待办且本轮结果未标记时显示）
        if (focusDoneTodoVisible()) {
            std::wstring label = focusDoneTodoLabel();
            bool hov = (focusHover_ == 6);
            Color bg = hov ? theme().hover_c(alpha) : theme().card(alpha * 1.6f);
            gfx_.fillRounded(L.doneX, L.doneY, L.doneW, L.doneH, 12.0f, bg);
            Color fg = theme().text(0.94f * alpha);
            gfx_.icon(L"\uE73E", L.doneX + 17.0f, L.doneY + L.doneH * 0.5f, 10.5f, fg);
            gfx_.text(wbElideRight(gfx_, label, 12.5f, 500, L.doneW - 30.0f - 12.0f), L.doneX + 28.0f, L.doneY,
                      L.doneW - 30.0f - 12.0f, L.doneH, 12.5f, 500, fg, 0, 1);
        }
    }
    // 预设入口条（原版 PresetBar）：滑杆图标 + 预设名 + 专注/休息时长 + 右箭头
    {
        auto ps = focusPresets();
        int ai = focusActivePreset();
        std::wstring nm = L"未设置预设", tt;
        if (!ps.empty()) {
            nm = ps[ai].name;
            tt = std::to_wstring(ps[ai].focus) + L"/" + std::to_wstring(ps[ai].brk);
        }
        Color bg = focusPresetBarHot_ ? theme().hover_c(alpha) : theme().card(alpha * 1.6f);
        gfx_.fillRounded(L.presetX, L.presetY, L.presetW, L.presetH, ui::kPillR, bg);
        drawSlidersGlyphF(gfx_, L.presetX + 18.0f, L.presetY + L.presetH * 0.5f, 7.5f, theme().text(0.88f * alpha));
        float tw = tt.empty() ? 0.0f : gfx_.textWidth(tt, 11.0f, 600);
        drawChevronRight(gfx_, L.presetX + L.presetW - 13.0f, L.presetY + L.presetH * 0.5f, 4.2f, theme().text(0.58f * alpha));
        const float nx = L.presetX + 30.0f;
        const float nw = (std::max)(10.0f, L.presetW - 30.0f - tw - 36.0f);
        gfx_.text(wbElideRight(gfx_, nm, 11.5f, 500, nw), nx, L.presetY, nw, L.presetH, 11.5f, 500,
                  theme().text(0.95f * alpha), 0, 1);
        if (!tt.empty())
            gfx_.text(tt, L.presetX + L.presetW - 26.0f - tw, L.presetY, tw, L.presetH, 11.0f, 600,
                      theme().text(0.65f * alpha), 2, 1);
    }

    // ---- 右上：喝水提醒卡片 ----
    {
        const float wy = L.waterY, wh = L.waterH;
        gfx_.fillRounded(L.rightX, wy, L.rightW, wh, ui::kCardR, theme().card(alpha));
        float extra = (std::max)(0.0f, wh - 88.0f);
        float row1H = 20.0f + extra * 0.5f, row3H = 28.0f + extra * 0.5f;
        float cy1 = wy + 10.0f + row1H * 0.5f;
        float barY = wy + 10.0f + row1H + 7.0f;
        float row3C = barY + 6.0f + 7.0f + row3H * 0.5f;
        float ix = L.rightX + 14.0f;
        drawDropShape(gfx_, ix + 10.0f, cy1, 7.5f, theme().sem("info", alpha));
        gfx_.text(L"喝水提醒", ix + 26.0f, cy1 - 10.0f, 120.0f, 20.0f, 13.5f, 600, t1, 0, 1);
        int wml = focusWaterMl_;
        int wgoal = focusCfgInt("health.water_goal_ml", 2000);
        if (wgoal <= 0) wgoal = 2000;
        {
            wchar_t vb[48];
            swprintf(vb, 48, L"%d / %d ml", wml, wgoal);
            gfx_.text(vb, ix, cy1 - 10.0f, L.rightW - 28.0f, 20.0f, 14.0f, 600, t1, 2, 1);
        }
        float bw = L.rightW - 28.0f;
        gfx_.fillRounded(ix, barY, bw, 6.0f, 3.0f, theme().track_c(alpha));
        float wfrac = clampf((float)wml / (float)wgoal, 0.0f, 1.0f);
        if (wfrac > 0.01f)
            gfx_.fillRounded(ix, barY, (std::max)(6.0f, bw * wfrac), 6.0f, 3.0f, theme().sem("info", alpha));
        bool wOn = focusCfgBool("health.water_enabled", true);
        int cup = focusCfgInt("health.water_cup_ml", 250);
        if (cup <= 0) cup = 250;
        {
            wchar_t bt[48];
            swprintf(bt, 48, L"+%d ml 喝一杯", cup);
            bool hov = (focusHover_ == 3) && wOn;
            Color bg = theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
            gfx_.fillRounded(L.wBtnX, L.wBtnY, L.wBtnW, 28.0f, 14.0f, bg);
            gfx_.text(bt, L.wBtnX, L.wBtnY, L.wBtnW, 28.0f, 12.5f, 500, theme().text((wOn ? 0.92f : 0.32f) * alpha), 1, 1);
        }
        std::wstring sub;
        if (!wOn) sub = L"喝水提醒已关闭";
        else if (wml >= wgoal) sub = L"今日饮水目标已达成";
        else {
            int ivMin = focusCfgInt("health.water_interval_min", 45);
            if (ivMin <= 0) ivMin = 45;
            if (ivMin < 5) ivMin = 5;
            ULONGLONG iv = (ULONGLONG)ivMin * 60000ULL;
            ULONGLONG nextMs = (nowMs - focusLastWaterMs_) < iv ? iv - (nowMs - focusLastWaterMs_) : 0;
            int mins = (std::max)(0, (int)((nextMs / 1000 + 59) / 60));
            wchar_t sb[48];
            swprintf(sb, 48, L"约 %d 分钟后提醒", mins);
            sub = sb;
        }
        gfx_.text(sub, ix, row3C - 8.0f, L.wBtnX - 6.0f - ix, 16.0f, 11.0f, 400, t3, 0, 1);
    }

    // ---- 右下：久坐提醒卡片 ----
    {
        const float sy = L.sitY, sh = L.sitH;
        gfx_.fillRounded(L.rightX, sy, L.rightW, sh, ui::kCardR, theme().card(alpha));
        float extra = (std::max)(0.0f, sh - 88.0f);
        float row1H = 20.0f + extra * 0.5f, row3H = 28.0f + extra * 0.5f;
        float cy1 = sy + 10.0f + row1H * 0.5f;
        float barY = sy + 10.0f + row1H + 7.0f;
        float row3C = barY + 6.0f + 7.0f + row3H * 0.5f;
        float ix = L.rightX + 14.0f;
        drawClockGlyph(gfx_, ix + 10.0f, cy1, 6.6f, theme().sem("warn", alpha));
        gfx_.text(L"连续久坐", ix + 26.0f, cy1 - 10.0f, 120.0f, 20.0f, 13.5f, 600, t1, 0, 1);
        bool sOn = focusCfgBool("health.sit_enabled", true);
        int sIvMin = focusCfgInt("health.sit_interval_min", 60);
        if (sIvMin <= 0) sIvMin = 60;
        if (sIvMin < 10) sIvMin = 10;
        int goalM = (std::max)(1, sIvMin);
        int sitM = 0;
        if (sOn) {
            ULONGLONG sitS = (nowMs - focusLastSitMs_) / 1000ULL;
            sitM = (int)(sitS / 60ULL);
        }
        {
            wchar_t vb[48];
            swprintf(vb, 48, L"%d / %d 分钟", sitM, goalM);
            gfx_.text(vb, ix, cy1 - 10.0f, L.rightW - 28.0f, 20.0f, 14.0f, 600, t1, 2, 1);
        }
        float bw = L.rightW - 28.0f;
        gfx_.fillRounded(ix, barY, bw, 6.0f, 3.0f, theme().track_c(alpha));
        float sfrac = clampf((float)sitM / (float)goalM, 0.0f, 1.0f);
        if (sfrac > 0.01f)
            gfx_.fillRounded(ix, barY, (std::max)(6.0f, bw * sfrac), 6.0f, 3.0f, theme().sem("warn", alpha));
        // 按钮：延后 10 分 / 起身了
        {
            bool hov = (focusHover_ == 4) && sOn;
            Color bg = theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
            gfx_.fillRounded(L.sSnoozeX, L.sBtnY, L.sSnoozeW, 28.0f, 14.0f, bg);
            gfx_.text(L"延后 10 分", L.sSnoozeX, L.sBtnY, L.sSnoozeW, 28.0f, 12.5f, 500,
                      theme().text((sOn ? 0.92f : 0.32f) * alpha), 1, 1);
        }
        {
            bool hov = (focusHover_ == 5) && sOn;
            Color bg = theme().card(alpha * (1.0f + 0.6f * (hov ? 1.0f : 0.0f)));
            gfx_.fillRounded(L.sStandX, L.sBtnY, L.sStandW, 28.0f, 14.0f, bg);
            Color fg = theme().text((sOn ? 0.92f : 0.32f) * alpha);
            drawCheckGlyph(gfx_, L.sStandX + 13.0f + 6.0f, L.sBtnY + 14.0f, 4.4f, fg);
            gfx_.text(L"起身了", L.sStandX + 13.0f + 20.0f, L.sBtnY, L.sStandW - 26.0f - 20.0f, 28.0f, 12.5f, 500, fg, 0, 1);
        }
        std::wstring sub;
        if (!sOn) sub = L"久坐提醒已关闭";
        else {
            int rem = (std::max)(0, goalM - sitM);
            if (rem > 0) {
                wchar_t sb[48];
                swprintf(sb, 48, L"还有 %d 分钟提醒", rem);
                sub = sb;
            } else sub = L"建议起身活动一下";
        }
        gfx_.text(sub, ix, row3C - 8.0f, L.sSnoozeX - 6.0f - ix, 16.0f, 11.0f, 400, t3, 0, 1);
    }
}

void Island::loadTodo() {
    todos_.clear();
    wchar_t buf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return;
    std::wstring path = std::wstring(buf) + L"\\Programs\\Wisland\\data\\todos.json";
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    js::Value v = js::Value::parse(text);
    if (v.type != js::Value::Type::Arr) return;
    int seq = 0;
    for (auto& item : v.arr) {
        if (item.type != js::Value::Type::Obj) continue;
        TodoItem it;
        it.text = utf8toW(item.strOr("text", ""));
        if (it.text.empty()) continue;
        it.id = item.strOr("id", "");
        if (it.id.empty()) it.id = "todo_" + std::to_string(++seq);
        it.done = item.boolOr("done", false);
        it.pinned = item.boolOr("pinned", false);
        it.due = utf8toW(item.strOr("due", ""));
        it.created = utf8toW(item.strOr("created", ""));
        todos_.push_back(it);
    }
    todoScroll_ = 0.f;
}

void Island::saveTodos() {
    wchar_t buf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return;
    std::wstring dir = std::wstring(buf) + L"\\Programs\\Wisland\\data";
    CreateDirectoryW((std::wstring(buf) + L"\\Programs\\Wisland").c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    for (auto& it : todos_) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("id", js::Value::string(it.id));
        o.set("text", js::Value::string(wToUtf8(it.text)));
        o.set("done", js::Value::boolean(it.done));
        o.set("pinned", js::Value::boolean(it.pinned));
        o.set("due", js::Value::string(wToUtf8(it.due)));
        o.set("created", js::Value::string(wToUtf8(it.created)));
        arr.arr.push_back(o);
    }
    std::string out = arr.dump(2);
    std::wstring path = dir + L"\\todos.json";
    std::wstring tmp = dir + L"\\todos.tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(out.data(), (std::streamsize)out.size());
    }
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// 解析本地日期时间（对齐原版 todo/schedule 的 _parse_due / _parse_iso 常见格式）
static bool parseLocalDateTime(const std::wstring& raw, time_t& out, int* outH = nullptr, int* outM = nullptr) {
    std::wstring s = trimW(raw);
    if (s.empty()) return false;
    for (auto& ch : s)
        if (ch == L'T' || ch == L't') ch = L' ';
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    int n = swscanf_s(s.c_str(), L"%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se);
    if (n != 3 && n != 5 && n != 6) return false;
    if (y < 1900 || y > 2200 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 ||
        se < 0 || se > 59)
        return false;
    struct tm tmv {};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_sec = se;
    tmv.tm_isdst = -1;
    time_t tt = mktime(&tmv);
    if (tt == (time_t)-1) return false;
    out = tt;
    if (outH) *outH = h;
    if (outM) *outM = mi;
    return true;
}

void Island::todoReminderTick() {
    if (!cfgB("todo.reminder", true)) return;
    int leadMin = cfgI("todo.lead_min", 10);
    if (leadMin <= 0) leadMin = 10;
    long long lead = (long long)leadMin * 60LL;
    time_t now = time(nullptr);
    for (const auto& it : todos_) {
        if (it.done) continue;
        time_t due = 0;
        if (!parseLocalDateTime(it.due, due)) continue;
        if ((long long)now >= (long long)due - lead && !todoAlerted_.count(it.id)) {
            todoAlerted_.insert(it.id);
            long long mins = (long long)due > (long long)now ? ((long long)due - (long long)now) / 60LL : 0;
            std::wstring sub = it.text +
                               (mins > 0 ? (L"（" + std::to_wstring(mins) + L" 分钟后）") : std::wstring(L"（已到期）"));
            Color c = theme().sem("warn", 1.0f);
            showActivity(0, L"待办即将到期", sub, 5.5, 0.0f, false, &c, L"\uE9D5");
        }
    }
}

void Island::schedReminderTick() {
    if (!cfgB("schedule.reminder", true)) return;
    int leadMin = cfgI("schedule.lead_min", 10);
    if (leadMin <= 0) leadMin = 10;
    long long lead = (long long)leadMin * 60LL;
    time_t now = time(nullptr);
    for (const auto& ev : events_) {
        if (schedAlerted_.count(ev.id)) continue;
        time_t ts = 0;
        int hh = 0, mm = 0;
        if (!parseLocalDateTime(ev.start, ts, &hh, &mm)) continue;
        if ((long long)now >= (long long)ts - lead && (long long)now < (long long)ts + 60LL) {
            schedAlerted_.insert(ev.id);
            long long mins = (long long)ts > (long long)now ? ((long long)ts - (long long)now) / 60LL : 0;
            wchar_t hb[8];
            swprintf(hb, 8, L"%02d:%02d", hh, mm);
            std::wstring sub = ev.title + L" · " + hb +
                               (mins > 0 ? (L"（" + std::to_wstring(mins) + L" 分钟后）") : std::wstring(L"（现在）"));
            Color c = theme().sem("purple", 1.0f);
            showActivity(0, L"日程提醒", sub, 5.5, 0.0f, false, &c, L"\uE787");
        }
    }
}

bool Island::focusDoneTodoVisible() const {
    return !focusLinkedTodoId_.empty() && focusLastSessValid_ && !focusLastSessTodoDone_;
}

std::wstring Island::focusDoneTodoLabel() const {
    if (focusLinkedTodoText_.empty()) return L"标记待办完成";
    std::wstring t = focusLinkedTodoText_;
    if (t.size() > 8) t.resize(8);
    return L"标记「" + t + L"」完成";
}

void Island::startFocusForTodo(const TodoItem& it) {
    focusLinkedTodoId_ = it.id;
    focusLinkedTodoText_ = it.text;
    if (cfg_) {
        cfg_->root.set("focus.linked_todo", js::Value::string(it.id));
        cfg_->save();
    }
    openPage("focus");
    focusStartPhase(1);
}

void Island::focusCompleteLinkedTodo() {
    if (focusLinkedTodoId_.empty()) return;
    for (auto& it : todos_) {
        if (it.id == focusLinkedTodoId_) {
            it.done = true;
            todoAlerted_.erase(it.id);
            saveTodos();
            break;
        }
    }
    focusLastSessTodoDone_ = true;
    focusLinkedTodoId_.clear();
    focusLinkedTodoText_.clear();
    if (cfg_) {
        cfg_->root.set("focus.linked_todo", js::Value::string(""));
        cfg_->save();
    }
    if (t_ > 0.5 && page_ == PAGE_FOCUS) paint();
}

void Island::todoBeginEdit(int which) {
    todoEdit_ = which;
    expandIsland();
    // 对齐原版输入框 want_focus -> island.request_focus（输入法候选词才能送进来）
    requestFocus();
    paint();
}

void Island::todoEndEdit() {
    if (todoEdit_ < 0) return;
    todoEdit_ = -1;
    todoText_.clear();
    todoDue_.clear();
    releaseFocus();
    if (hwnd_) paint();
}

void Island::todoSubmit() {
    std::wstring t = todoText_;
    size_t a = t.find_first_not_of(L" \t");
    if (a == std::wstring::npos) return;
    size_t b = t.find_last_not_of(L" \t");
    t = t.substr(a, b - a + 1);
    TodoItem it;
    SYSTEMTIME st;
    GetLocalTime(&st);
    static unsigned seq = 0;
    wchar_t idb[64];
    swprintf(idb, 64, L"%08x%02x%02x%04x", (unsigned)GetTickCount(), (unsigned)(st.wSecond & 0xff),
             (unsigned)((st.wMilliseconds + (++seq) * 13) & 0xff), (unsigned)(GetCurrentThreadId() & 0xffff));
    it.id = wToUtf8(idb);
    it.text = t;
    it.due = todoNormDue(todoDue_);
    it.created = todoNowStamp();
    todos_.push_back(it);
    saveTodos();
    todoText_.clear();
    todoDue_.clear();
    todoEdit_ = 0;
    todoScroll_ = 0.f;
    todoClampScroll();
    paint();
}

void Island::loadSchedule() {
    events_.clear();
    wchar_t buf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return;
    std::wstring path = std::wstring(buf) + L"\\Programs\\Wisland\\data\\schedule.json";
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    js::Value v = js::Value::parse(text);
    if (v.type != js::Value::Type::Arr) return;
    int seq = 0;
    for (auto& item : v.arr) {
        if (item.type != js::Value::Type::Obj) continue;
        SchedEvent ev;
        ev.title = utf8toW(item.strOr("title", ""));
        ev.start = utf8toW(item.strOr("start", ""));
        if (ev.title.empty() || ev.start.empty()) continue;
        ev.id = item.strOr("id", "");
        if (ev.id.empty()) ev.id = "ev_" + std::to_string(++seq);
        ev.end = utf8toW(item.strOr("end", ""));
        ev.note = utf8toW(item.strOr("note", ""));
        events_.push_back(ev);
    }
}

void Island::saveSchedule() {
    wchar_t buf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) return;
    std::wstring dir = std::wstring(buf) + L"\\Programs\\Wisland\\data";
    CreateDirectoryW((std::wstring(buf) + L"\\Programs\\Wisland").c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    for (auto& ev : events_) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("id", js::Value::string(ev.id));
        o.set("title", js::Value::string(wToUtf8(ev.title)));
        o.set("start", js::Value::string(wToUtf8(ev.start)));
        o.set("end", js::Value::string(wToUtf8(ev.end)));
        o.set("note", js::Value::string(wToUtf8(ev.note)));
        o.set("all_day", js::Value::boolean(false));
        arr.arr.push_back(o);
    }
    std::string out = arr.dump(2);
    std::wstring path = dir + L"\\schedule.json";
    std::wstring tmp = dir + L"\\schedule.tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(out.data(), (std::streamsize)out.size());
    }
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// ============================ 剪贴板历史服务 ============================
static std::wstring clipDataDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring base = n > 0 ? std::wstring(buf, n) : L".";
    base += L"\\Programs\\Wisland\\data";
    CreateDirectoryW(base.c_str(), nullptr);
    return base;
}

static std::wstring clipClipsDir() {
    std::wstring d = clipDataDir() + L"\\clips";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

static double clipNowEpoch() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (double)((u.QuadPart - 116444736000000000ULL) / 10000000ULL) +
           (double)((GetTickCount64() % 1000ULL)) / 1000.0;
}

static bool clipWriteFileAtomic(const std::wstring& path, const std::string& data) {
    std::wstring tmp = path + L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(data.data(), (std::streamsize)data.size());
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

static std::string clipSha1Hex(const std::vector<uint8_t>& buf) {
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    std::string hex;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) return hex;
    if (CryptCreateHash(prov, CALG_SHA1, 0, 0, &hash)) {
        if (CryptHashData(hash, buf.data(), (DWORD)buf.size(), 0)) {
            BYTE digest[20]{};
            DWORD len = 20;
            if (CryptGetHashParam(hash, HP_HASHVAL, digest, &len, 0)) {
                static const char* hx = "0123456789abcdef";
                for (DWORD i = 0; i < len && i < 10; ++i) {
                    hex.push_back(hx[digest[i] >> 4]);
                    hex.push_back(hx[digest[i] & 15]);
                }
            }
        }
        CryptDestroyHash(hash);
    }
    CryptReleaseContext(prov, 0);
    return hex;
}

static bool clipWicEncodePng(IWICImagingFactory* wic, const std::vector<uint8_t>& bgra, int w, int h,
                             const std::wstring& path) {
    if (!wic || w <= 0 || h <= 0) return false;
    DeleteFileW(path.c_str());
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IWICBitmap* bmp = nullptr;
    bool ok = false;
    if (SUCCEEDED(wic->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
        SUCCEEDED(frame->SetSize((UINT)w, (UINT)h)) &&
        SUCCEEDED(wic->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA, (UINT)w * 4,
                                              (UINT)((size_t)w * h * 4), (BYTE*)bgra.data(), &bmp))) {
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(frame->SetPixelFormat(&pf)) && SUCCEEDED(frame->WriteSource(bmp, nullptr)) &&
            SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit())) {
            ok = true;
        }
    }
    if (bmp) bmp->Release();
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

static bool clipLoadPngPixels(IWICImagingFactory* wic, const std::wstring& path, std::vector<uint8_t>& out, int& w,
                              int& h) {
    if (!wic) return false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    if (SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
                                                 &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom))) {
        UINT W = 0, H = 0;
        if (SUCCEEDED(conv->GetSize(&W, &H)) && W > 0 && H > 0 && W <= 20000 && H <= 20000) {
            out.resize((size_t)W * H * 4);
            UINT cb = (UINT)out.size();
            if (SUCCEEDED(conv->CopyPixels(nullptr, W * 4, cb, out.data()))) {
                w = (int)W;
                h = (int)H;
                ok = true;
            }
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return ok;
}

// 剪贴板 CF_DIB → 32bpp BGRA（自上而下）
static void clipDecodeDib(const uint8_t* base, size_t sizeBytes, std::vector<uint8_t>& out, int& w, int& h) {
    if (sizeBytes < sizeof(BITMAPINFOHEADER)) return;
    const BITMAPINFOHEADER* bi = (const BITMAPINFOHEADER*)base;
    if (bi->biSize < sizeof(BITMAPINFOHEADER)) return;
    int W = bi->biWidth, Hh = bi->biHeight;
    bool topDown = Hh < 0;
    int H = abs(Hh);
    int bpp = bi->biBitCount;
    DWORD comp = bi->biCompression;
    if (W <= 0 || H <= 0 || W > 20000 || H > 20000) return;
    if (!(bpp == 32 || bpp == 24) || !(comp == BI_RGB || comp == BI_BITFIELDS)) return;
    size_t off = bi->biSize;
    if (bi->biSize == sizeof(BITMAPINFOHEADER) && comp == BI_BITFIELDS) off += 12;
    size_t stride = (((size_t)W * bpp / 8) + 3) & ~(size_t)3;
    if (off + stride * H > sizeBytes) return;
    out.assign((size_t)W * H * 4, 255);
    bool anyAlpha = false;
    for (int y = 0; y < H; ++y) {
        int sy = topDown ? y : (H - 1 - y);
        const uint8_t* row = base + off + (size_t)sy * stride;
        uint8_t* dst = out.data() + (size_t)y * W * 4;
        if (bpp == 32) {
            for (int x = 0; x < W; ++x) {
                dst[x * 4 + 0] = row[x * 4 + 0];
                dst[x * 4 + 1] = row[x * 4 + 1];
                dst[x * 4 + 2] = row[x * 4 + 2];
                dst[x * 4 + 3] = row[x * 4 + 3];
                if (row[x * 4 + 3] != 0) anyAlpha = true;
            }
        } else {
            for (int x = 0; x < W; ++x) {
                dst[x * 4 + 0] = row[x * 3 + 0];
                dst[x * 4 + 1] = row[x * 3 + 1];
                dst[x * 4 + 2] = row[x * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        }
    }
    if (bpp == 32 && !anyAlpha) {
        for (size_t i = 0; i < (size_t)W * H; ++i) out[i * 4 + 3] = 255;
    }
    w = W;
    h = H;
}

static bool clipSetClipboardDib(HWND hwnd, const std::vector<uint8_t>& bgra, int w, int h) {
    if (!OpenClipboard(hwnd)) return false;
    EmptyClipboard();
    size_t imgBytes = (size_t)w * h * 4;
    size_t total = sizeof(BITMAPINFOHEADER) + imgBytes;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!g) {
        CloseClipboard();
        return false;
    }
    uint8_t* p = (uint8_t*)GlobalLock(g);
    BITMAPINFOHEADER* bi = (BITMAPINFOHEADER*)p;
    memset(bi, 0, sizeof(*bi));
    bi->biSize = sizeof(BITMAPINFOHEADER);
    bi->biWidth = w;
    bi->biHeight = h;  // bottom-up
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    bi->biCompression = BI_RGB;
    bi->biSizeImage = (DWORD)imgBytes;
    uint8_t* dst = p + sizeof(BITMAPINFOHEADER);
    for (int y = 0; y < h; ++y) {
        memcpy(dst + (size_t)y * w * 4, bgra.data() + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
    }
    GlobalUnlock(g);
    SetClipboardData(CF_DIB, g);
    CloseClipboard();
    return true;
}

static bool clipReadClipboardText(std::wstring& out) {
    if (!OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* p = (const wchar_t*)GlobalLock(h);
            if (p) {
                out = p;
                GlobalUnlock(h);
                ok = true;
            }
        }
    }
    CloseClipboard();
    return ok;
}

Island::ClipLayout Island::clipLayout(Box b) {
    ClipLayout L;
    L.x = b.x + 12.0f;
    L.w = b.w - 24.0f;
    L.top = b.y + 54.0f;
    float H = clipContentHeight();
    L.clearW = gfx_.textWidth(L"清空", 12.5f, 500) + 46.0f;
    L.clearH = ui::kPillH;
    L.clearX = L.x + L.w - 14.0f - L.clearW;
    L.clearY = L.top;
    L.areaY = L.top + L.clearH + 6.0f;
    L.areaH = (std::max)(20.0f, H - L.clearH - 6.0f);
    L.listX = L.x + 36.0f;
    L.listW = L.w - 36.0f - 40.0f;
    L.colW = (L.listW - 22.0f) / 2.0f;
    L.rowH = (std::max)(150.0f, std::round(L.colW * 0.82f));
    return L;
}

float Island::clipContentHeight() const { return clips_.empty() ? 150.0f : 400.0f; }

std::vector<int> Island::clipOrdered() const {
    std::vector<int> out;
    out.reserve(clips_.size());
    for (int i = 0; i < (int)clips_.size(); ++i)
        if (clips_[i].pinned) out.push_back(i);
    for (int i = 0; i < (int)clips_.size(); ++i)
        if (!clips_[i].pinned) out.push_back(i);
    return out;
}

void Island::loadClips() {
    clips_.clear();
    clipWrapCache_.clear();
    clipNextId_ = 1;
    std::wstring dir = clipDataDir();
    std::wstring file = dir + L"\\clipboard.json";
    std::ifstream f(file, std::ios::binary);
    if (f) {
        std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        js::Value root = js::Value::parse(raw, nullptr);
        const js::Value* items = root.find("items");
        if (items && items->type == js::Value::Type::Arr) {
            for (const auto& it : items->arr) {
                if (it.type != js::Value::Type::Obj) continue;
                const js::Value* kv = it.find("kind");
                std::string kind = kv && kv->type == js::Value::Type::Str ? kv->str : std::string("text");
                ClipItem c;
                c.id = clipNextId_++;
                const js::Value* pv = it.find("pinned");
                c.pinned = pv && pv->type == js::Value::Type::Bool && pv->b;
                const js::Value* tv = it.find("time");
                if (tv && tv->type == js::Value::Type::Num) c.timeSec = tv->num;
                if (kind == "image") {
                    const js::Value* p = it.find("image_path");
                    std::wstring ip = p && p->type == js::Value::Type::Str ? utf8toW(p->str) : L"";
                    DWORD attr = ip.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(ip.c_str());
                    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
                    c.image = true;
                    c.imagePath = ip;
                } else {
                    const js::Value* t = it.find("text");
                    std::wstring txt = t && t->type == js::Value::Type::Str ? utf8toW(t->str) : L"";
                    if (strAllBlank(txt)) continue;
                    c.text = txt;
                }
                clips_.push_back(std::move(c));
            }
        }
    }
    // 清理不被引用的图片
    std::wstring cdir = clipClipsDir();
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((cdir + L"\\*.png").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                std::wstring full = cdir + L"\\" + fd.cFileName;
                bool used = false;
                for (const auto& c : clips_) {
                    if (c.image && _wcsicmp(c.imagePath.c_str(), full.c_str()) == 0) {
                        used = true;
                        break;
                    }
                }
                if (!used) DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

void Island::clipMarkSave() {
    clipSaveDirty_ = true;
    clipSaveAt_ = GetTickCount64();
}

void Island::clipSaveNow() {
    clipSaveDirty_ = false;
    js::Value root;
    root.type = js::Value::Type::Obj;
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    for (const auto& c : clips_) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("kind", js::Value::string(c.image ? "image" : "text"));
        o.set("text", js::Value::string(c.image ? "" : wToUtf8(c.text)));
        o.set("image_path", js::Value::string(c.image ? wToUtf8(c.imagePath) : ""));
        o.set("time", js::Value::number(c.timeSec));
        o.set("pinned", js::Value::boolean(c.pinned));
        arr.arr.push_back(std::move(o));
    }
    root.set("items", arr);
    clipWriteFileAtomic(clipDataDir() + L"\\clipboard.json", root.dump());
}

void Island::clipDeleteFileIfUnused(const std::wstring& path) {
    if (path.empty()) return;
    for (const auto& c : clips_) {
        if (c.image && _wcsicmp(c.imagePath.c_str(), path.c_str()) == 0) return;
    }
    if (!DeleteFileW(path.c_str())) {
        DWORD e = GetLastError();
        if (_wgetenv(L"WISLAND_CLIPDBG")) {
            if (FILE* f = _wfopen(_wgetenv(L"WISLAND_CLIPDBG"), L"a")) {
                fwprintf(f, L"del fail err=%lu path=%s\n", e, path.c_str());
                fclose(f);
            }
        }
    }
}

void Island::clipTrim() {
    int maxN = cfg_ ? (int)cfg_->root.numOr("clipboard.max", 10) : 10;
    if (maxN <= 0) maxN = 10;
    int keep = 0;
    std::vector<std::wstring> removed;
    for (auto it = clips_.begin(); it != clips_.end();) {
        if (!it->pinned) {
            if (keep < maxN) {
                ++keep;
                ++it;
                continue;
            }
            if (it->image) removed.push_back(it->imagePath);
            clipWrapCache_.erase(it->id);
            it = clips_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& p : removed) {
        auto tit = clipThumbs_.find(p);
        if (tit != clipThumbs_.end()) {
            if (tit->second) tit->second->Release();
            clipThumbs_.erase(tit);
        }
        clipDeleteFileIfUnused(p);
    }
}

void Island::clipClampScroll() {
    Box b = islandBox();
    ClipLayout L = clipLayout(b);
    int n = (int)clips_.size();
    int rows = (n + 1) / 2;
    float contentH = 2.0f + rows * L.rowH + (rows - 1) * 20.0f + 10.0f;
    float maxS = (std::max)(0.0f, contentH - L.areaH);
    clipScroll_ = clampf(clipScroll_, 0.0f, maxS);
}

ID2D1Bitmap* Island::clipThumb(const std::wstring& path) {
    auto it = clipThumbs_.find(path);
    if (it != clipThumbs_.end()) return it->second;
    ID2D1Bitmap* bmp = nullptr;
    if (gfx_.wic) {
        IWICBitmapDecoder* dec = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* conv = nullptr;
        // 从内存流解码：WIC 直接打开文件在解码大图后会短暂/长期持有文件句柄（DeleteFile 报 32），
        // 改用内存流彻底避免锁文件
        std::string bytes;
        {
            std::ifstream f(path, std::ios::binary);
            if (f) bytes.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        }
        IStream* st = bytes.empty() ? nullptr : SHCreateMemStream((const BYTE*)bytes.data(), (UINT)bytes.size());
        if (st && SUCCEEDED(gfx_.wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(gfx_.wic->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
            if (gfx_.rt) gfx_.rt->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
        }
        if (conv) conv->Release();
        if (frame) frame->Release();
        if (dec) dec->Release();
        if (st) st->Release();
    }
    clipThumbs_[path] = bmp;
    return bmp;
}

void Island::clipAddText(const std::wstring& input) {
    std::wstring text = input;
    if (text.size() > 20000) text.resize(20000);
    if (strAllBlank(text)) return;
    int found = -1;
    for (int i = 0; i < (int)clips_.size(); ++i) {
        if (!clips_[i].image && clips_[i].text == text) {
            found = i;
            break;
        }
    }
    ClipItem c;
    if (found >= 0) {
        c = clips_[found];
        clips_.erase(clips_.begin() + found);
    } else {
        c.id = clipNextId_++;
        c.image = false;
        c.text = text;
    }
    c.timeSec = clipNowEpoch();
    clips_.insert(clips_.begin(), std::move(c));
    clipTrim();
    clipMarkSave();
    if (page_ == PAGE_CLIP && t_ > 0.5f) relayout();
}

void Island::clipAddImagePath(const std::wstring& path) {
    int found = -1;
    for (int i = 0; i < (int)clips_.size(); ++i) {
        if (clips_[i].image && _wcsicmp(clips_[i].imagePath.c_str(), path.c_str()) == 0) {
            found = i;
            break;
        }
    }
    ClipItem c;
    if (found >= 0) {
        c = clips_[found];
        clips_.erase(clips_.begin() + found);
    } else {
        c.id = clipNextId_++;
        c.image = true;
        c.imagePath = path;
    }
    c.timeSec = clipNowEpoch();
    clips_.insert(clips_.begin(), std::move(c));
    clipTrim();
    clipMarkSave();
    if (page_ == PAGE_CLIP && t_ > 0.5f) relayout();
}

void Island::clipCapture() {
    ULONGLONG now = GetTickCount64();
    if (now < clipIgnoreUntil_) return;
    if (!OpenClipboard(hwnd_)) return;
    static UINT fExcl = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    static UINT fHist = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    static UINT fIgnore = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");
    bool excluded = IsClipboardFormatAvailable(fExcl) || IsClipboardFormatAvailable(fIgnore);
    if (!excluded && fHist && IsClipboardFormatAvailable(fHist)) {
        HANDLE hh = GetClipboardData(fHist);
        if (hh) {
            const DWORD* p = (const DWORD*)GlobalLock(hh);
            if (p) {
                if (p[0] == 0) excluded = true;
                GlobalUnlock(hh);
            }
        }
    }
    if (excluded) {
        CloseClipboard();
        return;
    }
    std::wstring text;
    bool hasText = false;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* p = (const wchar_t*)GlobalLock(h);
            if (p) {
                text = p;
                GlobalUnlock(h);
            }
        }
        hasText = !strAllBlank(text);
    }
    if (hasText) {
        CloseClipboard();
        clipAddText(text);
        return;
    }
    std::vector<uint8_t> bgra;
    int iw = 0, ih = 0;
    if (IsClipboardFormatAvailable(CF_DIB)) {
        HANDLE h = GetClipboardData(CF_DIB);
        if (h) {
            const uint8_t* base = (const uint8_t*)GlobalLock(h);
            if (base) {
                clipDecodeDib(base, GlobalSize(h), bgra, iw, ih);
                GlobalUnlock(h);
            }
        }
    }
    CloseClipboard();
    if (iw > 0 && ih > 0 && !bgra.empty()) {
        std::vector<uint8_t> hashIn;
        char head[48];
        int hl = snprintf(head, sizeof(head), "%dx%d|", iw, ih);
        hashIn.insert(hashIn.end(), head, head + hl);
        hashIn.insert(hashIn.end(), bgra.begin(), bgra.end());
        std::string hex = clipSha1Hex(hashIn);
        if (hex.empty()) return;
        std::wstring path = clipClipsDir() + L"\\" + utf8toW(hex) + L".png";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::wstring tmp = path + L".tmp.png";
            if (!clipWicEncodePng(gfx_.wic, bgra, iw, ih, tmp)) return;
            if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                DeleteFileW(tmp.c_str());
                return;
            }
        }
        clipAddImagePath(path);
    }
}

bool Island::copyClipboardText(const std::wstring& text) {
    if (!hwnd_ || text.empty() || !OpenClipboard(hwnd_)) return false;
    bool ok = false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (h) {
        void* ptr = GlobalLock(h);
        if (ptr) memcpy(ptr, text.c_str(), bytes);
        GlobalUnlock(h);
        if (SetClipboardData(CF_UNICODETEXT, h)) ok = true;
        else GlobalFree(h);
    }
    CloseClipboard();
    return ok;
}

void Island::clipCopyItem(int idx) {
    if (idx < 0 || idx >= (int)clips_.size()) return;
    ClipItem it = clips_[idx];
    clipIgnoreUntil_ = GetTickCount64() + 800;
    bool ok = false;
    if (!it.image) {
        if (OpenClipboard(hwnd_)) {
            EmptyClipboard();
            size_t bytes = (it.text.size() + 1) * sizeof(wchar_t);
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (g) {
                void* p = GlobalLock(g);
                if (p) {
                    memcpy(p, it.text.c_str(), bytes);
                    GlobalUnlock(g);
                    if (SetClipboardData(CF_UNICODETEXT, g)) ok = true;
                    else GlobalFree(g);
                } else {
                    GlobalFree(g);
                }
            }
            CloseClipboard();
        }
    } else {
        std::vector<uint8_t> bgra;
        int w = 0, h = 0;
        if (clipLoadPngPixels(gfx_.wic, it.imagePath, bgra, w, h)) ok = clipSetClipboardDib(hwnd_, bgra, w, h);
    }
    if (!ok) return;
    clips_.erase(clips_.begin() + idx);
    it.timeSec = clipNowEpoch();
    clips_.insert(clips_.begin(), std::move(it));
    clipFlashId_ = clips_.front().id;
    clipFlashUntil_ = GetTickCount64() + 900;
    clipMarkSave();
    clipClampScroll();
    paint();
}

void Island::clipClear() {
    std::vector<std::wstring> imgPaths;
    for (auto it = clips_.begin(); it != clips_.end();) {
        if (!it->pinned) {
            if (it->image) imgPaths.push_back(it->imagePath);
            clipWrapCache_.erase(it->id);
            it = clips_.erase(it);
        } else {
            ++it;
        }
    }
    // 必须先从 clips_ 移除再删文件，否则"仍被引用"检查会命中自己而跳过删除
    for (auto& p : imgPaths) {
        auto tit = clipThumbs_.find(p);
        if (tit != clipThumbs_.end()) {
            if (tit->second) tit->second->Release();
            clipThumbs_.erase(tit);
        }
        clipDeleteFileIfUnused(p);
    }
    clipScroll_ = 0.f;
    clipHoverN_ = -1;
    clipMarkSave();
    if (page_ == PAGE_CLIP && t_ > 0.5f) relayout();
}

void Island::clipTick() {
    ULONGLONG now = GetTickCount64();
    bool changed = false;
    if (clipFlashId_ >= 0 && now >= clipFlashUntil_) {
        clipFlashId_ = -1;
        changed = true;
    }
    if (clipSaveDirty_ && now - clipSaveAt_ >= 500) clipSaveNow();
    if (changed && page_ == PAGE_CLIP && t_ > 0.5f) paint();
}

// ============================ 翻译服务（DeepSeek 流式） ============================
static std::wstring transExpandEnv(const std::wstring& s) {
    wchar_t buf[1024];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, 1024);
    if (n > 0 && n <= 1024) return std::wstring(buf, n - 1);
    return s;
}

static std::wstring transTrimWs(const std::wstring& s) { return strStrip(s); }

static std::string transTrimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (a < b && ws(s[a])) ++a;
    while (b > a && ws(s[b - 1])) --b;
    return s.substr(a, b - a);
}

void Island::transEnsureSettings(std::string& key, std::string& base, std::string& model) {
    key = cfg_ ? cfg_->root.strOr("translate.api_key", "") : "";
    base = cfg_ ? cfg_->root.strOr("translate.base_url", "") : "";
    model = cfg_ ? cfg_->root.strOr("translate.model", "") : "";
    key = transTrimAscii(key);
    base = transTrimAscii(base);
    model = transTrimAscii(model);
    if (key.empty()) {
        if (!transImpTried_) {
            transImpTried_ = true;
            std::string from = cfg_ ? cfg_->root.strOr("translate.import_from", "") : "";
            from = transTrimAscii(from);
            if (!from.empty()) {
                std::wstring path = transExpandEnv(utf8toW(from));
                std::ifstream f(path, std::ios::binary);
                if (f) {
                    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    js::Value r = js::Value::parse(raw, nullptr);
                    transImpKey_ = transTrimAscii(r.strOr("translate.api_key", ""));
                    transImpBase_ = transTrimAscii(r.strOr("translate.base_url", ""));
                    transImpModel_ = transTrimAscii(r.strOr("translate.model", ""));
                }
            }
        }
        if (!transImpKey_.empty()) {
            key = transImpKey_;
            if (base.empty()) base = transImpBase_;
            if (model.empty()) model = transImpModel_;
        }
    }
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) base = "https://api.deepseek.com";
    if (model.empty()) model = "deepseek-flash";
}

void Island::transLoadHistory() {
    if (transHistLoaded_) return;
    transHistLoaded_ = true;
    transHist_.clear();
    std::ifstream f(clipDataDir() + L"\\translate_history.json", std::ios::binary);
    if (!f) return;
    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    js::Value root = js::Value::parse(raw, nullptr);
    if (root.type != js::Value::Type::Arr) return;
    for (const auto& it : root.arr) {
        if (it.type != js::Value::Type::Obj) continue;
        TransHist h;
        const js::Value* sv = it.find("src");
        const js::Value* dv = it.find("dst");
        const js::Value* tv = it.find("time");
        if (sv && sv->type == js::Value::Type::Str) h.src = utf8toW(sv->str);
        if (dv && dv->type == js::Value::Type::Str) h.dst = utf8toW(dv->str);
        if (tv && tv->type == js::Value::Type::Num) h.time = tv->num;
        transHist_.push_back(std::move(h));
    }
}

void Island::transAddHistory(const std::wstring& src, const std::wstring& dst) {
    transLoadHistory();
    for (auto it = transHist_.begin(); it != transHist_.end();) {
        if (it->src == src) it = transHist_.erase(it);
        else ++it;
    }
    TransHist h;
    h.src = src.size() > 2000 ? src.substr(0, 2000) : src;
    h.dst = dst.size() > 4000 ? dst.substr(0, 4000) : dst;
    h.time = clipNowEpoch();
    transHist_.insert(transHist_.begin(), std::move(h));
    if (transHist_.size() > 30) transHist_.resize(30);
    js::Value root;
    root.type = js::Value::Type::Arr;
    for (const auto& e : transHist_) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("src", js::Value::string(wToUtf8(e.src)));
        o.set("dst", js::Value::string(wToUtf8(e.dst)));
        o.set("time", js::Value::number(e.time));
        root.arr.push_back(std::move(o));
    }
    clipWriteFileAtomic(clipDataDir() + L"\\translate_history.json", root.dump(1));
}

void Island::transClampScroll() {
    Box b = islandBox();
    TransLayout L = transLayout(b);
    float contentH = (float)transLines_.size() * 22.0f;
    float maxS = (std::max)(0.0f, contentH - L.outH);
    transScroll_ = clampf(transScroll_, 0.0f, maxS);
}

void Island::transBeginEdit() {
    if (transEditing_) return;
    transEditing_ = true;
    expandIsland();
    requestFocus();
    paint();
}

void Island::transEndEdit() {
    if (!transEditing_) return;
    transEditing_ = false;
    releaseFocus();
    paint();
}

void Island::transClearAll() {
    ++transReq_;
    if (trans_) {
        std::lock_guard<std::mutex> lk(trans_->mu);
        trans_->active = -1;
        trans_->out.clear();
        trans_->state = 0;
        trans_->err.clear();
    }
    transBusy_ = false;
    transInput_.clear();
    transOut_.clear();
    transState_.clear();
    transScroll_ = 0.f;
    transSeenState_ = 0;
    transLines_.clear();
    transLinesSrc_.clear();
    paint();
}

void Island::transCopyOut() {
    if (transOut_.empty()) return;
    if (OpenClipboard(hwnd_)) {
        EmptyClipboard();
        size_t bytes = (transOut_.size() + 1) * sizeof(wchar_t);
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (g) {
            void* p = GlobalLock(g);
            if (p) {
                memcpy(p, transOut_.c_str(), bytes);
                GlobalUnlock(g);
                if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
            } else {
                GlobalFree(g);
            }
        }
        CloseClipboard();
        transState_ = L"已复制";
    }
    paint();
}

void Island::transTranslateClipboard() {
    std::wstring t;
    if (!clipReadClipboardText(t)) {
        showActivity(2, L"剪贴板里没有文字", L"", 2.0, 0.0f, false, nullptr, L"\uF2B7");
        return;
    }
    t = strStrip(t);
    if (t.empty()) {
        showActivity(2, L"剪贴板里没有文字", L"", 2.0, 0.0f, false, nullptr, L"\uF2B7");
        return;
    }
    // 收起态热键翻译：先给“翻译中…”提示（原版 app.py translate_clipboard）
    if (!expanded_) showActivity(2, L"翻译中…", t.substr(0, 30), 20.0, 0.0f, false, nullptr, L"\uF2B7");
    transInput_ = t;
    transStart(t);
}

void Island::transLangMenu(float anchorX, float anchorY) {
    std::string cur = cfg_ ? cfg_->root.strOr("translate.target_lang", "auto") : "auto";
    if (transLangOption(cur).code != cur) cur = "auto";
    std::vector<StyledMenuItem> items;
    for (const auto& o : kTransLangOptions) {
        StyledMenuItem it;
        it.text = std::wstring(cur == o.code ? L"✓ " : L"   ") + o.label;
        std::string code = o.code;
        it.action = [this, code]() {
            if (cfg_) {
                cfg_->root.set("translate.target_lang", js::Value::string(code));
                cfg_->save();
            }
            if (page_ == PAGE_TRANS && transMode_ == 0) paint();
        };
        items.push_back(std::move(it));
    }
    int sx = (int)std::lround(posX_ + anchorX * dpi_);
    int sy = (int)std::lround(posY_ + anchorY * dpi_);
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(items), sx, sy);
}

void Island::transStart(const std::wstring& raw) {
    std::wstring t = strStrip(raw);
    if (t.empty()) {
        ++transReq_;
        transBusy_ = false;
        transOut_ = L"翻译失败：没有要翻译的文字";
        transState_.clear();
        transScroll_ = 0.f;
        paint();
        return;
    }
    if (!trans_) trans_ = std::make_shared<TransCtx>();
    std::string key, base, model;
    transEnsureSettings(key, base, model);
    std::string lang = cfg_ ? cfg_->root.strOr("translate.target_lang", "auto") : "auto";
    lang = transLangOption(lang).code;
    int rid = ++transReq_;
    {
        std::lock_guard<std::mutex> lk(trans_->mu);
        trans_->active = rid;
        trans_->out.clear();
        trans_->state = 1;
        trans_->err.clear();
        trans_->dirty.store(true);
    }
    transBusy_ = true;
    transReqSrc_ = t;
    transOut_.clear();
    transSeenOut_.clear();
    transScroll_ = 0.f;
    transSeenState_ = 1;
    transLines_.clear();
    transLinesSrc_.clear();
    transState_ = key.empty() ? L"翻译中…" : L"翻译中…";
    auto ctx = trans_;
    transPoolEnsure();
    {
        std::lock_guard<std::mutex> lk(transPoolMx_);
        if (transPoolStop_) return;
        // 有界队列：积压过多时丢弃最旧的过期请求（它已不是 active，不会影响当前结果）
        while (transJobs_.size() >= kMaxTransQueue) transJobs_.pop_front();
        transJobs_.push_back(TransJob{ctx, rid, wToUtf8(t), key, base, model, lang});
    }
    transPoolCv_.notify_one();
    paint();
}

void Island::transPoolEnsure() {
    std::lock_guard<std::mutex> lk(transPoolMx_);
    if (transPoolStop_) return;
    while (transWorkers_.size() < kMaxTransWorkers) {
        transWorkers_.emplace_back([this] { transPoolLoop(); });
    }
}

void Island::transPoolLoop() {
    for (;;) {
        TransJob job;
        {
            std::unique_lock<std::mutex> lk(transPoolMx_);
            transPoolCv_.wait(lk, [this] { return transPoolStop_ || !transJobs_.empty(); });
            if (transPoolStop_) break;
            job = std::move(transJobs_.front());
            transJobs_.pop_front();
        }
        transWorker(job.ctx, job.rid, std::move(job.text), std::move(job.key), std::move(job.base),
                    std::move(job.model), std::move(job.lang));
    }
}

void Island::transPoolBeginShutdown() {
    {
        std::lock_guard<std::mutex> lk(transPoolMx_);
        if (transPoolStop_ && transWorkers_.empty()) return;
        transPoolStop_ = true;
        transJobs_.clear();
        for (auto& t : transWorkers_) transJoining_.push_back(std::move(t));
        transWorkers_.clear();
    }
    transPoolCv_.notify_all();
}

void Island::transPoolShutdown() {
    transPoolBeginShutdown();
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lk(transPoolMx_);
        toJoin.swap(transJoining_);
    }
    for (auto& t : toJoin)
        if (t.joinable()) t.join();
}

void Island::transTick() {
    if (!trans_ || !trans_->dirty.load()) return;
    int st = 0, rid = 0;
    std::string out, err;
    {
        std::lock_guard<std::mutex> lk(trans_->mu);
        trans_->dirty.store(false);
        rid = trans_->active;
        st = trans_->state;
        out = trans_->out;
        err = trans_->err;
    }
    if (rid != transReq_) return;
    bool needPaint = false;
    if (st == 1) {
        std::wstring w = utf8toW(out);
        if (w != transOut_) {
            transOut_ = w;
            needPaint = true;
        }
    } else if (st == 2) {
        if (transSeenState_ != 2) {
            transSeenState_ = 2;
            transOut_ = utf8toW(out);
            transState_.clear();
            transBusy_ = false;
            transScroll_ = 0.f;
            transAddHistory(transReqSrc_, transOut_);
            // 收起态热键翻译完成：结果以活动提示呈现（原版 app.py）
            if (!expanded_ && !transOut_.empty()) {
                std::wstring first = transOut_;
                if (first.size() > 60) first = first.substr(0, 60);
                double dur = (std::min)(12.0, 3.5 + first.size() * 0.12);
                showActivity(2, first, L"", dur, 0.0f, false, nullptr, L"\uF2B7");
            }
            needPaint = true;
        }
    } else if (st == 3) {
        if (transSeenState_ != 3) {
            transSeenState_ = 3;
            transOut_ = L"翻译失败：" + utf8toW(err);
            transState_.clear();
            transBusy_ = false;
            transScroll_ = 0.f;
            if (!expanded_) showActivity(2, L"翻译失败", utf8toW(err), 4.0, 0.0f, false, nullptr, L"\uF2B7");
            needPaint = true;
        }
    }
    if (needPaint && page_ == PAGE_TRANS && t_ > 0.5f) paint();
}

std::string Island::liveCfgStr(const char* key, const char* def) const {
    return cfg_ ? cfg_->root.strOr(key, def) : std::string(def ? def : "");
}

void Island::livePreflight() {
    livePreflightDone_ = true;
    if (cfg_) {
        std::string src = liveCfgStr("live.audio.source", "loopback");
        if (src != "mic") src = "loopback";
        if (src == "loopback") {
            std::string cur = liveCfgStr("live.audio.device", "");
            std::wstring defName = LiveService::defaultDeviceName("loopback");
            if (!cur.empty() && !defName.empty() && utf8toW(cur) == defName) {
                cfg_->root.set("live.audio.device", js::Value::string(""));
                cfg_->save();
            }
        }
    }
    liveSt_.running = live_.running();
    live_.preflight(liveSt_);
    liveDevsSrc_ = liveCfgStr("live.audio.source", "loopback");
    if (liveDevsSrc_ != "mic") liveDevsSrc_ = "loopback";
    liveDevs_ = LiveService::listDevices(liveDevsSrc_);
    std::wstring err;
    liveSeen_ = liveSt_;
}

void Island::liveToggle() {
    if (live_.downloading()) {
        live_.cancelDownload();
        liveSt_ = live_.poll();
        return;
    }
    if (live_.running()) {
        live_.stop();
        liveSt_.running = false;
        liveSt_.status = L"已停止";
        liveSt_.partial.clear();
        live_.poll();  // 同步 running 标志
        liveSt_ = live_.poll();
        return;
    }
    if (!livePreflightDone_) livePreflight();
    liveErrShown_ = false;
    live_.start();
    liveSt_ = live_.poll();
    live_.preflight(liveSt_);
    livePreflightDone_ = true;
}

void Island::liveToggleSource(const std::string& src) {
    if (src != "loopback" && src != "mic") return;
    if (cfg_) {
        cfg_->root.set("live.audio.source", js::Value::string(src));
        cfg_->save();
    }
    bool was = live_.running();
    if (was) live_.stop();
    liveDevsSrc_ = src;
    liveDevs_ = LiveService::listDevices(src);
    livePreflightDone_ = false;
    livePreflight();
    if (was) liveToggle();
    if (page_ == PAGE_TRANS && transMode_ == 1) paint();
}

void Island::liveDeviceMenu(float anchorX, float anchorY) {
    if (!cfg_) return;
    std::string src = liveCfgStr("live.audio.source", "loopback");
    if (src != "mic") src = "loopback";
    if (liveDevsSrc_ != src || liveDevs_.empty()) {
        liveDevsSrc_ = src;
        liveDevs_ = LiveService::listDevices(src);
    }
    const char* key = src == "mic" ? "live.audio.mic_device" : "live.audio.device";
    std::wstring cur = utf8toW(liveCfgStr(key, ""));
    std::vector<StyledMenuItem> items;
    StyledMenuItem autoIt;
    std::wstring def = LiveService::defaultDeviceName(src);
    autoIt.text = std::wstring(cur.empty() ? L"✓ " : L"   ") +
                  (src == "mic" ? L"跟随系统输入" : L"跟随系统输出") +
                  (def.empty() ? L"" : L"（" + def + L"）");
    autoIt.action = [this]() { liveSetDevice(std::wstring()); };
    items.push_back(std::move(autoIt));
    for (const auto& d : liveDevs_) {
        bool sel = !cur.empty() && (d.name == cur || d.id == wToUtf8(cur));
        StyledMenuItem it;
        it.text = (sel ? L"✓ " : L"   ") + d.name;
        std::wstring id = utf8toW(d.id);
        it.action = [this, id]() { liveSetDevice(id); };
        items.push_back(std::move(it));
    }
    if (liveDevs_.empty()) {
        StyledMenuItem none;
        none.text = L"   未检测到可用音频设备";
        none.disabled = true;
        items.push_back(std::move(none));
    }
    int sx = (int)std::lround(posX_ + anchorX * dpi_);
    int sy = (int)std::lround(posY_ + anchorY * dpi_);
    styledMenu().open(hwnd_, std::move(items), sx, sy);
}

void Island::liveSetDevice(const std::wstring& devIdOrName) {
    if (!cfg_) return;
    std::string src = liveCfgStr("live.audio.source", "loopback");
    if (src != "mic") src = "loopback";
    const char* key = src == "mic" ? "live.audio.mic_device" : "live.audio.device";
    cfg_->root.set(key, js::Value::string(wToUtf8(devIdOrName)));
    cfg_->save();
    bool was = live_.running();
    if (was) live_.stop();
    livePreflightDone_ = false;
    livePreflight();
    if (was) liveToggle();
    if (page_ == PAGE_TRANS && transMode_ == 1) paint();
}

void Island::liveCycleDevice() {
    std::string src = liveCfgStr("live.audio.source", "loopback");
    if (src != "mic") src = "loopback";
    const char* key = src == "mic" ? "live.audio.mic_device" : "live.audio.device";
    if (liveDevsSrc_ != src || liveDevs_.empty()) {
        liveDevsSrc_ = src;
        liveDevs_ = LiveService::listDevices(src);
    }
    if (liveDevs_.empty()) return;
    std::wstring cur = utf8toW(liveCfgStr(key, ""));
    int idx = -1;
    if (!cur.empty()) {
        for (int i = 0; i < (int)liveDevs_.size(); ++i) {
            if (liveDevs_[i].name == cur || liveDevs_[i].id == wToUtf8(cur)) { idx = i; break; }
        }
    }
    // 顺序：跟随系统默认（本地软件音频/默认输入） → 各具体设备 → 回到跟随系统默认
    int next = (idx + 1 < (int)liveDevs_.size()) ? idx + 1 : -1;
    liveSetDevice(next < 0 ? std::wstring() : utf8toW(liveDevs_[next].id));
}

std::wstring Island::liveSubJp() const { return liveSt_.subJp; }
std::wstring Island::liveSubZh() const { return liveSt_.subZh; }

bool Island::liveSubActive(double now) const {
    (void)now;
    if (isVertical()) return false;
    if (liveSt_.subJp.empty() && liveSt_.subZh.empty()) return false;
    ULONGLONG age = GetTickCount64() > liveSt_.subStampMs ? GetTickCount64() - liveSt_.subStampMs : 0;
    if (liveSt_.running) return true;   // 聆听中保持显示最近字幕
    return age < 7000;
}

std::wstring Island::elideLeft(const std::wstring& s, float maxW, float size, bool bold) const {
    if (s.empty()) return s;
    if (gfx_.textWidth(s, size, bold) <= maxW) return s;
    const std::wstring dots = L"…";
    for (size_t keep = 1; keep < s.size(); ++keep) {
        std::wstring t = dots + s.substr(s.size() - keep);
        if (gfx_.textWidth(t, size, bold) <= maxW) return t;
    }
    return dots;
}

void Island::liveTick() {
    if (getenv("WISLAND_FAKE_LIVE")) {
        static bool injected = false;
        if (!injected) {
            injected = true;
            liveSt_.running = liveSeen_.running = true;
            liveSt_.status = L"正在聆听…";
            liveSt_.audioCheck = L"就绪（扬声器 (Realtek(R) Audio)）";
            liveSt_.modelCheck = L"就绪";
            liveSt_.transCheck = L"deepseek-flash";
            liveSt_.queueText = L"队列空闲";
            liveSt_.rows.push_back({L"s1", L"知らない天井だ。ここはどこだ？", L"陌生的天花板。这是哪里？", true});
            liveSt_.rows.push_back({L"s2", L"落ち着けって、まずは状況を整理しよう。", L"冷静点，先把状况整理一下吧。", true});
            liveSt_.partial = L"お前は本当に馬鹿だなあ";
            liveSt_.partialZh = L"你这家伙真是笨啊";
            liveSt_.subJp = liveSt_.partial;
            liveSt_.subZh = liveSt_.partialZh;
            liveSt_.subStampMs = GetTickCount64();
            liveSt_.level = 0.45f;
            // 调试：WISLAND_FAKE_LIVE 时也刷新置顶悬浮字幕
            overlay_.setRunning(true);
            overlay_.setJp(liveSt_.partial, true);
            overlay_.setZh(liveSt_.partialZh);
            liveLvlRaw_ = 0.45f;
            liveLvlSm_ = 0.45f;
            liveSeen_.subJp = liveSt_.subJp;
            liveSeen_.subZh = liveSt_.subZh;
        }
        return;
    }
    if (!live_.hasDirty() && liveSeen_.running == live_.running() &&
        liveSeen_.downloading == live_.downloading())
        return;
    LiveUiState st = live_.poll();
    bool wasRun = liveWasRunning_;
    bool nowRun = st.running;
    liveWasRunning_ = nowRun;
    bool runChanged = st.running != liveSeen_.running;
    bool jpChanged = st.subJp != liveSeen_.subJp;
    bool zhChanged = st.subZh != liveSeen_.subZh;
    bool subChanged = jpChanged || zhChanged;
    bool levelChanged = std::fabs(st.level - liveSeen_.level) > 0.001f;
    liveSeen_ = st;
    liveSt_ = st;
    liveLvlRaw_ = st.level;
    // 置顶悬浮字幕：跟随实时字幕状态（原版 app.py on_partial / on_segment / on_zh / on_running）
    if (runChanged) overlay_.setRunning(nowRun);
    if (nowRun && jpChanged) overlay_.setJp(st.subJp, true);
    if (nowRun && zhChanged && !st.subZh.empty()) overlay_.setZh(st.subZh);
    if (!nowRun && runChanged) overlay_.setRunning(false);
    if (!liveErrShown_ && !nowRun && st.status == L"启动失败" && !st.error.empty()) {
        liveErrShown_ = true;
        if (!expanded_) showActivity(2, L"实时字幕启动失败", st.error, 4.0, 0.0f, false, nullptr, L"\uE720");
    }
    if (livePreflightDone_ && (runChanged || liveDevs_.empty())) {
        // 设备列表可能因默认设备变化而变化，仅在切换来源/重新进入时刷新
    }
    bool relevant = (page_ == PAGE_TRANS && transMode_ == 1 && t_ > 0.2f) ||
                    (expanded_ && page_ == PAGE_HOME) || (!expanded_ && liveSubActive(lastTick_));
    if (runChanged && !expanded_) geomDirty_ = true;
    if (subChanged && !expanded_) geomDirty_ = true;
    if (relevant || runChanged || subChanged) paint();
}

void Island::transWorker(std::shared_ptr<TransCtx> ctx, int rid, std::string text, std::string key,
                         std::string base, std::string model, std::string lang) {
    auto canceled = [&]() {
        std::lock_guard<std::mutex> lk(ctx->mu);
        return !ctx->alive.load() || ctx->active != rid;
    };
    auto fail = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (ctx->alive.load() && ctx->active == rid) {
            ctx->state = 3;
            ctx->err = msg;
            ctx->dirty.store(true);
        }
    };
    // M-01：接口地址安全策略。明文 HTTP 会把 Bearer Key 暴露在网络上：
    //   https 正常携带 Key；本机回环 http 仅用于本地模型，且不发送 Authorization；其余 http 直接拒绝。
    std::string baseNorm = urlpolicy::normalizeBase(base);
    urlpolicy::Kind uk = urlpolicy::classify(baseNorm);
    if (uk == urlpolicy::Kind::Insecure || uk == urlpolicy::Kind::Invalid) {
        fail("接口地址必须使用 HTTPS：明文 HTTP 会泄露 API Key，请在设置中修改接口地址");
        return;
    }
    bool secure = (uk == urlpolicy::Kind::Https);
    bool sendAuth = urlpolicy::maySendCredentials(uk);
    if (sendAuth && key.empty()) {
        fail("未设置 DeepSeek API Key");
        return;
    }
    // 解析 base url
    std::string u = baseNorm;
    if (u.rfind("http://", 0) == 0) {
        u = u.substr(7);
    } else if (u.rfind("https://", 0) == 0) {
        u = u.substr(8);
    }
    std::string host;
    std::string pathPrefix;
    size_t slash = u.find('/');
    if (slash == std::string::npos) host = u;
    else {
        host = u.substr(0, slash);
        pathPrefix = u.substr(slash);
    }
    INTERNET_PORT port = secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    size_t colon = host.rfind(':');
    if (colon != std::string::npos) {
        port = (INTERNET_PORT)atoi(host.c_str() + colon + 1);
        host = host.substr(0, colon);
    }
    if (host.empty()) {
        fail("API 地址无效");
        return;
    }
    std::string endpoint = pathPrefix + "/chat/completions";
    // 请求体
    const TransLangOption& langOpt = transLangOption(lang);
    std::string sysPrompt = "你是一个翻译引擎。";
    if (langOpt.promptName == nullptr) {
        sysPrompt += "把用户输入翻译成最自然、地道的目标语言（默认简体中文；若输入是中文则译为英文）。";
    } else {
        sysPrompt += "把用户输入翻译成最自然、地道的";
        sysPrompt += langOpt.promptName;
        sysPrompt += "。若原文已经是该语言，则原样输出。";
    }
    sysPrompt += "只输出译文本身，不要解释、不要加引号。保留原文的换行与格式。";
    js::Value payload;
    payload.type = js::Value::Type::Obj;
    payload.set("model", js::Value::string(model));
    js::Value msgs;
    msgs.type = js::Value::Type::Arr;
    {
        js::Value m1;
        m1.type = js::Value::Type::Obj;
        m1.set("role", js::Value::string("system"));
        m1.set("content", js::Value::string(sysPrompt));
        msgs.arr.push_back(std::move(m1));
        js::Value m2;
        m2.type = js::Value::Type::Obj;
        m2.set("role", js::Value::string("user"));
        m2.set("content", js::Value::string(text));
        msgs.arr.push_back(std::move(m2));
    }
    payload.set("messages", msgs);
    payload.set("temperature", js::Value::number(1.0));
    {
        js::Value th;
        th.type = js::Value::Type::Obj;
        th.set("type", js::Value::string("disabled"));
        payload.set("thinking", th);
    }
    int maxTok = (int)text.size() * 3 + 200;
    if (maxTok < 256) maxTok = 256;
    if (maxTok > 4000) maxTok = 4000;
    payload.set("max_tokens", js::Value::number((double)maxTok));
    payload.set("stream", js::Value::boolean(true));
    {
        js::Value so;
        so.type = js::Value::Type::Obj;
        so.set("include_usage", js::Value::boolean(true));
        payload.set("stream_options", so);
    }
    std::string body = payload.dump();

    std::wstring hostW = utf8toW(host), pathW = utf8toW(endpoint);
    std::wstring hdr = L"Content-Type: application/json\r\n";
    if (sendAuth) hdr += L"Authorization: Bearer " + utf8toW(key) + L"\r\n";
    hdr += L"Accept: text/event-stream\r\n";
    HINTERNET hInet = InternetOpenW(L"Wisland/1.0", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!hInet) {
        fail("网络初始化失败");
        return;
    }
    DWORD tmo = 4000;
    InternetSetOptionW(hInet, INTERNET_OPTION_CONNECT_TIMEOUT, &tmo, sizeof(tmo));
    // 流式响应逐块到达；5 秒无数据即视为连接停滞，保证取消/退出时工作线程有明确上界
    tmo = 5000;
    InternetSetOptionW(hInet, INTERNET_OPTION_RECEIVE_TIMEOUT, &tmo, sizeof(tmo));
    InternetSetOptionW(hInet, INTERNET_OPTION_SEND_TIMEOUT, &tmo, sizeof(tmo));

    HINTERNET hConn = InternetConnectW(hInet, hostW.c_str(), port, nullptr, nullptr, INTERNET_SERVICE_HTTP, 0,
                                       (DWORD_PTR)ctx.get());
    if (!hConn) {
        DWORD e = GetLastError();
        InternetCloseHandle(hInet);
        if (e == ERROR_INTERNET_TIMEOUT) fail("请求超时");
        else if (e == ERROR_INTERNET_NAME_NOT_RESOLVED) fail("无法解析服务器地址");
        else fail("无法连接 DeepSeek");
        return;
    }
    DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_KEEP_CONNECTION;
    if (secure) flags |= INTERNET_FLAG_SECURE;
    HINTERNET hReq = HttpOpenRequestW(hConn, L"POST", pathW.c_str(), nullptr, nullptr, nullptr, flags,
                                      (DWORD_PTR)ctx.get());
    if (!hReq) {
        InternetCloseHandle(hConn);
        InternetCloseHandle(hInet);
        fail("无法建立请求");
        return;
    }
    if (!HttpSendRequestW(hReq, hdr.c_str(), (DWORD)-1L, (LPVOID)body.data(), (DWORD)body.size())) {
        DWORD e = GetLastError();
        InternetCloseHandle(hReq);
        InternetCloseHandle(hConn);
        InternetCloseHandle(hInet);
        if (e == ERROR_INTERNET_TIMEOUT) fail("请求超时");
        else if (e == ERROR_INTERNET_NAME_NOT_RESOLVED) fail("无法解析服务器地址");
        else fail("无法连接 DeepSeek");
        return;
    }
    DWORD status = 0, slen = sizeof(status);
    HttpQueryInfoW(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &slen, nullptr);
    if (status >= 400) {
        std::string msg;
        switch (status) {
            case 400: msg = "请求格式错误"; break;
            case 401: msg = "API Key 无效"; break;
            case 402: msg = "DeepSeek 余额不足"; break;
            case 403: msg = "无权限访问该模型"; break;
            case 404: msg = "模型名不对或接口不存在"; break;
            case 422: msg = "请求参数错误"; break;
            case 429: msg = "请求过于频繁，请稍后再试"; break;
            case 500: msg = "DeepSeek 服务端出错"; break;
            case 503: msg = "DeepSeek 服务繁忙，请稍后再试"; break;
            default: msg = "HTTP " + std::to_string(status); break;
        }
        InternetCloseHandle(hReq);
        InternetCloseHandle(hConn);
        InternetCloseHandle(hInet);
        fail(msg);
        return;
    }
    // 读 SSE 流
    std::string pending;
    std::string full;
    long long usageIn = -1, usageOut = -1;
    bool done = false;
    DWORD got = 0;
    char buf[4096];
    ULONGLONG start = GetTickCount64();
    bool netErr = false;
    while (!done && !canceled()) {
        if (GetTickCount64() - start > 90000ULL) {
            netErr = true;
            break;
        }
        got = 0;
        if (!InternetReadFile(hReq, buf, sizeof(buf), &got)) {
            netErr = true;
            break;
        }
        if (got == 0) break;
        pending.append(buf, got);
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("data:", 0) != 0) continue;
            std::string data = transTrimAscii(line.substr(5));
            if (data.empty()) continue;
            if (data == "[DONE]") {
                done = true;
                break;
            }
            js::Value v = js::Value::parse(data, nullptr);
            const js::Value* er = v.find("error");
            if (er && er->type == js::Value::Type::Obj) {
                const js::Value* m = er->find("message");
                if (m && m->type == js::Value::Type::Str && !m->str.empty()) {
                    netErr = true;
                    pending = m->str;
                    break;
                }
            }
            const js::Value* uv = v.find("usage");
            if (uv && uv->type == js::Value::Type::Obj) {
                const js::Value* pt = uv->find("prompt_tokens");
                const js::Value* ct = uv->find("completion_tokens");
                if (pt && pt->type == js::Value::Type::Num && ct && ct->type == js::Value::Type::Num) {
                    usageIn = (long long)pt->num;
                    usageOut = (long long)ct->num;
                }
            }
            const js::Value* choices = v.find("choices");
            if (choices && choices->type == js::Value::Type::Arr && !choices->arr.empty()) {
                const js::Value* delta = choices->arr[0].find("delta");
                if (delta) {
                    const js::Value* content = delta->find("content");
                    if (content && content->type == js::Value::Type::Str && !content->str.empty()) {
                        full += content->str;
                        // 去掉开头的空白
                        size_t s = full.find_first_not_of(" \t\r\n");
                        std::string piece = s == std::string::npos ? std::string() : full.substr(s);
                        std::lock_guard<std::mutex> lk(ctx->mu);
                        if (ctx->alive.load() && ctx->active == rid) {
                            ctx->out = piece;
                            ctx->dirty.store(true);
                        }
                    }
                }
            }
        }
    }
    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    if (canceled()) return;
    // 对齐原版 record_usage：官方 DeepSeek 返回的官方接口 token 用量才累计
    if (usageIn >= 0 && usageOut >= 0) usageRecord(base, usageIn, usageOut);
    if (netErr) {
        if (pending.find("{") == std::string::npos && pending.find(' ') == std::string::npos && pending.size() <= 8)
            pending = "服务返回错误";
        fail(pending.empty() ? "网络错误" : pending);
        return;
    }
    std::string finalOut = transTrimAscii(full);
    if (finalOut.empty()) {
        fail("DeepSeek 未返回译文");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (ctx->alive.load() && ctx->active == rid) {
            ctx->out = finalOut;
            ctx->state = 2;
            ctx->dirty.store(true);
        }
    }
}

LRESULT CALLBACK Island::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Island* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (Island*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->hwnd_ = h;
    } else {
        self = (Island*)GetWindowLongPtrW(h, GWLP_USERDATA);
    }
    if (!self) return DefWindowProcW(h, msg, wp, lp);
    return self->handle(msg, wp, lp);
}

LRESULT Island::handle(UINT msg, WPARAM wp, LPARAM lp) {
    // ShellHook 消息：任务栏闪烁 HSHELL_FLASH（0x8006）→ 交给消息提醒服务映射（同窗口 1.5s 内去重）
    if (shellHookMsg_ && msg == shellHookMsg_) {
        if ((int)wp == 0x8006 && lp) {
            HWND h = (HWND)lp;
            ULONGLONG nowMs = GetTickCount64();
            auto it = flashSeen_.find(h);
            if (it == flashSeen_.end() || nowMs - it->second >= 1500) {
                flashSeen_[h] = nowMs;
                if (flashSeen_.size() > 128) {
                    for (auto i2 = flashSeen_.begin(); i2 != flashSeen_.end();) {
                        if (nowMs - i2->second > 30000) i2 = flashSeen_.erase(i2);
                        else ++i2;
                    }
                }
                notify_.onFlash(h);
            }
        }
        return 0;
    }
    switch (msg) {
        case WM_APP + 130:  // 毛玻璃后台采样完成
            applyBackdropResult();
            return 0;
        case WM_APP + 131:  // 垂直同步帧节拍：按目标帧率触发重绘（滚动/动画防拍频抖动）
            tick(true);
            return 0;
        case WM_HOTKEY:
            onHotkey((int)wp);
            return 0;
        case WM_TIMER:
            if (wp == 1) {
                tick();
                // 查词弹窗：光标闪烁、同步状态自动隐藏、点击弹窗外（其他窗口）关闭
                if (lkOpen_) {
                    DWORD bk = (DWORD)(GetTickCount64() / 500);
                    if (lkEdit_ && bk != lkBlinkBucket_) {
                        lkBlinkBucket_ = bk;
                        paint();
                    }
                    if (lkSyncing_ && GetTickCount64() - lkSyncAt_ > 700) {
                        lkSyncing_ = false;
                        if (lkStatus_ == L"同步中…") lkStatus_.clear();
                        paint();
                    }
                    bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                    if (down && !lkMouseWasDown_) {
                        lkMouseWasDown_ = true;
                        POINT cur{};
                        GetCursorPos(&cur);
                        POINT cli = cur;
                        ScreenToClient(hwnd_, &cli);
                        float lx = cli.x / dpi_, ly = cli.y / dpi_;
                        if (!lookupInPopup(lx, ly) && WindowFromPoint(cur) != hwnd_) {
                            closeLookup();
                            paint();
                        }
                    } else if (!down) {
                        lkMouseWasDown_ = false;
                    }
                }
            } else if (wp == 2) {
                // 每秒只负责把岛重新顶回最上层；时钟/电量/背景刷新交给主定时器 tick 的 1fps 兜底帧，
                // 不再每秒无条件 relayout()+截屏+整窗重绘
                if (!clickThrough_)
                    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            } else if (wp == 3) {  // 托盘单击延迟触发（与双击区分）
                KillTimer(hwnd_, 3);
                togglePage(-1);
            }
            return 0;
        case WM_CLIPBOARDUPDATE:
            clipCapture();
            if (page_ == PAGE_CLIP && t_ > 0.5) {
                clipClampScroll();
                paint();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            if (clickThrough_) return 0;
            // 查词弹窗打开时优先拦截：弹窗内交给弹窗，点击弹窗外关闭弹窗（不穿透到下层）
            if (lkOpen_) {
                float plx = GET_X_LPARAM(lp) / dpi_, ply = GET_Y_LPARAM(lp) / dpi_;
                if (lookupInPopup(plx, ply)) {
                    lookupClick(plx, ply);
                } else {
                    closeLookup();
                    paint();
                }
                return 0;
            }
            // 导航栏编辑态：按住非主页页签 → 进入拖放换位（不拖整岛、不切页）
            if (navEdit_ && t_ > 0.5) {
                int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                int hit = navHit(mx / dpi_, my / dpi_);
                if (hit >= 0) {
                    int k = -1;
                    for (int j = 1; j < navCount_; ++j)
                        if (navOrder_[j] == hit) k = j;
                    if (k >= 0) {
                        navDragFrom_ = k;
                        pressed_ = false;
                        SetCapture(hwnd_);
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                        return 0;
                    }
                }
            }
            // 控制页滑块：按下即开始拖动（音量 / 亮度）
            if (expanded_ && t_ > 0.5 && page_ == PAGE_CTL && !ctlSub_) {
                float mx = GET_X_LPARAM(lp) / dpi_, my = GET_Y_LPARAM(lp) / dpi_;
                Box cb = islandBox();
                float ctop = cb.y + 54.0f, clx = cb.x + 12.0f, volW = 220.0f - 6.0f - 30.0f;
                float ddx = mx - (clx + 18.0f), ddy = my - (ctop + 17.0f);
                bool onMute = ddx * ddx + ddy * ddy <= 17.0f * 17.0f;
                if (!onMute && my >= ctop && my <= ctop + 34.0f && mx >= clx + 31.0f && mx <= clx + volW) {
                    ctlDrag_ = 1;
                    pressed_ = false;
                    SetCapture(hwnd_);
                    ctlSetVolumeAt(mx);
                    return 0;
                }
                if (my >= ctop + 76.0f && my <= ctop + 110.0f && mx >= clx && mx <= clx + 220.0f) {
                    ctlDrag_ = 2;
                    pressed_ = false;
                    SetCapture(hwnd_);
                    ctlSetBrightAt(mx);
                    return 0;
                }
            }
            if (expanded_ && t_ > 0.5 && page_ == PAGE_CTL && ctlSub_ == 3) {
                float mx = GET_X_LPARAM(lp) / dpi_, my = GET_Y_LPARAM(lp) / dpi_;
                Box cb = islandBox();
                float sx = cb.x + 12.0f, sw = cb.w - 24.0f, listY = cb.y + 54.0f + 36.0f;
                if (my >= listY && my <= listY + 206.0f && mx >= sx && mx <= sx + sw && !mixerRows_.empty()) {
                    int idx = (int)((my - listY + (float)ctlSubScroll_) / 40.0f);
                    if (idx >= 0 && idx < (int)mixerRows_.size()) {
                        const MixerSession& r = mixerRows_[idx];
                        float ry = listY - (float)ctlSubScroll_ + (float)idx * 40.0f;
                        float cy = ry + 20.0f;
                        // 应用图标（含 ±5 热区）→ 静音切换
                        float icx = sx + 2.0f + 10.0f + 13.0f;
                        float dx = mx - icx, dy = my - cy;
                        if (dx >= -18.0f && dx <= 18.0f && dy >= -18.0f && dy <= 18.0f) {
                            bool nm = !r.muted;
                            mixerRows_[idx].muted = nm;
                            if (nm && r.volume < 0.001f) {
                                // 保持原音量
                            }
                            audio_.mixerSetMute(r.pid, nm);
                            paint();
                            return 0;
                        }
                        float rowW = sw - 4.0f, pw = mixerPillW(rowW);
                        float px = (sx + sw - 2.0f) - pw - 8.0f;
                        if (mx >= px && mx <= px + pw && my >= cy - 13.0f && my <= cy + 13.0f) {
                            mixerDragPid_ = r.pid;
                            pressed_ = false;
                            SetCapture(hwnd_);
                            mixerSetAt(mx);
                            return 0;
                        }
                        return 0;
                    }
                }
                return 0;
            }
            // 主页音乐控制键 / 快捷操作：记录按压并捕获（对齐原版 Hoverable mousePressEvent：_press.to(1)，释放命中才 clicked）
            if (expanded_ && t_ > 0.5f && page_ == PAGE_HOME) {
                int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                float lx = mx / dpi_, ly = my / dpi_;
                HomeLayout H = homeLayout(islandBox());
                const MediaLayout& L = H.media;
                int mb = -1;
                if (lx >= L.ccx - 20.0f && lx <= L.ccx + 20.0f && ly >= L.btnCy - 20.0f && ly <= L.btnCy + 20.0f) mb = 1;
                else if (lx >= L.ccx - 45.0f - 17.0f && lx <= L.ccx - 45.0f + 17.0f && ly >= L.btnCy - 17.0f && ly <= L.btnCy + 17.0f) mb = 0;
                else if (lx >= L.ccx + 45.0f - 17.0f && lx <= L.ccx + 45.0f + 17.0f && ly >= L.btnCy - 17.0f && ly <= L.btnCy + 17.0f) mb = 2;
                if (mb >= 0) {
                    mediaPressBtn_ = mb;
                    pressed_ = false;
                    playDown_ = false;
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    SetCapture(hwnd_);
                    paint();
                    return 0;
                }
                for (int i = 0; i < 4; ++i) {
                    float ax = H.gridX + H.actX[i], ay = H.gridY + H.actY[i];
                    if (lx >= ax && lx <= ax + H.actW[i] && ly >= ay && ly <= ay + H.actH[i]) {
                        homeActPressIdx_ = i;
                        pressed_ = false;
                        playDown_ = false;
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        SetCapture(hwnd_);
                        paint();
                        return 0;
                    }
                }
            }
            // 主页小形象：对齐 PetWidget.mousePressEvent —— 按下瞬间 poke(dx/scale) + set_pressed(True)，
            // 按住期间不触发整岛拖动（pressed_=false + 不调用 startDrag）
            if (expanded_ && t_ > 0.5f && page_ == PAGE_HOME) {
                int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                float lx = mx / dpi_, ly = my / dpi_;
                HomeLayout H = homeLayout(islandBox());
                if (lx >= H.petX && lx <= H.petX + H.petW && ly >= H.petY && ly <= H.petY + H.petH) {
                    petPressing_ = true;
                    petHoverHome_ = true;
                    petNearHome_ = true;
                    pressed_ = false;
                    petHome_.poke((lx - H.petCx) / 2.3f);
                    petHome_.setPressed(true);
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    SetCapture(hwnd_);
                    paint();
                    return 0;
                }
            }
            {
                // 播放键点击要求按下与松开都在播放键上（对齐原版 pressed 区域判定）
                int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                playDown_ = !expanded_ && t_ < 0.5 && onPlayButton(mx / dpi_, my / dpi_);
            }
            startDrag();
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!tracking_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                tracking_ = true;
            }
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            // 按压状态自愈（对齐原版 _poll_hover）：左键早已松开却还挂着 pressed_ 时立刻清理，避免误拖
            if (pressed_ && !dragging_ && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                pressed_ = false;
                pressHeld_ = 0.0f;
                playDown_ = false;
                if (GetCapture() == hwnd_ && !petPressing_ && !ctlDrag_ && !mixerDragPid_ && navDragFrom_ < 0) ReleaseCapture();
            }
            if (mixerDragPid_ && page_ == PAGE_CTL && ctlSub_ == 3) {
                mixerSetAt(mx / dpi_);
                return 0;
            }
            if (ctlDrag_ && page_ == PAGE_CTL) {
                float lx = mx / dpi_;
                if (ctlDrag_ == 1) ctlSetVolumeAt(lx);
                else if (ctlDrag_ == 2) ctlSetBrightAt(lx);
                return 0;
            }
            if (lkOpen_) {
                float lx = mx / dpi_, ly = my / dpi_;
                float rx = lkX_, ry = lkY_;
                int hb = -1;
                if (lkPointIn(lx, ly, rx + LK_W - 42.0f, ry + 12.0f, 28.0f, 28.0f)) hb = 0;
                else if (lkPointIn(lx, ly, rx + LK_PAD, ry + LK_BTN_Y, LK_BTN_ADD_W, LK_BTN_H)) hb = 1;
                else if (lkPointIn(lx, ly, rx + LK_PAD + LK_BTN_ADD_W + 8.0f, ry + LK_BTN_Y, LK_BTN_SYNC_W, LK_BTN_H)) hb = 2;
                else if (lkPointIn(lx, ly, rx + LK_PAD, ry + LK_QUERY_Y, LK_W - LK_PAD * 2.0f, LK_QUERY_H)) hb = 3;
                if (hb != lkHoverBtn_) {
                    lkHoverBtn_ = hb;
                    paint();
                }
                SetCursor(LoadCursorW(nullptr, hb >= 0 ? IDC_HAND : IDC_ARROW));
                return 0;
            }
            // 导航栏编辑态拖放：滑到另一个页签上立即与它对调（主页固定不可换）
            if (navDragFrom_ >= 0) {
                int hit = navHit(mx / dpi_, my / dpi_);
                if (hit >= 0) {
                    int to = -1;
                    for (int j = 0; j < navCount_; ++j)
                        if (navOrder_[j] == hit) to = j;
                    if (to > 0 && to != navDragFrom_) {
                        reorderNav(navDragFrom_, to);
                        navDragFrom_ = to;
                        navHover_ = hit;
                        paint();
                    }
                }
                return 0;
            }
            if (pressed_) {
                POINT cur;
                GetCursorPos(&cur);
                dragTo(cur);
                if (dragging_) return 0;
            }
            Box b = islandBox();
            float lx = mx / dpi_, ly = my / dpi_;
            // 主页小形象：对齐 PetWidget mouseMove/enter/leave —— 移动时跟绘视线，悬停/靠近切换心情
            if (page_ == PAGE_HOME && t_ > 0.5f && expanded_) {
                HomeLayout H = homeLayout(b);
                float hpl = H.petX, hpw = H.petW, htop = H.petY, hph = H.petH;
                bool hoverNow = lx >= hpl && lx <= hpl + hpw && ly >= htop && ly <= htop + hph;
                bool nearNow = petPressing_ || (lx >= hpl - 24.0f && lx <= hpl + hpw + 24.0f && ly >= htop - 24.0f &&
                                                ly <= htop + hph + 24.0f);
                bool wasHover = petHoverHome_;
                bool nearChanged = nearNow != petNearHome_;
                petHoverHome_ = hoverNow;
                petNearHome_ = nearNow;
                if (hoverNow || petPressing_) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    paint();
                } else if (wasHover || nearChanged) {
                    if (wasHover && !navEdit_) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                    paint();
                }
            }
            // 实时字幕可点词悬停高亮
            if (page_ == PAGE_TRANS && transMode_ == 1 && t_ > 0.5f && !liveTokHits_.empty()) {
                int th = -1;
                for (int i = (int)liveTokHits_.size() - 1; i >= 0; --i) {
                    const auto& h = liveTokHits_[i];
                    if (lx >= h.x && lx <= h.x + h.w && ly >= h.y && ly <= h.y + h.h) {
                        th = i;
                        break;
                    }
                }
                if (th != liveTokHover_) {
                    liveTokHover_ = th;
                    paint();
                }
            }
            bool inside = insideShape(ox_ + lx, oy_ + ly);
            if (inside) {
                hovering_ = true;
                // 展开/收起由 pollHover 的悬停计时 + 弹簧动画驱动（对齐原版）
            }
            int cell = -1;
            if (page_ == PAGE_HOME && t_ > 0.9f) {
                HomeLayout H = homeLayout(b);
                for (int i = 0; i < 4; ++i) {
                    float ax = H.gridX + H.actX[i], ay = H.gridY + H.actY[i];
                    if (lx >= ax && lx <= ax + H.actW[i] && ly >= ay && ly <= ay + H.actH[i]) cell = i;
                }
            }
            if (cell != hoverCell_) {
                hoverCell_ = cell;
                if (t_ > 0.5) paint();
            }
            // 消息页：三张应用卡 / 全部已读按钮悬停
            {
                int mh = -1;
                if (page_ == PAGE_MSG && t_ > 0.5f) {
                    float tileX[3], tileY, tileW, tileH, cX, cY, cW, cH, lX, lY, lW, lH;
                    msgLayout(b, tileX, &tileY, tileW, tileH, cX, cY, cW, cH, lX, lY, lW, lH);
                    for (int i = 0; i < 3; ++i)
                        if (lx >= tileX[i] && lx <= tileX[i] + tileW && ly >= tileY && ly <= tileY + tileH) mh = i;
                    if (lx >= cX && lx <= cX + cW && ly >= cY && ly <= cY + cH) mh = 3;
                }
                if (mh != msgHover_) {
                    msgHover_ = mh;
                    if (t_ > 0.5) paint();
                }
            }
            if (page_ == PAGE_HOME && t_ > 0.85f) {
                HomeLayout H = homeLayout(b);
                const MediaLayout& L = H.media;
                bool mHover = lx >= L.cx0 && lx <= L.cx0 + L.cw && ly >= L.cy0 && ly <= L.cy0 + L.ch;
                if (mHover != mediaHoverHome_) {
                    mediaHoverHome_ = mHover;
                    paint();
                }
                int hb = -1;
                if (lx >= L.ccx - 20.0f && lx <= L.ccx + 20.0f && ly >= L.btnCy - 20.0f && ly <= L.btnCy + 20.0f) hb = 1;
                else if (lx >= L.ccx - 45.0f - 17.0f && lx <= L.ccx - 45.0f + 17.0f && ly >= L.btnCy - 17.0f && ly <= L.btnCy + 17.0f) hb = 0;
                else if (lx >= L.ccx + 45.0f - 17.0f && lx <= L.ccx + 45.0f + 17.0f && ly >= L.btnCy - 17.0f && ly <= L.btnCy + 17.0f) hb = 2;
                if (hb != mediaHoverBtn_) {
                    mediaHoverBtn_ = hb;
                    paint();
                }
            } else if (mediaHoverHome_ || mediaHoverBtn_ >= 0) {
                mediaHoverHome_ = false;
                mediaHoverBtn_ = -1;
            }
            // 快速启动页：顶部工具条按钮 / 卡片 / 右上角删除钮悬停
            if (page_ == PAGE_LAUNCH && t_ > 0.9f) {
                if (!launchLoaded_) loadLauncher();
                LaunchUi L = launchUi(b);
                int hb = -1;
                if (ly >= L.top && ly <= L.top + L.toolbarH) {
                    if (lx >= L.dockX && lx <= L.dockX + L.dockW) hb = 0;
                    else if (lx >= L.gearX && lx <= L.gearX + 28.0f) hb = 1;
                    else if (lx >= L.addAppX && lx <= L.addAppX + L.addAppW) hb = 2;
                    else if (lx >= L.addDirX && lx <= L.addDirX + L.addDirW) hb = 3;
                }
                bool dirty = false;
                if (hb != launchHover_) { launchHover_ = hb; dirty = true; }
                int hit = -1;
                bool delHot = false;
                const int total = (int)launchItems_.size();
                if (hb < 0 && ly >= L.gridY && ly <= L.gridY + L.viewH) {
                    for (int i = 0; i < total; ++i) {
                        int col = i % 4, row = i / 4;
                        float x = L.gridX + col * (L.cw + L.gap);
                        float y = L.gridY + row * (L.ch + L.gap) - launchScroll_;
                        if (lx >= x && lx <= x + L.cw && ly >= y && ly <= y + L.ch) {
                            hit = i;
                            delHot = (lx >= x + L.cw - 24.0f && lx <= x + L.cw - 5.0f &&
                                      ly >= y + 5.0f && ly <= y + 24.0f);
                            break;
                        }
                    }
                }
                if (hit != launchCell_ || delHot != launchDelHot_) {
                    launchCell_ = hit;
                    launchDelHot_ = delHot;
                    dirty = true;
                }
                if (dirty && t_ > 0.5) paint();
            } else if (launchCell_ != -1 || launchHover_ != -1 || launchDelHot_) {
                launchCell_ = -1;
                launchHover_ = -1;
                launchDelHot_ = false;
            }
            // 控制页：右列卡片悬停
            if (page_ == PAGE_CTL && t_ > 0.9f) {
                const float ctop = b.y + 54.0f;
                const float clx = b.x + 12.0f, cleftW = 220.0f;
                const float cardW = (286.0f - 8.0f) / 2.0f;
                int h2 = -1, moreH = -1;
                if (ctlSub_) {
                    const float sx = b.x + 12.0f, sw = b.w - 24.0f, stop = b.y + 54.0f;
                    if (ctlSub_ == 3) {
                        if (ly >= stop && ly <= stop + 30.0f) {
                            float dx = lx - (sx + 15.0f), dy = ly - (stop + 15.0f);
                            if (dx * dx + dy * dy <= 16.0f * 16.0f) h2 = -2;
                        } else if (lx >= sx && lx <= sx + sw) {
                            const float listY = stop + 36.0f, listH = 206.0f;
                            if (ly >= listY && ly <= listY + listH && !mixerRows_.empty()) {
                                int idx = (int)((ly - listY + (float)ctlSubScroll_) / 40.0f);
                                if (idx >= 0 && idx < (int)mixerRows_.size()) h2 = idx;
                            }
                        }
                    } else if (ly >= stop && ly <= stop + 30.0f) {
                        float dx = lx - (sx + 15.0f), dy = ly - (stop + 15.0f);
                        float swX = sx + sw - 44.0f;
                        if (dx * dx + dy * dy <= 16.0f * 16.0f) h2 = -2;
                        else if (lx >= swX - 4.0f && lx <= sx + sw + 4.0f) h2 = -3;
                        else if (ctlSub_ == 2 && lx >= swX - 40.0f && lx <= swX - 6.0f) h2 = -4;
                    } else if (lx >= sx && lx <= sx + sw) {
                        const float listY = stop + 36.0f, listH = 206.0f;
                        if (ly >= listY && ly <= listY + listH) {
                            std::vector<CtlRow> rows;
                            std::wstring hint;
                            ctlBuildRows(rows, hint);
                            float y = listY - (float)ctlSubScroll_;
                            int idx = 0;
                            for (const auto& r : rows) {
                                if (ly >= y && ly < y + r.h) {
                                    if (r.kind != 0 && r.kind != -1 && r.kind != 7) h2 = idx;
                                    break;
                                }
                                y += r.h;
                                ++idx;
                            }
                        } else {
                            float moreY = listY + listH + 6.0f + 22.0f;
                            if (ly >= moreY && ly <= moreY + 36.0f) h2 = -5;
                        }
                    }
                } else {
                    ClashSnapshot cs = clash_.state();
                    float volW = cleftW - 6.0f - 30.0f;
                    if (lx >= clx + volW + 6.0f && lx <= clx + cleftW && ly >= ctop && ly <= ctop + 34.0f) {
                        h2 = -8;
                    } else if (cs.ok && lx >= clx + cleftW - 38.0f && lx <= clx + cleftW - 10.0f &&
                               ly >= ctop + 128.0f && ly <= ctop + 156.0f) {
                        h2 = 9;
                    } else {
                        int visIds[6], visCount = 0;
                        ctlVisibleTiles(cs.ok, visIds, visCount);
                        for (int vi = 0; vi < visCount; ++vi) {
                            int id = visIds[vi];
                            float x, y;
                            ctlTilePos(b.x, b.y, cs.ok, vi, x, y);
                            if (lx >= x && lx <= x + cardW && ly >= y && ly <= y + 52.0f) {
                                h2 = id;
                                if (id == 0 || id == 1) {
                                    if (lx >= x + cardW - 31.0f) moreH = id;
                                }
                                break;
                            }
                        }
                    }
                }
                if (ctlSub_) {
                    if (h2 != ctlRowHover_) {
                        ctlRowHover_ = h2;
                        if (t_ > 0.5) paint();
                    }
                } else if (h2 != ctlHover_ || moreH != ctlMoreHover_) {
                    ctlHover_ = h2;
                    ctlMoreHover_ = moreH;
                    if (t_ > 0.5) paint();
                }
            } else if (ctlHover_ != -1 || ctlMoreHover_ != -1) {
                ctlHover_ = -1;
                ctlMoreHover_ = -1;
                if (ctlRowHover_ != -1 && !ctlSub_) ctlRowHover_ = -1;
            }
            // 天气页：城市胶囊 / 加号 / 刷新 悬停
            if (page_ == PAGE_WEATHER && t_ > 0.9f) {
                const float wtop = b.y + 54.0f;
                std::vector<WeatherData> list = weatherList();
                WeatherHead hd = weatherHeadLayout(b.x, b.w, wtop, list);
                int ch = -1, ch2 = -1;
                for (size_t i = 0; i < hd.cx.size(); ++i) {
                    if (lx >= hd.cx[i] && lx <= hd.cx[i] + hd.cw[i] && ly >= wtop && ly <= wtop + 30.0f) {
                        ch = (int)i;
                        break;
                    }
                }
                if (ch < 0 && !addCityMode_ && lx >= hd.addX && lx <= hd.addX + hd.addW && ly >= wtop &&
                    ly <= wtop + 30.0f)
                    ch2 = 1;
                float dx = lx - hd.refreshX, dy = ly - (wtop + 15.0f);
                if (ch < 0 && dx * dx + dy * dy <= 15.0f * 15.0f) ch2 = 2;
                if (ch != weatherHover_ || ch2 != weatherHover2_) {
                    weatherHover_ = ch;
                    weatherHover2_ = ch2;
                    if (t_ > 0.5) paint();
                }
            } else if (weatherHover_ != -1 || weatherHover2_ != -1) {
                weatherHover_ = -1;
                weatherHover2_ = -1;
            }
            // 股票页：市场页签 / 添加 / 刷新 / 自选行 悬停
            if (page_ == PAGE_STOCK && t_ > 0.9f) {
                if (!stockLoaded_) stockLoadWatch();
                const float lx0 = b.x + 12.0f, top = b.y + 54.0f, W = b.w - 24.0f;
                int h = -1;
                for (int i = 0; i < 3; ++i) {
                    float x = lx0 + i * 54.0f;
                    if (lx >= x && lx <= x + 50.0f && ly >= top && ly <= top + 30.0f) {
                        h = i;
                        break;
                    }
                }
                if (h < 0 && !stockAddMode_) {
                    float dx = lx - (lx0 + 186.0f), dy = ly - (top + 15.0f);
                    if (dx * dx + dy * dy <= 15.0f * 15.0f) h = 3;
                }
                if (h < 0) {
                    float dx = lx - (b.x + b.w - 30.0f), dy = ly - (top + 15.0f);
                    if (dx * dx + dy * dy <= 15.0f * 15.0f) h = 4;
                }
                if (h < 0 && stockAddMode_) {
                    int visibleRows = (std::max)(1, (int)((stockContentHeight() - 66.0f) / 50.0f));
                    float listY = top + 40.0f, viewH = visibleRows * 50.0f;
                    if (ly >= listY && ly <= listY + viewH && lx >= lx0 && lx <= lx0 + W) {
                        int row = (int)((ly - listY + stockScroll_) / 50.0f);
                        if (row >= 0 && row < (int)stockSearchRes_.size()) h = 5 + row;
                    }
                } else if (h < 0 && !stockAddMode_) {
                    std::vector<int> ids;
                    for (int i = 0; i < (int)stockWatch_.size(); ++i)
                        if (stockMarketMatch(stockWatch_[i], stockMarket_)) ids.push_back(i);
                    int visibleRows = (std::max)(1, (int)((stockContentHeight() - 66.0f) / 50.0f));
                    float listY = top + 40.0f, viewH = visibleRows * 50.0f;
                    if (ly >= listY && ly <= listY + viewH && lx >= lx0 && lx <= lx0 + W) {
                        int row = (int)((ly - listY + stockScroll_) / 50.0f);
                        if (row >= 0 && row < (int)ids.size()) h = 5 + row;
                    }
                }
                if (h != stockHover_) {
                    stockHover_ = h;
                    if (t_ > 0.5) paint();
                }
            } else if (stockHover_ != -1) {
                stockHover_ = -1;
            }
            // 用量页：仅右上刷新按钮悬停（卡片与标签不可交互，对齐原版）
            if (page_ == PAGE_USAGE && t_ > 0.9f) {
                const float lx0 = b.x + 12.0f, top = b.y + 54.0f;
                int h = -1;
                float dx = lx - (b.x + b.w - 30.0f), dy = ly - (top + 15.0f);
                if (dx * dx + dy * dy <= 15.0f * 15.0f) h = 0;
                (void)lx0;
                if (h != usageHover_) {
                    usageHover_ = h;
                    if (t_ > 0.5) paint();
                }
            } else if (usageHover_ != -1) {
                usageHover_ = -1;
            }
            // 待办页：添加 / 输入框 / 行内按钮 / 清除已完成 悬停
            if (page_ == PAGE_TODO && t_ > 0.9f) {
                TodoLayout L = todoLayout(b);
                int h1 = -1, h2 = -1;
                bool inCardRow = (ly >= L.cardY + 8.0f && ly <= L.cardY + 40.0f);
                if (inCardRow) {
                    if (lx >= L.btnX && lx <= L.btnX + L.btnW) h2 = 0;
                    else if (lx >= L.edX && lx <= L.edX + L.edW) h2 = 2;
                    else if (lx >= L.dueX && lx <= L.dueX + L.dueW) h2 = 3;
                } else if (ly >= L.footY && ly <= L.footY + L.footH && lx >= L.clearX && lx <= L.clearX + L.clearW) {
                    h2 = 1;
                } else if (ly >= L.listY && ly <= L.listY + L.listH) {
                    std::vector<int> order = todoSorted();
                    float y = L.listY - todoScroll_;
                    for (size_t row = 0; row < order.size(); ++row) {
                        const TodoItem& it = todos_[order[row]];
                        float rh = todoRowHeight(it);
                        if (ly >= y && ly <= y + rh) {
                            float ccx = L.x + 20.0f;
                            float trashCx = L.x + L.w - 17.0f, pinCx = trashCx - 26.0f;
                            float timerCx = pinCx - 26.0f;
                            if (lx >= ccx - 13 && lx <= ccx + 13) h1 = (int)row * 4 + 0;
                            else if (lx >= pinCx - 12 && lx <= pinCx + 12) h1 = (int)row * 4 + 1;
                            else if (lx >= trashCx - 12 && lx <= trashCx + 12) h1 = (int)row * 4 + 2;
                            else if (lx >= timerCx - 12 && lx <= timerCx + 12) h1 = (int)row * 4 + 3;
                            break;
                        }
                        y += rh + 6.0f;
                    }
                }
                if (h1 != todoHover_ || h2 != todoHover2_) {
                    todoHover_ = h1;
                    todoHover2_ = h2;
                    if (t_ > 0.5) paint();
                }
            } else if (todoHover_ != -1 || todoHover2_ != -1) {
                todoHover_ = -1;
                todoHover2_ = -1;
            }
            // 日程页：顶栏按钮 / 月历格 / 表单 / 行内删除按钮 悬停
            if (page_ == PAGE_SCHEDULE && t_ > 0.9f) {
                SchedLayout L = schedLayout(b);
                int hb = -1;
                if (ly >= L.headY && ly <= L.headY + L.headH) {
                    if (lx >= L.prevX && lx <= L.prevX + 28.0f) hb = 0;
                    else if (lx >= L.nextX && lx <= L.nextX + 28.0f) hb = 1;
                    else if (lx >= L.todayX && lx <= L.todayX + L.todayW) hb = 2;
                    else if (lx >= L.icsX && lx <= L.icsX + L.icsW) hb = 3;
                }
                int hr = -1, hc = -1;
                if (hb < 0) {
                    const float HEAD = 20.0f, ROWH = 27.0f;
                    float gy = L.gridY + HEAD;
                    if (ly >= gy && ly < gy + 6 * ROWH && lx >= L.gridX && lx < L.gridX + L.gridW) {
                        int r = (int)((ly - gy) / ROWH), c = (int)((lx - L.gridX) / (L.gridW / 7.0f));
                        if (r >= 0 && r < 6 && c >= 0 && c < 7 && calWeeks_[r][c]) {
                            hr = r;
                            hc = c;
                        }
                    }
                }
                if (hb < 0 && ly >= L.formY + 8.0f && ly <= L.formY + 40.0f && lx >= L.addX &&
                    lx <= L.addX + L.addW)
                    hb = 4;
                if (hb < 0 && ly >= L.listY && ly <= L.listY + L.listH) {
                    std::vector<int> evs = schedEventsOnSel();
                    float y = L.listY - schedScroll_;
                    for (size_t row = 0; row < evs.size(); ++row) {
                        if (ly >= y && ly <= y + 36.0f) {
                            float trCx = L.x + L.w - 17.0f;
                            if (lx >= trCx - 13.0f && lx <= trCx + 13.0f) hb = 5 + (int)row;
                            break;
                        }
                        y += 42.0f;
                    }
                }
                if (hb != schedHoverBtn_ || hr != calHoverR_ || hc != calHoverC_) {
                    schedHoverBtn_ = hb;
                    calHoverR_ = hr;
                    calHoverC_ = hc;
                    if (t_ > 0.5) paint();
                }
            } else if (schedHoverBtn_ != -1 || calHoverR_ != -1) {
                schedHoverBtn_ = -1;
                calHoverR_ = -1;
                calHoverC_ = -1;
            }
            // 专注页：开始/暂停、重置、切换阶段、喝水、延后、起身了 悬停 + 预设条/预设列表
            if (page_ == PAGE_FOCUS && t_ > 0.9f) {
                FocusLayout L = focusLayout(b);
                int hf = -1;
                auto inR = [&](float x, float y, float w, float h) {
                    return lx >= x && lx <= x + w && ly >= y && ly <= y + h;
                };
                auto inC = [&](float cx, float cy, float r) {
                    float dx = lx - cx, dy = ly - cy;
                    return dx * dx + dy * dy <= r * r;
                };
                if (focusPresetOpen_) {
                    if (focusPresetEdit_ != -1) {
                        FpeLayout F = fpeLayout(b.x, b.y, b.w);
                        int nb = 0;
                        if (inR(F.x0, F.hdrY, 28.0f, 28.0f)) nb = 1;
                        else if (focusPresetEdit_ >= 0 && inR(F.delX, F.btnY, F.delW, 30.0f)) nb = 2;
                        else if (inR(F.saveX, F.btnY, F.saveW, 30.0f)) nb = 3;
                        else if (inR(F.stepX + 2.0f, F.row1Y + 2.0f, 26.0f, 26.0f) && fpeFocus_ > 1) nb = 4;
                        else if (inR(F.stepX + F.stepW - 28.0f, F.row1Y + 2.0f, 26.0f, 26.0f) && fpeFocus_ < 180) nb = 5;
                        else if (inR(F.stepX + 2.0f, F.row2Y + 2.0f, 26.0f, 26.0f) && fpeBreak_ > 1) nb = 6;
                        else if (inR(F.stepX + F.stepW - 28.0f, F.row2Y + 2.0f, 26.0f, 26.0f) && fpeBreak_ < 60) nb = 7;
                        if (nb != focusPresetHoverBtn_) {
                            focusPresetHoverBtn_ = nb;
                            if (t_ > 0.5) paint();
                        }
                        if (focusHover_ != -1) focusHover_ = -1;
                        return 0;
                    }
                    bool nBack = inR(b.x + 12.0f, b.y + 54.0f, 28.0f, 28.0f);
                    int nRow = -1, nEdit = -1;
                    bool nAdd = false;
                    if (!nBack) {
                        auto ps = focusPresets();
                        const float x0 = b.x + 12.0f, w = b.w - 24.0f, y0 = b.y + 54.0f;
                        const float rowsY = y0 + 33.0f, hintTop = y0 + 372.0f - 10.0f - 30.0f - 5.0f - 16.0f;
                        for (size_t i = 0; i < ps.size(); ++i) {
                            float y = rowsY + (float)i * 44.0f;
                            if (y + 42.0f > hintTop - 4.0f) break;
                            if (lx >= x0 && lx <= x0 + w && ly >= y && ly <= y + 42.0f) {
                                nRow = (int)i;
                                if (lx >= x0 + w - 34.0f) nEdit = (int)i;
                                break;
                            }
                        }
                        float addY = y0 + 372.0f - 10.0f - 30.0f;
                        if (nRow < 0) {
                            std::wstring al = ps.size() < 6 ? L"添加新预设" : L"已达最多 6 组";
                            float aw = gfx_.textWidth(al, 12.5f, 500) + 26.0f + 20.0f;
                            nAdd = inR(x0, addY, aw, 30.0f);
                        }
                    }
                    if (nBack != focusPresetBackHot_ || nRow != focusPresetHoverRow_ || nEdit != focusPresetEditRow_ ||
                        nAdd != focusPresetAddHot_) {
                        focusPresetBackHot_ = nBack;
                        focusPresetHoverRow_ = nRow;
                        focusPresetEditRow_ = nEdit;
                        focusPresetAddHot_ = nAdd;
                        if (t_ > 0.5) paint();
                    }
                    if (focusHover_ != -1) focusHover_ = -1;
                } else if (inR(L.btnToggleX, L.btnY - 3.0f, L.btnToggleW, 36.0f)) hf = 0;
                else if (inC(L.btnResetX + 15.0f, L.btnY + 15.0f, 15.0f)) hf = 1;
                else if (inC(L.btnSkipX + 15.0f, L.btnY + 15.0f, 15.0f)) hf = 2;
                else if (focusDoneTodoVisible() && inR(L.doneX, L.doneY, L.doneW, L.doneH)) hf = 6;
                else if (inR(L.wBtnX, L.wBtnY, L.wBtnW, 28.0f) && focusCfgBool("health.water_enabled", true)) hf = 3;
                else if (inR(L.sSnoozeX, L.sBtnY, L.sSnoozeW, 28.0f) && focusCfgBool("health.sit_enabled", true)) hf = 4;
                else if (inR(L.sStandX, L.sBtnY, L.sStandW, 28.0f) && focusCfgBool("health.sit_enabled", true)) hf = 5;
                if (!focusPresetOpen_) {
                    if (hf != focusHover_) {
                        focusHover_ = hf;
                        if (t_ > 0.5) paint();
                    }
                    bool barHot = (hf < 0) && inR(L.presetX, L.presetY, L.presetW, L.presetH);
                    if (barHot != focusPresetBarHot_) {
                        focusPresetBarHot_ = barHot;
                        if (t_ > 0.5) paint();
                    }
                }
            } else if (focusHover_ != -1 || focusPresetBarHot_ || focusPresetOpen_) {
                focusHover_ = -1;
                focusPresetBarHot_ = false;
                focusPresetOpen_ = false;
                focusPresetEndNameFocus();
                focusPresetEdit_ = -1;
                focusPresetHoverBtn_ = 0;
                focusPresetHoverRow_ = focusPresetEditRow_ = -1;
                focusPresetBackHot_ = focusPresetAddHot_ = false;
            }
            // 剪贴板页悬停
            if (t_ > 0.5f && page_ == PAGE_CLIP) {
                ClipLayout L = clipLayout(b);
                int hn = -1, part = 0;
                if (lx >= L.clearX && lx <= L.clearX + L.clearW && ly >= L.clearY && ly <= L.clearY + L.clearH) {
                    hn = -2;
                    part = 3;
                } else if (ly >= L.areaY && ly <= L.areaY + L.areaH && lx >= L.listX - 2 && lx <= L.listX + L.listW + 2) {
                    int n = (int)clips_.size();
                    float ry = ly - (L.areaY + 2.0f) + clipScroll_;
                    if (ry >= 0) {
                        int row = (int)(ry / (L.rowH + 20.0f));
                        float inRow = ry - (float)row * (L.rowH + 20.0f);
                        if (inRow <= L.rowH) {
                            for (int c = 0; c < 2; ++c) {
                                float cx = L.listX + (float)c * (L.colW + 22.0f);
                                if (lx >= cx && lx <= cx + L.colW) {
                                    int flat = row * 2 + c;
                                    if (flat < n) {
                                        hn = flat;
                                        float cy = L.areaY + 2.0f - clipScroll_ + (float)row * (L.rowH + 20.0f);
                                        if (lx >= cx + L.colW - 66.0f && lx <= cx + L.colW - 40.0f && ly >= cy + L.rowH - 34.0f &&
                                            ly <= cy + L.rowH - 8.0f)
                                            part = 1;
                                        else if (lx >= cx + L.colW - 36.0f && lx <= cx + L.colW - 10.0f &&
                                                 ly >= cy + L.rowH - 34.0f && ly <= cy + L.rowH - 8.0f)
                                            part = 2;
                                        else
                                            part = 0;
                                    }
                                }
                            }
                        }
                    }
                }
                if (hn != clipHoverN_ || part != clipHoverPart_) {
                    clipHoverN_ = hn;
                    clipHoverPart_ = part;
                    paint();
                }
            } else if (clipHoverN_ != -1) {
                clipHoverN_ = -1;
                clipHoverPart_ = 0;
            }
            // 翻译页悬停
            if (t_ > 0.5f && page_ == PAGE_TRANS) {
                TransLayout L = transLayout(b);
                int ht = -1;
                if (ly >= L.segY && ly <= L.segY + L.segH && lx >= L.segX && lx <= L.segX + L.segW) {
                    ht = (int)((lx - L.segX) / (L.segW / 3.0f));
                    if (ht > 2) ht = 2;
                } else if (transMode_ == 0) {
                    bool hasIn = !strAllBlank(transInput_);
                    if (hasIn && lx >= L.inClearX && lx <= L.inClearX + 24.0f && ly >= L.inClearY && ly <= L.inClearY + 24.0f)
                        ht = 7;
                    else if (lx >= L.inX && lx <= L.inX + L.inW && ly >= L.inY && ly <= L.inY + L.inH)
                        ht = 3;
                    else if (ly >= L.goY && ly <= L.goY + L.btnH && lx >= L.goX && lx <= L.goX + L.goW && !transBusy_)
                        ht = 4;
                    else if (ly >= L.goY && ly <= L.goY + L.btnH && lx >= L.clipX && lx <= L.clipX + L.clipW)
                        ht = 5;
                    else if (ly >= L.langY && ly <= L.langY + L.langH && lx >= L.langX &&
                             lx <= L.langX + L.langW)
                        ht = 8;
                    else if (lx >= L.copyX && lx <= L.copyX + 30.0f && ly >= L.copyY && ly <= L.copyY + 30.0f)
                        ht = 6;
                } else if (transMode_ == 2) {
                    if (ly >= L.wbSearchY && ly <= L.wbSearchY + L.wbSearchH && lx >= L.wbSearchX &&
                        lx <= L.wbSearchX + L.wbSearchW)
                        ht = 10;
                    else if (ly >= L.wbRowY && ly <= L.wbRowY + L.wbRowH2) {
                        if (lx >= L.wbSyncX && lx <= L.wbSyncX + L.wbSyncW) ht = 11;
                        else if (lx >= L.wbExportX && lx <= L.wbExportX + L.wbExportW) ht = 12;
                        else if (lx >= L.wbAutoX && lx <= L.wbAutoX + L.wbAutoW) ht = 13;
                    }
                }
                if (ht != transHover_) {
                    transHover_ = ht;
                    paint();
                }
                // 单词本列表行悬停 / 删除按钮热区
                {
                    int hr2 = -1;
                    bool dhot = false;
                    if (transMode_ == 2 && ly >= L.wbListY && ly <= L.wbListY + L.wbListH && lx >= L.wbListX &&
                        lx <= L.wbListX + L.wbListW) {
                        int n = (std::min)((int)wbCards_.size(), 200);
                        float ry = ly - L.wbListY + wbScroll_;
                        if (ry >= 0.0f) {
                            int row = (int)(ry / 56.0f);
                            float inRow = ry - (float)row * 56.0f;
                            if (row >= 0 && row < n && inRow <= 50.0f) {
                                hr2 = row;
                                float dcx = L.wbListX + 1.0f + (L.wbListW - 2.0f) - 19.0f;
                                float dcy = L.wbListY + (float)row * 56.0f - wbScroll_ + 1.0f + 24.0f;
                                float ddx = lx - dcx, ddy = ly - dcy;
                                dhot = (ddx * ddx + ddy * ddy <= 13.0f * 13.0f);
                            }
                        }
                    }
                    if (hr2 != wbHoverRow_ || dhot != wbDelHot_) {
                        wbHoverRow_ = hr2;
                        wbDelHot_ = dhot;
                        paint();
                    }
                }
                int lhv = -1;
                if (transMode_ == 1) {
                    auto in = [&](float x, float y, float w, float h) {
                        return lx >= x && lx <= x + w && ly >= y && ly <= y + h;
                    };
                    if (in(L.lvStartX, L.lvStartY, L.lvStartW, L.lvStartH)) lhv = 0;
                    else if (L.lvShowDl && in(L.lvDlX, L.lvDlY, L.lvDlW, L.lvDlH)) lhv = 7;
                    else if (in(L.lvCheckX, L.lvCheckY, L.lvCheckW, L.lvCheckH)) lhv = 2;
                    else if (in(L.lvOvlX, L.lvOvlY, L.lvOvlW, L.lvOvlH)) lhv = 8;
                    else if (in(L.lvClearX, L.lvClearY, L.lvClearS, L.lvClearS)) lhv = 1;
                    else if (in(L.lvSrcX + 66.0f, L.lvSrcY, L.lvSrcW - 66.0f, L.lvSrcH)) {
                        float segX = L.lvSrcX + 66.0f, half = (L.lvSrcW - 66.0f) * 0.5f;
                        lhv = (lx >= segX + half) ? 4 : 3;
                    } else if (in(L.lvDevX, L.lvDevY, L.lvDevW, L.lvDevH)) lhv = 5;
                    else if (liveScroll_ > 4.0f && in(L.lvJumpX, L.lvJumpY, L.lvJumpW, L.lvJumpH)) lhv = 6;
                }
                if (lhv != liveHover_) {
                    liveHover_ = lhv;
                    paint();
                }
            } else if (transHover_ != -1) {
                transHover_ = -1;
                if (liveHover_ != -1) liveHover_ = -1;
            }
            // 顶部页签 / 齿轮悬停
            {
                int nh = -2;
                if (t_ > 0.9f) nh = navHit(lx, ly);
                if (nh != navHover_) {
                    int oldNh = navHover_;
                    navHover_ = nh;
                    // 对齐 _on_nav_hint：图标悬停 420ms 后显示页名气泡，离开即收起
                    if (nh >= 0 && nh < PAGE_COUNT) {
                        navTipIdx_ = nh;
                        navTipLabel_ = kPageTitles[nh];
                        navTipAt_ = nowSeconds() + 0.42;
                        navTipShown_ = false;
                    } else if (oldNh >= 0) {
                        clearHint();
                    }
                    if (t_ > 0.5) paint();
                }
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            tracking_ = false;
            hovering_ = false;
            liveHover_ = -1;
            hoverCell_ = -1;
            wbHoverRow_ = -1;
            wbDelHot_ = false;
            mediaHoverHome_ = false;
            mediaHoverBtn_ = -1;
            mediaPressBtn_ = -1;
            homeActPressIdx_ = -1;
            // 对齐 nav._poll_cursor：鼠标离开客户区视为离开图标，收掉页名气泡
            if (navHover_ >= 0) clearHint();
            navHover_ = -2;
            bool wasPetHover = petHoverHome_;
            petHoverHome_ = false;
            if (wasPetHover && !navEdit_) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            if (!petPressing_ && petNearHome_) {
                petNearHome_ = false;
                if (page_ == PAGE_HOME && expanded_) paint();
            }
            if (!(forceExpand_ || pinned_ || hotkeyPin_ || focusLock_ || addCityMode_ || stockAddMode_ || todoEdit_ >= 0 ||
                  schedEdit_ >= 0 || transEditing_ || focusPresetEdit_ >= 0)) {
                navEdit_ = false;
                navDragFrom_ = -1;
                if (todoEdit_ >= 0) todoEndEdit();
                if (schedEdit_ >= 0) schedEndEdit();
                if (transEditing_) transEndEdit();
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int d = GET_WHEEL_DELTA_WPARAM(wp);
            if (t_ > 0.5 && expanded_ && page_ == PAGE_CTL && ctlSub_) {
                float total = 0.0f;
                if (ctlSub_ == 3) {
                    total = (std::max)(1.0f, (float)mixerRows_.size() * 40.0f);
                } else {
                    std::vector<CtlRow> rows;
                    std::wstring hint;
                    ctlBuildRows(rows, hint);
                    for (const auto& r : rows) total += r.h;
                }
                float maxS = (std::max)(0.0f, total - 206.0f);
                int ns = ctlSubScroll_ - (d > 0 ? 40 : -40);
                ns = (int)clampf((float)ns, 0.0f, maxS);
                if (ns != ctlSubScroll_) {
                    ctlSubScroll_ = ns;
                    ctlRowHover_ = -1;
                    paint();
                }
                return 0;
            }
            if (lkOpen_) {
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &pt);
                float lx = pt.x / dpi_, ly = pt.y / dpi_;
                if (lookupInPopup(lx, ly)) {
                    float maxS = (std::max)(0.0f, lkContentH_ - LK_BODY_H);
                    float ns = clampf(lkScroll_ - (d > 0 ? 40.0f : -40.0f), 0.0f, maxS);
                    if (ns != lkScroll_) {
                        lkScroll_ = ns;
                        paint();
                    }
                }
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_STOCK) {
                float old = stockScroll_;
                stockScroll_ -= (d > 0 ? 50.0f : -50.0f);
                if (stockScroll_ < 0.0f) stockScroll_ = 0.0f;
                if (stockScroll_ > stockMaxScroll_) stockScroll_ = stockMaxScroll_;
                if (stockScroll_ != old) {
                    stockHover_ = -1;
                    paint();
                }
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_USAGE) {
                float old = usageScroll_;
                usageScroll_ -= (d > 0 ? 60.0f : -60.0f);
                if (usageScroll_ < 0.0f) usageScroll_ = 0.0f;
                if (usageScroll_ > usageMaxScroll_) usageScroll_ = usageMaxScroll_;
                if (usageScroll_ != old) {
                    usageHover_ = -1;
                    paint();
                }
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_MSG) {
                Box b = islandBox();
                float tileX[3], tileY, tileW, tileH, cX, cY, cW, cH, lX, lY, lW, lH;
                msgLayout(b, tileX, &tileY, tileW, tileH, cX, cY, cW, cH, lX, lY, lW, lH);
                float maxS = (std::max)(0.0f, (float)notify_.history().size() * 30.0f - lH);
                float ns = msgScroll_ - (d > 0 ? 30.0f : -30.0f);
                ns = clampf(ns, 0.0f, maxS);
                if (ns != msgScroll_) {
                    msgScroll_ = ns;
                    paint();
                }
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_TODO) {
                float ns = todoScroll_ - (d > 0 ? 32.0f : -32.0f);
                float old = todoScroll_;
                todoScroll_ = ns;
                todoClampScroll();
                if (todoScroll_ != old) paint();
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_SCHEDULE) {
                float old = schedScroll_;
                schedScroll_ -= (d > 0 ? 30.0f : -30.0f);
                schedClampScroll();
                if (schedScroll_ != old) paint();
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_CLIP) {
                float old = clipScroll_;
                clipScroll_ -= (d > 0 ? 60.0f : -60.0f);
                clipClampScroll();
                if (clipScroll_ != old) paint();
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_FOCUS && focusPresetOpen_ && focusPresetEdit_ != -1) {
                // 番茄钟预设编辑页：滚轮悬停在步进器上直接增减（对齐原版 MiniStepper.wheelEvent）
                Box b = islandBox();
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &pt);
                float lx = pt.x / dpi_, ly = pt.y / dpi_;
                FpeLayout F = fpeLayout(b.x, b.y, b.w);
                bool up = d > 0;
                if (lx >= F.stepX && lx <= F.stepX + F.stepW && ly >= F.row1Y && ly <= F.row1Y + F.stepH) {
                    int nv = fpeFocus_ + (up ? 5 : -5);
                    nv = (std::max)(1, (std::min)(180, nv));
                    if (nv != fpeFocus_) {
                        fpeFocus_ = nv;
                        paint();
                    }
                    return 0;
                }
                if (lx >= F.stepX && lx <= F.stepX + F.stepW && ly >= F.row2Y && ly <= F.row2Y + F.stepH) {
                    int nv = fpeBreak_ + (up ? 1 : -1);
                    nv = (std::max)(1, (std::min)(60, nv));
                    if (nv != fpeBreak_) {
                        fpeBreak_ = nv;
                        paint();
                    }
                    return 0;
                }
                return 0;
            }
            if (t_ > 0.5 && page_ == PAGE_FOCUS && !focusPresetOpen_) {
                Box b = islandBox();
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &pt);
                float lx = pt.x / dpi_, ly = pt.y / dpi_;
                FocusLayout L = focusLayout(b);
                if (lx >= L.presetX && lx <= L.presetX + L.presetW && ly >= L.presetY && ly <= L.presetY + L.presetH) {
                    focusCyclePreset(d > 0 ? -1 : 1);  // 原版滚轮向上切上一个
                    return 0;
                }
            }
            if (t_ > 0.5 && page_ == PAGE_TRANS && transMode_ == 1) {
                Box b = islandBox();
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &pt);
                float lx = pt.x / dpi_, ly = pt.y / dpi_;
                TransLayout L = transLayout(b);
                if (lx >= L.lvCardX && lx <= L.lvCardX + L.lvCardW && ly >= L.lvCardY &&
                    ly <= L.lvCardY + L.lvCardH) {
                    float old = liveScroll_;
                    liveScroll_ += (d > 0 ? 42.0f : -42.0f);
                    if (liveScroll_ < 0.0f) liveScroll_ = 0.0f;
                    if (liveScroll_ > 100000.0f) liveScroll_ = 100000.0f;
                    if (liveScroll_ != old) paint();
                    return 0;
                }
            }
            if (t_ > 0.5 && page_ == PAGE_TRANS && transMode_ == 2) {
                Box b = islandBox();
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &pt);
                float lx = pt.x / dpi_, ly = pt.y / dpi_;
                TransLayout L = transLayout(b);
                if (lx >= L.wbListX && lx <= L.wbListX + L.wbListW && ly >= L.wbListY &&
                    ly <= L.wbListY + L.wbListH) {
                    float old = wbScroll_;
                    wbScroll_ -= (d > 0 ? 56.0f : -56.0f);
                    wbClampScroll();
                    if (wbScroll_ != old) {
                        wbHoverRow_ = -1;
                        wbDelHot_ = false;
                        paint();
                    }
                    return 0;
                }
            }
            if (t_ > 0.5 && page_ == PAGE_TRANS && transMode_ == 0) {
                Box b = islandBox();
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &pt);
                float lx = pt.x / dpi_, ly = pt.y / dpi_;
                TransLayout L = transLayout(b);
                if (lx >= L.cardX && lx <= L.cardX + L.cardW && ly >= L.cardY && ly <= L.cardY + L.cardH) {
                    float old = transScroll_;
                    transScroll_ -= (d > 0 ? 44.0f : -44.0f);
                    transClampScroll();
                    if (transScroll_ != old) paint();
                    return 0;
                }
            }
            if (t_ > 0.5 && page_ == PAGE_LAUNCH) {
                if (!launchLoaded_) loadLauncher();
                Box lb = islandBox();
                LaunchUi L = launchUi(lb);
                const int rows = ((int)launchItems_.size() + 3) / 4;
                const float contentH = rows > 0 ? rows * 84.0f + (rows - 1) * 8.0f : 0.0f;
                const float maxScroll = (std::max)(0.0f, contentH - L.viewH);
                float ns = launchScroll_ - (d > 0 ? 92.0f : -92.0f);
                ns = clampf(ns, 0.f, maxScroll);
                if ((int)ns != launchScroll_) {
                    launchScroll_ = (int)ns;
                    launchCell_ = -1;
                    launchDelHot_ = false;
                    paint();
                }
                return 0;
            }
            if (t_ < 0.5) {
                cycleCompactView(d < 0 ? 1 : -1);
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            // 被别的窗口抢走鼠标（Alt+Tab 等）时善后，避免卡在拖动态
            if (dragging_) endDrag();
            else pressed_ = false;
            ctlDrag_ = 0;
            mixerDragPid_ = 0;
            mediaPressBtn_ = -1;
            homeActPressIdx_ = -1;
            if (petPressing_) {
                petPressing_ = false;
                petHome_.setPressed(false);
                paint();
            }
            if (navDragFrom_ >= 0) {
                navDragFrom_ = -1;
                SetCursor(LoadCursorW(nullptr, navEdit_ ? IDC_HAND : IDC_ARROW));
                paint();
            }
            return 0;
        case WM_LBUTTONUP: {
            // Hoverable 松手：先让按压弹簧回弹；仅当仍在控件矩形内才触发 clicked（对齐 widgets.py Hoverable.mouseReleaseEvent）
            int homePressBtn = mediaPressBtn_, homePressAct = homeActPressIdx_;
            if (homePressBtn >= 0 || homePressAct >= 0) {
                mediaPressBtn_ = -1;
                homeActPressIdx_ = -1;
                if (GetCapture() == hwnd_) ReleaseCapture();
                int pmx = GET_X_LPARAM(lp), pmy = GET_Y_LPARAM(lp);
                float plx = pmx / dpi_, ply = pmy / dpi_;
                HomeLayout H = homeLayout(islandBox());
                bool inside = false;
                if (homePressBtn >= 0) {
                    const MediaLayout& L = H.media;
                    if (homePressBtn == 1)
                        inside = plx >= L.ccx - 20.0f && plx <= L.ccx + 20.0f && ply >= L.btnCy - 20.0f && ply <= L.btnCy + 20.0f;
                    else {
                        float bcx = L.ccx + (homePressBtn == 0 ? -45.0f : 45.0f);
                        inside = plx >= bcx - 17.0f && plx <= bcx + 17.0f && ply >= L.btnCy - 17.0f && ply <= L.btnCy + 17.0f;
                    }
                } else {
                    int i = homePressAct;
                    float ax = H.gridX + H.actX[i], ay = H.gridY + H.actY[i];
                    inside = plx >= ax && plx <= ax + H.actW[i] && ply >= ay && ply <= ay + H.actH[i];
                }
                paint();
                if (!inside) return 0;
            }
            // 主页小形象松手：对齐 PetWidget.mouseReleaseEvent（set_pressed(False)，不触发岛拖动/其它点击）
            if (petPressing_) {
                petPressing_ = false;
                petHome_.setPressed(false);
                if (GetCapture() == hwnd_) ReleaseCapture();
                paint();
                return 0;
            }
            if (mixerDragPid_) {
                mixerDragPid_ = 0;
                if (GetCapture() == hwnd_) ReleaseCapture();
                paint();
                return 0;
            }
            if (ctlDrag_) {
                ctlDrag_ = 0;
                if (GetCapture() == hwnd_) ReleaseCapture();
                paint();
                return 0;
            }
            if (dragging_) {
                endDrag();
                return 0;
            }
            if (navDragFrom_ >= 0) {
                navDragFrom_ = -1;
                if (GetCapture() == hwnd_) ReleaseCapture();
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                paint();
                return 0;
            }
            pressed_ = false;
            if (GetCapture() == hwnd_) ReleaseCapture();
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            Box b = islandBox();
            float lx = mx / dpi_, ly = my / dpi_;
            if (t_ < 0.5) {
                // 收起胶囊：播放键点击切换播放/暂停（不展开）；其余单击延迟到双击间隔后再展开
                bool wasPlayDown = playDown_;
                playDown_ = false;
                if (wasPlayDown && onPlayButton(lx, ly)) {
                    mediaCommand(1);
                    return 0;
                }
                // 验证码活动提示：收起态单击直接手动复制（自动复制关闭时作为主操作入口）
                if (act_.active && act_.kind == 6 && !act_.copyCode.empty() &&
                    GetTickCount64() < act_.until) {
                    std::wstring code = act_.copyCode;
                    bool ok = copyClipboardText(code);
                    capClickPending_ = false;
                    Color c = rgba(notifyTint(L"mail"), 1.0f);
                    showActivity(6, L"验证码 " + code, ok ? L"已复制到剪贴板，直接粘贴" : L"复制失败，点击重试",
                                 4.0, 0.0f, false, &c, L"\uE715", false);
                    act_.copyCode = code;
                    paint();
                    return 0;
                }
                ULONGLONG nowMs = GetTickCount64();
                UINT dbl = GetDoubleClickTime();
                if (capClickPending_ && nowMs - lastCapUpMs_ <= dbl) {
                    capClickPending_ = false;
                    toggleLongOff();   // 双击：悬停展开 ↔ 长关
                    return 0;
                }
                if (expandModeStr() == "never") return 0;   // 长关：单击不展开
                capClickPending_ = true;
                lastCapUpMs_ = nowMs;
                capClickAt_ = nowMs + dbl;
                return 0;
            }
            // 顶部页签 / 设置齿轮
            {
                int hit = navHit(lx, ly);
                if (hit == -1) {
                    if (addCityMode_) endAddCity();
                    if (stockAddMode_) stockEndAdd();
                    if (todoEdit_ >= 0) todoEndEdit();
                    if (schedEdit_ >= 0) schedEndEdit();
                    if (transEditing_) transEndEdit();
                    openSettingsTab("general");
                    navHover_ = -2;
                    return 0;
                }
                if (hit >= 0) {
                    if (navEdit_) return 0;  // 编辑态点页签只用于拖放，不切页
                    navHover_ = hit;
                    switchPage(hit);         // 对齐原版 show_page（内部处理 on_hide / 页内状态重置 / 420ms 高度过渡）
                    return 0;
                }
            }
            if (page_ == PAGE_HOME) {
                HomeLayout H = homeLayout(b);
                MediaLayout L = H.media;
                if (homePressBtn == 1 || homePressBtn == 0 || homePressBtn == 2) {
                    mediaCommand(homePressBtn);
                    return 0;
                }
                if (homePressAct >= 0 && homePressAct < 4) {
                    int i = homePressAct;
                    if (i == 0) {
                        // 对齐原版 set_pinned：常驻展开(always) ↔ 悬停展开(hover)
                        bool on = (expandModeStr() != "always");
                        setExpandMode(on ? "always" : "hover");
                    } else if (i == 1) {
                        setPassthrough(!clickThrough_);
                    } else if (i == 2) {
                        audio_.toggleMute();
                    } else {
                        liveToggle();
                        paint();
                        return 0;
                    }
                    paint();
                    return 0;
                }
                // 进度条点击跳转（对齐原版 Progress.mouseReleaseEvent：整个 124×22 控件可点）
                if (lx >= L.tx0 && lx <= L.tx0 + L.tw && ly >= L.cy0 + 98 && ly <= L.cy0 + 120) {
                    bool hasTitle = mediaSt_.has && !mediaSt_.title.empty();
                    if (hasTitle && mediaSt_.dur > 0) {
                        double frac = clampf((lx - L.tx0) / L.tw, 0.0f, 1.0f);
                        double tgt = frac * mediaSt_.dur;
                        if (mediaDemo_) {
                            mediaSt_.pos = tgt;
                            mediaSt_.stampMs = GetTickCount64();
                            paint();
                        } else {
                            media_.seek(tgt);
                        }
                    }
                    return 0;
                }
                return 0;
            }
            if (page_ == PAGE_MSG) {
                float tileX[3], tileY, tileW, tileH, cX, cY, cW, cH, lX, lY, lW, lH;
                msgLayout(b, tileX, &tileY, tileW, tileH, cX, cY, cW, cH, lX, lY, lW, lH);
                for (int i = 0; i < 3; ++i) {
                    if (lx >= tileX[i] && lx <= tileX[i] + tileW && ly >= tileY && ly <= tileY + tileH) {
                        // 对齐原版 MessagesPage._open：点应用卡 → 跳到对应应用并清零该应用未读，然后收起
                        const wchar_t* kinds[3] = {L"qq", L"wechat", L"mail"};
                        notify_.open(kinds[i]);
                        notifyCounts_ = notify_.counts();
                        msgHover_ = -1;
                        collapseIsland();
                        return 0;
                    }
                }
                if (lx >= cX && lx <= cX + cW && ly >= cY && ly <= cY + cH) {
                    // 对齐原版 MessagesPage._read_all：全部已读（计数清零，历史保留）
                    msgClearAll();
                    return 0;
                }
                if (lx >= lX && lx <= lX + lW && ly >= lY && ly <= lY + lH) {
                    const auto hist = notify_.history();
                    int idx = (int)((ly - lY + msgScroll_) / 30.0f);
                    if (idx >= 0 && idx < (int)hist.size() && !hist[idx].code.empty()) {
                        const std::wstring& code = hist[idx].code;
                        if (copyClipboardText(code)) {
                            Color c = rgba(notifyTint(L"mail"), 1.0f);
                            showActivity(6, L"验证码 " + code, L"已复制到剪贴板，直接粘贴", 3.0, 0.0f, false,
                                         &c, L"\uE715", true);
                        }
                        return 0;
                    }
                }
                return 0;
            }
            if (page_ == PAGE_CTL) {
                if (ctlSub_) {
                    ctlSubClick(lx, ly);
                    return 0;
                }
                const float ctop = b.y + 54.0f;
                const float clx = b.x + 12.0f, cleftW = 220.0f;
                const float cardW = (286.0f - 8.0f) / 2.0f;
                const float volW = cleftW - 6.0f - 30.0f;
                // 音量条右侧 MixerChip -> 音量合成器子页面
                if (lx >= clx + volW + 6.0f && lx <= clx + cleftW && ly >= ctop && ly <= ctop + 34.0f) {
                    ctlOpenSub(3);
                    return 0;
                }
                ctlRefreshAudio(false);
                ctlRefreshDisplay(false);
                {
                    float dx = lx - (clx + 18.0f), dy = ly - (ctop + 17.0f);
                    if (dx * dx + dy * dy <= 17.0f * 17.0f) {
                        audio_.toggleMute();
                        paint();
                        return 0;
                    }
                }
                if (ly >= ctop && ly <= ctop + 34.0f && lx >= clx && lx <= clx + volW) return 0;
                // 输出 / 输入设备胶囊
                if (ly >= ctop + 42.0f && ly <= ctop + 68.0f && lx >= clx && lx <= clx + cleftW) {
                    ctlAudioMenu(lx < clx + (cleftW - 6.0f) * 0.5f + 3.0f ? 0 : 1);
                    return 0;
                }
                ClashSnapshot cs = clash_.state();
                if (cs.ok) {
                    float cy = ctop + 118.0f;
                    // 打开 Clash Verge
                    if (lx >= clx + cleftW - 10.0f - 28.0f && lx <= clx + cleftW - 10.0f && ly >= cy + 10.0f &&
                        ly <= cy + 38.0f) {
                        clash_.openApp();
                        return 0;
                    }
                    // 模式 Segmented
                    float my = cy + 44.0f, mw = 128.0f / 3.0f;
                    if (lx >= clx + 14.0f && lx <= clx + 14.0f + 128.0f && ly >= my && ly <= my + 28.0f) {
                        int i = (int)((lx - (clx + 14.0f)) / mw);
                        if (i >= 0 && i < 3) {
                            ctlMode_ = i;
                            clash_.setMode(i == 0 ? L"rule" : (i == 1 ? L"global" : L"direct"));
                            paint();
                        }
                        return 0;
                    }
                    // 节点胶囊
                    float nx = clx + 14.0f + 128.0f + 8.0f;
                    if (lx >= nx && lx <= clx + cleftW - 10.0f && ly >= my && ly <= my + 28.0f) {
                        ctlNodeMenu();
                        return 0;
                    }
                }
                // 右列磁贴
                int visIds[6], visCount = 0;
                ctlVisibleTiles(cs.ok, visIds, visCount);
                for (int vi = 0; vi < visCount; ++vi) {
                    int i = visIds[vi];
                    float x, y;
                    ctlTilePos(b.x, b.y, cs.ok, vi, x, y);
                    if (lx >= x && lx <= x + cardW && ly >= y && ly <= y + 52.0f) {
                        if (i == 4) {
                            if (nightLightToggle()) {
                                ctlRefreshDisplay(true);
                                paint();
                            } else {
                                ShellExecuteW(nullptr, L"open", L"ms-settings:nightlight", nullptr, nullptr,
                                              SW_SHOWNORMAL);
                                collapseIsland();
                            }
                            return 0;
                        }
                        if (i == 5) {
                            bool sup = false, on = false;
                            hdrGet(sup, on);
                            if (sup && hdrSet(!on)) {
                                ctlRefreshDisplay(true);
                                paint();
                            } else {
                                ShellExecuteW(nullptr, L"open", L"ms-settings:display", nullptr, nullptr,
                                              SW_SHOWNORMAL);
                                collapseIsland();
                            }
                            return 0;
                        }
                        if (i == 0 || i == 1) {
                            auto rsx = radio_.state();
                            bool avail = i == 0 ? rsx.wifiAvailable : rsx.btAvailable;
                            bool on = i == 0 ? rsx.wifiOn : rsx.btOn;
                            if (lx >= x + cardW - 31.0f) {
                                ctlOpenSub(i == 0 ? 2 : 1);
                                return 0;
                            }
                            if (!avail) {
                                ShellExecuteW(nullptr, L"open",
                                              i == 0 ? L"ms-settings:network-wifi" : L"ms-settings:bluetooth",
                                              nullptr, nullptr, SW_SHOWNORMAL);
                                collapseIsland();
                                return 0;
                            }
                            if (i == 0) {
                                radio_.setWifi(!on);
                                ctlScanAt_ = GetTickCount64() + 1500;
                            } else {
                                radio_.setBt(!on);
                            }
                            paint();
                            return 0;
                        }
                        if (i == 2) {
                            clash_.setSysproxy(!cs.sysproxy);
                            clash_.wake();
                        } else if (i == 3) {
                            clash_.setTun(!cs.tun);
                            clash_.wake();
                        }
                        paint();
                        return 0;
                    }
                }
                return 0;
            }
            if (page_ == PAGE_STOCK) {
                if (!stockLoaded_) stockLoadWatch();
                const float lx0 = b.x + 12.0f, top = b.y + 54.0f, W = b.w - 24.0f;
                if (stockAddMode_) {
                    const float cancelCx = lx0 + W - 14.0f, cancelCy = top + 15.0f;
                    float cdx = lx - cancelCx, cdy = ly - cancelCy;
                    if (cdx * cdx + cdy * cdy <= 16.0f * 16.0f) {
                        stockEndAdd();
                        return 0;
                    }
                    const float listY = top + 40.0f, rowH = 50.0f;
                    int visibleRows = (std::max)(1, (int)((stockContentHeight() - 66.0f) / rowH));
                    float viewH = visibleRows * rowH;
                    if (ly >= listY && ly <= listY + viewH && lx >= lx0 && lx <= lx0 + W) {
                        int row = (int)((ly - listY + stockScroll_) / rowH);
                        if (row >= 0 && row < (int)stockSearchRes_.size()) {
                            stockAddCode(stockSearchRes_[row].first);
                            return 0;
                        }
                    }
                    return 0;
                }
                for (int i = 0; i < 3; ++i) {
                    float x = lx0 + i * 54.0f;
                    if (lx >= x && lx <= x + 50.0f && ly >= top && ly <= top + 30.0f) {
                        stockMarket_ = i;
                        stockSel_ = -1;
                        stockScroll_ = 0.f;
                        stockHover_ = -1;
                        relayout();
                        paint();
                        return 0;
                    }
                }
                {
                    float dx = lx - (lx0 + 186.0f), dy = ly - (top + 15.0f);
                    if (dx * dx + dy * dy <= 15.0f * 15.0f) {
                        stockBeginAdd();
                        return 0;
                    }
                }
                {
                    float dx = lx - (b.x + b.w - 30.0f), dy = ly - (top + 15.0f);
                    if (dx * dx + dy * dy <= 15.0f * 15.0f) {
                        stockRefresh(true);
                        paint();
                        return 0;
                    }
                }
                std::vector<int> ids;
                for (int i = 0; i < (int)stockWatch_.size(); ++i)
                    if (stockMarketMatch(stockWatch_[i], stockMarket_)) ids.push_back(i);
                int visibleRows = (std::max)(1, (int)((stockContentHeight() - 66.0f) / 50.0f));
                float listY = top + 40.0f, viewH = visibleRows * 50.0f;
                if (ly >= listY && ly <= listY + viewH && lx >= lx0 && lx <= lx0 + W) {
                    int row = (int)((ly - listY + stockScroll_) / 50.0f);
                    if (row >= 0 && row < (int)ids.size()) {
                        stockSel_ = ids[row];
                        paint();
                    }
                }
                return 0;
            }
            if (page_ == PAGE_USAGE) {
                const float top = b.y + 54.0f;
                float dx = lx - (b.x + b.w - 30.0f), dy = ly - (top + 15.0f);
                if (dx * dx + dy * dy <= 15.0f * 15.0f) {
                    if (usagePending_ == 0) usageRefresh(true);
                    paint();
                }
                return 0;
            }
            if (page_ == PAGE_WEATHER) {
                const float wtop = b.y + 54.0f;
                std::vector<WeatherData> list = weatherList();
                WeatherHead hd = weatherHeadLayout(b.x, b.w, wtop, list);
                if (addCityMode_) {
                    bool inEdit = lx >= hd.editX && lx <= hd.editX + hd.editW && ly >= wtop &&
                                  ly <= wtop + 30.0f;
                    if (!inEdit) endAddCity();
                    return 0;
                }
                for (size_t i = 0; i < hd.cx.size(); ++i) {
                    if (lx >= hd.cx[i] && lx <= hd.cx[i] + hd.cw[i] && ly >= wtop && ly <= wtop + 30.0f) {
                        citySel_ = (int)i;
                        paint();
                        return 0;
                    }
                }
                if (lx >= hd.addX && lx <= hd.addX + hd.addW && ly >= wtop && ly <= wtop + 30.0f) {
                    beginAddCity();
                    return 0;
                }
                float dx = lx - hd.refreshX, dy = ly - (wtop + 15.0f);
                if (dx * dx + dy * dy <= 15.0f * 15.0f) {
                    weather_.request();
                    paint();
                    return 0;
                }
                return 0;
            }
            if (page_ == PAGE_TODO) {
                TodoLayout L = todoLayout(b);
                // 输入卡片：文本 / 到期 / 添加
                if (ly >= L.cardY + 8.0f && ly <= L.cardY + 40.0f) {
                    if (lx >= L.btnX && lx <= L.btnX + L.btnW) {
                        if (todoEdit_ < 0) todoBeginEdit(0);
                        todoSubmit();
                        return 0;
                    }
                    if (lx >= L.edX && lx <= L.edX + L.edW) {
                        todoBeginEdit(0);
                        return 0;
                    }
                    if (lx >= L.dueX && lx <= L.dueX + L.dueW) {
                        todoBeginEdit(1);
                        return 0;
                    }
                }
                // 底栏：清除已完成
                if (ly >= L.footY && ly <= L.footY + L.footH && lx >= L.clearX && lx <= L.clearX + L.clearW) {
                    if (todoEdit_ >= 0) todoEndEdit();
                    bool any = false;
                    for (auto it = todos_.begin(); it != todos_.end();) {
                        if (it->done) {
                            todoAlerted_.erase(it->id);
                            it = todos_.erase(it);
                            any = true;
                        } else {
                            ++it;
                        }
                    }
                    if (any) {
                        saveTodos();
                        todoScroll_ = 0.f;
                        todoClampScroll();
                        paint();
                    }
                    return 0;
                }
                // 列表行：勾选 / 置顶 / 删除
                if (ly >= L.listY && ly <= L.listY + L.listH) {
                    std::vector<int> order = todoSorted();
                    float y = L.listY - todoScroll_;
                    for (size_t row = 0; row < order.size(); ++row) {
                        int idx = order[row];
                        float rh = todoRowHeight(todos_[idx]);
                        if (ly >= y && ly <= y + rh) {
                            float ccx = L.x + 20.0f;
                            float trashCx = L.x + L.w - 17.0f, pinCx = trashCx - 26.0f;
                            float timerCx = pinCx - 26.0f;
                            if (lx >= ccx - 13 && lx <= ccx + 13) {
                                if (todoEdit_ >= 0) todoEndEdit();
                                todos_[idx].done = !todos_[idx].done;
                                if (todos_[idx].done) todoAlerted_.erase(todos_[idx].id);
                                saveTodos();
                                todoClampScroll();
                                paint();
                                return 0;
                            }
                            if (lx >= pinCx - 12 && lx <= pinCx + 12) {
                                if (todoEdit_ >= 0) todoEndEdit();
                                todos_[idx].pinned = !todos_[idx].pinned;
                                saveTodos();
                                todoClampScroll();
                                paint();
                                return 0;
                            }
                            if (lx >= trashCx - 12 && lx <= trashCx + 12) {
                                if (todoEdit_ >= 0) todoEndEdit();
                                todoAlerted_.erase(todos_[idx].id);
                                todos_.erase(todos_.begin() + idx);
                                saveTodos();
                                todoClampScroll();
                                paint();
                                return 0;
                            }
                            if (lx >= timerCx - 12 && lx <= timerCx + 12) {
                                if (!todos_[idx].done) {
                                    if (todoEdit_ >= 0) todoEndEdit();
                                    startFocusForTodo(todos_[idx]);
                                    return 0;
                                }
                            }
                            break;
                        }
                        y += rh + 6.0f;
                    }
                }
                if (todoEdit_ >= 0) todoEndEdit();
                return 0;
            }
            if (page_ == PAGE_SCHEDULE) {
                SchedLayout L = schedLayout(b);
                int hb = -1;
                if (ly >= L.headY && ly <= L.headY + L.headH) {
                    if (lx >= L.prevX && lx <= L.prevX + 28.0f) hb = 0;
                    else if (lx >= L.nextX && lx <= L.nextX + 28.0f) hb = 1;
                    else if (lx >= L.todayX && lx <= L.todayX + L.todayW) hb = 2;
                    else if (lx >= L.icsX && lx <= L.icsX + L.icsW) hb = 3;
                }
                if (hb == 0) {
                    schedShiftMonth(-1);
                    return 0;
                }
                if (hb == 1) {
                    schedShiftMonth(1);
                    return 0;
                }
                if (hb == 2) {
                    schedGoToday();
                    return 0;
                }
                if (hb == 3) {
                    if (schedEdit_ >= 0) schedEndEdit();
                    OPENFILENAMEW ofn{};
                    wchar_t fn[1024]{};
                    ofn.lStructSize = sizeof(ofn);
                    ofn.hwndOwner = hwnd_;
                    ofn.lpstrFilter = L"iCalendar 文件\0*.ics\0所有文件\0*.*\0";
                    ofn.lpstrFile = fn;
                    ofn.nMaxFile = 1024;
                    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                    if (GetOpenFileNameW(&ofn)) schedImportIcs(fn);
                    return 0;
                }
                // 月历格（仅本月日期）
                int day = schedCellDay(lx, ly);
                if (day) {
                    if (schedEdit_ >= 0) schedEndEdit();
                    calSelY_ = calYear_;
                    calSelM_ = calMonth_;
                    calSelD_ = day;
                    schedScroll_ = 0.f;
                    paint();
                    return 0;
                }
                // 事件行：删除
                if (ly >= L.listY && ly <= L.listY + L.listH) {
                    std::vector<int> evs = schedEventsOnSel();
                    float y = L.listY - schedScroll_;
                    for (size_t row = 0; row < evs.size(); ++row) {
                        if (ly >= y && ly <= y + 36.0f) {
                            float trCx = L.x + L.w - 17.0f;
                            if (lx >= trCx - 13.0f && lx <= trCx + 13.0f) {
                                if (schedEdit_ >= 0) schedEndEdit();
                                schedAlerted_.erase(events_[evs[row]].id);
                                events_.erase(events_.begin() + evs[row]);
                                saveSchedule();
                                schedClampScroll();
                                paint();
                                return 0;
                            }
                            break;
                        }
                        y += 42.0f;
                    }
                }
                // 表单：添加 / 标题 / 日期 / 时间
                if (ly >= L.formY + 8.0f && ly <= L.formY + 40.0f) {
                    if (lx >= L.addX && lx <= L.addX + L.addW) {
                        schedAdd();
                        return 0;
                    }
                    if (lx >= L.edTitleX && lx <= L.edTitleX + L.edTitleW) {
                        schedBeginEdit(0);
                        return 0;
                    }
                    if (lx >= L.edDateX && lx <= L.edDateX + L.edDateW) {
                        schedBeginEdit(1);
                        return 0;
                    }
                    if (lx >= L.edTimeX && lx <= L.edTimeX + L.edTimeW) {
                        schedBeginEdit(2);
                        return 0;
                    }
                }
                if (schedEdit_ >= 0) schedEndEdit();
                return 0;
            }
            if (page_ == PAGE_FOCUS) {
                FocusLayout L = focusLayout(b);
                auto inR = [&](float x, float y, float w, float h) {
                    return lx >= x && lx <= x + w && ly >= y && ly <= y + h;
                };
                auto inC = [&](float cx, float cy, float r) {
                    float dx = lx - cx, dy = ly - cy;
                    return dx * dx + dy * dy <= r * r;
                };
                if (focusPresetOpen_) {
                    if (focusPresetEdit_ != -1) {
                        FpeLayout F = fpeLayout(b.x, b.y, b.w);
                        auto backToList = [&]() {
                            focusPresetEndNameFocus();
                            focusPresetEdit_ = -1;
                            focusPresetHoverBtn_ = 0;
                            geomDirty_ = true;
                            if (t_ > 0.5) paint();
                        };
                        if (inR(F.x0, F.hdrY, 28.0f, 28.0f)) { backToList(); return 0; }  // 返回列表
                        if (inR(F.fieldX, F.fieldY, F.fieldW, F.fieldH)) {  // 聚焦名称输入框
                            if (!fpeNameFocus_) {
                                fpeNameFocus_ = true;
                                requestFocus();
                            }
                            if (t_ > 0.5) paint();
                            return 0;
                        }
                        if (fpeNameFocus_) focusPresetEndNameFocus();
                        if (inR(F.stepX + 2.0f, F.row1Y + 2.0f, 26.0f, 26.0f)) {
                            fpeFocus_ = (std::max)(1, fpeFocus_ - 5);
                            if (t_ > 0.5) paint();
                            return 0;
                        }
                        if (inR(F.stepX + F.stepW - 28.0f, F.row1Y + 2.0f, 26.0f, 26.0f)) {
                            fpeFocus_ = (std::min)(180, fpeFocus_ + 5);
                            if (t_ > 0.5) paint();
                            return 0;
                        }
                        if (inR(F.stepX + 2.0f, F.row2Y + 2.0f, 26.0f, 26.0f)) {
                            fpeBreak_ = (std::max)(1, fpeBreak_ - 1);
                            if (t_ > 0.5) paint();
                            return 0;
                        }
                        if (inR(F.stepX + F.stepW - 28.0f, F.row2Y + 2.0f, 26.0f, 26.0f)) {
                            fpeBreak_ = (std::min)(60, fpeBreak_ + 1);
                            if (t_ > 0.5) paint();
                            return 0;
                        }
                        if (focusPresetEdit_ >= 0 && inR(F.delX, F.btnY, F.delW, 30.0f)) {
                            focusPresetDelete();
                            return 0;
                        }
                        if (inR(F.saveX, F.btnY, F.saveW, 30.0f)) {
                            focusPresetSave();
                            return 0;
                        }
                        return 0;
                    }
                    const float x0 = b.x + 12.0f, w = b.w - 24.0f, y0 = b.y + 54.0f;
                    if (inR(x0, y0, 28.0f, 28.0f)) {  // 返回
                        focusPresetOpen_ = false;
                        focusPresetHoverRow_ = focusPresetEditRow_ = -1;
                        focusPresetBackHot_ = focusPresetAddHot_ = false;
                        geomDirty_ = true;
                        if (t_ > 0.5) paint();
                        return 0;
                    }
                    auto ps = focusPresets();
                    const float rowsY = y0 + 33.0f;
                    const float addY = y0 + 372.0f - 10.0f - 30.0f;
                    const float hintTop = addY - 5.0f - 16.0f;
                    for (size_t i = 0; i < ps.size(); ++i) {
                        float y = rowsY + (float)i * 44.0f;
                        if (y + 42.0f > hintTop - 4.0f) break;
                        if (inR(x0, y, w, 42.0f)) {
                            if (lx >= x0 + w - 34.0f) {
                                focusPresetBeginEdit((int)i);  // 右侧滑杆按钮 → 编辑该预设
                                if (t_ > 0.5) paint();
                            } else {
                                focusSelectPreset((int)i);
                            }
                            return 0;
                        }
                    }
                    std::wstring al = ps.size() < 6 ? L"添加新预设" : L"已达最多 6 组";
                    float aw = gfx_.textWidth(al, 12.5f, 500) + 26.0f + 20.0f;
                    if (inR(x0, addY, aw, 30.0f)) {
                        if (ps.size() < 6) {
                            focusPresetBeginEdit(-1);  // 新建预设
                            if (t_ > 0.5) paint();
                        }
                        return 0;
                    }
                    return 0;
                }
                if (inR(L.presetX, L.presetY, L.presetW, L.presetH)) {  // 打开预设列表
                    focusPresetOpen_ = true;
                    focusHover_ = -1;
                    focusPresetBarHot_ = false;
                    focusPresetHoverRow_ = focusPresetEditRow_ = -1;
                    if (t_ > 0.5) paint();
                    return 0;
                }
                if (inR(L.btnToggleX, L.btnY - 3.0f, L.btnToggleW, 36.0f)) {
                    focusToggle();
                    return 0;
                }
                if (inC(L.btnResetX + 15.0f, L.btnY + 15.0f, 15.0f)) {
                    focusReset();
                    return 0;
                }
                if (inC(L.btnSkipX + 15.0f, L.btnY + 15.0f, 15.0f)) {
                    focusSkip();
                    return 0;
                }
                if (focusDoneTodoVisible() && inR(L.doneX, L.doneY, L.doneW, L.doneH)) {
                    focusCompleteLinkedTodo();
                    return 0;
                }
                if (inR(L.wBtnX, L.wBtnY, L.wBtnW, 28.0f)) {
                    if (focusCfgBool("health.water_enabled", true)) focusDrinkWater();
                    return 0;
                }
                if (inR(L.sSnoozeX, L.sBtnY, L.sSnoozeW, 28.0f)) {
                    if (focusCfgBool("health.sit_enabled", true)) focusSnoozeSit(10);
                    return 0;
                }
                if (inR(L.sStandX, L.sBtnY, L.sStandW, 28.0f)) {
                    if (focusCfgBool("health.sit_enabled", true)) focusStandUp();
                    return 0;
                }
                return 0;
            }
            if (page_ == PAGE_CLIP) {
                if (transEditing_) transEndEdit();
                ClipLayout L = clipLayout(b);
                if (lx >= L.clearX && lx <= L.clearX + L.clearW && ly >= L.clearY && ly <= L.clearY + L.clearH) {
                    clipClear();
                    return 0;
                }
                if (ly >= L.areaY && ly <= L.areaY + L.areaH && lx >= L.listX - 2.0f && lx <= L.listX + L.listW + 2.0f) {
                    std::vector<int> order = clipOrdered();
                    int n = (int)order.size();
                    float ry = ly - (L.areaY + 2.0f) + clipScroll_;
                    if (ry >= 0) {
                        int row = (int)(ry / (L.rowH + 20.0f));
                        float inRow = ry - (float)row * (L.rowH + 20.0f);
                        if (inRow <= L.rowH) {
                            for (int c = 0; c < 2; ++c) {
                                float cx = L.listX + (float)c * (L.colW + 22.0f);
                                if (lx < cx || lx > cx + L.colW) continue;
                                int flat = row * 2 + c;
                                if (flat >= n) break;
                                int idx = order[flat];
                                float cy = L.areaY + 2.0f - clipScroll_ + (float)row * (L.rowH + 20.0f);
                                bool inPin = lx >= cx + L.colW - 66.0f && lx <= cx + L.colW - 40.0f &&
                                             ly >= cy + L.rowH - 34.0f && ly <= cy + L.rowH - 8.0f;
                                bool inDel = lx >= cx + L.colW - 36.0f && lx <= cx + L.colW - 10.0f &&
                                             ly >= cy + L.rowH - 34.0f && ly <= cy + L.rowH - 8.0f;
                                if (inPin) {
                                    clips_[idx].pinned = !clips_[idx].pinned;
                                    clipTrim();
                                    clipMarkSave();
                                    clipClampScroll();
                                    paint();
                                    return 0;
                                }
                                if (inDel) {
                                    bool wasImage = clips_[idx].image;
                                    std::wstring path = clips_[idx].imagePath;
                                    int delId = clips_[idx].id;
                                    clips_.erase(clips_.begin() + idx);
                                    clipWrapCache_.erase(delId);
                                    if (wasImage) {
                                        auto tit = clipThumbs_.find(path);
                                        if (tit != clipThumbs_.end()) {
                                            if (tit->second) tit->second->Release();
                                            clipThumbs_.erase(tit);
                                        }
                                        clipDeleteFileIfUnused(path);
                                    }
                                    clipHoverN_ = -1;
                                    clipMarkSave();
                                    clipClampScroll();
                                    relayout();
                                    return 0;
                                }
                                clipCopyItem(idx);
                                return 0;
                            }
                        }
                    }
                }
                expandIsland();
                return 0;
            }
            if (page_ == PAGE_TRANS) {
                TransLayout L = transLayout(b);
                if (ly >= L.segY && ly <= L.segY + L.segH && lx >= L.segX && lx <= L.segX + L.segW) {
                    int m = (int)((lx - L.segX) / (L.segW / 3.0f));
                    m = (std::max)(0, (std::min)(2, m));
                    if (m != transMode_) {
                        if (transEditing_) transEndEdit();
                        transMode_ = m;
                        transHover_ = -1;
                        liveHover_ = -1;
                        liveScroll_ = 0.0f;
                        wbHoverRow_ = -1;
                        wbDelHot_ = false;
                        if (m == 1) {
                            livePreflightDone_ = false;
                            livePreflight();
                            livePreflightDone_ = true;
                        }
                        if (m == 2) {
                            wbReload();
                        }
                        paint();
                    }
                    return 0;
                }
                if (transMode_ == 1) {
                    auto in = [&](float x, float y, float w, float h) {
                        return lx >= x && lx <= x + w && ly >= y && ly <= y + h;
                    };
                    if (in(L.lvStartX, L.lvStartY, L.lvStartW, L.lvStartH)) {
                        liveToggle();
                        paint();
                        return 0;
                    }
                    if (L.lvShowDl && in(L.lvDlX, L.lvDlY, L.lvDlW, L.lvDlH)) {
                        live_.retryDownload();
                        liveSt_ = live_.poll();
                        paint();
                        return 0;
                    }
                    if (in(L.lvCheckX, L.lvCheckY, L.lvCheckW, L.lvCheckH)) {
                        bool wasRunning = live_.running();
                        livePreflightDone_ = false;
                        livePreflight();
                        livePreflightDone_ = true;
                        if (!wasRunning && liveSt_.error.empty()) liveSt_.status = L"就绪";
                        paint();
                        return 0;
                    }
                    if (in(L.lvOvlX, L.lvOvlY, L.lvOvlW, L.lvOvlH)) {
                        bool on = !(cfg_ && cfg_->root.boolOr("live.overlay.enabled", true));
                        if (cfg_) {
                            cfg_->root.set("live.overlay.enabled", js::Value::boolean(on));
                            cfg_->save();
                        }
                        if (on && !overlay_.created()) overlay_.create(cfg_);
                        overlay_.applyCfg();
                        if (on && !live_.running()) overlay_.preview();
                        paint();
                        return 0;
                    }
                    if (in(L.lvClearX, L.lvClearY, L.lvClearS, L.lvClearS)) {
                        live_.clearRows();
                        liveScroll_ = 0.0f;
                        paint();
                        return 0;
                    }
                    if (in(L.lvSrcX + 66.0f, L.lvSrcY, L.lvSrcW - 66.0f, L.lvSrcH)) {
                        float segX = L.lvSrcX + 66.0f, half = (L.lvSrcW - 66.0f) * 0.5f;
                        liveToggleSource(lx >= segX + half ? "mic" : "loopback");
                        return 0;
                    }
                    if (in(L.lvDevX, L.lvDevY, L.lvDevW, L.lvDevH)) {
                        liveDeviceMenu(L.lvDevX, L.lvDevY + L.lvDevH + 4.0f);
                        return 0;
                    }
                    if (liveScroll_ > 4.0f && in(L.lvJumpX, L.lvJumpY, L.lvJumpW, L.lvJumpH)) {
                        liveScroll_ = 0.0f;
                        paint();
                        return 0;
                    }
                    // 实时字幕可点词：点击日语原文词元弹出查词弹窗（对齐原版 LiveView.word_clicked）
                    for (int i = (int)liveTokHits_.size() - 1; i >= 0; --i) {
                        const auto& h = liveTokHits_[i];
                        if (lx >= h.x && lx <= h.x + h.w && ly >= h.y && ly <= h.y + h.h) {
                            openLookup(h.lemma.empty() ? h.surface : h.lemma, h.surface, h.reading, h.pos, h.jp, h.zh,
                                       lx, ly, h.sid);
                            paint();
                            return 0;
                        }
                    }
                    expandIsland();
                    return 0;
                }
                if (transMode_ == 2) {
                    auto in = [&](float x, float y, float w, float h) {
                        return lx >= x && lx <= x + w && ly >= y && ly <= y + h;
                    };
                    if (wbDirty_) wbReload();
                    // 搜索框
                    if (in(L.wbSearchX, L.wbSearchY, L.wbSearchW, L.wbSearchH)) {
                        transBeginEdit();
                        return 0;
                    }
                    if (transEditing_) transEndEdit();
                    // 按钮行：同步 / 导出 / 自动同步
                    if (ly >= L.wbRowY && ly <= L.wbRowY + L.wbRowH2) {
                        if (in(L.wbSyncX, L.wbRowY, L.wbSyncW, L.wbRowH2)) {
                            std::vector<long long> ids = learn_.unsyncedIds();
                            if (ids.empty()) {
                                wbStatus_ = L"没有待同步的词";
                            } else {
                                wbStatus_ = L"同步中（" + std::to_wstring(ids.size()) + L"）…";
                                learn_.syncAsync(ids, learnCfgStr("learn.ankiconnect_url", ""),
                                                 learnCfgStr("learn.deck", "Default"), false);
                            }
                            paint();
                            return 0;
                        }
                        if (in(L.wbExportX, L.wbRowY, L.wbExportW, L.wbRowH2)) {
                            wbExport();
                            return 0;
                        }
                        if (in(L.wbAutoX, L.wbRowY, L.wbAutoW, L.wbRowH2)) {
                            bool on = cfg_ && cfg_->root.boolOr("learn.auto_sync", false);
                            if (cfg_) {
                                cfg_->root.set("learn.auto_sync", js::Value::boolean(!on));
                                cfg_->save();
                            }
                            if (!on) {
                                learn_.autoSync(learnCfgStr("learn.ankiconnect_url", ""),
                                                learnCfgStr("learn.deck", "Default"));
                            }
                            paint();
                            return 0;
                        }
                    }
                    // 列表行：删除按钮 / 点击查词
                    if (ly >= L.wbListY && ly <= L.wbListY + L.wbListH && lx >= L.wbListX && lx <= L.wbListX + L.wbListW) {
                        int n = (std::min)((int)wbCards_.size(), 200);
                        float ry = ly - L.wbListY + wbScroll_;
                        if (ry >= 0.0f) {
                            int row = (int)(ry / 56.0f);
                            float inRow = ry - (float)row * 56.0f;
                            if (row >= 0 && row < n && inRow <= 50.0f) {
                                float rx = L.wbListX + 1.0f, rw = L.wbListW - 2.0f;
                                float dcx = rx + rw - 19.0f, dcy = L.wbListY + (float)row * 56.0f - wbScroll_ + 1.0f + 24.0f;
                                float ddx = lx - dcx, ddy = ly - dcy;
                                if (ddx * ddx + ddy * ddy <= 13.0f * 13.0f) {
                                    long long cid = wbCards_[row].id;
                                    learn_.deleteCard(cid);
                                    wbReload();
                                    wbClampScroll();
                                    paint();
                                    return 0;
                                }
                                // 点击行其余部分：原版触发查词弹窗
                                {
                                    const auto& card = wbCards_[row];
                                    openLookup(card.word, card.word, card.reading, L"", card.sentence,
                                               card.sentenceZh, lx, ly);
                                    paint();
                                }
                                return 0;
                            }
                        }
                    }
                    expandIsland();
                    return 0;
                }
                if (transMode_ != 0) {
                    expandIsland();
                    return 0;
                }
                bool hasIn = !strAllBlank(transInput_);
                if (hasIn && lx >= L.inClearX && lx <= L.inClearX + 24.0f && ly >= L.inClearY &&
                    ly <= L.inClearY + 24.0f) {
                    transEndEdit();
                    transClearAll();
                    transHover_ = -1;
                    return 0;
                }
                if (lx >= L.inX && lx <= L.inX + L.inW && ly >= L.inY && ly <= L.inY + L.inH) {
                    transBeginEdit();
                    return 0;
                }
                if (transEditing_) transEndEdit();
                if (ly >= L.goY && ly <= L.goY + L.btnH) {
                    if (lx >= L.goX && lx <= L.goX + L.goW) {
                        if (!transBusy_) transStart(transInput_);
                        return 0;
                    }
                    if (lx >= L.clipX && lx <= L.clipX + L.clipW) {
                        transTranslateClipboard();
                        return 0;
                    }
                    if (lx >= L.langX && lx <= L.langX + L.langW) {
                        transLangMenu(L.langX, L.langY + L.langH + 4.0f);
                        return 0;
                    }
                }
                if (lx >= L.copyX && lx <= L.copyX + 30.0f && ly >= L.copyY && ly <= L.copyY + 30.0f) {
                    transCopyOut();
                    return 0;
                }
                expandIsland();
                return 0;
            }
            if (page_ == PAGE_LAUNCH) {
                if (!launchLoaded_) loadLauncher();
                LaunchUi L = launchUi(b);
                // 顶部工具条
                if (ly >= L.top && ly <= L.top + L.toolbarH) {
                    if (lx >= L.dockX && lx <= L.dockX + L.dockW) {
                        bool on = cfgB("dock.enabled", false);
                        if (cfg_) {
                            cfg_->root.set("dock.enabled", js::Value::boolean(!on));
                            if (!on) cfg_->root.set("dock.edge", js::Value::string("bottom"));
                            cfg_->save();
                        }
                        if (onLauncherChanged_) onLauncherChanged_();
                        paint();
                        return 0;
                    }
                    if (lx >= L.gearX && lx <= L.gearX + 28.0f) {
                        openSettingsTab("general");
                        paint();
                        return 0;
                    }
                    if (lx >= L.addAppX && lx <= L.addAppX + L.addAppW) {
                        launchAddApps();
                        paint();
                        return 0;
                    }
                    if (lx >= L.addDirX && lx <= L.addDirX + L.addDirW) {
                        launchAddFolder();
                        paint();
                        return 0;
                    }
                }
                // 网格：删除钮 / 启动
                const int n2 = (int)launchItems_.size();
                if (ly >= L.gridY && ly <= L.gridY + L.viewH) {
                    for (int i = 0; i < n2; ++i) {
                        int col = i % 4, row = i / 4;
                        float x = L.gridX + col * (L.cw + L.gap);
                        float y = L.gridY + row * (L.ch + L.gap) - launchScroll_;
                        if (lx < x || lx > x + L.cw || ly < y || ly > y + L.ch) continue;
                        if (lx >= x + L.cw - 24.0f && lx <= x + L.cw - 5.0f && ly >= y + 5.0f && ly <= y + 24.0f) {
                            removeLauncherItem(i);
                            paint();
                            return 0;
                        }
                        launchItem(i);
                        return 0;
                    }
                    return 0;
                }
                expandIsland();
                return 0;
            }
            collapseIsland();
            return 0;
        }
        case WM_DROPFILES: {
            HDROP hd = (HDROP)wp;
            UINT cnt = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            for (UINT i = 0; i < cnt; ++i) {
                UINT len = DragQueryFileW(hd, i, nullptr, 0);
                std::wstring p(len, L'\0');
                DragQueryFileW(hd, i, p.data(), len + 1);
                paths.push_back(p);
            }
            DragFinish(hd);
            if (expanded_ && page_ == PAGE_LAUNCH && !launchRenaming_) launchAddPaths(paths);
            return 0;
        }
        case WM_CHAR: {
            if (lkOpen_ && lkEdit_) {
                wchar_t ch = (wchar_t)wp;
                if (ch == 8) {
                    if (lkQueryFresh_) {
                        lkQuery_.clear();
                        lkQueryFresh_ = false;
                    } else if (!lkQuery_.empty()) {
                        lkQuery_.pop_back();
                    }
                    paint();
                    return 0;
                }
                if (ch == 13) {
                    runLookupQuery(lkQuery_);
                    lkEdit_ = false;
                    releaseFocus();
                    paint();
                    return 0;
                }
                if (ch == 27) {
                    lkEdit_ = false;
                    releaseFocus();
                    paint();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    if (lkQueryFresh_) {
                        lkQuery_.clear();
                        lkQueryFresh_ = false;
                    }
                    if (lkQuery_.size() < 40) lkQuery_.push_back(ch);
                    paint();
                }
                return 0;
            }
            if (launchRenaming_ && page_ == PAGE_LAUNCH) {
                wchar_t ch = (wchar_t)wp;
                if (ch == 8) {
                    if (launchRenameFresh_) {
                        launchRenameText_.clear();
                        launchRenameFresh_ = false;
                    } else if (!launchRenameText_.empty()) {
                        launchRenameText_.pop_back();
                    }
                    paint();
                    return 0;
                }
                if (ch == 13) {
                    launchRenameCommit();
                    return 0;
                }
                if (ch == 27) {
                    launchRenameCancel();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    if (launchRenameFresh_) {
                        launchRenameText_.clear();
                        launchRenameFresh_ = false;
                    }
                    if (launchRenameText_.size() < 40) launchRenameText_.push_back(ch);
                    paint();
                }
                return 0;
            }
            if (focusPresetEdit_ != -1 && page_ == PAGE_FOCUS) {
                wchar_t ch = (wchar_t)wp;
                if (!fpeNameFocus_) return 0;
                if (ch == 8) {  // Backspace
                    if (!fpeName_.empty()) fpeName_.pop_back();
                    paint();
                    return 0;
                }
                if (ch == 13) {  // Enter 保存
                    focusPresetSave();
                    return 0;
                }
                if (ch == 27) {
                    focusPresetEndNameFocus();
                    paint();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    if (fpeName_.size() < 12) fpeName_.push_back(ch);
                    paint();
                }
                return 0;
            }
            if (todoEdit_ >= 0 && page_ == PAGE_TODO) {
                wchar_t ch = (wchar_t)wp;
                std::wstring& field = (todoEdit_ == 1) ? todoDue_ : todoText_;
                if (ch == 8) {  // Backspace
                    if (!field.empty()) field.pop_back();
                    paint();
                    return 0;
                }
                if (ch == 13) {  // Enter 添加
                    todoSubmit();
                    return 0;
                }
                if (ch == 27) {
                    todoEndEdit();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    size_t lim = (todoEdit_ == 1) ? 40 : 80;
                    if (field.size() < lim) field.push_back(ch);
                    paint();
                }
                return 0;
            }
            if (schedEdit_ >= 0 && page_ == PAGE_SCHEDULE) {
                wchar_t ch = (wchar_t)wp;
                std::wstring& field = (schedEdit_ == 0) ? schedTitle_ : (schedEdit_ == 1 ? schedDate_ : schedTime_);
                if (ch == 8) {
                    if (!field.empty()) field.pop_back();
                    paint();
                    return 0;
                }
                if (ch == 13) {
                    schedAdd();
                    return 0;
                }
                if (ch == 27) {
                    schedEndEdit();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    size_t lim = (schedEdit_ == 0) ? 80 : 24;
                    if (field.size() < lim) field.push_back(ch);
                    paint();
                }
                return 0;
            }
            if (transEditing_ && page_ == PAGE_TRANS) {
                wchar_t ch = (wchar_t)wp;
                if (transMode_ == 2) {
                    if (ch == 8) {
                        if (!wbSearch_.empty()) wbSearch_.pop_back();
                        wbReload();
                        paint();
                        return 0;
                    }
                    if (ch == 13) {
                        transEndEdit();
                        if (!wbSearch_.empty()) {
                                    // 搜索框回车：直接以搜索词打开查词弹窗（可继续编辑重新查询）
                                    Box bb = islandBox();
                                    openLookup(wbSearch_, wbSearch_, L"", L"", L"", L"", bb.x + bb.w * 0.5f, bb.y + 130.0f);
                                    lkSentence_.clear();
                                    lkSentenceZh_.clear();
                                    paint();
                                }
                        paint();
                        return 0;
                    }
                    if (ch == 27) {
                        transEndEdit();
                        return 0;
                    }
                    if (ch >= 32 && ch != 127) {
                        if (wbSearch_.size() < 60) wbSearch_.push_back(ch);
                        wbReload();
                        paint();
                    }
                    return 0;
                }
                if (ch == 8) {
                    if (!transInput_.empty()) transInput_.pop_back();
                    paint();
                    return 0;
                }
                if (ch == 13) {
                    if (GetKeyState(VK_SHIFT) & 0x8000) {
                        if (transInput_.size() < 2000) transInput_.push_back(L'\n');
                        paint();
                    } else {
                        transStart(transInput_);
                    }
                    return 0;
                }
                if (ch == 27) {
                    transEndEdit();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    if (transInput_.size() < 2000) transInput_.push_back(ch);
                    paint();
                }
                return 0;
            }
            if (stockAddMode_ && page_ == PAGE_STOCK) {
                wchar_t ch = (wchar_t)wp;
                if (ch == 8) {
                    if (!stockAddText_.empty()) stockAddText_.pop_back();
                    stockSearchRes_.clear();
                    stockSearching_ = false;
                    stockSearchTypedAt_ = trimW(stockAddText_).empty() ? 0 : GetTickCount64();
                    paint();
                    return 0;
                }
                if (ch == 13) {
                    stockSubmitAdd();
                    return 0;
                }
                if (ch == 27) {
                    stockEndAdd();
                    return 0;
                }
                if (ch >= 32 && ch != 127) {
                    if (stockAddText_.size() < 40) stockAddText_.push_back(ch);
                    stockSearchRes_.clear();
                    stockSearching_ = false;
                    stockSearchTypedAt_ = GetTickCount64();
                    paint();
                }
                return 0;
            }
            if (!addCityMode_ || page_ != PAGE_WEATHER) break;
            wchar_t ch = (wchar_t)wp;
            if (ch == 8) {  // Backspace
                if (!addCityText_.empty()) addCityText_.pop_back();
                paint();
                return 0;
            }
            if (ch == 13) {  // Enter 提交
                submitAddCity();
                return 0;
            }
            if (ch == 27) {
                endAddCity();
                return 0;
            }
            if (ch >= 32 && ch != 127) {
                if (addCityText_.size() < 30) addCityText_.push_back(ch);
                paint();
            }
            return 0;
        }
        case WM_KEYDOWN: {
            if (lkOpen_) {
                if (wp == VK_RETURN) {
                    if (lkEdit_) {
                        runLookupQuery(lkQuery_);
                        lkEdit_ = false;
                        releaseFocus();
                    } else {
                        runLookupQuery(lkQuery_.empty() ? lkWord_ : lkQuery_);
                    }
                    paint();
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    if (lkEdit_) {
                        lkEdit_ = false;
                        releaseFocus();
                    } else {
                        closeLookup();
                    }
                    paint();
                    return 0;
                }
                return 0;
            }
            if (launchRenaming_ && wp == VK_ESCAPE) {
                launchRenameCancel();
                return 0;
            }
            if (focusPresetEdit_ != -1 && page_ == PAGE_FOCUS && wp == VK_ESCAPE) {
                if (fpeNameFocus_) {
                    focusPresetEndNameFocus();
                    paint();
                } else {
                    focusPresetEdit_ = -1;
                    focusPresetHoverBtn_ = 0;
                    paint();
                }
                return 0;
            }
            if (todoEdit_ >= 0 && wp == VK_ESCAPE) {
                todoEndEdit();
                return 0;
            }
            if (schedEdit_ >= 0 && wp == VK_ESCAPE) {
                schedEndEdit();
                return 0;
            }
            if (transEditing_ && wp == VK_ESCAPE) {
                transEndEdit();
                return 0;
            }
            if (addCityMode_ && wp == VK_ESCAPE) {
                endAddCity();
                return 0;
            }
            if (stockAddMode_ && wp == VK_ESCAPE) {
                stockEndAdd();
                return 0;
            }
            break;
        }
        case WM_KILLFOCUS: {
            if (lkEdit_) {
                lkEdit_ = false;
                releaseFocus();
            }
            if (addCityMode_) endAddCity();
            if (launchRenaming_) launchRenameCommit();
            if (stockAddMode_) stockEndAdd();
            if (todoEdit_ >= 0) todoEndEdit();
            if (schedEdit_ >= 0) schedEndEdit();
            if (transEditing_) transEndEdit();
            if (fpeNameFocus_) focusPresetEndNameFocus();
            return 0;
        }
        case WM_RBUTTONUP: {
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            Box b = islandBox();
            float lx = mx / dpi_, ly = my / dpi_;
            // 顶部导航栏空白/页签区域右键：调整栏位顺序 / 恢复默认顺序（对齐原版 nav.py contextMenuEvent）
            if (t_ > 0.5 && !addCityMode_ && ly >= navRowY(b) && ly <= navRowY(b) + 36.0f &&
                lx >= b.x + 8.0f && lx <= b.x + b.w - 52.0f) {
                navMenu();
                return 0;
            }
            if (page_ == PAGE_LAUNCH && t_ > 0.5 && expanded_ && !launchRenaming_) {
                LaunchUi L = launchUi(b);
                if (ly >= L.gridY && ly <= L.gridY + L.viewH && lx >= L.gridX && lx <= L.x1) {
                    int col = (int)((lx - L.gridX) / (L.cw + L.gap));
                    int row = (int)((ly - L.gridY + launchScroll_) / (L.ch + L.gap));
                    int idx = row * 4 + col;
                    float tx = L.gridX + col * (L.cw + L.gap);
                    float ty = L.gridY + row * (L.ch + L.gap) - launchScroll_;
                    if (col >= 0 && col < 4 && idx >= 0 && idx < (int)launchItems_.size() &&
                        lx >= tx && lx <= tx + L.cw && ly >= ty && ly <= ty + L.ch) {
                        launchTileMenu(idx);
                        return 0;
                    }
                }
            }
            if (page_ == PAGE_WEATHER && t_ > 0.5 && !addCityMode_) {
                const float wtop = b.y + 54.0f;
                std::vector<WeatherData> list = weatherList();
                WeatherHead hd = weatherHeadLayout(b.x, b.w, wtop, list);
                for (size_t i = 0; i < hd.cx.size(); ++i) {
                    if (lx >= hd.cx[i] && lx <= hd.cx[i] + hd.cw[i] && ly >= wtop && ly <= wtop + 30.0f) {
                        weatherChipMenu((int)i);
                        return 0;
                    }
                }
            }
            if (page_ == PAGE_STOCK && t_ > 0.5 && !stockAddMode_) {
                const float lx0 = b.x + 12.0f, top = b.y + 54.0f, W = b.w - 24.0f;
                std::vector<int> ids;
                for (int i = 0; i < (int)stockWatch_.size(); ++i)
                    if (stockMarketMatch(stockWatch_[i], stockMarket_)) ids.push_back(i);
                int visibleRows = (std::max)(1, (int)((stockContentHeight() - 66.0f) / 50.0f));
                float listY = top + 40.0f, viewH = visibleRows * 50.0f;
                if (ly >= listY && ly <= listY + viewH && lx >= lx0 && lx <= lx0 + W) {
                    int row = (int)((ly - listY + stockScroll_) / 50.0f);
                    if (row >= 0 && row < (int)ids.size()) stockRowMenu(row);
                }
                return 0;
            }
            // 其他区域右键：对齐原版 menu_requested → show_menu（设置 / 展开方式 / 细边 / 穿透 / 截图 / 退出）
            islandMenuAt();
            return 0;
        }
        case WM_APP + 1: {
            if (lp == WM_RBUTTONUP) {
                trayMenu();
            } else if (lp == WM_LBUTTONUP) {
                if (GetTickCount64() - trayDblAt_ > 300) {  // 双击后的第二个抬起不触发单击
                    SetTimer(hwnd_, 3, GetDoubleClickTime() ? GetDoubleClickTime() : 300, nullptr);
                }
            } else if (lp == WM_LBUTTONDBLCLK) {
                trayDblAt_ = GetTickCount64();
                KillTimer(hwnd_, 3);
                openSettingsTab("general");
            }
            return 0;
        }
        case WM_APP + 77: {
            std::wstring* latest = (std::wstring*)lp;
            if (latest) {
                showActivity(0, L"发现新版本 " + *latest, L"前往 设置 → 关于与更新 下载", 6.0, 0.0f, false, nullptr, L"\uE713");
                delete latest;
            }
            return 0;
        }
        case WM_APP + 120: {  // 穿透钩子：岛体上的滚轮切收起态视图
            cycleCompactView(wp ? -1 : 1);
            return 0;
        }
        case WM_APP + 121:  // 穿透钩子：岛体上的右键弹菜单
            islandMenuAt();
            return 0;
        case WM_APP + 90:  // 单实例 IPC：settings（wParam 为请求序号）
            openSettingsTab("general");
            ipc::completeExecution((uint64_t)wp, true);
            return 0;
        case WM_APP + 91:  // 单实例 IPC：toggle（对齐原版 toggle()，展开时加 pin 锁）
            togglePage(-1);
            ipc::completeExecution((uint64_t)wp, true);
            return 0;
        case WM_APP + 92: {  // 单实例 IPC：quit
            ipc::completeExecution((uint64_t)wp, true);
            drainOwnedMessages<std::wstring>(hwnd_, WM_APP + 77);
            DestroyWindow(hwnd_);
            return 0;
        }
        case WM_DESTROY:
            styledMenu().close();
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

void Island::trayMenu() {
    if (!cfg_) return;
    std::vector<StyledMenuItem> items;
    auto add = [&](const std::wstring& text, std::function<void()> fn, bool disabled = false) {
        StyledMenuItem it;
        it.text = text;
        it.disabled = disabled;
        it.action = std::move(fn);
        items.push_back(std::move(it));
    };
    auto addSub = [&](const std::wstring& text, std::vector<StyledMenuItem> sub) {
        StyledMenuItem it;
        it.text = text;
        it.submenu = std::move(sub);
        items.push_back(std::move(it));
    };
    auto sep = [&]() {
        StyledMenuItem it;
        it.separator = true;
        items.push_back(std::move(it));
    };

    // 对齐原版 app.py _build_tray_menu：唤醒灵动岛 / 展开收起 / 唤醒应用窗口 / build_menu
    add(L"唤醒灵动岛", [this]() {
        if (!hwnd_) return;
        if (fsHidden_) setFullscreenHidden(false);
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        expandIsland();
        SetForegroundWindow(hwnd_);
        requestFocus();
    });
    add(L"展开 / 收起", [this]() { togglePage(-1); });

    // 唤醒应用窗口子菜单：可见窗口 + restore_hotkey 中正在运行但无可见窗口的 exe
    {
        std::vector<StyledMenuItem> sub;
        std::set<std::wstring> visibleExes;
        auto wins = listTrayAppWindows();
        for (const auto& w : wins) {
            visibleExes.insert(w.exe);
            StyledMenuItem it;
            it.text = w.title;
            HWND h = w.hwnd;
            it.action = [h]() { activateTrayAppWindow(h); };
            sub.push_back(std::move(it));
        }
        std::vector<std::wstring> cands;
        if (const js::Value* m = cfg_->root.path("apps.restore_hotkey"); m && m->type == js::Value::Type::Obj) {
            for (const auto& kv : m->obj) cands.push_back(utf8toW(kv.first));
        } else {
            cands = {L"qq.exe", L"qqnt.exe", L"tim.exe", L"weixin.exe", L"wechat.exe"};
        }
        for (const auto& raw : cands) {
            std::wstring low = asciiLowerW(trimW(raw));
            if (low.empty() || visibleExes.count(low)) continue;
            if (!trayProcessRunning(low)) continue;
            StyledMenuItem it;
            it.text = low;
            it.action = [this, low]() { restoreTrayRunningApp(low, cfg_); };
            sub.push_back(std::move(it));
        }
        if (sub.empty()) {
            StyledMenuItem it;
            it.text = L"没有可唤醒的窗口";
            it.disabled = true;
            sub.push_back(std::move(it));
        }
        addSub(L"唤醒应用窗口", std::move(sub));
    }

    // build_menu
    add(L"设置中心…", [this]() { openSettingsTab("general"); });
    {
        std::vector<std::string> hidden;
        if (const js::Value* hv = cfg_->root.path("island.hidden_pages"))
            if (hv->type == js::Value::Type::Arr)
                for (const auto& it : hv->arr)
                    if (it.type == js::Value::Type::Str) hidden.push_back(it.str);
        std::vector<StyledMenuItem> sub;
        for (int i = 1; i < PAGE_COUNT; ++i) {
            std::string key = kPageKeys[i];
            bool on = std::find(hidden.begin(), hidden.end(), key) == hidden.end();
            StyledMenuItem it;
            it.text = (on ? L"✓  " : L"    ") + std::wstring(kPageTitles[i]);
            it.action = [this, key, on]() {
                if (!cfg_) return;
                std::vector<std::string> hid;
                if (const js::Value* hv = cfg_->root.path("island.hidden_pages"))
                    if (hv->type == js::Value::Type::Arr)
                        for (const auto& v : hv->arr)
                            if (v.type == js::Value::Type::Str && v.str != key) hid.push_back(v.str);
                if (!on) hid.push_back(key);
                js::Value arr;
                arr.type = js::Value::Type::Arr;
                for (const auto& k : hid) arr.arr.push_back(js::Value::string(k));
                cfg_->root.set("island.hidden_pages", arr);
                cfg_->save();
                int oldPage = page_;
                buildNavOrder();
                if (page_ != oldPage) cancelPageInteractions();
                geomDirty_ = true;
                relayout();
                paint();
            };
            sub.push_back(std::move(it));
        }
        addSub(L"显示页面", std::move(sub));
    }
    {
        static const struct { const char* key; const wchar_t* label; } kThemes[] = {
            {"auto", L"跟随背景自动"}, {"light", L"浅色毛玻璃"}, {"dark", L"深色毛玻璃"},
            {"rouge", L"胭脂撞色"},    {"sky", L"晴空渐变"},    {"custom", L"自定义"},
        };
        std::string cur = cfg_->root.strOr("island.theme", "dark");
        std::vector<StyledMenuItem> sub;
        for (const auto& th : kThemes) {
            StyledMenuItem it;
            it.text = (cur == th.key ? L"✓  " : L"    ") + std::wstring(th.label);
            std::string mode = th.key;
            it.action = [this, mode]() {
                if (!cfg_) return;
                cfg_->root.set("island.theme", js::Value::string(mode));
                cfg_->save();
                applyThemeFromConfig(*cfg_);
                if (settings_) settings_->applyTheme();
                geomDirty_ = true;
                paint();
            };
            sub.push_back(std::move(it));
        }
        addSub(L"主题", std::move(sub));
    }
    {
        const std::string curMode = expandModeStr();
        std::vector<StyledMenuItem> sub;
        auto addMode = [&](const char* key, const wchar_t* label) {
            StyledMenuItem it;
            it.text = (curMode == key ? L"✓  " : L"    ") + std::wstring(label);
            std::string m = key;
            it.action = [this, m]() { setExpandMode(m); };
            sub.push_back(std::move(it));
        };
        addMode("hover", L"悬停展开");
        addMode("always", L"常驻展开");
        addMode("never", L"长关");
        addSub(L"展开方式", std::move(sub));
    }
    add((edgeStripCfg_ ? L"✓  " : L"    ") + std::wstring(L"收起时显示极简细边"), [this]() {
        bool on = !edgeStripCfg_;
        if (cfg_) {
            cfg_->root.set("island.edge_strip", js::Value::boolean(on));
            cfg_->save();
        }
        reload({"island"});
    });
    add((clickThrough_ ? L"✓  " : L"    ") + std::wstring(L"可穿透"), [this]() { setPassthrough(!clickThrough_); });
    bool captureVisible = !cfgB("island.exclude_from_capture", false);
    add((captureVisible ? L"✓  " : L"    ") + std::wstring(L"参与截图"), [this, captureVisible]() {
        setCaptureVisible(!captureVisible);
    });
    bool autostart = islandAutostartEnabled();
    add((autostart ? L"✓  " : L"    ") + std::wstring(L"开机自启"),
        [autostart]() { setIslandAutostart(!autostart); });
    add(L"位置与停靠…", [this]() { openSettingsTab("position"); });
    add(L"Dock 栏设置…", [this]() { openSettingsTab("dock"); });
    sep();
    add(L"退出 灵动moss", [this]() { if (hwnd_) DestroyWindow(hwnd_); });
    POINT pt{};
    GetCursorPos(&pt);
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}














// ============================================================================
// 股票页（对齐原版 pages/info.py StocksPage + services/stocks.py）
// ============================================================================
static bool stockMarketMatch(const std::wstring& code, int market) {
    std::wstring c = code;
    for (auto& ch : c)
        if (ch >= L'A' && ch <= L'Z') ch = (wchar_t)(ch - L'A' + L'a');
    if (market == 0) return c.rfind(L"sh", 0) == 0 || c.rfind(L"sz", 0) == 0 || c.rfind(L"bj", 0) == 0;
    if (market == 1) return c.rfind(L"hk", 0) == 0;
    return c.rfind(L"us", 0) == 0;
}

float Island::stockContentHeight() const {
    if (!stockLoaded_) return 300.0f;
    if (stockAddMode_) return 316.0f;
    int cnt = 0;
    for (const auto& w : stockWatch_)
        if (stockMarketMatch(w, stockMarket_)) ++cnt;
    int show = (std::max)(1, (std::min)(5, cnt));
    return (std::max)(220.0f, 40.0f + show * 50.0f + 26.0f);
}

float Island::usageContentHeight() const {
    // 对齐 UsagePage.height = 330（卡片在内部 ScrollArea 滚动）
    return 330.0f;
}

static int stockNthSunday(int year, int month, int n) {
    std::tm t{};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = 1;
    std::mktime(&t);
    int firstWday = t.tm_wday;  // 0=周日
    int day = 1 + ((7 - firstWday) % 7) + (n - 1) * 7;
    return day;
}
static bool stockUsDst(const std::tm& t) {
    int start = stockNthSunday(t.tm_year + 1900, 3, 2);
    int end = stockNthSunday(t.tm_year + 1900, 11, 1);
    int md = (t.tm_mon + 1) * 100 + t.tm_mday;
    int s = 300 + start, e = 1100 + end;
    return md > s && md <= e;
}
static std::wstring stockMarketOfCode(const std::wstring& code) {
    std::wstring c = code;
    for (auto& ch : c)
        if (ch >= L'A' && ch <= L'Z') ch = (wchar_t)(ch - L'A' + L'a');
    if (c.rfind(L"hk", 0) == 0) return L"hk";
    if (c.rfind(L"us", 0) == 0) return L"us";
    return L"a";
}
static std::wstring stockMarketStatus(const std::wstring& market, const std::tm& t) {
    int hm = t.tm_hour * 100 + t.tm_min;
    int wd = t.tm_wday;  // 0=周日, 6=周六（Python weekday: 一=0..日=6）
    int pyWd = (wd + 6) % 7;
    if (market == L"hk") {
        if (pyWd >= 5) return L"休市";
        if ((930 <= hm && hm < 1200) || (1300 <= hm && hm < 1600)) return L"交易中";
        if (1200 <= hm && hm < 1300) return L"午间休市";
        return L"已收盘";
    }
    if (market == L"us") {
        int start = stockUsDst(t) ? 2130 : 2230;
        int end = stockUsDst(t) ? 400 : 500;
        if (hm >= start) return pyWd < 5 ? L"交易中" : L"休市";
        if (hm < end) return (pyWd >= 1 && pyWd <= 5) ? L"交易中" : L"休市";
        return L"已收盘";
    }
    if (pyWd >= 5) return L"休市";
    if (915 <= hm && hm < 930) return L"集合竞价";
    if ((930 <= hm && hm < 1130) || (1300 <= hm && hm < 1500)) return L"交易中";
    if (1130 <= hm && hm < 1300) return L"午间休市";
    return L"已收盘";
}
static std::wstring stockTradeDay(const std::wstring& market, std::tm t) {
    if (market == L"us") {
        std::tm c = t;
        c.tm_hour -= 8;
        std::mktime(&c);
        t = c;
    }
    wchar_t buf[32]{};
    swprintf(buf, 32, L"%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    return buf;
}
static std::wstring stockFmtNum(double v) {
    wchar_t buf[64]{};
    swprintf(buf, 64, L"%g", v);
    return buf;
}
static std::wstring stockFmtPct(double p) {
    wchar_t buf[64]{};
    swprintf(buf, 64, p > 0 ? L"+%.2f%%" : L"%.2f%%", p);
    return buf;
}

void Island::stockCheckAlerts() {
    // 逐行对齐原版 services/stocks.py _check_alerts：仅在对应市场「交易中」提醒；
    // 涨跌幅按档位去重（3%→6%→9%…每次只升一档才提醒）；价格上穿/下破规则每天只提醒一次。
    if (!cfg_ || !cfg_->root.boolOr("stocks.alert_enabled", true)) return;
    double step = cfg_->root.numOr("stocks.pct_alert", 0);
    const js::Value* rules = cfg_->root.path("stocks.alerts");
    std::time_t nowT = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &nowT);
    for (const auto& q : stockQuotes_) {
        if (!q.ok || q.price <= 0) continue;
        std::wstring market = stockMarketOfCode(q.code);
        if (stockMarketStatus(market, local) != L"交易中") continue;
        std::wstring day = stockTradeDay(market, local);
        auto itDay = stockAlertDay_.find(market);
        if (itDay == stockAlertDay_.end() || itDay->second != day) {
            stockAlertDay_[market] = day;
            // 新交易日：清掉该市场相关去重标记
            std::wstring pre = market + L"|";
            for (auto it = stockAlertPctLevel_.begin(); it != stockAlertPctLevel_.end();)
                it = (it->first.rfind(pre, 0) == 0) ? stockAlertPctLevel_.erase(it) : std::next(it);
            for (auto it = stockAlertRuleHit_.begin(); it != stockAlertRuleHit_.end();)
                it = (it->first.rfind(pre, 0) == 0) ? stockAlertRuleHit_.erase(it) : std::next(it);
        }
        std::wstring lc = q.code;
        for (auto& ch : lc)
            if (ch >= L'A' && ch <= L'Z') ch = (wchar_t)(ch - L'A' + L'a');
        std::wstring name = q.name.empty() ? q.code : q.name;
        Color col = q.pct > 0 ? theme().up_c() : theme().down_c();
        if (step > 0 && std::fabs(q.pct) >= step) {
            std::wstring dir = q.pct > 0 ? L"up" : L"down";
            int level = (int)std::floor(std::fabs(q.pct) / step + 1e-9);
            std::wstring key = market + L"|" + lc + L"|" + dir;
            int old = stockAlertPctLevel_[key];
            if (level > old) {
                stockAlertPctLevel_[key] = level;
                showActivity(2, name, name + L" " + stockFmtPct(q.pct), 5.0, 0.0f, false, &col,
                             L"\uF1FE");
            }
        }
        if (rules && rules->type == js::Value::Type::Obj) {
            std::string codeU = wToUtf8(lc);
            const js::Value* rv = rules->find(codeU);
            if (rv && rv->type == js::Value::Type::Obj) {
                for (const wchar_t* kind : {L"above", L"below"}) {
                    const js::Value* tv = rv->find(kind == std::wstring(L"above") ? "above" : "below");
                    if (!tv || (tv->type != js::Value::Type::Num && tv->type != js::Value::Type::Str))
                        continue;
                    double th = 0;
                    if (tv->type == js::Value::Type::Num) th = tv->num;
                    else th = _wtof(utf8ToW(tv->str).c_str());
                    std::wstring key = market + L"|" + lc + L"|" +
                                       (std::wstring(kind) == L"above" ? L"above" : L"below");
                    if (stockAlertRuleHit_[key]) continue;
                    bool above = std::wstring(kind) == L"above";
                    bool hit = above ? (q.price >= th) : (q.price <= th);
                    if (!hit) continue;
                    stockAlertRuleHit_[key] = true;
                    std::wstring text = name + (above ? L" 突破 " : L" 跌破 ") + stockFmtNum(th) +
                                        L"（" + stockFmtNum(q.price) + L"，" + stockFmtPct(q.pct) + L"）";
                    showActivity(2, name, text, 5.0, 0.0f, false, &col, L"\uF1FE");
                }
            }
        }
    }
}

void Island::stockLoadWatch() {
    stockWatch_.clear();
    if (cfg_) {
        const js::Value* a = cfg_->root.path("stocks.watchlist");
        if (a && a->type == js::Value::Type::Arr) {
            for (const auto& v : a->arr)
                if (v.type == js::Value::Type::Str && !v.str.empty()) stockWatch_.push_back(utf8ToW(v.str));
        }
    }
    if (stockWatch_.empty()) {
        stockWatch_ = {L"sh000001", L"sz399001", L"sz399006", L"hk00700", L"usAAPL", L"usNVDA", L"usQQQ"};
    }
    stockLoaded_ = true;
    stockSel_ = -1;
    stockScroll_ = 0.f;
}

void Island::stockSaveWatch() {
    if (!cfg_) return;
    js::Value v;
    v.type = js::Value::Type::Arr;
    for (const auto& w : stockWatch_) {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string u((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), u.data(), n, nullptr, nullptr);
        v.arr.push_back(js::Value::string(u));
    }
    cfg_->root.set("stocks.watchlist", v);
    cfg_->save();
}

void Island::stockRefresh(bool force) {
    if (!stockLoaded_) stockLoadWatch();
    if (g_stockBusy.exchange(true)) return;
    ULONGLONG now = GetTickCount64();
    int sec = cfg_ ? (int)cfg_->root.numOr("stocks.interval", 15) : 15;
    if (sec < 5) sec = 5;
    if (!force && stockLastFetch_ && now - stockLastFetch_ < (ULONGLONG)sec * 1000ULL) {
        g_stockBusy = false;
        return;
    }
    stockLastFetch_ = now;
    std::vector<std::wstring> w = stockWatch_;
    if (!stockPool().submit([w]() {
            runStockWorker(w, L"");
        })) {
        g_stockBusy = false;
    }
}

void Island::stockBeginAdd() {
    stockAddMode_ = true;
    stockAddText_.clear();
    stockSearchRes_.clear();
    stockSearching_ = false;
    stockSearchTypedAt_ = 0;
    stockHover_ = -1;
    expandIsland();
    requestFocus();
    relayout();
    paint();
}

void Island::stockEndAdd() {
    bool was = stockAddMode_;
    stockAddMode_ = false;
    stockAddText_.clear();
    stockSearchRes_.clear();
    stockSearching_ = false;
    stockSearchTypedAt_ = 0;
    releaseFocus();
    if (was && hwnd_) { relayout(); paint(); }
}

void Island::stockDoSearch() {
    if (!stockAddMode_) return;
    std::wstring q = trimW(stockAddText_);
    if (q.empty()) return;
    stockSearching_ = true;
    stockSearchRes_.clear();
    paint();
    if (!stockPool().submit([q]() {
            runStockSearchWorker(q);
        })) {
        stockSearching_ = false;
        paint();
    }
}

void Island::stockAddCode(const std::wstring& rawCode) {
    std::wstring code = normStockCode(rawCode);
    if (code.empty()) return;
    bool exists = false;
    for (const auto& w : stockWatch_)
        if (asciiLowerW(w) == asciiLowerW(code)) { exists = true; break; }
    if (!exists) {
        stockWatch_.push_back(code);
        stockSaveWatch();
    }
    int mk = 0;
    if (code.rfind(L"hk", 0) == 0) mk = 1;
    else if (code.rfind(L"us", 0) == 0) mk = 2;
    stockEndAdd();
    stockMarket_ = mk;
    stockSel_ = -1;
    stockScroll_ = 0.f;
    stockRefresh(true);
    relayout();
    paint();
}

void Island::stockSubmitAdd() {
    stockSearchTypedAt_ = 0;
    stockDoSearch();
}

void Island::stockRowMenu(int idx) {
    // idx 为当前市场过滤后列表下标
    std::vector<int> ids;
    for (int i = 0; i < (int)stockWatch_.size(); ++i)
        if (stockMarketMatch(stockWatch_[i], stockMarket_)) ids.push_back(i);
    if (idx < 0 || idx >= (int)ids.size()) return;
    int wi = ids[idx];
    std::wstring nm = asciiLowerW(stockWatch_[wi]);
    if (wi < (int)stockQuotes_.size() && !stockQuotes_[wi].name.empty()) nm = stockQuotes_[wi].name;
    POINT pt{};
    GetCursorPos(&pt);
    std::vector<StyledMenuItem> items;
    {
        StyledMenuItem it;
        it.text = L"从自选删除 " + nm;
        it.action = [this, wi]() {
            if (wi < 0 || wi >= (int)stockWatch_.size()) return;
            stockWatch_.erase(stockWatch_.begin() + wi);
            stockSel_ = -1;
            stockSaveWatch();
            stockRefresh(true);
            relayout();
            paint();
        };
        items.push_back(std::move(it));
    }
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(items), pt.x, pt.y);
}

void Island::drawStockSearch(float alpha) {
    Box b = islandBox();
    const float lx0 = b.x + 12.0f, top = b.y + 54.0f, W = b.w - 24.0f;
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    // 顶栏（对齐原版 _start_add：市场切换/状态/刷新/加号隐藏；输入框 280 宽右对齐 + 关闭按钮）
    const float edW = 280.0f, edH = 30.0f;
    const float cancelCx = lx0 + W - 14.0f, cancelCy = top + edH * 0.5f;
    const float edX = lx0 + W - 28.0f - 6.0f - edW;
    gfx_.fillRounded(edX, top, edW, edH, 15.0f, white(0.10f * alpha));
    gfx_.strokeRounded(edX + 0.5f, top + 0.5f, edW - 1.0f, edH - 1.0f, 14.5f, 1.0f, rgba(0x6FA8FF, 0.75f * alpha));
    if (stockAddText_.empty())
        gfx_.text(L"搜索网络股票：代码 / 名称 / 拼音", edX + 12.0f, top, edW - 24.0f, edH, 11.5f, 400, t3, 0, 1);
    else
        gfx_.text(stockAddText_, edX + 12.0f, top, edW - 24.0f, edH, 11.5f, 500, t1, 0, 1);
    float cxp = edX + 12.0f + gfx_.textWidth(stockAddText_, 11.5f, 500) + 1.0f;
    if (((GetTickCount64() / 500) % 2) == 0 && cxp < edX + edW - 10.0f)
        gfx_.fillRounded(cxp, top + 8.0f, 1.5f, 14.0f, 0.75f, white(0.9f * alpha));
    gfx_.fillCircle(cancelCx, cancelCy, 14.0f, theme().hover_c(alpha));
    gfx_.strokePath({{cancelCx - 4.0f, cancelCy - 4.0f}, {cancelCx + 4.0f, cancelCy + 4.0f}}, 1.5f, t2);
    gfx_.strokePath({{cancelCx + 4.0f, cancelCy - 4.0f}, {cancelCx - 4.0f, cancelCy + 4.0f}}, 1.5f, t2);

    // 结果列表（内嵌统一列表：名称 + 代码，最多 20 条）
    const float listY = top + 40.0f, rowH = 50.0f;
    int visibleRows = (std::max)(1, (int)((stockContentHeight() - 66.0f) / rowH));
    float viewH = visibleRows * rowH;
    std::wstring q = trimW(stockAddText_);
    if (q.empty() && !stockSearching_) {
        gfx_.text(L"输入代码、名称或拼音，搜索网络股票", lx0, listY + 20.0f, W, 26.0f, 12.0f, 500, t3, 1, 1);
        return;
    }
    if (stockSearching_) {
        gfx_.text(L"正在搜索网络股票…", lx0, listY + 20.0f, W, 26.0f, 12.0f, 500, t3, 1, 1);
        return;
    }
    if (stockSearchRes_.empty()) {
        gfx_.text(L"没有找到匹配的股票", lx0, listY + 20.0f, W, 26.0f, 12.0f, 500, t3, 1, 1);
        return;
    }
    stockMaxScroll_ = (std::max)(0.0f, (float)stockSearchRes_.size() * rowH - viewH);
    if (stockScroll_ > stockMaxScroll_) stockScroll_ = stockMaxScroll_;
    if (stockScroll_ < 0.0f) stockScroll_ = 0.0f;
    gfx_.pushClip(lx0 - 2.0f, listY - 2.0f, W + 4.0f, viewH + 2.0f);
    for (size_t ii = 0; ii < stockSearchRes_.size(); ++ii) {
        float y = listY + (float)ii * rowH - stockScroll_;
        if (y + rowH < listY - 2.0f || y > listY + viewH + 2.0f) continue;
        bool hov = (stockHover_ == 5 + (int)ii);
        if (hov) gfx_.fillRounded(lx0, y, W, rowH - 6.0f, ui::kRowR, theme().hover_c(alpha * 0.75f));
        const auto& it = stockSearchRes_[ii];
        gfx_.text(it.second, lx0 + 14.0f, y + 6.0f, W - 28.0f, 20.0f, 13.0f, 600, t1, 0, 1);
        gfx_.text(it.first, lx0 + 14.0f, y + 25.0f, W - 28.0f, 16.0f, 10.5f, 400, t3, 0, 1);
    }
    gfx_.popClip();
}

void Island::drawStock(float alpha) {
    Box b = islandBox();
    const float lx0 = b.x + 12.0f, top = b.y + 54.0f, W = b.w - 24.0f;
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    if (!stockLoaded_) stockLoadWatch();
    if (stockAddMode_) {
        drawStockSearch(alpha);
        return;
    }

    // 市场切换 + 添加 + 刷新
    const wchar_t* mkt[3] = {L"A股", L"港股", L"美股"};
    float tabW = 50.0f, tabX = lx0;
    for (int i = 0; i < 3; ++i) {
        float x = tabX + i * 54.0f;
        bool sel = (stockMarket_ == i);
        if (sel) {
            gfx_.fillRounded(x, top, tabW, ui::kPillH, ui::kPillR, theme().active_pill(alpha));
        } else if (stockHover_ == i) {
            gfx_.fillRounded(x, top, tabW, ui::kPillH, ui::kPillR, theme().hover_c(alpha));
        }
        gfx_.text(mkt[i], x, top, tabW, ui::kPillH, 11.5f, 600, sel ? theme().pill_text(alpha) : t2, 1, 1);
    }
    const float addX = lx0 + 172.0f, refX = b.x + b.w - 30.0f;
    if (stockAddMode_) {
        float edX = addX, edW = (std::max)(110.0f, refX - 26.0f - addX);
        gfx_.fillRounded(edX, top, edW, 30.0f, 15.0f, white(0.10f * alpha));
        gfx_.strokeRounded(edX + 0.5f, top + 0.5f, edW - 1.0f, 29.0f, 14.5f, 1.0f, rgba(0x6FA8FF, 0.75f * alpha));
        if (stockAddText_.empty())
            gfx_.text(L"代码 / 名称 / 拼音", edX + 12.0f, top, edW - 22.0f, 30.0f, 11.0f, 400, t3, 0, 1);
        else
            gfx_.text(stockAddText_, edX + 12.0f, top, edW - 22.0f, 30.0f, 11.5f, 500, t1, 0, 1);
        float cxp = edX + 12.0f + gfx_.textWidth(stockAddText_, 11.5f, 500) + 1.0f;
        if (((GetTickCount64() / 500) % 2) == 0) gfx_.fillRounded(cxp, top + 8.0f, 1.5f, 14.0f, 0.75f, white(0.9f * alpha));
    } else {
        float acx = addX + 14.0f, acy = top + 15.0f;
        bool hov = stockHover_ == 3;
        drawIconButtonBg(gfx_, acx, acy, alpha, hov);
        gfx_.strokePath({{acx - 5.0f, acy}, {acx + 5.0f, acy}}, 1.6f, hov ? t1 : t2);
        gfx_.strokePath({{acx, acy - 5.0f}, {acx, acy + 5.0f}}, 1.6f, hov ? t1 : t2);
    }
    {
        float rcy = top + 15.0f;
        drawRefreshButton(gfx_, refX, rcy, alpha, stockHover_ == 4, g_stockBusy.load(), stockSpinAt_);
    }

    // 当前市场自选列表
    std::vector<int> ids;
    for (int i = 0; i < (int)stockWatch_.size(); ++i)
        if (stockMarketMatch(stockWatch_[i], stockMarket_)) ids.push_back(i);
    const float listY = top + 40.0f, rowH = 50.0f;
    int visibleRows = (int)((stockContentHeight() - 66.0f) / rowH);
    if (visibleRows < 1) visibleRows = 1;
    float viewH = visibleRows * rowH;
    float contentH = (float)ids.size() * rowH;
    stockMaxScroll_ = (std::max)(0.0f, contentH - viewH);
    if (stockScroll_ > stockMaxScroll_) stockScroll_ = stockMaxScroll_;
    if (stockScroll_ < 0.0f) stockScroll_ = 0.0f;
    if ((int)ids.size() <= visibleRows * 2) {
        // 数据量小，避免滚动条误触
    }
    gfx_.pushClip(lx0 - 2.0f, listY - 2.0f, W + 4.0f, viewH + 2.0f);
    for (size_t ii = 0; ii < ids.size(); ++ii) {
        float y = listY + (float)ii * rowH - stockScroll_;
        if (y + rowH < listY - 2.0f || y > listY + viewH + 2.0f) continue;
        int wi = ids[ii];
        StockQuote q;
        if (wi < (int)stockQuotes_.size()) q = stockQuotes_[wi];
        else q.code = asciiLowerW(stockWatch_[wi]);
        bool hov = (stockHover_ == 5 + (int)ii);
        bool sel = (stockSel_ == wi);
        if (sel || hov) gfx_.fillRounded(lx0, y, W, rowH - 6.0f, ui::kRowR, theme().hover_c(alpha * (sel ? 1.0f : 0.75f)));
        std::wstring nm = q.name.empty() ? q.code : q.name;
        gfx_.text(nm, lx0 + 14.0f, y + 6.0f, W - 128.0f, 20.0f, 13.0f, 600, t1, 0, 1);
        std::wstring sub = q.code;
        if (!q.sym.empty() && q.sym != q.code) sub += L" · " + q.sym;
        gfx_.text(sub, lx0 + 14.0f, y + 25.0f, W - 128.0f, 16.0f, 10.5f, 400, t3, 0, 1);
        if (q.ok) {
            wchar_t pb[32];
            swprintf(pb, 32, L"%.2f", q.price);
            Color pc = q.pct > 0 ? theme().up_c(alpha) : (q.pct < 0 ? theme().down_c(alpha) : t1);
            gfx_.text(pb, lx0 + W - 112.0f, y + 6.0f, 98.0f, 20.0f, 13.5f, 600, pc, 2, 1);
            wchar_t cb[32];
            swprintf(cb, 32, L"%+.2f%%", q.pct);
            Color cc = q.pct > 0 ? theme().up_c(alpha) : (q.pct < 0 ? theme().down_c(alpha) : t2);
            Color bg = cc;
            bg.a = 0.14f * alpha;
            gfx_.fillRounded(lx0 + W - 78.0f, y + 25.0f, 64.0f, 18.0f, 6.0f, bg);
            gfx_.text(cb, lx0 + W - 78.0f, y + 25.0f, 64.0f, 18.0f, 10.5f, 600, cc, 1, 1);
        } else {
            gfx_.text(L"等待行情…", lx0 + W - 128.0f, y + 6.0f, 114.0f, 20.0f, 11.0f, 500, t3, 2, 1);
        }
    }
    gfx_.popClip();
    if (ids.empty()) {
        gfx_.text(L"自选为空，点右上角 + 添加", lx0, listY + 20.0f, W, 26.0f, 12.0f, 500, t3, 1, 1);
    }
    // 底部状态 / 提示
    {
        std::wstring m = stockStatus_;
        ULONGLONG at = stockStatusAt_;
        if (g_stockBusy && GetTickCount64() - at > 4000) {
            m = L"正在更新行情…";
        }
        float fy = listY + viewH + 4.0f;
        if (!m.empty() && GetTickCount64() - at < 6000) {
            gfx_.text(m, lx0, fy, W, 18.0f, 10.5f, 400, t3, 1, 1);
        } else if (!ids.empty()) {
            wchar_t hb[64];
            swprintf(hb, 64, L"自选 %d 只 · 每 %d 秒刷新", (int)ids.size(),
                     cfg_ ? (int)cfg_->root.numOr("stocks.interval", 15) : 15);
            gfx_.text(hb, lx0, fy, W, 18.0f, 10.0f, 400, t3, 1, 1);
        }
    }
}

// ============================================================================
// AI 用量 / 额度页（DeepSeek 余额 + Codex 本机会话 + 自定义供应商）
// ============================================================================
static std::vector<std::wstring> uWrapLines(const Gfx& g, const std::wstring& s, float px, float maxW) {
    std::vector<std::wstring> out;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t nl = s.find(L'\n', pos);
        std::wstring para = s.substr(pos, nl == std::wstring::npos ? std::wstring::npos : nl - pos);
        if (para.empty()) {
            out.push_back(L"");
        } else {
            std::wstring cur;
            for (wchar_t ch : para) {
                std::wstring nxt = cur + ch;
                if (!cur.empty() && g.textWidth(nxt, px, 400) > maxW) {
                    out.push_back(cur);
                    cur.assign(1, ch);
                } else {
                    cur = std::move(nxt);
                }
            }
            if (!cur.empty()) out.push_back(cur);
        }
        if (nl == std::wstring::npos) break;
        pos = nl + 1;
    }
    return out;
}

void Island::usageRebuildCards() {
    // 对齐 UsagePage.rebuild_cards()：数据源由配置决定，每个字段初始「读取中…」
    usageCards_.clear();
    usageScroll_ = 0;
    usageMaxScroll_ = 0;
    usageHover_ = -1;
    auto addCard = [&](const std::wstring& title, const std::vector<std::wstring>& keys) {
        UsageCard c;
        c.title = title;
        for (const auto& k : keys) c.fields.push_back({k, L"读取中…"});
        usageCards_.push_back(std::move(c));
    };
    if (cfgB("usage.show_deepseek", true)) addCard(L"DeepSeek", {L"tokens", L"balance"});
    if (cfgB("usage.show_codex", true)) addCard(L"Codex", {L"session", L"limits"});
    if (cfg_) {
        const js::Value* a = cfg_->root.path("usage.providers");
        if (a && a->type == js::Value::Type::Arr) {
            for (size_t i = 0; i < a->arr.size(); ++i) {
                if (a->arr[i].type != js::Value::Type::Obj) continue;
                std::wstring nm = utf8toW(a->arr[i].strOr("name", ""));
                if (trimW(nm).empty()) nm = L"模型 " + std::to_wstring(i + 1);
                addCard(nm, {L"custom_" + std::to_wstring(i)});
            }
        }
    }
    usageLoaded_ = true;
}

void Island::usageRefresh(bool force) {
    // 对齐 UsagePage.refresh()：pending 期间忽略重复刷新；每个字段独立后台任务
    if (usagePending_ > 0) return;
    time_t nowS = time(nullptr);
    if (!force && usageUpdatedAt_ && (ULONGLONG)nowS - usageUpdatedAt_ <= 60) return;
    if (usageCards_.empty()) usageRebuildCards();
    std::vector<UsageJob> jobs;
    std::string baseUrl = cfg_ ? cfg_->root.strOr("translate.base_url", "") : "";
    if (trimA(baseUrl).empty()) baseUrl = "https://api.deepseek.com";
    std::string apiKey = cfg_ ? cfg_->root.strOr("translate.api_key", "") : "";
    bool lowAlert = cfgB("usage.low_alert", true);
    double threshold = cfg_ ? cfg_->root.numOr("usage.alert_threshold", 10) : 10;
    if (threshold == 0) threshold = 10;
    auto hasField = [&](const std::wstring& key) {
        for (const auto& c : usageCards_)
            for (const auto& f : c.fields)
                if (f.key == key) return true;
        return false;
    };
    if (hasField(L"tokens")) {
        UsageJob j; j.key = L"tokens"; j.kind = 0; jobs.push_back(j);
    }
    if (hasField(L"balance")) {
        UsageJob j; j.key = L"balance"; j.kind = 1; j.baseUrl = baseUrl; j.apiKey = apiKey; jobs.push_back(j);
    }
    if (hasField(L"session")) {
        UsageJob j; j.key = L"session"; j.kind = 2; jobs.push_back(j);
    }
    if (hasField(L"limits")) {
        UsageJob j; j.key = L"limits"; j.kind = 3; jobs.push_back(j);
    }
    if (cfg_) {
        const js::Value* a = cfg_->root.path("usage.providers");
        if (a && a->type == js::Value::Type::Arr) {
            for (size_t i = 0; i < a->arr.size(); ++i) {
                if (a->arr[i].type != js::Value::Type::Obj) continue;
                std::wstring k = L"custom_" + std::to_wstring(i);
                if (!hasField(k)) continue;
                UsageJob j;
                j.key = k;
                j.kind = 4;
                j.lowAlert = lowAlert;
                j.threshold = threshold;
                j.prov.url = utf8toW(a->arr[i].strOr("url", ""));
                j.prov.key = utf8toW(a->arr[i].strOr("key", ""));
                jobs.push_back(j);
            }
        }
    }
    usageLoaded_ = true;
    usageLastFetch_ = GetTickCount64();
    usagePending_ = (int)jobs.size();
    if (jobs.empty()) {
        usageUpdatedAt_ = (ULONGLONG)nowS;
        return;
    }
    g_usageBusy = true;
    for (const auto& j : jobs) startUsageJob(j);
}

void Island::drawUsage(float alpha) {
    // 对齐 ui/pages/usage.py：顶栏右侧状态 + 刷新按钮；下方纵向全宽圆角卡片（标题 15 DemiBold，字段 13px text2）
    Box b = islandBox();
    const float lx0 = b.x + 12.0f, top = b.y + 54.0f, W = b.w - 24.0f;
    Color t1 = theme().text(alpha), t2 = theme().text2(alpha), t3 = theme().text3(alpha);
    const float refX = b.x + b.w - 30.0f;
    {
        float rcy = top + 15.0f;
        drawRefreshButton(gfx_, refX, rcy, alpha, usageHover_ == 0, usagePending_ > 0, usageSpinAt_);
        std::wstring st;
        if (usagePending_ > 0) {
            st = L"正在刷新…";
        } else if (usageUpdatedAt_) {
            time_t t = (time_t)usageUpdatedAt_;
            std::tm tm{};
            localtime_s(&tm, &t);
            wchar_t tb[32];
            swprintf(tb, 32, L"%02d:%02d 更新", tm.tm_hour, tm.tm_min);
            st = tb;
        }
        if (!st.empty())
            gfx_.text(st, lx0, top + 2.0f, W - 52.0f, 24.0f, 11.0f, 400, t3, 2, 1);
    }
    const float listY = top + 36.0f;
    const float viewH = (std::max)(40.0f, 330.0f - 36.0f - 6.0f);
    const float cardW = W, cardR = ui::kCardR, padX = 14.0f, padY = 10.0f, gap = 8.0f;
    const float innerW = cardW - padX * 2.0f;
    // 计算每张卡片高度与总内容高度
    struct CL {
        std::vector<std::vector<std::wstring>> lines;
        float h = 0;
    };
    std::vector<CL> cls;
    float totalH = 0;
    for (const auto& c : usageCards_) {
        CL cl;
        float h = padY + 22.0f;
        if (!c.fields.empty()) h += 5.0f;
        for (size_t fi = 0; fi < c.fields.size(); ++fi) {
            auto ls = uWrapLines(gfx_, c.fields[fi].text, 13.0f, innerW);
            h += (float)ls.size() * 19.0f;
            if (fi + 1 < c.fields.size()) h += 5.0f;
            cl.lines.push_back(std::move(ls));
        }
        h += padY;
        cl.h = h;
        totalH += h + gap;
        cls.push_back(std::move(cl));
    }
    if (!usageCards_.empty()) totalH -= gap;
    usageMaxScroll_ = (std::max)(0.0f, totalH - viewH);
    if (usageScroll_ > usageMaxScroll_) usageScroll_ = usageMaxScroll_;
    if (usageScroll_ < 0.0f) usageScroll_ = 0.0f;
    gfx_.pushClip(lx0 - 2.0f, listY - 2.0f, W + 4.0f, viewH + 4.0f);
    float y = listY - usageScroll_;
    for (size_t i = 0; i < usageCards_.size(); ++i) {
        const UsageCard& c = usageCards_[i];
        float h = cls[i].h;
        if (y + h >= listY - 2.0f && y <= listY + viewH + 2.0f) {
            gfx_.fillRounded(lx0, y, cardW, h, cardR, theme().card(alpha));
            gfx_.text(c.title, lx0 + padX, y + padY, innerW, 22.0f, 15.0f, 600, t1, 0, 1);
            float fy = y + padY + 22.0f + 5.0f;
            for (size_t fi = 0; fi < c.fields.size(); ++fi) {
                const auto& ls = cls[i].lines[fi];
                float fh = (float)ls.size() * 19.0f;
                gfx_.text(c.fields[fi].text, lx0 + padX, fy, innerW, fh, 13.0f, 400, t2, 0, 0, true);
                fy += fh + 5.0f;
            }
        }
        y += h + gap;
    }
    gfx_.popClip();
}
