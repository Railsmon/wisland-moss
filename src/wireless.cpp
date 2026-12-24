#include "wireless.h"

#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <objbase.h>

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

namespace {

const GUID kGuidBtClass = {0xe0cbf06c, 0xcd8b, 0x4647, {0xbb, 0x8a, 0x26, 0x3b, 0x43, 0xf0, 0xf9, 0x74}};
const GUID kGuidHid = {0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};

const DEVPROPKEY kPkBtBattery = {{0x104EA319, 0x6EE2, 0x4701, {0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5}}, 2};
const DEVPROPKEY kPkBthBattery2 = {{0x49CD1F76, 0x5626, 0x4B17, {0xA4, 0xE8, 0x18, 0xB4, 0xAA, 0x1A, 0x22, 0x13}}, 10};
const DEVPROPKEY kPkBtAddr = {{0x2BD67D8B, 0x8BEB, 0x48D5, {0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A}}, 1};
const DEVPROPKEY kPkConnected = {{0x83DA6326, 0x97A6, 0x4088, {0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29}}, 15};
const DEVPROPKEY kPkFriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
const DEVPROPKEY kPkDeviceDesc = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 2};
const DEVPROPKEY kPkDeviceClass = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 9};
const DEVPROPKEY kPkName = {{0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}}, 10};

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool propInt(HDEVINFO hdev, SP_DEVINFO_DATA& di, const DEVPROPKEY& key, int& out) {
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    BYTE buf[16]{};
    if (!SetupDiGetDevicePropertyW(hdev, &di, &key, &type, buf, sizeof(buf), &size, 0)) return false;
    if (type == DEVPROP_TYPE_UINT32) {
        out = (int)*(UINT32*)buf;
        return true;
    }
    if (type == DEVPROP_TYPE_INT32) {
        out = *(INT32*)buf;
        return true;
    }
    if (type == DEVPROP_TYPE_BOOLEAN) {
        out = buf[0] ? 1 : 0;
        return true;
    }
    if (type == DEVPROP_TYPE_UINT16) {
        out = (int)*(UINT16*)buf;
        return true;
    }
    if (type == DEVPROP_TYPE_UINT64) {
        out = (int)*(UINT64*)buf;
        return true;
    }
    if (type == DEVPROP_TYPE_BYTE) {
        out = buf[0];
        return true;
    }
    return false;
}

bool propIntOpt(HDEVINFO hdev, SP_DEVINFO_DATA& di, const DEVPROPKEY& key, int& out) {
    int v = 0;
    if (!propInt(hdev, di, key, v)) return false;
    out = v;
    return true;
}

std::wstring propStr(HDEVINFO hdev, SP_DEVINFO_DATA& di, const DEVPROPKEY& key) {
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    SetupDiGetDevicePropertyW(hdev, &di, &key, &type, nullptr, 0, &size, 0);
    if (size < sizeof(wchar_t) || size > 4096) return L"";
    std::wstring s(size / sizeof(wchar_t), L'\0');
    if (!SetupDiGetDevicePropertyW(hdev, &di, &key, &type, (PBYTE)s.data(), size, &size, 0)) return L"";
    if (type != DEVPROP_TYPE_STRING) return L"";
    s.resize(wcsnlen(s.c_str(), s.size()));
    return s;
}

std::wstring cleanName(std::wstring s) {
    // 去掉首尾空白
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    // 去掉 (…)、(…) 形式的尾部注记，例如 "AirPods (Hands-Free)"
    try {
        static const std::wregex paren(L"\\s*[\\(（][^\\)）]*(hand|stereo|avrcp|audio|bt|hid|2\\.4|wireless|dongle|receiver|免提|立体声|音频|蓝牙|无线)[^\\)）]*[\\)）]\\s*$",
                                       std::regex::icase | std::regex::ECMAScript);
        static const std::wregex suffix(L"\\s+(hands[- ]?free|stereo|avrcp|a2dp|hfp|audio|bluetooth|bt|wireless|2\\.4\\s*gh?z?|2\\.4g|dongle|receiver|usb|le|hid|mouse|mice|keyboard|keypad|headset|headphones?|耳机|音箱|键盘|鼠标|免提|立体声|音频|蓝牙|无线)\\s*$",
                                         std::regex::icase | std::regex::ECMAScript);
        for (int i = 0; i < 8; ++i) {
            std::wstring t = std::regex_replace(s, paren, L"");
            t = std::regex_replace(t, suffix, L"");
            while (!t.empty() && iswspace(t.back())) t.pop_back();
            while (!t.empty() && iswspace(t.front())) t.erase(t.begin());
            if (t == s) break;
            s = t;
        }
    } catch (...) {
    }
    return s;
}

const wchar_t* const kMouseBrands[] = {
    L"罗技", L"logitech", L"g502", L"g304", L"g102", L"gpro", L"razer", L"雷蛇", L"血手幽灵", L"bloody", L"贱驴",
    L"james donkey", L"新贵", L"newmen", L"钛度", L"狼派", L"富勒", L"fuhlen", L"摩豹", L"motospeed", L"雷神",
    L"thunderobot", L"apple", L"苹果", L"magic mouse", L"迈从", L"maicong", L"mchose", L"machenike", L"ajazz",
    L"黑爵", L"roccat", L"冰豹", L"madcatz", L"美加狮", L"pulsar", L"lamzu", L"attack shark", L"hp", L"惠普",
    L"lenovo", L"联想", L"dell", L"戴尔", L"asus", L"华硕", L"msi", L"微星", L"steelseries", L"赛睿", L"corsair",
    L"海盗船", L"logi", L"vxe", L"atk"};
