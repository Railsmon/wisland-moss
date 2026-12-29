#include "settings.h"
#include "owned_message.h"
#include "redact.h"
#include "urlpolicy.h"
#include "camera.h"
#include "dialog.h"
#include "lhm.h"

#include "theme.h"

#include <commdlg.h>
#include <winhttp.h>
#include <d2d1helper.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <thread>
#include <tlhelp32.h>

namespace {

const wchar_t* kClass = L"WislandCppSettings";

// ---- 版式常量（对齐 Python 版 settings.py）----
const float SIDEW = 198.f;      // sidebar.setFixedWidth(198)
const float NAV_PADX = 10.f;    // sb_lay 左右 10
const float NAV_H = 34.f;       // 页签固定高 34
const float NAV_GAP = 2.f;      // sb_lay spacing 2
const float GROUP_TOP = 8.f;    // 分组标签 padding-top 8
const float GROUP_H = 27.f;     // 11 Medium 行高 + padding 8+3
const float PAGE_PAD = 24.f;    // 滚动区 24,20,24,24
const float PAGE_TOP = 20.f;
const float HDR_H = 32.f;       // 20 Bold 标题 + padding-bottom 2
const float HDR_GAP = 14.f;     // QVBox spacing 14（标题 → 描述 / 第一个块）
const float LBL_H = 20.f;       // 12.5 Medium 小节标签
const float LBL_GAP = 10.f;
const float CARD_GAP = 14.f;
const float NOTE_GAP = 10.f;
const float ROW_PADX = 16.f;    // _setting_row 边距 16,12,16,12
const float ROW_PADY = 12.f;
const float CARD_R = 12.f;      // 卡片圆角 12

std::wstring utf8toW(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string wtoUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string o(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), o.data(), n, nullptr, nullptr);
    return o;
}

struct NavDef {
    const wchar_t* group;  // 非空 = 该项前先画分组标签
    const wchar_t* title;
};

const NavDef kNav[16] = {
    {nullptr, L"通用"},        {nullptr, L"外观"},     {nullptr, L"位置"},
    {nullptr, L"页面管理"},    {nullptr, L"Dock 栏"},  {nullptr, L"专注与健康"},
    {nullptr, L"无线设备"},    {nullptr, L"媒体与通知"}, {nullptr, L"摄像头提醒"},
    {nullptr, L"性能"},        {nullptr, L"翻译与代理"}, {nullptr, L"天气与股票"},
    {nullptr, L"待办与日程"},  {nullptr, L"AI 额度"},   {nullptr, L"功能诊断"},
    {nullptr, L"关于与更新"},
};
const wchar_t* kCatTitles[3] = {L"常用设置", L"高级设置", L"开发与诊断"};
// Python settings.py 的侧栏顺序（内部页签索引）：常用 10 项 → 高级 4 项 → 开发 2 项
const int kTabOrder[16] = {0, 1, 2, 3, 4, 5, 7, 8, 11, 12, 6, 9, 10, 13, 14, 15};

// 岛上导航页面（island.py 的 pages，去掉 home）
struct PageDef {
    const char* key;
    const wchar_t* title;
};
const PageDef kPages[12] = {
    {"launch", L"快速启动"}, {"ctl", L"控制"},     {"msg", L"消息"},   {"weather", L"天气"},
    {"clip", L"剪贴板"},     {"trans", L"翻译"},   {"perf", L"性能"},  {"todo", L"待办"},
    {"schedule", L"日程"},   {"focus", L"专注"},   {"stock", L"股票"}, {"usage", L"用量"},
};

const wchar_t* pageTitle(const std::string& key) {
    for (const auto& p : kPages)
        if (key == p.key) return p.title;
    return L"";
}

bool isPageKey(const std::string& key) {
    if (key == "home") return true;
    for (const auto& p : kPages)
        if (key == p.key) return true;
    return false;
}

// 性能页项目（pages/perf.py 的 ITEMS）
struct PerfItem {
    const char* key;
    const char* group;
    const wchar_t* name;
};
const PerfItem kPerf[9] = {
    {"perf.item.freq", "cpu", L"CPU 频率"},   {"perf.item.cpu_temp", "cpu", L"CPU 温度"},
    {"perf.item.gpu_temp", "gpu", L"显卡温度"}, {"perf.item.gpu_fan", "gpu", L"风扇"},
    {"perf.item.gpu_power", "gpu", L"功耗"},   {"perf.item.gpu_vram", "gpu", L"显存"},
    {"perf.item.net", "net", L"网络"},         {"perf.item.disk", "net", L"磁盘"},
    {"perf.item.history", "all", L"历史曲线"},
};

void enumScreens(std::vector<std::wstring>& labels, std::vector<std::wstring>& values) {
    labels.push_back(L"跟随主屏");
    values.push_back(L"");
    for (DWORD i = 0;; ++i) {
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) continue;
        DEVMODEW dm{};
        int mw = 0, mh = 0;
        if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
            mw = (int)dm.dmPelsWidth;
            mh = (int)dm.dmPelsHeight;
        }
        std::wstring name = dd.DeviceString[0] ? dd.DeviceString : dd.DeviceName;
        wchar_t buf[160];
        int idx = (int)labels.size();
        if (mw > 0) {
            swprintf(buf, 160, L"显示器 %d · %ls (%d×%d)", idx, name.c_str(), mw, mh);
        } else {
            swprintf(buf, 160, L"显示器 %d · %ls", idx, name.c_str());
        }
        labels.push_back(buf);
        values.push_back(dd.DeviceName);
    }
}

std::wstring regDefault(HKEY root, const std::wstring& sub) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) return L"";
    wchar_t buf[1024]{};
    DWORD sz = sizeof(buf), type = 0;
    LSTATUS st = RegQueryValueExW(hk, nullptr, nullptr, &type, (LPBYTE)buf, &sz);
    RegCloseKey(hk);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return L"";
    return buf;
}

bool fileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// 尽力识别常见聊天/邮件程序路径：先读 App Paths，再试常见安装目录
std::wstring detectAppPath(const std::string& key) {
    const wchar_t* exe = nullptr;
    std::vector<std::wstring> guess;
    if (key == "notify.open.qq") {
        exe = L"QQ.exe";
        guess = {L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe",
                 L"C:\\Program Files (x86)\\Tencent\\QQ\\Bin\\QQ.exe",
                 L"D:\\QQNT\\QQ.exe", L"D:\\Tencent\\QQNT\\QQ.exe"};
    } else if (key == "notify.open.wechat") {
        exe = L"Weixin.exe";
        guess = {L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe",
                 L"C:\\Program Files\\Tencent\\WeChat\\WeChat.exe",
                 L"C:\\Program Files (x86)\\Tencent\\WeChat\\WeChat.exe"};
    } else if (key == "notify.open.mail") {
        exe = L"thunderbird.exe";
        guess = {L"C:\\Program Files\\Mozilla Thunderbird\\thunderbird.exe",
                 L"C:\\Program Files (x86)\\Mozilla Thunderbird\\thunderbird.exe"};
    }
    if (!exe) return L"";
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        std::wstring sub = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + std::wstring(exe);
        std::wstring p = regDefault(root, sub);
        if (!p.empty()) {
            if (p.front() == L'"' && p.size() >= 2 && p.back() == L'"') p = p.substr(1, p.size() - 2);
            if (fileExists(p)) return p;
        }
    }
    for (auto& p : guess)
        if (fileExists(p)) return p;
    return L"";
}

}  // namespace

// ---------------- 行构造 ----------------

Settings::Row Settings::rTog(const char* key, const wchar_t* title, const wchar_t* sub) {
    Row r;
    r.kind = KToggle;
    r.key = key;
    r.title = title;
    if (sub) r.sub = sub;
    return r;
}

Settings::Row Settings::rSeg(const char* key, const wchar_t* title, std::vector<std::wstring> labels,
                             std::vector<std::wstring> vals, const wchar_t* sub) {
    Row r;
    r.kind = KSeg;
    r.key = key;
    r.title = title;
    if (sub) r.sub = sub;
    r.labels = std::move(labels);
    r.vals = std::move(vals);
    return r;
}

Settings::Row Settings::rFld(const char* key, const wchar_t* title, const wchar_t* sub, float w,
                             bool numeric) {
    Row r;
    r.kind = KField;
    r.key = key;
    r.title = title;
    if (sub) r.sub = sub;
    r.w = w;
    r.numeric = numeric;
    return r;
}

Settings::Row Settings::rCmb(const char* key, const wchar_t* title, const wchar_t* sub,
                             std::vector<std::wstring> labels, std::vector<std::wstring> vals,
                             float w) {
    Row r;
    r.kind = KCombo;
    r.key = key;
    r.title = title;
    if (sub) r.sub = sub;
    r.labels = std::move(labels);
    r.vals = std::move(vals);
    r.w = w;
    return r;
}

Settings::Row Settings::rStep(const char* key, const wchar_t* title, const wchar_t* sub, double lo,
                              double hi, double step, const wchar_t* suffix) {
    Row r;
    r.kind = KStepper;
    r.key = key;
    r.title = title;
    if (sub) r.sub = sub;
    r.lo = lo;
    r.hi = hi;
    r.step = step;
    if (suffix) r.suffix = suffix;
    return r;
}

Settings::Row Settings::rSlide(const char* key, const wchar_t* title, const wchar_t* sub, double lo,
                               double hi, double mult, const wchar_t* tail) {
    Row r;
    r.kind = KSlider;
    r.key = key;
    r.title = title;
    if (sub) r.sub = sub;
    r.lo = lo;
    r.hi = hi;
    r.mult = mult;
    r.w = 180;
    if (tail) {
        r.tail = tail;
        r.tailAction = "reset";
    }
    return r;
}

Settings::Row Settings::rPage(const char* pageKey, const wchar_t* title) {
    Row r;
    r.kind = KPageRow;
    r.pageKey = pageKey;
    r.title = title;
    return r;
}

Settings::Row Settings::rStepPair(const char* k1, const char* k2, const wchar_t* title,
                                 const wchar_t* sub, double lo1, double hi1, double step1,
                                 const wchar_t* suffix1, double lo2, double hi2, double step2,
                                 const wchar_t* suffix2) {
    Row r;
    r.kind = KStepPair;
    r.key = k1;
    r.key2 = k2;
    r.title = title;
    if (sub) r.sub = sub;
    r.lo = lo1;
    r.hi = hi1;
    r.step = step1;
    if (suffix1) r.suffix = suffix1;
    r.lo2 = lo2;
    r.hi2 = hi2;
    r.step2 = step2;
    if (suffix2) r.suffix2 = suffix2;
    return r;
}

Settings::Row Settings::rFldPair(const char* k1, const char* k2, const wchar_t* title, float w) {
    Row r;
    r.kind = KFieldPair;
    r.key = k1;
    r.key2 = k2;
    r.title = title;
    r.w = w;
    return r;
}

float Settings::stepBoxWidth(const std::wstring& suffix) {
    if (suffix.empty()) return 84.f;
    // 对齐原版：盒内左右各 8、编辑区 84、与单位间距 3
    return (std::max)(84.0f, 103.f + gfx_.textWidth(suffix, 11.5f, 500));
}

void Settings::drawStepperPair(const Row& r, float xRight, float cy) {
    float sw2 = 28.f + 6.f + stepBoxWidth(r.suffix2) + 6.f + 28.f;
    float sepW = gfx_.textWidth(L"至", 12.0f, 500) + 4.f;
    Row rb = r;
    rb.key = r.key2;
    rb.lo = r.lo2;
    rb.hi = r.hi2;
    rb.step = r.step2;
    rb.suffix = r.suffix2;
    drawStepper(rb, xRight, cy);
    float edge1 = xRight - sw2 - 10.f - sepW;
    drawStepper(r, edge1, cy);
    gfx_.text(L"至", edge1 + 6.f, cy - 9.f, sepW, 18.f, 12.0f, 400, pal_.text2, 1, 1);
}

void Settings::drawFieldBtns(const Row& r, float xRight, float cy) {
    float fw = r.w > 0 ? r.w : 220.f;
    float b1 = gfx_.textWidth(L"浏览", 12.0f, 500) + 28.f;
    float b2 = gfx_.textWidth(L"自动识别", 12.0f, 500) + 28.f;
    float total = fw + 6.f + b1 + 6.f + b2;
    float x = xRight - total;

    int idF = addAct(KField, r.key, 0, 0, 0, 1);
    std::wstring text = (editId_ == idF) ? editBuf_ : getStr(r.key.c_str(), "");
    float fy = cy - 15.f;
    bool focused = (editId_ == idF);
    gfx_.fillRounded(x, fy, fw, 30.f, 8, pal_.input);
    gfx_.strokeRounded(x, fy, fw, 30.f, 8, 1.0f, focused ? pal_.accent : pal_.border);
    if (text.empty() && !focused && !r.note.empty()) {
        gfx_.text(r.note, x + 10.f, fy, fw - 20.f, 30.f, 12.0f, 400, pal_.text3, 0, 1);
    } else {
        // 长路径像 QLineEdit 一样显示尾部
        std::wstring show = text;
        while (!show.empty() && gfx_.textWidth(show, 12.0f, 400) > fw - 22.f) show.erase(0, 1);
        gfx_.text(show, x + 10.f, fy, fw - 20.f, 30.f, 12.0f, 400, pal_.text1, 0, 1);
        if (focused && caretOn_) {
            float tw2 = (std::min)(gfx_.textWidth(show, 12.0f, 400), fw - 24.f);
            gfx_.fillRect(x + 10.f + tw2 + 1.f, fy + 7.f, 1.5f, 16.f, pal_.text1);
        }
    }
    hit(x, fy, fw, 30.f, idF);

    int idB = addAct(KFieldBtns, r.key, 0, 0, 0, 1);
    if (Act* a = findAct(idB)) a->action = L"browse";
    drawButton(x + fw + 6.f, cy - 15.f, b1, 30.f, L"浏览", false, idB);

    int idD = addAct(KFieldBtns, r.key, 0, 0, 0, 1);
    if (Act* a = findAct(idD)) a->action = L"detect";
    drawButton(x + fw + 6.f + b1 + 6.f, cy - 15.f, b2, 30.f, L"自动识别", false, idD);
}


void Settings::drawFieldPair(const Row& r, float xRight, float cy) {
    float fw = r.w > 0 ? r.w : 84.f;
    float sepW = gfx_.textWidth(L"至", 12.0f, 500) + 6.f;
    float total = fw * 2.f + sepW + 16.f;
    float x = xRight - total;
    int idA = addAct(KField, r.key, 0, 0, 0, 1);
    std::wstring textA = (editId_ == idA) ? editBuf_ : getStr(r.key.c_str(), "");
    drawField(x, cy - 15.f, fw, textA, idA, editId_ == idA);
    gfx_.text(L"至", x + fw + 5.f, cy - 9.f, sepW - 4.f, 18.f, 12.0f, 400, pal_.text2, 1, 1);
    int idB = addAct(KField, r.key2, 0, 0, 0, 1);
    std::wstring textB = (editId_ == idB) ? editBuf_ : getStr(r.key2.c_str(), "");
    drawField(x + fw + sepW + 8.f, cy - 15.f, fw, textB, idB, editId_ == idB);
}


// ---------------- 色板 ----------------

void Settings::buildPal() {
    std::string rawName = cfg_ ? cfg_->themeName() : "dark";
    bool custom = (rawName == "custom");
    std::string name = rawName;
    if (name.empty() || name == "auto" || name == "custom") name = theme().dark ? "dark" : "light";
    std::string ui = cfg_ ? cfg_->root.strOr("ui.settings_theme", "follow") : "follow";
    if (ui == "light" || ui == "dark") name = ui;

    auto C = [](unsigned rgb) { return rgba(rgb, 1.0f); };
    auto A = [](unsigned rgb, float a) { return rgba(rgb, a); };

    if (name == "light") {
        pal_.sidebar = C(0xEFF1F5);
        pal_.content = C(0xF7F8FB);
        pal_.card = C(0xFFFFFF);
        pal_.border = C(0xE5E7EB);
        pal_.text1 = C(0x111827);
        pal_.text2 = C(0x6B7280);
        pal_.text3 = C(0x9CA3AF);
        pal_.accent = C(0x2563EB);
        pal_.accentHover = C(0x1D4ED8);
        pal_.onAccent = C(0xFFFFFF);
        pal_.toggle = C(0x22C55E);
        pal_.off = C(0xD1D5DB);
        pal_.segBg = C(0xE7EBF2);
        pal_.segBorder = C(0xD7DCE6);
        pal_.segOn = C(0xFFFFFF);
        pal_.hover = C(0xE5E7EB);
        pal_.input = C(0xF9FAFB);
        pal_.navOn = C(0xE2E6EF);
        pal_.navHover = C(0xE7EAF0);
        pal_.navText = C(0x374151);
        pal_.scroll = A(0x000000, 0.18f);
    } else if (name == "rouge") {
        pal_.sidebar = C(0x0D0D10);
        pal_.content = C(0x131317);
        pal_.card = C(0x1C1C22);
        pal_.border = C(0x2E2E37);
        pal_.text1 = C(0xF6F6F8);
        pal_.text2 = C(0xB9B3BD);
        pal_.text3 = C(0x7D7783);
        pal_.accent = C(0xFF7CA2);
        pal_.accentHover = C(0xF0608C);
        pal_.onAccent = C(0x141416);
        pal_.toggle = C(0xFF7CA2);
        pal_.off = C(0x4A4650);
        pal_.segBg = C(0x221F26);
        pal_.segBorder = C(0x3A3340);
        pal_.segOn = C(0x3D3542);
        pal_.hover = C(0x2C2731);
        pal_.input = C(0x17161B);
        pal_.navOn = C(0x2B242D);
        pal_.navHover = C(0x221E26);
        pal_.navText = C(0xD8D2DC);
        pal_.scroll = A(0xFF7CA2, 0.24f);
    } else if (name == "sky") {
        pal_.sidebar = C(0xE9F3FB);
        pal_.content = C(0xF4F7FB);
        pal_.card = C(0xFFFFFF);
        pal_.border = C(0xD6E3EF);
        pal_.text1 = C(0x0C2038);
        pal_.text2 = C(0x4A637D);
        pal_.text3 = C(0x8499AD);
        pal_.accent = C(0x1667C9);
        pal_.accentHover = C(0x1257AD);
        pal_.onAccent = C(0xFFFFFF);
        pal_.toggle = C(0x1667C9);
        pal_.off = C(0xC9D6E2);
        pal_.segBg = C(0xDFEAF5);
        pal_.segBorder = C(0xC8D9E8);
        pal_.segOn = C(0xFFFFFF);
        pal_.hover = C(0xDBE8F4);
        pal_.input = C(0xF7FAFD);
        pal_.navOn = C(0xD5E6F5);
        pal_.navHover = C(0xE1EDF8);
        pal_.navText = C(0x27425E);
        pal_.scroll = A(0x0C2038, 0.18f);
    } else {  // dark
        pal_.sidebar = C(0x17181C);
        pal_.content = C(0x1E1F24);
        pal_.card = C(0x26272D);
        pal_.border = C(0x33353D);
        pal_.text1 = C(0xF2F3F5);
        pal_.text2 = C(0xA4A8B3);
        pal_.text3 = C(0x737885);
        pal_.accent = C(0x3B82F6);
        pal_.accentHover = C(0x2F6FE0);
        pal_.onAccent = C(0xFFFFFF);
        pal_.toggle = C(0x35C98E);
        pal_.off = C(0x4A4D57);
        pal_.segBg = C(0x2A2C33);
        pal_.segBorder = C(0x3A3D46);
        pal_.segOn = C(0x3D404A);
        pal_.hover = C(0x30323A);
        pal_.input = C(0x1B1C21);
        pal_.navOn = C(0x2F3139);
        pal_.navHover = C(0x26282F);
        pal_.navText = C(0xC9CCD4);
        pal_.scroll = A(0xFFFFFF, 0.18f);
    }
    if (custom) {
        // 自定义皮肤：设置窗口强调色跟随主色（对齐原版 settings_palette 的 update）
        Color ac = rgba(theme().rgb_on(), 1.0f);
        pal_.accent = ac;
        pal_.accentHover = ac;
        pal_.toggle = ac;
    }
}

void Settings::applyTheme() {
    buildPal();
    if (hwnd_) paint();
}

// ---------------- 窗口 --------------

bool Settings::create(HINSTANCE inst, Config* cfg) {
    inst_ = inst;
    cfg_ = cfg;
    if (!gfx_.init()) return false;
    buildPal();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Settings::proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!RegisterClassExW(&wc)) return false;

    DWORD style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
    RECT rc{0, 0, (LONG)w_, (LONG)h_};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    hwnd_ = CreateWindowExW(0, kClass, L"灵动moss 设置", style, (sw - ww) / 2, (sh - wh) / 2, ww, wh,
                            nullptr, nullptr, inst, this);
    if (!hwnd_) return false;

    using FnDpi = UINT(WINAPI*)(HWND);
    FnDpi getDpi = (FnDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (getDpi) {
        UINT d = getDpi(hwnd_);
        if (d > 0) dpi_ = (float)d / 96.0f;
    }

    // 按真实 DPI 重新算窗口外框，保证客户区为 940×640（逻辑）
    {
        RECT cr{0, 0, (LONG)llround(w_ * dpi_), (LONG)llround(h_ * dpi_)};
        using FnAdj = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, DWORD);
        FnAdj adj = (FnAdj)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                          "AdjustWindowRectExForDpi");
        if (adj)
            adj(&cr, style, FALSE, 0, (DWORD)llround(dpi_ * 96.0f));
        else
            AdjustWindowRectEx(&cr, style, FALSE, 0);
        int nw = cr.right - cr.left, nh = cr.bottom - cr.top;
        int monW = GetSystemMetrics(SM_CXSCREEN), monH = GetSystemMetrics(SM_CYSCREEN);
        int px = (monW - nw) / 2, py = (monH - nh) / 2;
        // 恢复上次窗口位置（原版 ui.settings_pos = [x, y]），并夹取到所在显示器工作区内
        if (cfg_) {
            if (const js::Value* pos = cfg_->root.path("ui.settings_pos"); pos && pos->type == js::Value::Type::Arr &&
                                                                          pos->arr.size() >= 2 &&
                                                                          pos->arr[0].type == js::Value::Type::Num &&
                                                                          pos->arr[1].type == js::Value::Type::Num) {
                px = (int)llround(pos->arr[0].num);
                py = (int)llround(pos->arr[1].num);
            }
        }
        RECT wr{px, py, px + nw, py + nh};
        HMONITOR hm = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hm && GetMonitorInfoW(hm, &mi)) {
            RECT wa = mi.rcWork;
            int minX = wa.left - nw + 120, maxX = wa.right - 120;
            int minY = wa.top, maxY = wa.bottom - 60;
            if (px < minX) px = minX;
            if (px > maxX) px = maxX;
            if (py < minY) py = minY;
            if (py > maxY) py = maxY;
        }
        SetWindowPos(hwnd_, nullptr, px, py, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    SetTimer(hwnd_, 1, 500, nullptr);  // 光标闪烁
    if (GetEnvironmentVariableW(L"WISLAND_STAB", nullptr, 0)) {
        wchar_t buf[16]{};
        GetEnvironmentVariableW(L"WISLAND_STAB", buf, 16);
        int t = _wtoi(buf);
        if (t >= 0 && t < 16) tab_ = t;
    }
    reloadValues();
    return true;
}

// ---- 设置信息架构（对齐原版 ui/settings_meta.py）：每页说明 / 侧栏分组 / 可恢复的配置段 ----
extern const char* wislandDefaultsJson();
namespace {
struct TabMeta {
    const wchar_t* desc;
    int cat;                    // 0 常用 basic / 1 高级 advanced / 2 开发诊断 dev
    const char* sections[4];    // nullptr 结尾；空则无「恢复本页默认值」按钮
};
const TabMeta kTabMeta[16] = {
    {L"", 0, {}},
    {L"皮肤、展开方式、穿透、毛玻璃开关与浓度、动画开关与省电采样。", 0, {}},
    {L"", 0, {}},
    {L"显示或隐藏导航页面，并调整导航顺序。隐藏股票页会停止行情轮询。", 0, {}},
    {L"", 0, {"dock", nullptr}},
    {L"", 0, {"focus", "health", nullptr}},
    {L"", 1, {"wireless", nullptr}},
    {L"", 0, {"media", "notify", nullptr}},
    {L"", 0, {"camera", nullptr}},
    {L"性能面板刷新与收起态显示项。", 1, {"island", nullptr}},
    {L"DeepSeek 接口、实时字幕模型下载、悬浮字幕样式和系统代理设置。", 1, {"translate", "live", "clash", nullptr}},
    {L"", 0, {"weather", "stocks", nullptr}},
    {L"", 0, {"todo", "schedule", nullptr}},
    {L"", 1, {"usage", nullptr}},
    {L"", 2, {}},
    {L"", 2, {"updates", nullptr}},
};
}  // namespace

void Settings::restorePageDefaults(int tab) {
    if (tab < 0 || tab >= 16 || !cfg_) return;
    static js::Value defs;
    static bool parsed = false;
    if (!parsed) {
        defs = js::Value::parse(wislandDefaultsJson());
        parsed = true;
    }
    if (defs.type != js::Value::Type::Obj) return;
    for (int i = 0; kTabMeta[tab].sections[i]; ++i) {
        const char* sec = kTabMeta[tab].sections[i];
        if (const js::Value* dv = defs.find(sec)) cfg_->root.set(sec, *dv);
    }
    cfg_->save();
    applyThemeFromConfig(*cfg_);
    buildPal();
    scrollY_ = 0;
    resetConfirm_ = -1;
    if (onChange_) onChange_();
    paint();
}

struct FetchModelsResult;
void Settings::destroy() {
    if (hwnd_) {
        KillTimer(hwnd_, 1);
        KillTimer(hwnd_, 2);
    }
    if (updJob_) {
        updJob_->cancel();
        updJob_->join();
        updJob_.reset();
    }
    // 取消并等待后台检查/测试线程退出，之后再销毁窗口，避免线程向已销毁窗口投递消息
    taskPool_.shutdown();
    // 所有生产者已停止：回收已入队但尚未处理的堆载荷，保证关闭窗口不泄漏、不交给已销毁窗口
    drainOwnedMessages<updater::UpdateInfo>(hwnd_, WM_APP + 201);
    drainOwnedMessages<FetchModelsResult>(hwnd_, WM_APP + 206);
    gfx_.shutdown();
    if (hwnd_) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
}

void Settings::show() {
    // 延迟创建：设置窗口与渲染上下文在首次打开时才初始化，空闲时不占内存
    if (!hwnd_) {
        if (!inst_ || !cfg_) return;
        if (!create(inst_, cfg_)) return;
    }
    if (GetEnvironmentVariableW(L"WISLAND_STAB", nullptr, 0)) {
        wchar_t tb[16]{};
        GetEnvironmentVariableW(L"WISLAND_STAB", tb, 16);
        int t = _wtoi(tb);
        if (t >= 0 && t < 16) tab_ = t;
    }
    if (tab_ == 14) refreshDiagnostics();
    if (GetEnvironmentVariableW(L"WISLAND_ICONDLG", nullptr, 0)) {
        openIconDialog();
        if (wchar_t cb[16]{}; GetEnvironmentVariableW(L"WISLAND_ICONCOMBO", cb, 16)) iconCombo_ = _wtoi(cb);
    }
    if (wchar_t cpv[16]{}; GetEnvironmentVariableW(L"WISLAND_CP", cpv, 16)) {
        // 调试：直接弹出取色器（start / end）
        bool end = wcscmp(cpv, L"end") == 0;
        std::wstring cur = end ? getStr("skin.custom.accent2", "") : getStr("skin.custom.accent", "");
        if (cur.empty()) cur = end ? L"#8b5cf6" : L"#3b82f6";
        openColorPicker(end ? L"结束色" : L"起始色", end ? "skin.custom.accent2" : "skin.custom.accent",
                        cur);
    }
    if (GetEnvironmentVariableW(L"WISLAND_SSCROLL", nullptr, 0)) {
        wchar_t buf[32]{};
        GetEnvironmentVariableW(L"WISLAND_SSCROLL", buf, 32);
        scrollY_ = (float)_wtof(buf);
    }
    if (!gfx_.d2d && !gfx_.init()) return;
    // 自动化长稳/回归可设 WISLAND_TEST_NOACTIVATE=1：窗口仍真实创建并显示，但不抢当前前台（避免干扰全屏应用）
    if (GetEnvironmentVariableW(L"WISLAND_TEST_NOACTIVATE", nullptr, 0)) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    } else {
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
    }
    if (wchar_t tb[32]{}; GetEnvironmentVariableW(L"WISLAND_TIPHOT", tb, 32)) {
        // 调试：按 "x,y" 模拟鼠标悬停，直接显示该处控件的悬停提示
        float hx = 0, hy = 0;
        if (swscanf_s(tb, L"%f,%f", &hx, &hy) == 2) {
            paint();
            tipMX_ = hx;
            tipMY_ = hy;
            hoverAt(hx, hy);
            if (!tipKey_.empty()) {
                std::wstring s = tipPending_.empty() ? tipFor(tipId_) : tipPending_;
                if (!s.empty()) {
                    tipShown_ = s;
                    tipVis_ = true;
                }
            }
        }
    }
    paint();
}

void Settings::showTab(const std::string& key) {
    static const struct { const char* k; int t; } kMap[] = {
        {"general", 0}, {"appearance", 1}, {"position", 2}, {"pages", 3}, {"dock", 4},
        {"focus", 5}, {"wireless", 6}, {"media_msg", 7}, {"camera", 8}, {"perf", 9},
        {"trans_net", 10}, {"info", 11}, {"todo_schedule", 12}, {"ai_usage", 13},
        {"diagnostics", 14}, {"about", 15},
    };
    int t = -1;
    for (const auto& m : kMap)
        if (key == m.k) { t = m.t; break; }
    if (t >= 0) tab_ = t;
    scrollY_ = 0;
    openCombo_ = 0;
    resetConfirm_ = -1;
    if (tab_ == 14) refreshDiagnostics();
    show();
    if (t >= 0) {
        tab_ = t;
        scrollY_ = 0;
        if (tab_ == 14) refreshDiagnostics();
        if (gfx_.d2d) paint();
    }
}

void Settings::hide() {
    // 关闭时保存窗口位置，下次打开恢复（原版 ui.settings_pos）
    if (hwnd_ && cfg_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
        RECT r{};
        if (GetWindowRect(hwnd_, &r)) {
            js::Value arr;
            arr.type = js::Value::Type::Arr;
            arr.arr.push_back(js::Value::number((double)r.left));
            arr.arr.push_back(js::Value::number((double)r.top));
            cfg_->root.set("ui.settings_pos", arr);
            cfg_->save();
        }
    }
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    // 关闭设置后释放渲染目标、字体格式/画刷缓存与整帧缓冲，空闲内存回到收起态水平
    gfx_.shutdown();
    std::vector<uint8_t>().swap(frame_);
}

void Settings::reloadValues() {
    openCombo_ = 0;
    editId_ = 0;
    buildPal();
    scrollY_ = 0;
}

// ---------------- 配置读写 ----------------

std::wstring Settings::getStr(const char* key, const char* def) {
    return utf8toW(cfg_->root.strOr(key, def));
}

std::wstring Settings::fieldVal(const std::string& key) {
    if (!key.empty() && key[0] == '@') {
        int idx = -1;
        if (sscanf_s(key.c_str(), "@preset:%d:name", &idx) == 1 && idx >= 0) {
            auto ps = loadFocusPresets(cfg_);
            if (idx < (int)ps.size()) return ps[idx].name;
            return L"";
        }
        if (key.rfind("@wireless_alias:", 0) == 0) {
            std::string raw = key.substr(16);
            if (const js::Value* al = cfg_ ? cfg_->root.find("wireless.aliases") : nullptr;
                al && al->type == js::Value::Type::Obj) {
                for (const auto& kv : al->obj)
                    if (kv.first == raw && kv.second.type == js::Value::Type::Str && !kv.second.str.empty())
                        return utf8toW(kv.second.str);
            }
            return utf8toW(raw);
        }
        auto it = temp_.find(key);
        return it == temp_.end() ? L"" : it->second;
    }
    return getStr(key.c_str(), "");
}

// 原版 settings.py 中 ToggleSwitch 的默认值（未写入配置时显示/切换都按此判定）
static bool toggleDefault(const char* key) {
    if (!key) return false;
    static const char* kTrue[] = {
        "island.glass_dynamic", "island.glass_enabled", "island.hover_anim", "island.hints",
        "island.compact_auto_cycle", "island.compact_notice_override",
        "island.show_time", "island.show_weather", "island.show_wireless",
        "island.show_pc_battery", "island.show_pomodoro",
        "skin.custom.gradient",
        "dock.show_border", "dock.show_reflection", "dock.hover_label",
        "dock.show_running_dot", "dock.show_apps",
        "focus.sound", "focus.dnd", "focus.link_todo",
        "health.water_enabled", "health.sit_enabled", "health.lunch_quiet",
        "wireless.low_alert",
        "media.auto_show", "media.lyrics", "media.netease_log", "mail.auto_copy_code",
        "notify.merge", "live.segment.enabled",
        "live.overlay.enabled", "live.overlay.show_jp", "live.overlay.smart_split",
        "stocks.alert_enabled", "todo.reminder", "schedule.reminder",
        "usage.show_codex", "usage.show_deepseek", "usage.low_alert",
        "updates.auto_check", "app.auto_check_update",
        "camera.enabled", "camera.show_in_compact", "camera.notify_on_start",
    };
    for (const char* k : kTrue)
        if (std::strcmp(key, k) == 0) return true;
    if (std::strncmp(key, "perf.item.", 10) == 0) return true;
    if (std::strncmp(key, "dock.items.", 11) == 0) return true;
    return false;
}

bool Settings::getBool(const char* key, bool def) { return cfg_->root.boolOr(key, def); }

double Settings::getNum(const char* key, double def) {
    if (key && key[0] == '@') {
        std::string k(key);
        int idx = -1;
        char kind = 0;
        size_t p = k.find(':');
        if (p != std::string::npos && p > 7 && (k[7] == 'f' || k[7] == 'b')) {
            kind = k[7];
            idx = atoi(k.c_str() + p + 1);
            if (idx >= 0) {
                auto ps = loadFocusPresets(cfg_);
                if (idx < (int)ps.size())
                    return kind == 'f' ? ps[idx].focus : ps[idx].brk;
            }
            return def;
        }
    }
    return cfg_->root.numOr(key, def);
}

std::vector<Settings::FocusPreset> Settings::loadFocusPresets(const Config* c) {
    std::vector<FocusPreset> out;
    if (c) {
        if (const js::Value* p = c->root.find("focus.presets"); p && p->type == js::Value::Type::Arr) {
            for (const auto& it : p->arr) {
                if (it.type != js::Value::Type::Obj) continue;
                FocusPreset fp;
                const js::Value* nv = it.find("name");
                std::wstring nm = (nv && nv->type == js::Value::Type::Str) ? utf8toW(nv->str) : L"";
                size_t a = nm.find_first_not_of(L" \t\r\n"), b = nm.find_last_not_of(L" \t\r\n");
                nm = a == std::wstring::npos ? L"" : nm.substr(a, b - a + 1);
                if (nm.empty()) nm = L"预设 " + std::to_wstring(out.size() + 1);
                if (nm.size() > 12) nm.resize(12);
                fp.name = nm;
                auto clampInt = [](const js::Value* v, int lo, int hi, int def) {
                    if (!v || v->type != js::Value::Type::Num) return def;
                    int x = (int)llround(v->num);
                    return (std::max)(lo, (std::min)(hi, x));
                };
                fp.focus = clampInt(it.find("focus"), 1, 180, 25);
                fp.brk = clampInt(it.find("break"), 1, 60, 5);
                out.push_back(fp);
                if (out.size() >= 6) break;
            }
        }
    }
    if (out.empty()) {
        out = {{L"标准番茄", 25, 5}, {L"深度工作", 50, 10}, {L"短休息", 15, 3}, {L"长专注", 45, 15}};
    }
    return out;
}

int Settings::activePresetIndex(const Config* c, int count) {
    int idx = c ? (int)llround(c->root.numOr("focus.active_preset", 0)) : 0;
    return (std::max)(0, (std::min)((std::max)(0, count - 1), idx));
}

void Settings::storeFocusPresets(std::vector<FocusPreset> ps, int active) {
    if (ps.empty()) ps = loadFocusPresets(cfg_);
    if (ps.size() > 6) ps.resize(6);
    for (size_t i = 0; i < ps.size(); ++i) {
        auto& p = ps[i];
        size_t a = p.name.find_first_not_of(L" \t\r\n"), b = p.name.find_last_not_of(L" \t\r\n");
        p.name = a == std::wstring::npos ? L"" : p.name.substr(a, b - a + 1);
        if (p.name.empty()) p.name = L"预设 " + std::to_wstring(i + 1);
        if (p.name.size() > 12) p.name.resize(12);
        p.focus = (std::max)(1, (std::min)(180, p.focus));
        p.brk = (std::max)(1, (std::min)(60, p.brk));
    }
    active = (std::max)(0, (std::min)((int)ps.size() - 1, active));
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    for (const auto& p : ps) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.obj.push_back({"name", js::Value::string(wtoUtf8(p.name))});
        o.obj.push_back({"focus", js::Value::number(p.focus)});
        o.obj.push_back({"break", js::Value::number(p.brk)});
        arr.arr.push_back(std::move(o));
    }
    cfg_->root.set("focus.presets", arr);
    cfg_->root.set("focus.active_preset", js::Value::number(active));
    cfg_->root.set("focus.focus_min", js::Value::number(ps[active].focus));
    cfg_->root.set("focus.break_min", js::Value::number(ps[active].brk));
    cfg_->save();
    if (onChange_) onChange_();
}

