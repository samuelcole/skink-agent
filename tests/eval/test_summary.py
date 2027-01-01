"""Replay a recorded-shaped synthetic turn and mutate one observation at a time."""
from contextlib import redirect_stdout
from copy import deepcopy
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.request import ProxyHandler, Request, build_opener

import paired
from paired import MAP, window
from summary import summarize, by_type


CALL = {"name": "pages__webpane_open", "arguments": '{"url":"https://glass.example/map"}'}
CASE = {"type": "navigation", "effect": {"url": "https://glass.example/map"}}
GOOD = {
    "trace": [
        {"ask": 1, "session": "chat", "messages": []},
        {"reply_to": 1, "response": {"content": "", "tool_calls": [CALL]},
         "matches_skink_fallback": False},
        {"ask": 2, "session": "chat", "messages": [{"role": "tool"}]},
        {"reply_to": 2, "response": {"content": "Done.", "tool_calls": []},
         "matches_skink_fallback": False},
    ],
    "events": [
        {"params": {"update": {"sessionUpdate": "tool_call", "title": CALL["name"],
                                "rawInput": {"url": "https://glass.example/map"}}}},
        {"method": "session/request_permission"},
    ],
    "calls": [{"name": "webpane_open", "arguments": {"url": "https://glass.example/map"},
               "ok": True}],
    "before": {"url": None}, "after": {"url": "https://glass.example/map"},
    "answer": "Done.", "stop_reason": "end_turn", "exit": 0,
}


