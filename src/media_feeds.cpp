#include "media_feeds.h"

#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>

#include "json.h"

namespace {

double monoMs() { return (double)GetTickCount64(); }

std::wstring utf8ToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n);
    return out;
}

std::wstring ansiToW(const std::string& s, UINT cp) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), out.data(), n);
    return out;
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool readFileRange(const std::wstring& path, long long start, long long len, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li{};
    li.QuadPart = start;
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return false;
    }
    if (len <= 0 || len > 64ll * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)len);
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)len, &got, nullptr);
    CloseHandle(h);
    if (!ok) {
        out.clear();
        return false;
    }
    out.resize(got);
    return true;
}

bool fileSizeOf(const std::wstring& path, long long& size) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return false;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    size = ((long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    return true;
}

bool pidExists(DWORD pid) {
    if (!pid) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}

bool jsonIdStr(const js::Value* v, std::wstring& out) {
    if (!v) return false;
    if (v->type == js::Value::Type::Str) {
        out = utf8ToW(v->str);
        return !out.empty();
    }
    if (v->type == js::Value::Type::Num) {
        wchar_t buf[64];
        swprintf(buf, 64, L"%.0f", v->num);
        out = buf;
        return true;
    }
    return false;
}

bool jsonStr(const js::Value* v, std::wstring& out) {
    if (!v || v->type != js::Value::Type::Str) return false;
    out = utf8ToW(v->str);
    return true;
}

}  // namespace

// ============================================================================
// NeteaseLog
// ============================================================================

namespace {

struct NeteaseTables {
    unsigned char table[256];
    unsigned char inv[256];
    unsigned char newline;
    NeteaseTables() {
        for (int b = 0; b < 256; ++b) {
            int v = ((((b >> 4) ^ (((b & 15) + 8) % 16)) % 16) * 16 + (b >> 6) * 4 + ((~(b >> 4)) & 3)) & 0xFF;
            table[b] = (unsigned char)v;
        }
        for (int b = 0; b < 256; ++b) inv[table[b]] = (unsigned char)b;
        newline = inv[0x0A];
    }
};

const NeteaseTables& neTables() {
    static NeteaseTables t;
    return t;
}

}  // namespace

double NeteaseLog::nowMs() const { return monoMs(); }

double NeteaseLog::nowPos(double at) const {
    if (!playing_) return pos_;
    return pos_ + (std::max)(0.0, at - anchor_) / 1000.0;
}

void NeteaseLog::reset() {
    hasTrack_ = false;
    track_ = Track{};
    playing_ = false;
    pos_ = 0.0;
    anchor_ = 0.0;
    anchored_ = false;
    pid_ = 0;
}

void NeteaseLog::poll() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH * 2);
    if (!n) return;
    std::wstring path = std::wstring(buf) + L"\\NetEase\\CloudMusic\\cloudmusic.elog";
    long long size = 0;
    std::lock_guard<std::mutex> lk(mu_);
    if (!fileSizeOf(path, size)) {
        offset_ = -1;
        reset();
        return;
    }
    if (offset_ < 0 || size < offset_) {
        reset();
        long long start = (std::max)(0ll, size - 4ll * 1024 * 1024);
        carry_.clear();
        readRange(start, size, start > 0);
    } else if (size > offset_) {
        readRange(offset_, size, false);
    }
    offset_ = size;
}

void NeteaseLog::readRange(long long start, long long end, bool skipPartial) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH * 2);
    if (!n) return;
    std::wstring path = std::wstring(buf) + L"\\NetEase\\CloudMusic\\cloudmusic.elog";
    std::string data;
    if (!readFileRange(path, start, end - start, data)) return;
    const auto& tb = neTables();
    if (skipPartial) {
        size_t i = data.find((char)tb.newline);
        data = i == std::string::npos ? std::string() : data.substr(i + 1);
    }
    data = carry_ + data;
    // 解码前的换行字节也是编码过的
    std::string rawNL(1, (char)tb.newline);
    size_t cut = data.rfind(rawNL);
    if (cut == std::string::npos) {
        if (data.size() > 1024 * 1024) data = data.substr(data.size() - 1024 * 1024);
        carry_ = data;
        return;
    }
    carry_ = data.substr(cut + 1);
    if (carry_.size() > 1024 * 1024) carry_ = carry_.substr(carry_.size() - 1024 * 1024);
    std::string decoded = data.substr(0, cut + 1);
    for (auto& c : decoded) c = (char)tb.table[(unsigned char)c];
    std::wstring text = utf8ToW(decoded);
    size_t st = 0;
    while (st <= text.size()) {
        size_t nl = text.find(L'\n', st);
        std::wstring ln = text.substr(st, nl == std::wstring::npos ? std::wstring::npos : nl - st);
        if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
        line(ln);
        if (nl == std::wstring::npos) break;
        st = nl + 1;
    }
}

