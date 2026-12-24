#include "camera.h"

#include <mfapi.h>
#include <mfidl.h>
#include <winver.h>

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <vector>

namespace {

const wchar_t* kConsentSubkey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\webcam";
const wchar_t* kNonPackaged = L"NonPackaged";

double unixNow() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (double)((u.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

std::wstring trimW(std::wstring s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

// NonPackaged 子键名：路径分隔符被编码成 #；只返回可读应用名，不暴露完整路径
std::wstring appLabelFromNonPackaged(const std::wstring& raw) {
    if (raw.empty()) return L"";
    std::wstring path = raw;
    for (auto& c : path)
        if (c == L'#') c = L'\\';
    size_t pos = path.rfind(L'\\');
    std::wstring base = trimW(pos == std::wstring::npos ? path : path.substr(pos + 1));
    std::wstring low = base;
    for (auto& c : low) c = (wchar_t)towlower(c);
    static const wchar_t* kExt[] = {L".exe", L".com", L".bat", L".cmd", L".scr", L".msi"};
    for (auto* e : kExt) {
        size_t el = wcslen(e);
        if (low.size() >= el && low.compare(low.size() - el, el, e) == 0) {
            base.resize(base.size() - el);
            break;
        }
    }
    if (base.size() > 48) base.resize(48);
    return base;
}

// 仅映射系统自带的已知包标识；其他包直接显示可靠的包名，不猜测
std::wstring appLabelFromPackage(const std::wstring& raw) {
    std::wstring fam = trimW(raw);
    if (fam.empty()) return L"";
    struct Map {
        const wchar_t* id;
        const wchar_t* label;
    };
    static const Map kMap[] = {
        {L"Microsoft.WindowsCamera_8wekyb3d8bbwe", L"Windows 相机"},
        {L"Microsoft.ScreenSketch_8wekyb3d8bbwe", L"截图工具"},
        {L"Microsoft.Windows.Photos_8wekyb3d8bbwe", L"照片"},
        {L"Microsoft.ZuneVideo_8wekyb3d8bbwe", L"媒体播放器"},
        {L"Microsoft.GamingApp_8wekyb3d8bbwe", L"Xbox"},
        {L"Microsoft.XboxGamingOverlay_8wekyb3d8bbwe", L"Xbox Game Bar"},
        {L"Microsoft.Teams_8wekyb3d8bbwe", L"Teams"},
        {L"Microsoft.YourPhone_8wekyb3d8bbwe", L"手机连接"},
    };
    for (const auto& m : kMap)
        if (fam == m.id) return m.label;
    std::wstring name = fam;
    size_t p = fam.rfind(L'_');
    if (p != std::wstring::npos) name = fam.substr(0, p);
    if (name.empty()) name = fam;
    if (name.size() > 48) name.resize(48);
    return name;
}

// Start>0 且（Stop 不存在/为 0 或 Stop 早于 Start）= 正在使用
bool isCurrentlyUsing(unsigned long long start, unsigned long long stop) {
    if (start == 0) return false;
    if (stop == 0) return true;
    return stop < start;
}

unsigned long long readTimeValue(HKEY key, const wchar_t* name) {
    DWORD type = 0, sz = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &sz) != ERROR_SUCCESS) return 0;
    if (sz == 0 || sz > 16) return 0;
    unsigned char buf[16]{};
    if (RegQueryValueExW(key, name, nullptr, &type, buf, &sz) != ERROR_SUCCESS) return 0;
    if (sz >= 8) {
        unsigned long long v = 0;
        memcpy(&v, buf, 8);
        return v;
    }
    if (sz >= 4) {
        unsigned int v = 0;
        memcpy(&v, buf, 4);
        return (unsigned long long)v;
    }
    return 0;
}

bool enumKeys(HKEY root, std::vector<std::wstring>& out) {
    for (DWORD i = 0;; ++i) {
        wchar_t name[512];
        DWORD len = 512;
        LONG rc = RegEnumKeyExW(root, i, name, &len, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) return true;
        if (rc != ERROR_SUCCESS) return false;
        out.emplace_back(name, len);
    }
}

std::wstring openErrorText(const wchar_t* what, LONG rc) {
    wchar_t buf[160];
    if (rc == ERROR_ACCESS_DENIED) {
        swprintf(buf, 160, L"%ls拒绝访问", what);
    } else {
        swprintf(buf, 160, L"%ls错误 %ld", what, (long)rc);
    }
    return buf;
}

CamRaw readConsentStore() {
    CamRaw base;
    base.state = L"unknown";
    base.supported = false;
    // 调试：WISLAND_FAKE_CAMERA=in_use|unknown|unused|unavailable 模拟摄像头状态（不改注册表）
    if (const wchar_t* fc = _wgetenv(L"WISLAND_FAKE_CAMERA")) {
        CamRaw f;
        f.supported = true;
        if (wcscmp(fc, L"in_use") == 0) {
            f.state = L"in_use";
            const wchar_t* app = _wgetenv(L"WISLAND_FAKE_CAMERA_APP");
            f.appName = app && *app ? app : L"Windows 相机";
            f.appId = L"Microsoft.WindowsCamera_8wekyb3d8bbwe";
            f.activeCount = 1;
        } else if (wcscmp(fc, L"unused") == 0) {
            f.state = L"unused";
        } else if (wcscmp(fc, L"unavailable") == 0) {
            f.supported = false;
            f.state = L"unavailable";
            f.reason = L"Windows 未提供摄像头使用记录（ConsentStore\\webcam 不存在）";
        } else {
            f.state = L"unknown";
            f.reason = L"部分摄像头使用记录读取失败，无法确认是否未使用";
        }
        return f;
    }
    HKEY root = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kConsentSubkey, 0, KEY_READ, &root);
    if (rc == ERROR_FILE_NOT_FOUND) {
        base.state = L"unavailable";
        base.reason = L"Windows 未提供摄像头使用记录（ConsentStore\\webcam 不存在）";
        return base;
    }
    if (rc == ERROR_ACCESS_DENIED) {
        base.state = L"unavailable";
        base.reason = openErrorText(L"无权读取摄像头使用记录：", rc);
        return base;
    }
    if (rc != ERROR_SUCCESS) {
        base.state = L"unavailable";
        base.reason = openErrorText(L"无法打开摄像头使用记录：", rc);
        return base;
    }
    base.supported = true;

    struct Active {
        unsigned long long start;
        std::wstring label, id;
    };
    std::vector<Active> active;
    int entries = 0, errors = 0;

    std::vector<std::wstring> names;
    if (!enumKeys(root, names)) {
        RegCloseKey(root);
        base.state = L"unknown";
        base.reason = L"读取摄像头使用记录失败";
        return base;
    }
    for (const auto& name : names) {
        if (name == kNonPackaged) {
            HKEY np = nullptr;
            LONG r2 = RegOpenKeyExW(root, kNonPackaged, 0, KEY_READ, &np);
            if (r2 == ERROR_FILE_NOT_FOUND) continue;
            if (r2 != ERROR_SUCCESS) {
                ++errors;
                continue;
            }
            std::vector<std::wstring> subs;
            if (!enumKeys(np, subs)) {
                ++errors;
                RegCloseKey(np);
                continue;
            }
            for (const auto& sub : subs) {
                ++entries;
                HKEY sk = nullptr;
                LONG r3 = RegOpenKeyExW(np, sub.c_str(), 0, KEY_READ, &sk);
                if (r3 == ERROR_FILE_NOT_FOUND) continue;
                if (r3 != ERROR_SUCCESS) {
                    ++errors;
                    continue;
                }
                unsigned long long st = readTimeValue(sk, L"LastUsedTimeStart");
                unsigned long long sp = readTimeValue(sk, L"LastUsedTimeStop");
                RegCloseKey(sk);
                if (isCurrentlyUsing(st, sp)) {
                    std::wstring label = appLabelFromNonPackaged(sub);
                    active.push_back({st, label, label});
                }
            }
            RegCloseKey(np);
            continue;
        }
        ++entries;
        HKEY sk = nullptr;
        LONG r3 = RegOpenKeyExW(root, name.c_str(), 0, KEY_READ, &sk);
        if (r3 == ERROR_FILE_NOT_FOUND) continue;
        if (r3 != ERROR_SUCCESS) {
            ++errors;
            continue;
        }
        unsigned long long st = readTimeValue(sk, L"LastUsedTimeStart");
        unsigned long long sp = readTimeValue(sk, L"LastUsedTimeStop");
        RegCloseKey(sk);
        if (isCurrentlyUsing(st, sp)) {
            std::wstring label = appLabelFromPackage(name);
            active.push_back({st, label, name});
        }
    }
    RegCloseKey(root);

    if (!active.empty()) {
        std::stable_sort(active.begin(), active.end(),
                         [](const Active& a, const Active& b) { return a.start > b.start; });
        base.state = L"in_use";
        base.appName = active[0].label;
        base.appId = active[0].id;
        base.activeCount = (int)active.size();
        base.reason = errors ? L"部分记录读取失败" : L"";
        return base;
    }
    if (errors && entries == errors) {
        base.state = L"unknown";
        base.reason = L"摄像头使用记录读取失败";
        return base;
    }
    if (errors) {
        base.state = L"unknown";
        base.reason = L"部分摄像头使用记录读取失败，无法确认是否未使用";
        return base;
    }
    base.state = L"unused";
    base.reason = L"";
    base.activeCount = 0;
    return base;
}

std::atomic<bool> g_force{false};
std::mutex g_cacheMx;
CameraSnapshot g_cache;
ULONGLONG g_cacheAt = 0;

// ---- Media Foundation 传感器活动监控（Windows 10 2004+ / Windows 11 26H2 可用）----
// 新版 Windows 不再实时更新 ConsentStore\webcam 的 LastUsedTimeStart/Stop（实测 26H2 始终是上次结束的旧时间），
// 改用系统媒体管线自带的活动报告：只接收“哪个进程正在取流”，不打开摄像头、不采集画面。
struct MfShared {
    std::mutex mx;
    std::vector<DWORD> pids;
    unsigned long long seq = 0;
    bool hasReport = false;
    HANDLE changedEv = nullptr;
    HANDLE nonEmptyEv = nullptr;
};

class SensorActivitiesCallback final : public IMFSensorActivitiesReportCallback {
public:
    explicit SensorActivitiesCallback(MfShared* shared) : shared_(shared) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFSensorActivitiesReportCallback)) {
            *ppv = static_cast<IMFSensorActivitiesReportCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP OnActivitiesReport(IMFSensorActivitiesReport* report) override {
        if (!report || !shared_) return S_OK;
        std::vector<DWORD> pids;
        ULONG deviceCount = 0;
        if (SUCCEEDED(report->GetCount(&deviceCount))) {
            for (ULONG d = 0; d < deviceCount; ++d) {
                IMFSensorActivityReport* activity = nullptr;
                if (FAILED(report->GetActivityReport(d, &activity)) || !activity) continue;
                ULONG processCount = 0;
                if (SUCCEEDED(activity->GetProcessCount(&processCount))) {
                    for (ULONG i = 0; i < processCount; ++i) {
                        IMFSensorProcessActivity* proc = nullptr;
                        if (FAILED(activity->GetProcessActivity(i, &proc)) || !proc) continue;
                        ULONG pid = 0;
                        BOOL streaming = FALSE;
                        if (SUCCEEDED(proc->GetProcessId(&pid)) &&
                            SUCCEEDED(proc->GetStreamingState(&streaming)) && streaming && pid > 0) {
                            bool seen = false;
                            for (DWORD existing : pids) {
                                if (existing == (DWORD)pid) {
                                    seen = true;
                                    break;
                                }
                            }
                            if (!seen) pids.push_back((DWORD)pid);
                        }
                        proc->Release();
                    }
                }
                activity->Release();
            }
        }
        bool nonEmpty = false;
        {
            std::lock_guard<std::mutex> lk(shared_->mx);
            shared_->pids = std::move(pids);
            shared_->hasReport = true;
            ++shared_->seq;
            nonEmpty = !shared_->pids.empty();
        }
        if (shared_->changedEv) SetEvent(shared_->changedEv);
        if (nonEmpty && shared_->nonEmptyEv) SetEvent(shared_->nonEmptyEv);
        return S_OK;
    }

private:
    LONG ref_ = 1;
    MfShared* shared_ = nullptr;
};

