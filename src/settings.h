#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "camera.h"
#include "config.h"
#include "gfx.h"
#include "live.h"
#include "pet.h"
#include "updater.h"
#include "wireless.h"
#include "task_pool.h"

// 设置中心：14 个页签的自绘窗口（Win32 + Direct2D），还原 Python 版 settings.py 的
// 侧栏分组、卡片行、开关 / 分段 / 步进 / 下拉 / 滑块等控件外观。
class Settings {
public:
    bool create(HINSTANCE inst, Config* cfg);
    void prepare(HINSTANCE inst, Config* cfg) { inst_ = inst; cfg_ = cfg; }
    void destroy();
    // 退出第一阶段：只向后台任务池发停止信号，稍后 destroy() join
    void beginShutdown() { taskPool_.beginShutdown(); }
    void show();
    void showTab(const std::string& key);  // 对齐原版 settings.select_tab(key)
    void hide();
    bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

    void setOnChange(std::function<void()> fn) { onChange_ = std::move(fn); }
    void setOnOverlayReset(std::function<void()> fn) { onOverlayReset_ = std::move(fn); }
    // 实时字幕模型状态（设置页“检测/下载模型”按钮读取）
    void setLiveModelHook(std::function<LiveModelInfo()> fn, std::function<void(bool)> toggle = nullptr) {
        liveModelFn_ = std::move(fn);
        liveModelToggle_ = std::move(toggle);
    }
    // 生词本 Anki 连接与推送（设置页“连接与推送”行）
    void setLearnHooks(std::function<std::pair<int, int>()> info, std::function<void()> push) {
        learnInfoFn_ = std::move(info);
        learnPushFn_ = std::move(push);
    }
    void setAnkiRuntimeHook(std::function<bool()> syncing, std::function<std::wstring()> lastErr) {
        learnSyncingFn_ = std::move(syncing);
        learnLastErrFn_ = std::move(lastErr);
    }
    void setPcBatteryHook(std::function<bool(int&, bool&)> fn) { pcBatteryFn_ = std::move(fn); }
    std::function<bool(int&, bool&)> pcBatteryFn_;
    void setWirelessHook(std::function<std::vector<WDev>()> getter, std::function<void()> refresh) {
        wirelessFn_ = std::move(getter);
        wirelessRefresh_ = std::move(refresh);
    }
    void setCameraHook(std::function<CameraSnapshot()> getter, std::function<void()> refresh) {
        cameraFn_ = std::move(getter);
        cameraRefresh_ = std::move(refresh);
    }
    void reloadValues();
    void applyTheme();  // 主题色板变化后重建配色并重绘

private:
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void paint();
    void present();
    void layoutAndDraw();

    struct Rect { float x, y, w, h; };
    struct Hit { Rect r; int id; };
    void hit(float x, float y, float w, float h, int id);
    int pick(float x, float y) const;

    // ---- 设置界面自己的色板（settings.py 的 SETTINGS_PALETTES） ----
    struct Pal {
        Color sidebar, content, card, border;
        Color text1, text2, text3;
        Color accent, accentHover, onAccent;
        Color toggle, off;
        Color segBg, segBorder, segOn;
        Color hover, input;
        Color navOn, navHover, navText;
        Color scroll;
    };
    void buildPal();
    Pal pal_;

