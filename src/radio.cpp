#include "radio.h"
#include "proc_util.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>

#include <wlanapi.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <map>
#include <regex>
#include <sstream>

#pragma comment(lib, "wlanapi.lib")

using namespace winrt::Windows::Devices::Radios;
using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Enumeration;

// RAII：WinRT apartment 初始化与释放严格配对，异常路径也不会遗漏 uninit。
struct WinRtApartment {
    bool initialized = false;
    explicit WinRtApartment(bool allowFailure = true) {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized = true;
        } catch (...) {
            if (!allowFailure) throw;
        }
    }
    ~WinRtApartment() {
        if (initialized) {
            try {
                winrt::uninit_apartment();
            } catch (...) {
            }
        }
    }
    WinRtApartment(const WinRtApartment&) = delete;
    WinRtApartment& operator=(const WinRtApartment&) = delete;
};

// ======================= 工具 =======================
static std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

static std::string runCapture(const std::wstring& cmdline, DWORD timeoutMs) {
    std::string out;
    runCaptureCommand(cmdline, timeoutMs, out);
    return out;
}

static std::wstring decodeText(const std::string& raw) {
    if (raw.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, raw.data(), (int)raw.size(), nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, flags, raw.data(), (int)raw.size(), w.data(), n);
    return w;
}

static std::vector<std::wstring> splitLines(const std::wstring& s) {
    std::vector<std::wstring> lines;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(L'\n', i);
        if (j == std::wstring::npos) j = s.size();
        std::wstring ln = s.substr(i, j - i);
        while (!ln.empty() && (ln.back() == L'\r' || ln.back() == L' ')) ln.pop_back();
        lines.push_back(ln);
        if (j == s.size()) break;
        i = j + 1;
    }
    return lines;
}

// ======================= RadioService =======================
RadioService::~RadioService() { shutdown(); }

void RadioService::start() {
    if (th_.joinable()) return;
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(wakeMx_);
        wake_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(opMx_);
        opStop_ = false;
        ops_.clear();
    }
    th_ = std::thread([this] { pollLoop(); });
    opTh_ = std::thread([this] { opLoop(); });
}

void RadioService::shutdown() {
    stop_.store(true);
    {
        std::lock_guard<std::mutex> lk(wakeMx_);
        wake_ = true;
    }
    wakeCv_.notify_all();
    {
        std::lock_guard<std::mutex> lk(opMx_);
        opStop_ = true;
        ops_.clear();
    }
    opCv_.notify_all();
    if (th_.joinable()) th_.join();
    if (opTh_.joinable()) opTh_.join();
}

bool RadioService::enqueueOp(std::function<void()> fn) {
    if (!fn) return false;
    {
        std::lock_guard<std::mutex> lk(opMx_);
        if (opStop_ || ops_.size() >= kMaxOps) return false;
        ops_.push_back(std::move(fn));
    }
    opCv_.notify_one();
    return true;
}

void RadioService::opLoop() {
    while (true) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(opMx_);
            opCv_.wait(lk, [this] { return opStop_ || !ops_.empty(); });
            if (opStop_) break;
            fn = std::move(ops_.front());
            ops_.pop_front();
        }
        try {
            fn();
        } catch (...) {
        }
    }
    std::lock_guard<std::mutex> lk(opMx_);
    ops_.clear();
}

void RadioService::refresh() {
    {
        std::lock_guard<std::mutex> lk(wakeMx_);
        wake_ = true;
    }
    wakeCv_.notify_all();
}

RadioSnapshot RadioService::state() {
    std::lock_guard<std::mutex> lk(stateMx_);
    return st_;
}

void RadioService::pollLoop() {
    WinRtApartment apartment;
    while (!stop_.load()) {
        RadioSnapshot ns;
        bool ok = false;
        try {
            ok = pollOnce(ns);
        } catch (...) {
            ok = false;
        }
        if (ok) {
            std::lock_guard<std::mutex> lk(stateMx_);
            ns.wifiSsid = st_.wifiSsid;
            ns.wifiSignal = st_.wifiSignal;
            st_ = ns;
        }
        std::unique_lock<std::mutex> lk(wakeMx_);
        wakeCv_.wait_for(lk, std::chrono::seconds(12), [this] { return wake_ || stop_.load(); });
        wake_ = false;
        if (stop_.load()) break;
    }
}