std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring fileDescriptionOf(const std::wstring& path) {
    if (path.empty()) return L"";
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (sz == 0) return L"";
    std::vector<BYTE> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return L"";
    struct Translation {
        WORD lang;
        WORD codepage;
    };
    Translation* tr = nullptr;
    UINT trBytes = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &trBytes) &&
        tr && trBytes >= sizeof(Translation)) {
        wchar_t key[96];
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr[0].lang, tr[0].codepage);
        wchar_t* desc = nullptr;
        UINT descLen = 0;
        if (VerQueryValueW(buf.data(), key, (void**)&desc, &descLen) && desc && descLen > 0) {
            std::wstring s = trimW(std::wstring(desc, descLen));
            if (!s.empty()) return s;
        }
    }
    return L"";
}

std::wstring appLabelFromPid(DWORD pid, std::wstring& appId) {
    std::wstring path;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hp) {
        wchar_t buf[2048];
        DWORD sz = 2048;
        if (QueryFullProcessImageNameW(hp, 0, buf, &sz)) path.assign(buf, sz);
        CloseHandle(hp);
    }
    std::wstring base = path;
    size_t slash = base.rfind(L'\\');
    if (slash != std::wstring::npos) base = base.substr(slash + 1);
    base = trimW(base);
    std::wstring low = lowerW(base);
    appId = low;
    struct MapEntry {
        const wchar_t* exe;
        const wchar_t* label;
    };
    static const MapEntry kMap[] = {
        {L"windowscamera.exe", L"Windows 相机"},
        {L"snippingtool.exe", L"截图工具"},
        {L"screenclippinghost.exe", L"截图工具"},
        {L"microsoft.photos.exe", L"照片"},
        {L"teams.exe", L"Teams"},
        {L"ms-teams.exe", L"Teams"},
        {L"chrome.exe", L"Chrome"},
        {L"msedge.exe", L"Edge"},
        {L"firefox.exe", L"Firefox"},
        {L"zoom.exe", L"Zoom"},
        {L"wemeetapp.exe", L"腾讯会议"},
        {L"wechat.exe", L"微信"},
        {L"weixin.exe", L"微信"},
        {L"wechatappex.exe", L"微信"},
        {L"wxwork.exe", L"企业微信"},
        {L"qq.exe", L"QQ"},
        {L"qqnt.exe", L"QQ"},
        {L"tim.exe", L"TIM"},
        {L"dingtalk.exe", L"钉钉"},
        {L"feishu.exe", L"飞书"},
        {L"lark.exe", L"飞书"},
        {L"discord.exe", L"Discord"},
        {L"obs64.exe", L"OBS Studio"},
        {L"obs32.exe", L"OBS Studio"},
        {L"emeet studio.exe", L"EMEET STUDIO"},
        {L"emeetstudio.exe", L"EMEET STUDIO"},
    };
    for (const auto& m : kMap) {
        if (low == m.exe) return m.label;
    }
    std::wstring desc = fileDescriptionOf(path);
    if (!desc.empty()) {
        if (desc.size() > 48) desc.resize(48);
        return desc;
    }
    static const wchar_t* kExt[] = {L".exe", L".com", L".bat", L".cmd"};
    for (auto* e : kExt) {
        size_t el = wcslen(e);
        if (low.size() >= el && low.compare(low.size() - el, el, e) == 0) {
            base.resize(base.size() - el);
            break;
        }
    }
    if (base.empty()) {
        base = L"应用 PID " + std::to_wstring(pid);
        appId = L"pid:" + std::to_wstring(pid);
    }
    if (base.size() > 48) base.resize(48);
    return base;
}

