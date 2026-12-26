#include "metrics.h"

#include <psapi.h>
#include <winreg.h>
#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <wbemcli.h>
#include <objbase.h>
#include <oleauto.h>
#include <algorithm>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {

typedef int nvmlReturn_t;
typedef void* nvmlDevice_t;
struct nvmlUtilization_t { unsigned gpu; unsigned memory; };
struct nvmlMemory_t {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

using fnInit = nvmlReturn_t (*)();
using fnCount = nvmlReturn_t (*)(unsigned*);
using fnHandle = nvmlReturn_t (*)(unsigned, nvmlDevice_t*);
using fnUtil = nvmlReturn_t (*)(nvmlDevice_t, nvmlUtilization_t*);
using fnTemp = nvmlReturn_t (*)(nvmlDevice_t, int, unsigned*);
using fnFan = nvmlReturn_t (*)(nvmlDevice_t, unsigned*);
using fnPower = nvmlReturn_t (*)(nvmlDevice_t, unsigned*);
using fnMem = nvmlReturn_t (*)(nvmlDevice_t, nvmlMemory_t*);

fnInit pInit = nullptr;
fnCount pCount = nullptr;
fnHandle pHandle = nullptr;
fnUtil pUtil = nullptr;
fnTemp pTemp = nullptr;
fnFan pFan = nullptr;
fnPower pPower = nullptr;
fnPower pPowerLimit = nullptr;
fnMem pMem = nullptr;

HMODULE loadNvml() {
    // L-03：nvml.dll 只从 System32 加载，避免应用目录/当前目录同名 DLL 劫持
    HMODULE m = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (m) return m;
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring p = std::wstring(sys) + L"\\nvml.dll";
    return LoadLibraryExW(p.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

double readFreqMHz() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0,
                      KEY_READ, &key) != ERROR_SUCCESS) {
        return 0;
    }
    DWORD v = 0, sz = sizeof(v);
    RegQueryValueExW(key, L"~MHz", nullptr, nullptr, (LPBYTE)&v, &sz);
    RegCloseKey(key);
    return (double)v;
}

}  // namespace

void Metrics::push(std::vector<float>& v, float x) {
    v.push_back(x);
    if (v.size() > 60) v.erase(v.begin(), v.begin() + (v.size() - 60));
}

bool Metrics::initNvml() {
    nvml_ = loadNvml();
    if (!nvml_) return false;
    pInit = (fnInit)GetProcAddress((HMODULE)nvml_, "nvmlInit_v2");
    if (!pInit) pInit = (fnInit)GetProcAddress((HMODULE)nvml_, "nvmlInit");
    pCount = (fnCount)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetCount_v2");
    pHandle = (fnHandle)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetHandleByIndex_v2");
    if (!pHandle) pHandle = (fnHandle)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetHandleByIndex");
    pUtil = (fnUtil)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetUtilizationRates");
    pTemp = (fnTemp)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetTemperature");
    pFan = (fnFan)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetFanSpeed");
    pPower = (fnPower)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetPowerUsage");
    pPowerLimit = (fnPower)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetPowerManagementLimit");
    pMem = (fnMem)GetProcAddress((HMODULE)nvml_, "nvmlDeviceGetMemoryInfo");
    if (!pInit || !pCount || !pHandle) return false;
    if (pInit() != 0) return false;
    unsigned n = 0;
    if (pCount(&n) != 0 || n == 0) return false;
    if (pHandle(0, (nvmlDevice_t*)&nvDev_) != 0) return false;
    return true;
}

void Metrics::pollNvml(Sample& s) {
    if (!gpuOk_) { s.gpu = false; return; }
    s.gpu = true;
    nvmlUtilization_t u{};
    if (pUtil && pUtil((nvmlDevice_t)nvDev_, &u) == 0) s.gpuUtil = u.gpu;
    unsigned t = 0;
    if (pTemp && pTemp((nvmlDevice_t)nvDev_, 0, &t) == 0) {
        s.gpuTemp = (double)t;
        s.gpuTempOk = true;
    }
    unsigned f = 0;
    if (pFan && pFan((nvmlDevice_t)nvDev_, &f) == 0) {
        s.gpuFan = (double)f;
        s.gpuFanOk = true;
    }
    unsigned pw = 0;
    if (pPower && pPower((nvmlDevice_t)nvDev_, &pw) == 0) {
        s.gpuPower = pw / 1000.0;
        s.gpuPowerOk = true;
    }
    unsigned lim = 0;
    if (pPowerLimit && pPowerLimit((nvmlDevice_t)nvDev_, &lim) == 0) s.gpuPowerLimit = lim / 1000.0;
    nvmlMemory_t m{};
    if (pMem && pMem((nvmlDevice_t)nvDev_, &m) == 0) {
        s.vramUsed = m.used;
        s.vramTotal = m.total;
        s.vramOk = true;
    }
}

