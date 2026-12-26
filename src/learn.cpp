#include "learn.h"

#include <windows.h>
#include <wininet.h>

#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

#include "config.h"
#include "json.h"

#pragma comment(lib, "wininet.lib")

// ============================== 通用工具 ==============================
namespace {

std::wstring wFromUtf8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::string wToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
bool fileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
long long fileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return ((long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}
void ensureDir(const std::wstring& dir) {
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
std::string trimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// ============================== SQLite（winsqlite3.dll） ==============================
struct sqlite3;
struct sqlite3_stmt;
HMODULE g_sq = nullptr;
int (*sq_open_v2)(const char*, sqlite3**, int, const char*) = nullptr;
int (*sq_close)(sqlite3*) = nullptr;
const char* (*sq_errmsg)(sqlite3*) = nullptr;
int (*sq_exec)(sqlite3*, const char*, void*, void*, char**) = nullptr;
int (*sq_prepare_v2)(sqlite3*, const char*, int, sqlite3_stmt**, const char**) = nullptr;
int (*sq_step)(sqlite3_stmt*) = nullptr;
int (*sq_finalize)(sqlite3_stmt*) = nullptr;
const unsigned char* (*sq_col_text)(sqlite3_stmt*, int) = nullptr;
int (*sq_col_bytes)(sqlite3_stmt*, int) = nullptr;
long long (*sq_col_int64)(sqlite3_stmt*, int) = nullptr;
double (*sq_col_double)(sqlite3_stmt*, int) = nullptr;
int (*sq_bind_text)(sqlite3_stmt*, int, const char*, int, void (*)(void*)) = nullptr;
int (*sq_bind_int64)(sqlite3_stmt*, int, long long) = nullptr;
int (*sq_bind_double)(sqlite3_stmt*, int, double) = nullptr;
void (*sq_free)(void*) = nullptr;
struct SqlVfs { void* pApp; void (*xSq)(void*, int, const char*, const char*); };
int (*sq_backup_init)(sqlite3*, const char*, sqlite3*, const char*, SqlVfs*) = nullptr;

bool sqLoad() {
    if (g_sq) return true;
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring p = std::wstring(sys) + L"\\winsqlite3.dll";
    HMODULE m = LoadLibraryExW(p.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
sq_open_v2 = reinterpret_cast<decltype(sq_open_v2)>(GetProcAddress(m, "sqlite3_open_v2"));
    sq_close = reinterpret_cast<decltype(sq_close)>(GetProcAddress(m, "sqlite3_close"));
    sq_errmsg = reinterpret_cast<decltype(sq_errmsg)>(GetProcAddress(m, "sqlite3_errmsg"));
    sq_exec = reinterpret_cast<decltype(sq_exec)>(GetProcAddress(m, "sqlite3_exec"));
    sq_prepare_v2 = reinterpret_cast<decltype(sq_prepare_v2)>(GetProcAddress(m, "sqlite3_prepare_v2"));
    sq_step = reinterpret_cast<decltype(sq_step)>(GetProcAddress(m, "sqlite3_step"));
    sq_finalize = reinterpret_cast<decltype(sq_finalize)>(GetProcAddress(m, "sqlite3_finalize"));
    sq_col_text = reinterpret_cast<decltype(sq_col_text)>(GetProcAddress(m, "sqlite3_column_text"));
    sq_col_bytes = reinterpret_cast<decltype(sq_col_bytes)>(GetProcAddress(m, "sqlite3_column_bytes"));
    sq_col_int64 = reinterpret_cast<decltype(sq_col_int64)>(GetProcAddress(m, "sqlite3_column_int64"));
    sq_col_double = reinterpret_cast<decltype(sq_col_double)>(GetProcAddress(m, "sqlite3_column_double"));
    if (!sq_open_v2 || !sq_close || !sq_exec || !sq_prepare_v2 || !sq_step || !sq_finalize || !sq_col_text ||
        !sq_col_bytes || !sq_col_int64 || !sq_col_double)
        return false;
    sq_bind_text = reinterpret_cast<decltype(sq_bind_text)>(GetProcAddress(m, "sqlite3_bind_text"));
    sq_bind_int64 = reinterpret_cast<decltype(sq_bind_int64)>(GetProcAddress(m, "sqlite3_bind_int64"));
    sq_bind_double = reinterpret_cast<decltype(sq_bind_double)>(GetProcAddress(m, "sqlite3_bind_double"));
    sq_free = reinterpret_cast<decltype(sq_free)>(GetProcAddress(m, "sqlite3_free"));
    if (!sq_bind_text || !sq_bind_int64 || !sq_bind_double) return false;
#undef SQGET
    g_sq = m;
    return true;
}
#define SQLITE_TRANSIENT_WRAP ((void (*)(void*)) - 1)
#define SQLITE_OPEN_READWRITE_CREATE (2 | 4)

const char* kCreateTable =
    "CREATE TABLE IF NOT EXISTS cards("
    " id INTEGER PRIMARY KEY AUTOINCREMENT, word TEXT, reading TEXT, meaning TEXT,"
    " sentence TEXT, sentence_zh TEXT, audio TEXT, image TEXT, source TEXT,"
    " created REAL, exported INTEGER DEFAULT 0, note TEXT DEFAULT '')";

bool sqOpenBook(sqlite3** db) {
    if (!sqLoad()) return false;
    ensureDir(LearnService::wordbookDir());
    ensureDir(LearnService::mediaDir());
    std::string path = wToUtf8(LearnService::dbPath());
    if (sq_open_v2(path.c_str(), db, SQLITE_OPEN_READWRITE_CREATE, nullptr) != 0) return false;
    char* err = nullptr;
    sq_exec(*db, kCreateTable, nullptr, nullptr, &err);
    if (err && sq_free) sq_free(err);
    return true;
}
void sqClose(sqlite3* db) {
    if (db && sq_close) sq_close(db);
}
std::wstring colStr(sqlite3_stmt* st, int i) {
    const unsigned char* t = sq_col_text(st, i);
    int n = sq_col_bytes(st, i);
    if (!t || n <= 0) return L"";
    return wFromUtf8(std::string((const char*)t, (size_t)n));
}
std::string colUtf8(sqlite3_stmt* st, int i) {
    const unsigned char* t = sq_col_text(st, i);
    int n = sq_col_bytes(st, i);
    if (!t || n <= 0) return "";
    return std::string((const char*)t, (size_t)n);
}

const char* kCols = "id,word,reading,meaning,sentence,sentence_zh,audio,image,source,created,exported,note";

LearnCard rowToCard(sqlite3_stmt* st) {
    LearnCard c;
    c.id = sq_col_int64(st, 0);
    c.word = colStr(st, 1);
    c.reading = colStr(st, 2);
    c.meaning = colStr(st, 3);
    c.sentence = colStr(st, 4);
    c.sentenceZh = colStr(st, 5);
    c.audio = colStr(st, 6);
    c.image = colStr(st, 7);
    c.source = colStr(st, 8);
    c.created = sq_col_double(st, 9);
    c.exported = (int)sq_col_int64(st, 10);
    c.note = colStr(st, 11);
    return c;
}

std::vector<LearnCard> queryCards(const std::wstring& search) {
    std::vector<LearnCard> out;
    sqlite3* db = nullptr;
    if (!sqOpenBook(&db)) return out;
    std::string sql = std::string("SELECT ") + kCols + " FROM cards";
    if (!search.empty()) sql += " WHERE (word LIKE ? OR reading LIKE ? OR meaning LIKE ? OR sentence LIKE ?)";
    sql += " ORDER BY created DESC";
    sqlite3_stmt* st = nullptr;
    if (sq_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == 0 && st) {
        if (!search.empty()) {
            std::string pat = "%" + wToUtf8(search) + "%";
            for (int i = 1; i <= 4; ++i) sq_bind_text(st, i, pat.c_str(), (int)pat.size(), SQLITE_TRANSIENT_WRAP);
        }
        while (sq_step(st) == 100) out.push_back(rowToCard(st));
        sq_finalize(st);
    }
    sqClose(db);
    return out;
}

bool queryOne(long long id, LearnCard* out) {
    sqlite3* db = nullptr;
    if (!sqOpenBook(&db)) return false;
    std::string sql = std::string("SELECT ") + kCols + " FROM cards WHERE id=?";
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sq_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == 0 && st) {
        sq_bind_int64(st, 1, id);
        if (sq_step(st) == 100 && out) {
            *out = rowToCard(st);
            ok = true;
        }
        sq_finalize(st);
    }
    sqClose(db);
    return ok;
}

// ============================== 单词本音频 / 截图 ==============================
bool writeWav16(const std::wstring& path, const std::vector<float>& audio, int rate = 16000) {
    if (audio.size() <= 1600) return false;
    float peak = 0.0f;
    std::vector<float> pcm(audio.size());
    for (size_t i = 0; i < audio.size(); ++i) {
        float v = audio[i];
        if (!std::isfinite(v)) v = 0.0f;
        v = (std::max)(-1.0f, (std::min)(1.0f, v));
        pcm[i] = v;
        float a = v < 0 ? -v : v;
        if (a > peak) peak = a;
    }
    if (peak > 0.0f && peak < 0.5f) {
        float g = 0.8f / peak;
        for (float& v : pcm) v *= g;
    }
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    const uint32_t dataBytes = (uint32_t)(pcm.size() * 2);
    auto w16 = [&](uint16_t v) { f.put((char)(v & 0xFF)); f.put((char)(v >> 8)); };
    auto w32 = [&](uint32_t v) { w16((uint16_t)(v & 0xFFFF)); w16((uint16_t)(v >> 16)); };
    f.write("RIFF", 4); w32(36 + dataBytes); f.write("WAVE", 4);
    f.write("fmt ", 4); w32(16); w16(1); w16(1); w32((uint32_t)rate); w32((uint32_t)rate * 2); w16(2); w16(16);
    f.write("data", 4); w32(dataBytes);
    for (float v : pcm) {
        int s = (int)(v * 32767.0f);
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        w16((uint16_t)(int16_t)s);
    }
    return true;
}

struct TitleFindCtx {
    std::wstring low;
    HWND found = nullptr;
};
BOOL CALLBACK findTitleProc(HWND h, LPARAM lp) {
    auto* c = (TitleFindCtx*)lp;
    if (c->found || !IsWindowVisible(h)) return TRUE;
    wchar_t buf[512]{};
    GetWindowTextW(h, buf, 512);
    std::wstring t(buf);
    for (auto& ch : t) ch = (wchar_t)towlower(ch);
    if (!t.empty() && t.find(c->low) != std::wstring::npos) {
        c->found = h;
        return FALSE;
    }
    return TRUE;
}

// 对齐原版 grab_player_image()：截光标所在屏，找到 learn.player_title 窗口则裁剪，宽 >960 等比缩到 960，JPEG 质量 80
bool grabPlayerJpeg(const std::wstring& outPath, const std::wstring& titlePart) {
    POINT cur{};
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
    RECT scr = mi.rcMonitor;
    int sx = scr.left, sy = scr.top, cw = scr.right - scr.left, ch = scr.bottom - scr.top;
    if (cw <= 0 || ch <= 0) return false;
    if (!titlePart.empty()) {
        TitleFindCtx ctx;
        ctx.low = titlePart;
        for (auto& c : ctx.low) c = (wchar_t)towlower(c);
        EnumWindows(findTitleProc, (LPARAM)&ctx);
        RECT r{};
        if (ctx.found && GetWindowRect(ctx.found, &r)) {
            int l = (std::max)(r.left, scr.left), t = (std::max)(r.top, scr.top);
            int rr = (std::min)(r.right, scr.right), bb = (std::min)(r.bottom, scr.bottom);
            int w = rr - l, h = bb - t;
            if (w > 200 && h > 150) {
                sx = l; sy = t; cw = w; ch = h;
            }
        }
    }
    int tw = cw, th = ch;
    if (tw > 960) {
        th = (std::max)(1, (int)std::lround((double)ch * 960.0 / (double)tw));
        tw = 960;
    }
    HDC scrDC = GetDC(nullptr);
    if (!scrDC) return false;
    HDC memDC = CreateCompatibleDC(scrDC);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = tw;
    bmi.bmiHeader.biHeight = -th;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(scrDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(memDC);
        ReleaseDC(nullptr, scrDC);
        return false;
    }
    HGDIOBJ old = SelectObject(memDC, dib);
    BOOL blit = FALSE;
    if (tw == cw && th == ch) {
        blit = BitBlt(memDC, 0, 0, tw, th, scrDC, sx, sy, SRCCOPY);
    } else {
        SetStretchBltMode(memDC, HALFTONE);
        SetBrushOrgEx(memDC, 0, 0, nullptr);
        blit = StretchBlt(memDC, 0, 0, tw, th, scrDC, sx, sy, cw, ch, SRCCOPY);
    }
    SelectObject(memDC, old);
    DeleteDC(memDC);
    ReleaseDC(nullptr, scrDC);
    if (!blit) {
        DeleteObject(dib);
        return false;
    }
    // DIB 32bpp BGRA -> 24bpp BGR（WIC JPEG 原生格式）
    const int stride = ((tw * 3 + 3) / 4) * 4;
    std::vector<BYTE> rgb((size_t)stride * th);
    const BYTE* src = (const BYTE*)bits;
    for (int y = 0; y < th; ++y) {
        const BYTE* s = src + (size_t)y * tw * 4;
        BYTE* d = rgb.data() + (size_t)y * stride;
        for (int x = 0; x < tw; ++x) {
            d[x * 3 + 0] = s[x * 4 + 0];
            d[x * 3 + 1] = s[x * 4 + 1];
            d[x * 3 + 2] = s[x * 4 + 2];
        }
    }
    DeleteObject(dib);
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    using namespace Microsoft::WRL;
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> fac;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&fac)))) {
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapEncoder> enc;
            ComPtr<IWICBitmapFrameEncode> frame;
            ComPtr<IPropertyBag2> bag;
            if (SUCCEEDED(fac->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) &&
                SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
                SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(enc->CreateNewFrame(&frame, &bag))) {
                PROPBAG2 opt{};
                opt.pstrName = (LPOLESTR)L"ImageQuality";
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_R4;
                v.fltVal = 0.8f;
                bag->Write(1, &opt, &v);
                if (SUCCEEDED(frame->Initialize(bag.Get())) && SUCCEEDED(frame->SetSize((UINT)tw, (UINT)th))) {
                    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
                    if (SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
                        IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR)) {
                        if (SUCCEEDED(frame->WritePixels((UINT)th, (UINT)stride, (UINT)rgb.size(), rgb.data())) &&
                            SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit()))
                            ok = true;
                    }
                }
            }
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    if (!ok) DeleteFileW(outPath.c_str());
    return ok;
}