CamRaw readMfState(MfShared& shared) {
    std::vector<DWORD> pids;
    {
        std::lock_guard<std::mutex> lk(shared.mx);
        pids = shared.pids;
    }
    CamRaw raw;
    raw.supported = true;
    if (pids.empty()) {
        raw.state = L"unused";
        raw.activeCount = 0;
        return raw;
    }
    raw.state = L"in_use";
    raw.activeCount = (int)pids.size();
    std::wstring id;
    for (DWORD pid : pids) {
        std::wstring label = appLabelFromPid(pid, id);
        if (!label.empty()) {
            raw.appName = label;
            raw.appId = id;
            break;
        }
    }
    if (raw.appName.empty()) {
        raw.appName = L"应用 PID " + std::to_wstring(pids[0]);
        raw.appId = L"pid:" + std::to_wstring(pids[0]);
    }
    return raw;
}

bool startMfMonitor(MfShared& shared, IMFSensorActivityMonitor*& monitor,
                    SensorActivitiesCallback*& callback, bool& mfStarted) {
    monitor = nullptr;
    callback = nullptr;
    mfStarted = false;
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) return false;
    mfStarted = true;
    callback = new SensorActivitiesCallback(&shared);
    hr = MFCreateSensorActivityMonitor(callback, &monitor);
    if (FAILED(hr) || !monitor) {
        callback->Release();
        callback = nullptr;
        MFShutdown();
        mfStarted = false;
        return false;
    }
    hr = monitor->Start();
    if (FAILED(hr)) {
        monitor->Release();
        monitor = nullptr;
        callback->Release();
        callback = nullptr;
        MFShutdown();
        mfStarted = false;
        return false;
    }
    return true;
}