const wchar_t* const kKeyboardBrands[] = {
    L"keychron", L"hhkb", L"ikbc", L"ganss", L"高斯", L"varmilo", L"阿米洛", L"filco", L"斐尔可", L"leopold",
    L"利奥博德", L"durgod", L"杜伽", L"niz", L"宁芝", L"cherry", L"樱桃", L"realforce", L"燃风", L"腹灵", L"vgn",
    L"狼蛛", L"aula", L"魔极客", L"akko", L"艾酷", L"g915", L"g913", L"黑寡妇", L"huntsman", L"k70", L"apex",
    L"cooler master", L"酷冷至尊", L"凌豹", L"lingbao", L"royal kludge", L"kzzi", L"珂芝", L"pmo", L"wave 75",
    L"wave75"};
const wchar_t* const kGamepadBrands[] = {
    L"xbox", L"controller", L"gamepad", L"dualsense", L"dualshock", L"switch", L"手柄", L"北通", L"飞智", L"致动",
    L"小鸡", L"任天堂", L"nintendo", L"8bitdo", L"八位堂", L"拳霸", L"莱仕达", L"墨将", L"谷粒", L"gulikit",
    L"良值", L"powera", L"hori"};
const wchar_t* const kHeadsetBrands[] = {
    L"head", L"airpods", L"buds", L"ear", L"audio", L"headset", L"bose", L"sony", L"wh-", L"wf-", L"耳机", L"音箱",
    L"音频", L"edifier", L"漫步者", L"hecate", L"xiaomi", L"小米", L"redmi", L"红米", L"qcy", L"huawei", L"华为",
    L"honor", L"荣耀", L"oppo", L"vivo", L"魅族", L"万魔", L"1more", L"soundcore", L"声阔", L"baseus", L"倍思",
    L"绿联", L"ugreen"};

bool anyIn(const std::wstring& low, const wchar_t* const* list, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (low.find(list[i]) != std::wstring::npos) return true;
    return false;
}
#define ANY(low, arr) anyIn(low, arr, sizeof(arr) / sizeof(arr[0]))

std::string guessKind(const std::wstring& name, const std::wstring& cls) {
    std::wstring low = lower(name + L" " + cls);
    static const wchar_t* kKb[] = {L"keyboard", L"键盘", L"keypad", L"keychron", L"hhkb"};
    static const wchar_t* kGp[] = {L"gamepad", L"controller", L"手柄", L"joystick", L"摇杆"};
    static const wchar_t* kHs[] = {L"headset", L"headphone", L"airpods", L"buds", L"ear", L"audio", L"耳机", L"音箱", L"音频", L"hecate"};
    static const wchar_t* kMs[] = {L"mouse", L"鼠标", L"trackpad", L"触控", L"mice"};
    if (ANY(low, kKb)) return "keyboard";
    if (ANY(low, kGp)) return "gamepad";
    if (ANY(low, kHs)) return "headset";
    if (ANY(low, kMs)) return "mouse";
    if (ANY(low, kMouseBrands)) return "mouse";
    if (ANY(low, kKeyboardBrands)) return "keyboard";
    if (ANY(low, kGamepadBrands)) return "gamepad";
    if (ANY(low, kHeadsetBrands)) return "headset";
    return "device";
}
#undef ANY

std::wstring rawName(HDEVINFO hdev, SP_DEVINFO_DATA& di) {
    std::wstring n = propStr(hdev, di, kPkFriendlyName);
    if (n.empty()) n = propStr(hdev, di, kPkName);
    if (n.empty()) n = propStr(hdev, di, kPkDeviceDesc);
    return n;
}

std::wstring normAddr(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        wchar_t l = (wchar_t)towlower(c);
        if ((l >= L'0' && l <= L'9') || (l >= L'a' && l <= L'f')) o.push_back(l);
    }
    return o;
}

struct BtRow {
    std::wstring name;
    int pct = 0;
    std::string kind;
    std::wstring addr;
    int conn = 0;
    int rank = 0;
};

void scanBt(std::vector<WDev>& out, std::set<std::wstring>& names) {
    HDEVINFO hdev = SetupDiGetClassDevsW(&kGuidBtClass, nullptr, nullptr, DIGCF_PRESENT);
    if (hdev == INVALID_HANDLE_VALUE || !hdev) return;
    std::vector<BtRow> rows;
    SP_DEVINFO_DATA di{};
    di.cbSize = sizeof(di);
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(hdev, idx, &di); ++idx) {
        int b1 = 0, b2 = 0;
        bool h1 = propIntOpt(hdev, di, kPkBtBattery, b1);
        bool h2 = propIntOpt(hdev, di, kPkBthBattery2, b2);
        int pct = -1, rank = 0;
        if (h1 && b1 >= 0 && b1 <= 100) {
            pct = b1; rank = 3;
        } else if (h2 && b2 >= 0 && b2 <= 100) {
            pct = b2; rank = 2;
        }
        if (pct < 0) continue;
        std::wstring rn = rawName(hdev, di);
        if (rn.empty()) continue;
        BtRow r;
        r.name = cleanName(rn);
        r.pct = pct;
        r.kind = guessKind(r.name, propStr(hdev, di, kPkDeviceClass));
        r.addr = propStr(hdev, di, kPkBtAddr);
        int conn = 0;
        propIntOpt(hdev, di, kPkConnected, conn);
        r.conn = conn;
        r.rank = rank;
        rows.push_back(std::move(r));
    }

    bool need = false;
    for (auto& r : rows)
        if (!r.conn) need = true;
    std::set<std::wstring> liveAddrs, liveNames;
    if (need) {
        SP_DEVINFO_DATA d2{};
        d2.cbSize = sizeof(d2);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(hdev, idx, &d2); ++idx) {
            int c = 0;
            if (!propIntOpt(hdev, d2, kPkConnected, c) || !c) continue;
            std::wstring a = propStr(hdev, d2, kPkBtAddr);
            if (!a.empty()) liveAddrs.insert(normAddr(a));
            std::wstring n = rawName(hdev, d2);
            if (!n.empty()) liveNames.insert(lower(n));
        }
    }
    SetupDiDestroyDeviceInfoList(hdev);

    std::map<std::wstring, BtRow> byKey;
    std::vector<std::wstring> order;
    for (auto& r : rows) {
        if (!r.conn) {
            std::wstring ka = normAddr(r.addr);
            if (!ka.empty()) {
                if (!liveAddrs.count(ka)) continue;
            } else if (!liveNames.count(lower(r.name))) {
                continue;
            }
        }
        std::wstring key = normAddr(r.addr);
        if (key.empty()) key = lower(r.name);
        auto it = byKey.find(key);
        if (it == byKey.end() || r.rank > it->second.rank) {
            if (it == byKey.end()) order.push_back(key);
            byKey[key] = r;
        }
    }
    for (auto& k : order) {
        auto& r = byKey[k];
        if (r.name.empty()) continue;
        if (names.count(lower(r.name))) continue;
        names.insert(lower(r.name));
        WDev d;
        d.name = r.name;
        d.pct = r.pct;
        d.charging = false;
        d.addr = r.addr;
        d.kind = r.kind;
        out.push_back(std::move(d));
    }
}

