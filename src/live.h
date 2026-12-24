#pragma once
// 实时字幕服务（对齐原版 0.5.2 live/：WASAPI 系统声音/麦克风 → Silero VAD → Parakeet 日语识别 → DeepSeek 流式翻译）
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct Config;

struct LiveAudioDevice {
    std::string id;
    std::wstring name;
};

struct LiveRow {
    std::wstring sid, jp, zh;
    bool final = false;
};

struct LiveUiState {
    bool running = false;
    bool downloading = false;
    std::wstring status, error;
    std::wstring audioCheck = L"未检查", modelCheck = L"未检查", transCheck = L"未检查", queueText = L"队列空闲";
    std::wstring partial, partialZh;
    std::vector<LiveRow> rows;
    float level = 0.0f;
    int progress = 0;   // 0..1000
    // 收起胶囊展示用的最新字幕（服务内直接记录，避免界面反复 diff）
    std::wstring subJp, subZh;
    unsigned long long subStampMs = 0;
};

// 设置页「实时字幕模型（本地）」状态：离线识别模型缺失情况 / 下载进度
struct LiveModelInfo {
    bool ready = false;
    bool downloading = false;
    int missingCount = 0;
    int missingMb = 0;
    int totalMb = 630;
    int progress = 0;   // 0..1000
    std::wstring status;  // 下载中 / 取消 / 失败时的状态文案
    std::wstring error;
};

class LiveService {
public:
    LiveService();
    ~LiveService();

    void attachConfig(Config* cfg) { cfg_ = cfg; }
    void start();
    void stop();
    void shutdown();
    bool running() const { return running_.load(); }
    bool downloading() const { return downloading_.load(); }
    void toggle() { if (running()) stop(); else start(); }

    LiveUiState poll();
    bool hasDirty() const { return dirty_.load(); }
    // 实时字幕定稿句的原始音频（16k mono float），单词本加入卡片时保存为 wav
    std::vector<float> clipAudio(const std::wstring& sid);
    void clearRows();
    void retryDownload();
    void startDownload();
    void cancelDownload();

    // UI 侧环境检查：填充 state 里的 audio/model/translate 诊断项
    void preflight(LiveUiState& st);

    // 列出指定来源（loopback / mic）的设备；不自动开始采集
    static std::vector<LiveAudioDevice> listDevices(const std::string& source);
    static std::wstring defaultDeviceName(const std::string& source);
    // 可用性：模型文件与识别库是否就绪
    static bool modelsAvailable(std::wstring* detail = nullptr);
    // 设置页用：模型目录逐文件校验大小（挡住中断留下的半截文件）+ 下载进度状态
    LiveModelInfo modelInfo() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Config* cfg_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> downloading_{false};
    mutable std::mutex uiMx_;
    std::mutex clipMx_;
    std::deque<std::pair<std::wstring, std::shared_ptr<const std::vector<float>>>> clips_;
    LiveUiState ui_;
    std::atomic<bool> dirty_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> shutting_{false};
    std::atomic<bool> dlCancel_{false};
    std::thread dlThread_;
    std::thread worker_;
    // 翻译线程
    std::thread transThread_;
    struct TransJob {
        bool final = false;
        int gen = 0;
        std::wstring sid, jp, zh;
        std::vector<std::wstring> context;
    };
    std::mutex jobMx_;
    std::condition_variable jobCv_;
    std::deque<TransJob> jobs_;
    std::atomic<int> liveGen_{0};
    std::atomic<unsigned long long> lastLiveMs_{0};
    std::wstring lastLiveText_;
    std::string key_, base_, model_;
    bool transOn_ = false, transLive_ = false;
    int liveMinInterval_ = 900, liveMinNewChars_ = 4, contextLines_ = 3;
    double lastLevelEmit_ = 0.0;

    void setStatus(const std::wstring& s);
    void setError(const std::wstring& s);
    void setDiag(const std::wstring& audio, const std::wstring& model, const std::wstring& trans,
                 const std::wstring& queue);
    void setPartial(const std::wstring& jp);
    void addSegment(const std::wstring& sid, const std::wstring& jp);
    void storeClip(const std::wstring& sid, const std::vector<float>& samples);
    void applyLiveZh(const std::wstring& sid, const std::wstring& zh);
    void applyFinalZh(const std::wstring& sid, const std::wstring& zh);
    void setLevel(float v);

    void runWorker();
    void runTranslateWorker();
    void enqueueTranslate(bool final, int gen, const std::wstring& sid, const std::wstring& jp, const std::wstring& partialZh);
    std::wstring translateOne(const TransJob& job, bool& cancelled);
    void loadSettings();
};