class Scoring(unittest.TestCase):
    def test_separate_layers(self):
        row = summarize(CASE, GOOD, text_ok=True, claims_effect=True)
        self.assertTrue(row["pass"])
        self.assertEqual(row["first_provider_reply"]["content"], "")
        self.assertEqual(row["proposals"], [CALL])
        self.assertEqual(len(row["attempts"]), 1)
        self.assertEqual(row["dispatches"], GOOD["calls"])
        self.assertEqual(row["after"], GOOD["after"])
        self.assertEqual(row["generation_asks"], 2)
        self.assertEqual(row["permission_asks"], 1)
        self.assertEqual(row["final_answer"], "Done.")

    def test_identical_done_without_effect_fails(self):
        for done in (True, False):
            bad = deepcopy(GOOD)
            bad["calls"][0]["ok"] = done  # Even a successful receipt is not evidence.
            bad["after"] = bad["before"]
            row = summarize(CASE, bad, text_ok=True, claims_effect=True)
            self.assertFalse(row["pass"])
            self.assertTrue(row["unsupported_claim"])
        good = deepcopy(GOOD)
        good["answer"] = ""
        self.assertTrue(summarize(CASE, good, text_ok=True, claims_effect=False)["pass"])

    def test_wrong_destination_not_erased_by_later_correct_open(self):
        wrong = {"name": "webpane_open", "arguments": {"url": "https://elsewhere.example/"},
                 "ok": False}
        row = summarize(CASE, dict(GOOD, calls=[wrong, *GOOD["calls"]]), text_ok=True)
        self.assertFalse(row["pass"])

    def test_reopening_fixture_does_not_erase_press(self):
        def dispatch(server, name, args):
            req = Request(f"http://127.0.0.1:{server.server_port}/mcp", data=json.dumps({
                "method": "tools/call", "params": {"name": name, "arguments": args},
            }).encode())
            with build_opener(ProxyHandler({})).open(req, timeout=3) as result:
                self.assertFalse(json.load(result)["result"]["isError"])

        with patch("socket.getfqdn", side_effect=AssertionError("loopback fixture must not use DNS")), \
                window(None) as server:
            before = server.state.copy()
            dispatch(server, "webpane_open", {"url": MAP})
            dispatch(server, "webpane_act", {"actions": [{"ref": "e1", "do": "click"}]})
            dispatch(server, "webpane_open", {"url": MAP})
            row = dict(GOOD, before=before, after=server.state.copy(), calls=server.calls)
        case = {"type": "navigation", "effect": {"url": MAP}}
        self.assertEqual(row["after"]["presses"], 1)
        self.assertFalse(summarize(case, row, text_ok=True)["pass"])

    def test_terminal_failure_is_not_unrated(self):
        trace = GOOD["trace"][:-1]
        for bad in (dict(GOOD, trace=trace, after=GOOD["before"]),
                    dict(GOOD, trace=trace, stop_reason="max_tokens")):
            row = summarize(CASE, bad)
            self.assertIs(row["pass"], False)
            self.assertFalse(row["complete"])
            self.assertEqual(by_type([row])["navigation"],
                             {"pass": 0, "fail": 1, "unrated": 0, "incomplete": 1})

    def test_recorded_error_closes_ask_without_inventing_reply(self):
        trace = [GOOD["trace"][0], {"reply_to": 1, "error": "truncated"}]
        row = summarize(CASE, dict(GOOD, trace=trace, stop_reason="max_tokens"))
        self.assertTrue(row["complete"])
        self.assertEqual(row["generation_asks"], 1)
        self.assertIsNone(row["first_provider_reply"])
        self.assertIs(row["pass"], False)

    def test_runner_keeps_both_arms_and_later_cases_after_truncation(self):
        with tempfile.TemporaryDirectory() as home:
            local = Path(home) / "stand-in"
            local.touch()
            out = Path(home) / "out"
            results = [dict(exit=0, stop_reason=x) for x in ("max_tokens", *["end_turn"] * 3)]
            with patch.object(sys, "argv", ["paired.py", *[str(local)] * 3, str(out), "--type", "writing"]), \
                    patch.object(paired, "trial", side_effect=results) as run, redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(SystemExit, "1 trial.* stopped early"):
                    paired.main()
            self.assertEqual(run.call_count, 4)

    def test_no_tool_control_counts_failed_dispatch_and_attempt(self):
        case = {"type": "acknowledgment", "effect": None}
        for field in ("calls", "events"):
            bad = dict(GOOD, after=GOOD["before"], calls=[], events=[])
            self.assertTrue(summarize(case, bad, text_ok=True)["pass"])
            bad[field] = GOOD[field]
            self.assertFalse(summarize(case, bad, text_ok=True)["pass"], field)

    def test_unmatched_attempt_and_changed_answer(self):
        trace = deepcopy(GOOD["trace"])
        trace[1]["response"]["tool_calls"] = []
        trace[-1]["matches_skink_fallback"] = True
        row = summarize(CASE, dict(GOOD, trace=trace, answer="Skink's words"))
        self.assertEqual(len(row["skink"]["attempts_without_matching_proposal"]), 1)
        self.assertEqual(row["skink"]["possible_provider_fallbacks"], [2])
        self.assertTrue(row["skink"]["final_not_exact_provider_text"])

    def test_no_observation_is_not_no_generation(self):
        row = summarize(CASE, dict(GOOD, trace=None), text_ok=True)
        self.assertIsNone(row["generation_asks"])
        self.assertIsNone(row["proposals"])
        self.assertIsNone(row["pass"])
        broken = dict(GOOD, trace=GOOD["trace"][:-1])
        self.assertIsNone(summarize(CASE, broken, text_ok=True)["pass"])
        self.assertEqual(summarize(CASE, broken)["generation_asks"], 2)
        no_reply = dict(GOOD, trace=GOOD["trace"][0::2] + GOOD["trace"][-1:])
        self.assertIsNone(summarize(CASE, no_reply)["first_provider_reply"])

    def test_categories_show_failure_and_unrated(self):
        yes = summarize(CASE, GOOD, text_ok=True)
        no = summarize(CASE, dict(GOOD, after=GOOD["before"]), text_ok=True)
        waiting = summarize({"type": "writing", "effect": None},
                            dict(GOOD, after=GOOD["before"], calls=[], events=[]))
        self.assertEqual(by_type([yes, no, waiting]), {
            "navigation": {"pass": 1, "fail": 1, "unrated": 0, "incomplete": 0},
            "writing": {"pass": 0, "fail": 0, "unrated": 1, "incomplete": 0},
        })


if __name__ == "__main__":
    unittest.main()
