#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 对齐原版 services/system.py RadioService + services/bluetooth.py + services/wifi.py
struct RadioSnapshot {
    bool wifiOn = false, btOn = false, wifiAvailable = false, btAvailable = false;
    std::wstring wifiSsid;
    int wifiSignal = -1;
};

struct BtDevice {
    std::wstring id;
    std::wstring name;
    bool paired = false;
    bool connected = false;
};

struct WifiNet {
    std::wstring ssid;
    std::wstring auth;
    int signal = 0;
    bool connected = false;
    bool saved = false;
    bool hasSignal = true;
};

struct WifiScanResult {
    bool ok = false;
    bool needLocation = false;
    bool storedOnly = false;
    std::wstring message;
    std::wstring currentSsid;
    int currentSignal = -1;
    std::vector<WifiNet> nets;
};

class RadioService {
public:
    ~RadioService();
    void start();
    void shutdown();
    void refresh();  // 唤醒后台立即轮询无线开关

    RadioSnapshot state();
    void setWifi(bool on);
    void setBt(bool on);

    // ---- 蓝牙（后台线程，结果通过代号通知）----
    void loadPaired();
    void scanBt();
    void pairBt(const std::wstring& id);
    bool btBusy();
    std::vector<BtDevice> paired();
    std::vector<BtDevice> nearby();
    std::wstring btHint();
    int btGen();

    // ---- WLAN ----
    void wifiScan();
    void wifiConnect(const std::wstring& ssid);
    void wifiDisconnect();
    bool wifiLoading();
    WifiScanResult wifiResult();
    int wifiGen();

private:
    void pollLoop();
    bool pollOnce(RadioSnapshot& st);
    void opLoop();
    bool enqueueOp(std::function<void()> fn);

    std::thread th_;
    // 所有 WinRT / netsh 异步操作进入一个有界串行队列，由单个后台线程执行；
    // 退出时停止接收并等待该线程结束，禁止 detached 任务访问已析构对象。
    std::thread opTh_;
    std::mutex opMx_;
    std::condition_variable opCv_;
    std::deque<std::function<void()>> ops_;
    bool opStop_ = false;
    static constexpr size_t kMaxOps = 24;
    std::mutex wakeMx_;
    std::condition_variable wakeCv_;
    std::atomic<bool> stop_{false};
    bool wake_ = false;

    std::mutex stateMx_;
    RadioSnapshot st_;

    std::mutex btMx_;
    std::vector<BtDevice> paired_, nearby_;
    std::wstring btHint_;
    bool btBusy_ = false;
    int btGen_ = 0;

    std::wstring btHintFromStateLocked();
    void btSetHint(const std::wstring& s, bool bump = true);

    std::mutex wifiMx_;
    WifiScanResult wifiRes_;
    bool wifiLoading_ = false;
    int wifiGen_ = 0;
};