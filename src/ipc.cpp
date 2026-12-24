#include "ipc.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "json.h"
#include "redact.h"

namespace ipc {

namespace {

std::string trimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

std::string lowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string firstLine(const std::string& s) {
    size_t p = s.find('\n');
    return trimAscii(p == std::string::npos ? s : s.substr(0, p));
}

struct Parsed {
    std::string cmd;
    std::string id;
    int proto = 0;
    bool legacy = false;
    bool bad = false;
};

Parsed parseRequest(const std::string& raw) {
    Parsed r;
    std::string text = trimAscii(raw);
    if (text.empty()) {
        r.legacy = true;
        return r;
    }
    std::string first = firstLine(text);
    if (first.empty() || first[0] != '{') {
        r.legacy = true;
        r.cmd = lowerAscii(first);
        return r;
    }
    std::string err;
    js::Value v = js::Value::parse(first, &err);
    if (v.type != js::Value::Type::Obj) {
        r.bad = true;
        return r;
    }
    r.legacy = false;
    if (const js::Value* pv = v.find("v"); pv && pv->type == js::Value::Type::Num) r.proto = (int)pv->num;
    if (const js::Value* cv = v.find("cmd"); cv && cv->type == js::Value::Type::Str)
        r.cmd = lowerAscii(trimAscii(cv->str));
    if (const js::Value* iv = v.find("id")) {
        if (iv->type == js::Value::Type::Str) r.id = iv->str;
        else if (iv->type == js::Value::Type::Num) {
            char b[64];
            snprintf(b, sizeof(b), "%g", iv->num);
            r.id = b;
        }
    }
    return r;
}

std::string makeReply(bool ok, const std::string& rid, const std::string& reason, bool legacy) {
    if (legacy) return ok ? "OK" : "ERR";
    std::string out = "{\"v\":1,\"ok\":";
    out += ok ? "true" : "false";
    out += ",\"id\":\"";
    for (char c : rid) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out += "\"";
    if (!reason.empty()) {
        out += ",\"reason\":\"";
        for (char c : reason) {
            if (c == '"' || c == '\\') out.push_back('\\');
            if (c == '\n') {
                out += "\\n";
                continue;
            }
            out.push_back(c);
        }
        out += "\"";
    }
    out += "}\n";
    return out;
}

// 判定应答：结构化 JSON 的 ok 布尔与旧版 OK/ERR 都认
std::string verdictOf(const std::string& reply) {
    size_t pos = 0;
    while (pos <= reply.size()) {
        size_t nl = reply.find('\n', pos);
        std::string line = trimAscii(reply.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if (!line.empty()) {
            if (line[0] == '{') {
                std::string err;
                js::Value v = js::Value::parse(line, &err);
                if (v.type == js::Value::Type::Obj) {
                    if (const js::Value* ov = v.find("ok"); ov && ov->type == js::Value::Type::Bool)
                        return ov->b ? "ok" : "err";
                }
            } else if (line == "OK") {
                return "ok";
            } else if (line == "ERR") {
                return "err";
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return "unknown";
}

bool requestComplete(const std::string& buf) {
    if (buf.find('\n') != std::string::npos) return true;
    std::string t = trimAscii(buf);
    if (!t.empty() && t[0] == '{' && t.back() == '}') return true;
    return false;
}

bool writeAllPipe(HANDLE h, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        DWORD wrote = 0;
        if (!WriteFile(h, data.data() + off, (DWORD)(data.size() - off), &wrote, nullptr) || wrote == 0)
            return false;
        off += wrote;
    }
    return true;
}

std::wstring pipePath(const std::wstring& name) { return L"\\\\.\\pipe\\" + name; }

}  // namespace

std::wstring pipeName() {
    wchar_t inst[32]{};
    if (DWORD n = GetEnvironmentVariableW(L"WISLAND_INSTANCE", inst, 32); n > 0 && n < 32)
        return std::wstring(L"wisland-cpp-single-ipc-") + inst;
    return L"wisland-cpp-single-ipc";
}

bool pipeExists(const std::wstring& name) {
    HANDLE h = CreateFileW(pipePath(name).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    return GetLastError() == ERROR_PIPE_BUSY;
}

namespace {
HANDLE gMutex = nullptr;
}

bool acquireMutex(const std::wstring& mutexName) {
    if (gMutex) return true;
    for (int attempt = 0; attempt < 3; ++attempt) {  // 偶发创建失败先重试 3 次
        SetLastError(0);
        HANDLE h = CreateMutexW(nullptr, FALSE, mutexName.c_str());
        DWORD err = GetLastError();
        if (h) {
            if (err == ERROR_ALREADY_EXISTS) {
                CloseHandle(h);
                return false;
            }
            gMutex = h;
            return true;
        }
        Sleep(100);
    }
    // 互斥体不可用：改问已有实例的命名管道，能连上就说明已经有一个在跑（宁可不开，也不并行双实例）
    if (pipeExists(pipeName())) return false;
    return true;
}

void releaseMutex() {
    if (gMutex) {
        CloseHandle(gMutex);
        gMutex = nullptr;
    }
}

bool sendToRunning(const std::string& cmd, int connectMs) {
    std::wstring path = pipePath(pipeName());
    std::string rid = std::to_string(GetCurrentProcessId()) + "-" +
                      std::to_string(GetTickCount64() % 100000);
    std::string payload = "{\"v\":" + std::to_string(kProto) + ",\"cmd\":\"" + cmd + "\",\"id\":\"" + rid +
                          "\"}\n";
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)(connectMs > 0 ? connectMs : 500);
    HANDLE h = INVALID_HANDLE_VALUE;
    while (true) {
        h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        DWORD e = GetLastError();
        if (e == ERROR_PIPE_BUSY) WaitNamedPipeW(path.c_str(), 100);
        else Sleep(20);
        if (GetTickCount64() >= deadline) return false;
    }
    if (!writeAllPipe(h, payload)) {
        CloseHandle(h);
        return false;
    }
    int waitMs = connectMs > 0 ? connectMs : 500;
    ULONGLONG rdeadline = GetTickCount64() + (ULONGLONG)(waitMs * 2 > 400 ? waitMs * 2 : 400);
    std::string reply;
    std::string verdict = "unknown";
    while (GetTickCount64() < rdeadline) {  // 等 ACK（服务端不读就不会有回复）
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail > 0) {
            char tmp[512];
            DWORD got = 0;
            if (!ReadFile(h, tmp, (DWORD)(sizeof(tmp) < avail ? sizeof(tmp) : avail), &got, nullptr) || got == 0)
                break;
            reply.append(tmp, got);
            verdict = verdictOf(reply);
            if (verdict != "unknown") break;
        } else {
            Sleep(15);
        }
    }
    CloseHandle(h);
    if (verdict == "ok") return true;
    if (verdict == "err") OutputDebugStringA(redact::text("[single-instance] 拒绝命令: " + reply + "\n").c_str());
    return false;
}

void notifyAlreadyRunning() {
    const wchar_t* msg =
        L"灵动moss 已经在运行，但旧实例没有响应。\n\n"
        L"为避免重复启动导致配置/数据被两个进程同时写入，本次不再启动新实例。\n"
        L"请在任务管理器中结束旧的 灵动moss 进程后再试。";
    OutputDebugStringW(redact::wide(std::wstring(L"[single-instance] ") + msg + L"\n").c_str());
    if (GetEnvironmentVariableW(L"WISLAND_NO_DIALOG", nullptr, 0)) return;
    MessageBoxW(nullptr, msg, L"灵动moss", MB_ICONWARNING | MB_OK);
}

bool Server::start(HWND target) {
    if (running_) return true;
    target_ = target;
    running_ = true;
    th_ = std::thread([this] { run(); });
    return true;
}

void Server::stop() {
    if (!running_) return;
    running_ = false;
    // 不跨线程 CloseHandle(curPipe_)：关闭会被阻塞在 ConnectNamedPipe 的线程再次 CloseHandle，
    // 造成句柄双重关闭甚至误关其它已复用的内核句柄。改为主动连一下命名管道唤醒服务端线程退出。
    for (int i = 0; i < 20; ++i) {
        if (pipeExists(pipeName())) break;
        Sleep(10);
    }
    if (th_.joinable()) th_.join();
}

void Server::run() {
    std::wstring path = pipePath(pipeName());
    while (running_) {
        HANDLE h = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                    4096, 4096, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            Sleep(100);
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(mx_);
            curPipe_ = h;
        }
        if (!running_) {
            CloseHandle(h);
            std::lock_guard<std::mutex> lk(mx_);
            if (curPipe_ == h) curPipe_ = nullptr;
            break;
        }
        BOOL ok = ConnectNamedPipe(h, nullptr);
        if (!ok && GetLastError() == ERROR_PIPE_CONNECTED) ok = TRUE;
        if (!ok || !running_) {
            std::lock_guard<std::mutex> lk(mx_);
            if (curPipe_ == h) curPipe_ = nullptr;
            CloseHandle(h);
            continue;
        }
        // 读请求：非阻塞轮询，最多等 600ms（JSON 可能被拆成几段到达）
        std::string buf;
        ULONGLONG t0 = GetTickCount64();
        while (running_ && GetTickCount64() - t0 < 600) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) break;
            if (avail > 0) {
                char tmp[512];
                DWORD got = 0;
                DWORD want = avail < sizeof(tmp) ? avail : (DWORD)sizeof(tmp);
                if (!ReadFile(h, tmp, want, &got, nullptr) || got == 0) break;
                buf.append(tmp, got);
                if (requestComplete(buf)) break;
            } else if (requestComplete(buf)) {
                break;
            } else {
                Sleep(10);
            }
        }
        Parsed req = parseRequest(buf);
        bool okCmd = false;
        std::string reason;
        if (req.bad) {
            reason = "请求格式无法解析";
        } else if (!req.legacy && req.proto != kProto) {
            reason = "协议版本不一致（本机 " + std::to_string(kProto) + "，对端 " + std::to_string(req.proto) +
                     "），请重启一次再试";
        } else if (req.cmd != "settings" && req.cmd != "toggle" && req.cmd != "quit") {
            reason = "未知命令";
        } else {
            okCmd = true;
        }
        std::string reply = makeReply(okCmd, req.id, reason, req.legacy);
        writeAllPipe(h, reply);
        FlushFileBuffers(h);
        if (okCmd && target_ && IsWindow(target_)) {
            UINT m = req.cmd == "settings" ? WM_IPC_SETTINGS : (req.cmd == "toggle" ? WM_IPC_TOGGLE : WM_IPC_QUIT);
            PostMessageW(target_, m, 0, 0);
        }
        if (okCmd) Sleep(120);  // 对齐原版：ACK 后稍等再断开，确保客户端读走应答
        DisconnectNamedPipe(h);
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (curPipe_ == h) curPipe_ = nullptr;
        }
        CloseHandle(h);
    }
}

}  // namespace ipc