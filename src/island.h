#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "audio.h"
#include "camera.h"
#include "config.h"
#include "gfx.h"
#include "hint_window.h"
#include "json.h"
#include "live.h"
#include "learn.h"
#include "media.h"
#include "metrics.h"
#include "lyrics.h"
#include "notify.h"
#include "owned_message.h"
#include "overlay.h"
#include "pet.h"
#include "radio.h"
#include "clash.h"
#include "shape.h"
#include "weather.h"
#include "wireless.h"

enum PageId {
    PAGE_HOME = 0,
    PAGE_LAUNCH,
    PAGE_CTL,
    PAGE_MSG,
    PAGE_WEATHER,
    PAGE_CLIP,
    PAGE_TRANS,
    PAGE_PERF,
    PAGE_TODO,
    PAGE_SCHEDULE,
    PAGE_FOCUS,
    PAGE_STOCK,
    PAGE_USAGE,
    PAGE_COUNT
};

class Settings;

// 实时字幕可点击词命中区（逻辑像素，岛窗口客户区坐标）
struct LiveTokHit {
    float x = 0, y = 0, w = 0, h = 0;
    std::wstring surface, lemma, reading, pos, jp, zh, sid;
};

class Island {
public:
    bool create(HINSTANCE inst, Config* cfg);
    void initHomeAnim();
    // 退出第一阶段：只发停止信号不 join（各后台任务池尽快取消，随后 destroy 统一回收）
    void beginShutdown();
    void destroy();
    HWND hwnd() const { return hwnd_; }
    void reload(const std::vector<std::string>& changed = {});
    void attachSettings(Settings* s);
    void overlayResetPosition() { overlay_.resetPosition(); }
    void setOnLauncherChanged(std::function<void()> f) { onLauncherChanged_ = std::move(f); }
    void setOnExpandedChanged(std::function<void(bool)> f) { onExpandedChanged_ = std::move(f); }
    bool isExpanded() const { return expanded_; }
    // 首次引导里切换主题时的即时预览：不改配置，仅让岛按新全局主题重绘
    void previewTheme() {
        geomDirty_ = true;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
    void openPage(const char* key);
    void setExpandMode(const std::string& mode);
    LiveService& liveService() { return live_; }
    LearnService& learnService() { return learn_; }
    std::vector<WDev> wirelessDevices() const { return capDevs_; }
    void triggerWirelessScan() { devScanInit_ = false; }
    CameraSnapshot cameraSnapshot() const { return camera_.snapshot(); }
    void cameraRefreshNow() { camera_.refreshNow(); }
    std::wstring diagSummary() const;
        bool pcBatteryInfo(int& pct, bool& charging) const {
            if (!capPcPresent_) return false;
            pct = capPcPct_;
            charging = capPcCharging_;
            return true;
        }
    std::wstring notifySummary();
    void clearNotifyHistory() {
        notify_.clearHistory();
        notifyCounts_ = notify_.counts();
        geomDirty_ = true;
        if (expanded_ && page_ == PAGE_MSG) paint();
    }
    void postUpdateAvailable(const std::wstring& latest) {
        postOwnedMessage(hwnd_, WM_APP + 77, new std::wstring(latest));
    }

private:
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void tick(bool fromPace = false);
    void relayout();
    void requestBackdrop(int px, int py, int pw, int ph, float dx, float dy, float dw, float dh);
    void backdropLoop();
    void applyBackdropResult();
    void paint();
    void trayMenu();
    void islandMenuAt();
    void applyClickThrough();
    void setPassthrough(bool on);
    void startDrag();
    void dragTo(POINT screenPt);
    void endDrag();
    void toggleLongOff();                 // 双击：悬停展开 ↔ 长关（对齐原版 toggle_long_off）
    std::string expandModeStr() const;    // hover / always / never（对齐原版 expand_mode）
    bool onPlayButton(float lx, float ly) const;  // 收起态音乐胶囊播放键命中（窗口局部 DIP）
    void switchPage(int idx);             // 对齐原版 Island.show_page
    void togglePage(int idx);             // 对齐原版 Island.toggle(page)，idx=-1 表示不指定页面
    void cancelPageInteractions();        // 对齐原版 on_hide / release_focus / clear_hint 的集中清理
    void pageOnShow(int idx);             // 对齐原版各页面 on_show（_defer_show）
    void pageOnHide(int idx);             // 对齐原版各页面 on_hide
    void releaseClipThumbs();             // 对齐原版 clipboard.release_thumbs
    void setFullscreenHidden(bool hidden); // 对齐原版 Island.set_fullscreen_hidden
    void cycleCompactView(int step);      // 对齐原版 compact.cycle_view + app.on_wheel（读取 compact_cycle_items）
    void installMouseHook();              // 穿透模式下的 WH_MOUSE_LL 钩子（对齐 _RightClickHook）
    void removeMouseHook();
    static LRESULT CALLBACK mouseHookProc(int code, WPARAM wp, LPARAM lp);
    LRESULT handleMouseHook(int code, WPARAM wp, LPARAM lp);

    // ---- 液态形变 / 弹簧几何（对齐原版 ui/island.py）----
    void initGeometry();
    void expandIsland();
    void collapseIsland();
    void beginDrag();
    void endDragSnap();
    void breakNeck();
    void computeGeometry();
    void pollHover();
    bool insideShape(float gxDIP, float gyDIP) const;
    float targetCompactW() const;
    float targetCompactH() const;
    float scaleClamp() const;
    float anchoredGap() const;
    float shapeT() const;
    float lineFor(int edge) const;            // 屏幕 DIP 坐标
    void availDip(float& l, float& t, float& r, float& b) const;
    void alongRange(int edge, float w, float h, float& lo, float& hi) const;
    float anchorAlong(float w, float h) const;
    void centerOnEdge(int edge, float along, float gap, float w, float h, float& cx, float& cy) const;
    float gapToEdge(int edge, float cx, float cy, float w, float h) const;
    void refreshDpi();
    void pickMonitorForAnchored();
    bool ensureMonitorForPoint(float gxDIP, float gyDIP);  // 光标所在屏变化时返回 true
    double nowSeconds() const;

    // 布局（逻辑像素）
    float collapsedW() const;
    float collapsedH() const;
    int compactPriorityKind() const;
    float expandedW() const { return 540.0f; }
    float contentHeight() const;
    float expandedH() const { return 10.0f + 36.0f + 8.0f + contentHeight() + 12.0f; }

    struct Box { float x, y, w, h; };
    Box islandBox() const;
    float navRowY(Box b) const;   // 导航行顶 y：底边吸附时翻到面板最下方（对齐原版 _place_nav）

    void drawNav(float alpha);
    void navLayout(Box b, float xs[PAGE_COUNT], float ws[PAGE_COUNT]);
    void stepNav(float dt);
    int navHit(float lx, float ly) const;
    void buildNavOrder();
    void navMenu();
    void reorderNav(int from, int to);
    void resetNavOrder();
    void saveNavOrder();
    void drawHome(float alpha);
    // 主页布局（按原版 Qt 运行时实测坐标：MediaCard 144×156 垂直居中于 176 页面，快捷操作 grid 150×176 靠右留 10）
    struct MediaLayout {
        float cx0 = 0, cy0 = 0, cw = 144, ch = 156;
        float ccx = 0, coverCy = 0, coverSize = 58;
        float tx0 = 0, tw = 124, barCy = 0;
        float btnCx = 0, btnCy = 0;
    };
    struct HomeLayout {
        float pageX = 0, pageY = 0, pageW = 516, pageH = 176;
        MediaLayout media;
        float petX = 0, petY = 0, petW = 188, petH = 176, petCx = 0, petCy = 0;
        float gridX = 0, gridY = 0;
        float actX[4] = {0, 79, 0, 79};
        float actY[4] = {17, 17, 99, 99};
        float actW[4] = {72, 71, 72, 71};
        float actH[4] = {58, 58, 58, 58};
    };
    HomeLayout homeLayout(Box b) const;
    MediaLayout mediaLayout(Box b);
    void mediaTick();
    void mediaAutoCheck();
    void mediaDecodeCover(const std::vector<uint8_t>& bytes);
    double mediaCurPos() const;
    void mediaCommand(int which);  // 0 上一首 1 播放暂停 2 下一首
    static std::wstring fmtTime(double sec);
    void drawLaunch(float alpha);
    void drawCtl(float alpha);    void drawMsg(float alpha);
    void drawWeather(float alpha);
    void drawClip(float alpha);
    void drawTrans(float alpha);
    void drawPerf(float alpha);
    void drawTodo(float alpha);
    void drawSchedule(float alpha);
    void drawFocus(float alpha);
    void drawStock(float alpha);
    void drawUsage(float alpha);
    float stockContentHeight() const;
    float usageContentHeight() const;
    void stockLoadWatch();
    void stockSaveWatch();
    void stockRefresh(bool force = false);
    void stockBeginAdd();
    void stockEndAdd();
    void stockSubmitAdd();
    void stockRowMenu(int idx);
    void usageRefresh(bool force = false);
    void usageRebuildCards();
    struct UsageField {
        std::wstring key, text;
    };
    struct UsageCard {
        std::wstring title;
        std::vector<UsageField> fields;
    };
    struct StockQuote {
        std::wstring code, name, sym;
        double price = 0, prev = 0, chg = 0, pct = 0, open = 0, high = 0, low = 0;
        bool ok = false;
    };
    std::vector<StockQuote> stockQuotes_;
    std::vector<std::wstring> stockWatch_;
    bool stockLoaded_ = false;
    int stockMarket_ = 0;
    int stockSel_ = -1;
    int stockHover_ = -1;
    ULONGLONG stockSpinAt_ = 0;
    bool stockWasBusy_ = false;
    bool stockAddMode_ = false;
    std::wstring stockAddText_;
    std::vector<std::pair<std::wstring, std::wstring>> stockSearchRes_;
    bool stockSearching_ = false;
    ULONGLONG stockSearchTypedAt_ = 0;
    void stockDoSearch();
    void drawStockSearch(float alpha);
    void stockAddCode(const std::wstring& code);
    std::wstring stockStatus_;
    ULONGLONG stockStatusAt_ = 0;
    std::unordered_map<std::wstring, std::wstring> stockAlertDay_;      // 市场 → 当前交易日
    std::unordered_map<std::wstring, int> stockAlertPctLevel_;          // code|dir → 已提醒档位
    std::unordered_map<std::wstring, bool> stockAlertRuleHit_;          // code|above/below → 当日已提醒
    void stockCheckAlerts();
    ULONGLONG stockLastFetch_ = 0;
    std::vector<UsageCard> usageCards_;
    bool usageLoaded_ = false;
    int usageHover_ = -1;
    int usagePending_ = 0;
    ULONGLONG usageSpinAt_ = 0;
    bool usageWasBusy_ = false;
    ULONGLONG usageUpdatedAt_ = 0;   // time() 秒级，对应 Python UsagePage.updated
    float stockScroll_ = 0.f, stockMaxScroll_ = 0.f;
    float usageScroll_ = 0.f, usageMaxScroll_ = 0.f;
    ULONGLONG usageLastFetch_ = 0;

    void loadTodo();
    void loadSchedule();
    // 待办页（对齐原版 pages/todo.py + services/todo.py）
    struct TodoItem {
        std::string id;
        std::wstring text;
        std::wstring due;
        std::wstring created;
        bool done = false;
        bool pinned = false;
    };
    struct TodoLayout {
        float x = 0, y = 0, w = 0;
        float cardY = 0, cardH = 48;
        float edX = 0, edW = 0, dueX = 0, dueW = 120, btnX = 0, btnW = 60;
        float listY = 0, listH = 0;
        float footY = 0, footH = 28, clearX = 0, clearW = 0;
    };
    TodoLayout todoLayout(Box b);
    std::vector<int> todoSorted() const;
    void saveTodos();
    void todoBeginEdit(int which);
    void todoEndEdit();
    void todoSubmit();
    float todoRowHeight(const TodoItem& it) const { return it.due.empty() ? 40.0f : 52.0f; }
    float todoContentHeight() const;
    void todoClampScroll();
    // 日程页（对齐原版 pages/schedule.py + services/schedule.py）
    struct SchedEvent {
        std::string id;
        std::wstring title, start, end, note;
    };
    struct SchedLayout {
        float x = 0, y = 0, w = 0;
        float headY = 0, headH = 40;
        float prevX = 0, nextX = 0, lblX = 0, lblW = 100;
        float todayX = 0, todayW = 50, icsX = 0, icsW = 94, pillH = 26;
        float calY = 0, calH = 196, gridX = 0, gridW = 0, gridY = 0;
        float evLblY = 0, evLblH = 18;
        float listY = 0, listH = 96;
        float formY = 0, formH = 48;
        float edTitleX = 0, edTitleW = 100, edDateX = 0, edDateW = 110, edTimeX = 0, edTimeW = 70;
        float addX = 0, addW = 60;
    };
    SchedLayout schedLayout(Box b);
    void schedSetToday();
    void schedBuildWeeks();
    int schedCellDay(float lx, float ly) const;  // 命中月历格返回日期（0 = 无）
    int schedDayInMonth() const;
    std::vector<int> schedEventsOnSel() const;
    void schedShiftMonth(int delta);
    void schedGoToday();
    void schedAdd();
    void schedBeginEdit(int which);
    void schedEndEdit();
    void schedClampScroll();
    float schedContentHeight() const;
    void saveSchedule();
    int schedImportIcs(const std::wstring& path);

    // 剪贴板历史页（对齐原版 pages/tools.py ClipboardPage + services/clipboard.py）
    struct ClipItem {
        int id = 0;
        bool image = false;
        std::wstring text;
        std::wstring imagePath;
        double timeSec = 0.0;
        bool pinned = false;
    };
    struct ClipLayout {
        float x = 0, w = 0, top = 0;
        float clearX = 0, clearY = 0, clearW = 0, clearH = 28;
        float areaY = 0, areaH = 0;
        float listX = 0, listW = 0, colW = 0, rowH = 171;
    };
    ClipLayout clipLayout(Box b);
    std::vector<int> clipOrdered() const;
    float clipContentHeight() const;
    void loadClips();
    void clipMarkSave();
    void clipSaveNow();
    void clipTrim();
    void clipDeleteFileIfUnused(const std::wstring& path);
    void clipAddText(const std::wstring& text);
    void clipAddImagePath(const std::wstring& path);
    void clipCapture();
    void clipClear();
    void clipCopyItem(int idx);
    bool copyClipboardText(const std::wstring& text);
    void clipClampScroll();
    ID2D1Bitmap* clipThumb(const std::wstring& path);
    void clipTick();
    std::vector<ClipItem> clips_;
    int clipNextId_ = 1;
    int clipHoverN_ = -1;      // 第 n 张卡片（行优先）悬停
    int clipHoverPart_ = 0;    // 0 卡片本体 1 图钉 2 删除
    float clipScroll_ = 0.f;
    int clipFlashId_ = -1;
    ULONGLONG clipFlashUntil_ = 0;
    ULONGLONG clipIgnoreUntil_ = 0;
    bool clipSaveDirty_ = false;
    ULONGLONG clipSaveAt_ = 0;
    std::unordered_map<std::wstring, ID2D1Bitmap*> clipThumbs_;
    struct ClipWrap {
        float w = 0;
        std::vector<std::wstring> lines;
        bool trunc = false;
    };
    std::unordered_map<int, ClipWrap> clipWrapCache_;

    // 翻译页（对齐原版 pages/tools.py TranslatePage + services/translate.py）
    struct TransCtx {
        std::mutex mu;
        int active = 0;
        std::string out;
        int state = 0;  // 1 翻译中 / 2 完成 / 3 失败
        std::string err;
        std::atomic<bool> dirty{false};
        std::atomic<bool> alive{true};
    };
    struct TransLayout {
        float x = 0, w = 0, top = 0;
        float segX = 0, segY = 0, segW = 240, segH = 28;
        float bodyY = 0, bodyH = 0;
        float inX = 0, inY = 0, inW = 0, inH = 86;
        float inClearX = 0, inClearY = 0;
        float goX = 0, goY = 0, goW = 0, clipX = 0, clipW = 0, btnH = 30;
        float langX = 0, langY = 0, langW = 120, langH = 30;
        float cardX = 0, cardY = 0, cardW = 0, cardH = 0;
        float copyX = 0, copyY = 0;
        float outX = 0, outY = 0, outW = 0, outH = 0;
        // 实时字幕页
        float lvStartX = 0, lvStartY = 0, lvStartW = 0, lvStartH = 28;
        float lvBarX = 0, lvBarY = 0, lvBarW = 46, lvBarH = 8;
        float lvCheckX = 0, lvCheckY = 0, lvCheckW = 0, lvCheckH = 28;
        float lvOvlX = 0, lvOvlY = 0, lvOvlW = 0, lvOvlH = 28;
        float lvClearX = 0, lvClearY = 0, lvClearS = 26;
        float lvSrcX = 0, lvSrcY = 0, lvSrcW = 170, lvSrcH = 28;
        float lvDevX = 0, lvDevY = 0, lvDevW = 0, lvDevH = 28;
        float lvDiagY = 0;
        float lvCardX = 0, lvCardY = 0, lvCardW = 0, lvCardH = 0;
        float lvJumpX = 0, lvJumpY = 0, lvJumpW = 0, lvJumpH = 22;
        // 下载模型按钮 / 下载进度条
        float lvDlX = 0, lvDlY = 0, lvDlW = 0, lvDlH = 28;
        bool lvShowDl = false;
        float lvProgX = 0, lvProgY = 0, lvProgW = 0, lvProgH = 4;
        bool lvShowProg = false;
        // 单词本页（对齐原版 WordbookView）
        float wbSearchX = 0, wbSearchY = 0, wbSearchW = 0, wbSearchH = 32;
        float wbRowY = 0, wbRowH2 = 30;
        float wbSyncX = 0, wbSyncW = 0, wbExportX = 0, wbExportW = 0, wbAutoX = 0, wbAutoW = 0;
        float wbCountX = 0, wbCountW = 0;
        float wbListX = 0, wbListY = 0, wbListW = 0, wbListH = 0;
    };
    struct TransHist {
        std::wstring src, dst;
        double time = 0;
    };
    TransLayout transLayout(Box b);
    void drawTransLive(const TransLayout& L, float alpha);
    // 单词本（对齐原版 WordbookView / WordRow）
    LearnService learn_;
    std::vector<LearnCard> wbCards_;
    std::wstring wbSearch_;
    std::wstring wbStatus_;  // count 标签覆盖文案（同步中 / 已导出 / 导出失败…）
    std::wstring wbCount_;
    float wbScroll_ = 0.f;
    bool wbDirty_ = true;
    int wbHoverRow_ = -1;
    bool wbDelHot_ = false;
    std::vector<float> wbRowAnim_;
    bool wbAutoArmed_ = false;
    ULONGLONG wbNextAutoMs_ = 0;
    void drawTransWordbook(const TransLayout& L, float alpha);
    void wbReload();
    void wbTick();
    void wbExport();
    void wbClampScroll();
    std::string learnCfgStr(const char* key, const char* def) const;
    std::shared_ptr<TransCtx> trans_;
    // 翻译后台任务：有界队列 + 最多 2 个常驻工作线程；销毁前先取消并 join，禁止 detached 访问已析构对象
    struct TransJob {
        std::shared_ptr<TransCtx> ctx;
        int rid = 0;
        std::string text, key, base, model, lang;
    };
    static constexpr size_t kMaxTransWorkers = 2;
    static constexpr size_t kMaxTransQueue = 4;
    std::mutex transPoolMx_;
    std::condition_variable transPoolCv_;
    std::deque<TransJob> transJobs_;
    std::vector<std::thread> transWorkers_;
    std::vector<std::thread> transJoining_;
    bool transPoolStop_ = false;
    void transPoolEnsure();
    void transPoolLoop();
    void transPoolBeginShutdown();
    void transPoolShutdown();
    int transReq_ = 0;
    int transMode_ = 0;  // 0 文本 / 1 实时字幕 / 2 单词本
    bool transEditing_ = false;
    bool transBusy_ = false;
    std::wstring transInput_, transOut_, transState_, transReqSrc_;
    float transScroll_ = 0.f;
    int transHover_ = -1;
    std::wstring transSeenOut_;
    int transSeenState_ = 0, transSeenReq_ = 0;
    std::vector<std::wstring> transLines_;
    float transLinesW_ = 0.f;
    std::wstring transLinesSrc_;
    std::vector<TransHist> transHist_;
    bool transHistLoaded_ = false;
    std::string transImpKey_, transImpBase_, transImpModel_;
    bool transImpTried_ = false;
    void transTick();
    void transBeginEdit();
    void transEndEdit();
    void transStart(const std::wstring& text);
    void transTranslateClipboard();
    void transLangMenu(float anchorX, float anchorY);
    void transCopyOut();
    void transClearAll();
    void transLoadHistory();
    void transAddHistory(const std::wstring& src, const std::wstring& dst);
    void transEnsureSettings(std::string& key, std::string& base, std::string& model);
    void transClampScroll();
    static void transWorker(std::shared_ptr<TransCtx> ctx, int rid, std::string text, std::string key,
                            std::string base, std::string model, std::string lang);
    // 实时字幕（对齐原版 live/* + pages/tools.py LiveView）
    LiveService live_;
    LiveUiState liveSt_, liveSeen_;
    SubtitleOverlay overlay_;
    // ---- 查词弹窗（LookupPopup，对齐原版 ui/lookup.py）----
    bool lkOpen_ = false;
    float lkX_ = 0, lkY_ = 0;
    std::wstring lkWord_, lkSurface_, lkReading_, lkPos_, lkSentence_, lkSentenceZh_, lkSid_;
    std::wstring lkQuery_, lkStatus_, lkError_;
    bool lkEdit_ = false, lkQueryFresh_ = true;
    bool lkSearched_ = false, lkAdded_ = false, lkSyncing_ = false;
    ULONGLONG lkSyncAt_ = 0;
    std::vector<DictEntry> lkEntries_;
    float lkScroll_ = 0.0f, lkContentH_ = 0.0f;
    int lkHoverBtn_ = -1;
    std::vector<LiveTokHit> liveTokHits_;
    int liveTokHover_ = -1;
    bool lkMouseWasDown_ = false;
    DWORD lkBlinkBucket_ = 0;

    void openLookup(const std::wstring& word, const std::wstring& surface, const std::wstring& reading,
                    const std::wstring& pos, const std::wstring& sentence, const std::wstring& sentenceZh, float cx,
                    float cy, const std::wstring& sid = L"");
    void runLookupQuery(const std::wstring& q);
    void closeLookup();
    void drawLookup();
    void lookupAddCard(bool syncAnki);
    bool lookupInPopup(float x, float y) const;
    void lookupClick(float x, float y);
    std::vector<std::wstring> lookupWrap(const std::wstring& s, float px, int weight, float maxW) const;
    std::vector<LiveAudioDevice> liveDevs_;
    std::string liveDevsSrc_ = "loopback";
    bool livePreflightDone_ = false;
    float liveLvlSm_ = 0.f, liveLvlRaw_ = 0.f;
    float liveScroll_ = 0.f;
    int liveHover_ = -1;
    bool liveWasRunning_ = false;
    bool liveErrShown_ = false;
    ULONGLONG liveScrollAt_ = 0;
    void liveTick();
    void livePreflight();
    void liveToggle();
    void liveToggleSource(const std::string& src);
    void liveCycleDevice();
    void liveDeviceMenu(float anchorX, float anchorY);
    void liveSetDevice(const std::wstring& name);
    std::string liveCfgStr(const char* key, const char* def) const;
    std::wstring liveSubJp() const;
    std::wstring liveSubZh() const;
    bool liveSubActive(double now) const;
    std::wstring elideLeft(const std::wstring& s, float maxW, float size, bool bold) const;
    void drawCapSubtitle(float x, float y, float w, float h, double now, float a);
    void loadLauncher();
    HICON iconForPath(const std::wstring& path, bool folder);
    void launchItem(int idx);
    void removeLauncherItem(int idx);

    // 天气页：城市胶囊行布局 / 添加城市输入
    struct WeatherHead {
        std::vector<float> cx, cw;
        float addX = 0, addW = 28.0f;
        float editX = 0, editW = 220.0f;
        float msgX = 0;
        float refreshX = 0;
    };
    std::vector<WeatherData> weatherList();
    WeatherHead weatherHeadLayout(float bx, float bw, float top, const std::vector<WeatherData>& list);
    void beginAddCity();
    void endAddCity();
    void submitAddCity();
    void weatherChipMenu(int idx);

    HINSTANCE inst_ = nullptr;
    Config* cfg_ = nullptr;
    HWND hwnd_ = nullptr;
    Gfx gfx_;
    Metrics metrics_;
    Audio audio_;
    Weather weather_;

    double t_ = 0.0;        // 内容显现度（= content_a 弹簧；0 = 收起，1 = 展开）
    int page_ = PAGE_HOME;
    int navOrder_[PAGE_COUNT] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    int navCount_ = PAGE_COUNT;
    // 导航胶囊宽度弹簧 / 悬停强度弹簧（对齐原版 nav.py：260↔0.56、400↔1.0）
    float navW_[PAGE_COUNT]{};
    float navWV_[PAGE_COUNT]{};
    float navHov_[PAGE_COUNT]{};
    float navHovV_[PAGE_COUNT]{};
    float gearHov_ = 0.f;
    float gearHovV_ = 0.f;
    int navHover_ = -1;
    bool navInit_ = false;
    // 导航栏编辑态（右键菜单「调整栏位顺序」）：拖放换位 + 平滑位移弹簧（320↔0.78）
    bool navEdit_ = false;
    int navDragFrom_ = -1;
    float navShift_[PAGE_COUNT]{};
    float navShiftV_[PAGE_COUNT]{};
    bool tracking_ = false;
    bool hovering_ = false;
    float dpi_ = 1.0f;

    int winW_ = 0, winH_ = 0;      // 物理像素
    int lastTabWritten_ = -1;

    // 拖动 / 位置
    bool pressed_ = false;
    bool dragging_ = false;
    bool shownOnce_ = false;
    POINT pressScreen_{0, 0};
    POINT pressOrigin_{0, 0};
    float posX_ = -1, posY_ = -1;   // 窗口左上角（物理像素）

    // ---- 液态形变 / 弹簧几何（对齐原版 ui/island.py + shape.py + anim.py）----
    Spring sw_, sh_;            // 宽 / 高
    Spring fx_, fy_;            // 拖动时本体中心（屏幕 DIP）
    Spring along_, gap_;        // 吸附：沿边坐标 / 离边距离
    Spring neckS_;              // 液桥强度 0..1
    Spring contentA_, compactA_;// 面板内容 / 收起胶囊内容 显现度
    Spring poke_, hoverAnim_, shapeMix_;
    float swTargetCache_ = -1, shTargetCache_ = -1;
    int mode_ = 0;              // 0 anchored / 1 drag / 2 snap
    bool expanded_ = false;
    int edge_ = EDGE_TOP;
    float posFrac_ = 0.5f;
    int neckEdge_ = -1;         // -1 无
    struct Drip { int edge = 0; float line = 0, c = 0; Spring r; };
    std::vector<Drip> drips_;
    float dragOffX_ = 0, dragOffY_ = 0;
    // 本体（屏幕 DIP 坐标）
    float bodyCx_ = 0, bodyCy_ = 0, bodyW_ = 116, bodyH_ = 34, velX_ = 0, velY_ = 0;
    float ox_ = 0, oy_ = 0;     // 窗口原点（屏幕 DIP）
    float winWDip_ = 0, winHDip_ = 0;
    RECT monWork_{}, monRect_{};
    bool monInit_ = false;
    std::string screenName_;
    bool shapeNotch_ = false;
    bool edgeStripCfg_ = false;
    double t0_ = 0, lastTick_ = 0;
    float pokeSmX_ = 0, pokeSmY_ = 0, pokePtX_ = 0, pokePtY_ = 0;
    bool pokeSmInit_ = false;
    bool hoverOn_ = false;
    double hoverSince_ = -1, outSince_ = -1;
    double pinUntil_ = 0;
    float floorT_[2] = {0, 0};
    bool floorOn_[2] = {false, false};
    bool geomDirty_ = true;
    // 自适应主定时器周期（ms）：动画/交互中 8ms（125Hz），静止收起态降到 32ms，省电且不影响流畅度
    int tickMs_ = 8;
    ULONGLONG lastSnapCfg_ = 0;

    // 毛玻璃背景
    std::vector<uint8_t> blur_;
    int blurW_ = 0, blurH_ = 0;
    int blurX_ = -99999, blurY_ = -99999;
    int blurCapW_ = 0, blurCapH_ = 0;   // 采样区域物理像素尺寸（判断是否需要重新截图）
    float bgDstX_ = 0, bgDstY_ = 0, bgDstW_ = 900, bgDstH_ = 680;  // 模糊底图在窗口局部 DIP 的绘制区域
    ID2D1Bitmap* bgBmp_ = nullptr;
    // 展开态静态玻璃层缓存：阴影+毛玻璃+色调+光泽+描边烘焙成位图，小形象眨眼等只重绘内容
    ID2D1Bitmap* chromeBmp_ = nullptr;
    unsigned long long chromeKey_ = 0;
    int chromeBmpW_ = 0, chromeBmpH_ = 0;
    float chromeBmpDpi_ = 0;
    // 自定义导航图标（icon.glyphs = "img:文件名"）：按路径缓存位图，rt 换代或文件修改时间变化时重载
    struct NavImg {
        ID2D1Bitmap* bmp = nullptr;
        ID2D1Bitmap* tintBmp = nullptr;
        unsigned tintRgb = 0;
        void* rt = nullptr;
        ULONGLONG mtime = 0;
    };
    std::unordered_map<std::wstring, NavImg> navImg_;
    int bgVer_ = -1;
    int blurVer_ = 0;
    float bgLum_ = 0.5f;
    ULONGLONG lastCapture_ = 0;
    // 毛玻璃后台采样（对齐 glass.py 独立线程 + 自拍排除等待，绝不阻塞 UI 线程）
    std::mutex bgMtx_;
    std::condition_variable bgCv_;
    std::thread bgThread_;
    bool bgRun_ = false, bgBusy_ = false, bgHasReq_ = false;
    // 垂直同步帧节拍线程：DwmFlush 对齐显示器 vblank，再按目标帧间隔投递渲染消息。
    // 仅用于连续动画/音乐胶囊滚动，空闲状态不唤醒，避免 WM_TIMER 15.6ms 量化造成 30fps 抖动。
    std::thread paceThread_;
    std::atomic<bool> paceRun_{false};
    std::atomic<bool> paceOn_{false};
    std::atomic<bool> paceReset_{false};
    std::atomic<int> paceIntervalUs_{33333};
    HANDLE paceWake_ = nullptr;
    HANDLE paceTimer_ = nullptr;  // 高精度可等待定时器（不依赖 WM_TIMER 15.6ms 粒度 / DwmFlush 调度抖动）
    void paceLoop();
    int bgReqX_ = 0, bgReqY_ = 0, bgReqW_ = 0, bgReqH_ = 0;
    float bgReqDx_ = 0, bgReqDy_ = 0, bgReqDw_ = 900, bgReqDh_ = 680;
    bool bgHasRes_ = false;
    std::vector<uint8_t> bgRes_;
    int bgResW_ = 0, bgResH_ = 0;
    float bgResLum_ = 0.5f;
    float bgResDx_ = 0, bgResDy_ = 0, bgResDw_ = 900, bgResDh_ = 680;
    std::atomic<bool> excludeSet_{false};
    bool forceExpand_ = false;
    bool hotkeyPin_ = false;   // 全局热键展开后的 pin 锁（原版 locks.add("pin")），显式收起时清除
    double lastPaint_ = 0.0;   // 上一次真正重绘的时间（needs_frame 跳帧用）
    double lastSchedFrameAt_ = 0.0;  // 上一次由 tick 固定帧节拍触发的重绘（用于避免 backdrop 结果插入乱拍）
    double lastBgRefresh_ = -1e9;  // 展开态静态兜底帧上一次刷新背景（捉屏）的时间
    float petLookLastX_ = 1e9f, petLookLastY_ = 1e9f;
    bool petNearLast_ = false;

    // 合成缓冲
    std::vector<uint8_t> comp_;
    HDC memDC_ = nullptr;

    // 页面数据

    // 快速启动（launch 页）
    struct LaunchEntry {
        std::wstring name;
        std::wstring path;
        std::wstring exe;
        std::vector<std::wstring> extra;  // 拆分兼容：保留引号信息
        bool folder = false;
        bool hasIcon = false;
        HICON ico = nullptr;
        ID2D1Bitmap* bmp = nullptr;
    };
    // 快速启动页布局（对齐原版 ui/pages/launch.py：顶部工具条 + 4 列圆角卡片网格）
    struct LaunchUi {
        float x0 = 0, x1 = 0, top = 0, toolbarH = 28;
        float dockX = 0, dockW = 0, gearX = 0, addAppX = 0, addAppW = 0, addDirX = 0, addDirW = 0;
        float gridX = 0, gridY = 0, cw = 0, ch = 84, gap = 8, viewH = 250;
        bool dockOn = false;
        std::wstring dockLabel;
    };
    LaunchUi launchUi(Box b) const;
    void launchAddApps();
    void launchAddFolder();
    void launchAddPath(const std::wstring& np, bool folder);
    void launchAddPaths(const std::vector<std::wstring>& paths);
    void launchTileMenu(int idx);
    void launchReveal(int idx);
    void launchMoveFirst(int idx);
    void launchRenameBegin(int idx);
    void launchRenameCommit();
    void launchRenameCancel();
    bool launchRenaming_ = false;
    bool launchRenameFresh_ = false;
    int launchRenameIdx_ = -1;
    std::wstring launchRenameText_;
    std::vector<LaunchEntry> launchItems_;
    bool launchLoaded_ = false;
    // 消息页（QQ / 微信 / 邮件）：数据来自后台 NotifyService（原版 services/notify.py）
    float msgScroll_ = 0.f;
    int msgHover_ = -1;   // 0..2 应用卡 / 3 全部已读
    int launchHover_ = -1;   // 0 Dock 开关 / 1 齿轮 / 2 添加应用 / 3 添加文件夹
    int launchScroll_ = 0;
    float launchHoverA_[64]{};
    int launchCell_ = -1;
    bool launchDelHot_ = false;
    int ctlHover_ = -1;
    int ctlMoreHover_ = -1;
    int ctlMode_ = 0;
    int ctlDrag_ = 0;  // 1 音量滑块 / 2 亮度滑块
    std::wstring ctlOutId_, ctlInId_, ctlOutName_, ctlInName_;
    ULONGLONG ctlDevAt_ = 0;
    ULONGLONG ctlDispAt_ = 0;
    bool ctlNight_ = false;
    bool ctlHdrSup_ = false;
    bool ctlHdrOn_ = false;
    void ctlRefreshAudio(bool force = false);
    void ctlAudioMenu(int flow);
    void ctlRefreshDisplay(bool force = false);
    void ctlRefreshBright();
    void ctlSetVolumeAt(float lx);
    void ctlSetBrightAt(float lx);
    // 控制页内子页面（WLAN / 蓝牙），对齐原版 ui/pages/radios.py
    struct CtlRow {
        int kind = 0;  // -1 分组标题 / 0 只读行 / 2 已配对设备 / 3 附近设备 / 4 扫描 / 5 位置服务 / 6 网络 / 7 刷新占位
        std::wstring glyph, title, sub, right, id;
        bool accent = false, enabled = true;
        float h = 40.0f;
    };
    int ctlSub_ = 0;  // 0 主视图 / 1 蓝牙 / 2 WLAN / 3 音量合成器
    int ctlRowHover_ = -1;
    int ctlSubScroll_ = 0;
    int ctlBtGen_ = 0;
    int ctlWifiGen_ = 0;
    std::vector<MixerSession> mixerRows_;
    ULONGLONG mixerAt_ = 0;
    DWORD mixerDragPid_ = 0;
    void mixerRefresh(bool force);
    void drawCtlMixer(float alpha);
    void mixerSetAt(float lx);
    bool ctlBtDirty_ = false;
    ULONGLONG ctlScanAt_ = 0;
    std::wstring ctlHintOverride_;
    ULONGLONG ctlHintUntil_ = 0;
    void ctlOpenSub(int kind);
    void ctlCloseSub();
    void ctlBuildRows(std::vector<CtlRow>& rows, std::wstring& hint);
    void drawCtlSub(float alpha);
    bool ctlSubClick(float lx, float ly);
    bool ctlSubHeaderClick(float lx, float ly);
    RadioService radio_;
    ClashService clash_;
    void ctlNodeMenu();
    ULONGLONG ctlLastPoll_ = 0;
    // 天气页：选中城市 / 城市胶囊悬停 / 添加城市输入态
    int citySel_ = 0;
    int weatherHover_ = -1;
    int weatherHover2_ = -1;
    bool addCityMode_ = false;
    std::wstring addCityText_;
    int weatherMsgVer_ = 0;
    ULONGLONG weatherMsgAt_ = 0;
    ULONGLONG weatherSpinAt_ = 0;      // 天气刷新按钮旋转动画起点（0=未旋转）
    bool weatherWasBusy_ = false;      // 上一帧是否处于刷新中（用于刷新结束补一帧）
    std::vector<TodoItem> todos_;
    int todoEdit_ = -1;        // -1 未编辑 / 0 文本输入 / 1 到期输入
    std::wstring todoText_, todoDue_;
    float todoScroll_ = 0.f;
    int todoHover_ = -1;       // 行内按钮悬停：有序行号 * 4 + (0 勾选 / 1 置顶 / 2 删除 / 3 专注)
    int todoHover2_ = -1;      // 0 添加按钮 / 1 清除已完成
    std::unordered_set<std::string> todoAlerted_;   // 已提醒的待办 id（原版 TodoService._alerted）
    std::unordered_set<std::string> schedAlerted_;  // 已提醒的日程 id（原版 ScheduleService._alerted）
    void todoReminderTick();
    void schedReminderTick();
    void startFocusForTodo(const TodoItem& it);
    void focusCompleteLinkedTodo();
    std::wstring focusDoneTodoLabel() const;
    bool focusDoneTodoVisible() const;
    std::vector<SchedEvent> events_;
    int calYear_ = 0, calMonth_ = 0, calSelY_ = 0, calSelM_ = 0, calSelD_ = 0;
    int calWeeks_[6][7]{};
    int calGhost_[6][7]{};
    int calHoverR_ = -1, calHoverC_ = -1;
    int schedHoverBtn_ = -1;   // 0 上月 / 1 下月 / 2 今天 / 3 导入 / 4 添加 / 5+row 删除
    int schedEdit_ = -1;       // -1 无 / 0 标题 / 1 日期 / 2 时间
    std::wstring schedTitle_, schedDate_, schedTime_;
    float schedScroll_ = 0.f;
    bool schedInit_ = false;
    // 专注与健康页（对齐原版 pages/focus.py + services/focus.py）
    struct FocusLayout {
        float x0 = 0, top = 0, h = 232;
        float pomoX = 0, pomoW = 218;
        float ringCx = 0, ringCy = 0, ringR = 54;
        float btnY = 0, btnToggleX = 0, btnToggleW = 0, btnResetX = 0, btnSkipX = 0;
        float countY = 0;
        float doneX = 0, doneY = 0, doneW = 0, doneH = 24;
        float rightX = 0, rightW = 288, waterY = 0, waterH = 112, sitY = 0, sitH = 112;
        float wBtnX = 0, wBtnY = 0, wBtnW = 0;
        float sSnoozeX = 0, sSnoozeW = 0, sStandX = 0, sStandW = 0, sBtnY = 0;
        float presetX = 0, presetY = 0, presetW = 0, presetH = 30;
    };
    struct FocusPreset { std::wstring name; int focus = 25; int brk = 5; };
    std::vector<FocusPreset> focusPresets() const;
    int focusActivePreset() const;
    void focusSelectPreset(int idx);
    void focusCyclePreset(int delta);
    void drawFocusPresetList(float alpha, Box b);
    FocusLayout focusLayout(Box b);
    void focusInit();
    void focusTick();
    void focusLoadDaily();
    void focusSaveDaily();
    void focusRollover();
    void focusStartPhase(int phase);  // 1 专注 / 2 休息
    void focusToggle();
    void focusReset();
    void focusSkip();
    void focusPomoFinish();
    void focusHealthTick();
    void focusFireWater();
    void focusFireSit();
    void focusFlushDeferred();
    void focusDrinkWater();
    void focusStandUp();
    void focusSnoozeSit(int minutes);
    bool focusInQuietTime() const;
    int focusCfgInt(const char* key, int def) const;
    bool focusCfgBool(const char* key, bool def) const;
    int focusFocusSecs() const;
    int focusBreakSecs() const;

    int focusPhase_ = 0;  // 0 空闲 / 1 专注 / 2 休息
    bool focusRunning_ = false;
    int focusRemaining_ = 1500, focusTotal_ = 1500;
    std::string focusLinkedTodoId_;
    std::wstring focusLinkedTodoText_;
    bool focusLastSessValid_ = false;
    std::string focusLastSessTodoId_;
    std::wstring focusLastSessTodoText_;
    int focusLastSessFocusS_ = 0;
    bool focusLastSessTodoDone_ = false;
    ULONGLONG focusLastTickMs_ = 0, focusLastHealthMs_ = 0;
    std::wstring focusToday_;
    int focusWaterMl_ = 0, focusPomodoros_ = 0;
    ULONGLONG focusLastWaterMs_ = 0, focusLastSitMs_ = 0, focusSitSnoozeMs_ = 0;
    bool focusDeferredWater_ = false, focusDeferredSit_ = false;
    bool focusWOnPrev_ = true, focusSOnPrev_ = true, focusInit_ = false;
    int focusHover_ = -1;  // 0 开始/暂停 1 重置 2 切换阶段 3 喝水 4 延后 5 起身了 6 标记待办完成
    // 番茄钟预设入口条 + 岛内预设列表（对齐原版 pages/focus.py PresetBar / PresetListView）
    bool focusPresetOpen_ = false;
    bool focusPresetBarHot_ = false;
    int focusPresetHoverRow_ = -1;
    int focusPresetEditRow_ = -1;
    bool focusPresetBackHot_ = false;
    bool focusPresetAddHot_ = false;
    // 预设编辑页（对齐原版 PresetEditView）：-1 不在编辑；>=0 编辑第 index 个；-2 新建
    int focusPresetEdit_ = -1;
    bool fpeNameFocus_ = false;
    std::wstring fpeName_;
    int fpeFocus_ = 25, fpeBreak_ = 5;
    int focusPresetHoverBtn_ = 0;  // 1 返回 2 删除 3 保存 4/5 专注-/+ 6/7 休息-/+
    ULONGLONG trayDblAt_ = 0;      // 托盘双击后抑制紧随其后的单击 toggle
    void focusPresetBeginEdit(int idx);
    void focusPresetSave();
    void focusPresetDelete();
    void focusPresetEndNameFocus();
    void focusSavePresetsToCfg(const std::vector<FocusPreset>& out, int active);
    void drawFocusPresetEdit(float alpha, Box b);

    Settings* settings_ = nullptr;

    ULONGLONG born_ = 0;

    // 收起态三种视图（滚轮切换）：0 时间 1 小形象 2 音乐
    int capView_ = 0;
    // ---- 收起态 idle 视图数据（对齐原版 compact._idle_items / _paint_idle）----
    struct IdleInfo {
        bool time = true, date = true, weather = false, pc = false, pomo = false, perf = false, camera = false;
        struct Dev { int pct = 0; bool charging = false; int glyph = 1; };
        std::vector<Dev> devs;
        double temp = 0; int code = 0; bool isDay = true;
        int pcPct = 0; bool pcCharging = false;
        int pomoPhase = 0, pomoSec = 0;
        double cpuPct = 0, memPct = 0;
    };
    IdleInfo idleInfo() const;
    void tickIdle(double now);
    void drawBatteryRing(float x, float y, float size, int pct, int glyph, float a, bool charging);
    bool isVertical() const { return edge_ == EDGE_LEFT || edge_ == EDGE_RIGHT; }
    void drawCapVertical(float left, float top, float w, float h, float a, const SYSTEMTIME& stm);
    // ---- 收起态摄像头隐私提醒（对齐原版 compact.set_camera / _paint_camera / _camera_item_w）----
    CameraService camera_;
    CameraSnapshot cameraSt_;
    unsigned long long cameraSeq_ = 0;
    bool cameraInUse_ = false;
    bool cameraOn_ = false;
    bool cameraUnknown_ = false;
    std::wstring cameraApp_;
    ULONGLONG cameraTextUntil_ = 0;
    ULONGLONG cameraModeStart_ = 0;
    bool cameraTextShown_ = false;
    void cameraTick();
    void cameraOnUpdate(const CameraSnapshot& d);
    // ---- 消息提醒（对齐原版 services/notify.py + app.on_notified/on_counts + pages/home.py MessagesPage）----
    NotifyService notify_;
    NotifyCounts notifyCounts_;
    UINT shellHookMsg_ = 0;
    std::unordered_map<HWND, ULONGLONG> flashSeen_;
    std::atomic<bool> focusingForNotify_{false};
    void notifyTick();
    void msgLayout(const Box& b, float* tileX, float* tileY, float& tileW, float& tileH,
                   float& clearX, float& clearY, float& clearW, float& clearH,
                   float& listX, float& listY, float& listW, float& listH) const;
    float msgMaxScroll() const;
    void msgClearAll();
    void drawNotifyBadges(float right, float cy, float a);
    void drawNotifyBadgesVertical(float cx, float cy, float a);
    bool cameraTextMode() const { return cameraOn_ && GetTickCount64() < cameraTextUntil_; }
    std::wstring cameraLabel() const;
    float cameraItemW() const;
    void drawCameraText(float left, float top, float w, float h, float a);
    void drawCameraMark(float cx, float cy, float a, float radius);
    bool fullscreenForeground() const;
    void applyDisplayAffinity();
    bool cfgB(const char* key, bool def) const;
    int cfgI(const char* key, int def) const;
    double cfgD(const char* key, double def) const;
    void persistCompactView();
    bool capWOk_ = false; double capWTemp_ = 0; int capWCode_ = 0; bool capWIsDay_ = true;
    bool capPcPresent_ = false; int capPcPct_ = 0; bool capPcCharging_ = false;
    // 无线设备电量（后台线程扫描，对齐原版 services/wireless.py 标准来源）
    std::vector<WDev> capDevs_;
    std::unordered_set<std::wstring> wlAlerted_;  // 已发低电量提醒的无线设备 key（原版 WirelessService._alerted）
    bool devScanInit_ = false;
    ULONGLONG devScanMs_ = 0;
    bool capDevsChanged_ = false;
    // 收起态音乐胶囊歌词（对齐原版 services/lyrics.py + compact._paint_media）
    LyricsService lyrics_;
    std::shared_ptr<LyricsData> lyrData_;
    std::wstring lyrKey_;
    float lyrW_ = 0.0f;
    int lyrIdx_ = -2;
    std::wstring lyrPrev_, lyrCur_;
    double lyrT_ = 0.0;
    void lyricsTick(double now);
    double capCpu_ = 0, capMem_ = 0;
    unsigned long long perfSampleVer_ = 0;
    bool fakeIdlePomo_ = false;   // WISLAND_FAKE_IDLE 调试用
    ULONGLONG idleTickMs_ = 0;
    double cycleLast_ = 0.0;
    ULONGLONG lastFsMs_ = 0;
    int fsProbe_ = -1;
    ULONGLONG fsProbeSince_ = 0;
    bool fsHidden_ = false;

    // ---- 收起态活动提示（对齐原版 compact.show_activity / _paint_activity）----
    struct Activity {
        bool active = false;
        ULONGLONG until = 0, start = 0;
        int kind = 0;   // 0 通用 1 音量 2 翻译 3 成功 4 消息
        std::wstring glyph;   // 原版 act["glyph"]：Segoe Fluent 图标码位，空则退回手绘
        std::wstring title, sub;
        float value = 0.f;
        bool muted = false;
        bool hasColor = false;
        Color color{0, 0, 0, 1};
        bool wasNotice = false;   // 原版 _was_notice：是否为通知临时覆盖
        std::wstring copyCode;    // 验证码活动提示：点击收起态灵动岛可手动复制
    };
    Activity act_;
    void showActivity(int kind, const std::wstring& title, const std::wstring& sub,
                      double dur = 2.4, float value = 0.f, bool muted = false,
                      const Color* color = nullptr, const wchar_t* glyph = nullptr,
                      bool notice = false);
    void drawActivity(float x, float y, float w, float h, float a);
    void pollVolume();
    ULONGLONG volPollMs_ = 0;
    float lastVol_ = -1.f;
    bool lastMuted_ = false;

    // ---- 全局热键（hotkeys.toggle / translate / clipboard）----
    void registerHotkeys();
    void unregisterHotkeys();
    void onHotkey(int id);
    int hkId_[3] = {0, 0, 0};
    PetFace petHome_;
    bool petPressing_ = false;      // 主页小形象按住中（对齐 PetWidget._pressing）
    bool petHoverHome_ = false;     // 光标在主页小形象矩形内
    bool petNearHome_ = false;      // 光标在主页小形象外扩 24 的判定区内
    PetFace petCap_;
    bool pinned_ = false;
    bool clickThrough_ = false;
    int hoverCell_ = -1;
    float pressHeld_ = 0;

    // 音乐（SMTC）状态
    MediaService media_;
    MediaSnapshot mediaSt_;
    int mediaCoverSeq_ = 0;
    ID2D1Bitmap* mediaCover_ = nullptr;
    unsigned mediaGlow_ = 0x808080;
    bool mediaHoverHome_ = false;   // 鼠标在主页音乐卡上
    float mediaHov_ = 0.f;          // 封面/进度悬停弹簧 0..1（对齐原版 Spring(260,0.6) / (220,0.8)）
    Spring mediaHovSpring_;
    Spring mediaBtnHov_[3];         // Hoverable 悬停弹簧 420/1.0
    Spring mediaBtnPress_[3];       // Hoverable 按压弹簧 600/0.7
    Spring homeActHov_[4];          // 快捷操作 Hoverable 悬停弹簧
    Spring homeActPress_[4];        // 快捷操作 Hoverable 按压弹簧
    int mediaPressBtn_ = -1;        // 当前按住的音乐控制键
    int homeActPressIdx_ = -1;      // 当前按住的快捷操作
    int mediaHoverBtn_ = -1;        // 0 上一首 1 播放 2 下一首
    float mediaHoverCap_ = 0.0f;      // 收起态胶囊播放键悬停柔光 0..1
    float audioPeakRaw_ = 0.0f;       // 系统输出瞬时峰值（IAudioMeterInformation）
    float audioPeakSm_ = 0.0f;        // 收起的律动条平滑值：0.6*旧 + 0.4*新（对齐原版 compact._peak）
    float capBars_[4] = {0.f, 0.f, 0.f, 0.f};  // 律动条当前高度（原版 compact._bars）
    bool capClickPending_ = false;    // 单击展开延迟到双击间隔之后（区分双击切长关）
    bool playDown_ = false;           // 左键按下时落在播放键上（松手也须在播放键上才触发）
    ULONGLONG capClickAt_ = 0, lastCapUpMs_ = 0;
    HHOOK mouseHook_ = nullptr;       // 穿透模式下截获岛体上的滚轮 / 右键
    // ---- 提示气泡 / 首次手势提示（对齐 ui/island.py Hint + first_tips）----
    HintWindow hint_;
    int navTipIdx_ = -2;              // 当前悬停的导航图标（-2 无）
    std::wstring navTipLabel_;
    double navTipAt_ = 0.0;           // 悬停 420ms 后冒泡
    bool navTipShown_ = false;
    double firstTipsAtMs_ = 0.0;      // 启动后 1500ms 开始首次提示
    bool tipsDone_ = false;
    int tipsSeq_ = -1;                // 0..2 正在展示第几条，-1 未开始，3 结束
    ULONGLONG tipsNextAt_ = 0;
    bool hintsOnPrev_ = true;
    void showHint(const std::wstring& text, int ms = 2000, bool hasAnchor = false, int anchorX = 0, int anchorY = 0);
    void clearHint();
    void requestFocus();                  // 对齐原版 request_focus：临时取前台焦点输入（IMM/键盘）
    void releaseFocus();                  // 对齐原版 release_focus：恢复 NOACTIVATE 并归还前台
    HWND prevFg_ = nullptr;
    bool focusLock_ = false;
    ULONGLONG focusLostAt_ = 0;
    void startFirstTips();
    void tickHints();
    // ---- 截图守卫（对齐 ui/captureguard.py）：微信/QQ 截屏快捷键前临时藏窗口 ----
    bool captureHidden_ = false;
    HHOOK kbdHook_ = nullptr;
    ULONGLONG captureRestoreAt_ = 0;
    void setCaptureVisible(bool on);
    void setCaptureHidden(bool on);
    void installCaptureGuard();
    void removeCaptureGuard();
    static LRESULT CALLBACK kbdHookProc(int code, WPARAM wp, LPARAM lp);
    LRESULT handleKbdHook(int code, WPARAM wp, LPARAM lp);
    void openSettingsTab(const std::string& key);
    bool mediaPrevPlaying_ = false;
    std::wstring mediaPrevKey_;
    int mediaPrevCap_ = -1;         // 自动切到音乐胶囊前的视图
    ULONGLONG mediaBackAt_ = 0;     // 暂停后 8s 回原视图
    float mediaCapScroll_ = 0.f;    // 胶囊标题滚动（秒）
    ULONGLONG mediaCapLastMs_ = 0;
    bool mediaDemo_ = false;        // WISLAND_MEDIA_DEMO 调试注入
    std::wstring mediaDemoCover_;   // 演示封面路径（延后到渲染目标就绪后加载）

    UINT trayId_ = 1;
    HICON icon_ = nullptr;
    std::function<void()> onLauncherChanged_;
    std::function<void(bool)> onExpandedChanged_;
};