void Metrics::pollCpu(Sample& s) {
    FILETIME idle{}, kern{}, user{};
    if (!GetSystemTimes(&idle, &kern, &user)) return;
    unsigned long long i = ((unsigned long long)idle.dwHighDateTime << 32) | idle.dwLowDateTime;
    unsigned long long k = ((unsigned long long)kern.dwHighDateTime << 32) | kern.dwLowDateTime;
    unsigned long long u = ((unsigned long long)user.dwHighDateTime << 32) | user.dwLowDateTime;
    if (lastKernel_) {
        unsigned long long dI = i - lastIdle_;
        unsigned long long dK = (k - lastKernel_) + (u - lastUser_);
        if (dK > 0) {
            double busy = (double)(dK - dI);
            s.cpu = 100.0 * busy / (double)dK;
            if (s.cpu < 0) s.cpu = 0;
            if (s.cpu > 100) s.cpu = 100;
        }
    }
    lastIdle_ = i;
    lastKernel_ = k;
    lastUser_ = u;
    s.cpuFreqMHz = freqMHz_;
    s.cpuCores = cpuCores_;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        s.memPct = (double)ms.dwMemoryLoad;
        s.memTotal = ms.ullTotalPhys;
        s.memUsed = ms.ullTotalPhys - ms.ullAvailPhys;
    }
}

