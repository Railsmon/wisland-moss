// 实时字幕服务实现（对齐原版 0.5.2 live/pipeline.py + audio.py + asr.py + translate.py）
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <wininet.h>

#include "live.h"
#include "live_text.h"
#include "config.h"
#include "redact.h"
#include "json.h"
#include "../third_party/sherpa/c-api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <functional>
#include <mutex>
#include <vector>

#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")

namespace {

std::wstring lUtf8toW(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string lWtoUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring lStrip(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}
std::wstring lExpandEnv(const std::wstring& s) {
    wchar_t buf[1024];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, 1024);
    if (n > 0 && n <= 1024) return std::wstring(buf, n - 1);
    return s;
}
std::wstring lExeDir() {
    wchar_t buf[1024]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, 1024);
    std::wstring p(buf, n);
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"" : p.substr(0, s + 1);
}
bool lFileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::string lTrimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (a < b && ws(s[a])) ++a;
    while (b > a && ws(s[b - 1])) --b;
    return s.substr(a, b - a);
}
std::wstring lNowStamp() {
    return std::to_wstring(GetTickCount64());
}
void liveDbg(const std::string& s) {
    const char* p = getenv("WISLAND_LIVE_DBG");
    if (!p || !*p) return;
    HANDLE f = CreateFileA(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    std::string line = std::to_string(GetTickCount64()) + " " + redact::text(s) + "\n";
    DWORD wr = 0;
    WriteFile(f, line.data(), (DWORD)line.size(), &wr, nullptr);
    CloseHandle(f);
}

const wchar_t* kHaasDir = L"haas-ja-v1.0-int8";
const wchar_t* kLegacyDir = L"parakeet-ja-0.6b-int8";
bool lHasHaas(const std::wstring& root) {
    std::wstring d = root + L"\\" + kHaasDir;
    return lFileExists(d + L"\\encoder.int8.onnx") && lFileExists(d + L"\\decoder.int8.onnx") &&
           lFileExists(d + L"\\joiner.int8.onnx") && lFileExists(d + L"\\tokens.txt");
}
bool lHasLegacy(const std::wstring& root) {
    std::wstring d = root + L"\\" + kLegacyDir;
    return lFileExists(d + L"\\model.int8.onnx") && lFileExists(d + L"\\tokens.txt");
}
bool lHasAnyLiveModel(const std::wstring& root) { return lHasHaas(root) || lHasLegacy(root); }

// 模型目录解析：绝对路径原样用；相对路径依次找 exe 目录与 %LOCALAPPDATA%\Programs\Wisland
std::wstring lModelsRoot(const Config* cfg) {
    if (const wchar_t* env = _wgetenv(L"WISLAND_MODELS_DIR")) {
        if (*env) return env;
    }
    std::string md = "models";
    if (cfg) md = cfg->snapshot().strOr("live.models_dir", "models");
    std::wstring w = lExpandEnv(lUtf8toW(md));
    if (w.empty()) w = L"models";
    wchar_t sl = w[0];
    if ((sl == L'/' && (w.size() < 2 || w[1] == L'/')) || (w.size() > 2 && w[1] == L':')) {
        return w;
    }
    std::wstring exe = lExeDir();
    std::wstring p1 = exe + w;
    if (lHasAnyLiveModel(p1)) return p1;
    wchar_t lad[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    if (n > 0) {
        std::wstring base(lad, n);
        std::wstring p2 = base + L"\\Programs\\Wisland\\" + w;
        if (lHasAnyLiveModel(p2)) return p2;
        std::wstring p3 = base + L"\\Programs\\Wisland\\models";
        if (lHasAnyLiveModel(p3)) return p3;
    }
    return p1;
}

HMODULE lLoadSherpa() {
    std::vector<std::wstring> cands;
    if (const wchar_t* env = _wgetenv(L"WISLAND_SHERPA_DLL")) {
        if (*env) cands.push_back(env);
    }
    std::wstring exe = lExeDir();
    cands.push_back(exe + L"sherpa-onnx-c-api.dll");
    cands.push_back(exe + L"dlls\\sherpa-onnx-c-api.dll");
    wchar_t lad[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    if (n > 0) {
        std::wstring base(lad, n);
        cands.push_back(base + L"\\Programs\\Wisland\\runtime\\Lib\\site-packages\\sherpa_onnx\\lib\\sherpa-onnx-c-api.dll");
    }
    for (const auto& c : cands) {
        if (lFileExists(c)) {
            // LOAD_WITH_ALTERED_SEARCH_PATH：优先从 DLL 同目录加载配套的 onnxruntime.dll
            HMODULE m = LoadLibraryExW(c.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (m) return m;
        }
    }
    // L-03：兜底只从应用目录加载，不再按当前目录/默认搜索路径查找同名 DLL
    return LoadLibraryExW(L"sherpa-onnx-c-api.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
}

struct Sherpa {
    HMODULE lib = nullptr;
    const SherpaOnnxOfflineRecognizer* (*createRec)(const SherpaOnnxOfflineRecognizerConfig*) = nullptr;
    void (*destroyRec)(const SherpaOnnxOfflineRecognizer*) = nullptr;
    const SherpaOnnxOfflineStream* (*createStream)(const SherpaOnnxOfflineRecognizer*) = nullptr;
    void (*destroyStream)(const SherpaOnnxOfflineStream*) = nullptr;
    void (*acceptWave)(const SherpaOnnxOfflineStream*, int32_t, const float*, int32_t) = nullptr;
    void (*decode)(const SherpaOnnxOfflineRecognizer*, const SherpaOnnxOfflineStream*) = nullptr;
    const SherpaOnnxOfflineRecognizerResult* (*getResult)(const SherpaOnnxOfflineStream*) = nullptr;
    void (*destroyResult)(const SherpaOnnxOfflineRecognizerResult*) = nullptr;
    const SherpaOnnxVoiceActivityDetector* (*createVad)(const SherpaOnnxVadModelConfig*, float) = nullptr;
    void (*destroyVad)(const SherpaOnnxVoiceActivityDetector*) = nullptr;
    void (*vadAccept)(const SherpaOnnxVoiceActivityDetector*, const float*, int32_t) = nullptr;
    int32_t (*vadEmpty)(const SherpaOnnxVoiceActivityDetector*) = nullptr;
    int32_t (*vadDetected)(const SherpaOnnxVoiceActivityDetector*) = nullptr;
    const SherpaOnnxSpeechSegment* (*vadFront)(const SherpaOnnxVoiceActivityDetector*) = nullptr;
    void (*vadDestroySeg)(const SherpaOnnxSpeechSegment*) = nullptr;
    void (*vadPop)(const SherpaOnnxVoiceActivityDetector*) = nullptr;
    void (*vadFlush)(const SherpaOnnxVoiceActivityDetector*) = nullptr;
    void (*vadReset)(const SherpaOnnxVoiceActivityDetector*) = nullptr;

    bool load() {
        if (lib) return true;
        lib = lLoadSherpa();
        if (!lib) return false;
        auto sym = [&](auto& fn, const char* name) {
            fn = (std::remove_reference_t<decltype(fn)>)GetProcAddress(lib, name);
            return fn != nullptr;
        };
        bool ok = true;
        ok &= sym(createRec, "SherpaOnnxCreateOfflineRecognizer");
        ok &= sym(destroyRec, "SherpaOnnxDestroyOfflineRecognizer");
        ok &= sym(createStream, "SherpaOnnxCreateOfflineStream");
        ok &= sym(destroyStream, "SherpaOnnxDestroyOfflineStream");
        ok &= sym(acceptWave, "SherpaOnnxAcceptWaveformOffline");
        ok &= sym(decode, "SherpaOnnxDecodeOfflineStream");
        ok &= sym(getResult, "SherpaOnnxGetOfflineStreamResult");
        ok &= sym(destroyResult, "SherpaOnnxDestroyOfflineRecognizerResult");
        ok &= sym(createVad, "SherpaOnnxCreateVoiceActivityDetector");
        ok &= sym(destroyVad, "SherpaOnnxDestroyVoiceActivityDetector");
        ok &= sym(vadAccept, "SherpaOnnxVoiceActivityDetectorAcceptWaveform");
        ok &= sym(vadEmpty, "SherpaOnnxVoiceActivityDetectorEmpty");
        ok &= sym(vadDetected, "SherpaOnnxVoiceActivityDetectorDetected");
        ok &= sym(vadFront, "SherpaOnnxVoiceActivityDetectorFront");
        ok &= sym(vadDestroySeg, "SherpaOnnxDestroySpeechSegment");
        ok &= sym(vadPop, "SherpaOnnxVoiceActivityDetectorPop");
        ok &= sym(vadFlush, "SherpaOnnxVoiceActivityDetectorFlush");
        ok &= sym(vadReset, "SherpaOnnxVoiceActivityDetectorReset");
        return ok;
    }
};

// 轻度自动增益（对齐 audio.normalize_gain：目标峰值 0.85，最大 6 倍）
void normalizeGain(std::vector<float>& x) {
    if (x.empty()) return;
    float peak = 0.0f;
    for (float v : x) peak = (std::max)(peak, std::fabs(v));
    if (peak < 1e-4f) return;
    float gain = (std::min)(6.0f, 0.85f / peak);
    if (gain <= 1.02f) return;
    for (float& v : x) v = (std::max)(-1.0f, (std::min)(1.0f, v * gain));
}

// ------------------------------- WASAPI 采集 -------------------------------
const PROPERTYKEY kPkeyFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

struct ComScope {
    bool ok = false;
    ComScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ok = SUCCEEDED(hr);
    }
    ~ComScope() {
        if (ok) CoUninitialize();
    }
};

struct DeviceEnum {
    IMMDeviceEnumerator* en = nullptr;
    DeviceEnum() {
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    }
    ~DeviceEnum() {
        if (en) en->Release();
    }
    IMMDeviceCollection* collect(bool loopback, EDataFlow* outFlow) {
        if (!en) return nullptr;
        EDataFlow flow = loopback ? eRender : eCapture;
        if (outFlow) *outFlow = flow;
        IMMDeviceCollection* col = nullptr;
        if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) return nullptr;
        return col;
    }
};

std::wstring deviceFriendlyName(IMMDevice* d) {
    if (!d) return L"";
    IPropertyStore* ps = nullptr;
    if (FAILED(d->OpenPropertyStore(STGM_READ, &ps)) || !ps) return L"";
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring name;
    if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal)
        name = pv.pwszVal;
    PropVariantClear(&pv);
    ps->Release();
    return name;
}

std::wstring deviceEndpointId(IMMDevice* d) {
    if (!d) return L"";
    LPWSTR id = nullptr;
    std::wstring out;
    if (SUCCEEDED(d->GetId(&id)) && id) {
        out = id;
        CoTaskMemFree(id);
    }
    return out;
}

std::wstring defaultAudioDeviceName(bool loopback) {
    ComScope com;
    DeviceEnum de;
    if (!de.en) return L"";
    IMMDevice* d = nullptr;
    if (FAILED(de.en->GetDefaultAudioEndpoint(loopback ? eRender : eCapture, eConsole, &d)) || !d) return L"";
    std::wstring n = deviceFriendlyName(d);
    d->Release();
    return n;
}

std::wstring defaultAudioDeviceId(bool loopback) {
    ComScope com;
    DeviceEnum de;
    if (!de.en) return L"";
    IMMDevice* d = nullptr;
    if (FAILED(de.en->GetDefaultAudioEndpoint(loopback ? eRender : eCapture, eConsole, &d)) || !d) return L"";
    std::wstring id = deviceEndpointId(d);
    d->Release();
    return id;
}

std::vector<LiveAudioDevice> enumAudioDevices(bool loopback) {
    std::vector<LiveAudioDevice> out;
    ComScope com;
    DeviceEnum de;
    if (!de.en) return out;
    IMMDeviceCollection* col = de.collect(loopback, nullptr);
    if (!col) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(col->Item(i, &d)) || !d) continue;
        LiveAudioDevice dev;
        dev.name = deviceFriendlyName(d);
        LPWSTR id = nullptr;
        if (SUCCEEDED(d->GetId(&id)) && id) {
            dev.id = lWtoUtf8(id);
            CoTaskMemFree(id);
        }
        if (!dev.name.empty()) out.push_back(std::move(dev));
        d->Release();
    }
    col->Release();
    return out;
}

