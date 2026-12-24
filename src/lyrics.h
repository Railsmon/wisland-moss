#pragma once

#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// 歌词数据（对齐原版 services/lyrics.py 的 Lyrics）
struct LyricsData {
    std::vector<double> times;
    std::vector<std::wstring> lines;
    std::vector<std::wstring> trans;
    bool empty() const { return lines.empty(); }
    // -> 行号（首行前为 -1），歌词文本，翻译文本
    int at(double pos, std::wstring& line, std::wstring& tr) const;
};

// 多源歌词服务：QQ 音乐 → 网易云 → LRCLIB，按「歌名+歌手+时长」评分选最匹配
class LyricsService {
public:
    ~LyricsService();

    // 已缓存则返回；否则后台抓取并返回空（取到后 pollFresh() 返回 true）
    // songId 非空时对齐原版：按网易云歌曲 id 直接取歌词（先于 QQ/网易云搜索/LRCLIB）
    std::shared_ptr<LyricsData> get(const std::wstring& title, const std::wstring& artist,
                                    const std::wstring& album, double dur,
                                    const std::wstring& songId = L"");

    // 是否有新歌词入库（消费一次）
    bool pollFresh() { return sh_->fresh.exchange(false); }

    // 清空缓存（切换账号 / 调试用）
    void clear();

private:
    enum State { Idle = 0, Pending = 1, Done = 2 };
    struct Entry {
        State state = Idle;
        int tries = 0;
        ULONGLONG retryAt = 0;
        std::shared_ptr<LyricsData> data;   // 可能为空：确认无歌词
    };
    struct Work {
        std::wstring key, title, artist, album, songId;
        double dur = 0;
    };
    // 后台抓取线程只持有 Shared 的 shared_ptr，不接触 LyricsService 自身，
    // 避免快速退出/切歌清缓存时线程访问已析构的服务对象。
    struct Shared {
        std::mutex mx;
        std::unordered_map<std::wstring, Entry> map;
        std::atomic<bool> fresh{false};
    };
    static void fetchAndStore(std::shared_ptr<Shared> sh, Work w);
    std::shared_ptr<Shared> sh_ = std::make_shared<Shared>();
};