void NeteaseLog::line(const std::wstring& s) {
    if (s.empty() || s[0] != L'[') return;
    if (s.find(L"【playing】") == std::wstring::npos && s.find(L"exit") == std::wstring::npos) return;
    // 日志头：[pid:序号:日期:开机毫秒:级别:
    std::vector<std::wstring> f;
    size_t p = 1;
    for (int i = 0; i < 5; ++i) {
        size_t c = s.find(L':', p);
        if (c == std::wstring::npos) return;
        f.push_back(s.substr(p, c - p));
        p = c + 1;
    }
    if (f.size() < 5) return;
    DWORD pid = (DWORD)_wtoi(f[0].c_str());
    long long tickMs = _wtoi64(f[3].c_str());
    double at = monoMs() - (double)(std::max)(0ll, (long long)GetTickCount64() - tickMs);

    if (s.find(L"exitApp") != std::wstring::npos) {
        reset();
        return;
    }
    // Process \d+ exited
    size_t ex = s.find(L"Process ");
    if (ex != std::wstring::npos) {
        size_t q = ex + 8;
        while (q < s.size() && s[q] == L' ') ++q;
        size_t q2 = q;
        while (q2 < s.size() && iswdigit(s[q2])) ++q2;
        if (q2 > q && s.find(L"exited", q2) != std::wstring::npos) {
            DWORD ep = (DWORD)_wtoi(s.substr(q, q2 - q).c_str());
            if (pid_ && ep == pid_) reset();
            return;
        }
    }

    auto jsonOf = [&](const std::wstring& ln) -> js::Value {
        size_t a = ln.find(L'{'), b = ln.rfind(L'}');
        if (a == std::wstring::npos || b == std::wstring::npos || b <= a) return js::Value{};
        std::string u8;
        int n = WideCharToMultiByte(CP_UTF8, 0, ln.c_str() + a, (int)(b - a + 1), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return js::Value{};
        u8.resize(n);
        WideCharToMultiByte(CP_UTF8, 0, ln.c_str() + a, (int)(b - a + 1), u8.data(), n, nullptr, nullptr);
        return js::Value::parse(u8);
    };

    bool isCheck = s.find(L"\"checkPlayPrivilege\"") != std::wstring::npos;
    bool isPlayOne = s.find(L"\"playOneTrackInPlayingList\"") != std::wstring::npos;
    if (isCheck || isPlayOne) {
        js::Value root = jsonOf(s);
        if (root.type != js::Value::Type::Obj) return;
        const js::Value* t = &root;
        if (const js::Value* tr = root.find("track"); tr && tr->type == js::Value::Type::Obj) t = tr;
        std::wstring id;
        if (!jsonIdStr(t->find("id"), id)) return;
        Track tk;
        tk.id = id;
        std::wstring v;
        if (jsonStr(t->find("name"), v)) tk.title = v;
        const js::Value* artists = t->find("artists");
        if (artists && artists->type == js::Value::Type::Arr) {
            std::wstring joined;
            for (const auto& a : artists->arr) {
                if (a.type != js::Value::Type::Obj) continue;
                std::wstring nm;
                if (jsonStr(a.find("name"), nm) && !nm.empty()) {
                    if (!joined.empty()) joined += L" / ";
                    joined += nm;
                }
            }
            tk.artist = joined;
        }
        if (const js::Value* al = t->find("album"); al && al->type == js::Value::Type::Obj) {
            if (jsonStr(al->find("name"), v)) tk.album = v;
            if (jsonStr(al->find("picUrl"), v)) tk.cover = v;
        }
        if (const js::Value* du = t->find("duration"); du && du->type == js::Value::Type::Num)
            tk.duration = du->num / 1000.0;
        if (hasTrack_ && track_.id == tk.id) {
            // 同一首歌后续日志事件会补齐首次事件里缺失的歌手/专辑/封面/时长
            if (track_.title.empty() && !tk.title.empty()) track_.title = tk.title;
            if (track_.artist.empty() && !tk.artist.empty()) track_.artist = tk.artist;
            if (track_.album.empty() && !tk.album.empty()) track_.album = tk.album;
            if (track_.duration <= 0 && tk.duration > 0) track_.duration = tk.duration;
            if (track_.cover.empty() && !tk.cover.empty()) track_.cover = tk.cover;
        } else {
            track_ = tk;
            hasTrack_ = true;
            pid_ = pid;
            playing_ = isPlayOne;
            pos_ = 0.0;
            anchor_ = at;
            anchored_ = false;
        }
        return;
    }

    // setPlayingPosition
    size_t sk = s.find(L"\"setPlayingPosition\"");
    if (sk != std::wstring::npos) {
        size_t q = sk + 20;
        while (q < s.size() && (s[q] == L' ' || s[q] == L',' || s[q] == L':' || s[q] == L'\t')) ++q;
        std::wstring num;
        while (q < s.size() && (iswdigit(s[q]) || s[q] == L'-' || s[q] == L'.')) num.push_back(s[q++]);
        if (!num.empty()) {
            double v = _wtof(num.c_str());
            pos_ = (std::max)(0.0, v);
            anchor_ = at;
            anchored_ = true;
            return;
        }
    }

    // native...state", N
    size_t ns = s.find(L"\"native");
    if (ns != std::wstring::npos) {
        size_t stq = s.find(L"state\"", ns);
        if (stq != std::wstring::npos) {
            size_t q = stq + 6;
            while (q < s.size() && (s[q] == L' ' || s[q] == L',' || s[q] == L':' || s[q] == L'\t')) ++q;
            if (q < s.size() && iswdigit(s[q])) {
                int flag = _wtoi(s.substr(q).c_str());
                double cur = nowPos(at);
                playing_ = flag == 1;
                pos_ = cur;
                anchor_ = at;
                anchored_ = true;
                return;
            }
        }
    }

    if (s.find(L"\"native") != std::wstring::npos && s.find(L"load") != std::wstring::npos &&
        s.find(L"完成") != std::wstring::npos) {
        js::Value d = jsonOf(s);
        std::wstring sid;
        if (d.type == js::Value::Type::Obj) {
            const js::Value* sv = d.find("songId");
            jsonIdStr(sv, sid);
        }
        if (hasTrack_ && sid == track_.id && playing_ && !anchored_) {
            pos_ = 0.0;
            anchor_ = at;
        } else if (!sid.empty() && (!hasTrack_ || sid != track_.id)) {
            track_ = Track{};
            track_.id = sid;
            hasTrack_ = true;
            playing_ = true;
            pos_ = 0.0;
            anchor_ = at;
            anchored_ = false;
            pid_ = pid;
        }
    }
}

NeteaseState NeteaseLog::snapshot() {
    NeteaseState out;
    std::lock_guard<std::mutex> lk(mu_);
    if (!hasTrack_ || track_.title.empty()) return out;
    if (pid_ && !pidExists(pid_)) {
        reset();
        return out;
    }
    double now = monoMs();
    double pos = nowPos(now);
    if (track_.duration > 0) pos = (std::min)(pos, track_.duration);
    out.valid = true;
    out.songId = track_.id;
    out.title = track_.title;
    out.artist = track_.artist;
    out.album = track_.album;
    out.cover = track_.cover;
    out.playing = playing_;
    out.pos = (std::max)(0.0, pos);
    out.dur = track_.duration;
    out.stampMs = (ULONGLONG)now;
    return out;
}

// ============================================================================
// KuwoMonitor
// ============================================================================

namespace {

const double KUWO_STALE_S = 45 * 60;

std::wstring normKw(const std::wstring& s) {
    std::wstring low = lowerW(s);
    std::wstring out;
    for (wchar_t c : low) {
        if (iswspace(c) || c == L'-' || c == 0x2013 || c == 0x2014 || c == 0x2014 || c == 0x2014 || c == L'_' ||
            c == 0x2014 || c == 0x00B7 || c == 0x2022 || c == 0x3001 || c == L',' || c == 0xFF0C || c == L'.' ||
            c == 0x3002 || c == L'!' || c == 0xFF01 || c == L'?' || c == 0xFF1F || c == L'\'' || c == L'"' ||
            c == 0x201C || c == 0x201D || c == 0x2018 || c == 0x2019 || c == L'(' || c == L')' || c == 0xFF08 ||
            c == 0xFF09 || c == L'[' || c == L']' || c == 0x3010 || c == 0x3011)
            continue;
        out.push_back(c);
    }
    return out;
}

bool sameSong(const std::wstring& ta, const std::wstring& aa, const std::wstring& tb, const std::wstring& ab) {
    std::wstring a = normKw(ta), b = normKw(tb);
    if (a.empty() || b.empty()) return false;
    if (!(a == b || a.find(b) != std::wstring::npos || b.find(a) != std::wstring::npos)) return false;
    std::wstring x = normKw(aa), y = normKw(ab);
    if (!x.empty() && !y.empty() && !(x == y || x.find(y) != std::wstring::npos || y.find(x) != std::wstring::npos))
        return false;
    return true;
}

// 按目录逐级枚举 act.log（kuwo\kuwomusic\<版本>\bin\Log 与 kuwo\*\bin\Log）
std::wstring locateKuwoLog() {
    const wchar_t* rootsEnv[4] = {L"ProgramFiles(x86)", L"ProgramFiles", L"LOCALAPPDATA", L"APPDATA"};
    std::vector<std::pair<std::wstring, long long>> cands;
    for (int r = 0; r < 4; ++r) {
        wchar_t root[MAX_PATH * 2]{};
        if (!GetEnvironmentVariableW(rootsEnv[r], root, MAX_PATH * 2)) continue;
        for (const wchar_t* base : {L"\\kuwo", L"\\Kuwo"}) {
            std::wstring d = std::wstring(root) + base;
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            std::vector<std::wstring> subs;
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                subs.push_back(fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            for (auto& sub : subs) {
                std::wstring p1 = d + L"\\" + sub;
                // ...\<sub>\bin\Log\act.log
                WIN32_FIND_DATAW f1{};
                HANDLE h1 = FindFirstFileW((p1 + L"\\bin\\Log\\act.log").c_str(), &f1);
                if (h1 != INVALID_HANDLE_VALUE) {
                    if (!(f1.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                        long long mt = ((long long)f1.ftLastWriteTime.dwHighDateTime << 32) | f1.ftLastWriteTime.dwLowDateTime;
                        cands.push_back({p1 + L"\\bin\\Log\\act.log", mt});
                    }
                    FindClose(h1);
                }
                // ...\kuwomusic\<版本>\bin\Log\act.log
                std::wstring p2 = p1 + L"\\kuwomusic";
                WIN32_FIND_DATAW fd2{};
                HANDLE h2 = FindFirstFileW((p2 + L"\\*").c_str(), &fd2);
                if (h2 != INVALID_HANDLE_VALUE) {
                    std::vector<std::wstring> vers;
                    do {
                        if (!(fd2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                        if (wcscmp(fd2.cFileName, L".") == 0 || wcscmp(fd2.cFileName, L"..") == 0) continue;
                        vers.push_back(fd2.cFileName);
                    } while (FindNextFileW(h2, &fd2));
                    FindClose(h2);
                    for (auto& v : vers) {
                        std::wstring p3 = p2 + L"\\" + v + L"\\bin\\Log\\act.log";
                        WIN32_FIND_DATAW f3{};
                        HANDLE h3 = FindFirstFileW(p3.c_str(), &f3);
                        if (h3 != INVALID_HANDLE_VALUE) {
                            if (!(f3.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                                long long mt = ((long long)f3.ftLastWriteTime.dwHighDateTime << 32) |
                                               f3.ftLastWriteTime.dwLowDateTime;
                                cands.push_back({p3, mt});
                            }
                            FindClose(h3);
                        }
                    }
                }
            }
        }
    }
    if (cands.empty()) return L"";
    auto it = std::max_element(cands.begin(), cands.end(),
                               [](const auto& a, const auto& b) { return a.second < b.second; });
    return it->first;
}

bool parseKuwoEvent(const std::wstring& line, KuwoMonitor::Ev& out, long long* outTicksMs) {
    bool isLyric = line.find(L"|ACT:LYRIC|") != std::wstring::npos;
    bool isPlay = line.find(L"|ACT:PLAY_MUSIC|") != std::wstring::npos;
    if (!isLyric && !isPlay) return false;
    // [act][MM-DD HH:MM:SS.mmm][KNF]
    size_t a = line.find(L"[act][");
    if (a == std::wstring::npos) return false;
    size_t ts = a + 6;
    size_t te = line.find(L']', ts);
    if (te == std::wstring::npos) return false;
    std::wstring stamp = line.substr(ts, te - ts);
    int mo = 0, da = 0, hh = 0, mi = 0, se = 0, ms = 0;
    if (swscanf(stamp.c_str(), L"%d-%d %d:%d:%d.%d", &mo, &da, &hh, &mi, &se, &ms) < 5) {
        outTicksMs = nullptr;
    }
    SYSTEMTIME nowLocal{};
    GetLocalTime(&nowLocal);
    SYSTEMTIME loc{};
    loc.wYear = nowLocal.wYear;
    loc.wMonth = (WORD)mo;
    loc.wDay = (WORD)da;
    loc.wHour = (WORD)hh;
    loc.wMinute = (WORD)mi;
    loc.wSecond = (WORD)se;
    loc.wMilliseconds = (WORD)ms;
    SYSTEMTIME utc{};
    FILETIME ft{};
    double unixTs = 0.0;
    if (TzSpecificLocalTimeToSystemTime(nullptr, &loc, &utc) && SystemTimeToFileTime(&utc, &ft)) {
        long long t = ((long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        unixTs = (double)t / 1e7 - 11644473600.0;
    } else {
        FILETIME nft{};
        GetSystemTimeAsFileTime(&nft);
        long long t = ((long long)nft.dwHighDateTime << 32) | nft.dwLowDateTime;
        unixTs = (double)t / 1e7 - 11644473600.0;
    }

    // 拆分 key:value
    std::vector<std::pair<std::wstring, std::wstring>> fields;
    size_t st = 0;
    while (st <= line.size()) {
        size_t bar = line.find(L'|', st);
        std::wstring part = line.substr(st, bar == std::wstring::npos ? std::wstring::npos : bar - st);
        size_t c = part.find(L':');
        if (c != std::wstring::npos) {
            std::wstring k = trimW(part.substr(0, c));
            std::wstring v = trimW(part.substr(c + 1));
            bool dup = false;
            for (auto& kv : fields)
                if (kv.first == k) dup = true;
            if (!k.empty() && !dup) fields.push_back({k, v});
        }
        if (bar == std::wstring::npos) break;
        st = bar + 1;
    }
    auto get = [&](const wchar_t* key) -> std::wstring {
        for (auto& kv : fields)
            if (kv.first == key) return kv.second;
        return L"";
    };
    std::wstring title = trimW(get(isPlay ? L"NA" : L"N"));
    if (title.empty()) return false;
    out.lyric = isLyric;
    out.title = title;
    out.artist = trimW(get(isPlay ? L"AR" : L"A"));
    out.album = isPlay ? trimW(get(L"AL")) : L"";
    out.rid = isPlay ? trimW(get(L"RID")) : L"";
    out.unixTs = unixTs;
    (void)outTicksMs;
    return true;
}

}  // namespace

KuwoMonitor::KuwoMonitor() = default;

void KuwoMonitor::refreshProcs() {
    ULONGLONG now = GetTickCount64();
    if (now - procsAt_ < 1500 && !kwPids_.empty()) return;
    procsAt_ = now;
    kwPids_.clear();
    audioPids_.clear();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring nm = lowerW(pe.szExeFile);
            if (nm == L"kwmusic.exe") {
                kwPids_.insert(pe.th32ProcessID);
                audioPids_.insert(pe.th32ProcessID);
            } else if (nm == L"kwservice.exe") {
                audioPids_.insert(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

bool KuwoMonitor::audioActive() const {
    if (audioPids_.empty()) return false;
    bool active = false;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&en)) ||
        !en)
        return false;
    IMMDevice* dev = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
        IAudioSessionManager2* mgr = nullptr;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr)) && mgr) {
            IAudioSessionEnumerator* ses = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&ses)) && ses) {
                int cnt = 0;
                if (SUCCEEDED(ses->GetCount(&cnt))) {
                    for (int i = 0; i < cnt && !active; ++i) {
                        IAudioSessionControl* ctl = nullptr;
                        if (FAILED(ses->GetSession(i, &ctl)) || !ctl) continue;
                        IAudioSessionControl2* c2 = nullptr;
                        if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&c2)) && c2) {
                            DWORD pid = 0;
                            AudioSessionState st = AudioSessionStateInactive;
                            if (SUCCEEDED(c2->GetProcessId(&pid)) && SUCCEEDED(c2->GetState(&st))) {
                                if (audioPids_.count(pid) && st == AudioSessionStateActive) active = true;
                            }
                            c2->Release();
                        }
                        ctl->Release();
                    }
                }
                ses->Release();
            }
            mgr->Release();
        }
        dev->Release();
    }
    en->Release();
    return active;
}