struct AudioCapture {
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    WAVEFORMATEX* fmt = nullptr;
    int channels = 0, rate = 48000, bits = 32;
    bool isFloat = true;
    std::vector<float> monoBuf;
    double resPos = 0.0;
    double ratio = 3.0;
    std::vector<float> pending;
    std::wstring devName;
    std::wstring devId;

    ~AudioCapture() { close(); }
    void close() {
        if (client) client->Stop();
        if (capture) { capture->Release(); capture = nullptr; }
        if (client) { client->Release(); client = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
        if (fmt) { CoTaskMemFree(fmt); fmt = nullptr; }
        devName.clear();
        devId.clear();
    }

    bool open(bool loopback, const std::wstring& wantedName, std::wstring& err) {
        DeviceEnum de;
        if (!de.en) { err = L"无法访问音频设备枚举器"; return false; }
        EDataFlow flow = loopback ? eRender : eCapture;
        HRESULT hr = E_FAIL;
        if (!wantedName.empty()) {
            IMMDeviceCollection* col = de.collect(loopback, nullptr);
            if (col) {
                UINT n = 0;
                col->GetCount(&n);
                for (UINT i = 0; i < n && !dev; ++i) {
                    IMMDevice* d = nullptr;
                    if (FAILED(col->Item(i, &d)) || !d) continue;
                    if (deviceFriendlyName(d) == wantedName || deviceEndpointId(d) == wantedName) dev = d;
                    else d->Release();
                }
                col->Release();
            }
        }
        if (!dev) {
            hr = de.en->GetDefaultAudioEndpoint(flow, eConsole, &dev);
            if (FAILED(hr) || !dev) {
                err = loopback ? L"没有可用的默认扬声器，请连接耳机或启用输出设备"
                               : L"没有可用的麦克风";
                return false;
            }
        }
        devName = deviceFriendlyName(dev);
        devId = deviceEndpointId(dev);
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
        if (FAILED(hr) || !client) { err = L"无法打开音频设备"; return false; }
        hr = client->GetMixFormat(&fmt);
        if (FAILED(hr) || !fmt) { err = L"无法读取音频格式"; return false; }
        channels = (std::max)(1, (int)fmt->nChannels);
        rate = (std::max)(8000, (int)fmt->nSamplesPerSec);
        bits = (int)fmt->wBitsPerSample;
        isFloat = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
            auto* sub = (GUID*)((BYTE*)fmt + 24);
            isFloat = sub->Data1 == 3;   // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
        }
        DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 5000000, 0, fmt, nullptr);
        if (FAILED(hr)) {
            // 某些 loopback 端点必须以事件驱动/不同时长初始化
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, fmt, nullptr);
        }
        if (FAILED(hr)) { err = L"音频设备初始化失败"; return false; }
        hr = client->GetService(IID_PPV_ARGS(&capture));
        if (FAILED(hr) || !capture) { err = L"无法创建音频采集客户端"; return false; }
        hr = client->Start();
        if (FAILED(hr)) { err = L"音频设备启动失败"; return false; }
        ratio = (double)rate / 16000.0;
        monoBuf.clear();
        pending.clear();
        resPos = 0.0;
        return true;
    }

    void pushMono(float v) {
        monoBuf.push_back(v);
    }
    void resample() {
        while (resPos + 1.0 < (double)monoBuf.size()) {
            size_t i = (size_t)resPos;
            double f = resPos - (double)i;
            pending.push_back((float)(monoBuf[i] * (1.0 - f) + monoBuf[i + 1] * f));
            resPos += ratio;
        }
        // 低采样率（如 44.1k）时最后一次插值后 resPos 可能越过缓冲区末尾，
        // 必须按实际长度截断，否则 begin()+consumed 越界会导致堆损坏崩溃。
        size_t consumed = (std::min)((size_t)resPos, monoBuf.size());
        if (consumed > 0) {
            monoBuf.erase(monoBuf.begin(), monoBuf.begin() + (std::ptrdiff_t)consumed);
            resPos -= (double)consumed;
            if (resPos < 0) resPos = 0;
        }
    }
    bool readBlock(int blockSamples, std::vector<float>& out, const std::atomic<bool>& stop) {
        while ((int)pending.size() < blockSamples && !stop.load()) {
            UINT32 pkt = 0;
            if (FAILED(capture->GetNextPacketSize(&pkt)) || pkt == 0) {
                Sleep(8);
                continue;
            }
            while (pkt > 0 && (int)pending.size() < blockSamples) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                if (frames > 0) {
                    int bps = (std::max)(1, bits / 8);
                    bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data;
                    for (UINT32 i = 0; i < frames; ++i) {
                        float acc = 0.0f;
                        if (silent) {
                            acc = 0.0f;
                        } else {
                            for (int c = 0; c < channels; ++c) {
                                const BYTE* p = data + ((size_t)i * channels + c) * bps;
                                float v = 0.0f;
                                if (isFloat && bps == 4) {
                                    memcpy(&v, p, 4);
                                } else if (bps == 2) {
                                    int16_t s;
                                    memcpy(&s, p, 2);
                                    v = (float)s / 32768.0f;
                                } else if (bps == 3) {
                                    int32_t s = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
                                    if (s & 0x800000) s |= ~0xFFFFFF;
                                    v = (float)s / 8388608.0f;
                                } else if (bps == 4) {
                                    int32_t s;
                                    memcpy(&s, p, 4);
                                    v = (float)s / 2147483648.0f;
                                }
                                acc += v;
                            }
                            acc /= (float)channels;
                        }
                        if (!std::isfinite(acc)) acc = 0.0f;
                        pushMono(acc);
                    }
                    resample();
                }
                capture->ReleaseBuffer(frames);
                if (FAILED(capture->GetNextPacketSize(&pkt))) break;
            }
        }
        if ((int)pending.size() < blockSamples) return false;
        out.assign(pending.begin(), pending.begin() + blockSamples);
        pending.erase(pending.begin(), pending.begin() + blockSamples);
        return true;
    }
};

// ------------------------------- 翻译 HTTP -------------------------------
std::wstring friendlyHttp(int code) {
    switch (code) {
        case 401: return L"API Key 无效";
        case 402: return L"余额不足";
        case 403: return L"无权限";
        case 404: return L"模型名不对";
        case 422: return L"请求参数错误";
        case 429: return L"请求过于频繁";
        case 500: return L"服务端出错";
        case 503: return L"服务繁忙";
        default: return L"HTTP " + std::to_wstring(code);
    }
}

bool splitBase(const std::string& base, bool& https, std::wstring& host, int& port, std::wstring& pathPrefix) {
    https = base.rfind("https://", 0) == 0;
    std::string rest = base.substr(https ? 8 : (base.rfind("http://", 0) == 0 ? 7 : 0));
    std::string hp = rest, path;
    size_t sl = rest.find('/');
    if (sl != std::string::npos) {
        hp = rest.substr(0, sl);
        path = rest.substr(sl);
    }
    port = https ? 443 : 80;
    size_t colon = hp.find(':');
    if (colon != std::string::npos) {
        port = atoi(hp.substr(colon + 1).c_str());
        hp = hp.substr(0, colon);
    }
    host = lUtf8toW(hp);
    pathPrefix = lUtf8toW(path);
    while (!pathPrefix.empty() && pathPrefix.back() == L'/') pathPrefix.pop_back();
    return !host.empty();
}

