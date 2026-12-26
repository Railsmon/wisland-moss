#include "clash.h"
#include "config.h"
#include "json.h"

#include <windows.h>
#include <winhttp.h>
#include <wininet.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wininet.lib")

namespace {
const wchar_t* kInetKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";

std::wstring utf8ToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string wToUtf8(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string r(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
    return r;
}

std::string urlQuote(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out.push_back((char)c);
        else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string yamlVal(const std::string& line) {
    size_t p = line.find(':');
    if (p == std::string::npos) return "";
    std::string v = trim(line.substr(p + 1));
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\'')))
        v = v.substr(1, v.size() - 2);
    return v;
}

bool readSysproxy(std::wstring* server = nullptr) {
    bool en = false;
    DWORD v = 0, sz = sizeof(v), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kInetKey, L"ProxyEnable", RRF_RT_REG_DWORD, &type, &v, &sz) == ERROR_SUCCESS)
        en = v != 0;
    if (server) {
        server->clear();
        wchar_t buf[512];
        DWORD bsz = sizeof(buf), bt = 0;
        if (RegGetValueW(HKEY_CURRENT_USER, kInetKey, L"ProxyServer", RRF_RT_REG_SZ, &bt, buf, &bsz) == ERROR_SUCCESS)
            *server = buf;
    }
    return en;
}

void writeSysproxy(bool enable, int port) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kInetKey, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS && k) {
        DWORD v = enable ? 1 : 0;
        RegSetValueExW(k, L"ProxyEnable", 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
        if (enable) {
            wchar_t srv[64];
            swprintf(srv, 64, L"127.0.0.1:%d", port);
            RegSetValueExW(k, L"ProxyServer", 0, REG_SZ, (const BYTE*)srv, (DWORD)((wcslen(srv) + 1) * sizeof(wchar_t)));
        }
        RegCloseKey(k);
    }
    InternetSetOptionW(nullptr, 39, nullptr, 0);
    InternetSetOptionW(nullptr, 37, nullptr, 0);
}

// ---- 命名管道传输（Clash Verge 默认只开 \\.\pipe\verge-mihomo-*）----
struct HttpResult {
    int status = 0;
    std::string body;
    bool transportOk = false;
    std::wstring error;
};

// L-01：Clash 外部控制器含 secret，非回环地址禁止明文 HTTP；https 自签不做豁免（失败即视为未运行）
bool clashLoopbackHost(const std::wstring& hIn) {
    std::wstring h;
    for (wchar_t c : hIn) h.push_back((c >= L'A' && c <= L'Z') ? (wchar_t)(c - L'A' + L'a') : c);
    if (h.rfind(L"[::1]", 0) == 0 || h == L"::1") return true;
    if (h.rfind(L"localhost", 0) == 0) return true;
    if (h.rfind(L"127.", 0) == 0) return true;
    return false;
}

std::wstring findPipe(const std::wstring& configured) {
    std::wstring wantBase;
    if (!configured.empty()) {
        std::wstring c = configured;
        for (auto& ch : c)
            if (ch == L'/') ch = L'\\';
        size_t p = c.rfind(L'\\');
        wantBase = p == std::wstring::npos ? c : c.substr(p + 1);
    }
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(L"\\\\.\\pipe\\*", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            names.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    auto ieq = [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) == 0;
    };
    if (!wantBase.empty()) {
        for (auto& n : names)
            if (ieq(n, wantBase)) return L"\\\\.\\pipe\\" + n;
    }
    for (auto& n : names) {
        std::wstring low = n;
        for (auto& ch : low) ch = (wchar_t)towlower(ch);
        if (low.rfind(L"verge-mihomo", 0) == 0 && low.rfind(L"clash-verge-service", 0) != 0)
            return L"\\\\.\\pipe\\" + n;
    }
    return L"";
}

