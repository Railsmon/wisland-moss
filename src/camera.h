#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

// 摄像头开启提醒（对齐原版 services/camera_monitor.py）：
// 优先使用 Media Foundation 传感器活动报告实时判断哪个进程正在取流（Windows 10 2004+，
// Windows 11 26H2 仍可用）；旧系统回退读取 HKCU\...\CapabilityAccessManager\ConsentStore\webcam
// 的 LastUsedTimeStart / LastUsedTimeStop。不打开摄像头、不采集画面、不上传信息。
struct CameraSnapshot {
    std::wstring state = L"unknown";  // unknown / in_use / unused / unavailable
    bool supported = false;
    std::wstring appName, appId, reason;
    int activeCount = 0;
    double lastCheck = 0.0;   // unix 秒
    double lastChange = 0.0;  // unix 秒
    std::wstring watchMode = L"未启动";
};

struct CamRaw {
    std::wstring state = L"unknown";
    bool supported = false;
    std::wstring appName, appId, reason;
    int activeCount = 0;
};

namespace camera {
// 一次性读取（设置中心检测状态展示用，带 800ms 缓存）
CameraSnapshot readOnceCached();
// 设置中心「立即检测」→ 让正在运行的监控服务立刻重读
void requestRefresh();
// 监控线程取走一次“立即检测”请求
bool takeRefresh();
// 给设置中心 / 诊断用的状态文本（对齐原版 state_text）
std::wstring stateText(const CameraSnapshot& d, bool withApp, bool showAppName);
}  // namespace camera

class CameraService {
public:
    void start();
    void stop();

    // 对外快照（仅在状态关键字段变化 / 首次读取时单调递增）
    unsigned long long seq() const { return seq_.load(); }
    CameraSnapshot snapshot() const;
    void refreshNow();

private:
    void run();
    void applyRaw(const CamRaw& raw, bool forceEmit, bool& first, const std::wstring& watchModeName);

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> force_{false};
    std::atomic<unsigned long long> seq_{0};
    mutable std::mutex mx_;
    CameraSnapshot snap_;
    std::thread th_;
};