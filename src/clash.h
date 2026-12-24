#pragma once
#include <string>
#include <vector>

struct ClashSnapshot {
    bool ok = false;
    std::wstring error = L"Clash 未运行";
    std::wstring mode;    // rule / global / direct
    bool tun = false;
    bool sysproxy = false;
    double up = 0.0;      // B/s
    double down = 0.0;    // B/s
    int conns = 0;
    std::wstring group;
    std::wstring node;
    int delay = 0;        // 0 = 无延迟数据
    std::vector<std::wstring> nodes;
};

struct Config;
// 对齐原版 services/clash.py：读取 Clash Verge 配置，经 HTTP external-controller 轮询状态与控制。
class ClashService {
public:
    void start(Config* cfg = nullptr);
    void shutdown();
    void wake();  // 让轮询立即醒来（动作完成后）
    ClashSnapshot state() const;

    void setMode(const std::wstring& mode);
    void select(const std::wstring& group, const std::wstring& name);
    void setTun(bool enable);
    void testDelay(const std::wstring& name);
    void setSysproxy(bool enable);
    void openApp();

private:
    struct Impl;
    Impl* impl_ = nullptr;
    Config* cfg_ = nullptr;
};