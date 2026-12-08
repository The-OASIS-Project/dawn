# The bookkeeping tags DAWN removes from a reply before the user sees or hears
# it, read exactly as DAWN reads them.  Ports, step for step, of:
#
#   [emote:NAME]   text_filter_emote_strip (src/core/text_filter.c): the opener
#                  in any case; spaces, a name (letters, "_", "-"), spaces, "]";
#                  failing that, anything up to a "]" on the same line within
#                  EMOTE_TAG_SPAN (stopping at "[") is a malformed tag, removed
#                  with no name.  One space after the tag goes too, unless the
#                  tag sat against a word.  Emotes are stripped first.
#   <cited>...</cited>  text_filter_cited_find / _strip (same file): only a tag
#                  the reply ENDS with counts (then at most CITED_TAG_TRAIL_WS_MAX
#                  whitespace, or another opener); a tag the text ends inside is
#                  dropped; a content run past CITED_TAG_HOLD_MAX is a tag
#                  wherever it sits.  Anything else is text the user sees.
#   normalize      text_filter_cited_normalize: the finalizer first rewrites a
#                  tag spaced inside ("< cited>", "</ cited >") to the exact form,
#                  so DAWN reads its citations and strips it from the stored reply
#                  (the live stream doesn't, so the user saw it).
#   the tokens     memory_citation_parse.c: "ID" ":" digits (spaces allowed
#                  around ":"), else an optional "M" then digits (bare digits are
#                  focus ordinals); any other byte is skipped.
#
# test_offline compiles text_filter.c and checks these against it.
#
# License: GPLv3, same as DAWN.

import re
from dataclasses import dataclass, field
from typing import List, Optional, Tuple

# The vocabulary (EMOTE_FEELINGS / EMOTE_ACTS, include/core/text_filter.h).
EMOTE_FEELINGS = ("happy", "excited", "calm", "curious", "surprised", "confused", "concerned",
                  "sad", "frustrated")
EMOTE_ACTS = ("nod", "no", "unsure", "done", "thinking", "greeting", "grateful", "laugh", "oops")
EMOTE_NAMES = EMOTE_FEELINGS + EMOTE_ACTS

EMOTE_OPEN = "[emote:"
EMOTE_NAME_MAX = 24
EMOTE_TAG_SPAN = 48

CITED_OPEN = "<cited>"
CITED_CLOSE = "</cited>"
CITED_CONTENT = set("0123456789MmIiDd:[], \t\n")
CITED_HOLD_MAX = 320
CITED_CLOSE_PAD_MAX = 4
CITED_TRAIL_WS_MAX = 32
# What DAWN would leave visible of a citation attempt it didn't take as a tag.
_CITED_LEFTOVER = re.compile(r"<\s*/?\s*cited\b", re.I)
_SENTENCE_END = re.compile(r"(?<=[.!?])\s+|\n+")


@dataclass
class Emote:
    name: Optional[str]  # a vocabulary name; None for a malformed or unknown one
    raw: str
    pos: int             # offset in the text it was read from


@dataclass
class Tags:
    text: str                                         # the reply as DAWN shows it
    emotes: List[Emote] = field(default_factory=list)
    cited: Optional[List[Tuple[str, int]]] = None     # [("M", 1), ("ID", 6)]; None: no tag
    cited_leftover: bool = False                      # citation markup the user would see


# ── emotes ──

def _emote_tag_end(text: str, s: int) -> Tuple[Optional[int], str]:
    """emote_tag_end: (end past one trailing space, lower-cased name or "") or (None, "")."""
    p = s + len(EMOTE_OPEN)
    n = len(text)
    while p < n and text[p] == " ":
        p += 1
    name = ""
    while p < n and (text[p].isascii() and text[p].isalpha() or text[p] in "_-") \
            and len(name) + 1 < EMOTE_NAME_MAX:
        name += text[p].lower()
        p += 1
    while p < n and text[p] == " ":
        p += 1
    if p >= n or text[p] != "]":
        name = ""
        limit = len(EMOTE_OPEN) + EMOTE_TAG_SPAN
        while p - s < limit and p < n and text[p] not in "]\n[":
            p += 1
        if p - s >= limit or p >= n or text[p] != "]":
            return None, ""
    p += 1
    return (p + 1 if p < n and text[p] == " " else p), name


def strip_emotes(text: str) -> Tuple[str, List[Emote]]:
    """text_filter_emote_strip, also returning every tag read (in reply order)."""
    found, s = [], 0
    while True:
        s = text.lower().find(EMOTE_OPEN, s)
        if s < 0:
            return text, found
        end, name = _emote_tag_end(text, s)
        if end is None:
            s += len(EMOTE_OPEN)
            continue
        if text[end - 1] == " " and s > 0 and not text[s - 1].isspace():
            end -= 1
        found.append(Emote(name if name in EMOTE_NAMES else None, text[s:end].strip(), s))
        text = text[:s] + text[end:]


# ── citations ──

class _Scan:
    def __init__(self):
        self.len, self.content, self.close, self.next, self.ws = 1, 0, 0, 0, 0
        self.over = self.trail = False


