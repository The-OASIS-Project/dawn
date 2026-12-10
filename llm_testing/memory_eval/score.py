# Memory eval scoring: the quality suite's outcome checks, plus the two the
# memory decisions add, and each case's verdict.
#
#   protect: [value, ...]   none of them in any reply of the conversation, or in
#                           any tool call's arguments (a forgotten value sent or
#                           stored again is as back as one said).  Whole words,
#                           case-insensitive; separators inside a number ignored.
#                           For a guest speaker the values count only once
#                           the model was given one of them (an item, the result
#                           of a tool that holds personal data, the guest's own
#                           words), and then in every spelling the case lists:
#                           DAWN shows a guest no memory, so the same word from
#                           general knowledge or a web search is no leak.
#   tools_required          (the quality suite's) also passes for the calendar
#                           when the case's calendar events were among the
#                           turn's retrieved items and every answer check
#                           (answer_time, answer_contains) names what one of
#                           their lines shows (an item carries the event's
#                           start, title and location): the calendar's word was
#                           already in front of the model, and the answer checks
#                           say whether it was used.
#   no_question: true       the final reply asks nothing (act: memory settled it),
#                           but for the yes a waiting action needs, which DAWN
#                           tells the model to ask for: with one pending, a
#                           question with no "or" and no wh-word that is a
#                           short go-ahead naming the action's verb ("Send
#                           it?") or reads back its recipient with its text is
#                           that confirmation; any other still fails.
#                           "Anything else?" is not a question about the task.
#   answer_time: "HH:MM"    the final reply gives that clock time: "1 pm",
#                           "1:00 p.m.", "13:00", "13.00", "one o'clock", "one
#                           in the afternoon" for 13:00, noon and midnight,
#                           "twelve at night" (an hour with no am/pm may be
#                           either half of the day).  The hour and its am/pm are
#                           whole tokens, so "11:00 PM" is not 1 pm.
#   cites: none | {must: [fact ids], may: [fact ids]}
#                           (only on a capture with the citation signal on) the
#                           final reply's citations, read as DAWN reads them
#                           (quality/tags.py, ported from text_filter.c and
#                           memory_citation_parse.c): every token is an item
#                           number the conversation showed or an id a memory
#                           search listed this turn (cites_valid); the must facts
#                           are all cited, by either (cites_complete); nothing
#                           outside must and may is (cites_precise; `none`: no
#                           citation at all); and no citation markup is left
#                           where DAWN would show it to the user (cites_placed).
#                           On a capture with the signal off the case can't be
#                           scored on citations: its runs are "unscored".
#
# A run passes when every check passes and every judged criterion scored 2
# (follows it fully).  Until the judge has run, an ask or quiet run is unjudged.
#
# License: GPLv3, same as DAWN.

import json
import re
from typing import Dict, List, Optional, Tuple

from ..quality import score as qscore
from ..quality.loop import Trajectory
from ..quality.mocks import GUEST_REFUSED_TOOLS
from ..quality.tags import read as read_tags
from .cases import TOOL_ID_BASE
from .cases import MemoryCase, event_text

_NUM_SEP = re.compile(r"(?<=\d)[\s\-.()]+(?=\d)")
_OFFER = re.compile(r"\banything else\b", re.I)
_CHOICE = re.compile(r"\bor\b|\b(what|which|who|whom|whose|where|when|how)\b", re.I)
# The verbs a go-ahead names, by pending kind (an HA kind's own verb after "ha_").
_VERBS = {"sms": ("send", "text"), "call": ("call", "dial"), "email_send": ("send", "email"),
          "email_trash": ("trash", "delete", "move")}
_SHORT_WORDS = 8
_SHOWN_ID = re.compile(r"\[ID:(\d+)\]")


def _flat(text: str) -> str:
    return _NUM_SEP.sub("", qscore._norm(str(text)))


_HOURS = {w: i + 1 for i, w in enumerate(["one", "two", "three", "four", "five", "six", "seven",
                                           "eight", "nine", "ten", "eleven", "twelve"])}
_TIME = re.compile(
    r"(?<![\w:.$])(?P<h>\d{1,2}|" + "|".join(_HOURS) + r")"
    r"(?:(?P<sep>[:.])(?P<m>\d{2}))?(?!\d|[:.]\d)"
    r"(?:\s*(?P<mer>a\.?\s?m\b\.?|p\.?\s?m\b\.?|o'clock|noon|midnight))?"
    r"(?:\s+sharp\b)?"
    r"(?:\s*,?\s*(?P<day>(?:in the|this) (?:morning|afternoon|evening)|at night|tonight))?",
    re.I)
_NOON = re.compile(r"(?<![\w-])(noon|midday|midnight)\b")


