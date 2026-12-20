# -*- coding: utf-8 -*-
"""智能断句：把连续语音识别出的长串文字按句读 / 语法边界拆成适合字幕阅读的短句与行。

实时字幕的日语识别结果常常没有标点（甚至整段 10 秒语音连成一串），直接按像素宽度硬折行
会把词、短语从中间劈开（如「我们得把整 / 件事…」）。这里提供两级断句：

1. `split_sentences`：按句末标点（。！？!?…）切成句子；长句再按逗号 / 顿号或日语语法边界
   （て形、接续助词、句末语气词、敬体结句等）拆成小句。
2. `wrap_by_width`：在给定像素宽度下排版——句子各自成行；一行放不下的句子优先在小句
   边界折行；只有单个小句仍超宽时才均衡硬折（不拆英文单词/数字，不让标点落在行首）。

纯函数，不依赖 Qt，便于离线单测。
"""
from __future__ import annotations

import re

_STRONG = "。！？!?‼…"
_CLOSERS = "」』）)】》”’\"'"
_SECOND = "、，,；;：:"
_OPENERS = "「『（(【《“‘"
_NO_LINE_START = "，。、！？,.!?;:；：…）)」』】》”’"
_SMALL_KANA = "ゃゅょっぁぃぅぇぉャュョッァィゥェォ"
# 这些助词紧贴前一个词，不能在它们前面断（否则会出现「あなた / は」「食べ / を」）
_ATTACH = "はがをにへとものでやかねよなわぞぜし"
_ATTACH_FOLLOW = set(_ATTACH)

_KANA_RE = re.compile(r"[\u3040-\u30ff]")
_ASCII_WORD = re.compile(r"[A-Za-z0-9_\-'’]")
# 中文里通常不放在行末的单字（贴后一个字成词/词组），硬折时尽量把切点往前挪一格
_ZH_NO_END = set("的地得着了过一不没很太更最都也就才还再又把我你他她它这那哪谁什么吗呢吧啊呀嘛哦嗯"
                 "而但却则所之其并和跟与及或被给对向从到于")


def detect_lang(text: str) -> str:
    """含假名按日语处理，否则按中文。"""
    return "ja" if _KANA_RE.search(text or "") else "zh"


def _norm(text: str) -> str:
    return re.sub(r"\s+", " ", str(text or "")).strip()


_ABBREV_WORDS = {
    "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc", "fig", "no", "vol", "dept",
    "e.g", "i.e", "u.s", "u.k", "a.m", "p.m", "jan", "feb", "mar", "apr", "jun", "jul", "aug",
    "sep", "sept", "oct", "nov", "dec", "mon", "tue", "wed", "thu", "fri", "sat", "sun",
}


def _is_abbrev_period(s: str, i: int) -> bool:
    """s[i] 是英文句点：判断它是否属于缩写（Mr. / e.g. / U.S. / 单个大写首字母等）。"""
    if i <= 0 or s[i] != ".":
        return False
    j = i
    while j > 0 and (s[j - 1].isalpha() or s[j - 1] == "."):
        j -= 1
    tok = s[j:i].lower()
    if not tok:
        return False
    if tok in _ABBREV_WORDS:
        return True
    # 单个大写字母缩写（J. K. Rowling）或带点的首字母缩写（U.S / e.g）
    if len(tok) == 1 and s[j].isupper():
        return True
    if "." in tok and len(tok) <= 5:
        return True
    return False


def _split_strong(s: str) -> list[str]:
    """按句末标点切句；收尾的引号/括号/连续标点跟随前句。

    小数点 / 英文缩写不当作句末；感叹号、问号、省略号、中英文句号都是强边界。
    """
    out: list[str] = []
    buf: list[str] = []
    n = len(s)
    i = 0
    while i < n:
        ch = s[i]
        buf.append(ch)
        is_end = ch in _STRONG
        if ch == "." and not (0 < i < n - 1 and s[i - 1].isdigit() and s[i + 1].isdigit()):
            # 英文句点：后面是结尾 / 空格 / 开引号，且不是缩写才算句末
            if (i == n - 1 or s[i + 1] == " " or s[i + 1] in _OPENERS) and not _is_abbrev_period(s, i):
                is_end = True
        if is_end:
            j = i + 1
            while j < n and (s[j] in _STRONG or s[j] in _CLOSERS):
                buf.append(s[j])
                j += 1
            out.append("".join(buf).strip())
            buf = []
            i = j
            continue
        i += 1
    tail = "".join(buf).strip()
    if tail:
        out.append(tail)
    return [p for p in out if p]


