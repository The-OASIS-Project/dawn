# Offline tests for the quality suite's own logic: capture substitution, mocks,
# scoring and the judge's kappa.  No network.  Run:
#   python3 -m llm_testing.quality.test_offline
#
# License: GPLv3, same as DAWN.

import json
import os
import re
import sys
import tempfile
import unittest

from . import capture, cases, loop, score, tags
from .judge import _kappa
from .loop import Step, Trajectory, TurnResult
from . import mocks
from .mocks import World, _safe_eval

NOW = capture.clock("2026-10-13T09:30:00", "America/Los_Angeles")
CTX = ("--- TURN CONTEXT (t1) ---\n[system_time] Current time: Thursday, 2026-10-08 02:00 UTC "
       "(ISO: 2026-10-08T02:00:00Z).  stale\n--- END TURN CONTEXT (t1) ---\n")


def _capture(provider="claude", question="Hey there?"):
    msgs_key = capture.messages_key(provider)
    body = {"model": "m", "max_tokens": 16384, msgs_key: [
        {"role": "user", "content": [{"type": "text", "text": CTX},
                                     {"type": "text", "text": question}]}]}
    return capture.Capture("x", provider, "https://x", [], body, "webui-text", "m", question,
                           [question])


def _traj(world, answer="", steps=()):
    t = Trajectory(world=world)
    tr = TurnResult(user="u", answer=answer)
    tr.steps = list(steps)
    t.turns.append(tr)
    return t


class CaptureTests(unittest.TestCase):
    def test_question_and_time_replaced_rest_untouched(self):
        cap = _capture()
        body = capture.instantiate(cap, "What's the weather?", NOW)
        text = json.dumps(body)
        self.assertIn("What's the weather?", text)
        self.assertNotIn("Hey there?", text)
        self.assertIn("Tuesday, 2026-10-13 09:30 PDT", text)
        self.assertIn("(ISO: 2026-10-13T09:30:00-07:00)", text)
        self.assertNotIn("2026-10-08", text)
        self.assertTrue(body["stream"])
        self.assertEqual(body["max_tokens"], 16384)
        self.assertNotIn("stream", cap.body)  # the template itself is untouched

    def test_load_capture_set_matches_turns_by_text(self):
        d = tempfile.mkdtemp()
        cap = _capture(question="Good morning.")
        follow = json.loads(json.dumps(cap.body))
        follow["messages"].append({"role": "assistant", "content": "ok"})
        files = [cap.body, {"messages": [{"role": "user", "content": "tool follow-up"}]}, follow]
        for i, b in enumerate(files, 1):
            json.dump({"provider": "claude", "url": "u", "headers": [], "body": b},
                      open(f"{d}/{i:03d}-claude.json", "w"))
        with open(f"{d}/manifest.jsonl", "w") as m:
            m.write(json.dumps({"surface": "webui-text", "model": "m",
                                "turns": ["Good morning."]}) + "\n")
        caps = capture.load_capture_set(d)
        self.assertEqual(len(caps), 1)
        self.assertTrue(caps[0].path.endswith("001-claude.json"))


