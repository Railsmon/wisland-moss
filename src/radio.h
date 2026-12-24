#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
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

    std::thread th_;
    // 统计仍在运行的异步操作线程，退出时等待它们结束，避免 detached 线程访问已析构的成员。
    struct OpGate {
        std::mutex mx;
        std::condition_variable cv;
        int active = 0;
        bool alive = true;
    };
    std::shared_ptr<OpGate> gate_ = std::make_shared<OpGate>();
    bool opEnter(const std::shared_ptr<OpGate>& g);
    void opLeave(const std::shared_ptr<OpGate>& g);
    std::mutex wakeMx_;
    std::condition_variable wakeCv_;
    bool stop_ = false;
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