// 返回 true=成功拿到完整响应；cancelled 置位表示提前中止
bool httpTranslate(const std::string& base, const std::string& key, const std::string& model,
                   const std::wstring& jp, const std::vector<std::wstring>& context, int contextLines,
                   const std::function<bool()>& cancelled, std::function<void(const std::wstring&)> onDelta,
                   std::wstring& out, std::wstring& err, int& httpCode) {
    out.clear();
    err.clear();
    httpCode = 0;
    if (key.empty()) { err = L"未设置 DeepSeek API Key"; return false; }
    // 构造请求体
    js::Value body;
    body.type = js::Value::Type::Obj;
    body.set("model", js::Value::string(model.empty() ? "deepseek-flash" : model));
    js::Value msgs;
    msgs.type = js::Value::Type::Arr;
    {
        js::Value m;
        m.type = js::Value::Type::Obj;
        m.set("role", js::Value::string("system"));
        m.set("content",
              js::Value::string(lWtoUtf8(
                  L"你是日本动画的日译中字幕翻译。把用户给出的一句日语台词译成简体中文字幕。\n"
                  L"要求：\n"
                  L"1. 只输出译文，不加解释、注音、原文、引号或说话人。\n"
                  L"2. 口语化、简洁，符合中文字幕习惯；保留语气、情绪、时态、否定和疑问。\n"
                  L"3. 保留角色口癖与人设语气（如「〜にゃ」→喵、「〜ですわ」大小姐腔、「〜のじゃ」老派口吻、「〜っス」后辈腔），用自然的中文表达，不要抹平。\n"
                  L"4. 名台词、作品专有名词、招式名使用中文圈通行译法（如「全集中・水の呼吸」→全集中·水之呼吸，「知らない天井だ」→陌生的天花板）。\n"
                  L"5. 网络用语与俚语按语境意译：草→笑死，エモい→戳心/好有感觉，推し→本命/推，尊い→太神了，ワンチャン→有戏，陰キャ→阴角，やばい按褒贬选「绝了/不妙」。\n"
                  L"6. 谐音梗、双关尽量用中文谐音或保留笑点，实在不行就意译。\n"
                  L"7. 原文省略主语时不擅自补出，句子没说完时保留未完成的语气。\n"
                  L"8. 上文仅用于理解指代和语气，不要翻译上文。")));
        msgs.arr.push_back(std::move(m));
    }
    {
        std::wstring user = L"";
        if (contextLines > 0 && !context.empty()) {
            user += L"【上文】\n";
            int start = (std::max)(0, (int)context.size() - contextLines);
            for (int i = start; i < (int)context.size(); ++i) {
                if (i > start) user += L"\n";
                user += context[(size_t)i];
            }
            user += L"\n\n";
        }
        user += L"【台词】\n" + jp;
        js::Value m;
        m.type = js::Value::Type::Obj;
        m.set("role", js::Value::string("user"));
        m.set("content", js::Value::string(lWtoUtf8(user)));
        msgs.arr.push_back(std::move(m));
    }
    body.set("messages", msgs);
    body.set("temperature", js::Value::number(1.0));
    {
        js::Value th;
        th.type = js::Value::Type::Obj;
        th.set("type", js::Value::string("disabled"));
        body.set("thinking", th);
    }
    body.set("max_tokens", js::Value::number(200));
    body.set("stream", js::Value::boolean(true));
    {
        js::Value so;
        so.type = js::Value::Type::Obj;
        so.set("include_usage", js::Value::boolean(true));
        body.set("stream_options", so);
    }
    std::string payload = body.dump();

    bool https = false;
    std::wstring host, prefix;
    int port = 443;
    if (!splitBase(base, https, host, port, prefix)) {
        err = L"无法连接 DeepSeek";
        return false;
    }
    std::wstring path = prefix + L"/chat/completions";
    HINTERNET inet = InternetOpenW(L"Wisland/1.0", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!inet) { err = L"无法连接 DeepSeek"; return false; }
    HINTERNET conn = InternetConnectW(inet, host.c_str(), (INTERNET_PORT)port, nullptr, nullptr,
                                      INTERNET_SERVICE_HTTP, 0, 0);
    if (!conn) {
        InternetCloseHandle(inet);
        err = L"无法连接 DeepSeek";
        return false;
    }
    DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE;
    if (https) flags |= INTERNET_FLAG_SECURE;
    HINTERNET req = HttpOpenRequestW(conn, L"POST", path.c_str(), nullptr, nullptr, nullptr, flags, 0);
    if (!req) {
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        err = L"无法连接 DeepSeek";
        return false;
    }
    DWORD timeoutMs = 15000;
    InternetSetOptionW(req, INTERNET_OPTION_CONNECT_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    InternetSetOptionW(req, INTERNET_OPTION_SEND_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    DWORD recvTimeout = 5000;
    InternetSetOptionW(req, INTERNET_OPTION_RECEIVE_TIMEOUT, &recvTimeout, sizeof(recvTimeout));
    std::wstring hdr = L"Content-Type: application/json\r\nAccept: text/event-stream\r\nAuthorization: Bearer " +
                       lUtf8toW(key) + L"\r\n";
    BOOL sent = HttpSendRequestW(req, hdr.c_str(), (DWORD)hdr.size(), (LPVOID)payload.data(),
                                 (DWORD)payload.size());
    if (!sent) {
        err = L"无法连接 DeepSeek";
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return false;
    }
    DWORD status = 0, sl = sizeof(status);
    HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &sl, nullptr);
    httpCode = (int)status;
    if (status >= 400) {
        err = friendlyHttp((int)status);
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return false;
    }
    std::string acc;
    std::wstring full;
    bool aborted = false;
    bool done = false;
    char buf[2048];
    while (!aborted && !done) {
        if (cancelled && cancelled()) { aborted = true; break; }
        DWORD got = 0;
        BOOL ok = InternetReadFile(req, buf, sizeof(buf), &got);
        if (!ok) {
            DWORD e = GetLastError();
            if (e == ERROR_INTERNET_TIMEOUT && cancelled && cancelled()) aborted = true;
            else if (e != ERROR_SUCCESS) { err = L"请求超时"; }
            break;
        }
        if (got == 0) break;
        acc.append(buf, got);
        size_t nl;
        while ((nl = acc.find('\n')) != std::string::npos) {
            std::string line = acc.substr(0, nl);
            acc.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("data:", 0) != 0) continue;
            std::string data = lTrimAscii(line.substr(5));
            if (data == "[DONE]") { done = true; break; }
            if (data.empty()) continue;
            js::Value v = js::Value::parse(data, nullptr);
            if (v.type != js::Value::Type::Obj) continue;
            const js::Value* choices = v.find("choices");
            if (!choices || choices->type != js::Value::Type::Arr || choices->arr.empty()) continue;
            const js::Value* d = choices->arr[0].find("delta");
            if (!d || d->type != js::Value::Type::Obj) continue;
            const js::Value* c = d->find("content");
            if (!c || c->type != js::Value::Type::Str || c->str.empty()) continue;
            std::wstring piece = lUtf8toW(c->str);
            full += piece;
            if (onDelta) onDelta(piece);
            if (cancelled && cancelled()) { aborted = true; break; }
        }
    }
    InternetCloseHandle(req);
    InternetCloseHandle(conn);
    InternetCloseHandle(inet);
    if (aborted || (cancelled && cancelled())) return false;
    out = lStrip(full);
    if (out.empty()) {
        if (err.empty()) err = L"DeepSeek 未返回译文";
        return false;
    }
    return true;
}

// ------------------------------ 模型下载器（对齐 live/download.py） ------------------------------
bool lSystemProxyPresent() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", 0,
                      KEY_READ, &k) == ERROR_SUCCESS) {
        DWORD en = 0, sz = sizeof(en), type = 0;
        bool on = RegQueryValueExW(k, L"ProxyEnable", nullptr, &type, (LPBYTE)&en, &sz) == ERROR_SUCCESS && en != 0;
        RegCloseKey(k);
        if (on) return true;
    }
    for (const wchar_t* nm : {L"HTTPS_PROXY", L"https_proxy", L"HTTP_PROXY", L"http_proxy", L"ALL_PROXY"}) {
        wchar_t b[512];
        DWORD n = GetEnvironmentVariableW(nm, b, 512);
        if (n > 0 && n < 512) {
            std::wstring v(b, n);
            if (!v.empty()) return true;
        }
    }
    return false;
}

long long lFileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return ((long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}

// ---------------- M-02：实时字幕模型固定校验表 ----------------
// 5 个文件的大小与 SHA-256 均已对照上游 HuggingFace 仓库（LFS oid / 实际下载内容）核对。
// 无论下载源是 huggingface / hf-mirror / 自定义 HF_ENDPOINT / GitHub 回退地址，落盘前与加载前都必须匹配。
struct LiveModelPin {
    const wchar_t* rel;
    long long size;
    const char* sha256;
};
const LiveModelPin kLivePins[5] = {
    {L"silero_vad.onnx", 643854,
     "9e2449e1087496d8d4caba907f23e0bd3f78d91fa552479bb9c23ac09cbb1fd6"},
    {L"haas-ja-v1.0-int8\\tokens.txt", 28704,
     "ec78b13c5d9f156cf0d5fdbd6b5aec5785680f319c92630c11d5d11b14b83a84"},
    {L"haas-ja-v1.0-int8\\decoder.int8.onnx", 3999407,
     "908f927904f173b887df5c8b856a0111b813371f92971084ec8bc1eaff996dfa"},
    {L"haas-ja-v1.0-int8\\joiner.int8.onnx", 3057993,
     "bbd7583a0cad71cc5314d2076057cf7a36de62f9298f708211d9584a6dbbf196"},
    {L"haas-ja-v1.0-int8\\encoder.int8.onnx", 652283116,
     "3c9223f05eb8fb24901709c8b56cfe56459fa01f6702c824085ca16fd979e16f"},
};

std::wstring lBaseName(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

bool lSha256FileHex(const std::wstring& path, std::string& outHex) {
    outHex.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    DWORD objLen = 0, cb = 0, hashLen = 0;
    std::vector<unsigned char> obj;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) goto done;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) != 0) goto done;
    if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLen, sizeof(hashLen), &cb, 0) != 0) goto done;
    obj.resize(objLen);
    if (BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) != 0) goto done;
    {
        std::vector<unsigned char> buf(1 << 20);
        DWORD got = 0;
        while (ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got > 0) {
            if (BCryptHashData(hash, buf.data(), got, 0) != 0) goto done;
        }
        std::vector<unsigned char> dig(hashLen ? hashLen : 32);
        if (BCryptFinishHash(hash, dig.data(), (DWORD)dig.size(), 0) != 0) goto done;
        static const char* hex = "0123456789abcdef";
        outHex.reserve(dig.size() * 2);
        for (unsigned char b : dig) {
            outHex.push_back(hex[b >> 4]);
            outHex.push_back(hex[b & 0xF]);
        }
        ok = true;
    }
done:
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return ok;
}

// 校验缓存：按 路径+大小+修改时间 缓存结果，避免每次 UI 刷新都重算 650MB 的大文件摘要
struct LModelVerifyCache {
    std::wstring path;
    long long size = 0;
    DWORD mtimeLo = 0, mtimeHi = 0;
    bool ok = false;
};
std::mutex gModelVerifyMx;
std::vector<LModelVerifyCache> gModelVerifyCache;