void stopMfMonitor(IMFSensorActivityMonitor*& monitor, SensorActivitiesCallback*& callback, bool& mfStarted) {
    if (monitor) {
        monitor->Stop();
        monitor->Release();
        monitor = nullptr;
    }
    if (callback) {
        callback->Release();
        callback = nullptr;
    }
    if (mfStarted) {
        MFShutdown();
        mfStarted = false;
    }
}

}  // namespace

namespace camera {

void requestRefresh() { g_force.store(true); }

bool takeRefresh() { return g_force.exchange(false); }

CameraSnapshot readOnceCached() {
    ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_cacheMx);
    if (g_cacheAt != 0 && now - g_cacheAt < 800) return g_cache;
    CamRaw raw = readConsentStore();
    CameraSnapshot s;
    s.state = raw.state;
    s.supported = raw.supported;
    s.appName = raw.appName;
    s.appId = raw.appId;
    s.reason = raw.reason;
    s.activeCount = raw.activeCount;
    s.lastCheck = unixNow();
    s.watchMode = raw.supported ? L"注册表变更通知" : L"未启动";
    g_cache = s;
    g_cacheAt = now;
    return g_cache;
}

std::wstring stateText(const CameraSnapshot& d, bool withApp, bool showAppName) {
    if (d.state == L"in_use") {
        int cnt = d.activeCount;
        std::wstring app = (withApp && showAppName) ? trimW(d.appName) : L"";
        if (!app.empty()) {
            std::wstring t = L"正在使用：" + app;
            if (cnt > 1) t += L" 等 " + std::to_wstring(cnt) + L" 个应用";
            return t;
        }
        return L"有应用正在使用摄像头";
    }
    if (d.state == L"unused") return L"未使用";
    if (d.state == L"unavailable") {
        std::wstring reason = d.reason.empty() ? L"系统未提供可用的检测接口" : d.reason;
        return L"检测不可用：" + reason;
    }
    std::wstring t = L"状态未知";
    if (!d.reason.empty()) t += L"：" + d.reason;
    return t;
}

}  // namespace camera