# 日语可断在这些后缀之后（按长度从长到短匹配；尽量用多字、歧义小的语法边界，
# 不用单字「た / だ / な / か」——否则「僕たち」「みんなで」这类词会被从中间劈开）
_JA_SUFFIXES = (
    "けれども", "けれど", "けど", "から", "ので", "のに", "なら", "たら", "れば",
    "ても", "でも", "ながら", "つつ", "ちゃって", "じゃって", "って",
    "ませんか", "ましたか", "でしょうか", "ましょう", "でしょう", "ですか", "ますか",
    "でした", "ました", "ません", "でして", "まして", "だろう", "だった", "かった",
    "じゃない", "ではない", "です", "ます",
    "なかった", "ない", "たい", "かしら", "かな", "もん",
)
# 中文可断在这些连词之前（把连词留到下一句开头）——也用作无标点长串的语义句界
_ZH_CONJ_BEFORE = (
    "但是", "不过", "可是", "所以", "因为", "然后", "而且", "并且", "结果", "于是",
    "如果", "要是", "虽然", "只是", "其实", "就是", "还有", "那么", "没想到",
    "只不过", "总之", "反正", "因此", "另外", "同时", "否则", "不然",
    "最后", "首先", "其次", "接着", "接下来", "之后", "再来", "再说", "事实上",
    "实际上", "换句话说", "也就是说", "另一方面", "与此同时",
)
# 日语中通常标志新句子/新话题开头的接续词（边界在词之前）
_JA_DISCOURSE_BEFORE = (
    "しかしながら", "それから", "それでも", "それでは", "それじゃ", "それなら", "それに",
    "それで", "そして", "だから", "ですから", "しかし", "ところが", "ところで",
    "次に", "つぎに", "最後に", "さいごに", "はじめに", "初めに", "まず", "じゃあ",
    "では", "あと", "なお", "ただ", "つまり", "要するに", "たとえば", "例えば",
    "実は", "本当は", "一方", "そのあと", "その後", "このあと", "この後", "すると",
    "だったら", "ならば", "でも",
)
# 日语「句子已经说完」的语法结尾（用于无标点文本判断一句是否完整、以及语义切句）
_JA_SENT_FINAL_SUFFIXES = tuple(sorted((
    "ませんか", "ましたか", "でしょうか", "ましょう", "でしょう", "ですか", "ますか",
    "でした", "ました", "ません", "でして", "まして", "だろう", "だった", "かった",
    "じゃない", "ではない", "です", "ます", "なかった", "ない", "たい", "かしら", "かな",
    "もん", "ね", "よ", "な", "わ", "ぞ", "ぜ", "さ", "だ", "た",
), key=len, reverse=True))

# 日语「话还没说完」的结尾（て形 / 接续助词 / 挂在下文的助词等）：不能当成完整句提交
_JA_INCOMPLETE_SUFFIXES = tuple(sorted((
    "けれども", "けれど", "けど", "から", "ので", "のに", "ながら", "つつ", "ちゃって",
    "じゃって", "ても", "でも", "って", "たら", "れば", "なら", "たり", "より",
    "て", "で", "が", "し", "ば", "を", "に", "は", "へ", "と", "や", "も",
), key=len, reverse=True))

# 中文「话还没说完」的结尾（连词 / 结构助词 / 介词等）
_ZH_INCOMPLETE_SUFFIXES = tuple(sorted((
    "以及", "或者", "并且", "而且", "然后", "但是", "不过", "可是", "所以", "因为",
    "如果", "虽然", "要是", "还有", "那么", "把", "被", "在", "对", "向", "从", "到",
    "给", "让", "使", "的", "地", "得", "和", "跟", "与", "及", "而", "却", "或",
), key=len, reverse=True))

_EN_TRAILING_INCOMPLETE = {
    "and", "or", "but", "because", "so", "if", "when", "while", "that", "which", "who",
    "the", "a", "an", "of", "to", "in", "on", "at", "for", "with", "as", "than", "then",
    "is", "are", "was", "were", "will", "would", "can", "could", "should", "have", "has",
    "had", "do", "does", "did", "not", "my", "your", "his", "her", "our", "their",
}


