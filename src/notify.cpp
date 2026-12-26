#include "notify.h"

#include "config.h"
#include "json.h"
#include "mailcheck.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <dwmapi.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winevt.h>

namespace fs = std::filesystem;

namespace {

std::wstring toW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string toU8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower((wint_t)c);
    return s;
}

std::string lowerAscii(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

double epochNow() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (double)((u.QuadPart - 116444736000000000ULL) / 10000000ULL) +
           (double)(u.QuadPart % 10000000ULL) / 1e7;
}

double filetimeToEpoch(long long ft) {
    if (ft <= 0) return epochNow();
    return ((double)ft - 116444736000000000.0) / 1e7;
}

size_t findCI(const std::string& hay, const std::string& needle, size_t from) {
    if (needle.empty()) return from;
    std::string lh = lowerAscii(hay);
    std::string ln = lowerAscii(needle);
    return lh.find(ln, from);
}

std::string stripTags(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in = false;
    for (char c : s) {
        if (c == '<') in = true;
        else if (c == '>') in = false;
        else if (!in) out.push_back(c);
    }
    return out;
}

std::wstring htmlUnescape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != L'&') {
            out.push_back(s[i]);
            continue;
        }
        size_t semi = s.find(L';', i + 1);
        if (semi == std::wstring::npos || semi - i > 10) {
            out.push_back(s[i]);
            continue;
        }
        std::wstring ent = s.substr(i + 1, semi - i - 1);
        bool done = true;
        if (ent == L"amp") out.push_back(L'&');
        else if (ent == L"lt") out.push_back(L'<');
        else if (ent == L"gt") out.push_back(L'>');
        else if (ent == L"quot") out.push_back(L'"');
        else if (ent == L"apos" || ent == L"#39") out.push_back(L'\'');
        else if (ent == L"nbsp") out.push_back(L' ');
        else if (ent.size() >= 2 && ent[0] == L'#') {
            wchar_t* endp = nullptr;
            long code = 0;
            if (ent[1] == L'x' || ent[1] == L'X') code = wcstol(ent.c_str() + 2, &endp, 16);
            else code = wcstol(ent.c_str() + 1, &endp, 10);
            if (code > 0 && code < 0x110000) {
                if (code < 0x10000) out.push_back((wchar_t)code);
                else {
                    code -= 0x10000;
                    out.push_back((wchar_t)(0xD800 + (code >> 10)));
                    out.push_back((wchar_t)(0xDC00 + (code & 0x3FF)));
                }
            } else out.append(L"&").append(ent).append(L";");
        } else {
            done = false;
            out.push_back(L'&');
        }
        if (done) i = semi;
    }
    return out;
}

const std::set<std::wstring>& skipSenders() {
    static const std::set<std::wstring> k = {L"qq", L"tim", L"微信", L"weixin", L"wechat",
                                             L"新消息", L"系统通知"};
    return k;
}

// 从 toast XML 中提取最有意义的发送者 / 群名，跳过自闭合 <text/>、attribution 与泛化应用名。
std::wstring toastFirstText(const std::string& payload) {
    std::vector<std::wstring> cands;
    size_t pos = 0;
    while (pos < payload.size()) {
        size_t t = findCI(payload, "<text", pos);
        if (t == std::string::npos) break;
        size_t nameEnd = t + 5;
        if (nameEnd < payload.size()) {
            char c = payload[nameEnd];
            bool boundary = !(isalnum((unsigned char)c) || c == '_' || c == '-');
            if (!boundary) {
                pos = t + 5;
                continue;
            }
        }
        size_t gt = payload.find('>', nameEnd);
        if (gt == std::string::npos) break;
        std::string attrs = payload.substr(nameEnd, gt - nameEnd);
        std::string al = lowerAscii(attrs);
        size_t lastNs = al.find_last_not_of(" \t\r\n");
        if (lastNs != std::string::npos && al[lastNs] == '/') {  // 自闭合 <text .../>
            pos = gt + 1;
            continue;
        }
        size_t close = findCI(payload, "</text>", gt + 1);
        if (close == std::string::npos) break;
        std::string body = payload.substr(gt + 1, close - (gt + 1));
        pos = close + 7;
        // placement=attribution 跳过
        bool attribution = false;
        size_t pl = al.find("placement");
        while (pl != std::string::npos) {
            size_t eq = al.find('=', pl + 9);
            if (eq != std::string::npos) {
                size_t v = eq + 1;
                while (v < al.size() && (al[v] == ' ' || al[v] == '\t')) ++v;
                char q = (v < al.size()) ? al[v] : 0;
                if (q == '"' || q == '\'') ++v;
                if (al.compare(v, 11, "attribution") == 0) { attribution = true; break; }
            }
            pl = al.find("placement", pl + 9);
        }
        if (attribution) continue;
        std::wstring tw = trimW(htmlUnescape(toW(stripTags(body))));
        if (!tw.empty()) {
            if (tw.size() > 40) tw.resize(40);
            cands.push_back(tw);
        }
    }
    for (const auto& c : cands) {
        if (!skipSenders().count(lowerW(c))) return c;
    }
    return L"";
}

// 提取 toast XML 中所有非 attribution 文本节点，供邮件验证码识别使用。
std::wstring toastAllText(const std::string& payload) {
    std::wstring out;
    size_t pos = 0;
    while (pos < payload.size()) {
        size_t t = findCI(payload, "<text", pos);
        if (t == std::string::npos) break;
        size_t nameEnd = t + 5;
        if (nameEnd < payload.size()) {
            char c = payload[nameEnd];
            bool boundary = !(isalnum((unsigned char)c) || c == '_' || c == '-');
            if (!boundary) {
                pos = t + 5;
                continue;
            }
        }
        size_t gt = payload.find('>', nameEnd);
        if (gt == std::string::npos) break;
        std::string attrs = payload.substr(nameEnd, gt - nameEnd);
        std::string al = lowerAscii(attrs);
        size_t lastNs = al.find_last_not_of(" \t\r\n");
        if (lastNs != std::string::npos && al[lastNs] == '/') {
            pos = gt + 1;
            continue;
        }
        size_t close = findCI(payload, "</text>", gt + 1);
        if (close == std::string::npos) break;
        std::string body = payload.substr(gt + 1, close - (gt + 1));
        pos = close + 7;
        bool attribution = false;
        size_t pl = al.find("placement");
        while (pl != std::string::npos) {
            size_t eq = al.find('=', pl + 9);
            if (eq != std::string::npos) {
                size_t v = eq + 1;
                while (v < al.size() && (al[v] == ' ' || al[v] == '\t')) ++v;
                char q = (v < al.size()) ? al[v] : 0;
                if (q == '"' || q == '\'') ++v;
                if (al.compare(v, 11, "attribution") == 0) { attribution = true; break; }
            }
            pl = al.find("placement", pl + 9);
        }
        if (attribution) continue;
        std::wstring tw = trimW(htmlUnescape(toW(stripTags(body))));
        if (!tw.empty()) {
            if (!out.empty()) out.push_back(L'\n');
            out += tw;
        }
    }
    return out;
}

std::wstring toastLaunch(const std::string& payload) {
    size_t t = findCI(payload, "<toast", 0);
    if (t == std::string::npos) return L"";
    size_t gt = payload.find('>', t + 6);
    if (gt == std::string::npos) return L"";
    std::string attrs = payload.substr(t + 6, gt - (t + 6));
    std::string al = lowerAscii(attrs);
    size_t p = al.find("launch");
    while (p != std::string::npos) {
        bool boundary = (p == 0) || !(isalnum((unsigned char)al[p - 1]) || al[p - 1] == '_' || al[p - 1] == '-');
        if (boundary) {
            size_t v = p + 6;
            while (v < al.size() && (al[v] == ' ' || al[v] == '\t')) ++v;
            if (v < al.size() && al[v] == '=') {
                ++v;
                while (v < al.size() && (al[v] == ' ' || al[v] == '\t')) ++v;
                if (v < attrs.size() && (attrs[v] == '"' || attrs[v] == '\'')) {
                    char q = attrs[v++];
                    size_t e = attrs.find(q, v);
                    if (e == std::string::npos) e = attrs.size();
                    std::string uri = attrs.substr(v, e - v);
                    return trimW(htmlUnescape(toW(uri)));
                }
            }
        }
        p = al.find("launch", p + 6);
    }
    return L"";
}

