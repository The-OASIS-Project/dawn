# The tool loop: run one case's scripted turns against a captured request,
# answering tool calls from the case's mocked world until each turn's final
# text, as DAWN's own loop does (up to LLM_TOOLS_MAX_ITERATIONS calls a turn).
#
# License: GPLv3, same as DAWN.

import json
from dataclasses import dataclass, field
from datetime import datetime
from typing import Dict, List, Optional

from . import providers, tags
from .capture import Capture, add_expression_directive, instantiate, user_message
from .mocks import CONTEXT_TAG_RE, World, frame_third_party

# include/llm/llm_tools.h LLM_TOOLS_MAX_ITERATIONS.
MAX_ITERATIONS = 8


@dataclass
class Step:
    name: str
    args: dict
    result: str
    bad_args: bool = False


@dataclass
class TurnResult:
    user: str
    steps: List[Step] = field(default_factory=list)
    answer: str = ""  # as DAWN shows it: emote and citation tags removed
    raw: str = ""     # the model's reply as sent, tags and all
    # Every text the turn showed, in order: what a model writes before its tool
    # calls is streamed to the user as its own message (llm_tool_loop.c), then
    # the final reply.  Raw, tags and all.
    texts: List[str] = field(default_factory=list)
    ttft_s: Optional[float] = None  # turn start to the first visible answer text
    total_s: float = 0.0
    requests: int = 0
    error: str = ""


@dataclass
class Trajectory:
    turns: List[TurnResult] = field(default_factory=list)
    usage: Dict[str, int] = field(default_factory=lambda: {"input": 0, "output": 0,
                                                           "cache_read": 0, "cache_write": 0})
    world: World = None

    @property
    def steps(self) -> List[Step]:
        return [s for t in self.turns for s in t.steps]

    @property
    def error(self) -> str:
        return next((t.error for t in self.turns if t.error), "")


def _strip_tags(obj, emotes: bool):
    """Remove emote and citation tags from the reply text in assistant items, in
    place, as DAWN stores a reply: text blocks and an assistant message's string
    content only.  Thinking blocks (signed) and tool calls' arguments are left
    as they are."""
    if isinstance(obj, list):
        for v in obj:
            _strip_tags(v, emotes)
    elif isinstance(obj, dict):
        if obj.get("type") in ("text", "output_text") and isinstance(obj.get("text"), str):
            obj["text"] = tags.read(obj["text"], emotes).text
        content = obj.get("content")
        if obj.get("role") == "assistant" and isinstance(content, str):
            obj["content"] = tags.read(content, emotes).text
        elif isinstance(content, list):
            _strip_tags(content, emotes)


def run_case(template: Capture, turns: List[str], world: World, now: datetime,
             keys: Dict[str, str], items: Optional[str] = None,
             reachy: bool = False, later_items: Optional[Dict[int, str]] = None) -> Trajectory:
    """Run @p turns through the model in @p template, against @p world.  @p items
    is the first turn's retrieved-items block (later turns' items are already
    in the conversation, so DAWN doesn't send them again).  @p reachy: the robot
    body is online, so DAWN's expression directive goes with the request (and,
    as on the local surface, emote tags are stripped from what's stored).
    @p later_items: turn index -> the block DAWN sends with that later turn (an
    item retrieved again: "[still relevant: M2]")."""
    traj = Trajectory(world=world)
    body = None
    tag = None  # the conversation's tag, read once from the request
    for i, text in enumerate(turns):
        tr = TurnResult(user=text)
        traj.turns.append(tr)
        world.turn = i
        if i == 0:
            body = instantiate(template, text, now, items)
            if reachy:
                add_expression_directive(body, template.path)
        else:
            shape = template.followup or template
            providers.append_user(template, body, user_message(
                shape, text, now, (later_items or {}).get(i)))
        for it in range(MAX_ITERATIONS + 1):
            if it == MAX_ITERATIONS:
                # DAWN's last call: the tools stay, none may be called.
                body["tool_choice"] = ({"type": "none"} if template.provider == "claude"
                                       else "none")
            reply = providers.send(template, body, keys)
            tr.requests += 1
            if tr.ttft_s is None and reply.first_text_s is not None:
                tr.ttft_s = tr.total_s + reply.first_text_s
            tr.total_s += reply.total_s
            for k in traj.usage:
                traj.usage[k] += reply.usage.get(k, 0)
            if reply.error:
                tr.error = reply.error
                return traj
            if reply.text and reply.text.strip():
                tr.texts.append(reply.text)
            if not reply.calls or it == MAX_ITERATIONS:
                # On the forced-text call a model that still calls tools gets
                # its text taken as the answer; the calls don't run.
                tr.raw = reply.text
                tr.answer = tags.read(reply.text, reachy).text
                # DAWN stores the reply with its tags removed, so the next turn
                # sees it that way too.
                _strip_tags(reply.assistant_items, reachy)
                providers.append_answer(template, body, reply)
                break
            results = {}
            if tag is None:
                m = CONTEXT_TAG_RE.search(json.dumps(body))
                tag = m.group(1) if m else ""
            for c in reply.calls:
                res = frame_third_party(c.name, c.args, world.call(c.name, c.args), tag)
                results[c.id] = res
                tr.steps.append(Step(c.name, c.args, res, c.bad_args))
            providers.append_results(template, body, reply, results)
        body.pop("tool_choice", None)
    return traj
