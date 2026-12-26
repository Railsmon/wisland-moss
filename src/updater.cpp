#include "updater.h"

#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <regex>

#include "json.h"
#include "update_pubkey.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace updater {
namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string r((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
    return r;
}
std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}
// 版本标签 / 资产文件名只允许安全字符，避免路径穿越与 URL 拼接注入
bool isSafeNamePart(const std::wstring& s) {
    if (s.empty() || s.size() > 128) return false;
    if (s == L"." || s == L".." || s.find(L"..") != std::wstring::npos) return false;
    for (wchar_t c : s) {
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
                  c == L'.' || c == L'_' || c == L'-';
        if (!ok) return false;
    }
    return true;
}
std::wstring exeDir() {
    wchar_t p[MAX_PATH]{};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p;
    size_t k = s.find_last_of(L'\\');
    return k == std::wstring::npos ? L"" : s.substr(0, k);
}
std::wstring selfExe() {
    wchar_t p[MAX_PATH]{};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return p;
}

const wchar_t* kMirrors[] = {L"https://ghfast.top/", L"https://gh-proxy.com/", L"https://mirror.ghproxy.com/"};

// H-01：只有本仓库的 releases 路径才允许走第三方镜像；元数据请求一律直连官方
bool isOfficialRepoUrl(const std::wstring& url) {
    return url.rfind(L"https://github.com/Railsmon/wisland-moss/releases/", 0) == 0 ||
           url.rfind(L"https://api.github.com/repos/Railsmon/wisland-moss/", 0) == 0;
}

std::vector<std::wstring> candidates(const std::wstring& url, bool allowMirrors = false) {
    std::vector<std::wstring> out{url};
    if (allowMirrors && isOfficialRepoUrl(url)) {
        for (auto* m : kMirrors) out.push_back(std::wstring(m) + url);
    }
    std::vector<std::wstring> uniq;
    for (auto& u : out)
        if (std::find(uniq.begin(), uniq.end(), u) == uniq.end()) uniq.push_back(u);
    return uniq;
}

std::wstring userAgent() { return L"wisland-moss/" + appVersion(); }

struct UrlParts {
    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool https = false;
};
bool crack(const std::wstring& url, UrlParts& up) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return false;
    up.host = host;
    up.path = path;
    if (up.path.empty()) up.path = L"/";
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength && up.path.find(L'?') == std::wstring::npos) {
        up.path += std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    up.port = uc.nPort;
    up.https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    return true;
}

HINTERNET openSession() {
    HINTERNET h = WinHttpOpen(userAgent().c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) h = WinHttpOpen(userAgent().c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
    return h;
}

struct Resp {
    int status = 0;
    std::string body;
    std::wstring finalUrl, err;
};

bool httpGetOnce(const std::wstring& url, const std::vector<std::wstring>& headers, int timeoutMs, size_t limit,
                 Resp& out) {
    UrlParts up;
    if (!crack(url, up)) {
        out.err = L"URL 无效";
        return false;
    }
    HINTERNET sess = openSession();
    if (!sess) {
        out.err = L"网络初始化失败";
        return false;
    }
    WinHttpSetTimeouts(sess, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    HINTERNET conn = WinHttpConnect(sess, up.host.c_str(), up.port, 0);
    if (!conn) {
        WinHttpCloseHandle(sess);
        out.err = L"无法连接服务器";
        return false;
    }
    DWORD flags = up.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", up.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!req) {
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        out.err = L"无法创建请求";
        return false;
    }
    // GitHub 的 releases/download 与 latest/download 会 302 到 CDN，需允许跟随重定向
    // （仅用于 HTTPS 元数据/清单请求；下载内容另有 SHA-256 与清单签名校验）
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));
    std::wstring allHdr = L"Accept: application/vnd.github+json, application/atom+xml, text/html, */*\r\n";
    for (auto& h : headers) allHdr += h + L"\r\n";
    WinHttpAddRequestHeaders(req, allHdr.c_str(), (DWORD)allHdr.size(), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    bool ok = false;
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD st = 0, sz = sizeof(st);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st,
                            &sz, WINHTTP_NO_HEADER_INDEX);
        out.status = (int)st;
        wchar_t fu[2048]{};
        DWORD fsz = sizeof(fu);
        if (WinHttpQueryOption(req, WINHTTP_OPTION_URL, fu, &fsz)) out.finalUrl = fu;
        std::string body;
        char buf[65536];
        for (;;) {
            DWORD n = 0;
            if (!WinHttpReadData(req, buf, sizeof(buf), &n) || n == 0) break;
            size_t room = limit ? (body.size() < limit ? limit - body.size() : 0) : (size_t)-1;
            if (room == 0) break;
            body.append(buf, (std::min)((size_t)n, room));
        }
        out.body = std::move(body);
        ok = true;
    } else {
        out.err = L"请求失败 (" + std::to_wstring(GetLastError()) + L")";
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(sess);
    return ok;
}