HANDLE openHid(const std::wstring& path, DWORD access) {
    DWORD accs[3] = {access, GENERIC_READ, 0};
    int n = (access != 0) ? 3 : 1;
    for (int i = 0; i < n; ++i) {
        HANDLE h = CreateFileW(path.c_str(), accs[i], FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    return INVALID_HANDLE_VALUE;
}

HANDLE openHidOverlapped(const std::wstring& path, DWORD access) {
    DWORD accs[3] = {access, GENERIC_READ, 0};
    int n = (access != 0) ? 3 : 1;
    for (int i = 0; i < n; ++i) {
        HANDLE h = CreateFileW(path.c_str(), accs[i], FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    return INVALID_HANDLE_VALUE;
}

bool hidWrite(HANDLE h, const std::vector<BYTE>& data, DWORD timeoutMs) {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return false;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    DWORD written = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &written, &ov);
    if (!ok) {
        if (GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(ev);
            return false;
        }
        if (WaitForSingleObject(ev, timeoutMs) != WAIT_OBJECT_0) {
            CancelIo(h);
            CloseHandle(ev);
            return false;
        }
        ok = GetOverlappedResult(h, &ov, &written, FALSE);
    }
    CloseHandle(ev);
    return ok != FALSE;
}

bool hidRead(HANDLE h, DWORD length, DWORD timeoutMs, std::vector<BYTE>& out) {
    out.clear();
    if (length == 0 || length > 65536) return false;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return false;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    std::vector<BYTE> buf(length, 0);
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf.data(), length, &got, &ov);
    if (!ok) {
        if (GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(ev);
            return false;
        }
        if (WaitForSingleObject(ev, timeoutMs) != WAIT_OBJECT_0) {
            CancelIo(h);
            CloseHandle(ev);
            return false;
        }
        ok = GetOverlappedResult(h, &ov, &got, FALSE);
    }
    CloseHandle(ev);
    if (!ok || got == 0) return false;
    buf.resize(got);
    out = std::move(buf);
    return true;
}

std::string wideToUtf8(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n);
    return out;
}

// ---------------- 2.4G 私有协议读取 + 休眠缓存（对齐原版 services/wireless.py） ----------------

struct HidIface {
    std::wstring path;
    int vid = 0, pid = 0;
    std::wstring prod;
    USHORT up = 0, u = 0;
    ULONG inLen = 0, outLen = 0, featLen = 0;
};

struct VendorDev {
    std::wstring name;
    int pct = 0;
    std::string kind;
    bool charging = false;
    std::string addr;  // "24g:vid:pid[:dev]"
};

struct CacheItem {
    std::wstring name;
    int pct = 0;
    std::string kind;
    bool charging = false;
    long long ts = 0;
};

std::wstring cacheFilePath() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p = exe;
    size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) p.resize(slash);
    p += L"\\data";
    CreateDirectoryW(p.c_str(), nullptr);
    return p + L"\\wireless_cache.json";
}

std::map<std::string, CacheItem>& load24gCache() {
    static bool loaded = false;
    static std::map<std::string, CacheItem> cache;
    if (loaded) return cache;
    loaded = true;
    std::ifstream f(cacheFilePath(), std::ios::binary);
    if (!f) return cache;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> parts;
        size_t st = 0;
        for (;;) {
            size_t t = line.find('\t', st);
            parts.push_back(line.substr(st, t == std::string::npos ? std::string::npos : t - st));
            if (t == std::string::npos) break;
            st = t + 1;
        }
        if (parts.size() < 6) continue;
        CacheItem it;
        it.name = utf8ToWide(parts[1]);
        try {
            it.pct = std::stoi(parts[2]);
            it.kind = parts[3];
            it.charging = parts[4] == "1";
            it.ts = std::stoll(parts[5]);
        } catch (...) {
            continue;
        }
        cache[parts[0]] = it;
    }
    return cache;
}

