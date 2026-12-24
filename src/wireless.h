#pragma once

#include <string>
#include <vector>

// 无线设备电量（对齐原版 services/wireless.py 的标准来源部分：蓝牙/BLE 电量属性 + 标准 HID 电量集合）
struct WDev {
    std::wstring name;
    int pct = 0;
    bool charging = false;
    bool asleep = false;
    std::wstring addr;  // 稳定标识：蓝牙地址 / 24g:vid:pid...
    std::string kind;    // headset / mouse / keyboard / gamepad / device
};

namespace wireless {

// 同步扫描当前在线且支持电量上报的蓝牙/BLE 设备与标准 HID 电量集合（可能耗时几十~几百 ms，调用方应放到后台线程）
std::vector<WDev> scan();

}  // namespace wireless