bool lVerifyPinnedModel(const std::wstring& path, const LiveModelPin& pin) {
    WIN32_FILE_ATTRIBUTE_DATA ad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &ad)) return false;
    if (ad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    long long sz = ((long long)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
    if (sz != pin.size) return false;
    {
        std::lock_guard<std::mutex> lk(gModelVerifyMx);
        for (const auto& c : gModelVerifyCache) {
            if (c.path == path && c.size == sz && c.mtimeLo == ad.ftLastWriteTime.dwLowDateTime &&
                c.mtimeHi == ad.ftLastWriteTime.dwHighDateTime)
                return c.ok;
        }
    }
    std::string hex;
    bool ok = lSha256FileHex(path, hex) && hex == pin.sha256;
    {
        std::lock_guard<std::mutex> lk(gModelVerifyMx);
        if (gModelVerifyCache.size() > 64) gModelVerifyCache.clear();
        gModelVerifyCache.push_back(
            LModelVerifyCache{path, sz, ad.ftLastWriteTime.dwLowDateTime, ad.ftLastWriteTime.dwHighDateTime, ok});
    }
    return ok;
}

bool lVerifyAllHaasModels(const std::wstring& root) {
    for (const auto& pin : kLivePins)
        if (!lVerifyPinnedModel(root + L"\\" + pin.rel, pin)) return false;
    return true;
}

void lEnsureDir(const std::wstring& dir) {
    if (dir.empty()) return;
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        wchar_t ch = dir[i];
        cur.push_back(ch);
        if (ch == L'\\' || ch == L'/') {
            if (cur.size() > 3 && !(cur.size() == 3 && cur[1] == L':')) CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

bool lParseUrl(const std::string& url, bool& https, std::wstring& host, int& port, std::wstring& path) {
    https = false;
    size_t p = url.find("://");
    if (p == std::string::npos) return false;
    std::string scheme = url.substr(0, p);
    for (auto& c : scheme) c = (char)tolower((unsigned char)c);
    https = (scheme == "https");
    std::string rest = url.substr(p + 3);
    size_t slash = rest.find('/');
    std::string hp = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string pa = slash == std::string::npos ? "/" : rest.substr(slash);
    port = https ? 443 : 80;
    size_t colon = hp.rfind(':');
    if (colon != std::string::npos) {
        port = atoi(hp.substr(colon + 1).c_str());
        hp = hp.substr(0, colon);
    }
    if (hp.empty()) return false;
    host = lUtf8toW(hp);
    path = lUtf8toW(pa);
    return true;
}

// 返回 0 成功；1 已取消；2 服务器返回 416（文件已完整）；-1 失败（codeOut 为错误号/HTTP 状态）
int lHttpGetToFile(const std::string& url, const std::wstring& part, long long& have,
                   const std::function<void(long long)>& onBytes, const std::atomic<bool>& cancel, DWORD& codeOut) {
    codeOut = 0;
    bool https = false;
    std::wstring host, path;
    int port = 0;
    if (!lParseUrl(url, https, host, port, path)) {
        codeOut = 12005;
        return -1;
    }
    HINTERNET inet = InternetOpenW(L"wisland", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!inet) {
        codeOut = GetLastError();
        return -1;
    }
    DWORD to = 6000;
    InternetSetOptionW(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &to, sizeof(to));
    InternetSetOptionW(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &to, sizeof(to));
    InternetSetOptionW(inet, INTERNET_OPTION_SEND_TIMEOUT, &to, sizeof(to));
    HINTERNET conn = InternetConnectW(inet, host.c_str(), (INTERNET_PORT)port, nullptr, nullptr,
                                      INTERNET_SERVICE_HTTP, 0, 0);
    if (!conn) {
        codeOut = GetLastError();
        InternetCloseHandle(inet);
        return -1;
    }
    DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_UI | INTERNET_FLAG_KEEP_CONNECTION;
    if (https) flags |= INTERNET_FLAG_SECURE;
    const wchar_t* accept[] = {L"*/*", nullptr};
    HINTERNET req = HttpOpenRequestW(conn, L"GET", path.c_str(), nullptr, nullptr, accept, flags, 0);
    if (!req) {
        codeOut = GetLastError();
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return -1;
    }
    std::wstring hdr;
    if (have > 0) hdr = L"Range: bytes=" + std::to_wstring(have) + L"-";
    BOOL ok = HttpSendRequestW(req, hdr.empty() ? nullptr : hdr.c_str(), hdr.empty() ? 0 : (DWORD)-1L, nullptr, 0);
    if (!ok) {
        codeOut = GetLastError();
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return -1;
    }
    DWORD status = 0, sl = sizeof(status);
    if (!HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &sl, nullptr)) status = 0;
    if (status == 416) {
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return 2;
    }
    if (status != 200 && status != 206) {
        codeOut = status ? status : 12000;
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return -1;
    }
    if (have > 0 && status != 206) have = 0;  // 服务器不支持续传：从头下
    std::ofstream f(part, have > 0 ? (std::ios::binary | std::ios::app) : (std::ios::binary | std::ios::trunc));
    if (!f) {
        codeOut = 12005;
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return -1;
    }
    onBytes(have);
    char buf[65536];
    DWORD got = 0;
    BOOL rok = TRUE;
    while ((rok = InternetReadFile(req, buf, sizeof(buf), &got)) && got > 0) {
        if (cancel.load()) {
            f.close();
            InternetCloseHandle(req);
            InternetCloseHandle(conn);
            InternetCloseHandle(inet);
            return 1;
        }
        f.write(buf, (std::streamsize)got);
        have += got;
        onBytes(have);
    }
    f.flush();
    bool wok = (bool)f;
    f.close();
    DWORD rerr = rok ? 0 : GetLastError();
    InternetCloseHandle(req);
    InternetCloseHandle(conn);
    InternetCloseHandle(inet);
    if (!rok || !wok) {
        codeOut = rerr ? rerr : 12005;
        return -1;
    }
    return 0;
}

}  // namespace

// ------------------------------ LiveService::Impl ------------------------------
struct LiveService::Impl {
    Sherpa sherpa;
    const SherpaOnnxOfflineRecognizer* recognizer = nullptr;
    const SherpaOnnxVoiceActivityDetector* vad = nullptr;

    std::wstring modelsRoot, vadPath, modelPath, tokensPath;
    // 配置副本
    std::string source = "loopback";
    std::wstring deviceName;
    int blockMs = 80;
    float vadThreshold = 0.4f;
    float minSilence = 0.35f, minSpeech = 0.2f, maxSpeech = 10.0f;
    bool partial = true;
    int draftInterval = 500;
    int finalThreads = 6;
    int maxSegment = 10;
    bool transEnabled = true, transLive = true;
    int liveMinInterval = 900, liveMinNewChars = 4, contextLines = 3;
    std::string key, base, model;
    live_text::SegmenterConfig segCfg;

    ~Impl() { freeModels(); }
    void freeModels() {
        if (vad && sherpa.destroyVad) { sherpa.destroyVad(vad); vad = nullptr; }
        if (recognizer && sherpa.destroyRec) { sherpa.destroyRec(recognizer); recognizer = nullptr; }
        if (sherpa.lib) { FreeLibrary(sherpa.lib); sherpa.lib = nullptr; }
    }

    std::wstring transcribe(const std::vector<float>& samples) {
        if (!recognizer || !sherpa.createStream) return L"";
        std::vector<float> x = samples;
        normalizeGain(x);
        const SherpaOnnxOfflineStream* st = sherpa.createStream(recognizer);
        if (!st) return L"";
        sherpa.acceptWave(st, 16000, x.data(), (int32_t)x.size());
        sherpa.decode(recognizer, st);
        const SherpaOnnxOfflineRecognizerResult* r = sherpa.getResult(st);
        std::wstring out;
        if (r && r->text) out = lStrip(lUtf8toW(r->text));
        if (r) sherpa.destroyResult(r);
        sherpa.destroyStream(st);
        return out;
    }
};

// ------------------------------ LiveService ------------------------------
LiveService::LiveService() : impl_(new Impl) {}
LiveService::~LiveService() { shutdown(); }

static std::string liveDeviceKey(const std::string& source) {
    return source == "mic" ? "live.audio.mic_device" : "live.audio.device";
}

void LiveService::loadSettings() {
    js::Value root = cfg_ ? cfg_->snapshot() : js::Value();
    auto num = [&](const char* path, double def) { return root.numOr(path, def); };
    auto str = [&](const char* path, std::string def) { return root.strOr(path, def); };
    auto bl = [&](const char* path, bool def) { return root.boolOr(path, def); };
    Impl& I = *impl_;
    I.modelsRoot = lModelsRoot(cfg_);
    I.source = str("live.audio.source", "loopback");
    if (I.source != "loopback" && I.source != "mic") I.source = "loopback";
    I.deviceName = lUtf8toW(str(liveDeviceKey(I.source).c_str(), ""));
    // 系统声音优先跟随当前默认输出（本地软件音频）；旧配置里恰好保存的是默认设备时改为跟随
    if (I.source == "loopback" && !I.deviceName.empty()) {
        std::wstring defName = defaultAudioDeviceName(true);
        std::wstring defId = defaultAudioDeviceId(true);
        if (I.deviceName == defName || I.deviceName == defId) I.deviceName.clear();
    }
    I.blockMs = (int)std::lround(num("live.audio.block_ms", 80));
    if (I.blockMs < 20) I.blockMs = 20;
    if (I.blockMs > 1000) I.blockMs = 1000;
    I.vadThreshold = (float)num("live.vad.threshold", 0.4);
    I.minSilence = (float)num("live.vad.min_silence_ms", 350) / 1000.0f;
    I.minSpeech = (float)num("live.vad.min_speech_ms", 200) / 1000.0f;
    I.maxSpeech = (float)num("live.vad.max_segment_s", 10.0);
    I.partial = bl("live.asr.partial", true);
    {
        std::string dm = str("live.asr.draft_mode", "rolling");
        if (dm != "rolling" && dm != "streaming") I.partial = false;  // 对齐原版 draft_mode=off
    }
    I.draftInterval = (int)std::lround(num("live.asr.draft_interval_ms", 500));
    if (I.draftInterval < 100) I.draftInterval = 100;
    I.finalThreads = (int)std::lround(num("live.asr.final_threads", 6));
    if (I.finalThreads < 1) I.finalThreads = 1;
    if (I.finalThreads > 32) I.finalThreads = 32;
    I.maxSegment = (int)std::lround(num("live.asr.max_segment_s", 10.0));
    if (I.maxSegment < 1) I.maxSegment = 1;
    I.transEnabled = bl("live.translate.enabled", true);
    I.transLive = bl("live.translate.live", true);
    I.liveMinInterval = (int)std::lround(num("live.translate.live_min_interval_ms", 900));
    I.liveMinNewChars = (int)std::lround(num("live.translate.live_min_new_chars", 4));
    I.contextLines = (int)std::lround(num("live.translate.context_lines", 3));
    I.segCfg.enabled = bl("live.segment.enabled", true);
    // 低延迟断句：VAD 在 350ms 静音后已切出片段，这里不再额外等 1.6s 长停顿。
    // 旧版默认值（450/800/1600/8000）自动迁移到新默认值，用户手动改过的其它值保持不变。
    auto segInt = [&](const char* path, double def, int legacy, int fast) {
        int v = (int)std::lround(num(path, def));
        return v == legacy ? fast : v;
    };
    I.segCfg.pauseShortMs = segInt("live.segment.pause_short_ms", 250, 450, 250);
    I.segCfg.pauseMediumMs = segInt("live.segment.pause_medium_ms", 400, 800, 400);
    I.segCfg.pauseLongMs = segInt("live.segment.pause_long_ms", 500, 1600, 500);
    I.segCfg.maxSentenceChars = (int)std::lround(num("live.segment.max_sentence_chars", 60));
    I.segCfg.maxBufferChars = (int)std::lround(num("live.segment.max_buffer_chars", 180));
    I.segCfg.maxWaitMs = segInt("live.segment.max_wait_ms", 3000, 8000, 3000);
    I.segCfg = I.segCfg.normalized();

    key_ = lTrimAscii(str("translate.api_key", ""));
    base_ = lTrimAscii(str("translate.base_url", ""));
    model_ = lTrimAscii(str("translate.model", ""));
    if (key_.empty()) {
        std::string from = lTrimAscii(str("translate.import_from", ""));
        if (!from.empty()) {
            std::wstring path = lExpandEnv(lUtf8toW(from));
            std::ifstream f(path, std::ios::binary);
            if (f) {
                std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                js::Value r = js::Value::parse(raw, nullptr);
                key_ = lTrimAscii(r.strOr("translate.api_key", ""));
                if (base_.empty()) base_ = lTrimAscii(r.strOr("translate.base_url", ""));
                if (model_.empty()) model_ = lTrimAscii(r.strOr("translate.model", ""));
            }
        }
    }
    while (!base_.empty() && base_.back() == '/') base_.pop_back();
    if (base_.empty()) base_ = "https://api.deepseek.com";
    if (model_.empty()) model_ = "deepseek-flash";
    transOn_ = I.transEnabled && !key_.empty();
    transLive_ = transOn_ && I.transLive;
    liveMinInterval_ = I.liveMinInterval;
    liveMinNewChars_ = I.liveMinNewChars;
    contextLines_ = I.contextLines;
}

void LiveService::setStatus(const std::wstring& s) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.status = s;
    }
    dirty_.store(true);
}
void LiveService::setError(const std::wstring& s) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.error = s;
    }
    dirty_.store(true);
}
void LiveService::setDiag(const std::wstring& audio, const std::wstring& model, const std::wstring& trans,
                          const std::wstring& queue) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        if (!audio.empty()) ui_.audioCheck = audio;
        if (!model.empty()) ui_.modelCheck = model;
        if (!trans.empty()) ui_.transCheck = trans;
        if (!queue.empty()) ui_.queueText = queue;
    }
    dirty_.store(true);
}
// 供 worker 在不覆盖已有字段的情况下更新单项诊断
void LiveService::setPartial(const std::wstring& jp) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.partial = jp;
        if (!jp.empty()) {
            ui_.subJp = jp;
            ui_.subStampMs = GetTickCount64();
        }
    }
    dirty_.store(true);
}
void LiveService::storeClip(const std::wstring& sid, const std::vector<float>& samples) {
    if (sid.empty() || samples.size() <= 1600) return;
    auto sp = std::make_shared<const std::vector<float>>(samples);
    std::lock_guard<std::mutex> lk(clipMx_);
    for (auto it = clips_.begin(); it != clips_.end(); ++it) {
        if (it->first == sid) {
            clips_.erase(it);
            break;
        }
    }
    clips_.push_back({sid, std::move(sp)});
    while (clips_.size() > 80) clips_.pop_front();
}