    // ---- 页面描述（每页 = 若干块：小节标签 / 说明文字 / 卡片） ----
    enum Kind {
        KNone = 0,
        KToggle,
        KToggleNum,  // 数值开关（>0 / <=阈值 / >=阈值 视为开，切换写入 onVal/offVal）
        KModelRow,    // 日语识别模型：状态文字 + 检测 + 下载/取消
        KLhmRow,      // CPU 温度组件 LibreHardwareMonitor：状态 + 下载/启动
        KAnkiStatus,  // Anki 连接与推送：数量状态 + 测试连接 + 推送未同步
        KSeg,
        KField,
        KCombo,
        KStepper,
        KSlider,
        KSliderEdge,
        KBtns,
        KPageRow,
        KStepPair,
        KFieldPair,
        KHint,
        KFieldBtns,
        KUpdateBar,
        KColorPick,  // 颜色 chip + 起始色/结束色 按钮（点击弹出取色器）
        KColorPickSingle,  // 单色 chip + 「选择颜色…」按钮（实时字幕悬浮窗字内色/描边色）
    };
    struct Row {
        std::wstring title, sub;
        Kind kind = KNone;
        std::string key;
        std::vector<std::wstring> labels, vals;
        std::vector<std::string> actions;  // KBtns 的点击动作（第一个为点击动作）
        double onVal = 0, offVal = 0;      // KToggleNum 的开关写入值
        int togCmp = 0;                    // 0: 数值 > 0 为开；1: 数值 <= lo 为开；2: 数值 >= hi 为开
        int primary = -1;                    // KBtns 里主按钮下标
        std::wstring tail;                   // 控件右侧附加按钮文字
        std::string tailAction;
        float w = 0;       // 控件宽度（0 = 按内容自算）
        double lo = 0, hi = 0, step = 1, mult = 1;
        std::wstring suffix;  // 步进单位
        std::wstring note;    // KNone：行右侧灰字
        bool numeric = false;  // 输入框按数字提交
        bool password = false;  // 输入框打码显示
        int fmt = 0;            // 滑块数值格式：0 无 / 1 百分比 / 2 倍数
        std::string pageKey;    // 页面管理：页签 key
        std::string key2;       // 成对控件第二个键
        std::wstring suffix2;   // 成对控件第二个单位
        double lo2 = 0, hi2 = 0, step2 = 0;
    };
    struct Block {
        int kind = 0;  // 0 小节标签 / 1 卡片 / 2 说明文字（caption）/ 3 页脚提示
        std::wstring text;
        std::vector<Row> rows;
    };
    struct Page {
        std::wstring title;
        std::vector<Block> blocks;
    };
    Page pageData(int tab);
    Page makeGeneral();
    Page makeAppearance();
    Page makePosition();
    Page makePages();
    Page makePerf();
    Page makeTrans();
    Page makeInfo();
    Page makeTodo();
    Page makeDock();
    Page makeFocus();
    Page makeWireless();
    Page makeMedia();
    Page makeCamera();
    Page makeAiUsage();
    Page makeAbout();
    Page makeDiagnostics();
    Page makePending(const wchar_t* title);

    // 行构造小工具
    static Row rTog(const char* key, const wchar_t* title, const wchar_t* sub = nullptr);
    static Row rSeg(const char* key, const wchar_t* title, std::vector<std::wstring> labels,
                    std::vector<std::wstring> vals, const wchar_t* sub = nullptr);
    static Row rFld(const char* key, const wchar_t* title, const wchar_t* sub, float w,
                    bool numeric = false);
    static Row rCmb(const char* key, const wchar_t* title, const wchar_t* sub,
                    std::vector<std::wstring> labels, std::vector<std::wstring> vals, float w);
    static Row rStep(const char* key, const wchar_t* title, const wchar_t* sub,
                     double lo, double hi, double step, const wchar_t* suffix);
    static Row rSlide(const char* key, const wchar_t* title, const wchar_t* sub,
                      double lo, double hi, double mult, const wchar_t* tail = nullptr);
    static Row rPage(const char* pageKey, const wchar_t* title);
    static Row rStepPair(const char* k1, const char* k2, const wchar_t* title,
                         const wchar_t* sub, double lo1, double hi1, double step1,
                         const wchar_t* suffix1, double lo2, double hi2, double step2,
                         const wchar_t* suffix2);
    static Row rFldPair(const char* k1, const char* k2, const wchar_t* title, float w);

    // ---- 控件 ----
    struct Act {
        int id = 0;
        Kind kind = KNone;
        std::string key;
        std::vector<std::wstring> vals;
        std::vector<std::wstring> labels;
        int idx = 0;
        double lo = 0, hi = 0, step = 0, mult = 1;
        std::wstring action;
        std::wstring title;  // 所属行的标题（悬停提示按关键词匹配用）
        std::wstring tip;    // 悬停提示（原版 TIPS_BY_KEYWORD / TABS tips）
        Rect r{};
        bool numeric = false;
    };
    // ---- 控件悬停提示（原版 settings_meta.TIPS_BY_KEYWORD + TABS tips）----
    int tipId_ = 0;
    bool tipVis_ = false;
    bool tipTracked_ = false;
    ULONGLONG tipHoverAt_ = 0;
    float tipMX_ = 0, tipMY_ = 0;
    std::wstring tipShown_;
    std::string tipKey_;       // 当前悬停键（"#控件id" 或 "row索引"）
    std::wstring tipPending_;  // 行级提示候选（非控件区域命中行时）
    std::vector<std::pair<Rect, std::wstring>> tipRects_;  // 行级悬停区（整行）
    std::wstring tipFor(int id);
    void hideTip();
    void hoverAt(float x, float y);
    std::vector<Act> acts_;
    Act* findAct(int id);
    int idSeq_ = 1000;
    float clickX_ = 0;
    int dragId_ = 0;
    void setSliderFromX(Act& a, float x);
    float rowHeight(const Row& r, float innerW);
    float controlWidth(const Row& r);
    std::wstring elide(const std::wstring& s, float w, float px, int weight);
    int addAct(Kind k, const std::string& key, double lo, double hi, double step, double mult);
    void drawToggle(float x, float y, bool on, int id);
    void drawSeg(const Row& r, float xRight, float cy);
    void drawField(float x, float y, float w, const std::wstring& text, int id, bool focused);
    void drawStepper(const Row& r, float xRight, float cy);
    void drawStepperPair(const Row& r, float xRight, float cy);
    void drawFieldPair(const Row& r, float xRight, float cy);
    void drawFieldBtns(const Row& r, float xRight, float cy);
    float stepBoxWidth(const std::wstring& suffix);
    void drawSlider(const Row& r, float xRight, float cy);
    void drawSliderEdge(const Row& r, float xRight, float cy);
    void drawBtns(const Row& r, float xRight, float cy);
    void drawPageRow(const Row& r, float x, float y, float w, float& outH);
    void drawPreviewBanner(float x, float y, float w);
    void drawMiniArrow(float x, float y, bool up, bool hover, int id);
    void drawButton(float x, float y, float w, float h, const std::wstring& text, bool primary, int id);
    void drawButtonFlat(float x, float y, float w, float h, const std::wstring& text, int id);
    float segWidth(const Row& r);
    float btnsWidth(const Row& r);
    void drawSectionLabel(const std::wstring& s, float x, float y, float w);
    void drawCard(float x, float y, float w, float h);
    void drawRow(const Row& r, float x, float y, float w, float& outH);

