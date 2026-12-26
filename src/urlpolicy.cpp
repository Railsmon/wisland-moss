#include "urlpolicy.h"

#include <windows.h>

#include <cctype>

namespace urlpolicy {
namespace {

std::string trimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    auto ws = [](unsigned char c) { return c <= ' '; };
    while (a < b && ws((unsigned char)s[a])) ++a;
    while (b > a && ws((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string r((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
    return r;
}

std::string extractHost(const std::string& rest) {
    size_t end = rest.find_first_of("/?#");
    std::string hp = end == std::string::npos ? rest : rest.substr(0, end);
    size_t at = hp.rfind('@');  // 去掉 userinfo
    if (at != std::string::npos) hp = hp.substr(at + 1);
    if (hp.empty()) return "";
    if (hp.front() == '[') {
        size_t rb = hp.find(']');
        if (rb == std::string::npos) return "";
        return lowerAscii(hp.substr(1, rb - 1));
    }
    size_t colon = hp.rfind(':');
    if (colon != std::string::npos) hp = hp.substr(0, colon);
    return lowerAscii(hp);
}

}  // namespace

bool isLoopbackHost(const std::string& hostLower) {
    if (hostLower.empty()) return false;
    if (hostLower == "localhost" || hostLower == "::1") return true;
    if (hostLower.rfind("127.", 0) == 0) return true;
    return false;
}

Kind classify(const std::string& rawUrl, std::string* hostOut) {
    std::string url = trimAscii(rawUrl);
    if (hostOut) hostOut->clear();
    if (url.empty()) return Kind::Invalid;
    std::string scheme = "https";
    std::string rest = url;
    size_t p = url.find("://");
    if (p != std::string::npos) {
        scheme = lowerAscii(url.substr(0, p));
        rest = url.substr(p + 3);
    } else if (url.rfind("//", 0) == 0) {
        rest = url.substr(2);
    }
    std::string host = extractHost(rest);
    if (host.empty()) return Kind::Invalid;
    if (hostOut) *hostOut = host;
    if (scheme == "https") return Kind::Https;
    if (scheme == "http") return isLoopbackHost(host) ? Kind::LoopbackHttp : Kind::Insecure;
    return Kind::Invalid;
}

Kind classifyW(const std::wstring& url, std::wstring* hostOut) {
    std::string host;
    Kind k = classify(narrow(url), hostOut ? &host : nullptr);
    if (hostOut) *hostOut = widen(host);
    return k;
}

bool maySendCredentials(Kind k) { return k == Kind::Https; }

bool maySendCredentials(const std::string& url) { return classify(url) == Kind::Https; }

std::string normalizeBase(const std::string& raw) {
    std::string s = trimAscii(raw);
    while (!s.empty() && s.back() == '/') s.pop_back();
    if (s.empty()) return s;
    if (s.find("://") == std::string::npos) s = "https://" + s;
    return s;
}

std::wstring normalizeBaseW(const std::wstring& raw) { return widen(normalizeBase(narrow(raw))); }

}  // namespace urlpolicy