#include "audio.h"

#include <endpointvolume.h>
#include <propidl.h>
#include <audiopolicy.h>
#include <algorithm>
#include <map>

namespace {
constexpr ULONGLONG kDevCheckMs = 3000;  // 对齐原版 DEVICE_CHECK_S = 3.0

// 原版 system.py _set_default_audio：IPolicyConfig::SetDefaultEndpoint（未公开 COM 接口）
struct IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(void*, int, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(void*, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(void*, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(void*, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(void*, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(LPCWSTR, DWORD) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(LPCWSTR, BOOL) = 0;
};
}

void Audio::dropDevice() {
    if (meter_) {
        meter_->Release();
        meter_ = nullptr;
    }
    if (vol_) {
        vol_->Release();
        vol_ = nullptr;
    }
    devId_.clear();
}

bool Audio::acquire() {
    if (!enum_) {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), (void**)&enum_))) {
            enum_ = nullptr;
            lastDevCheck_ = GetTickCount64();
            return false;
        }
    }
    IMMDevice* dev = nullptr;
    lastDevCheck_ = GetTickCount64();
    if (FAILED(enum_->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) {
        dropDevice();
        return false;
    }
    std::wstring id;
    LPWSTR idPtr = nullptr;
    if (SUCCEEDED(dev->GetId(&idPtr)) && idPtr) {
        id = idPtr;
        CoTaskMemFree(idPtr);
    }
    IAudioEndpointVolume* vol = nullptr;
    HRESULT hrV = dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&vol);
    IAudioMeterInformation* meter = nullptr;
    HRESULT hrM = dev->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, (void**)&meter);
    dev->Release();
    dropDevice();
    if (SUCCEEDED(hrV) && vol) {
        vol_ = vol;
    } else if (vol) {
        vol->Release();
    }
    if (SUCCEEDED(hrM) && meter) meter_ = meter;
    else if (meter) meter->Release();
    devId_ = id;
    return vol_ != nullptr;
}

bool Audio::init() {
    if (vol_) return true;
    return acquire();
}

void Audio::tick() {
    ULONGLONG now = GetTickCount64();
    if (vol_ && now - lastDevCheck_ < kDevCheckMs) return;
    lastDevCheck_ = now;
    if (!enum_) {
        acquire();
        return;
    }
    IMMDevice* dev = nullptr;
    if (FAILED(enum_->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) {
        dropDevice();
        return;
    }
    std::wstring id;
    LPWSTR idPtr = nullptr;
    if (SUCCEEDED(dev->GetId(&idPtr)) && idPtr) {
        id = idPtr;
        CoTaskMemFree(idPtr);
    }
    dev->Release();
    if (id != devId_ || !vol_) acquire();
}

void Audio::shutdown() {
    dropDevice();
    if (enum_) {
        enum_->Release();
        enum_ = nullptr;
    }
}

float Audio::volume() const {
    if (!vol_) return 0.0f;
    float v = 0.0f;
    if (FAILED(vol_->GetMasterVolumeLevelScalar(&v))) return 0.0f;
    return v;
}

bool Audio::muted() const {
    if (!vol_) return false;
    BOOL m = FALSE;
    if (FAILED(vol_->GetMute(&m))) return false;
    return m != FALSE;
}

void Audio::setVolume(float v) {
    if (!vol_) return;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    vol_->SetMasterVolumeLevelScalar(v, nullptr);
}

void Audio::setMuted(bool m) {
    if (vol_) vol_->SetMute(m ? TRUE : FALSE, nullptr);
}

void Audio::toggleMute() { setMuted(!muted()); }

float Audio::peak() {
    if (!meter_) return 0.0f;
    float v = 0.0f;
    if (FAILED(meter_->GetPeakValue(&v))) {
        dropDevice();
        return 0.0f;
    }
    if (!(v >= 0.0f)) return 0.0f;  // NaN 防护
    return (std::min)(1.0f, v);
}

std::vector<AudioDevice> Audio::listDevices(bool render) {
    std::vector<AudioDevice> out;
    IMMDeviceEnumerator* en = enum_;
    bool tempEnum = false;
    if (!en) {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en)
            return out;
        tempEnum = true;
    }
    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(render ? eRender : eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
        static const PROPERTYKEY kFriendly = {
            {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)) || !dev) continue;
            AudioDevice d;
            LPWSTR idPtr = nullptr;
            if (SUCCEEDED(dev->GetId(&idPtr)) && idPtr) {
                d.id = idPtr;
                CoTaskMemFree(idPtr);
            }
            IPropertyStore* ps = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(kFriendly, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal)
                    d.name = pv.pwszVal;
                PropVariantClear(&pv);
                ps->Release();
            }
            if (d.name.empty()) d.name = d.id;
            if (!d.id.empty()) out.push_back(d);
            dev->Release();
        }
        col->Release();
    }
    if (tempEnum) en->Release();
    return out;
}

std::wstring Audio::defaultDeviceId(bool render) {
    if (!enum_) return L"";
    IMMDevice* dev = nullptr;
    if (FAILED(enum_->GetDefaultAudioEndpoint(render ? eRender : eCapture, eConsole, &dev)) || !dev) return L"";
    std::wstring id;
    LPWSTR idPtr = nullptr;
    if (SUCCEEDED(dev->GetId(&idPtr)) && idPtr) {
        id = idPtr;
        CoTaskMemFree(idPtr);
    }
    dev->Release();
    return id;
}