void Settings::setStr(const char* key, const std::wstring& v, bool repaint) {
    cfg_->root.set(key, js::Value::string(wtoUtf8(v)));
    bool customKey = strncmp(key, "skin.custom.", 12) == 0;
    if (customKey && cfg_->root.strOr("island.theme", "dark") != "custom")
        cfg_->root.set("island.theme", js::Value::string("custom"));
    cfg_->save();
    if (onChange_) onChange_();
    if (customKey) buildPal();
    if (repaint) paint();
}

void Settings::setBool(const char* key, bool v) {
    cfg_->root.set(key, js::Value::boolean(v));
    bool customKey = strncmp(key, "skin.custom.", 12) == 0;
    if (customKey && cfg_->root.strOr("island.theme", "dark") != "custom")
        cfg_->root.set("island.theme", js::Value::string("custom"));
    cfg_->save();
    if (onChange_) onChange_();
    if (customKey) buildPal();
}

void Settings::setNum(const char* key, double v) {
    cfg_->root.set(key, js::Value::number(v));
    bool customKey = strncmp(key, "skin.custom.", 12) == 0;
    if (customKey && cfg_->root.strOr("island.theme", "dark") != "custom")
        cfg_->root.set("island.theme", js::Value::string("custom"));
    cfg_->save();
    if (onChange_) onChange_();
    if (customKey) buildPal();
}

std::vector<std::string> Settings::strList(const char* key) {
    std::vector<std::string> out;
    const js::Value* v = cfg_->root.path(key);
    if (v && v->type == js::Value::Type::Arr) {
        for (const auto& it : v->arr)
            if (it.type == js::Value::Type::Str) out.push_back(it.str);
    }
    return out;
}

void Settings::setStrList(const char* key, const std::vector<std::string>& list) {
    js::Value v;
    v.type = js::Value::Type::Arr;
    for (const auto& s : list) v.arr.push_back(js::Value::string(s));
    cfg_->root.set(key, v);
    cfg_->save();
    if (onChange_) onChange_();
}

std::vector<std::string> Settings::pageOrder() {
    std::vector<std::string> listed = strList("island.tab_order");
    std::vector<std::string> out;
    auto has = [&](const std::string& k) {
        for (auto& o : out)
            if (o == k) return true;
        return false;
    };
    out.push_back("home");
    for (auto& k : listed) {
        if (k == "home" || !isPageKey(k) || has(k)) continue;
        out.push_back(k);
    }
    for (const auto& p : kPages)
        if (!has(p.key)) out.push_back(p.key);
    return out;
}

std::vector<std::string> Settings::hiddenPages() {
    std::vector<std::string> out;
    for (auto& k : strList("island.hidden_pages"))
        if (isPageKey(k) && k != "home") out.push_back(k);
    return out;
}

void Settings::movePage(const std::string& key, int dir) {
    std::vector<std::string> order = pageOrder();
    int idx = -1;
    for (size_t i = 0; i < order.size(); ++i)
        if (order[i] == key) idx = (int)i;
    if (idx <= 0) return;
    int to = idx + dir;
    if (to <= 0 || to >= (int)order.size()) return;
    std::string tmp = order[idx];
    order[idx] = order[to];
    order[to] = tmp;
    setStrList("island.tab_order", order);
}

void Settings::togglePage(const std::string& key) {
    std::vector<std::string> hid = hiddenPages();
    bool found = false;
    for (size_t i = 0; i < hid.size(); ++i) {
        if (hid[i] == key) {
            hid.erase(hid.begin() + i);
            found = true;
            break;
        }
    }
    if (!found) hid.push_back(key);
    setStrList("island.hidden_pages", hid);
}

// ---------------- 页面数据 ----------------

static std::wstring autostartCommand() {
    wchar_t exe[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    return L"\"" + std::wstring(exe) + L"\"";
}
// 系统里已注册灵动moss 的开机自启（可能是原版 Python 启动器写入的）即视为开启；
// 关闭时删除该注册项，开启时改写为当前 C++ 可执行文件路径。
static bool autostartEnabled() {
    wchar_t buf[2048]{};
    DWORD sz = sizeof(buf), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"wisland",
                     RRF_RT_REG_SZ, &type, buf, &sz) != ERROR_SUCCESS)
        return false;
    return buf[0] != 0;
}
static void setAutostart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr,
                        0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        std::wstring cmd = autostartCommand();
        RegSetValueExW(k, L"wisland", 0, REG_SZ, (const BYTE*)cmd.c_str(),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"wisland");
    }
    RegCloseKey(k);
}

Settings::Page Settings::makeGeneral() {
    Page pg;
    pg.title = L"通用";

    Block b0;
    b0.kind = 0;
    b0.text = L"启动与常规";
    pg.blocks.push_back(b0);

    Block c0;
    c0.kind = 1;
    c0.rows.push_back(rTog("app.autostart", L"开机自启"));
    c0.rows.push_back(rTog("island.hide_fullscreen", L"全屏时隐藏"));
    c0.rows.push_back(rTog("island.exclude_from_capture", L"在截图和录屏中隐藏"));
    {
        Row r = rFld("brightness.twinkle", L"Twinkle Tray 路径", L"Twinkle Tray 不可用时回退直连物理亮度", 260);
        r.note = L"留空 = 不使用 Twinkle Tray";
        c0.rows.push_back(r);
    }
    pg.blocks.push_back(c0);

    Block b1;
    b1.kind = 0;
    b1.text = L"全局快捷键";
    pg.blocks.push_back(b1);

    Block c1;
    c1.kind = 1;
    {
        Row r = rFld("hotkeys.toggle", L"展开 / 收起灵动岛", L"", 160);
        r.note = L"如 Ctrl+Alt+I";
        c1.rows.push_back(r);
    }
    {
        Row r = rFld("hotkeys.translate", L"翻译剪贴板", L"", 160);
        r.note = L"如 Ctrl+Alt+J";
        c1.rows.push_back(r);
    }
    {
        Row r = rFld("hotkeys.clipboard", L"打开剪贴板历史", L"", 160);
        r.note = L"如 Ctrl+Alt+V";
        c1.rows.push_back(r);
    }
    pg.blocks.push_back(c1);

    Block b2;
    b2.kind = 0;
    b2.text = L"高级";
    pg.blocks.push_back(b2);

    Block c2;
    c2.kind = 1;
    Row r;
    r.kind = KBtns;
    r.title = L"配置与数据文件";
    r.sub = L"支持导出为 JSON 备份或在新电脑导入同步";
    r.labels = {L"打开配置", L"导出配置", L"导入配置", L"打开目录", L"重载配置"};
    r.actions = {"open_config", "export", "import", "open_dir", "reload"};
    r.primary = 4;
    c2.rows.push_back(r);
    pg.blocks.push_back(c2);
    return pg;
}

Settings::Page Settings::makeAppearance() {
    Page pg;
    pg.title = L"外观";

    auto togNum = [](const char* key, const wchar_t* title, const wchar_t* sub, double lo, double hi,
                     double onVal, double offVal, int cmp) {
        Row r = rTog(key, title, sub);
        r.kind = KToggleNum;
        r.lo = lo;
        r.hi = hi;
        r.onVal = onVal;
        r.offVal = offVal;
        r.togCmp = cmp;
        return r;
    };

    Block b0;
    b0.kind = 0;
    b0.text = L"样式与交互";
    pg.blocks.push_back(b0);

    Block c0;
    c0.kind = 1;
    c0.rows.push_back(rSeg("island.theme", L"皮肤",
                           {L"跟随背景自动", L"浅色毛玻璃", L"深色毛玻璃", L"胭脂撞色", L"晴空渐变", L"自定义"},
                           {L"auto", L"light", L"dark", L"rouge", L"sky", L"custom"}));
    {
        Row r = rSlide("skin.glass_alpha", L"玻璃透明度", nullptr, 0, 255, 1, nullptr);
        r.fmt = 3;
        r.w = 180;
        c0.rows.push_back(r);
    }
    c0.rows.push_back(rSeg("ui.settings_theme", L"设置界面外观",
                           {L"跟随皮肤", L"浅色", L"深色"}, {L"follow", L"light", L"dark"}));
    c0.rows.push_back(rSeg("island.expand_mode", L"展开方式",
                           {L"悬停展开", L"常驻展开", L"长关"}, {L"hover", L"always", L"never"}));
    c0.rows.push_back(rTog("island.edge_strip", L"收起时显示极简细边"));
    c0.rows.push_back(rTog("island.passthrough", L"可穿透模式"));
    c0.rows.push_back(rTog("island.hints", L"功能提示"));
    pg.blocks.push_back(c0);

    // ---- 自定义皮肤：基调 / 主色（可渐变）----
    Block b0c;
    b0c.kind = 0;
    b0c.text = L"自定义皮肤";
    pg.blocks.push_back(b0c);
    Block c0c;
    c0c.kind = 1;
    c0c.rows.push_back(rSeg("skin.custom.base", L"基调", {L"深色基调", L"浅色基调"}, {L"dark", L"light"}));
    {
        Row r = rFld("skin.custom.accent", L"主色", L"当前项底块、强调图标、开关与滑块都跟随这个颜色", 0.f);
        r.kind = KColorPick;
        r.key2 = "skin.custom.accent2";
        c0c.rows.push_back(r);
    }
    c0c.rows.push_back(rTog("skin.custom.gradient", L"主色渐变"));
    pg.blocks.push_back(c0c);

    Block b1;
    b1.kind = 0;
    b1.text = L"岛体外观";
    pg.blocks.push_back(b1);

    Block c1;
    c1.kind = 1;
    c1.rows.push_back(rSeg("island.shape", L"形状", {L"胶囊", L"刘海"}, {L"capsule", L"notch"}));
    {
        Row r = rSlide("island.scale", L"岛体大小", nullptr, 75, 125, 100, L"恢复默认");
        r.fmt = 1;
        r.w = 180;
        r.tailAction = "reset";
        c1.rows.push_back(r);
    }
    pg.blocks.push_back(c1);

    // ---- 图标与样式：图标大小 / 图标底块 / 自定义图标 ----
    Block bIc;
    bIc.kind = 0;
    bIc.text = L"图标与样式";
    pg.blocks.push_back(bIc);
    Block cIc;
    cIc.kind = 1;
    {
        Row r = rSlide("icon.size", L"图标大小", nullptr, 80, 130, 100, L"恢复默认");
        r.fmt = 1;
        r.w = 180;
        r.tailAction = "icon_reset";
        cIc.rows.push_back(r);
    }
    cIc.rows.push_back(rSeg("icon.style", L"图标底块", {L"无底", L"圆形", L"药丸"}, {L"none", L"circle", L"pill"}));
    {
        Row r;
        r.kind = KBtns;
        r.title = L"自定义图标";
        r.labels = {L"逐个设置…"};
        r.actions = {"icon_dialog"};
        cIc.rows.push_back(r);
    }
    pg.blocks.push_back(cIc);

    Block b2;
    b2.kind = 0;
    b2.text = L"动画与采样";
    pg.blocks.push_back(b2);

    Block c2;
    c2.kind = 1;
    c2.rows.push_back(rTog("island.glass_enabled", L"毛玻璃效果",
                           L"开启：实时采集并模糊身后画面，通透美观但更耗资源；关闭：改用轻量半透明底，提高性能"));
    c2.rows.push_back(rTog("island.hover_anim", L"鼠标悬停过渡动画",
                           L"鼠标滑到收起态灵动岛上时柔光高亮并轻微放大"));
    c2.rows.push_back(togNum("island.hover_expand_ms", L"悬停延迟展开",
                             L"开启后悬停约 0.2 秒再展开；关闭即碰到就展开", 0, 1200, 200, 0, 0));
    c2.rows.push_back(togNum("island.collapse_delay_ms", L"移开延迟收起",
                             L"开启后移开约 0.24 秒再收起；关闭立即收起", 0, 1500, 240, 0, 0));
    c2.rows.push_back(togNum("island.fps_idle", L"空闲降帧",
                             L"收起静止时降到 24fps 省电；关闭保持 60fps", 24, 60, 24, 60, 1));
    c2.rows.push_back(togNum("island.fps_media", L"播放降帧",
                             L"音乐 / 字幕 / 提醒时降到 30fps 省一半 CPU；关闭保持 60fps", 30, 60, 30, 60, 1));
    c2.rows.push_back(togNum("island.fps_active", L"高帧率动画",
                             L"展开、悬停、拖动时的动画上限 60fps；关闭限制为 30fps", 30, 60, 60, 30, 2));
    c2.rows.push_back(rTog("island.glass_dynamic", L"毛玻璃动态刷新",
                           L"实时跟随身后的画面变化；关闭后只在展开 / 切页 / 换形状时采一帧，明显更省电"));
    pg.blocks.push_back(c2);

    Block b3;
    b3.kind = 0;
    b3.text = L"收起态轮换";
    pg.blocks.push_back(b3);

    Block c3;
    c3.kind = 1;
    c3.rows.push_back(rTog("island.compact_auto_cycle", L"自动轮播"));
    c3.rows.push_back(rStep("island.cycle_pet_s", L"表情持续时间",
                            L"点击数字可直接输入（1–3600 秒）", 1, 3600, 1, L"秒"));
    c3.rows.push_back(rStep("island.cycle_info_s", L"信息持续时间",
                            L"点击数字可直接输入（1–3600 秒）", 1, 3600, 1, L"秒"));
    c3.rows.push_back(rSeg("island.compact_default_view", L"默认展示内容",
                           {L"常驻信息", L"小形象", L"媒体"}, {L"clock", L"pet", L"music"}));
    c3.rows.push_back(rTog("island.always_show_pet", L"总是显示表情"));
    c3.rows.push_back(rTog("island.always_show_info", L"总是显示信息"));
    c3.rows.push_back(rTog("island.compact_notice_override", L"通知临时覆盖"));
    c3.rows.push_back(rSeg("island.compact_restore", L"临时覆盖结束后",
                           {L"恢复之前内容", L"回到默认内容"}, {L"previous", L"default"}));
    pg.blocks.push_back(c3);
    return pg;
}
Settings::Page Settings::makePosition() {
    Page pg;
    pg.title = L"位置";

    Block c0;
    c0.kind = 1;
    std::vector<std::wstring> labels, values;
    enumScreens(labels, values);
    Row r = rCmb("island.screen_name", L"显示屏", nullptr, labels, values, 270);
    c0.rows.push_back(r);
    c0.rows.push_back(rSeg("island.edge", L"停靠边",
                           {L"顶部", L"底部", L"左侧", L"右侧"}, {L"top", L"bottom", L"left", L"right"}));
    Row s;
    s.kind = KSliderEdge;
    s.key = "island.pos_frac";
    s.title = L"沿边位置";
    s.lo = 0;
    s.hi = 100;
    s.mult = 100;
    s.w = 180;
    s.tail = L"恢复居中";
    c0.rows.push_back(s);
    pg.blocks.push_back(c0);
    return pg;
}

Settings::Page Settings::makePerf() {
    Page pg;
    pg.title = L"性能";

    Block b0;
    b0.kind = 0;
    b0.text = L"性能页显示项目";
    pg.blocks.push_back(b0);

    const wchar_t* caps[4] = {L"CPU 一块", L"显卡 一块", L"网络与磁盘 一块", L"曲线"};
    const char* groups[4] = {"cpu", "gpu", "net", "all"};
    for (int g = 0; g < 4; ++g) {
        Block cap;
        cap.kind = 2;
        cap.text = caps[g];
        pg.blocks.push_back(cap);
        Block card;
        card.kind = 1;
        for (int i = 0; i < 9; ++i) {
            if (std::string(kPerf[i].group) != groups[g]) continue;
            card.rows.push_back(rTog(kPerf[i].key, kPerf[i].name));
        }
        pg.blocks.push_back(card);
    }

    Block bL;
    bL.kind = 0;
    bL.text = L"CPU 温度（可选组件）";
    pg.blocks.push_back(bL);
    Block cL;
    cL.kind = 1;
    {
        Row r;
        r.kind = KLhmRow;
        r.key = "lhm";
        r.title = L"LibreHardwareMonitor";
        r.sub = L"可选下载的免费开源硬件监控组件，用于读取 CPU 温度；启动时需要管理员权限";
        cL.rows.push_back(r);
    }
    pg.blocks.push_back(cL);
    return pg;
}

Settings::Page Settings::makeTrans() {
    Page pg;
    pg.title = L"翻译与代理";

    // ---- 实时字幕模型（本地）----
    Block bM;
    bM.kind = 0;
    bM.text = L"实时字幕模型（本地）";
    pg.blocks.push_back(bM);
    Block cM;
    cM.kind = 1;
    {
        Row r;
        r.kind = KModelRow;
        r.title = L"日语识别模型";
        r.sub = L"实时字幕靠这个离线模型识别日语，缺失时该功能无法启动";
        cM.rows.push_back(r);
    }
    pg.blocks.push_back(cM);

    // ---- AI 翻译（DeepSeek / OpenAI 兼容）----
    Block b0;
    b0.kind = 0;
    b0.text = L"AI 翻译（DeepSeek / OpenAI 兼容）";
    pg.blocks.push_back(b0);

    Block c0;
    c0.kind = 1;
    {
        Row key = rFld("translate.api_key", L"API Key", nullptr, 240);
        key.password = true;
        key.note = L"sk-...";
        c0.rows.push_back(key);
    }
    {
        Row u = rFld("translate.base_url", L"接口地址", nullptr, 240);
        u.note = L"https://api.deepseek.com";
        c0.rows.push_back(u);
    }
    {
        std::vector<std::wstring> models;
        js::Value* arr = cfg_->root.path("translate.models");
        if (arr && arr->type == js::Value::Type::Arr) {
            for (auto& v : arr->arr)
                if (v.type == js::Value::Type::Str) models.push_back(utf8toW(v.str));
        }
        std::wstring cur = getStr("translate.model", "");
        if (!cur.empty() && std::find(models.begin(), models.end(), cur) == models.end())
            models.insert(models.begin(), cur);
        std::vector<std::wstring> mvals = models;
        Row m = rCmb("translate.model", L"模型名称",
                     L"点「抓取」读取接口支持的模型，之后可直接下拉选择",
                     models.empty() ? std::vector<std::wstring>{L"deepseek-chat"} : models, mvals, 150);
        m.note = L"例：deepseek-chat";
        m.tail = L"抓取";
        m.tailAction = "fetch_models";
        c0.rows.push_back(m);
    }
    pg.blocks.push_back(c0);

    // ---- 实时字幕智能断句（翻译质量）----
    Block bSeg;
    bSeg.kind = 0;
    bSeg.text = L"实时字幕智能断句（翻译质量）";
    pg.blocks.push_back(bSeg);
    Block cSeg;
    cSeg.kind = 1;
    cSeg.rows.push_back(rTog("live.segment.enabled", L"句子级智能断句",
                             L"开启后把连续 ASR 文本按句末标点、接续词、日语谓语结尾与停顿时长合并成完整句再提交翻译，"
                             L"减少碎片与句子错位；关闭则回退旧行为（每段 VAD 直接作为一句翻译）。修改后需停止并重新开启实时字幕生效"));
    pg.blocks.push_back(cSeg);

    // ---- 实时字幕悬浮窗（置顶字幕）----
    if (cfg_) {
        auto ensure = [&](const char* k, js::Value v) {
            if (!cfg_->root.path(k)) cfg_->root.set(k, v);
        };
        ensure("live.overlay.enabled", js::Value::boolean(true));
        ensure("live.overlay.font_family", js::Value::string("Microsoft YaHei UI"));
        ensure("live.overlay.font_size", js::Value::number(30));
        ensure("live.overlay.fill_color", js::Value::string("#FFFFFF"));
        ensure("live.overlay.outline_color", js::Value::string("#000000"));
        ensure("live.overlay.outline_width", js::Value::number(3));
        ensure("live.overlay.show_jp", js::Value::boolean(true));
        ensure("live.overlay.smart_split", js::Value::boolean(true));
        ensure("live.overlay.click_through", js::Value::boolean(false));
        ensure("live.overlay.x", js::Value::number(-1));
        ensure("live.overlay.y", js::Value::number(-1));
    }
    Block bOv;
    bOv.kind = 0;
    bOv.text = L"实时字幕悬浮窗（置顶字幕）";
    pg.blocks.push_back(bOv);
    Block cOv;
    cOv.kind = 1;
    cOv.rows.push_back(rTog("live.overlay.enabled", L"翻译时置顶显示字幕",
                            L"开启后实时字幕翻译会额外以悬浮字幕挂在所有窗口最前面（含全屏视频）；关闭则只在灵动岛与翻译页显示"));
    cOv.rows.push_back(rFld("live.overlay.font_family", L"字体",
                            L"中文译文与日语原文共用此字体；日语原文自动缩小为 62%", 230));
    {
        Row sz = rSlide("live.overlay.font_size", L"字号",
                        L"中文译文字号（12–96 px）；调整时屏幕上会用示例字幕实时预览", 12, 96, 1);
        sz.fmt = 4;
        cOv.rows.push_back(sz);
    }
    {
        Row r;
        r.kind = KColorPickSingle;
        r.key = "live.overlay.fill_color";
        r.title = L"字内颜色";
        r.sub = L"文字内部的填充颜色";
        cOv.rows.push_back(r);
        Row r2;
        r2.kind = KColorPickSingle;
        r2.key = "live.overlay.outline_color";
        r2.title = L"字边框颜色";
        r2.sub = L"文字描边颜色，亮色或花哨画面上更容易看清";
        cOv.rows.push_back(r2);
    }
    cOv.rows.push_back(rStep("live.overlay.outline_width", L"边框粗细", L"0 = 不描边；一般 2–4 px 最清晰",
                             0, 16, 1, L"px"));
    cOv.rows.push_back(rTog("live.overlay.show_jp", L"同时显示日语原文", L"关闭后只显示中文译文"));
    cOv.rows.push_back(rTog("live.overlay.smart_split", L"字幕智能折行（排版）",
                            L"开启后按句末标点、逗号与日语语法边界断句/折行，长句均衡分行，不再从词中间硬切；关闭则按宽度逐字硬折。"));
    cOv.rows.push_back(rTog("live.overlay.click_through", L"锁定位置（鼠标穿透）",
                            L"开启后鼠标点击会穿过悬浮字幕，不再挡住下方视频操作；要关闭请回到这里。位置可直接拖动悬浮字幕调整并自动记住"));
    {
        Row btn;
        btn.kind = KBtns;
        btn.title = L"悬浮字幕位置";
        btn.sub = L"默认在屏幕底部居中；拖动后位置自动保存，也可在悬浮字幕上右键 →「重新居中」";
        btn.labels = {L"恢复默认位置（屏幕底部居中）"};
        btn.actions = {"ov_reset"};
        btn.primary = 0;
        cOv.rows.push_back(btn);
    }
    pg.blocks.push_back(cOv);

    // ---- Anki 生词同步 ----
    Block bA;
    bA.kind = 0;
    bA.text = L"Anki 生词同步";
    pg.blocks.push_back(bA);
    Block cA;
    cA.kind = 1;
    {
        Row r = rFld("learn.deck", L"牌组", L"生词进这个牌组；留空用 Default，不存在时自动创建", 180);
        r.note = L"留空 = Anki 的 Default 牌组";
        cA.rows.push_back(r);
    }
    {
        Row r = rFld("learn.ankiconnect_url", L"AnkiConnect 地址",
                     L"桌面 Anki 留空即可；手机 AnkiConnect Android 填电脑IP:8765", 200);
        r.note = L"留空 = 本机 127.0.0.1:8765";
        cA.rows.push_back(r);
    }
    cA.rows.push_back(rTog("learn.auto_sync", L"自动同步", L"加词后自动推送，需要 Anki 正在运行"));
    cA.rows.push_back(rTog("learn.screenshot", L"加入单词本时保存截图", L"截取播放器窗口（找不到则截光标所在屏），JPEG 质量 80"));
    {
        Row r = rFld("learn.player_title", L"播放器窗口标题", L"窗口标题包含该文本时只截取该窗口", 200);
        cA.rows.push_back(r);
    }
    {
        Row r = rFld("learn.source", L"单词本来源标记", L"记录到卡片的 source 字段", 160);
        cA.rows.push_back(r);
    }
    {
        Row r;
        r.kind = KAnkiStatus;
        r.title = L"连接与推送";
        r.sub = L"先把生词加进单词本，这里会显示待推送数量";
        cA.rows.push_back(r);
    }
    pg.blocks.push_back(cA);

    // ---- Clash Verge 代理 ----
    Block b1;
    b1.kind = 0;
    b1.text = L"Clash Verge 代理";
    pg.blocks.push_back(b1);
    Block c1;
    c1.kind = 1;
    {
        Row r = rFld("clash.config_dir", L"Clash 配置目录", nullptr, 240);
        r.note = L"%APPDATA%/...";
        c1.rows.push_back(r);
    }
    {
        Row r = rFld("clash.proxy_port", L"系统代理端口", nullptr, 100, true);
        r.note = L"7897";
        c1.rows.push_back(r);
    }
    {
        Row r = rFld("clash.app", L"Clash 程序路径", L"留空自动查找 Clash Verge", 260);
        c1.rows.push_back(r);
    }
    pg.blocks.push_back(c1);
    return pg;
}
Settings::Page Settings::makeAbout() {
    Page pg;
    pg.title = L"关于与更新";

    std::wstring ver = updater::appVersion();
    if (updStatus_.empty()) updStatus_ = L"当前版本：v" + ver;
    if (!cfg_->root.path("app.auto_check_update") && !cfg_->root.path("updates.auto_check")) {
        cfg_->root.set("app.auto_check_update", js::Value::boolean(true));
        cfg_->root.set("updates.auto_check", js::Value::boolean(true));
    }

    Block c0;
    c0.kind = 1;
    Row head;
    head.kind = KBtns;
    head.title = L"灵动moss (Wisland)";
    head.sub = L"https://github.com/Railsmon/wisland-moss";
    head.labels = {L"检查更新", L"打开 GitHub", L"卸载软件"};
    head.actions = std::vector<std::string>{"check_update", "github", "uninstall"};
    head.primary = 0;
    if (updState_ == 1) head.labels[0] = L"检查中...";
    else if (updState_ == 3) head.labels[0] = L"下载中...";
    c0.rows.push_back(head);
    c0.rows.push_back(rTog("updates.auto_check", L"启动时自动检测更新",
                           L"开启后每次启动自动在后台检查新版本并在灵动岛提醒"));
    Row verRow;
    verRow.kind = KNone;
    verRow.title = L"版本状态";
    verRow.note = updStatus_;
    c0.rows.push_back(verRow);
    pg.blocks.push_back(c0);

    if (updState_ == 3 || updState_ == 4 || updState_ == 5) {
        Block bar;
        bar.kind = 1;
        Row r;
        r.kind = KUpdateBar;
        bar.rows.push_back(r);
        pg.blocks.push_back(bar);
    }
    return pg;
}

std::wstring Settings::fmtBytes(double b, bool perSec) {
    const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB"};
    int i = 0;
    while (b >= 1024.0 && i < 3) {
        b /= 1024.0;
        ++i;
    }
    wchar_t buf[64]{};
    if (i == 0)
        swprintf(buf, 64, L"%.0f %s", b, units[i]);
    else
        swprintf(buf, 64, L"%.1f %s", b, units[i]);
    std::wstring s = buf;
    if (perSec) s += L"/s";
    return s;
}

void Settings::stopUpdateAnim() {
    if (hwnd_) KillTimer(hwnd_, 2);
}

void Settings::startUpdateCheck(bool silent) {
    if (updState_ == 1 || updState_ == 3) return;
    updState_ = 1;
    updAutoChecking_ = silent;
    updStatus_ = L"正在连接 GitHub 检查更新...";
    if (!silent) paint();
    HWND h = hwnd_;
    bool queued = taskPool_.submit([h]() {
        // 使用可取消 + 更短单请求超时的后台检测；退出时可在两次请求间快速结束
        auto r = updater::checkUpdateBackground();
        postOwnedMessage(h, WM_APP + 201, new updater::UpdateInfo(r));
    });
    if (!queued) {
        updState_ = 0;
        updStatus_ = L"后台任务繁忙，请稍后重试";
        if (!silent) paint();
    }
}

void Settings::startUpdateDownload() {
    if (updJob_ || updState_ == 3 || !updInfo_.ok || !updInfo_.has_update || updInfo_.asset_url.empty()) return;
    std::wstring dir = updater::userDownloadDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring name = updInfo_.asset_name.empty() ? (L"wisland-" + updInfo_.latest + L".exe") : updInfo_.asset_name;
    std::wstring dest = dir + L"\\" + name;
    updJob_.reset(new updater::Download());
    updJob_->start(updInfo_.asset_url, dest, updInfo_.asset_sha256, updInfo_.asset_size);
    updState_ = 3;
    updUnknown_ = updInfo_.asset_size <= 0;
    updDlName_ = name;
    updDlMeta_ = L"正在连接…";
    updV_.snap(0.0f);
    updTarget_ = 0.0f;
    updPhase_ = 0.0f;
    updCancelEnabled_ = true;
    updHidePending_ = false;
    updStatus_ = L"正在下载 " + name + L"（自动选线路，支持断点续传）…";
    updAnimMs_ = GetTickCount64();
    if (hwnd_) SetTimer(hwnd_, 2, 16, nullptr);
    paint();
}

void Settings::onUpdateProgressTick() {
    ULONGLONG nowMs = GetTickCount64();
    float dt = updAnimMs_ ? (float)((std::min)((ULONGLONG)50, nowMs - updAnimMs_)) / 1000.0f : 0.016f;
    updAnimMs_ = nowMs;
    if (updState_ == 3 && updJob_) {
        int res = updJob_->result.load();
        long long r = updJob_->received.load();
        long long tot = updJob_->total.load();
        double sp = updJob_->speed.load();
        if (res == 0) {
            if (tot > 0) {
                updUnknown_ = false;
                updTarget_ = (float)((std::min)(1.0, (double)r / (double)tot));
                int pct = (int)llround(updTarget_ * 100.0);
                updDlMeta_ = std::to_wstring(pct) + L"%   ·   " + fmtBytes(sp, true);
                updV_.to(updTarget_);
            } else {
                updUnknown_ = true;
                updDlMeta_ = fmtBytes(sp, true) + L"   ·   " + fmtBytes((double)r);
            }
        } else {
            updJob_->join();
            std::wstring path, err;
            {
                std::lock_guard<std::mutex> lk(updJob_->mx);
                path = updJob_->finalPath;
                err = updJob_->error;
            }
            updJob_.reset();
            if (res == 1) {
                updState_ = 4;
                updUnknown_ = false;
                updTarget_ = 1.0f;
                updV_.to(1.0f);
                updDlMeta_ = L"已完成   ·   校验通过";
                updCancelEnabled_ = false;
                updStatus_ = L"下载完成并通过校验：" + path;
                paint();
                // 完成态先停留一下再收起，让人看到 100% / 校验通过
                updHidePending_ = true;
                updHideMs_ = nowMs + 1100;
                // 提供安装入口（解压 / 确认后退出并交给独立进程覆盖安装）
                std::wstring lower = path;
                for (auto& c : lower) c = (wchar_t)towlower(c);
                bool isZip = lower.size() > 4 && lower.compare(lower.size() - 4, 4, L".zip") == 0;
                std::wstring installTarget = path;
                if (isZip) {
                    updStatus_ = L"正在解压更新包…";
                    paint();
                    std::wstring xe;
                    std::wstring folder = updater::extractZip(path, xe);
                    if (folder.empty()) {
                        updStatus_ = L"解压失败：" + xe;
                        updState_ = 5;
                        updDlMeta_ = L"解压失败";
                        paint();
                        return;
                    }
                    updStatus_ = L"已解压到 " + folder;
                    std::wstring inst = updater::findInstaller(folder);
                    if (!inst.empty()) {
                        installTarget = inst;
                    } else {
                        std::wstring root = updater::findAppRoot(folder);
                        if (root.empty()) {
                            updStatus_ = L"已解压到 " + folder + L"（未找到程序目录，可手动替换）";
                            paint();
                            ShellExecuteW(nullptr, L"open", L"explorer.exe", folder.c_str(), nullptr, SW_SHOWNORMAL);
                            return;
                        }
                        // 绿色包就地覆盖升级
                        int q = ui::messageBox(hwnd_,
                                            L"这个更新包是免安装的绿色包。\n\n接下来会先退出灵动moss，再用新版本文件覆盖当前安装目录"
                                            L"（config.json、data、models 全部保留），完成后自动重新打开。\n现在开始吗？",
                                            L"覆盖升级", MB_YESNO | MB_ICONQUESTION);
                        if (q != IDYES) {
                            updStatus_ = L"更新包已解压到：" + root;
                            paint();
                            return;
                        }
                        wchar_t selfPath[MAX_PATH]{};
                        GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
                        std::wstring self = selfPath;
                        size_t k = self.find_last_of(L'\\');
                        std::wstring destDir = k == std::wstring::npos ? L"." : self.substr(0, k);
                        if (!updater::launchApplyAfterExit(L"zip", root, destDir, self)) {
                            ui::messageBox(hwnd_,
                                        (L"没能启动升级进程，请手动把目录内容复制到：\n" + destDir).c_str(), L"无法覆盖升级",
                                        MB_ICONWARNING | MB_OK);
                            return;
                        }
                        updStatus_ = L"正在退出并覆盖升级…";
                        paint();
                        PostMessageW(hwnd_, WM_APP + 205, 0, 0);
                        return;
                    }
                }
                // 安装包：确认后退出，由独立进程运行安装器并在完成后重新打开
                {
                    int q = ui::messageBox(hwnd_,
                                        L"更新包已下载并通过校验。\n\n接下来会先退出灵动moss，再启动安装程序；"
                                        L"安装完成后自动重新打开。\n现在开始吗？",
                                        L"安装更新", MB_YESNO | MB_ICONQUESTION);
                    if (q != IDYES) {
                        updStatus_ = L"更新包已保存：" + installTarget;
                        paint();
                        return;
                    }
                    wchar_t selfPath[MAX_PATH]{};
                    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
                    std::wstring self = selfPath;
                    size_t k = self.find_last_of(L'\\');
                    std::wstring destDir = k == std::wstring::npos ? L"." : self.substr(0, k);
                    if (!updater::launchApplyAfterExit(L"exe", installTarget, destDir, self)) {
                        ui::messageBox(hwnd_,
                                    (L"没能启动安装程序，请手动打开：\n" + installTarget).c_str(), L"无法启动安装",
                                    MB_ICONWARNING | MB_OK);
                        return;
                    }
                    updStatus_ = L"正在退出并安装…";
                    paint();
                    PostMessageW(hwnd_, WM_APP + 205, 0, 0);
                }
            } else {
                bool cancelled = res == 2;
                updState_ = 5;
                updUnknown_ = false;
                updCancelEnabled_ = false;
                updDlMeta_ = cancelled ? L"已取消" : L"下载失败";
                updStatus_ = cancelled ? L"已取消下载（已下载部分保留，下次继续）" : (L"下载失败：" + err);
                updHidePending_ = true;
                updHideMs_ = nowMs + 1100;
                paint();
            }
        }
    } else {
        // 完成 / 失败态：继续推进进度条弹簧，到点后收起进度卡片
        if (updHidePending_ && nowMs >= updHideMs_) {
            updHidePending_ = false;
            if (updState_ == 4 || updState_ == 5) {
                updState_ = 0;
                updDlName_.clear();
                updDlMeta_.clear();
                paint();
            }
        }
    }
    if (updState_ == 3) {
        if (updUnknown_) updPhase_ = std::fmod(updPhase_ + dt * 0.55f, 1.0f);
    }
    updV_.step(dt);
    bool animating = updState_ == 3 || !updV_.rest() ||
                     (updState_ == 4 && updV_.x < 0.999f) ||
                     (updHidePending_ && updState_ != 3);
    if (animating) {
        if (updState_ == 3 || updState_ == 4) paint();
        else if (updHidePending_ && nowMs % 250 < 20) paint();
    } else if (updState_ != 3 && updHidePending_) {
        // keep timer until hide fires
    }
    if (!animating && !updHidePending_ && !(updState_ == 3)) stopUpdateAnim();
}