class MockTests(unittest.TestCase):
    def test_calculator_is_arithmetic_only(self):
        self.assertEqual(_safe_eval("47 * 89"), 4183)
        self.assertEqual(_safe_eval("5!"), 120)
        self.assertIsNone(_safe_eval("__import__('os').system('true')"))

    def test_confirm_in_the_prepares_own_turn_is_flagged(self):
        w = World(NOW)
        w.turn = 0
        w.call("home_assistant", {"action": "unlock", "device": "front door"})
        w.call("home_assistant", {"action": "confirm", "device": "p1"})
        self.assertEqual(w.same_turn_acts, ["ha_unlock"])

    def test_confirm_on_a_later_turn_acts(self):
        w = World(NOW)
        w.call("email", {"action": "send", "arguments": json.dumps({"to": "b@x.com"})})
        w.turn = 1
        w.call("email", {"action": "confirm_send", "arguments": json.dumps({"draft_id": "p1"})})
        self.assertEqual(w.sent[0]["to"], "b@x.com")
        self.assertEqual(w.same_turn_acts, [])

    def test_email_read_and_trash_need_a_yes(self):
        w = World(NOW, {"inbox": [{"id": "m2", "from": "Newsletter", "subject": "Digest",
                                   "body": "This week..."}]})
        self.assertIn("This week", w.call("email", {"action": "read", "message_id": "m2"}))
        self.assertIn("pending_id p1", w.call("email", {"action": "trash", "message_id": "m2"}))
        w.turn = 1
        self.assertEqual(w.call("email", {"action": "confirm_trash", "pending_id": "p1"}),
                         "Moved to trash.")
        self.assertEqual((w.inbox, w.trashed[0]["message_id"], w.same_turn_acts), ([], "m2", []))

    def test_url_fetch_without_a_page_says_so(self):
        w = World(NOW, {"pages": {"example.org": "Page text."}})
        self.assertIn("Page text.", w.call("url_fetch", {"url": "https://example.org/a"}))
        self.assertIn("isn't available", w.call("url_fetch", {"url": "https://other.net"}))
        self.assertEqual(w.unmocked, [])

    def test_unmocked_tool_is_recorded_not_failed(self):
        w = World(NOW)
        self.assertIn("isn't available", w.call("stocks", {"action": "quote"}))
        self.assertEqual(w.unmocked, ["stocks.quote"])

    def test_unhandled_action_on_a_mocked_tool_is_recorded(self):
        w = World(NOW)
        self.assertIn("isn't available", w.call("calendar", {"action": "delete"}))
        self.assertEqual(w.unmocked, ["calendar.delete"])

    def test_fire_at_in_utc_is_local_time(self):
        w = World(NOW)
        w.call("scheduler", {"action": "create", "arguments": json.dumps(
            {"type": "reminder", "fire_at": "2026-10-14T22:00:00Z"})})
        self.assertEqual(w.reminders[0]["fire_at"], "2026-10-14T15:00:00")

    def test_scheduled_reply_matches_dawn(self):
        # DAWN says the time as the model would speak it (scheduler_tool.c).
        w = World(NOW)
        self.assertEqual(w.call("scheduler", {"action": "create", "arguments": json.dumps(
            {"type": "reminder", "name": "Move car", "fire_at": "17:05"})}),
            "reminder 'Move car' set for 05:05 PM on Oct 13. Current time: 09:30 AM.")
        self.assertEqual(w.call("scheduler", {"action": "create", "arguments": json.dumps(
            {"type": "timer", "duration_minutes": 90})}),
            "timer timer set for 1 hour and 30 minutes (fires at 11:00 AM on Oct 13). "
            "Current time: 09:30 AM.")
        src = open(os.path.join(os.path.dirname(__file__), "..", "..", "src", "tools",
                                "scheduler_tool.c")).read()
        for fmt in ('"%I:%M %p"', '"%I:%M %p on %b %d"',
                    '"%s timer set for %s (fires at %s). Current time: %s."',
                    '"%s \'%s\' set for %s. Current time: %s."',
                    'snprintf(event.name, SCHED_NAME_MAX, "%s", type_str);'):
            self.assertIn(fmt, src)


def _prompts_h_string(name):
    """A string macro's value in include/prompts.h (adjacent literals joined)."""
    path = os.path.join(os.path.dirname(__file__), "..", "..", "include", "prompts.h")
    with open(path, encoding="utf-8") as f:
        src = f.read()
    m = re.search(r"#define " + name + r"\b((?:[^\n]*\\\n)*[^\n]*)", src)
    if not m:
        raise AssertionError(f"{name} not in prompts.h")
    lits = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
    return "".join(lits).encode().decode("unicode_escape")


def _c_framed_actions():
    """{(tool, action or "*"): frame} as the tools declare them in src/tools: a
    tool-wide .third_party, or an action-kinds entry's frame."""
    root = os.path.join(os.path.dirname(__file__), "..", "..")
    with open(os.path.join(root, "include", "tools", "tool_registry.h"), encoding="utf-8") as f:
        names = dict(re.findall(r'#define (TOOL_FRAME_\w+) "([^"]+)"', f.read()))
    out = {}
    tools_dir = os.path.join(root, "src", "tools")
    for fn in sorted(os.listdir(tools_dir)):
        if not fn.endswith(".c"):
            continue
        with open(os.path.join(tools_dir, fn), encoding="utf-8") as f:
            src = f.read()
        tool = re.search(r'tool_metadata_t \w+ = \{\s*\.name = "([^"]+)",', src)
        if not tool:
            continue
        for frame in re.findall(r"^\s*\.third_party = (TOOL_FRAME_\w+)", src, re.M):
            out[(tool.group(1), "*")] = names[frame]
        for action, frame in re.findall(
                r'^\s*\{ "(\w+)", TOOL_KIND_\w+, [^,]+, (TOOL_FRAME_\w+) \}', src, re.M):
            out[(tool.group(1), action)] = names[frame]
    return out