bool responseComplete(const std::string& buf) {
    size_t hp = buf.find("\r\n\r\n");
    if (hp == std::string::npos) return false;
    std::string hdr = buf.substr(0, hp);
    for (auto& c : hdr) c = (char)tolower((unsigned char)c);
    size_t bodyStart = hp + 4;
    size_t cl = std::string::npos;
    size_t p = hdr.find("content-length:");
    if (p != std::string::npos) cl = (size_t)atoi(hdr.c_str() + p + 15);
    if (cl != std::string::npos) return buf.size() >= bodyStart + cl;
    if (hdr.find("transfer-encoding: chunked") != std::string::npos) {
        size_t pos = bodyStart;
        while (true) {
            size_t eol = buf.find("\r\n", pos);
            if (eol == std::string::npos) return false;
            size_t sz = 0;
            for (size_t i = pos; i < eol; ++i) {
                char c = buf[i];
                sz <<= 4;
                if (c >= '0' && c <= '9') sz += (size_t)(c - '0');
                else if (c >= 'a' && c <= 'f') sz += (size_t)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') sz += (size_t)(c - 'A' + 10);
                else break;
            }
            if (sz == 0) return buf.find("\r\n\r\n", eol) != std::string::npos;
            pos = eol + 2 + sz + 2;
            if (buf.size() < pos) return false;
        }
    }
    return false;
}

HttpResult pipeRequest(const std::wstring& pipe, const std::wstring& secret, const std::wstring& method,
                       const std::string& path, const std::string* body) {
    HttpResult res;
    if (pipe.empty()) return res;
    std::wstring full = pipe;
    if (full.rfind(L"\\\\.\\pipe\\", 0) != 0) full = L"\\\\.\\pipe\\" + full;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int a = 0; a < 6; ++a) {
        h = CreateFileW(full.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        if (GetLastError() == ERROR_PIPE_BUSY) {
            Sleep((DWORD)(50 * (a + 1)));
            continue;
        }
        break;
    }
    if (h == INVALID_HANDLE_VALUE) return res;
    std::string req = wToUtf8(method) + " " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                      "Accept: application/json\r\n";
    if (!secret.empty()) req += "Authorization: Bearer " + wToUtf8(secret) + "\r\n";
    if (body) {
        req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body->size()) + "\r\n";
    }
    req += "\r\n";
    if (body) req += *body;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, req.data(), (DWORD)req.size(), &wr, nullptr);
    if (ok) {
        std::string buf;
        char tmp[65536];
        while (true) {
            DWORD got = 0;
            if (!ReadFile(h, tmp, sizeof(tmp), &got, nullptr) || got == 0) break;
            buf.append(tmp, got);
            if (responseComplete(buf)) break;
            if (buf.size() > 8 * 1024 * 1024) break;
        }
        CloseHandle(h);
        size_t hp = buf.find("\r\n\r\n");
        if (hp != std::string::npos) {
            std::string head = buf.substr(0, hp);
            size_t sp = head.find(' ');
            int status = 0;
            if (sp != std::string::npos) status = atoi(head.c_str() + sp + 1);
            res.status = status;
            res.transportOk = status > 0;
            std::string low = head;
            for (auto& c : low) c = (char)tolower((unsigned char)c);
            std::string payload = buf.substr(hp + 4);
            size_t clp = low.find("content-length:");
            size_t cl = std::string::npos;
            if (clp != std::string::npos) cl = (size_t)atoi(low.c_str() + clp + 15);
            if (low.find("transfer-encoding: chunked") != std::string::npos) {
                std::string dec;
                size_t pos = 0;
                while (pos < payload.size()) {
                    size_t eol = payload.find("\r\n", pos);
                    if (eol == std::string::npos) break;
                    size_t sz = 0;
                    for (size_t i = pos; i < eol; ++i) {
                        char c = payload[i];
                        sz <<= 4;
                        if (c >= '0' && c <= '9') sz += (size_t)(c - '0');
                        else if (c >= 'a' && c <= 'f') sz += (size_t)(c - 'a' + 10);
                        else if (c >= 'A' && c <= 'F') sz += (size_t)(c - 'A' + 10);
                        else break;
                    }
                    if (sz == 0) break;
                    if (eol + 2 + sz > payload.size()) break;
                    dec.append(payload, eol + 2, sz);
                    pos = eol + 2 + sz + 2;
                }
                res.body = dec;
            } else {
                if (cl != std::string::npos && payload.size() > cl) payload.resize(cl);
                res.body = payload;
            }
        }
        return res;
    }
    CloseHandle(h);
    return res;
}

