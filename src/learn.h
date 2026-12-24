#pragma once
struct Config;
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>

// 学习服务：单词本（SQLite：winsqlite3.dll）、AnkiConnect 同步、导出 .apkg
// 对齐原版 wisland/learn/service.py + wordbook.py + anki.py

struct LearnCard {
    long long id = 0;
    std::wstring word, reading, meaning, sentence, sentenceZh, audio, image, source, note;
    double created = 0;
    int exported = 0;  // 0 未导出 1 已导出 .apkg 2 已推送 Anki
};

// 离线词典条目（Yomitan 导入进 dictionary.db）
struct DictEntry {
    std::wstring dictTitle, term, reading;
    std::vector<std::wstring> glosses;
};

// 日语分词结果（用于实时字幕可点词）
struct JpToken {
    std::wstring surface, lemma, reading, pos;
    bool clickable = false;
};

class LearnService {
public:
    LearnService();
    ~LearnService();
    // 两段式停止：beginShutdown 置取消标志（不阻塞）；shutdown 等待同步线程退出（幂等）
    void beginShutdown();
    void shutdown();

    void attachConfig(Config* cfg) { cfg_ = cfg; }
    static std::wstring dataDir();
    static std::wstring wordbookDir();
    static std::wstring mediaDir();
    static std::wstring dbPath();

    std::vector<LearnCard> cards(const std::wstring& search = L"");
    LearnCard getCard(long long id, bool* ok = nullptr);
    int unsyncedAnkiCount();
    std::vector<long long> unsyncedIds();
    void deleteCard(long long id);
    void markExported(const std::vector<long long>& ids, int level);
    // 新增一张单词卡（查词弹窗「加入单词本」），返回新卡片 id（0 失败）。
    // audio 为实时字幕定稿句的 16k mono 音频；按 learn.screenshot 截图、按 learn.source 记录来源。
    long long addCard(const std::wstring& word, const std::wstring& reading, const std::wstring& meaning,
                      const std::wstring& sentence, const std::wstring& sentenceZh,
                      const std::vector<float>& audio);
    bool hasWord(const std::wstring& word);

    // 离线词典（dictionary.db，与原版共享）
    static std::wstring dictDbPath();
    static std::vector<DictEntry> lookupDict(const std::wstring& query);
    // 使用 MeCab + unidic-lite 分词（fugashi 同款）；词典/库不可用时回退规则分词
    static std::vector<JpToken> tokenizeJp(const std::wstring& text);
    static std::wstring meaningForCard(const std::vector<DictEntry>& entries, int limit = 3);

    // AnkiConnect 同步（后台线程）。url 为空时默认 127.0.0.1:8765；silent=true 时连不上不提示
    void syncAsync(const std::vector<long long>& ids, const std::string& url, const std::string& deck, bool silent);
    bool syncing() const { return syncing_.load(); }
    // 最近一次同步失败原因（成功或尚未同步时为空）
    std::wstring lastSyncError();
    // 自动同步：若开启且有待同步词则安静推送
    void autoSync(const std::string& url, const std::string& deck);

    // 导出 .apkg（仅 exported<1 的卡片），返回导出张数；失败时 ok=false 且 err 为原因
    int exportApkg(const std::wstring& outPath, const std::string& deck, bool* ok, std::wstring* err);

    // 后台线程通知：提示气泡文本 / 单词本数据发生变化
    std::wstring takeNotice();
    bool takeChanged() { return changed_.exchange(false); }

private:
    void runSync(std::vector<long long> ids, std::string url, std::string deck, bool silent);
    std::mutex mu_;
    std::string notice_;  // UTF-8 待发提示
    std::wstring lastSyncErr_;  // 最近一次同步失败原因
    std::atomic<bool> changed_{false};
    std::atomic<bool> syncing_{false};
    std::atomic<bool> stop_{false};
    std::thread worker_;
    Config* cfg_ = nullptr;
};