def _ja_candidates(s: str) -> list[int]:
    """日语小句边界候选（切点索引 = 下一段的第一个字符）。"""
    n = len(s)
    cands: set[int] = set()
    for i, ch in enumerate(s):
        cut = i + 1
        if cut >= n:
            continue
        if ch in _SECOND or ch in _STRONG:
            cands.add(cut)
            continue
        # 后缀匹配
        for suf in _JA_SUFFIXES:
            ln = len(suf)
            if i + 1 >= ln and s[i + 1 - ln:i + 1] == suf:
                nxt = s[cut]
                if nxt in _NO_LINE_START or nxt in _SMALL_KANA:
                    break
                if nxt in _ATTACH_FOLLOW:
                    break
                # 边界前至少留 2 个字，且后缀不能是更长词的一部分（如「とても」的「て」）
                if cut >= 3 and not (suf == "て" and nxt == "も"):
                    cands.add(cut)
                break
    # 「て / で」て形：只在前面是假名时考虑（排除「て」在「とても」、「で」在「です / でし」里）
    for i, ch in enumerate(s):
        cut = i + 1
        if ch in "てで" and 3 <= cut < n and 0 < i and _KANA_RE.match(s[i - 1]):
            nxt = s[cut]
            if nxt not in _NO_LINE_START and nxt not in _SMALL_KANA and nxt not in _ATTACH_FOLLOW \
                    and nxt not in "すし" and not (ch == "て" and nxt == "も"):
                cands.add(cut)
    return sorted(cands)


def _zh_candidates(s: str) -> list[int]:
    n = len(s)
    cands: set[int] = set()
    for i, ch in enumerate(s):
        cut = i + 1
        if cut >= n:
            continue
        if ch in _SECOND or ch in _STRONG:
            cands.add(cut)
            continue
        for w in _ZH_CONJ_BEFORE:
            if s.startswith(w, cut):
                if cut >= 2:
                    cands.add(cut)
                break
    return sorted(cands)


# ---------------------------------------------------------------------------
# 句子级语义判断（供 SentenceSegmenter 状态机使用，也可单独测试）
# ---------------------------------------------------------------------------
def _core_text(s: str) -> str:
    """去掉末尾收尾引号/括号后的核心文本。"""
    core = str(s or "").rstrip()
    while core and core[-1] in _CLOSERS:
        core = core[:-1].rstrip()
    return core


def ends_with_strong(text: str) -> bool:
    """是否以强句末标点结尾（。！？!?… / 英文句点；缩写和小数点不算）。"""
    s = str(text or "").strip()
    core = _core_text(s)
    if not core:
        return False
    if core[-1] in _STRONG:
        return True
    if core[-1] == ".":
        return not _is_abbrev_period(core, len(core) - 1)
    return False


def ends_with_weak(text: str) -> bool:
    """是否以弱标点（逗号 / 顿号 / 冒号 / 分号 / 「、」）结尾——不能单独当句末。"""
    core = _core_text(text)
    return bool(core) and core[-1] in _SECOND


def _mostly_ascii(s: str) -> bool:
    letters = [c for c in s if not c.isspace()]
    if not letters:
        return False
    ascii_n = sum(1 for c in letters if c.isascii() and (c.isalpha() or c in "'.,!?;:-"))
    return ascii_n / len(letters) > 0.6


