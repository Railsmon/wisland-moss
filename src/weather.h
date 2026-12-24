#pragma once
#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config.h"

// 天气数据（open-meteo，免 key）
struct WeatherDay {
    int code = 0;
    double tmax = 0, tmin = 0;
    double pop = 0;              // 降水概率 %
    std::wstring sunrise, sunset;
};

struct WeatherHour {
    int code = 0;
    int hour = 0;
    double temp = 0;
    double pop = 0;
    bool isDay = true;
};

struct WeatherData {
    bool ok = false;
    std::wstring updated;        // 刷新时间
    std::wstring error;          // 最近一次刷新错误（保留旧数据时也带上，对齐原版 d.error）
    std::wstring desc;           // 中文描述
    std::wstring city;
    int code = 0;
    bool isDay = true;           // Open-Meteo is_day，用于夜间月亮/云朵图标
    double temp = 0, feels = 0, tmax = 0, tmin = 0;
    double humidity = 0, wind = 0, windDir = 0, pressure = 0, vis = 0, cloud = 0;
    int sunriseMin = -1, sunsetMin = -1;
    std::vector<WeatherDay> daily;
    std::vector<WeatherHour> hourly;
};

// 多城市天气：城市列表存在 config 的 weather.cities（[{name,lat,lon,country}]）
class Weather {
public:
    Weather();
    ~Weather();
    void start(Config* cfg);
    void stop();
    void applyConfig(const Config* cfg);     // UI 线程：抓取不可变天气配置快照
    void flushConfig(Config* cfg);           // UI 线程：把后台产生的城市列表变更写回配置
    void request();                          // 刷新全部城市
    bool refreshing() const;                 // 是否有请求正在排队/刷新（供刷新按钮动画）
    void addCity(const std::wstring& query); // 地理编码后追加（后台线程）
    void removeCity(int index);
    void makeDefault(int index);
    std::vector<WeatherData> snapshotAll();
    std::wstring message(int* ver = nullptr);

private:
    struct Shared;
    static void loop(std::shared_ptr<Shared> sh);
    static void fetchAll(Shared& st, uint64_t cfgGen);
    static bool fetchOne(Shared& st, const std::wstring& name, double lat, double lon, bool hasCoord, WeatherData& d);
    // 0 找不到 1 成功 2 网络/解析失败
    static int geocode(Shared& st, const std::wstring& q, double& lat, double& lon, std::wstring& country);
    static void setMessage(Shared& st, const std::wstring& s);

    std::shared_ptr<Shared> sh_;
    std::thread worker_;
};