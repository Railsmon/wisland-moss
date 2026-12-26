#pragma once
#include <string>

// M-01：自定义接口地址安全策略
//  - https://            → 允许并可以携带 Bearer 凭据
//  - http://+本机回环    → 允许连接（本机模型/中转），但不得携带云端 API Key
//  - http://+远程主机    → 拒绝（明文传输会泄露 Key 与内容）
//  - 其它/空/畸形         → 非法
// 省略协议头（如 api.deepseek.com）按原有兼容行为视为 https。
namespace urlpolicy {

enum class Kind {
    Https,
    LoopbackHttp,
    Insecure,
    Invalid,
};

// 返回 URL 分类；hostOut 输出小写主机名（不含端口与方括号）
Kind classify(const std::string& url, std::string* hostOut = nullptr);
Kind classifyW(const std::wstring& url, std::wstring* hostOut = nullptr);

bool isLoopbackHost(const std::string& hostLower);
// 仅 Https 允许发送 Authorization / 把 key 放进 URL 查询串
bool maySendCredentials(Kind k);
bool maySendCredentials(const std::string& url);

// 去掉尾部 '/' 与空白；缺协议头时补 "https://"
std::string normalizeBase(const std::string& base);
std::wstring normalizeBaseW(const std::wstring& base);

}  // namespace urlpolicy