HttpResult httpRequest(const std::wstring& hostPort, const std::wstring& secret, const std::wstring& method,
                       const std::string& path, const std::string* body, int timeoutMs) {
    HttpResult res;
    std::wstring host = hostPort;
    bool secure = false, explicitScheme = false;
    if (host.rfind(L"https://", 0) == 0) {
        secure = true;
        explicitScheme = true;
        host = host.substr(8);
    } else if (host.rfind(L"http://", 0) == 0) {
        explicitScheme = true;
        host = host.substr(7);
    }
    if (!host.empty() && host.back() == '/') host.pop_back();
    INTERNET_PORT port = secure ? 443 : 80;
    bool explicitPort = false;
    std::wstring portPart;
    if (!host.empty() && host.front() == L'[') {
        // IPv6 字面量：[::1]:9090
        size_t rb = host.find(L']');
        if (rb != std::wstring::npos && rb + 1 < host.size() && host[rb + 1] == L':') {
            portPart = host.substr(rb + 2);
            host = host.substr(0, rb + 1);
        }
    } else {
        size_t c = host.rfind(L':');
        if (c != std::wstring::npos) {
            portPart = host.substr(c + 1);
            host = host.substr(0, c);
        }
    }
    if (!portPart.empty()) {
        int p = _wtoi(portPart.c_str());
        if (p > 0) {
            port = (INTERNET_PORT)p;
            explicitPort = true;
        }
    }
    if (host.empty()) return res;
    // L-01：显式 http:// 仅允许本机回环；非回环无协议头按 HTTPS；显式 http:// 远程地址直接拒绝
    if (!secure && !clashLoopbackHost(host)) {
        if (explicitScheme) {
            res.error = L"已拒绝明文 HTTP 远程控制器（会泄露 secret），请使用 https:// 或本机地址";
            return res;
        }
        secure = true;
        if (!explicitPort) port = 443;
    }
    HINTERNET ses = WinHttpOpen(L"Wisland/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return res;
    WinHttpSetTimeouts(ses, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    HINTERNET con = WinHttpConnect(ses, host.c_str(), port, 0);
    if (!con) {
        WinHttpCloseHandle(ses);
        return res;
    }
    std::wstring wpath = utf8ToW(path);
    HINTERNET req = WinHttpOpenRequest(con, method.c_str(), wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        return res;
    }
    std::wstring hdr = L"Content-Type: application/json\r\n";
    if (!secret.empty()) hdr += L"Authorization: Bearer " + secret + L"\r\n";
    DWORD blen = body ? (DWORD)body->size() : 0;
    LPVOID bptr = body ? (LPVOID)body->data() : WINHTTP_NO_REQUEST_DATA;
    BOOL ok = WinHttpSendRequest(req, hdr.c_str(), (DWORD)hdr.size(), bptr, blen, blen, 0);
    if (ok) ok = WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        res.transportOk = true;
        DWORD status = 0, ssz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &ssz, WINHTTP_NO_HEADER_INDEX);
        res.status = (int)status;
        DWORD avail = 0;
        char buf[4096];
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
            DWORD got = 0;
            DWORD want = (std::min)(avail, (DWORD)sizeof(buf));
            if (!WinHttpReadData(req, buf, want, &got) || got == 0) break;
            res.body.append(buf, got);
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return res;
}

std::wstring shortNode(const std::wstring& name) {
    size_t p = name.find(L'@');
    if (p != std::wstring::npos) {
        std::wstring tail = name.substr(p + 1);
        return tail.substr(0, (std::min)((size_t)5, tail.size()));
    }
    return name;
}

int lastDelay(const js::Value* proxies, const std::string& name, int depth) {
    if (!proxies || !proxies->find(name)) return 0;
    const js::Value* p = proxies->find(name);
    if (const js::Value* hist = p->find("history"); hist && hist->type == js::Value::Type::Arr && !hist->arr.empty()) {
        const js::Value* last = &hist->arr.back();
        if (const js::Value* dl = last->find("delay"); dl && dl->type == js::Value::Type::Num && dl->num > 0)
            return (int)dl->num;
        std::string type = p->strOr("type", "");
        if (type != "Selector" && type != "URLTest" && type != "Fallback" && type != "LoadBalance" &&
            type != "Relay")
            return 0;
    }
    if (depth < 4) {
        std::string now = p->strOr("now", "");
        if (!now.empty()) return lastDelay(proxies, now, depth + 1);
    }
    return 0;
}
std::wstring expandClashPath(std::wstring p) {
    if (p.empty()) return L"";
    wchar_t buf[4096]{};
    DWORD n = ExpandEnvironmentStringsW(p.c_str(), buf, 4096);
    if (n > 0 && n <= 4096) p = buf;
    size_t pos = 0;
    while ((pos = p.find(L'/', pos)) != std::wstring::npos) p[pos++] = L'\\';
    if (p.size() >= 2 && p[0] == L'~' && (p[1] == L'\\' || p[1] == L'/')) {
        wchar_t* up = nullptr;
        size_t len = 0;
        _wdupenv_s(&up, &len, L"USERPROFILE");
        if (up) {
            p = std::wstring(up) + p.substr(1);
            free(up);
        }
    }
    if (p.size() >= 2 && p[1] == L':') return p;
    wchar_t full[4096]{};
    if (GetFullPathNameW(p.c_str(), 4096, full, nullptr) > 0 && full[0]) return full;
    return p;
}

std::wstring clashCfgStr(Config* cfg, const char* key, const char* def) {
    if (!cfg) return utf8ToW(def ? def : "");
    return utf8ToW(cfg->snapshot().strOr(key, def ? def : ""));
}

}  // namespace