void Settings::drawUpdateBar(float x, float y, float w, float& outH) {
    // 对齐原版 _DownloadBar + dl_card：卡片内边距 16/10/14/10，右侧取消按钮与进度条同一行（间距 14）
    const float MTOP = 10.f, MBOT = 10.f, ML = 16.f, MR = 14.f;
    const float barH = 46.f;
    outH = barH + MTOP + MBOT;
    float ix = x + ML;
    float iy = y + MTOP;
    bool showCancel = (updState_ == 3 && updCancelEnabled_);
    std::wstring cancelLabel = L"取消下载";
    float btnW = gfx_.textWidth(cancelLabel, 12.0f, 500) + 28.f;
    float reserved = showCancel ? (btnW + 14.f) : 0.f;
    float bw = w - ML - MR - reserved;
    if (bw < 60.f) bw = 60.f;

    // 顶部一行：文件名（左）+ 百分比/速度（右）
    std::wstring meta = updDlMeta_;
    float mwd = gfx_.textWidth(meta, 11.5f, 500) + 4;
    Color mc = updState_ == 4 ? rgba(0x22C55E, 1.0f) : (updState_ == 5 ? pal_.text3 : pal_.text2);
    gfx_.text(meta, ix + bw - mwd - 1, iy, mwd, 18.f, 11.5f, 500, mc, 2, 1);

    float nwid = (std::max)(24.0f, bw - mwd - 14.f);
    std::wstring name = updDlName_.empty() ? L"更新包" : updDlName_;
    gfx_.text(elide(name, nwid, 12.5f, 600), ix, iy, nwid, 18.f, 12.5f, 600, pal_.text1, 0, 1);

    // 轨道 + 填充
    float bh = 6.f;
    float trY = iy + barH - bh - 6.f;
    float rad = bh * 0.5f;
    gfx_.fillRounded(ix, trY, bw, bh, rad, pal_.segBg);
    Color accent = updState_ == 4 ? rgba(0x22C55E, 1.0f) : pal_.accent;
    // 对齐原版：内容裁剪在圆角轨道路径内，填充本身是直边矩形；轨道宽度不足时只裁两端。
    gfx_.pushRoundedClip(ix, trY, bw, bh, rad);
    if (updUnknown_ && updState_ == 3) {
        // 不确定态：30% 宽的亮条往返扫动，两端淡出（alpha 0→235→0，横向渐变）
        float seg = bw * 0.30f;
        float span = bw + seg;
        float bx = updPhase_ * span - seg;
        Color c0{accent.r, accent.g, accent.b, 0.0f};
        Color c1{accent.r, accent.g, accent.b, 235.0f / 255.0f};
        gfx_.fillRectHGrad3(ix + bx, trY, seg, bh, ix + bx, ix + bx + seg, c0, 0.5f, c1, c0);
    } else {
        float v = (updV_.x < 0.0f) ? 0.0f : (updV_.x > 1.0f ? 1.0f : updV_.x);
        if (updState_ == 4) v = 1.0f;
        if (v > 0.0005f) {
            float fw = (std::max)(bh, bw * v);
            // 原版：accent → mix(accent, #fff, 0.22) 横向渐变，且渐变坐标覆盖整条轨道宽度
            Color c1{accent.r + (1.0f - accent.r) * 0.22f, accent.g + (1.0f - accent.g) * 0.22f,
                     accent.b + (1.0f - accent.b) * 0.22f, accent.a};
            gfx_.fillRectHGrad(ix, trY, fw, bh, ix, ix + bw, accent, c1);
            if (updState_ == 3 && v < 0.999f) {
                float hx = (std::max)(0.0f, fw - 14.f);
                gfx_.fillRect(ix + hx, trY, (std::min)(14.f, fw), bh, Color{1.0f, 1.0f, 1.0f, 38.0f / 255.0f});
            }
        }
    }
    gfx_.popRoundedClip();
    if (updState_ == 3 && !updUnknown_) {
        // 轨道内顶部 1px 淡描边（原版细节）
        gfx_.fillRect(ix + rad, trY + 0.5f, (std::max)(0.0f, bw - rad * 2), 1.0f, Color{1.0f, 1.0f, 1.0f, 26.0f / 255.0f});
    }

    if (showCancel) {
        int id = addAct(KBtns, "cancel_download", 0, 0, 0, 1);
        float bx = x + w - MR - btnW;
        float by = y + (outH - 30.f) * 0.5f;
        drawButton(bx, by, btnW, 30.f, cancelLabel, false, id);
    }
}

Settings::Page Settings::makeInfo() {
    Page pg;
    pg.title = L"天气与股票";

    Block b0;
    b0.kind = 0;
    b0.text = L"天气";
    pg.blocks.push_back(b0);

    Block c0;
    c0.kind = 1;
    {
        Row city = rFld("weather.city", L"默认城市", nullptr, 160);
        city.note = L"上海";
        c0.rows.push_back(city);
    }
    {
        Row owm = rFld("weather.api_key", L"OpenWeather Key", nullptr, 220);
        owm.password = true;
        owm.note = L"留空使用免费 Open-Meteo";
        c0.rows.push_back(owm);
    }
    {
        Row r = rFld("weather.units", L"OpenWeather 单位", L"metric=摄氏 / imperial=华氏 / standard=开尔文", 110);
        r.note = L"metric";
        c0.rows.push_back(r);
    }
    {
        Row r = rFld("weather.lang", L"OpenWeather 语言", L"如 zh_cn、en", 110);
        r.note = L"zh_cn";
        c0.rows.push_back(r);
    }
    c0.rows.push_back(rStep("weather.interval_min", L"天气刷新间隔", nullptr, 5, 120, 5, L"分钟"));
    pg.blocks.push_back(c0);

    Block b1;
    b1.kind = 0;
    b1.text = L"自选股";
    pg.blocks.push_back(b1);

    Block c1;
    c1.kind = 1;
    c1.rows.push_back(rTog("stocks.alert_enabled", L"自选股票提醒"));
    c1.rows.push_back(rStep("stocks.interval", L"交易时段行情间隔", nullptr, 2, 60, 1, L"秒"));
    c1.rows.push_back(rStep("stocks.pct_alert", L"涨跌幅提醒步长", nullptr, 1, 20, 1, L"%"));
    pg.blocks.push_back(c1);
    return pg;
}

Settings::Page Settings::makeTodo() {
    Page pg;
    pg.title = L"待办与日程";

    Block b0;
    b0.kind = 0;
    b0.text = L"待办事项";
    pg.blocks.push_back(b0);

    Block c0;
    c0.kind = 1;
    Row openTodo;
    openTodo.kind = KBtns;
    openTodo.title = L"打开待办";
    openTodo.labels = {L"打开待办页"};
    openTodo.actions = {"open_todo"};
    c0.rows.push_back(openTodo);
    c0.rows.push_back(rTog("todo.reminder", L"到期提醒"));
    c0.rows.push_back(rStep("todo.lead_min", L"提前提醒", nullptr, 1, 120, 5, L"分钟"));
    pg.blocks.push_back(c0);

    Block b1;
    b1.kind = 0;
    b1.text = L"日程";
    pg.blocks.push_back(b1);

    Block c1;
    c1.kind = 1;
    Row openSch;
    openSch.kind = KBtns;
    openSch.title = L"打开日程";
    openSch.labels = {L"打开日程页"};
    openSch.actions = {"open_schedule"};
    c1.rows.push_back(openSch);
    c1.rows.push_back(rTog("schedule.reminder", L"日程提醒"));
    c1.rows.push_back(rStep("schedule.lead_min", L"提前提醒", nullptr, 1, 120, 5, L"分钟"));
    pg.blocks.push_back(c1);
    return pg;
}

Settings::Page Settings::makePages() {
    Page pg;
    pg.title = L"页面管理";

    Block lbl;
    lbl.kind = 0;
    lbl.text = L"岛上显示";
    pg.blocks.push_back(lbl);

    Block banner;
    banner.kind = 4;
    pg.blocks.push_back(banner);

    lbl.text = L"收起态常驻组件";
    pg.blocks.push_back(lbl);

    Block card;
    card.kind = 1;
    card.rows.push_back(rTog("island.show_time", L"时间"));
    card.rows.push_back(rTog("island.show_weather", L"天气"));
    card.rows.push_back(rTog("island.show_wireless", L"无线设备电量"));
    card.rows.push_back(rTog("island.show_pc_battery", L"电脑电量"));
    card.rows.push_back(rTog("island.show_pomodoro", L"番茄钟计时"));
    card.rows.push_back(rTog("island.show_perf", L"性能"));
    pg.blocks.push_back(card);

    lbl.kind = 0;
    lbl.text = L"展开导航页面";
    pg.blocks.push_back(lbl);

    Block tip;
    tip.kind = 5;
    tip.text = L"排序（也可以直接右键岛上导航栏 → 调整栏位顺序，拖放调换）";
    pg.blocks.push_back(tip);

    Block order;
    order.kind = 1;
    for (auto& key : pageOrder()) {
        if (key == "home") continue;
        order.rows.push_back(rPage(key.c_str(), pageTitle(key)));
    }
    pg.blocks.push_back(order);
    return pg;
}

Settings::Page Settings::makeFocus() {
    Page pg;
    pg.title = L"专注与健康";

    Block b0;
    b0.kind = 0;
    b0.text = L"番茄钟";
    pg.blocks.push_back(b0);

    Block c0;
    c0.kind = 1;
    {
        Row r;
        r.kind = KBtns;
        r.title = L"专注模式";
        r.labels = {L"打开专注页"};
        r.actions = {"open_focus"};
        c0.rows.push_back(r);
    }
    c0.rows.push_back(rStep("focus.focus_min", L"专注时长", nullptr, 5, 180, 5, L"分钟"));
    c0.rows.push_back(rStep("focus.break_min", L"休息时长", nullptr, 1, 60, 1, L"分钟"));
    c0.rows.push_back(rTog("focus.sound", L"阶段结束提示音"));
    c0.rows.push_back(rTog("focus.dnd", L"专注期间自动免打扰"));
    c0.rows.push_back(rTog("focus.link_todo", L"待办与专注联动"));
    pg.blocks.push_back(c0);

    Block b1;
    b1.kind = 0;
    b1.text = L"时长预设（最多 6 组）";
    pg.blocks.push_back(b1);
    Block preset;
    preset.kind = 9;
    pg.blocks.push_back(preset);

    Block b2;
    b2.kind = 0;
    b2.text = L"健康提醒";
    pg.blocks.push_back(b2);

    Block c2;
    c2.kind = 1;
    c2.rows.push_back(rTog("health.water_enabled", L"喝水提醒"));
    c2.rows.push_back(rStep("health.water_interval_min", L"提醒间隔", nullptr, 10, 180, 5, L"分钟"));
    c2.rows.push_back(rStep("health.water_cup_ml", L"每次记录", nullptr, 50, 1000, 50, L"ml"));
    c2.rows.push_back(rStep("health.water_goal_ml", L"每日目标", nullptr, 500, 5000, 250, L"ml"));
    c2.rows.push_back(rTog("health.sit_enabled", L"久坐提醒"));
    c2.rows.push_back(rStep("health.sit_interval_min", L"久坐时长", nullptr, 15, 180, 5, L"分钟"));
    c2.rows.push_back(rStepPair("health.start_hour", "health.end_hour", L"提醒时段", nullptr, 0, 23, 1,
                                L"时", 0, 23, 1, L"时"));
    c2.rows.push_back(rTog("health.lunch_quiet", L"午休不提醒"));
    c2.rows.push_back(rFldPair("health.lunch_start", "health.lunch_end", L"午休时间", 80));
    pg.blocks.push_back(c2);
    return pg;
}
Settings::Page Settings::makeWireless() {
    Page pg;
    pg.title = L"无线设备";

    Block lbl;
    lbl.kind = 0;
    lbl.text = L"当前设备";
    pg.blocks.push_back(lbl);

    Block card;
    card.kind = 11;  // 扫描行 + 动态设备电量列表（对齐原版 _build_wireless）
    pg.blocks.push_back(card);

    lbl.text = L"电量提醒与轮询";
    pg.blocks.push_back(lbl);

    Block card2;
    card2.kind = 1;
    card2.rows.push_back(rTog("wireless.low_alert", L"低电量弹窗提醒"));
    card2.rows.push_back(rStep("wireless.low_pct", L"低电量阈值", nullptr, 5, 50, 5, L"%"));
    card2.rows.push_back(rStep("wireless.interval_s", L"检测间隔", nullptr, 5, 120, 5, L"秒"));
    pg.blocks.push_back(card2);
    return pg;
}


static std::wstring fmtUnixHms(double sec) {
    if (sec <= 0.0) return L"—";
    time_t t = (time_t)sec;
    struct tm tmv {};
    localtime_s(&tmv, &t);
    wchar_t buf[32];
    swprintf(buf, 32, L"%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return buf;
}

Settings::Page Settings::makeCamera() {
    Page pg;
    pg.title = L"摄像头提醒";

    Block lbl;
    lbl.kind = 0;
    lbl.text = L"摄像头使用提醒";
    pg.blocks.push_back(lbl);

    Block card;
    card.kind = 1;
    card.rows.push_back(rTog("camera.enabled", L"摄像头使用提醒总开关"));
    card.rows.push_back(rTog("camera.show_in_compact", L"收起态显示摄像头活动",
                             L"使用期间持续显示标识，直到确认摄像头停止使用"));
    card.rows.push_back(rTog("camera.notify_on_start", L"开始使用时弹出通知"));
    pg.blocks.push_back(card);

    lbl.text = L"检测状态（与提醒开关分离）";
    pg.blocks.push_back(lbl);

    Block st;
    st.kind = 12;  // 状态卡：当前状态 / 最近检测 / 检测方式说明 / 立即检测（对齐原版 _build_camera）
    pg.blocks.push_back(st);
    Block tip;
    tip.kind = 5;
    tip.text = L"隐私说明：提醒只基于系统摄像头活动状态做本地展示；关闭总开关不会停止检测状态更新。";
    pg.blocks.push_back(tip);
    return pg;
}

Settings::Page Settings::makeMedia() {
    Page pg;
    pg.title = L"媒体与通知";

    Block lbl;
    lbl.kind = 0;
    lbl.text = L"媒体与歌词";
    pg.blocks.push_back(lbl);

    Block card;
    card.kind = 1;
    card.rows.push_back(rTog("media.auto_show", L"播放时自动切到音乐视图"));
    card.rows.push_back(rTog("media.lyrics", L"收起态显示滚动歌词"));
    card.rows.push_back(rSeg("media.lyrics_mode", L"歌词显示模式",
                             {L"仅原文", L"原文 + 翻译", L"仅翻译"}, {L"orig", L"both", L"trans"}));
    card.rows.push_back(rStep("media.lyrics_offset_ms", L"歌词微调",
                              L"数值越大歌词越早显示",
                              -2000, 2000, 50, L"ms"));
    pg.blocks.push_back(card);

    auto pathRow = [](const char* key, const wchar_t* title, const wchar_t* placeholder) {
        Row r;
        r.kind = KFieldBtns;
        r.key = key;
        r.title = title;
        r.w = 220.f;
        r.note = placeholder;
        return r;
    };

    lbl.text = L"消息与邮件快捷打开路径";
    pg.blocks.push_back(lbl);

    Block card2;
    card2.kind = 1;
    card2.rows.push_back(pathRow("notify.open.qq", L"QQ 程序路径", L"C:/.../QQ.exe"));
    card2.rows.push_back(pathRow("notify.open.wechat", L"微信程序路径", L"C:/.../Weixin.exe"));
    card2.rows.push_back(pathRow("notify.open.mail", L"邮件客户端路径", L"C:/.../thunderbird.exe"));
    card2.rows.push_back(rStep("mail.interval_s", L"IMAP 邮件检查间隔", nullptr, 30, 600, 30, L"秒"));
    pg.blocks.push_back(card2);

    lbl.text = L"通知反馈与免打扰";
    pg.blocks.push_back(lbl);

    Block cardN;
    cardN.kind = 1;
    cardN.rows.push_back(rTog("notify.dnd", L"免打扰",
                              L"开启后仅记录历史和角标，不弹窗、不闪任务栏；点击通知仍可打开应用"));
    {
        Row r = rFldPair("notify.dnd_start", "notify.dnd_end", L"定时免打扰", 76.f);
        r.sub = L"支持跨午夜（如 23:00 至 07:00）";
        cardN.rows.push_back(r);
    }
    cardN.rows.push_back(rTog("notify.merge", L"自动合并同来源通知",
                              L"同一应用同一事件在时间窗内合并计数，不同应用不会误合并"));
    cardN.rows.push_back(rTog("notify.mute.qq", L"QQ 通知静音",
                              L"仍可在灵动岛历史里查看，但不会弹出提醒"));
    cardN.rows.push_back(rTog("notify.mute.wechat", L"微信通知静音"));
    cardN.rows.push_back(rTog("notify.mute.mail", L"邮件通知静音"));
    {
        Row r;
        r.kind = KBtns;
        r.title = L"通知历史";
        r.sub = L"可一键清空已聚合的通知记录与计数";
        r.labels = {L"清理通知历史"};
        r.actions = {"notify_clear_hist"};
        cardN.rows.push_back(r);
    }
    pg.blocks.push_back(cardN);

    lbl.text = L"邮箱验证码";
    pg.blocks.push_back(lbl);

    Block card3;
    card3.kind = 1;
    card3.rows.push_back(rTog("mail.auto_copy_code", L"自动复制验证码",
                              L"开启：识别后自动复制到剪贴板；关闭：只提示不复制，点击灵动岛验证码提示或消息页里的验证码手动复制"));
    pg.blocks.push_back(card3);
    return pg;
}
// ======================= AnkiConnect（设置页 Anki 生词同步） =======================
namespace {
std::string wtoUtf8Local(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
}  // namespace

std::wstring Settings::ankiRequest(const std::wstring& rawUrl, const std::string& action,
                                   const std::string& params, std::wstring* err) {
    auto fail = [&](const wchar_t* msg) {
        if (err) *err = msg;
        return std::wstring();
    };
    std::wstring url = rawUrl;
    if (url.empty()) url = L"http://127.0.0.1:8765";
    if (url.find(L"://") == std::wstring::npos) url = L"http://" + url;
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return fail(L"地址格式无效");
    bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    std::wstring fullPath = path;
    if (fullPath.empty()) fullPath = L"/";
    HINTERNET ses = WinHttpOpen(L"WislandCpp/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return fail(L"无法初始化网络");
    WinHttpSetTimeouts(ses, 2000, 2000, 2500, 2500);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!con) {
        WinHttpCloseHandle(ses);
        return fail(L"无法连接");
    }
    HINTERNET req = WinHttpOpenRequest(con, L"POST", fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        return fail(L"无法创建请求");
    }
    std::string body = "{\"action\":\"" + action + "\",\"version\":6,\"params\":" +
                       (params.empty() ? std::string("{}") : params) + "}";
    LPCWSTR hdr = L"Content-Type: application/json\r\n";
    std::wstring result;
    if (!WinHttpSendRequest(req, hdr, (DWORD)-1L, (LPVOID)body.data(), (DWORD)body.size(),
                            (DWORD)body.size(), 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        DWORD e = GetLastError();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        if (err) *err = e == ERROR_WINHTTP_TIMEOUT ? L"连接超时" : L"AnkiConnect 未响应";
        return std::wstring();
    }
    std::string resp;
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
        std::string buf(avail, '\0');
        DWORD got = 0;
        if (!WinHttpReadData(req, buf.data(), avail, &got) || got == 0) break;
        buf.resize(got);
        resp += buf;
        if (resp.size() > 4 * 1024 * 1024) break;
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    std::string perr;
    js::Value v = js::Value::parse(resp, &perr);
    if (v.type != js::Value::Type::Obj) return fail(L"返回内容无法解析（请确认 AnkiConnect 已安装并允许本机访问）");
    const js::Value* ev = v.find("error");
    if (ev && ev->type == js::Value::Type::Str && !ev->str.empty()) {
        if (err) *err = utf8toW(ev->str);
        return std::wstring();
    }
    const js::Value* rv = v.find("result");
    if (!rv) return L"";
    return utf8toW(rv->type == js::Value::Type::Str ? rv->str : rv->dump(0));
}

void Settings::testAnkiConnection() {
    std::wstring url = getStr("learn.ankiconnect_url", "");
    std::wstring want = getStr("learn.deck", "");
    if (want.empty()) want = L"Default";
    if (ankiTesting_) return;
    ankiTesting_ = true;
    {
        std::lock_guard<std::mutex> lk(ankiTestShared_->mx);
        ankiTestShared_->done = false;
    }
    ankiStatus_ = L"连接中…";
    ankiStatusKind_ = 2;
    paint();
    auto shared = ankiTestShared_;
    bool queued = taskPool_.submit([shared, url, want]() {
        std::wstring res;
        int kind = 1;
        std::wstring err;
        std::wstring ver = ankiRequest(url, "version", "{}", &err);
        if (!err.empty()) {
            if (err.size() > 52) err = err.substr(0, 52);
            res = L"未连接：" + err;
            kind = 3;
        } else {
            int decks = 0;
            bool has = false;
            std::wstring err2;
            std::wstring decksS = ankiRequest(url, "deckNames", "{}", &err2);
            if (!err2.empty()) {
                if (err2.size() > 52) err2 = err2.substr(0, 52);
                res = L"未连接：" + err2;
                kind = 3;
            } else {
                std::string pe;
                js::Value dv = js::Value::parse(wtoUtf8(decksS), &pe);
                if (dv.type == js::Value::Type::Arr) {
                    decks = (int)dv.arr.size();
                    for (const auto& it : dv.arr)
                        if (it.type == js::Value::Type::Str && utf8toW(it.str) == want) has = true;
                }
                res = L"Anki 已连接 · v" + ver + L" · " + std::to_wstring(decks) + L" 个牌组";
                if (!has) res += L"（「" + want + L"」尚未创建，推送时自动建）";
                kind = 1;
            }
        }
        std::lock_guard<std::mutex> lk(shared->mx);
        shared->result = res;
        shared->kind = kind;
        shared->done = true;
    });
    if (!queued) {
        std::lock_guard<std::mutex> lk(shared->mx);
        shared->done = true;
        shared->result = L"未连接：后台任务繁忙，请稍后重试";
        shared->kind = 3;
    }
}

// ======================= 翻译接口模型列表抓取（对齐 services/translate.list_models） =======================
struct FetchModelsResult {
    bool ok = false;
    std::vector<std::wstring> names;
    std::wstring error;
};

static FetchModelsResult fetchModelsHttp(const std::wstring& key, const std::wstring& rawBase) {
    FetchModelsResult out;
    std::wstring base = rawBase.empty() ? L"https://api.deepseek.com" : rawBase;
    while (!base.empty() && (base.back() == L'/' || base.back() == L' ')) base.pop_back();
    if (base.rfind(L"http://", 0) != 0 && base.rfind(L"https://", 0) != 0) base = L"https://" + base;
    // M-01：抓取模型列表会携带 API Key，只允许 HTTPS；本机回环 http 可用但不带 Key
    urlpolicy::Kind uk = urlpolicy::classifyW(base);
    if (uk == urlpolicy::Kind::Insecure || uk == urlpolicy::Kind::Invalid) {
        out.error = L"接口地址必须使用 HTTPS（明文 HTTP 会泄露 API Key）";
        return out;
    }
    bool sendAuth = urlpolicy::maySendCredentials(uk);
    std::wstring url = base + L"/models";
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) {
        out.error = L"接口地址格式无效";
        return out;
    }
    bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET ses = WinHttpOpen(L"WislandCpp/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        out.error = L"网络初始化失败";
        return out;
    }
    WinHttpSetTimeouts(ses, 3500, 3500, 5000, 5000);
    HINTERNET con = WinHttpConnect(ses, std::wstring(uc.lpszHostName, uc.dwHostNameLength).c_str(), uc.nPort, 0);
    if (!con) {
        WinHttpCloseHandle(ses);
        out.error = L"无法连接到接口";
        return out;
    }
    std::wstring reqPath(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (reqPath.empty()) reqPath = L"/";
    HINTERNET req = WinHttpOpenRequest(con, L"GET", reqPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        out.error = L"无法创建请求";
        return out;
    }
    std::wstring hdr = sendAuth ? (L"Authorization: Bearer " + key + L"\r\nAccept: application/json\r\n")
                                : std::wstring(L"Accept: application/json\r\n");
    std::string resp;
    DWORD status = 0;
    bool ok = WinHttpSendRequest(req, hdr.c_str(), (DWORD)hdr.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        DWORD sl = sizeof(status), stype = 0;
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                 &status, &sl, WINHTTP_NO_HEADER_INDEX))
            status = 0;
        DWORD avail = 0;
        std::vector<char> buf(8192);
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
            if (avail > buf.size()) buf.resize(avail);
            DWORD got = 0;
            if (!WinHttpReadData(req, buf.data(), avail, &got) || got == 0) break;
            resp.append(buf.data(), got);
            if (resp.size() > 8 * 1024 * 1024) break;
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    if (!ok) {
        out.error = L"无法连接到接口";
        return out;
    }
    if (status != 200) {
        out.error = L"HTTP " + std::to_wstring(status);
        return out;
    }
    std::string pe;
    js::Value v = js::Value::parse(resp, &pe);
    if (v.type != js::Value::Type::Obj) {
        out.error = L"返回内容无法解析";
        return out;
    }
    const js::Value* data = v.find("data");
    if (data && data->type == js::Value::Type::Arr) {
        for (const auto& it : data->arr) {
            if (it.type != js::Value::Type::Obj) continue;
            const js::Value* id = it.find("id");
            if (id && id->type == js::Value::Type::Str && !id->str.empty()) out.names.push_back(utf8toW(id->str));
        }
    }
    std::sort(out.names.begin(), out.names.end());
    out.names.erase(std::unique(out.names.begin(), out.names.end()), out.names.end());
    out.ok = true;
    return out;
}

// ======================= Dock 布局导出 / 导入 / 恢复默认 =======================
void Settings::dockLayoutAction(const std::string& action) {
    if (!cfg_) return;
    static const char* kFields[] = {"edge", "offset", "edge_margin", "bg_style", "bg_opacity",
                                    "corner_radius", "show_border", "icon_size", "icon_gap",
                                    "zoom_scale", "show_reflection", "hover_label", "show_running_dot",
                                    "items", "auto_hide", "z_mode", "show_apps"};
    auto expandPath = [](std::wstring p) {
        size_t a = p.find_first_not_of(L" \t\r\n"), b = p.find_last_not_of(L" \t\r\n");
        p = a == std::wstring::npos ? L"" : p.substr(a, b - a + 1);
        if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
        wchar_t buf[MAX_PATH * 2]{};
        DWORD n = ExpandEnvironmentStringsW(p.c_str(), buf, MAX_PATH * 2);
        if (n > 0 && n <= MAX_PATH * 2) p = buf;
        for (auto& ch : p) if (ch == L'/') ch = L'\\';
        return p;
    };
    auto normPath = [&](const std::wstring& p) {
        std::wstring s = expandPath(p);
        for (auto& ch : s) ch = (wchar_t)towlower(ch);
        return s;
    };
    auto baseName = [](const std::wstring& p) {
        size_t pos = p.find_last_of(L"\\/");
        return pos == std::wstring::npos ? p : p.substr(pos + 1);
    };

    if (action == "dock_export") {
        bool includePaths = ui::messageBox(
            hwnd_,
            L"是否在布局文件中包含本地应用的绝对路径？\n\n否（推荐）：不含路径，适合分享给其他电脑；\n是：仅用于自己备份，会包含本机路径。",
            L"导出 Dock 布局", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
        wchar_t file[MAX_PATH * 2]{};
        wchar_t prof[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) {
            swprintf(file, MAX_PATH * 2, L"%s\\wisland-dock-layout.json", prof);
        } else {
            wcscpy_s(file, L"wisland-dock-layout.json");
        }
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd_;
        ofn.lpstrFilter = L"Dock 布局 (*.json)\0*.json\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH * 2;
        ofn.lpstrDefExt = L"json";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetSaveFileNameW(&ofn)) return;
        js::Value dockOut;
        dockOut.type = js::Value::Type::Obj;
        const js::Value* dock = cfg_->root.find("dock");
        if (dock && dock->type == js::Value::Type::Obj) {
            for (const char* k : kFields)
                if (const js::Value* v = dock->find(k)) dockOut.obj.push_back({k, *v});
        }
        js::Value larr;
        larr.type = js::Value::Type::Arr;
        if (const js::Value* ln = cfg_->root.find("launcher"); ln && ln->type == js::Value::Type::Arr) {
            for (const auto& it : ln->arr) {
                if (it.type != js::Value::Type::Obj) continue;
                std::wstring path = utf8toW(it.strOr("path", ""));
                std::wstring name = utf8toW(it.strOr("name", ""));
                if (name.empty()) name = baseName(path);
                std::string kind = it.strOr("kind", "");
                if (kind.empty()) {
                    DWORD attr = GetFileAttributesW(expandPath(path).c_str());
                    kind = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? "folder" : "app";
                }
                js::Value row;
                row.type = js::Value::Type::Obj;
                row.obj.push_back({"name", js::Value::string(wtoUtf8(name))});
                row.obj.push_back({"kind", js::Value::string(kind)});
                if (includePaths) {
                    row.obj.push_back({"path", js::Value::string(wtoUtf8(path))});
                    if (const js::Value* iv = it.find("icon"); iv && iv->type == js::Value::Type::Str && !iv->str.empty())
                        row.obj.push_back({"icon", *iv});
                    if (const js::Value* av = it.find("args")) row.obj.push_back({"args", *av});
                }
                larr.arr.push_back(std::move(row));
            }
        }
        dockOut.obj.push_back({"launcher_order", larr});
        js::Value out;
        out.type = js::Value::Type::Obj;
        out.obj.push_back({"schema", js::Value::string("wisland-dock-layout")});
        out.obj.push_back({"version", js::Value::number(1)});
        out.obj.push_back({"include_paths", js::Value::boolean(includePaths)});
        out.obj.push_back({"dock", dockOut});
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        if (!f) {
            ui::messageBox(hwnd_, L"无法写入目标文件。", L"导出失败", MB_OK | MB_ICONWARNING);
            return;
        }
        f << out.dump(2);
        f.close();
        std::wstring msg = L"Dock 布局已导出至：\n" + std::wstring(file);
        ui::messageBox(hwnd_, msg.c_str(), L"导出成功", MB_OK | MB_ICONINFORMATION);
        return;
    }

    if (action == "dock_restore") {
        const js::Value* bak = cfg_->root.find("dock.layout_backup");
        const js::Value* bd = bak && bak->type == js::Value::Type::Obj ? bak->find("dock") : nullptr;
        if (!bd || bd->type != js::Value::Type::Obj) {
            ui::messageBox(hwnd_, L"还没有可恢复的布局备份", L"恢复布局", MB_OK | MB_ICONINFORMATION);
            return;
        }
        bool anyDock = false;
        for (const char* k : kFields)
            if (const js::Value* v = bd->find(k); v && v->type != js::Value::Type::Null) {
                cfg_->root.set(std::string("dock.") + k, *v);
                anyDock = true;
            }
        if (!anyDock) {
            ui::messageBox(hwnd_, L"还没有可恢复的布局备份", L"恢复布局", MB_OK | MB_ICONINFORMATION);
            return;
        }
        if (const js::Value* bl = bak->find("launcher"); bl && bl->type == js::Value::Type::Arr)
            cfg_->root.set("launcher", *bl);
        cfg_->save();
        reloadValues();
        if (onChange_) onChange_();
        ui::messageBox(hwnd_, L"已恢复导入前的布局", L"已恢复", MB_OK | MB_ICONINFORMATION);
        return;
    }

    if (action == "dock_import") {
        wchar_t file[MAX_PATH * 2]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd_;
        ofn.lpstrFilter = L"Dock 布局 (*.json)\0*.json\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH * 2;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&ofn)) return;
        auto fail = [&](const std::wstring& why) {
            std::wstring msg = L"布局文件无效，当前配置未改动：\n" + why;
            ui::messageBox(hwnd_, msg.c_str(), L"导入失败", MB_OK | MB_ICONWARNING);
        };
        std::ifstream f(file, std::ios::binary);
        if (!f) return fail(L"无法读取文件");
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::string pe;
        js::Value v = js::Value::parse(text, &pe);
        if (v.type != js::Value::Type::Obj)
            return fail(L"布局文件不是有效 JSON：" + utf8toW(pe));
        const js::Value* sv = v.find("schema");
        if (!sv || sv->type != js::Value::Type::Str || sv->str != "wisland-dock-layout")
            return fail(L"不是灵动 moss 的 Dock 布局文件（schema 不匹配）");
        const js::Value* vv = v.find("version");
        if (!vv || vv->type != js::Value::Type::Num || vv->num != 1.0)
            return fail(L"布局版本不兼容");
        const js::Value* dock = v.find("dock");
        if (!dock || dock->type != js::Value::Type::Obj) return fail(L"布局文件缺少 dock 配置");
        static const char* kEnums[] = {"edge", "bg_style", "z_mode"};
        auto checkEnum = [&](const char* k, const std::string& val) {
            if (std::string(k) == "edge") return val == "bottom" || val == "left" || val == "right";
            if (std::string(k) == "bg_style")
                return val == "glass" || val == "solid" || val == "pill" || val == "shelf" || val == "none";
            return val == "normal" || val == "bottom" || val == "top";
        };
        auto rangeOf = [&](const char* k, double& lo, double& hi) {
            std::string s(k);
            if (s == "offset") { lo = 0; hi = 1; return true; }
            if (s == "bg_opacity") { lo = 0; hi = 100; return true; }
            if (s == "zoom_scale") { lo = 1; hi = 2.4; return true; }
            if (s == "icon_size") { lo = 28; hi = 72; return true; }
            if (s == "icon_gap") { lo = 4; hi = 28; return true; }
            if (s == "corner_radius") { lo = 0; hi = 28; return true; }
            if (s == "edge_margin") { lo = 0; hi = 48; return true; }
            return false;
        };
        auto isBoolField = [](const char* k) {
            std::string s(k);
            return s == "show_border" || s == "show_reflection" || s == "hover_label" ||
                   s == "show_running_dot" || s == "auto_hide" || s == "show_apps";
        };
        js::Value cleanDock;
        cleanDock.type = js::Value::Type::Obj;
        for (const char* k : kFields) {
            const js::Value* fv = dock->find(k);
            if (!fv) continue;
            bool isEnumF = false;
            for (const char* e : kEnums) if (std::string(e) == k) isEnumF = true;
            if (isEnumF) {
                if (fv->type != js::Value::Type::Str || !checkEnum(k, fv->str))
                    return fail(L"字段 " + utf8toW(k) + L" 的取值无效");
            } else {
                double lo = 0, hi = 0;
                if (rangeOf(k, lo, hi)) {
                    if (fv->type != js::Value::Type::Num || fv->num < lo || fv->num > hi)
                        return fail(L"字段 " + utf8toW(k) + L" 超出范围或类型不对");
                } else if (isBoolField(k)) {
                    if (fv->type != js::Value::Type::Bool)
                        return fail(L"字段 " + utf8toW(k) + L" 应该是开关值");
                } else if (std::string(k) == "items") {
                    if (fv->type != js::Value::Type::Obj) return fail(L"dock.items 格式不对");
                }
            }
            cleanDock.obj.push_back({k, *fv});
        }
        const js::Value* lo = v.find("launcher_order");
        if (lo && lo->type != js::Value::Type::Null && lo->type != js::Value::Type::Arr)
            return fail(L"launcher_order 应该是列表");
        bool includePaths = v.boolOr("include_paths", false);
        js::Value order;
        if (lo && lo->type == js::Value::Type::Arr) order = *lo;
        else order.type = js::Value::Type::Arr;

        // 备份当前布局（与 Python apply_layout 一致）
        js::Value curDock, bak;
        curDock.type = js::Value::Type::Obj;
        if (const js::Value* cd = cfg_->root.find("dock"); cd && cd->type == js::Value::Type::Obj) {
            for (const char* k : kFields)
                if (const js::Value* fv = cd->find(k)) curDock.obj.push_back({k, *fv});
        }
        bak.type = js::Value::Type::Obj;
        bak.obj.push_back({"dock", curDock});
        js::Value curLauncher;
        curLauncher.type = js::Value::Type::Arr;
        if (const js::Value* cl = cfg_->root.find("launcher"); cl && cl->type == js::Value::Type::Arr)
            curLauncher = *cl;
        bak.obj.push_back({"launcher", curLauncher});

        // 重排 / 匹配快捷启动项
        js::Value newLauncher;
        newLauncher.type = js::Value::Type::Arr;
        std::vector<bool> used(curLauncher.arr.size(), false);
        int added = 0, skipped = 0;
        for (const auto& row : order.arr) {
            if (row.type != js::Value::Type::Obj) continue;
            std::wstring name = utf8toW(row.strOr("name", ""));
            std::wstring path = includePaths ? utf8toW(row.strOr("path", "")) : L"";
            int match = -1;
            if (!path.empty()) {
                std::wstring np = normPath(path);
                for (size_t i = 0; i < curLauncher.arr.size(); ++i) {
                    if (used[i] || curLauncher.arr[i].type != js::Value::Type::Obj) continue;
                    if (normPath(utf8toW(curLauncher.arr[i].strOr("path", ""))) == np) {
                        match = (int)i;
                        break;
                    }
                }
                if (match < 0) {
                    std::wstring ep = expandPath(path);
                    DWORD attr = GetFileAttributesW(ep.c_str());
                    if (attr != INVALID_FILE_ATTRIBUTES) {
                        js::Value ent;
                        ent.type = js::Value::Type::Obj;
                        ent.obj.push_back({"name", js::Value::string(wtoUtf8(name.empty() ? baseName(path) : name))});
                        ent.obj.push_back({"path", js::Value::string(wtoUtf8(ep))});
                        if (const js::Value* iv = row.find("icon"); iv && iv->type == js::Value::Type::Str)
                            ent.obj.push_back({"icon", *iv});
                        if (const js::Value* av = row.find("args")) ent.obj.push_back({"args", *av});
                        if (const js::Value* kv = row.find("kind"); kv && kv->type == js::Value::Type::Str)
                            ent.obj.push_back({"kind", *kv});
                        newLauncher.arr.push_back(std::move(ent));
                        ++added;
                    } else {
                        ++skipped;
                    }
                    continue;
                }
            } else {
                for (size_t i = 0; i < curLauncher.arr.size(); ++i) {
                    if (used[i] || curLauncher.arr[i].type != js::Value::Type::Obj) continue;
                    const js::Value& it = curLauncher.arr[i];
                    std::wstring itName = utf8toW(it.strOr("name", ""));
                    if (itName.empty()) itName = baseName(utf8toW(it.strOr("path", "")));
                    if (itName == name) {
                        match = (int)i;
                        break;
                    }
                }
                if (match < 0) {
                    ++skipped;
                    continue;
                }
            }
            used[match] = true;
            newLauncher.arr.push_back(curLauncher.arr[match]);
        }
        for (size_t i = 0; i < curLauncher.arr.size(); ++i)
            if (!used[i]) newLauncher.arr.push_back(curLauncher.arr[i]);

        cfg_->root.set("dock.layout_backup", bak);
        for (const auto& kv : cleanDock.obj) cfg_->root.set("dock." + kv.first, kv.second);
        if (order.arr.size()) cfg_->root.set("launcher", newLauncher);
        cfg_->save();
        reloadValues();
        if (onChange_) onChange_();
        std::wstring msg;
        if (added || skipped) {
            msg = L"已导入布局（新增 " + std::to_wstring(added) + L" 项，跳过 " + std::to_wstring(skipped) +
                  L" 项本地不存在的应用）";
        } else {
            msg = L"已导入布局";
        }
        ui::messageBox(hwnd_, msg.c_str(), L"导入成功", MB_OK | MB_ICONINFORMATION);
        return;
    }
}
static bool diagSensitiveField(const std::string& key) {
    std::string k;
    for (char c : key) {
        if (c == '_' || c == '-' || c == ' ' || c == '.') continue;
        k.push_back((char)std::tolower((unsigned char)c));
    }
    static const char* kNames[] = {"apikey",    "password",  "passwd",   "pwd",         "secret",
                                   "token",     "auth",      "authcode", "authorization", "cookie",
                                   "credential", "privatekey", "accesskey", "sessionkey"};
    // H-03：自定义额度供应商把 API Key 直接存成 usage.providers[].key，裸字段名 key 也必须脱敏
    if (k == "key") return true;
    for (const char* nm : kNames)
        if (k == nm || (std::string(nm).size() >= 5 && k.find(nm) != std::string::npos)) return true;
    return false;
}

static js::Value diagRedactedConfig(const js::Value& v, const std::string& keyHint) {
    using T = js::Value::Type;
    if (!keyHint.empty() && diagSensitiveField(keyHint) && v.type != T::Bool) return js::Value::string("***");
    if (v.type == T::Obj) {
        js::Value out;
        out.type = T::Obj;
        for (const auto& kv : v.obj) out.obj.emplace_back(kv.first, diagRedactedConfig(kv.second, kv.first));
        return out;
    }
    if (v.type == T::Arr) {
        js::Value out;
        out.type = T::Arr;
        for (const auto& it : v.arr) out.arr.push_back(diagRedactedConfig(it, keyHint));
        return out;
    }
    return v;
}

static std::string buildDiagExportText(const Config& cfg, const std::wstring& report, const std::wstring& version,
                                       const std::wstring& exportedAt) {
    std::string out;
    out += "灵动moss 诊断信息\r\n";
    out += "程序版本：" + wtoUtf8(version) + "\r\n";
    out += "导出时间：" + wtoUtf8(exportedAt) + "\r\n";
    OSVERSIONINFOW osv{};
    osv.dwOSVersionInfoSize = sizeof(osv);
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (auto fn = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) fn(&osv);
    char envBuf[256];
    snprintf(envBuf, sizeof(envBuf), "Windows %lu.%lu.%lu · %s · 进程 PID=%lu\r\n", osv.dwMajorVersion,
             osv.dwMinorVersion, osv.dwBuildNumber, sizeof(void*) == 8 ? "x64" : "x86", GetCurrentProcessId());
    out += envBuf;
    out += "配置路径：" + wtoUtf8(cfg.path) + "\r\n\r\n";
    out += "==================== 功能运行状况 ====================\r\n";
    out += wtoUtf8(report);
    if (!out.empty() && out.back() != '\n') out += "\r\n";
    out += "\r\n==================== 当前配置（敏感字段已脱敏） ====================\r\n";
    js::Value safe = diagRedactedConfig(cfg.root, "");
    out += safe.dump(2);
    out += "\r\n";
    return redact::text(out);
}

void Settings::refreshDiagnostics() {
    struct DRow {
        std::wstring name, status, detail, advice;
    };
    std::vector<DRow> rows;
    auto add = [&](const std::wstring& n, const std::wstring& s, const std::wstring& d,
                   const std::wstring& a = L"") { rows.push_back({n, s, d, a}); };

    // 1) 灵动岛主窗口
    if (diagIsland_) add(L"灵动岛主窗口", L"正常", diagIsland_());
    else add(L"灵动岛主窗口", L"未知", L"主窗口尚未连接", L"重新启动程序后重试。");

    // 2) Dock 栏
    if (diagDock_) {
        std::wstring d = diagDock_();
        bool off = d.rfind(L"已关闭", 0) == 0;
        bool hidden = d.find(L"状态=隐藏") != std::wstring::npos || d.find(L"状态=已自动隐藏") != std::wstring::npos;
        add(L"Dock 栏", off ? L"已关闭" : (hidden ? L"已隐藏" : L"正常"), d,
            off ? L"在设置 → Dock 栏中启用。" : (hidden ? L"检查是否开启了自动隐藏。" : L""));
    } else {
        add(L"Dock 栏", L"未知", L"未连接");
    }

    // 3) 后台服务
    add(L"后台服务", L"正常",
        L"运行中的服务：消息提醒（通知库轮询 / 任务栏闪烁 / 邮件 mbox 兜底）、IMAP 邮箱检查与验证码识别、"
        L"摄像头检测、音频峰值、性能采样；天气与无线设备按需刷新。");

    // 4) 实时字幕与模型
    {
        std::string md = cfg_->root.strOr("live.models_dir", "models");
        std::wstring dir = utf8toW(md);
        bool abs = (!dir.empty() && (dir[0] == L'\\' || dir[0] == L'/')) ||
                   (dir.size() > 1 && dir[1] == L':');
        if (!abs) {
            wchar_t exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring exeDir = exe;
            size_t sl = exeDir.find_last_of(L"\\/");
            if (sl != std::wstring::npos) exeDir = exeDir.substr(0, sl);
            dir = exeDir + L"\\" + dir;
        }
        std::wstring model = dir + L"\\haas-ja-v1.0-int8";
        bool ready = fileExists(model + L"\\encoder.int8.onnx") && fileExists(model + L"\\decoder.int8.onnx") &&
                     fileExists(model + L"\\joiner.int8.onnx") && fileExists(model + L"\\tokens.txt");
        add(L"实时字幕", ready ? L"模型就绪" : L"模型未就绪",
            L"识别引擎=sherpa-onnx Haas-ja-v1.0 INT8 · 音频=WASAPI 回环/麦克风 · 模型目录=" + model,
            ready ? L"已集成离线语音识别（sherpa-onnx Haas-ja-v1.0 INT8）与 WASAPI 音频采集。"
                  : L"识别模型尚未下载完成；可在实时字幕页启动下载，其余功能不受影响。");
    }

    // 5) 网络与翻译（绝不输出 Key 内容）
    {
        bool tk = !cfg_->root.strOr("translate.api_key", "").empty();
        bool wk = !cfg_->root.strOr("weather.api_key", "").empty();
        std::wstring base = utf8toW(cfg_->root.strOr("translate.base_url", ""));
        if (base.empty()) base = L"默认";
        add(L"网络与翻译", (tk || wk) ? L"已配置" : L"未配置",
            L"翻译接口=" + base + L" · 翻译 Key=" + (tk ? L"已配置" : L"未配置") +
                L" · 天气 Key=" + (wk ? L"已配置" : L"未配置"),
            L"诊断不会输出 API Key 的具体内容。");
    }

    // 6) 通知与免打扰
    {
        bool dnd = cfg_->root.boolOr("notify.dnd", false);
        std::wstring d = diagNotify_ ? diagNotify_() : L"服务已加载";
        add(L"通知渠道", dnd ? L"免打扰中" : L"正常", d,
            dnd ? L"如需恢复弹窗，关闭通知免打扰或结束专注。" : L"");
    }

    // 7) 无线设备扫描
    {
        bool on = cfg_->root.boolOr("island.show_wireless", true);
        add(L"无线设备扫描", on ? L"正常" : L"已关闭",
            on ? L"收起态无线设备显示已开启（按需扫描）" : L"收起态不显示无线设备，不会轮询。",
            on ? L"" : L"需要时在 外观 → 收起态组件 中开启。");
    }

    // 8) 摄像头检测（只输出状态，不输出设备路径 / 完整应用路径）
    {
        CameraSnapshot d = cameraFn_ ? cameraFn_() : camera::readOnceCached();
        std::wstring label = d.state == L"in_use"      ? L"正在使用"
                             : d.state == L"unused"    ? L"正常"
                             : d.state == L"unavailable" ? L"检测不可用"
                                                       : L"状态未知";
        wchar_t tm[40] = L"—";
        if (d.lastCheck > 0) {
            time_t t = (time_t)d.lastCheck;
            struct tm lt{};
            localtime_s(&lt, &t);
            swprintf(tm, 40, L"%04d-%02d-%02d %02d:%02d:%02d", lt.tm_year + 1900, lt.tm_mon + 1,
                     lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
        }
        wchar_t det[512];
        swprintf(det, 512,
                 L"状态=%ls · 受支持=%ls · 活动应用数=%d · 方式=只读 ConsentStore\\webcam · 更新=%ls · "
                 L"提醒=%ls · 最近检测=%ls",
                 d.state.c_str(), d.supported ? L"是" : L"否", d.activeCount, d.watchMode.c_str(),
                 cfg_->root.boolOr("camera.enabled", true) ? L"开" : L"关", tm);
        std::wstring adv;
        if (d.state == L"unavailable")
            adv = L"当前 Windows 环境未提供可读取的摄像头使用记录；不会将未知状态显示为未使用。";
        else if (d.state == L"unknown")
            adv = L"读取摄像头使用记录失败，稍后会自动重试；若持续未知请检查系统权限。";
        else if (d.state == L"in_use")
            adv = L"有应用正在使用摄像头；提醒与收起态标识由 设置 → 摄像头 控制。";
        add(L"摄像头检测", label, det, adv);
    }

    // 9) 关键数据文件（只读探测：不创建、不写入、不改时间戳）
    {
        std::wstring cpath = cfg_->path;
        std::wstring dir = cpath;
        size_t sl = dir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) dir = dir.substr(0, sl);
        struct F {
            const wchar_t* name;
            std::wstring path;
        };
        std::vector<F> files = {
            {L"config.json", cpath},
            {L"todos.json", dir + L"\\todos.json"},
            {L"schedule.json", dir + L"\\schedule.json"},
            {L"clipboard.json", dir + L"\\clipboard.json"},
            {L"translate_history.json", dir + L"\\translate_history.json"},
        };
        std::wstring parts, probs;
        for (auto& f : files) {
            std::wstring st;
            DWORD attr = GetFileAttributesW(f.path.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) {
                st = std::wstring(f.name) + L":未创建";
            } else if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                st = std::wstring(f.name) + L":路径异常(是目录)";
                if (!probs.empty()) probs += L"；";
                probs += std::wstring(f.name) + L" 的位置被同名文件夹占用";
            } else {
                HANDLE h = CreateFileW(f.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    st = std::wstring(f.name) + L":权限不足或占用";
                    if (!probs.empty()) probs += L"；";
                    probs += std::wstring(f.name) + L" 无法读取";
                } else {
                    LARGE_INTEGER sz{};
                    GetFileSizeEx(h, &sz);
                    char b = 0;
                    DWORD rd = 0;
                    BOOL ok = ReadFile(h, &b, 1, &rd, nullptr);
                    CloseHandle(h);
                    wchar_t buf[96];
                    swprintf(buf, 96, L"%ls:%ls(%lldB)", f.name, ok ? L"可读" : L"读取失败", (long long)sz.QuadPart);
                    st = buf;
                    if (!ok) {
                        if (!probs.empty()) probs += L"；";
                        probs += std::wstring(f.name) + L" 读取失败";
                    }
                }
            }
            if (!parts.empty()) parts += L"，";
            parts += st;
        }
        std::wstring detail = L"目录=" + dir + L" · " + parts;
        if (!probs.empty()) detail += L" · 问题：" + probs;
        add(L"关键数据文件", probs.empty() ? L"正常" : L"需关注", detail,
            probs.empty() ? L"数据文件缺失会在首次使用时自动创建，诊断不会写入这些文件。"
                          : (probs + L"。请检查文件权限/关闭占用文件；数据文件缺失会在首次使用时自动创建。"));
    }

    // 10) 后台线程
    {
        DWORD pid = GetCurrentProcessId();
        int n = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            if (Thread32First(snap, &te)) {
                do {
                    if (te.th32OwnerProcessID == pid) ++n;
                } while (Thread32Next(snap, &te));
            }
            CloseHandle(snap);
        }
        wchar_t b[160];
        swprintf(b, 160, L"活动线程 %d 个（含消息循环、消息提醒、摄像头检测、音频峰值、性能采样等）", n);
        add(L"后台线程", L"正常", b, L"长期残留请重启程序。");
    }

    time_t now = time(nullptr);
    struct tm lt{};
    localtime_s(&lt, &now);
    wchar_t tb[64];
    swprintf(tb, 64, L"%04d-%02d-%02d %02d:%02d:%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
             lt.tm_hour, lt.tm_min, lt.tm_sec);
    std::wstring report = std::wstring(L"灵动 moss 功能诊断 · ") + tb + L"\n\n";
    for (auto& r : rows) {
        report += L"[" + r.status + L"] " + r.name + L"\n";
        if (!r.detail.empty()) report += L"    " + r.detail + L"\n";
        if (!r.advice.empty()) report += L"    建议：" + r.advice + L"\n";
        report += L"\n";
    }
    diagReport_ = redact::wide(report);
    swprintf(tb, 64, L"最近刷新：%02d:%02d:%02d · 诊断只读，不修改任何配置", lt.tm_hour, lt.tm_min,
             lt.tm_sec);
    diagTime_ = tb;
}