// ============================== MeCab（fugashi + unidic-lite） ==============================
std::wstring kataToHira(const std::wstring& s);
struct MecabHolder {
    HMODULE dll = nullptr;
    void* tagger = nullptr;
    const char* (*tostr)(void*, const char*) = nullptr;
    bool tried = false;
    std::mutex mx;
};
MecabHolder& mecabHolder() {
    static MecabHolder h;
    return h;
}
bool mecabInit(MecabHolder& h) {
    if (h.tagger) return true;
    if (h.tried) return false;
    h.tried = true;
    std::wstring base;
    wchar_t* la = nullptr;
    size_t len = 0;
    _wdupenv_s(&la, &len, L"LOCALAPPDATA");
    if (la) {
        base = std::wstring(la) + L"\\Programs\\Wisland\\runtime\\Lib\\site-packages";
        free(la);
    }
    std::vector<std::wstring> dllCands;
    if (!base.empty()) {
        WIN32_FIND_DATAW fd{};
        std::wstring pat = base + L"\\fugashi.libs\\libmecab-*.dll";
        HANDLE fh = FindFirstFileW(pat.c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            dllCands.push_back(base + L"\\fugashi.libs\\" + fd.cFileName);
            FindClose(fh);
        }
        dllCands.push_back(base + L"\\fugashi.libs\\libmecab-d8ddc0791437ce8c4a187ae7c69a2f68.dll");
    }
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
        std::wstring ed(exe);
        size_t sl = ed.find_last_of(L"\\/");
        if (sl != std::wstring::npos) {
            dllCands.push_back(ed.substr(0, sl) + L"\\libmecab.dll");
            dllCands.push_back(ed.substr(0, sl) + L"\\fugashi.libs\\libmecab-d8ddc0791437ce8c4a187ae7c69a2f68.dll");
        }
    }
    for (const auto& p : dllCands) {
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        h.dll = LoadLibraryW(p.c_str());
        if (h.dll) break;
    }
    if (!h.dll) return false;
    auto new2 = (void*(*)(const char*))GetProcAddress(h.dll, "mecab_new2");
    h.tostr = (const char*(*)(void*, const char*))GetProcAddress(h.dll, "mecab_sparse_tostr");
    if (!new2 || !h.tostr) return false;
    std::wstring dic = base + L"\\unidic_lite\\dicdir";
    if (GetFileAttributesW((dic + L"\\sys.dic").c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring exeDic;
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
            std::wstring ed(exe);
            size_t sl = ed.find_last_of(L"\\/");
            if (sl != std::wstring::npos) exeDic = ed.substr(0, sl) + L"\\unidic_lite\\dicdir";
        }
        if (!exeDic.empty() && GetFileAttributesW((exeDic + L"\\sys.dic").c_str()) != INVALID_FILE_ATTRIBUTES) dic = exeDic;
    }
    std::string arg = "-r nul -d " + wToUtf8(dic);
    h.tagger = new2(arg.c_str());
    return h.tagger != nullptr;
}
std::vector<std::string> splitCsvFeature(const char* s) {
    std::vector<std::string> out;
    if (!s) return out;
    std::string cur;
    bool q = false;
    for (const char* p = s; *p; ++p) {
        char c = *p;
        if (q) {
            if (c == '"') {
                if (p[1] == '"') { cur.push_back('"'); ++p; }
                else q = false;
            } else cur.push_back(c);
        } else if (c == '"') {
            q = true;
        } else if (c == ',') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}
std::vector<std::string> splitTabs(const std::string& s) {
    std::vector<std::string> out;
    size_t a = 0;
    for (;;) {
        size_t p = s.find('\t', a);
        if (p == std::string::npos) {
            out.push_back(s.substr(a));
            break;
        }
        out.push_back(s.substr(a, p - a));
        a = p + 1;
    }
    return out;
}
bool mecabTokenize(const std::wstring& text, std::vector<JpToken>& out) {
    MecabHolder& h = mecabHolder();
    std::lock_guard<std::mutex> lk(h.mx);
    if (!mecabInit(h)) return false;
    std::string u8 = wToUtf8(text);
    // unidic 的 dicrc 设置 output-format-type=unidic：
    // surface \t kana \t pron \t lemma \t pos1-pos2-pos3-pos4 \t ...（行尾 EOS）
    const char* res = h.tostr(h.tagger, u8.c_str());
    if (!res) return false;
    std::string all(res);
    if (all.empty()) return false;
    size_t cursor = 0;
    auto addGap = [&](size_t a, size_t b) {
        if (b <= a) return;
        JpToken t;
        t.surface = text.substr(a, b - a);
        t.lemma = t.surface;
        t.pos = L"空白";
        t.clickable = false;
        out.push_back(t);
    };
    size_t ls = 0;
    while (ls < all.size()) {
        size_t le = all.find('\n', ls);
        if (le == std::string::npos) le = all.size();
        std::string line = all.substr(ls, le - ls);
        ls = le + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line == "EOS") break;
        auto col = splitTabs(line);
        if (col.empty() || col[0].empty()) continue;
        std::wstring surface = wFromUtf8(col[0]);
        if (surface.empty()) continue;
        size_t idx = text.find(surface, cursor);
        if (idx != std::wstring::npos && idx > cursor) addGap(cursor, idx);
        if (idx != std::wstring::npos) cursor = idx + surface.size();
        // unidic 输出列：surface \t kana \t kanaBase(pron) \t lemma \t pos...
        // 原版 tokenize.py：reading = kanaBase or kana -> kata_to_hira
        std::string readingU8 = col.size() > 2 ? col[2] : "";
        if (readingU8.empty() && col.size() > 1) readingU8 = col[1];
        std::string lemmaU8 = col.size() > 3 ? col[3] : "";
        std::wstring lemma = wFromUtf8(lemmaU8);
        if (lemma.empty() || lemma == L"*") lemma = surface;
        size_t hy = lemma.find(L'-');
        if (hy != std::wstring::npos) lemma = lemma.substr(0, hy);
        if (lemma.empty()) lemma = surface;
        std::wstring reading = kataToHira(wFromUtf8(readingU8));
        std::string posFull = col.size() > 4 ? col[4] : "";
        std::wstring pos1, pos2;
        size_t d1 = posFull.find('-');
        pos1 = wFromUtf8(d1 == std::string::npos ? posFull : posFull.substr(0, d1));
        if (d1 != std::string::npos) {
            size_t d2 = posFull.find('-', d1 + 1);
            pos2 = wFromUtf8(d2 == std::string::npos ? posFull.substr(d1 + 1) : posFull.substr(d1 + 1, d2 - d1 - 1));
        }
        bool ascii = true, nonSpace = false;
        for (wchar_t c : surface) {
            if (c > 127) ascii = false;
            if (c != L' ' && c != L'\t' && c != 0x3000 && c != 0xA0) nonSpace = true;
        }
        static const wchar_t* kContent[] = {L"名詞", L"動詞", L"形容詞", L"副詞", L"形状詞",
                                            L"連体詞", L"感動詞", L"代名詞", L"接続詞", L"接頭辞"};
        bool content = false;
        for (const wchar_t* p : kContent)
            if (pos1 == p) { content = true; break; }
        JpToken t;
        t.surface = surface;
        t.lemma = lemma;
        t.reading = reading;
        t.pos = pos1;
        t.clickable = content && pos2 != L"数詞" && !ascii && nonSpace;
        out.push_back(t);
    }
    if (cursor < text.size()) addGap(cursor, text.size());
    return !out.empty();
}

}  // namespace