// ---------------- hwnd -> exe ----------------

std::wstring exeOfHwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return L"";
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return L"";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[1024]{};
    DWORD sz = 1024;
    std::wstring out;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
        fs::path p(buf);
        out = lowerW(p.filename().wstring());
    }
    CloseHandle(h);
    return out;
}

struct ProcMap {
    std::wstring kind, name;
};

std::map<std::wstring, ProcMap> builtinFlashProcs() {
    static const std::map<std::wstring, ProcMap> m = {
        {L"qq.exe", {L"qq", L"QQ"}},           {L"qqnt.exe", {L"qq", L"QQ"}},
        {L"tim.exe", {L"qq", L"QQ"}},          {L"weixin.exe", {L"wechat", L"微信"}},
        {L"wechat.exe", {L"wechat", L"微信"}}, {L"thunderbird.exe", {L"mail", L"邮件"}},
        {L"mailmaster.exe", {L"mail", L"邮箱大师"}}, {L"neteasemail.exe", {L"mail", L"网易邮箱"}},
        {L"foxmail.exe", {L"mail", L"Foxmail"}}, {L"olk.exe", {L"mail", L"Outlook"}},
        {L"outlook.exe", {L"mail", L"Outlook"}},
    };
    return m;
}

std::map<std::wstring, ProcMap> flashProcs(const js::Value& root) {
    auto procs = builtinFlashProcs();
    const js::Value* cust = root.path("notify.flash_processes");
    if (cust && cust->type == js::Value::Type::Obj) {
        for (const auto& kv : cust->obj) {
            if (kv.second.type != js::Value::Type::Obj) continue;
            ProcMap pm;
            pm.kind = toW(kv.second.strOr("kind", "other"));
            pm.name = toW(kv.second.strOr("name", toU8(pm.kind)));
            procs[lowerW(toW(kv.first))] = pm;
        }
    }
    return procs;
}

bool isShellWindow(const std::wstring& title) {
    static const std::set<std::wstring> k = {
        L"qq", L"tim", L"qq消息", L"微信", L"wechat", L"weixin", L"新消息", L"系统通知",
        L"天气", L"qq空间", L"qq邮箱", L"qq音乐", L"qq频道", L"qq看点", L"腾讯文档",
        L"腾讯会议", L"腾讯新闻", L"qq运动", L"qq钱包", L"qq游戏", L"qq直播", L"qq阅读",
        L"qq小程序", L"qq安全中心", L"qq安全", L"安全中心", L"登录", L"登录qq", L"设置",
        L"更新", L"检查更新", L"版本更新", L"主面板"};
    std::wstring t = lowerW(trimW(title));
    if (t.empty() || k.count(t)) return true;
    // 正则版：^(qq|tim|微信|wechat|weixin)[\s\-–—_]*(登录|设置|更新|检查更新|主面板|快捷登录|天气|频道|...)
    static const wchar_t* heads[] = {L"qq", L"tim", L"微信", L"wechat", L"weixin"};
    static const wchar_t* tails[] = {L"登录", L"设置", L"更新", L"检查更新", L"主面板", L"快捷登录",
                                     L"天气", L"频道", L"看点", L"空间", L"邮箱", L"音乐", L"文档",
                                     L"会议", L"小程序", L"游戏", L"直播", L"阅读", L"运动", L"钱包",
                                     L"安全", L"帮助"};
    for (const wchar_t* h : heads) {
        size_t hl = wcslen(h);
        if (t.compare(0, hl, h) != 0) continue;
        size_t p = hl;
        while (p < t.size() && (t[p] == L' ' || t[p] == L'-' || t[p] == L'–' || t[p] == L'—' || t[p] == L'_')) ++p;
        std::wstring rest = t.substr(p);
        for (const wchar_t* tl : tails)
            if (rest == tl) return true;
    }
    return false;
}

struct HandlerDef {
    std::wstring prefix, name, kind;
};

std::vector<HandlerDef> toastApps(const js::Value& root) {
    static const std::vector<HandlerDef> builtin = {
        {L"QQ", L"QQ", L"qq"},
        {L"Tencent.QQ", L"QQ", L"qq"},
        {L"com.tencent.qq", L"QQ", L"qq"},
        {L"TIM", L"TIM", L"qq"},
        {L"Weixin", L"微信", L"wechat"},
        {L"WeChat", L"微信", L"wechat"},
        {L"Tencent.WeChat", L"微信", L"wechat"},
        {L"ThunderbirdToast", L"邮件", L"mail"},
        {L"MailMaster", L"邮箱大师", L"mail"},
        {L"Netease.MailMaster", L"邮箱大师", L"mail"},
        {L"网易邮箱", L"网易邮箱", L"mail"},
        {L"163邮箱", L"网易邮箱", L"mail"},
        {L"126邮箱", L"网易邮箱", L"mail"},
        {L"mail.163.com", L"网易邮箱", L"mail"},
        {L"mail.126.com", L"网易邮箱", L"mail"},
        {L"yeah.net", L"网易邮箱", L"mail"},
        {L"Foxmail", L"Foxmail", L"mail"},
        {L"Microsoft.Office.OUTLOOK", L"Outlook", L"mail"},
        {L"Microsoft.OutlookForWindows", L"Outlook", L"mail"},
        {L"Gmail", L"Gmail", L"mail"},
        {L"mail.google.com", L"Gmail", L"mail"},
    };
    std::vector<HandlerDef> out = builtin;
    const js::Value* cust = root.path("notify.toast_apps");
    if (cust && cust->type == js::Value::Type::Obj) {
        for (const auto& kv : cust->obj) {
            if (kv.second.type != js::Value::Type::Obj) continue;
            HandlerDef d;
            d.prefix = toW(kv.first);
            d.kind = toW(kv.second.strOr("kind", "other"));
            d.name = toW(kv.second.strOr("name", toU8(d.kind)));
            bool replaced = false;
            for (auto& e : out) {
                if (lowerW(e.prefix) == lowerW(d.prefix)) {
                    e = d;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) out.push_back(d);
        }
    }
    return out;
}

bool mapHandler(const std::wstring& primary, const js::Value& root, HandlerDef& out) {
    if (primary.empty()) return false;
    std::wstring norm = primary;
    for (auto& c : norm)
        if (c == L'\\' || c == L'/') c = L'/';
    size_t slash = norm.find_last_of(L'/');
    std::wstring base = slash == std::wstring::npos ? norm : norm.substr(slash + 1);
    size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos) base = base.substr(0, dot);
    auto apps = toastApps(root);
    for (const std::wstring& cand : {norm, base}) {
        std::wstring low = lowerW(cand);
        for (const auto& m : apps) {
            std::wstring pl = lowerW(m.prefix);
            if (low.size() < pl.size() || low.compare(0, pl.size(), pl) != 0) continue;
            std::wstring rest = cand.size() > m.prefix.size() ? cand.substr(m.prefix.size()) : L"";
            if (rest.empty() || iswalnum(rest[0])) {
                out = m;
                return true;
            }
        }
    }
    return false;
}

// ---------------- winsqlite3 动态加载 ----------------

struct SqApi {
    void* dll = nullptr;
    int (*open_v2)(const char*, void**, int, const char*) = nullptr;
    int (*prepare_v2)(void*, const char*, int, void**, const char**) = nullptr;
    int (*step)(void*) = nullptr;
    long long (*column_int64)(void*, int) = nullptr;
    const unsigned char* (*column_text)(void*, int) = nullptr;
    const void* (*column_blob)(void*, int) = nullptr;
    int (*column_bytes)(void*, int) = nullptr;
    int (*column_type)(void*, int) = nullptr;
    int (*finalize)(void*) = nullptr;
    int (*close)(void*) = nullptr;
    bool ok() const { return dll && open_v2 && prepare_v2 && step && column_int64; }
};

