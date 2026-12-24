#include "mailcheck.h"

#define SECURITY_WIN32 1
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <security.h>
#include <schannel.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>

namespace fs = std::filesystem;
using std::string;
using std::wstring;

namespace {

string lowerAscii(string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

wstring toW(const string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) {
        n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
        wstring w(n, L'\0');
        MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], n);
        return w;
    }
    wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

string toU8(const wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// ---------------- 套接字初始化 ----------------
void ensureWsa() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
    });
}

// ---------------- TLS（Schannel）----------------
class Tls {
public:
    Tls(const string& host, int port, int timeoutSec, const std::atomic<bool>* cancel = nullptr)
        : host_(host), cancel_(cancel), deadline_(GetTickCount64() + (ULONGLONG)(timeoutSec > 0 ? timeoutSec : 1) * 1000ULL) {
        // 构造函数在连接/TLS 握手阶段抛异常时析构函数不会执行，必须显式清理已创建的 socket/凭据/上下文
        try {
            ensureWsa();
            connectTcp(port);
            handshake();
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Tls() { cleanup(); }
    void cleanup() {
        if (ctxSet_) {
            DeleteSecurityContext(&ctx_);
            ctxSet_ = false;
        }
        if (credSet_) {
            FreeCredentialsHandle(&cred_);
            credSet_ = false;
        }
        if (s_ != INVALID_SOCKET) {
            closesocket(s_);
            s_ = INVALID_SOCKET;
        }
    }
    Tls(const Tls&) = delete;
    Tls& operator=(const Tls&) = delete;

    bool cancelled() const { return cancel_ && cancel_->load(); }

    void sendAll(const string& data) {
        size_t maxMsg = sizes_.cbMaximumMessage ? sizes_.cbMaximumMessage : 16384;
        size_t off = 0;
        while (off < data.size()) {
            size_t n = (std::min)(maxMsg, data.size() - off);
            string rec(sizes_.cbHeader + n + sizes_.cbTrailer, '\0');
            memcpy(&rec[sizes_.cbHeader], data.data() + off, n);
            SecBuffer bufs[3];
            bufs[0].BufferType = SECBUFFER_STREAM_HEADER;
            bufs[0].cbBuffer = sizes_.cbHeader;
            bufs[0].pvBuffer = &rec[0];
            bufs[1].BufferType = SECBUFFER_DATA;
            bufs[1].cbBuffer = (ULONG)n;
            bufs[1].pvBuffer = &rec[sizes_.cbHeader];
            bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;
            bufs[2].cbBuffer = sizes_.cbTrailer;
            bufs[2].pvBuffer = &rec[sizes_.cbHeader + n];
            SecBufferDesc desc{SECBUFFER_VERSION, 3, bufs};
            SECURITY_STATUS ss = EncryptMessage(&ctx_, 0, &desc, 0);
            if (ss != SEC_E_OK) throw std::runtime_error("TLS 加密失败");
            DWORD total = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
            rawSend(&rec[0], total);
            off += n;
        }
    }

    // 读取直到出现 CRLF（返回不含 CRLF 的行）
    bool readLine(string& line) {
        for (;;) {
            size_t p = plain_.find("\r\n");
            if (p != string::npos) {
                line = plain_.substr(0, p);
                plain_.erase(0, p + 2);
                return true;
            }
            if (!fillPlain()) return false;
        }
    }

    bool readExact(size_t n, string& out) {
        out.clear();
        while (out.size() < n) {
            if (plain_.empty()) {
                if (!fillPlain()) return false;
            }
            size_t take = (std::min)(n - out.size(), plain_.size());
            out.append(plain_.data(), take);
            plain_.erase(0, take);
        }
        return true;
    }

private:
    // 等待 socket 可读/可写，<=100ms 分片检查取消与账户总截止时间。
    // 返回 1 就绪，0 取消/超时，-1 socket 错误。
    int waitSock(bool wantRead) {
        for (;;) {
            if (cancelled()) return 0;
            ULONGLONG now = GetTickCount64();
            if (now >= deadline_) return 0;
            ULONGLONG left = deadline_ - now;
            DWORD waitMs = (DWORD)(left < 100 ? left : 100);
            fd_set rf, wf, ef;
            FD_ZERO(&rf);
            FD_ZERO(&wf);
            FD_ZERO(&ef);
            if (wantRead) FD_SET(s_, &rf);
            else FD_SET(s_, &wf);
            FD_SET(s_, &ef);
            timeval tv{0, (long)(waitMs * 1000)};
            int sr = select(0, wantRead ? &rf : nullptr, wantRead ? nullptr : &wf, &ef, &tv);
            if (sr > 0) return FD_ISSET(s_, &ef) ? -1 : 1;
            if (sr < 0) return -1;
        }
    }

    void connectTcp(int port) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* res = nullptr;
        char portStr[16];
        snprintf(portStr, sizeof(portStr), "%d", port);
        if (cancelled()) throw std::runtime_error("已取消");
        // 限制：getaddrinfo 为系统同步解析，无法用 cancel 标志中断；整个账户检查仍受 deadline 约束其余阶段
        if (getaddrinfo(host_.c_str(), portStr, &hints, &res) != 0 || !res)
            throw std::runtime_error("无法解析服务器地址");
        SOCKET last = INVALID_SOCKET;
        for (addrinfo* ai = res; ai; ai = ai->ai_next) {
            if (cancelled()) break;
            SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb);
            int rc = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
            bool ok = false;
            if (rc == 0) {
                ok = true;
            } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                // 非阻塞 connect 在 deadline 内分片等待，及时响应取消
                s_ = s;
                int w = waitSock(false);
                s_ = INVALID_SOCKET;
                if (w == 1) {
                    int soerr = 0;
                    int sl = sizeof(soerr);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl);
                    ok = (soerr == 0);
                }
            }
            if (ok) {
                s_ = s;  // 保持非阻塞模式，所有 send/recv 均经 waitSock 分片等待
                break;
            }
            closesocket(s);
            last = s;
        }
        freeaddrinfo(res);
        (void)last;
        if (s_ == INVALID_SOCKET) throw std::runtime_error(cancelled() ? "已取消" : "连接服务器失败或超时");
    }

    void rawSend(const char* p, size_t n) {
        while (n > 0) {
            if (cancelled()) throw std::runtime_error("已取消");
            int rc = ::send(s_, p, (int)(std::min)(n, (size_t)1 << 20), 0);
            if (rc > 0) {
                p += rc;
                n -= (size_t)rc;
                continue;
            }
            if (rc == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
                if (waitSock(false) == 1) continue;
                throw std::runtime_error(cancelled() ? "已取消" : "发送超时");
            }
            throw std::runtime_error("发送数据失败");
        }
    }

    bool rawRecvSome(string& out) {
        char buf[8192];
        for (;;) {
            if (cancelled()) return false;
            int n = ::recv(s_, buf, sizeof(buf), 0);
            if (n > 0) {
                out.assign(buf, (size_t)n);
                return true;
            }
            if (n == 0) return false;
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                if (waitSock(true) == 1) continue;
                return false;
            }
            return false;
        }
    }

    void handshake() {
        SCHANNEL_CRED sc{};
        sc.dwVersion = SCHANNEL_CRED_VERSION;
        sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
        sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
        sc.dwMinimumCipherStrength = 128;
        TimeStamp exp{};
        wchar_t pkgName[] = UNISP_NAME_W;
        SECURITY_STATUS ss = AcquireCredentialsHandleW(nullptr, pkgName, SECPKG_CRED_OUTBOUND, nullptr, &sc,
                                                       nullptr, nullptr, &cred_, &exp);
        if (ss != SEC_E_OK) throw std::runtime_error("TLS 初始化失败");
        credSet_ = true;

        wstring hostW = toW(host_);
        DWORD req = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                    ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        string extra;
        bool first = true;
        for (int guard = 0; guard < 32; ++guard) {
            if (cancelled()) throw std::runtime_error("已取消");
            SecBuffer outBuf{};
            outBuf.BufferType = SECBUFFER_TOKEN;
            SecBufferDesc outDesc{SECBUFFER_VERSION, 1, &outBuf};
            SecBuffer inBufs[2]{};
            inBufs[0].BufferType = SECBUFFER_TOKEN;
            inBufs[0].cbBuffer = (ULONG)extra.size();
            inBufs[0].pvBuffer = extra.empty() ? nullptr : (void*)extra.data();
            inBufs[1].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc inDesc{SECBUFFER_VERSION, 2, inBufs};
            DWORD flags = req;
            SECURITY_STATUS r = InitializeSecurityContextW(&cred_, first ? nullptr : &ctx_, &hostW[0], req, 0, 0,
                                                           first ? nullptr : &inDesc, 0, first ? &ctx_ : nullptr,
                                                           &outDesc, &flags, &exp);
            first = false;
            if (r != SEC_E_OK && r != SEC_I_CONTINUE_NEEDED && r != SEC_E_INCOMPLETE_MESSAGE &&
                r != SEC_I_INCOMPLETE_CREDENTIALS) {
                if (outBuf.pvBuffer) FreeContextBuffer(outBuf.pvBuffer);
                throw std::runtime_error("TLS 握手失败");
            }
            ctxSet_ = true;
            if (outBuf.pvBuffer) {
                if (outBuf.cbBuffer) rawSend((const char*)outBuf.pvBuffer, outBuf.cbBuffer);
                FreeContextBuffer(outBuf.pvBuffer);
            }
            // 保留多余数据
            string next;
            if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer)
                next.assign((const char*)inBufs[1].pvBuffer, inBufs[1].cbBuffer);
            if (r == SEC_E_OK) {
                extra.clear();
                if (!next.empty()) raw_.append(next);
                break;
            }
            // 继续握手：读更多
            if (next.empty()) {
                if (!rawRecvSome(next)) throw std::runtime_error(cancelled() ? "已取消" : "TLS 握手连接中断或超时");
            }
            extra.swap(next);
        }
        SecPkgContext_StreamSizes s{};
        if (QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &s) != SEC_E_OK)
            throw std::runtime_error("TLS 参数获取失败");
        sizes_ = s;
    }

    bool rawRecvMore() {
        string chunk;
        if (!rawRecvSome(chunk)) return false;
        raw_.append(chunk);
        return true;
    }

    // 把 raw_ 中的密文解成明文放入 plain_；数据不足时返回 true 继续读
    bool decryptAvailable() {
        while (!raw_.empty()) {
            SecBuffer bufs[4]{};
            bufs[0].BufferType = SECBUFFER_DATA;
            bufs[0].cbBuffer = (ULONG)raw_.size();
            bufs[0].pvBuffer = &raw_[0];
            for (int i = 1; i < 4; ++i) bufs[i].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
            SECURITY_STATUS r = DecryptMessage(&ctx_, &desc, 0, nullptr);
            if (r == SEC_E_INCOMPLETE_MESSAGE) return true;
            if (r == SEC_I_CONTEXT_EXPIRED) return false;
            if (r == SEC_I_RENEGOTIATE) {
                // 罕见：触发重新协商时按断开处理，下次轮询重连
                return false;
            }
            if (r != SEC_E_OK) throw std::runtime_error("TLS 解密失败");
            string extra;
            for (int i = 0; i < 4; ++i) {
                if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer)
                    plain_.append((const char*)bufs[i].pvBuffer, bufs[i].cbBuffer);
                else if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer)
                    extra.assign((const char*)bufs[i].pvBuffer, bufs[i].cbBuffer);
            }
            raw_.swap(extra);
        }
        return true;
    }

    bool fillPlain() {
        if (!decryptAvailable()) return false;
        while (plain_.empty()) {
            if (!rawRecvMore()) return false;
            if (!decryptAvailable()) return false;
        }
        return true;
    }

    string host_;
    const std::atomic<bool>* cancel_ = nullptr;
    ULONGLONG deadline_ = 0;
    SOCKET s_ = INVALID_SOCKET;
    CredHandle cred_{};
    CtxtHandle ctx_{};
    bool credSet_ = false, ctxSet_ = false;
    SecPkgContext_StreamSizes sizes_{};
    string raw_;
    string plain_;
};