    void onClick(int id);
    void commitField();
    std::wstring getStr(const char* key, const char* def);
    std::wstring fieldVal(const std::string& key);
    bool getBool(const char* key, bool def);
    double getNum(const char* key, double def);
    void setStr(const char* key, const std::wstring& v, bool repaint = true);
    void setBool(const char* key, bool v);
    void setNum(const char* key, double v);
    std::vector<std::string> strList(const char* key);
    void setStrList(const char* key, const std::vector<std::string>& v);
    std::vector<std::string> pageOrder();
    std::vector<std::string> hiddenPages();
    void movePage(const std::string& key, int dir);
    void togglePage(const std::string& key);
    void addProvider(const std::wstring& name, const std::wstring& url, const std::wstring& key);
    void delProvider(int idx);

    // ---- 关于与更新：检查 / 下载 / 校验 / 安装接管（对齐原版 0.5.2 updater + settings 更新页）----
    updater::UpdateInfo updInfo_;
    int updState_ = 0;  // 0 空闲 1 检查中 2 已发现新版本 3 下载中 4 已完成 5 失败/取消
    std::wstring updStatus_;
    std::wstring updDlName_, updDlMeta_;
    float updTarget_ = 0, updPhase_ = 0;
    bool updUnknown_ = true;
    Spring updV_{0.0f, 420.0f, 0.86f, 0.002f};
    ULONGLONG updAnimMs_ = 0, updHideMs_ = 0;
    bool updHidePending_ = false;
    bool updCancelEnabled_ = true;
    std::unique_ptr<updater::Download> updJob_;
    bool updAutoChecking_ = false;
    void startUpdateCheck(bool silent);
    void startUpdateDownload();
    void stopUpdateAnim();
    void onUpdateProgressTick();
    void drawUpdateBar(float x, float y, float w, float& outH);
    static std::wstring fmtBytes(double b, bool perSec = false);

    HINSTANCE inst_ = nullptr;
    Config* cfg_ = nullptr;
    HWND hwnd_ = nullptr;
    Gfx gfx_;

    int w_ = 940, h_ = 700;
    float dpi_ = 1.0f;
    int tab_ = 0;
    int resetConfirm_ = -1;  // 恢复本页默认值确认弹窗（当前 tab，-1 关闭）
    void restorePageDefaults(int tab);
    // 自定义图标弹窗（原版 _icon_dialog）：11 个页面 × 默认/20 个内置符号/选图片/清除
    // 颜色取色器弹窗（对齐原版 ui/colorpicker.py ColorPicker：SV 板 / 色相条 / 常用色 / Hex / 取消确定）
    bool cp_ = false;
    std::string cpKey_;
    std::wstring cpTitle_;
    std::wstring cpHex_;
    bool cpHexEdit_ = false, cpHexFresh_ = false;
    float cpH_ = 0.58f, cpS_ = 0.74f, cpV_ = 0.96f;
    int cpDrag_ = 0;  // 1 = SV 板拖动，2 = 色相条拖动
    int cpHoverPreset_ = -1;
    void openColorPicker(const wchar_t* title, const std::string& key, const std::wstring& initHex);
    void drawColorPicker();
    void cpSetFromRgb(unsigned rgb, bool keepHueIfGray);
    unsigned cpRgb() const;
    void cpSyncHex();
    void cpCommitHex();
    void cpAccept();
    void cpUpdateSV(float x, float y);
    void cpUpdateHue(float x);
    int cpPresetAt(float x, float y);
    bool iconDlg_ = false;
    std::map<std::string, std::wstring> iconSel_;  // key → 选中值（空 = 默认；单字符符号；"img:文件名"）
    int iconDlgScroll_ = 0;
    int iconCombo_ = -1;  // 图标弹窗内展开的下拉行（-1 无）
    float iconDlgY_ = 0, iconDlgH_ = 0;  // 弹窗列表可视区（滚轮滚动）
    void openIconDialog();
    void applyIconDialog();
    void pickIconImage(const std::string& key);
    bool painting_ = false;
    std::vector<Hit> hits_;
    std::vector<uint8_t> frame_;