std::vector<float> LiveService::clipAudio(const std::wstring& sid) {
    if (sid.empty()) return {};
    std::lock_guard<std::mutex> lk(clipMx_);
    for (auto it = clips_.rbegin(); it != clips_.rend(); ++it) {
        if (it->first == sid) return *it->second;
    }
    return {};
}

void LiveService::addSegment(const std::wstring& sid, const std::wstring& jp) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        LiveRow r;
        r.sid = sid;
        r.jp = jp;
        r.zh = ui_.partialZh;   // 草稿译文先挂到这一句，等最终译文覆盖
        r.final = false;
        ui_.rows.push_back(r);
        if (ui_.rows.size() > 80) ui_.rows.erase(ui_.rows.begin(), ui_.rows.begin() + (std::ptrdiff_t)(ui_.rows.size() - 80));
        ui_.partial.clear();
        ui_.partialZh.clear();
        ui_.subJp = jp;
        ui_.subStampMs = GetTickCount64();
    }
    dirty_.store(true);
}
void LiveService::applyLiveZh(const std::wstring& sid, const std::wstring& zh) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        bool found = false;
        for (auto it = ui_.rows.rbegin(); it != ui_.rows.rend(); ++it) {
            if (it->sid == sid) {
                found = true;
                if (!it->final) it->zh = zh;
                break;
            }
        }
        if (!found) ui_.partialZh = zh;
        ui_.subZh = zh;
        ui_.subStampMs = GetTickCount64();
    }
    dirty_.store(true);
}
void LiveService::applyFinalZh(const std::wstring& sid, const std::wstring& zh) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        bool found = false;
        for (auto it = ui_.rows.rbegin(); it != ui_.rows.rend(); ++it) {
            if (it->sid == sid) {
                it->zh = zh;
                it->final = true;
                found = true;
                break;
            }
        }
        if (!found) {
            LiveRow r;
            r.sid = sid;
            r.zh = zh;
            r.final = true;
            ui_.rows.push_back(r);
            if (ui_.rows.size() > 80) ui_.rows.erase(ui_.rows.begin(), ui_.rows.begin() + (std::ptrdiff_t)(ui_.rows.size() - 80));
        }
        ui_.subZh = zh;
        ui_.subStampMs = GetTickCount64();
    }
    dirty_.store(true);
}
void LiveService::setLevel(float v) {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.level = v;
    }
    dirty_.store(true);
}

LiveUiState LiveService::poll() {
    std::lock_guard<std::mutex> lk(uiMx_);
    ui_.running = running_.load();
    ui_.downloading = downloading_.load();
    LiveUiState s = ui_;
    return s;
}

void LiveService::clearRows() {
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.rows.clear();
        ui_.partial.clear();
        ui_.partialZh.clear();
    }
    dirty_.store(true);
}

std::vector<LiveAudioDevice> LiveService::listDevices(const std::string& source) {
    return enumAudioDevices(source != "mic");
}

std::wstring LiveService::defaultDeviceName(const std::string& source) {
    return defaultAudioDeviceName(source != "mic");
}

bool LiveService::modelsAvailable(std::wstring* detail) {
    std::wstring root = lModelsRoot(nullptr);
    bool ok = true;
    std::wstring why = L"就绪";
    for (const auto& pin : kLivePins) {
        std::wstring p = root + L"\\" + pin.rel;
        if (!lFileExists(p)) {
            ok = false;
            why = L"缺少模型文件 " + lBaseName(pin.rel);
            break;
        }
        // M-02：仅有文件不够，必须与固定 SHA-256/大小一致（截断、串包、被替换都视为未就绪）
        if (!lVerifyPinnedModel(p, pin)) {
            ok = false;
            why = L"模型文件校验未通过（下载不完整或被替换）：" + lBaseName(pin.rel);
            break;
        }
    }
    if (detail) *detail = why;
    return ok;
}

LiveModelInfo LiveService::modelInfo() const {
    LiveModelInfo out;
    out.totalMb = 660;
    std::wstring root = lModelsRoot(cfg_);
    for (const auto& pin : kLivePins) {
        // M-02：按固定大小 + SHA-256 判定（带缓存），不再用“≥90% 大小”猜测
        bool ok = lVerifyPinnedModel(root + L"\\" + pin.rel, pin);
        if (!ok) {
            out.missingCount++;
            out.missingMb += (int)(pin.size / 1000000);
        }
    }
    out.ready = out.missingCount == 0;
    out.downloading = downloading_.load();
    std::lock_guard<std::mutex> lk(uiMx_);
    out.progress = ui_.progress;
    out.status = ui_.status;
    out.error = ui_.error;
    return out;
}

void LiveService::preflight(LiveUiState& st) {
    js::Value root = cfg_ ? cfg_->snapshot() : js::Value();
    std::string src = root.strOr("live.audio.source", "loopback");
    if (src != "loopback" && src != "mic") src = "loopback";
    auto devs = listDevices(src);
    if (devs.empty()) {
        st.audioCheck = src == "loopback" ? L"未找到系统声音设备" : L"未找到麦克风";
    } else {
        std::string cur = root.strOr(liveDeviceKey(src).c_str(), "");
        std::wstring nm;
        bool followDefault = cur.empty();
        if (!cur.empty()) {
            for (const auto& d : devs)
                if (d.name == lUtf8toW(cur) || d.id == cur) nm = d.name;
            if (nm.empty()) followDefault = true;  // 保存的设备已不存在，回退到当前系统默认
        }
        if (nm.empty()) nm = defaultAudioDeviceName(src != "mic");
        if (nm.empty() && !devs.empty()) nm = devs[0].name;
        std::wstring prefix = followDefault ? (src == "loopback" ? L"跟随系统输出 · " : L"跟随系统输入 · ") : L"";
        st.audioCheck = L"就绪（" + prefix + nm + L"）";
    }
    std::wstring detail;
    bool ok = modelsAvailable(&detail);
    if (!ok) st.modelCheck = L"缺少";
    else st.modelCheck = L"就绪";
    // 翻译可用性
    std::string key = lTrimAscii(root.strOr("translate.api_key", ""));
    if (key.empty()) {
        std::string from = lTrimAscii(root.strOr("translate.import_from", ""));
        if (!from.empty()) {
            std::ifstream f(lExpandEnv(lUtf8toW(from)), std::ios::binary);
            if (f) {
                std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                js::Value r = js::Value::parse(raw, nullptr);
                key = lTrimAscii(r.strOr("translate.api_key", ""));
            }
        }
    }
    st.transCheck = key.empty() ? L"未配置 API Key" : lUtf8toW(lTrimAscii(root.strOr("translate.model", "deepseek-flash")));
    if (key.empty()) st.transCheck = L"未配置 API Key";
    else if (root.strOr("translate.model", "").empty()) st.transCheck = L"deepseek-flash";
    st.queueText = L"队列空闲";
    if (st.running) {
        if (st.status.empty()) st.status = src == "loopback" ? L"正在聆听系统声音…" : L"正在聆听麦克风…";
    } else if (st.error.empty() && st.status.empty()) {
        st.status = L"就绪";
    }
}

void LiveService::start() {
    if (shutting_.load()) return;
    if (running_.load()) return;
    if (downloading_.load()) return;
    loadSettings();
    // 模型缺失：自动开始下载（对齐原版 service.start_listen → _download，下完自动开始聆听）
    if (!modelsAvailable(nullptr)) {
        startDownload();
        return;
    }
    if (worker_.joinable()) worker_.join();
    if (transThread_.joinable()) transThread_.join();
    auto devs = enumAudioDevices(impl_->source != "mic");
    std::wstring audioName;
    bool followDefault = impl_->deviceName.empty();
    if (!followDefault) {
        for (const auto& d : devs) {
            if (d.name == impl_->deviceName || lUtf8toW(d.id) == impl_->deviceName) {
                audioName = d.name;
                break;
            }
        }
        if (audioName.empty()) followDefault = true;
    }
    if (audioName.empty()) {
        audioName = defaultAudioDeviceName(impl_->source != "mic");
        if (audioName.empty() && !devs.empty()) audioName = devs[0].name;
    }
    std::wstring audioPrefix = followDefault ? (impl_->source == "loopback" ? L"跟随系统输出 · " : L"跟随系统输入 · ") : L"";
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.error.clear();
        ui_.status = L"正在加载日语识别模型…";
        ui_.audioCheck = devs.empty() ? (impl_->source == "mic" ? L"未找到麦克风" : L"未找到系统声音设备")
                                      : (L"就绪（" + audioPrefix + audioName + L"）");
        ui_.modelCheck = L"加载中…";
        ui_.transCheck = key_.empty() ? L"未配置 API Key" : L"就绪";
        ui_.partial.clear();
        ui_.partialZh.clear();
        ui_.subJp.clear();
        ui_.subZh.clear();
        ui_.subStampMs = GetTickCount64();
        ui_.level = 0.0f;
    }
    dirty_.store(true);
    stop_.store(false);
    running_.store(true);
    {
        std::lock_guard<std::mutex> lk(jobMx_);
        jobs_.clear();
    }
    liveGen_.fetch_add(1);
    lastLiveMs_.store(0);
    lastLiveText_.clear();

    transThread_ = std::thread(&LiveService::runTranslateWorker, this);
    worker_ = std::thread(&LiveService::runWorker, this);
}

void LiveService::stop() {
    stop_.store(true);
    jobCv_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (transThread_.joinable()) transThread_.join();
    liveGen_.fetch_add(1);
    running_.store(false);
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.level = 0.0f;
        ui_.partial.clear();
        ui_.subJp.clear();
        ui_.subZh.clear();
        if (ui_.status == L"正在聆听…" || ui_.status.rfind(L"正在聆听", 0) == 0)
            ui_.status = L"已停止";
    }
    dirty_.store(true);
}

void LiveService::shutdown() {
    shutting_.store(true);
    stop();
    dlCancel_.store(true);
    if (dlThread_.joinable()) {
        if (dlThread_.get_id() != std::this_thread::get_id()) dlThread_.join();
    }
    downloading_.store(false);
}