// ============================== LearnService 基础 ==============================
LearnService::LearnService() {
    ensureDir(wordbookDir());
    ensureDir(mediaDir());
}

LearnService::~LearnService() { shutdown(); }

void LearnService::beginShutdown() { stop_.store(true); }

void LearnService::shutdown() {
    beginShutdown();
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

std::wstring LearnService::dataDir() {
    wchar_t b[512]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", b, 512);
    std::wstring base = (n > 0 && n < 512) ? std::wstring(b, n) : L".";
    return base + L"\\Programs\\Wisland\\data";
}
std::wstring LearnService::wordbookDir() { return dataDir() + L"\\wordbook"; }
std::wstring LearnService::mediaDir() { return wordbookDir() + L"\\media"; }
std::wstring LearnService::dbPath() { return wordbookDir() + L"\\wordbook.db"; }

std::vector<LearnCard> LearnService::cards(const std::wstring& search) {
    std::lock_guard<std::mutex> lk(mu_);
    return queryCards(search);
}

LearnCard LearnService::getCard(long long id, bool* ok) {
    std::lock_guard<std::mutex> lk(mu_);
    LearnCard c;
    bool r = queryOne(id, &c);
    if (ok) *ok = r;
    return c;
}

int LearnService::unsyncedAnkiCount() {
    auto all = cards();
    int n = 0;
    for (auto& c : all)
        if (c.exported < 2) ++n;
    return n;
}

std::vector<long long> LearnService::unsyncedIds() {
    auto all = cards();
    std::vector<long long> ids;
    for (auto& c : all)
        if (c.exported < 2) ids.push_back(c.id);
    return ids;
}

void LearnService::deleteCard(long long id) {
    LearnCard c;
    bool exists = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        exists = queryOne(id, &c);
    }
    if (exists) {
        for (const std::wstring& nm : {c.audio, c.image}) {
            if (!nm.empty()) DeleteFileW((mediaDir() + L"\\" + nm).c_str());
        }
    }
    sqlite3* db = nullptr;
    if (!sqOpenBook(&db)) return;
    sqlite3_stmt* st = nullptr;
    if (sq_prepare_v2(db, "DELETE FROM cards WHERE id=?", -1, &st, nullptr) == 0 && st) {
        sq_bind_int64(st, 1, id);
        sq_step(st);
        sq_finalize(st);
    }
    sqClose(db);
    changed_.store(true);
}

void LearnService::markExported(const std::vector<long long>& ids, int level) {
    if (ids.empty()) return;
    sqlite3* db = nullptr;
    if (!sqOpenBook(&db)) return;
    sqlite3_stmt* st = nullptr;
    if (sq_prepare_v2(db, "UPDATE cards SET exported=MAX(exported, ?) WHERE id=?", -1, &st, nullptr) == 0 && st) {
        for (long long id : ids) {
            sq_bind_int64(st, 1, level);
            sq_bind_int64(st, 2, id);
            sq_step(st);
            // 重置，避免重复 bind 累积
            sq_finalize(st);
            st = nullptr;
            if (sq_prepare_v2(db, "UPDATE cards SET exported=MAX(exported, ?) WHERE id=?", -1, &st, nullptr) != 0) break;
        }
        if (st) sq_finalize(st);
    }
    sqClose(db);
    changed_.store(true);
}

std::wstring LearnService::takeNotice() {
    std::lock_guard<std::mutex> lk(mu_);
    std::wstring w = wFromUtf8(notice_);
    notice_.clear();
    return w;
}

// ============================== HTTP POST JSON ==============================
namespace {

struct UrlParts {
    bool https = false;
    std::wstring host;
    int port = 0;
    std::wstring path;
};

bool parseHttpUrl(const std::string& url, UrlParts& u) {
    std::string s = url;
    size_t p = s.find("://");
    std::string scheme = "http";
    std::string rest = s;
    if (p != std::string::npos) {
        scheme = lowerAscii(s.substr(0, p));
        rest = s.substr(p + 3);
    }
    u.https = (scheme == "https");
    u.port = u.https ? 443 : 80;
    size_t slash = rest.find('/');
    std::string hp = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string pa = slash == std::string::npos ? "/" : rest.substr(slash);
    size_t colon = hp.rfind(':');
    if (colon != std::string::npos) {
        u.port = atoi(hp.substr(colon + 1).c_str());
        hp = hp.substr(0, colon);
    }
    if (hp.empty()) return false;
    u.host = wFromUtf8(hp);
    u.path = wFromUtf8(pa);
    return true;
}

// 返回 0 成功；-1 网络失败；>0 为 HTTP 状态码
int httpPostJson(const std::string& url, const std::string& body, int timeoutMs, std::string& resp, int* httpStatus) {
    resp.clear();
    if (httpStatus) *httpStatus = 0;
    UrlParts u;
    if (!parseHttpUrl(url, u)) return -1;
    HINTERNET inet = InternetOpenW(L"wisland", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!inet) return -1;
    DWORD to = (DWORD)timeoutMs;
    InternetSetOptionW(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &to, sizeof(to));
    InternetSetOptionW(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &to, sizeof(to));
    InternetSetOptionW(inet, INTERNET_OPTION_SEND_TIMEOUT, &to, sizeof(to));
    HINTERNET conn = InternetConnectW(inet, u.host.c_str(), (INTERNET_PORT)u.port, nullptr, nullptr,
                                      INTERNET_SERVICE_HTTP, 0, 0);
    if (!conn) {
        InternetCloseHandle(inet);
        return -1;
    }
    DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_UI;
    if (u.https) flags |= INTERNET_FLAG_SECURE;
    const wchar_t* accept[] = {L"application/json", L"*/*", nullptr};
    HINTERNET req = HttpOpenRequestW(conn, L"POST", u.path.c_str(), nullptr, nullptr, accept, flags, 0);
    if (!req) {
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return -1;
    }
    std::wstring hdr = L"Content-Type: application/json\r\n";
    BOOL ok = HttpSendRequestW(req, hdr.c_str(), (DWORD)hdr.size(), (LPVOID)body.data(), (DWORD)body.size());
    if (!ok) {
        InternetCloseHandle(req);
        InternetCloseHandle(conn);
        InternetCloseHandle(inet);
        return -1;
    }
    DWORD status = 0, sl = sizeof(status);
    if (!HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &sl, nullptr)) status = 0;
    if (httpStatus) *httpStatus = (int)status;
    char buf[8192];
    DWORD got = 0;
    while (InternetReadFile(req, buf, sizeof(buf), &got) && got > 0) resp.append(buf, got);
    InternetCloseHandle(req);
    InternetCloseHandle(conn);
    InternetCloseHandle(inet);
    if (status != 200) return (int)status;
    return 0;
}

std::string ankiUrlNorm(const std::string& raw) {
    std::string url = trimAscii(raw);
    if (url.empty()) url = "127.0.0.1:8765";
    if (url.rfind("http", 0) != 0) url = "http://" + url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    // 末尾没有 :端口 就补 :8765
    size_t slash = url.find('/', url.find("://") == std::string::npos ? 0 : url.find("://") + 3);
    size_t colon = url.rfind(':');
    bool hasPort = colon != std::string::npos && (slash == std::string::npos || colon > slash) &&
                   colon + 1 < url.size() && url.find_last_not_of("0123456789") == colon;
    if (!hasPort) url += ":8765";
    return url;
}

