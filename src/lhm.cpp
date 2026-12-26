#include "lhm.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "json.h"
#include "updater.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

// H-02：LibreHardwareMonitor 组件下载/安装加固
//  1. 固定官方 URL + 固定包大小 + 固定 SHA-256（v0.9.6 官方发布包），不信任运行时下载到的任何字节
//  2. PowerShell 用绝对路径 System32 启动，去掉 -ExecutionPolicy Bypass，只负责下载，不解压
//  3. 解压前用 tar -tf 检查包内路径（拒绝绝对路径 / .. 穿越 / 盘符 / 反斜杠），再由 tar 解压
//  4. 解压后校验 LibreHardwareMonitor.exe 的固定 SHA-256；启动（runas 提权）前再次校验
namespace {
std::atomic<bool> gDownloading{false};
std::atomic<bool> gShutdown{false};
std::thread gThread;

const wchar_t* kLhmZipUrl =
    L"https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/releases/download/v0.9.6/"
    L"LibreHardwareMonitor.zip";
constexpr unsigned long long kLhmZipSize = 6632626ULL;
const char* kLhmZipSha256 = "086d9f1b5a99e643edc2cfaaac16051685b551e4c5ac0b32a57c58c0e529c001";
const char* kLhmExeSha256 = "fe216a48a48a6048156a133a39b960437d781a4c9214e5abc0f26f666f61ba22";

std::wstring lhmToolsDir() {
    wchar_t lad[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    std::wstring base = n ? std::wstring(lad, n) : L".";
    return base + L"\\Programs\\Wisland\\tools";
}
std::wstring lhmExePath() { return lhmToolsDir() + L"\\LibreHardwareMonitor\\LibreHardwareMonitor.exe"; }

void ensureDirs(const std::wstring& dir) {
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == L'\\' || dir[i] == L'/') {
            if (cur.size() > 1 && cur.back() != L':') CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    if (!cur.empty()) CreateDirectoryW(cur.c_str(), nullptr);
}

std::wstring sysDir() {
    wchar_t sys[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    return n ? std::wstring(sys, n) : L"C:\\Windows\\System32";
}

std::string toLowerAsciiHex(const char* s) {
    std::string r(s ? s : "");
    for (auto& c : r)
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
    return r;
}

bool sha256FileHex(const std::wstring& path, std::string& outHex) {
    outHex.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> obj;
    bool ok = false;
    DWORD objLen = 0, cb = 0, hashLen = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) goto done;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) != 0) goto done;
    if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLen, sizeof(hashLen), &cb, 0) != 0) goto done;
    obj.resize(objLen);
    if (BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) != 0) goto done;
    {
        std::vector<unsigned char> buf(1 << 20);
        DWORD got = 0;
        while (ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got > 0) {
            if (BCryptHashData(hash, buf.data(), got, 0) != 0) goto done;
        }
        std::vector<unsigned char> dig(hashLen ? hashLen : 32);
        if (BCryptFinishHash(hash, dig.data(), (DWORD)dig.size(), 0) != 0) goto done;
        static const char* hex = "0123456789abcdef";
        outHex.reserve(dig.size() * 2);
        for (unsigned char b : dig) {
            outHex.push_back(hex[b >> 4]);
            outHex.push_back(hex[b & 0xF]);
        }
        ok = true;
    }
done:
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return ok;
}

bool fileSizeEq(const std::wstring& path, unsigned long long want) {
    WIN32_FILE_ATTRIBUTE_DATA fd{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fd)) return false;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    unsigned long long sz = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    return sz == want;
}

// ---- 离线公钥签名的 LHM 组件清单（与更新器共用内嵌 ECDSA P-256 公钥） ----
struct LhmManifest {
    std::wstring version, zipUrl;
    unsigned long long zipSize = 0;
    std::string zipSha, exeSha;
    std::string signedJson, signature;
    bool remote = false;
};

LhmManifest defaultLhmManifest() {
    LhmManifest m;
    m.version = L"0.9.6";
    m.zipUrl = kLhmZipUrl;
    m.zipSize = kLhmZipSize;
    m.zipSha = kLhmZipSha256;
    m.exeSha = kLhmExeSha256;
    m.remote = false;
    return m;
}