SqApi& sq() {
    static SqApi a;
    static bool tried = false;
    if (!tried) {
        tried = true;
        a.dll = (void*)LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (a.dll) {
            a.open_v2 = (decltype(a.open_v2))GetProcAddress((HMODULE)a.dll, "sqlite3_open_v2");
            a.prepare_v2 = (decltype(a.prepare_v2))GetProcAddress((HMODULE)a.dll, "sqlite3_prepare_v2");
            a.step = (decltype(a.step))GetProcAddress((HMODULE)a.dll, "sqlite3_step");
            a.column_int64 = (decltype(a.column_int64))GetProcAddress((HMODULE)a.dll, "sqlite3_column_int64");
            a.column_text = (decltype(a.column_text))GetProcAddress((HMODULE)a.dll, "sqlite3_column_text");
            a.column_blob = (decltype(a.column_blob))GetProcAddress((HMODULE)a.dll, "sqlite3_column_blob");
            a.column_bytes = (decltype(a.column_bytes))GetProcAddress((HMODULE)a.dll, "sqlite3_column_bytes");
            a.column_type = (decltype(a.column_type))GetProcAddress((HMODULE)a.dll, "sqlite3_column_type");
            a.finalize = (decltype(a.finalize))GetProcAddress((HMODULE)a.dll, "sqlite3_finalize");
            a.close = (decltype(a.close))GetProcAddress((HMODULE)a.dll, "sqlite3_close");
        }
    }
    return a;
}

std::wstring wpnDbPath() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH * 2);
    if (!n) return L"";
    std::wstring p(buf, n);
    p += L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
    return p;
}

// ---------------- Thunderbird mbox 兜底 ----------------

std::wstring thunderbirdProfile() {
    wchar_t ab[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", ab, MAX_PATH * 2);
    if (!n) return L"";
    fs::path root = fs::path(std::wstring(ab, n)) / L"Thunderbird";
    fs::path ini = root / L"profiles.ini";
    std::error_code ec;
    if (!fs::exists(ini, ec)) return L"";
    std::ifstream f(ini);
    if (!f) return L"";
    struct Prof { std::map<std::string, std::string> kv; };
    std::vector<Prof> installs, profiles;
    std::string section;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        line = line.substr(a);
        if (line[0] == '[') {
            size_t e = line.find(']');
            section = lowerAscii(line.substr(1, e == std::string::npos ? std::string::npos : e - 1));
            if (section.rfind("install", 0) == 0) installs.push_back({});
            else if (section.rfind("profile", 0) == 0) profiles.push_back({});
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = lowerAscii(line.substr(0, eq));
        std::string v = line.substr(eq + 1);
        if (!installs.empty() && section.rfind("install", 0) == 0) installs.back().kv[k] = v;
        else if (!profiles.empty() && section.rfind("profile", 0) == 0) profiles.back().kv[k] = v;
    }
    std::vector<std::pair<std::string, bool>> cands;
    for (auto& p : installs) {
        auto it = p.kv.find("default");
        if (it != p.kv.end() && !it->second.empty()) cands.push_back({it->second, true});
    }
    for (auto& p : profiles) {
        auto it = p.kv.find("path");
        if (it == p.kv.end() || it->second.empty()) continue;
        auto d = p.kv.find("default");
        if (d != p.kv.end() && d->second == "1") {
            auto r = p.kv.find("isrelative");
            cands.push_back({it->second, !(r != p.kv.end() && r->second == "0")});
        }
    }
    for (auto& p : profiles) {
        auto it = p.kv.find("path");
        if (it == p.kv.end() || it->second.empty()) continue;
        auto d = p.kv.find("default");
        if (d != p.kv.end() && d->second == "1") continue;
        auto r = p.kv.find("isrelative");
        cands.push_back({it->second, !(r != p.kv.end() && r->second == "0")});
    }
    for (auto& c : cands) {
        fs::path p = c.second ? (root / fs::path(toW(c.first))) : fs::path(toW(c.first));
        if (fs::is_directory(p / L"ImapMail", ec) || fs::is_directory(p / L"Mail", ec)) return p.wstring();
    }
    return L"";
}

std::wstring hhmmOf(double t) {
    time_t tt = (time_t)t;
    struct tm lt{};
    localtime_s(&lt, &tt);
    wchar_t buf[16];
    swprintf(buf, 16, L"%02d:%02d", lt.tm_hour, lt.tm_min);
    return buf;
}

// ---------------- 打开消息窗口助手（对齐原版 services/system.py）----------------

bool processRunning(const std::wstring& exe) {
    if (exe.empty()) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe.c_str()) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

HWND findAnyWindow(const std::set<std::wstring>& exes) {
    if (exes.empty()) return nullptr;
    struct Ctx {
        const std::set<std::wstring>* exes;
        HWND found;
    } ctx{&exes, nullptr};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            if (!IsWindowVisible(h)) return TRUE;
            if (GetWindowTextLengthW(h) <= 0) return TRUE;
            if (c->exes->count(exeOfHwnd(h))) {
                c->found = h;
                return FALSE;
            }
            return TRUE;
        },
        (LPARAM)&ctx);
    return ctx.found;
}

void ensureOnScreen(HWND h) {
    RECT r{};
    if (!GetWindowRect(h, &r)) return;
    HMONITOR hm = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    if (!hm) return;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hm, &mi)) return;
    RECT wa = mi.rcWork;
    int w = r.right - r.left, hh = r.bottom - r.top;
    bool outside = (r.right <= wa.left + 8 || r.left >= wa.right - 8 || r.bottom <= wa.top + 8 ||
                    r.top >= wa.bottom - 8);
    if (!outside) return;
    int x = wa.left + (std::max)(0, (int)(wa.right - wa.left - w) / 2);
    int y = wa.top + (std::max)(0, (int)(wa.bottom - wa.top - hh) / 2);
    SetWindowPos(h, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

bool activateWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    ensureOnScreen(hwnd);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    ShowWindow(hwnd, SW_SHOW);
    // 不再模拟按 Alt（会让 QQ / 微信进入菜单模式）；失败时临时挂接前台线程输入队列
    BOOL ok = SetForegroundWindow(hwnd);
    if (!ok || GetForegroundWindow() != hwnd) {
        HWND fg = GetForegroundWindow();
        DWORD curTid = GetCurrentThreadId();
        DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        DWORD tgtTid = GetWindowThreadProcessId(hwnd, nullptr);
        std::vector<DWORD> attached;
        for (DWORD t : {fgTid, tgtTid}) {
            if (t && t != curTid && AttachThreadInput(curTid, t, TRUE)) attached.push_back(t);
        }
        BringWindowToTop(hwnd);
        ok = SetForegroundWindow(hwnd);
        for (DWORD t : attached) AttachThreadInput(curTid, t, FALSE);
    }
    BringWindowToTop(hwnd);
    return ok || GetForegroundWindow() == hwnd;
}

bool sendHotkey(const std::wstring& spec) {
    std::vector<WORD> mods;
    WORD key = 0;
    size_t start = 0;
    while (start <= spec.size()) {
        size_t plus = spec.find(L'+', start);
        std::wstring tok = trimW(lowerW(spec.substr(start, plus == std::wstring::npos ? std::wstring::npos : plus - start)));
        start = plus == std::wstring::npos ? spec.size() + 1 : plus + 1;
        if (tok.empty()) continue;
        if (tok == L"ctrl" || tok == L"control") mods.push_back(VK_CONTROL);
        else if (tok == L"alt") mods.push_back(VK_MENU);
        else if (tok == L"shift") mods.push_back(VK_SHIFT);
        else if (tok == L"win" || tok == L"meta" || tok == L"super") mods.push_back(VK_LWIN);
        else if (tok.size() == 1) {
            SHORT v = VkKeyScanW(tok[0]);
            if (v != -1) key = (WORD)(v & 0xFF);
        } else if (tok.size() >= 2 && tok[0] == L'f' && iswdigit(tok[1])) {
            int n = _wtoi(tok.c_str() + 1);
            if (n >= 1 && n <= 24) key = (WORD)(VK_F1 + n - 1);
        } else if (tok == L"space") key = VK_SPACE;
        else if (tok == L"tab") key = VK_TAB;
        else if (tok == L"enter" || tok == L"return") key = VK_RETURN;
        else if (tok == L"esc" || tok == L"escape") key = VK_ESCAPE;
    }
    if (!key) return false;
    std::vector<INPUT> ins;
    auto addKey = [&](WORD vk, bool up) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
        ins.push_back(in);
    };
    for (WORD m : mods) addKey(m, false);
    addKey(key, false);
    addKey(key, true);
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) addKey(*it, true);
    return SendInput((UINT)ins.size(), ins.data(), sizeof(INPUT)) == ins.size();
}