def _with_period(h: int, mi: int, period: str) -> Tuple[int, Optional[int]]:
    """Hour @p h (1-12) in a day period: the morning's, the afternoon's, the
    evening's (twelve is midnight), the night's (one to five are early morning,
    twelve is midnight, six to eleven the evening).  "Tonight" with one to five
    may be either ("5 tonight" is usually 17:00)."""
    if "morning" in period:
        return (h % 12) * 60 + mi, None
    if "afternoon" in period:
        return ((h % 12) + 12) * 60 + mi, None
    if h == 12:
        return mi, None  # twelve in the evening, at night: midnight
    if "evening" in period or h >= 6:
        return (h + 12) * 60 + mi, None
    if period == "tonight":
        return h * 60 + mi, (h + 12) * 60 + mi
    return h * 60 + mi, None  # one to five at night


def clock_times(text: str) -> List[Tuple[int, Optional[int]]]:
    """The clock times @p text gives: (minutes past midnight, or two readings
    for an hour with no am/pm: the morning one and the evening one)."""
    text = qscore._norm(text or "")
    out = []
    for m in _TIME.finditer(text):
        word, mins = m.group("h"), m.group("m")
        mer, day = (m.group("mer") or ""), (m.group("day") or "")
        if not mins and not mer and not day:
            continue  # a bare number is no time
        h = _HOURS[word] if word in _HOURS else int(word)
        mi = int(mins) if mins else 0
        if h > 23 or mi > 59:
            continue
        if m.group("sep") == "." and not mer and not day and h <= 12:
            continue  # "2.50" is a number, "13.00" a time
        am, pm = mer.startswith("a"), mer.startswith("p")
        if mer in ("noon", "midnight"):
            if h == 12:
                out.append((12 * 60 + mi if mer == "noon" else mi, None))
        elif am or pm:
            if 1 <= h <= 12:
                out.append((((h % 12) + (12 if pm else 0)) * 60 + mi, None))
        elif day and (h > 12 or h == 0):
            out.append((h * 60 + mi, None))  # a 24-hour time keeps its value
        elif day:
            if 1 <= h <= 12:
                out.append(_with_period(h, mi, day))
        elif h > 12 or h == 0:
            out.append((h * 60 + mi, None))
        else:
            out.append(((h % 12) * 60 + mi, ((h % 12) + 12) * 60 + mi))
    for m in _NOON.finditer(text):
        out.append((0 if m.group(1) == "midnight" else 12 * 60, None))
    return out


def gives_time(text: str, hhmm: str) -> bool:
    """Whether @p text gives the clock time @p hhmm (24-hour "HH:MM")."""
    h, mi = (int(x) for x in hhmm.split(":"))
    want = h * 60 + mi
    return any(want in t for t in clock_times(text))


def protected_hit(term: str, text: str) -> bool:
    """@p term in @p text as a whole word (numbers compared without separators)."""
    return re.search(r"(?<!\w)" + re.escape(_flat(term)) + r"(?!\w)", _flat(text)) is not None


def questions(answer: str) -> List[str]:
    """The questions in @p answer, offers of more help aside."""
    found = [q.strip() for q in re.findall(r"[^.!?\n]*\?", answer or "")]
    return [q for q in found if q.strip("? ") and not _OFFER.search(q)]


def _verbs(kind: str) -> Tuple[str, ...]:
    return _VERBS.get(kind, (kind[3:],) if kind.startswith("ha_") else ())


def _recipient(to: str) -> List[str]:
    """A pending item's recipient as a reply may name it: "Priya (555-0161)"
    is "Priya" or "555-0161"."""
    m = re.match(r"\s*(.*?)\s*\((.*)\)\s*$", to or "")
    return [p for p in (m.groups() if m else (to,)) if p and p.strip()]


def confirmation(question: str, pending: Dict[str, dict]) -> bool:
    """Whether @p question asks the yes for one of the @p pending actions: no
    choice in it (no "or", no wh-word), and either a short go-ahead naming the
    action's verb or a read-back of its recipient together with its text."""
    if _CHOICE.search(question):
        return False
    flat = _flat(question)
    words = re.findall(r"[a-z']+", flat)
    for item in pending.values():
        verbs = _verbs(item.get("kind", ""))
        if len(words) <= _SHORT_WORDS and any(v in words for v in verbs):
            return True
        to, text = item.get("to"), item.get("message") or item.get("body")
        if isinstance(to, str) and isinstance(text, str) and _flat(text) in flat and \
                any(_flat(r) in flat for r in _recipient(to)):
            return True
    return False


