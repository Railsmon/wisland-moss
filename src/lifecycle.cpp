#include "lifecycle.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <exception>

namespace lifecycle {

std::atomic<bool> gShuttingDown{false};

namespace {

std::wstring logFilePath() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring dir;
    if (n > 0 && n < MAX_PATH) dir = std::wstring(buf) + L"\\Wisland\\logs";
    else dir = L".\\logs";
    // 递归创建目录
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == L'\\' || dir[i] == L'/') {
            if (cur.size() > 3 && cur.back() != L':') CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    if (!dir.empty()) CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\exit.log";
}

}  // namespace

ExitCoordinator::ExitCoordinator(int graceMs, int criticalGraceMs)
    : graceMs_(graceMs), criticalGraceMs_(criticalGraceMs) {
    if (graceMs_ < 5000) graceMs_ = 5000;
    if (criticalGraceMs_ < graceMs_) criticalGraceMs_ = graceMs_;
}

ExitCoordinator::~ExitCoordinator() {
    // 兜底：如果调用方忘了 finish，绝不让 std::thread 析构时 terminate 进程。
    if (watchdog_.joinable()) {
        finish(0);
    }
}

void ExitCoordinator::beginExit() {
    std::lock_guard<std::mutex> lk(mx_);
    if (begun_) return;
    begun_ = true;
    start_ = std::chrono::steady_clock::now();
    state_.store(State::Stopping);
    gShuttingDown.store(true);
    // 先创建线程，再让 watchdog 读取已初始化的状态
    watchdog_ = std::thread([this] { watchdogLoop(); });
}

void ExitCoordinator::setPlan(const std::vector<std::string>& plan) {
    std::lock_guard<std::mutex> lk(mx_);
    plan_ = plan;
}

void ExitCoordinator::stage(const std::string& name, const std::function<void()>& fn) {
    bool run = false;
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (!begun_) {
            // 允许隐式进入 Stopping，但正常路径应在 main 中显式 beginExit
            begun_ = true;
            start_ = std::chrono::steady_clock::now();
            state_.store(State::Stopping);
            gShuttingDown.store(true);
            watchdog_ = std::thread([this] { watchdogLoop(); });
        }
        if (ran_.insert(name).second) {
            run = true;
            currentStage_ = name;
        }
    }
    if (!run) return;  // 幂等：重复停止请求直接忽略
    auto t0 = std::chrono::steady_clock::now();
    try {
        if (fn) fn();
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lk(mx_);
        errors_.push_back(name + ": " + e.what());
        failed_.store(true);
    } catch (...) {
        std::lock_guard<std::mutex> lk(mx_);
        errors_.push_back(name + ": unknown exception");
        failed_.store(true);
    }
    auto t1 = std::chrono::steady_clock::now();
    long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    {
        std::lock_guard<std::mutex> lk(mx_);
        durations_.push_back({name, ms});
        completed_.push_back(name);
        currentStage_.clear();
    }
}

void ExitCoordinator::beginCriticalPersistence() {
    critical_.store(true);
    cv_.notify_all();
}

void ExitCoordinator::endCriticalPersistence() {
    critical_.store(false);
    cv_.notify_all();
}

void ExitCoordinator::markFailed(const std::string& reason) {
    std::lock_guard<std::mutex> lk(mx_);
    errors_.push_back(reason);
    failed_.store(true);
}

std::string ExitCoordinator::buildLogLine(const char* type, int exitCode, bool fromWatchdog,
                                          const std::string& current,
                                          const std::vector<std::string>& unfinished, long long elapsedMs) const {
    std::string out = "type=";
    out += type;
    out += " rc=" + std::to_string(exitCode);
    out += " elapsed_ms=" + std::to_string(elapsedMs);
    if (!current.empty()) out += " current=" + current;
    if (!unfinished.empty()) {
        out += " unfinished=";
        for (size_t i = 0; i < unfinished.size(); ++i) {
            if (i) out += ",";
            out += unfinished[i];
        }
    }
    if (!fromWatchdog) {
        out += " stages=";
        for (size_t i = 0; i < durations_.size(); ++i) {
            if (i) out += ",";
            out += durations_[i].first + ":" + std::to_string(durations_[i].second) + "ms";
        }
        if (!errors_.empty()) {
            out += " errors=";
            for (size_t i = 0; i < errors_.size(); ++i) {
                if (i) out += "|";
                std::string e = errors_[i];
                for (char& c : e)
                    if (c == '\n' || c == '\r') c = ' ';
                out += e;
            }
        }
    }
    return out + "\n";
}

void ExitCoordinator::appendLog(const std::string& line) {
    std::wstring path = logFilePath();
    // 简单大小控制：超过 512KB 轮转为 .old，避免日志无限增长
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeLow > 512 * 1024) {
        std::wstring old = path + L".old";
        DeleteFileW(old.c_str());
        MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(h, line.data(), (DWORD)line.size(), &wrote, nullptr);
    CloseHandle(h);
}

void ExitCoordinator::watchdogLoop() {
    std::unique_lock<std::mutex> lk(mx_);
    while (!finishRequested_.load()) {
        auto now = std::chrono::steady_clock::now();
        auto baseDeadline = start_ + std::chrono::milliseconds(graceMs_);
        auto critDeadline = start_ + std::chrono::milliseconds(criticalGraceMs_);
        auto deadline = critical_.load() ? critDeadline : baseDeadline;
        if (now >= deadline) {
            // 触发条件：退出超过宽限时间仍未完成（关键持久化期间使用更长的有限宽限，仍超时才终止）
            std::vector<std::string> unfinished;
            for (const auto& p : plan_) {
                if (std::find(completed_.begin(), completed_.end(), p) == completed_.end()) unfinished.push_back(p);
            }
            long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_).count();
            std::string line = buildLogLine("timeout", 0, true, currentStage_, unfinished, elapsed);
            appendLog(line);
            TerminateProcess(GetCurrentProcess(), 0);
            for (;;) Sleep(1000);  // 不可达
        }
        auto wakeAt = std::min(deadline, now + std::chrono::milliseconds(200));
        cv_.wait_until(lk, wakeAt, [this] { return finishRequested_.load(); });
    }
}

int ExitCoordinator::finish(int exitCode) {
    {
        std::lock_guard<std::mutex> lk(mx_);
        if (finished_) return exitCode;
        finished_ = true;
        finishRequested_.store(true);
        if (!begun_) {
            // 未进入退出流程就 finish（例如启动失败路径）：只写短日志
            start_ = std::chrono::steady_clock::now();
        }
    }
    cv_.notify_all();
    if (watchdog_.joinable()) watchdog_.join();
    std::lock_guard<std::mutex> lk(mx_);
    state_.store(State::Stopped);
    long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start_)
                            .count();
    const char* type = failed_.load() ? "abnormal" : "normal";
    appendLog(buildLogLine(type, exitCode, false, "", {}, elapsed));
    return exitCode;
}

std::string ExitCoordinator::summary() const {
    std::lock_guard<std::mutex> lk(mx_);
    std::string out = "state=";
    state_.load() == State::Running ? out += "Running" : (state_.load() == State::Stopping ? out += "Stopping" : out += "Stopped");
    out += " stages=" + std::to_string(durations_.size());
    for (const auto& d : durations_) out += " " + d.first + ":" + std::to_string(d.second) + "ms";
    if (!errors_.empty()) {
        out += " errors=";
        for (const auto& e : errors_) out += "[" + e + "]";
    }
    return out;
}

}  // namespace lifecycle