std::wstring hotkeyFor(const js::Value& snap, const std::wstring& exe, const std::wstring& kind) {
    std::wstring low = lowerW(exe);
    const char* keyName = (kind == L"unread") ? "apps.unread_hotkey" : "apps.restore_hotkey";
    if (const js::Value* m = snap.path(keyName); m && m->type == js::Value::Type::Obj) {
        for (const auto& kv : m->obj) {
            if (lowerW(toW(kv.first)) == low && kv.second.type == js::Value::Type::Str && !kv.second.str.empty())
                return toW(kv.second.str);
        }
    }
    if (kind == L"unread") {
        if (low == L"qq.exe" || low == L"qqnt.exe" || low == L"tim.exe") return L"Ctrl+Alt+Q";
        return L"";
    }
    if (low == L"qq.exe" || low == L"qqnt.exe" || low == L"tim.exe") return L"Ctrl+Alt+Z";
    if (low == L"weixin.exe" || low == L"wechat.exe") return L"Ctrl+Alt+W";
    return L"";
}

HWND waitWindow(const std::set<std::wstring>& exes, int timeoutMs) {
    ULONGLONG end = GetTickCount64() + (ULONGLONG)timeoutMs;
    for (;;) {
        HWND h = findAnyWindow(exes);
        if (h) return h;
        if (GetTickCount64() >= end) break;
        Sleep(100);
    }
    return nullptr;
}

HWND hotkeyOpenAny(const js::Value& snap, const std::set<std::wstring>& exes, const std::wstring& kind,
                   int timeoutMs = 1500) {
    for (const auto& exe : exes) {
        if (!processRunning(exe)) continue;
        std::wstring hk = hotkeyFor(snap, exe, kind);
        if (hk.empty()) continue;
        if (!sendHotkey(hk)) continue;
        std::set<std::wstring> one{exe};
        HWND h = waitWindow(one, timeoutMs);
        if (h) return h;
    }
    return nullptr;
}

// Electron 托盘宿主窗口（QQ / 微信）的图标 id 扫描 + 模拟点击
std::vector<HWND> trayHosts(const std::set<std::wstring>& exes) {
    std::vector<HWND> out;
    struct Ctx {
        const std::set<std::wstring>* exes;
        std::vector<HWND>* out;
    } ctx{&exes, &out};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            wchar_t cls[128]{};
            if (!GetClassNameW(h, cls, 128)) return TRUE;
            if (wcscmp(cls, L"Electron_NotifyIconHostWindow") != 0) return TRUE;
            if (c->exes->count(exeOfHwnd(h))) c->out->push_back(h);
            return TRUE;
        },
        (LPARAM)&ctx);
    return out;
}

std::vector<int> trayIconIds(HWND host) {
    std::vector<int> ids;
    for (int i = 0; i < 24; ++i) {
        NOTIFYICONIDENTIFIER ident{};
        ident.cbSize = sizeof(ident);
        ident.hWnd = host;
        ident.uID = (UINT)i;
        RECT r{};
        if (SUCCEEDED(Shell_NotifyIconGetRect(&ident, &r))) ids.push_back(i);
    }
    return ids;
}

void clickAt(int x, int y) {
    POINT old{};
    GetCursorPos(&old);
    SetCursorPos(x, y);
    Sleep(30);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    SendInput(1, &in, sizeof(in));
    Sleep(50);
    in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(1, &in, sizeof(in));
    Sleep(50);
    SetCursorPos(old.x, old.y);
}

bool openLatestChat(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    bool already = GetForegroundWindow() == hwnd;
    if (!activateWindow(hwnd)) return false;
    if (already) return true;
    Sleep(400);
    if (GetForegroundWindow() != hwnd) return false;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return false;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w < 600 || h < 400) return false;
    int x = r.left + (int)(w * 0.12);
    int y = r.top + (int)(h * 0.155);
    HWND target = WindowFromPoint(POINT{x, y});
    if (!target || GetAncestor(target, GA_ROOT) != hwnd) return false;
    clickAt(x, y);
    return true;
}

HWND trayClick(const std::set<std::wstring>& exes) {
    if (exes.empty()) return nullptr;
    auto hosts = trayHosts(exes);
    if (hosts.empty()) return nullptr;
    const UINT appMsg = WM_APP + 1, userMsg = WM_USER + 1;
    for (HWND host : hosts) {
        auto ids = trayIconIds(host);
        if (ids.empty()) ids.push_back(1);
        for (int id : ids) {
            PostMessageW(host, appMsg, (WPARAM)id, WM_LBUTTONDBLCLK);
            HWND h = waitWindow(exes, 1200);
            if (h) return h;
            for (UINT btn : {WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, WM_LBUTTONUP})
                PostMessageW(host, appMsg, (WPARAM)id, btn);
            h = waitWindow(exes, 1000);
            if (h) return h;
            PostMessageW(host, userMsg, (WPARAM)id, WM_LBUTTONDBLCLK);
            h = waitWindow(exes, 600);
            if (h) return h;
        }
    }
    return nullptr;
}

}  // namespace

// ============================================================================

void NotifyService::start(Config* cfg) {
    if (running_) return;
    cfg_ = cfg;
    // 原版行为：mail.imap 为空时首次从 Thunderbird prefs.js 导入账户（不含密码，需用户自填授权码）
    {
        js::Value snap = cfg_->snapshot();
        const js::Value* imap = snap.path("mail.imap");
        bool empty = !imap || imap->type != js::Value::Type::Arr || imap->arr.empty();
        if (empty) {
            auto accts = thunderbirdAccounts();
            if (!accts.empty()) {
                js::Value arr;
                arr.type = js::Value::Type::Arr;
                for (auto& a : accts) {
                    js::Value o;
                    o.type = js::Value::Type::Obj;
                    o.set("host", js::Value::string(a.host));
                    o.set("port", js::Value::number(a.port));
                    o.set("user", js::Value::string(a.user));
                    o.set("password", js::Value::string(""));
                    o.set("enabled", js::Value::boolean(true));
                    arr.arr.push_back(o);
                }
                snap.set("mail.imap", arr);
                cfg_->applyValidated(snap);
            }
        }
    }
    running_ = true;
    mailCancel_.store(false);
    th_ = std::thread([this]() { run(); });
    mailRunning_ = true;
    mailTh_ = std::thread([this]() { runMail(); });
}

void NotifyService::beginShutdown() {
    mailCancel_.store(true);
    if (mailRunning_.exchange(false)) mailWakeCv_.notify_all();
    if (running_.exchange(false)) wakeCv_.notify_all();
}

void NotifyService::stop() {
    beginShutdown();
    if (mailTh_.joinable() && mailTh_.get_id() != std::this_thread::get_id()) mailTh_.join();
    if (th_.joinable() && th_.get_id() != std::this_thread::get_id()) th_.join();
}

