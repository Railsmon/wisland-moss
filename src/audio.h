#pragma once
#include <windows.h>

#include <endpointvolume.h>
#include <mmdeviceapi.h>

#include <string>
#include <vector>

struct AudioDevice {
    std::wstring id;
    std::wstring name;
};

struct MixerSession {
    DWORD pid = 0;
    std::wstring name;
    std::wstring exe;
    bool system = false;
    float volume = 0.0f;
    bool muted = false;
};

// 默认播放设备的音量 / 静音控制 + 输出峰值表（Core Audio）
// 对齐原版 services/audio.py 的 AudioService：3 秒检查默认设备是否切换，peak() 读 IAudioMeterInformation。
struct Audio {
    bool init();
    void shutdown();
    void tick();  // 端点轮询：默认设备切换 / 拔出时重建 COM 对象

    bool ok() const { return vol_ != nullptr; }
    float volume() const;      // 0..1
    bool muted() const;
    void setVolume(float v);
    void setMuted(bool m);
    void toggleMute();
    float peak();              // 0..1 当前系统输出峰值（失败时丢弃设备并返回 0）

    // 原版 system.py ControlsPage：枚举默认输出(render=true)/输入设备并切换默认端点
    std::vector<AudioDevice> listDevices(bool render);
    std::wstring defaultDeviceId(bool render);
    bool setDefaultDevice(const std::wstring& id);

    // 原版 services/audio.py MixerService：正在播放（Active）的应用会话
    std::vector<MixerSession> mixerSessions();
    void mixerSetVolume(DWORD pid, float v);
    void mixerSetMute(DWORD pid, bool muted);

private:
    bool acquire();
    void dropDevice();

    IMMDeviceEnumerator* enum_ = nullptr;
    IAudioEndpointVolume* vol_ = nullptr;
    IAudioMeterInformation* meter_ = nullptr;
    std::wstring devId_;
    ULONGLONG lastDevCheck_ = 0;
};