bool httpGet(const std::wstring& url, const std::vector<std::wstring>& headers, int timeoutMs, size_t limit, Resp& out,
             std::vector<std::wstring>* errors = nullptr) {
    std::wstring lastErr;
    for (auto& c : candidates(url)) {
        Resp r;
        if (httpGetOnce(c, headers, timeoutMs, limit, r)) {
            out = std::move(r);
            return true;
        }
        lastErr = c + L": " + r.err;
        if (errors) errors->push_back(lastErr);
    }
    out.err = lastErr;
    return false;
}

std::vector<int> parseVer(const std::wstring& v) {
    std::vector<int> out;
    int cur = -1;
    for (wchar_t c : v) {
        if (c >= L'0' && c <= L'9') {
            cur = (cur < 0 ? 0 : cur) * 10 + (c - L'0');
        } else if (cur >= 0) {
            out.push_back(cur);
            cur = -1;
        }
    }
    if (cur >= 0) out.push_back(cur);
    if (out.empty()) out.push_back(0);
    return out;
}
bool isNewer(const std::wstring& latest, const std::wstring& current) {
    auto a = parseVer(latest), b = parseVer(current);
    size_t n = (std::max)(a.size(), b.size());
    a.resize(n, 0);
    b.resize(n, 0);
    return a > b;
}

UpdateInfo makeResult(const std::wstring& tag, const std::wstring& url, const std::wstring& notes = L"",
                      const std::wstring& an = L"", const std::wstring& au = L"", const std::wstring& asha = L"",
                      long long asz = 0) {
    UpdateInfo r;
    r.ok = true;
    r.current = appVersion();
    r.latest = tag.empty() ? r.current : tag;
    r.has_update = !tag.empty() && isNewer(tag, r.current);
    r.url = url.empty() ? L"https://github.com/Railsmon/wisland-moss/releases" : url;
    r.asset_name = an;
    r.asset_url = au;
    r.asset_sha256 = asha;
    r.asset_size = asz;
    r.notes = notes.empty() ? tag : notes;
    return r;
}

// “1/2 用签名解决”：不再信任 GitHub API 返回的 digest，改为下载同一 Release 下的
// wisland-moss-update.json 及其 .sig，先用内嵌离线公钥验签，再从已签名清单取资产名/大小/哈希。
bool trySignedManifest(const std::wstring& tag, int timeoutMs, SignedAsset& out) {
    if (!isSafeNamePart(tag)) return false;
    std::wstring base = L"https://github.com/Railsmon/wisland-moss/releases/download/" + tag + L"/";
    std::wstring manUrl = base + L"wisland-moss-update.json";
    std::wstring sigUrl = manUrl + L".sig";
    // 元数据请求一律直连官方（不走镜像）
    Resp man, sig;
    if (!httpGet(manUrl, {}, timeoutMs, 256000, man) || man.status != 200 || man.body.empty()) return false;
    if (!httpGet(sigUrl, {}, timeoutMs, 4096, sig) || sig.status != 200 || sig.body.empty()) return false;
    return resolveSignedUpdateAsset(man.body, sig.body, tag, out);
}

UpdateInfo checkViaApi(int timeoutMs) {
    Resp r;
    if (!httpGet(L"https://api.github.com/repos/Railsmon/wisland-moss/releases/latest", {}, timeoutMs, 0, r) ||
        r.status != 200) {
        UpdateInfo e;
        e.error = L"GitHub API: " + (r.status ? (L"HTTP " + std::to_wstring(r.status)) : r.err);
        throw e;
    }
    js::Value data = js::Value::parse(r.body);
    if (data.type != js::Value::Type::Obj) {
        UpdateInfo e;
        e.error = L"GitHub API 返回无法解析";
        throw e;
    }
    std::wstring tag, url, notes;
    if (auto* v = data.find("tag_name"); v && v->type == js::Value::Type::Str) tag = widen(v->str);
    if (tag.empty())
        if (auto* v = data.find("name"); v && v->type == js::Value::Type::Str) tag = widen(v->str);
    if (auto* v = data.find("html_url"); v && v->type == js::Value::Type::Str) url = widen(v->str);
    if (auto* v = data.find("body"); v && v->type == js::Value::Type::Str) notes = widen(v->str);
    if (tag.empty()) {
        UpdateInfo e;
        e.error = L"GitHub API 返回的数据中没有版本标签 tag_name";
        throw e;
    }
    std::wstring an, au, asha;
    long long asz = 0;
    SignedAsset sa;
    if (trySignedManifest(tag, timeoutMs, sa)) {
        an = sa.name;
        au = sa.url;
        asha = sa.sha256;
        asz = sa.size;
    }
    // 无签名清单 / 验签失败 / 清单与版本不匹配时不提供自动下载，界面退回“打开发布页手动下载”
    return makeResult(tag, url, notes, an, au, asha, asz);
}