void jput(js::Value& o, const char* k, js::Value v) { o.obj.push_back({k, std::move(v)}); }
js::Value jObj() {
    js::Value v;
    v.type = js::Value::Type::Obj;
    return v;
}
js::Value jArr() {
    js::Value v;
    v.type = js::Value::Type::Arr;
    return v;
}

std::wstring g_lastUrlErr;
// 调 AnkiConnect；成功返回 true，result 写入 out
bool ankiCall(const std::string& url, const std::string& action, const js::Value& params, int timeoutMs,
              js::Value* out, std::wstring* err) {
    js::Value req = jObj();
    jput(req, "action", js::Value::string(action));
    jput(req, "version", js::Value::number(6));
    jput(req, "params", params);
    std::string body = req.dump(0);
    std::string resp;
    int status = 0;
    int r = httpPostJson(url, body, timeoutMs, resp, &status);
    if (r < 0) {
        if (err) *err = L"连不上 Anki（Anki 未打开或未安装 AnkiConnect）";
        return false;
    }
    if (r > 0) {
        if (err) *err = wFromUtf8(url) + L" 返回 HTTP " + std::to_wstring(status);
        return false;
    }
    js::Value data = js::Value::parse(resp);
    if (data.type != js::Value::Type::Obj) {
        if (err) *err = wFromUtf8(url) + L" 返回的不是 AnkiConnect 数据";
        return false;
    }
    js::Value* er = data.find("error");
    if (er && er->type == js::Value::Type::Str && !er->str.empty() && er->str != "null") {
        if (err) *err = wFromUtf8(er->str);
        return false;
    }
    if (er) {
        js::Value* res = data.find("result");
        if (res && out) *out = *res;
        return true;
    }
    if (out) *out = data;
    return true;
}

bool strArrContains(const js::Value& v, const std::wstring& needle) {
    if (v.type != js::Value::Type::Arr) return false;
    std::wstring n = needle;
    for (auto& it : v.arr) {
        if (it.type == js::Value::Type::Str && wFromUtf8(it.str) == n) return true;
    }
    return false;
}

const wchar_t* kModelName = L"译声·日语挖词";
const char* kFields[9] = {"Word", "Reading", "Meaning", "Sentence", "SentenceMeaning",
                          "SentenceAudio", "Picture", "Source", "Notes"};
const char* kCss =
    "\n.card { font-family: \"Hiragino Sans\",\"Noto Sans CJK JP\",\"Yu Gothic\",\"Microsoft YaHei\",sans-serif;\n"
    "        font-size: 20px; text-align: center; color: #1f2430; background: #fbfbfd; }\n"
    ".word { font-size: 46px; margin-top: 18px; }\n"
    ".reading { font-size: 24px; color: #d95482; margin: 6px 0 12px; }\n"
    ".sentence { font-size: 24px; margin: 14px 8px; line-height: 1.6; }\n"
    ".sentence b { color: #d95482; }\n"
    ".meaning { text-align: left; display: inline-block; max-width: 680px; font-size: 18px; line-height: 1.6; }\n"
    ".trans { color: #667085; font-size: 17px; margin: 6px 8px 14px; }\n"
    ".src { color: #9aa3b5; font-size: 13px; margin-top: 14px; }\n"
    "img { max-width: 92%; max-height: 300px; border-radius: 8px; margin-top: 10px; }\n"
    ".night_mode .card { color: #e9ecf4; background: #1d2230; }\n";
const char* kFront =
    "<div class=\"word\">{{Word}}</div>\n"
    "<div class=\"sentence\">{{Sentence}}</div>\n"
    "{{SentenceAudio}}";
const char* kBack =
    "{{FrontSide}}\n"
    "<hr id=answer>\n"
    "<div class=\"reading\">{{Reading}}</div>\n"
    "<div class=\"meaning\">{{Meaning}}</div>\n"
    "{{#SentenceMeaning}}<div class=\"trans\">{{SentenceMeaning}}</div>{{/SentenceMeaning}}\n"
    "{{#Picture}}<div>{{Picture}}</div>{{/Picture}}\n"
    "{{#Notes}}<div class=\"trans\">{{Notes}}</div>{{/Notes}}\n"
    "<div class=\"src\">{{Source}}</div>";

std::wstring meaningHtml(const std::wstring& s) {
    std::wstring r = s;
    size_t p = 0;
    while ((p = r.find(L'\n', p)) != std::wstring::npos) {
        r.replace(p, 1, L"<br>");
        p += 4;
    }
    return r;
}

void cardFieldsW(const LearnCard& c, std::wstring out[9]) {
    out[0] = c.word;
    out[1] = c.reading;
    out[2] = meaningHtml(c.meaning);
    out[3] = c.sentence;
    out[4] = c.sentenceZh;
    out[5] = c.audio.empty() ? L"" : (L"[sound:" + c.audio + L"]");
    out[6] = c.image.empty() ? L"" : (L"<img src=\"" + c.image + L"\">");
    out[7] = c.source;
    out[8] = c.note;
}

js::Value fieldsObj(const LearnCard& c) {
    std::wstring f[9];
    cardFieldsW(c, f);
    js::Value o = jObj();
    for (int i = 0; i < 9; ++i) jput(o, kFields[i], js::Value::string(wToUtf8(f[i])));
    return o;
}

std::string base64Encode(const unsigned char* d, size_t n) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)d[i] << 16;
        if (i + 1 < n) v |= (unsigned)d[i + 1] << 8;
        if (i + 2 < n) v |= d[i + 2];
        out.push_back(T[(v >> 18) & 63]);
        out.push_back(T[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? T[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < n ? T[v & 63] : '=');
    }
    return out;
}

// ---------------------------- SHA1 ----------------------------
struct Sha1 {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint64_t total = 0;
    unsigned char buf[64];
    size_t blen = 0;

    static uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
    void block(const unsigned char* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void update(const void* data, size_t n) {
        const unsigned char* p = (const unsigned char*)data;
        total += n;
        while (n > 0) {
            size_t k = (std::min)(n, (size_t)(64 - blen));
            memcpy(buf + blen, p, k);
            blen += k; p += k; n -= k;
            if (blen == 64) { block(buf); blen = 0; }
        }
    }
    void finish(unsigned char out[20]) {
        uint64_t bits = total * 8;
        unsigned char pad = 0x80;
        update(&pad, 1);
        unsigned char zero = 0;
        while (blen != 56) update(&zero, 1);
        unsigned char lenb[8];
        for (int i = 0; i < 8; ++i) lenb[i] = (unsigned char)(bits >> (56 - i * 8));
        update(lenb, 8);
        for (int i = 0; i < 5; ++i) {
            out[i * 4] = (unsigned char)(h[i] >> 24);
            out[i * 4 + 1] = (unsigned char)(h[i] >> 16);
            out[i * 4 + 2] = (unsigned char)(h[i] >> 8);
            out[i * 4 + 3] = (unsigned char)h[i];
        }
    }
};

std::string plainHtml(const std::wstring& html) {
    std::string s = wToUtf8(html), out;
    bool in = false;
    for (char c : s) {
        if (c == '<') in = true;
        else if (c == '>') in = false;
        else if (!in) out.push_back(c);
    }
    return out;
}

std::string cardGuid(const LearnCard& c) {
    std::string key = wToUtf8(c.word);
    key.push_back('\x1f');
    key += plainHtml(c.sentence);
    Sha1 s;
    s.update(key.data(), key.size());
    unsigned char d[20];
    s.finish(d);
    return base64Encode(d, 10);
}

// ---------------------------- APKG 导出 ----------------------------
uint32_t g_crcTab[256];
bool g_crcInit = false;
void crcInit() {
    if (g_crcInit) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crcTab[i] = c;
    }
    g_crcInit = true;
}
uint32_t crc32(const unsigned char* d, size_t n) {
    crcInit();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = g_crcTab[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

struct ZipEntry {
    std::string name;
    std::vector<unsigned char> data;
};

bool writeZipStore(const std::wstring& path, const std::vector<ZipEntry>& entries, std::wstring* err) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        if (err) *err = L"无法写入文件（路径不可写？）";
        return false;
    }
    auto w16 = [&](uint16_t v) { char b[2] = {(char)(v & 0xFF), (char)(v >> 8)}; f.write(b, 2); };
    auto w32 = [&](uint32_t v) { char b[4] = {(char)(v & 0xFF), (char)((v >> 8) & 0xFF), (char)((v >> 16) & 0xFF), (char)((v >> 24) & 0xFF)}; f.write(b, 4); };
    uint16_t dt = 0x5000;  // 2020-01-01 占位
    struct CD { uint32_t crc, cs, us, off; std::string name; };
    std::vector<CD> cds;
    for (const auto& e : entries) {
        CD cd;
        cd.name = e.name;
        cd.us = (uint32_t)e.data.size();
        cd.cs = cd.us;
        cd.crc = crc32(e.data.data(), e.data.size());
        cd.off = (uint32_t)f.tellp();
        w32(0x04034b50u);
        w16(20); w16(0x0800); w16(0); w16(dt); w16(dt);
        w32(cd.crc); w32(cd.cs); w32(cd.us);
        w16((uint16_t)e.name.size()); w16(0);
        f.write(e.name.data(), (std::streamsize)e.name.size());
        if (!e.data.empty()) f.write((const char*)e.data.data(), (std::streamsize)e.data.size());
        cds.push_back(cd);
    }
    uint32_t cdOff = (uint32_t)f.tellp();
    for (const auto& cd : cds) {
        w32(0x02014b50u);
        w16(20); w16(20); w16(0x0800); w16(0); w16(dt); w16(dt);
        w32(cd.crc); w32(cd.cs); w32(cd.us);
        w16((uint16_t)cd.name.size()); w16(0); w16(0); w16(0); w16(0);
        w32(0); w32(cd.off);
        f.write(cd.name.data(), (std::streamsize)cd.name.size());
    }
    uint32_t cdSize = (uint32_t)f.tellp() - cdOff;
    w32(0x06054b50u);
    w16(0); w16(0); w16((uint16_t)cds.size()); w16((uint16_t)cds.size());
    w32(cdSize); w32(cdOff); w16(0);
    f.flush();
    bool ok = (bool)f;
    f.close();
    if (!ok && err) *err = L"写入文件失败";
    return ok;
}