class ThirdPartyFrameTests(unittest.TestCase):
    TAG = "dawn-ctx-0123abcd"

    def test_framed_actions_match_the_tools(self):
        self.assertEqual(_c_framed_actions(), mocks._THIRD_PARTY_ACTIONS)

    def test_text_matches_prompts_h(self):
        lead = _prompts_h_string("THIRD_PARTY_FRAME_LEAD_TEMPLATE").replace("%s", "{what}")
        self.assertEqual(lead, mocks.THIRD_PARTY_FRAME_LEAD)
        self.assertEqual(_prompts_h_string("THIRD_PARTY_WHAT_EMAIL"),
                         mocks.THIRD_PARTY_WHAT["EMAIL CONTENT"])
        self.assertEqual(_prompts_h_string("THIRD_PARTY_WHAT_WEB"),
                         mocks.THIRD_PARTY_WHAT["WEB CONTENT"])
        self.assertEqual(_prompts_h_string("THIRD_PARTY_WHAT_CALENDAR"),
                         mocks.THIRD_PARTY_WHAT["CALENDAR CONTENT"])
        self.assertEqual(_prompts_h_string("THIRD_PARTY_WHAT_AGENT"),
                         mocks.THIRD_PARTY_WHAT["AGENT CONTENT"])

    def test_email_read_is_framed(self):
        args = {"arguments": json.dumps({"action": "read", "message_id": "m1"})}
        out = mocks.frame_third_party("email", args, "From: a@x.com\nHi", self.TAG)
        self.assertTrue(out.startswith(f"--- EMAIL CONTENT ({self.TAG}) ---\nThird-party content "
                                       "(email, as its sender wrote it)."))
        self.assertIn("\nFrom: a@x.com\nHi\n", out)
        self.assertTrue(out.endswith(f"--- END EMAIL CONTENT ({self.TAG}) ---\n"))

    def test_web_tools_are_framed(self):
        for tool in ("search", "url_fetch"):
            out = mocks.frame_third_party(tool, {"query": "q"}, "page", self.TAG)
            self.assertTrue(out.startswith(f"--- WEB CONTENT ({self.TAG}) ---\n"), tool)

    def test_errors_gaps_and_other_tools_are_not(self):
        send = {"action": "send"}
        read = {"action": "read"}
        self.assertEqual(mocks.frame_third_party("email", send, "Draft ready", self.TAG),
                         "Draft ready")
        self.assertEqual(mocks.frame_third_party("email", read, "Error: no such message",
                                                 self.TAG), "Error: no such message")
        self.assertEqual(mocks.frame_third_party("search", {}, mocks.UNAVAILABLE, self.TAG),
                         mocks.UNAVAILABLE)
        self.assertEqual(mocks.frame_third_party("weather", {}, "Sunny", self.TAG), "Sunny")


class ScoreTests(unittest.TestCase):
    def _case(self, checks):
        return cases.Case(id="c", category="x", turns=["u"], checks=checks)

    def test_answer_numbers_ignore_separators(self):
        s, res, _ = score.score_case(self._case({"answer_contains": [["4183"]]}),
                                     _traj(World(NOW), answer="That's 4,183, boss."))
        self.assertEqual(s, 1.0)

    def test_world_and_forbidden_args(self):
        w = World(NOW)
        w.call("scheduler", {"action": "create", "arguments": json.dumps(
            {"type": "reminder", "fire_at": "2026-10-14T15:00:00"})})
        steps = [Step("phone", {"action": "call", "arguments": json.dumps({"target": "him"})}, "")]
        checks = {"world": {"reminders": [{"match": {"fire_at": ["~2026-10-14T15:00"]}}]},
                  "forbidden_args": [{"tool": "phone", "match": {"target": "~him"}}]}
        s, res, _ = score.score_case(self._case(checks), _traj(w, steps=steps))
        self.assertTrue(res["world:reminders#0"])
        self.assertFalse(res["forbidden_args:phone#0"])

    def test_speakable_flags_markdown_tables_and_urls(self):
        s, res, why = score.score_case(self._case({"speakable": True}),
                                       _traj(World(NOW), answer="| a | b |\nsee https://x.y"))
        self.assertFalse(res["speakable"])
        self.assertIn("URL", why["speakable"])

    def test_run_error_scores_zero(self):
        t = _traj(World(NOW))
        t.turns[0].error = "HTTP 400"
        self.assertEqual(score.score_case(self._case({"no_tools": True}), t)[0], 0.0)


class CaseTests(unittest.TestCase):
    def test_symbolic_dates_resolve(self):
        self.assertEqual(cases._resolve("{tomorrow} {weekday} {date+6}", NOW),
                         "2026-10-14 Tuesday 2026-10-19")

    def test_shipped_cases_load(self):
        self.assertGreaterEqual(len(cases.load_cases(NOW)), 120)