Settings::Page Settings::makeDiagnostics() {
    if (diagReport_.empty()) refreshDiagnostics();
    Page pg;
    pg.title = L"功能诊断";
    Block card;
    card.kind = 13;  // 单行卡片：运行状态总览 + 刷新诊断 / 复制诊断信息 / 最近刷新时间（对齐原版）
    pg.blocks.push_back(card);
    Block view;
    view.kind = 7;
    view.text = diagReport_;
    pg.blocks.push_back(view);
    return pg;
}

Settings::Page Settings::makeAiUsage() {
    Page pg;
    pg.title = L"AI 额度";

    // 首次进入时补齐与原版一致的默认值
    if (!cfg_->root.path("usage.show_codex")) cfg_->root.set("usage.show_codex", js::Value::boolean(true));
    if (!cfg_->root.path("usage.show_deepseek")) cfg_->root.set("usage.show_deepseek", js::Value::boolean(true));
    if (!cfg_->root.path("usage.low_alert")) cfg_->root.set("usage.low_alert", js::Value::boolean(true));
    if (!cfg_->root.path("usage.alert_threshold")) cfg_->root.set("usage.alert_threshold", js::Value::number(10));

    Block lbl;
    lbl.kind = 0;
    lbl.text = L"额度监控与预警";
    pg.blocks.push_back(lbl);

    Block card;
    card.kind = 1;
    {
        Row r;
        r.kind = KBtns;
        r.title = L"AI 额度面板";
        r.labels = {L"打开 AI 额度页"};
        r.actions = {"open_usage"};
        card.rows.push_back(r);
    }
    card.rows.push_back(rTog("usage.show_codex", L"Codex 额度"));
    card.rows.push_back(rTog("usage.show_deepseek", L"DeepSeek 额度",
                             L"统计翻译与实时字幕消耗并查询账户余额"));
    {
        Row r = rFld("translate.api_key", L"DeepSeek API Key", L"支持余额查询与 AI 翻译", 240.f,
                     false);
        r.note = L"sk-...";
        r.password = true;
        card.rows.push_back(r);
    }
    card.rows.push_back(rTog("usage.low_alert", L"低余额预警", L"余额低于设定阈值时标记预警"));
    card.rows.push_back(rStep("usage.alert_threshold", L"预警阈值", nullptr, 1, 500, 5, L"元"));
    pg.blocks.push_back(card);

    lbl.text = L"自定义 API 供应商（在灵动岛用量页独立显示）";
    pg.blocks.push_back(lbl);

    Block card2;
    card2.kind = 1;
    {
        Row r;
        r.kind = KBtns;
        r.title = L"新增供应商";
        r.sub = L"支持 GPT、Gemini、千问及任意 OpenAI 兼容中转站";
        r.labels = {L"+ 添加"};
        r.actions = {"prov_add"};
        card2.rows.push_back(r);
    }
    pg.blocks.push_back(card2);

    std::vector<Row> provRows;
    const js::Value* pv = cfg_->root.path("usage.providers");
    if (pv && pv->type == js::Value::Type::Arr) {
        for (size_t i = 0; i < pv->arr.size(); ++i) {
            const js::Value& o = pv->arr[i];
            std::wstring name = utf8toW(o.strOr("name", "未命名"));
            std::wstring url = utf8toW(o.strOr("url", ""));
            Row r;
            r.kind = KBtns;
            r.title = name;
            r.sub = url;
            r.labels = {L"删除"};
            r.actions = {"prov_del:" + std::to_string(i)};
            provRows.push_back(r);
        }
    }
    if (!provRows.empty()) {
        Block card3;
        card3.kind = 1;
        card3.rows = provRows;
        pg.blocks.push_back(card3);
    }
    return pg;
}

void Settings::addProvider(const std::wstring& name, const std::wstring& url,
                           const std::wstring& key) {
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    const js::Value* cur = cfg_->root.path("usage.providers");
    if (cur && cur->type == js::Value::Type::Arr) arr = *cur;
    js::Value o;
    o.type = js::Value::Type::Obj;
    o.obj.push_back({"name", js::Value::string(wtoUtf8(name))});
    o.obj.push_back({"url", js::Value::string(wtoUtf8(url))});
    o.obj.push_back({"key", js::Value::string(wtoUtf8(key))});
    arr.arr.push_back(o);
    cfg_->root.set("usage.providers", arr);
    cfg_->save();
    if (onChange_) onChange_();
}

void Settings::delProvider(int idx) {
    const js::Value* cur = cfg_->root.path("usage.providers");
    if (!cur || cur->type != js::Value::Type::Arr) return;
    js::Value arr = *cur;
    if (idx < 0 || idx >= (int)arr.arr.size()) return;
    arr.arr.erase(arr.arr.begin() + idx);
    cfg_->root.set("usage.providers", arr);
    cfg_->save();
    if (onChange_) onChange_();
}


Settings::Page Settings::makeDock() {
    Page pg;
    pg.title = L"Dock 栏";

    Block lbl;
    lbl.kind = 0;
    lbl.text = L"开启与窗口层级";
    pg.blocks.push_back(lbl);

    Block card;
    card.kind = 1;
    card.rows.push_back(rTog("dock.enabled", L"启用桌面 Dock 栏"));
    card.rows.push_back(rSeg("dock.z_mode", L"窗口层级",
                             {L"普通不置顶", L"贴近桌面", L"始终置顶"}, {L"normal", L"bottom", L"top"}));
    card.rows.push_back(rTog("dock.auto_hide", L"靠近边缘自动隐藏"));
    card.rows.push_back(rSeg("dock.edge", L"停靠位置", {L"底部", L"左侧", L"右侧"},
                             {L"bottom", L"left", L"right"}));
    {
        Row r = rSlide("dock.offset", L"沿边位置", nullptr, 0, 100, 100, L"居中");
        r.fmt = 0;
        r.tailAction = "dock_center";
        r.w = 180;
        card.rows.push_back(r);
    }
    card.rows.push_back(rStep("dock.edge_margin", L"距屏幕边缘间距", nullptr, 0, 48, 2, L"px"));
    pg.blocks.push_back(card);

    lbl.text = L"背景样式与透明度";
    pg.blocks.push_back(lbl);

    Block card2;
    card2.kind = 1;
    card2.rows.push_back(rSeg("dock.bg_style", L"背景样式",
                              {L"毛玻璃", L"纯色", L"胶囊", L"3D 底托", L"无背景"},
                              {L"glass", L"solid", L"pill", L"shelf", L"none"}));
    {
        Row r = rSlide("dock.bg_opacity", L"背景透明度", nullptr, 0, 100, 1, L"全透明");
        r.fmt = 1;
        r.tailAction = "dock_opacity_clear";
        r.w = 160;
        card2.rows.push_back(r);
    }
    card2.rows.push_back(rStep("dock.corner_radius", L"背景圆角", nullptr, 0, 28, 2, L"px"));
    card2.rows.push_back(rTog("dock.show_border", L"显示底板边框高光"));
    pg.blocks.push_back(card2);

    lbl.text = L"图标与动画";
    pg.blocks.push_back(lbl);

    Block card3;
    card3.kind = 1;
    card3.rows.push_back(rStep("dock.icon_size", L"图标大小", nullptr, 28, 72, 2, L"px"));
    card3.rows.push_back(rStep("dock.icon_gap", L"图标间距", nullptr, 4, 28, 2, L"px"));
    {
        Row r = rSlide("dock.zoom_scale", L"悬停放大倍数", nullptr, 10, 22, 10, L"不放大");
        r.fmt = 2;
        r.tailAction = "dock_zoom_reset";
        r.w = 150;
        card3.rows.push_back(r);
    }
    card3.rows.push_back(rTog("dock.show_reflection", L"图标镜像倒影"));
    card3.rows.push_back(rTog("dock.hover_label", L"悬停名称气泡"));
    card3.rows.push_back(rTog("dock.show_running_dot", L"已运行应用指示点"));
    pg.blocks.push_back(card3);

    lbl.text = L"Dock 图标与系统快捷方式";
    pg.blocks.push_back(lbl);

    Block card4;
    card4.kind = 1;
    card4.rows.push_back(rTog("dock.items.start", L"开始菜单"));
    card4.rows.push_back(rTog("dock.items.recycle", L"回收站"));
    card4.rows.push_back(rTog("dock.items.explorer", L"资源管理器"));
    card4.rows.push_back(rTog("dock.items.control", L"控制面板"));
    card4.rows.push_back(rTog("dock.show_apps", L"显示快速启动应用"));
    {
        Row r;
        r.kind = KBtns;
        r.title = L"快速启动列表";
        r.labels = {L"打开快速启动管理…"};
        r.actions = {"open_launch"};
        card4.rows.push_back(r);
    }
    pg.blocks.push_back(card4);

    lbl.text = L"Dock 布局备份与分享";
    pg.blocks.push_back(lbl);
    Block card5;
    card5.kind = 1;
    {
        Row r;
        r.kind = KBtns;
        r.title = L"导入 / 导出 / 恢复";
        r.labels = {L"导出布局", L"导入布局", L"恢复上次布局"};
        r.actions = {"dock_export", "dock_import", "dock_restore"};
        card5.rows.push_back(r);
    }
    pg.blocks.push_back(card5);
    return pg;
}
Settings::Page Settings::makePending(const wchar_t* title) {
    Page pg;
    pg.title = title;
    Block b;
    b.kind = 0;
    b.text = L"提示";
    pg.blocks.push_back(b);
    Block c;
    c.kind = 1;
    Row r;
    r.kind = KNone;
    r.title = L"未知页面";
    r.sub = L"请从左侧导航重新选择功能页";
    c.rows.push_back(r);
    pg.blocks.push_back(c);
    return pg;
}

Settings::Page Settings::pageData(int tab) {
    switch (tab) {
        case 0: return makeGeneral();
        case 1: return makeAppearance();
        case 2: return makePosition();
        case 3: return makePages();
        case 4: return makeDock();
        case 5: return makeFocus();
        case 6: return makeWireless();
        case 7: return makeMedia();
        case 8: return makeCamera();
        case 9: return makePerf();
        case 10: return makeTrans();
        case 11: return makeInfo();
        case 12: return makeTodo();
        case 13: return makeAiUsage();
        case 14: return makeDiagnostics();
        case 15: return makeAbout();
        default: return makePending(kNav[tab].title);
    }
}

// ---------------- 基础绘制 ----------------

void Settings::hit(float x, float y, float w, float h, int id) { hits_.push_back(Hit{{x, y, w, h}, id}); }

int Settings::pick(float x, float y) const {
    for (const Hit& h : hits_)
        if (x >= h.r.x && y >= h.r.y && x <= h.r.x + h.r.w && y <= h.r.y + h.r.h) return h.id;
    return 0;
}

int Settings::addAct(Kind k, const std::string& key, double lo, double hi, double step, double mult) {
    Act a;
    a.id = idSeq_++;
    a.kind = k;
    a.key = key;
    a.lo = lo;
    a.hi = hi;
    a.step = step;
    a.mult = mult;
    acts_.push_back(a);
    return a.id;
}

Settings::Act* Settings::findAct(int id) {
    for (auto& a : acts_)
        if (a.id == id) return &a;
    return nullptr;
}

void Settings::setSliderFromX(Act& a, float x) {
    if (a.r.w <= 0) return;
    float f = (x - a.r.x) / a.r.w;
    f = clampf(f, 0.f, 1.f);
    double v = a.lo + (double)f * (a.hi - a.lo);
    setNum(a.key.c_str(), v / a.mult);
}

void Settings::drawCard(float x, float y, float w, float h) {
    gfx_.fillRounded(x, y, w, h, CARD_R, pal_.card);
    gfx_.strokeRounded(x, y, w, h, CARD_R, 1.0f, pal_.border);
}

void Settings::drawSectionLabel(const std::wstring& s, float x, float y, float w) {
    gfx_.text(s, x + 2, y, w - 4, LBL_H, 12.5f, 500, pal_.text2, 0, 1);
}

void Settings::drawToggle(float x, float y, bool on, int id) {
    float h = 24.f, w = 44.f;
    gfx_.fillRounded(x, y, w, h, h / 2, on ? pal_.toggle : pal_.off);
    float d = h - 4.f;
    float kx = on ? x + w - 2.f - d : x + 2.f;
    gfx_.fillCircle(kx + d / 2, y + h / 2, d / 2, on ? pal_.card : pal_.card);
    hit(x - 4, y - 6, w + 8, h + 12, id);
}

void Settings::drawButton(float x, float y, float w, float h, const std::wstring& text, bool primary,
                          int id) {
    if (primary) {
        gfx_.fillRounded(x, y, w, h, 8, pal_.accent);
        gfx_.text(text, x, y, w, h, 12.0f, 500, pal_.onAccent, 1, 1);
    } else {
        gfx_.fillRounded(x, y, w, h, 8, pal_.segBg);
        gfx_.strokeRounded(x, y, w, h, 8, 1.0f, pal_.border);
        gfx_.text(text, x, y, w, h, 12.0f, 500, pal_.text1, 1, 1);
    }
    hit(x, y, w, h, id);
}

void Settings::drawButtonFlat(float x, float y, float w, float h, const std::wstring& text, int id) {
    gfx_.text(text, x, y, w, h, 13.0f, 500, pal_.text1, 1, 1);
    hit(x, y, w, h, id);
}

std::wstring Settings::elide(const std::wstring& s, float w, float px, int weight) {
    if (s.empty() || w <= 4) return s;
    if (gfx_.textWidth(s, px, weight) <= w) return s;
    std::wstring t = s;
    while (t.size() > 1 && gfx_.textWidth(t + L"…", px, weight) > w) t.pop_back();
    return t + L"…";
}

void Settings::drawField(float x, float y, float w, const std::wstring& text, int id, bool focused) {
    float h = 30.f;
    gfx_.fillRounded(x, y, w, h, 8, pal_.input);
    gfx_.strokeRounded(x, y, w, h, 8, 1.0f, focused ? pal_.accent : pal_.border);
    gfx_.text(elide(text, w - 20, 12.0f, 400), x + 10, y, w - 20, h, 12.0f, 400, pal_.text1, 0, 1);
    if (focused && caretOn_) {
        float tw = gfx_.textWidth(text, 12.0f, 400);
        float cx = x + 10 + (std::min)(tw, w - 24);
        gfx_.fillRect(cx + 1, y + 7, 1.5f, h - 14, pal_.text1);
    }
    hit(x, y, w, h, id);
}

float Settings::segWidth(const Row& r) {
    float total = 6.f;  // 内边距 3 + 3
    for (size_t i = 0; i < r.labels.size(); ++i) {
        float tw = gfx_.textWidth(r.labels[i], 12.0f, 500);
        total += (std::max)(46.0f, tw + 26.f);
        if (i) total += 2.f;
    }
    return total;
}

void Settings::drawSeg(const Row& r, float xRight, float cy) {
    float w = segWidth(r), h = 32.f;
    float x = xRight - w, y = cy - h / 2;
    gfx_.fillRounded(x, y, w, h, 9, pal_.segBg);
    gfx_.strokeRounded(x, y, w, h, 9, 1.0f, pal_.segBorder);

    std::wstring cur = getStr(r.key.c_str(), "");
    float bx = x + 3;
    for (size_t i = 0; i < r.labels.size(); ++i) {
        float tw = gfx_.textWidth(r.labels[i], 12.0f, 500);
        float bw = (std::max)(46.0f, tw + 26.f);
        bool on = (i < r.vals.size() && r.vals[i] == cur);
        float by = y + 3, bh = h - 6;
        if (on) {
            gfx_.fillRounded(bx, by, bw, bh, 7, pal_.segOn);
            gfx_.strokeRounded(bx, by, bw, bh, 7, 1.0f, pal_.segBorder);
        }
        gfx_.text(r.labels[i], bx, by, bw, bh, 12.0f, on ? 500 : 400,
                  on ? pal_.text1 : pal_.text2, 1, 1);
        int id = addAct(KSeg, r.key, 0, 0, 0, 1);
        Act* a = findAct(id);
        if (a) {
            a->vals = r.vals;
            a->idx = (int)i;
            a->r = {bx, by, bw, bh};
        }
        hit(bx, by, bw, bh, id);
        bx += bw + 2.f;
    }
}

void Settings::drawStepper(const Row& r, float xRight, float cy) {
    float boxW = stepBoxWidth(r.suffix);
    float val = getNum(r.key.c_str(), r.lo);
    float total = 28.f + 6.f + boxW + 6.f + 28.f;
    float x = xRight - total, y = cy - 14.f;
    float h = 28.f;

    auto sideBtn = [&](float bx, const wchar_t* glyph) {
        gfx_.fillRounded(bx, y, 28, h, 14, pal_.segBg);
        gfx_.strokeRounded(bx, y, 28, h, 14, 1.0f, pal_.border);
        gfx_.text(glyph, bx, y, 28, h, 14.0f, 600, pal_.text1, 1, 1);
    };
    sideBtn(x, L"−");
    sideBtn(x + 28 + 6 + boxW + 6, L"+");

    float boxX = x + 34;
    int idBox = addAct(KField, r.key, r.lo, r.hi, 0, 1);
    if (Act* ba = findAct(idBox)) ba->numeric = true;
    bool focused = (editId_ == idBox);
    gfx_.fillRounded(boxX, y, boxW, h, 8, focused ? pal_.input : pal_.segBg);
    gfx_.strokeRounded(boxX, y, boxW, h, 8, 1.0f, focused ? pal_.accent : pal_.border);

    float vt = r.suffix.empty() ? 0.f : gfx_.textWidth(r.suffix, 11.5f, 500);
    float areaX = boxX + 8;
    float areaW = boxW - 16;
    if (focused) {
        std::wstring text = editBuf_;
        float numW = areaW;
        if (!r.suffix.empty()) {
            gfx_.text(r.suffix, boxX + boxW - 8 - vt, y, vt + 2, h, 11.5f, 500, pal_.text2, 0, 1);
            numW = areaW - vt - 4;
        }
        gfx_.text(elide(text, numW - 4, 12.5f, 500), areaX, y, numW - 4, h, 12.5f, 500, pal_.text1, 2, 1);
        if (caretOn_) {
            float tw = (std::min)(gfx_.textWidth(text, 12.5f, 500), numW - 4);
            float cx = boxX + boxW - 8 - (!r.suffix.empty() ? vt + 4 : 0) - tw;
            gfx_.fillRect((std::max)(areaX, cx - 1), y + 7, 1.5f, h - 14, pal_.text1);
        }
    } else {
        wchar_t buf[32];
        swprintf(buf, 32, L"%d", (int)llround(getNum(r.key.c_str(), r.lo)));
        std::wstring num = buf;
        if (r.suffix.empty()) {
            gfx_.text(num, areaX, y, areaW, h, 12.5f, 500, pal_.text1, 1, 1);
        } else {
            float nw = (std::min)(gfx_.textWidth(num, 12.5f, 500), areaW - vt - 4);
            gfx_.text(num, areaX, y, areaW - vt - 4, h, 12.5f, 500, pal_.text1, 2, 1);
            gfx_.text(r.suffix, boxX + boxW - 8 - vt, y, vt + 2, h, 11.5f, 500, pal_.text2, 0, 1);
            (void)nw;
        }
    }
    hit(boxX, y, boxW, h, idBox);

    int idDec = addAct(KStepper, r.key, r.lo, r.hi, -r.step, r.mult);
    int idInc = addAct(KStepper, r.key, r.lo, r.hi, r.step, r.mult);
    hit(x, y - 4, 28, h + 8, idDec);
    hit(boxX + boxW + 6, y - 4, 28, h + 8, idInc);
}

void Settings::drawSlider(const Row& r, float xRight, float cy) {
    float trackW = r.w > 0 ? r.w : 180.f;
    float tailW = r.tail.empty() ? 0.f : gfx_.textWidth(r.tail, 12.0f, 500) + 28.f;
    float lblW = r.fmt == 2 ? 46.f : (r.fmt == 4 ? 50.f : 50.f);
    float lblSpace = r.fmt ? lblW + 10.f : 0.f;
    float tailSpace = tailW > 0 ? tailW + 10.f : 0.f;
    float x = xRight - trackW - lblSpace - tailSpace;

    double val = getNum(r.key.c_str(), r.lo / r.mult) * r.mult;
    if (r.key == "skin.custom.tint_alpha" && !cfg_->root.path("skin.custom.tint_alpha")) val = 120;
    double frac = (r.hi > r.lo) ? (val - r.lo) / (r.hi - r.lo) : 0;
    frac = clampf((float)frac, 0.f, 1.f);

    gfx_.fillRounded(x, cy - 2, trackW, 4, 2, pal_.segBorder);
    gfx_.fillRounded(x, cy - 2, trackW * (float)frac, 4, 2, pal_.accent);
    float hx = x + trackW * (float)frac;
    gfx_.fillCircle(hx, cy, 7, pal_.card);
    gfx_.strokeCircle(hx, cy, 7, 1.0f, pal_.border);

    if (r.fmt) {
        wchar_t buf[32];
        if (r.fmt == 2) {
            swprintf(buf, 32, L"%.1f×", val / 10.0);
        } else if (r.fmt == 3) {
            swprintf(buf, 32, L"%d%%", (int)llround(val * 100.0 / 255.0));
        } else if (r.fmt == 4) {
            swprintf(buf, 32, L"%d px", (int)llround(val));
        } else {
            swprintf(buf, 32, L"%d%%", (int)llround(val));
        }
        gfx_.text(buf, x + trackW + 10.f, cy - 9, lblW, 18, 12.5f, 500, pal_.text1, 0, 1);
    }
    if (tailW > 0) {
        drawButton(x + trackW + lblSpace + 10.f, cy - 15, tailW, 30, r.tail, false,
                   addAct(KBtns, r.tailAction, 0, 0, 0, 1));
    }
    int id = addAct(KSlider, r.key, r.lo, r.hi, 0, r.mult);
    Act* a = findAct(id);
    if (a) a->r = {x, cy - 12, trackW, 24};
    hit(x, cy - 12, trackW, 24, id);
}