js::Value buildModelJson(long long deckId, long long ts) {
    js::Value m = jObj();
    jput(m, "id", js::Value::string("1730000000417"));
    jput(m, "name", js::Value::string(wToUtf8(kModelName)));
    jput(m, "type", js::Value::number(0));
    jput(m, "mod", js::Value::number((double)ts));
    jput(m, "usn", js::Value::number(-1));
    jput(m, "sortf", js::Value::number(0));
    jput(m, "did", js::Value::number((double)deckId));
    jput(m, "css", js::Value::string(kCss));

    js::Value flds = jArr();
    for (int i = 0; i < 9; ++i) {
        js::Value f = jObj();
        jput(f, "name", js::Value::string(kFields[i]));
        jput(f, "ord", js::Value::number(i));
        jput(f, "font", js::Value::string("Liberation Sans"));
        jput(f, "media", jArr());
        jput(f, "rtl", js::Value::boolean(false));
        jput(f, "size", js::Value::number(20));
        jput(f, "sticky", js::Value::boolean(false));
        flds.arr.push_back(std::move(f));
    }
    jput(m, "flds", flds);

    js::Value tmpls = jArr();
    js::Value t = jObj();
    jput(t, "name", js::Value::string(wToUtf8(L"识词")));
    jput(t, "ord", js::Value::number(0));
    jput(t, "qfmt", js::Value::string(kFront));
    jput(t, "afmt", js::Value::string(kBack));
    jput(t, "bqfmt", js::Value::string(""));
    jput(t, "bafmt", js::Value::string(""));
    jput(t, "did", js::Value());
    jput(t, "bfont", js::Value::string(""));
    jput(t, "bsize", js::Value::number(0));
    tmpls.arr.push_back(std::move(t));
    jput(m, "tmpls", tmpls);

    // req：模板引用了 Word(0)/Sentence(3)/SentenceAudio(5)
    js::Value req1 = jArr();
    req1.arr.push_back(js::Value::number(0));
    req1.arr.push_back(js::Value::string("any"));
    js::Value req2 = jArr();
    req2.arr.push_back(js::Value::number(0));
    req2.arr.push_back(js::Value::number(3));
    req2.arr.push_back(js::Value::number(5));
    req1.arr.push_back(req2);
    js::Value req = jArr();
    req.arr.push_back(req1);
    jput(m, "req", req);

    jput(m, "tags", jArr());
    jput(m, "vers", jArr());
    jput(m, "latexPre", js::Value::string("\\documentclass[12pt]{article}\n\\special{preamble{}}\n\\usepackage[margin=1in]{geometry}\n\\usepackage{amssymb,amsmath}\n\\begin{document}\n"));
    jput(m, "latexPost", js::Value::string("\\end{document}"));
    jput(m, "latexsvg", js::Value::boolean(false));
    return m;
}

}  // namespace