bool RadioService::pollOnce(RadioSnapshot& st) {
    RadioSnapshot r;
    bool any = false;
    auto radios = Radio::GetRadiosAsync().get();
    bool hasBt = false;
    for (auto const& rdo : radios) {
        int kind = (int)rdo.Kind();
        bool on = rdo.State() == RadioState::On;
        // RadioKind: Other=0, Wi-Fi=1, MobileBroadband=2, Bluetooth=3, FM=4
        if (kind == 1) {
            r.wifiAvailable = true;
            r.wifiOn = r.wifiOn || on;
            any = true;
        } else if (kind == 3) {
            r.btAvailable = true;
            r.btOn = r.btOn || on;
            hasBt = true;
            any = true;
        }
    }
    if (!hasBt) {
        try {
            auto ad = BluetoothAdapter::GetDefaultAsync().get();
            if (ad) {
                auto rdo = ad.GetRadioAsync().get();
                if (rdo) {
                    r.btAvailable = true;
                    r.btOn = rdo.State() == RadioState::On;
                    any = true;
                }
            }
        } catch (...) {
        }
    }
    if (!any) {
        // WinRT 不可用时退回网卡在线状态
        r.wifiAvailable = false;
        return false;
    }
    st = r;
    return true;
}

void RadioService::setWifi(bool on) {
    enqueueOp([this, on] {
        if (stop_.load()) return;
        WinRtApartment apartment;
        if (apartment.initialized) {
            try {
                auto radios = Radio::GetRadiosAsync().get();
                for (auto const& r : radios)
                    if ((int)r.Kind() == 1) r.SetStateAsync(on ? RadioState::On : RadioState::Off).get();
            } catch (...) {
            }
        }
        if (!stop_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            refresh();
        }
    });
}

void RadioService::setBt(bool on) {
    enqueueOp([this, on] {
        if (stop_.load()) return;
        WinRtApartment apartment;
        if (apartment.initialized) {
            try {
                auto radios = Radio::GetRadiosAsync().get();
                for (auto const& r : radios)
                    if ((int)r.Kind() == 3) r.SetStateAsync(on ? RadioState::On : RadioState::Off).get();
            } catch (...) {
            }
        }
        if (!stop_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            refresh();
        }
    });
}

// ======================= 蓝牙 =======================
static std::vector<BtDevice> btPairedImpl() {
    std::vector<BtDevice> out;
    auto sel = BluetoothDevice::GetDeviceSelectorFromPairingState(true);
    auto found = DeviceInformation::FindAllAsync(sel, nullptr, DeviceInformationKind::AssociationEndpoint).get();
    for (auto const& info : found) {
        BtDevice d;
        d.id = info.Id();
        d.name = info.Name();
        if (d.name.empty()) d.name = L"蓝牙设备";
        try {
            d.paired = info.Pairing() != nullptr ? info.Pairing().IsPaired() : true;
        } catch (...) {
            d.paired = true;
        }
        try {
            auto dev = BluetoothDevice::FromIdAsync(d.id).get();
            if (dev) d.connected = dev.ConnectionStatus() == BluetoothConnectionStatus::Connected;
        } catch (...) {
        }
        out.push_back(d);
    }
    return out;
}

static std::vector<BtDevice> btScanImpl(double seconds) {
    std::vector<BtDevice> out;
    auto sel = BluetoothDevice::GetDeviceSelectorFromPairingState(false);
    auto watcher = DeviceInformation::CreateWatcher(sel, nullptr, DeviceInformationKind::AssociationEndpoint);
    std::mutex mx;
    std::condition_variable cv;
    bool done = false;
    std::vector<std::wstring> seen;
    watcher.Added([&](DeviceWatcher const&, winrt::Windows::Foundation::IInspectable const& args) {
        try {
            auto info = args.as<DeviceInformation>();
            std::wstring id = info.Id().c_str();
            if (!id.empty()) {
                std::lock_guard<std::mutex> lk(mx);
                if (std::find(seen.begin(), seen.end(), id) == seen.end()) {
                    seen.push_back(id);
                    BtDevice d;
                    d.id = id;
                    d.name = info.Name().c_str();
                    if (d.name.empty()) d.name = L"蓝牙设备";
                    out.push_back(d);
                }
            }
        } catch (...) {
        }
    });
    watcher.EnumerationCompleted([&](DeviceWatcher const&, winrt::Windows::Foundation::IInspectable const&) {
        std::lock_guard<std::mutex> lk(mx);
        done = true;
        cv.notify_all();
    });
    watcher.Start();
    {
        std::unique_lock<std::mutex> lk(mx);
        cv.wait_for(lk, std::chrono::milliseconds((int)((std::max)(2.0, seconds) * 1000.0)), [&] { return done; });
    }
    try {
        watcher.Stop();
    } catch (...) {
    }
    return out;
}