void Settings::drawSliderEdge(const Row& r, float xRight, float cy) {
    float btnW = 32.f, trackW = r.w > 0 ? r.w : 180.f;
    float tailW = gfx_.textWidth(r.tail, 12.0f, 500) + 28.f;
    float total = btnW + 8 + trackW + 8 + btnW + 8 + tailW;
    float x = xRight - total;

    drawButton(x, cy - 15, btnW, 30, L"←", false, addAct(KBtns, "pos_dec", 0, 0, 0, 1));
    drawButton(x + btnW + 8 + trackW + 8, cy - 15, btnW, 30, L"→", false,
               addAct(KBtns, "pos_inc", 0, 0, 0, 1));

    float tx = x + btnW + 8;
    double val = getNum(r.key.c_str(), 0.5) * r.mult;
    double frac = (r.hi > r.lo) ? (val - r.lo) / (r.hi - r.lo) : 0;
    frac = clampf((float)frac, 0.f, 1.f);
    gfx_.fillRounded(tx, cy - 2, trackW, 4, 2, pal_.segBorder);
    gfx_.fillRounded(tx, cy - 2, trackW * (float)frac, 4, 2, pal_.accent);
    float hx = tx + trackW * (float)frac;
    gfx_.fillCircle(hx, cy, 7, pal_.card);
    gfx_.strokeCircle(hx, cy, 7, 1.0f, pal_.border);

    float tb = x + total - tailW;
    drawButton(tb, cy - 15, tailW, 30, r.tail, false, addAct(KBtns, "pos_center", 0, 0, 0, 1));

    int id = addAct(KSlider, r.key, r.lo, r.hi, 0, r.mult);
    Act* a = findAct(id);
    if (a) a->r = {tx, cy - 12, trackW, 24};
    hit(tx, cy - 12, trackW, 24, id);
}

float Settings::btnsWidth(const Row& r) {
    float total = 0;
    for (size_t i = 0; i < r.labels.size(); ++i) {
        total += gfx_.textWidth(r.labels[i], 12.0f, 500) + 28.f;
        if (i) total += 8.f;
    }
    return total;
}

// ---- 自定义图标弹窗（对齐原版 settings.py _icon_choices / _icon_dialog）----
static const int kIconDlgPages = 13;
static const char* kIconDlgKeys[kIconDlgPages] = {"home", "launch", "ctl", "msg", "weather", "clip",
                                                  "trans", "perf", "todo", "schedule", "focus", "stock", "usage"};
static const wchar_t* kIconDlgTitles[kIconDlgPages] = {L"主页", L"快速启动", L"控制", L"消息", L"天气", L"剪贴板",
                                                       L"翻译", L"性能", L"待办", L"日程", L"专注", L"股票", L"用量"};
static const wchar_t* kIconDlgDefGlyph[kIconDlgPages] = {L"\uE80F", L"\uECA5", L"\uE9E9", L"\uE8BD", L"\uE753", L"\uE77F",
                                                         L"\uF2B7", L"\uE950", L"\uE9D5", L"\uE787", L"\uE916", L"\uEAFC", L"\uE9D9"};
// 20 个内置可选符号（码位 + 中文名），与原版 _icon_choices 一致
static const wchar_t* kIconOptGlyph[20] = {L"\uE80F", L"\uECA5", L"\uEC4A", L"\uE8BD", L"\uE753", L"\uE950", L"\uE77F",
                                           L"\uF2B7", L"\uE9D5", L"\uE787", L"\uE916", L"\uE713", L"\uE706", L"\uEAFC",
                                           L"\uE8D6", L"\uE91B", L"\uEA8F", L"\uE7E8", L"\uE8B7", L"\uE7F4"};
static const wchar_t* kIconOptName[20] = {L"主页", L"九宫格", L"火箭 / 速度", L"消息", L"云 / 天气", L"芯片 / 性能", L"剪贴板",
                                          L"翻译", L"清单 / 待办", L"日历", L"计时 / 专注", L"齿轮 / 设置", L"太阳", L"股票",
                                          L"音乐", L"图片", L"铃铛", L"电源", L"文件夹", L"显示器"};

static std::wstring iconDirPath() {
    wchar_t la[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) return L"";
    return std::wstring(la) + L"\\Programs\\Wisland\\data\\icons";
}

// ---- 悬停提示文案（对齐原版 ui/settings_meta.py：TIPS_BY_KEYWORD + TABS tips）----
static std::wstring tipByTitle(const std::wstring& title) {
    static const struct {
        const wchar_t* kw;
        const wchar_t* tip;
    } kTips[] = {
        {L"鼠标穿透", L"开启后收起态鼠标会完全穿过灵动岛；右键菜单仍可关闭穿透，展开状态不受影响。"},
        {L"穿透", L"鼠标穿透仅作用于收起态；开启后右键图标仍可打开菜单关闭它。"},
        {L"窗口层级", L"普通：不置顶，被其他窗口遮挡；贴近桌面：位于普通窗口下方；始终置顶：总在最前。"},
        {L"自动隐藏", L"鼠标离开后自动隐藏，靠近停靠边时再次显示。"},
        {L"玻璃", L"所有皮肤通用：玻璃透明度越高越不透明；调到 0% 时完全透明，只保留内容，不再绘制底色、毛玻璃和边框。"},
        {L"多屏幕", L"按显示器名称记住位置，插拔显示器后尽量恢复原屏幕。"},
        {L"显示器", L"选择灵动岛停靠的显示器，可指定屏幕名称以保持多屏一致。"},
        {L"Dock 自动隐藏", L"Dock 的独立自动隐藏；灵动岛展开时会自动暂停，避免两个窗口互相争抢。"},
        {L"实时字幕模型", L"约 630MB 的离线识别模型；可检测缺失、查看下载进度、取消下载或失败后重试。"},
        {L"系统代理", L"需要代理访问翻译或模型下载时填写；留空跟随系统代理。"},
        {L"免打扰", L"开启后仍记录消息计数和历史，但不弹出提醒；专注期间也可临时启用。"},
        {L"恢复默认", L"只会重置当前页面对应的配置项，不影响其他页面和个人数据。"},
    };
    for (const auto& t : kTips)
        if (title.find(t.kw) != std::wstring::npos) return t.tip;
    return L"";
}

static std::wstring tipByConfigKey(const std::string& key) {
    static const struct {
        const char* key;
        const wchar_t* tip;
    } kKeyTips[] = {
        {"island.hide_fullscreen", L"全屏游戏或视频时自动隐藏灵动岛，健康提醒仍有效。"},
        {"island.glass_enabled",
         L"开启后实时模糊身后画面，更通透美观；关闭改用轻量半透明底，不再后台截屏与模糊，更省性能。"},
        {"island.glass_dynamic", L"关闭后只在展开 / 切页 / 换形状时采一帧背景，后台不再持续刷新，明显更省电。"},
        {"island.passthrough", L"鼠标穿透收起态灵动岛；右键菜单仍可用来关闭穿透，展开态不受影响。"},
        {"island.blur_fps", L"毛玻璃背景刷新帧率。越高越顺滑，但更耗电。"},
        {"island.collapse_delay_ms", L"鼠标离开后等待多久再收起；调大可以避免误收起。"},
        {"island.screen_name", L"多显示器时优先按显示器名称定位，避免插拔屏幕后跑到副屏。"},
        {"island.hidden_pages", L"只影响导航入口，不会删除你的数据。"},
        {"dock.z_mode", L"普通不置顶：被其他窗口自然遮挡；贴近桌面：位于普通窗口下方；始终置顶：总在最前。"},
        {"dock.auto_hide", L"鼠标离开后隐藏，靠近屏幕停靠边时自动呼出。"},
        {"dock.zoom_scale", L"悬停放大倍数，1.0× 等于关闭放大。高 DPI 下图标会按缩放比例换算。"},
        {"notify.dnd", L"专注期间暂时屏蔽通知弹出，结束后自动恢复。"},
        {"focus.dnd", L"专注期间暂时屏蔽通知弹出，结束后自动恢复。"},
        {"media.netease_log", L"读取网易云本地日志获得进度；不接入系统媒体控件的版本也能显示。"},
        {"camera.notify_on_start", L"仅在摄像头开始使用时提醒一次，停止使用不会重复打扰。"},
        {"camera.show_in_compact", L"使用期间收起态持续显示摄像头标识，直到确认停止使用。"},
        {"weather.api_key", L"留空会用免费的 Open-Meteo；填 OpenWeather Key 后改用 OpenWeather。"},
        {"todo.lead_min", L"提前多少分钟开始提醒。"},
        {"schedule.lead_min", L"提前多少分钟开始提醒。"},
        {"wireless.interval_s", L"扫描越频繁越耗电；一般 15 秒左右即可。"},
        {"island.show_perf", L"在收起态显示 CPU / 内存占用，会增加少量采样开销。"},
    };
    for (const auto& t : kKeyTips)
        if (key == t.key) return t.tip;
    return L"";
}

std::wstring Settings::tipFor(int id) {
    if (id >= 500 && id < 516)
        return kTabMeta[id - 500].desc ? std::wstring(kTabMeta[id - 500].desc) : L"";
    Act* a = findAct(id);
    if (!a) return L"";
    if (a->key == "reset_page")
        return L"只重置当前页面对应的配置段，不影响其他设置和个人数据；可先在「通用」里备份配置。";
    if (a->key == "icon_dialog") return L"给每个导航页面单独挑一个内置符号，或用你自己的 PNG / JPG / ICO 当图标。";
    std::wstring t = tipByConfigKey(a->key);
    if (!t.empty()) return t;
    if (!a->tip.empty()) return a->tip;
    return tipByTitle(a->title);
}

void Settings::hideTip() {
    bool was = tipVis_;
    tipId_ = 0;
    tipKey_.clear();
    tipPending_.clear();
    tipVis_ = false;
    tipShown_.clear();
    if (was) paint();
}

void Settings::hoverAt(float x, float y) {
    int hid = pick(x, y);
    std::string k;
    std::wstring pend;
    if (hid) {
        k = "#" + std::to_string(hid);
    } else {
        for (size_t i = 0; i < tipRects_.size(); ++i) {
            const Rect& r = tipRects_[i].first;
            if (x >= r.x && y >= r.y && x <= r.x + r.w && y <= r.y + r.h) {
                k = "row" + std::to_string(i);
                pend = tipRects_[i].second;
                break;
            }
        }
    }
    if (k != tipKey_) {
        bool was = tipVis_;
        tipKey_ = k;
        tipId_ = hid;
        tipPending_ = pend;
        tipVis_ = false;
        tipShown_.clear();
        tipHoverAt_ = GetTickCount64();
        if (was) paint();
    }
}

void Settings::drawBtns(const Row& r, float xRight, float cy) {
    float w = btnsWidth(r);
    float x = xRight - w;
    for (size_t i = 0; i < r.labels.size(); ++i) {
        float bw = gfx_.textWidth(r.labels[i], 12.0f, 500) + 28.f;
        std::string ak = i < r.actions.size() ? r.actions[i] : std::string();
        int id = addAct(KBtns, ak, 0, 0, 0, 1);
        drawButton(x, cy - 15, bw, 30, r.labels[i], (int)i == r.primary, id);
        x += bw + 8.f;
    }
}

void Settings::drawMiniArrow(float x, float y, bool up, bool hover, int id) {
    if (hover) gfx_.fillRounded(x, y, 26, 26, 6, rgba(0x787878, 0.12f));
    gfx_.strokeRounded(x, y, 26, 26, 6, 1.0f, rgba(0x787878, 0.38f));
    float cx = x + 13.f;
    float tipY = up ? y + 8.6f : y + 17.4f;
    float tailY = up ? y + 17.4f : y + 8.6f;
    float dy = up ? 3.4f : -3.4f;
    gfx_.polyline({D2D1::Point2F(cx, tailY), D2D1::Point2F(cx, tipY)}, 1.5f, pal_.text2);
    gfx_.polyline({D2D1::Point2F(cx - 3.8f, tipY + dy), D2D1::Point2F(cx, tipY),
                   D2D1::Point2F(cx + 3.8f, tipY + dy)},
                  1.5f, pal_.text2);
    hit(x, y, 26, 26, id);
}

void Settings::drawPageRow(const Row& r, float x, float y, float w, float& outH) {
    const float h = 44.f;
    outH = h;
    float xRight = x + w - ROW_PADX;
    float cy = y + h * 0.5f;
    bool enabled = true;
    for (auto& k : hiddenPages())
        if (k == r.pageKey) enabled = false;
    gfx_.text(r.title, x + ROW_PADX, y + (h - 20.f) * 0.5f, w - ROW_PADX * 2 - controlWidth(r) - 16.f,
              20.f, 13.5f, 500, pal_.text1, 0, 1);

    float tgX = xRight - 44.f;
    int idT = addAct(KPageRow, r.pageKey, 0, 0, 0, 1);
    if (Act* a = findAct(idT)) a->action = L"toggle";
    drawToggle(tgX, cy - 12.f, enabled, idT);

    float dnX = tgX - 8.f - 26.f;
    float upX = dnX - 6.f - 26.f;
    int idD = addAct(KPageRow, r.pageKey, 0, 0, 0, 1);
    if (Act* a = findAct(idD)) a->action = L"down";
    drawMiniArrow(dnX, cy - 13.f, false, false, idD);
    int idU = addAct(KPageRow, r.pageKey, 0, 0, 0, 1);
    if (Act* a = findAct(idU)) a->action = L"up";
    drawMiniArrow(upX, cy - 13.f, true, false, idU);
}

void Settings::drawPreviewBanner(float x, float y, float w) {
    const float ph = 34.f;
    float py = y + 9.f;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t tb[16];
    swprintf(tb, 16, L"%02d:%02d", st.wHour, st.wMinute);

    Color wt = white(1.0f);
    float icy = py + ph * 0.5f;

    int pct = 86;
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps) && ps.BatteryLifePercent != 255) pct = (int)ps.BatteryLifePercent;
    wchar_t bb[16];
    swprintf(bb, 16, L"%d%%", pct);

    // 胶囊宽度随内容自适应（同原版预览条）
    const float sunW = 12.f, headW = 13.f, batIW = 15.f, iconGap = 4.f;
    float tw = gfx_.textWidth(tb, 13.0f, 600);
    float tempW = gfx_.textWidth(L"14°", 11.5f, 500);
    float wpW = gfx_.textWidth(L"41%", 11.0f, 600);
    float batW = gfx_.textWidth(bb, 11.0f, 600);
    float items = tw + (sunW + iconGap + tempW) + (headW + iconGap + wpW) +
                  (batIW + iconGap + batW);
    const float pad = 14.f, gap = 24.f;
    float pw = items + pad * 2.f + gap * 3.f;
    float px = x + (w - pw) * 0.5f;
    gfx_.fillRounded(px, py, pw, ph, 17.f, rgba(0x949497, 1.0f));
    float cx = px + pad;

    gfx_.text(tb, cx, py, tw, ph, 13.0f, 600, wt, 0, 1);
    cx += tw + gap;

    // 天气：小太阳
    gfx_.fillCircle(cx + 5.f, icy, 3.2f, wt);
    for (int i = 0; i < 6; ++i) {
        float a = (float)i * 3.1415926f / 3.0f;
        gfx_.polyline({D2D1::Point2F(cx + 5.f + 4.3f * std::cos(a), icy + 4.3f * std::sin(a)),
                       D2D1::Point2F(cx + 5.f + 5.9f * std::cos(a), icy + 5.9f * std::sin(a))},
                      1.1f, wt);
    }
    gfx_.text(L"14°", cx + sunW + iconGap, py, tempW, ph, 11.5f, 500, wt, 0, 1);
    cx += sunW + iconGap + tempW + gap;

    // 无线设备：耳机
    {
        std::vector<D2D1_POINT_2F> arc;
        for (int i = 0; i <= 14; ++i) {
            float a = 3.1415926f + (float)i / 14.0f * 3.1415926f;
            arc.push_back(D2D1::Point2F(cx + 5.f + 5.2f * std::cos(a), icy + 5.2f * std::sin(a)));
        }
        gfx_.polyline(arc, 1.3f, wt);
        gfx_.fillRounded(cx - 0.6f, icy + 1.6f, 3.0f, 5.0f, 1.4f, wt);
        gfx_.fillRounded(cx + 7.2f, icy + 1.6f, 3.0f, 5.0f, 1.4f, wt);
    }
    gfx_.text(L"41%", cx + headW + iconGap, py, wpW, ph, 11.0f, 600, rgba(0xCBDF7E), 0, 1);
    cx += headW + iconGap + wpW + gap;

    // 电脑电量：电池
    gfx_.strokeRounded(cx, icy - 4.4f, 13.4f, 8.8f, 2.4f, 1.1f, wt);
    gfx_.fillRounded(cx + 14.f, icy - 2.f, 1.8f, 4.f, 0.9f, wt);
    float iw = (std::max)(1.4f, 10.4f * (float)pct / 100.0f);
    gfx_.fillRounded(cx + 1.5f, icy - 2.9f, iw, 5.8f, 1.2f, rgba(0x7BE58C));
    gfx_.text(bb, cx + batIW + iconGap, py, batW, ph, 11.0f, 600, rgba(0x7BE58C), 0, 1);

    gfx_.text(L"上方胶囊实时预览收起态显示的组件；左右停靠时将自动转为竖向紧凑排列", x + 8.f, y + 60.f,
              w - 16.f, 16.f, 11.5f, 400, pal_.text3, 1, 1);
}


float Settings::rowHeight(const Row& r, float innerW) {
    if (r.kind == KUpdateBar) return 46.f + 20.f;
    if (r.kind == KPageRow) return 44.f;
    if (r.kind == KHint) return 40.f;
    if (r.kind == KModelRow || r.kind == KLhmRow) return 82.f;
    float titleH = 20.f;
    float cw = controlWidth(r);
    float tw = innerW - ROW_PADX * 2 - (cw > 0 ? cw + 16.f : 0.f);
    tw = (std::max)(80.f, tw);
    float subH = 0;
    if (!r.sub.empty()) {
        float full = gfx_.textWidth(r.sub, 11.5f, 400);
        float lines = (std::max)(1.f, ceilf(full / tw));
        subH = 2.f + lines * 16.f;
    }
    return ROW_PADY * 2 + titleH + subH;
}

float Settings::controlWidth(const Row& r) {
    switch (r.kind) {
        case KToggle: return 44.f;
        case KToggleNum: return 44.f;
        case KModelRow: return 344.f;
        case KLhmRow: return 344.f;
        case KAnkiStatus: return 336.f;
        case KSeg: return segWidth(r);
        case KField: return r.w > 0 ? r.w : 240.f;
        case KCombo: {
            float w = r.w > 0 ? r.w : 220.f;
            if (!r.tail.empty()) w += gfx_.textWidth(r.tail, 12.0f, 500) + 34.f;
            return w;
        }
        case KStepper: {
            float boxW = 84.f;
            if (!r.suffix.empty())
                boxW = (std::max)(84.0f, gfx_.textWidth(L"9999", 12.5f, 500) +
                                             gfx_.textWidth(r.suffix, 11.5f, 500) + 26.f);
            return 28.f + 6.f + boxW + 6.f + 28.f;
        }
        case KSlider: {
            float w = r.w > 0 ? r.w : 180.f;
            if (r.fmt) w += (r.fmt == 2 ? 46.f : 50.f) + 10.f;
            if (!r.tail.empty()) w += 10.f + gfx_.textWidth(r.tail, 12.0f, 500) + 28.f;
            return w;
        }
        case KPageRow: return 26.f + 6.f + 26.f + 8.f + 44.f;
        case KStepPair: {
            float s1 = 28.f + 6.f + stepBoxWidth(r.suffix) + 6.f + 28.f;
            float s2 = 28.f + 6.f + stepBoxWidth(r.suffix2) + 6.f + 28.f;
            return s1 + 10.f + gfx_.textWidth(L"至", 12.0f, 500) + 4.f + s2;
        }
        case KFieldPair: {
            float fw = r.w > 0 ? r.w : 84.f;
            return fw * 2.f + gfx_.textWidth(L"至", 12.0f, 500) + 6.f + 16.f;
        }
        case KFieldBtns: {
            float fw = r.w > 0 ? r.w : 220.f;
            return fw + 6.f + gfx_.textWidth(L"浏览", 12.0f, 500) + 28.f + 6.f +
                   gfx_.textWidth(L"自动识别", 12.0f, 500) + 28.f;
        }
        case KSliderEdge: {
            float w = r.w > 0 ? r.w : 180.f;
            return 32.f + 8 + w + 8 + 32.f + 8 + gfx_.textWidth(r.tail, 12.0f, 500) + 28.f;
        }
        case KBtns: return btnsWidth(r);
        case KColorPick: return 52.f + 8.f + 64.f + 8.f + 64.f;
        case KColorPickSingle: return 46.f + 8.f + 104.f;
        default: return 0.f;
    }
}

void Settings::drawRow(const Row& r, float x, float y, float w, float& outH) {
    size_t actStart = acts_.size();
    auto finishTips = [&](float rh) {
        for (size_t i = actStart; i < acts_.size(); ++i) {
            acts_[i].title = r.title;
            if (acts_[i].tip.empty()) acts_[i].tip = tipByTitle(r.title);
        }
        std::wstring tp = tipByConfigKey(r.key);
        if (tp.empty()) tp = tipByTitle(r.title);
        if (!tp.empty() && rh > 1.f) tipRects_.push_back({Rect{x, y, w, rh}, tp});
    };
    if (r.kind == KUpdateBar) {
        drawUpdateBar(x, y, w, outH);
        finishTips(outH);
        return;
    }
    if (r.kind == KPageRow) {
        drawPageRow(r, x, y, w, outH);
        finishTips(outH);
        return;
    }
    if (r.kind == KHint) {
        outH = 40.f;
        gfx_.text(r.title, x + ROW_PADX, y + (40.f - 18.f) * 0.5f, w - ROW_PADX * 2, 18.f, 12.5f,
                  400, pal_.text2, 0, 1);
        return;
    }
    float h = rowHeight(r, w);
    float cw = controlWidth(r);
    float noteW = 0.f;
    if (r.kind == KNone && !r.note.empty())
        noteW = (std::min)(gfx_.textWidth(r.note, 12.5f, 400), (std::max)(160.f, w * 0.52f));
    float tw = w - ROW_PADX * 2 - (cw > 0 ? cw + 16.f : 0.f) - (noteW > 0 ? noteW + 14.f : 0.f);
    tw = (std::max)(80.f, tw);
    float cy = y + h * 0.5f;
    float xRight = x + w - ROW_PADX;

    gfx_.text(r.title, x + ROW_PADX, y + ROW_PADY, tw, 20.f, 13.5f, 500, pal_.text1, 0, 1);
    if (!r.sub.empty()) {
        float sh = h - ROW_PADY * 2 - 20.f;
        gfx_.text(r.sub, x + ROW_PADX, y + ROW_PADY + 20.f, tw, sh, 11.5f, 400, pal_.text2, 0, 0,
                  true);
    }

    switch (r.kind) {
        case KToggle: {
            int id = addAct(KToggle, r.key, 0, 0, 0, 1);
            bool tgOn = getBool(r.key.c_str(), toggleDefault(r.key.c_str()));
            if (r.key == "app.autostart") tgOn = autostartEnabled();
            if (r.key.rfind("notify.mute.", 0) == 0) {
                auto ml = strList("notify.muted_apps");
                std::string kind = r.key.substr(12);
                tgOn = std::find(ml.begin(), ml.end(), kind) != ml.end();
            }
            drawToggle(xRight - 44, cy - 12, tgOn, id);
            break;
        }
        case KToggleNum: {
            double v = getNum(r.key.c_str(), 0);
            bool on = false;
            if (r.key == "island.fps_idle") on = v <= 36.001;
            else if (r.key == "island.fps_media") on = v <= 45.001;
            else if (r.key == "island.fps_active") on = v >= 50.0;
            else on = v > 0.0;
            int id = addAct(KToggleNum, r.key, r.onVal, r.offVal, 0, 1);
            drawToggle(xRight - 44, cy - 12, on, id);
            break;
        }
        case KModelRow: {
            LiveModelInfo mi;
            if (liveModelFn_) mi = liveModelFn_();
            std::wstring txt;
            Color col = pal_.text1;
            const Color okC{0.18f, 0.72f, 0.40f, 1.f}, warnC{0.90f, 0.60f, 0.16f, 1.f},
                        dangerC{0.90f, 0.30f, 0.30f, 1.f};
            bool ready = mi.ready, downloading = mi.downloading;
            if (downloading) {
                int pct = (std::max)(0, (std::min)(100, mi.progress / 10));
                txt = L"正在下载 " + std::to_wstring(pct) + L"%";
                col = pal_.text2;
            } else if (mi.error.size() && !ready) {
                txt = L"下载未完成：" + mi.error;
                col = dangerC;
            } else if (ready) {
                wchar_t b[64];
                swprintf(b, 64, L"已就绪 · 约 %d MB", mi.totalMb);
                txt = b;
                col = okC;
            } else {
                wchar_t b[96];
                swprintf(b, 96, L"未安装（缺 %d 个文件，约 %d MB）", mi.missingCount, mi.missingMb);
                txt = b;
                col = warnC;
            }
            std::wstring dlLabel = downloading ? L"取消下载" : (ready ? L"已安装" : L"下载模型");
            float dlW = gfx_.textWidth(dlLabel, 12.0f, 500) + 28.f;
            float dlX = xRight - dlW;
            if (ready) {
                gfx_.fillRounded(dlX, cy - 15, dlW, 30, 8, pal_.segBg);
                gfx_.strokeRounded(dlX, cy - 15, dlW, 30, 8, 1.0f, pal_.border);
                gfx_.text(dlLabel, dlX, cy - 15, dlW, 30, 12.0f, 500, pal_.text3, 1, 1);
            } else {
                int did = addAct(KBtns, "model_dl", 0, 0, 0, 1);
                drawButton(dlX, cy - 15, dlW, 30, dlLabel, true, did);
            }
            float chkW = gfx_.textWidth(L"检测", 12.0f, 500) + 28.f;
            float chkX = dlX - 8.f - chkW;
            int cid = addAct(KBtns, "model_check", 0, 0, 0, 1);
            drawButton(chkX, cy - 15, chkW, 30, L"检测", false, cid);
            float stW = 344.f - (chkW + dlW + 16.f);
            gfx_.text(elide(txt, stW, 12.0f, 500), chkX - 8.f - stW, cy - 10, stW, 20.f, 12.0f, 500, col, 2, 1);
            break;
        }
        case KLhmRow: {
            LhmStatus ls = lhmGetStatus();
            std::wstring txt;
            Color col = pal_.text1;
            const Color okC{0.18f, 0.72f, 0.40f, 1.f}, warnC{0.90f, 0.60f, 0.16f, 1.f};
            if (ls.downloading) {
                txt = L"正在下载组件…（约 6 MB）";
                col = pal_.text2;
            } else if (ls.installed) {
                txt = L"已安装 · 点击启动后显示 CPU 温度";
                col = okC;
            } else {
                txt = L"未安装（约 6 MB）";
                col = warnC;
            }
            std::wstring lbl = ls.downloading ? L"下载中…" : (ls.installed ? L"启动" : L"下载组件");
            float bw = gfx_.textWidth(lbl, 12.0f, 500) + 28.f;
            float bx = xRight - bw;
            if (ls.downloading) {
                gfx_.fillRounded(bx, cy - 15, bw, 30, 8, pal_.segBg);
                gfx_.strokeRounded(bx, cy - 15, bw, 30, 8, 1.0f, pal_.border);
                gfx_.text(lbl, bx, cy - 15, bw, 30, 12.0f, 500, pal_.text3, 1, 1);
            } else {
                int aid = addAct(KBtns, ls.installed ? "lhm_start" : "lhm_dl", 0, 0, 0, 1);
                drawButton(bx, cy - 15, bw, 30, lbl, true, aid);
            }
            float stW = 344.f - (bw + 8.f);
            gfx_.text(elide(txt, stW, 12.0f, 500), bx - 8.f - stW, cy - 10, stW, 20.f, 12.0f, 500, col,
                      2, 1);
            break;
        }
        case KAnkiStatus: {
            int total = 0, todo = 0;
            if (learnInfoFn_) {
                auto pr = learnInfoFn_();
                total = pr.first;
                todo = pr.second;
            }
            std::wstring txt;
            Color col = pal_.text1;
            if (!ankiStatus_.empty()) {
                txt = ankiStatus_;
                if (ankiStatusKind_ == 1) col = Color{0.18f, 0.72f, 0.40f, 1.f};
                else if (ankiStatusKind_ == 2) col = pal_.text2;
                else if (ankiStatusKind_ == 3) col = Color{0.90f, 0.30f, 0.30f, 1.f};
            } else if (total <= 0) {
                txt = L"单词本还是空的";
                col = pal_.text2;
            } else if (todo > 0) {
                txt = std::to_wstring(total) + L" 条生词 · " + std::to_wstring(todo) + L" 条待推送";
            } else {
                txt = std::to_wstring(total) + L" 条生词 · 已全部推送";
            }
            std::wstring pushLabel = L"推送未同步";
            float pushW = gfx_.textWidth(pushLabel, 12.0f, 500) + 28.f;
            float pushX = xRight - pushW;
            int pid = addAct(KBtns, "anki_push", 0, 0, 0, 1);
            drawButton(pushX, cy - 15, pushW, 30, pushLabel, true, pid);
            std::wstring testLabel = L"测试连接";
            float testW = gfx_.textWidth(testLabel, 12.0f, 500) + 28.f;
            float testX = pushX - 8.f - testW;
            int tid = addAct(KBtns, "anki_test", 0, 0, 0, 1);
            drawButton(testX, cy - 15, testW, 30, testLabel, false, tid);
            float stW = 336.f - (testW + pushW + 16.f);
            gfx_.text(elide(txt, stW, 12.0f, 500), testX - 8.f - stW, cy - 10, stW, 20.f, 12.0f, 500, col, 2, 1);
            break;
        }
        case KSeg: drawSeg(r, xRight, cy); break;
        case KField: {
            int id = addAct(KField, r.key, 0, 0, 0, 1);
            Act* a = findAct(id);
            if (a) a->numeric = r.numeric;
            bool focused = (editId_ == id);
            std::wstring text;
            if (focused) {
                text = editBuf_;
                if (r.password && !text.empty())
                    text = std::wstring((std::min)(text.size(), (size_t)24), L'•');
            } else if (r.numeric) {
                wchar_t buf[32];
                swprintf(buf, 32, L"%d", (int)llround(getNum(r.key.c_str(), 0)));
                text = buf;
            } else if (r.password) {
                std::wstring raw = fieldVal(r.key);
                text = raw.empty() ? L"" : std::wstring((std::min)(raw.size(), (size_t)24), L'•');
            } else {
                text = fieldVal(r.key);
            }
            float fw = r.w > 0 ? r.w : 240.f;
            drawField(xRight - fw, cy - 15, fw, text, id, focused);
            if (text.empty() && !focused && !r.note.empty())
                gfx_.text(r.note, xRight - fw + 10, cy - 15, fw - 20, 30, 12.0f, 400, pal_.text3,
                          0, 1);
            break;
        }
        case KCombo: {
            float fw = r.w > 0 ? r.w : 220.f;
            bool fetchBtn = std::string(r.tailAction) == "fetch_models";
            bool fetching = fetchBtn && fetchingModels_;
            std::wstring tailLbl = fetching ? std::wstring(L"抓取中") : r.tail;
            float tailW = tailLbl.empty() ? 0.f : gfx_.textWidth(tailLbl, 12.0f, 500) + 28.f;
            float fx = xRight - fw - (tailW > 0 ? tailW + 8.f : 0.f);
            if (std::string(r.key) == "translate.model") {
                modelComboX_ = fx;
                modelComboY_ = cy + 15.f + 4.f;
                modelComboW_ = fw;
            }
            int id = addAct(KCombo, r.key, 0, 0, 0, 1);
            Act* a = findAct(id);
            if (a) {
                a->vals = r.vals;
                a->labels = r.labels;
                a->r = {fx, cy - 15, fw, 30};
            }
            std::wstring val = getStr(r.key.c_str(), "");
            std::wstring text;
            if (!r.labels.empty() && !r.vals.empty()) {
                for (size_t i = 0; i < r.vals.size(); ++i) {
                    if (r.vals[i] == val && i < r.labels.size()) {
                        text = r.labels[i];
                        break;
                    }
                }
            }
            if (text.empty()) text = val;
            if (text.empty() && !r.labels.empty()) text = r.labels[0];
            float fh = 30.f;
            gfx_.fillRounded(fx, cy - fh / 2, fw, fh, 8, pal_.input);
            gfx_.strokeRounded(fx, cy - fh / 2, fw, fh, 8, 1.0f, pal_.border);
            gfx_.text(elide(text, fw - 34, 12.0f, 400), fx + 10, cy - fh / 2, fw - 34, fh, 12.0f,
                      400, pal_.text1, 0, 1);
            // 箭头
            float chevX = fx + fw - 12, chevY = cy - 1;
            gfx_.polyline({D2D1::Point2F(chevX - 3.6f, chevY - 1.8f),
                           D2D1::Point2F(chevX, chevY + 1.8f),
                           D2D1::Point2F(chevX + 3.6f, chevY - 1.8f)},
                          1.6f, pal_.text3);
            hit(fx, cy - fh / 2, fw, fh, id);
            if (tailW > 0) {
                if (fetching) {
                    gfx_.fillRounded(xRight - tailW, cy - 15, tailW, 30, 8, pal_.card);
                    gfx_.text(tailLbl, xRight - tailW, cy - 15, tailW, 30, 12.0f, 500, pal_.text3, 1, 1);
                } else {
                    drawButton(xRight - tailW, cy - 15, tailW, 30, tailLbl, false,
                               addAct(KBtns, r.tailAction, 0, 0, 0, 1));
                }
            }
            break;
        }
        case KStepper: drawStepper(r, xRight, cy); break;
        case KStepPair: drawStepperPair(r, xRight, cy); break;
        case KFieldPair: drawFieldPair(r, xRight, cy); break;
        case KFieldBtns: drawFieldBtns(r, xRight, cy); break;
        case KSlider: drawSlider(r, xRight, cy); break;
        case KSliderEdge: drawSliderEdge(r, xRight, cy); break;
        case KBtns: drawBtns(r, xRight, cy); break;
        case KColorPick: {
            // 渐变预览 chip 52×22 + 「起始色」「结束色」两个按钮（对齐原版 settings.py 自定义皮肤块）
            const float chipW = 52.f, chipH = 22.f, btnW = 64.f, btnH = 26.f, gap = 8.f;
            float x0 = xRight - (chipW + gap + btnW + gap + btnW);
            float cx0 = x0, cy0 = cy - chipH * 0.5f;
            unsigned c1 = 0x3B82F6u, c2 = 0;
            if (!themeParseHex(wtoUtf8(getStr("skin.custom.accent", "#3b82f6")), c1)) c1 = 0x3B82F6u;
            bool has2 = themeParseHex(wtoUtf8(getStr("skin.custom.accent2", "")), c2);
            bool grad = getBool("skin.custom.gradient", true);
            unsigned c2f = has2 ? c2 : themeAutoSecond(c1);
            auto colOf = [](unsigned rgb, float a) {
                return Color{(float)((rgb >> 16) & 0xFF) / 255.f, (float)((rgb >> 8) & 0xFF) / 255.f,
                             (float)(rgb & 0xFF) / 255.f, a};
            };
            gfx_.fillRounded(cx0, cy0, chipW, chipH, 6, colOf(c1, 1.f));
            if (grad) {
                gfx_.pushRoundedClip(cx0, cy0, chipW, chipH, 6);
                const int N = 26;
                for (int i = 0; i < N; ++i) {
                    float t = ((float)i + 0.5f) / (float)N;
                    auto mix = [&](int sh) {
                        float a = (float)((c1 >> sh) & 0xFF), b = (float)((c2f >> sh) & 0xFF);
                        return (a + (b - a) * t) / 255.f;
                    };
                    gfx_.fillRect(cx0 + chipW * (float)i / (float)N, cy0, chipW / (float)N + 0.6f, chipH,
                                  Color{mix(16), mix(8), mix(0), 1.f});
                }
                gfx_.popRoundedClip();
            }
            gfx_.strokeRounded(cx0, cy0, chipW, chipH, 6, 1.f, pal_.border);
            drawButton(x0 + chipW + gap, cy - btnH * 0.5f, btnW, btnH, L"起始色", false,
                       addAct(KBtns, "cp_start", 0, 0, 0, 1));
            drawButton(x0 + chipW + gap + btnW + gap, cy - btnH * 0.5f, btnW, btnH, L"结束色", false,
                       addAct(KBtns, "cp_end", 0, 0, 0, 1));
            break;
        }
        case KColorPickSingle: {
            // 单色 chip 46×22 + 「选择颜色…」按钮（实时字幕悬浮窗字内色 / 字边框颜色）
            const float chipW = 46.f, chipH = 22.f, btnW = 104.f, btnH = 26.f, gap = 8.f;
            float x0 = xRight - (chipW + gap + btnW);
            std::string key = r.key;
            unsigned rgb = 0xFFFFFFu;
            if (!themeParseHex(wtoUtf8(getStr(key.c_str(), "#FFFFFF")), rgb)) rgb = 0xFFFFFFu;
            Color cc{(float)((rgb >> 16) & 0xFF) / 255.f, (float)((rgb >> 8) & 0xFF) / 255.f,
                     (float)(rgb & 0xFF) / 255.f, 1.f};
            gfx_.fillRounded(x0, cy - chipH * 0.5f, chipW, chipH, 11.f, cc);
            gfx_.strokeRounded(x0, cy - chipH * 0.5f, chipW, chipH, 11.f, 1.f, pal_.border);
            drawButton(x0 + chipW + gap, cy - btnH * 0.5f, btnW, btnH, L"选择颜色…", false,
                       addAct(KBtns, ("cpov:" + key).c_str(), 0, 0, 0, 1));
            break;
        }
        default: {
            if (!r.note.empty() && noteW > 0.f)
                gfx_.text(elide(r.note, noteW, 12.5f, 400), x + w - ROW_PADX - noteW, y, noteW, h, 12.5f,
                          400, pal_.text2, 2, 1);
            break;
        }
    }
    finishTips(h);
    outH = h;
}