int LearnService::exportApkg(const std::wstring& outPath, const std::string& deck, bool* okOut, std::wstring* errOut) {
    bool ok = true;
    std::wstring err;
    auto all = cards();
    std::vector<LearnCard> todo;
    for (auto& c : all)
        if (c.exported < 1) todo.push_back(c);

    std::wstring deckNameW = deck.empty() ? L"Default" : wFromUtf8(deck);
    std::string deckName = wToUtf8(deckNameW);
    long long ts = (long long)time(nullptr);
    Sha1 sd;
    sd.update(deckName.data(), deckName.size());
    unsigned char dd[20];
    sd.finish(dd);
    long long deckId = 0;
    // int(sha1(deck).hexdigest()[:8], 16)
    for (int i = 0; i < 4; ++i) deckId = (deckId << 8) | dd[i];

    // 1) 生成临时 SQLite collection.anki2
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring tmpDb = std::wstring(tmpDir) + L"wisland_apkg_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                         std::to_wstring(GetTickCount64()) + L".db";
    DeleteFileW(tmpDb.c_str());
    if (!sqLoad()) {
        if (okOut) *okOut = false;
        if (errOut) *errOut = L"SQLite 组件不可用";
        return 0;
    }
    sqlite3* db = nullptr;
    if (sq_open_v2(wToUtf8(tmpDb).c_str(), &db, 6, nullptr) != 0 || !db) {
        if (okOut) *okOut = false;
        if (errOut) *errOut = L"无法创建临时数据库";
        return 0;
    }
    const char* schema =
        "CREATE TABLE col (id integer primary key, crt integer not null, mod integer not null, scm integer not null,"
        " ver integer not null, dty integer not null, usn integer not null, ls integer not null, conf text not null,"
        " models text not null, decks text not null, dconf text not null, tags text not null);"
        "CREATE TABLE notes (id integer primary key, guid text not null, mid integer not null, mod integer not null,"
        " usn integer not null, tags text not null, flds text not null, sfld integer not null, csum integer not null,"
        " flags integer not null, data text not null);"
        "CREATE TABLE cards (id integer primary key, nid integer not null, did integer not null, ord integer not null,"
        " mod integer not null, usn integer not null, type integer not null, queue integer not null, due integer not null,"
        " ivl integer not null, factor integer not null, reps integer not null, lapses integer not null, left integer not null,"
        " odue integer not null, odid integer not null, flags integer not null, data text not null);"
        "CREATE TABLE revlog (id integer primary key, cid integer not null, usn integer not null, ease integer not null,"
        " ivl integer not null, lastIvl integer not null, factor integer not null, time integer not null, type integer not null);"
        "CREATE TABLE graves (usn integer not null, oid integer not null, type integer not null);"
        "CREATE INDEX ix_notes_usn on notes (usn); CREATE INDEX ix_cards_usn on cards (usn);"
        "CREATE INDEX ix_revlog_usn on revlog (usn); CREATE INDEX ix_cards_nid on cards (nid);"
        "CREATE INDEX ix_cards_sched on cards (did, queue, due); CREATE INDEX ix_revlog_cid on revlog (cid);"
        "CREATE INDEX ix_notes_csum on notes (csum);";
    char* e = nullptr;
    sq_exec(db, schema, nullptr, nullptr, &e);
    if (e && sq_free) sq_free(e);

    // 模型 / 牌组 / 默认配置 JSON
    js::Value model = buildModelJson(deckId, ts);
    js::Value models = jObj();
    jput(models, "1730000000417", model);

    js::Value defaultDeck = jObj();
    jput(defaultDeck, "collapsed", js::Value::boolean(false));
    jput(defaultDeck, "conf", js::Value::number(1));
    jput(defaultDeck, "desc", js::Value::string(""));
    jput(defaultDeck, "dyn", js::Value::number(0));
    jput(defaultDeck, "extendNew", js::Value::number(10));
    jput(defaultDeck, "extendRev", js::Value::number(50));
    jput(defaultDeck, "id", js::Value::number(1));
    jput(defaultDeck, "lrnToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(defaultDeck, "mod", js::Value::number(1425279151));
    jput(defaultDeck, "name", js::Value::string("Default"));
    jput(defaultDeck, "newToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(defaultDeck, "revToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(defaultDeck, "timeToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(defaultDeck, "usn", js::Value::number(0));
    js::Value deckObj = jObj();
    jput(deckObj, "collapsed", js::Value::boolean(false));
    jput(deckObj, "conf", js::Value::number(1));
    jput(deckObj, "desc", js::Value::string(""));
    jput(deckObj, "dyn", js::Value::number(0));
    jput(deckObj, "extendNew", js::Value::number(0));
    jput(deckObj, "extendRev", js::Value::number(50));
    jput(deckObj, "id", js::Value::number((double)deckId));
    jput(deckObj, "lrnToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(deckObj, "mod", js::Value::number((double)ts));
    jput(deckObj, "name", js::Value::string(deckName));
    jput(deckObj, "newToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(deckObj, "revToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(deckObj, "timeToday", [] { js::Value a = jArr(); a.arr.push_back(js::Value::number(0)); a.arr.push_back(js::Value::number(0)); return a; }());
    jput(deckObj, "usn", js::Value::number(-1));
    js::Value decks = jObj();
    jput(decks, "1", defaultDeck);
    std::string deckKey = std::to_string(deckId);
    jput(decks, deckKey.c_str(), deckObj);

    std::string confJson =
        "{\"activeDecks\":[1],\"addToCur\":true,\"collapseTime\":1200,\"curDeck\":1,\"curModel\":\"1425279151691\","
        "\"dueCounts\":true,\"estTimes\":true,\"newBury\":true,\"newSpread\":0,\"nextPos\":1,\"sortBackwards\":false,"
        "\"sortType\":\"noteFld\",\"timeLim\":0}";
    std::string dconfJson =
        "{\"1\":{\"autoplay\":true,\"id\":1,\"lapse\":{\"delays\":[10],\"leechAction\":0,\"leechFails\":8,\"minInt\":1,\"mult\":0},"
        "\"maxTaken\":60,\"mod\":0,\"name\":\"Default\",\"new\":{\"bury\":true,\"delays\":[1,10],\"initialFactor\":2500,"
        "\"ints\":[1,4,7],\"order\":1,\"perDay\":20,\"separate\":true},\"replayq\":true,\"rev\":{\"bury\":true,\"ease4\":1.3,"
        "\"fuzz\":0.05,\"ivlFct\":1,\"maxIvl\":36500,\"minSpace\":1,\"perDay\":100},\"timer\":0,\"usn\":0}}";
    std::string modelsJson = models.dump();
    std::string decksJson = decks.dump();

    sqlite3_stmt* st = nullptr;
    if (sq_prepare_v2(db,
                      "INSERT INTO col VALUES(NULL,1411124400,1425279151694,1425279151690,11,0,0,0,?,?,?,?,'{}')",
                      -1, &st, nullptr) == 0 && st) {
        sq_bind_text(st, 1, confJson.c_str(), (int)confJson.size(), SQLITE_TRANSIENT_WRAP);
        sq_bind_text(st, 2, modelsJson.c_str(), (int)modelsJson.size(), SQLITE_TRANSIENT_WRAP);
        sq_bind_text(st, 3, decksJson.c_str(), (int)decksJson.size(), SQLITE_TRANSIENT_WRAP);
        sq_bind_text(st, 4, dconfJson.c_str(), (int)dconfJson.size(), SQLITE_TRANSIENT_WRAP);
        sq_step(st);
        sq_finalize(st);
    }

    // 2) 收集媒体（音频/图片）并去重
    std::vector<std::wstring> mediaNames;
    auto addMedia = [&](const std::wstring& nm) {
        if (nm.empty()) return;
        if (!fileExists(mediaDir() + L"\\" + nm)) return;
        if (std::find(mediaNames.begin(), mediaNames.end(), nm) == mediaNames.end()) mediaNames.push_back(nm);
    };
    for (auto& c : todo) {
        addMedia(c.audio);
        addMedia(c.image);
    }

    // 3) 写入 notes / cards
    long long baseMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    for (size_t i = 0; i < todo.size(); ++i) {
        const LearnCard& c = todo[i];
        long long nid = baseMs + (long long)i * 2;
        long long cid = nid + 1;
        std::wstring fw[9];
        cardFieldsW(c, fw);
        std::wstring flds;
        for (int k = 0; k < 9; ++k) {
            if (k) flds.push_back(L'\x1f');
            flds += fw[k];
        }
        std::string fldsU = wToUtf8(flds);
        std::string sfld = wToUtf8(c.word);
        std::string guid = cardGuid(c);
        std::string tags = " 译声 ";
        sqlite3_stmt* sn = nullptr;
        if (sq_prepare_v2(db, "INSERT INTO notes VALUES(?,?,?,?,?,?,?,?,?,?,?)", -1, &sn, nullptr) == 0 && sn) {
            sq_bind_int64(sn, 1, nid);
            sq_bind_text(sn, 2, guid.c_str(), (int)guid.size(), SQLITE_TRANSIENT_WRAP);
            sq_bind_int64(sn, 3, 1730000000417LL);
            sq_bind_int64(sn, 4, ts);
            sq_bind_int64(sn, 5, -1);
            sq_bind_text(sn, 6, tags.c_str(), (int)tags.size(), SQLITE_TRANSIENT_WRAP);
            sq_bind_text(sn, 7, fldsU.c_str(), (int)fldsU.size(), SQLITE_TRANSIENT_WRAP);
            sq_bind_text(sn, 8, sfld.c_str(), (int)sfld.size(), SQLITE_TRANSIENT_WRAP);
            sq_bind_int64(sn, 9, 0);
            sq_bind_int64(sn, 10, 0);
            sq_bind_text(sn, 11, "", 0, SQLITE_TRANSIENT_WRAP);
            sq_step(sn);
            sq_finalize(sn);
        }
        sqlite3_stmt* sc = nullptr;
        if (sq_prepare_v2(db, "INSERT INTO cards VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &sc, nullptr) == 0 &&
            sc) {
            sq_bind_int64(sc, 1, cid);
            sq_bind_int64(sc, 2, nid);
            sq_bind_int64(sc, 3, deckId);
            sq_bind_int64(sc, 4, 0);
            sq_bind_int64(sc, 5, ts);
            sq_bind_int64(sc, 6, -1);
            sq_bind_int64(sc, 7, 0);
            sq_bind_int64(sc, 8, 0);
            sq_bind_int64(sc, 9, (long long)i + 1);
            sq_bind_int64(sc, 10, 0);
            sq_bind_int64(sc, 11, 0);
            sq_bind_int64(sc, 12, 0);
            sq_bind_int64(sc, 13, 0);
            sq_bind_int64(sc, 14, 0);
            sq_bind_int64(sc, 15, 0);
            sq_bind_int64(sc, 16, 0);
            sq_bind_int64(sc, 17, 0);
            sq_bind_text(sc, 18, "", 0, SQLITE_TRANSIENT_WRAP);
            sq_step(sc);
            sq_finalize(sc);
        }
    }
    sqClose(db);

    // 4) 读回临时库并打包 zip
    std::vector<unsigned char> dbBytes((size_t)fileSize(tmpDb));
    {
        std::ifstream df(tmpDb, std::ios::binary);
        if (!dbBytes.empty()) df.read((char*)dbBytes.data(), (std::streamsize)dbBytes.size());
    }
    DeleteFileW(tmpDb.c_str());

    js::Value mediaJson = jObj();
    for (size_t i = 0; i < mediaNames.size(); ++i) {
        std::string key = std::to_string(i);
        jput(mediaJson, key.c_str(), js::Value::string(wToUtf8(mediaNames[i])));
    }
    std::string mediaStr = mediaJson.dump();
    std::vector<ZipEntry> entries;
    entries.push_back({"collection.anki2", dbBytes});
    entries.push_back({"media", std::vector<unsigned char>(mediaStr.begin(), mediaStr.end())});
    for (size_t i = 0; i < mediaNames.size(); ++i) {
        std::wstring p = mediaDir() + L"\\" + mediaNames[i];
        std::vector<unsigned char> b((size_t)fileSize(p));
        std::ifstream mf(p, std::ios::binary);
        if (!b.empty()) mf.read((char*)b.data(), (std::streamsize)b.size());
        entries.push_back({std::to_string(i), std::move(b)});
    }
    ok = writeZipStore(outPath, entries, &err);

    if (ok && !todo.empty()) {
        std::vector<long long> ids;
        for (auto& c : todo) ids.push_back(c.id);
        markExported(ids, 1);
    }
    if (okOut) *okOut = ok;
    if (!ok && errOut) *errOut = err;
    return ok ? (int)todo.size() : 0;
}

// ============================== AnkiConnect 同步 ==============================
void LearnService::syncAsync(const std::vector<long long>& ids, const std::string& url, const std::string& deck,
                             bool silent) {
    if (ids.empty() || stop_.load()) return;
    if (syncing_.exchange(true)) return;
    if (worker_.joinable()) {
        if (worker_.get_id() != std::this_thread::get_id()) worker_.join();
    }
    if (stop_.load()) {
        syncing_.store(false);
        return;
    }
    worker_ = std::thread(&LearnService::runSync, this, ids, url, deck, silent);
}

void LearnService::autoSync(const std::string& url, const std::string& deck) {
    if (syncing_.load()) return;
    auto ids = unsyncedIds();
    if (ids.empty()) return;
    syncAsync(ids, url, deck, true);
}

void LearnService::runSync(std::vector<long long> ids, std::string rawUrl, std::string deck, bool silent) {
    std::string url = ankiUrlNorm(rawUrl);
    if (deck.empty()) deck = "Default";
    std::wstring lastErr;
    js::Value params = jObj();
    js::Value res;
    {
        std::lock_guard<std::mutex> lk(mu_);
        lastSyncErr_.clear();
    }
    if (stop_.load()) {
        syncing_.store(false);
        return;
    }
    // 1) 探测 AnkiConnect
    if (!ankiCall(url, "version", params, silent ? 2000 : 4000, &res, &lastErr)) {
        std::wstring shortErr = lastErr.substr(0, (std::min)((size_t)40, lastErr.size()));
        {
            std::lock_guard<std::mutex> lk(mu_);
            lastSyncErr_ = L"Anki 未打开或未安装 AnkiConnect（" + shortErr + L"）";
        }
        syncing_.store(false);
        if (!silent) {
            std::wstring noticeErr = L"同步失败：Anki 未打开或未安装 AnkiConnect（" + shortErr + L"）";
            std::lock_guard<std::mutex> lk(mu_);
            notice_ = wToUtf8(noticeErr);
        }
        return;
    }
    // 2) 确保笔记类型
    if (stop_.load()) {
        syncing_.store(false);
        return;
    }
    bool modelV2 = false;
    {
        js::Value p = jObj();
        js::Value names;
        if (ankiCall(url, "modelNames", p, 4000, &names, &lastErr)) {
            modelV2 = strArrContains(names, kModelName);
        }
        if (!modelV2) {
            js::Value cp = jObj();
            jput(cp, "modelName", js::Value::string(wToUtf8(kModelName)));
            js::Value fo = jArr();
            for (int i = 0; i < 9; ++i) fo.arr.push_back(js::Value::string(kFields[i]));
            jput(cp, "inOrderFields", fo);
            jput(cp, "css", js::Value::string(kCss));
            js::Value ct = jArr();
            js::Value t = jObj();
            jput(t, "Name", js::Value::string(wToUtf8(L"识词")));
            jput(t, "Front", js::Value::string(kFront));
            jput(t, "Back", js::Value::string(kBack));
            ct.arr.push_back(t);
            jput(cp, "cardTemplates", ct);
            js::Value ign;
            ankiCall(url, "createModel", cp, 4000, &ign, &lastErr);
        }
    }
    // 3) 牌组（不支持 createDeck 的移动端忽略错误）
    if (stop_.load()) {
        syncing_.store(false);
        return;
    }
    {
        js::Value p = jObj();
        js::Value names;
        bool has = false;
        if (ankiCall(url, "deckNames", p, 4000, &names, &lastErr)) has = strArrContains(names, wFromUtf8(deck));
        if (!has) {
            js::Value cp = jObj();
            jput(cp, "deck", js::Value::string(deck));
            js::Value ign;
            ankiCall(url, "createDeck", cp, 4000, &ign, &lastErr);
        }
    }
    // 4) 逐个加卡
    std::vector<long long> okIds;
    std::vector<std::wstring> failures;
    for (long long id : ids) {
        if (stop_.load()) break;
        bool found = false;
        LearnCard c = getCard(id, &found);
        if (!found) continue;
        for (const std::wstring& nm : {c.audio, c.image}) {
            if (stop_.load()) break;
            if (nm.empty()) continue;
            std::wstring mp = mediaDir() + L"\\" + nm;
            if (!fileExists(mp)) continue;
            std::vector<unsigned char> b((size_t)fileSize(mp));
            std::ifstream f(mp, std::ios::binary);
            if (!b.empty()) f.read((char*)b.data(), (std::streamsize)b.size());
            std::string b64 = base64Encode(b.data(), b.size());
            js::Value sp = jObj();
            jput(sp, "filename", js::Value::string(wToUtf8(nm)));
            jput(sp, "data", js::Value::string(b64));
            js::Value ign;
            ankiCall(url, "storeMediaFile", sp, 4000, &ign, &lastErr);
        }
        if (stop_.load()) break;
        js::Value note = jObj();
        jput(note, "deckName", js::Value::string(deck));
        jput(note, "modelName", js::Value::string(wToUtf8(kModelName)));
        jput(note, "fields", fieldsObj(c));
        js::Value tags = jArr();
        tags.arr.push_back(js::Value::string(wToUtf8(L"译声")));
        jput(note, "tags", tags);
        js::Value opt = jObj();
        jput(opt, "allowDuplicate", js::Value::boolean(false));
        jput(note, "options", opt);
        js::Value np = jObj();
        jput(np, "note", note);
        js::Value out;
        std::wstring err;
        if (ankiCall(url, "addNote", np, 4000, &out, &err)) {
            okIds.push_back(id);
        } else if (lowerAscii(wToUtf8(err)).find("duplicate") != std::string::npos) {
            okIds.push_back(id);
        } else {
            failures.push_back(c.word + L"：" + err);
        }
    }
    if (!okIds.empty()) markExported(okIds, 2);
    if (!okIds.empty() || !failures.empty()) {
        std::wstring msg = L"已同步 " + std::to_wstring(okIds.size()) + L" 个词到 Anki";
        if (!failures.empty()) {
            msg += L"，失败 " + std::to_wstring(failures.size()) + L"：" + failures[0];
        }
        std::lock_guard<std::mutex> lk(mu_);
        notice_ = wToUtf8(msg);
        if (!failures.empty()) lastSyncErr_ = failures[0];
    }
    changed_.store(true);
    syncing_.store(false);
}

std::wstring LearnService::lastSyncError() {
    std::lock_guard<std::mutex> lk(mu_);
    return lastSyncErr_;
}
// ============================== 离线词典 / 查词 / 单词本扩展 ==============================
namespace {

// 极简 zlib/deflate 解压（RFC1950/1951），用于解压词典 glossary（zlib.compress 产出）
struct ZBits {
    const unsigned char* p;
    size_t n, pos = 0;
    unsigned bitbuf = 0;
    int bitcnt = 0;
    bool err = false;
    int bits(int need) {
        unsigned long val = bitbuf;
        while (bitcnt < need) {
            if (pos >= n) {
                err = true;
                return 0;
            }
            val |= (unsigned long)p[pos++] << bitcnt;
            bitcnt += 8;
        }
        bitbuf = (unsigned)(val >> need);
        bitcnt -= need;
        return (int)(val & ((1UL << need) - 1));
    }
    void alignByte() {
        bitbuf = 0;
        bitcnt = 0;
    }
};

struct ZHuff {
    short count[16]{};
    short symbol[320]{};
};

int zDecode(ZBits& s, const ZHuff& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
        code |= s.bits(1);
        if (s.err) return -1;
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

void zBuild(ZHuff& h, const short* lengths, int n) {
    std::memset(&h, 0, sizeof(h));
    for (int i = 0; i < n; ++i) h.count[lengths[i]]++;
    h.count[0] = 0;
    short offs[16]{};
    for (int len = 1; len < 15; ++len) offs[len + 1] = (short)(offs[len] + h.count[len]);
    for (int sym = 0; sym < n; ++sym)
        if (lengths[sym]) h.symbol[offs[lengths[sym]]++] = (short)sym;
}

bool zInflateRaw(const unsigned char* data, size_t n, std::string& out) {
    ZBits s{data, n};
    static const short kLBase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const short kLExt[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const short kDBase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const short kDExt[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    out.clear();
    for (;;) {
        int last = s.bits(1);
        int type = s.bits(2);
        if (s.err) return false;
        if (type == 0) {
            s.alignByte();
            if (s.pos + 4 > s.n) return false;
            unsigned len = data[s.pos] | ((unsigned)data[s.pos + 1] << 8);
            s.pos += 4;
            if (s.pos + len > s.n) return false;
            out.append((const char*)data + s.pos, len);
            s.pos += len;
        } else if (type == 1 || type == 2) {
            ZHuff lit, dist;
            if (type == 1) {
                short ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                zBuild(lit, ll, 288);
                zBuild(dist, dl, 32);
            } else {
                int hlit = s.bits(5) + 257;
                int hdist = s.bits(5) + 1;
                int hclen = s.bits(4) + 4;
                if (s.err || hlit > 286 || hdist > 30) return false;
                static const unsigned char order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
                short cl[19]{};
                for (int i = 0; i < hclen; ++i) cl[order[i]] = (short)s.bits(3);
                if (s.err) return false;
                ZHuff ch;
                zBuild(ch, cl, 19);
                short lens[320]{};
                int total = hlit + hdist;
                for (int i = 0; i < total;) {
                    int sym = zDecode(s, ch);
                    if (sym < 0) return false;
                    if (sym < 16) lens[i++] = (short)sym;
                    else if (sym == 16) {
                        if (i == 0) return false;
                        int rep = 3 + s.bits(2);
                        short prev = lens[i - 1];
                        while (rep-- > 0 && i < total) lens[i++] = prev;
                    } else if (sym == 17) {
                        int rep = 3 + s.bits(3);
                        while (rep-- > 0 && i < total) lens[i++] = 0;
                    } else {
                        int rep = 11 + s.bits(7);
                        while (rep-- > 0 && i < total) lens[i++] = 0;
                    }
                    if (s.err) return false;
                }
                zBuild(lit, lens, hlit);
                zBuild(dist, lens + hlit, hdist);
            }
            for (;;) {
                int sym = zDecode(s, lit);
                if (sym < 0) return false;
                if (sym < 256) {
                    out.push_back((char)sym);
                } else if (sym == 256) {
                    break;
                } else {
                    sym -= 257;
                    if (sym >= 29) return false;
                    int len = kLBase[sym] + s.bits(kLExt[sym]);
                    int ds = zDecode(s, dist);
                    if (ds < 0 || ds >= 30) return false;
                    int d = kDBase[ds] + s.bits(kDExt[ds]);
                    if (s.err || d <= 0 || (size_t)d > out.size()) return false;
                    for (int k = 0; k < len; ++k) out.push_back(out[out.size() - d]);
                }
                if (out.size() > 64u * 1024u * 1024u) return false;
            }
        } else {
            return false;
        }
        if (last) break;
        if (s.err) return false;
    }
    return true;
}

bool zUncompress(const std::string& in, std::string& out) {
    if (in.empty()) return false;
    const unsigned char* d = (const unsigned char*)in.data();
    if (in.size() >= 2 && (d[0] & 0x0f) == 8 && ((unsigned)(d[0] << 8 | d[1]) % 31) == 0) {
        return zInflateRaw(d + 2, in.size() - 2, out);
    }
    return zInflateRaw(d, in.size(), out);
}

wchar_t kataToHiraOne(wchar_t c) {
    if (c >= 0x30A1 && c <= 0x30F6) return (wchar_t)(c - 0x60);
    return c;
}
wchar_t hiraToKataOne(wchar_t c) {
    if (c >= 0x3041 && c <= 0x3096) return (wchar_t)(c + 0x60);
    return c;
}

std::wstring kataToHira(const std::wstring& s) {
    std::wstring r = s;
    for (auto& c : r) c = kataToHiraOne(c);
    return r;
}

std::vector<std::wstring> parseGlossary(const std::string& raw, const std::string& textHint) {
    std::vector<std::wstring> out;
    (void)textHint;
    if (raw.empty()) return out;
    std::string json;
    if (raw[0] == '{' || raw[0] == '[') {
        json = raw;
    } else {
        std::string plain;
        if (!zUncompress(raw, plain)) return out;
        json = plain;
    }
    js::Value v = js::Value::parse(json);
    const js::Value* t = &v;
    if (v.type == js::Value::Type::Obj) {
        t = v.find("t");
        if (!t) t = v.find("h");
    }
    if (!t) return out;
    if (t->type == js::Value::Type::Arr) {
        for (const auto& e : t->arr) {
            if (e.type == js::Value::Type::Str) out.push_back(wFromUtf8(e.str));
        }
    } else if (t->type == js::Value::Type::Str) {
        out.push_back(wFromUtf8(t->str));
    }
    // 去掉 HTML 标签（旧格式 h 没有 t 时兜底）
    for (auto& g : out) {
        std::wstring clean;
        bool inTag = false;
        for (wchar_t c : g) {
            if (c == L'<') inTag = true;
            else if (c == L'>') inTag = false;
            else if (!inTag) clean.push_back(c);
        }
        g = clean;
    }
    return out;
}

bool isKanji(wchar_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xF900 && c <= 0xFAFF) ||
           c == 0x3005;  // 々
}
bool isHira(wchar_t c) { return c >= 0x3041 && c <= 0x309F; }
bool isKata(wchar_t c) { return (c >= 0x30A1 && c <= 0x30FA) || (c >= 0x31F0 && c <= 0x31FF) || c == 0x30FC; }
bool isAsciiWord(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || c == L'_';
}
bool isSpaceW(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000; }

}  // namespace

std::wstring LearnService::dictDbPath() {
    wchar_t b[512]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", b, 512);
    std::wstring base = (n > 0 && n < 512) ? std::wstring(b, n) : L".";
    return base + L"\\Programs\\Wisland\\models\\dict\\dictionary.db";
}

std::vector<DictEntry> LearnService::lookupDict(const std::wstring& query) {
    std::vector<DictEntry> out;
    std::wstring q = query;
    while (!q.empty() && isSpaceW(q.front())) q.erase(q.begin());
    while (!q.empty() && isSpaceW(q.back())) q.pop_back();
    if (q.empty()) return out;
    std::wstring path = dictDbPath();
    if (!fileExists(path)) return out;
    if (!sqLoad() || !sq_open_v2) return out;
    sqlite3* db = nullptr;
    std::string upath = wToUtf8(path);
    if (sq_open_v2(upath.c_str(), &db, 1 /*READONLY*/, nullptr) != 0 || !db) return out;
    std::vector<std::wstring> cands;
    cands.push_back(q);
    std::wstring hira = kataToHira(q);
    if (hira != q) cands.push_back(hira);
    std::wstring kata = q;
    for (auto& c : kata) c = hiraToKataOne(c);
    if (kata != q && kata != hira) cands.push_back(kata);
    const char* sql =
        "SELECT t.term,t.reading,t.tags,t.glossary,d.title FROM terms t "
        "JOIN dicts d ON d.id=t.dict_id "
        "WHERE d.enabled=1 AND (t.term=? OR (t.reading=? AND t.reading<>'')) "
        "ORDER BY (t.term=?) DESC, (t.reading=?) DESC, d.priority DESC, t.score DESC LIMIT 36";
    for (const auto& word : cands) {
        sqlite3_stmt* st = nullptr;
        if (sq_prepare_v2(db, sql, -1, &st, nullptr) != 0 || !st) continue;
        std::string wu = wToUtf8(word);
        sq_bind_text(st, 1, wu.c_str(), (int)wu.size(), SQLITE_TRANSIENT_WRAP);
        sq_bind_text(st, 2, wu.c_str(), (int)wu.size(), SQLITE_TRANSIENT_WRAP);
        sq_bind_text(st, 3, wu.c_str(), (int)wu.size(), SQLITE_TRANSIENT_WRAP);
        sq_bind_text(st, 4, wu.c_str(), (int)wu.size(), SQLITE_TRANSIENT_WRAP);
        while (sq_step(st) == 100) {
            DictEntry e;
            e.term = colStr(st, 0);
            e.reading = colStr(st, 1);
            std::string glossRaw = colUtf8(st, 3);
            e.dictTitle = colStr(st, 4);
            e.glosses = parseGlossary(glossRaw, glossRaw);
            if (e.glosses.empty()) continue;
            out.push_back(std::move(e));
        }
        sq_finalize(st);
        if (!out.empty()) break;
    }
    sqClose(db);
    // 合并同一词典同一词条的多行
    std::vector<DictEntry> merged;
    for (auto& e : out) {
        bool hit = false;
        for (auto& m : merged) {
            if (m.term == e.term && m.reading == e.reading && m.dictTitle == e.dictTitle) {
                for (auto& g : e.glosses) {
                    if (std::find(m.glosses.begin(), m.glosses.end(), g) == m.glosses.end()) m.glosses.push_back(g);
                }
                hit = true;
                break;
            }
        }
        if (!hit) merged.push_back(std::move(e));
    }
    if (merged.size() > 12) merged.resize(12);
    return merged;
}

std::vector<JpToken> LearnService::tokenizeJp(const std::wstring& text) {
    std::vector<JpToken> out;
    if (text.empty()) return out;
    if (mecabTokenize(text, out)) return out;
    out.clear();
    std::wstring s = text;
    size_t n = s.size();
    size_t i = 0;
    // 先把片假名读音的查词接口做成规则分词；词典里有词条时汉字段落保持整段候选，查不到再逐字降级
    while (i < n) {
        wchar_t c = s[i];
        if (isSpaceW(c)) {
            size_t st0 = i;
            while (i < n && isSpaceW(s[i])) ++i;
            JpToken t;
            t.surface = s.substr(st0, i - st0);
            t.lemma = t.surface;
            t.clickable = false;
            out.push_back(t);
            continue;
        }
        if (isKanji(c)) {
            size_t j = i;
            while (j < n && isKanji(s[j])) ++j;
            JpToken t;
            t.surface = s.substr(i, j - i);
            t.lemma = t.surface;
            t.pos = L"名詞";
            t.clickable = true;
            out.push_back(t);
            i = j;
            continue;
        }
        if (isKata(c)) {
            size_t j = i;
            while (j < n && isKata(s[j])) ++j;
            JpToken t;
            t.surface = s.substr(i, j - i);
            t.lemma = t.surface;
            t.reading = kataToHira(t.surface);
            t.pos = L"名詞";
            t.clickable = t.surface.size() >= 1;
            out.push_back(t);
            i = j;
            continue;
        }
        if (isHira(c)) {
            size_t j = i;
            while (j < n && isHira(s[j])) ++j;
            JpToken t;
            t.surface = s.substr(i, j - i);
            t.lemma = t.surface;
            t.reading = t.surface;
            t.pos = L"";
            t.clickable = j - i >= 2;
            out.push_back(t);
            i = j;
            continue;
        }
        if (isAsciiWord(c)) {
            size_t j = i;
            while (j < n && isAsciiWord(s[j])) ++j;
            JpToken t;
            t.surface = s.substr(i, j - i);
            t.lemma = t.surface;
            t.pos = L"";
            t.clickable = false;
            out.push_back(t);
            i = j;
            continue;
        }
        // 单个标点 / 符号 / 其他字符
        {
            size_t j = i + 1;
            JpToken t;
            t.surface = s.substr(i, j - i);
            t.lemma = t.surface;
            t.clickable = false;
            out.push_back(t);
            i = j;
        }
    }
    return out;
}

std::wstring LearnService::meaningForCard(const std::vector<DictEntry>& entries, int limit) {
    std::wstring out;
    int cnt = 0;
    for (const auto& e : entries) {
        for (const auto& g : e.glosses) {
            if (cnt >= limit) return out;
            if (!out.empty()) out += L"；";
            std::wstring gg = g;
            for (auto& ch : gg)
                if (ch == L'\n' || ch == L'\r') ch = L' ';
            out += gg;
            ++cnt;
        }
    }
    return out;
}

bool LearnService::hasWord(const std::wstring& word) {
    sqlite3* db = nullptr;
    if (!sqOpenBook(&db)) return false;
    bool found = false;
    sqlite3_stmt* st = nullptr;
    if (sq_prepare_v2(db, "SELECT 1 FROM cards WHERE word=? LIMIT 1", -1, &st, nullptr) == 0 && st) {
        std::string wu = wToUtf8(word);
        sq_bind_text(st, 1, wu.c_str(), (int)wu.size(), SQLITE_TRANSIENT_WRAP);
        if (sq_step(st) == 100) found = true;
        sq_finalize(st);
    }
    sqClose(db);
    return found;
}

long long LearnService::addCard(const std::wstring& word, const std::wstring& reading, const std::wstring& meaning,
                                const std::wstring& sentence, const std::wstring& sentenceZh,
                                const std::vector<float>& audioSamples) {
    ensureDir(mediaDir());
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t stamp[32];
    swprintf(stamp, 32, L"%04d%02d%02d_%02d%02d%02d_%03d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
    std::wstring audioName, imageName, source;
    bool wantShot = false;
    std::wstring playerTitle;
    if (cfg_) {
        js::Value snap = cfg_->snapshot();
        wantShot = snap.boolOr("learn.screenshot", false);
        playerTitle = wFromUtf8(snap.strOr("learn.player_title", ""));
        source = wFromUtf8(snap.strOr("learn.source", ""));
    }
    if (audioSamples.size() > 1600) {
        std::wstring an = L"yisheng_" + std::wstring(stamp) + L".wav";
        if (writeWav16(mediaDir() + L"\\" + an, audioSamples, 16000)) audioName = an;
    }
    if (wantShot) {
        std::wstring im = L"yisheng_" + std::wstring(stamp) + L".jpg";
        if (grabPlayerJpeg(mediaDir() + L"\\" + im, playerTitle)) imageName = im;
    }
    sqlite3* db = nullptr;
    if (!sqOpenBook(&db)) return 0;
    long long id = 0;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO cards(word,reading,meaning,sentence,sentence_zh,audio,image,source,created,exported,note) "
        "VALUES(?,?,?,?,?,?,?,?,?,0,'')";
    if (sq_prepare_v2(db, sql, -1, &stmt, nullptr) == 0 && stmt) {
        auto bind = [&](int i, const std::wstring& v) {
            std::string u = wToUtf8(v);
            sq_bind_text(stmt, i, u.c_str(), (int)u.size(), SQLITE_TRANSIENT_WRAP);
        };
        bind(1, word);
        bind(2, reading);
        bind(3, meaning);
        bind(4, sentence);
        bind(5, sentenceZh);
        bind(6, audioName);
        bind(7, imageName);
        bind(8, source);
        sq_bind_double(stmt, 9, (double)std::time(nullptr));
        if (sq_step(stmt) == 101) {
            // SQLITE_DONE=101，新行 id 取当前最大（winsqlite 未加载 last_insert_rowid 符号）
            sqlite3_stmt* s2 = nullptr;
            if (sq_prepare_v2(db, "SELECT last_insert_rowid()", -1, &s2, nullptr) == 0 && s2) {
                if (sq_step(s2) == 100) id = sq_col_int64(s2, 0);
                sq_finalize(s2);
            }
        }
        sq_finalize(stmt);
    }
    sqClose(db);
    if (id <= 0) {
        if (!audioName.empty()) DeleteFileW((mediaDir() + L"\\" + audioName).c_str());
        if (!imageName.empty()) DeleteFileW((mediaDir() + L"\\" + imageName).c_str());
    } else {
        changed_.store(true);
    }
    return id;
}
