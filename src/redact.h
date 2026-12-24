#pragma once
#include <string>

struct Config;

// 日志脱敏（对齐原版 core/redact.py）：拦截 API Key、密码、验证码、令牌、邮箱和本机用户目录
namespace redact {

void registerSecret(const std::string& value);
void clearSecrets();
void registerFromConfig(const Config& cfg);

std::string text(const std::string& in);
std::wstring wide(const std::wstring& in);

}  // namespace redact