void LiveService::retryDownload() {
    if (downloading_.load()) return;
    startDownload();
}

void LiveService::cancelDownload() {
    if (!downloading_.load()) return;
    dlCancel_.store(true);
    std::lock_guard<std::mutex> lk(uiMx_);
    ui_.status = L"正在取消下载…";
    dirty_.store(true);
}

void LiveService::startDownload() {
    if (downloading_.load()) return;
    if (dlThread_.joinable()) {
        if (dlThread_.get_id() == std::this_thread::get_id()) return;
        dlThread_.join();
    }
    loadSettings();
    std::wstring root = impl_->modelsRoot;
    struct DlF {
        const wchar_t* rel;
        const char* repo;
        const char* name;
        long long approx;
    };
    static const DlF kFiles[5] = {
        {L"silero_vad.onnx", "R4kSo1997/sherpa-onnx-silero-vad-v5", "silero_vad.onnx", 643854},
        {L"haas-ja-v1.0-int8\\tokens.txt", "csukuangfj/sherpa-onnx-nemo-haas-ja-v1.0-int8",
         "tokens.txt", 28704},
        {L"haas-ja-v1.0-int8\\decoder.int8.onnx", "csukuangfj/sherpa-onnx-nemo-haas-ja-v1.0-int8",
         "decoder.int8.onnx", 3999407},
        {L"haas-ja-v1.0-int8\\joiner.int8.onnx", "csukuangfj/sherpa-onnx-nemo-haas-ja-v1.0-int8",
         "joiner.int8.onnx", 3057993},
        {L"haas-ja-v1.0-int8\\encoder.int8.onnx", "csukuangfj/sherpa-onnx-nemo-haas-ja-v1.0-int8",
         "encoder.int8.onnx", 652283116},
    };
    std::vector<int> todo;
    for (int i = 0; i < (int)(sizeof(kFiles) / sizeof(kFiles[0])); ++i) {
        // M-02：已存在但大小/摘要不符（截断、串包、被替换）也视为缺失，重新下载
        if (!lVerifyPinnedModel(root + L"\\" + kFiles[i].rel, kLivePins[i])) todo.push_back(i);
    }
    if (todo.empty()) return;
    long long total = 0;
    for (int i : todo) total += kFiles[i].approx;
    if (total <= 0) total = 1;
    dlCancel_.store(false);
    downloading_.store(true);
    LiveUiState pf;
    preflight(pf);
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.downloading = true;
        ui_.status = L"正在连接下载服务器…";
        ui_.error.clear();
        ui_.progress = 0;
        ui_.audioCheck = pf.audioCheck;
        ui_.modelCheck = pf.modelCheck;
        ui_.transCheck = pf.transCheck;
        ui_.queueText = pf.queueText;
    }
    dirty_.store(true);
    dlThread_ = std::thread([this, root, todo, total]() {
        auto finishCancel = [&]() {
            {
                std::lock_guard<std::mutex> lk(uiMx_);
                ui_.downloading = false;
                ui_.status = L"已取消下载";
                ui_.error.clear();
            }
            downloading_.store(false);
            dirty_.store(true);
        };
        auto finishFail = [&](const std::string& err) {
            {
                std::lock_guard<std::mutex> lk(uiMx_);
                ui_.downloading = false;
                ui_.status = L"模型下载失败";
                ui_.error = L"模型下载失败（" + lUtf8toW(err) + L"），检查网络或代理后再点一次会接着下载";
            }
            downloading_.store(false);
            dirty_.store(true);
        };
        bool prox = lSystemProxyPresent();
        std::vector<std::string> eps;
        if (const char* he = getenv("HF_ENDPOINT")) {
            std::string e = lTrimAscii(he);
            while (!e.empty() && e.back() == '/') e.pop_back();
            // M-02：自定义镜像只接受 HTTPS，避免下载过程被篡改（摘要校验仍是最终防线）
            if (e.rfind("https://", 0) == 0) eps.push_back(e);
        }
        const char* order[2] = {prox ? "https://huggingface.co" : "https://hf-mirror.com",
                                prox ? "https://hf-mirror.com" : "https://huggingface.co"};
        for (auto e : order)
            if (std::find(eps.begin(), eps.end(), e) == eps.end()) eps.push_back(e);
        long long doneBase = 0;
        std::string lastErr = "网络错误";
        for (int idx : todo) {
            if (dlCancel_.load()) {
                finishCancel();
                return;
            }
            const DlF& lf = kFiles[idx];
            std::wstring dest = root + L"\\" + lf.rel;
            std::wstring dir = dest.substr(0, dest.find_last_of(L"\\/"));
            lEnsureDir(dir);
            std::wstring part = dest + L".part";
            std::vector<std::string> urls;
            std::string rev = std::string(lf.repo) == "R4kSo1997/sherpa-onnx-silero-vad-v5"
                                  ? "4a6e5a75370a3ca741c950f8feda0dbed11c18ac"
                                  : "main";
            for (size_t ei = 0; ei < eps.size(); ++ei) {
                urls.push_back(eps[ei] + "/" + lf.repo + "/resolve/" + rev + "/" + lf.name);
                if (ei == 0 && std::string(lf.name) == "silero_vad.onnx")
                    urls.push_back("https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/silero_vad.onnx");
            }
            bool got = false;
            auto onBytes = [&](long long n) {
                double frac = (std::min)(1.0, (double)(doneBase + n) / (double)total);
                int per = (int)(frac * 100.0 + 0.5);
                if (per > 100) per = 100;
                wchar_t buf[128];
                swprintf(buf, 128, L"正在下载识别模型 %d%%（%.0f / %.0f MB）", per,
                         (double)(doneBase + n) / 1e6, (double)total / 1e6);
                {
                    std::lock_guard<std::mutex> lk(uiMx_);
                    ui_.downloading = true;
                    ui_.progress = per * 10;
                    if (ui_.progress > 1000) ui_.progress = 1000;
                    ui_.status = buf;
                }
                dirty_.store(true);
            };
            for (const auto& url : urls) {
                if (dlCancel_.load()) {
                    finishCancel();
                    return;
                }
                long long h = lFileSize(part);
                DWORD code = 0;
                int r = lHttpGetToFile(url, part, h, onBytes, dlCancel_, code);
                if (r == 1) {
                    finishCancel();
                    return;
                }
                if (r == 2) {
                    // M-02：416 仅在分片确实完整且摘要匹配时才接受（服务器可能把残缺分片当成完整）
                    if (lVerifyPinnedModel(part, kLivePins[idx])) {
                        DeleteFileW(dest.c_str());
                        if (MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) got = true;
                        else code = GetLastError();
                    } else {
                        DeleteFileW(part.c_str());
                        code = 0;
                        lastErr = "模型文件校验失败，已丢弃损坏分片";
                    }
                } else if (r == 0) {
                    // M-02：下载完成后必须大小 + SHA-256 匹配固定值，否则删除分片并换下一个源重试
                    if (lVerifyPinnedModel(part, kLivePins[idx])) {
                        DeleteFileW(dest.c_str());
                        if (MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) got = true;
                        else code = GetLastError();
                    } else {
                        DeleteFileW(part.c_str());
                        code = 0;
                        lastErr = "模型文件校验失败，已丢弃损坏分片";
                    }
                }
                if (got) break;
                if (code != 0) lastErr = std::string("网络错误 ") + std::to_string((unsigned long)code);
            }
            if (!got) {
                finishFail(lastErr);
                return;
            }
            doneBase += lf.approx;
        }
        {
            std::lock_guard<std::mutex> lk(uiMx_);
            ui_.downloading = false;
            ui_.status = L"模型下载完成";
            ui_.error.clear();
            ui_.progress = 1000;
        }
        downloading_.store(false);
        dirty_.store(true);
        if (!shutting_.load()) start();
    });
}

void LiveService::enqueueTranslate(bool final, int gen, const std::wstring& sid, const std::wstring& jp,
                                   const std::wstring& partialZh) {
    if (!transOn_) return;
    TransJob job;
    job.final = final;
    job.gen = gen;
    job.sid = sid;
    job.jp = jp;
    job.zh = partialZh;
    int pending = 0;
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        int start = (std::max)(0, (int)ui_.rows.size() - contextLines_);
        for (int i = start; i < (int)ui_.rows.size(); ++i) {
            if (!ui_.rows[(size_t)i].jp.empty() && ui_.rows[(size_t)i].sid != sid)
                job.context.push_back(ui_.rows[(size_t)i].jp);
        }
    }
    {
        std::lock_guard<std::mutex> lk(jobMx_);
        if (!final) {
            // 只保留最新一句实时预览
            jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [](const TransJob& j) { return !j.final; }),
                        jobs_.end());
        }
        jobs_.push_back(std::move(job));
        pending = (int)jobs_.size();
    }
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        ui_.queueText = pending > 0 ? L"队列 " + std::to_wstring(pending) + L" 条" : L"队列空闲";
    }
    jobCv_.notify_one();
    dirty_.store(true);
}

std::wstring LiveService::translateOne(const TransJob& job, bool& cancelled) {
    cancelled = false;
    std::wstring out, err;
    int httpCode = 0;
    std::function<bool()> isCancelled;
    if (job.final) {
        isCancelled = [&]() { return stop_.load(); };
    } else {
        int gen = job.gen;
        isCancelled = [&]() { return stop_.load() || liveGen_.load() != gen; };
    }
    std::function<void(const std::wstring&)> onDelta;
    if (job.final) {
        // 定稿也流式上屏：首 token 到达即显示，不等整句响应结束
        std::wstring sid = job.sid;
        std::shared_ptr<std::wstring> acc = std::make_shared<std::wstring>();
        onDelta = [this, acc, sid](const std::wstring& piece) {
            *acc += piece;
            if (!stop_.load()) applyLiveZh(sid, lStrip(*acc));
        };
    } else {
        int gen = job.gen;
        std::wstring sid = job.sid;
        std::shared_ptr<std::wstring> acc = std::make_shared<std::wstring>();
        onDelta = [this, acc, sid, gen](const std::wstring& piece) {
            *acc += piece;
            if (liveGen_.load() == gen && !stop_.load()) applyLiveZh(sid, lStrip(*acc));
        };
    }
    bool ok = httpTranslate(base_, key_, model_, job.jp, job.context, contextLines_, isCancelled, onDelta, out, err,
                            httpCode);
    if (!ok) {
        if (isCancelled()) cancelled = true;
        else {
            setError(L"翻译失败：" + err);
            setDiag(L"", L"", err, L"");
        }
        return L"";
    }
    return out;
}