struct ClashService::Impl {
    Config* cfg = nullptr;
    std::mutex mx;
    std::condition_variable cv;
    bool stop = false;
    bool woke = false;
    std::thread th;
    ClashSnapshot snap;
    ClashSnapshot pending;  // testDelay 临时结果
    ULONGLONG delayAt = 0;
    std::wstring delayNode;

    std::wstring secret, controller, pipeCfg, pipeName;
    bool transport = false;
    bool pipeMode = false;
    std::wstring hostPort;
    double detectGap = 2.0;
    ULONGLONG lastDetect = 0;
    double failWait = 3.0;

    // 所有控制动作都排队交给轮询线程串行执行，避免并发请求共享 transport 状态，
    // 也避免 detached 线程在 shutdown 释放 Impl 后继续访问（退出时偶发崩溃）。
    struct Op {
        int kind = 0;  // 0=PATCH /configs, 1=PUT /proxies/..., 2=节点延迟测试, 3=系统代理开关
        std::string a; // body 或 group/节点名
        std::string b; // 节点名（延迟测试）
    };
    std::vector<Op> ops;
    void enqueue(Op op) {
        {
            std::lock_guard<std::mutex> lk(mx);
            ops.push_back(std::move(op));
            woke = true;
        }
        cv.notify_all();
    }
    void runOps(std::vector<Op>& batch) {
        for (const Op& op : batch) {
            transport = false;
            detectGap = 2.0;
            lastDetect = 0;
            if (op.kind == 0) {
                request(L"PATCH", "/configs", &op.a);
                lastProxies = 0;
            } else if (op.kind == 1) {
                std::string path = "/proxies/" + urlQuote(op.a);
                request(L"PUT", path, &op.b);
                lastProxies = 0;
            } else if (op.kind == 2) {
                std::string path = "/proxies/" + urlQuote(op.a) + "/delay?timeout=3000&url=" +
                                   urlQuote("http://www.gstatic.com/generate_204");
                auto r = request(L"GET", path, nullptr, 5000);
                int dl = 0;
                if (r.ok) {
                    js::Value d = js::Value::parse(r.body);
                    dl = (int)d.numOr("delay", 0);
                }
                {
                    std::lock_guard<std::mutex> lk(mx);
                    delayNode = utf8ToW(op.a);
                    delayAt = GetTickCount64();
                    snap.delay = dl;
                }
                lastProxies = 0;
            } else if (op.kind == 3) {
                // 系统代理开关也走同一串行队列，避免 detached 线程在服务销毁后继续操作
                bool en = !op.a.empty() && op.a[0] == '1';
                int port = 7897;
                size_t colon = op.a.find(':');
                if (colon != std::string::npos) {
                    int p = atoi(op.a.c_str() + colon + 1);
                    if (p > 0 && p <= 65535) port = p;
                }
                writeSysproxy(en, port);
            }
        }
    }
    struct Totals {
        bool valid = false;
        ULONGLONG ms = 0;
        double up = 0, down = 0;
    } totals;
    ULONGLONG lastProxies = 0;
    std::wstring proxiesMode;
    std::wstring group, node;
    std::vector<std::wstring> nodes;
    int delay = 0;
    ULONGLONG sysAt = 0;
    bool sysVal = false;

    void wake() {
        {
            std::lock_guard<std::mutex> lk(mx);
            woke = true;
        }
        cv.notify_all();
    }