UpdateInfo checkViaAtom(int timeoutMs) {
    Resp r;
    if (!httpGet(L"https://github.com/Railsmon/wisland-moss/releases.atom", {}, timeoutMs, 256000, r) ||
        r.status != 200) {
        return UpdateInfo{};
    }
    std::regex re("/releases/tag/([^<\"'/?#]+)");
    std::smatch m;
    if (std::regex_search(r.body, m, re)) {
        std::wstring tag = widen(m[1].str());
        return makeResult(tag, L"https://github.com/Railsmon/wisland-moss/releases/tag/" + tag, tag);
    }
    return UpdateInfo{};
}

UpdateInfo checkViaHtml(int timeoutMs) {
    Resp r;
    if (!httpGet(L"https://github.com/Railsmon/wisland-moss/releases/latest", {}, timeoutMs, 512000, r) ||
        r.status != 200) {
        return UpdateInfo{};
    }
    std::regex re("/releases/tag/([^/?#\"'>\\s]+)");
    std::smatch m;
    std::wstring tag;
    std::string fu8 = narrow(r.finalUrl);
    if (std::regex_search(fu8, m, re)) tag = widen(m[1].str());
    if (tag.empty() && std::regex_search(r.body, m, re)) tag = widen(m[1].str());
    if (tag.empty()) return UpdateInfo{};
    std::string t8 = narrow(tag);
    std::wstring an, au;
    std::regex are("/releases/download/" + t8 + "/([^\"/?#]+(\\.exe|\\.zip))", std::regex::icase);
    std::smatch am;
    if (std::regex_search(r.body, am, are)) {
        an = widen(am[1].str());
        std::string href = am[0].str();
        au = L"https://github.com" + widen(href);
    }
    return makeResult(tag, L"https://github.com/Railsmon/wisland-moss/releases/tag/" + tag, tag, an, au);
}

bool copyFileRetry(const std::wstring& s, const std::wstring& d) {
    for (int i = 0; i < 3; ++i) {
        if (CopyFileW(s.c_str(), d.c_str(), FALSE)) return true;
        Sleep(250 * (i + 1));
    }
    return false;
}

void copyTree(const std::wstring& src, const std::wstring& dest, int depth, int& copied, int& failed) {
    WIN32_FIND_DATAW fd{};
    std::wstring pat = src + L"\\*";
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring name = fd.cFileName;
        std::wstring ln = lowerW(name);
        std::wstring s = src + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth == 0 && (ln == L"data" || ln == L"models")) continue;
            std::wstring d = dest + L"\\" + name;
            CreateDirectoryW(d.c_str(), nullptr);
            copyTree(s, d, depth + 1, copied, failed);
            continue;
        }
        if (ln == L"config.json" || ln == L"unins000.dat" || ln == L"unins000.exe" || ln == L"uninstall.exe") continue;
        if (ln.size() > 4 && (ln.compare(ln.size() - 4, 4, L".log") == 0 || ln.compare(ln.size() - 4, 4, L".lnk") == 0))
            continue;
        std::string ex = ln.size() > 4 ? narrow(ln.substr(ln.size() - 4)) : "";
        if (ex == ".log" || ex == ".lnk") continue;
        std::wstring d = dest + L"\\" + name;
        if (copyFileRetry(s, d))
            ++copied;
        else
            ++failed;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void relaunch(const std::wstring& exe) {
    if (exe.empty()) return;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\"";
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

}  // namespace

std::wstring appVersion() {
    std::wstring p = exeDir() + L"\\version.txt";
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") == 0 && f) {
        char buf[64]{};
        size_t n = fread(buf, 1, 63, f);
        fclose(f);
        std::string s(buf, n);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        bool ok = !s.empty();
        for (char c : s)
            if (!((c >= '0' && c <= '9') || c == '.')) ok = false;
        if (ok) return widen(s);
    }
    return L"0.5.10";
}