static std::wstring pairStatusText(int st) {
    switch (st) {
        case 0: return L"配对成功";
        case 1: return L"设备还没准备好，请让耳机进入配对模式后重试";
        case 2: return L"设备未配对";
        case 3: return L"该设备已经配对过";
        case 4: return L"设备拒绝连接";
        case 5: return L"配对已被取消";
        case 6: return L"蓝牙硬件异常";
        case 7: return L"认证超时";
        case 8: return L"系统不允许认证";
        case 9: return L"认证失败";
        case 10: return L"设备不支持可用的服务";
        case 11: return L"设备不支持配对";
        case 12: return L"拒绝访问（请检查蓝牙权限）";
        case 13: return L"认证数据无效";
        case 14: return L"重复配对请求";
        default: return L"配对失败（状态 " + std::to_wstring(st) + L"）";
    }
}

static std::pair<bool, std::wstring> btPairImpl(const std::wstring& id) {
    try {
        auto info = DeviceInformation::CreateFromIdAsync(id).get();
        if (!info || !info.Pairing()) return {false, L"设备已不可用，请重新扫描"};
        if (info.Pairing().IsPaired()) return {true, L"该设备已经配对"};
        auto res = info.Pairing().Custom().PairAsync(DevicePairingKinds::ConfirmOnly).get();
        int status = res ? (int)res.Status() : 19;
        bool ok = status == 0 || status == 3;
        return {ok, pairStatusText(status)};
    } catch (...) {
        return {false, L"配对失败"};
    }
}