void Metrics::pollNet(Sample& s) {
    PMIB_IF_TABLE2 tab = nullptr;
    if (GetIfTable2(&tab) != NO_ERROR || !tab) return;
    unsigned long long in = 0, out = 0;
    for (ULONG i = 0; i < tab->NumEntries; ++i) {
        const MIB_IF_ROW2& r = tab->Table[i];
        if (r.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (r.OperStatus != IfOperStatusUp) continue;
        in += r.InOctets;
        out += r.OutOctets;
    }
    FreeMibTable(tab);
    unsigned long long now = GetTickCount64();
    if (lastNetMs_ && now > lastNetMs_) {
        double dt = (double)(now - lastNetMs_) / 1000.0;
        if (in >= lastNetIn_) s.netDown = (double)(in - lastNetIn_) / dt;
        if (out >= lastNetOut_) s.netUp = (double)(out - lastNetOut_) / dt;
    }
    lastNetMs_ = now;
    lastNetIn_ = in;
    lastNetOut_ = out;
}

void Metrics::pollDisk(Sample& s) {
    if (!pdhOk_) return;
    if (PdhCollectQueryData((PDH_HQUERY)pdhQuery_) != ERROR_SUCCESS) return;
    PDH_FMT_COUNTERVALUE v{};
    if (pdhDiskR_ && PdhGetFormattedCounterValue((PDH_HCOUNTER)pdhDiskR_, PDH_FMT_DOUBLE, nullptr, &v) ==
                           ERROR_SUCCESS && v.CStatus == PDH_CSTATUS_VALID_DATA) {
        s.diskRead = v.doubleValue > 0 ? v.doubleValue : 0;
    }
    if (pdhDiskW_ && PdhGetFormattedCounterValue((PDH_HCOUNTER)pdhDiskW_, PDH_FMT_DOUBLE, nullptr, &v) ==
                           ERROR_SUCCESS && v.CStatus == PDH_CSTATUS_VALID_DATA) {
        s.diskWrite = v.doubleValue > 0 ? v.doubleValue : 0;
    }
}

void Metrics::closeGpuPdh() {
    if (gpuPdhQuery_) {
        PdhCloseQuery((PDH_HQUERY)gpuPdhQuery_);
        gpuPdhQuery_ = nullptr;
    }
    gpuPdhCounter_ = nullptr;
    gpuPdhMemCounter_ = nullptr;
}

namespace {
std::wstring pdhLuidKey(const wchar_t* name) {
    if (!name) return L"";
    std::wstring s(name);
    size_t p = s.find(L"luid_");
    if (p == std::wstring::npos) return L"";
    p += 5;
    size_t e = p;
    auto hexRun = [&](size_t& i) {
        if (i + 1 < s.size() && s[i] == L'0' && (s[i + 1] == L'x' || s[i + 1] == L'X')) {
            i += 2;
            while (i < s.size() && iswxdigit(s[i])) ++i;
        }
    };
    hexRun(e);
    if (e < s.size() && s[e] == L'_') {
        ++e;
        hexRun(e);
    }
    return e > p ? s.substr(p, e - p) : L"";
}

std::vector<std::pair<std::wstring, double>> pdhCounterArray(void* counter) {
    std::vector<std::pair<std::wstring, double>> out;
    if (!counter) return out;
    DWORD size = 0, count = 0;
    PDH_STATUS r = PdhGetFormattedCounterArrayW((PDH_HCOUNTER)counter, PDH_FMT_DOUBLE, &size, &count, nullptr);
    if (r != (PDH_STATUS)PDH_MORE_DATA || size == 0) return out;
    std::vector<unsigned long long> raw((size + 7) / 8 + 1);
    auto* items = (PDH_FMT_COUNTERVALUE_ITEM_W*)raw.data();
    if (PdhGetFormattedCounterArrayW((PDH_HCOUNTER)counter, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS)
        return out;
    for (DWORD i = 0; i < count; ++i) {
        if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA ||
            items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA) {
            out.push_back({items[i].szName ? items[i].szName : L"", items[i].FmtValue.doubleValue});
        }
    }
    return out;
}
}  // namespace

// 对齐原版 _Pdh：GPU Engine(3D) 利用率 + GPU Adapter Memory 专用占用（30 秒重建通配查询）
void Metrics::pollGpuPdh(Sample& s) {
    if (gpuPdhQuery_ && GetTickCount64() - gpuPdhAddedAt_ > 30000) closeGpuPdh();
    if (!gpuPdhQuery_) {
        PDH_HQUERY q = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &q) != ERROR_SUCCESS || !q) return;
        gpuPdhQuery_ = q;
        PDH_HCOUNTER c = nullptr;
        if (PdhAddEnglishCounterW(q, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &c) ==
            ERROR_SUCCESS) {
            gpuPdhCounter_ = c;
        }
        c = nullptr;
        if (PdhAddEnglishCounterW(q, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &c) == ERROR_SUCCESS) {
            gpuPdhMemCounter_ = c;
        }
        gpuPdhAddedAt_ = GetTickCount64();
        PdhCollectQueryData(q);
        if (!gpuPdhCounter_ && !gpuPdhMemCounter_) closeGpuPdh();
        return;  // 刚添加的速率计数器需要两次采集
    }
    if (PdhCollectQueryData((PDH_HQUERY)gpuPdhQuery_) != ERROR_SUCCESS) return;
    if (gpuPdhCounter_) {
        std::vector<std::pair<std::wstring, double>> per;
        for (const auto& it : pdhCounterArray(gpuPdhCounter_)) {
            std::wstring key = pdhLuidKey(it.first.c_str());
            bool found = false;
            for (auto& kv : per) {
                if (kv.first == key) { kv.second += it.second; found = true; break; }
            }
            if (!found) per.push_back({key, it.second});
        }
        double g = 0.0;
        for (const auto& kv : per) g = (std::max)(g, kv.second);
        g = (std::max)(0.0, (std::min)(100.0, g));
        s.gpuUtil = g;
        s.gpu = true;
        lastPdhGpu_ = g;
        lastPdhGpuOk_ = true;
    } else if (lastPdhGpuOk_) {
        s.gpuUtil = lastPdhGpu_;
        s.gpu = true;
    }
    if (gpuPdhMemCounter_) {
        auto vals = pdhCounterArray(gpuPdhMemCounter_);
        if (!vals.empty()) {
            double sum = 0.0;
            for (const auto& v : vals) sum += (std::max)(0.0, v.second);
            s.gpuMemDedicated = sum;
            s.gpuMemDedicatedOk = true;
        }
    }
}

void Metrics::closeCpuWmi() {
    if (cpuWmi_) {
        ((IWbemServices*)cpuWmi_)->Release();
        cpuWmi_ = nullptr;
    }
}