def sentence_complete(text: str, lang: str | None = None) -> bool:
    """根据文本形态判断「这句话是否已经说完」（不看停顿）。

    只看语言形态，不依赖真实语义模型：
    - 强句末标点 → 完整；逗号/顿号/冒号/分号 → 未完成；
    - 日语以 て形 / けれど・から・ので・が・し 等接续结尾、以 を/に/は 等挂后续的助词结尾 → 未完成；
      以 です/ます/だ/た/ね/よ/か/の 等谓语或句末语气结尾（或名词结句）→ 完整；
    - 中文以连词 / 结构助词 / 介词结尾 → 未完成；句末语气词或一般谓词/名词结尾 → 完整；
    - 英文以逗号或 and/but/is/the 等半截词结尾 → 未完成。
    """
    s = str(text or "").strip()
    if not s:
        return False
    core = _core_text(s)
    if not core:
        return False
    if ends_with_strong(s):
        return True
    if core[-1] in "，。、！？,.!?;:；：…":
        return False
    lang = lang or detect_lang(core)
    if lang == "ja":
        # 名词/连体词 + の（あなたの / この …）通常还没说完；动词/形容词句末 + の（どうするの）是完整问句
        if core.endswith("の"):
            if not core.endswith("なの") and len(core) >= 2 and core[-2] not in "うくぐすつぬぶむる":
                return False
        for suf in _JA_INCOMPLETE_SUFFIXES:
            if core.endswith(suf):
                return False
        return True
    if _mostly_ascii(core):
        w = re.findall(r"[A-Za-z']+", core.lower())
        if w and w[-1] in _EN_TRAILING_INCOMPLETE:
            return False
        return True
    # 中文（或中英混合）
    for suf in _ZH_INCOMPLETE_SUFFIXES:
        if core.endswith(suf):
            return False
    return True


def split_complete_prefix(text: str, lang: str | None = None) -> tuple[list[str], str]:
    """从缓冲区头部取出所有已由强标点结束的完整句子，返回 (完整句列表, 剩余未完成文本)。"""
    s = _norm(text)
    if not s:
        return [], ""
    pieces = _split_strong(s)
    complete: list[str] = []
    rem = ""
    for idx, p in enumerate(pieces):
        if ends_with_strong(p):
            complete.append(p.strip())
        else:
            # _split_strong 只有最后一段可能不带强标点
            rem = " ".join(x.strip() for x in pieces[idx:] if x.strip()).strip()
            break
    return complete, rem


def _discourse_cuts(s: str, lang: str) -> list[int]:
    """接续词在新句开头的切点（保留接续词在右半边）。"""
    words = _JA_DISCOURSE_BEFORE if lang == "ja" else _ZH_CONJ_BEFORE
    if _mostly_ascii(s) and lang != "ja":
        words = ("however", "therefore", "meanwhile", "otherwise", "moreover", "furthermore",
                 "besides", "instead", "anyway", "finally", "first", "then", "but", "and", "so", "because")
    ws = sorted(words, key=len, reverse=True)
    n = len(s)
    cuts: list[int] = []
    i = 0
    while i < n:
        hit = None
        for w in ws:
            if s.startswith(w, i):
                if w.isascii():
                    # 英文连词必须整词匹配（前后是空白/开头）
                    before_ok = (i == 0 or not s[i - 1].isalnum())
                    after = i + len(w)
                    after_ok = (after >= n or not s[after].isalnum())
                    if not (before_ok and after_ok):
                        continue
                hit = w
                break
        if hit is not None:
            end = i + len(hit)
            if i > 0 and s[i - 1] not in _OPENERS:
                cuts.append(i)
            i = end
        else:
            i += 1
    return cuts


def _sentence_final_cuts(s: str, lang: str) -> list[int]:
    """日语谓语/句末语气结尾之后的切点（无标点长串的语义句界）。"""
    cuts: list[int] = []
    if lang != "ja":
        return cuts
    n = len(s)
    for i in range(3, n - 1):          # 左边至少 4 个字符
        cut = i + 1
        nxt = s[cut]
        if nxt in _NO_LINE_START or nxt in _SMALL_KANA or nxt in _ATTACH_FOLLOW:
            continue
        for suf in _JA_SENT_FINAL_SUFFIXES:
            ln = len(suf)
            if i + 1 >= ln and s[i + 1 - ln:i + 1] == suf:
                # 单字「た / だ」等很容易落在普通词内部：额外要求前面不是促音/拨音以外的任意字？
                # 这里用「左边长度 ≥ 5」和助词守卫降低误切；「あなた」的「た」后面跟 は/の/が 等已被守卫挡住。
                if len(suf) == 1 and cut < 5:
                    break
                # 「です」后的 か/ね/よ 等会由更长后缀处理（ですか等），这里 next 已被守卫拦截
                cuts.append(cut)
                break
    return cuts