// ---------------- IMAP 助手 ----------------
string imapQuote(const string& s) {
    string out = "\"";
    for (char c : s) {
        if (c == '\r' || c == '\n') continue;
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

class Imap {
public:
    Imap(const string& host, int port, int timeoutSec, const std::atomic<bool>* cancel = nullptr)
        : tls_(host, port, timeoutSec, cancel), cancel_(cancel) {}
    Tls tls_;
    bool cancelled() const { return cancel_ && cancel_->load(); }

    // 读一条完整回复（含 literal）；返回 tagged 行，并把所有 literal 追加到 literals
    bool readReply(const string& tag, string* literals, string* searchOut, string* taggedOut = nullptr) {
        for (int guard = 0; guard < 400; ++guard) {
            string line;
            if (!tls_.readLine(line)) return false;
            for (;;) {
                // 行尾 {数字} 表示后面紧跟 literal
                if (!line.empty() && line.back() == '}') {
                    size_t lb = line.rfind('{');
                    if (lb != string::npos && lb + 1 < line.size() - 1) {
                        string num = line.substr(lb + 1, line.size() - lb - 2);
                        bool allDigits = !num.empty() && num.size() <= 10;
                        for (char c : num)
                            if (c < '0' || c > '9') allDigits = false;
                        if (allDigits) {
                            size_t n = (size_t)std::stoull(num);
                            if (n > 32u * 1024u * 1024u) return false;
                            string lit;
                            if (!tls_.readExact(n, lit)) return false;
                            if (literals) {
                                if (!literals->empty()) literals->append("\r\n");
                                literals->append(lit);
                            }
                            if (!tls_.readLine(line)) return false;
                            continue;
                        }
                    }
                }
                break;
            }
            if (line.rfind(tag + " ", 0) == 0) {
                if (taggedOut) *taggedOut = line;
                return true;
            }
            if (searchOut && line.rfind("* SEARCH", 0) == 0) {
                if (!searchOut->empty()) searchOut->push_back(' ');
                searchOut->append(line.substr(8));
            }
        }
        return false;
    }

    bool cmd(const string& tag, const string& body, string* literals = nullptr, string* searchOut = nullptr,
             string* taggedOut = nullptr) {
        if (cancelled()) return false;
        tls_.sendAll(tag + " " + body + "\r\n");
        string localTag;
        string* tg = taggedOut ? taggedOut : &localTag;
        if (!readReply(tag, literals, searchOut, tg)) return false;
        return tg->rfind(tag + " OK", 0) == 0;
    }
    const std::atomic<bool>* cancel_ = nullptr;
};

string headerValueSubject(const string& blob) {
    size_t p = 0;
    while (p < blob.size()) {
        size_t nl = blob.find('\n', p);
        string line = blob.substr(p, nl == string::npos ? string::npos : nl - p);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        if (line.size() >= 8 && lowerAscii(line.substr(0, 8)) == "subject:") {
            string v = line.substr(8);
            size_t a = v.find_first_not_of(" \t");
            return a == string::npos ? "" : v.substr(a);
        }
        if (nl == string::npos) break;
        p = nl + 1;
    }
    return "";
}

// ---------------- MIME 解码 ----------------
string decodeQ(const string& in) {
    string out;
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '_') {
            out.push_back(' ');
        } else if (c == '=' && i + 2 < in.size() && std::isxdigit((unsigned char)in[i + 1]) &&
                   std::isxdigit((unsigned char)in[i + 2])) {
            auto hv = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return 0;
            };
            out.push_back((char)((hv(in[i + 1]) << 4) | hv(in[i + 2])));
            i += 2;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

string b64Decode(const string& in) {
    static const int T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    string out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (T[c] == -1) continue;
        val = (val << 6) + T[c];
        bits += 6;
        if (bits >= 0) {
            out.push_back((char)((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

string convertToUtf8(const string& bytes, const string& charset) {
    string cs = lowerAscii(charset);
    if (cs.empty() || cs == "utf-8" || cs == "utf8" || cs == "us-ascii" || cs == "ascii") return bytes;
    UINT cp = 1252;
    if (cs == "gbk" || cs == "gb2312" || cs == "gb18030" || cs == "x-gbk") cp = 936;
    else if (cs == "big5") cp = 950;
    else if (cs == "shift_jis" || cs == "shift-jis" || cs == "sjis") cp = 932;
    else if (cs == "euc-kr") cp = 949;
    else if (cs == "iso-8859-1" || cs == "latin1") cp = 28591;
    int n = MultiByteToWideChar(cp, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
    if (n <= 0) return bytes;
    wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, bytes.data(), (int)bytes.size(), &w[0], n);
    return toU8(w);
}

string skipSpaces(const string& s, size_t i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    return s.substr(i);
}

}  // namespace

std::string decodeMimeHeader(const std::string& s) {
    string out;
    size_t i = 0;
    while (i < s.size()) {
        // 折叠空白
        if (s[i] == '\r' || s[i] == '\n') {
            ++i;
            continue;
        }
        size_t p = s.find("=?", i);
        if (p == string::npos) {
            out.append(s.substr(i));
            break;
        }
        if (p > i) out.append(s.substr(i, p - i));
        size_t q1 = s.find('?', p + 2);
        size_t q2 = q1 == string::npos ? string::npos : s.find('?', q1 + 1);
        if (q1 == string::npos || q2 == string::npos) {
            out.append(s.substr(p));
            break;
        }
        string charset = s.substr(p + 2, q1 - p - 2);
        string enc = lowerAscii(s.substr(q1 + 1, q2 - q1 - 1));
        size_t end = s.find("?=", q2 + 1);
        if (end == string::npos) {
            out.append(s.substr(p));
            break;
        }
        string data = s.substr(q2 + 1, end - q2 - 1);
        string raw;
        if (enc == "b") raw = b64Decode(data);
        else if (enc == "q") raw = decodeQ(data);
        else raw = data;
        out += convertToUtf8(raw, charset);
        i = end + 2;
        // 相邻编码词之间的空白忽略
        size_t j = i;
        while (j < s.size() && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n')) ++j;
        if (j + 1 < s.size() && s[j] == '=' && s[j + 1] == '?') i = j;
    }
    return out;
}

// ---------------- 验证码提取（对齐原版 extract_code）----------------
std::string extractMailCode(const std::string& text) {
    if (text.empty()) return "";
    // 关键词（小写 ASCII + UTF-8 中文）
    static const char* kCtx[] = {"验证码", "校验码", "安全码", "动态码", "确认码", "激活码", "验证代码",
                                 "短信验证码", "verification code", "verification", "security code",
                                 "security", "one-time", "one time", "onetime", "passcode", "otp"};
    string low = lowerAscii(text);
    struct Hit {
        size_t pos;
        size_t len;
    };
    std::vector<Hit> hits;
    for (const char* kw : kCtx) {
        string k = kw;
        size_t p = 0;
        while ((p = low.find(k, p)) != string::npos) {
            // otp 需要词边界
            bool ok = true;
            if (k == "otp") {
                bool lb = p == 0 || !std::isalnum((unsigned char)low[p - 1]);
                bool rb = p + 3 >= low.size() || !std::isalnum((unsigned char)low[p + 3]);
                ok = lb && rb;
            }
            if (ok) hits.push_back({p, k.size()});
            p += k.size();
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.pos < b.pos; });
    for (const Hit& h : hits) {
        size_t a = h.pos > 120 ? h.pos - 120 : 0;
        size_t b = (std::min)(text.size(), h.pos + h.len + 120);
        string win = text.substr(a, b - a);
        for (size_t i = 0; i < win.size();) {
            if (!std::isdigit((unsigned char)win[i])) {
                ++i;
                continue;
            }
            size_t j = i;
            while (j < win.size() && std::isdigit((unsigned char)win[j])) ++j;
            size_t len = j - i;
            // 前后不能紧邻数字（win 截断边界不算）
            bool leftDigit = i > 0 && std::isdigit((unsigned char)win[i - 1]);
            bool rightDigit = j < win.size() && std::isdigit((unsigned char)win[j]);
            if (len >= 4 && len <= 8 && !leftDigit && !rightDigit) {
                string n = win.substr(i, len);
                bool yearLike = (len == 4 && (n.rfind("19", 0) == 0 || n.rfind("20", 0) == 0));
                bool allSame = true;
                for (char c : n)
                    if (c != n[0]) allSame = false;
                bool noise = allSame && (n[0] == '0' || n[0] == '1');
                // 原版全 0/全 1 等全同噪声仅针对首位 0/1，这里照搬
                if (!yearLike && !noise) return n;
            }
            i = j;
        }
    }
    return "";
}

// ---------------- Thunderbird 账户与进程 ----------------
bool thunderbirdRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"thunderbird.exe") == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

namespace {
wstring thunderbirdProfileDir() {
    wchar_t ab[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", ab, MAX_PATH * 2);
    if (!n) return L"";
    fs::path root = fs::path(wstring(ab, n)) / L"Thunderbird";
    fs::path ini = root / L"profiles.ini";
    std::error_code ec;
    if (!fs::exists(ini, ec)) return L"";
    std::ifstream f(ini);
    if (!f) return L"";
    struct Prof {
        std::map<string, string> kv;
    };
    std::vector<Prof> installs, profiles;
    string section, line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == string::npos) continue;
        line = line.substr(a);
        if (line[0] == '[') {
            size_t e = line.find(']');
            section = lowerAscii(line.substr(1, e == string::npos ? string::npos : e - 1));
            if (section.rfind("install", 0) == 0) installs.push_back({});
            else if (section.rfind("profile", 0) == 0) profiles.push_back({});
            continue;
        }
        size_t eq = line.find('=');
        if (eq == string::npos) continue;
        string k = lowerAscii(line.substr(0, eq));
        string v = line.substr(eq + 1);
        if (!installs.empty() && section.rfind("install", 0) == 0) installs.back().kv[k] = v;
        else if (!profiles.empty() && section.rfind("profile", 0) == 0) profiles.back().kv[k] = v;
    }
    std::vector<std::pair<string, bool>> cands;
    for (auto& p : installs) {
        auto it = p.kv.find("default");
        if (it != p.kv.end() && !it->second.empty()) cands.push_back({it->second, true});
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (auto& p : profiles) {
            auto it = p.kv.find("path");
            if (it == p.kv.end() || it->second.empty()) continue;
            auto d = p.kv.find("default");
            bool isDef = d != p.kv.end() && d->second == "1";
            if ((pass == 0) != isDef) continue;
            auto r = p.kv.find("isrelative");
            cands.push_back({it->second, !(r != p.kv.end() && r->second == "0")});
        }
    }
    for (auto& c : cands) {
        fs::path p = c.second ? (root / fs::path(toW(c.first))) : fs::path(toW(c.first));
        if (fs::is_directory(p, ec)) {
            if (fs::exists(p / L"prefs.js", ec)) return p.wstring();
        }
    }
    return L"";
}
}  // namespace

std::vector<ImapAccount> thunderbirdAccounts() {
    std::vector<ImapAccount> out;
    wstring prof = thunderbirdProfileDir();
    if (prof.empty()) return out;
    std::ifstream f(fs::path(prof) / L"prefs.js");
    if (!f) return out;
    string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    struct Srv {
        string host, user, type, port;
    };
    std::map<string, Srv> servers;
    size_t ls = 0;
    while (ls < text.size()) {
        size_t le = text.find('\n', ls);
        string line = text.substr(ls, le == string::npos ? string::npos : le - ls);
        ls = le == string::npos ? text.size() : le + 1;
        size_t p = line.find("user_pref(\"mail.server.");
        if (p == string::npos) continue;
        size_t a = p + 23;  // 指向 "user_pref(\"mail.server." 之后
        size_t dot1 = line.find('.', a);
        if (dot1 == string::npos) continue;
        string server = line.substr(a, dot1 - a);
        size_t q1 = line.find('"', dot1);
        if (q1 == string::npos) continue;
        string field = line.substr(dot1 + 1, q1 - dot1 - 1);
        size_t v1 = line.find('"', q1 + 1);
        if (v1 == string::npos) continue;
        size_t v2 = line.find('"', v1 + 1);
        if (v2 == string::npos) continue;
        string val = line.substr(v1 + 1, v2 - v1 - 1);
        Srv& s = servers[server];
        if (field == "hostname") s.host = val;
        else if (field == "userName") s.user = val;
        else if (field == "type") s.type = val;
        else if (field == "port") s.port = val;
    }
    for (auto& kv : servers) {
        Srv& s = kv.second;
        if (lowerAscii(s.type) != "imap" || s.host.empty() || s.user.empty()) continue;
        ImapAccount a;
        a.host = s.host;
        a.user = s.user;
        a.password = "";
        int port = 993;
        try {
            if (!s.port.empty()) port = std::stoi(s.port);
        } catch (...) {
        }
        if (port <= 0 || port > 65535) port = 993;
        a.port = port;
        out.push_back(a);
    }
    return out;
}

// ---------------- 检查一个账户 ----------------
ImapCheckResult imapCheckAccount(const ImapAccount& a, int timeoutSec, const std::atomic<bool>* cancel) {
    ImapCheckResult res;
    try {
        if (cancel && cancel->load()) {
            res.error = "已取消";
            return res;
        }
        if (a.host.empty() || a.user.empty() || a.password.empty()) {
            res.error = "缺少服务器/用户名/密码";
            return res;
        }
        if (timeoutSec <= 0) timeoutSec = 1;
        Imap im(a.host, a.port > 0 ? a.port : 993, timeoutSec, cancel);
        string line;
        // 服务器问候
        if (!im.tls_.readLine(line)) {
            res.error = (cancel && cancel->load()) ? "已取消" : "未收到 IMAP 问候";
            return res;
        }
        // LOGIN
        if (!im.cmd("a1", "LOGIN " + imapQuote(a.user) + " " + imapQuote(a.password))) {
            res.error = (cancel && cancel->load()) ? "已取消" : "登录失败（账号或授权码不正确）";
            return res;
        }
        // 可选 ID（163/126 等要求）
        {
            string lit, tg;
            im.cmd("a2", "ID (\"name\" \"wisland\" \"version\" \"1.0\")", &lit, nullptr, &tg);
        }
        // EXAMINE INBOX（只读）
        if (!im.cmd("a3", "EXAMINE \"INBOX\"")) {
            res.error = "无法打开收件箱";
            return res;
        }
        // UID SEARCH UNSEEN
        string search, tg;
        if (!im.cmd("a4", "UID SEARCH UNSEEN", nullptr, &search, &tg)) {
            res.error = "搜索未读邮件失败";
            return res;
        }
        {
            size_t i = 0;
            while (i < search.size()) {
                while (i < search.size() && !std::isdigit((unsigned char)search[i])) ++i;
                size_t j = i;
                while (j < search.size() && std::isdigit((unsigned char)search[j])) ++j;
                if (j > i) res.unseen.insert(search.substr(i, j - i));
                i = j;
            }
        }
        res.ok = true;
        // 只读最近 5 封未读，提取验证码（按 UID 数值升序后取最后 5 个）
        std::vector<std::pair<unsigned long long, string>> ordered;
        for (auto& uid : res.unseen) {
            try {
                ordered.push_back({std::stoull(uid), uid});
            } catch (...) {
            }
        }
        std::sort(ordered.begin(), ordered.end(),
                  [](const auto& x, const auto& y) { return x.first < y.first; });
        size_t from = ordered.size() > 5 ? ordered.size() - 5 : 0;
        for (size_t k = from; k < ordered.size(); ++k) {
            string uidt = "a" + std::to_string(5 + (k - from));
            string blob, tagged;
            if (!im.cmd(uidt, "UID FETCH " + ordered[k].second +
                                  " (BODY.PEEK[HEADER.FIELDS (SUBJECT)] BODY.PEEK[TEXT])",
                        &blob, nullptr, &tagged))
                continue;
            if (tagged.rfind(uidt + " OK", 0) != 0) continue;
            string subjRaw = headerValueSubject(blob);
            string subject = decodeMimeHeader(subjRaw);
            string code = extractMailCode(blob);
            if (!code.empty()) res.codes.push_back({code, subject});
        }
        {
            string tg2;
            try {
                im.cmd("a9", "LOGOUT", nullptr, nullptr, &tg2);
            } catch (...) {
            }
        }
        return res;
    } catch (const std::exception& e) {
        res.error = e.what();
        return res;
    } catch (...) {
        res.error = "未知网络错误";
        return res;
    }
}