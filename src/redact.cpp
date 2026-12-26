#include "redact.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "config.h"

namespace redact {
namespace {

std::mutex g_mu;
std::set<std::string> g_secrets;  // 长度>=4：任何位置出现直接替换
std::set<std::string> g_short;    // 1~3 字符：只在「密码=xxx」上下文里替换

std::wstring fromU8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string toU8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool sensitiveKey(const std::string& key) {
    std::string k = lowerAscii(key);
    std::string k2;
    for (char c : k)
        if (c != '_' && c != '-' && c != ' ') k2.push_back(c);
    // 凭据字段等值匹配（H-03）：自定义供应商把 API Key 存在裸字段名 "key" 下
    if (k2 == "key") return true;
    static const char* names[] = {"apikey", "password", "passwd", "pwd",    "secret",      "token",
                                  "authcode", "authorization", "accesstoken", "refreshtoken", "clientsecret"};
    for (const char* nm : names) {
        if (k2 == nm) return true;
        // 前缀例如 imapPassword? 只做等值或包含（排除太泛的 key）
        if (std::string(nm).size() >= 5 && k2.find(nm) != std::string::npos) return true;
    }
    return false;
}

void collect(const js::Value& v, const std::string& keyHint) {
    if (v.type == js::Value::Type::Obj) {
        for (const auto& kv : v.obj) {
            if (kv.second.type == js::Value::Type::Str && sensitiveKey(kv.first)) registerSecret(kv.second.str);
            else collect(kv.second, kv.first);
        }
    } else if (v.type == js::Value::Type::Arr) {
        for (const auto& e : v.arr) collect(e, keyHint);
    }
}

}  // namespace

void registerSecret(const std::string& value) {
    std::string s = trim(value);
    if (s.empty()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (s.size() >= 4) g_secrets.insert(s);
    else g_short.insert(s);
}

void clearSecrets() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_secrets.clear();
    g_short.clear();
}

void registerFromConfig(const Config& cfg) { collect(cfg.root, ""); }

std::string text(const std::string& in) {
    std::string s = in;
    std::vector<std::string> secrets, shorts;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        secrets.assign(g_secrets.begin(), g_secrets.end());
        shorts.assign(g_short.begin(), g_short.end());
    }
    std::sort(secrets.begin(), secrets.end(), [](const std::string& a, const std::string& b) {
        return a.size() > b.size();
    });
    for (const auto& sec : secrets) {
        if (sec.empty()) continue;
        size_t p = 0;
        while ((p = s.find(sec, p)) != std::string::npos) {
            s.replace(p, sec.size(), "***");
            p += 3;
        }
    }
    try {
        // 短凭据：只在上下文里替换
        if (!shorts.empty()) {
            std::string alts;
            std::sort(shorts.begin(), shorts.end(), [](const std::string& a, const std::string& b) {
                return a.size() > b.size();
            });
            for (const auto& x : shorts) {
                if (!alts.empty()) alts += "|";
                for (char c : x) {
                    if (std::strchr(".^$|()[]{}*+?\\", c)) alts.push_back('\\');
                    alts.push_back(c);
                }
            }
            std::regex re("((密码|口令|验证码|api[_-]?key|apikey|password|passwd|pwd|secret|token|code)"
                          "[ \\t]*[:=：][ \\t]*[\"']?)(" + alts + ")(?=[ \\t\"',;&}]|$)",
                          std::regex::icase);
            s = std::regex_replace(s, re, "$1***");
        }
        std::regex r1("\\bsk-[A-Za-z0-9_\\-]{8,}");
        s = std::regex_replace(s, r1, "sk-***");

        std::regex r2("\\bBearer[ \\t]+[^\\s\"',;]+", std::regex::icase);
        s = std::regex_replace(s, r2, "Bearer ***");

        // JSON / Authorization 字段
        std::regex r3("([\"']?(?:api[_-]?key|apiKey|password|passwd|pwd|secret|client_secret|token|"
                      "access_token|refresh_token|authorization|auth_code)[\"']?[ \\t]*[:=][ \\t]*[\"']?)"
                      "([^\"',\\s}&]+)",
                      std::regex::icase);
        s = std::regex_replace(s, r3, "$1***");

        // 裸 "key" 字段（自定义额度供应商 usage.providers[].key，H-03）：只匹配带引号的 JSON 字段名
        std::regex r3b("([\"']key[\"'][ \\t]*:[ \\t]*[\"']?)([^\"',\\s}&]+)");
        s = std::regex_replace(s, r3b, "$1***");

        // URL 查询参数
        std::regex r4("([?&](?:api[_-]?key|key|token|secret|password|passwd|pwd|code|sign|signature|sig|auth|"
                      "access_token|refresh_token)=)([^&\\s#]+)",
                      std::regex::icase);
        s = std::regex_replace(s, r4, "$1***");

        // 中文提示中的密码 / 验证码
        std::regex r5("(密码|授权码|验证码|校验码|安全码|动态码|密钥|api\\s*key)"
                      "(\\s*(?:[:：=]|为|是)\\s*)[^\\s,，。;；]+",
                      std::regex::icase);
        s = std::regex_replace(s, r5, "$1$2***");

        std::regex r6("(验证码|校验码|安全码|动态码)(\\s+)([0-9]{4,8})\\b");
        s = std::regex_replace(s, r6, "$1$2***");

        // 邮箱（原版也把邮箱整体替换）
        std::regex r7("[A-Za-z0-9._%+\\-]+@[A-Za-z0-9.\\-]+\\.[A-Za-z]{2,}");
        s = std::regex_replace(s, r7, "***@***");

        // Windows 用户目录（保留其余路径用于排查）
        std::regex r8("([A-Za-z]):\\\\Users\\\\[^\\\\\\s\"'<>|]+");
        s = std::regex_replace(s, r8, "<用户目录>");
    } catch (...) {
        // 正则异常时退化为仅做已登记凭据替换（上面已完成）
    }
    return s;
}

std::wstring wide(const std::wstring& in) {
    std::string s = text(toU8(in));
    return fromU8(s);
}

}  // namespace redact