def _split_piece_semantic(piece: str, lang: str) -> list[str]:
    """对一段不含强句末标点的文本按接续词 / 日语谓语结尾做语义切句（保留全部文本）。"""
    n = len(piece)
    if n <= 1:
        return [piece] if piece.strip() else []
    cuts: set[int] = set(_discourse_cuts(piece, lang))
    if lang == "ja":
        cuts.update(_sentence_final_cuts(piece, lang))
    valid: list[int] = []
    last = 0
    min_left = 4 if lang == "ja" else 3
    for cut in sorted(cuts):
        if cut <= last or cut >= n:
            continue
        left = piece[last:cut].strip()
        right = piece[cut:].strip()
        if len(left) < min_left or len(right) < 2:
            continue
        if _mostly_ascii(piece) and lang != "ja":
            if len(left) < 4 or len(right) < 4:
                continue
        # 不切开英文单词
        if cut < n and _ASCII_WORD.match(piece[cut - 1]) and _ASCII_WORD.match(piece[cut]):
            continue
        if piece[cut] in _NO_LINE_START or piece[cut - 1] in _OPENERS:
            continue
        valid.append(cut)
        last = cut
    out: list[str] = []
    start = 0
    for cut in valid:
        seg = piece[start:cut].strip()
        if seg:
            out.append(seg)
        start = cut
    tail = piece[start:].strip()
    if tail:
        out.append(tail)
    return out or [piece.strip()]


def semantic_split(text: str, lang: str | None = None, max_sentence_chars: int = 0) -> list[str]:
    """把一段识别文本切成自然的句子（保留全部原文，拼回与原文一致）。

    依据：强句末标点 > 接续词（然后/最后/それから/最後に…）> 日语谓语/句末语气结尾 >
    （超长时）小句边界。不会单纯按固定字数乱切。
    """
    s = _norm(text)
    if not s:
        return []
    lang = lang or detect_lang(s)
    out: list[str] = []
    for piece in _split_strong(s):
        for sub in _split_piece_semantic(piece, lang):
            sub = sub.strip()
            if not sub:
                continue
            if max_sentence_chars and len(sub) > max_sentence_chars:
                rest = sub
                while len(rest) > max_sentence_chars:
                    prefix, rem = split_prefix_semantic(rest, lang, max_sentence_chars)
                    if not prefix or rem == rest:
                        break
                    out.append(prefix)
                    rest = rem
                if rest:
                    out.append(rest)
            else:
                out.append(sub)
    return out


def _safe_char_cut(s: str, max_chars: int) -> int:
    """无任何语义边界时的兜底切点：不超过 max_chars，不拆英文词，不让标点开头。"""
    k = min(max_chars, len(s) - 1)
    if k <= 0:
        return 0
    while k > 1 and _ASCII_WORD.match(s[k - 1]) and _ASCII_WORD.match(s[k]):
        k -= 1
    while k > 1 and s[k - 1] in _ZH_NO_END:
        k -= 1
    while k < len(s) - 1 and s[k] in _NO_LINE_START:
        k += 1
    while k > 1 and s[k - 1] in _OPENERS:
        k -= 1
    return max(1, min(k, len(s) - 1))


