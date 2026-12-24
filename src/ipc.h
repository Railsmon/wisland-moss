#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

// 单实例 IPC（对齐原版 app.py 的 QLocalServer 协议）：
//   管道名 \\.\pipe\wisland-cpp-single-ipc（WISLAND_INSTANCE 隔离时追加后缀）
//   请求：一行 JSON {"v":1,"cmd":"settings|toggle|quit","id":"..."}\n
//   应答：一行 JSON {"v":1,"ok":true,"id":"..."[, "reason":"..."]}\n
//   兼容旧版纯文本请求/应答（"OK" / "ERR"）。
// 再次启动时不再静默退出，而是把命令转交给正在运行的实例并等待 ACK。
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

// 客户端：把命令发给已运行实例，只有收到 ok=true 才算送达
bool sendToRunning(const std::string& cmd, int connectMs = 500);
void notifyAlreadyRunning();

// 服务端：后台线程监听命名管道，收到合法命令后向 target 窗口投递 WM_IPC_* 消息
class Server {
public:
    bool start(HWND target);
    void stop();

private:
    void run();
    std::atomic<bool> running_{false};
    HWND target_ = nullptr;
    HANDLE curPipe_ = nullptr;
    std::thread th_;
    std::mutex mx_;
};

}  // namespace ipc