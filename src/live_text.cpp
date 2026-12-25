#include "live_text.h"

#include <winsock2.h>
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <map>
#include <set>
#include <sstream>

namespace live_text {
namespace {

const std::wstring STRONG = L"。！？!?‼…";
const std::wstring CLOSERS = L"」』）)】》”’\"'";
const std::wstring SECOND = L"、，,；;：:";
const std::wstring OPENERS = L"「『（(【《“‘";
const std::wstring NO_LINE_START = L"，。、！？,.!?;:；：…）)」』】》”’";
const std::wstring SMALL_KANA = L"ゃゅょっぁぃぅぇぉャュョッァィゥェォ";
const std::wstring ATTACH = L"はがをにへとものでやかねよなわぞぜし";
const std::wstring ZH_NO_END =
    L"的地得着了过一不没很太更最都也就才还再又把我你他她它这那哪谁什么吗呢吧啊呀嘛哦嗯"
    L"而但却则所之其并和跟与及或被给对向从到于";

bool hasW(const std::wstring& set, wchar_t c) { return set.find(c) != std::wstring::npos; }
bool isKana(wchar_t c) { return c >= 0x3040 && c <= 0x30ff; }
// 可能仍接在同一个词/短语后面的字符：假名、汉字、ASCII 字母数字。
// 例如「見た映画」「少ない人数」「会いたい人」不能在后接汉字时当成句末切开。
bool isWordContinuation(wchar_t c) {
    if (isKana(c)) return true;
    if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF)) return true;
    if (c >= 128) return false;
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9');
}
bool isAsciiWord(wchar_t c) {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
           c == L'_' || c == L'-' || c == L'\'' || c == 0x2019;
}
WORD ucType(wchar_t c) {
    WORD t = 0;
    GetStringTypeW(CT_CTYPE1, &c, 1, &t);
    return t;
}
bool pyIsSpace(wchar_t c) {
    if ((unsigned)c < 128) return c == L' ' || (c >= L'\t' && c <= L'\r') || (c >= 0x1C && c <= 0x1F);
    return (ucType(c) & C1_SPACE) != 0;
}
bool pyIsAlnum(wchar_t c) {
    if ((unsigned)c < 128)
        return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9');
    return (ucType(c) & (C1_ALPHA | C1_DIGIT)) != 0;
}
bool pyIsAlpha(wchar_t c) {
    if ((unsigned)c < 128) return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
    return (ucType(c) & C1_ALPHA) != 0;
}
bool pyIsUpper(wchar_t c) {
    if ((unsigned)c < 128) return c >= L'A' && c <= L'Z';
    return (ucType(c) & C1_UPPER) != 0;
}
bool pyIsDigit(wchar_t c) {
    if ((unsigned)c < 128) return c >= L'0' && c <= L'9';
    return (ucType(c) & C1_DIGIT) != 0;
}
wchar_t pyLower(wchar_t c) {
    if ((unsigned)c < 128) return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + 32) : c;
    wchar_t out = c;
    CharLowerBuffW(&out, 1);
    return out;
}