namespace {
std::atomic<bool> gBgCancel{false};

UpdateInfo checkUpdateImpl(int timeoutMs, bool cancellable) {
    UpdateInfo apiErr;
    auto cancelled = [&]() { return cancellable && gBgCancel.load(); };
    if (cancelled()) {
        UpdateInfo e;
        e.ok = false;
        e.current = appVersion();
        e.error = L"已取消";
        return e;
    }
    try {
        return checkViaApi(timeoutMs);
    } catch (UpdateInfo& e) {
        apiErr = e;
    }
    if (cancelled()) {
        UpdateInfo e;
        e.ok = false;
        e.current = appVersion();
        e.error = L"已取消";
        return e;
    }
    UpdateInfo r = checkViaAtom(timeoutMs);
    if (r.ok) return r;
    if (cancelled()) {
        UpdateInfo e;
        e.ok = false;
        e.current = appVersion();
        e.error = L"已取消";
        return e;
    }
    r = checkViaHtml(timeoutMs);
    if (r.ok) return r;
    UpdateInfo e;
    e.ok = false;
    e.current = appVersion();
    e.url = L"https://github.com/Railsmon/wisland-moss/releases";
    e.error = L"更新检测失败。" + apiErr.error;
    return e;
}
}  // namespace

UpdateInfo checkUpdate() { return checkUpdateImpl(8000, false); }

UpdateInfo checkUpdateBackground() { return checkUpdateImpl(2500, true); }

void cancelBackgroundChecks() { gBgCancel.store(true); }

void resetBackgroundChecks() { gBgCancel.store(false); }

std::wstring sha256File(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return L"";
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hh = nullptr;
    std::wstring hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD len = 0, got = 0;
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&len, sizeof(len), &got, 0);
        if (len > 0 && BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0) == 0) {
            std::vector<unsigned char> buf(1 << 20);
            size_t n;
            while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) BCryptHashData(hh, buf.data(), (ULONG)n, 0);
            std::vector<unsigned char> digest(len);
            if (BCryptFinishHash(hh, digest.data(), len, 0) == 0) {
                static const wchar_t* kHex = L"0123456789abcdef";
                for (auto b : digest) {
                    hex.push_back(kHex[b >> 4]);
                    hex.push_back(kHex[b & 0xF]);
                }
            }
            BCryptDestroyHash(hh);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    fclose(f);
    return hex;
}

bool isHexSha256(const std::wstring& s) {
    if (s.size() != 64) return false;
    for (wchar_t c : s) {
        bool ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
        if (!ok) return false;
    }
    return true;
}

std::wstring normalizeSha256(const std::wstring& raw) {
    std::wstring want = lowerW(raw);
    auto trim = [](std::wstring& s) {
        while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
        while (!s.empty() && iswspace(s.back())) s.pop_back();
    };
    trim(want);
    if (want.rfind(L"sha256:", 0) == 0) want = want.substr(7);
    trim(want);
    return isHexSha256(want) ? want : L"";
}

bool isTrustedAssetUrl(const std::wstring& url) {
    static const std::wstring kPrefix = L"https://github.com/Railsmon/wisland-moss/releases/download/";
    if (url.rfind(kPrefix, 0) != 0 || url.size() <= kPrefix.size()) return false;
    // 不允许路径穿越、反斜杠、空白、@、百分号编码的路径混淆
    for (wchar_t c : url) {
        if (c == L'\\' || c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'@' || c == L'%') return false;
    }
    if (url.find(L"..") != std::wstring::npos) return false;
    const std::wstring rest = url.substr(kPrefix.size());
    size_t slash = rest.find(L'/');
    if (slash == std::wstring::npos || slash == 0 || slash + 1 >= rest.size()) return false;
    // 仅允许 https://github.com/<官方仓库>/releases/download/<tag>/<file>
    return rest.find(L'/') == rest.rfind(L'/');
}

namespace {
bool hexDecodeBytes(const std::string& s, std::vector<unsigned char>& out) {
    out.clear();
    if (s.size() % 2 != 0) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); i += 2) {
        int a = nib(s[i]), b = nib(s[i + 1]);
        if (a < 0 || b < 0) return false;
        out.push_back((unsigned char)((a << 4) | b));
    }
    return true;
}
std::wstring stripTagV(std::wstring v) {
    if (!v.empty() && (v[0] == L'v' || v[0] == L'V')) v = v.substr(1);
    return lowerW(v);
}
}  // namespace