void NotifyService::runMail() {
    auto waitFor = [this](int ms) -> bool {
        std::unique_lock<std::mutex> lk(mailWakeMx_);
        mailWakeCv_.wait_for(lk, std::chrono::milliseconds(ms), [this]() { return !mailRunning_.load() || mailCancel_.load(); });
        return mailRunning_.load() && !mailCancel_.load();
    };
    // 原版首次检查延迟 8 秒，之后按 mail.interval_s（最小 30 秒）
    if (!waitFor(8000)) return;
    while (mailRunning_ && !mailCancel_.load()) {
        js::Value snap = cfg_->snapshot();
        std::vector<ImapAccount> accts;
        if (const js::Value* arr = snap.path("mail.imap"); arr && arr->type == js::Value::Type::Arr) {
            for (const auto& it : arr->arr) {
                if (it.type != js::Value::Type::Obj) continue;
                if (const js::Value* en = it.find("enabled"); en && en->type == js::Value::Type::Bool && !en->b)
                    continue;
                auto getStr = [&](const char* k) -> std::string {
                    const js::Value* v = it.find(k);
                    return (v && v->type == js::Value::Type::Str) ? v->str : std::string();
                };
                ImapAccount a;
                a.host = getStr("host");
                a.user = getStr("user");
                a.password = getStr("password");
                if (const js::Value* pv = it.find("port"); pv && pv->type == js::Value::Type::Num && pv->num > 0)
                    a.port = (int)pv->num;
                if (!a.host.empty() && !a.user.empty() && !a.password.empty()) accts.push_back(a);
            }
        }
        for (auto& a : accts) {
            if (!mailRunning_ || mailCancel_.load()) break;
            // 单账户 8 秒总预算（连接+TLS握手+全部 IMAP 命令），取消标志在 <=100ms 的 socket 等待分片内生效，
            // 明显小于退出 watchdog 15 秒宽限；DNS 解析阶段由系统解析器执行，无法被取消标志中断（见 mailcheck.h）。
            ImapCheckResult r = imapCheckAccount(a, 8, &mailCancel_);
            if (mailCancel_.load() || !mailRunning_) break;
            std::wstring userW = toW(a.user);
            bool sameUser = false;
            bool anyChange = false;
            bool first = false;
            if (r.ok) {
                auto it = mailKnown_.find(userW);
                first = (it == mailKnown_.end());
                const std::set<std::string>& prev = first ? std::set<std::string>{} : it->second;
                for (auto& u : r.unseen)
                    if (!prev.count(u)) {
                        anyChange = true;
                        break;
                    }
                mailKnown_[userW] = r.unseen;
            }
            {
                std::lock_guard<std::mutex> lk(mx_);
                time_t tt = time(nullptr);
                struct tm lt{};
                localtime_s(&lt, &tt);
                wchar_t tb[16];
                swprintf(tb, 16, L"%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
                mailLastTime_ = tb;
                if (!r.ok) mailLastStatus_ = L"失败：" + toW(r.error);
                else mailLastStatus_ = L"正常 · 未读 " + std::to_wstring(r.unseen.size()) + L" 封";
                (void)sameUser;
            }
            if (!r.ok) continue;
            if (!first && anyChange && !thunderbirdRunning()) {
                NotifyEntry e;
                e.kind = L"mail";
                e.name = L"邮件";
                e.source = L"imap";
                e.time = epochNow();
                for (auto& c : r.codes) {
                    VerifyEvent ve;
                    ve.code = toW(c.first);
                    ve.subject = toW(c.second);
                    e.code = ve.code;
                    std::lock_guard<std::mutex> lk(mx_);
                    verifyEvents_.push_back(ve);
                }
                emit(e);
            }
        }
        int sec = (int)std::clamp(snap.numOr("mail.interval_s", 120.0), 30.0, 3600.0);
        if (!waitFor(sec * 1000)) break;
    }
}

bool NotifyService::popVerify(VerifyEvent& out) {
    std::lock_guard<std::mutex> lk(mx_);
    if (verifyEvents_.empty()) return false;
    out = verifyEvents_.front();
    verifyEvents_.pop_front();
    return true;
}

std::wstring NotifyService::mailSummary() {
    int total = 0, ready = 0;
    if (cfg_) {
        js::Value snap = cfg_->snapshot();
        if (const js::Value* arr = snap.path("mail.imap"); arr && arr->type == js::Value::Type::Arr) {
            for (const auto& it : arr->arr) {
                if (it.type != js::Value::Type::Obj) continue;
                const js::Value* en = it.find("enabled");
                if (en && en->type == js::Value::Type::Bool && !en->b) continue;
                ++total;
                const js::Value* host = it.find("host");
                const js::Value* user = it.find("user");
                const js::Value* pass = it.find("password");
                if (host && host->type == js::Value::Type::Str && !host->str.empty() && user &&
                    user->type == js::Value::Type::Str && !user->str.empty() && pass &&
                    pass->type == js::Value::Type::Str && !pass->str.empty())
                    ++ready;
            }
        }
    }
    std::wstring st, tm;
    {
        std::lock_guard<std::mutex> lk(mx_);
        st = mailLastStatus_;
        tm = mailLastTime_;
    }
    std::wstring out = L"IMAP 账户 " + std::to_wstring(total) + L" 个（已填授权码 " + std::to_wstring(ready) +
                       L" 个）";
    if (ready == 0) out += L" · 未检查";
    else out += L" · 最近检查=" + (tm.empty() ? L"—" : tm) + (st.empty() ? L"" : L" · " + st);
    return out;
}

void NotifyService::run() {
    // 订阅「推送通知平台」事件日志：有新 toast 时立刻唤醒轮询，替代每秒查库
    // 订阅失败时保持 1 秒轮询；成功时降频到 4 秒兜底（对齐原版 services/notify.py _ToastWake）
    HANDLE wakeEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    EVT_HANDLE sub = nullptr;
    if (wakeEv) {
        sub = EvtSubscribe(nullptr, wakeEv, L"Microsoft-Windows-PushNotification-Platform/Operational",
                           L"*[System[(EventID=3052 or EventID=3054 or EventID=3055 or EventID=3056 or EventID=3153)]]",
                           nullptr, nullptr, nullptr, EvtSubscribeToFutureEvents);
    }
    auto drainWake = [&]() {
        if (!sub) return;
        EVT_HANDLE buf[16];
        DWORD n = 0;
        for (int round = 0; round < 8; ++round) {
            if (!EvtNext(sub, 16, buf, 0, 0, &n) || n == 0) break;
            for (DWORD i = 0; i < n; ++i) {
                if (buf[i]) EvtClose(buf[i]);
            }
        }
    };
    if (sub) drainWake();
    // 首次立即建立基线（通知库 MAX(Id) 与邮箱文件大小），不把历史通知当新消息
    pollDb();
    scanMail();
    scanMailMaster();
    lastMailScanMs_ = (long long)GetTickCount64();
    lastMailMasterMs_ = lastMailScanMs_;
    long long lastPollMs = lastMailScanMs_;
    while (running_) {
        bool woke = false;
        if (sub && wakeEv) {
            if (WaitForSingleObject(wakeEv, 300) == WAIT_OBJECT_0) {
                ResetEvent(wakeEv);
                drainWake();
                woke = true;
            }
        } else {
            {
                std::unique_lock<std::mutex> lk(wakeMx_);
                wakeCv_.wait_for(lk, std::chrono::milliseconds(300), [this]() { return !running_.load(); });
            }
        }
        if (!running_) break;
        long long nowMs = (long long)GetTickCount64();
        if (woke || nowMs - lastPollMs >= (sub ? 4000 : 1000)) {
            lastPollMs = nowMs;
            pollDb();
        }
        if (nowMs - lastMailScanMs_ >= 20000) {
            lastMailScanMs_ = nowMs;
            scanMail();
        }
        if (nowMs - lastMailMasterMs_ >= 1000) {
            lastMailMasterMs_ = nowMs;
            scanMailMaster();
        }
    }
    if (sub) EvtClose(sub);
    if (wakeEv) CloseHandle(wakeEv);
}

bool NotifyService::dndActive(const js::Value* root, double now) const {
    if (!root) return false;
    if (root->boolOr("notify.dnd", false)) return true;
    if (root->boolOr("focus.dnd", true) && focusChecker_) {
        try {
            if (focusChecker_()) return true;
        } catch (...) {
        }
    }
    std::wstring s = trimW(toW(root->strOr("notify.dnd_start", "")));
    std::wstring e = trimW(toW(root->strOr("notify.dnd_end", "")));
    if (!s.empty() && !e.empty()) {
        auto minutes = [](const std::wstring& v, int& out) -> bool {
            size_t c = v.find(L':');
            if (c == std::wstring::npos) return false;
            try {
                out = std::stoi(v.substr(0, c)) * 60 + std::stoi(v.substr(c + 1));
                return true;
            } catch (...) {
                return false;
            }
        };
        int a = 0, b = 0;
        if (minutes(s, a) && minutes(e, b)) {
            time_t tt = (time_t)now;
            struct tm lt{};
            localtime_s(&lt, &tt);
            int cm = lt.tm_hour * 60 + lt.tm_min;
            if (a <= b) return a <= cm && cm < b;
            return cm >= a || cm < b;
        }
    }
    return false;
}

std::vector<NotifyEntry> NotifyService::history() {
    std::lock_guard<std::mutex> lk(mx_);
    return history_;
}

NotifyCounts NotifyService::counts() {
    std::lock_guard<std::mutex> lk(mx_);
    return counts_;
}

bool NotifyService::popEvent(NotifyEntry& out) {
    std::lock_guard<std::mutex> lk(mx_);
    if (events_.empty()) return false;
    out = events_.front();
    events_.pop_front();
    return true;
}

void NotifyService::clearAll() {
    std::lock_guard<std::mutex> lk(mx_);
    counts_ = NotifyCounts{};
}

void NotifyService::clearKind(const std::wstring& kind) {
    std::lock_guard<std::mutex> lk(mx_);
    if (kind == L"qq") counts_.qq = 0;
    else if (kind == L"wechat") counts_.wechat = 0;
    else if (kind == L"mail") counts_.mail = 0;
}

void NotifyService::clearHistory() {
    std::lock_guard<std::mutex> lk(mx_);
    history_.clear();
    counts_ = NotifyCounts{};
}

void NotifyService::emit(const NotifyEntry& in) {
    if (!cfg_) return;
    js::Value snap = cfg_->snapshot();
    // 静音应用：仍可在历史里查看，但不会弹出提醒（原版会直接丢弃，不计数）
    if (const js::Value* mv = snap.path("notify.muted_apps"); mv && mv->type == js::Value::Type::Arr) {
        for (const auto& it : mv->arr)
            if (it.type == js::Value::Type::Str && toW(it.str) == in.kind) return;
    }
    double now = in.time > 0 ? in.time : epochNow();
    double dedupeWindow = std::clamp(snap.numOr("notify.dedupe_window_s", 8.0), 0.5, 120.0);
    double mergeWin = std::clamp(snap.numOr("notify.merge_window_s", 4.0), 0.5, 60.0);
    bool mergeOn = snap.boolOr("notify.merge", true);
    bool dnd = dndActive(&snap, now);

    NotifyEntry d = in;
    if (d.eventId.empty()) {
        wchar_t eb[128];
        swprintf(eb, 128, L"%ls:%ls:%lld", d.kind.c_str(), d.source.c_str(), (long long)(now * 1000.0));
        d.eventId = eb;
    }

    std::lock_guard<std::mutex> lk(mx_);
    size_t lim = (std::min)(history_.size(), (size_t)6);
    for (size_t i = 0; i < lim; ++i) {
        NotifyEntry& item = history_[i];
        if (item.kind != d.kind) continue;
        double age = now - item.time;
        if (age > dedupeWindow) continue;
        bool sameSender = (item.sender == d.sender);
        bool flashToToast = (d.source == L"toast" && item.source == L"flash" && age < 2.5);
        bool sameEvent = false;
        if (flashToToast) sameEvent = true;
        else if (!item.eventId.empty() && !d.eventId.empty()) sameEvent = (item.eventId == d.eventId);
        else sameEvent = (sameSender && item.source == d.source && age <= mergeWin);
        if (!sameEvent) continue;
        if (!d.sender.empty() && item.sender.empty()) item.sender = d.sender;
        if (!d.launch.empty()) item.launch = d.launch;
        if (!d.code.empty()) item.code = d.code;
        if (d.source == L"toast") item.source = L"toast";
        if (mergeOn) item.count = (item.count <= 0 ? 1 : item.count) + 1;
        item.time = now;
        lastByKind_[d.kind] = now;
        if (!dnd) {
            if (events_.size() >= 16) events_.pop_front();
            events_.push_back(item);
        }
        return;
    }
    lastByKind_[d.kind] = now;
    if (d.kind == L"mail") {
        d.sender.clear();
        if (d.source == L"toast") lastMailToast_ = now;
    }
    d.time = now;
    d.count = 1;
    history_.insert(history_.begin(), d);
    if (history_.size() > 50) history_.resize(50);
    if (d.kind == L"qq") ++counts_.qq;
    else if (d.kind == L"wechat") ++counts_.wechat;
    else if (d.kind == L"mail") ++counts_.mail;
    if (!dnd) {
        if (events_.size() >= 16) events_.pop_front();
        events_.push_back(d);
    }
}

void NotifyService::inject(const std::wstring& kind, const std::wstring& name, const std::wstring& sender,
                           const std::wstring& source) {
    NotifyEntry e;
    e.kind = kind;
    e.name = name.empty() ? (kind == L"qq" ? L"QQ" : kind == L"wechat" ? L"微信" : L"邮件") : name;
    e.sender = sender;
    e.source = source;
    e.time = epochNow();
    emit(e);
}

void NotifyService::onFlash(HWND hwnd) {
    if (!cfg_ || !hwnd) return;
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) return;
    int tl = GetWindowTextLengthW(hwnd);
    if (tl <= 0) return;
    std::wstring title((size_t)tl + 1, L'\0');
    GetWindowTextW(hwnd, title.data(), tl + 1);
    title.resize((size_t)tl);
    HWND fg = GetForegroundWindow();
    if (hwnd == fg) return;
    std::wstring exe = exeOfHwnd(hwnd);
    if (exe.empty()) return;
    if (fg && exeOfHwnd(fg) == exe) return;
    js::Value snap = cfg_->snapshot();
    auto procs = flashProcs(snap);
    auto it = procs.find(exe);
    if (it == procs.end()) return;
    const ProcMap& pm = it->second;
    if ((pm.kind == L"qq" || pm.kind == L"wechat") && isShellWindow(title)) return;
    double now = epochNow();
    {
        std::lock_guard<std::mutex> lk(mx_);
        lastHwnd_[pm.kind] = {hwnd, now};
        auto lb = lastByKind_.find(pm.kind);
        if (lb != lastByKind_.end() && now - lb->second < 8.0) return;
    }
    NotifyEntry e;
    e.kind = pm.kind;
    e.name = pm.name;
    e.source = L"flash";
    e.time = now;
    emit(e);
}

