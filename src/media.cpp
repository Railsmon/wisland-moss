#include "media.h"

#include "config.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <unknwn.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

namespace {

const WORD VK_NEXT_M = 0xB0;
const WORD VK_PREV_M = 0xB1;
const WORD VK_PLAY_PAUSE_M = 0xB3;

std::wstring hw(const winrt::hstring& h) { return std::wstring(h.c_str()); }

void sendMediaKey(WORD vk) {
    INPUT in[2]{};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk;
    in[0].ki.wScan = (WORD)MapVirtualKeyW(vk, 0);
    in[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

bool isPlaying(const wmc::GlobalSystemMediaTransportControlsSession& s) {
    try {
        auto info = s.GetPlaybackInfo();
        if (info) return info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
    } catch (...) {
    }
    return false;
}

std::vector<std::wstring> mediaPriority(Config* cfg) {
    std::vector<std::wstring> out;
    if (!cfg) return out;
    try {
        js::Value snap = cfg->snapshot();
        const js::Value* arr = snap.path("media.priority");
        if (arr && arr->type == js::Value::Type::Arr) {
            for (const auto& v : arr->arr) {
                std::wstring s;
                if (v.type == js::Value::Type::Str) s = winrt::to_hstring(v.str).c_str();
                for (auto& c : s) c = (wchar_t)towlower(c);
                out.push_back(s);
            }
        }
    } catch (...) {
    }
    return out;
}

wmc::GlobalSystemMediaTransportControlsSession chooseSession(
    const winrt::Windows::Foundation::Collections::IVectorView<wmc::GlobalSystemMediaTransportControlsSession>& sessions,
    const std::vector<std::wstring>& prio) {
    // 对齐原版 media.py _choose：播放中优先，其次按 media.priority 子串匹配顺序
    auto rank = [&](const wmc::GlobalSystemMediaTransportControlsSession& s) -> size_t {
        std::wstring aid;
        try {
            aid = hw(s.SourceAppUserModelId());
        } catch (...) {
        }
        for (auto& c : aid) c = (wchar_t)towlower(c);
        for (size_t i = 0; i < prio.size(); ++i) {
            if (!prio[i].empty() && aid.find(prio[i]) != std::wstring::npos) return i;
        }
        return prio.size();
    };
    wmc::GlobalSystemMediaTransportControlsSession best{nullptr};
    int bestPlay = 99;
    size_t bestRank = (size_t)-1;
    for (auto const& s : sessions) {
        int p = isPlaying(s) ? 0 : 1;
        size_t r = rank(s);
        if (!best || p < bestPlay || (p == bestPlay && r < bestRank)) {
            best = s;
            bestPlay = p;
            bestRank = r;
        }
    }
    return best;
}

// 读缩略图字节（≤20MB）
std::vector<uint8_t> readThumb(const wmc::GlobalSystemMediaTransportControlsSession& s) {
    std::vector<uint8_t> out;
    try {
        auto props = s.TryGetMediaPropertiesAsync().get();
        if (!props) return out;
        auto thumb = props.Thumbnail();
        if (!thumb) return out;
        auto stream = thumb.OpenReadAsync().get();
        if (!stream) return out;
        uint64_t size = stream.Size();
        if (size == 0 || size > 20ull * 1024 * 1024) {
            stream.Close();
            return out;
        }
        wss::DataReader reader(stream.GetInputStreamAt(0));
        reader.LoadAsync((uint32_t)size).get();
        out.resize((size_t)size);
        reader.ReadBytes(winrt::array_view<uint8_t>(out.data(), out.data() + out.size()));
        reader.Close();
        stream.Close();
    } catch (...) {
        out.clear();
    }
    return out;
}

std::wstring g_dbgPath;
bool g_dbg = false;

void dbgLog(const std::wstring& line) {
    if (!g_dbg || g_dbgPath.empty()) return;
    HANDLE f = CreateFileW(g_dbgPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    std::string u8 = winrt::to_string(line) + "\r\n";
    DWORD wr = 0;
    WriteFile(f, u8.data(), (DWORD)u8.size(), &wr, nullptr);
    CloseHandle(f);
}

}  // namespace

void mediaFriendlyName(const std::wstring& appId, std::wstring& out) {
    std::wstring low = appId;
    for (auto& c : low) c = (wchar_t)towlower(c);
    struct Pair { const wchar_t* key; const wchar_t* name; };
    static const Pair kMap[] = {
        {L"cloudmusic", L"网易云音乐"}, {L"bilibili", L"哔哩哔哩"}, {L"chrome", L"Chrome"},
        {L"zen", L"Zen"},               {L"msedge", L"Edge"},       {L"firefox", L"Firefox"},
        {L"spotify", L"Spotify"},       {L"qqmusic", L"QQ音乐"},
    };
    for (auto& kv : kMap) {
        if (low.find(kv.key) != std::wstring::npos) {
            out = kv.name;
            return;
        }
    }
    std::wstring s = appId;
    for (const wchar_t* sep : {L"!", L"\\", L"/"}) {
        size_t p = s.rfind(sep);
        if (p != std::wstring::npos && p + 1 <= s.size()) s = s.substr(p + 1);
    }
    std::wstring sl = s;
    for (auto& c : sl) c = (wchar_t)towlower(c);
    if (sl.size() > 4 && sl.compare(sl.size() - 4, 4, L".exe") == 0) s = s.substr(0, s.size() - 4);
    out = s.empty() ? L"媒体" : s;
}

void MediaService::start() {
    if (th_.joinable()) return;
    stop_ = false;
    if (char* p = getenv("WISLAND_MEDIA_DBG")) {
        g_dbg = true;
        std::wstring w;
        for (const char* c = p; *c; ++c) w.push_back((wchar_t)(unsigned char)*c);
        g_dbgPath = w;
    }
    th_ = std::thread([this] { run(); });
}

void MediaService::stop() {
    stop_ = true;
    if (th_.joinable()) {
        // 线程阻塞在 WinRT 调用上时最多等它自己退出；join 之前先等循环轮询 25ms 粒度
        th_.join();
    }
}

bool MediaService::read(MediaSnapshot& out) {
    std::lock_guard<std::mutex> lk(mu_);
    out = st_;
    bool c = changed_;
    changed_ = false;
    return c;
}

int MediaService::coverSeq() {
    std::lock_guard<std::mutex> lk(mu_);
    return coverSeq_;
}

std::vector<uint8_t> MediaService::coverBytes() {
    std::lock_guard<std::mutex> lk(mu_);
    return cover_;
}

void MediaService::pushCmd(int type, double arg) {
    std::lock_guard<std::mutex> lk(mu_);
    cmds_.push_back(Cmd{type, arg});
}

void MediaService::playPause() { pushCmd(1, 0); }
void MediaService::next() { pushCmd(2, 0); }
void MediaService::prev() { pushCmd(3, 0); }
void MediaService::seek(double seconds) { pushCmd(4, seconds); }

void MediaService::publish(const MediaSnapshot& s, bool force) {
    std::lock_guard<std::mutex> lk(mu_);
    MediaSnapshot prev = st_;
    bool drift = false;
    if (prev.has && s.has) {
        double expect = prev.pos;
        if (prev.playing) expect += (double)(s.stampMs - prev.stampMs) / 1000.0;
        drift = std::fabs(expect - s.pos) > 0.30;
    }
    bool cmpDiff = prev.has != s.has || prev.appId != s.appId || prev.title != s.title || prev.artist != s.artist ||
                   prev.album != s.album || prev.playing != s.playing || prev.canPrev != s.canPrev ||
                   prev.canNext != s.canNext || prev.songId != s.songId ||
                   std::fabs(prev.dur - s.dur) > 0.01;
    st_ = s;
    if (force || drift || cmpDiff) changed_ = true;
}

void MediaService::run() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
    wmc::GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    wmc::GlobalSystemMediaTransportControlsSession cur{nullptr};
    ULONGLONG lastPoll = 0;
    bool denied = false;
    bool everPolled = false;
    std::wstring trackKey;
    std::wstring coverKey;
    int coverTries = 0;
    const bool hasMediaPriority = false;
    (void)hasMediaPriority;

    while (!stop_) {
        ULONGLONG now = GetTickCount64();
        std::vector<std::wstring> prio = mediaPriority(cfg_);
        // ---- 处理控制命令 ----
        std::vector<Cmd> cs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cs.swap(cmds_);
        }
        if (!cs.empty()) {
            if (denied) {
                // 管理器拿不到时，全部退回键盘媒体键
                for (auto& c : cs) {
                    if (c.type == 1) sendMediaKey(VK_PLAY_PAUSE_M);
                    else if (c.type == 2) sendMediaKey(VK_NEXT_M);
                    else if (c.type == 3) sendMediaKey(VK_PREV_M);
                }
            } else {
                try {
                    if (!mgr) mgr = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
                } catch (...) {
                }
                for (auto& c : cs) {
                    wmc::GlobalSystemMediaTransportControlsSession s{nullptr};
                    try {
                        if (mgr) s = chooseSession(mgr.GetSessions(), prio);
                    } catch (...) {
                    }
                    if (!s) {
                        if (c.type == 1) sendMediaKey(VK_PLAY_PAUSE_M);
                        else if (c.type == 2) sendMediaKey(VK_NEXT_M);
                        else if (c.type == 3) sendMediaKey(VK_PREV_M);
                        continue;
                    }
                    bool ok = true;
                    try {
                        if (c.type == 1) ok = s.TryTogglePlayPauseAsync().get();
                        else if (c.type == 2) ok = s.TrySkipNextAsync().get();
                        else if (c.type == 3) ok = s.TrySkipPreviousAsync().get();
                        else if (c.type == 4) {
                            auto tl = s.GetTimelineProperties();
                            double startS = (double)tl.StartTime().count() / 1e7;
                            long long ticks = (long long)((c.arg + startS) * 1e7);
                            ok = s.TryChangePlaybackPositionAsync(ticks).get();
                        }
                    } catch (...) {
                        ok = false;
                    }
                    if (!ok) {
                        if (c.type == 1) sendMediaKey(VK_PLAY_PAUSE_M);
                        else if (c.type == 2) sendMediaKey(VK_NEXT_M);
                        else if (c.type == 3) sendMediaKey(VK_PREV_M);
                    }
                    dbgLog(L"cmd " + std::to_wstring(c.type) + L" ok=" + std::to_wstring((int)ok));
                }
            }
            lastPoll = 0;  // 命令后立刻刷新
        }

        // ---- 定时轮询 ----
        now = GetTickCount64();
        ULONGLONG interval = denied ? 10000 : 350;
        if (everPolled && now - lastPoll < interval) {
            Sleep(25);
            continue;
        }
        everPolled = true;
        lastPoll = now;

        // ---- 酷我 / 网易云本地日志（不接入 SMTC 或没有进度时的补充来源）----
        kuwo_.poll();
        KuwoState kw = kuwo_.snapshot();
        NeteaseState ne;
        bool neOn = true;
        if (cfg_) {
            try {
                neOn = cfg_->snapshot().boolOr("media.netease_log", true);
            } catch (...) {
                neOn = true;
            }
        }
        if (neOn) {
            netease_.poll();
            ne = netease_.snapshot();
        }
        wmc::GlobalSystemMediaTransportControlsSession smtcS{nullptr};
        bool smtcPlaying = false;
        std::wstring aidLow;
        if (!denied) {
            if (!mgr) {
                try {
                    mgr = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
                } catch (...) {
                }
            }
            if (mgr) {
                try {
                    smtcS = chooseSession(mgr.GetSessions(), prio);
                } catch (...) {
                }
            }
            if (smtcS) {
                smtcPlaying = isPlaying(smtcS);
                try {
                    aidLow = hw(smtcS.SourceAppUserModelId());
                } catch (...) {
                }
                for (auto& c : aidLow) c = (wchar_t)towlower(c);
            }
        }
        auto publishFeed = [&](MediaSnapshot st, const std::wstring& key) {
            bool keyChanged = key != trackKey;
            if (keyChanged) {
                trackKey = key;
                coverKey.clear();
                coverTries = 0;
                std::lock_guard<std::mutex> lk(mu_);
                cover_.clear();
                ++coverSeq_;
            }
            publish(st, keyChanged);
            if (keyChanged) {
                dbgLog(L"track source=feed app=" + st.appId + L" name=" + st.appName + L" title=" + st.title +
                       L" artist=" + st.artist + L" playing=" + std::to_wstring((int)st.playing) +
                       L" dur=" + std::to_wstring(st.dur) + L" pos=" + std::to_wstring(st.pos));
            }
        };
        if (ne.valid && !(kw.valid && kw.playing && !ne.playing)) {
            if (!smtcS || aidLow.find(L"cloudmusic") != std::wstring::npos || (ne.playing && !smtcPlaying)) {
                MediaSnapshot st;
                st.has = true;
                st.appId = L"cloudmusic.exe";
                st.appName = L"网易云音乐";
                st.title = ne.title;
                st.artist = ne.artist;
                st.album = ne.album;
                st.playing = ne.playing;
                st.pos = ne.pos;
                st.dur = ne.dur;
                st.stampMs = ne.stampMs;
                st.songId = ne.songId;
                st.canPrev = st.canNext = true;
                publishFeed(st, L"netease\x1f" + ne.songId);
                continue;
            }
        }
        if (kw.valid) {
            if (!smtcS || aidLow.find(L"kwmusic") != std::wstring::npos || (kw.playing && !smtcPlaying)) {
                MediaSnapshot st;
                st.has = true;
                st.appId = L"kwmusic.exe";
                st.appName = L"酷我音乐";
                st.title = kw.title;
                st.artist = kw.artist;
                st.album = kw.album;
                st.playing = kw.playing;
                st.pos = kw.pos;
                st.dur = kw.dur;
                st.stampMs = kw.stampMs;
                st.canPrev = st.canNext = true;
                publishFeed(st, L"kuwo\x1f" + kw.rid + L"\x1f" + kw.title + L"\x1f" + kw.artist);
                continue;
            }
        }

        if (denied) continue;
        if (!mgr) {
            try {
                mgr = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
                if (!mgr) {
                    denied = true;
                    dbgLog(L"manager null -> denied");
                    continue;
                }
                dbgLog(L"manager ok");
            } catch (const winrt::hresult_error& e) {
                denied = true;
                dbgLog(std::wstring(L"manager fail hr=") + std::to_wstring((uint32_t)e.code()) + L" " + hw(e.message()));
                continue;
            } catch (...) {
                denied = true;
                dbgLog(L"manager fail generic");
                continue;
            }
        }

        wmc::GlobalSystemMediaTransportControlsSession s{nullptr};
        try {
            s = chooseSession(mgr.GetSessions(), prio);
        } catch (...) {
        }
        cur = s;
        if (!s) {
            bool was = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                was = st_.has || !cover_.empty();
                if (was) {
                    cover_.clear();
                    ++coverSeq_;
                    st_ = MediaSnapshot{};
                    changed_ = true;
                }
            }
            if (was) dbgLog(L"no session -> cleared");
            trackKey.clear();
            coverKey.clear();
            coverTries = 0;
            continue;
        }

        MediaSnapshot st;
        st.has = true;
        try {
            st.appId = hw(s.SourceAppUserModelId());
        } catch (...) {
        }
        mediaFriendlyName(st.appId, st.appName);
        try {
            auto props = s.TryGetMediaPropertiesAsync().get();
            if (props) {
                st.title = hw(props.Title());
                st.artist = hw(props.Artist());
                st.album = hw(props.AlbumTitle());
            }
        } catch (...) {
        }
        try {
            auto info = s.GetPlaybackInfo();
            if (info) {
                st.playing = info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                auto ctl = info.Controls();
                if (ctl) {
                    st.canPrev = ctl.IsPreviousEnabled();
                    st.canNext = ctl.IsNextEnabled();
                }
            }
        } catch (...) {
        }
        try {
            auto tl = s.GetTimelineProperties();
            double s0 = (double)tl.StartTime().count() / 1e7;
            double e0 = (double)tl.EndTime().count() / 1e7;
            double p0 = (double)tl.Position().count() / 1e7;
            st.dur = (std::max)(0.0, e0 - s0);
            st.pos = (std::max)(0.0, p0 - s0);
            if (st.playing) {
                auto nowSys = std::chrono::system_clock::now().time_since_epoch();
                long long nowTicks = std::chrono::duration_cast<std::chrono::nanoseconds>(nowSys).count() / 100 +
                                     116444736000000000LL;  // 1601 起的 100ns
                double age = (double)(nowTicks - tl.LastUpdatedTime().time_since_epoch().count()) / 1e7;
                if (age > 0 && age < 6 * 3600) st.pos += age;
            }
            if (st.dur > 0) st.pos = (std::min)(st.pos, st.dur);
        } catch (...) {
        }
        st.stampMs = GetTickCount64();

        // ---- 封面（换曲即换；浏览器等迟到的封面最多重试 6 次）----
        std::wstring key = st.appId + L"\x1f" + st.title + L"\x1f" + st.artist + L"\x1f" + st.album;
        bool keyChanged = key != trackKey;
        if (keyChanged) {
            trackKey = key;
            coverKey = key;
            coverTries = 0;
            auto bytes = readThumb(s);
            {
                std::lock_guard<std::mutex> lk(mu_);
                cover_ = std::move(bytes);
                ++coverSeq_;
                if (cover_.empty()) coverTries = 1;
            }
        } else if (coverTries > 0 && coverTries < 6) {
            coverTries += 1;
            auto bytes = readThumb(s);
            if (!bytes.empty()) {
                coverTries = 0;
                std::lock_guard<std::mutex> lk(mu_);
                cover_ = std::move(bytes);
                ++coverSeq_;
            }
        }

        publish(st, keyChanged);
        if (keyChanged) {
            dbgLog(L"track app=" + st.appId + L" name=" + st.appName + L" title=" + st.title + L" artist=" + st.artist +
                   L" playing=" + std::to_wstring((int)st.playing) + L" dur=" + std::to_wstring(st.dur) +
                   L" pos=" + std::to_wstring(st.pos));
        }
    }
    try {
        cur = nullptr;
        mgr = nullptr;
    } catch (...) {
    }
}