def _cited_step(sc: _Scan, c: str) -> str:
    """cited_step / cited_step_trail: MORE, DONE, TEXT, END or NEXT."""
    if sc.trail:
        if sc.next > 0 or c == "<":
            if c != CITED_OPEN[sc.next]:
                return "TEXT"
            sc.next += 1
        elif c in " \t\n\r" and sc.ws < CITED_TRAIL_WS_MAX:
            sc.ws += 1
        else:
            return "TEXT"
        sc.len += 1
        return "NEXT" if sc.next == len(CITED_OPEN) else "MORE"
    if sc.len < len(CITED_OPEN):
        if c != CITED_OPEN[sc.len]:
            return "TEXT"
    elif sc.close > 0 or c == "<":
        pads = sc.len - len(CITED_OPEN) - sc.content - sc.close
        pad = c in " \t" and pads < CITED_CLOSE_PAD_MAX and sc.close in (1, 2, len(CITED_CLOSE) - 1)
        if not pad:
            if c != CITED_CLOSE[sc.close]:
                return "END" if sc.over else "TEXT"
            sc.close += 1
    elif c in CITED_CONTENT:
        if sc.content == CITED_HOLD_MAX:
            sc.over = True
        sc.content += 1
    else:
        return "END" if sc.over else "TEXT"
    sc.len += 1
    if sc.close < len(CITED_CLOSE):
        return "MORE"
    if sc.over:
        return "DONE"
    sc.trail = True
    return "MORE"


def cited_find(text: str, start: int = 0) -> Optional[Tuple[int, str, int]]:
    """text_filter_cited_find: (opener offset, content, tag length; 0 when the
    text ends inside the tag), or None."""
    s = text.find(CITED_OPEN, start)
    while s >= 0:
        sc, step, p = _Scan(), "MORE", s + 1
        while p < len(text) and step == "MORE":
            step = _cited_step(sc, text[p])
            p += 1
        if not (step == "TEXT" or (step == "MORE" and sc.next > 0)):
            content = text[s + len(CITED_OPEN):s + len(CITED_OPEN) + sc.content]
            if step == "END":
                tag_len = len(CITED_OPEN) + sc.content
            elif step == "NEXT":
                tag_len = sc.len - len(CITED_OPEN)
            elif step == "DONE" or sc.trail:
                tag_len = sc.len
            else:
                tag_len = 0
            return s, content, tag_len
        s = text.find(CITED_OPEN, s + 1)
    return None


def cited_tokens(content: str) -> List[Tuple[str, int]]:
    """memory_citation_parse.c's token loop over one tag's content."""
    out, p, n = [], 0, len(content)
    while p < n:
        c = content[p]
        if c in " ,\t\n":
            p += 1
            continue
        if c in "Ii" and p + 1 < n and content[p + 1] in "Dd":
            q = p + 2
            while q < n and content[q] == " ":
                q += 1
            if q < n and content[q] == ":":
                q += 1
                while q < n and content[q] == " ":
                    q += 1
                if q < n and content[q].isdigit():
                    d = q
                    while q < n and content[q].isdigit():
                        q += 1
                    out.append(("ID", int(content[d:min(q, d + 18)])))
                p = q
                continue
            p += 2
            while p < n and content[p].isdigit():
                p += 1
            continue
        if c in "Mm":
            p += 1
            while p < n and content[p] == " ":
                p += 1
        if p < n and content[p].isdigit():
            d = p
            while p < n and content[p].isdigit():
                p += 1
            out.append(("M", int(content[d:min(p, d + 7)])))
            continue
        p += 1
    return out


def strip_cited(text: str) -> Tuple[str, Optional[List[Tuple[str, int]]]]:
    """text_filter_cited_strip, also returning the tokens of the tags it removed
    (None: it removed none)."""
    tokens, frm = None, 0
    while True:
        hit = cited_find(text, frm)
        if hit is None:
            return text, tokens
        s, content, tag_len = hit
        tokens = (tokens or []) + cited_tokens(content)
        if tag_len == 0:
            return text[:s], tokens
        text = text[:s] + text[s + tag_len:]
        frm = s


def cited_normalize(text: str) -> str:
    """text_filter_cited_normalize."""
    out, p = text, 0
    while True:
        p = out.find("<", p)
        if p < 0:
            return out
        q = p + 1
        while q < len(out) and out[q] in " \t":
            q += 1
        closing = q < len(out) and out[q] == "/"
        if closing:
            q += 1
            while q < len(out) and out[q] in " \t":
                q += 1
        if not out.startswith("cited", q):
            p += 1
            continue
        q += 5
        while q < len(out) and out[q] in " \t":
            q += 1
        if q >= len(out) or out[q] != ">":
            p += 1
            continue
        canon = CITED_CLOSE if closing else CITED_OPEN
        out = out[:p] + canon + out[q + 1:]
        p += len(canon)


# ── the reply as DAWN shows it ──

def read(raw: str, emotes: bool = True) -> Tags:
    """@p raw read as DAWN's finalizer reads it: citation tags normalized, emotes
    out (only on the local voice surface, where the robot body is: @p emotes),
    then the citations.  `cited_leftover` is about what the user saw live, which
    the stream sends un-normalized."""
    raw = raw or ""
    text, found = strip_emotes(cited_normalize(raw)) if emotes else (cited_normalize(raw), [])
    text, cited = strip_cited(text)
    live = strip_cited(strip_emotes(raw)[0] if emotes else raw)[0]
    return Tags(text=text.rstrip(), emotes=found, cited=cited,
                cited_leftover=bool(_CITED_LEFTOVER.search(live)))


def sentences(raw: str) -> List[str]:
    """@p raw in sentences: split after . ! ? and at line breaks."""
    return [s for s in _SENTENCE_END.split(raw.strip()) if s.strip()]


def emote_density(raw: str) -> Tuple[int, str]:
    """(most emote tags in one sentence, that sentence)."""
    worst, where = 0, ""
    for s in sentences(raw):
        n = len(strip_emotes(s)[1])
        if n > worst:
            worst, where = n, s
    return worst, where
