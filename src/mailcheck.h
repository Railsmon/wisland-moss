#pragma once
#include <atomic>
#include <set>
#include <string>
#include <utility>
#include <vector>

// IMAP 邮件检查（对齐原版 services/mailcheck.py）：
//  - 账户来自 config.json -> mail.imap（首次可从 Thunderbird prefs.js 自动补全）
//  - 只读检查收件箱未读（EXAMINE + UID SEARCH UNSEEN），只取最近 5 封未读的主题/正文提取 4~8 位验证码
//  - TLS 走 Windows 自带 Schannel（TLS 1.2+），不依赖第三方库
struct ImapAccount {
    std::string host;
    std::string user;
    std::string password;
    int port = 993;
};

struct ImapCheckResult {
    bool ok = false;
    std::set<std::string> unseen;
    std::vector<std::pair<std::string, std::string>> codes;  // (验证码, 主题)
    std::string error;
};

// 从 Thunderbird 的 profiles.ini + prefs.js 读取 IMAP 账户（不含密码）
std::vector<ImapAccount> thunderbirdAccounts();
bool thunderbirdRunning();

// 一次 TLS 连接内完成：登录 -> (可选 ID) -> EXAMINE INBOX -> UID SEARCH UNSEEN -> 最近 5 封未读提取验证码
// timeoutSec 为整个账户检查的总预算（连接+TLS握手+所有IMAP命令）；cancel 非空时在每次 socket 等待（<=100ms 粒度）检查取消。
// 注意：getaddrinfo DNS 解析由系统解析器执行，无法被本函数的取消标志中断；调用方需保证关键数据已在等待前落盘。
ImapCheckResult imapCheckAccount(const ImapAccount& a, int timeoutSec = 8,
                                 const std::atomic<bool>* cancel = nullptr);

// 验证码提取与 MIME 头部解码（供测试/复用）
std::string extractMailCode(const std::string& text);
std::string decodeMimeHeader(const std::string& s);