void KuwoMonitor::setTrack(const Ev& e, bool useEventTime) {
    double age = 0.0;
    if (useEventTime && e.unixTs > 0) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        double nowUnix = ((double)(((long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime)) / 1e7 - 11644473600.0;
        age = (std::max)(0.0, (std::min)(KUWO_STALE_S, nowUnix - e.unixTs));
    }
    hasTrack_ = true;
    title_ = e.title;
    artist_ = e.artist;
    album_ = e.album;
    rid_ = e.rid.empty() ? (e.title + L"—" + e.artist) : e.rid;
    anchor_ = monoMs() / 1000.0 - age;
    pausedPos_ = 0.0;
    pausedValid_ = false;
    playing_ = false;
    appliedSeq_ = e.seq;
    newTrack_ = true;
}

const KuwoMonitor::Ev* KuwoMonitor::matchEvent(const std::wstring& title, const std::wstring& artist) const {
    for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
        if (sameSong(title, artist, it->title, it->artist)) return &*it;
    }
    return nullptr;
}

void KuwoMonitor::poll() {
    refreshProcs();
    if (kwPids_.empty() && audioPids_.empty()) {
        hasTrack_ = false;
        playing_ = false;
        offset_ = -1;
        events_.clear();
        newEvents_.clear();
        appliedSeq_ = 0;
        title_.clear();
        return;
    }
    // ---- 读取酷我本地日志 ----
    if (path_.empty() || GetFileAttributesW(path_.c_str()) == INVALID_FILE_ATTRIBUTES) {
        path_ = locateKuwoLog();
        if (path_.empty()) {
            // 没有日志仍继续：只用窗口标题
        }
    }
    if (!path_.empty()) {
        long long size = 0;
        if (fileSizeOf(path_, size)) {
            std::lock_guard<std::mutex> lk(mu_);
            if (offset_ < 0 || size < offset_) {
                long long start = (std::max)(0ll, size - 512ll * 1024);
                std::string data;
                if (readFileRange(path_, start, size - start, data)) {
                    offset_ = size;
                    carry_.clear();
                    if (start > 0) {
                        size_t cut = data.find('\n');
                        data = cut == std::string::npos ? std::string() : data.substr(cut + 1);
                    }
                    events_.clear();
                    size_t st = 0;
                    while (st <= data.size()) {
                        size_t nl = data.find('\n', st);
                        std::string ln = data.substr(st, nl == std::string::npos ? std::string::npos : nl - st);
                        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                        Ev e;
                        if (parseKuwoEvent(ansiToW(ln, 54936), e, nullptr)) {
                            e.seq = ++nextEvId_;
                            events_.push_back(e);
                            if (events_.size() > 30) events_.pop_front();
                        }
                        if (nl == std::string::npos) break;
                        st = nl + 1;
                    }
                    newEvents_ = events_;
                    preload_ = true;
                }
            } else if (size > offset_) {
                std::string data;
                if (readFileRange(path_, offset_, size - offset_, data)) {
                    offset_ = size;
                    std::string buf = carry_ + data;
                    size_t cut = buf.rfind('\n');
                    if (cut == std::string::npos) {
                        if (buf.size() > 65536) buf = buf.substr(buf.size() - 65536);
                        carry_ = buf;
                    } else {
                        carry_ = buf.substr(cut + 1);
                        if (carry_.size() > 65536) carry_ = carry_.substr(carry_.size() - 65536);
                        size_t st = 0;
                        while (st < cut + 1) {
                            size_t nl = buf.find('\n', st);
                            if (nl == std::string::npos || nl > cut) nl = cut + 1;
                            std::string ln = buf.substr(st, nl - st);
                            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                            Ev e;
                            if (parseKuwoEvent(ansiToW(ln, 54936), e, nullptr)) {
                                e.seq = ++nextEvId_;
                                events_.push_back(e);
                                if (events_.size() > 30) events_.pop_front();
                                newEvents_.push_back(e);
                            }
                            st = nl + 1;
                        }
                    }
                }
            }
        }
    }

    // ---- 读取酷我主窗口标题 ----
    std::wstring wtTitle, wtArtist;
    {
        struct Ctx {
            const std::set<DWORD>* pids;
            std::wstring title;
        } ctx{&kwPids_, L""};
        EnumWindows(
            [](HWND h, LPARAM lp) -> BOOL {
                auto* c = (Ctx*)lp;
                if (!IsWindowVisible(h)) return TRUE;
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (!c->pids->count(pid)) return TRUE;
                int n = GetWindowTextLengthW(h);
                if (n <= 0) return TRUE;
                std::wstring t(n + 1, L'\0');
                GetWindowTextW(h, t.data(), n + 1);
                t.resize(wcsnlen(t.c_str(), t.size()));
                t = trimW(t);
                const std::wstring suf = L"酷我音乐";
                if (t.size() > suf.size() && t.compare(t.size() - suf.size(), suf.size(), suf) == 0) {
                    std::wstring left = trimW(t.substr(0, t.size() - suf.size()));
                    while (!left.empty() && (left.back() == L'-' || left.back() == 0x2013 || left.back() == 0x2014 ||
                                             left.back() == L' '))
                        left.pop_back();
                    left = trimW(left);
                    if (!left.empty()) {
                        c->title = left;
                        return FALSE;
                    }
                }
                return TRUE;
            },
            (LPARAM)&ctx);
        if (!ctx.title.empty()) {
            std::wstring t = ctx.title;
            size_t dash = t.rfind(L'-');
            if (dash != std::wstring::npos && dash > 0) {
                std::wstring l = trimW(t.substr(0, dash));
                if (!l.empty()) {
                    wtTitle = l;
                    wtArtist = trimW(t.substr(dash + 1));
                }
            } else {
                wtTitle = t;
            }
        }
    }

    std::deque<Ev> newEv = newEvents_;
    newEvents_.clear();
    newTrack_ = false;

    if (!wtTitle.empty()) {
        const Ev* matched = matchEvent(wtTitle, wtArtist);
        if (!hasTrack_ || !sameSong(wtTitle, wtArtist, title_, artist_)) {
            if (matched) {
                setTrack(*matched, true);
                if (!wtArtist.empty() && artist_.empty()) artist_ = wtArtist;
            } else {
                Ev e;
                e.title = wtTitle;
                e.artist = wtArtist;
                setTrack(e, false);
            }
        } else if (matched && matched->seq != appliedSeq_) {
            // 同一首歌重新起播（日志出现新的匹配事件）→ 重新对齐锚点
            setTrack(*matched, true);
        }
    } else {
        const Ev* lyric = nullptr;
        for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
            if (it->lyric) {
                lyric = &*it;
                break;
            }
        }
        const Ev* latest = lyric ? lyric : (events_.empty() ? nullptr : &events_.back());
        if (latest && latest->seq != appliedSeq_) setTrack(*latest, true);
    }

    bool active = audioActive();
    double now = monoMs() / 1000.0;
    if (hasTrack_) {
        if (active) {
            if (!playing_) {
                if (pausedValid_) anchor_ = now - pausedPos_;
                playing_ = true;
            }
        } else if (playing_) {
            pausedPos_ = (std::max)(0.0, now - anchor_);
            pausedValid_ = true;
            playing_ = false;
        } else if (newTrack_ && !pausedValid_) {
            pausedPos_ = 0.0;
            pausedValid_ = true;
        }
    }
}

KuwoState KuwoMonitor::snapshot() {
    KuwoState out;
    if (kwPids_.empty()) return out;
    std::lock_guard<std::mutex> lk(mu_);
    if (!hasTrack_) return out;
    double now = monoMs() / 1000.0;
    double pos = playing_ ? (now - anchor_) : pausedPos_;
    if (pos < 0 || pos > KUWO_STALE_S) return out;
    out.valid = true;
    out.title = title_;
    out.artist = artist_;
    out.album = album_;
    out.rid = rid_;
    out.playing = playing_;
    out.pos = (std::max)(0.0, pos);
    out.dur = 0.0;
    out.stampMs = (ULONGLONG)monoMs();
    return out;
}