    void loadConfig() {
        std::wstring dir = expandClashPath(
            clashCfgStr(cfg, "clash.config_dir", "%APPDATA%/io.github.clash-verge-rev.clash-verge-rev"));
        if (dir.empty()) {
            wchar_t* app = nullptr;
            size_t len = 0;
            _wdupenv_s(&app, &len, L"APPDATA");
            dir = std::wstring(app ? app : L"") + L"\\io.github.clash-verge-rev.clash-verge-rev";
            if (app) free(app);
        }
        for (const wchar_t* nm : {L"config.yaml", L"clash-verge.yaml"}) {
            std::wstring path = dir + L"\\" + nm;
            std::ifstream f(path, std::ios::binary);
            if (!f) continue;
            std::stringstream ss;
            ss << f.rdbuf();
            std::string line;
            std::wstring sec, ctl, pcfg;
            while (std::getline(ss, line)) {
                if (line.empty()) continue;
                if (line[0] == ' ' || line[0] == '\t' || line[0] == '#') continue;
                if (line.rfind("secret:", 0) == 0) sec = utf8ToW(yamlVal(line));
                else if (line.rfind("external-controller-pipe:", 0) == 0) pcfg = utf8ToW(yamlVal(line));
                else if (line.rfind("external-controller:", 0) == 0) ctl = utf8ToW(yamlVal(line));
            }
            secret = sec;
            controller = ctl;
            pipeCfg = pcfg;
            return;
        }
        secret.clear();
        controller.clear();
        pipeCfg.clear();
    }

    bool detect() {
        ULONGLONG now = GetTickCount64();
        if (!controller.empty() && (double)(now - lastDetect) < detectGap * 1000.0) {
            if (!transport) return false;
        }
        lastDetect = now;
        loadConfig();
        transport = false;
        pipeMode = false;
        if (!controller.empty()) {
            std::wstring h = controller;
            if (!h.empty() && h[0] == L':') h = L"127.0.0.1" + h;
            size_t p;
            while ((p = h.find(L"0.0.0.0")) != std::wstring::npos) h.replace(p, 7, L"127.0.0.1");
            // L-01：保留协议头交给 httpRequest 判定（远程 http:// 会被拒绝，非回环缺省按 https）
            HttpResult r = httpRequest(h, secret, L"GET", "/version", nullptr, 1000);
            if (r.transportOk && r.status < 500) {
                hostPort = h;
                transport = true;
                detectGap = 2.0;
                return true;
            }
        }
        // 原版 Clash Verge 默认使用命名管道 \\.\pipe\verge-mihomo-*
        std::wstring pp = findPipe(pipeCfg);
        if (!pp.empty()) {
            HttpResult r = pipeRequest(pp, secret, L"GET", "/version", nullptr);
            if (r.transportOk && r.status < 500) {
                pipeName = pp;
                pipeMode = true;
                transport = true;
                detectGap = 2.0;
                return true;
            }
        }
        detectGap = (std::min)(30.0, (std::max)(2.0, detectGap * 2));
        return false;
    }

    struct Resp {
        bool ok = false;
        int status = 0;
        std::string body;
        std::wstring error;
    };
    Resp request(const std::wstring& method, const std::string& path, const std::string* body, int timeout = 3000) {
        Resp r;
        if (!transport && !detect()) {
            r.error = L"Clash 未运行";
            return r;
        }
        HttpResult h = pipeMode ? pipeRequest(pipeName, secret, method, path, body)
                                : httpRequest(hostPort, secret, method, path, body, timeout);
        if (!h.transportOk) {
            transport = false;
            pipeMode = false;
            r.error = h.error.empty() ? L"Clash 未运行" : h.error;
            return r;
        }
        r.status = h.status;
        r.body = h.body;
        if (h.status == 401) {
            transport = false;
            pipeMode = false;
            r.error = L"鉴权失败（secret）";
            return r;
        }
        if (h.status >= 400) {
            r.error = L"HTTP " + std::to_wstring(h.status);
            return r;
        }
        r.ok = true;
        return r;
    }