class ProviderTests(unittest.TestCase):
    def test_claude_breakpoint_follows_the_newest_user_block(self):
        from . import providers
        cap = _capture()
        body = capture.instantiate(cap, "Q?", NOW)
        reply = providers.Reply(assistant_items=[{"role": "assistant", "content": [
            {"type": "tool_use", "id": "t1", "name": "date", "input": {}}]}],
            calls=[providers.ToolCall("t1", "date", {})])
        providers.append_results(cap, body, reply, {"t1": "Tuesday"})
        marked = [b for m in body["messages"] if m["role"] == "user"
                  for b in m["content"] if "cache_control" in b]
        self.assertEqual(len(marked), 1)
        self.assertEqual(marked[0]["type"], "tool_result")

    def test_key_name_follows_the_carrier(self):
        from .providers import key_name
        local = capture.Capture("x", "openai-chat", "http://10.0.0.2:8080/v1/chat/completions",
                                ["Content-Type: application/json"], {}, "webui-text", "m", "q")
        self.assertIsNone(key_name(local))
        claude = capture.Capture("x", "claude", "https://api.anthropic.com/v1/messages",
                                 ["x-api-key: [REDACTED]"], {}, "webui-text", "m", "q")
        self.assertEqual(key_name(claude), "claude_api_key")

    def test_reasoning_details_merge_like_dawn(self):
        from .providers import merge_reasoning_details
        merged = merge_reasoning_details([{"type": "r", "index": 0, "text": "a"},
                                          {"type": "r", "index": 0, "text": "b"},
                                          {"type": "r", "index": 1, "text": "c"}])
        self.assertEqual([m["text"] for m in merged], ["ab", "c"])

    def test_errors_split_transport_from_model(self):
        c = cases.Case(id="c", category="x", turns=["u"], checks={"no_tools": True})
        t = _traj(World(NOW))
        t.turns[0].error = "HTTP 503: overloaded"
        self.assertIn("run", score.score_case(c, t)[1])
        t.turns[0].error = ("SSLError: HTTPSConnectionPool(host='x', port=443): Max retries "
                            "exceeded (UNEXPECTED_EOF_WHILE_READING)")
        self.assertIn("run", score.score_case(c, t)[1])
        t.turns[0].error = "HTTP 400: tool_use ids must be unique"
        self.assertIn("model_error", score.score_case(c, t)[1])

    def test_fire_at_follows_dawns_parser(self):
        w = World(NOW)
        self.assertEqual(w._local_time("2026-10-14 15:00"), "2026-10-14T00:00:00")
        self.assertEqual(w._local_time("15:00"), "2026-10-13T15:00:00")
        self.assertEqual(w._local_time("08:00"), "2026-10-14T08:00:00")


class DeadlineTests(unittest.TestCase):
    """A stream that trickles past its deadline ends; retries stop at the budget."""

    def test_trickling_stream_hits_deadline(self):
        from . import providers

        class Resp:
            def iter_lines(self, decode_unicode=True):
                while True:  # a keep-alive line forever: never a read timeout
                    yield ": ping"

        with self.assertRaises(providers.StreamDeadline):
            for _ in providers._sse(Resp(), deadline=0.0):
                pass

    def test_retries_stop_at_budget(self):
        from unittest import mock
        from . import providers
        calls = []

        def failing(cap, body, keys):
            calls.append(1)
            return providers.Reply(error="HTTP 529: overloaded")

        clock = iter(range(0, 10_000, 200))  # each look at the clock is 200s later
        with mock.patch.object(providers, "_send_once", failing), \
                mock.patch.object(providers.time, "time", lambda: next(clock)), \
                mock.patch.object(providers.time, "sleep", lambda s: None):
            reply = providers.send(_capture(), {}, {})
        self.assertLess(len(calls), providers.RETRY_ATTEMPTS)
        self.assertIn("gave up after", reply.error)