void NotifyService::pollDb() {
    SqApi& s = sq();
    if (!s.ok() || !cfg_) return;
    std::wstring wp = wpnDbPath();
    if (wp.empty()) return;
    std::error_code ec;
    if (!fs::exists(wp, ec)) return;

    std::string u8 = toU8(wp);
    for (auto& c : u8)
        if (c == '\\') c = '/';
    std::string uri = "file:" + u8 + "?mode=ro";

    void* db = nullptr;
    // 最多 4 次重试（数据库被系统短暂锁住）
    int rc = -1;
    for (int i = 0; i < 4; ++i) {
        rc = s.open_v2(uri.c_str(), &db, 0x1 | 0x40, nullptr);  // READONLY | URI
        if (rc == 0 && db) break;
        if (db) { s.close(db); db = nullptr; }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    if (rc != 0 || !db) return;

    auto queryOne = [&](const std::string& sql, std::vector<std::vector<js::Value>>& unused) {
        (void)sql;
        (void)unused;
    };
    (void)queryOne;

    auto prepare = [&](const std::string& sql, void** stmt) -> bool {
        *stmt = nullptr;
        if (s.prepare_v2(db, sql.c_str(), (int)sql.size(), stmt, nullptr) != 0 || !*stmt) return false;
        return true;
    };

    long long curMax = 0, maxTs = 0;
    {
        void* st = nullptr;
        if (!prepare("SELECT MAX(n.Id), MAX(n.ArrivalTime) FROM Notification n", &st)) {
            s.close(db);
            return;
        }
        if (s.step(st) == 100) {
            curMax = s.column_int64(st, 0);
            maxTs = s.column_int64(st, 1);
        }
        s.finalize(st);
    }

    if (!baseline_) {
        baseline_ = true;
        maxId_ = curMax;
        maxTs_ = maxTs;
        s.close(db);
        return;
    }
    bool rebuilt = curMax < maxId_;
    if (!rebuilt && curMax == maxId_ && maxTs <= maxTs_) {
        s.close(db);
        return;
    }
    long long lastMax = maxId_, lastTs = maxTs_;
    std::string cols =
        "SELECT n.Id, h.PrimaryId, n.ArrivalTime, n.Type, n.Payload FROM Notification n "
        "JOIN NotificationHandler h ON h.RecordId = n.HandlerId ";
    std::string sql;
    if (rebuilt || curMax == maxId_) {
        if (lastTs <= 0) {
            maxId_ = curMax;
            maxTs_ = maxTs;
            s.close(db);
            return;
        }
        sql = cols + "WHERE n.ArrivalTime > " + std::to_string(lastTs) + " ORDER BY n.Id LIMIT 500";
    } else {
        sql = cols + "WHERE n.Id > " + std::to_string(lastMax) + " ORDER BY n.Id LIMIT 500";
    }
    struct Row {
        long long id, arrival;
        std::wstring primary, type;
        std::string payload;
    };
    std::vector<Row> rows;
    {
        void* st = nullptr;
        if (prepare(sql, &st)) {
            while (s.step(st) == 100) {
                Row r{};
                r.id = s.column_int64(st, 0);
                const unsigned char* pt = s.column_text(st, 1);
                if (pt) r.primary = toW((const char*)pt);
                r.arrival = s.column_int64(st, 2);
                const unsigned char* tt = s.column_text(st, 3);
                if (tt) r.type = lowerW(toW((const char*)tt));
                int ctype = s.column_type ? s.column_type(st, 4) : 3;
                if (ctype == 4 && s.column_blob) {
                    const void* pb = s.column_blob(st, 4);
                    int nb = s.column_bytes ? s.column_bytes(st, 4) : 0;
                    if (pb && nb > 0) r.payload.assign((const char*)pb, (size_t)nb);
                } else {
                    const unsigned char* ptx = s.column_text(st, 4);
                    int nb = s.column_bytes ? s.column_bytes(st, 4) : 0;
                    if (ptx && nb > 0) r.payload.assign((const char*)ptx, (size_t)nb);
                }
                rows.push_back(std::move(r));
            }
            s.finalize(st);
        }
    }
    long long newMax = std::max(rebuilt ? 0LL : lastMax, curMax);
    long long newTs = std::max(lastTs, maxTs);
    for (const auto& r : rows) {
        newMax = std::max(newMax, r.id);
        newTs = std::max(newTs, r.arrival);
    }
    maxId_ = newMax;
    maxTs_ = newTs;
    s.close(db);

    if (rows.empty()) return;
    js::Value snap = cfg_->snapshot();
    for (const auto& r : rows) {
        if (!r.type.empty() && r.type != L"toast") continue;
        HandlerDef m;
        if (!mapHandler(r.primary, snap, m)) continue;
        std::wstring kind = m.kind.empty() ? L"other" : m.kind;
        std::wstring sender, launch;
        if (kind == L"qq" || kind == L"wechat") {
            sender = toastFirstText(r.payload);
            if (sender.empty()) continue;  // 没有真实会话内容，多半是登录/更新/广告类系统通知
            launch = toastLaunch(r.payload);
            if (!launch.empty()) {
                std::lock_guard<std::mutex> lk(mx_);
                lastLaunch_[kind] = {launch, epochNow()};
            }
        }
        NotifyEntry e;
        e.kind = kind;
        e.name = m.name.empty() ? kind : m.name;
        e.sender = sender;
        e.launch = launch;
        e.source = L"toast";
        e.time = filetimeToEpoch(r.arrival);
        if (kind == L"mail") {
            // Windows 邮件通知（邮箱大师/Foxmail/Outlook/Thunderbird 等）同样识别验证码：
            // 没有配置 IMAP 也能自动复制并在历史列表保留可点击复制的验证码。
            std::wstring all = toastAllText(r.payload);
            std::string code = extractMailCode(toU8(all));
            if (!code.empty()) {
                e.code = toW(code);
                VerifyEvent ve;
                ve.code = e.code;
                std::wstring subj = toastFirstText(r.payload);
                ve.subject = subj.empty() ? L"新邮件" : subj;
                std::lock_guard<std::mutex> lk(mx_);
                verifyEvents_.push_back(ve);
            }
        }
        emit(e);
    }
}

// 邮箱大师（网易 MailMaster）使用自绘通知窗口，不写入 Windows 通知数据库；
// 这里直接轮询其本地 mail.db 收件箱，发现新邮件后复用验证码识别与消息页逻辑。
void NotifyService::scanMailMaster() {
    SqApi& s = sq();
    if (!s.ok() || !cfg_) return;
    wchar_t lb[MAX_PATH * 2]{};
    DWORD ln = GetEnvironmentVariableW(L"LOCALAPPDATA", lb, MAX_PATH * 2);
    if (!ln) return;
    fs::path base = fs::path(std::wstring(lb, ln)) / L"NetEase" / L"MailMaster" / L"data";
    std::error_code ec;
    fs::path appDb = base / L"app.db";
    if (!fs::exists(appDb, ec)) return;

    auto openUri = [&](const std::wstring& path, void** outDb) -> bool {
        std::string u8 = toU8(path);
        for (auto& c : u8)
            if (c == '\\') c = '/';
        std::string uri = "file:" + u8 + "?mode=ro";
        void* db = nullptr;
        int rc = s.open_v2(uri.c_str(), &db, 0x1 | 0x40, nullptr);  // READONLY | URI
        if (rc != 0 || !db) {
            if (db) s.close(db);
            return false;
        }
        *outDb = db;
        return true;
    };

    long long nowMs = (long long)GetTickCount64();
    if (mailMasterDbs_.empty() || nowMs - lastMailMasterDiscoverMs_ >= 60000) {
        lastMailMasterDiscoverMs_ = nowMs;
        std::vector<std::wstring> dbs;
        void* adb = nullptr;
        if (openUri(appDb.wstring(), &adb)) {
            void* st = nullptr;
            const char* sql = "SELECT DataPath FROM Account WHERE IFNULL(Valid,1)=1";
            if (s.prepare_v2(adb, sql, (int)std::strlen(sql), &st, nullptr) == 0 && st) {
                while (s.step(st) == 100) {
                    const unsigned char* p = s.column_text ? s.column_text(st, 0) : nullptr;
                    if (!p) continue;
                    std::wstring dp = toW((const char*)p);
                    if (dp.empty()) continue;
                    fs::path mp = fs::path(dp) / L"mail.db";
                    if (fs::exists(mp, ec)) dbs.push_back(mp.wstring());
                }
                s.finalize(st);
            }
            s.close(adb);
        }
        std::sort(dbs.begin(), dbs.end());
        dbs.erase(std::unique(dbs.begin(), dbs.end()), dbs.end());
        mailMasterDbs_ = std::move(dbs);
    }

    for (const auto& dbp : mailMasterDbs_) {
        if (!running_ || !cfg_) return;
        if (!fs::exists(dbp, ec)) continue;
        void* db = nullptr;
        if (!openUri(dbp, &db)) continue;
        long long curMax = 0;
        void* st = nullptr;
        const char* maxSql = "SELECT IFNULL(MAX(LocalId),0) FROM MailMeta";
        if (s.prepare_v2(db, maxSql, (int)std::strlen(maxSql), &st, nullptr) != 0 || !st) {
            s.close(db);
            continue;
        }
        if (s.step(st) == 100) curMax = s.column_int64(st, 0);
        s.finalize(st);

        auto it = mailMasterMaxId_.find(dbp);
        if (it == mailMasterMaxId_.end() || curMax < it->second) {
            // 首次扫描只建立基线，不把历史邮件当成新通知；数据库重建时同样重置基线
            mailMasterMaxId_[dbp] = curMax;
            s.close(db);
            continue;
        }
        long long last = it->second;
        if (curMax <= last) {
            s.close(db);
            continue;
        }

        struct MRow {
            long long id = 0;
            std::wstring subject, summary;
            double time = 0;
        };
        std::vector<MRow> rows;
        std::string sql =
            "SELECT m.LocalId, IFNULL(m.Subject,''), IFNULL(m.Summary,''), IFNULL(m.ReceivedDate,0) "
            "FROM MailMeta m JOIN Mailbox b ON b.Id=m.Mailbox "
            "WHERE m.LocalId > " +
            std::to_string(last) +
            " AND b.Type=1 AND IFNULL(m.Deleted,0)=0 ORDER BY m.LocalId ASC LIMIT 50";
        bool queryOk = false;
        if (s.prepare_v2(db, sql.c_str(), (int)sql.size(), &st, nullptr) == 0 && st) {
            queryOk = true;
            while (s.step(st) == 100) {
                MRow r;
                r.id = s.column_int64(st, 0);
                const unsigned char* p1 = s.column_text ? s.column_text(st, 1) : nullptr;
                const unsigned char* p2 = s.column_text ? s.column_text(st, 2) : nullptr;
                if (p1) r.subject = toW((const char*)p1);
                if (p2) r.summary = toW((const char*)p2);
                long long rv = s.column_int64(st, 3);
                r.time = rv > 0 ? (double)rv / 1000.0 : epochNow();
                rows.push_back(std::move(r));
            }
            s.finalize(st);
        }
        s.close(db);
        if (!queryOk) continue;

        long long newMax = (std::max)(last, curMax);
        for (const auto& r : rows) {
            if (!running_ || !cfg_) return;
            if (r.id > newMax) newMax = r.id;
            std::wstring all = r.subject;
            if (!r.summary.empty()) {
                if (!all.empty()) all += L"\n";
                all += r.summary;
            }
            std::string code = extractMailCode(toU8(all));
            NotifyEntry e;
            e.kind = L"mail";
            e.name = L"邮箱大师";
            e.source = L"mailmaster";
            e.time = r.time;
            e.eventId = L"mailmaster:" + dbp + L":" + std::to_wstring(r.id);
            if (!code.empty()) {
                e.code = toW(code);
                VerifyEvent ve;
                ve.code = e.code;
                ve.subject = r.subject.empty() ? L"新邮件" : r.subject;
                std::lock_guard<std::mutex> lk(mx_);
                verifyEvents_.push_back(ve);
            }
            emit(e);
        }
        mailMasterMaxId_[dbp] = newMax;
    }
}

bool NotifyService::scanMail() {
    if (!cfg_) return false;
    static std::wstring profile;
    static bool profileTried = false;
    if (!profileTried) {
        profileTried = true;
        profile = thunderbirdProfile();
    }
    if (profile.empty()) return false;
    std::map<std::wstring, long long> st;
    std::error_code ec;
    for (const wchar_t* sub : {L"ImapMail", L"Mail"}) {
        fs::path base = fs::path(profile) / sub;
        if (!fs::is_directory(base, ec)) continue;
        fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec);
        fs::recursive_directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2)) continue;
            std::wstring fn = it->path().filename().wstring();
            if (fn != L"INBOX" && fn != L"Inbox") continue;
            auto sz = it->file_size(e2);
            if (e2) continue;
            st[it->path().wstring()] = (long long)sz;
        }
        ec.clear();
    }
    bool grew = false;
    if (mailInit_) {
        for (auto& kv : st) {
            auto p = inboxSizes_.find(kv.first);
            if (p != inboxSizes_.end() && kv.second > p->second) {
                grew = true;
                break;
            }
        }
    }
    inboxSizes_ = std::move(st);
    bool first = !mailInit_;
    mailInit_ = true;
    if (first || !grew) return false;
    double now = epochNow();
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (now - lastMailToast_ <= 60.0) return false;
    }
    js::Value snap = cfg_->snapshot();
    std::wstring name = L"邮件";
    if (const js::Value* apps = snap.path("notify.toast_apps"); apps && apps->type == js::Value::Type::Obj) {
        for (const auto& kv : apps->obj) {
            if (lowerW(toW(kv.first)) == L"thunderbirdtoast" && kv.second.type == js::Value::Type::Obj) {
                name = toW(kv.second.strOr("name", "邮件"));
                break;
            }
        }
    }
    NotifyEntry e;
    e.kind = L"mail";
    e.name = name;
    e.source = L"file";
    e.time = now;
    emit(e);
    return true;
}

