#include "ipc.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include <sddl.h>  // L-02：ConvertSidToStringSidW / ConvertStringSecurityDescriptorToSecurityDescriptorW

#include "json.h"
#include "redact.h"

#pragma comment(lib, "advapi32.lib")

namespace ipc {

namespace {

// L-02：命名管道显式 ACL，只允许 SYSTEM / Administrators / 当前用户
std::wstring pipeSddl() {
    static std::wstring cached;
    static std::once_flag once;
    std::call_once(once, [] {
        std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
        HANDLE tok = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
            DWORD len = 0;
            GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
            if (len > 0) {
                std::vector<unsigned char> buf(len);
                if (GetTokenInformation(tok, TokenUser, buf.data(), len, &len)) {
                    auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
                    LPWSTR sidStr = nullptr;
                    if (ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr) {
                        sddl += L"(A;;GA;;;";
                        sddl += sidStr;
                        sddl += L")";
                        LocalFree(sidStr);
                    }
                }
            }
            CloseHandle(tok);
        }
        // 兜底：无法取得用户 SID 时退化为“所有者拥有完全控制”（管道由当前用户创建）
        if (sddl == L"D:P(A;;GA;;;SY)(A;;GA;;;BA)") sddl += L"(A;;GA;;;OW)";
        cached = sddl;
    });
    return cached;
}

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

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if (c == '\n') {
            out += "\\n";
            continue;
        }
        if (c == '\r') {
            out += "\\r";
            continue;
        }
        if ((unsigned char)c < 0x20) continue;
        out.push_back(c);
    }
    return out;
}

std::string makeReply(bool ok, const std::string& rid, const std::string& reason, bool legacy) {
    if (legacy) return ok ? "OK" : "ERR";
    std::string out = "{\"v\":1,\"ok\":";
    out += ok ? "true" : "false";
    out += ",\"id\":\"" + jsonEscape(rid) + "\",\"state\":\"failed\",\"final\":true";
    if (!reason.empty()) out += ",\"reason\":\"" + jsonEscape(reason) + "\"";
    out += "}\n";
    return out;
}

std::string makeStateReply(bool ok, const std::string& rid, const std::string& state, const std::string& reason,
                           int seq, bool isFinal, bool legacy) {
    if (legacy) {
        if (state == "accepted" || state == "delivered") return "";  // 旧协议只发一条终态
        return ok ? "OK" : "ERR";
    }
    std::string out = "{\"v\":1,\"ok\":";
    out += ok ? "true" : "false";
    out += ",\"id\":\"" + jsonEscape(rid) + "\",\"state\":\"" + state + "\",\"seq\":" +
           std::to_string(seq) + ",\"final\":";
    out += isFinal ? "true" : "false";
    if (!reason.empty()) out += ",\"reason\":\"" + jsonEscape(reason) + "\"";
    out += "}\n";
    return out;
}

struct ReplyInfo {
    bool hasState = false;
    std::string state;
    bool ok = false;
    bool terminal = false;
};

// 解析应答行：支持新协议多行状态、旧 JSON（无 state）与旧纯文本 OK/ERR
ReplyInfo parseReplyLine(const std::string& raw) {
    ReplyInfo info;
    std::string line = trimAscii(raw);
    if (line.empty()) return info;
    if (line[0] == '{') {
        std::string err;
        js::Value v = js::Value::parse(line, &err);
        if (v.type == js::Value::Type::Obj) {
            if (const js::Value* ov = v.find("ok"); ov && ov->type == js::Value::Type::Bool) info.ok = ov->b;
            if (const js::Value* sv = v.find("state"); sv && sv->type == js::Value::Type::Str) {
                info.hasState = true;
                info.state = sv->str;
            }
            if (const js::Value* fv = v.find("final"); fv && fv->type == js::Value::Type::Bool)
                info.terminal = fv->b;
            if (!info.hasState) {
                // 旧版 JSON 应答只有 ok：ok=true 视为已接受并执行成功（旧服务端行为）
                info.terminal = true;
                info.state = info.ok ? "executed" : "failed";
            }
            return info;
        }
    } else if (line == "OK") {
        info.terminal = true;
        info.ok = true;
        info.state = "executed";
        info.hasState = false;
    } else if (line == "ERR") {
        info.terminal = true;
        info.ok = false;
        info.state = "failed";
        info.hasState = false;
    }
    return info;
}

struct LastVerdict {
    bool terminal = false;
    bool ok = false;
    bool progressed = false;
    bool rejected = false;
    bool rejectedExecution = false;
    std::string state;
};