void RadioService::loadPaired() {
    {
        std::lock_guard<std::mutex> lk(btMx_);
        btBusy_ = true;
        btHint_ = L"正在读取已配对设备…";
        btGen_++;
    }
    bool queued = enqueueOp([this] {
        if (stop_.load()) return;
        std::vector<BtDevice> v;
        bool ok = false;
        try {
            WinRtApartment apartment;
            if (apartment.initialized) {
                v = btPairedImpl();
                ok = true;
            }
        } catch (...) {
            ok = false;
        }
        std::lock_guard<std::mutex> lk(btMx_);
        if (ok) {
            paired_.clear();
            for (auto& d : v)
                if (!d.name.empty()) paired_.push_back(d);
            btBusy_ = false;
            btHint_ = paired_.empty() ? L"还没有配对设备" : (L"已配对 " + std::to_wstring(paired_.size()) + L" 个设备");
        } else {
            btBusy_ = false;
            btHint_ = L"读取已配对设备失败";
        }
        btGen_++;
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(btMx_);
        btBusy_ = false;
        btHint_ = L"后台任务队列已满，请稍后重试";
        btGen_++;
    }
}

void RadioService::scanBt() {
    {
        std::lock_guard<std::mutex> lk(btMx_);
        if (btBusy_) return;
        btBusy_ = true;
        nearby_.clear();
        btHint_ = L"正在扫描附近设备（最多 8 秒）…";
        btGen_++;
    }
    bool queued = enqueueOp([this] {
        if (stop_.load()) return;
        std::vector<BtDevice> v;
        bool ok = false;
        try {
            WinRtApartment apartment;
            if (apartment.initialized) {
                v = btScanImpl(8.0);
                ok = true;
            }
        } catch (...) {
            ok = false;
        }
        std::lock_guard<std::mutex> lk(btMx_);
        if (ok) {
            nearby_.clear();
            for (auto& d : v)
                if (!d.name.empty()) nearby_.push_back(d);
            btBusy_ = false;
            btHint_ = nearby_.empty() ? L"没有发现可配对设备：确认设备处于配对模式，且蓝牙已开启"
                                      : (L"发现 " + std::to_wstring(nearby_.size()) + L" 个可配对设备，点击即可配对");
        } else {
            btBusy_ = false;
            btHint_ = L"扫描失败";
        }
        btGen_++;
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(btMx_);
        btBusy_ = false;
        btHint_ = L"后台任务队列已满，请稍后重试";
        btGen_++;
    }
}

void RadioService::pairBt(const std::wstring& id) {
    std::wstring nm;
    {
        std::lock_guard<std::mutex> lk(btMx_);
        if (btBusy_) return;
        btBusy_ = true;
        for (auto& d : nearby_)
            if (d.id == id) nm = d.name;
        btHint_ = L"正在配对「" + nm + L"」，如系统弹出确认请点允许";
        btGen_++;
    }
    bool queued = enqueueOp([this, id] {
        if (stop_.load()) return;
        bool ok = false;
        std::wstring msg;
        try {
            WinRtApartment apartment;
            if (apartment.initialized) {
                auto r = btPairImpl(id);
                ok = r.first;
                msg = r.second;
            } else {
                msg = L"WinRT 初始化失败";
            }
        } catch (...) {
            msg = L"配对失败";
        }
        {
            std::lock_guard<std::mutex> lk(btMx_);
            btBusy_ = false;
            btHint_ = (ok ? L"配对成功：" : L"配对未完成：") + msg;
            btGen_++;
        }
        if (ok && !stop_.load()) {
            // 直接在同一后台任务内刷新已配对列表，避免从工作线程重入队列导致顺序不确定
            try {
                WinRtApartment apartment;
                if (apartment.initialized) {
                    auto v = btPairedImpl();
                    std::lock_guard<std::mutex> lk(btMx_);
                    paired_.clear();
                    for (auto& d : v)
                        if (!d.name.empty()) paired_.push_back(d);
                    btGen_++;
                }
            } catch (...) {
            }
        }
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(btMx_);
        btBusy_ = false;
        btHint_ = L"后台任务队列已满，请稍后重试";
        btGen_++;
    }
}

bool RadioService::btBusy() {
    std::lock_guard<std::mutex> lk(btMx_);
    return btBusy_;
}
std::vector<BtDevice> RadioService::paired() {
    std::lock_guard<std::mutex> lk(btMx_);
    return paired_;
}
std::vector<BtDevice> RadioService::nearby() {
    std::lock_guard<std::mutex> lk(btMx_);
    return nearby_;
}
std::wstring RadioService::btHint() {
    std::lock_guard<std::mutex> lk(btMx_);
    return btHint_;
}
int RadioService::btGen() {
    std::lock_guard<std::mutex> lk(btMx_);
    return btGen_;
}

// ======================= Wi-Fi =======================
static std::wstring regStr(HKEY root, const wchar_t* path, const wchar_t* name) {
    HKEY k = nullptr;
    std::wstring out;
    if (RegOpenKeyExW(root, path, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        wchar_t buf[512]{};
        DWORD sz = sizeof(buf) - 2, typ = 0;
        if (RegQueryValueExW(k, name, nullptr, &typ, (LPBYTE)buf, &sz) == ERROR_SUCCESS && typ == REG_SZ) out = buf;
        RegCloseKey(k);
    }
    return out;
}

static std::wstring locationHint() {
    const wchar_t* consent =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\location";
    std::wstring master = regStr(HKEY_LOCAL_MACHINE, consent, L"Value");
    std::wstring desk = regStr(HKEY_LOCAL_MACHINE, (std::wstring(consent) + L"\\NonPackaged").c_str(), L"Value");
    DWORD pol = 0, psz = sizeof(pol), ptyp = 0;
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\LocationAndSensors", 0, KEY_READ, &k) ==
        ERROR_SUCCESS) {
        RegQueryValueExW(k, L"DisableLocation", nullptr, &ptyp, (LPBYTE)&pol, &psz);
        RegCloseKey(k);
    }
    if (pol == 1) return L"位置服务被组策略禁用（需要管理员放开）";
    if (master == L"Deny") return L"「位置服务」总开关是关的";
    if (desk == L"Deny") return L"「让桌面应用访问你的位置」是关的";
    if (master.empty() || master == L"Prompt") return L"位置服务没有允许给桌面应用";
    return L"读取 Wi-Fi 列表需要开启位置服务";
}

static std::vector<std::wstring> savedWifiProfiles() {
    std::vector<std::wstring> out;
    HANDLE h = nullptr;
    DWORD neg = 0;
    if (WlanOpenHandle(2, nullptr, &neg, &h) != ERROR_SUCCESS || !h) return out;
    PWLAN_INTERFACE_INFO_LIST il = nullptr;
    if (WlanEnumInterfaces(h, nullptr, &il) == ERROR_SUCCESS && il && il->dwNumberOfItems > 0) {
        PWLAN_PROFILE_INFO_LIST pl = nullptr;
        if (WlanGetProfileList(h, &il->InterfaceInfo[0].InterfaceGuid, nullptr, &pl) == ERROR_SUCCESS && pl) {
            for (DWORD i = 0; i < pl->dwNumberOfItems; ++i) {
                std::wstring nm = pl->ProfileInfo[i].strProfileName;
                if (!nm.empty()) out.push_back(nm);
            }
            WlanFreeMemory(pl);
        }
        WlanFreeMemory(il);
    }
    WlanCloseHandle(h, nullptr);
    return out;
}

static void parseCurrentWifi(const std::wstring& text, std::wstring& ssid, int& signal) {
    ssid.clear();
    signal = -1;
    static const std::wregex reSsid(LR"(^\s*SSID\s*:\s*(.+?)\s*$)");
    static const std::wregex reSig(LR"((\d{1,3})\s*%)");
    for (const auto& ln : splitLines(text)) {
        std::wsmatch m;
        if (ssid.empty() && std::regex_match(ln, m, reSsid)) {
            ssid = m[1].str();
            continue;
        }
        if (signal < 0 && std::regex_search(ln, m, reSig)) signal = std::stoi(m[1].str());
    }
}

static std::vector<WifiNet> parseWifiNets(const std::wstring& text) {
    std::vector<WifiNet> out;
    static const std::wregex reSsid(LR"(^\s*SSID\s+\d+\s*:\s*(.*)$)");
    static const std::wregex reAuth(LR"(^\s*(?:身份验证|Authentication)\s*:\s*(.+?)\s*$)", std::regex::icase);
    static const std::wregex reSig(LR"((\d{1,3})\s*%)");
    WifiNet cur;
    bool has = false;
    auto push = [&] {
        if (!has) return;
        size_t a = cur.ssid.find_first_not_of(L" \t"), b = cur.ssid.find_last_not_of(L" \t");
        std::wstring nm = a == std::wstring::npos ? L"" : cur.ssid.substr(a, b - a + 1);
        if (nm.empty()) return;
        for (auto& n : out)
            if (n.ssid == nm) {
                n.signal = (std::max)(n.signal, cur.signal);
                if (n.auth.empty()) n.auth = cur.auth;
                return;
            }
        cur.ssid = nm;
        out.push_back(cur);
    };
    for (const auto& ln : splitLines(text)) {
        std::wsmatch m;
        if (std::regex_match(ln, m, reSsid)) {
            push();
            cur = WifiNet{};
            cur.ssid = m[1].str();
            has = true;
            continue;
        }
        if (!has) continue;
        if (cur.auth.empty() && std::regex_match(ln, m, reAuth)) {
            cur.auth = m[1].str();
            continue;
        }
        if (std::regex_search(ln, m, reSig)) cur.signal = (std::max)(cur.signal, std::stoi(m[1].str()));
    }
    push();
    return out;
}

static WifiScanResult wifiScanImpl() {
    WifiScanResult res;
    std::wstring itext = decodeText(runCapture(L"netsh wlan show interfaces", 10000));
    std::wstring curSsid;
    int curSig = -1;
    parseCurrentWifi(itext, curSsid, curSig);
    res.currentSsid = curSsid;
    res.currentSignal = curSig;
    std::wstring text = decodeText(runCapture(L"netsh wlan show networks mode=bssid", 12000));
    std::wstring low = lowerW(text);
    if (low.find(L"location permission") != std::wstring::npos || text.find(L"位置权限") != std::wstring::npos ||
        text.find(L"位置") != std::wstring::npos) {
        res.ok = false;
        res.needLocation = true;
        res.storedOnly = true;
        res.message = locationHint();
        for (const auto& s : savedWifiProfiles()) {
            WifiNet n;
            n.ssid = s;
            n.auth = L"已保存";
            n.saved = true;
            n.hasSignal = false;
            n.signal = 0;
            n.connected = !curSsid.empty() && s == curSsid;
            res.nets.push_back(n);
        }
        std::sort(res.nets.begin(), res.nets.end(), [](const WifiNet& a, const WifiNet& b) {
            if (a.connected != b.connected) return a.connected;
            return lowerW(a.ssid) < lowerW(b.ssid);
        });
        return res;
    }
    if (low.find(L"wlansvc") != std::wstring::npos || text.find(L"无线自动配置") != std::wstring::npos) {
        res.message = L"无线自动配置服务（WlanSvc）没有运行";
        return res;
    }
    std::wstring ilow = lowerW(itext);
    if (low.find(L"software off") != std::wstring::npos || ilow.find(L"software off") != std::wstring::npos ||
        (itext.find(L"软件") != std::wstring::npos && itext.find(L"关闭") != std::wstring::npos)) {
        res.message = L"无线网卡处于「软件关闭」状态，先打开 WLAN 开关";
        return res;
    }
    if (text.empty()) {
        res.message = L"读取 Wi-Fi 列表失败（无线网卡可能已关闭）";
        return res;
    }
    res.nets = parseWifiNets(text);
    for (auto& n : res.nets) n.connected = !curSsid.empty() && n.ssid == curSsid;
    std::sort(res.nets.begin(), res.nets.end(), [](const WifiNet& a, const WifiNet& b) {
        if (a.connected != b.connected) return a.connected;
        if (a.signal != b.signal) return a.signal > b.signal;
        return lowerW(a.ssid) < lowerW(b.ssid);
    });
    res.ok = true;
    return res;
}

void RadioService::wifiScan() {
    {
        std::lock_guard<std::mutex> lk(wifiMx_);
        if (wifiLoading_) return;
        wifiLoading_ = true;
        wifiGen_++;
    }
    bool queued = enqueueOp([this] {
        if (stop_.load()) return;
        WifiScanResult r;
        try {
            r = wifiScanImpl();
        } catch (...) {
            r.ok = false;
            r.message = L"读取 Wi-Fi 列表失败";
        }
        {
            std::lock_guard<std::mutex> lk(wifiMx_);
            wifiRes_ = r;
            wifiLoading_ = false;
            wifiGen_++;
        }
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(wifiMx_);
        wifiLoading_ = false;
        wifiRes_.message = L"后台任务队列已满，请稍后重试";
        wifiGen_++;
    }
}

void RadioService::wifiConnect(const std::wstring& ssid) {
    {
        std::lock_guard<std::mutex> lk(wifiMx_);
        wifiLoading_ = true;
        wifiGen_++;
    }
    bool queued = enqueueOp([this, ssid] {
        if (stop_.load()) return;
        std::wstring msg;
        bool ok = false;
        try {
            std::wstring chk = decodeText(runCapture(L"netsh wlan show profile name=\"" + ssid + L"\"", 8000));
            std::wstring cmd = L"netsh wlan connect name=\"" + ssid + L"\"";
            std::wstring text = decodeText(runCapture(cmd, 15000));
            std::wstring lowx = lowerW(text);
            if (text.find(L"成功") != std::wstring::npos || lowx.find(L"success") != std::wstring::npos) {
                ok = true;
                msg = L"正在连接「" + ssid + L"」";
            } else {
                msg = L"连接「" + ssid + L"」失败";
                if (chk.empty()) msg = L"「" + ssid + L"」还没有保存过密码，请先在系统设置里连接一次";
            }
        } catch (...) {
            msg = L"连接失败";
        }
        {
            std::lock_guard<std::mutex> lk(wifiMx_);
            wifiRes_.message = msg;
            // 连接命令结果短暂展示：下一次扫描会覆盖
            wifiLoading_ = false;
            wifiGen_++;
        }
        if (!stop_.load()) refresh();
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(wifiMx_);
        wifiLoading_ = false;
        wifiRes_.message = L"后台任务队列已满，请稍后重试";
        wifiGen_++;
    }
}

void RadioService::wifiDisconnect() {
    {
        std::lock_guard<std::mutex> lk(wifiMx_);
        wifiLoading_ = true;
        wifiGen_++;
    }
    bool queued = enqueueOp([this] {
        if (stop_.load()) return;
        decodeText(runCapture(L"netsh wlan disconnect", 10000));
        {
            std::lock_guard<std::mutex> lk(wifiMx_);
            wifiRes_.message = L"已断开 Wi-Fi";
            wifiLoading_ = false;
            wifiGen_++;
        }
        if (!stop_.load()) refresh();
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(wifiMx_);
        wifiLoading_ = false;
        wifiRes_.message = L"后台任务队列已满，请稍后重试";
        wifiGen_++;
    }
}

bool RadioService::wifiLoading() {
    std::lock_guard<std::mutex> lk(wifiMx_);
    return wifiLoading_;
}
WifiScanResult RadioService::wifiResult() {
    std::lock_guard<std::mutex> lk(wifiMx_);
    return wifiRes_;
}
int RadioService::wifiGen() {
    std::lock_guard<std::mutex> lk(wifiMx_);
    return wifiGen_;
}