std::wstring trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && pyIsSpace(s[a])) ++a;
    while (b > a && pyIsSpace(s[b - 1])) --b;
    return s.substr(a, b - a);
}
std::wstring rtrim(const std::wstring& s) {
    size_t b = s.size();
    while (b > 0 && pyIsSpace(s[b - 1])) --b;
    return s.substr(0, b);
}
std::wstring ltrim(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && pyIsSpace(s[a])) ++a;
    return s.substr(a);
}
std::wstring lowerAscii(std::wstring s) {
    for (auto& c : s) c = pyLower(c);
    return s;
}
bool endsWith(const std::wstring& s, const std::wstring& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
bool startsWithAt(const std::wstring& s, size_t i, const std::wstring& w) {
    return i + w.size() <= s.size() && s.compare(i, w.size(), w) == 0;
}

const std::vector<std::wstring> ABBREV_WORDS = {
    L"mr", L"mrs", L"ms", L"dr", L"prof", L"sr", L"jr", L"st", L"vs", L"etc", L"fig", L"no",
    L"vol", L"dept", L"e.g", L"i.e", L"u.s", L"u.k", L"a.m", L"p.m", L"jan", L"feb", L"mar",
    L"apr", L"jun", L"jul", L"aug", L"sep", L"sept", L"oct", L"nov", L"dec", L"mon", L"tue",
    L"wed", L"thu", L"fri", L"sat", L"sun"};

bool inList(const std::vector<std::wstring>& v, const std::wstring& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

bool isAbbrevPeriod(const std::wstring& s, int i) {
    if (i <= 0 || s[i] != L'.') return false;
    int j = i;
    while (j > 0 && (pyIsAlpha(s[j - 1]) || s[j - 1] == L'.')) --j;
    std::wstring tok = lowerAscii(s.substr(j, i - j));
    if (tok.empty()) return false;
    if (inList(ABBREV_WORDS, tok)) return true;
    if (tok.size() == 1 && pyIsUpper(s[j])) return true;
    if (tok.find(L'.') != std::wstring::npos && tok.size() <= 5) return true;
    return false;
}

std::vector<std::wstring> splitStrong(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring buf;
    int n = (int)s.size(), i = 0;
    while (i < n) {
        wchar_t ch = s[i];
        buf.push_back(ch);
        bool isEnd = hasW(STRONG, ch);
        if (ch == L'.' && !(0 < i && i < n - 1 && pyIsDigit(s[i - 1]) && pyIsDigit(s[i + 1]))) {
            if ((i == n - 1 || s[i + 1] == L' ' || hasW(OPENERS, s[i + 1])) &&
                !isAbbrevPeriod(s, i))
                isEnd = true;
        }
        if (isEnd) {
            int j = i + 1;
            while (j < n && (hasW(STRONG, s[j]) || hasW(CLOSERS, s[j]))) buf.push_back(s[j++]);
            out.push_back(trim(buf));
            buf.clear();
            i = j;
            continue;
        }
        ++i;
    }
    std::wstring tail = trim(buf);
    if (!tail.empty()) out.push_back(tail);
    std::vector<std::wstring> r;
    for (auto& p : out)
        if (!p.empty()) r.push_back(p);
    return r;
}

const std::vector<std::wstring> JA_SUFFIXES = {
    L"けれども", L"けれど", L"けど", L"から", L"ので", L"のに", L"なら", L"たら", L"れば",
    L"ても", L"でも", L"ながら", L"つつ", L"ちゃって", L"じゃって", L"って",
    L"ませんか", L"ましたか", L"でしょうか", L"ましょう", L"でしょう", L"ですか", L"ますか",
    L"でした", L"ました", L"ません", L"でして", L"まして", L"だろう", L"だった", L"かった",
    L"じゃない", L"ではない", L"です", L"ます",
    L"なかった", L"ない", L"たい", L"かしら", L"かな", L"もん"};

const std::vector<std::wstring> ZH_CONJ_BEFORE = {
    L"但是", L"不过", L"可是", L"所以", L"因为", L"然后", L"而且", L"并且", L"结果", L"于是",
    L"如果", L"要是", L"虽然", L"只是", L"其实", L"就是", L"还有", L"那么", L"没想到",
    L"只不过", L"总之", L"反正", L"因此", L"另外", L"同时", L"否则", L"不然",
    L"最后", L"首先", L"其次", L"接着", L"接下来", L"之后", L"再来", L"再说", L"事实上",
    L"实际上", L"换句话说", L"也就是说", L"另一方面", L"与此同时"};

const std::vector<std::wstring> JA_DISCOURSE_BEFORE = {
    L"しかしながら", L"それから", L"それでも", L"それでは", L"それじゃ", L"それなら", L"それに",
    L"それで", L"そして", L"だから", L"ですから", L"しかし", L"ところが", L"ところで",
    L"次に", L"つぎに", L"最後に", L"さいごに", L"はじめに", L"初めに", L"まず", L"じゃあ",
    // 注意：单独「でも / では / あと / ただ / なお」既可能作句首连接词，也常接在句中
    // （「少ない人数でも」「ここでは」「あとで」「ただいま」），不能见到就切，否则会产生莫名其妙的断句。
    L"つまり", L"要するに", L"たとえば", L"例えば",
    L"実は", L"本当は", L"一方", L"そのあと", L"その後", L"このあと", L"この後", L"すると",
    L"だったら", L"ならば"};

const std::vector<std::wstring> JA_SENT_FINAL_SUFFIXES = {
    L"ませんか", L"ましたか", L"でしょうか", L"ましょう", L"でしょう", L"ですか", L"ますか",
    L"でした", L"ました", L"ません", L"でして", L"まして", L"だろう", L"だった", L"かった",
    L"じゃない", L"ではない", L"です", L"ます", L"なかった", L"ない", L"たい", L"かしら", L"かな",
    L"もん", L"ね", L"よ", L"な", L"わ", L"ぞ", L"ぜ", L"さ", L"だ", L"た"};

const std::vector<std::wstring> JA_INCOMPLETE_SUFFIXES = {
    L"けれども", L"けれど", L"けど", L"から", L"ので", L"のに", L"ながら", L"つつ", L"ちゃって",
    L"じゃって", L"ても", L"でも", L"って", L"たら", L"れば", L"なら", L"たり", L"より",
    L"て", L"で", L"が", L"し", L"ば", L"を", L"に", L"は", L"へ", L"と", L"や", L"も"};

const std::vector<std::wstring> ZH_INCOMPLETE_SUFFIXES = {
    L"以及", L"或者", L"并且", L"而且", L"然后", L"但是", L"不过", L"可是", L"所以", L"因为",
    L"如果", L"虽然", L"要是", L"还有", L"那么", L"把", L"被", L"在", L"对", L"向", L"从", L"到",
    L"给", L"让", L"使", L"的", L"地", L"得", L"和", L"跟", L"与", L"及", L"而", L"却", L"或"};

const std::vector<std::wstring> EN_TRAILING_INCOMPLETE = {
    L"and", L"or", L"but", L"because", L"so", L"if", L"when", L"while", L"that", L"which", L"who",
    L"the", L"a", L"an", L"of", L"to", L"in", L"on", L"at", L"for", L"with", L"as", L"than", L"then",
    L"is", L"are", L"was", L"were", L"will", L"would", L"can", L"could", L"should", L"have", L"has",
    L"had", L"do", L"does", L"did", L"not", L"my", L"your", L"his", L"her", L"our", L"their"};

std::vector<std::wstring> sortedByLenDesc(std::vector<std::wstring> v) {
    std::stable_sort(v.begin(), v.end(),
                     [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    return v;
}

std::vector<int> jaCandidates(const std::wstring& s) {
    int n = (int)s.size();
    std::set<int> cands;
    for (int i = 0; i < n; ++i) {
        int cut = i + 1;
        if (cut >= n) continue;
        wchar_t ch = s[i];
        if (hasW(SECOND, ch) || hasW(STRONG, ch)) {
            cands.insert(cut);
            continue;
        }
        for (const auto& suf : JA_SUFFIXES) {
            int ln = (int)suf.size();
            if (i + 1 >= ln && s.compare(i + 1 - ln, ln, suf) == 0) {
                wchar_t nxt = s[cut];
                if (hasW(NO_LINE_START, nxt) || hasW(SMALL_KANA, nxt)) break;
                if (hasW(ATTACH, nxt)) break;
                if (cut >= 3 && !(suf == std::wstring(L"て") && nxt == L'も')) cands.insert(cut);
                break;
            }
        }
    }
    for (int i = 0; i < n; ++i) {
        int cut = i + 1;
        wchar_t ch = s[i];
        if ((ch == L'て' || ch == L'で') && 3 <= cut && cut < n && 0 < i && isKana(s[i - 1])) {
            wchar_t nxt = s[cut];
            if (!hasW(NO_LINE_START, nxt) && !hasW(SMALL_KANA, nxt) && !hasW(ATTACH, nxt) &&
                nxt != L'す' && nxt != L'し' && !(ch == L'て' && nxt == L'も'))
                cands.insert(cut);
        }
    }
    return std::vector<int>(cands.begin(), cands.end());
}

std::vector<int> zhCandidates(const std::wstring& s) {
    int n = (int)s.size();
    std::set<int> cands;
    for (int i = 0; i < n; ++i) {
        int cut = i + 1;
        if (cut >= n) continue;
        wchar_t ch = s[i];
        if (hasW(SECOND, ch) || hasW(STRONG, ch)) {
            cands.insert(cut);
            continue;
        }
        for (const auto& w : ZH_CONJ_BEFORE) {
            if (startsWithAt(s, cut, w)) {
                if (cut >= 2) cands.insert(cut);
                break;
            }
        }
    }
    return std::vector<int>(cands.begin(), cands.end());
}

std::wstring coreText(const std::wstring& s) {
    std::wstring core = rtrim(s);
    while (!core.empty() && hasW(CLOSERS, core.back())) core = rtrim(core.substr(0, core.size() - 1));
    return core;
}

bool mostlyAscii(const std::wstring& s) {
    int letters = 0, asciiN = 0;
    for (wchar_t c : s) {
        if (pyIsSpace(c)) continue;
        ++letters;
        if (c < 128 && (pyIsAlpha(c) || std::wstring(L"'.,!?;:-").find(c) != std::wstring::npos)) ++asciiN;
    }
    return letters > 0 && (double)asciiN / letters > 0.6;
}

std::vector<int> discourseCuts(const std::wstring& s, const std::wstring& lang) {
    std::vector<std::wstring> words;
    if (lang == L"ja")
        words = JA_DISCOURSE_BEFORE;
    else if (mostlyAscii(s))
        words = {L"however", L"therefore", L"meanwhile", L"otherwise", L"moreover", L"furthermore",
                 L"besides", L"instead", L"anyway", L"finally", L"first", L"then", L"but", L"and",
                 L"so", L"because"};
    else
        words = ZH_CONJ_BEFORE;
    words = sortedByLenDesc(words);
    int n = (int)s.size();
    std::vector<int> cuts;
    int i = 0;
    while (i < n) {
        const std::wstring* hit = nullptr;
        for (const auto& w : words) {
            if (startsWithAt(s, i, w)) {
                bool ascii = true;
                for (wchar_t c : w)
                    if (c >= 128) ascii = false;
                if (ascii) {
                    bool beforeOk = (i == 0 || !pyIsAlnum(s[i - 1]));
                    int after = i + (int)w.size();
                    bool afterOk = (after >= n || !pyIsAlnum(s[after]));
                    if (!(beforeOk && afterOk)) continue;
                }
                hit = &w;
                break;
            }
        }
        if (hit) {
            int end = i + (int)hit->size();
            if (i > 0 && !hasW(OPENERS, s[i - 1])) cuts.push_back(i);
            i = end;
        } else {
            ++i;
        }
    }
    return cuts;
}

std::vector<int> sentenceFinalCuts(const std::wstring& s, const std::wstring& lang) {
    std::vector<int> cuts;
    if (lang != L"ja") return cuts;
    int n = (int)s.size();
    for (int i = 3; i < n - 1; ++i) {
        int cut = i + 1;
        wchar_t nxt = s[cut];
        // 后面紧跟假名/汉字/字母数字时，仍可能是同一个词或修饰关系（如「終えていないのに」「確認したい」「見た映画」），
        // 不能仅凭一个句尾词形就切开，否则会出现“昨日見た / 映画は…”这种从词中间断开的碎片。
        if (isWordContinuation(nxt)) continue;
        if (hasW(NO_LINE_START, nxt) || hasW(SMALL_KANA, nxt) || hasW(ATTACH, nxt)) continue;
        for (const auto& suf : JA_SENT_FINAL_SUFFIXES) {
            int ln = (int)suf.size();
            if (i + 1 >= ln && s.compare(i + 1 - ln, ln, suf) == 0) {
                if (ln == 1 && cut < 5) break;
                cuts.push_back(cut);
                break;
            }
        }
    }
    return cuts;
}

std::vector<std::wstring> splitPieceSemantic(const std::wstring& piece, const std::wstring& lang) {
    int n = (int)piece.size();
    if (n <= 1) return trim(piece).empty() ? std::vector<std::wstring>{} : std::vector<std::wstring>{piece};
    std::set<int> cs;
    for (int x : discourseCuts(piece, lang)) cs.insert(x);
    if (lang == L"ja")
        for (int x : sentenceFinalCuts(piece, lang)) cs.insert(x);
    std::vector<int> valid;
    int last = 0;
    int minLeft = lang == L"ja" ? 4 : 3;
    for (int cut : cs) {
        if (cut <= last || cut >= n) continue;
        std::wstring left = trim(piece.substr(last, cut - last));
        std::wstring right = trim(piece.substr(cut));
        if ((int)left.size() < minLeft || (int)right.size() < 2) continue;
        if (mostlyAscii(piece) && lang != L"ja") {
            if ((int)left.size() < 4 || (int)right.size() < 4) continue;
        }
        if (cut < n && isAsciiWord(piece[cut - 1]) && isAsciiWord(piece[cut])) continue;
        if (hasW(NO_LINE_START, piece[cut]) || hasW(OPENERS, piece[cut - 1])) continue;
        valid.push_back(cut);
        last = cut;
    }
    std::vector<std::wstring> out;
    int start = 0;
    for (int cut : valid) {
        std::wstring seg = trim(piece.substr(start, cut - start));
        if (!seg.empty()) out.push_back(seg);
        start = cut;
    }
    std::wstring tail = trim(piece.substr(start));
    if (!tail.empty()) out.push_back(tail);
    if (out.empty()) out.push_back(trim(piece));
    return out;
}

int safeCharCut(const std::wstring& s, int maxChars) {
    int n = (int)s.size();
    int k = (std::min)(maxChars, n - 1);
    if (k <= 0) return 0;
    while (k > 1 && isAsciiWord(s[k - 1]) && isAsciiWord(s[k])) --k;
    while (k > 1 && hasW(ZH_NO_END, s[k - 1])) --k;
    while (k < n - 1 && hasW(NO_LINE_START, s[k])) ++k;
    while (k > 1 && hasW(OPENERS, s[k - 1])) --k;
    return (std::max)(1, (std::min)(k, n - 1));
}

int clauseMax(const std::wstring& lang) { return lang == L"ja" ? 26 : 24; }

std::vector<std::wstring> splitByCandidates(const std::wstring& s, const std::vector<int>& cands,
                                            int maxLen) {
    int n = (int)s.size();
    if (cands.empty() || n <= maxLen) return {s};
    std::vector<int> pts = {0};
    for (int c : cands)
        if (c > 0 && c < n) pts.push_back(c);
    pts.push_back(n);
    int m = (int)pts.size();
    const double INF = 1e100;
    std::vector<double> best(m, INF);
    std::vector<int> prev(m, -1);
    best[0] = 0.0;
    for (int j = 1; j < m; ++j) {
        for (int i = 0; i < j; ++i) {
            int d = pts[j] - pts[i];
            if (d == 0) continue;
            double c = best[i] + (d > maxLen ? (double)d * d * 4.0 + 1e6 : (double)d * d);
            if (c < best[j]) { best[j] = c; prev[j] = i; }
        }
    }
    std::vector<int> cuts = {n};
    int k = m - 1;
    while (k > 0) {
        k = prev[k];
        if (k < 0) { cuts = {n}; break; }
        cuts.push_back(pts[k]);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    std::vector<std::wstring> pieces;
    int last = 0;
    for (int c : cuts) {
        if (c > last) {
            std::wstring piece = trim(s.substr(last, c - last));
            if (!piece.empty()) pieces.push_back(piece);
            last = c;
        }
    }
    if (pieces.empty()) pieces.push_back(s);
    return pieces;
}

std::vector<std::wstring> hardChars(const std::wstring& input, int maxLen) {
    std::wstring s = trim(input);
    if ((int)s.size() <= maxLen) return s.empty() ? std::vector<std::wstring>{} : std::vector<std::wstring>{s};
    std::vector<std::wstring> out;
    std::wstring rest = s;
    while ((int)rest.size() > maxLen) {
        int target = (int)rest.size() > maxLen * 2 ? maxLen : ((int)rest.size() + 1) / 2 + 2;
        int k = (std::min)(maxLen, (std::max)(1, target));
        int kk = k;
        while (kk > 1 && isAsciiWord(rest[kk - 1]) && isAsciiWord(rest[kk])) --kk;
        if (kk <= 1) kk = k;
        while (kk > 1 && hasW(ZH_NO_END, rest[kk - 1])) --kk;
        while (kk < (int)rest.size() - 1 && hasW(NO_LINE_START, rest[kk])) ++kk;
        while (kk > 1 && hasW(OPENERS, rest[kk - 1])) --kk;
        out.push_back(trim(rest.substr(0, kk)));
        rest = ltrim(rest.substr(kk));
    }
    if (!rest.empty()) out.push_back(rest);
    std::vector<std::wstring> r;
    for (auto& p : out)
        if (!p.empty()) r.push_back(p);
    return r;
}

std::vector<std::wstring> cutAt(const std::wstring& s, const std::vector<int>& cands) {
    std::vector<int> pts = {0};
    for (int c : cands)
        if (c > 0 && c < (int)s.size()) pts.push_back(c);
    pts.push_back((int)s.size());
    std::vector<std::wstring> pieces;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        std::wstring piece = trim(s.substr(pts[i], pts[i + 1] - pts[i]));
        if (!piece.empty()) pieces.push_back(piece);
    }
    if (pieces.empty()) pieces.push_back(s);
    return pieces;
}

std::vector<std::wstring> hardSplitWidth(
    const std::wstring& input, const std::function<float(const std::wstring&)>& measure, float maxWidth) {
    std::wstring s = trim(input);
    if (measure(s) <= maxWidth) return s.empty() ? std::vector<std::wstring>{} : std::vector<std::wstring>{s};
    std::vector<std::wstring> out;
    std::wstring rest = s;
    while (!rest.empty() && measure(rest) > maxWidth) {
        int lo = 1, hi = (int)rest.size();
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            if (measure(rest.substr(0, mid)) <= maxWidth) lo = mid; else hi = mid - 1;
        }
        int k = (std::max)(1, lo);
        if (measure(rest) <= 2 * maxWidth && rest.size() >= 4) {
            int half = (int)rest.size() / 2;
            int bestK = k;
            float bestDiff = 1e30f;
            for (int cand = (std::max)(1, half - 4); cand <= (std::min)((int)rest.size() - 1, k); ++cand) {
                float lw = measure(rest.substr(0, cand)), rw = measure(rest.substr(cand));
                if (lw <= maxWidth && rw <= maxWidth) {
                    float d = std::fabs(lw - rw);
                    if (d < bestDiff) { bestDiff = d; bestK = cand; }
                }
            }
            k = bestK;
        }
        int kk = k;
        while (kk > 1 && isAsciiWord(rest[kk - 1]) && isAsciiWord(rest[kk])) --kk;
        if (kk <= 1) kk = k;
        while (kk > 1 && hasW(ZH_NO_END, rest[kk - 1])) --kk;
        if (kk <= 1) kk = (std::max)(1, k);
        while (kk < (int)rest.size() - 1 && hasW(NO_LINE_START, rest[kk]) &&
               measure(rest.substr(0, kk + 1)) <= maxWidth * 1.08f)
            ++kk;
        while (kk > 1 && hasW(OPENERS, rest[kk - 1])) --kk;
        if (kk <= 0) kk = k;
        out.push_back(trim(rest.substr(0, kk)));
        rest = ltrim(rest.substr(kk));
    }
    if (!trim(rest).empty()) out.push_back(trim(rest));
    std::vector<std::wstring> r;
    for (auto& p : out)
        if (!p.empty()) r.push_back(p);
    return r;
}

std::vector<std::vector<std::wstring>> packDp(
    const std::vector<std::wstring>& parts, const std::function<float(const std::wstring&)>& measure,
    float maxWidth) {
    int n = (int)parts.size();
    if (n == 0) return {};
    std::vector<float> widths(n);
    for (int i = 0; i < n; ++i) widths[i] = measure(parts[i]);
    struct Cost { int lines; double sq; };
    const Cost INF = {1000000000, 1e300};
    std::vector<Cost> best(n + 1, INF);
    std::vector<int> prev(n + 1, 0);
    best[0] = {0, 0.0};
    auto lessC = [](const Cost& a, const Cost& b) {
        return a.lines != b.lines ? a.lines < b.lines : a.sq < b.sq;
    };
    for (int j = 1; j <= n; ++j) {
        float w = 0;
        for (int i = j - 1; i >= 0; --i) {
            w += widths[i];
            if (w > maxWidth && j - i > 1) break;
            Cost c{best[i].lines + 1, best[i].sq + (double)w * w};
            if (lessC(c, best[j])) { best[j] = c; prev[j] = i; }
        }
    }
    if (best[n].lines == INF.lines) {
        std::vector<std::vector<std::wstring>> g;
        for (auto& p : parts) g.push_back({p});
        return g;
    }
    std::vector<std::vector<std::wstring>> groups;
    int j = n;
    while (j > 0) {
        int i = prev[j];
        groups.push_back(std::vector<std::wstring>(parts.begin() + i, parts.begin() + j));
        j = i;
    }
    std::reverse(groups.begin(), groups.end());
    return groups;
}

std::vector<std::wstring> wrapSentence(const std::wstring& input, const std::wstring& lang,
                                       const std::function<float(const std::wstring&)>& measure,
                                       float maxWidth) {
    std::wstring sent = trim(input);
    if (sent.empty()) return {};
    if (measure(sent) <= maxWidth) return {sent};
    std::vector<int> cands = lang == L"ja" ? jaCandidates(sent) : zhCandidates(sent);
    std::vector<std::wstring> pieces = cutAt(sent, cands);
    std::vector<std::wstring> fitted;
    for (auto& p : pieces) {
        if (measure(p) <= maxWidth) fitted.push_back(p);
        else {
            auto h = hardSplitWidth(p, measure, maxWidth);
            fitted.insert(fitted.end(), h.begin(), h.end());
        }
    }
    auto groups = packDp(fitted, measure, maxWidth);
    std::vector<std::wstring> lines;
    for (auto& g : groups) {
        std::wstring ln;
        for (auto& p : g) ln += p;
        ln = trim(ln);
        if (!ln.empty()) lines.push_back(ln);
    }
    return lines;
}

std::vector<std::wstring> wrapNaive(const std::wstring& s,
                                    const std::function<float(const std::wstring&)>& measure,
                                    float maxWidth) {
    // re.findall(r"[A-Za-z0-9_\-'’]+|\s+|.", s)
    std::vector<std::wstring> units;
    for (size_t i = 0; i < s.size();) {
        size_t j = i;
        if (pyIsSpace(s[i])) {
            while (j < s.size() && pyIsSpace(s[j])) ++j;
        } else if (isAsciiWord(s[i])) {
            while (j < s.size() && isAsciiWord(s[j])) ++j;
        } else {
            ++j;
        }
        units.push_back(s.substr(i, j - i));
        i = j;
    }
    std::vector<std::wstring> lines;
    std::wstring cur;
    for (auto& u : units) {
        bool sp = true;
        for (wchar_t c : u) if (!pyIsSpace(c)) sp = false;
        if (sp) {
            if (!cur.empty()) cur += L" ";
            continue;
        }
        std::wstring trial = cur + u;
        if (!cur.empty() && measure(trial) > maxWidth) {
            lines.push_back(rtrim(cur));
            cur = u;
        } else {
            cur = trial;
        }
        while (cur.size() > 1 && measure(cur) > maxWidth) {
            int k = (int)cur.size();
            while (k > 1 && measure(cur.substr(0, k)) > maxWidth) --k;
            lines.push_back(cur.substr(0, k));
            cur = cur.substr(k);
        }
    }
    if (!trim(cur).empty()) lines.push_back(rtrim(cur));
    return lines;
}

}  // namespace

std::wstring normalize(const std::wstring& input) {
    std::wstring out;
    bool inSpace = false;
    for (wchar_t c : input) {
        if (pyIsSpace(c)) {
            if (!inSpace) out.push_back(L' ');
            inSpace = true;
        } else {
            out.push_back(c);
            inSpace = false;
        }
    }
    return trim(out);
}

std::wstring detectLang(const std::wstring& text) {
    for (wchar_t c : text)
        if (isKana(c)) return L"ja";
    return L"zh";
}

bool endsWithStrong(const std::wstring& input) {
    std::wstring s = trim(input);
    std::wstring core = coreText(s);
    if (core.empty()) return false;
    if (hasW(STRONG, core.back())) return true;
    if (core.back() == L'.') return !isAbbrevPeriod(core, (int)core.size() - 1);
    return false;
}

bool endsWithWeak(const std::wstring& input) {
    std::wstring core = coreText(input);
    return !core.empty() && hasW(SECOND, core.back());
}

bool sentenceComplete(const std::wstring& input, const std::wstring& langArg) {
    std::wstring s = trim(input);
    if (s.empty()) return false;
    std::wstring core = coreText(s);
    if (core.empty()) return false;
    if (endsWithStrong(s)) return true;
    if (std::wstring(L"，。、！？,.!?;:；：…").find(core.back()) != std::wstring::npos) return false;
    std::wstring lang = langArg.empty() ? detectLang(core) : langArg;
    if (lang == L"ja") {
        if (endsWith(core, L"の")) {
            if (!endsWith(core, L"なの") && core.size() >= 2 &&
                std::wstring(L"うくぐすつぬぶむる").find(core[core.size() - 2]) == std::wstring::npos)
                return false;
        }
        for (const auto& suf : JA_INCOMPLETE_SUFFIXES)
            if (endsWith(core, suf)) return false;
        return true;
    }
    if (mostlyAscii(core)) {
        // re.findall(r"[A-Za-z']+", core.lower())
        std::vector<std::wstring> words;
        std::wstring cur;
        for (wchar_t c : lowerAscii(core)) {
            if ((c >= L'a' && c <= L'z') || c == L'\'') cur.push_back(c);
            else if (!cur.empty()) { words.push_back(cur); cur.clear(); }
        }
        if (!cur.empty()) words.push_back(cur);
        if (!words.empty() && inList(EN_TRAILING_INCOMPLETE, words.back())) return false;
        return true;
    }
    for (const auto& suf : ZH_INCOMPLETE_SUFFIXES)
        if (endsWith(core, suf)) return false;
    return true;
}

std::pair<std::vector<std::wstring>, std::wstring> splitCompletePrefix(const std::wstring& text,
                                                                       const std::wstring& lang) {
    (void)lang;
    std::wstring s = normalize(text);
    if (s.empty()) return {{}, L""};
    auto pieces = splitStrong(s);
    std::vector<std::wstring> complete;
    std::wstring rem;
    for (size_t idx = 0; idx < pieces.size(); ++idx) {
        if (endsWithStrong(pieces[idx])) {
            complete.push_back(trim(pieces[idx]));
        } else {
            std::wstring j;
            for (size_t j2 = idx; j2 < pieces.size(); ++j2) {
                std::wstring x = trim(pieces[j2]);
                if (x.empty()) continue;
                if (!j.empty()) j += L" ";
                j += x;
            }
            rem = trim(j);
            break;
        }
    }
    return {complete, rem};
}

std::vector<std::wstring> semanticSplit(const std::wstring& text, const std::wstring& langArg,
                                        int maxSentenceChars) {
    std::wstring s = normalize(text);
    if (s.empty()) return {};
    std::wstring lang = langArg.empty() ? detectLang(s) : langArg;
    std::vector<std::wstring> out;
    for (const auto& piece : splitStrong(s)) {
        for (auto sub : splitPieceSemantic(piece, lang)) {
            sub = trim(sub);
            if (sub.empty()) continue;
            if (maxSentenceChars > 0 && (int)sub.size() > maxSentenceChars) {
                std::wstring rest = sub;
                while ((int)rest.size() > maxSentenceChars) {
                    auto pr = splitPrefixSemantic(rest, lang, maxSentenceChars);
                    if (pr.first.empty() || pr.second == rest) break;
                    out.push_back(pr.first);
                    rest = pr.second;
                }
                if (!rest.empty()) out.push_back(rest);
            } else {
                out.push_back(sub);
            }
        }
    }
    return out;
}

std::pair<std::wstring, std::wstring> splitPrefixSemantic(const std::wstring& text,
                                                          const std::wstring& langArg, int maxChars,
                                                          int minCharsArg) {
    std::wstring s = normalize(text);
    if (s.empty()) return {L"", L""};
    if ((int)s.size() <= maxChars) return {L"", s};
    std::wstring lang = langArg.empty() ? detectLang(s) : langArg;
    int n = (int)s.size();
    int minChars = minCharsArg < 0 ? (std::max)(4, maxChars / 3) : minCharsArg;
    minChars = (std::max)(2, (std::min)(minChars, maxChars - 1));
    std::map<int, int> cand;
    auto add = [&](int cut, int tier) {
        if (1 <= cut && cut < n) {
            auto it = cand.find(cut);
            cand[cut] = (it == cand.end()) ? tier : (std::max)(it->second, tier);
        }
    };
    for (int i = 0; i < n; ++i) {
        wchar_t ch = s[i];
        if (hasW(STRONG, ch)) {
            int cut = i + 1;
            while (cut < n && (hasW(STRONG, s[cut]) || hasW(CLOSERS, s[cut]))) ++cut;
            add(cut, 4);
        } else if (ch == L'.' && !(0 < i && i < n - 1 && pyIsDigit(s[i - 1]) && pyIsDigit(s[i + 1]))) {
            if ((i == n - 1 || s[i + 1] == L' ' || hasW(OPENERS, s[i + 1])) &&
                !isAbbrevPeriod(s, i))
                add(i + 1, 4);
        }
    }
    for (int cut : discourseCuts(s, lang)) add(cut, 3);
    if (lang == L"ja")
        for (int cut : sentenceFinalCuts(s, lang)) add(cut, 3);
    for (int i = 0; i < n; ++i)
        if (hasW(SECOND, s[i]) && i + 1 < n) add(i + 1, 2);
    auto clause = lang == L"ja" ? jaCandidates(s) : zhCandidates(s);
    for (int cut : clause) add(cut, 1);
    if (mostlyAscii(s)) {
        for (int i = 0; i < n; ++i)
            if (s[i] == L' ' && 0 < i && i < n - 1) add(i + 1, 1);
    }
    int upper = (std::max)(8, (int)(maxChars * 0.45f));
    struct Feas { int cut, tier, leftLen; };
    std::vector<Feas> feasible;
    for (auto& kv : cand) {
        int cut = kv.first, tier = kv.second;
        std::wstring left = trim(s.substr(0, cut));
        std::wstring right = trim(s.substr(cut));
        if (left.empty() || right.empty()) continue;
        if ((int)left.size() < minChars || (int)left.size() > maxChars) continue;
        if ((int)right.size() < 2 && !mostlyAscii(s)) continue;
        if (isAsciiWord(s[cut - 1]) && isAsciiWord(s[cut])) continue;
        if (hasW(NO_LINE_START, s[cut]) || hasW(OPENERS, s[cut - 1])) continue;
        feasible.push_back({cut, tier, (int)left.size()});
    }
    if (!feasible.empty()) {
        std::vector<Feas> prefer;
        for (auto& c : feasible)
            if (c.leftLen >= upper) prefer.push_back(c);
        auto& pool = prefer.empty() ? feasible : prefer;
        Feas best = pool[0];
        for (auto& c : pool) {
            if (c.tier > best.tier || (c.tier == best.tier && c.cut > best.cut)) best = c;
        }
        return {trim(s.substr(0, best.cut)), trim(s.substr(best.cut))};
    }
    int k = safeCharCut(s, maxChars);
    if (k <= 0) return {L"", s};
    return {trim(s.substr(0, k)), trim(s.substr(k))};
}

std::vector<std::wstring> clausePieces(const std::wstring& text, const std::wstring& langArg) {
    std::wstring s = normalize(text);
    if (s.empty()) return {};
    std::wstring lang = langArg.empty() ? detectLang(s) : langArg;
    int mx = clauseMax(lang);
    std::vector<std::wstring> out;
    for (const auto& sent : splitStrong(s)) {
        if ((int)sent.size() <= mx) { out.push_back(sent); continue; }
        auto cand = lang == L"ja" ? jaCandidates(sent) : zhCandidates(sent);
        auto parts = splitByCandidates(sent, cand, mx);
        out.insert(out.end(), parts.begin(), parts.end());
    }
    std::vector<std::wstring> res;
    for (auto& p : out) {
        auto h = hardChars(p, mx);
        res.insert(res.end(), h.begin(), h.end());
    }
    return res;
}

std::vector<std::wstring> splitSentences(const std::wstring& text, const std::wstring& langArg,
                                         int maxChars) {
    std::wstring s = normalize(text);
    if (s.empty()) return {};
    std::wstring lang = langArg.empty() ? detectLang(s) : langArg;
    auto sents = splitStrong(s);
    if (maxChars <= 0) return sents;
    std::vector<std::wstring> out;
    for (auto& sent : sents) {
        if ((int)sent.size() <= maxChars) { out.push_back(sent); continue; }
        auto cand = lang == L"ja" ? jaCandidates(sent) : zhCandidates(sent);
        auto parts = splitByCandidates(sent, cand, maxChars);
        out.insert(out.end(), parts.begin(), parts.end());
    }
    return out;
}

std::vector<std::wstring> wrapByWidth(const std::wstring& text, const std::wstring& langArg,
                                      const std::function<float(const std::wstring&)>& measure,
                                      float maxWidth, bool smart) {
    std::wstring s = normalize(text);
    if (s.empty()) return {};
    if (maxWidth <= 0) return {s};
    std::wstring lang = langArg.empty() ? detectLang(s) : langArg;
    if (!smart) return wrapNaive(s, measure, maxWidth);
    std::vector<std::wstring> lines;
    for (auto& sent : splitStrong(s)) {
        auto l = wrapSentence(sent, lang, measure, maxWidth);
        lines.insert(lines.end(), l.begin(), l.end());
    }
    std::vector<std::wstring> r;
    for (auto& ln : lines)
        if (!trim(ln).empty()) r.push_back(ln);
    return r;
}

std::wstring mergeOverlap(const std::wstring& aIn, const std::wstring& bIn) {
    std::wstring a = normalize(aIn), b = normalize(bIn);
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (b == a) return a;
    if (b.rfind(a, 0) == 0 && a.size() >= 2) return b;
    int maxk = (int)(std::min)(a.size(), b.size());
    for (int k = maxk; k > 1; --k) {
        if (a.compare(a.size() - k, k, b, 0, k) == 0) return a + b.substr(k);
    }
    if (endsWith(a, b)) return a;
    wchar_t ca = a.back(), cb = b.front();
    bool sep = ca < 128 && pyIsAlnum(ca) && cb < 128 && pyIsAlnum(cb);
    return a + (sep ? L" " : L"") + b;
}

// ======================= SentenceSegmenter =======================

SegmenterConfig SegmenterConfig::normalized() const {
    auto clampI = [](int v, int lo, int hi, int def) { return (std::max)(lo, (std::min)(hi, v)); };
    int sh = clampI(pauseShortMs, 100, 1500, 450);
    int me = clampI(pauseMediumMs, 200, 3000, 800);
    int lo = clampI(pauseLongMs, 500, 8000, 1600);
    if (me <= sh) me = (std::min)(sh + 50, 3500);
    if (lo <= me) lo = (std::min)(me + 100, 9000);
    int ms = clampI(maxSentenceChars, 20, 160, 60);
    int mb = clampI(maxBufferChars, ms + 10, 500, (std::max)(180, ms + 20));
    int mw = clampI(maxWaitMs, 1500, 30000, 8000);
    SegmenterConfig c;
    c.enabled = enabled;
    c.pauseShortMs = sh;
    c.pauseMediumMs = me;
    c.pauseLongMs = lo;
    c.maxSentenceChars = ms;
    c.maxBufferChars = mb;
    c.maxWaitMs = mw;
    return c;
}

SentenceSegmenter::SentenceSegmenter(const SegmenterConfig& c, std::function<double()> nowFn)
    : cfg(c.normalized()), now_(std::move(nowFn)) {}

double SentenceSegmenter::ts(double now) const {
    if (now >= 0) return now;
    if (now_) return now_();
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void SentenceSegmenter::reset(double now) {
    (void)now;
    std::lock_guard<std::mutex> lk(mx_);
    ++session_;
    seq_ = 0;
    pending_.clear();
    hasT0_ = hasT1_ = hasSince_ = hasUpdated_ = false;
    pendingT0_ = pendingT1_ = pendingSince_ = pendingUpdated_ = 0;
    pendingPauseMs_ = 0;
    speechActive_ = false;
    history_.clear();
}

int SentenceSegmenter::sessionGen() const { std::lock_guard<std::mutex> lk(mx_); return session_; }
std::wstring SentenceSegmenter::pendingText() const { std::lock_guard<std::mutex> lk(mx_); return pending_; }
bool SentenceSegmenter::hasPending() const { std::lock_guard<std::mutex> lk(mx_); return !pending_.empty(); }
size_t SentenceSegmenter::pendingLen() const { std::lock_guard<std::mutex> lk(mx_); return pending_.size(); }
std::wstring SentenceSegmenter::phase() const { std::lock_guard<std::mutex> lk(mx_); return pending_.empty() ? L"idle" : L"stable"; }
std::vector<std::wstring> SentenceSegmenter::recentSentences() const { std::lock_guard<std::mutex> lk(mx_); return history_; }

void SentenceSegmenter::startPending(const std::wstring& t, double t0, double t1, double now) {
    pending_ = t;
    hasT0_ = hasT1_ = true;
    pendingT0_ = t0;
    pendingT1_ = t1;
    hasSince_ = hasUpdated_ = true;
    pendingSince_ = pendingUpdated_ = now;
    pendingPauseMs_ = 0;
}

void SentenceSegmenter::clearPending() {
    pending_.clear();
    hasT0_ = hasT1_ = hasSince_ = hasUpdated_ = false;
    pendingT0_ = pendingT1_ = pendingSince_ = pendingUpdated_ = 0;
    pendingPauseMs_ = 0;
}

void SentenceSegmenter::trackLen() {}

std::wstring SentenceSegmenter::newSid() {
    ++sidSeq_;
    unsigned long long v = (GetTickCount64() << 16) ^ (sidSeq_ * 0x9E3779B97F4A7C15ULL);
    wchar_t buf[16]{};
    swprintf(buf, 16, L"%08llx", v & 0xFFFFFFFFULL);
    return buf;
}

SentenceFinal SentenceSegmenter::makeFinal(const std::wstring& textIn, const std::wstring& reason,
                                           double t0, double t1, double now, const std::wstring& lang) {
    (void)now;
    std::wstring text = normalize(textIn);
    SentenceFinal fin;
    if (text.empty()) return fin;
    fin.sid = newSid();
    fin.text = text;
    fin.seq = seq_++;
    fin.lang = lang.empty() ? detectLang(text) : lang;
    fin.t0 = t0;
    fin.t1 = t1;
    fin.reason = reason;
    fin.session = session_;
    history_.push_back(text);
    if (history_.size() > 12) history_.erase(history_.begin());
    return fin;
}

std::vector<SentenceFinal> SentenceSegmenter::onSpeechStart(double pauseBeforeMs, double now) {
    std::lock_guard<std::mutex> lk(mx_);
    speechActive_ = true;
    if (pending_.empty()) return {};
    return commitByPause(pauseBeforeMs, ts(now), true);
}

std::vector<SentenceFinal> SentenceSegmenter::feed(const std::wstring& text, double t0, double t1,
                                                   double pauseBeforeMs, double pauseAfterMs,
                                                   bool forced, bool revision, double now) {
    double tnow = ts(now);
    std::wstring t = normalize(text);
    if (t.empty()) return {};
    std::lock_guard<std::mutex> lk(mx_);
    speechActive_ = false;
    std::vector<SentenceFinal> commits;
    if (revision) {
        if (pending_.empty()) {
            startPending(t, t0, t1, tnow);
        } else {
            pending_ = t;
            if (t0) pendingT0_ = hasT0_ ? (std::min)(pendingT0_, t0) : t0;
            if (t1) pendingT1_ = hasT1_ ? (std::max)(pendingT1_, t1) : t1;
            hasT0_ = hasT0_ || t0 != 0;
            hasT1_ = hasT1_ || t1 != 0;
            hasUpdated_ = true;
            pendingUpdated_ = tnow;
        }
        pendingPauseMs_ = (std::max)(0.0, pauseAfterMs < 0 ? 0.0 : pauseAfterMs);
    } else {
        if (!pending_.empty()) {
            auto cs = commitByPause(pauseBeforeMs, tnow, true);
            commits.insert(commits.end(), cs.begin(), cs.end());
        }
        if (!pending_.empty()) {
            std::wstring merged = mergeOverlap(pending_, t);
            if (merged != pending_) pending_ = merged;
            if (t1) pendingT1_ = hasT1_ ? (std::max)(pendingT1_, t1) : t1;
            if (!hasT0_) { pendingT0_ = t0; hasT0_ = true; }
            hasUpdated_ = true;
            pendingUpdated_ = tnow;
            pendingPauseMs_ = (std::max)(0.0, pauseAfterMs < 0 ? 0.0 : pauseAfterMs);
        } else {
            startPending(t, t0, t1, tnow);
            pendingPauseMs_ = (std::max)(0.0, pauseAfterMs < 0 ? 0.0 : pauseAfterMs);
        }
    }
    if (!pending_.empty()) {
        auto pr = splitCompletePrefix(pending_);
        if (!pr.first.empty()) {
            std::wstring lang = detectLang(pending_);
            double t0v = hasT0_ ? pendingT0_ : 0, t1v = hasT1_ ? pendingT1_ : 0;
            for (auto& piece : pr.first) {
                auto fin = makeFinal(piece, L"punct", t0v, t1v, tnow, lang);
                if (!fin.sid.empty()) commits.push_back(fin);
            }
            pending_ = pr.second;
            if (pending_.empty()) {
                clearPending();
            } else {
                hasT0_ = hasT1_ = true;
                pendingT0_ = t0;
                pendingT1_ = t1;
                hasSince_ = hasUpdated_ = true;
                pendingSince_ = pendingUpdated_ = tnow;
                pendingPauseMs_ = (std::max)(0.0, pauseAfterMs < 0 ? 0.0 : pauseAfterMs);
            }
        }
    }
    if (!pending_.empty()) enforceLimits(commits, forced, tnow);
    if (!pending_.empty() && pauseAfterMs >= 0) {
        auto cs = commitByPause(pendingPauseMs_, tnow, false);
        commits.insert(commits.end(), cs.begin(), cs.end());
    }
    return commits;
}

std::vector<SentenceFinal> SentenceSegmenter::poll(double silenceMs, double now) {
    double tnow = ts(now);
    std::lock_guard<std::mutex> lk(mx_);
    if (pending_.empty()) return {};
    std::vector<SentenceFinal> commits;
    double eff = pendingPauseMs_;
    if (silenceMs >= 0) eff = (std::max)(eff, silenceMs);
    auto cs = commitByPause(eff, tnow, false);
    commits.insert(commits.end(), cs.begin(), cs.end());
    if (!pending_.empty()) enforceLimits(commits, false, tnow);
    return commits;
}

std::vector<SentenceFinal> SentenceSegmenter::commitByPause(double pauseMs, double now, bool incoming) {
    (void)incoming;
    if (pending_.empty()) return {};
    double p = (std::max)(0.0, pauseMs);
    std::vector<std::wstring> pieces;
    std::wstring reason;
    if (p < cfg.pauseShortMs) return {};
    if (p < cfg.pauseMediumMs) {
        if (!endsWithStrong(pending_)) return {};
        pieces = {pending_};
        reason = L"punct";
    } else if (p < cfg.pauseLongMs) {
        if (!sentenceComplete(pending_)) {
            std::wstring core = rtrim(pending_);
            std::wstring strip = L"。！？!?…」』）)）";
            while (!core.empty() && strip.find(core.back()) != std::wstring::npos) core.pop_back();
            bool shortClause = pending_.size() <= 10 &&
                               (endsWith(core, L"て") || endsWith(core, L"で"));
            if (!shortClause) return {};
        }
        pieces = semanticSplit(pending_, L"", cfg.maxSentenceChars);
        reason = L"semantic";
    } else {
        pieces = semanticSplit(pending_, L"", cfg.maxSentenceChars);
        reason = L"pause_long";
    }
    if (pieces.empty()) pieces = {pending_};
    std::wstring lang = detectLang(pending_);
    double t0 = hasT0_ ? pendingT0_ : 0, t1 = hasT1_ ? pendingT1_ : 0;
    std::vector<SentenceFinal> out;
    for (auto& piece : pieces) {
        auto fin = makeFinal(piece, reason, t0, t1, now, lang);
        if (!fin.sid.empty()) out.push_back(fin);
    }
    clearPending();
    return out;
}

void SentenceSegmenter::enforceLimits(std::vector<SentenceFinal>& commits, bool forced, double now) {
    // maxSentenceChars 是“切分位置”的软上限，不是到点强制提交的阈值。
    // 只有 ASR 强制收尾、超时 maxWaitMs 或缓存超过 maxBufferChars 时才真正切句；
    // 否则连续说话会在刚好 60 字时被硬切成半句。
    if (forced && !pending_.empty()) {
        std::wstring lang = detectLang(pending_);
        std::vector<std::wstring> pieces;
        std::wstring rest = pending_;
        // 逐段按语义边界切出不超过上限的前缀，避免把长句拆成很多短碎片
        while (cfg.maxSentenceChars > 0 && (int)rest.size() > cfg.maxSentenceChars) {
            auto pr = splitPrefixSemantic(rest, lang, cfg.maxSentenceChars);
            if (pr.first.empty() || pr.second.empty() || pr.second == rest) break;
            pieces.push_back(pr.first);
            rest = pr.second;
        }
        if (!rest.empty()) pieces.push_back(rest);
        if (pieces.empty()) pieces = {pending_};
        double t0 = hasT0_ ? pendingT0_ : 0, t1 = hasT1_ ? pendingT1_ : 0;
        for (auto& piece : pieces) {
            auto fin = makeFinal(piece, L"forced", t0, t1, now, lang);
            if (!fin.sid.empty()) commits.push_back(fin);
        }
        clearPending();
        return;
    }
    while (!pending_.empty() && hasSince_ && (now - pendingSince_) * 1000.0 >= cfg.maxWaitMs) {
        std::wstring lang = detectLang(pending_);
        if ((int)pending_.size() <= cfg.maxSentenceChars) {
            auto fin = makeFinal(pending_, L"max_wait", hasT0_ ? pendingT0_ : 0,
                                 hasT1_ ? pendingT1_ : 0, now, lang);
            if (!fin.sid.empty()) commits.push_back(fin);
            clearPending();
            break;
        }
        auto pr = splitPrefixSemantic(pending_, lang, cfg.maxSentenceChars);
        if (pr.first.empty()) break;
        double t0 = hasT0_ ? pendingT0_ : 0, t1 = hasT1_ ? pendingT1_ : 0;
        auto fin = makeFinal(pr.first, L"max_wait", t0, t1, now, lang);
        if (!fin.sid.empty()) commits.push_back(fin);
        if (!pr.second.empty()) {
            pending_ = pr.second;
            hasSince_ = hasUpdated_ = true;
            pendingSince_ = pendingUpdated_ = now;
        } else {
            clearPending();
        }
    }
    while ((int)pending_.size() > cfg.maxBufferChars) {
        std::wstring lang = detectLang(pending_);
        auto pr = splitPrefixSemantic(pending_, lang, cfg.maxSentenceChars);
        if (pr.first.empty() || pr.second.empty()) {
            pr = splitPrefixSemantic(pending_, lang, cfg.maxSentenceChars, 2);
            if (pr.first.empty() || pr.second.empty()) break;
        }
        double t0 = hasT0_ ? pendingT0_ : 0, t1 = hasT1_ ? pendingT1_ : 0;
        auto fin = makeFinal(pr.first, L"buffer_limit", t0, t1, now, lang);
        if (!fin.sid.empty()) commits.push_back(fin);
        pending_ = pr.second;
        hasSince_ = hasUpdated_ = true;
        pendingSince_ = pendingUpdated_ = now;
    }
}

}  // namespace live_text