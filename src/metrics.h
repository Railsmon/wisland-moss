#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

struct Sample {
    double cpu = 0;             // 0-100
    double memPct = 0;          // 0-100
    unsigned long long memUsed = 0;
    unsigned long long memTotal = 0;
    bool gpu = false;           // 显卡利用率是否可用（PDH GPU Engine 或 NVML 回退）
    double gpuUtil = 0;
    double gpuMemDedicated = 0; // PDH 专用显存占用（GPU Adapter Memory）
    bool gpuMemDedicatedOk = false;
    double gpuTemp = 0;
    bool gpuTempOk = false;
    double gpuFan = 0;
    bool gpuFanOk = false;
    double gpuPower = 0;        // W
    bool gpuPowerOk = false;
    double gpuPowerLimit = 0;   // W
    bool vramOk = false;
    unsigned long long vramUsed = 0;
    unsigned long long vramTotal = 0;
    double cpuTemp = 0;         // 需 LibreHardwareMonitor，缺失时 cpuTempOk=false
    bool cpuTempOk = false;
    double cpuFreqMHz = 0;
    int cpuCores = 0;
    double netDown = 0;         // 字节/秒
    double netUp = 0;
    double diskRead = 0;        // 字节/秒
    double diskWrite = 0;
};

class Metrics {
public:
    void start();
    void stop();
    Sample sample();
    std::vector<float> histCpu();
    std::vector<float> histMem();
    std::vector<float> histGpu();
    unsigned long long version() const { return version_.load(std::memory_order_acquire); }
    bool gpuAvailable() const { return gpuOk_.load(std::memory_order_acquire); }
    void addWatcher() { watching_.fetch_add(1); }
    void removeWatcher() {
        int v = watching_.load();
        while (v > 0 && !watching_.compare_exchange_weak(v, v - 1)) {}
    }

private:
    void loop();
    void initSlow();
    bool initNvml();
    void pollNvml(Sample& s);
    void pollGpuPdh(Sample& s);
    void closeGpuPdh();
    void pollCpu(Sample& s);
    void pollNet(Sample& s);
    void pollDisk(Sample& s);
    bool initCpuWmi();
    void pollCpuTemp(Sample& s);
    void closeCpuWmi();
    void push(std::vector<float>& v, float x);

    std::thread th_;
    std::thread initTh_;
    std::atomic<bool> run_{false};
    std::atomic<int> watching_{0};
    std::atomic<unsigned long long> version_{0};
    std::mutex mu_;
    Sample cur_{};
    std::vector<float> hCpu_, hMem_, hGpu_;
    std::atomic<bool> gpuOk_{false};
    std::atomic<bool> pdhOk_{false};
    void* nvml_ = nullptr;       // HMODULE
    void* nvDev_ = nullptr;      // nvmlDevice_t
    unsigned long long lastIdle_ = 0, lastKernel_ = 0, lastUser_ = 0;
    double freqMHz_ = 0;
    int cpuCores_ = 0;
    void* pdhQuery_ = nullptr;
    void* pdhDiskR_ = nullptr;
    void* pdhDiskW_ = nullptr;
    void* gpuPdhQuery_ = nullptr;
    void* gpuPdhCounter_ = nullptr;
    void* gpuPdhMemCounter_ = nullptr;
    unsigned long long gpuPdhAddedAt_ = 0;
    double lastPdhGpu_ = 0;
    bool lastPdhGpuOk_ = false;
    void* cpuWmi_ = nullptr;     // IWbemServices*
    bool cpuWmiTried_ = false;
    unsigned long long cpuWmiNextTry_ = 0;
    int tick_ = 0;
    double lastCpuTemp_ = 0;
    bool lastCpuTempOk_ = false;
    unsigned long long lastNetMs_ = 0;
    unsigned long long lastNetIn_ = 0, lastNetOut_ = 0;
};