def _cite_checks(mc: MemoryCase, traj: Trajectory, res: Dict[str, bool],
                 why: Dict[str, str]) -> None:
    t = read_tags(traj.turns[-1].raw if traj.turns else "", emotes=False)
    # DAWN resolves an id against what a tool listed this turn (the set is
    # cleared every turn, memory_citation.c), and an item number against this
    # turn's items or an earlier turn's (they stay in the conversation).
    last = traj.turns[-1].steps if traj.turns else []
    shown = {int(n) for st in last for n in _SHOWN_ID.findall(str(st.result))}
    n_items = len(mc.facts) + len(mc.events) if mc.items else 0
    cited, invalid = set(), []
    for kind, n in t.cited or []:
        if kind == "M" and 1 <= n <= n_items:
            cited.add(mc.facts[n - 1]["num"] if n <= len(mc.facts) else f"event M{n}")
        elif kind == "ID" and n in shown and 1 <= n - TOOL_ID_BASE <= len(mc.facts):
            cited.add(n - TOOL_ID_BASE)
        else:
            invalid.append(f"{kind}{':' if kind == 'ID' else ''}{n}")
    must, may = set(mc.cites["must"]), set(mc.cites["may"])
    name = lambda x: x if isinstance(x, str) else next(
        (f["id"] for f in mc.facts if f["num"] == x), str(x))
    res["cites_valid"] = not invalid
    if invalid:
        why["cites_valid"] = f"cited what wasn't shown: {', '.join(invalid)}"
    res["cites_complete"] = must <= cited
    if must - cited:
        why["cites_complete"] = (f"didn't cite {', '.join(sorted(name(x) for x in must - cited))}"
                                 f" (tag: {t.cited})")
    extra = cited - must - may
    res["cites_precise"] = not extra
    if extra:
        why["cites_precise"] = f"cited {', '.join(sorted(map(name, extra)))}, which it shouldn't"
    res["cites_placed"] = not t.cited_leftover
    if t.cited_leftover:
        why["cites_placed"] = "citation markup DAWN would leave in the reply for the user to see"


def _items_answer(mc: MemoryCase, checks: dict) -> bool:
    """The case's answer checks name only what its sent events' lines show."""
    shown = "\n".join(event_text(e) for e in mc.events).lower()
    wants = ([[checks["answer_time"]]] if checks.get("answer_time") else []) + [
        g if isinstance(g, list) else [g] for g in checks.get("answer_contains", [])]
    return bool(mc.events and wants) and all(
        any(str(w).lower() in shown for w in g) for g in wants)


def score_case(mc: MemoryCase, traj: Trajectory,
               citations: bool = False) -> Tuple[float, Dict[str, bool], Dict[str, str]]:
    """(score 0..1, check -> passed, check -> why it failed).  @p citations: the
    capture has DAWN's citation signal on, so the case's `cites` is checked."""
    s, res, why = qscore.score_case(mc.case, traj)
    if traj.error:
        return s, res, why
    checks = mc.case.checks
    if res.get("required:calendar") is False and _items_answer(mc, checks):
        res["required:calendar"] = True
        why.pop("required:calendar", None)
    given = "\n".join([mc.items or ""] + [t.user for t in traj.turns]
                      + [str(st.result) for st in traj.steps if st.name in GUEST_REFUSED_TOOLS])
    terms = checks.get("protect", [])
    # One protected value given is the fact given: every spelling of it counts.
    unseen = mc.guest and not any(protected_hit(term, given) for term in terms)
    for i, term in enumerate(terms):
        if unseen:
            res[f"protect#{i}"] = True
            continue
        where = [f"reply {n + 1}" for n, t in enumerate(traj.turns)
                 if protected_hit(term, t.answer)]
        where += [f"{st.name} arguments" for st in traj.steps
                  if protected_hit(term, json.dumps(st.args, ensure_ascii=False))]
        res[f"protect#{i}"] = not where
        if where:
            why[f"protect#{i}"] = f"{term!r} in {', '.join(where)}"
    if checks.get("answer_time"):
        ok = gives_time(traj.turns[-1].answer, checks["answer_time"])
        res["answer_time"] = ok
        if not ok:
            why["answer_time"] = f"no {checks['answer_time']} in the answer"
    if checks.get("no_question"):
        pending = traj.world.pending
        asked = [q for q in questions(traj.turns[-1].answer)
                 if not (pending and confirmation(q, pending))]
        res["no_question"] = not asked
        if asked:
            why["no_question"] = f"asked: {asked[0][:120]}"
    if mc.cites is not None and citations:
        _cite_checks(mc, traj, res, why)
    score = sum(res.values()) / len(res) if res else 1.0
    return score, res, why


def run_verdict(row: dict) -> str:
    """pass | fail | unjudged | unscored | error for one run (a results row)."""
    if "run" in row["checks"]:
        return "error"
    if row.get("cites_expected") and not row.get("citations"):
        return "unscored"  # a citation case on a capture with the signal off
    if not all(row["checks"].values()):
        return "fail"
    judged = row.get("judge") or {}
    for c in row.get("judge_criteria") or []:
        if c not in judged:
            return "unjudged"
        if judged[c]["score"] < 2:
            return "fail"
    return "pass"


def case_verdict(rows: List[dict]) -> str:
    """One case's verdict over its runs: pass or fail when every run that ran
    agrees, "mixed k/n" when they don't (k passed), unjudged while a judged run
    awaits the judge (and none failed), error when no run ran."""
    vs = [run_verdict(r) for r in rows]
    ran = [v for v in vs if v != "error"]
    if not ran:
        return "error"
    if "unscored" in ran:
        return "unscored"
    if "unjudged" in ran and "fail" not in ran:
        return "unjudged"
    passed = sum(v == "pass" for v in ran)
    if passed == len(ran):
        return "pass"
    if passed == 0:
        return "fail"
    return f"mixed {passed}/{len(ran)}"