bool Metrics::initCpuWmi() {
    if (cpuWmi_) return true;
    if (cpuWmiTried_ && GetTickCount64() < cpuWmiNextTry_) return false;
    cpuWmiTried_ = true;
    IWbemLocator* loc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
                                (void**)&loc)) || !loc) {
        cpuWmiNextTry_ = GetTickCount64() + 60000;
        return false;
    }
    // 对齐原版 _CpuTemp：只认 LibreHardwareMonitor / OpenHardwareMonitor，不拿 ACPI 热区充数
    static const wchar_t* namespaces[] = {L"ROOT\\LibreHardwareMonitor", L"ROOT\\OpenHardwareMonitor"};
    for (const wchar_t* ns : namespaces) {
        BSTR bns = SysAllocString(ns);
        IWbemServices* svc = nullptr;
        HRESULT hr = loc->ConnectServer(bns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
        SysFreeString(bns);
        if (FAILED(hr) || !svc) continue;
        // 先确认命名空间里真能查询 Temperature 传感器，与 Python 一致
        BSTR lang = SysAllocString(L"WQL");
        BSTR wql = SysAllocString(L"SELECT * FROM Sensor WHERE SensorType='Temperature'");
        IEnumWbemClassObject* en = nullptr;
        hr = svc->ExecQuery(lang, wql, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en);
        SysFreeString(lang);
        SysFreeString(wql);
        if (en) en->Release();
        if (FAILED(hr)) {
            svc->Release();
            continue;
        }
        CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                          RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
        cpuWmi_ = svc;
        break;
    }
    loc->Release();
    if (!cpuWmi_) cpuWmiNextTry_ = GetTickCount64() + 60000;
    return cpuWmi_ != nullptr;
}

void Metrics::pollCpuTemp(Sample& s) {
    if (!initCpuWmi()) return;
    IWbemServices* svc = (IWbemServices*)cpuWmi_;
    BSTR lang = SysAllocString(L"WQL");
    BSTR wql = SysAllocString(L"SELECT * FROM Sensor WHERE SensorType='Temperature'");
    IEnumWbemClassObject* en = nullptr;
    HRESULT hr = svc->ExecQuery(lang, wql, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en);
    SysFreeString(lang);
    SysFreeString(wql);
    if (FAILED(hr) || !en) {
        closeCpuWmi();
        cpuWmiNextTry_ = GetTickCount64() + 60000;
        return;
    }
    int bestScore = 0;
    double bestVal = 0;
    bool found = false;
    for (;;) {
        IWbemClassObject* obj = nullptr;
        ULONG got = 0;
        hr = en->Next(500, 1, &obj, &got);
        if (FAILED(hr) || got == 0 || !obj) break;
        VARIANT vn;
        VariantInit(&vn);
        if (SUCCEEDED(obj->Get(L"Name", 0, &vn, nullptr, nullptr)) && vn.vt == VT_BSTR && vn.bstrVal) {
            std::wstring name = vn.bstrVal;
            std::transform(name.begin(), name.end(), name.begin(), ::towlower);
            if (name.find(L"cpu") != std::wstring::npos) {
                VARIANT vv;
                VariantInit(&vv);
                if (SUCCEEDED(obj->Get(L"Value", 0, &vv, nullptr, nullptr)) && vv.vt != VT_NULL && vv.vt != VT_EMPTY) {
                    VARIANT num;
                    VariantInit(&num);
                    bool ok = SUCCEEDED(VariantChangeType(&num, &vv, 0, VT_R8));
                    if (ok) {
                        double v = num.dblVal;
                        if (v > 0.0 && v < 130.0) {
                            int score = (name.find(L"package") != std::wstring::npos ||
                                         name.find(L"total") != std::wstring::npos ||
                                         name.find(L"tctl") != std::wstring::npos ||
                                         name.find(L"tdie") != std::wstring::npos)
                                            ? 2
                                            : 1;
                            if (!found || score > bestScore) {
                                bestScore = score;
                                bestVal = v;
                                found = true;
                            }
                        }
                    }
                    VariantClear(&num);
                }
                VariantClear(&vv);
            }
        }
        VariantClear(&vn);
        obj->Release();
    }
    en->Release();
    if (found) {
        s.cpuTemp = bestVal;
        s.cpuTempOk = true;
        lastCpuTemp_ = bestVal;
        lastCpuTempOk_ = true;
    } else {
        lastCpuTempOk_ = false;
    }
}

void Metrics::start() {
    bool expected = false;
    if (!run_.compare_exchange_strong(expected, true)) return;
    if (th_.joinable()) th_.join();
    if (initTh_.joinable()) initTh_.join();
    pdhOk_.store(false, std::memory_order_release);
    gpuOk_.store(false, std::memory_order_release);
    th_ = std::thread([this] { loop(); });
    // 首次 PhysicalDisk English 计数器翻译/PDH GPU/NVML 初始化都可能很慢，放进独立线程
    initTh_ = std::thread([this] { initSlow(); });
}

