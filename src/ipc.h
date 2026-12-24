#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

// 单实例 IPC（对齐原版 app.py 的 QLocalServer 协议）：
//   管道名 \\.\pipe\wisland-cpp-single-ipc（WISLAND_INSTANCE 隔离时追加后缀）
//   请求：一行 JSON {"v":1,"cmd":"settings|toggle|quit","id":"..."}\n
//   应答：一行或多行 JSON，state 明确区分处理阶段：
//     accepted  -> 请求已收到且通过校验并接受
//     delivered -> 已成功投递到目标窗口消息队列
//     executed  -> UI 线程确认命令已执行
//     failed    -> 未接受 / 投递失败 / 执行失败（reason 说明原因）
//     timed_out -> 已投递但等待 UI 执行确认超时（结果未知，客户端不得盲目重试非幂等命令）
//   兼容旧版：旧服务端只返回 {"v":1,"ok":true} 或纯文本 OK/ERR；旧客户端读取第一行 ok=true 即成功。
namespace ipc {

constexpr int kProto = 1;
constexpr UINT WM_IPC_SETTINGS = WM_APP + 90;
constexpr UINT WM_IPC_TOGGLE = WM_APP + 91;
constexpr UINT WM_IPC_QUIT = WM_APP + 92;

std::wstring pipeName();

// 互斥体判重（对齐原版 _acquire_instance_mutex）：创建失败时退回探测命名管道，绝不并行双实例
bool acquireMutex(const std::wstring& mutexName);
void releaseMutex();

bool pipeExists(const std::wstring& name);

enum class SendOutcome {
    Executed,           // 收到 executed 且 ok=true
    AcceptedUnconfirmed,// 已 accepted/delivered，但 UI 执行确认超时或未返回
    Rejected,           // 服务端明确拒绝或执行失败
    Unreachable,        // 未连上服务端 / 协议无法解析
};

// 客户端：把命令发给已运行实例，返回明确结果供上层决定是否重试。
// 只有 Unreachable 可以安全重试；AcceptedUnconfirmed 时非幂等命令不应自动重试。
SendOutcome sendCommand(const std::string& cmd, int connectMs = 500);
bool sendToRunning(const std::string& cmd, int connectMs = 500);
void notifyAlreadyRunning();

// UI 线程在完成 WM_IPC_*（消息 wParam 为请求序号）后调用，向服务端回报真实执行结果。
void completeExecution(uint64_t seq, bool ok, const std::string& reason = {});

// 服务端：后台线程监听命名管道，收到合法命令后向 target 窗口投递 WM_IPC_* 消息
class Server {
public:
    ~Server();
    bool start(HWND target);
    // 幂等：可重复调用；先停止接受新请求，再等待服务线程退出。
    void stop();
    // 退出协调器进入 Stopping 时立即调用：此后到达的请求明确返回失败，不再投递。
    void stopAccepting();

private:
    void run();
    bool writeReplyLine(HANDLE h, const std::string& line) const;
    bool isDuplicate(const std::string& id, std::string& replyLine);
    void rememberDone(const std::string& id, const std::string& cmd, int seq, bool ok, const std::string& state,
                      const std::string& reason);

    std::atomic<bool> running_{false};
    std::atomic<bool> accepting_{false};
    HWND target_ = nullptr;
    HANDLE curPipe_ = nullptr;
    std::thread th_;
    std::mutex mx_;
    mutable std::mutex writeMx_;
    std::atomic<uint64_t> seqGen_{0};

    struct DoneReply {
        std::string id;
        std::string cmd;
        int seq = 0;
        bool ok = false;
        std::string state;
        std::string reason;
        ULONGLONG at = 0;
    };
    std::mutex doneMx_;
    std::deque<DoneReply> done_;
};

}  // namespace ipc