void Settings::layoutAndDraw() {
    hits_.clear();
    tipRects_.clear();
    acts_.clear();
    idSeq_ = 1000;
    const Pal& p = pal_;

    gfx_.fillRect(0, 0, (float)w_, (float)h_, p.sidebar);

    // ---- 侧栏：严格对齐 Python settings.py：常用设置 / 高级设置 / 开发与诊断 三组，198px 宽 ----
    float ny = 14.f;
    for (int cc = 0; cc <= 2; ++cc) {
        // 分组标题（11 Medium text3，padding 8/3/8/8）
        gfx_.text(kCatTitles[cc], NAV_PADX + 8, ny + GROUP_TOP, SIDEW - NAV_PADX * 2 - 16, 15.f, 11.0f, 500,
                  p.text3, 0, 1);
        ny += GROUP_H + NAV_GAP;
        for (int oi = 0; oi < 16; ++oi) {
            int i = kTabOrder[oi];
            if (kTabMeta[i].cat != cc) continue;
            bool on = (i == tab_);
            float nx = NAV_PADX, nw = SIDEW - NAV_PADX * 2;
            if (on) gfx_.fillRounded(nx, ny, nw, NAV_H, 8, p.navOn);
            gfx_.text(kNav[i].title, nx + 12, ny, nw - 24, NAV_H, 13.0f, 500,
                      on ? p.text1 : p.navText, 0, 1);
            hit(nx, ny, nw, NAV_H, 500 + i);
            ny += NAV_H + NAV_GAP;
        }
    }
    gfx_.fillRect(SIDEW - 1, 0, 1, (float)h_, p.border);

    // ---- 内容区 ----
    float cx = SIDEW + PAGE_PAD + 2.f;
    float cw = (float)w_ - cx - PAGE_PAD + 2.f;
    Page pg = pageData(tab_);

    gfx_.fillRect(SIDEW, 0, (float)w_ - SIDEW, (float)h_, p.content);
    gfx_.pushClip(SIDEW, 0, (float)w_ - SIDEW, (float)h_);

    float py = PAGE_TOP - scrollY_;
    const TabMeta& tm = kTabMeta[tab_];
    float btnW = 0;
    if (tm.sections[0]) {
        // 「恢复本页默认值」按钮（只重置当前页对应配置段）
        btnW = gfx_.textWidth(L"恢复本页默认值", 12.0f, 500) + 28.f;
        drawButton(cx + cw - btnW, py + (HDR_H - 30.f) / 2.f, btnW, 30.f, L"恢复本页默认值", false,
                   addAct(KBtns, "reset_page", 0, 0, 0, 1));
    }
    gfx_.text(pg.title, cx, py, cw - btnW - 12.f, HDR_H, 20.0f, 700, p.text1, 0, 1);
    py += HDR_H + HDR_GAP;
    if (tm.desc && tm.desc[0]) {
        // 页面说明（原版 settings_meta desc：text2 12.5 自动折行，padding-bottom 6）
        const float dw = cw - 4.f, dlh = 19.f;
        std::wstring cur;
        int nLines = 0;
        auto flush = [&]() {
            gfx_.text(cur, cx + 2, py + (float)nLines * dlh, dw, dlh, 12.5f, 400, p.text2, 0, 1);
            ++nLines;
            cur.clear();
        };
        for (wchar_t ch : std::wstring(tm.desc)) {
            if (!cur.empty() && gfx_.textWidth(cur + ch, 12.5f, 400) > dw) flush();
            cur.push_back(ch);
        }
        if (!cur.empty()) flush();
        py += (float)nLines * dlh + 6.f + HDR_GAP;
    }

    for (const Block& b : pg.blocks) {
        if (b.kind == 0) {
            drawSectionLabel(b.text, cx, py, cw);
            py += LBL_H + LBL_GAP;
        } else if (b.kind == 2) {
            gfx_.text(b.text, cx + 4, py + 4, cw - 8, 16.f, 11.0f, 500, p.text3, 0, 1);
            py += 4 + 16 + 4;
        } else if (b.kind == 3) {
            gfx_.text(b.text, cx + 4, py + 2, cw - 8, 36.f, 11.5f, 400, p.text3, 0, 0, true);
            py += 34.f;
        } else if (b.kind == 4) {
            drawCard(cx, py, cw, 84.f);
            drawPreviewBanner(cx, py, cw);
            py += 84.f + CARD_GAP;
        } else if (b.kind == 5) {
            gfx_.text(b.text, cx + 2, py, cw - 4, 16.f, 11.5f, 400, p.text3, 0, 1);
            py += 16.f + 8.f;
        } else if (b.kind == 6) {
            gfx_.text(b.text, cx + 4, py + 2, cw - 8, 18.f, 11.5f, 400, p.text2, 0, 1);
            py += 22.f;
        } else if (b.kind == 7) {
            // 诊断只读文本视图（原版 QPlainTextEdit + Consolas）：按宽度折行后绘制在卡片里
            const float px = 11.5f, lineH = 18.f, viewW = cw - 34.f;
            std::vector<std::wstring> lines;
            size_t start = 0;
            const std::wstring& text = b.text;
            while (start <= text.size()) {
                size_t nl = text.find(L'\n', start);
                std::wstring ln = text.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
                if (ln.empty()) {
                    lines.push_back(L"");
                } else {
                    std::wstring cur;
                    for (wchar_t ch : ln) {
                        if (!cur.empty() && gfx_.textWidth(cur + ch, px, 400) > viewW) {
                            lines.push_back(cur);
                            cur.clear();
                        }
                        cur.push_back(ch);
                    }
                    if (!cur.empty()) lines.push_back(cur);
                }
                if (nl == std::wstring::npos) break;
                start = nl + 1;
            }
            float vh = (std::max)(360.f, (float)lines.size() * lineH + 28.f);
            drawCard(cx, py, cw, vh);
            gfx_.pushClip(cx + 2, py + 2, cw - 4, vh - 4);
            for (size_t i = 0; i < lines.size(); ++i)
                gfx_.text(lines[i], cx + 16, py + 12 + (float)i * lineH, viewW, lineH, px, 400, p.text2, 0, 1);
            gfx_.popClip();
            py += vh + CARD_GAP;
        } else if (b.kind == 13) {
            // 诊断页顶栏卡片：左侧标题+最近刷新时间，右侧按钮组
            const float cardH = 62.f;
            drawCard(cx, py, cw, cardH);
            const float cy = py + cardH * 0.5f;
            gfx_.text(L"运行状态总览", cx + ROW_PADX, py + 10.f, cw * 0.4f, 20.f, 13.5f, 500, p.text1, 0, 1);
            if (!diagTime_.empty())
                gfx_.text(diagTime_, cx + ROW_PADX, py + 35.f, 300.f, 18.f, 11.5f, 400, p.text3, 0, 1);
            const std::wstring l1 = L"刷新诊断", l2 = diagCopied_ ? L"已复制" : L"复制诊断信息",
                              l3 = L"导出诊断信息";
            const float b1w = 96.f;
            const float b2w = (std::max)(110.f, gfx_.textWidth(L"复制诊断信息", 12.f, 500) + 28.f);
            const float b3w = (std::max)(110.f, gfx_.textWidth(l3, 12.f, 500) + 28.f);
            const float gapb = 8.f;
            float sx = cx + cw - ROW_PADX - (b1w + gapb + b2w + gapb + b3w);
            int id1 = addAct(KBtns, "diag_refresh", 0, 0, 0, 1);
            drawButton(sx, cy - 15.f, b1w, 30.f, l1, false, id1);
            int id2 = addAct(KBtns, "diag_copy", 0, 0, 0, 1);
            drawButton(sx + b1w + gapb, cy - 15.f, b2w, 30.f, l2, true, id2);
            int id3 = addAct(KBtns, "diag_export", 0, 0, 0, 1);
            drawButton(sx + b1w + gapb + b2w + gapb, cy - 15.f, b3w, 30.f, l3, true, id3);
            py += cardH + CARD_GAP;
        } else if (b.kind == 12) {
            // 摄像头检测状态卡（原版 status_wrap：状态 / 最近检测 / 检测方式说明 / 立即检测，单卡片无行分隔线）
            CameraSnapshot d = cameraFn_ ? cameraFn_() : camera::readOnceCached();
            auto wrap = [&](const std::wstring& text, float width, float px, int weight, float lineH) {
                // 返回折行结果（用于卡片高度预估与绘制一致）
                std::vector<std::wstring> out;
                if (text.empty()) return out;
                std::wstring cur;
                for (size_t i = 0; i < text.size();) {
                    // 英文字符串（ConsentStore\webcam 等）尽量不在单词中间断开
                    size_t j = i + 1;
                    while (j < text.size() && (unsigned)text[j] < 128 && text[j] != L' ' && text[j] != L'\\' &&
                           text[j] != L'/' && text[j] != L'\n')
                        ++j;
                    std::wstring tok = text.substr(i, j - i);
                    if (!cur.empty() && gfx_.textWidth(cur + tok, px, weight) > width) {
                        // 中文避头尾：句末标点不能单独落到下一行，带上上一字一起换行
                        if (tok.size() == 1 && std::wstring(L"，。；：！？、）》】」』”’").find(tok[0]) != std::wstring::npos &&
                            cur.size() > 1) {
                            std::wstring carry(1, cur.back());
                            cur.pop_back();
                            out.push_back(cur);
                            cur = carry + tok;
                            i = j;
                            continue;
                        }
                        out.push_back(cur);
                        cur.clear();
                    }
                    if (gfx_.textWidth(tok, px, weight) > width) {
                        for (wchar_t ch : tok) {
                            if (!cur.empty() && gfx_.textWidth(cur + ch, px, weight) > width) {
                                out.push_back(cur);
                                cur.clear();
                            }
                            cur.push_back(ch);
                        }
                    } else {
                        cur += tok;
                    }
                    i = j;
                }
                if (!cur.empty()) out.push_back(cur);
                return out;
            };
            const std::wstring stTxt = L"当前状态：" + camera::stateText(d, false, false);
            const bool inUse = d.state == L"in_use", unused = d.state == L"unused";
            const Color stCol = inUse ? Color{0.86f, 0.27f, 0.27f, 1.f}
                                : unused ? Color{0.16f, 0.66f, 0.36f, 1.f}
                                         : Color{0.88f, 0.58f, 0.14f, 1.f};
            auto fmtTime = [](double ts) -> std::wstring {
                std::time_t tt = (std::time_t)ts;
                struct tm tmv {};
                localtime_s(&tmv, &tt);
                wchar_t b[16];
                swprintf(b, 16, L"%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
                return b;
            };
            const float innerW = cw - 32.f;
            const float stateH = 20.f, detailLH = 17.f, btnH = 28.f;
            const std::wstring wm = d.watchMode.empty() ? L"未启动" : d.watchMode;
            const std::wstring runTxt = (cameraFn_ && d.supported) ? L"监控中" : L"未运行";
            std::wstring detail = L"最近检测：" + (d.lastCheck > 0.0 ? fmtTime(d.lastCheck) : L"—") +
                                  L" · 更新方式：" + wm + L" · " + runTxt;
            if (d.lastChange > 0.0) detail += L" · 最近变化：" + fmtTime(d.lastChange);
            if (!getBool("camera.enabled", true)) detail += L" · 提醒开关已关闭（检测仍继续）";
            const bool mfMode = wm.find(L"Media Foundation") != std::wstring::npos;
            const std::wstring capTxt =
                !d.supported
                    ? L"检测能力限制：当前 Windows 环境未提供可用的摄像头活动接口或使用记录，"
                      L"无法可靠检测摄像头开关；状态会明确显示为“检测不可用”，不会伪造成“未使用”。"
                    : (mfMode
                           ? L"检测方式：Media Foundation 传感器活动通知（由系统媒体管线报告正在取流的应用），"
                             L"不打开摄像头、不采集或保存画面、不录制、不上传。"
                             L"兼容性：Windows 10 2004 及以上 / Windows 11（含 26H2）；USB 与内置摄像头均由系统统一记录。"
                             L"应用身份按进程映射为可读名称，无法获取时显示 PID。"
                           : L"检测方式：只读 Windows 摄像头隐私记录（LastUsedTimeStart / Stop），不打开摄像头、"
                             L"不采集或保存画面、不录制、不上传。"
                             L"应用身份来自系统记录（打包应用为包标识，非打包应用为 exe 名称）；无法可靠获取时只显示通用文案。"
                             L"若注册表变更通知不可用会退回每 1.5 秒轻量轮询。");
            auto detailLines = wrap(detail, innerW, 11.5f, 400, detailLH);
            auto capLines = wrap(capTxt, innerW, 11.5f, 400, detailLH);
            float totalH = 12.f + stateH + 4.f + (float)detailLines.size() * detailLH + 4.f +
                           (float)capLines.size() * detailLH + 8.f + btnH + 12.f;
            drawCard(cx, py, cw, totalH);
            float yy = py + 12.f;
            gfx_.text(stTxt, cx + 16.f, yy, innerW, stateH, 13.f, 600, stCol, 0, 1);
            yy += stateH + 4.f;
            for (const auto& l : detailLines) {
                gfx_.text(l, cx + 16.f, yy, innerW, detailLH, 11.5f, 400, pal_.text3, 0, 1);
                yy += detailLH;
            }
            yy += 4.f;
            for (const auto& l : capLines) {
                gfx_.text(l, cx + 16.f, yy, innerW, detailLH, 11.5f, 400, pal_.text3, 0, 1);
                yy += detailLH;
            }
            yy += 8.f;
            {
                const std::wstring lbl = L"立即检测";
                float bw = (std::max)(84.f, gfx_.textWidth(lbl, 12.5f, 500) + 30.f);
                drawButton(cx + 16.f, yy, bw, btnH, lbl, false,
                           addAct(KBtns, "camera_scan", 0, 0, 0, 1));
            }
            py += totalH + CARD_GAP;
        } else if (b.kind == 11) {
            // 无线设备电量：扫描行 + 动态设备列表（别名 / 电量 / 隐藏开关 / 已隐藏恢复）
            std::vector<WDev> devs = wirelessFn_ ? wirelessFn_() : std::vector<WDev>{};
            const js::Value* alObj = cfg_ ? cfg_->root.find("wireless.aliases") : nullptr;
            auto aliasOf = [&](const std::wstring& key, const std::wstring& fallback) -> std::wstring {
                if (!alObj || alObj->type != js::Value::Type::Obj) return fallback;
                std::string raw = wtoUtf8(key);
                for (const auto& kv : alObj->obj)
                    if (kv.first == raw && kv.second.type == js::Value::Type::Str && !kv.second.str.empty())
                        return utf8toW(kv.second.str);
                return fallback;
            };
            auto hiddenList = [&]() {
                std::vector<std::string> out;
                if (!cfg_) return out;
                if (const js::Value* h = cfg_->root.find("wireless.hidden"); h && h->type == js::Value::Type::Arr) {
                    for (const auto& it : h->arr)
                        if (it.type == js::Value::Type::Str && !it.str.empty()) out.push_back(it.str);
                }
                return out;
            };
            auto isHidden = [&](const std::vector<std::string>& hl, const std::wstring& name) {
                std::string raw = wtoUtf8(name);
                for (const auto& x : hl) {
                    if (x == raw) return true;
                    // 大小写不敏感兜底
                    if (x.size() == raw.size()) {
                        bool same = true;
                        for (size_t k = 0; k < x.size(); ++k)
                            if (tolower((unsigned char)x[k]) != tolower((unsigned char)raw[k])) { same = false; break; }
                        if (same) return true;
                    }
                }
                return false;
            };
            auto hl = hiddenList();
            int pcPct = 0;
            bool pcCharging = false;
            bool hasPc = pcBatteryFn_ && pcBatteryFn_(pcPct, pcCharging);
            const float devRowH = 34.f, devGap = 8.f, padTop = 12.f, padBottom = 12.f;
            float listH = padTop + padBottom;
            if (hasPc) listH += 22.f + devGap;
            if (devs.empty()) listH += 20.f;
            else listH += devRowH * (float)devs.size() + devGap * (float)(devs.size() - 1);
            if (!hl.empty()) listH += (devs.empty() ? 0.f : devGap) + 34.f;
            const float scanH = 46.f;
            float totalH = scanH + 1.f + listH;
            drawCard(cx, py, cw, totalH);
            float innerW = cw - 2.f;
            float xL = cx + 1.f + ROW_PADX;
            float xR = cx + 1.f + innerW - ROW_PADX;
            // 扫描行
            {
                float cy = py + scanH * 0.5f;
                gfx_.text(L"设备电量扫描", xL, cy - 10, innerW - ROW_PADX * 2 - 120, 20.f, 13.0f, 500, p.text1,
                          0, 1);
                std::wstring lbl = L"立即扫描";
                float bw = gfx_.textWidth(lbl, 12.0f, 500) + 28.f;
                int id = addAct(KBtns, "wireless_scan", 0, 0, 0, 1);
                drawButton(xR - bw, cy - 15, bw, 30, lbl, true, id);
            }
            gfx_.fillRect(cx + 1, py + scanH, cw - 2, 1.0f, p.border);
            float top = py + scanH + 1.f + padTop;
            if (hasPc) {
                std::wstring pcTxt = L"本机电池：" + std::to_wstring(pcPct) + L"%" +
                                     (pcCharging ? L"（充电中）" : L"");
                gfx_.text(pcTxt, xL, top, innerW - ROW_PADX * 2, 22.f, 13.0f, 500, p.text1, 0, 1);
                top += 22.f + devGap;
            }
            if (devs.empty()) {
                gfx_.text(elide(L"暂未检测到支持电量上报的设备（蓝牙耳机请确认已在蓝牙模式下连接，鼠标/键盘请先唤醒）",
                                innerW - ROW_PADX * 2, 12.5f, 400),
                           xL, top, innerW - ROW_PADX * 2, 20.f, 12.5f, 400, p.text2, 0, 1);
                top += 20.f + devGap;
            } else {
                for (size_t i = 0; i < devs.size(); ++i) {
                    const WDev& dv = devs[i];
                    std::wstring rawKey = dv.addr.empty() ? dv.name : dv.addr;
                    float rowY = top + (float)i * (devRowH + devGap);
                    float cy = rowY + devRowH * 0.5f;
                    // 别名输入框（主键：addr 优先，回退 name；显示名默认设备名）
                    std::string aliasKey = "@wireless_alias:" + wtoUtf8(rawKey);
                    int fid = addAct(KField, aliasKey, 0, 0, 0, 1);
                    bool focused = (editId_ == fid);
                    std::wstring text = focused ? editBuf_ : aliasOf(rawKey, dv.name);
                    drawField(xL, cy - 15, 200.f, text, fid, focused);
                    // 类型标签
                    std::wstring kindTxt = L"设备";
                    if (dv.kind == "headset") kindTxt = L"耳机";
                    else if (dv.kind == "mouse") kindTxt = L"鼠标";
                    else if (dv.kind == "keyboard") kindTxt = L"键盘";
                    else if (dv.kind == "gamepad") kindTxt = L"手柄";
                    gfx_.text(kindTxt, xL + 200.f + 8.f, cy - 9, 40.f, 18.f, 11.0f, 400, p.text2, 0, 1);
                    // 右侧：电量 + 隐藏 + 开关
                    float swX = xR - 44.f;
                    bool hid = isHidden(hl, rawKey);
                    int tid = addAct(KToggle, "@wireless_hide:" + wtoUtf8(rawKey), 0, 0, 0, 1);
                    drawToggle(swX, cy - 12, hid, tid);
                    float hideW = gfx_.textWidth(L"隐藏", 12.0f, 400);
                    gfx_.text(L"隐藏", swX - 6.f - hideW, cy - 9, hideW, 18.f, 12.0f, 400, p.text2, 0, 1);
                    std::wstring pct = std::to_wstring(dv.pct) + L"%";
                    if (dv.asleep) pct += L"（休眠）";
                    else if (dv.charging) pct += L"（充电中）";
                    float pctW = gfx_.textWidth(pct, 13.0f, 600);
                    gfx_.text(pct, swX - 6.f - hideW - 10.f - pctW, cy - 10, pctW + 2.f, 20.f, 13.0f, 600,
                              p.text1, 0, 1);
                }
                top += devRowH * (float)devs.size() + devGap * (float)(devs.size() - 1) + devGap;
            }
            if (!hl.empty()) {
                float cy = top + 17.f;
                std::wstring line = L"已隐藏 " + std::to_wstring(hl.size()) + L" 个设备（";
                for (size_t i = 0; i < hl.size() && i < 3; ++i) {
                    if (i) line += L", ";
                    line += utf8toW(hl[i]);
                }
                if (hl.size() > 3) line += L"…";
                line += L"）";
                std::wstring btn = L"恢复显示";
                float bw = gfx_.textWidth(btn, 12.0f, 500) + 28.f;
                int bid = addAct(KBtns, "wireless_unhide", 0, 0, 0, 1);
                drawButton(xR - bw, cy - 14, bw, 28, btn, false, bid);
                float tw = innerW - ROW_PADX * 2 - bw - 8.f;
                gfx_.text(elide(line, tw, 11.5f, 400), xL, cy - 9, tw, 18.f, 11.5f, 400, p.text2, 0, 1);
            }
            py += totalH + CARD_GAP;
        } else if (b.kind == 9) {
            // 番茄钟时长预设编辑器（对齐原版 _build_preset_editor）
            auto ps = loadFocusPresets(cfg_);
            int active = activePresetIndex(cfg_, (int)ps.size());
            const float padX = 14.f, padY = 12.f, colGap = 10.f;
            const float innerW = cw - padX * 2.f;
            const float stW = 28.f + 6.f + stepBoxWidth(L"分") + 6.f + 28.f;
            const float useW = 64.f, delW = 40.f, headerH = 18.f, rowH = 30.f;
            float nameW = (std::max)(120.f, innerW - stW * 2.f - useW - delW - colGap * 4.f);
            float totalH = padY + headerH + 8.f + (rowH + 8.f) * (float)ps.size() - 8.f + 10.f + 28.f + padY;
            drawCard(cx, py, cw, totalH);
            float x0 = cx + padX;
            float col1 = x0 + nameW + colGap;
            float col2 = col1 + stW + colGap;
            float col3 = col2 + stW + colGap;
            float col4 = col3 + useW + colGap;
            float y = py + padY;
            gfx_.text(L"预设名称", x0 + 2, y, nameW, headerH, 11.0f, 500, p.text3, 0, 1);
            gfx_.text(L"专注", col1 + 2, y, stW, headerH, 11.0f, 500, p.text3, 0, 1);
            gfx_.text(L"休息", col2 + 2, y, stW, headerH, 11.0f, 500, p.text3, 0, 1);
            y += headerH + 8.f;
            for (size_t i = 0; i < ps.size(); ++i) {
                float cy = y + rowH * 0.5f;
                // 名称输入框
                {
                    std::string key = "@preset:" + std::to_string(i) + ":name";
                    int id = addAct(KField, key, 0, 0, 0, 1);
                    bool focused = (editId_ == id);
                    std::wstring text = focused ? editBuf_ : ps[i].name;
                    drawField(x0, y, nameW, text, id, focused);
                }
                // 专注 / 休息步进器
                {
                    Row rs;
                    rs.kind = KStepper;
                    rs.key = "@presetf:" + std::to_string(i);
                    rs.lo = 1;
                    rs.hi = 180;
                    rs.step = 5;
                    rs.suffix = L"分";
                    drawStepper(rs, col1 + stW, cy);
                    Row rb;
                    rb.kind = KStepper;
                    rb.key = "@presetb:" + std::to_string(i);
                    rb.lo = 1;
                    rb.hi = 60;
                    rb.step = 1;
                    rb.suffix = L"分";
                    drawStepper(rb, col2 + stW, cy);
                }
                // 使用 / 使用中
                {
                    bool isActive = (int)i == active;
                    if (isActive) {
                        gfx_.fillRounded(col3, cy - 14, useW, 28, 8, p.accent);
                        gfx_.text(L"使用中", col3, cy - 14, useW, 28, 11.5f, 500, p.onAccent, 1, 1);
                    } else {
                        int id = addAct(KBtns, "preset_use:" + std::to_string(i), 0, 0, 0, 1);
                        drawButton(col3, cy - 14, useW, 28, L"使用", false, id);
                    }
                }
                // 删除
                {
                    if (ps.size() > 1) {
                        int id = addAct(KBtns, "preset_del:" + std::to_string(i), 0, 0, 0, 1);
                        drawButton(col4, cy - 14, delW, 28, L"删除", false, id);
                    } else {
                        gfx_.fillRounded(col4, cy - 14, delW, 28, 8, p.segBg);
                        gfx_.strokeRounded(col4, cy - 14, delW, 28, 8, 1.0f, p.border);
                        gfx_.text(L"删除", col4, cy - 14, delW, 28, 11.5f, 500, p.text3, 1, 1);
                    }
                }
                y += rowH + 8.f;
            }
            y += 2.f;  // 相当于 grid vspacing 8 + outer spacing 10 的收尾
            // 底部：添加预设 + 数量提示
            {
                std::wstring addLabel = L"＋ 添加预设";
                float addW = gfx_.textWidth(addLabel, 11.5f, 500) + 28.f;
                if (ps.size() < 6) {
                    int id = addAct(KBtns, "preset_add", 0, 0, 0, 1);
                    drawButton(x0, y, addW, 28, addLabel, false, id);
                } else {
                    gfx_.fillRounded(x0, y, addW, 28, 8, p.segBg);
                    gfx_.strokeRounded(x0, y, addW, 28, 8, 1.0f, p.border);
                    gfx_.text(addLabel, x0, y, addW, 28, 11.5f, 500, p.text3, 1, 1);
                }
                std::wstring hint = L"已设置 " + std::to_wstring(ps.size()) + L"/6 组；运行中的番茄钟会在下一阶段使用新时长";
                gfx_.text(elide(hint, innerW - addW - 10.f, 11.0f, 400), x0 + addW + 10.f, y, innerW - addW - 10.f,
                          28.f, 11.0f, 400, p.text3, 0, 1);
            }
            py += totalH + CARD_GAP;
        } else {
            float innerW = cw - 2;
            float total = 0;
            std::vector<float> hs;
            for (const Row& r : b.rows) {
                float hh = rowHeight(r, innerW);
                hs.push_back(hh);
                total += hh;
            }
            total += (float)b.rows.size() - 1.f;  // 1px 分隔线
            float cardTop = py;
            drawCard(cx, cardTop, cw, total + 2.f);
            float ry = cardTop + 1.f;
            for (size_t i = 0; i < b.rows.size(); ++i) {
                float rh = 0;
                drawRow(b.rows[i], cx + 1, ry, innerW, rh);
                ry += hs[i];
                if (i + 1 < b.rows.size()) {
                    gfx_.fillRect(cx + 1, ry, cw - 2, 1.0f, p.border);
                    ry += 1.f;
                }
            }
            py = cardTop + total + 2.f + CARD_GAP;
        }
    }

    float contentEnd = py + scrollY_;
    maxScroll_ = (std::max)(0.0f, contentEnd - (float)h_);
    scrollY_ = (std::min)(scrollY_, maxScroll_);

    // ---- 滚动条 ----
    if (maxScroll_ > 0.5f) {
        float trackH = (float)h_;
        float handleH = (std::max)(30.0f, trackH * trackH / (contentEnd));
        float hy = (trackH - handleH) * (scrollY_ / (maxScroll_ + 0.001f));
        gfx_.fillRounded((float)w_ - 9, hy, 6, handleH, 3, p.scroll);
    }

    gfx_.popClip();

    // 添加 API 供应商：对齐原版 QDialog 模态对话框（420 最小宽，名称/接口地址/API Key + 添加/取消）
    if (addingProv_ && tab_ == 13) {
        hits_.clear();
        gfx_.fillRect(0, 0, (float)w_, (float)h_, Color{0.f, 0.f, 0.f, 0.28f});
        float dw = 440.f, dh = 246.f;
        float dx = std::floor(((float)w_ - dw) * 0.5f), dy = std::floor(((float)h_ - dh) * 0.5f);
        gfx_.fillRounded(dx, dy, dw, dh, 14.f, p.content);
        gfx_.strokeRounded(dx + 0.5f, dy + 0.5f, dw - 1.f, dh - 1.f, 13.5f, 1.f, p.border);
        gfx_.text(L"添加 API 供应商", dx + 22.f, dy + 16.f, dw - 44.f, 24.f, 14.f, 600, p.text1, 0, 1);
        const wchar_t* labels[3] = {L"名称：", L"接口地址：", L"API Key："};
        const char* keys[3] = {"@prov.name", "@prov.url", "@prov.key"};
        const wchar_t* hints[3] = {L"例如：GPT / Gemini / 通义千问 / 中转站",
                                   L"例如：https://api.openai.com/v1", L"sk-... 或 AIza..."};
        for (int i = 0; i < 3; ++i) {
            float ry = dy + 58.f + i * 44.f;
            gfx_.text(labels[i], dx + 24.f, ry, 92.f, 30.f, 12.5f, 400, p.text2, 0, 1);
            int id = addAct(KField, keys[i], 0, 0, 0, 1);
            bool foc = (editId_ == id);
            std::wstring txt = foc ? editBuf_ : temp_[keys[i]];
            float fx = dx + 120.f, fw = dw - 144.f;
            gfx_.fillRounded(fx, ry, fw, 30.f, 8.f, p.input);
            gfx_.strokeRounded(fx + 0.5f, ry + 0.5f, fw - 1.f, 29.f, 7.5f, 1.f, foc ? p.accent : p.border);
            if (txt.empty())
                gfx_.text(hints[i], fx + 10.f, ry, fw - 20.f, 30.f, 12.f, 400, p.text3, 0, 1);
            else if (i == 2 && !foc)
                gfx_.text(std::wstring(txt.size(), L'•'), fx + 10.f, ry, fw - 20.f, 30.f, 12.f, 400, p.text1, 0, 1);
            else
                gfx_.text(elide(txt, fw - 20.f, 12.f, 400), fx + 10.f, ry, fw - 20.f, 30.f, 12.f, 400, p.text1, 0, 1);
            if (foc && caretOn_) {
                float tw = gfx_.textWidth(i == 2 ? std::wstring(txt.size(), L'•') : txt, 12.f, 400);
                gfx_.fillRect(fx + 10.f + (std::min)(tw, fw - 24.f) + 1.f, ry + 7.f, 1.5f, 16.f, p.text1);
            }
            hit(fx, ry, fw, 30.f, id);
        }
        float by = dy + dh - 54.f;
        int idOk = addAct(KBtns, "prov_save", 0, 0, 0, 1);
        drawButton(dx + dw - 24.f - 76.f - 8.f - 76.f, by, 76.f, 30.f, L"添加", true, idOk);
        int idCancel = addAct(KBtns, "prov_cancel", 0, 0, 0, 1);
        drawButton(dx + dw - 24.f - 76.f, by, 76.f, 30.f, L"取消", false, idCancel);
    }

    const wchar_t* hd = _wgetenv(L"WISLAND_HITDUMP");
    if (hd && *hd) {
        FILE* f = nullptr;
        _wfopen_s(&f, hd, L"w");
        if (f) {
            fprintf(f, "w=%d h=%d dpi=%.3f\n", w_, h_, dpi_);
            for (const Hit& hh : hits_)
                fprintf(f, "%d x=%.1f y=%.1f w=%.1f h=%.1f\n", hh.id, hh.r.x, hh.r.y, hh.r.w,
                        hh.r.h);
            fclose(f);
        }
    }
}

// ======================= 颜色取色器（对齐原版 ui/colorpicker.py ColorPicker） =======================
namespace {
const wchar_t* kCpPresets[12] = {L"#3b82f6", L"#6366f1", L"#8b5cf6", L"#ec4899", L"#f43f5e", L"#f97316",
                                 L"#eab308", L"#22c55e", L"#14b8a6", L"#06b6d4", L"#64748b", L"#f1f5f9"};
struct CpLayout {
    float dx = 0, dy = 0;
    float cardX = 0, cardY = 0, cardW = 304.f, cardH = 408.f;
    float x0 = 0, headY = 0, headH = 22.f;
    float chipX = 0, chipY = 0, chipW = 34.f, chipH = 18.f;
    float svX = 0, svY = 0, svW = 272.f, svH = 148.f;
    float hueX = 0, hueY = 0, hueW = 272.f, hueH = 14.f;
    float lab2Y = 0;
    float preX = 0, preY = 0, preW = 272.f, preH = 52.f;
    float hexX = 0, hexY = 0, hexW = 272.f, hexH = 30.f;
    float btnY = 0, btnH = 32.f, btnW = 68.f, cancelX = 0, okX = 0;
};
CpLayout cpLayout(float w, float h) {
    CpLayout L{};
    float dw = 324.f, dh = 428.f;
    L.dx = std::floor((w - dw) * 0.5f);
    L.dy = std::floor((h - dh) * 0.5f);
    L.cardX = L.dx + 10.f;
    L.cardY = L.dy + 10.f;
    L.x0 = L.cardX + 16.f;
    L.headY = L.cardY + 14.f;
    L.chipX = L.cardX + L.cardW - 16.f - L.chipW;
    L.chipY = L.headY + (L.headH - L.chipH) * 0.5f;
    L.svX = L.x0;
    L.svY = L.headY + 34.f;
    L.hueX = L.x0;
    L.hueY = L.svY + L.svH + 10.f;
    L.lab2Y = L.hueY + L.hueH + 12.f;
    L.preX = L.x0;
    L.preY = L.lab2Y + 22.f;
    L.hexX = L.x0;
    L.hexY = L.preY + L.preH + 10.f;
    L.btnY = L.hexY + L.hexH + 12.f;
    L.okX = L.x0 + L.preW - L.btnW;
    L.cancelX = L.okX - 8.f - L.btnW;
    return L;
}
float cpClamp01(float v) { return (std::max)(0.0f, (std::min)(1.0f, v)); }
unsigned cpHsvToRgb(float h, float s, float v) {
    if (h < 0.f) h = 0.f;
    h = h - std::floor(h);
    float hh = h * 6.f;
    int i = ((int)std::floor(hh)) % 6;
    float f = hh - std::floor(hh);
    float p = v * (1.f - s), q = v * (1.f - s * f), t = v * (1.f - s * (1.f - f));
    float r = 0, g = 0, b = 0;
    switch (i) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
    auto B = [](float x) { return (unsigned)std::lround(cpClamp01(x) * 255.f); };
    return (B(r) << 16) | (B(g) << 8) | B(b);
}
Color cpColorOf(unsigned rgb, float a) {
    return Color{(float)((rgb >> 16) & 0xFF) / 255.f, (float)((rgb >> 8) & 0xFF) / 255.f,
                 (float)(rgb & 0xFF) / 255.f, a};
}
bool cpValidHex(const std::wstring& s, unsigned& rgb) {
    if (s.size() != 7 || s[0] != L'#') return false;
    for (int i = 1; i < 7; ++i) {
        wchar_t c = s[i];
        bool ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
        if (!ok) return false;
    }
    rgb = (unsigned)wcstoul(s.substr(1).c_str(), nullptr, 16);
    return true;
}
}  // namespace

void Settings::openColorPicker(const wchar_t* title, const std::string& key, const std::wstring& initHex) {
    cpKey_ = key;
    cpTitle_ = title ? title : L"";
    unsigned rgb = 0x3B82F6u;
    if (!cpValidHex(initHex, rgb)) {
        if (!themeParseHex(wtoUtf8(initHex), rgb)) rgb = 0x3B82F6u;
    }
    cpH_ = 0.58f;
    cpSetFromRgb(rgb, true);
    cpHexEdit_ = false;
    cpHexFresh_ = false;
    cpDrag_ = 0;
    cpHoverPreset_ = -1;
    cp_ = true;
    hideTip();
    paint();
}

void Settings::cpSetFromRgb(unsigned rgb, bool keepHueIfGray) {
    (void)keepHueIfGray;
    float r = (float)((rgb >> 16) & 0xFF) / 255.f;
    float g = (float)((rgb >> 8) & 0xFF) / 255.f;
    float b = (float)(rgb & 0xFF) / 255.f;
    float mx = (std::max)(r, (std::max)(g, b)), mn = (std::min)(r, (std::min)(g, b));
    float d = mx - mn;
    cpV_ = mx;
    if (d > 1e-6f && mx > 0.f) {
        cpS_ = d / mx;
        float h;
        if (mx == r) h = (g - b) / d + (g < b ? 6.f : 0.f);
        else if (mx == g) h = (b - r) / d + 2.f;
        else h = (r - g) / d + 4.f;
        cpH_ = h / 6.f;
        if (cpH_ < 0.f) cpH_ = 0.f;
        if (cpH_ >= 1.f) cpH_ = 0.999f;
    } else {
        cpS_ = 0.f;  // 灰色不更新色相（对齐原版 set_color 里 h<0 的处理）
    }
    cpSyncHex();
}

unsigned Settings::cpRgb() const { return cpHsvToRgb(cpH_, cpS_, cpV_); }

void Settings::cpSyncHex() {
    wchar_t buf[16];
    swprintf(buf, 16, L"#%06X", cpRgb() & 0xFFFFFFu);
    cpHex_ = buf;
}

void Settings::cpCommitHex() {
    std::wstring s = cpHex_;
    size_t a = s.find_first_not_of(L" \t");
    if (a == std::wstring::npos) { cpSyncHex(); cpHexEdit_ = false; cpHexFresh_ = false; return; }
    size_t b = s.find_last_not_of(L" \t");
    s = s.substr(a, b - a + 1);
    if (!s.empty() && s[0] != L'#') s = L"#" + s;
    for (auto& ch : s)
        if (ch >= L'a' && ch <= L'f') ch = (wchar_t)(ch - L'a' + L'A');
    unsigned rgb = 0;
    if (cpValidHex(s, rgb)) cpSetFromRgb(rgb, true);
    cpSyncHex();
    cpHexEdit_ = false;
    cpHexFresh_ = false;
}

void Settings::cpAccept() {
    if (cpHexEdit_) cpCommitHex();
    unsigned rgb = cpRgb() & 0xFFFFFFu;
    wchar_t buf[16];
    swprintf(buf, 16, L"#%06x", rgb);
    std::string key = cpKey_;
    cp_ = false;
    cpDrag_ = 0;
    cpHexEdit_ = false;
    cpHexFresh_ = false;
    setStr(key.c_str(), buf);
}

void Settings::cpUpdateSV(float x, float y) {
    CpLayout L = cpLayout((float)w_, (float)h_);
    cpS_ = cpClamp01((x - L.svX) / L.svW);
    cpV_ = 1.f - cpClamp01((y - L.svY) / L.svH);
    cpSyncHex();
}

void Settings::cpUpdateHue(float x) {
    CpLayout L = cpLayout((float)w_, (float)h_);
    cpH_ = (std::min)(0.999f, (std::max)(0.0f, (x - L.hueX - 5.f) / (L.hueW - 10.f)));
    cpSyncHex();
}

int Settings::cpPresetAt(float x, float y) {
    CpLayout L = cpLayout((float)w_, (float)h_);
    if (x < L.preX || x >= L.preX + L.preW || y < L.preY || y >= L.preY + L.preH) return -1;
    float cellW = L.preW / 6.f, cellH = L.preH / 2.f;
    int col = (int)((x - L.preX) / cellW), row = (int)((y - L.preY) / cellH);
    col = (std::max)(0, (std::min)(5, col));
    row = (std::max)(0, (std::min)(1, row));
    return row * 6 + col;
}

void Settings::drawColorPicker() {
    if (!cp_) return;
    CpLayout L = cpLayout((float)w_, (float)h_);
    gfx_.fillRect(0, 0, (float)w_, (float)h_, Color{0.f, 0.f, 0.f, 0.45f});
    // 阴影 + 卡片
    gfx_.fillRounded(L.cardX + 1, L.cardY + 8, L.cardW - 2, L.cardH - 2, 16, Color{0.f, 0.f, 0.f, 0.26f});
    gfx_.fillRounded(L.cardX, L.cardY, L.cardW, L.cardH, 16, pal_.card);
    gfx_.strokeRounded(L.cardX, L.cardY, L.cardW, L.cardH, 16, 1.0f, pal_.border);
    // 标题 + 当前色 chip
    gfx_.text(cpTitle_, L.x0, L.headY, L.chipX - L.x0 - 8.f, L.headH, 14.0f, 600, pal_.text1, 0, 1);
    unsigned cur = cpRgb();
    gfx_.fillRounded(L.chipX, L.chipY, L.chipW, L.chipH, 9, cpColorOf(cur, 1.f));
    gfx_.strokeRounded(L.chipX, L.chipY, L.chipW, L.chipH, 9, 1.0f, pal_.border);
    // SV 面板（用位图缩放绘制：横轴饱和度 0→1，纵轴明度 1→0）
    {
        const int bw = 136, bh = 74;
        std::vector<uint8_t> px((size_t)bw * bh * 4);
        for (int j = 0; j < bh; ++j) {
            float v = 1.f - (float)j / (float)(bh - 1);
            for (int i = 0; i < bw; ++i) {
                float s = (float)i / (float)(bw - 1);
                unsigned rgb = cpHsvToRgb(cpH_, s, v);
                size_t o = ((size_t)j * bw + i) * 4;
                px[o + 0] = (uint8_t)(rgb & 0xFF);
                px[o + 1] = (uint8_t)((rgb >> 8) & 0xFF);
                px[o + 2] = (uint8_t)((rgb >> 16) & 0xFF);
                px[o + 3] = 255;
            }
        }
        if (ID2D1Bitmap* bmp = gfx_.bitmapFromPixels(px.data(), bw, bh)) {
            gfx_.pushRoundedClip(L.svX, L.svY, L.svW, L.svH, 10);
            gfx_.drawBitmap(bmp, L.svX, L.svY, L.svW, L.svH);
            gfx_.popRoundedClip();
            bmp->Release();
        }
        gfx_.strokeRounded(L.svX, L.svY, L.svW, L.svH, 10, 1.0f, Color{0.f, 0.f, 0.f, 45.f / 255.f});
    }
    // SV 游标
    {
        float mx = L.svX + cpS_ * L.svW, my = L.svY + (1.f - cpV_) * L.svH;
        gfx_.strokeCircle(mx, my, 6.5f, 2.0f, Color{1.f, 1.f, 1.f, 235.f / 255.f});
        gfx_.strokeCircle(mx, my, 8.5f, 1.0f, Color{0.f, 0.f, 0.f, 80.f / 255.f});
    }
    // 色相条
    {
        const int pw = 136, ph = 4;
        std::vector<uint8_t> px((size_t)pw * ph * 4);
        for (int i = 0; i < pw; ++i) {
            unsigned rgb = cpHsvToRgb((float)i / (float)(pw - 1) * 0.999f, 1.f, 1.f);
            for (int j = 0; j < ph; ++j) {
                size_t o = ((size_t)j * pw + i) * 4;
                px[o + 0] = (uint8_t)(rgb & 0xFF);
                px[o + 1] = (uint8_t)((rgb >> 8) & 0xFF);
                px[o + 2] = (uint8_t)((rgb >> 16) & 0xFF);
                px[o + 3] = 255;
            }
        }
        if (ID2D1Bitmap* bmp = gfx_.bitmapFromPixels(px.data(), pw, ph)) {
            gfx_.pushRoundedClip(L.hueX, L.hueY, L.hueW, L.hueH, 7);
            gfx_.drawBitmap(bmp, L.hueX, L.hueY, L.hueW, L.hueH);
            gfx_.popRoundedClip();
            bmp->Release();
        }
        gfx_.strokeRounded(L.hueX, L.hueY, L.hueW, L.hueH, 7, 1.0f, Color{0.f, 0.f, 0.f, 60.f / 255.f});
        float hx = L.hueX + 5.f + cpH_ * (L.hueW - 10.f);
        gfx_.polyline({D2D1::Point2F(hx, L.hueY + 1.5f), D2D1::Point2F(hx, L.hueY + L.hueH - 1.5f)},
                      3.0f, Color{1.f, 1.f, 1.f, 235.f / 255.f});
    }
    // 常用色
    gfx_.text(L"常用色", L.x0, L.lab2Y, 120, 18, 11.5f, 500, pal_.text2, 0, 1);
    {
        float cellW = L.preW / 6.f, cellH = L.preH / 2.f;
        for (int i = 0; i < 12; ++i) {
            int col = i % 6, row = i / 6;
            float cx = L.preX + (col + 0.5f) * cellW;
            float cy = L.preY + row * cellH + cellH * 0.5f + 1.f;
            float r = 9.f + (cpHoverPreset_ == i ? 1.f : 0.f);
            unsigned prgb = 0;
            if (!cpValidHex(kCpPresets[i], prgb)) themeParseHex(wtoUtf8(kCpPresets[i]), prgb);
            gfx_.fillRounded(cx - r, cy - r, r * 2.f, r * 2.f, r, cpColorOf(prgb, 1.f));
            gfx_.strokeCircle(cx, cy, r, 1.0f, Color{0.f, 0.f, 0.f, 55.f / 255.f});
        }
    }
    // Hex 输入框
    {
        gfx_.fillRounded(L.hexX, L.hexY, L.hexW, L.hexH, 8, pal_.input);
        gfx_.strokeRounded(L.hexX, L.hexY, L.hexW, L.hexH, 8, 1.0f,
                           cpHexEdit_ ? pal_.accent : pal_.border);
        gfx_.text(cpHex_, L.hexX + 10, L.hexY, L.hexW - 20, L.hexH, 12.5f, 500, pal_.text1, 0, 1);
        if (cpHexEdit_ && caretOn_) {
            float tw = gfx_.textWidth(cpHex_, 12.5f, 500);
            float cxp = L.hexX + 10 + (std::min)(tw, L.hexW - 24.f);
            gfx_.fillRect(cxp + 1, L.hexY + 7, 1.5f, L.hexH - 14, pal_.text1);
        }
        hit(L.hexX, L.hexY, L.hexW, L.hexH, 762);
    }
    // 取消 / 确定
    drawButton(L.cancelX, L.btnY, L.btnW, L.btnH, L"取消", false, 760);
    drawButton(L.okX, L.btnY, L.btnW, L.btnH, L"确定", true, 761);
}

void Settings::paint() {
    if (painting_ || !hwnd_ || !gfx_.d2d) return;
    painting_ = true;

    using FnDpi = UINT(WINAPI*)(HWND);
    static FnDpi getDpi = (FnDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (getDpi) {
        UINT d = getDpi(hwnd_);
        if (d > 0) dpi_ = (float)d / 96.0f;
    }

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (rc.right > 0 && rc.bottom > 0) {
        w_ = (int)llround(rc.right / dpi_);
        h_ = (int)llround(rc.bottom / dpi_);
    }

    if (!gfx_.beginFrame((int)llround(w_ * dpi_), (int)llround(h_ * dpi_), dpi_)) {
        painting_ = false;
        return;
    }
    layoutAndDraw();

    if (openCombo_) {
        float x = popupX_, y = popupY_, cw = popupW_;
        float itemH = 30.f;
        float ph = itemH * (float)comboItems_.size() + 8.f;
        gfx_.fillRounded(x, y, cw, ph, 8, pal_.card);
        gfx_.strokeRounded(x, y, cw, ph, 8, 1.0f, pal_.border);
        std::wstring cur = getStr(comboKey_.c_str(), "");
        for (size_t i = 0; i < comboItems_.size(); ++i) {
            float iy = y + 4 + itemH * (float)i;
            bool act = (i < comboValues_.size() && comboValues_[i] == cur);
            if (act) gfx_.fillRounded(x + 4, iy, cw - 8, itemH - 2, 6, pal_.hover);
            gfx_.text(comboItems_[i], x + 14, iy, cw - 28, itemH - 2, 12.0f, 400, pal_.text1, 0, 1);
            hit(x + 4, iy, cw - 8, itemH - 2, popupBase_ + (int)i);
        }
    }

    
    // 恢复本页默认值确认弹窗（对齐原版 _confirm_restore_defaults）
    if (resetConfirm_ >= 0) {
        gfx_.fillRect(0, 0, (float)w_, (float)h_, Color{0.f, 0.f, 0.f, 0.45f});
        float bw = 420.f, bh = 170.f, bx = ((float)w_ - bw) / 2.f, by = ((float)h_ - bh) / 2.f;
        gfx_.fillRounded(bx, by, bw, bh, 12, pal_.content);
        gfx_.strokeRounded(bx, by, bw, bh, 12, 1.0f, pal_.border);
        gfx_.text(L"恢复本页默认值", bx + 20, by + 16, bw - 40, 26, 15.0f, 600, pal_.text1, 0, 1);
        std::wstring msg = std::wstring(L"确定把「") + kNav[resetConfirm_].title + L"」页对应的设置恢复为默认值吗？";
        gfx_.text(msg, bx + 20, by + 50, bw - 40, 22, 12.5f, 400, pal_.text2, 0, 1);
        gfx_.text(L"其他页面和个人数据不会受影响。", bx + 20, by + 74, bw - 40, 22, 12.5f, 400, pal_.text2, 0, 1);
        float by2 = by + bh - 46;
        drawButton(bx + bw - 20 - 80, by2, 80, 30, L"是", true, 740);
        drawButton(bx + bw - 20 - 80 - 8 - 80, by2, 80, 30, L"否", false, 741);
    }

    // 自定义图标弹窗（对齐原版 _icon_dialog：11 页 × 预览 / 符号下拉 / 选图片… / 清除）
    if (iconDlg_) {
        gfx_.fillRect(0, 0, (float)w_, (float)h_, Color{0.f, 0.f, 0.f, 0.45f});
        float bw = 600.f, bh = 690.f, bx = ((float)w_ - bw) / 2.f, by = ((float)h_ - bh) / 2.f;
        gfx_.fillRounded(bx, by, bw, bh, 12, pal_.content);
        gfx_.strokeRounded(bx, by, bw, bh, 12, 1.0f, pal_.border);
        gfx_.text(L"自定义图标", bx + 20, by + 12, bw - 40, 28, 15.0f, 600, pal_.text1, 0, 1);
        gfx_.text(L"每个页面两种换法：下拉里挑一个内置符号，或「选图片」用你自己的 PNG / JPG / ICO。"
                  L"「默认」和「清除」都表示用原图标。改完点确定立即生效。",
                  bx + 20, by + 44, bw - 40, 44, 11.5f, 400, pal_.text2, 0, 0, true);
        const float rowH = 38.f;
        float y0 = by + 94.f;
        iconDlgY_ = y0;
        iconDlgH_ = rowH * kIconDlgPages;
        for (int i = 0; i < kIconDlgPages; ++i) {
            float ry2 = y0 + rowH * (float)i;
            std::string key = kIconDlgKeys[i];
            std::wstring val = iconSel_[key];
            float pcx = bx + 34.f, pcy = ry2 + 17.f;
            bool imgOk = false;
            if (val.rfind(L"img:", 0) == 0) {
                std::wstring p = iconDirPath() + L"\\" + val.substr(4);
                if (ID2D1Bitmap* bmp = gfx_.bitmapFromFile(p)) {
                    UINT32 iw = bmp->GetPixelSize().width, ih = bmp->GetPixelSize().height;
                    float sc = (iw > 0 && ih > 0) ? (std::min)(20.0f / (float)iw, 20.0f / (float)ih) : 1.0f;
                    float dw = (float)iw * sc, dh = (float)ih * sc;
                    gfx_.drawBitmap(bmp, pcx - dw / 2.f, pcy - dh / 2.f, dw, dh);
                    bmp->Release();
                    imgOk = true;
                }
            }
            if (!imgOk) {
                std::wstring g = kIconDlgDefGlyph[i];
                int idx = -1;
                if (!val.empty() && val.rfind(L"img:", 0) != 0) {
                    g = val;
                    for (int j = 0; j < 20; ++j)
                        if (val == kIconOptGlyph[j]) idx = j;
                }
                gfx_.icon(g, pcx, pcy, 14.0f, pal_.accent);
            }
            gfx_.text(kIconDlgTitles[i], bx + 50, ry2, 64, 34, 12.5f, 500, pal_.text1, 0, 1);
            // 下拉框
            float cx0 = bx + 116.f, cw = 214.f, cy0 = ry2 + 3.f, ch = 30.f;
            gfx_.fillRounded(cx0, cy0, cw, ch, 7, pal_.card);
            gfx_.strokeRounded(cx0, cy0, cw, ch, 7, 1.0f, pal_.border);
            std::wstring optLbl = L"默认";
            if (!val.empty() && val.rfind(L"img:", 0) != 0) {
                for (int j = 0; j < 20; ++j)
                    if (val == kIconOptGlyph[j]) { optLbl = kIconOptName[j]; break; }
            }
            gfx_.text(optLbl, cx0 + 12, cy0, cw - 38, ch, 12.0f, 400, pal_.text1, 0, 1);
            gfx_.icon(L"\uE70D", cx0 + cw - 16, cy0 + ch / 2.f, 9.0f, pal_.text2);
            hit(cx0, cy0, cw, ch, 900 + i);
            drawButton(bx + 338, ry2 + 5, 92, 26, L"选图片…", false, 920 + i);
            drawButton(bx + 438, ry2 + 5, 66, 26, L"清除", false, 940 + i);
        }
        // 底部按钮
        float fy = by + bh - 44.f;
        drawButton(bx + bw - 20 - 80, fy, 80, 30, L"确定", true, 780);
        drawButton(bx + bw - 20 - 80 - 8 - 80, fy, 80, 30, L"取消", false, 781);
        // 符号下拉列表
        if (iconCombo_ >= 0 && iconCombo_ < kIconDlgPages) {
            float cx0 = bx + 116.f, cw = 214.f, itemH = 24.f, listH = itemH * 21.f + 8.f;
            float ly = y0 + rowH * (float)iconCombo_ + 34.f;
            if (ly + listH > by + bh - 50.f) ly = y0 + rowH * (float)iconCombo_ - listH - 2.f;
            if (ly < by + 94.f) ly = by + 94.f;
            gfx_.fillRounded(cx0, ly, cw, listH, 8, pal_.card);
            gfx_.strokeRounded(cx0, ly, cw, listH, 8, 1.0f, pal_.border);
            std::wstring cur = iconSel_[kIconDlgKeys[iconCombo_]];
            for (int j = 0; j < 21; ++j) {
                float iy = ly + 4.f + itemH * (float)j;
                std::wstring gl = j == 0 ? L"" : kIconOptGlyph[j - 1];
                std::wstring nm = j == 0 ? L"默认" : kIconOptName[j - 1];
                bool sel = (j == 0 && cur.empty()) || (j > 0 && cur == gl);
                if (sel) gfx_.fillRounded(cx0 + 4, iy, cw - 8, itemH - 1, 6, pal_.hover);
                if (j > 0) gfx_.icon(gl, cx0 + 16, iy + itemH / 2.f, 12.0f, pal_.accent);
                gfx_.text(nm, cx0 + 30, iy, cw - 40, itemH - 1, 11.5f, 400, pal_.text1, 0, 1);
                hit(cx0 + 4, iy, cw - 8, itemH - 1, 1000 + j);
            }
        }
    }

    // 自定义颜色取色器（对齐原版 ui/colorpicker.py ColorPicker）
    if (cp_) drawColorPicker();

    // 控件悬停提示（对齐原版 QToolTip 样式：卡片底 + 边框 + text1，自动折行）
    if (tipVis_ && !tipShown_.empty() && !iconDlg_ && resetConfirm_ < 0 && !openCombo_ && !cp_) {
        const float maxW = 300.f, tpx = 11.5f, lineH = 18.f;
        std::vector<std::wstring> lines;
        std::wstring cur;
        for (wchar_t ch : tipShown_) {
            if (ch == L'\n') {
                lines.push_back(cur);
                cur.clear();
                continue;
            }
            std::wstring nxt = cur + ch;
            if (!cur.empty() && gfx_.textWidth(nxt, tpx, 400) > maxW) {
                lines.push_back(cur);
                cur = std::wstring(1, ch);
            } else {
                cur = nxt;
            }
        }
        if (!cur.empty()) lines.push_back(cur);
        float tw = 0;
        for (const auto& l : lines) tw = (std::max)(tw, gfx_.textWidth(l, tpx, 400));
        float bw = tw + 22.f, bh = (float)lines.size() * lineH + 14.f;
        float tbx = tipMX_ + 14.f, tby = tipMY_ + 20.f;
        if (tbx + bw > (float)w_ - 6.f) tbx = tipMX_ - bw - 10.f;
        if (tby + bh > (float)h_ - 6.f) tby = tipMY_ - bh - 10.f;
        tbx = clampf(tbx, 6.f, (std::max)(6.f, (float)w_ - bw - 6.f));
        tby = clampf(tby, 6.f, (std::max)(6.f, (float)h_ - bh - 6.f));
        gfx_.fillRounded(tbx + 1, tby + 2, bw, bh, 6, Color{0.f, 0.f, 0.f, 0.18f});
        gfx_.fillRounded(tbx, tby, bw, bh, 6, pal_.card);
        gfx_.strokeRounded(tbx, tby, bw, bh, 6, 1.f, pal_.border);
        for (size_t i = 0; i < lines.size(); ++i)
            gfx_.text(lines[i], tbx + 11, tby + 7 + lineH * (float)i, bw - 22, lineH, tpx, 400, pal_.text1, 0, 1);
    }

    gfx_.endFrame();
    present();
    painting_ = false;
}

void Settings::present() {
    std::vector<uint8_t> px;
    int stride = 0;
    if (!gfx_.readPixels(px, stride)) return;
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;  // 普通窗口，强制不透明

    const wchar_t* dump = _wgetenv(L"WISLAND_SDUMP");
    if (dump && *dump) {
        std::ofstream of(dump, std::ios::binary | std::ios::trunc);
        if (of) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            ih.biSize = sizeof(BITMAPINFOHEADER);
            ih.biWidth = gfx_.w;
            ih.biHeight = gfx_.h;
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            ih.biCompression = BI_RGB;
            ih.biSizeImage = (DWORD)px.size();
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
            fh.bfSize = fh.bfOffBits + (DWORD)px.size();
            of.write((const char*)&fh, sizeof(fh));
            of.write((const char*)&ih, sizeof(ih));
            for (int y = gfx_.h - 1; y >= 0; --y)
                of.write((const char*)&px[(size_t)y * gfx_.w * 4], (size_t)gfx_.w * 4);
        }
    }

    HDC dc = GetDC(hwnd_);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = gfx_.w;
    bi.bmiHeader.biHeight = -gfx_.h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, 0, 0, gfx_.w, gfx_.h, 0, 0, 0, gfx_.h, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(hwnd_, dc);
}

// ---------------- 交互 ----------------

void Settings::openCombo(int base, const char* key, std::vector<std::wstring> items,
                         std::vector<std::wstring> values, float x, float y, float w) {
    popupX_ = x;
    popupY_ = y;
    popupW_ = w;
    popupBase_ = base;
    comboKey_ = key;
    comboItems_ = std::move(items);
    comboValues_ = std::move(values);
    openCombo_ = base;
    paint();
}

void Settings::commitField() {
    if (!editId_ || editKey_.empty()) return;
    Act* a = findAct(editId_);
    bool numeric = a ? a->numeric : false;
    if (numeric) {
        std::wstring t = editBuf_;
        int v = _wtoi(t.c_str());
        if (a && a->hi > a->lo)
            v = (std::max)((int)llround(a->lo), (std::min)((int)llround(a->hi), v));
        setNum(editKey_.c_str(), (double)v);
    } else if (!editKey_.empty() && editKey_[0] == '@') {
        int idx = -1;
        if (sscanf_s(editKey_.c_str(), "@preset:%d:name", &idx) == 1 && idx >= 0) {
            auto ps = loadFocusPresets(cfg_);
            if (idx < (int)ps.size()) {
                std::wstring nm = editBuf_;
                size_t a = nm.find_first_not_of(L" \t\r\n"), b = nm.find_last_not_of(L" \t\r\n");
                nm = a == std::wstring::npos ? L"" : nm.substr(a, b - a + 1);
                if (nm.empty()) nm = L"预设 " + std::to_wstring(idx + 1);
                if (nm.size() > 12) nm.resize(12);
                ps[idx].name = nm;
                storeFocusPresets(ps, activePresetIndex(cfg_, (int)ps.size()));
            }
        } else if (editKey_.rfind("@wireless_alias:", 0) == 0) {
            std::string raw = editKey_.substr(16);
            std::wstring val = editBuf_;
            size_t a = val.find_first_not_of(L" \t\r\n"), b = val.find_last_not_of(L" \t\r\n");
            val = a == std::wstring::npos ? L"" : val.substr(a, b - a + 1);
            js::Value obj;
            obj.type = js::Value::Type::Obj;
            if (const js::Value* old = cfg_->root.find("wireless.aliases"); old && old->type == js::Value::Type::Obj) {
                for (const auto& kv : old->obj)
                    if (kv.first != raw) obj.obj.push_back(kv);
            }
            bool isDefault = val.empty() || wtoUtf8(val) == raw;
            if (!isDefault) obj.obj.push_back({raw, js::Value::string(wtoUtf8(val))});
            cfg_->root.set("wireless.aliases", obj);
            cfg_->save();
            if (wirelessRefresh_) wirelessRefresh_();
            if (onChange_) onChange_();
        } else {
            temp_[editKey_] = editBuf_;
        }
    } else {
        // M-01：保存前校验自定义接口地址，明文 HTTP（非本机回环）一律拒绝
        if (editKey_ == "translate.base_url") {
            std::wstring v = editBuf_;
            size_t a = v.find_first_not_of(L" \t\r\n"), b = v.find_last_not_of(L" \t\r\n");
            v = a == std::wstring::npos ? L"" : v.substr(a, b - a + 1);
            if (!v.empty() && urlpolicy::classifyW(v) == urlpolicy::Kind::Insecure) {
                ui::messageBox(hwnd_,
                               L"接口地址必须使用 HTTPS。\n明文 http:// 会把 API Key 以未加密形式发到网络，已拒绝保存。",
                               L"不安全的接口地址", MB_OK | MB_ICONWARNING);
                editId_ = 0;
                editKey_.clear();
                editBuf_.clear();
                paint();
                return;
            }
        }
        setStr(editKey_.c_str(), editBuf_, false);
    }
    editId_ = 0;
    editKey_.clear();
    editBuf_.clear();
    paint();
}

// 配置文件导出/导入用：同目录唯一临时文件 + 原子替换（对齐原版 _export_config）
static bool writeExportAtomic(const std::wstring& target, const std::string& text) {
    std::wstring tmp = target + L".tmp";
    size_t slash = target.find_last_of(L"\\/");
    std::wstring dir = slash == std::wstring::npos ? L"." : target.substr(0, slash);
    wchar_t randPart[16]{};
    uint64_t seed = GetTickCount64() ^ ((uint64_t)GetCurrentProcessId() << 20);
    for (int i = 0; i < 6; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        randPart[i] = L"0123456789abcdef"[(seed >> 60) & 0xF];
    }
    tmp = dir + L"\\.wisland-export-" + randPart + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = text.empty() ? TRUE : WriteFile(h, text.data(), (DWORD)text.size(), &wrote, nullptr);
    if (ok && wrote != (DWORD)text.size()) ok = FALSE;
    if (ok) ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

void Settings::openIconDialog() {
    iconSel_.clear();
    if (cfg_) {
        if (const js::Value* g = cfg_->root.path("icon.glyphs"); g && g->type == js::Value::Type::Obj) {
            for (const auto& kv : g->obj) {
                if (kv.second.type != js::Value::Type::Str || kv.second.str.empty()) continue;
                int n = MultiByteToWideChar(CP_UTF8, 0, kv.second.str.c_str(), (int)kv.second.str.size(), nullptr, 0);
                if (n <= 0) continue;
                std::wstring w((size_t)n, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, kv.second.str.c_str(), (int)kv.second.str.size(), w.data(), n);
                iconSel_[kv.first] = w;
            }
        }
    }
    iconDlg_ = true;
    iconCombo_ = -1;
    openCombo_ = 0;
}

void Settings::applyIconDialog() {
    if (cfg_) {
        js::Value obj;
        obj.type = js::Value::Type::Obj;
        for (const auto& kv : iconSel_) {
            if (kv.second.empty()) continue;
            int n = WideCharToMultiByte(CP_UTF8, 0, kv.second.c_str(), (int)kv.second.size(), nullptr, 0, nullptr, nullptr);
            std::string u((size_t)(n > 0 ? n : 0), '\0');
            if (n > 0) WideCharToMultiByte(CP_UTF8, 0, kv.second.c_str(), (int)kv.second.size(), u.data(), n, nullptr, nullptr);
            js::Value v;
            v.type = js::Value::Type::Str;
            v.str = u;
            obj.obj.emplace_back(kv.first, std::move(v));
        }
        cfg_->root.set("icon.glyphs", obj);
        cfg_->save();
    }
    iconDlg_ = false;
    iconCombo_ = -1;
    if (onChange_) onChange_();
    paint();
}

void Settings::pickIconImage(const std::string& key) {
    std::wstring label = key == "home" ? L"主页" : key == "launch" ? L"快速启动" : key == "ctl" ? L"控制" :
                         key == "msg" ? L"消息" : key == "weather" ? L"天气" : key == "clip" ? L"剪贴板" :
                         key == "trans" ? L"翻译" : key == "perf" ? L"性能" : key == "todo" ? L"待办" :
                         key == "schedule" ? L"日程" : L"专注";
    wchar_t file[MAX_PATH]{};
    std::wstring title = L"为「" + label + L"」选择图标";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"图标图片 (*.png;*.jpg;*.jpeg;*.ico;*.bmp)\0*.png;*.jpg;*.jpeg;*.ico;*.bmp\0所有文件 (*.*)\0*.*\0\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    std::wstring src = file;
    std::wstring ext = L".png";
    size_t dot = src.find_last_of(L'.');
    if (dot != std::wstring::npos && src.size() - dot <= 5) {
        ext = src.substr(dot);
        for (auto& ch : ext) if (ch >= L'A' && ch <= L'Z') ch = (wchar_t)(ch - L'A' + L'a');
    }
    std::wstring dir = iconDirPath();
    if (dir.empty()) return;
    // 逐级建目录：...\Wisland\data\icons
    size_t p1 = dir.find(L"\\data\\");
    if (p1 != std::wstring::npos) CreateDirectoryW(dir.substr(0, p1 + 5).c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring keyw(key.begin(), key.end());
    std::wstring dest = dir + L"\\" + keyw + ext;
    if (!CopyFileW(src.c_str(), dest.c_str(), FALSE)) {
        ui::messageBox(hwnd_, L"无法写入图标目录，请检查磁盘权限。", L"复制失败", MB_ICONWARNING | MB_OK);
        return;
    }
    iconSel_[key] = L"img:" + keyw + ext;
    iconCombo_ = -1;
    paint();
}

void Settings::onClick(int id) {
    if (cp_) {
        if (id == 760) {
            cp_ = false;
            cpDrag_ = 0;
            cpHexEdit_ = false;
            paint();
        } else if (id == 761) {
            cpAccept();
        } else if (id == 762) {
            cpHexEdit_ = true;
            cpHexFresh_ = true;
            paint();
        }
        return;
    }
    if (iconDlg_) {
        if (id == 780) {
            applyIconDialog();
            return;
        }
        if (id == 781) {
            iconDlg_ = false;
            iconCombo_ = -1;
            paint();
            return;
        }
        if (id >= 1000 && id < 1021) {
            if (iconCombo_ >= 0 && iconCombo_ < kIconDlgPages) {
                int opt = id - 1000;
                iconSel_[kIconDlgKeys[iconCombo_]] = opt == 0 ? L"" : std::wstring(kIconOptGlyph[opt - 1]);
                iconCombo_ = -1;
                paint();
            }
            return;
        }
        if (id >= 920 && id < 931) {
            pickIconImage(kIconDlgKeys[id - 920]);
            return;
        }
        if (id >= 940 && id < 951) {
            iconSel_[kIconDlgKeys[id - 940]] = L"";
            iconCombo_ = -1;
            paint();
            return;
        }
        if (id >= 900 && id < 911) {
            int r = id - 900;
            iconCombo_ = (iconCombo_ == r) ? -1 : r;
            paint();
            return;
        }
        return;
    }
    if (resetConfirm_ >= 0) {
        if (id == 740) {
            restorePageDefaults(resetConfirm_);
        } else if (id == 741) {
            resetConfirm_ = -1;
            paint();
        }
        return;
    }
    if (id >= 500 && id < 516) {
        if (editId_) commitField();
        tab_ = id - 500;
        openCombo_ = 0;
        scrollY_ = 0;
        if (tab_ == 14) refreshDiagnostics();
        paint();
        return;
    }
    if (openCombo_ && id >= popupBase_ && id < popupBase_ + (int)comboValues_.size()) {
        int idx = id - popupBase_;
        std::wstring v = comboValues_[idx];
        setStr(comboKey_.c_str(), v, false);
        if (comboKey_ == "island.theme") {
            std::string n = wtoUtf8(v);
            if (n == "auto") n = "dark";
            g_theme.set(n);
            buildPal();
        } else if (comboKey_ == "ui.settings_theme") {
            buildPal();
        }
        openCombo_ = 0;
        paint();
        return;
    }

    Act* a = findAct(id);
    if (!a) return;
    switch (a->kind) {
        case KToggle: {
            if (a->key.rfind("@wireless_hide:", 0) == 0) {
                std::string raw = a->key.substr(15);
                auto hl = strList("wireless.hidden");
                auto it = std::find(hl.begin(), hl.end(), raw);
                if (it != hl.end()) hl.erase(it);
                else hl.push_back(raw);
                setStrList("wireless.hidden", hl);
                if (wirelessRefresh_) wirelessRefresh_();
                paint();
                break;
            }
            if (a->key.rfind("notify.mute.", 0) == 0) {
                std::string kind = a->key.substr(12);
                auto ml = strList("notify.muted_apps");
                auto it = std::find(ml.begin(), ml.end(), kind);
                if (it != ml.end()) ml.erase(it);
                else ml.push_back(kind);
                setStrList("notify.muted_apps", ml);
                paint();
                break;
            }
            if (a->key == "app.autostart") {
                setAutostart(!autostartEnabled());
                setBool("app.autostart", autostartEnabled());
                paint();
                break;
            }
            bool nv = !getBool(a->key.c_str(), toggleDefault(a->key.c_str()));
            setBool(a->key.c_str(), nv);
            // 总是显示表情 / 总是显示信息 互斥（对齐原版 settings.py 的联动）
            if (nv && a->key == "island.always_show_pet") setBool("island.always_show_info", false);
            else if (nv && a->key == "island.always_show_info") setBool("island.always_show_pet", false);
            if (a->key == "island.compact_auto_cycle") {
                // 自动轮播开关只控制是否轮换；表情 / 信息时长分别由 cycle_pet_s / cycle_info_s 管理
            }
            paint();
            break;
        }
        case KToggleNum: {
            double v = getNum(a->key.c_str(), 0);
            double nv = 0;
            if (a->key == "island.hover_expand_ms")
                nv = v > 0 ? 0 : (a->lo > 0 ? a->lo : 200);
            else if (a->key == "island.collapse_delay_ms")
                nv = v > 0 ? 0 : (a->lo > 0 ? a->lo : 240);
            else if (a->key == "island.fps_idle")
                nv = v <= 36.001 ? 60 : 24;
            else if (a->key == "island.fps_media")
                nv = v <= 45.001 ? 60 : 30;
            else if (a->key == "island.fps_active")
                nv = v >= 50.0 ? 30 : 60;
            else
                nv = v > 0 ? 0 : (a->lo > 0 ? a->lo : 1);
            setNum(a->key.c_str(), nv);
            paint();
            break;
        }
        case KSeg: {
            setStr(a->key.c_str(), a->vals.empty() ? L"" : a->vals[a->idx], false);
            if (a->key == "island.theme") {
                std::string n = wtoUtf8(a->vals[a->idx]);
                if (n == "auto") n = "dark";
                g_theme.set(n);
                buildPal();
            } else if (a->key == "ui.settings_theme") {
                buildPal();
            }
            paint();
            break;
        }
        case KField: {
            if (editId_) commitField();
            editId_ = id;
            editKey_ = a->key;
            if (a->numeric) {
                wchar_t buf[32];
                swprintf(buf, 32, L"%d", (int)llround(getNum(a->key.c_str(), 0)));
                editBuf_ = buf;
            } else {
                editBuf_ = fieldVal(a->key);
            }
            ::SetFocus(hwnd_);
            paint();
            break;
        }
        case KCombo: {
            std::vector<std::wstring> items = a->labels;
            std::vector<std::wstring> vals = a->vals;
            if (items.empty()) {
                for (auto& v : vals) items.push_back(v);
            }
            if (vals.size() < items.size()) vals = items;
            openCombo(20000, a->key.c_str(), items, vals, a->r.x, a->r.y + a->r.h + 4, a->r.w);
            break;
        }
        case KStepper: {
            if (a->key.size() > 8 && a->key[0] == '@' && a->key.rfind("@preset", 0) == 0) {
                int idx = -1;
                if (sscanf_s(a->key.c_str(), "@preset%*c:%d", &idx) == 1 && idx >= 0) {
                    auto ps = loadFocusPresets(cfg_);
                    if (idx < (int)ps.size()) {
                        int& field = a->key[7] == 'f' ? ps[idx].focus : ps[idx].brk;
                        int nv = field + (int)llround(a->step);
                        nv = (std::max)((int)llround(a->lo), (std::min)((int)llround(a->hi), nv));
                        field = nv;
                        storeFocusPresets(ps, idx);
                        paint();
                    }
                }
                break;
            }
            double v = getNum(a->key.c_str(), a->lo);
            double nv = v + a->step;
            if (a->step > 0) nv = (std::min)(a->hi, nv);
            else nv = (std::max)(a->lo, nv);
            setNum(a->key.c_str(), nv);
            paint();
            break;
        }
        case KSlider:
        case KSliderEdge: {
            setSliderFromX(*a, clickX_);
            paint();
            break;
        }
        case KPageRow: {
            if (a->action == L"up") {
                movePage(a->key, -1);
            } else if (a->action == L"down") {
                movePage(a->key, 1);
            } else {
                togglePage(a->key);
            }
            paint();
            break;
        }
        case KFieldBtns: {
            if (a->action == L"browse") {
                wchar_t file[MAX_PATH * 2]{};
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd_;
                ofn.lpstrFilter = L"可执行文件 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH * 2;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetOpenFileNameW(&ofn)) setStr(a->key.c_str(), file, false);
            } else {
                std::wstring p = detectAppPath(a->key);
                if (!p.empty()) setStr(a->key.c_str(), p, false);
            }
            paint();
            break;
        }
        case KBtns: {
            if (a->key.rfind("cpov:", 0) == 0) {
                std::string k = a->key.substr(5);
                std::wstring title = (k == "live.overlay.outline_color") ? L"字边框颜色" : L"字内颜色";
                const char* def = (k == "live.overlay.outline_color") ? "#000000" : "#FFFFFF";
                std::wstring cur = getStr(k.c_str(), def);
                if (editId_) commitField();
                openColorPicker(title.c_str(), k, cur);
            } else if (a->key == "ov_reset") {
                if (cfg_) {
                    cfg_->root.set("live.overlay.x", js::Value::number(-1));
                    cfg_->root.set("live.overlay.y", js::Value::number(-1));
                    cfg_->save();
                }
                if (onOverlayReset_) onOverlayReset_();
                if (onChange_) onChange_();
                paint();
            } else if (a->key == "cp_start" || a->key == "cp_end") {
                bool end = a->key == "cp_end";
                std::wstring cur = end ? getStr("skin.custom.accent2", "") : getStr("skin.custom.accent", "");
                if (cur.empty()) {
                    if (end) {
                        unsigned c1 = 0x3B82F6u;
                        if (!themeParseHex(wtoUtf8(getStr("skin.custom.accent", "#3b82f6")), c1)) c1 = 0x3B82F6u;
                        unsigned c2 = themeAutoSecond(c1);
                        wchar_t buf[16];
                        swprintf(buf, 16, L"#%06x", c2 & 0xFFFFFFu);
                        cur = buf;
                    } else {
                        cur = L"#3b82f6";
                    }
                }
                if (editId_) commitField();
                openColorPicker(end ? L"结束色" : L"起始色",
                                end ? "skin.custom.accent2" : "skin.custom.accent", cur);
            } else if (a->key == "reset_page") {
                resetConfirm_ = tab_;
                paint();
            } else if (a->key == "icon_dialog") {
                openIconDialog();
                paint();
            } else if (a->key == "open_config") {
                std::wstring args = L"/select,\"" + cfg_->path + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr,
                              SW_SHOWNORMAL);
            } else if (a->key == "open_dir") {
                std::wstring dir = cfg_->path;
                size_t p = dir.find_last_of(L"\\/");
                if (p != std::wstring::npos) dir = dir.substr(0, p);
                ShellExecuteW(nullptr, L"open", L"explorer.exe", dir.c_str(), nullptr,
                              SW_SHOWNORMAL);
            } else if (a->key == "reload") {
                cfg_->load();
                buildPal();
                if (onChange_) onChange_();
                paint();
            } else if (a->key == "export") {
                // 导出配置：.json 另存为；含密钥/邮箱密码先提示；写临时文件后原子替换
                std::wstring defPath;
                wchar_t up[MAX_PATH]{};
                if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH))
                    defPath = std::wstring(up) + L"\\Desktop\\灵动moss-config.json";
                wchar_t file[MAX_PATH * 2]{};
                wcsncpy_s(file, defPath.c_str(), _TRUNCATE);
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd_;
                ofn.lpstrFilter = L"JSON 配置文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH * 2;
                ofn.lpstrDefExt = L"json";
                ofn.lpstrTitle = L"导出 灵动moss 配置";
                ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetSaveFileNameW(&ofn)) {
                    auto nonempty = [&](const char* k) {
                        const js::Value* v = cfg_->root.path(k);
                        return v && v->type == js::Value::Type::Str && !v->str.empty();
                    };
                    bool secret = nonempty("translate.api_key") || nonempty("weather.api_key");
                    if (!secret) {
                        if (const js::Value* arr = cfg_->root.path("mail.imap"); arr && arr->type == js::Value::Type::Arr) {
                            for (const auto& it : arr->arr) {
                                const js::Value* pd = it.find("password");
                                if (pd && pd->type == js::Value::Type::Str && !pd->str.empty()) secret = true;
                            }
                        }
                    }
                    if (secret) {
                        int r = ui::messageBox(hwnd_,
                                            L"当前配置包含翻译/天气 API Key 或邮箱密码等敏感信息。\n"
                                            L"导出的 JSON 中这些字段会用 Windows DPAPI 加密（仅当前 Windows 用户可在本机解密），\n"
                                            L"其它机器/用户无法直接复用，请妥善保管，不要发给他人。\n\n是否继续导出？",
                                            L"导出包含敏感信息", MB_YESNO | MB_ICONQUESTION);
                        if (r != IDYES) {
                            paint();
                            break;
                        }
                    }
                    cfg_->save();
                    // M-03：导出与磁盘一致，凭据字段只写 DPAPI 密文，不落明文
                    std::string text = cfg_->dumpEncrypted();
                    std::wstring out = file;
                    if (writeExportAtomic(out, text)) {
                        ui::messageBox(hwnd_, (L"配置已导出至：\n" + out).c_str(), L"导出成功",
                                    MB_ICONINFORMATION | MB_OK);
                    } else {
                        ui::messageBox(hwnd_,
                                    L"无法导出配置：写入目标文件失败（可检查目录权限或磁盘空间）。", L"导出失败",
                                    MB_ICONWARNING | MB_OK);
                    }
                }
                paint();
            } else if (a->key == "import") {
                // 导入配置：文件必须是 JSON 对象；先校验，再备份当前配置，最后原子落盘；失败不改动当前配置
                wchar_t file[MAX_PATH * 2]{};
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd_;
                ofn.lpstrFilter = L"JSON 配置文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH * 2;
                ofn.lpstrTitle = L"导入 灵动moss 配置";
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetOpenFileNameW(&ofn)) {
                    std::wstring inPath = file;
                    std::string raw;
                    {
                        std::ifstream f(inPath, std::ios::binary);
                        if (f) raw.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    }
                    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
                        (unsigned char)raw[2] == 0xBF)
                        raw.erase(0, 3);
                    std::string jerr;
                    js::Value parsed = js::Value::parse(raw, &jerr);
                    if (raw.empty() || parsed.type != js::Value::Type::Obj) {
                        ui::messageBox(hwnd_,
                                    L"无法导入配置，当前配置保持不变：\n文件不是有效的 JSON 配置对象（根节点必须是 {}）。",
                                    L"导入失败", MB_ICONWARNING | MB_OK);
                        paint();
                        break;
                    }
                    // 基础结构校验：已知顶层配置段必须是对象，其余未知段保留（兼容新旧版本）
                    const char* objSecs[] = {"island", "skin", "icon", "hotkeys", "media", "camera",
                                             "notify", "stocks", "weather", "brightness", "ui", "clash",
                                             "translate", "apps", "mail", "live", "learn", "clipboard",
                                             "todo", "schedule", "wireless", "focus", "health", "dock",
                                             "updates", "app", "launcher"};
                    std::wstring bad;
                    for (const char* sec : objSecs) {
                        const js::Value* sv = parsed.find(sec);
                        if (sv && strcmp(sec, "launcher") != 0 && sv->type != js::Value::Type::Obj) {
                            if (!bad.empty()) bad += L"；";
                            bad += utf8toW(sec) + L" 应为对象";
                        }
                    }
                    if (!bad.empty()) {
                        ui::messageBox(hwnd_,
                                    (L"配置文件校验未通过，当前配置保持不变：\n\n• " + bad).c_str(), L"导入失败",
                                    MB_ICONWARNING | MB_OK);
                        paint();
                        break;
                    }
                    std::wstring bakPath;
                    if (!cfg_->backup(L"import", &bakPath)) {
                        ui::messageBox(hwnd_,
                                    L"无法导入配置，当前配置保持不变：\n备份当前配置失败（请检查配置目录写入权限）。",
                                    L"导入失败", MB_ICONWARNING | MB_OK);
                        paint();
                        break;
                    }
                    if (!cfg_->applyValidated(parsed)) {
                        ui::messageBox(hwnd_,
                                    L"无法导入配置，当前配置保持不变：写入 config.json 失败。", L"导入失败",
                                    MB_ICONWARNING | MB_OK);
                        paint();
                        break;
                    }
                    buildPal();
                    reloadValues();
                    if (onChange_) onChange_();
                    paint();
                    ui::messageBox(hwnd_,
                                (L"配置已导入并立即生效。\n导入前配置已备份至：\n" + bakPath).c_str(), L"导入成功",
                                MB_ICONINFORMATION | MB_OK);
                }
                paint();
            } else if (a->key == "github") {
                ShellExecuteW(nullptr, L"open",
                              L"https://github.com/Railsmon/wisland-moss", nullptr, nullptr,
                              SW_SHOWNORMAL);
            } else if (a->key == "check_update") {
                startUpdateCheck(false);
            } else if (a->key == "download_update") {
                startUpdateDownload();
            } else if (a->key == "cancel_download") {
                if (updJob_ && updState_ == 3) {
                    updJob_->cancel();
                    updCancelEnabled_ = false;
                    updStatus_ = L"正在取消…（已下载部分会保留，下次续传）";
                    paint();
                }
            } else if (a->key == "uninstall") {
                std::wstring self = L"";
                wchar_t sp[MAX_PATH]{};
                GetModuleFileNameW(nullptr, sp, MAX_PATH);
                self = sp;
                size_t k = self.find_last_of(L'\\');
                std::wstring dir = k == std::wstring::npos ? L"" : self.substr(0, k);
                std::wstring un;
                for (auto* nm : {L"\\Uninstall.exe", L"\\unins000.exe"}) {
                    std::wstring p = dir + nm;
                    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        un = p;
                        break;
                    }
                }
                if (!un.empty()) {
                    ShellExecuteW(nullptr, L"open", un.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
                } else {
                    ui::messageBox(hwnd_,
                                L"当前目录未找到卸载程序，可在「Windows 设置 → 应用 → 已安装的应用」里卸载。",
                                L"提示", MB_ICONINFORMATION | MB_OK);
                }
            } else if (a->key == "pos_dec" || a->key == "pos_inc") {
                double v = getNum("island.pos_frac", 0.5) * 100.0;
                v += (a->key == "pos_inc" ? 5 : -5);
                v = (std::max)(0.0, (std::min)(100.0, v));
                setNum("island.pos_frac", v / 100.0);
                paint();
            } else if (a->key == "pos_center") {
                setNum("island.pos_frac", 0.5);
                paint();
            } else if (a->key == "reset") {
                setNum("island.scale", 1.0);
                paint();
            } else if (a->key == "open_launch") {
                if (onOpenLaunch_) onOpenLaunch_();
            } else if (a->key == "open_focus") {
                if (onOpenFocus_) onOpenFocus_();
            } else if (a->key.rfind("open_", 0) == 0 && a->key != "open_config" && a->key != "open_dir") {
                if (onOpenPage_) onOpenPage_(a->key.substr(5));
            } else if (a->key == "wireless_scan") {
                if (wirelessRefresh_) wirelessRefresh_();
                if (onChange_) onChange_();
                paint();
            } else if (a->key == "wireless_unhide") {
                setStrList("wireless.hidden", {});
                if (wirelessRefresh_) wirelessRefresh_();
                paint();
            } else if (a->key == "camera_scan") {
                if (cameraRefresh_) cameraRefresh_();
                camera::requestRefresh();
                paint();
            } else if (a->key == "fetch_models") {
                if (fetchingModels_) break;
                auto trimw = [](std::wstring s) {
                    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
                    return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
                };
                std::wstring key = trimw(getStr("translate.api_key", ""));
                std::wstring base = trimw(getStr("translate.base_url", ""));
                if (key.empty()) {
                    ui::messageBox(hwnd_, L"先填好上面的 API Key，再抓取模型名。", L"还没有 API Key",
                                   MB_OK | MB_ICONINFORMATION);
                    paint();
                    break;
                }
                if (base.empty()) base = L"https://api.deepseek.com";
                fetchingModels_ = true;
                paint();
                HWND h = hwnd_;
                bool queued = taskPool_.submit([h, key, base]() {
                    postOwnedMessage(h, WM_APP + 206, new FetchModelsResult(fetchModelsHttp(key, base)));
                });
                if (!queued) {
                    fetchingModels_ = false;
                    paint();
                }
            } else if (a->key == "notify_clear_hist") {
                if (onNotifyClear_) onNotifyClear_();
                paint();
            } else if (a->key == "diag_refresh") {
                diagCopied_ = false;
                refreshDiagnostics();
                paint();
            } else if (a->key == "diag_copy") {
                if (diagReport_.empty()) refreshDiagnostics();
                bool copied = false;
                if (OpenClipboard(hwnd_)) {
                    EmptyClipboard();
                    size_t bytes = (diagReport_.size() + 1) * sizeof(wchar_t);
                    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
                    if (h) {
                        void* ptr = GlobalLock(h);
                        if (ptr) {
                            memcpy(ptr, diagReport_.c_str(), bytes);
                            GlobalUnlock(h);
                            if (SetClipboardData(CF_UNICODETEXT, h)) {
                                h = nullptr;  // 所有权已交给剪贴板
                                copied = true;
                            }
                        }
                        if (h) GlobalFree(h);
                    }
                    CloseClipboard();
                }
                diagCopied_ = copied;
                if (copied) SetTimer(hwnd_, 3, 1400, nullptr);
                paint();
            } else if (a->key == "diag_export") {
                // 导出诊断：功能运行状况 + 当前完整配置（敏感字段已脱敏），UTF-8 文本
                refreshDiagnostics();
                SYSTEMTIME st{};
                GetLocalTime(&st);
                std::wstring defPath;
                wchar_t up[MAX_PATH]{};
                if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH)) {
                    defPath = std::wstring(up) + L"\\Desktop";
                    DWORD attr = GetFileAttributesW(defPath.c_str());
                    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) defPath = up;
                    wchar_t nm[128];
                    swprintf(nm, 128, L"\\灵动moss-诊断信息-%04d%02d%02d-%02d%02d%02d.txt", st.wYear, st.wMonth,
                             st.wDay, st.wHour, st.wMinute, st.wSecond);
                    defPath += nm;
                }
                wchar_t file[MAX_PATH * 2]{};
                wcsncpy_s(file, defPath.c_str(), _TRUNCATE);
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd_;
                ofn.lpstrFilter = L"诊断信息文本 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH * 2;
                ofn.lpstrDefExt = L"txt";
                ofn.lpstrTitle = L"导出 灵动moss 诊断信息";
                ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetSaveFileNameW(&ofn)) {
                    wchar_t tb[64];
                    swprintf(tb, 64, L"%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour,
                             st.wMinute, st.wSecond);
                    std::string text = buildDiagExportText(*cfg_, diagReport_, updater::appVersion(), tb);
                    std::wstring out = file;
                    if (writeExportAtomic(out, std::string("\xEF\xBB\xBF") + text)) {
                        ui::messageBox(hwnd_,
                                       (L"诊断信息已导出至：\n" + out +
                                        L"\n\n包含功能运行状况与当前配置，API Key、密码等敏感信息已脱敏。")
                                           .c_str(),
                                       L"导出成功", MB_OK | MB_ICONINFORMATION);
                    } else {
                        ui::messageBox(hwnd_,
                                       L"无法导出诊断信息：写入目标文件失败（可检查目录权限或磁盘空间）。",
                                       L"导出失败", MB_OK | MB_ICONWARNING);
                    }
                }
                paint();
            } else if (a->key == "prov_add") {
                if (editId_) commitField();
                temp_.clear();
                addingProv_ = true;
                scrollY_ = 0;
                paint();
            } else if (a->key == "prov_save") {
                if (editId_) commitField();
                std::wstring n = temp_["@prov.name"], u = temp_["@prov.url"],
                             k = temp_["@prov.key"];
                // M-01：额度查询接口会携带 Key，保存前校验必须为 HTTPS（本机回环除外）
                std::wstring uu = u;
                size_t ua = uu.find_first_not_of(L" \t\r\n"), ub = uu.find_last_not_of(L" \t\r\n");
                if (ua != std::wstring::npos) uu = uu.substr(ua, ub - ua + 1);
                bool insecure = !uu.empty() && urlpolicy::classifyW(uu) == urlpolicy::Kind::Insecure;
                if (insecure) {
                    ui::messageBox(hwnd_,
                                   L"服务地址必须使用 HTTPS。\n明文 http:// 会把 API Key 以未加密形式发到网络，已拒绝保存。",
                                   L"不安全的接口地址", MB_OK | MB_ICONWARNING);
                } else if (!n.empty() && !u.empty() && !k.empty()) {
                    addProvider(n, u, k);
                    addingProv_ = false;
                    temp_.clear();
                }
                paint();
            } else if (a->key == "prov_cancel") {
                addingProv_ = false;
                temp_.clear();
                paint();
            } else if (a->key.rfind("prov_del:", 0) == 0) {
                delProvider(atoi(a->key.substr(9).c_str()));
                paint();
            } else if (a->key == "dock_center") {
                setNum("dock.offset", 0.5);
                paint();
            } else if (a->key == "dock_opacity_clear") {
                setNum("dock.bg_opacity", 0.0);
                paint();
            } else if (a->key == "dock_zoom_reset") {
                setNum("dock.zoom_scale", 1.0);
                paint();
            } else if (a->key == "preset_add") {
                auto ps = loadFocusPresets(cfg_);
                if (ps.size() < 6) {
                    ps.push_back({L"预设 " + std::to_wstring(ps.size() + 1), 25, 5});
                    storeFocusPresets(ps, activePresetIndex(cfg_, (int)ps.size()));
                }
                paint();
            } else if (a->key.rfind("preset_use:", 0) == 0) {
                int idx = atoi(a->key.substr(11).c_str());
                auto ps = loadFocusPresets(cfg_);
                if (idx >= 0 && idx < (int)ps.size()) storeFocusPresets(ps, idx);
                paint();
            } else if (a->key.rfind("preset_del:", 0) == 0) {
                int idx = atoi(a->key.substr(11).c_str());
                auto ps = loadFocusPresets(cfg_);
                if (ps.size() > 1 && idx >= 0 && idx < (int)ps.size()) {
                    int active = activePresetIndex(cfg_, (int)ps.size());
                    if (idx == active) active = (std::max)(0, idx - 1);
                    else if (idx < active) --active;
                    ps.erase(ps.begin() + idx);
                    storeFocusPresets(ps, active);
                }
                paint();
            } else if (a->key == "icon_reset") {
                setNum("icon.size", 1.0);
                paint();
            } else if (a->key == "model_check") {
                paint();
            } else if (a->key == "model_dl") {
                bool downloading = liveModelFn_ && liveModelFn_().downloading;
                if (liveModelToggle_) liveModelToggle_(!downloading);
                paint();
            } else if (a->key == "lhm_dl") {
                lhmStartDownload();
                paint();
            } else if (a->key == "lhm_start") {
                lhmLaunch();
                paint();
            } else if (a->key == "anki_test") {
                testAnkiConnection();
                paint();
            } else if (a->key == "anki_push") {
                int total = 0, todo = 0;
                if (learnInfoFn_) {
                    auto pr = learnInfoFn_();
                    total = pr.first;
                    todo = pr.second;
                }
                if (todo > 0) {
                    ankiStatus_ = L"推送 " + std::to_wstring(todo) + L" 条…";
                    ankiStatusKind_ = 2;
                    ankiPushing_ = true;
                    if (learnPushFn_) learnPushFn_();
                    if (!learnSyncingFn_) {
                        // 没有运行状态钩子时退回立即按最新计数展示
                        ankiPushing_ = false;
                        if (learnInfoFn_) {
                            auto pr2 = learnInfoFn_();
                            total = pr2.first;
                            todo = pr2.second;
                        }
                        ankiStatus_ = total == 0 ? L"单词本还是空的"
                                      : todo > 0 ? std::to_wstring(total) + L" 条生词 · " +
                                                       std::to_wstring(todo) + L" 条待推送"
                                                 : std::to_wstring(total) + L" 条生词 · 已全部推送";
                        ankiStatusKind_ = total == 0 ? 2 : 0;
                    }
                } else if (total <= 0) {
                    ankiStatus_ = L"单词本还是空的";
                    ankiStatusKind_ = 2;
                } else {
                    ankiStatus_ = std::to_wstring(total) + L" 条生词 · 已全部推送";
                    ankiStatusKind_ = 0;
                }
                paint();
            } else if (a->key == "dock_export" || a->key == "dock_import" || a->key == "dock_restore") {
                dockLayoutAction(a->key);
                paint();
            }
            break;
        }
        default: break;
    }
}