bool verifyManifestSignature(const std::string& manifestBytes, const std::string& sigHexRaw) {
    std::string sigHex = sigHexRaw;
    while (!sigHex.empty() && (sigHex.back() == '\n' || sigHex.back() == '\r' || sigHex.back() == ' ' ||
                               sigHex.back() == '\t'))
        sigHex.pop_back();
    size_t start = 0;
    while (start < sigHex.size() && (sigHex[start] == ' ' || sigHex[start] == '\t' || sigHex[start] == '\r' ||
                                     sigHex[start] == '\n'))
        ++start;
    sigHex = sigHex.substr(start);
    std::vector<unsigned char> sig;
    if (!hexDecodeBytes(sigHex, sig) || sig.size() != 64) return false;  // ECDSA P-256: r||s = 64 字节
    if (manifestBytes.empty() || manifestBytes.size() > 1024 * 1024) return false;

    unsigned char hash[32]{};
    BCRYPT_ALG_HANDLE halg = nullptr;
    BCRYPT_HASH_HANDLE hh = nullptr;
    bool hashed = false;
    if (BCryptOpenAlgorithmProvider(&halg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(halg, &hh, nullptr, 0, nullptr, 0, 0) == 0) {
            if (BCryptHashData(hh, (PUCHAR)manifestBytes.data(), (ULONG)manifestBytes.size(), 0) == 0 &&
                BCryptFinishHash(hh, hash, sizeof(hash), 0) == 0)
                hashed = true;
            BCryptDestroyHash(hh);
        }
        BCryptCloseAlgorithmProvider(halg, 0);
    }
    if (!hashed) return false;

    BCRYPT_ALG_HANDLE ealg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&ealg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptImportKeyPair(ealg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key,
                                const_cast<PUCHAR>(update_sign::kPublicKeyBlob), update_sign::kPublicKeyBlobLen,
                                0) == 0) {
            ok = BCryptVerifySignature(key, nullptr, hash, sizeof(hash), sig.data(), (ULONG)sig.size(), 0) == 0;
            BCryptDestroyKey(key);
        }
        BCryptCloseAlgorithmProvider(ealg, 0);
    }
    return ok;
}

bool resolveSignedUpdateAsset(const std::string& manifestBytes, const std::string& sigHex,
                              const std::wstring& tag, SignedAsset& out) {
    out = SignedAsset{};
    if (!isSafeNamePart(tag)) return false;
    if (!verifyManifestSignature(manifestBytes, sigHex)) return false;
    js::Value v = js::Value::parse(manifestBytes);
    if (v.type != js::Value::Type::Obj) return false;
    const js::Value* schema = v.find("schema");
    const js::Value* kind = v.find("kind");
    const js::Value* ver = v.find("version");
    const js::Value* assets = v.find("assets");
    if (!schema || schema->type != js::Value::Type::Num || (int)schema->num != 1) return false;
    if (!kind || kind->type != js::Value::Type::Str || kind->str != "update") return false;
    if (!ver || ver->type != js::Value::Type::Str) return false;
    if (stripTagV(widen(ver->str)) != stripTagV(tag)) return false;
    if (!assets || assets->type != js::Value::Type::Arr) return false;

    static const std::wstring kPrefix = L"https://github.com/Railsmon/wisland-moss/releases/download/";
    const wchar_t* exts[] = {L".exe", L".zip"};
    for (auto* ext : exts) {
        for (const auto& a : assets->arr) {
            if (a.type != js::Value::Type::Obj) continue;
            const js::Value* nm = a.find("name");
            const js::Value* sh = a.find("sha256");
            const js::Value* sz = a.find("size");
            if (!nm || nm->type != js::Value::Type::Str || !sh || sh->type != js::Value::Type::Str) continue;
            if (!sz || sz->type != js::Value::Type::Num) continue;
            std::wstring wname = widen(nm->str);
            if (!isSafeNamePart(wname)) continue;
            std::wstring ln = lowerW(wname);
            if (ln.size() < 4 || ln.compare(ln.size() - 4, 4, ext) != 0) continue;
            std::wstring normSha = normalizeSha256(widen(sh->str));
            if (!isHexSha256(normSha)) continue;
            double szd = sz->num;
            if (!(szd >= 1.0 && szd <= 1024.0 * 1024.0 * 1024.0)) continue;
            long long asz = (long long)szd;
            std::wstring assetUrl = kPrefix + tag + L"/" + wname;
            if (!isTrustedAssetUrl(assetUrl)) continue;
            out.name = wname;
            out.url = assetUrl;
            out.sha256 = normSha;
            out.size = asz;
            return true;
        }
    }
    return false;
}

bool verifySha256(const std::wstring& path, const std::wstring& expected) {
    // H-01：fail-closed —— 空摘要 / 格式非法 / 长度不对一律视为校验失败
    std::wstring want = normalizeSha256(expected);
    if (want.empty()) return false;
    return sha256File(path) == want;
}