void LiveService::runTranslateWorker() {
    for (;;) {
        TransJob job;
        bool has = false;
        {
            std::unique_lock<std::mutex> lk(jobMx_);
            jobCv_.wait_for(lk, std::chrono::milliseconds(180), [&]() { return stop_.load() || !jobs_.empty(); });
            if (!jobs_.empty()) {
                job = std::move(jobs_.front());
                jobs_.pop_front();
                has = true;
            } else if (stop_.load()) {
                break;
            }
        }
        if (has) {
            if (!job.final && liveGen_.load() != job.gen) {
                // 已过时的实时预览，跳过
            } else {
                bool cancelled = false;
                std::wstring zh = translateOne(job, cancelled);
                if (!cancelled && !zh.empty()) {
                    if (job.final) applyFinalZh(job.sid, zh);
                    else if (liveGen_.load() == job.gen) applyLiveZh(job.sid, zh);
                }
            }
            int pending = 0;
            {
                std::lock_guard<std::mutex> lk(jobMx_);
                pending = (int)jobs_.size();
            }
            setDiag(L"", L"", L"", pending > 0 ? L"队列 " + std::to_wstring(pending) + L" 条" : L"队列空闲");
        }
        if (stop_.load()) {
            bool empty = true;
            {
                std::lock_guard<std::mutex> lk(jobMx_);
                empty = jobs_.empty();
            }
            if (empty) break;
        }
    }
}