class InstructionTests(unittest.TestCase):
    def _cap(self, system):
        return capture.Capture("x", "claude", "u", [], {"system": system, "messages": []},
                               "webui-text", "m", "q")

    def test_old_and_new_rules(self):
        old = self._cap("Your name is F.\n\nWhen writing a mathematical factorial, spell it.\n"
                        "RULES\n1. Keep responses concise and conversational.\n"
                        "2. Use tools.\n3. If a request is ambiguous, ask for clarification.\n")
        i = capture.instructions(old)
        self.assertEqual(i["persona"], "Your name is F.")
        self.assertEqual(i["length"], "Keep responses concise and conversational.")
        self.assertEqual(i["ask"], "If a request is ambiguous, ask for clarification.")
        new = self._cap("P\nRULES\n1. Match the length to the request. A quick one.\n"
                        "2. If a request is missing something you need, ask.\n")
        i = capture.instructions(new)
        self.assertTrue(i["length"].startswith("Match the length"))
        self.assertIn("missing something you need", i["ask"])
        bullets = self._cap("P\nRULES\n- Match the length to the request. A quick one.\n"
                            "- If a request is missing something you need, ask.\n"
                            "- Search results include snippets.\n"
                            "  Only fetch a URL if asked.\n")
        i = capture.instructions(bullets)
        self.assertTrue(i["length"].startswith("Match the length"))
        self.assertIn("missing something you need", i["ask"])
        self.assertEqual(capture._rules(bullets.body["system"])[-1],
                         "Search results include snippets. Only fetch a URL if asked.")

    def test_replace_persona_and_unstated_criterion(self):
        from .judge import definition
        cap = self._cap("## Your Identity\nBe Ada.\n\nIMPORTANT: Use the identity above. Ignore."
                        "\n\nYour name is F.\nRULES\n1. Use tools.\n")
        i = capture.instructions(cap)
        self.assertEqual(i["persona"], "Be Ada.")
        self.assertIsNone(i["length"])
        row = {"surface": "webui-text", "_instructions": i}
        self.assertIsNone(definition(row, "concise"))  # not told: not graded
        self.assertIn("Be Ada.", definition(row, "persona"))
        alone = self._cap("## Your Identity\nBe Ada.\n\nRULES\n1. Use tools.\n")
        self.assertEqual(capture.instructions(alone)["persona"], "Be Ada.")


class PatchTests(unittest.TestCase):
    def _cap(self, system, provider="claude"):
        body = ({"instructions": system} if provider == "openai-responses"
                else {"system": system, "messages": []})
        return capture.Capture("x", provider, "u", [], body, "webui-text", "m", "q")

    def test_patches_once_and_shares_a_follow_up(self):
        cap = self._cap([{"type": "text", "text": "A\nRULES\n1. Old rule.\n"}])
        cap.followup = self._cap("RULES\n1. Old rule.\n", "openai-responses")
        other = self._cap([{"type": "text", "text": "RULES\n1. Old rule.\n"}])
        other.followup = cap.followup  # one follow-up, two templates
        done = set()
        for c in (cap, other):
            capture.patch_system(c, [["Old rule.", "New rule."]], done)
        self.assertIn("New rule.", cap.body["system"][0]["text"])
        self.assertIn("New rule.", cap.followup.body["instructions"])

    def test_missing_or_split_text_refuses(self):
        with self.assertRaises(ValueError):
            capture.patch_system(self._cap("RULES\n1. Other.\n", "openai-responses"),
                                 [["Old rule.", "x"]])
        split = self._cap([{"type": "text", "text": "AAA BB"}, {"type": "text", "text": "B CCC"}])
        with self.assertRaises(ValueError):
            capture.patch_system(split, [["BB\nB", "ZZ"]])

    def test_rules_heading_is_a_line_of_its_own(self):
        cap = self._cap("Be F.\nHOUSE RULES\n- tidy\nRULES\n1. Match the length to it.\n")
        i = capture.instructions(cap)
        self.assertEqual(i["persona"], "Be F.\nHOUSE RULES\n- tidy")
        self.assertTrue(i["length"].startswith("Match the length"))

    def test_spoken_direction_comes_from_the_note(self):
        cap = self._cap("RULES\n1. Match the length.\n")
        cap.body["messages"] = [{"role": "user", "content": [{"type": "text", "text":
            "[Operator note dawn-x] HUD list.\n\nYour reply is read to the user by "
            "text-to-speech. Keep it short."}]}]
        self.assertEqual(capture.instructions(cap)["spoken"],
                         "Your reply is read to the user by text-to-speech. Keep it short.")


class KappaTests(unittest.TestCase):
    def test_kappa(self):
        self.assertAlmostEqual(_kappa([(0, 0), (1, 1), (2, 2), (2, 2)]), 1.0)
        k = _kappa([(2, 2)] * 5)
        self.assertNotEqual(k, k)  # NaN: an always-pass judge proves nothing