def split_prefix_semantic(text: str, lang: str | None = None, max_chars: int = 60,
                          min_chars: int | None = None) -> tuple[str, str]:
    """超长缓冲/最大等待时，优先在语义边界切出一段前缀交给翻译，剩余文本留在缓冲区。

    返回 (prefix, remainder)。不丢字、不重复；只有完全找不到语义/小句边界时才兜底在
    max_chars 附近硬切（不拆英文单词、不让标点落在句首、不把「的/了…」留在句尾）。
    """
    s = _norm(text)
    if not s:
        return "", ""
    if len(s) <= max_chars:
        return "", s
    lang = lang or detect_lang(s)
    n = len(s)
    if min_chars is None:
        min_chars = max(4, max_chars // 3)
    min_chars = max(2, min(min_chars, max_chars - 1))

    cand: dict[int, int] = {}

    def _add(cut: int, tier: int) -> None:
        if 1 <= cut < n:
            cand[cut] = max(cand.get(cut, 0), tier)

    # 强标点句子结尾（最高优先）
    i = 0
    while i < n:
        ch = s[i]
        if ch in _STRONG:
            cut = i + 1
            while cut < n and (s[cut] in _STRONG or s[cut] in _CLOSERS):
                cut += 1
            _add(cut, 4)
        elif ch == "." and not (0 < i < n - 1 and s[i - 1].isdigit() and s[i + 1].isdigit()):
            if (i == n - 1 or s[i + 1] == " " or s[i + 1] in _OPENERS) and not _is_abbrev_period(s, i):
                _add(i + 1, 4)
        i += 1
    # 接续词 / 日语谓语结尾（语义句界）
    for cut in _discourse_cuts(s, lang):
        _add(cut, 3)
    if lang == "ja":
        for cut in _sentence_final_cuts(s, lang):
            _add(cut, 3)
    # 弱标点后（小句边界）
    for i, ch in enumerate(s):
        if ch in _SECOND and i + 1 < n:
            _add(i + 1, 2)
    # 语法小句候选 / 空格
    clause = _ja_candidates(s) if lang == "ja" else _zh_candidates(s)
    for cut in clause:
        _add(cut, 1)
    if _mostly_ascii(s):
        for i, ch in enumerate(s):
            if ch == " " and 0 < i < n - 1:
                _add(i + 1, 1)

    upper = max(8, int(max_chars * 0.45))
    feasible: list[tuple[int, int, int]] = []
    for cut, tier in cand.items():
        left = s[:cut].strip()
        right = s[cut:].strip()
        if not left or not right:
            continue
        if len(left) < min_chars or len(left) > max_chars:
            continue
        if len(right) < 2 and not _mostly_ascii(s):
            continue
        if _ASCII_WORD.match(s[cut - 1]) and _ASCII_WORD.match(s[cut]):
            continue
        if s[cut] in _NO_LINE_START or s[cut - 1] in _OPENERS:
            continue
        feasible.append((cut, tier, len(left)))
    if feasible:
        prefer = [c for c in feasible if c[2] >= upper]
        pool = prefer or feasible
        cut, tier, _ = max(pool, key=lambda c: (c[1], c[0]))
        return s[:cut].strip(), s[cut:].strip()
    k = _safe_char_cut(s, max_chars)
    if k <= 0:
        return "", s
    return s[:k].strip(), s[k:].strip()


def clause_pieces(text: str, lang: str | None = None) -> list[str]:
    """把一段话切成小句（保留标点，拼回去与原文完全一致）。

    先按句末标点分句；过长的句子再在次级标点 / 语法边界处拆开。若一个小句仍超过
    最大长度，就按字数均衡硬拆（不拆英文单词，不让标点掉到开头）。
    """
    s = _norm(text)
    if not s:
        return []
    lang = lang or detect_lang(s)
    out: list[str] = []
    for sent in _split_strong(s):
        if len(sent) <= _clause_max(lang):
            out.append(sent)
            continue
        cands = _ja_candidates(sent) if lang == "ja" else _zh_candidates(sent)
        # 目标：每段尽量接近 ideal 长度；DP 选边界，使各段长度均衡
        out.extend(_split_by_candidates(sent, cands, _clause_max(lang), lang))
    # 单段仍过长的再硬拆
    res: list[str] = []
    for p in out:
        res.extend(_hard_chars(p, _clause_max(lang)))
    return res


def _clause_max(lang: str) -> int:
    return 26 if lang == "ja" else 24


def _split_by_candidates(s: str, cands: list[int], max_len: int, lang: str) -> list[str]:
    """在候选切点里选一组，让每段不超过 max_len 且长度尽量均衡（短文章 DP 足够快）。"""
    n = len(s)
    if not cands or n <= max_len:
        return [s]
    # 加上必选边界：0 与 n
    pts = [0] + cands + [n]
    m = len(pts)
    INF = float("inf")
    # best[j]: 到 pts[j] 为止的最优代价；代价 = 段长² 累加（越均衡越小），超长段加罚
    best = [INF] * m
    prev = [-1] * m
    best[0] = 0.0
    for j in range(1, m):
        for i in range(j):
            d = pts[j] - pts[i]
            if d == 0:
                continue
            if d > max_len:
                # 超长段：除非后面找不到更近切点，否则重罚；最后一段也允许但加罚
                cand_cost = best[i] + (d * d) * 4.0 + 1e6
            else:
                cand_cost = best[i] + d * d
            if cand_cost < best[j]:
                best[j] = cand_cost
                prev[j] = i
    cuts = [n]
    k = m - 1
    while k > 0:
        k = prev[k]
        if k < 0:
            cuts = [n]
            break
        cuts.append(pts[k])
    cuts = sorted(set(cuts))
    pieces: list[str] = []
    last = 0
    for c in cuts:
        if c > last:
            piece = s[last:c].strip()
            if piece:
                pieces.append(piece)
            last = c
    return pieces or [s]


def _hard_chars(s: str, max_len: int) -> list[str]:
    """无可用边界时按字数均衡硬拆：不拆英文单词/数字，标点不放段首。"""
    s = s.strip()
    if len(s) <= max_len:
        return [s] if s else []
    out: list[str] = []
    rest = s
    while len(rest) > max_len:
        # 若剩两段能装下，就取一半均衡拆开
        target = max_len if len(rest) > max_len * 2 else (len(rest) + 1) // 2 + 2
        k = min(max_len, max(1, target))
        # 不拆英文单词
        kk = k
        while kk > 1 and _ASCII_WORD.match(rest[kk - 1]) and _ASCII_WORD.match(rest[kk]):
            kk -= 1
        if kk <= 1:
            kk = k
        while kk > 1 and rest[kk - 1] in _ZH_NO_END:
            kk -= 1
        # 标点不放下一段开头：把标点留在上一段
        while kk < len(rest) - 1 and rest[kk] in _NO_LINE_START:
            kk += 1
        # 开引号不放段尾
        while kk > 1 and rest[kk - 1] in _OPENERS:
            kk -= 1
        out.append(rest[:kk].strip())
        rest = rest[kk:].lstrip()
    if rest:
        out.append(rest)
    return [p for p in out if p]


def split_sentences(text: str, lang: str | None = None, max_chars: int = 0) -> list[str]:
    """按句读切句；max_chars>0 时把超长句再按语法小句拆短（不硬拆词）。"""
    s = _norm(text)
    if not s:
        return []
    lang = lang or detect_lang(s)
    sents = _split_strong(s)
    if max_chars <= 0:
        return sents
    out: list[str] = []
    for sent in sents:
        if len(sent) <= max_chars:
            out.append(sent)
            continue
        cands = _ja_candidates(sent) if lang == "ja" else _zh_candidates(sent)
        out.extend(_split_by_candidates(sent, cands, max_chars, lang))
    return [p for p in out if p]


# ---------------------------------------------------------------------------
# 按宽度排版（悬浮字幕 / 翻译页用；measure 传入字体测量函数）
# ---------------------------------------------------------------------------
def wrap_by_width(text: str, lang: str | None, measure, max_width: float, smart: bool = True) -> list[str]:
    """把 text 排成若干行，每行宽度 ≤ max_width（个别标点允许略超）。

    smart=True：先按句末标点成行；长句按小句边界折行，并让最后一行不至于太短；
    单个小句仍超宽时均衡硬折，不拆英文单词，不让标点落到行首。
    smart=False：退回旧的逐字硬折行为。
    """
    s = _norm(text)
    if not s:
        return []
    if max_width <= 0:
        return [s]
    lang = lang or detect_lang(s)
    if not smart:
        return _wrap_naive(s, measure, max_width)

    lines: list[str] = []
    for sent in _split_strong(s):
        lines.extend(_wrap_sentence(sent, lang, measure, max_width))
    return [ln for ln in lines if ln.strip()]


def _wrap_naive(s: str, measure, max_width: float) -> list[str]:
    units = re.findall(r"[A-Za-z0-9_\-'’]+|\s+|.", s)
    lines: list[str] = []
    cur = ""
    for u in units:
        if u.isspace():
            if cur:
                cur += " "
            continue
        trial = cur + u
        if cur and measure(trial) > max_width:
            lines.append(cur.rstrip())
            cur = u
        else:
            cur = trial
        while len(cur) > 1 and measure(cur) > max_width:
            k = len(cur)
            while k > 1 and measure(cur[:k]) > max_width:
                k -= 1
            lines.append(cur[:k])
            cur = cur[k:]
    if cur.strip():
        lines.append(cur.rstrip())
    return [ln for ln in lines if ln]


def _wrap_sentence(sent: str, lang: str, measure, max_width: float) -> list[str]:
    sent = sent.strip()
    if not sent:
        return []
    if measure(sent) <= max_width:
        return [sent]
    cands = _ja_candidates(sent) if lang == "ja" else _zh_candidates(sent)
    pieces = _cut_at(sent, cands)
    # 单小句超宽先硬折成能放的片段，保证后面贪心一定装得下
    fitted: list[str] = []
    for p in pieces:
        if measure(p) <= max_width:
            fitted.append(p)
        else:
            fitted.extend(_hard_split_width(p, measure, max_width))
    # 单小句装行：先保证行数最少，再让各行宽度尽量均衡（小句不拆开）
    groups = _pack_dp(fitted, measure, max_width)
    lines = ["".join(g).strip() for g in groups]
    return [ln for ln in lines if ln]


def _pack_dp(parts: list[str], measure, max_width: float) -> list[list[str]]:
    """把小句装行：代价 =（行数, 各行宽度平方和）字典序最小 → 行数最少且长度均衡。"""
    n = len(parts)
    if n == 0:
        return []
    widths = [measure(p) for p in parts]
    INF = (10 ** 9, float("inf"))
    best = [INF] * (n + 1)
    prev = [0] * (n + 1)
    best[0] = (0, 0.0)
    for j in range(1, n + 1):
        w = 0.0
        for i in range(j - 1, -1, -1):
            w += widths[i]
            if w > max_width and j - i > 1:
                break
            c = (best[i][0] + 1, best[i][1] + w * w)
            if c < best[j]:
                best[j] = c
                prev[j] = i
    if best[n] == INF:
        # 理论上不会发生（单个小句已预拆到 ≤ max_width）；兜底逐个小句成行
        return [[p] for p in parts]
    groups: list[list[str]] = []
    j = n
    while j > 0:
        i = prev[j]
        groups.append(parts[i:j])
        j = i
    groups.reverse()
    return groups


def _cut_at(s: str, cands: list[int]) -> list[str]:
    pts = [0] + [c for c in cands if 0 < c < len(s)] + [len(s)]
    pieces: list[str] = []
    for a, b in zip(pts, pts[1:]):
        piece = s[a:b].strip()
        if piece:
            pieces.append(piece)
    return pieces or [s]


def _hard_split_width(s: str, measure, max_width: float) -> list[str]:
    s = s.strip()
    if measure(s) <= max_width:
        return [s] if s else []
    out: list[str] = []
    rest = s
    while rest and measure(rest) > max_width:
        # 找最长可放前缀
        lo, hi = 1, len(rest)
        while lo < hi:
            mid = (lo + hi + 1) // 2
            if measure(rest[:mid]) <= max_width:
                lo = mid
            else:
                hi = mid - 1
        k = max(1, lo)
        # 若剩两行能放下，尽量从中间均衡断开
        if measure(rest) <= 2 * max_width and len(rest) >= 4:
            half = len(rest) // 2
            best_k = k
            best_diff = float("inf")
            for cand in range(max(1, half - 4), min(len(rest) - 1, k) + 1):
                lw, rw = measure(rest[:cand]), measure(rest[cand:])
                if lw <= max_width and rw <= max_width:
                    d = abs(lw - rw)
                    if d < best_diff:
                        best_diff, best_k = d, cand
            k = best_k
        # 不拆英文单词 / 数字
        kk = k
        while kk > 1 and _ASCII_WORD.match(rest[kk - 1]) and _ASCII_WORD.match(rest[kk]):
            kk -= 1
        if kk <= 1:
            kk = k
        # 不把「的 / 了 / 一 …」这类贴后成词的单字留在行末（避免「检查一 / 遍」）
        while kk > 1 and rest[kk - 1] in _ZH_NO_END:
            kk -= 1
        if kk <= 1:
            kk = max(1, k)
        # 标点不放下一行行首
        while kk < len(rest) - 1 and rest[kk] in _NO_LINE_START and measure(rest[:kk + 1]) <= max_width * 1.08:
            kk += 1
        # 开括号/引号不放行尾
        while kk > 1 and rest[kk - 1] in _OPENERS:
            kk -= 1
        if kk <= 0:
            kk = k
        out.append(rest[:kk].strip())
        rest = rest[kk:].lstrip()
    if rest.strip():
        out.append(rest.strip())
    return [p for p in out if p]