    void pollOnce() {
        ClashSnapshot out;
        auto rc = request(L"GET", "/configs", nullptr);
        if (!rc.ok) {
            out.ok = false;
            out.error = rc.error.empty() ? L"Clash 未运行" : rc.error;
            out.sysproxy = readSysproxy();
            {
                std::lock_guard<std::mutex> lk(mx);
                snap = out;
            }
            return;
        }
        js::Value conf = js::Value::parse(rc.body);
        std::string mode = conf.strOr("mode", "");
        for (auto& c : mode) c = (char)tolower((unsigned char)c);
        bool tun = conf.path("tun.enable") ? conf.boolOr("tun.enable", false) : false;

        auto rn = request(L"GET", "/connections", nullptr);
        double up = 0, down = 0;
        int conns = 0;
        if (rn.ok) {
            js::Value conn = js::Value::parse(rn.body);
            double upt = conn.numOr("uploadTotal", 0), dnt = conn.numOr("downloadTotal", 0);
            if (const js::Value* ca = conn.find("connections"); ca && ca->type == js::Value::Type::Arr)
                conns = (int)ca->arr.size();
            ULONGLONG now = GetTickCount64();
            if (totals.valid) {
                double dt = (std::max)(0.2, (now - totals.ms) / 1000.0);
                if (upt >= totals.up && dnt >= totals.down) {
                    up = (upt - totals.up) / dt;
                    down = (dnt - totals.down) / dt;
                }
            }
            totals = {true, now, upt, dnt};
        }

        ULONGLONG now = GetTickCount64();
        std::wstring wmode = utf8ToW(mode);
        if (now - lastProxies > 5000 || proxiesMode != wmode) {
            auto rp = request(L"GET", "/proxies", nullptr);
            if (rp.ok) {
                js::Value root = js::Value::parse(rp.body);
                const js::Value* proxies = root.find("proxies");
                if (proxies && proxies->type == js::Value::Type::Obj) {
                    std::wstring grp;
                    const js::Value* glob = proxies->find("GLOBAL");
                    if (mode == "global" && glob) {
                        grp = L"GLOBAL";
                    } else {
                        std::vector<std::string> order;
                        if (glob)
                            if (const js::Value* all = glob->find("all"); all && all->type == js::Value::Type::Arr) {
                                for (auto& v : all->arr)
                                    if (v.type == js::Value::Type::Str) order.push_back(v.str);
                            }
                        if (order.empty()) {
                            for (auto& kv : proxies->obj) order.push_back(kv.first);
                        }
                        for (auto& n : order) {
                            if (n == "GLOBAL" || n == "DIRECT" || n == "REJECT" || n == "REJECT-DROP" || n == "PASS" ||
                                n == "COMPATIBLE")
                                continue;
                            const js::Value* p = proxies->find(n);
                            if (p && p->strOr("type", "") == "Selector") {
                                grp = utf8ToW(n);
                                break;
                            }
                        }
                    }
                    group = grp;
                    node.clear();
                    nodes.clear();
                    delay = 0;
                    if (!grp.empty()) {
                        const js::Value* g = proxies->find(wToUtf8(grp));
                        if (g) {
                            node = utf8ToW(g->strOr("now", ""));
                            if (const js::Value* all = g->find("all"); all && all->type == js::Value::Type::Arr) {
                                for (auto& v : all->arr)
                                    if (v.type == js::Value::Type::Str) nodes.push_back(utf8ToW(v.str));
                            }
                            if (!node.empty()) delay = lastDelay(proxies, wToUtf8(node), 0);
                        }
                    }
                }
            }
            lastProxies = now;
            proxiesMode = wmode;
        }
        if (now - sysAt > 2000) {
            sysAt = now;
            sysVal = readSysproxy();
        }
        {
            std::lock_guard<std::mutex> lk(mx);
            if (delayAt && now - delayAt >= 10000) {
                delayAt = 0;
                delayNode.clear();
            }
            if (delayAt && delayNode == node) {
                // testDelay 的即时结果覆盖节点延迟
                int td = snap.delay;
                if (td < 0) td = 0;
                delay = td;
            }
        }
        out.ok = true;
        out.error.clear();
        out.mode = wmode;
        out.tun = tun;
        out.sysproxy = sysVal;
        out.up = up;
        out.down = down;
        out.conns = conns;
        out.group = group;
        out.node = node;
        out.nodes = nodes;
        out.delay = delay;
        std::lock_guard<std::mutex> lk(mx);
        if (!delayNode.empty() && delayNode == node) {
            out.delay = snap.delay;
        }
        snap = out;
    }