void CameraService::start() {
    if (running_.exchange(true)) return;
    stop_.store(false);
    force_.store(false);
    seq_.store(0);
    {
        std::lock_guard<std::mutex> lk(mx_);
        snap_ = CameraSnapshot{};
        snap_.state = L"unknown";
        snap_.reason = L"尚未完成首次检测";
        snap_.watchMode = L"未启动";
    }
    th_ = std::thread([this] { run(); });
}

void CameraService::stop() {
    if (!running_.exchange(false)) return;
    stop_.store(true);
    if (th_.joinable()) th_.join();
}

CameraSnapshot CameraService::snapshot() const {
    std::lock_guard<std::mutex> lk(mx_);
    return snap_;
}

void CameraService::refreshNow() { force_.store(true); }

void CameraService::applyRaw(const CamRaw& raw, bool forceEmit, bool& first, const std::wstring& watchModeName) {
    double now = unixNow();
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mx_);
        bool keyChanged = raw.state != snap_.state || raw.appName != snap_.appName || raw.appId != snap_.appId ||
                          raw.activeCount != snap_.activeCount || raw.reason != snap_.reason ||
                          raw.supported != snap_.supported;
        changed = keyChanged || snap_.lastCheck == 0.0;
        if (keyChanged) snap_.lastChange = now;
        snap_.state = raw.state;
        snap_.supported = raw.supported;
        snap_.appName = raw.appName;
        snap_.appId = raw.appId;
        snap_.reason = raw.reason;
        snap_.activeCount = raw.activeCount;
        snap_.lastCheck = now;
        snap_.watchMode = watchModeName;
    }
    if (changed || forceEmit) seq_.fetch_add(1);
    first = false;
}

