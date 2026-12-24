#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// 统一退出协调器：
//   Running -> Stopping -> Stopped
// 负责：阻止新任务、按阶段幂等关闭各服务并记录耗时、给关键持久化操作提供有限保护、
// 由独立的可取消 watchdog 在真正超时时才强制终止进程，并写入退出诊断日志。
namespace lifecycle {

enum class State { Running, Stopping, Stopped };

extern std::atomic<bool> gShuttingDown;

class ExitCoordinator {
public:
    ExitCoordinator(int graceMs = 12000, int criticalGraceMs = 20000);
    ~ExitCoordinator();

    ExitCoordinator(const ExitCoordinator&) = delete;
    ExitCoordinator& operator=(const ExitCoordinator&) = delete;

    State state() const { return state_.load(); }
    static bool shuttingDown() { return gShuttingDown.load(); }

    // 开始退出：记录开始时间并启动可取消 watchdog。重复调用无副作用。
    void beginExit();
    // 预先声明的关闭阶段清单，用于 watchdog 超时时报告未完成服务。
    void setPlan(const std::vector<std::string>& plan);
    // 幂等阶段：同名阶段只执行一次；异常被隔离并记录，不会让清理过程崩溃。
    void stage(const std::string& name, const std::function<void()>& fn);
    // 关键持久化保护：watchdog 宽限从 graceMs 有限延长到 criticalGraceMs，绝不无限延长。
    void beginCriticalPersistence();
    void endCriticalPersistence();
    void markFailed(const std::string& reason);
    bool failed() const { return failed_.load(); }
    // 正常结束：取消 watchdog、写日志、进入 Stopped 并返回 exitCode。
    int finish(int exitCode);
    std::string summary() const;

private:
    void watchdogLoop();
    std::string buildLogLine(const char* type, int exitCode, bool fromWatchdog, const std::string& current,
                             const std::vector<std::string>& unfinished, long long elapsedMs) const;
    void appendLog(const std::string& line);

    int graceMs_;
    int criticalGraceMs_;
    std::chrono::steady_clock::time_point start_{};
    std::atomic<State> state_{State::Running};
    std::atomic<bool> failed_{false};
    std::atomic<bool> critical_{false};
    std::atomic<bool> finishRequested_{false};
    bool begun_ = false;
    bool finished_ = false;
    std::thread watchdog_;
    mutable std::mutex mx_;
    std::condition_variable cv_;
    std::string currentStage_;
    std::vector<std::string> plan_;
    std::vector<std::string> completed_;
    std::set<std::string> ran_;
    std::vector<std::string> errors_;
    std::vector<std::pair<std::string, long long>> durations_;
};

}  // namespace lifecycle