#include "lyrics.h"

#include "json.h"

#include <winhttp.h>
#include <WinNls.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <regex>
#include <thread>
#include <tuple>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "normaliz.lib")

namespace {

const wchar_t* kQQSearch = L"https://c.y.qq.com/soso/fcgi-bin/client_search_cp";
const wchar_t* kQQSmartbox = L"https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg";
const wchar_t* kQQLyric = L"https://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg";
const wchar_t* kQQMusicU = L"https://u.y.qq.com/cgi-bin/musicu.fcg";
const wchar_t* kNetEaseApi = L"https://music.163.com/api";
const wchar_t* kLrclibSearch = L"https://lrclib.net/api/search";

// 当前工作线程的取消标志（指向 LyricsService::Shared::stop）；httpGet 在发起请求前和数据分块间检查，
// 服务停止后不再发起新的网络请求，正在进行的请求也在下一次分块/超时后尽快退出。
thread_local const std::atomic<bool>* gLyricsCancel = nullptr;
bool lyricsCancelled() { return gLyricsCancel && gLyricsCancel->load(); }

// ---------------- 编码 / 字符串 ----------------
std::wstring toWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string urlEnc(const std::wstring& w) {
    std::string u = toUtf8(w);
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(u.size() * 3);
    for (unsigned char c : u) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

// 对齐 Python str.isspace()：默认 C locale 的 iswspace 只识别 ASCII 空白，
// 歌词里常见的全角空格 U+3000、不换行空格 U+00A0 等会漏掉。
bool pyIsSpace(wchar_t c) {
    if (c <= 0xFF) return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0;
    return c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
           c == 0x205F || c == 0x3000;
}

std::wstring trimW(std::wstring s) {
    while (!s.empty() && pyIsSpace(s.front())) s.erase(s.begin());
    while (!s.empty() && pyIsSpace(s.back())) s.pop_back();
    return s;
}

// QQ 音乐 PlayLyricInfo 的 trans 字段为 base64 编码的 LRC（也兼容原文直接返回）
std::wstring b64DecodeText(const std::wstring& in) {
    std::string s = toUtf8(in);
    std::string out;
    out.reserve(s.size() * 3 / 4 + 4);
    int val = 0, valb = -8;
    for (unsigned char c : s) {
        int d = -1;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else if (c == '=') break;
        else continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back((char)((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return toWide(out);
}

bool isTransPlaceholder(const std::wstring& s) {
    std::wstring t = trimW(s);
    return t.empty() || t == L"//" || t == L"/" || t.find(L"TME享有本翻译作品的著作权") != std::wstring::npos;
}

void dropTransPlaceholders(std::vector<std::pair<double, std::wstring>>& v) {
    v.erase(std::remove_if(v.begin(), v.end(), [](const auto& p) { return isTransPlaceholder(p.second); }), v.end());
}

std::wstring collapseWs(const std::wstring& s) {
    std::wstring o;
    bool sp = false;
    for (wchar_t c : s) {
        if (pyIsSpace(c)) {
            sp = true;
        } else {
            if (sp && !o.empty()) o.push_back(L' ');
            sp = false;
            o.push_back(c);
        }
    }
    return o;
}

std::wstring nfkc(const std::wstring& s) {
    if (s.empty()) return s;
    int n = NormalizeString(NormalizationKC, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return s;
    std::wstring out((size_t)n, L'\0');
    int got = NormalizeString(NormalizationKC, s.c_str(), (int)s.size(), out.data(), n);
    if (got <= 0) return s;
    out.resize((size_t)got);
    return out;
}

std::wstring normKey(std::wstring s) {
    s = nfkc(s);
    // 对齐 Python str.casefold()：默认 C locale 的 towlower 只处理 ASCII，É/Ä/俄文等非 ASCII 大写不会小写化
    int need = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr, 0);
    if (need > 0) {
        std::wstring low((size_t)need, L'\0');
        int got = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), (int)s.size(), low.data(), need,
                                nullptr, nullptr, 0);
        if (got > 0) {
            low.resize((size_t)got);
            // 少量 casefold 与 lower 不同的特殊字符
            std::wstring folded;
            folded.reserve(low.size() + 2);
            for (wchar_t c : low) {
                if (c == 0x00DF || c == 0x1E9E) folded += L"ss";
                else if (c == 0x03C2) folded.push_back(0x03C3);
                else folded.push_back(c);
            }
            s.swap(folded);
        } else {
            for (auto& c : s) c = (wchar_t)towlower(c);
        }
    } else {
        for (auto& c : s) c = (wchar_t)towlower(c);
    }
    return collapseWs(s);
}

std::wstring stripChars(std::wstring s, const std::wstring& chs) {
    while (!s.empty() && chs.find(s.front()) != std::wstring::npos) s.erase(s.begin());
    while (!s.empty() && chs.find(s.back()) != std::wstring::npos) s.pop_back();
    return s;
}

std::wstring cleanTitle(std::wstring s) {
    s = collapseWs(trimW(nfkc(s)));
    s = stripChars(s, L"\"'“”‘’");
    static const std::wregex siteTail(
        L"(?:\\s*[-–—|·:：]\\s*|\\s+)(?:qq\\s*音乐|qqmusic|网易云音乐|网易云|酷狗音乐|酷狗|酷我音乐|酷我|汽水音乐|咪咕音乐|"
        L"华为音乐|抖音音乐|抖音|哔哩哔哩|bilibili|youtube(?:\\s*music)?|spotify|apple\\s*music|music)\\s*$",
        std::regex::icase);
    for (int i = 0; i < 3; ++i) {
        std::wstring t = std::regex_replace(s, siteTail, L"");
        t = trimW(stripChars(trimW(t), L"-–—|·:： "));
        if (t == s) break;
        s = t;
    }
    return s;
}

std::wstring bracketStrip(const std::wstring& s) {
    static const std::wregex br(L"[\\(（\\[【<《][^\\)）\\]】>》]*[\\)）\\]】>》]");
    return std::regex_replace(s, br, L" ");
}

std::wstring plainName(const std::wstring& v) {
    std::wstring s = bracketStrip(cleanTitle(v));
    s = normKey(s);
    // 对齐原版 _PUNCT：只剔除空白与标点，保留中日文、假名、带音标拉丁字母等全部有效字符。
    static const std::wstring kPunct = L"-–—·.,，。!！?？'\"“”‘’~～_/\\|:：";
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) {
        if (pyIsSpace(c) || kPunct.find(c) != std::wstring::npos) continue;
        o.push_back(c);
    }
    return o;
}

std::vector<std::wstring> artistTokens(const std::wstring& v) {
    std::vector<std::wstring> out;
    std::wstring raw = cleanTitle(v);
    if (raw.empty()) return out;
    static const std::wregex br(L"[\\(（\\[【<《][^\\)）\\]】>》]*[\\)）\\]】>》]");
    static const std::wregex sep(L"\\s*(?:/|、|&|,|，|;|；|\\bfeat\\.?|\\bft\\.?|\\bx\\b|×)\\s*", std::regex::icase);
    auto addPart = [&](const std::wstring& part) {
        std::wstring p = plainName(part);
        if (!p.empty() && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    };
    std::vector<std::wstring> chunks{raw};
    for (std::wsregex_iterator it(raw.begin(), raw.end(), br), end; it != end; ++it) chunks.push_back(it->str());
    for (auto& chunk : chunks) {
        std::wstring inner = bracketStrip(chunk);
        std::wsregex_token_iterator tit(inner.begin(), inner.end(), sep, -1), tend;
        for (; tit != tend; ++tit) addPart(*tit);
    }
    for (std::wsregex_iterator it(raw.begin(), raw.end(), br), end; it != end; ++it) {
        std::wstring inner = stripChars(it->str(), L"()（）[]【】<>《》 ");
        addPart(inner);
    }
    return out;
}

std::vector<std::pair<std::wstring, std::wstring>> variants(const std::wstring& titleIn, const std::wstring& artistIn) {
    std::wstring title = cleanTitle(titleIn), artist = cleanTitle(artistIn);
    std::vector<std::pair<std::wstring, std::wstring>> out;
    auto add = [&](std::wstring t, std::wstring a) {
        t = cleanTitle(t);
        a = cleanTitle(a);
        if (t.empty()) return;
        for (auto& p : out)
            if (normKey(p.first) == normKey(t) && normKey(p.second) == normKey(a)) return;
        out.emplace_back(t, a);
    };
    add(title, artist);
    static const std::wregex sepTitle(L"\\s+[-–—|]\\s+");
    std::wsmatch m;
    if (std::regex_search(title, m, sepTitle)) {
        std::wstring left = trimW(m.prefix().str()), right = trimW(m.suffix().str());
        add(left, artist.empty() ? right : artist);
        if (!artist.empty()) add(left, artist);
        if (!right.empty() && artist.empty()) {
            add(left, L"");
            add(right, left);
        }
    }
    std::wstring baseTitle = trimW(collapseWs(bracketStrip(title)));
    if (!baseTitle.empty() && normKey(baseTitle) != normKey(title)) {
        add(baseTitle, artist);
        std::wsmatch bm;
        if (std::regex_search(baseTitle, bm, sepTitle)) {
            std::wstring l = trimW(bm.prefix().str()), r = trimW(bm.suffix().str());
            add(l, artist.empty() ? r : artist);
        }
    }
    std::wstring baseArtist = trimW(collapseWs(bracketStrip(artist)));
    if (!baseArtist.empty() && normKey(baseArtist) != normKey(artist)) add(title, baseArtist);
    if (out.size() > 6) out.resize(6);
    return out;
}

int titleRank(const std::wstring& want, const std::wstring& got) {
    if (want.empty() || got.empty()) return 9;
    if (normKey(want) == normKey(got)) return 0;
    std::wstring a = plainName(want), b = plainName(got);
    if (a.empty() || b.empty()) return 9;
    if (a == b) return 1;
    if (a.size() >= 2 && b.size() >= 2 && (a.find(b) != std::wstring::npos || b.find(a) != std::wstring::npos)) return 2;
    return 9;
}

int artistRank(const std::wstring& want, const std::wstring& got) {
    if (cleanTitle(want).empty()) return 1;
    auto wa = artistTokens(want), ga = artistTokens(got);
    if (wa.empty() || ga.empty()) return 1;
    for (auto& x : wa)
        for (auto& y : ga)
            if (x == y || (x.size() >= 2 && y.size() >= 2 && (x.find(y) != std::wstring::npos || y.find(x) != std::wstring::npos)))
                return 0;
    return 1;
}

struct Score {
    bool ok = false;
    int tr = 9, ar = 1, dr = 3;
    double delta = 30.0;
};

bool scoreLess(const Score& a, const Score& b) {
    return std::tie(a.tr, a.ar, a.dr, a.delta) < std::tie(b.tr, b.ar, b.dr, b.delta);
}

Score scoreOf(const std::wstring& wantTitle, const std::wstring& wantArtist, const std::wstring& gotTitle,
              const std::wstring& gotArtist, double wantDur, double gotDur, bool& okFlag) {
    Score s;
    okFlag = false;
    int tr = titleRank(wantTitle, gotTitle);
    if (tr > 2) return s;
    int ar = artistRank(wantArtist, gotArtist);
    bool durKnown = wantDur >= 30.0 && wantDur <= 15 * 60.0 && gotDur > 0.0;
    double delta = durKnown ? std::fabs(wantDur - gotDur) : 30.0;
    int dr;
    if (!durKnown) dr = 1;
    else if (delta <= 3.0) dr = 0;
    else if (delta <= 10.0) dr = 1;
    else if (delta <= 25.0) dr = 2;
    else dr = 3;
    bool hasArtist = !cleanTitle(wantArtist).empty();
    if (hasArtist && ar != 0 && !(tr == 0 && (!durKnown || delta <= 8.0))) return s;
    if (!hasArtist && tr == 2 && !(durKnown && delta <= 8.0)) return s;
    s.ok = true;
    s.tr = tr;
    s.ar = ar;
    s.dr = dr;
    s.delta = std::nearbyint(delta * 10.0) / 10.0;
    okFlag = true;
    return s;
}

// ---------------- HTTP (WinHTTP) ----------------
bool httpGet(const std::wstring& url, const std::wstring& extraHeaders, std::string& out) {
    if (lyricsCancelled()) return false;
    std::wstring scheme, host, path;
    size_t p = url.find(L"://");
    if (p == std::wstring::npos) return false;
    scheme = url.substr(0, p);
    std::wstring rest = url.substr(p + 3);
    size_t slash = rest.find(L'/');
    std::wstring hostPort = slash == std::wstring::npos ? rest : rest.substr(0, slash);
    path = slash == std::wstring::npos ? L"/" : rest.substr(slash);
    INTERNET_PORT port = (scheme == L"https") ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    size_t colon = hostPort.rfind(L':');
    if (colon != std::wstring::npos) {
        port = (INTERNET_PORT)wcstol(hostPort.c_str() + colon + 1, nullptr, 10);
        host = hostPort.substr(0, colon);
    } else {
        host = hostPort;
    }
    bool secure = scheme == L"https";
    HINTERNET ses = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) Wisland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    WinHttpSetTimeouts(ses, 2500, 2500, 4000, 5000);
    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, host.c_str(), port, 0);
    if (con) {
        HINTERNET req = WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
        if (req) {
            std::wstring hdr = L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\nAccept: */*\r\n";
            if (!extraHeaders.empty()) {
                hdr += extraHeaders;
                if (hdr.size() < 2 || hdr.substr(hdr.size() - 2) != L"\r\n") hdr += L"\r\n";
            }
            BOOL r = WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
            if (r) r = WinHttpReceiveResponse(req, nullptr);
            if (r) {
                DWORD status = 0, sl = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                    &status, &sl, WINHTTP_NO_HEADER_INDEX);
                if (status == 200) {
                    DWORD avail = 0;
                    while (!lyricsCancelled() && WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                        std::string chunk(avail, '\0');
                        DWORD got = 0;
                        if (!WinHttpReadData(req, chunk.data(), avail, &got) || got == 0) break;
                        chunk.resize(got);
                        out += chunk;
                        if (out.size() > 4 * 1024 * 1024) break;
                    }
                    ok = !lyricsCancelled();
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

// ---------------- LRC 解析 ----------------
bool parseStamp(const std::wstring& line, size_t lb, double& tOut, size_t& endPos) {
    size_t i = lb + 1;
    size_t d0 = i;
    while (i < line.size() && iswdigit(line[i]) && i - d0 < 3) ++i;
    if (i == d0 || i >= line.size() || line[i] != L':') return false;
    int mm = _wtoi(line.substr(d0, i - d0).c_str());
    ++i;
    size_t s0 = i;
    while (i < line.size() && iswdigit(line[i]) && i - s0 < 2) ++i;
    if (i == s0) return false;
    int ss = _wtoi(line.substr(s0, i - s0).c_str());
    double frac = 0.0;
    if (i < line.size() && (line[i] == L'.' || line[i] == L':')) {
        size_t f0 = i + 1, j = f0;
        while (j < line.size() && iswdigit(line[j]) && j - f0 < 3) ++j;
        if (j > f0) {
            int fv = _wtoi(line.substr(f0, j - f0).c_str());
            frac = fv / std::pow(10.0, (double)(j - f0));
            i = j;
        }
    }
    if (i >= line.size() || line[i] != L']') return false;
    tOut = (double)mm * 60.0 + ss + frac;
    endPos = i + 1;
    return true;
}

bool isHeaderLine(const std::wstring& body, const std::wstring& title, const std::wstring& artist) {
    // 对齐原版 _CREDIT = ^\s*[^\s:：][^:：\n]{0,59}\s*[:：]
    // 注意冒号前允许有空白（如 "Lyrics : xxx"），且冒号必须在前 60 个非冒号字符内。
    size_t start = 0;
    while (start < body.size() && pyIsSpace(body[start])) ++start;
    if (start < body.size() && body[start] != L':' && body[start] != L'：') {
        size_t cpos = body.find_first_of(L":：", start + 1);
        if (cpos != std::wstring::npos) {
            // 冒号前允许任意长度空白（正则末尾的 \s*），但最后一个非空白字符必须落在前 60 个字符内
            size_t last = cpos;
            while (last > start && pyIsSpace(body[last - 1])) --last;
            if (last > start && last - start <= 60) return true;
        }
    }
    std::wstring nb = plainName(body);
    std::wstring nt = plainName(title), na = plainName(artist);
    if (nb.empty()) return true;
    if (!nt.empty() && nb.find(nt) != std::wstring::npos &&
        (body.find(L'-') != std::wstring::npos || body.find(L'–') != std::wstring::npos ||
         body.find(L'—') != std::wstring::npos || body.find(L'|') != std::wstring::npos))
        return true;
    if (!nt.empty() && !na.empty() && nb.find(nt) != std::wstring::npos && nb.find(na) != std::wstring::npos) return true;
    static const std::wregex cn(L"^\\s*(作词|作曲|编曲|制作|混音|母带|词|曲|编|制作人|OP|SP|出品|监制|统筹|企划|和声|录音|吉他|贝斯|鼓|键盘|弦乐|演唱|原唱|词曲)\\s*[:：]");
    static const std::wregex en(
        L"^\\s*(?:lyrics?|words?|composed?|arranged?|produced?|written?|mixed?|mastered?|recorded?|engineered?|vocals?|"
        L"backing\\s+vocals?|guitars?|bass|drums?|keyboards?)\\s+by\\b",
        std::regex::icase);
    if (std::regex_search(body, cn) || std::regex_search(body, en)) return true;
    return false;
}

std::vector<std::pair<double, std::wstring>> parseLrc(const std::wstring& text, const std::wstring& title,
                                                       const std::wstring& artist) {
    std::vector<std::pair<double, std::wstring>> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find(L'\n', pos);
        std::wstring line = nl == std::wstring::npos ? text.substr(pos) : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (nl == std::wstring::npos) pos = text.size() + 1;
        else pos = nl + 1;
        std::vector<double> ts;
        size_t cur = 0, scan = 0;
        while ((scan = line.find(L'[', scan)) != std::wstring::npos) {
            double t = 0;
            size_t endP = 0;
            if (parseStamp(line, scan, t, endP)) {
                ts.push_back(t);
                cur = endP;
                scan = endP;
            } else {
                ++scan;
            }
        }
        if (ts.empty()) continue;
        std::wstring body = trimW(line.substr(cur));
        for (double t : ts) out.emplace_back(t, body);
    }
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    size_t i = 0;
    while (i < out.size() && (out[i].second.empty() || (out[i].first < 40.0 && isHeaderLine(out[i].second, title, artist))))
        ++i;
    out.erase(out.begin(), out.begin() + (ptrdiff_t)i);
    return out;
}

std::shared_ptr<LyricsData> buildLyrics(const std::vector<std::pair<double, std::wstring>>& lines,
                                        const std::vector<std::pair<double, std::wstring>>& trans) {
    if (lines.empty()) return nullptr;
    auto d = std::make_shared<LyricsData>();
    // 原文与翻译多来自不同接口，个别行时间戳会相差几十毫秒；
    // 按最近时间匹配（容差 0.5s）而不是要求 0.1s 完全相等，避免翻译整行丢失。
    std::vector<bool> used(trans.size(), false);
    for (auto& ln : lines) {
        double best = 0.51;
        int bi = -1;
        for (size_t j = 0; j < trans.size(); ++j) {
            if (used[j] || trans[j].second.empty()) continue;
            double diff = std::fabs(trans[j].first - ln.first);
            if (diff < best) {
                best = diff;
                bi = (int)j;
            }
        }
        d->times.push_back(ln.first);
        d->lines.push_back(ln.second);
        if (bi >= 0) {
            used[(size_t)bi] = true;
            d->trans.push_back(trans[(size_t)bi].second);
        } else {
            d->trans.push_back(L"");
        }
    }
    return d;
}

std::wstring htmlUnescape(std::wstring s) {
    struct Rep { const wchar_t* a; const wchar_t* b; };
    static const Rep reps[] = {{L"&amp;", L"&"},  {L"&lt;", L"<"},   {L"&gt;", L">"},  {L"&quot;", L"\""},
                               {L"&apos;", L"'"}, {L"&#39;", L"'"},   {L"&nbsp;", L" "}};
    for (auto& r : reps) {
        std::wstring a = r.a, b = r.b;
        size_t p = 0;
        while ((p = s.find(a, p)) != std::wstring::npos) {
            s.replace(p, a.size(), b);
            p += b.size();
        }
    }
    // 数字实体 &#58; / &#x3a;
    std::wstring o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'&' && i + 2 < s.size() && s[i + 1] == L'#') {
            size_t j = i + 2;
            bool hex = false;
            if (j < s.size() && (s[j] == L'x' || s[j] == L'X')) { hex = true; ++j; }
            size_t d0 = j;
            while (j < s.size() && (hex ? iswxdigit(s[j]) : iswdigit(s[j]))) ++j;
            if (j > d0 && j < s.size() && s[j] == L';') {
                long v = wcstol(s.substr(d0, j - d0).c_str(), nullptr, hex ? 16 : 10);
                if (v > 0 && v < 0x10000) {
                    o.push_back((wchar_t)v);
                    i = j;
                    continue;
                }
            }
        }
        o.push_back(s[i]);
    }
    return o;
}

const js::Value* findKey(const js::Value* v, const char* k) {
    return v && v->type == js::Value::Type::Obj ? v->find(k) : nullptr;
}
std::wstring strOf(const js::Value* v) { return v && v->type == js::Value::Type::Str ? toWide(v->str) : L""; }
double numOf(const js::Value* v) { return v && v->type == js::Value::Type::Num ? v->num : 0.0; }

struct FetchResult {
    bool netErr = false;
    std::shared_ptr<LyricsData> data;
};

std::wstring joinSinger(const js::Value* arr) {
    std::wstring out;
    if (arr && arr->type == js::Value::Type::Arr) {
        for (auto& a : arr->arr) {
            if (a.type != js::Value::Type::Obj) continue;
            std::wstring nm = strOf(a.find("name"));
            if (nm.empty()) continue;
            if (!out.empty()) out += L" / ";
            out += nm;
        }
    }
    return out;
}

// QQ 音乐客户端展示的官方翻译：旧歌词接口的 trans 现在基本为空，
// 官方翻译由 PlayLyricInfo（qrc=1&trans=1）返回，trans 字段是 base64 编码的 LRC。
std::wstring fetchQQOfficialTrans(const std::wstring& mid) {
    if (mid.empty()) return L"";
    std::wstring payload =
        L"{\"comm\":{\"ct\":19,\"cv\":1859,\"uin\":\"0\"},\"req\":{\"module\":\"music.musichallSong.PlayLyricInfo\","
        L"\"method\":\"GetPlayLyricInfo\",\"param\":{\"songMID\":\"" +
        mid + L"\",\"ct\":19,\"cv\":1859,\"qrc\":1,\"trans\":1}}}";
    std::wstring url = std::wstring(kQQMusicU) + L"?data=" + toWide(urlEnc(payload));
    std::string body;
    if (!httpGet(url, L"Referer: https://y.qq.com/\r\n", body)) return L"";
    js::Value j = js::Value::parse(body);
    std::wstring tr = strOf(j.path("req.data.trans"));
    if (tr.empty()) return L"";
    if (tr.find(L'[') == std::wstring::npos) tr = b64DecodeText(tr);
    return htmlUnescape(tr);
}

// QQ 音乐：搜索候选（按评分排序）→ 取前 5 的歌词
std::shared_ptr<LyricsData> sourceQQ(const std::wstring& title, const std::wstring& artist, double dur, bool& netErr) {
    struct Cand {
        Score sc;
        int order = 0, idx = 0;
        std::wstring mid, ct, ca;
    };
    auto vs = variants(title, artist);
    if (vs.size() > 4) vs.resize(4);
    std::vector<Cand> cands;
    auto addCand = [&](size_t oi, int idx, const std::wstring& mid, const std::wstring& ct, const std::wstring& ca,
                       double cd) {
        if (mid.empty()) return;
        bool ok = false;
        Score sc = scoreOf(vs[oi].first, vs[oi].second, ct, ca, dur, cd, ok);
        if (!ok) return;
        Cand c{sc, (int)oi, idx, mid, ct, ca};
        auto it = std::find_if(cands.begin(), cands.end(), [&](const Cand& x) { return x.mid == mid; });
        if (it == cands.end()) {
            cands.push_back(c);
        } else {
            auto ka = std::make_tuple(c.sc.tr, c.sc.ar, c.sc.dr, c.sc.delta, c.order, c.idx);
            auto kb = std::make_tuple(it->sc.tr, it->sc.ar, it->sc.dr, it->sc.delta, it->order, it->idx);
            if (ka < kb) *it = c;
        }
    };
    for (size_t oi = 0; oi < vs.size(); ++oi) {
        std::wstring q = vs[oi].first;
        if (!vs[oi].second.empty()) q += L" " + vs[oi].second;
        q = trimW(q);
        if (q.empty()) continue;
        std::wstring url = std::wstring(kQQSearch) + L"?w=" + toWide(urlEnc(q)) +
                           L"&format=json&p=1&n=12&cr=1&new_json=1&aggr=0";
        std::string body;
        bool searchOk = httpGet(url, L"Referer: https://y.qq.com/\r\n", body);
        size_t beforeN = cands.size();
        if (searchOk) {
            js::Value j = js::Value::parse(body);
            const js::Value* list = j.path("data.song.list");
            if (list && list->type == js::Value::Type::Arr) {
                for (size_t i = 0; i < list->arr.size(); ++i) {
                    const js::Value& song = list->arr[i];
                    if (song.type != js::Value::Type::Obj) continue;
                    std::wstring mid = strOf(song.find("mid"));
                    if (mid.empty()) mid = strOf(song.find("songmid"));
                    std::wstring ct = strOf(song.find("name"));
                    if (ct.empty()) ct = strOf(song.find("title"));
                    std::wstring ca = joinSinger(song.find("singer"));
                    double cd = numOf(song.find("interval"));
                    if (cd <= 0) cd = numOf(song.find("duration"));
                    addCand(oi, (int)i, mid, ct, ca, cd);
                }
            }
        }
        if (cands.size() == beforeN) {
            // 原搜索接口目前不稳定（可能返回 500/空列表），退回 smartbox：
            // 返回 song.itemlist（mid/name/singer），无时长，按未知时长参与打分；
            // 命中歌词仍由 fcg_query_lyric_new.fcg 获取。
            std::wstring sb = std::wstring(kQQSmartbox) + L"?key=" + toWide(urlEnc(q)) + L"&format=json";
            std::string sbBody;
            if (httpGet(sb, L"Referer: https://y.qq.com/\r\n", sbBody)) {
                searchOk = true;
                js::Value sj = js::Value::parse(sbBody);
                const js::Value* list = sj.path("data.song.itemlist");
                if (list && list->type == js::Value::Type::Arr) {
                    for (size_t i = 0; i < list->arr.size(); ++i) {
                        const js::Value& song = list->arr[i];
                        if (song.type != js::Value::Type::Obj) continue;
                        std::wstring mid = strOf(song.find("mid"));
                        std::wstring ct = strOf(song.find("name"));
                        std::wstring ca = strOf(song.find("singer"));
                        addCand(oi, (int)i, mid, ct, ca, 0.0);
                    }
                }
            }
        }
        if (!searchOk) netErr = true;
        bool perfect = false;
        for (auto& c : cands)
            if (c.sc.tr == 0 && c.sc.ar == 0 && c.sc.dr <= 1) perfect = true;
        if (perfect) break;
    }
    if (cands.empty()) return nullptr;
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        return std::make_tuple(a.sc.tr, a.sc.ar, a.sc.dr, a.sc.delta, a.order, a.idx) <
               std::make_tuple(b.sc.tr, b.sc.ar, b.sc.dr, b.sc.delta, b.order, b.idx);
    });
    if (cands.size() > 5) cands.resize(5);
    for (auto& c : cands) {
        std::wstring url = std::wstring(kQQLyric) + L"?songmid=" + toWide(urlEnc(c.mid)) + L"&format=json&nobase64=1";
        std::string body;
        if (!httpGet(url, L"Referer: https://y.qq.com/\r\n", body)) {
            netErr = true;
            continue;
        }
        js::Value j = js::Value::parse(body);
        const js::Value* rc = j.find("retcode");
        if (rc && rc->type == js::Value::Type::Num && (int)rc->num != 0) continue;
        std::wstring lrc = htmlUnescape(strOf(j.find("lyric")));
        if (lrc.empty()) continue;
        std::wstring trText = htmlUnescape(strOf(j.find("trans")));
        auto lines = parseLrc(lrc, c.ct, c.ca);
        if (lines.empty()) continue;
        // QQ 音乐客户端展示的翻译以 PlayLyricInfo 的官方 trans 为准；
        // 旧接口偶尔返回的 trans 可能是旧版/不一致版本，仅在官方翻译缺失时兜底。
        auto trans = parseLrc(fetchQQOfficialTrans(c.mid), c.ct, c.ca);
        dropTransPlaceholders(trans);
        if (trans.empty()) {
            trans = parseLrc(trText, c.ct, c.ca);
            dropTransPlaceholders(trans);
        }
        return buildLyrics(lines, trans);
    }
    return nullptr;
}

// 网易云：已知歌曲 id 时直接取词（对齐原版 _netease_by_id，翻译按原始时间戳解析，不做标题过滤）
std::shared_ptr<LyricsData> sourceNeteaseById(const std::wstring& id, const std::wstring& title,
                                              const std::wstring& artist, bool& netErr) {
    if (id.empty()) return nullptr;
    std::wstring url = std::wstring(kNetEaseApi) + L"/song/lyric?id=" + toWide(urlEnc(id)) + L"&lv=1&tv=-1";
    std::string body;
    if (!httpGet(url, L"Referer: https://music.163.com/\r\n", body)) {
        netErr = true;
        return nullptr;
    }
    js::Value j = js::Value::parse(body);
    if (j.find("nolyric") || j.find("uncollected")) return nullptr;
    std::wstring lrc = strOf(j.path("lrc.lyric"));
    if (lrc.empty()) return nullptr;
    auto lines = parseLrc(lrc, title, artist);
    if (lines.empty()) return nullptr;
    std::wstring trText = strOf(j.path("tlyric.lyric"));
    auto trans = parseLrc(trText, L"", L"");
    return buildLyrics(lines, trans);
}

// 网易云：搜索曲目 id → 按 id 取歌词
std::shared_ptr<LyricsData> sourceNetease(const std::wstring& title, const std::wstring& artist, double dur, bool& netErr) {
    auto vs = variants(title, artist);
    if (vs.size() > 4) vs.resize(4);
    std::wstring bestId;
    Score bestSc;
    bool hasBest = false;
    for (size_t oi = 0; oi < vs.size(); ++oi) {
        std::wstring q = vs[oi].first;
        if (!vs[oi].second.empty()) q += L" " + vs[oi].second;
        q = trimW(q);
        if (q.empty()) continue;
        std::wstring url = std::wstring(kNetEaseApi) + L"/search/get/web?s=" + toWide(urlEnc(q)) + L"&type=1&limit=15";
        std::string body;
        if (!httpGet(url, L"Referer: https://music.163.com/\r\n", body)) {
            netErr = true;
            continue;
        }
        js::Value j = js::Value::parse(body);
        const js::Value* songs = j.path("result.songs");
        if (!songs || songs->type != js::Value::Type::Arr) continue;
        for (size_t i = 0; i < songs->arr.size(); ++i) {
            const js::Value& s = songs->arr[i];
            if (s.type != js::Value::Type::Obj) continue;
            const js::Value* idv = s.find("id");
            std::wstring id = idv && idv->type == js::Value::Type::Num ? std::to_wstring((long long)idv->num) : strOf(idv);
            if (id.empty()) continue;
            std::wstring ct = strOf(s.find("name"));
            const js::Value* arts = s.find("artists");
            if (!arts) arts = s.find("ar");
            std::wstring ca = joinSinger(arts);
            double cd = numOf(s.find("duration")) / 1000.0;
            if (cd <= 0) cd = numOf(s.find("dt")) / 1000.0;
            bool ok = false;
            Score sc = scoreOf(vs[oi].first, vs[oi].second, ct, ca, dur, cd, ok);
            if (!ok) continue;
            if (!hasBest || scoreLess(sc, bestSc)) {
                hasBest = true;
                bestSc = sc;
                bestId = id;
            }
        }
        if (hasBest) break;
    }
    if (!hasBest) return nullptr;
    std::wstring url = std::wstring(kNetEaseApi) + L"/song/lyric?id=" + bestId + L"&lv=1&tv=-1";
    std::string body;
    if (!httpGet(url, L"Referer: https://music.163.com/\r\n", body)) {
        netErr = true;
        return nullptr;
    }
    js::Value j = js::Value::parse(body);
    if (j.find("nolyric") || j.find("uncollected")) return nullptr;
    std::wstring lrc = strOf(j.path("lrc.lyric"));
    if (lrc.empty()) return nullptr;
    std::wstring trText = strOf(j.path("tlyric.lyric"));
    auto lines = parseLrc(lrc, title, artist);
    if (lines.empty()) return nullptr;
    auto trans = parseLrc(trText, L"", L"");
    return buildLyrics(lines, trans);
}

// LRCLIB：按歌名+歌手（或关键字）搜索，取 syncedLyrics
std::shared_ptr<LyricsData> sourceLrclib(const std::wstring& title, const std::wstring& artist, double dur, bool& netErr) {
    auto vs = variants(title, artist);
    if (vs.size() > 4) vs.resize(4);
    const wchar_t* hdr = L"Referer: https://lrclib.net/\r\nX-User-Agent: Wisland (https://github.com/AsamiAkito/wisland)\r\n";
    for (auto& v : vs) {
        if (v.first.empty()) continue;
        std::vector<std::wstring> qs;
        if (!v.second.empty()) {
            qs.push_back(L"track_name=" + toWide(urlEnc(v.first)) + L"&artist_name=" + toWide(urlEnc(v.second)));
            qs.push_back(L"q=" + toWide(urlEnc(v.first + L" " + v.second)));
        } else {
            qs.push_back(L"q=" + toWide(urlEnc(v.first)));
        }
        for (auto& params : qs) {
            std::wstring url = std::wstring(kLrclibSearch) + L"?" + params;
            std::string body;
            if (!httpGet(url, hdr, body)) {
                netErr = true;
                continue;
            }
            js::Value j = js::Value::parse(body);
            std::vector<const js::Value*> recs;
            if (j.type == js::Value::Type::Arr) {
                for (auto& x : j.arr) recs.push_back(&x);
            } else if (j.type == js::Value::Type::Obj) {
                recs.push_back(&j);
            }
            bool hasBest = false;
            Score bestSc;
            std::shared_ptr<LyricsData> bestData;
            for (size_t i = 0; i < recs.size(); ++i) {
                const js::Value& r = *recs[i];
                if (r.type != js::Value::Type::Obj) continue;
                std::wstring ct = strOf(r.find("trackName"));
                std::wstring ca = strOf(r.find("artistName"));
                double cd = numOf(r.find("duration"));
                bool ok = false;
                Score sc = scoreOf(v.first, v.second, ct, ca, dur, cd, ok);
                if (!ok) continue;
                std::wstring synced = strOf(r.find("syncedLyrics"));
                if (synced.empty()) continue;
                auto lines = parseLrc(synced, ct, ca);
                if (lines.empty()) continue;
                if (!hasBest || scoreLess(sc, bestSc)) {
                    hasBest = true;
                    bestSc = sc;
                    bestData = buildLyrics(lines, {});
                }
            }
            if (bestData) return bestData;
        }
    }
    return nullptr;
}

bool hasAnyTrans(const LyricsData& d) {
    for (const auto& t : d.trans)
        if (!t.empty()) return true;
    return false;
}

// QQ 音乐的歌词接口通常不带翻译；若主歌词没有任何翻译，用网易云搜索结果按 0.1s 时间戳补齐翻译。
// 保留原来的主歌词行（不改变「仅原文」内容），只填充翻译，供「原文 + 翻译 / 仅翻译」使用。
std::shared_ptr<LyricsData> enrichTransFromNetease(std::shared_ptr<LyricsData> d, const std::wstring& title,
                                                   const std::wstring& artist, double dur) {
    if (!d || d->empty() || hasAnyTrans(*d)) return d;
    bool err = false;
    auto nd = sourceNetease(title, artist, dur, err);
    if (!nd || nd->empty() || !hasAnyTrans(*nd)) return d;
    std::unordered_map<long long, std::wstring> tmap;
    for (size_t i = 0; i < nd->times.size() && i < nd->trans.size(); ++i) {
        if (!nd->trans[i].empty()) tmap[(long long)std::llrint(nd->times[i] * 10.0)] = nd->trans[i];
    }
    if (d->trans.size() < d->times.size()) d->trans.resize(d->times.size());
    int hits = 0;
    for (size_t i = 0; i < d->times.size(); ++i) {
        if (!d->trans[i].empty()) continue;
        auto it = tmap.find((long long)std::llrint(d->times[i] * 10.0));
        if (it != tmap.end()) {
            d->trans[i] = it->second;
            ++hits;
        }
    }
    (void)hits;
    // 两个版本时间轴基本一致：保留主歌词只补翻译；版本/时间轴差异大（如 QQ 精简版）：
    // 直接用歌词与翻译自洽的网易云版本，避免翻译错行或大面积缺失
    int dTr = 0, ndTr = 0;
    for (const auto& t : d->trans) if (!t.empty()) ++dTr;
    for (const auto& t : nd->trans) if (!t.empty()) ++ndTr;
    if (dTr >= 5 && dTr * 4 >= ndTr * 3) return d;
    return nd;
}

}  // namespace

int LyricsData::at(double pos, std::wstring& line, std::wstring& tr) const {
    line.clear();
    tr.clear();
    if (times.empty()) return -1;
    double p = pos;
    auto it = std::upper_bound(times.begin(), times.end(), p);
    int i = (int)(it - times.begin()) - 1;
    if (i < 0) return -1;
    line = lines[(size_t)i];
    tr = (size_t)i < trans.size() ? trans[(size_t)i] : L"";
    return i;
}

LyricsService::~LyricsService() { shutdown(); }

bool LyricsService::ensureWorkers() {
    std::lock_guard<std::mutex> lk(poolMx_);
    if (stopped_) return false;
    while (workers_.size() < kWorkerCount) {
        workers_.emplace_back([this] { workerLoop(); });
    }
    return true;
}

void LyricsService::workerLoop() {
    auto sh = sh_;
    gLyricsCancel = &sh->stop;
    for (;;) {
        Work w;
        {
            std::unique_lock<std::mutex> lk(sh->mx);
            sh->cv.wait(lk, [&] { return sh->stop.load() || !sh->queue.empty(); });
            if (sh->stop.load()) break;
            w = std::move(sh->queue.front());
            sh->queue.pop_front();
        }
        fetchAndStore(sh, w);
    }
    gLyricsCancel = nullptr;
}

std::shared_ptr<LyricsData> LyricsService::get(const std::wstring& title, const std::wstring& artist,
                                               const std::wstring& album, double dur,
                                               const std::wstring& songId) {
    if (title.empty() && songId.empty()) return nullptr;
    if (!ensureWorkers()) return nullptr;  // 服务已停止：不再接受新请求
    long long dsec = (long long)std::llrint(dur);
    // 对齐原版 LyricsService.key：有网易云 song_id 时按 id 缓存，否则按 歌名/歌手/专辑/时长
    std::wstring key = !songId.empty()
                           ? (L"id:" + songId)
                           : (L"q:" + title + L"\x1f" + artist + L"\x1f" + album + L"\x1f" + std::to_wstring(dsec));
    Work work;
    auto sh = sh_;
    {
        std::lock_guard<std::mutex> lk(sh->mx);
        if (sh->stop.load()) return nullptr;
        Entry& e = sh->map[key];
        if (e.state == Done) return e.data;
        if (e.state == Pending) return nullptr;
        ULONGLONG now = GetTickCount64();
        if (e.tries >= 3) {
            e.state = Done;
            return nullptr;
        }
        if (e.retryAt && now < e.retryAt) return nullptr;
        // 有界队列：满时保持 Idle，不创建新线程、不丢状态，下一次轮询会再试
        if (sh->queue.size() >= Shared::kMaxQueue) return nullptr;
        e.state = Pending;
        work = {key, title, artist, album, songId, dur};
        sh->queue.push_back(work);
    }
    sh->cv.notify_one();
    return nullptr;
}

void LyricsService::clear() {
    std::lock_guard<std::mutex> lk(sh_->mx);
    sh_->map.clear();
    sh_->fresh = true;
}

void LyricsService::beginShutdown() {
    {
        std::lock_guard<std::mutex> plk(poolMx_);
        if (stopBegun_) return;
        stopBegun_ = true;
        stopped_ = true;
        for (auto& t : workers_) joining_.push_back(std::move(t));
        workers_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(sh_->mx);
        sh_->stop.store(true);
        // 丢弃未开始的排队任务，并把对应条目恢复 Idle，避免永久 Pending
        for (const auto& w : sh_->queue) {
            auto it = sh_->map.find(w.key);
            if (it != sh_->map.end() && it->second.state == Pending) it->second.state = Idle;
        }
        sh_->queue.clear();
    }
    sh_->cv.notify_all();
}

void LyricsService::shutdown() {
    beginShutdown();
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> plk(poolMx_);
        toJoin.swap(joining_);
    }
    for (auto& t : toJoin)
        if (t.joinable()) t.join();
}

void LyricsService::fetchAndStore(std::shared_ptr<Shared> sh, Work w) {
    auto cancelled = [&] { return sh->stop.load(); };
    auto markCancelled = [&] {
        std::lock_guard<std::mutex> lk(sh->mx);
        auto it = sh->map.find(w.key);
        if (it != sh->map.end() && it->second.state == Pending) it->second.state = Idle;
    };
    FetchResult res;
    res.netErr = false;
    bool err0 = false, err1 = false, err2 = false, err3 = false;
    // 对齐原版 _fetch：有网易云 song_id 时先用 id 直接取词（自带翻译），失败再按多源搜索
    bool usedNeteaseSearch = false;
    if (!w.songId.empty() && !cancelled()) res.data = sourceNeteaseById(w.songId, w.title, w.artist, err0);
    if (cancelled()) {
        markCancelled();
        return;
    }
    if (!res.data) res.data = sourceQQ(w.title, w.artist, w.dur, err1);
    if (cancelled()) {
        markCancelled();
        return;
    }
    if (!res.data) {
        res.data = sourceNetease(w.title, w.artist, w.dur, err2);
        usedNeteaseSearch = true;
    }
    if (cancelled()) {
        markCancelled();
        return;
    }
    if (!res.data) res.data = sourceLrclib(w.title, w.artist, w.dur, err3);
    if (cancelled()) {
        markCancelled();
        return;
    }
    // QQ 来源未带翻译时，向网易云补齐翻译（不改主歌词）；已有翻译或已查过网易云则跳过
    if (res.data && !hasAnyTrans(*res.data) && !usedNeteaseSearch)
        res.data = enrichTransFromNetease(res.data, w.title, w.artist, w.dur);
    if (cancelled()) {
        markCancelled();
        return;
    }
    bool anyErr = err0 || err1 || err2 || err3;
    // 三个来源都失败且没有网络错误才算“确认无歌词”
    if (!res.data && anyErr) res.netErr = true;
    {
        std::lock_guard<std::mutex> lk(sh->mx);
        auto it = sh->map.find(w.key);
        if (it != sh->map.end()) {
            Entry& e = it->second;
            if (res.data || !res.netErr) {
                e.state = Done;
                e.data = res.data;
                e.tries = 0;
                e.retryAt = 0;
            } else {
                e.tries += 1;
                if (e.tries >= 3) {
                    e.state = Done;
                    e.data = nullptr;
                } else {
                    e.state = Idle;
                    e.retryAt = GetTickCount64() + 15000ULL * (ULONGLONG)e.tries;
                }
            }
        }
        // 对齐原版缓存上限 200 条：仅淘汰已完成的旧条目，不动当前曲目与抓取中的条目
        if (sh->map.size() > 200) {
            for (auto it = sh->map.begin(); it != sh->map.end() && sh->map.size() > 200;) {
                if (it->first != w.key && it->second.state == Done) it = sh->map.erase(it);
                else ++it;
            }
        }
    }
    sh->fresh = true;
}