bool Audio::setDefaultDevice(const std::wstring& id) {
    if (id.empty()) return false;
    static const GUID clsidPolicy = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
    IUnknown* unk = nullptr;
    if (FAILED(CoCreateInstance(clsidPolicy, nullptr, CLSCTX_ALL, IID_IUnknown, (void**)&unk)) || !unk)
        return false;
    auto* pc = (IPolicyConfig*)unk;
    bool ok = true;
    for (DWORD role = 0; role < 3; ++role) {
        if (FAILED(pc->SetDefaultEndpoint(id.c_str(), role))) ok = false;
    }
    unk->Release();
    if (ok) {
        lastDevCheck_ = 0;
        tick();
    }
    return ok;
}

namespace {
// 遍历默认输出设备上的所有音频会话；回调返回 true 则停止
template <typename Fn>
void forEachSession(Fn&& fn) {
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en)
        return;
    IMMDevice* dev = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
        IAudioSessionManager2* mgr = nullptr;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr)) && mgr) {
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&se)) && se) {
                int n = 0;
                if (SUCCEEDED(se->GetCount(&n))) {
                    for (int i = 0; i < n; ++i) {
                        IAudioSessionControl* ctl = nullptr;
                        if (FAILED(se->GetSession(i, &ctl)) || !ctl) continue;
                        IAudioSessionControl2* c2 = nullptr;
                        ISimpleAudioVolume* sv = nullptr;
                        DWORD pid = 0;
                        if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&c2)) && c2)
                            c2->GetProcessId(&pid);
                        ctl->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&sv);
                        if (sv && fn(pid, ctl, sv)) {
                            sv->Release();
                            if (c2) c2->Release();
                            ctl->Release();
                            break;
                        }
                        if (sv) sv->Release();
                        if (c2) c2->Release();
                        ctl->Release();
                    }
                }
                se->Release();
            }
            mgr->Release();
        }
        dev->Release();
    }
    en->Release();
}

std::wstring procBaseName(DWORD pid, std::wstring& exeOut) {
    exeOut.clear();
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[1024];
    DWORD len = 1024;
    std::wstring base;
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
        exeOut = buf;
        const wchar_t* slash = wcsrchr(buf, L'\\');
        base = slash ? slash + 1 : buf;
        if (base.size() > 4) {
            std::wstring tail = base.substr(base.size() - 4);
            for (auto& ch : tail) ch = (wchar_t)towlower(ch);
            if (tail == L".exe") base.resize(base.size() - 4);
        }
    }
    CloseHandle(h);
    return base;
}
}  // namespace

std::vector<MixerSession> Audio::mixerSessions() {
    struct Agg {
        float volume = 0.0f;
        bool muted = false;
        bool active = false;
        std::wstring display;
    };
    std::map<DWORD, Agg> rows;
    forEachSession([&](DWORD pid, IAudioSessionControl* ctl, ISimpleAudioVolume* sv) {
        float v = 0.0f;
        BOOL m = FALSE;
        if (FAILED(sv->GetMasterVolume(&v)) || FAILED(sv->GetMute(&m))) return false;
        AudioSessionState st = AudioSessionStateInactive;
        ctl->GetState(&st);
        LPWSTR dn = nullptr;
        std::wstring disp;
        if (SUCCEEDED(ctl->GetDisplayName(&dn)) && dn) {
            disp = dn;
            CoTaskMemFree(dn);
        }
        auto& a = rows[pid];
        if (a.display.empty() && !disp.empty()) a.display = disp;
        a.volume = (std::max)(a.volume, v);
        a.muted = a.muted || (m != FALSE);
        a.active = a.active || (st == AudioSessionStateActive);
        return false;
    });
    std::vector<MixerSession> out;
    for (auto& kv : rows) {
        if (!kv.second.active) continue;
        MixerSession r;
        r.pid = kv.first;
        r.system = (kv.first == 0);
        r.volume = kv.second.volume;
        r.muted = kv.second.muted;
        if (r.system) {
            r.name = L"系统声音";
        } else {
            r.name = procBaseName(r.pid, r.exe);
            if (!kv.second.display.empty() && kv.second.display[0] != L'{') r.name = kv.second.display;
            if (r.name.empty()) r.name = L"进程 " + std::to_wstring(r.pid);
        }
        out.push_back(r);
    }
    std::sort(out.begin(), out.end(), [](const MixerSession& a, const MixerSession& b) {
        if (a.system != b.system) return a.system;
        std::wstring x = a.name, y = b.name;
        for (auto& ch : x) ch = (wchar_t)towlower(ch);
        for (auto& ch : y) ch = (wchar_t)towlower(ch);
        return x < y;
    });
    return out;
}

void Audio::mixerSetVolume(DWORD pid, float v) {
    v = (std::max)(0.0f, (std::min)(1.0f, v));
    forEachSession([&](DWORD p, IAudioSessionControl*, ISimpleAudioVolume* sv) {
        if (p == pid) sv->SetMasterVolume(v, nullptr);
        return false;
    });
}

void Audio::mixerSetMute(DWORD pid, bool muted) {
    forEachSession([&](DWORD p, IAudioSessionControl*, ISimpleAudioVolume* sv) {
        if (p == pid) sv->SetMute(muted ? TRUE : FALSE, nullptr);
        return false;
    });
}