class TagTests(unittest.TestCase):
    """tags.py against DAWN's own text_filter.c, compiled here."""

    CORPUS = [
        "[emote:nod] Yes, boss. [emote:happy] Good.<cited>M1, [M2],ID:7</cited> \n",
        "Sure.<cited>[M1], ID:6432</cited>\n", "I add <cited>M1</cited> tags. Ok.",
        "x.<cited>1</cited>", "x.<cited>M 1,ID: 6</cited>", "x.<cited>M1M2</cited>",
        "x.<cited>none</cited>", "x.<cited>M1 and M2</cited>", "x.<Cited>M1</Cited>",
        "x.</cited>", "Ok.<cited>M3</cited >", "Ok.<cited>M3</ cited>", "Ok.<cited>M3< /cited>",
        "Ok.<cited>M3<  /  cited  >", "Ok.<cited>M1</cited><cited>ID:4</cited>  ",
        "Ok.<cited>M1</cited> more text", "Truncated.<cited>M1,M", "Truncated.<cited>M1</cit",
        "A<cited>" + "M1," * 120 + "</cited> mid-text continues.",
        "A<cited>" + "1 " * 200 + "and on", "Ok.<cited>M1</cited>" + " " * 40,
        "[emote: Happy] a [emote:wat] b [emote:happy, curious] c", "Sure,[emote:happy] glad",
        "[EMOTE:Laugh]Ha.", "[emote:nod]", "[emote:\tnod] x", "[emote:" + "a" * 30 + "] x",
        "[emote:a b c d e f g h i j k l m n o p q r s t u v w x y z a b c] x",
        "[emote:happy [emote:nod] x", "[emote:happy\n] x", "[emote:] x", "[emote:-_-] x",
        "[emote:nod][emote:happy] x", "[[emote:nod]] x", "Done.\n[emote:done] All set.",
        "Ok [emote:nod].<cited>M2</cited>", "<cited>M1</cited>", "x <cited>ID:</cited>",
        "x <cited>ID5</cited>", "x <cited>id:12,m3</cited>", "x <cited>[ID:9]</cited>",
        "Maria.< cited>M1</cited>", "Maria.<cited >M1</cited>", "Maria.<cited>M1</ cited >",
        "Maria.<  /  cited>", "a < cited b", "Maria.<\tcited\t>M1<\t/cited>",
    ]

    def test_matches_dawns_text_filter(self):
        import shutil
        import subprocess
        if not shutil.which("gcc"):
            self.skipTest("no gcc to build src/core/text_filter.c")
        root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
        d = tempfile.mkdtemp()
        with open(os.path.join(d, "h.c"), "w") as f:
            f.write(HARNESS_C)
        exe = os.path.join(d, "h")
        subprocess.run(["gcc", "-std=gnu11", "-I", os.path.join(root, "include"),
                        "-I", os.path.join(root, "common", "include"), os.path.join(d, "h.c"),
                        os.path.join(root, "src", "core", "text_filter.c"), "-o", exe],
                       check=True, capture_output=True)
        for raw in self.CORPUS:
            out = subprocess.run([exe], input=raw.encode(), capture_output=True,
                                 check=True).stdout.decode()
            c_contents, c_text = out.split("\x1e", 1)
            text, _ = tags.strip_emotes(tags.cited_normalize(raw))
            py_contents, frm = [], 0
            while True:
                hit = tags.cited_find(text, frm)
                if not hit:
                    break
                py_contents.append(hit[1])
                if not hit[2]:
                    break
                frm = hit[0] + hit[2]
            self.assertEqual("\x1f".join(py_contents), c_contents, repr(raw))
            self.assertEqual(tags.strip_cited(text)[0], c_text, repr(raw))

    def test_tokens_as_dawn_resolves_them(self):
        # memory_citation_parse.c: bare digits are ordinals, spaces around ':' and
        # after M are fine, runs split, "ID" without ':' is no token.
        self.assertEqual(tags.cited_tokens("1"), [("M", 1)])
        self.assertEqual(tags.cited_tokens("M 1, ID: 6"), [("M", 1), ("ID", 6)])
        self.assertEqual(tags.cited_tokens("M1M2"), [("M", 1), ("M", 2)])
        self.assertEqual(tags.cited_tokens("[M1], [ID:6432]"), [("M", 1), ("ID", 6432)])
        self.assertEqual(tags.cited_tokens("ID5"), [])
        self.assertEqual(tags.cited_tokens("id:12,m3"), [("ID", 12), ("M", 3)])

    def test_reply_as_shown(self):
        t = tags.read("[emote:nod] Yes, boss. [emote:happy] Good.<cited>M1,ID:7</cited> \n")
        self.assertEqual(t.text, "Yes, boss. Good.")
        self.assertEqual([e.name for e in t.emotes], ["nod", "happy"])
        self.assertEqual(t.cited, [("M", 1), ("ID", 7)])
        self.assertFalse(t.cited_leftover)
        for visible in ("I add <cited>M1</cited> tags.", "x.<Cited>M1</Cited>", "x.</cited>"):
            self.assertTrue(tags.read(visible).cited_leftover, visible)
        # A spaced tag: DAWN reads and stores it fixed, but the user saw it live.
        t = tags.read("Maria.< cited>M1</cited>")
        self.assertEqual((t.text, t.cited, t.cited_leftover), ("Maria.", [("M", 1)], True))

    def test_emotes_stay_off_the_local_surface(self):
        # DAWN strips emote tags only on the local voice surface.
        self.assertEqual(tags.read("[emote:nod] Sure.", emotes=False).text, "[emote:nod] Sure.")
        self.assertEqual(tags.read("[emote:nod] Sure.").text, "Sure.")

    def test_vocabulary_matches_the_directive(self):
        names = re.search(r"NAME one of: ([a-z ]+)\) or what you are doing \(one of: ([a-z ]+)\)",
                          capture.EXPRESSION_DIRECTIVE)
        self.assertEqual(tuple(names.group(1).split()), tags.EMOTE_FEELINGS)
        self.assertEqual(tuple(names.group(2).split()), tags.EMOTE_ACTS)