    void loop() {
        while (true) {
            std::vector<Op> batch;
            {
                std::lock_guard<std::mutex> lk(mx);
                if (stop) break;
                batch.swap(ops);
            }
            if (!batch.empty()) {
                try {
                    runOps(batch);
                } catch (...) {
                }
            }
            ULONGLONG t0 = GetTickCount64();
            try {
                pollOnce();
                failWait = 3.0;
            } catch (...) {
                ClashSnapshot out;
                out.ok = false;
                out.error = L"Clash 未运行";
                out.sysproxy = readSysproxy();
                std::lock_guard<std::mutex> lk(mx);
                snap = out;
                failWait = (std::min)(30.0, failWait * 2.0);
            }
            bool ok;
            {
                std::lock_guard<std::mutex> lk(mx);
                ok = snap.ok;
            }
            double wait = (ok ? 1.0 : failWait) - (GetTickCount64() - t0) / 1000.0;
            if (wait < 0.05) wait = 0.05;
            std::unique_lock<std::mutex> lk(mx);
            cv.wait_for(lk, std::chrono::milliseconds((int)(wait * 1000.0)), [&] { return stop || woke; });
            woke = false;
            if (stop) break;
        }
    }
};

void ClashService::start(Config* cfg) {
    cfg_ = cfg;
    if (impl_) return;
    impl_ = new Impl();
    impl_->cfg = cfg_;
    Impl* im = impl_;
    impl_->th = std::thread([im] { im->loop(); });
}
void ClashService::shutdown() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mx);
        impl_->stop = true;
    }
    impl_->cv.notify_all();
    if (impl_->th.joinable()) impl_->th.join();
    delete impl_;
    impl_ = nullptr;
}
void ClashService::wake() {
    if (impl_) impl_->wake();
}
ClashSnapshot ClashService::state() const {
    if (!impl_) return ClashSnapshot();
    std::lock_guard<std::mutex> lk(impl_->mx);
    return impl_->snap;
}
void ClashService::setMode(const std::wstring& mode) {
    if (!impl_) return;
    if (mode != L"rule" && mode != L"global" && mode != L"direct") return;
    Impl::Op op;
    op.kind = 0;
    op.a = "{\"mode\":\"" + wToUtf8(mode) + "\"}";
    impl_->enqueue(std::move(op));
}
void ClashService::select(const std::wstring& group, const std::wstring& name) {
    if (!impl_ || group.empty() || name.empty()) return;
    js::Value obj;
    obj.type = js::Value::Type::Obj;
    obj.obj.push_back({"name", js::Value::string(wToUtf8(name))});
    Impl::Op op;
    op.kind = 1;
    op.a = wToUtf8(group);
    op.b = obj.dump(0);
    impl_->enqueue(std::move(op));
}
void ClashService::setTun(bool enable) {
    if (!impl_) return;
    Impl::Op op;
    op.kind = 0;
    op.a = enable ? "{\"tun\":{\"enable\":true}}" : "{\"tun\":{\"enable\":false}}";
    impl_->enqueue(std::move(op));
}
void ClashService::testDelay(const std::wstring& name) {
    if (!impl_ || name.empty()) return;
    Impl::Op op;
    op.kind = 2;
    op.a = wToUtf8(name);
    impl_->enqueue(std::move(op));
}
void ClashService::setSysproxy(bool enable) {
    if (!impl_) return;
    int port = 7897;
    if (cfg_) {
        port = (int)cfg_->snapshot().numOr("clash.proxy_port", 7897);
        if (port < 1 || port > 65535) port = 7897;
    }
    Impl::Op op;
    op.kind = 3;
    op.a = std::string(enable ? "1:" : "0:") + std::to_string(port);
    impl_->enqueue(std::move(op));
}
void ClashService::openApp() {
    // 优先使用配置的 clash.app（对齐原版 services/clash.py open_app）
    std::wstring app = expandClashPath(clashCfgStr(cfg_, "clash.app", ""));
    if (!app.empty() && GetFileAttributesW(app.c_str()) != INVALID_FILE_ATTRIBUTES) {
        ShellExecuteW(nullptr, L"open", app.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    wchar_t* la = nullptr;
    size_t len = 0;
    _wdupenv_s(&la, &len, L"LOCALAPPDATA");
    std::wstring base = la ? la : L"";
    if (la) free(la);
    for (const std::wstring& rel :
         {L"\\Programs\\clash-verge\\clash-verge.exe", L"\\Programs\\Clash Verge\\Clash Verge.exe",
          L"\\Programs\\clash-verge-rev\\clash-verge.exe"}) {
        std::wstring p = base + rel;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
    }
    ShellExecuteW(nullptr, L"open", L"clash-verge.exe", nullptr, nullptr, SW_SHOWNORMAL);
}