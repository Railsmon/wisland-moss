#pragma once
// 逐函数转写自原版 wisland/live/sentence.py 与 wisland/live/segmenter.py（0.5.3）。
// 纯逻辑、不依赖 Qt / Win32，供实时字幕、悬浮字幕、翻译页与设置预览共用。
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace live_text {

std::wstring normalize(const std::wstring& text);
std::wstring detectLang(const std::wstring& text);
bool endsWithStrong(const std::wstring& text);
bool endsWithWeak(const std::wstring& text);
bool sentenceComplete(const std::wstring& text, const std::wstring& lang = L"");
std::pair<std::vector<std::wstring>, std::wstring> splitCompletePrefix(const std::wstring& text,
                                                                       const std::wstring& lang = L"");
std::vector<std::wstring> semanticSplit(const std::wstring& text, const std::wstring& lang = L"",
                                        int maxSentenceChars = 0);
std::pair<std::wstring, std::wstring> splitPrefixSemantic(const std::wstring& text,
                                                          const std::wstring& lang = L"",
                                                          int maxChars = 60, int minChars = -1);
std::vector<std::wstring> splitSentences(const std::wstring& text, const std::wstring& lang = L"",
                                         int maxChars = 0);
std::vector<std::wstring> clausePieces(const std::wstring& text, const std::wstring& lang = L"");
std::vector<std::wstring> wrapByWidth(const std::wstring& text, const std::wstring& lang,
                                      const std::function<float(const std::wstring&)>& measure,
                                      float maxWidth, bool smart = true);
std::wstring mergeOverlap(const std::wstring& a, const std::wstring& b);

struct SegmenterConfig {
    bool enabled = true;
    int pauseShortMs = 450;
    int pauseMediumMs = 800;
    int pauseLongMs = 1600;
    int maxSentenceChars = 60;
    int maxBufferChars = 180;
    int maxWaitMs = 8000;
    SegmenterConfig normalized() const;
};

struct SentenceFinal {
    std::wstring sid;
    std::wstring text;
    int seq = 0;
    std::wstring lang;
    double t0 = 0.0;
    double t1 = 0.0;
    std::wstring reason;
    int session = 0;
};

class SentenceSegmenter {
public:
    explicit SentenceSegmenter(const SegmenterConfig& cfg = SegmenterConfig(),
                               std::function<double()> nowFn = nullptr);
    void reset(double now = -1.0);
    std::vector<SentenceFinal> onSpeechStart(double pauseBeforeMs, double now = -1.0);
    std::vector<SentenceFinal> feed(const std::wstring& text, double t0 = 0.0, double t1 = 0.0,
                                    double pauseBeforeMs = 0.0, double pauseAfterMs = -1.0,
                                    bool forced = false, bool revision = false, double now = -1.0);
    std::vector<SentenceFinal> poll(double silenceMs = -1.0, double now = -1.0);

    SegmenterConfig cfg;
    int sessionGen() const;
    std::wstring pendingText() const;
    bool hasPending() const;
    size_t pendingLen() const;
    std::wstring phase() const;
    std::vector<std::wstring> recentSentences() const;

private:
    double ts(double now) const;
    void startPending(const std::wstring& t, double t0, double t1, double now);
    void clearPending();
    void trackLen();
    std::wstring newSid();
    SentenceFinal makeFinal(const std::wstring& text, const std::wstring& reason, double t0,
                            double t1, double now, const std::wstring& lang);
    std::vector<SentenceFinal> commitByPause(double pauseMs, double now, bool incoming);
    void enforceLimits(std::vector<SentenceFinal>& commits, bool forced, double now);

    std::function<double()> now_;
    mutable std::mutex mx_;
    int session_ = 0;
    int seq_ = 0;
    std::wstring pending_;
    bool hasT0_ = false, hasT1_ = false, hasSince_ = false, hasUpdated_ = false;
    double pendingT0_ = 0, pendingT1_ = 0, pendingSince_ = 0, pendingUpdated_ = 0;
    double pendingPauseMs_ = 0;
    bool speechActive_ = false;
    std::vector<std::wstring> history_;
    unsigned long long sidSeq_ = 0;
};

}  // namespace live_text