void save24gCache() {
    auto& cache = load24gCache();
    std::ofstream f(cacheFilePath(), std::ios::binary | std::ios::trunc);
    if (!f) return;
    for (auto& kv : cache) {
        f << kv.first << '\t' << wideToUtf8(kv.second.name) << '\t' << kv.second.pct << '\t' << kv.second.kind
          << '\t' << (kv.second.charging ? 1 : 0) << '\t' << kv.second.ts << '\n';
    }
}

VendorDev record24g(const std::string& key, VendorDev dev) {
    auto& cache = load24gCache();
    CacheItem it;
    it.name = dev.name;
    it.pct = dev.pct;
    it.kind = dev.kind;
    it.charging = dev.charging;
    it.ts = (long long)time(nullptr);
    cache[key] = it;
    save24gCache();
    return dev;
}

bool cached24g(const std::string& key, const std::wstring& fallbackName, const std::string& fallbackKind, VendorDev& out) {
    auto& cache = load24gCache();
    auto it = cache.find(key);
    if (it == cache.end()) return false;
    if ((long long)time(nullptr) - it->second.ts > 24 * 3600) return false;
    int pct = it->second.pct;
    if (pct < 0 || pct > 100) return false;
    out.name = it->second.name.empty() ? fallbackName : it->second.name;
    out.pct = pct;
    out.kind = it->second.kind.empty() ? fallbackKind : it->second.kind;
    out.addr = key;
    out.charging = it->second.charging;
    return true;
}

std::string addr24g(const HidIface& ic) {
    char buf[64];
    snprintf(buf, sizeof(buf), "24g:%04x:%04x", ic.vid, ic.pid);
    return buf;
}

