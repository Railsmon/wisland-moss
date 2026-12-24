#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "media_feeds.h"

struct Config;

// 系统媒体会话（SMTC）快照，对齐原版 services/media.py 的 state 字段
struct MediaSnapshot {
    bool has = false;
    std::wstring appId, appName;
    std::wstring title, artist, album;
    bool playing = false;
    double pos = 0.0;   // 秒（从曲目起点算起，已按 stampMs 外推）
    double dur = 0.0;   // 秒
    ULONGLONG stampMs = 0;
    bool canPrev = false, canNext = false;
    // 原版 media.py 状态里的 song_id：网易云本地日志来源时带上，供歌词按 id 直接取词（含翻译）
    std::wstring songId;
};

class MediaService {
public:
    void attachConfig(Config* cfg) { cfg_ = cfg; }
    void start();
    void stop();

    // 读取最新快照；返回 true 表示自上次调用以来有变化
    bool read(MediaSnapshot& out);
    // 封面：返回当前封面序号（每换一次封面/清空都会变化）
    int coverSeq();
    std::vector<uint8_t> coverBytes();

    void playPause();
    void next();
    void prev();
    void seek(double seconds);

private:
    struct Cmd {
        int type = 0;  // 1 播放暂停 / 2 下一首 / 3 上一首 / 4 跳转
        double arg = 0.0;
    };
    void run();
    void pushCmd(int type, double arg);
    void publish(const MediaSnapshot& s, bool force);

    std::thread th_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> ready_{false};

    std::mutex mu_;
    MediaSnapshot st_;
    bool changed_ = false;
    std::vector<uint8_t> cover_;
    int coverSeq_ = 0;
    std::vector<Cmd> cmds_;
    Config* cfg_ = nullptr;
    NeteaseLog netease_;
    KuwoMonitor kuwo_;
};

// 供 UI 线程解码封面用（bytes → 像素）
void mediaFriendlyName(const std::wstring& appId, std::wstring& out);