LastVerdict scanReply(const std::string& reply) {
    LastVerdict r;
    size_t pos = 0;
    while (pos <= reply.size()) {
        size_t nl = reply.find('\n', pos);
        std::string line = trimAscii(reply.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if (!line.empty()) {
            ReplyInfo info = parseReplyLine(line);
            if (info.hasState) {
                r.state = info.state;
                if (info.state == "accepted") r.progressed = true;
                else if (info.state == "delivered") r.progressed = true;
                else if (info.state == "executed") {
                    r.progressed = true;
                    r.terminal = true;
                    r.ok = info.ok;
                } else if (info.state == "failed") {
                    r.terminal = true;
                    r.ok = false;
                    r.rejected = true;
                    if (r.progressed) r.rejectedExecution = true;
                } else if (info.state == "timed_out") {
                    r.terminal = true;
                    r.ok = false;
                    r.state = "timed_out";
                }
            } else if (info.terminal) {
                r.terminal = true;
                r.ok = info.ok;
                if (!info.ok) r.rejected = true;
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return r;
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
std::mutex gExecMx;
std::condition_variable gExecCv;
uint64_t gExecSeq = 0;
bool gExecDone = false;
bool gExecOk = false;
std::string gExecReason;
std::atomic<bool> gExecStopping{false};
}

void completeExecution(uint64_t seq, bool ok, const std::string& reason) {
    std::lock_guard<std::mutex> lk(gExecMx);
    if (gExecSeq == seq && !gExecDone) {
        gExecDone = true;
        gExecOk = ok;
        gExecReason = reason;
        gExecCv.notify_all();
    }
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

SendOutcome sendCommand(const std::string& cmd, int connectMs) {
    std::wstring path = pipePath(pipeName());
    // 唯一请求标识：每次客户端调用唯一；服务端按 id 去重，重试同一命令可复用最近终态
    static std::atomic<uint64_t> clientSeq{0};
    std::string rid = std::to_string(GetCurrentProcessId()) + "-" +
                      std::to_string(GetTickCount64() % 1000000) + "-" +
                      std::to_string(++clientSeq);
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
        if (GetTickCount64() >= deadline) return SendOutcome::Unreachable;
    }
    if (!writeAllPipe(h, payload)) {
        CloseHandle(h);
        return SendOutcome::Unreachable;
    }
    int waitMs = connectMs > 0 ? connectMs : 500;
    ULONGLONG budget = (ULONGLONG)waitMs * 3;
    if (budget < 2500) budget = 2500;  // 服务端执行确认窗口 2.2s，客户端须覆盖
    ULONGLONG rdeadline = GetTickCount64() + budget;
    std::string reply;
    LastVerdict v;
    while (GetTickCount64() < rdeadline) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail > 0) {
            char tmp[512];
            DWORD got = 0;
            if (!ReadFile(h, tmp, (DWORD)(sizeof(tmp) < avail ? sizeof(tmp) : avail), &got, nullptr) || got == 0)
                break;
            reply.append(tmp, got);
            v = scanReply(reply);
            if (v.terminal) break;
        } else {
            Sleep(10);
        }
    }
    CloseHandle(h);
    if (v.terminal) {
        if (v.ok) return SendOutcome::Executed;
        if (v.state == "timed_out") return SendOutcome::AcceptedUnconfirmed;
        if (v.rejectedExecution || v.rejected) return SendOutcome::Rejected;
        return SendOutcome::Rejected;
    }
    if (v.progressed) return SendOutcome::AcceptedUnconfirmed;
    if (!reply.empty()) OutputDebugStringA(redact::text("[single-instance] 未识别应答: " + reply + "\n").c_str());
    return SendOutcome::Unreachable;
}

bool sendToRunning(const std::string& cmd, int connectMs) {
    SendOutcome o = sendCommand(cmd, connectMs);
    if (o == SendOutcome::Executed) return true;
    if (o == SendOutcome::AcceptedUnconfirmed) {
        OutputDebugStringA(redact::text("[single-instance] 命令已送达但未收到执行确认，不自动重试: " + cmd + "\n").c_str());
        return true;
    }
    if (o == SendOutcome::Rejected)
        OutputDebugStringA(redact::text("[single-instance] 命令被拒绝或执行失败: " + cmd + "\n").c_str());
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

Server::~Server() { stop(); }

bool Server::start(HWND target) {
    if (running_.load()) return true;
    if (th_.joinable()) th_.join();
    target_ = target;
    {
        std::lock_guard<std::mutex> lk(gExecMx);
        gExecSeq = 0;
        gExecDone = false;
        gExecOk = false;
        gExecReason.clear();
    }
    gExecStopping.store(false);
    accepting_.store(true);
    running_.store(true);
    th_ = std::thread([this] { run(); });
    return true;
}

void Server::stopAccepting() {
    accepting_.store(false);
    gExecStopping.store(true);
    gExecCv.notify_all();
}

void Server::stop() {
    running_.store(false);
    stopAccepting();
    // 不跨线程 CloseHandle(curPipe_)：关闭会被阻塞在 ConnectNamedPipe 的线程再次 CloseHandle，
    // 造成句柄双重关闭甚至误关其它已复用的内核句柄。改为主动连一下命名管道唤醒服务端线程退出。
    if (th_.joinable()) {
        for (int i = 0; i < 20; ++i) {
            if (pipeExists(pipeName())) break;
            Sleep(10);
        }
        th_.join();
    }
}

bool Server::writeReplyLine(HANDLE h, const std::string& line) const {
    if (line.empty()) return true;
    std::lock_guard<std::mutex> lk(writeMx_);
    return writeAllPipe(h, line);
}

bool Server::isDuplicate(const std::string& id, std::string& replyLine) {
    if (id.empty()) return false;
    ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(doneMx_);
    while (!done_.empty() && now - done_.front().at > 60000) done_.pop_front();
    for (auto it = done_.rbegin(); it != done_.rend(); ++it) {
        if (it->id == id) {
            replyLine = makeStateReply(it->ok, it->id, it->state, it->reason, it->seq, true, false);
            return true;
        }
    }
    return false;
}

void Server::rememberDone(const std::string& id, const std::string& cmd, int seq, bool ok,
                          const std::string& state, const std::string& reason) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lk(doneMx_);
    done_.push_back(DoneReply{id, cmd, seq, ok, state, reason, GetTickCount64()});
    while (done_.size() > 64) done_.pop_front();
}

void Server::run() {
    std::wstring path = pipePath(pipeName());
    auto cleanupPipe = [&](HANDLE h) {
        DisconnectNamedPipe(h);
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (curPipe_ == h) curPipe_ = nullptr;
        }
        CloseHandle(h);
    };
    std::wstring sddl = pipeSddl();
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) sd = nullptr;
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    constexpr size_t kMaxRequestBytes = 64 * 1024;  // L-02：单次请求上限 64KB
    while (running_.load()) {
        HANDLE h = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, sd ? &sa : nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            Sleep(100);
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(mx_);
            curPipe_ = h;
        }
        if (!running_.load()) {
            {
                std::lock_guard<std::mutex> lk(mx_);
                if (curPipe_ == h) curPipe_ = nullptr;
            }
            CloseHandle(h);
            break;
        }
        BOOL ok = ConnectNamedPipe(h, nullptr);
        if (!ok && GetLastError() == ERROR_PIPE_CONNECTED) ok = TRUE;
        if (!ok || !running_.load()) {
            {
                std::lock_guard<std::mutex> lk(mx_);
                if (curPipe_ == h) curPipe_ = nullptr;
            }
            CloseHandle(h);
            continue;
        }
        // 读请求：非阻塞轮询，最多等 600ms（JSON 可能被拆成几段到达）
        std::string buf;
        bool tooLarge = false;
        ULONGLONG t0 = GetTickCount64();
        while (running_.load() && GetTickCount64() - t0 < 600) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) break;
            if (avail > 0) {
                char tmp[512];
                DWORD got = 0;
                DWORD want = avail < sizeof(tmp) ? avail : (DWORD)sizeof(tmp);
                if (!ReadFile(h, tmp, want, &got, nullptr) || got == 0) break;
                if (buf.size() + got > kMaxRequestBytes) {  // 超限请求：立即断开，不再读入
                    tooLarge = true;
                    break;
                }
                buf.append(tmp, got);
                if (requestComplete(buf)) break;
            } else if (requestComplete(buf)) {
                break;
            } else {
                Sleep(10);
            }
        }
        if (tooLarge) {
            cleanupPipe(h);
            continue;
        }
        Parsed req = parseRequest(buf);

        // 统一校验：不合法/未知/退出中/目标窗口失效 → 明确失败终态，不进入执行
        std::string rejectReason;
        if (req.bad) rejectReason = "请求格式无法解析";
        else if (!req.legacy && req.proto != kProto)
            rejectReason = "协议版本不一致（本机 " + std::to_string(kProto) + "，对端 " +
                           std::to_string(req.proto) + "），请重启一次再试";
        else if (req.cmd != "settings" && req.cmd != "toggle" && req.cmd != "quit")
            rejectReason = "未知命令";
        if (rejectReason.empty() && !running_.load()) rejectReason = "程序正在退出，未接受请求";
        if (rejectReason.empty() && !accepting_.load()) rejectReason = "程序正在退出，未接受请求";
        if (rejectReason.empty() && (!target_ || !IsWindow(target_))) rejectReason = "目标窗口已销毁，无法投递";

        if (!rejectReason.empty()) {
            if (req.legacy) writeReplyLine(h, makeReply(false, req.id, rejectReason, true));
            else writeReplyLine(h, makeStateReply(false, req.id, "failed", rejectReason, 0, true, false));
            // 与其它终态分支一致：刷新并短暂保留管道，避免立即断开时客户端尚未读到失败终态而误判为 Unreachable
            FlushFileBuffers(h);
            Sleep(20);
            cleanupPipe(h);
            continue;
        }

        // 重复请求：同一 id 已在 60 秒内完成，直接返回原终态，不重复执行
        if (!req.legacy) {
            std::string cached;
            if (isDuplicate(req.id, cached)) {
                writeReplyLine(h, cached);
                FlushFileBuffers(h);
                Sleep(20);
                cleanupPipe(h);
                continue;
            }
        }

        int seq = (int)++seqGen_;
        if (!req.legacy) {
            // 状态 1：已收到且通过校验，已接受（尚未投递、尚未执行）
            std::string accepted = makeStateReply(true, req.id, "accepted", "", seq, false, false);
            if (!writeReplyLine(h, accepted)) {
                cleanupPipe(h);
                continue;
            }
        }

        UINT m = req.cmd == "settings" ? WM_IPC_SETTINGS : (req.cmd == "toggle" ? WM_IPC_TOGGLE : WM_IPC_QUIT);
        {
            std::lock_guard<std::mutex> lk(gExecMx);
            gExecSeq = (uint64_t)seq;
            gExecDone = false;
            gExecOk = false;
            gExecReason.clear();
        }
        if (!PostMessageW(target_, m, (WPARAM)seq, 0)) {
            DWORD e = GetLastError();
            std::string reason = "消息投递失败（窗口可能已销毁），错误码 " + std::to_string(e);
            {
                std::lock_guard<std::mutex> lk(gExecMx);
                if (gExecSeq == (uint64_t)seq) gExecSeq = 0;
            }
            if (req.legacy) writeReplyLine(h, makeReply(false, req.id, reason, true));
            else {
                writeReplyLine(h, makeStateReply(false, req.id, "failed", reason, seq, true, false));
                rememberDone(req.id, req.cmd, seq, false, "failed", reason);
            }
            FlushFileBuffers(h);
            Sleep(20);
            cleanupPipe(h);
            continue;
        }
        if (!req.legacy) {
            // 状态 2：已成功进入目标窗口消息队列（不代表已执行）
            std::string delivered = makeStateReply(true, req.id, "delivered", "", seq, false, false);
            if (!writeReplyLine(h, delivered)) {
                cleanupPipe(h);
                continue;
            }
        }
        // 状态 3：等待 UI 线程回报执行结果（有上限等待，绝不无限阻塞退出）
        bool execDone = false, execOk = false;
        std::string execReason;
        bool stopping = false;
        {
            std::unique_lock<std::mutex> lk(gExecMx);
            gExecCv.wait_for(lk, std::chrono::milliseconds(2200),
                             [seq] { return gExecDone || gExecStopping.load(); });
            if (gExecDone && gExecSeq == (uint64_t)seq) {
                execDone = true;
                execOk = gExecOk;
                execReason = gExecReason;
            }
            stopping = gExecStopping.load();
            if (gExecSeq == (uint64_t)seq) gExecSeq = 0;
        }
        bool okFinal = false;
        std::string finalState, finalReason;
        if (execDone) {
            okFinal = execOk;
            finalState = execOk ? "executed" : "failed";
            finalReason = execOk ? "" : (execReason.empty() ? "命令执行失败" : execReason);
        } else if (stopping) {
            okFinal = false;
            finalState = "failed";
            finalReason = "程序正在停止，未确认执行结果";
        } else {
            okFinal = false;
            finalState = "timed_out";
            finalReason = "等待 UI 执行确认超时，结果未知";
        }
        if (req.legacy) writeReplyLine(h, makeReply(okFinal, req.id, finalReason, true));
        else {
            writeReplyLine(h, makeStateReply(okFinal, req.id, finalState, finalReason, seq, true, false));
            rememberDone(req.id, req.cmd, seq, okFinal, finalState, finalReason);
        }
        FlushFileBuffers(h);
        Sleep(req.legacy && okFinal ? 120 : 30);
        cleanupPipe(h);
    }
    if (sd) LocalFree(sd);
    // 线程退出前清理当前管道句柄
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (curPipe_) {
            CloseHandle(curPipe_);
            curPipe_ = nullptr;
        }
    }
}

}  // namespace ipc