std::wstring userDownloadDir() {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p)) && p) {
        out = p;
        CoTaskMemFree(p);
    }
    if (out.empty()) {
        wchar_t prof[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) out = std::wstring(prof) + L"\\Downloads";
    }
    return out;
}

// ---------------- Download ----------------
Download::~Download() { join(); }
void Download::join() {
    if (th_.joinable()) th_.join();
}
void Download::start(const std::wstring& url, const std::wstring& dest, const std::wstring& sha, long long size) {
    join();
    cancel_.store(false);
    result.store(0);
    received.store(0);
    total.store(size > 0 ? size : 0);
    speed.store(0);
    { std::lock_guard<std::mutex> lk(mx); finalPath.clear(); error.clear(); }
    th_ = std::thread([this, url, dest, sha, size] { run(url, dest, sha, size); });
}

bool Download::fetch(const std::wstring& url, const std::wstring& temp) {
    // 已有半截文件则从断点续传
    long long have = 0;
    {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW(temp.c_str(), GetFileExInfoStandard, &fa)) have = ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    }
    UrlParts up;
    if (!crack(url, up)) return false;
    HINTERNET sess = openSession();
    if (!sess) return false;
    WinHttpSetTimeouts(sess, 30000, 30000, 30000, 30000);
    HINTERNET conn = WinHttpConnect(sess, up.host.c_str(), up.port, 0);
    if (!conn) {
        WinHttpCloseHandle(sess);
        return false;
    }
    auto openReq = [&](long long rangeFrom) -> HINTERNET {
        HINTERNET req = WinHttpOpenRequest(conn, L"GET", up.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, up.https ? WINHTTP_FLAG_SECURE : 0);
        if (!req) return nullptr;
        std::wstring hdr = L"Accept: */*\r\n";
        if (rangeFrom > 0) hdr += L"Range: bytes=" + std::to_wstring(rangeFrom) + L"-\r\n";
        WinHttpAddRequestHeaders(req, hdr.c_str(), (DWORD)hdr.size(), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req, nullptr)) {
            WinHttpCloseHandle(req);
            return nullptr;
        }
        return req;
    };
    HINTERNET req = openReq(have);
    if (!req && have > 0) {
        // 续传请求失败：丢掉旧半截从头来
        DeleteFileW(temp.c_str());
        have = 0;
        req = openReq(0);
    }
    if (!req) {
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        return false;
    }
    DWORD st = 0, sz = sizeof(st);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz,
                        WINHTTP_NO_HEADER_INDEX);
    if (st != 200 && st != 206) {
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        return false;
    }
    if (have > 0 && st != 206) {
        // 服务器不认 Range：丢掉旧半截，从头下载
        WinHttpCloseHandle(req);
        DeleteFileW(temp.c_str());
        have = 0;
        req = openReq(0);
        if (!req) {
            WinHttpCloseHandle(conn);
            WinHttpCloseHandle(sess);
            return false;
        }
    }
    long long clen = 0;
    {
        wchar_t lb[64]{};
        DWORD lsz = sizeof(lb);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lb, &lsz,
                                WINHTTP_NO_HEADER_INDEX)) {
            clen = _wtoi64(lb);
        }
    }
    if (clen > 0) total.store(have + clen);
    received.store(have);
    FILE* f = nullptr;
    if (_wfopen_s(&f, temp.c_str(), have > 0 ? L"ab" : L"wb") != 0 || !f) {
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        return false;
    }
    ULONGLONG t0 = GetTickCount64();
    long long startBytes = have;
    bool netFail = false;
    std::vector<char> buf(256 * 1024);
    for (;;) {
        if (cancel_.load()) break;
        DWORD n = 0;
        if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &n)) {
            netFail = true;
            break;
        }
        if (n == 0) break;
        fwrite(buf.data(), 1, n, f);
        long long r = received.load() + (long long)n;
        received.store(r);
        ULONGLONG el = GetTickCount64() - t0;
        if (el > 250) speed.store((double)(r - startBytes) * 1000.0 / (double)el);
    }
    fclose(f);
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(sess);
    if (cancel_.load()) return false;
    long long tot = total.load();
    if (netFail || (tot > 0 && received.load() < tot)) return false;  // 保留半截文件供续传
    return true;
}