    float scrollY_ = 0, maxScroll_ = 0;

    // 文本编辑
    int editId_ = 0;
    std::string editKey_;
    std::wstring editBuf_;
    bool caretOn_ = true;
    ULONGLONG caretAt_ = 0;

    // 下拉弹层
    int openCombo_ = 0;
    std::vector<std::wstring> comboItems_;
    std::vector<std::wstring> comboValues_;
    std::string comboKey_;
    float popupX_ = 0, popupY_ = 0, popupW_ = 0;
    int popupBase_ = 0;
    void openCombo(int base, const char* key, std::vector<std::wstring> items,
                   std::vector<std::wstring> values, float x, float y, float w);

    std::function<void()> onChange_;
    std::function<void()> onOverlayReset_;
    std::function<void()> onOpenLaunch_;
    std::function<void()> onOpenFocus_;
    std::function<void(const std::string&)> onOpenPage_;
    std::function<void()> onNotifyClear_;
    std::function<LiveModelInfo()> liveModelFn_;
    std::function<void(bool)> liveModelToggle_;
    std::function<std::pair<int, int>()> learnInfoFn_;
    std::function<void()> learnPushFn_;
    std::function<bool()> learnSyncingFn_;
    std::function<std::wstring()> learnLastErrFn_;
    bool ankiPushing_ = false;
    std::function<std::vector<WDev>()> wirelessFn_;
    std::function<void()> wirelessRefresh_;
    std::function<CameraSnapshot()> cameraFn_;
    std::function<void()> cameraRefresh_;
    std::string cameraSig_;
    std::string wlSig_;
    bool fetchingModels_ = false;
    float modelComboX_ = 0, modelComboY_ = 0, modelComboW_ = 0;
    std::wstring ankiStatus_;
    int ankiStatusKind_ = 0;  // 0 默认 / 1 成功 / 2 警告 / 3 错误
    bool ankiTesting_ = false;
    struct AnkiTestShared {
        std::mutex mx;
        bool done = false;
        std::wstring result;
        int kind = 2;
    };
    std::shared_ptr<AnkiTestShared> ankiTestShared_ = std::make_shared<AnkiTestShared>();
    void refreshAnkiCounts();
    void testAnkiConnection();
    void dockLayoutAction(const std::string& action);
    static std::wstring ankiRequest(const std::wstring& url, const std::string& action, const std::string& params,
                             std::wstring* err);
    std::function<std::wstring()> diagIsland_;
    std::function<std::wstring()> diagDock_;
    std::function<std::wstring()> diagNotify_;
    std::wstring diagReport_;
    std::wstring diagTime_;
    bool diagCopied_ = false;
    void refreshDiagnostics();
    struct FocusPreset { std::wstring name; int focus = 25; int brk = 5; };
    static std::vector<FocusPreset> loadFocusPresets(const Config* c);
    static int activePresetIndex(const Config* c, int count);
    void storeFocusPresets(std::vector<FocusPreset> ps, int active);
    std::map<std::string, std::wstring> temp_;  // “@”前缀的临时输入缓冲
    bool addingProv_ = false;
    // 设置页后台任务（更新检查 / Anki 连接测试 / 翻译模型列表抓取）：有界队列，destroy 时取消并 join
    TaskPool taskPool_{2, 8};
public:
    void setOnOpenLaunch(std::function<void()> f) { onOpenLaunch_ = std::move(f); }
    void setOnOpenFocus(std::function<void()> f) { onOpenFocus_ = std::move(f); }
    void setOnOpenPage(std::function<void(const std::string&)> f) { onOpenPage_ = std::move(f); }
    void setOnNotifyClear(std::function<void()> f) { onNotifyClear_ = std::move(f); }
    void setDiagIsland(std::function<std::wstring()> f) { diagIsland_ = std::move(f); }
    void setDiagDock(std::function<std::wstring()> f) { diagDock_ = std::move(f); }
    void setDiagNotify(std::function<std::wstring()> f) { diagNotify_ = std::move(f); }
};