void NotifyService::open(const std::wstring& kind) {
    if (!cfg_) return;
    js::Value snap = cfg_->snapshot();
    auto procs = flashProcs(snap);
    std::set<std::wstring> exes;
    std::wstring fallbackExe;
    for (const auto& kv : procs) {
        if (kv.second.kind == kind) {
            exes.insert(kv.first);
            if (fallbackExe.empty()) fallbackExe = kv.first;
        }
    }
    // 1) toast 深链最准：点通知打开的就是那个会话窗口
    {
        std::wstring uri;
        double when = 0;
        {
            std::lock_guard<std::mutex> lk(mx_);
            auto it = lastLaunch_.find(kind);
            if (it != lastLaunch_.end()) {
                uri = it->second.first;
                when = it->second.second;
            }
        }
        if (!uri.empty() && epochNow() - when < 1800.0) {
            ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            clearKind(kind);
            return;
        }
    }
    // 2) 刚闪动的聊天窗口（有效期内且进程匹配）
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lk(mx_);
        auto it = lastHwnd_.find(kind);
        if (it != lastHwnd_.end()) {
            HWND h = it->second.first;
            if (epochNow() - it->second.second < 600.0 && IsWindow(h) && exes.count(exeOfHwnd(h))) target = h;
        }
    }
    // 3) 退回该应用最上面的可见窗口
    if (!target) target = findAnyWindow(exes);
    // 2.5) 微信：自绘会话列表无法用 UIA 读会话项，切出主窗口后按布局点开最新会话
    if (kind == L"wechat") {
        HWND h = target ? target : hotkeyOpenAny(snap, exes, L"show");
        if (h && openLatestChat(h)) {
            clearKind(kind);
            return;
        }
    }
    // 3) 已有可见窗口：切到前台
    if (target && activateWindow(target)) {
        clearKind(kind);
        return;
    }
    // 4) QQ / 微信自带的「打开最新未读消息窗口」热键（默认 Ctrl+Alt+Q，可在 apps.unread_hotkey 配置）
    if (kind == L"qq" || kind == L"wechat") {
        HWND h = hotkeyOpenAny(snap, exes, L"unread");
        if (h && activateWindow(h)) {
            clearKind(kind);
            return;
        }
    }
    // 5) 收在托盘里（没有可见窗口）：模拟点一下托盘图标
    if ((kind == L"qq" || kind == L"wechat") && !exes.empty()) {
        HWND h = trayClick(exes);
        if (h && activateWindow(h)) {
            clearKind(kind);
            return;
        }
    }
    // 6) 快捷打开路径 / 默认 exe 兜底
    std::string key = "notify.open." + toU8(kind);
    std::wstring path = toW(snap.strOr(key, ""));
    if (!path.empty()) {
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (!fallbackExe.empty()) {
        ShellExecuteW(nullptr, L"open", fallbackExe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    clearKind(kind);
}

// ============================================================================
// 托盘子菜单「唤醒应用窗口」助手（对齐原版 services/system.py list_windows / activate / restore_running）
// ============================================================================

std::vector<TrayAppWindow> listTrayAppWindows() {
    std::vector<TrayAppWindow> out;
    struct Ctx {
        std::vector<TrayAppWindow>* out;
        DWORD selfPid;
    } ctx{&out, GetCurrentProcessId()};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            if (!IsWindowVisible(h)) return TRUE;
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if (ex & WS_EX_TOOLWINDOW) return TRUE;
            HWND owner = GetWindow(h, GW_OWNER);
            if (owner && !(ex & WS_EX_APPWINDOW)) return TRUE;
            int len = GetWindowTextLengthW(h);
            if (len <= 0) return TRUE;
            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
                return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!pid || pid == c->selfPid) return TRUE;
            std::wstring title((size_t)len + 1, L'\0');
            int n = GetWindowTextW(h, title.data(), len + 1);
            if (n <= 0) return TRUE;
            title.resize((size_t)n);
            bool blank = true;
            for (wchar_t ch : title)
                if (!iswspace(ch)) { blank = false; break; }
            if (blank) return TRUE;
            TrayAppWindow w;
            w.hwnd = h;
            w.title = std::move(title);
            w.exe = exeOfHwnd(h);
            if (w.exe.empty()) return TRUE;
            c->out->push_back(std::move(w));
            return TRUE;
        },
        (LPARAM)&ctx);
    return out;
}

bool activateTrayAppWindow(HWND hwnd) {
    return activateWindow(hwnd);
}

bool trayProcessRunning(const std::wstring& exe) {
    return processRunning(exe);
}

bool restoreTrayRunningApp(const std::wstring& exe, Config* cfg) {
    std::wstring low = lowerW(exe);
    if (low.empty()) return false;
    std::set<std::wstring> exes{low};
    HWND h = findAnyWindow(exes);
    if (h && activateWindow(h)) return true;
    js::Value snap;
    snap.type = js::Value::Type::Obj;
    if (cfg) snap = cfg->snapshot();
    h = hotkeyOpenAny(snap, exes, L"show");
    if (h && activateWindow(h)) return true;
    if (low == L"qq.exe" || low == L"qqnt.exe" || low == L"tim.exe" || low == L"weixin.exe" || low == L"wechat.exe") {
        h = trayClick(exes);
        if (h && activateWindow(h)) return true;
    }
    return false;
}