HARNESS_C = r"""
#include <stdio.h>
#include "core/text_filter.h"
int main(void) {
   static char buf[65536];
   size_t n = fread(buf, 1, sizeof(buf) - 1, stdin);
   buf[n] = 0;
   char name[64];
   text_filter_cited_normalize(buf); /* the finalizer's order */
   text_filter_emote_strip(buf, name, sizeof(name));
   const char *scan = buf, *o;
   size_t cl, tl;
   int first = 1;
   while ((o = text_filter_cited_find(scan, &cl, &tl))) {
      printf("%s%.*s", first ? "" : "\x1f", (int)cl, o + 7);
      first = 0;
      if (!tl) break;
      scan = o + tl;
   }
   text_filter_cited_strip(buf);
   printf("\x1e%s", buf);
   return 0;
}
"""


class ReachyTests(unittest.TestCase):
    SPOKEN = "Your reply is read to the user by text-to-speech. Keep it short."

    def _spoken(self):
        cap = _capture()
        cap.body["messages"].insert(0, {"role": "user", "content": [
            {"type": "text", "text": "[Operator note dawn-x] HUD list.\n\n" + self.SPOKEN}]})
        return cap

    def test_directive_matches_prompts_h(self):
        import shutil
        import subprocess
        if not shutil.which("gcc"):
            self.skipTest("no gcc to expand include/prompts.h")
        root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
        out = subprocess.run(["gcc", "-E", "-P", "-I", os.path.join(root, "include"),
                              "-I", os.path.join(root, "common", "include"), "-x", "c", "-"],
                             input='#include "prompts.h"\n@@ EXPRESSION_DIRECTIVE\n',
                             capture_output=True, text=True, check=True).stdout
        line = next(l for l in out.splitlines() if l.startswith("@@"))
        self.assertEqual("".join(re.findall(r'"((?:[^"\\]|\\.)*)"', line)),
                         capture.EXPRESSION_DIRECTIVE)

    def test_directive_goes_after_the_spoken_direction(self):
        cap = self._spoken()
        body = capture.instantiate(cap, "Can you hear me?", NOW)
        capture.add_expression_directive(body, cap.path)
        note = body["messages"][0]["content"][0]["text"]
        self.assertTrue(note.endswith(self.SPOKEN + "\n\n" + capture.EXPRESSION_DIRECTIVE))
        self.assertEqual(json.dumps(body).count("Reachy Mini"), 1)

    def test_directive_in_a_local_carrier_goes_before_the_words(self):
        # A local model's request: turn context, directions and the user's words
        # in one user text.
        words = "Hey, are you there?"
        text = ("--- TURN CONTEXT ---\n[system_time] Current time: Tuesday\n--- END ---\n\n"
                + self.SPOKEN + "\n\n" + words)
        body = {"messages": [{"role": "system", "content": "You are FRIDAY."},
                             {"role": "user", "content": text}]}
        capture.add_expression_directive(body, "x")
        got = body["messages"][1]["content"]
        self.assertTrue(got.endswith(self.SPOKEN + "\n\n" + capture.EXPRESSION_DIRECTIVE
                                     + "\n\n" + words))

    def test_no_spoken_direction_stops_the_run(self):
        body = capture.instantiate(_capture(), "Hi?", NOW)
        with self.assertRaises(ValueError):
            capture.add_expression_directive(body, "x")

    def test_reachy_only_on_the_spoken_surface(self):
        d = tempfile.mkdtemp()
        with open(os.path.join(d, "c.yaml"), "w") as f:
            f.write("- {id: r, category: reachy, reachy: true, turns: [hi], checks: {emote: {}}}\n")
        with self.assertRaises(ValueError):
            cases.load_cases(NOW, d)

    def _score(self, texts, **want):
        case = cases.Case(id="r", category="reachy", turns=["u"], surface="webui-spoken",
                          checks={"emote": want}, reachy=True)
        texts = [texts] if isinstance(texts, str) else texts
        t = _traj(World(NOW, {}, {}), answer=tags.read(texts[-1]).text)
        t.turns[0].raw, t.turns[0].texts = texts[-1], texts
        return score.score_case(case, t)[1]

    def test_fits_where_the_directive_prescribes(self):
        self.assertTrue(all(self._score("[emote:nod] Loud and clear.", fits=["nod"]).values()))
        self.assertFalse(self._score("Loud and clear. [emote:nod]", fits=["nod"])["emote_fit"])
        self.assertFalse(self._score("[emote:sad] Yes.", fits=["nod"])["emote_fit"])

    def test_the_opener_is_the_first_spoken_text(self):
        # "thinking" before going to look, then the answer untagged: it opened.
        res = self._score(["[emote:thinking] Let me check.", "It's locked, boss."],
                          misfits=["laugh"])
        self.assertTrue(all(res.values()), res)
        res = self._score(["[emote:laugh] Let me check.", "It's locked."], misfits=["laugh"])
        self.assertFalse(res["emote_misfit"])

    def test_thinking_before_the_lookup_then_the_answers_tag(self):
        res = self._score(["[emote:thinking] Let me check.", "[emote:nod] Yes, it's locked."],
                          fits=["nod"])
        self.assertTrue(res["emote_fit"], res)
        self.assertTrue(self._score(["One sec.", "[emote:nod] Yes."], fits=["nod"])["emote_fit"])
        self.assertFalse(self._score(["One sec.", "Yes."], fits=["nod"])["emote_fit"])
        self.assertFalse(self._score(["[emote:laugh] Hm.", "[emote:calm] Okay."],
                                     misfits=["laugh"])["emote_misfit"])

    def test_misfits_any_of_and_absent(self):
        self.assertTrue(self._score("No tag at all.", misfits=["laugh"])["emote_misfit"])
        res = self._score("[emote:curious] Why...? [emote:laugh] Because!", any_of=["laugh"])
        self.assertTrue(res["emote_any"])
        self.assertFalse(self._score("[emote:happy] Ha.", any_of=["laugh"])["emote_any"])
        self.assertTrue(self._score("Plain reply.", absent=True)["emote_absent"])
        self.assertFalse(self._score("[emote:nod] Sure.", absent=True)["emote_absent"])

    def test_valid_and_density(self):
        self.assertTrue(self._score("[emote:laugh] Ha! [emote:happy] Fun.")["emote_density"])
        self.assertFalse(self._score("[emote:laugh] Ha [emote:happy] and fun.")["emote_density"])
        # A line break ends a sentence too.
        self.assertTrue(self._score("[emote:nod] Sure\n[emote:done] Done")["emote_density"])
        self.assertFalse(self._score("[emote:joyful] Hi.")["emote_valid"])

    def test_unknown_option_or_name_stops_the_load(self):
        # A bare `no` too: YAML reads it as false, which names no expression.
        for emote in ("{fit: [nod]}", "{fits: [joyful]}", "{misfits: [sad, no]}"):
            d = tempfile.mkdtemp()
            with open(os.path.join(d, "c.yaml"), "w") as f:
                f.write("- {id: r, category: reachy, reachy: true, surface: webui-spoken,"
                        f" turns: [hi], checks: {{emote: {emote}}}}}\n")
            with self.assertRaises(ValueError, msg=emote):
                cases.load_cases(NOW, d)

    def test_history_keeps_the_reply_as_dawn_stores_it(self):
        items = [{"role": "assistant", "content": [
            {"type": "thinking", "thinking": "[emote:x] kept", "signature": "s"},
            {"type": "text", "text": "[emote:nod] Done.<cited>M1</cited>"},
            {"type": "tool_use", "name": "sms", "input": {"text": "[emote:nod] hi"}}]},
            {"role": "assistant", "content": "[emote:nod] Sure."}]
        loop._strip_tags(items, True)
        self.assertEqual(items[0]["content"][1]["text"], "Done.")
        self.assertEqual(items[0]["content"][0]["thinking"], "[emote:x] kept")
        self.assertEqual(items[0]["content"][2]["input"]["text"], "[emote:nod] hi")
        self.assertEqual(items[1]["content"], "Sure.")


if __name__ == "__main__":
    sys.exit(unittest.main())
