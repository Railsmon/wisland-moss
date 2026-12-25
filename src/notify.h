#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct Config;
namespace js {
struct Value;
}

struct NotifyEntry {
    std::wstring kind;    // qq / wechat / mail
    std::wstring name;    // QQ / 微信 / 邮件 ...
    std::wstring sender;  // toast 第一行（QQ/微信），邮件为空
    std::wstring launch;  // toast launch 深链（QQ ntqq-notification:// 等）
    std::wstring source;  // toast / flash / file / imap
    std::wstring eventId;
    std::wstring code;    // 邮件验证码（识别到时填充，供历史列表点击复制）
    double time = 0.0;
    int count = 1;
};

struct NotifyCounts {
    int qq = 0, wechat = 0, mail = 0;
    int total() const { return qq + wechat + mail; }
    bool operator==(const NotifyCounts& o) const {
        return qq == o.qq && wechat == o.wechat && mail == o.mail;
    }
    bool operator!=(const NotifyCounts& o) const { return !(*this == o); }
};

// 验证码事件（IMAP 检查发现新邮件里的验证码时产生，由 UI 线程弹活动提示并按设置复制）
struct VerifyEvent {
    std::wstring code;
    std::wstring subject;
};

// 托盘子菜单「唤醒应用窗口」用的可见窗口信息（对齐原版 WindowsIntegration.list_windows）
struct TrayAppWindow {
    HWND hwnd = nullptr;
    std::wstring title;
    std::wstring exe;  // 小写 exe 文件名
};
std::vector<TrayAppWindow> listTrayAppWindows();
bool activateTrayAppWindow(HWND hwnd);
bool trayProcessRunning(const std::wstring& exe);
bool restoreTrayRunningApp(const std::wstring& exe, Config* cfg);

// 消息提醒服务（对齐原版 services/notify.py）：
//  A. 轮询 Windows 通知数据库 wpndatabase.db（只读，走系统自带 winsqlite3.dll），新 toast 按 PrimaryId 映射
//  B. 收起态灵动岛收到 HSHELL_FLASH 时按进程名映射（8 秒内同类去重）
//  C. Thunderbird 本地 INBOX mbox 文件变大兜底（20 秒一次）
// 隐私：不对外暴露消息正文；邮件不带发件人；QQ/微信只可选带 toast 第一行（会话名/发件人）。
class NotifyService {
public:
    ~NotifyService() { stop(); }
    void start(Config* cfg);
    // 两段式停止：beginShutdown 立即通知通知轮询与 IMAP 线程取消（不阻塞）；stop 再 join 两个线程（幂等）
    void beginShutdown();
    void stop();

    void setFocusChecker(std::function<bool()> fn) { focusChecker_ = std::move(fn); }

    void onFlash(HWND hwnd);  // UI 线程（ShellHook HSHELL_FLASH）
    void open(const std::wstring& kind);
    void inject(const std::wstring& kind, const std::wstring& name, const std::wstring& sender,
                const std::wstring& source = L"toast");

    std::vector<NotifyEntry> history();
    NotifyCounts counts();
    bool popEvent(NotifyEntry& out);

    void clearAll();
    void clearKind(const std::wstring& kind);
    void clearHistory();
    bool popVerify(VerifyEvent& out);

    // 诊断用：IMAP 邮箱检查线程状态
    std::wstring mailSummary();

private:
    void run();
    void runMail();
    void pollDb();
    void scanMailMaster();  // 邮箱大师本地收件箱兜底（自绘通知不进 Windows 通知库）
    bool scanMail();  // 返回是否有“新邮件”事件触发
    bool dndActive(const js::Value* root, double now) const;
    void emit(const NotifyEntry& in);

    Config* cfg_ = nullptr;
    std::thread th_;
    std::atomic<bool> running_{false};
    std::mutex wakeMx_;
    std::condition_variable wakeCv_;

    std::mutex mx_;
    std::vector<NotifyEntry> history_;  // 最新在前，最多 50
    std::deque<NotifyEntry> events_;    // 等待 UI 弹出的新通知活动
    NotifyCounts counts_;
    std::map<std::wstring, double> lastByKind_;
    std::map<std::wstring, std::pair<HWND, double>> lastHwnd_;
    std::map<std::wstring, std::pair<std::wstring, double>> lastLaunch_;
    std::wstring pendingUri_;
    double lastMailToast_ = 0.0;

    // 以下仅后台线程访问
    bool baseline_ = false;
    long long maxId_ = 0;
    long long maxTs_ = 0;
    bool mailInit_ = false;
    std::map<std::wstring, long long> inboxSizes_;
    long long lastMailScanMs_ = 0;
    long long lastMailMasterMs_ = 0;
    long long lastMailMasterDiscoverMs_ = 0;
    std::map<std::wstring, long long> mailMasterMaxId_;  // mail.db 路径 -> 已处理的最大 LocalId
    std::vector<std::wstring> mailMasterDbs_;             // 缓存各账户 mail.db 路径
    std::map<std::wstring, std::set<std::string>> mailKnown_;  // 仅邮件线程访问
    std::atomic<bool> mailRunning_{false};
    std::atomic<bool> mailCancel_{false};  // 传给 mailcheck 的取消标志：socket 等待按 <=100ms 分片响应
    std::thread mailTh_;
    std::mutex mailWakeMx_;
    std::condition_variable mailWakeCv_;
    std::deque<VerifyEvent> verifyEvents_;  // 受 mx_ 保护
    std::wstring mailLastStatus_;           // 受 mx_ 保护
    std::wstring mailLastTime_;             // 受 mx_ 保护
    std::function<bool()> focusChecker_;
};