std::wstring widenU(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string narrowU(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string r((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
    return r;
}

bool lhmHttpGet(const std::wstring& url, size_t limit, std::string& out) {
    out.clear();
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return false;
    if (uc.nScheme != INTERNET_SCHEME_HTTPS) return false;  // 清单元数据只允许 HTTPS
    std::wstring p = path;
    if (p.empty()) p = L"/";
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength) p += std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    HINTERNET sess = WinHttpOpen(L"wisland-moss-lhm", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                 WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess)
        sess = WinHttpOpen(L"wisland-moss-lhm", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess) return false;
    WinHttpSetTimeouts(sess, 8000, 8000, 8000, 8000);
    bool ok = false;
    HINTERNET conn = WinHttpConnect(sess, host, uc.nPort, 0);
    if (conn) {
        HINTERNET req = WinHttpOpenRequest(conn, L"GET", p.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (req) {
            // GitHub 的 releases/download 会 302 到 CDN；跟随重定向，内容真伪由随后的签名校验保证
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD st = 0, sz = sizeof(st);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
                if (st == 200) {
                    char buf[8192];
                    DWORD n = 0;
                    ok = true;
                    while (WinHttpReadData(req, buf, sizeof(buf), &n) && n > 0) {
                        if (out.size() + n > limit) {
                            ok = false;
                            break;
                        }
                        out.append(buf, n);
                    }
                    if (out.empty()) ok = false;
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(conn);
    }
    WinHttpCloseHandle(sess);
    return ok;
}

bool isAllowedLhmZipUrl(const std::wstring& u) {
    static const std::wstring prefixes[] = {
        L"https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/releases/download/",
        L"https://github.com/Railsmon/wisland-moss/releases/download/"};
    bool pref = false;
    for (const auto& p : prefixes)
        if (u.rfind(p, 0) == 0) pref = true;
    if (!pref || u.size() > 512) return false;
    for (wchar_t c : u) {
        if (c == L'\\' || c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'@' || c == L'%')
            return false;
    }
    if (u.find(L"..") != std::wstring::npos) return false;
    return true;
}

// 校验清单签名与字段；requireSig=false 仅用于解析本机已保存的签名清单（仍会验签）
bool parseLhmManifest(const std::string& body, const std::string& sig, LhmManifest& out) {
    out = LhmManifest{};
    if (body.empty() || body.size() > 65536) return false;
    if (!updater::verifyManifestSignature(body, sig)) return false;
    js::Value v = js::Value::parse(body);
    if (v.type != js::Value::Type::Obj) return false;
    const js::Value* schema = v.find("schema");
    const js::Value* kind = v.find("kind");
    const js::Value* ver = v.find("version");
    const js::Value* zu = v.find("zip_url");
    const js::Value* zs = v.find("zip_size");
    const js::Value* zsha = v.find("zip_sha256");
    const js::Value* esha = v.find("exe_sha256");
    if (!schema || schema->type != js::Value::Type::Num || (int)schema->num != 1) return false;
    if (!kind || kind->type != js::Value::Type::Str || kind->str != "lhm") return false;
    if (!ver || ver->type != js::Value::Type::Str || ver->str.empty() || ver->str.size() > 32) return false;
    if (!zu || zu->type != js::Value::Type::Str) return false;
    if (!zs || zs->type != js::Value::Type::Num) return false;
    if (!zsha || zsha->type != js::Value::Type::Str || !esha || esha->type != js::Value::Type::Str) return false;
    std::wstring zipUrl = widenU(zu->str);
    if (!isAllowedLhmZipUrl(zipUrl)) return false;
    double szd = zs->num;
    if (!(szd >= 1.0 && szd <= 100.0 * 1024.0 * 1024.0)) return false;
    std::wstring zsh = updater::normalizeSha256(widenU(zsha->str));
    std::wstring esh = updater::normalizeSha256(widenU(esha->str));
    if (zsh.empty() || esh.empty()) return false;
    out.version = widenU(ver->str);
    out.zipUrl = zipUrl;
    out.zipSize = (unsigned long long)szd;
    out.zipSha = narrowU(zsh);
    out.exeSha = narrowU(esh);
    out.signedJson = body;
    out.signature = sig;
    while (!out.signature.empty() &&
           (out.signature.back() == '\n' || out.signature.back() == '\r' || out.signature.back() == ' '))
        out.signature.pop_back();
    out.remote = true;
    return true;
}

// 拉取官方仓库 Release 下由离线私钥签名的 LHM 清单（wisland-lhm.json + .sig）
bool fetchSignedLhmManifest(LhmManifest& out) {
    std::string body, sig;
    if (!lhmHttpGet(L"https://github.com/Railsmon/wisland-moss/releases/latest/download/wisland-lhm.json", 65536, body))
        return false;
    if (!lhmHttpGet(L"https://github.com/Railsmon/wisland-moss/releases/latest/download/wisland-lhm.json.sig", 4096,
                    sig))
        return false;
    return parseLhmManifest(body, sig, out);
}

bool writeAllBytes(const std::wstring& path, const std::string& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(data.data(), (std::streamsize)data.size());
    return (bool)f;
}
bool readAllText(const std::wstring& path, size_t limit, std::string& out) {
    out.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return !out.empty() && out.size() <= limit;
}

// 运行辅助进程并捕获 stdout（stderr/stdin 接 NUL，避免死锁与杂音）
bool runCapture(const std::wstring& exe, std::wstring cmdLine, std::string& out, DWORD timeoutMs) {
    out.clear();
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = nul;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::wstring mut = cmdLine;
    BOOL ok = CreateProcessW(exe.c_str(), mut.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                             &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        return false;
    }
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[2048];
            DWORD got = 0;
            DWORD want = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
            if (ReadFile(rd, buf, want, &got, nullptr) && got > 0) {
                if (out.size() < 512 * 1024) out.append(buf, got);
                continue;
            }
        }
        DWORD w = WaitForSingleObject(pi.hProcess, 20);
        if (w == WAIT_OBJECT_0) {
            // 进程退出后再把管道里剩余数据读完
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                char buf[2048];
                DWORD got = 0;
                DWORD want = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
                if (!ReadFile(rd, buf, want, &got, nullptr) || got == 0) break;
                if (out.size() < 512 * 1024) out.append(buf, got);
            }
            break;
        }
        if (GetTickCount64() - t0 > timeoutMs || gShutdown.load()) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            CloseHandle(rd);
            return false;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(rd);
    return code == 0;
}

// zip 条目路径安全检查：拒绝绝对路径、盘符/ADS（:）、反斜杠、.. 穿越
bool zipListingSafe(const std::string& list, size_t& entries) {
    entries = 0;
    size_t pos = 0;
    while (pos <= list.size()) {
        size_t nl = list.find('\n', pos);
        std::string line = list.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? list.size() + 1 : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty()) continue;
        ++entries;
        if (line[0] == '/' || line[0] == '\\') return false;
        if (line.find(':') != std::string::npos) return false;   // 盘符或 NTFS 备用数据流
        if (line.find('\\') != std::string::npos) return false;  // tar 列表统一用 '/'
        size_t s = 0;
        while (s <= line.size()) {
            size_t sl = line.find('/', s);
            std::string comp = line.substr(s, sl == std::string::npos ? std::string::npos : sl - s);
            if (comp == "..") return false;
            if (sl == std::string::npos) break;
            s = sl + 1;
        }
    }
    return entries > 0;
}

std::wstring psQuote(const std::wstring& s) {
    std::wstring r = L"'";
    for (wchar_t c : s) {
        if (c == L'\'') r += L"''";
        else r += c;
    }
    r += L"'";
    return r;
}

void lhmDownloadWorker() {
    struct FlagGuard {
        ~FlagGuard() { gDownloading.store(false); }
    } guard;
    std::wstring tools = lhmToolsDir();
    std::wstring zip = tools + L"\\lhm.zip";
    std::wstring dest = tools + L"\\LibreHardwareMonitor";
    ensureDirs(tools);
    DeleteFileW(zip.c_str());

    // 0) 优先使用离线私钥签名的官方清单（含 zip/exe 摘要与 URL），验签失败或离线时
    //    回退到内嵌的固定 v0.9.6 pin（与 H-02 一致的基线）
    LhmManifest mf;
    if (!fetchSignedLhmManifest(mf)) mf = defaultLhmManifest();

    // 1) 绝对路径 PowerShell（无 -ExecutionPolicy Bypass），脚本只负责下载到固定 zip 路径
    std::wstring psExe = sysDir() + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring script = L"$ErrorActionPreference='Stop';"
                          L"$t=Join-Path $env:LOCALAPPDATA 'Programs\\Wisland\\tools';"
                          L"New-Item -ItemType Directory -Force -Path $t | Out-Null;"
                          L"$z=Join-Path $t 'lhm.zip';"
                          L"$u=" +
                          psQuote(mf.zipUrl) +
                          L";"
                          L"try { Invoke-WebRequest -UseBasicParsing -Uri $u -OutFile $z -TimeoutSec 180 } "
                          L"catch { & (Join-Path $env:SystemRoot 'System32\\curl.exe') -L --retry 3 -o $z $u }";
    std::wstring cmd = L"\"" + psExe + L"\" -NoProfile -NonInteractive -WindowStyle Hidden -Command \"" + script +
                       L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;
    BOOL ok = CreateProcessW(psExe.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &si, &pi);
    if (ok) {
        ULONGLONG t0 = GetTickCount64();
        for (;;) {
            DWORD w = WaitForSingleObject(pi.hProcess, 500);
            if (w == WAIT_OBJECT_0) break;
            if (gShutdown.load() || GetTickCount64() - t0 > 240000) {
                TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 3000);
                break;
            }
        }
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (gShutdown.load()) {
        DeleteFileW(zip.c_str());
        return;
    }

    // 2) 校验下载包：大小 + SHA-256（来自已验签清单或内嵌固定 pin），不匹配立即删除
    std::string hex;
    if (!fileSizeEq(zip, mf.zipSize) || !sha256FileHex(zip, hex) || hex != mf.zipSha) {
        DeleteFileW(zip.c_str());
        return;
    }

    // 3) 解压前检查包内路径，再解压到固定目标目录
    std::wstring tarExe = sysDir() + L"\\tar.exe";
    std::string listing;
    std::wstring listCmd = L"\"" + tarExe + L"\" -tf \"" + zip + L"\"";
    size_t entries = 0;
    if (!runCapture(tarExe, listCmd, listing, 30000) || !zipListingSafe(listing, entries)) {
        DeleteFileW(zip.c_str());
        return;
    }
    std::wstring mutCmd = L"\"" + tarExe + L"\" -xf \"" + zip + L"\" -C \"" + dest + L"\"";
    ensureDirs(dest);
    STARTUPINFOW tsi{};
    tsi.cb = sizeof(tsi);
    tsi.dwFlags = STARTF_USESHOWWINDOW;
    tsi.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION tpi{};
    BOOL tok = CreateProcessW(tarExe.c_str(), mutCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                              nullptr, &tsi, &tpi);
    bool extracted = false;
    if (tok) {
        if (WaitForSingleObject(tpi.hProcess, 60000) == WAIT_OBJECT_0) {
            DWORD code = 1;
            GetExitCodeProcess(tpi.hProcess, &code);
            extracted = (code == 0);
        } else {
            TerminateProcess(tpi.hProcess, 1);
            WaitForSingleObject(tpi.hProcess, 3000);
        }
        CloseHandle(tpi.hProcess);
        CloseHandle(tpi.hThread);
    }
    DeleteFileW(zip.c_str());
    if (!extracted) return;

    // 4) 落盘后再次校验主程序摘要，不匹配整体清理（不留下半可信文件）
    std::wstring exe = dest + L"\\LibreHardwareMonitor.exe";
    if (sha256FileHex(exe, hex) && hex == mf.exeSha) {
        if (mf.remote) {
            // 保存本次验签通过的清单与签名，提权启动前用内嵌公钥离线复核 exe 摘要
            writeAllBytes(dest + L"\\wisland-lhm-signed.json", mf.signedJson);
            writeAllBytes(dest + L"\\wisland-lhm-signed.sig", mf.signature);
        }
        return;
    }
    std::error_code ec;
    std::filesystem::remove_all(dest, ec);
}

struct ShutdownJoiner {
    ~ShutdownJoiner() {
        gShutdown.store(true);  // 让等待中的下载线程尽快终止子进程
        if (gThread.joinable()) gThread.join();
    }
};
ShutdownJoiner& joiner() {
    static ShutdownJoiner j;
    return j;
}
}  // namespace

LhmStatus lhmGetStatus() {
    LhmStatus s;
    s.downloading = gDownloading.load();
    std::wstring exe = lhmExePath();
    s.installed = GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES;
    return s;
}

void lhmStartDownload() {
    if (gDownloading.exchange(true)) return;
    (void)joiner();
    if (gThread.joinable()) gThread.join();
    gThread = std::thread(lhmDownloadWorker);
}

bool lhmLaunch() {
    std::wstring exe = lhmExePath();
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    size_t sl = exe.find_last_of(L"\\/");
    std::wstring dir = sl == std::wstring::npos ? L"" : exe.substr(0, sl);
    // 提权（runas）前必须确认主程序仍是受信版本：
    //  1) 与内嵌固定 pin 匹配，或
    //  2) 与本机保存的、通过内嵌离线公钥验签的 LHM 清单中 exe_sha256 匹配
    std::string hex;
    if (!sha256FileHex(exe, hex)) return false;
    if (hex != toLowerAsciiHex(kLhmExeSha256)) {
        std::string body, sig;
        if (!readAllText(dir + L"\\wisland-lhm-signed.json", 65536, body) ||
            !readAllText(dir + L"\\wisland-lhm-signed.sig", 4096, sig))
            return false;
        LhmManifest mf;
        if (!parseLhmManifest(body, sig, mf) || hex != mf.exeSha) return false;
    }
    HINSTANCE h = ShellExecuteW(nullptr, L"runas", exe.c_str(), nullptr, dir.c_str(), SW_SHOWMINIMIZED);
    return (INT_PTR)h > 32;
}