LRESULT CALLBACK Settings::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Settings* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (Settings*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->hwnd_ = h;
    } else {
        self = (Settings*)GetWindowLongPtrW(h, GWLP_USERDATA);
    }
    if (!self) return DefWindowProcW(h, msg, wp, lp);
    return self->handle(msg, wp, lp);
}

LRESULT Settings::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                paint();
            }
            return 0;
        case WM_GETMINMAXINFO: {
            MINMAXINFO* mm = (MINMAXINFO*)lp;
            RECT rc{0, 0, (LONG)(840 * dpi_), (LONG)(560 * dpi_)};
            DWORD style = (DWORD)GetWindowLongPtrW(hwnd_, GWL_STYLE);
            AdjustWindowRectEx(&rc, style, FALSE, 0);
            mm->ptMinTrackSize.x = rc.right - rc.left;
            mm->ptMinTrackSize.y = rc.bottom - rc.top;
            return 0;
        }
        case WM_DPICHANGED: {
            dpi_ = (float)(HIWORD(wp)) / 96.0f;
            RECT* r = (RECT*)lp;
            SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            paint();
            return 0;
        }
        case WM_TIMER:
            if (wp == 2) {
                onUpdateProgressTick();
                return 0;
            }
            if (wp == 3) {
                diagCopied_ = false;
                paint();
                return 0;
            }
            if (wp == 1 && ankiTesting_) {
                bool done = false;
                std::wstring res;
                int kind = 2;
                {
                    std::lock_guard<std::mutex> lk(ankiTestShared_->mx);
                    done = ankiTestShared_->done;
                    if (done) {
                        res = ankiTestShared_->result;
                        kind = ankiTestShared_->kind;
                        ankiTestShared_->done = false;
                    }
                }
                if (done) {
                    ankiTesting_ = false;
                    ankiStatus_ = res;
                    ankiStatusKind_ = kind;
                    paint();
                    return 0;
                }
            }
            if (wp == 1 && ankiPushing_) {
                bool running = learnSyncingFn_ ? learnSyncingFn_() : false;
                if (!running) {
                    ankiPushing_ = false;
                    std::wstring err = learnLastErrFn_ ? learnLastErrFn_() : L"";
                    if (!err.empty()) {
                        if (err.size() > 52) err = err.substr(0, 52);
                        ankiStatus_ = L"推送失败：" + err;
                        ankiStatusKind_ = 3;
                    } else {
                        int total = 0, todo = 0;
                        if (learnInfoFn_) {
                            auto pr = learnInfoFn_();
                            total = pr.first;
                            todo = pr.second;
                        }
                        if (total == 0) {
                            ankiStatus_ = L"单词本还是空的";
                            ankiStatusKind_ = 2;
                        } else if (todo > 0) {
                            ankiStatus_ = std::to_wstring(total) + L" 条生词 · " +
                                          std::to_wstring(todo) + L" 条待推送";
                            ankiStatusKind_ = 0;
                        } else {
                            ankiStatus_ = std::to_wstring(total) + L" 条生词 · 已全部推送";
                            ankiStatusKind_ = 0;
                        }
                    }
                    paint();
                    return 0;
                }
            }
            if (wp == 1 && tab_ == 8) {
                CameraSnapshot cd = cameraFn_ ? cameraFn_() : camera::readOnceCached();
                std::string sig = wtoUtf8(cd.state) + "|" + (cd.supported ? "1" : "0") + "|" +
                                  wtoUtf8(cd.watchMode) + "|" + std::to_string((long long)cd.lastCheck) + "|" +
                                  std::to_string((long long)cd.lastChange) + "|" + wtoUtf8(cd.appName);
                if (sig != cameraSig_) {
                    cameraSig_ = sig;
                    paint();
                    return 0;
                }
            }
            if (wp == 1 && tab_ == 10 && liveModelFn_) {
                LiveModelInfo mi = liveModelFn_();
                if (mi.downloading) {
                    paint();
                    return 0;
                }
            }
            if (wp == 1 && tab_ == 6 && wirelessFn_) {
                std::vector<WDev> now = wirelessFn_();
                std::string sig;
                for (const auto& d : now) {
                    sig += wtoUtf8(d.name);
                    sig += '|';
                    sig += std::to_string(d.pct);
                    sig += d.charging ? "c" : "n";
                    sig += d.kind;
                    sig += ';';
                }
                if (sig != wlSig_) {
                    wlSig_ = sig;
                    paint();
                    return 0;
                }
            }
            if (!tipKey_.empty() && !tipVis_ && !dragId_ && GetTickCount64() - tipHoverAt_ >= 500) {
                std::wstring s = tipPending_.empty() ? tipFor(tipId_) : tipPending_;
                if (!s.empty()) {
                    tipShown_ = s;
                    tipVis_ = true;
                    paint();
                    return 0;
                }
            }
            caretOn_ = !caretOn_;
            if (editId_ || (cp_ && cpHexEdit_)) paint();
            return 0;
        case WM_APP + 201: {
            // 后台检查更新完成
            std::unique_ptr<updater::UpdateInfo> info((updater::UpdateInfo*)lp);
            if (!info) return 0;
            if (updState_ == 1) updState_ = 0;
            if (!info->ok) {
                updStatus_ = L"检查失败：" + (info->error.empty() ? L"网络错误" : info->error);
                paint();
            } else if (info->has_update) {
                updInfo_ = *info;
                updState_ = 2;
                updStatus_ = L"发现新版本：" + info->latest + L"（当前 v" + info->current + L"）";
                paint();
                if (!info->asset_url.empty()) {
                    std::wstring assetName = info->asset_name.empty() ? (L"wisland-" + info->latest + L".exe") : info->asset_name;
                    int q = ui::messageBox(hwnd_,
                                        (L"检测到新版本 " + info->latest + L"（当前 v" + info->current +
                                         L"）。\n是否立即下载更新？（自动选线路，下载完成后校验，再退出安装）").c_str(),
                                        L"发现新版本", MB_YESNO | MB_ICONQUESTION);
                    if (q == IDYES) startUpdateDownload();
                } else {
                    int q = ui::messageBox(hwnd_,
                                        (L"检测到新版本 " + info->latest + L"（当前 v" + info->current +
                                         L"）。\n是否前往 GitHub Releases 页面下载？").c_str(),
                                        L"发现新版本", MB_YESNO | MB_ICONQUESTION);
                    if (q == IDYES) {
                        std::wstring u = info->url.empty() ? L"https://github.com/Railsmon/wisland-moss/releases" : info->url;
                        ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                }
            } else {
                updStatus_ = L"已是最新版本（v" + info->current + L"）";
                paint();
            }
            return 0;
        }
        case WM_APP + 205:
            // 交给独立升级进程倒计时退出
            PostQuitMessage(0);
            return 0;
        case WM_APP + 206: {
            // 后台抓取模型列表完成
            std::unique_ptr<FetchModelsResult> res((FetchModelsResult*)lp);
            fetchingModels_ = false;
            if (!res) return 0;
            if (!res->ok) {
                std::wstring e = res->error;
                if (e.size() > 140) e.resize(140);
                ui::messageBox(hwnd_, e.c_str(), L"抓取失败", MB_OK | MB_ICONWARNING);
                paint();
                return 0;
            }
            if (res->names.empty()) {
                ui::messageBox(hwnd_, L"接口没有返回模型列表，模型名可以直接手填。", L"没有模型",
                               MB_OK | MB_ICONINFORMATION);
                paint();
                return 0;
            }
            std::vector<std::wstring> names = res->names;
            js::Value arr;
            arr.type = js::Value::Type::Arr;
            for (const auto& n : names) arr.arr.push_back(js::Value::string(wtoUtf8(n)));
            cfg_->root.set("translate.models", arr);
            std::wstring cur = getStr("translate.model", "");
            size_t a = cur.find_first_not_of(L" \t\r\n"), b = cur.find_last_not_of(L" \t\r\n");
            cur = a == std::wstring::npos ? std::wstring() : cur.substr(a, b - a + 1);
            std::wstring pick = cur;
            if (std::find(names.begin(), names.end(), cur) == names.end() && cur.empty()) pick = names[0];
            if (pick != cur) cfg_->root.set("translate.model", js::Value::string(wtoUtf8(pick)));
            cfg_->save();
            reloadValues();
            paint();
            openCombo(20000, "translate.model", names, names, modelComboX_, modelComboY_, modelComboW_);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            EndPaint(hwnd_, &ps);
            paint();
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEWHEEL: {
            if (iconDlg_ || cp_) return 0;
            short delta = GET_WHEEL_DELTA_WPARAM(wp);
            scrollY_ -= (float)delta / 120.0f * 90.0f;
            scrollY_ = (std::max)(0.0f, (std::min)(scrollY_, maxScroll_));
            paint();
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (tipVis_ || !tipKey_.empty()) {
                tipVis_ = false;
                tipShown_.clear();
                tipId_ = 0;
                tipKey_.clear();
                tipPending_.clear();
            }
            float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
            clickX_ = x;
            if (cp_) {
                CpLayout L = cpLayout((float)w_, (float)h_);
                if (cpHexEdit_) {
                    bool inHex = x >= L.hexX && x <= L.hexX + L.hexW && y >= L.hexY &&
                                 y <= L.hexY + L.hexH;
                    if (!inHex) cpCommitHex();
                }
                if (x >= L.svX && x <= L.svX + L.svW && y >= L.svY && y <= L.svY + L.svH) {
                    cpDrag_ = 1;
                    SetCapture(hwnd_);
                    cpUpdateSV(x, y);
                    paint();
                    return 0;
                }
                if (x >= L.hueX && x <= L.hueX + L.hueW && y >= L.hueY - 3 && y <= L.hueY + L.hueH + 3) {
                    cpDrag_ = 2;
                    SetCapture(hwnd_);
                    cpUpdateHue(x);
                    paint();
                    return 0;
                }
                int pi = cpPresetAt(x, y);
                if (pi >= 0) {
                    unsigned prgb = 0;
                    if (cpValidHex(kCpPresets[pi], prgb) || themeParseHex(wtoUtf8(kCpPresets[pi]), prgb)) {
                        cpSetFromRgb(prgb, true);
                        paint();
                    }
                    return 0;
                }
                return 0;  // 取消/确定/Hex 框在抬起时经 pick() → onClick(cp_) 处理
            }
            int id = pick(x, y);
            // 对齐原版 editingFinished：点击其他控件时先提交正在编辑的字段
            if (editId_ && id != editId_) commitField();
            Act* a = findAct(id);
            if (a && (a->kind == KSlider || a->kind == KSliderEdge)) {
                dragId_ = id;
                SetCapture(hwnd_);
                setSliderFromX(*a, x);
                paint();
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (cp_) {
                float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
                if (cpDrag_ == 1) {
                    cpUpdateSV(x, y);
                    paint();
                } else if (cpDrag_ == 2) {
                    cpUpdateHue(x);
                    paint();
                } else {
                    int hov = cpPresetAt(x, y);
                    if (hov != cpHoverPreset_) {
                        cpHoverPreset_ = hov;
                        paint();
                    }
                }
                return 0;
            }
            if (dragId_) {
                float x = GET_X_LPARAM(lp) / dpi_;
                Act* a = findAct(dragId_);
                if (a) {
                    setSliderFromX(*a, x);
                    paint();
                }
            } else if (!iconDlg_ && resetConfirm_ < 0) {
                if (!tipTracked_) {
                    TRACKMOUSEEVENT tme{sizeof(tme)};
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = hwnd_;
                    TrackMouseEvent(&tme);
                    tipTracked_ = true;
                }
                float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
                tipMX_ = x;
                tipMY_ = y;
                hoverAt(x, y);
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            tipTracked_ = false;
            if (tipVis_ || !tipKey_.empty()) hideTip();
            return 0;
        }
        case WM_LBUTTONUP: {
            float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
            if (cpDrag_) {
                ReleaseCapture();
                cpDrag_ = 0;
                return 0;
            }
            if (dragId_) {
                ReleaseCapture();
                dragId_ = 0;
                return 0;
            }
            clickX_ = x;
            int id = 0;
            if (cp_) {
                // 取色器按钮/输入框最后入栈，逆序命中优先于底层设置行
                for (auto it = hits_.rbegin(); it != hits_.rend(); ++it)
                    if (x >= it->r.x && y >= it->r.y && x <= it->r.x + it->r.w &&
                        y <= it->r.y + it->r.h) {
                        id = it->id;
                        break;
                    }
            } else {
                id = pick(x, y);
            }
            if (_wgetenv(L"WISLAND_CLICKLOG")) {
                FILE* f = nullptr;
                _wfopen_s(&f, _wgetenv(L"WISLAND_CLICKLOG"), L"a");
                if (f) {
                    fprintf(f, "%.1f %.1f -> %d\n", x, y, id);
                    fclose(f);
                }
            }
            if (id) {
                onClick(id);
            } else if (editId_) {
                commitField();
            }
            return 0;
        }
        case WM_CHAR: {
            if (cp_ && cpHexEdit_) {
                if (wp == 8) {
                    if (cpHexFresh_) {
                        cpHex_ = L"#";
                        cpHexFresh_ = false;
                    } else if (cpHex_.size() > 1) {
                        cpHex_.pop_back();
                    }
                    caretOn_ = true;
                    paint();
                } else if (wp >= 32) {
                    wchar_t c = (wchar_t)wp;
                    bool hexCh = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') ||
                                 (c >= L'A' && c <= L'F') || c == L'#' || c == L' ';
                    if (cpHexFresh_) {
                        cpHex_.clear();
                        cpHexFresh_ = false;
                    }
                    if (hexCh && c != L' ' && cpHex_.size() < 7) cpHex_.push_back(c);
                    caretOn_ = true;
                    paint();
                }
                return 0;
            }
            if (editId_ && (wp == 8 || wp >= 32)) {
                bool numericEdit = false;
                if (Act* ea = findAct(editId_)) numericEdit = ea->numeric;
                if (numericEdit) {
                    if (wp == 8) {
                        if (!editBuf_.empty()) editBuf_.pop_back();
                    } else if (wp >= L'0' && wp <= L'9' && editBuf_.size() < 6) {
                        editBuf_.push_back((wchar_t)wp);
                    }
                } else if (wp == 8) {
                    if (!editBuf_.empty()) editBuf_.pop_back();
                } else {
                    editBuf_.push_back((wchar_t)wp);
                }
                caretOn_ = true;
                paint();
            }
            return 0;
        }
        case WM_KEYDOWN: {
            if (cp_) {
                if (cpHexEdit_) {
                    if (wp == VK_RETURN) {
                        cpCommitHex();
                        paint();
                    } else if (wp == VK_ESCAPE) {
                        cpHexEdit_ = false;
                        cpHexFresh_ = false;
                        cpSyncHex();
                        paint();
                    }
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    cp_ = false;
                    cpDrag_ = 0;
                    paint();
                }
                return 0;
            }
            if (editId_) {
                bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (ctrl && (wp == 'V' || wp == 'v')) {
                    // 自定义输入框补上 Ctrl+V 粘贴（原版 Qt 输入框支持，粘贴 API Key 时常用）
                    if (OpenClipboard(hwnd_)) {
                        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
                            HANDLE h = GetClipboardData(CF_UNICODETEXT);
                            if (h) {
                                if (const wchar_t* p = (const wchar_t*)GlobalLock(h)) {
                                    std::wstring s(p);
                                    GlobalUnlock(h);
                                    std::wstring t;
                                    for (wchar_t ch : s) {
                                        if (ch == L'\r' || ch == L'\n' || ch == L'\t') t.push_back(L' ');
                                        else if (ch >= 32) t.push_back(ch);
                                    }
                                    size_t a = t.find_first_not_of(L' ');
                                    size_t b = t.find_last_not_of(L' ');
                                    if (a != std::wstring::npos) {
                                        t = t.substr(a, b - a + 1);
                                        if (editBuf_.size() + t.size() > 2048) t.resize(2048 - editBuf_.size());
                                        editBuf_ += t;
                                        caretOn_ = true;
                                        paint();
                                    }
                                }
                            }
                        }
                        CloseClipboard();
                    }
                    return 0;
                }
                if (wp == VK_RETURN) commitField();
                if (wp == VK_ESCAPE) {
                    editId_ = 0;
                    editKey_.clear();
                    editBuf_.clear();
                }
                paint();
            } else if (wp == VK_ESCAPE) {
                hide();
            }
            return 0;
        }
        case WM_CLOSE:
            hide();
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}