// MCHOSE Realtek 2.4G 鼠标（5253:* / 3837:100x）
// 返回 0=未识别 1=成功 2=休眠
int probeMchose(const HidIface& ic, VendorDev& out) {
    if (ic.featLen < 15) return 0;
    HANDLE h = openHid(ic.path, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ret = 0;
    size_t len = ic.featLen;
    std::vector<BYTE> pkt(len, 0xFF);
    pkt[0] = 0x12;
    pkt[1] = (BYTE)(0x06 ^ 0xFF);
    if (HidD_SetFeature(h, pkt.data(), (DWORD)len)) {
        for (int k = 0; k < 4; ++k) {
            Sleep(25);
            std::vector<BYTE> rbuf(len, 0);
            rbuf[0] = 0x12;
            if (!HidD_GetFeature(h, rbuf.data(), (DWORD)len)) continue;
            if (rbuf[0] != 0x12 || rbuf[1] != (BYTE)(0x06 ^ 0xFF)) continue;
            BYTE payload[11];
            bool any = false;
            for (int i = 0; i < 11; ++i) {
                payload[i] = (BYTE)(rbuf[2 + i] ^ 0xFF);
                if (payload[i]) any = true;
            }
            if (!any) {
                ret = 2;
                break;
            }
            int pct = payload[9];
            if (pct >= 0 && pct <= 100) {
                out.name = cleanName(ic.prod.empty() ? L"MCHOSE Mouse" : ic.prod);
                out.pct = pct;
                out.kind = "mouse";
                out.charging = payload[10] != 0;
                out.addr = addr24g(ic);
                ret = 1;
            }
            break;
        }
    }
    CloseHandle(h);
    return ret;
}

// MCHOSE Nordic 新方案鼠标（0x3837 0x4D 协议）
int probeMchoseModern(const HidIface& ic, VendorDev& out) {
    if (ic.outLen < 16 || ic.inLen < 22) return 0;
    HANDLE h = openHidOverlapped(ic.path, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ret = 0;
    std::vector<BYTE> tmp;
    while (hidRead(h, ic.inLen, 15, tmp)) {
    }
    std::vector<BYTE> req(ic.outLen, 0);
    const BYTE head[8] = {0x4D, 0x01, 0x01, 0x00, 0x00, 0x09, 0x00, 0x00};
    memcpy(req.data(), head, 8);
    BYTE c = 0;
    for (int i = 2; i < 8; ++i) c ^= req[i];
    req[8] = c;
    if (hidWrite(h, req, 250)) {
        ULONGLONG deadline = GetTickCount64() + 550;
        while (GetTickCount64() < deadline) {
            std::vector<BYTE> r;
            if (!hidRead(h, ic.inLen, 150, r) || r.size() < 10 || r[0] != 0x4D || r[1] != 0x01 || r[4] != 0x00 ||
                r[5] != 0x09)
                continue;
            size_t dlen = r[3];
            if (dlen == 1 && r[8] == 0xFF) {
                ret = 2;
                break;
            }
            if (dlen >= 13 && r.size() >= 8 + dlen) {
                const BYTE* data = r.data() + 8;
                if (data[10] == 0) {
                    ret = 2;
                    break;
                }
                int pct = data[12];
                if (pct >= 0 && pct <= 100) {
                    out.name = cleanName(ic.prod.empty() ? L"MCHOSE Mouse" : ic.prod);
                    out.pct = pct;
                    out.kind = "mouse";
                    out.charging = data[11] == 1;
                    out.addr = addr24g(ic);
                    ret = 1;
                }
                break;
            }
        }
    }
    CloseHandle(h);
    return ret;
}

const std::map<std::string, std::wstring>& byModels() {
    static const std::map<std::string, std::wstring> m = {
        {std::string("\x03\x00\x00\x00\x02\x1c", 6), L"MCHOSE G87"},
        {std::string("\x03\x00\x00\x00\x00\x77", 6), L"MCHOSE K99"},
        {std::string("\x03\x00\x00\x00\x01\xdf", 6), L"MCHOSE K99 V2"},
        {std::string("\x03\x00\x00\x00\x01\x32", 6), L"MCHOSE G98"},
        {std::string("\x03\x00\x00\x00\x00\xd6", 6), L"MCHOSE X75"},
        {std::string("\x0a\x00\x00\x00\x00\x03", 6), L"MCHOSE G98 Pro"},
        {std::string("\x03\x00\x00\x00\x01\xc6", 6), L"MCHOSE X75 V2"},
        {std::string("\x03\x00\x00\x00\x01\x15", 6), L"MCHOSE G75 Pro"},
        {std::string("\x0a\x00\x00\x00\x00\x18", 6), L"MCHOSE G98 V2"},
        {std::string("\x0a\x00\x00\x00\x00\x2b", 6), L"MCHOSE UT98"},
        {std::string("\x0a\x00\x00\x00\x00\x01", 6), L"MCHOSE Z75"},
        {std::string("\x0a\x00\x00\x00\x00\x09", 6), L"MCHOSE Z75S"},
        {std::string("\x03\x00\x00\x00\x01\xc7", 6), L"MCHOSE KX75"},
        {std::string("\x03\x00\x00\x00\x01\x74", 6), L"MCHOSE GX87"},
        {std::string("\x03\x00\x00\x00\x01\xed", 6), L"MCHOSE GX87 V2"},
        {std::string("\x03\x00\x00\x00\x01\x35", 6), L"MCHOSE K87"},
        {std::string("\x03\x00\x00\x00\x03\x35", 6), L"MCHOSE G75 V2"},
        {std::string("\x0a\x00\x00\x00\x00\x34", 6), L"MCHOSE G87 V2"},
        {std::string("\x03\x00\x00\x00\x00\x6a", 6), L"Redragon Horus Pro"},
        {std::string("\x03\x00\x00\x00\x03\xda", 6), L"Redragon Horus Pro V2"},
    };
    return m;
}

// Compx / BY 2.4G 键盘接收器（20 字节报告 0x13 cmd 0x4A）
int probeByKeyboard(const HidIface& ic, VendorDev& out) {
    if (ic.inLen < 20 || ic.outLen < 20) return 0;
    HANDLE h = openHidOverlapped(ic.path, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ret = 0;
    std::vector<BYTE> tmp;
    while (hidRead(h, ic.inLen, 15, tmp)) {
    }
    auto exchange = [&](BYTE cmd, ULONGLONG deadlineMs, std::vector<BYTE>& res) -> bool {
        for (int pkts = 0; pkts < 2; ++pkts) {
            ULONGLONG now = GetTickCount64();
            if (now >= deadlineMs) break;
            std::vector<BYTE> req(ic.outLen, 0);
            req[0] = 0x13;
            req[1] = cmd;
            req[2] = (BYTE)pkts;
            unsigned sum = 0;
            for (int i = 0; i < 19; ++i) sum += req[i];
            req[19] = (BYTE)(sum & 0xFF);
            if (!hidWrite(h, req, 250)) return false;
            ULONGLONG subEnd = (std::min)(deadlineMs, GetTickCount64() + 380);
            while (GetTickCount64() < subEnd) {
                std::vector<BYTE> r;
                if (!hidRead(h, ic.inLen, 120, r) || r.size() < 20 || r[0] != 0x13 || (r[1] & 0x7F) != cmd) continue;
                bool any = false;
                for (int i = 4; i < 19; ++i)
                    if (r[i]) any = true;
                if (!any) continue;
                unsigned s2 = 0;
                for (int i = 0; i < 19; ++i) s2 += r[i];
                bool okSum = r[19] == (BYTE)(s2 & 0xFF);
                bool okMchose = (r[19] == 0 && r[2] == 1 && r[3] == 0);
                if (okSum || okMchose) {
                    res = r;
                    return true;
                }
            }
        }
        return false;
    };
    std::vector<BYTE> r;
    if (!exchange(0x4A, GetTickCount64() + 780, r)) {
        CloseHandle(h);
        return 2;  // asleep
    }
    int pct = r[5];
    if (pct < 1 || pct > 100) {
        CloseHandle(h);
        return 2;
    }
    bool charging = (r[6] & 0xF0) != 0;
    std::wstring name = ic.prod;
    std::wstring low = lower(name);
    if (name.empty() || low.find(L"2.4g") != std::wstring::npos || low.find(L"wireless") != std::wstring::npos) {
        std::vector<BYTE> rm;
        if (exchange(0x05, GetTickCount64() + 350, rm) && rm.size() >= 11) {
            for (int off : {5, 4}) {
                if (off + 6 > (int)rm.size()) continue;
                std::string k((const char*)rm.data() + off, 6);
                auto it = byModels().find(k);
                if (it != byModels().end()) {
                    name = it->second;
                    break;
                }
            }
        }
    }
    std::wstring clean = cleanName(name);
    std::wstring cl = lower(clean);
    if (clean.empty() || cl == L"2.4g" || cl == L"2.4g wireless receiver" || cl == L"wireless receiver" ||
        cl == L"无线设备")
        clean = L"2.4G 无线键盘";
    out.name = clean;
    out.pct = pct;
    out.kind = "keyboard";
    out.charging = charging;
    out.addr = addr24g(ic);
    ret = 1;
    CloseHandle(h);
    return ret;
}

// Compx / Kysona / ATK / VXE / Pulsar / Redragon 2.4G 鼠标（17 字节报告 0x08 cmd 0x04）
int probeCompxMouse(const HidIface& ic, VendorDev& out) {
    if (ic.inLen < 17 || ic.outLen < 17) return 0;
    HANDLE h = openHidOverlapped(ic.path, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ret = 0;
    std::vector<BYTE> tmp;
    while (hidRead(h, ic.inLen, 15, tmp)) {
    }
    std::vector<BYTE> req((std::max)((ULONG)17, ic.outLen), 0);
    req[0] = 0x08;
    req[1] = 0x04;
    unsigned sum = 0;
    for (int i = 0; i < 16; ++i) sum += req[i];
    req[16] = (BYTE)((0x55 - (int)sum) & 0xFF);
    if (hidWrite(h, req, 200)) {
        ULONGLONG deadline = GetTickCount64() + 450;
        while (GetTickCount64() < deadline) {
            std::vector<BYTE> r;
            if (!hidRead(h, ic.inLen, 140, r) || r.size() < 17 || r[0] != 0x08 || (r[1] & 0x7F) != 0x04) continue;
            if (r[5] == 0) {
                ret = 2;
                break;
            }
            int pct = r[6];
            if (pct >= 1 && pct <= 100) {
                std::wstring clean = cleanName(ic.prod.empty() ? L"无线鼠标" : ic.prod);
                std::wstring cl = lower(clean);
                if (cl == L"2.4g wireless receiver" || cl == L"wireless receiver") clean = L"2.4G 无线鼠标";
                out.name = clean;
                out.pct = pct;
                out.kind = "mouse";
                out.charging = r[7] == 1;
                out.addr = addr24g(ic);
                ret = 1;
                break;
            }
        }
    }
    if (ret == 0) ret = 2;  // 原版探测超时也按休眠处理，让缓存兜底
    CloseHandle(h);
    return ret;
}

// Logitech Unifying / Bolt / LIGHTSPEED HID++ 2.4G 设备电量读取（只读查询）
std::vector<VendorDev> probeLogitech(const HidIface& ic) {
    std::vector<VendorDev> found;
    if ((ic.up != 0xFF00 && ic.up != 0xFF43) || ic.outLen < 7 || ic.inLen < 7) return found;
    HANDLE h = openHidOverlapped(ic.path, GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return found;
    std::vector<BYTE> tmp;
    while (hidRead(h, ic.inLen, 10, tmp)) {
    }
    BYTE rid = (ic.up == 0xFF00 && ic.outLen >= 20) ? 0x11 : 0x10;
    ULONG pktLen = rid == 0x11 ? 20 : 7;
    if (ic.outLen < pktLen) {
        CloseHandle(h);
        return found;
    }
    auto xfer = [&](BYTE devIdx, BYTE featIdx, BYTE fn, const std::vector<BYTE>& args, std::vector<BYTE>& res) -> bool {
        std::vector<BYTE> pkt(ic.outLen, 0);
        pkt[0] = rid;
        pkt[1] = devIdx;
        pkt[2] = featIdx;
        pkt[3] = fn;
        for (size_t i = 0; i < args.size() && 4 + i < pktLen; ++i) pkt[4 + i] = args[i];
        if (!hidWrite(h, pkt, 120)) return false;
        ULONGLONG end = GetTickCount64() + 160;
        while (GetTickCount64() < end) {
            std::vector<BYTE> r;
            if (!hidRead(h, ic.inLen, 80, r) || r.size() < 7) continue;
            if ((r[0] == 0x10 || r[0] == 0x11) && r[1] == devIdx && (r[2] == featIdx || r[2] == 0xFF)) {
                if (r[2] == 0xFF) return false;
                res = r;
                return true;
            }
        }
        return false;
    };
    std::wstring prod = ic.prod.empty() ? L"Logitech" : ic.prod;
    for (int di = 0; di < 3; ++di) {
        BYTE devIdx = di == 0 ? 0x01 : (di == 1 ? 0x02 : 0xFF);
        std::vector<BYTE> rRoot;
        WORD feat = 0x1004;
        if (!xfer(devIdx, 0x00, 0x01, {0x10, 0x04}, rRoot) || rRoot[4] == 0) {
            feat = 0x1000;
            if (!xfer(devIdx, 0x00, 0x01, {0x10, 0x00}, rRoot) || rRoot[4] == 0) continue;
        }
        BYTE batIdx = rRoot[4];
        std::vector<BYTE> rBat;
        VendorDev d;
        d.name = cleanName(prod);
        d.kind = guessKind(prod, L"");
        char addr[96];
        if (feat == 0x1004) {
            if (xfer(devIdx, batIdx, 0x10, {}, rBat) && rBat[4] <= 100) {
                d.pct = rBat[4];
                d.charging = (rBat[6] >= 1 && rBat[6] <= 3);
                snprintf(addr, sizeof(addr), "24g:046d:%04x:%02x", ic.pid, (unsigned)devIdx);
                d.addr = addr;
                found.push_back(d);
            }
        } else {
            if (xfer(devIdx, batIdx, 0x00, {}, rBat) && rBat[4] <= 100) {
                d.pct = rBat[4];
                d.charging = (rBat[6] >= 1 && rBat[6] <= 4);
                snprintf(addr, sizeof(addr), "24g:046d:%04x:%02x", ic.pid, (unsigned)devIdx);
                d.addr = addr;
                found.push_back(d);
            }
        }
        if (devIdx == 0xFF) break;
    }
    CloseHandle(h);
    return found;
}

std::vector<VendorDev> scan24gVendor(const std::vector<HidIface>& ifaces) {
    std::vector<VendorDev> out;
    std::set<std::string> seenKeys;
    bool mchoseApple = false;
    for (const auto& ic : ifaces) {
        if (ic.vid == 0x05AC && ic.pid == 0x024F && ic.up == 0xFF04 && ic.featLen > 0) mchoseApple = true;
    }
    auto pushRecorded = [&](const std::string& key, VendorDev d) {
        seenKeys.insert(key);
        out.push_back(record24g(key, std::move(d)));
    };
    auto tryCache = [&](const std::string& key, const std::wstring& fallbackName, const std::string& fallbackKind) -> bool {
        VendorDev cd;
        if (!cached24g(key, fallbackName, fallbackKind, cd)) return false;
        seenKeys.insert(key);
        out.push_back(cd);
        return true;
    };
    for (const auto& ic : ifaces) {
        std::string key = addr24g(ic);
        if (seenKeys.count(key)) continue;
        const USHORT up = ic.up, u = ic.u;

        // 1) MCHOSE Realtek
        bool mchoseRealtek = up == 0xFF01 && u == 0x0001 &&
                             (ic.vid == 0x5253 || (ic.vid == 0x3837 && (ic.pid == 0x1001 || ic.pid == 0x100A ||
                                                                       ic.pid == 0x100B || ic.pid == 0x100C ||
                                                                       ic.pid == 0x1012)));
        if (mchoseRealtek) {
            VendorDev d;
            int st = probeMchose(ic, d);
            if (st == 1) {
                pushRecorded(key, std::move(d));
                continue;
            }
            if (st == 2 && tryCache(key, cleanName(ic.prod.empty() ? L"MCHOSE Mouse" : ic.prod), "mouse")) continue;
        }

        // 2) MCHOSE Nordic 新版
        bool mchoseModern = ic.vid == 0x3837 &&
                            (ic.pid == 0x1014 || ic.pid == 0x1016 || ic.pid == 0x1018 || ic.pid == 0x102C ||
                             ic.pid == 0x102D || ic.pid == 0x4028) &&
                            up == 0xFF01 && u == 0x0001;
        if (mchoseModern) {
            VendorDev d;
            int st = probeMchoseModern(ic, d);
            if (st == 1) {
                pushRecorded(key, std::move(d));
                continue;
            }
            if (st == 2 && tryCache(key, cleanName(ic.prod.empty() ? L"MCHOSE Mouse" : ic.prod), "mouse")) continue;
        }

        // 3) BY / LINGBAO / AULA / MCHOSE 20B 2.4G 键盘接收器
        bool byReceiver = (ic.vid == 0x3554 && (ic.pid == 0xFA09 || ic.pid == 0xFB40)) ||
                          (ic.vid == 0x41E4 && ic.pid == 0x2001) || (ic.vid == 0x05AC && ic.pid == 0x024F);
        if (byReceiver && (up == 0xFF02 || up == 0xFF04) && u == 0x0002 && ic.inLen >= 20 && ic.outLen >= 20) {
            if (ic.vid == 0x05AC && ic.pid == 0x024F && !mchoseApple) continue;
            VendorDev d;
            int st = probeByKeyboard(ic, d);
            if (st == 1) {
                pushRecorded(key, std::move(d));
                continue;
            }
            if (st == 2 && ic.outLen == 20 && ic.vid == 0x3554 &&
                tryCache(key, L"2.4G 无线键盘", "keyboard"))
                continue;
        }

        // 4) Compx / Kysona / ATK / VXE / Pulsar / Redragon 鼠标
        bool compxVid = ic.vid == 0x3554 || ic.vid == 0x373B || ic.vid == 0x3710 || ic.vid == 0x3770;
        if (up == 0xFF02 && u == 0x0002 && compxVid && ic.inLen >= 17 && ic.inLen <= 20 && ic.outLen >= 17 &&
            ic.outLen <= 20) {
            VendorDev d;
            int st = probeCompxMouse(ic, d);
            if (st == 1) {
                pushRecorded(key, std::move(d));
                continue;
            }
            if (st == 2 && tryCache(key, L"2.4G 无线鼠标", "mouse")) continue;
        }

        // 5) Logitech HID++
        if (ic.vid == 0x046D && (up == 0xFF00 || up == 0xFF43)) {
            auto devs = probeLogitech(ic);
            if (!devs.empty()) {
                seenKeys.insert(key);
                for (auto& d : devs) {
                    std::string a = d.addr;
                    out.push_back(record24g(a, std::move(d)));
                }
                continue;
            }
        }
    }
    return out;
}

std::string usageKind(USHORT up, USHORT usage) {
    if (up == 0x01) {
        switch (usage) {
            case 0x02: return "mouse";
            case 0x06: return "keyboard";
            case 0x04:
            case 0x05:
            case 0x08:
            case 0x01: return "gamepad";
            default: return "";
        }
    }
    if (up == 0x0C) return "headset";
    return "";
}

bool readHidBatteryVal(PHIDP_PREPARSED_DATA prep, HIDP_REPORT_TYPE rt, PCHAR data, ULONG len, USHORT up, USHORT u, int& pct) {
    ULONG val = 0;
    if (HidP_GetUsageValue(rt, up, 0, u, &val, prep, data, len) == HIDP_STATUS_SUCCESS) {
        if (val <= 100) {
            pct = (int)val;
            return true;
        }
    }
    return false;
}

void scanHid(std::vector<WDev>& out, std::set<std::wstring>& names) {
    HDEVINFO hdev = SetupDiGetClassDevsW(&kGuidHid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev == INVALID_HANDLE_VALUE || !hdev) return;
    std::vector<HidIface> ifaces;
    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof(ifd);
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(hdev, nullptr, &kGuidHid, idx, &ifd); ++idx) {
        DWORD req = 0;
        SetupDiGetDeviceInterfaceDetailW(hdev, &ifd, nullptr, 0, &req, nullptr);
        if (req < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        std::vector<BYTE> buf(req + sizeof(wchar_t) * 2, 0);
        auto* d = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        d->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(hdev, &ifd, d, req, &req, nullptr)) continue;
        std::wstring path = d->DevicePath;
        if (path.empty()) continue;

        HANDLE h = openHid(path, 0);
        if (h == INVALID_HANDLE_VALUE) continue;
        HidIface ic;
        ic.path = path;
        bool ok = false;
        HIDD_ATTRIBUTES attr{};
        attr.Size = sizeof(attr);
        if (HidD_GetAttributes(h, &attr)) {
            ic.vid = attr.VendorID;
            ic.pid = attr.ProductID;
            wchar_t nbuf[128]{};
            if (HidD_GetProductString(h, nbuf, sizeof(nbuf))) ic.prod = nbuf;
            while (!ic.prod.empty() && iswspace(ic.prod.front())) ic.prod.erase(ic.prod.begin());
            while (!ic.prod.empty() && iswspace(ic.prod.back())) ic.prod.pop_back();
            PHIDP_PREPARSED_DATA prep = nullptr;
            if (HidD_GetPreparsedData(h, &prep) && prep) {
                HIDP_CAPS caps{};
                if (HidP_GetCaps(prep, &caps) == HIDP_STATUS_SUCCESS) {
                    ic.up = caps.UsagePage;
                    ic.u = caps.Usage;
                    ic.inLen = caps.InputReportByteLength;
                    ic.outLen = caps.OutputReportByteLength;
                    ic.featLen = caps.FeatureReportByteLength;
                    ok = true;
                }
                HidD_FreePreparsedData(prep);
            }
        }
        CloseHandle(h);
        if (ok) ifaces.push_back(std::move(ic));
    }
    SetupDiDestroyDeviceInfoList(hdev);

    auto addDev = [&](WDev d) {
        std::wstring key = lower(d.name);
        if (names.count(key)) return;
        names.insert(key);
        out.push_back(std::move(d));
    };

    // 先读厂商私有 2.4G 接收器协议（含休眠缓存兜底）
    std::set<std::pair<int, int>> seenVp;
    auto vendor = scan24gVendor(ifaces);
    for (auto& v : vendor) {
        // addr: 24g:vid:pid[:dev]
        int vid = 0, pid = 0;
        for (int part = 1; part <= 2; ++part) {
            size_t st = 0;
            int cur = 0;
            for (int k = 0; k < part; ++k) {
                st = v.addr.find(':', st);
                if (st == std::string::npos) break;
                ++st;
            }
            if (st != std::string::npos) cur = (int)strtol(v.addr.c_str() + st, nullptr, 16);
            if (part == 1) vid = cur;
            else pid = cur;
        }
        seenVp.insert({vid, pid});
        WDev d;
        d.name = v.name;
        d.pct = v.pct;
        d.charging = v.charging;
        d.addr.assign(v.addr.begin(), v.addr.end());
        d.kind = v.kind;
        addDev(std::move(d));
    }

    // 再补充标准 HID 电量上报（跳过已由私有协议处理的 VID/PID）
    for (const auto& ic : ifaces) {
        if (seenVp.count({ic.vid, ic.pid})) continue;
        if (ic.up == 0x0D) continue;  // Digitizer 等无电量
        if (ic.inLen <= 0 && ic.featLen <= 0) continue;

        int pct = -1;
        HANDLE rh = openHid(ic.path, GENERIC_READ | GENERIC_WRITE);
        if (rh == INVALID_HANDLE_VALUE) continue;
        PHIDP_PREPARSED_DATA prep = nullptr;
        if (HidD_GetPreparsedData(rh, &prep) && prep) {
            if (ic.inLen > 0 && ic.inLen < 4096) {
                std::vector<BYTE> rb(ic.inLen + 1, 0);
                rb[0] = 0;
                if (HidD_GetInputReport(rh, rb.data(), ic.inLen)) {
                    const USHORT targets[2][2] = {{0x06, 0x20}, {0x85, 0x66}};
                    for (auto& t : targets) {
                        if (pct >= 0) break;
                        if (readHidBatteryVal(prep, HidP_Input, (PCHAR)rb.data(), ic.inLen, t[0], t[1], pct)) break;
                    }
                }
            }
            if (pct < 0 && ic.featLen > 0 && ic.featLen < 4096) {
                std::vector<BYTE> fb(ic.featLen + 1, 0);
                fb[0] = 0;
                if (HidD_GetFeature(rh, fb.data(), ic.featLen)) {
                    const USHORT targets[2][2] = {{0x06, 0x20}, {0x85, 0x66}};
                    for (auto& t : targets) {
                        if (pct >= 0) break;
                        if (readHidBatteryVal(prep, HidP_Feature, (PCHAR)fb.data(), ic.featLen, t[0], t[1], pct)) break;
                    }
                }
            }
            HidD_FreePreparsedData(prep);
        }
        CloseHandle(rh);
        if (pct < 0 || pct > 100) continue;

        std::wstring name = cleanName(ic.prod);
        if (name.empty()) name = L"无线设备";
        if (name == L"无线设备") continue;  // 无名设备与原版一致：不凑数
        std::string kind = usageKind(ic.up, ic.u);
        if (kind.empty()) kind = guessKind(name, L"");
        WDev dev;
        dev.name = name;
        dev.pct = pct;
        dev.charging = false;
        dev.kind = kind;
        addDev(std::move(dev));
    }
}

}  // namespace

namespace wireless {

std::vector<WDev> scan() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<WDev> out;
    std::set<std::wstring> names;
    scanBt(out, names);
    scanHid(out, names);
    std::sort(out.begin(), out.end(), [](const WDev& a, const WDev& b) { return lower(a.name) < lower(b.name); });
    CoUninitialize();
    return out;
}

}  // namespace wireless