void CameraService::run() {
    bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    MfShared mf;
    mf.changedEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    mf.nonEmptyEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    IMFSensorActivityMonitor* mfMonitor = nullptr;
    SensorActivitiesCallback* mfCallback = nullptr;
    bool mfStarted = false;
    bool mfOk = false;
    // 调试模拟（WISLAND_FAKE_CAMERA）继续走旧路径，避免真实活动报告覆盖模拟状态
    if (!_wgetenv(L"WISLAND_FAKE_CAMERA") && mf.changedEv) {
        mfOk = startMfMonitor(mf, mfMonitor, mfCallback, mfStarted);
    }
    if (mfOk) {
        // 首次报告可能稍晚，且第一个空报告不代表未使用；等待一次非空报告，最多 1.5s
        WaitForSingleObject(mf.nonEmptyEv, 1500);
    }

    bool first = true;
    bool watchTried = false, watchOk = false;
    HKEY watchKey = nullptr;
    HANDLE ev = nullptr;
    std::wstring watchName = mfOk ? L"Media Foundation 活动通知" : L"未启动";
    bool confirmPending = false;
    ULONGLONG confirmDue = 0;
    ULONGLONG nextDue = 0;
    bool lastSupported = false;
    unsigned long long lastMfSeq = 0;

    auto closeWatch = [&]() {
        if (ev) {
            CloseHandle(ev);
            ev = nullptr;
        }
        if (watchKey) {
            RegCloseKey(watchKey);
            watchKey = nullptr;
        }
        watchOk = false;
    };

    while (!stop_.load()) {
        ULONGLONG now = GetTickCount64();
        bool forced = force_.exchange(false) || camera::takeRefresh();
        bool mfReportNew = false;
        if (mfOk) {
            std::lock_guard<std::mutex> lk(mf.mx);
            if (mf.seq != lastMfSeq) {
                mfReportNew = true;
                lastMfSeq = mf.seq;
            }
        }
        bool due = first || forced || mfReportNew || now >= nextDue ||
                   (confirmPending && now >= confirmDue);
        if (due) {
            bool confirming = confirmPending && now >= confirmDue && !forced && !first;
            CamRaw raw;
            if (mfOk) {
                raw = readMfState(mf);
                lastSupported = true;
                watchName = L"Media Foundation 活动通知";
            } else {
                raw = readConsentStore();
                lastSupported = raw.supported;

                // 旧系统回退：首次读到支持后开启注册表变更通知（失败则退回 1.5s 轮询）
                if (raw.supported && !watchTried) {
                    watchTried = true;
                    watchKey = nullptr;
                    LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, kConsentSubkey, 0, KEY_NOTIFY | KEY_READ, &watchKey);
                    if (r == ERROR_SUCCESS) {
                        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        if (ev && RegNotifyChangeKeyValue(watchKey, TRUE,
                                                          REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, ev,
                                                          TRUE) == ERROR_SUCCESS) {
                            watchOk = true;
                            watchName = L"注册表变更通知";
                        }
                    }
                    if (!watchOk) {
                        closeWatch();
                        watchName = L"轮询（1.5 秒）";
                    }
                }
                if (!raw.supported) {
                    closeWatch();
                    watchTried = false;
                    watchName = L"未启动";
                }
            }

            CameraSnapshot cur = snapshot();
            // 从「使用中」变为「未使用」：延迟 800ms 二次确认，避免切换应用瞬间闪烁
            if (!first && !forced && raw.state == L"unused" && cur.state == L"in_use" && !confirming) {
                confirmPending = true;
                confirmDue = now + 800;
                nextDue = now + 1500;
                {
                    std::lock_guard<std::mutex> lk(mx_);
                    snap_.lastCheck = unixNow();
                }
            } else {
                if (raw.state != L"unused") confirmPending = false;
                bool firstNow = first;
                applyRaw(raw, firstNow || forced, first, watchName);
                nextDue = now + (mfOk ? 1200 : (watchOk ? 800 : (raw.supported ? 1500 : 60000)));
            }

            if (!mfOk) {
                // 每次重读后重新布防注册表通知
                if (watchOk && ev) {
                    if (RegNotifyChangeKeyValue(watchKey, TRUE,
                                                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, ev,
                                                TRUE) != ERROR_SUCCESS) {
                        closeWatch();
                        watchName = L"轮询（1.5 秒）";
                        nextDue = now + 1500;
                    }
                }
                if (lastSupported != raw.supported) nextDue = now + 800;
            }
        }

        ULONGLONG now2 = GetTickCount64();
        ULONGLONG wake = nextDue;
        if (confirmPending && confirmDue < wake) wake = confirmDue;
        long long waitMs = wake > now2 ? (long long)(wake - now2) : 0;
        if (waitMs > 150) waitMs = 150;
        if (mfOk) {
            if (waitMs > 0 && mf.changedEv) WaitForSingleObject(mf.changedEv, (DWORD)waitMs);
        } else if (watchOk && ev && waitMs > 0) {
            DWORD wr = WaitForSingleObject(ev, (DWORD)waitMs);
            if (wr == WAIT_OBJECT_0) nextDue = 0;  // 注册表变更：立即重读
        } else {
            if (waitMs > 0) Sleep((DWORD)waitMs);
        }
    }
    closeWatch();
    stopMfMonitor(mfMonitor, mfCallback, mfStarted);
    if (mf.changedEv) CloseHandle(mf.changedEv);
    if (mf.nonEmptyEv) CloseHandle(mf.nonEmptyEv);
    if (comInit) CoUninitialize();
}