void Metrics::stop() {
    run_.store(false, std::memory_order_release);
    if (initTh_.joinable()) initTh_.join();
    if (th_.joinable()) th_.join();
    pdhOk_.store(false, std::memory_order_release);
    gpuOk_.store(false, std::memory_order_release);
    if (pdhQuery_) {
        PdhCloseQuery((PDH_HQUERY)pdhQuery_);
        pdhQuery_ = nullptr;
        pdhDiskR_ = nullptr;
        pdhDiskW_ = nullptr;
    }
    closeGpuPdh();
    closeCpuWmi();
    if (nvml_) {
        fnInit shut = (fnInit)GetProcAddress((HMODULE)nvml_, "nvmlShutdown");
        if (shut) shut();
        FreeLibrary((HMODULE)nvml_);
        nvml_ = nullptr;
    }
}

void Metrics::initSlow() {
    if (!run_.load(std::memory_order_acquire)) return;
    PDH_HQUERY q = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &q) == ERROR_SUCCESS && q) {
        PDH_HCOUNTER cr = nullptr, cw = nullptr;
        if (PdhAddEnglishCounterW(q, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", 0, &cr) == ERROR_SUCCESS &&
            PdhAddEnglishCounterW(q, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &cw) == ERROR_SUCCESS) {
            pdhQuery_ = q;
            pdhDiskR_ = cr;
            pdhDiskW_ = cw;
            PdhCollectQueryData(q);
            pdhOk_.store(true, std::memory_order_release);
        } else {
            PdhCloseQuery(q);
            q = nullptr;
        }
    }
    if (!run_.load(std::memory_order_acquire)) return;
    bool ok = initNvml();
    gpuOk_.store(ok, std::memory_order_release);
}

void Metrics::loop() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // 只做几个微秒级基础初始化；PDH 磁盘/NVML 在 initSlow 线程里并行初始化
    freqMHz_ = readFreqMHz();
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    cpuCores_ = (int)si.dwNumberOfProcessors;
    bool comSecSet = false;
    auto publish = [&](const Sample& s, bool pushHist) {
        std::lock_guard<std::mutex> lk(mu_);
        cur_ = s;
        if (pushHist) {
            push(hCpu_, (float)s.cpu);
            push(hMem_, (float)s.memPct);
            push(hGpu_, (float)(s.gpu ? s.gpuUtil : 0));
        }
        version_.fetch_add(1, std::memory_order_release);
    };
    while (run_) {
        Sample s{};
        pollCpu(s);
        pollNet(s);
        if (gpuOk_.load(std::memory_order_acquire)) pollNvml(s);
        if (pdhOk_.load(std::memory_order_acquire)) pollDisk(s);
        s.cpuTemp = lastCpuTemp_;
        s.cpuTempOk = lastCpuTempOk_;
        // 先发布 CPU / 内存 / 网络等快速采样，避免首次启动的慢操作让性能页停在“正在采集”
        publish(s, true);
        if (!comSecSet && SUCCEEDED(coHr)) {
            CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE,
                                 nullptr, EOAC_NONE, nullptr);
            comSecSet = true;
        }
        // 慢一些的可选硬件项随后补进同一帧；GPU PDH 首次建通配查询在部分机器上可达几十毫秒
        pollGpuPdh(s);
        // 原版：CPU 温度走 WMI 每 2 拍一次，且只有性能页可见时才查；首拍先不查
        if (watching_.load() > 0 && tick_ > 0 && tick_ % 2 == 0) pollCpuTemp(s);
        tick_++;
        s.cpuTemp = lastCpuTemp_;
        s.cpuTempOk = lastCpuTempOk_;
        publish(s, false);
        // 原版 INTERVAL=1s / IDLE_INTERVAL=5s：只有性能页可见时才每秒采样；
        // 空闲时也按 100ms 分片睡，页面刚打开可立即唤醒进入 1s 采样节奏
        int ticks = watching_.load() > 0 ? 10 : 50;
        for (int i = 0; i < ticks && run_; ++i) {
            Sleep(100);
            if (ticks > 10 && watching_.load() > 0) break;
        }
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
}

Sample Metrics::sample() {
    std::lock_guard<std::mutex> lk(mu_);
    return cur_;
}

std::vector<float> Metrics::histCpu() {
    std::lock_guard<std::mutex> lk(mu_);
    return hCpu_;
}

std::vector<float> Metrics::histMem() {
    std::lock_guard<std::mutex> lk(mu_);
    return hMem_;
}

std::vector<float> Metrics::histGpu() {
    std::lock_guard<std::mutex> lk(mu_);
    return hGpu_;
}