void Download::run(std::wstring url, std::wstring dest, std::wstring sha, long long size) {
    // 确保目标目录存在
    size_t pos = 0;
    while ((pos = dest.find(L'\\', pos + 1)) != std::wstring::npos) {
        std::wstring d = dest.substr(0, pos);
        if (d.size() > 2) CreateDirectoryW(d.c_str(), nullptr);
    }
    // H-01：元数据可信性只在官方元数据环节建立；没有合法摘要/大小/官方地址就拒绝下载
    std::wstring normSha = normalizeSha256(sha);
    if (!isHexSha256(normSha) || size <= 0 || size > 1024LL * 1024 * 1024 || !isTrustedAssetUrl(url)) {
        {
            std::lock_guard<std::mutex> lk(mx);
            error = L"更新包缺少可信校验信息（官方 SHA-256/大小）或下载地址不受信任，已拒绝下载";
        }
        result.store(3);
        return;
    }
    sha = normSha;
    std::wstring temp = dest + L".download";
    std::wstring errs;
    // 镜像只用于下载“已由官方元数据给出摘要”的字节，落盘前仍用本地保存的摘要验证
    for (auto& cand : candidates(url, true)) {
        bool done = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (cancel_.load()) {
                result.store(2);
                return;
            }
            if (fetch(cand, temp)) {
                done = true;
                break;
            }
            if (cancel_.load()) {
                result.store(2);
                return;
            }
            errs += cand + L" 第 " + std::to_wstring(attempt + 1) + L" 次失败；";
            Sleep(400 * (attempt + 1));
        }
        if (!done) continue;
        long long got = 0;
        {
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            if (GetFileAttributesExW(temp.c_str(), GetFileExInfoStandard, &fa)) got = ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        }
        if (got != size) {  // H-01：大小必填，必须严格相等
            errs += L"大小不符；";
            DeleteFileW(temp.c_str());
            received.store(0);
            continue;
        }
        if (!verifySha256(temp, sha)) {
            errs += L"SHA256 校验失败；";
            DeleteFileW(temp.c_str());
            received.store(0);
            continue;
        }
        if (!MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            errs += L"无法写入目标文件；";
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(mx);
            finalPath = dest;
        }
        received.store(got);
        if (total.load() <= 0) total.store(got);
        speed.store(0);
        result.store(1);
        return;
    }
    std::lock_guard<std::mutex> lk(mx);
    error = L"所有下载线路均失败：" + errs;
    result.store(3);
}

