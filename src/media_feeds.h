#pragma once
#include <windows.h>

#include <deque>
#include <mutex>
#include <set>
#include <string>

// 网易云音乐本地日志（cloudmusic.elog）播放状态（对齐原版 services/netease.py）
struct NeteaseState {
    bool valid = false;
    std::wstring songId, title, artist, album, cover;
    bool playing = false;
    double pos = 0.0;  // 秒
    double dur = 0.0;
    ULONGLONG stampMs = 0;
};

class NeteaseLog {
public:
    void poll();
    NeteaseState snapshot();

private:
    struct Track {
        std::wstring id, title, artist, album, cover;
        double duration = 0.0;
    };
    void reset();
    void readRange(long long start, long long end, bool skipPartial);
    void line(const std::wstring& s);
    double nowPos(double at) const;
    double nowMs() const;

    std::mutex mu_;
    long long offset_ = -1;
    std::string carry_;
    bool hasTrack_ = false;
    Track track_;
    bool playing_ = false;
    double pos_ = 0.0;
    double anchor_ = 0.0;
    bool anchored_ = false;
    DWORD pid_ = 0;
};

// 酷我音乐本地日志 + 窗口标题 + 音频会话（对齐原版 services/kuwo.py）
struct KuwoState {
    bool valid = false;
    std::wstring title, artist, album, rid;
    bool playing = false;
    double pos = 0.0;  // 秒
    double dur = 0.0;
    ULONGLONG stampMs = 0;
};

class KuwoMonitor {
public:
    struct Ev {
        bool lyric = false;
        std::wstring title, artist, album, rid;
        double unixTs = 0.0;
        unsigned long long seq = 0;
    };

    KuwoMonitor();
    void poll();
    KuwoState snapshot();

private:
    void refreshProcs();
    void setTrack(const Ev& e, bool useEventTime);
    const Ev* matchEvent(const std::wstring& title, const std::wstring& artist) const;
    bool audioActive() const;

    std::wstring path_;
    long long offset_ = -1;
    std::string carry_;
    ULONGLONG procsAt_ = 0;
    std::set<DWORD> kwPids_, audioPids_;
    std::deque<Ev> events_;
    std::deque<Ev> newEvents_;
    bool preload_ = true;
    bool newTrack_ = false;
    bool hasTrack_ = false;
    std::wstring title_, artist_, album_, rid_;
    bool playing_ = false;
    double anchor_ = 0.0;
    double pausedPos_ = 0.0;
    bool pausedValid_ = false;
    unsigned long long nextEvId_ = 0;
    unsigned long long appliedSeq_ = 0;
    mutable std::mutex mu_;
};