void LiveService::runWorker() {
    Impl& I = *impl_;
    ComScope com;
    std::wstring err;
    liveDbg("worker start");
    // 1) 加载 sherpa 与先建 VAD，再建识别模型
    setStatus(L"正在加载日语识别模型…");
    liveDbg("loading sherpa");
    if (!I.sherpa.load()) {
        setDiag(L"", L"未找到识别库", L"", L"队列空闲");
        setError(L"未找到 sherpa-onnx 运行库（sherpa-onnx-c-api.dll）");
        setStatus(L"启动失败");
        running_.store(false);
        stop_.store(true);
        return;
    }
    I.vadPath = I.modelsRoot + L"\\silero_vad.onnx";
    bool useHaas = lHasHaas(I.modelsRoot);
    std::wstring haasDir = I.modelsRoot + L"\\" + kHaasDir;
    std::wstring legacyDir = I.modelsRoot + L"\\" + kLegacyDir;
    I.modelPath = useHaas ? (haasDir + L"\\encoder.int8.onnx") : (legacyDir + L"\\model.int8.onnx");
    I.tokensPath = useHaas ? (haasDir + L"\\tokens.txt") : (legacyDir + L"\\tokens.txt");
    if (useHaas) {
        // M-02：启动加载前校验全部固定摘要，避免加载被替换/损坏的模型
        if (!lVerifyAllHaasModels(I.modelsRoot) || !lFileExists(I.vadPath)) {
            setDiag(L"", L"模型校验失败", transOn_ ? L"" : L"未配置 API Key", L"队列空闲");
            setError(L"实时字幕模型文件缺失或校验未通过，请重新下载模型：" + I.modelsRoot);
            setStatus(L"启动失败");
            running_.store(false);
            stop_.store(true);
            return;
        }
    } else if (!lFileExists(I.vadPath) || !lFileExists(I.modelPath) || !lFileExists(I.tokensPath)) {
        setDiag(L"", L"缺少", transOn_ ? L"" : L"未配置 API Key", L"队列空闲");
        setError(L"缺少实时字幕模型文件：" + I.modelsRoot);
        setStatus(L"启动失败");
        running_.store(false);
        stop_.store(true);
        return;
    }
    std::string vadU = lWtoUtf8(I.vadPath), modelU = lWtoUtf8(I.modelPath), tokU = lWtoUtf8(I.tokensPath);
    std::wstring encPath = haasDir + L"\\encoder.int8.onnx";
    std::wstring decPath = haasDir + L"\\decoder.int8.onnx";
    std::wstring joiPath = haasDir + L"\\joiner.int8.onnx";
    std::string encU = lWtoUtf8(encPath), decU = lWtoUtf8(decPath), joiU = lWtoUtf8(joiPath);
    SherpaOnnxVadModelConfig vc{};
    vc.silero_vad.model = vadU.c_str();
    vc.silero_vad.threshold = I.vadThreshold;
    vc.silero_vad.min_silence_duration = I.minSilence;
    vc.silero_vad.min_speech_duration = I.minSpeech;
    vc.silero_vad.window_size = 512;
    vc.silero_vad.max_speech_duration = (float)I.maxSegment;
    vc.sample_rate = 16000;
    vc.num_threads = 1;
    vc.provider = "cpu";
    liveDbg("sherpa loaded, modelsRoot=" + lWtoUtf8(I.modelsRoot));
    I.vad = I.sherpa.createVad(&vc, 30.0f);
    liveDbg("vad created");
    if (!I.vad) {
        setError(L"语音活动检测模型加载失败");
        setStatus(L"启动失败");
        setDiag(L"", L"加载失败", L"", L"队列空闲");
        running_.store(false);
        stop_.store(true);
        return;
    }
    SherpaOnnxOfflineRecognizerConfig rc{};
    rc.feat_config.sample_rate = 16000;
    rc.feat_config.feature_dim = 80;
    if (useHaas) {
        rc.model_config.transducer.encoder = encU.c_str();
        rc.model_config.transducer.decoder = decU.c_str();
        rc.model_config.transducer.joiner = joiU.c_str();
        rc.model_config.model_type = "nemo_transducer";
    } else {
        rc.model_config.nemo_ctc.model = modelU.c_str();
    }
    rc.model_config.tokens = tokU.c_str();
    rc.model_config.num_threads = I.finalThreads;
    rc.model_config.debug = 0;
    rc.model_config.provider = "cpu";
    I.recognizer = I.sherpa.createRec(&rc);
    liveDbg("recognizer created");
    if (!I.recognizer) {
        setError(L"日语识别模型加载失败");
        setStatus(L"启动失败");
        setDiag(L"", L"加载失败", L"", L"队列空闲");
        running_.store(false);
        stop_.store(true);
        return;
    }
    setDiag(L"", L"就绪", transOn_ ? (transLive_ ? L"就绪（实时）" : L"就绪") : L"未配置 API Key", L"队列空闲");
    if (stop_.load()) { running_.store(false); return; }

    // 2) 打开音频设备
    setStatus(L"正在打开音频设备…");
    AudioCapture cap;
    bool loopback = I.source == "loopback";
    liveDbg("opening audio");
    if (!cap.open(loopback, I.deviceName, err)) {
        setDiag(!cap.devName.empty() ? cap.devName : L"打开失败", L"就绪", L"", L"队列空闲");
        setError(L"找不到音频设备：" + err);
        setStatus(L"启动失败");
        running_.store(false);
        stop_.store(true);
        return;
    }
    setDiag(L"就绪（" + cap.devName + L"）", L"就绪", L"", L"队列空闲");
    setStatus(L"模型就绪，正在聆听…");
    setStatus(L"正在聆听…");
    liveDbg("audio opened name=" + lWtoUtf8(cap.devName) + " rate=" + std::to_string(cap.rate) +
            " ch=" + std::to_string(cap.channels) + " bits=" + std::to_string(cap.bits));

    const int blockSamples = (std::max)(160, 16000 * I.blockMs / 1000);
    std::vector<float> block;
    std::vector<float> segBuf;
    std::wstring curSid;
    long long sidCounter = 0;
    bool speaking = false;
    std::wstring lastPartial;
    int levelCounter = 0;
    int liveLastMs = 0;
    std::wstring liveLastText;
    bool firstBlock = true;
    // 句子级智能断句状态机（对齐原版 live/pipeline.py 的 SentenceSegmenter 调用）
    live_text::SentenceSegmenter segmenter(I.segCfg);
    bool segAvailable = I.segCfg.enabled;
    long long fedSamples = 0;
    long long lastSpeechEndFed = 0;
    // 独立采集线程 + 独立草稿/定稿识别池（对齐原版 pipeline.py：capture / draft_pool(1) / final_pool(1)）
    // 采集线程只负责读包；草稿池与定稿池共享同一个识别器（与原版 FinalASR RLock 同一模型一致），
    // VAD/断句状态仍只在 worker 线程内访问，识别结果通过事件队列回灌 worker 串行处理。
    std::mutex asrMx;
    struct FinalReq {
        long long uttGen = 0;
        std::wstring sid;
        std::vector<float> samples;
        int segStart = 0, segN = 0;
        double trailingMs = 0.0;
        bool forced = false;
        bool segAvail = false;
    };
    struct AsrEvent {
        int kind = 0;  // 0 = rolling draft, 1 = final
        long long gen = 0;
        std::wstring sid;
        std::wstring text;
        FinalReq fin;
    };
    std::mutex capMx;
    std::condition_variable capCv;
    std::deque<std::vector<float>> capQ;
    bool capDone = false;
    std::mutex evMx;
    std::deque<AsrEvent> evQ;
    std::mutex draftMx;
    std::condition_variable draftCv;
    std::deque<AsrEvent> draftQ;
    std::mutex finalMx;
    std::condition_variable finalCv;
    std::deque<FinalReq> finalQ;
    std::atomic<bool> finalBusy{false};
    std::atomic<bool> draftBusy{false};
    std::atomic<unsigned long long> draftNextOkMs{0};
    std::atomic<long long> uttGen{0};
    auto wakeWorker = [&] { capCv.notify_one(); };

    std::thread capTh([&] {
        std::vector<float> b;
        ULONGLONG nextFollowCheck = GetTickCount64() + 2500;
        while (!stop_.load()) {
            // 系统音频跟随当前默认输出设备：在控制中心/系统里切换耳机、显示器后自动重开采集
            if (loopback && I.deviceName.empty() && GetTickCount64() >= nextFollowCheck) {
                nextFollowCheck = GetTickCount64() + 2500;
                std::wstring defId = defaultAudioDeviceId(true);
                if (!defId.empty() && defId != cap.devId) {
                    std::wstring reopenErr;
                    cap.close();
                    if (cap.open(true, L"", reopenErr)) {
                        setDiag(L"就绪（跟随系统输出 · " + cap.devName + L"）", L"就绪",
                                transOn_ ? (transLive_ ? L"就绪（实时）" : L"就绪") : L"未配置 API Key",
                                L"队列空闲");
                    } else {
                        Sleep(200);
                        continue;
                    }
                }
            }
            if (!cap.readBlock(blockSamples, b, stop_)) break;
            {
                std::lock_guard<std::mutex> lk(capMx);
                if (capQ.size() >= 96) capQ.pop_front();  // 最多缓 7.68s，防止无界增长
                capQ.push_back(std::move(b));
                b.clear();
            }
            capCv.notify_one();
        }
        {
            std::lock_guard<std::mutex> lk(capMx);
            capDone = true;
        }
        capCv.notify_one();
    });
    std::thread draftTh([&] {
        for (;;) {
            AsrEvent ev;
            {
                std::unique_lock<std::mutex> lk(draftMx);
                draftCv.wait(lk, [&] { return !draftQ.empty() || stop_.load(); });
                if (stop_.load()) break;
                ev = std::move(draftQ.front());
                draftQ.pop_front();
            }
            unsigned long long started = GetTickCount64();
            std::wstring text;
            if (!stop_.load()) {
                std::lock_guard<std::mutex> lk(asrMx);
                if (!stop_.load()) text = I.transcribe(ev.fin.samples);
            }
            unsigned long long spent = GetTickCount64() - started;
            unsigned long long interval = (unsigned long long)(std::max)(1, I.draftInterval);
            draftNextOkMs.store(started + (std::max)(interval, spent * 2));  // 草稿最多占一半 CPU（DRAFT_CPU_BUDGET=0.5）
            draftBusy.store(false);
            if (!text.empty() && !stop_.load()) {
                ev.kind = 0;
                ev.text = text;
                ev.fin.samples.clear();
                {
                    std::lock_guard<std::mutex> lk(evMx);
                    evQ.push_back(std::move(ev));
                }
                wakeWorker();
            }
        }
    });
    std::thread finalTh([&] {
        for (;;) {
            FinalReq req;
            {
                std::unique_lock<std::mutex> lk(finalMx);
                finalCv.wait(lk, [&] { return !finalQ.empty() || stop_.load(); });
                if (stop_.load()) break;
                req = std::move(finalQ.front());
                finalQ.pop_front();
            }
            finalBusy.store(true);
            std::wstring text;
            if (!stop_.load()) {
                std::lock_guard<std::mutex> lk(asrMx);
                if (!stop_.load()) text = I.transcribe(req.samples);
            }
            bool more = false;
            {
                std::lock_guard<std::mutex> lk(finalMx);
                more = !finalQ.empty();
                if (!more) finalBusy.store(false);
            }
            if (stop_.load()) break;
            AsrEvent ev;
            ev.kind = 1;
            ev.text = std::move(text);
            ev.fin = std::move(req);
            {
                std::lock_guard<std::mutex> lk(evMx);
                evQ.push_back(std::move(ev));
            }
            wakeWorker();
        }
    });
    auto emitFinals = [&](const std::vector<live_text::SentenceFinal>& fins, const std::vector<float>& audio) {
        for (const auto& fin : fins) {
            if (fin.sid.empty() || fin.text.empty()) continue;
            liveGen_.fetch_add(1);
            if (!audio.empty()) storeClip(fin.sid, audio);
            addSegment(fin.sid, fin.text);
            if (transOn_) enqueueTranslate(true, 0, fin.sid, fin.text, L"");
            liveLastMs = 0;
            liveLastText.clear();
            setPartial(L"");
            lastPartial.clear();
        }
    };
    auto flushEvents = [&] {
        for (;;) {
            AsrEvent ev;
            {
                std::lock_guard<std::mutex> lk(evMx);
                if (evQ.empty()) break;
                ev = std::move(evQ.front());
                evQ.pop_front();
            }
            if (ev.kind == 0) {
                // 滚动草稿结果：旧句/已结束/定稿进行中时丢弃
                if (ev.gen != uttGen.load() || !speaking || finalBusy.load()) continue;
                if (!ev.text.empty() && ev.text != lastPartial) {
                    lastPartial = ev.text;
                    setPartial(ev.text);
                    if (transLive_ && !ev.sid.empty()) {
                        int nowI = (int)(GetTickCount64() & 0x7FFFFFFFULL);
                        bool enoughChars = (int)ev.text.size() - (int)liveLastText.size() >= liveMinNewChars_;
                        bool enoughTime = liveLastMs == 0 || nowI - liveLastMs >= liveMinInterval_;
                        if (enoughChars && enoughTime) {
                            liveLastMs = nowI;
                            liveLastText = ev.text;
                            int gen = liveGen_.fetch_add(1) + 1;
                            enqueueTranslate(false, gen, ev.sid, ev.text, L"");
                        }
                    }
                }
                continue;
            }
            // 定稿结果（final_pool 单线程，顺序与提交一致）
            const FinalReq& fr = ev.fin;
            const std::wstring& text = ev.text;
            if (text.empty()) {
                if (fr.segAvail) { /* 保留 segmenter 状态，与原版空文本仅清 partial 一致 */ }
                setPartial(L"");
                lastPartial.clear();
                continue;
            }
            if (fr.segAvail) {
                double t0 = (double)fr.segStart / 16000.0;
                double t1 = (double)(fr.segStart + fr.segN) / 16000.0;
                emitFinals(segmenter.feed(text, t0, t1, 0.0, fr.trailingMs, fr.forced, false), fr.samples);
                liveLastMs = 0;
                liveLastText.clear();
                setPartial(L"");
                lastPartial.clear();
            } else {
                liveGen_.fetch_add(1);   // 取消该句的草稿实时翻译（若有）
                storeClip(fr.sid, fr.samples);
                addSegment(fr.sid, text);
                if (transOn_) enqueueTranslate(true, 0, fr.sid, text, L"");
                liveLastMs = 0;
                liveLastText.clear();
                setPartial(L"");
                lastPartial.clear();
            }
        }
    };

    for (;;) {
        if (stop_.load()) break;
        flushEvents();
        {
            std::unique_lock<std::mutex> lk(capMx);
            capCv.wait(lk, [&] {
                bool hasEv = false;
                {
                    std::lock_guard<std::mutex> el(evMx);
                    hasEv = !evQ.empty();
                }
                return !capQ.empty() || hasEv || capDone || stop_.load();
            });
            if (stop_.load()) break;
            if (capQ.empty()) {
                bool hasEv = false;
                {
                    std::lock_guard<std::mutex> el(evMx);
                    hasEv = !evQ.empty();
                }
                if (hasEv) continue;
                if (capDone) break;
                continue;
            }
            block = std::move(capQ.front());
            capQ.pop_front();
        }
        flushEvents();
        if (block.empty()) continue;
        fedSamples += (long long)block.size();
        if (firstBlock) {
            firstBlock = false;
            double s0 = 0;
            for (float v : block) s0 += (double)v * v;
            liveDbg("first block rms=" + std::to_string(std::sqrt(s0 / (double)block.size())));
        }
        // 音量电平（dB 映射 0~1，每 4 块上报一次）
        double sum = 0.0;
        for (float v : block) sum += (double)v * v;
        double rms = std::sqrt(sum / (double)block.size());
        float level = rms > 1e-6 ? (float)((20.0 * std::log10(rms + 1e-6) + 60.0) / 60.0) : 0.0f;
        level = (std::max)(0.0f, (std::min)(1.0f, level));
        if ((++levelCounter % 4) == 0) setLevel(level);

        I.sherpa.vadAccept(I.vad, block.data(), (int32_t)block.size());
        int detected = I.sherpa.vadDetected(I.vad);
        if (detected) {
            if (!speaking) {
                speaking = true;
                segBuf.clear();
                if (segAvailable) {
                    double gapMs = lastSpeechEndFed > 0 ? (double)(fedSamples - lastSpeechEndFed) / 16.0 : 0.0;
                    emitFinals(segmenter.onSpeechStart(gapMs), {});
                }
                if (curSid.empty()) curSid = L"s" + std::to_wstring(++sidCounter);
            }
            segBuf.insert(segBuf.end(), block.begin(), block.end());
            int maxSamples = I.maxSegment * 16000;
            if ((int)segBuf.size() > maxSamples)
                segBuf.erase(segBuf.begin(), segBuf.begin() + (std::ptrdiff_t)(segBuf.size() - maxSamples));
            // 滚动草稿：提交到独立 draft 线程，不阻塞 VAD/采集循环；定稿进行中时草稿先让路
            if (I.partial && !draftBusy.load() && !finalBusy.load()) {
                unsigned long long nowMs = GetTickCount64();
                if (nowMs >= draftNextOkMs.load() && segBuf.size() >= 11200) {
                    draftBusy.store(true);
                    AsrEvent ev;
                    ev.kind = 0;
                    ev.gen = uttGen.load();
                    ev.sid = curSid;
                    ev.fin.samples = segBuf;
                    {
                        std::lock_guard<std::mutex> lk(draftMx);
                        draftQ.push_back(std::move(ev));
                    }
                    draftCv.notify_one();
                }
            }
        }
        // 取出 VAD 定稿片段
        while (!I.sherpa.vadEmpty(I.vad)) {
            const SherpaOnnxSpeechSegment* seg = I.sherpa.vadFront(I.vad);
            if (!seg) { I.sherpa.vadPop(I.vad); continue; }
            int32_t segStart = seg->start;
            int32_t segN = seg->n;
            std::vector<float> samples(seg->samples, seg->samples + seg->n);
            I.sherpa.vadDestroySeg(seg);
            I.sherpa.vadPop(I.vad);
            if (stop_.load()) break;
            if (curSid.empty()) curSid = L"s" + std::to_wstring(++sidCounter);
            FinalReq fr;
            fr.uttGen = uttGen.load();
            fr.sid = curSid;
            fr.samples = samples;
            fr.segStart = segStart;
            fr.segN = segN;
            fr.segAvail = segAvailable;
            if (segAvailable) {
                double trailingMs = (std::max)(0.0, (double)(fedSamples - (segStart + segN)) / 16.0);
                fr.trailingMs = trailingMs;
                fr.forced = (double)segN / 16000.0 >= (double)I.maxSegment - 0.1;
                lastSpeechEndFed = (long long)segStart + segN;
            }
            curSid.clear();
            uttGen.fetch_add(1);      // 本段滚动草稿失效
            // 不在这里取消草稿实时翻译：让它继续跑完，定稿句子提交时会取消并改用最终译文；
            // 若草稿译文先完成，addSegment 会把它作为该句的临时译文先显示出来。
            {
                std::lock_guard<std::mutex> lk(finalMx);
                finalBusy.store(true);   // 定稿排队/执行期间禁止再提交草稿，保证定稿优先占用识别器
                finalQ.push_back(std::move(fr));
            }
            finalCv.notify_one();
            speaking = false;
            segBuf.clear();
            liveLastMs = 0;
            liveLastText.clear();
            setPartial(L"");
            lastPartial.clear();
        }
        // 静音期间周期轮询句子级断句（对应原版 live/pipeline.py _poll_segmenter）
        if (segAvailable && !speaking && segmenter.hasPending() && lastSpeechEndFed > 0) {
            double silenceMs = (std::max)(0.0, (double)(fedSamples - lastSpeechEndFed) / 16.0);
            emitFinals(segmenter.poll(silenceMs), {});
        }
        flushEvents();
        if (!detected && speaking) {
            // 静音但还没产出片段：保留 segBuf 给 VAD 尾部补齐；重置草稿状态
            if (!curSid.empty() && I.sherpa.vadEmpty(I.vad)) {
                speaking = false;
                segBuf.clear();
                curSid.clear();
                if (!lastPartial.empty()) { setPartial(L""); lastPartial.clear(); }
            }
        }
    }
    stop_.store(true);
    capCv.notify_all();
    draftCv.notify_all();
    finalCv.notify_all();
    if (capTh.joinable()) capTh.join();
    if (draftTh.joinable()) draftTh.join();
    if (finalTh.joinable()) finalTh.join();
    {
        std::lock_guard<std::mutex> lk(capMx);
        capQ.clear();
    }
    segmenter.reset();
    setLevel(0.0f);
    running_.store(false);
    stop_.store(true);
    jobCv_.notify_all();
    cap.close();
    I.freeModels();
    {
        std::lock_guard<std::mutex> lk(uiMx_);
        if (ui_.status.rfind(L"正在聆听", 0) == 0 || ui_.status == L"模型就绪，正在聆听…")
            ui_.status = L"已停止";
        else if (ui_.error.empty() && ui_.status.empty())
            ui_.status = L"已停止";
    }
    dirty_.store(true);
}