// ---------------- zip / 安装接管 ----------------
std::wstring extractZip(const std::wstring& zipPath, std::wstring& err) {
    std::wstring dir = zipPath;
    size_t dot = dir.find_last_of(L'.');
    if (dot != std::wstring::npos) dir = dir.substr(0, dot);
    CreateDirectoryW(dir.c_str(), nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    wchar_t sysTar[MAX_PATH]{};
    GetSystemDirectoryW(sysTar, MAX_PATH);
    std::wstring tarExe = std::wstring(sysTar) + L"\\tar.exe";
    std::wstring full = L"\"" + tarExe + L"\" -xf \"" + zipPath + L"\" -C \"" + dir + L"\"";
    if (!CreateProcessW(tarExe.c_str(), full.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        err = L"无法启动解压程序";
        return L"";
    }
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        err = L"解压超时";
        return L"";
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (code != 0) {
        err = L"解压失败 (tar 退出码 " + std::to_wstring(code) + L")";
        return L"";
    }
    return dir;
}

std::wstring findInstaller(const std::wstring& folder) {
    std::vector<std::wstring> all;
    std::wstring preferred;
    std::vector<std::wstring> stack{folder};
    while (!stack.empty()) {
        std::wstring cur = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((cur + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring p = cur + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                stack.push_back(p);
                continue;
            }
            std::wstring ln = lowerW(fd.cFileName);
            if (ln.size() < 4 || ln.substr(ln.size() - 4) != L".exe") continue;
            if (ln.rfind(L"unins", 0) == 0) continue;
            all.push_back(p);
            if (preferred.empty() && (ln.find(L"setup") != std::wstring::npos || ln.find(L"install") != std::wstring::npos ||
                                      ln.find(L"安装") != std::wstring::npos))
                preferred = p;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return preferred.empty() ? (all.empty() ? L"" : all[0]) : preferred;
}

std::wstring findAppRoot(const std::wstring& folder) {
    auto has = [](const std::wstring& d, const wchar_t* f) {
        DWORD a = GetFileAttributesW((d + L"\\" + f).c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    };
    auto isAppDir = [&](const std::wstring& d) {
        return has(d, L"WislandCpp.exe") || has(d, L"灵动moss.exe") || has(d, L"run.pyw") ||
               has(d, L"runtime\\灵动moss.exe") || has(d, L"runtime\\WislandCpp.exe");
    };
    auto appDir = [&](const std::wstring& d) -> std::wstring {
        // 安装版绿色包的目录结构是 runtime\\灵动moss.exe，返回 runtime 作为覆盖源根目录
        if (has(d, L"WislandCpp.exe") || has(d, L"灵动moss.exe") || has(d, L"run.pyw")) return d;
        if (has(d, L"runtime\\灵动moss.exe")) return d + L"\\runtime";
        if (has(d, L"runtime\\WislandCpp.exe")) return d + L"\\runtime";
        return L"";
    };
    if (std::wstring r = appDir(folder); !r.empty()) return r;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::wstring out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring sub = folder + L"\\" + fd.cFileName;
        if (!isAppDir(sub)) continue;
        out = appDir(sub);
        if (!out.empty()) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

std::wstring defaultRestartExe(const std::wstring& dest) {
    auto has = [](const std::wstring& p) {
        DWORD a = GetFileAttributesW(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    };
    if (has(dest + L"\\灵动moss.exe")) return dest + L"\\灵动moss.exe";
    if (has(dest + L"\\WislandCpp.exe")) return dest + L"\\WislandCpp.exe";
    return dest + L"\\灵动moss.exe";
}

bool launchApplyAfterExit(const std::wstring& mode, const std::wstring& src, const std::wstring& destDir,
                          const std::wstring& restartExe) {
    // 覆盖升级进程不能直接运行安装目录里的灵动moss.exe，否则覆盖自身 exe 时会被文件锁占用；
    // 先复制到临时目录再启动独立升级进程，这样 dest 下的 exe 可以正常替换。
    std::wstring exe = selfExe();
    std::wstring upd = exe;
    wchar_t tmpDir[MAX_PATH]{};
    DWORD tn = GetTempPathW(MAX_PATH, tmpDir);
    if (tn > 0 && tn < MAX_PATH) {
        wchar_t tmpExe[MAX_PATH]{};
        swprintf_s(tmpExe, L"%sWislandUpdate_%lu.exe", tmpDir, (unsigned long)GetCurrentProcessId());
        if (CopyFileW(exe.c_str(), tmpExe, FALSE)) upd = tmpExe;
    }
    wchar_t cmd[2048];
    swprintf_s(cmd, L"\"%s\" --apply-update %s %lu \"%s\" \"%s\" \"%s\"", upd.c_str(), mode.c_str(),
               (unsigned long)GetCurrentProcessId(), src.c_str(), destDir.c_str(), restartExe.c_str());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(upd.c_str(), cmd, nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr,
                        nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

int runApplyUpdate(const std::vector<std::wstring>& args) {
    // args: mode pid src dest restartExe
    if (args.size() < 5) return 2;
    std::wstring mode = args[0];
    DWORD pid = (DWORD)_wtoi(args[1].c_str());
    std::wstring src = args[2], dest = args[3], restartExe = args[4];
    // 等主进程退出（最长 90s）
    if (pid) {
        HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (hp) {
            WaitForSingleObject(hp, 90000);
            CloseHandle(hp);
        }
    }
    Sleep(800);  // 等文件句柄、热键、互斥体真正释放
    auto log = [&](const std::wstring& msg) {
        std::wstring dir = dest + L"\\data";
        CreateDirectoryW(dir.c_str(), nullptr);
        FILE* f = nullptr;
        if (_wfopen_s(&f, (dir + L"\\update.log").c_str(), L"a, ccs=UTF-8") == 0 && f) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            fwprintf(f, L"%04d-%02d-%02d %02d:%02d:%02d %s\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                     msg.c_str());
            fclose(f);
        }
    };
    if (mode == L"zip") {
        int copied = 0, failed = 0;
        copyTree(src, dest, 0, copied, failed);
        log(L"[update] 覆盖完成：" + std::to_wstring(copied) + L" 个文件，失败 " + std::to_wstring(failed) + L" 个");
        // 清理解压临时目录（升级包本身留在 Downloads）
        SHFILEOPSTRUCTW op{};
        std::wstring s2 = src;
        s2.push_back(L'\0');
        s2.push_back(L'\0');
        op.wFunc = FO_DELETE;
        op.pFrom = s2.c_str();
        op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
        SHFileOperationW(&op);
        relaunch(restartExe.empty() ? defaultRestartExe(dest) : restartExe);
        return 0;
    }
    // exe 模式：交给安装器自己处理（支持关闭占用并重启）
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = src.c_str();
    sei.lpParameters = L"/CLOSEAPPLICATIONS /RESTARTAPPLICATIONS";
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 300000);
        CloseHandle(sei.hProcess);
    } else {
        log(L"[update] 启动安装器失败");
    }
    Sleep(600);
    relaunch(restartExe);
    return 0;
}

}  // namespace updater