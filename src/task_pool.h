#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// 轻量有界线程池：
// - 常驻 maxWorkers 个工作线程（按需惰性创建），队列上限 maxQueue；
// - 队列满时 submit 返回 false，由调用方决定提示/丢弃/重试，绝不无限创建线程；
// - shutdown 幂等：先停止接收并清空未开始队列，再 join 所有工作线程；
// - 任务内部不得无限阻塞（网络调用必须有超时），避免 shutdown 被单个任务永久拖住。
class TaskPool {
public:
    TaskPool(size_t maxWorkers, size_t maxQueue) : maxWorkers_(maxWorkers), maxQueue_(maxQueue) {}
    ~TaskPool() { shutdown(); }

    TaskPool(const TaskPool&) = delete;
    TaskPool& operator=(const TaskPool&) = delete;
    TaskPool(TaskPool&&) = delete;
    TaskPool& operator=(TaskPool&&) = delete;

    bool submit(std::function<void()> fn) {
        if (!fn) return false;
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (stop_ || queue_.size() >= maxQueue_) return false;
            queue_.push_back(std::move(fn));
            if (workers_.size() < maxWorkers_) {
                workers_.emplace_back([this] { loop(); });
            }
        }
        cv_.notify_one();
        return true;
    }

    // 两段式停止：beginShutdown 只发停止信号并取出线程列表，join 再等待退出。
    // 多个组件可以先统一 beginShutdown，再依次 join，使在途网络超时并行等待而不是串行累加。
    void beginShutdown() {
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (stop_ && workers_.empty()) return;
            stop_ = true;
            queue_.clear();
            for (auto& t : workers_) pendingJoin_.push_back(std::move(t));
            workers_.clear();
        }
        cv_.notify_all();
    }

    void join() {
        std::vector<std::thread> toJoin;
        {
            std::lock_guard<std::mutex> lk(mx_);
            toJoin.swap(pendingJoin_);
        }
        for (auto& t : toJoin)
            if (t.joinable()) t.join();
    }

    void shutdown() {
        beginShutdown();
        join();
    }

    bool stopped() const {
        std::lock_guard<std::mutex> lk(mx_);
        return stop_;
    }

private:
    void loop() {
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lk(mx_);
                cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                if (stop_) break;
                fn = std::move(queue_.front());
                queue_.pop_front();
            }
            try {
                fn();
            } catch (...) {
                // 单个任务异常不能拖垮工作线程/进程
            }
        }
    }

    size_t maxWorkers_;
    size_t maxQueue_;
    mutable std::mutex mx_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    std::vector<std::thread> pendingJoin_;
    bool stop_ = false;
};