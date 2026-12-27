"""Which questions about a page a second client can answer.

The window here gives every question the other answer, after the second client
has. So what happens to the page tells whose answer counted."""
import json
import os
import socket
import subprocess
import sys
import time
import unittest
import tempfile
from pathlib import Path

from acting import NEXT, OFFERS, ORIGIN, OWN, SENT_NEXT, chat
from memory_runtime import make_runtime

KEY = "test-only-" + "k" * 32


class Phone:
    def __init__(self, path):
        self.link = socket.socket(socket.AF_UNIX)
        self.link.settimeout(20)
        self.link.connect(path)
        self.lines, self.serial, self.questions, self.seen = self.link.makefile("rw", encoding="utf-8"), 0, [], []

    def send(self, **msg):
        print(json.dumps(dict(jsonrpc="2.0", **msg)), file=self.lines, flush=True)

    def rpc(self, method, *, refused=False, **params):
        self.serial += 1
        self.send(id=self.serial, method=method, params=params)
        for line in self.lines:
            msg = json.loads(line)
            self.seen.append(line)
            if msg.get("method") == "session/request_permission":
                self.questions.append(msg)
            if msg.get("id") == self.serial and "method" not in msg:
                field = "error" if refused else "result"
                assert field in msg, (method, msg)
                return msg[field]
        raise AssertionError("agent disconnected")

    def answer(self, choice):
        self.rpc("session/list")  # the question has come by now
        self.send(id=self.questions[-1]["id"], result=dict(outcome=dict(outcome="selected", optionId=choice)))
        self.rpc("session/list")  # and the answer has been read


with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder:
    path = str(Path(folder) / "run/agent")
    with chat(SKINK_SHARE_SOCKET=path) as c:
        c.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(shareKey=KEY)), **OFFERS)
        phone = Phone(path)
        phone.rpc("session/list", refused=True)
        phone.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(key=KEY)))
        for method in ("session/new", "session/delete", "skink/preferences", "_skink/memory"):
            phone.rpc(method, refused=True, sessionId=c.sid)
        phone.rpc("skink/items", refused=True, action="remove")
        phone.rpc("session/load", sessionId=c.sid)
        big = dict(NEXT, effect="pays")
        form = dict(NEXT, ref="form")
        for step, sent, counts in ((NEXT, SENT_NEXT, True), (big, SENT_NEXT, False),
                                   (form, dict(SENT_NEXT, ref="form"), False)):
            for theirs, ours in (("allow", "deny"), ("deny", "allow")):
                done = c.act(step, answer=ours, on_ask=lambda: phone.answer(theirs))
                assert len(c.asked) == 1, c.asked
                assert done == ([sent] if (theirs if counts else ours) == "allow" else []), (step, theirs, done, c.said)
                told = phone.questions[-1]["params"]
                # Only a question it can answer says what it's about, and that
                # without the AI's own reasons, which nobody checks.
                if counts:
                    (one,) = told["toolCall"]["_meta"]["skink"]["ask"]["steps"]
                    assert one == dict(do="click", browser=dict(alwaysAsks=[]), agent=dict(effect="none"),
                                       page=dict(role="button", name="Next", under="Your visit")), one
                assert set(told["toolCall"]) == ({"toolCallId", "_meta"} if counts else {"toolCallId"}), told
                waits = told.get("_meta", {}).get("skink", {}).get("atTheComputer", False)
                assert waits is not counts, told
        # Its initialize, without the window's offer, takes nothing from the window.
        phone.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(key=KEY)))
        c.limit(dict(ceiling=4, origins={"https://library.example": dict(ceiling=4, useAsDefault=True)}))
        assert c.act(NEXT) == [SENT_NEXT] and c.asked == [], c.asked
        # What Skink reads on a page stays on the computer, as it's read and later.
        secret = "The page says: your card ends in 4242"
        c.window.results = [dict(content=[dict(type="text", text=secret)])]
        c.do(("webpane_read", {}))
        assert secret in c.said[-1][1], c.said
        phone.rpc("session/close", sessionId=c.sid)
        phone.seen.clear()
        phone.rpc("session/load", sessionId=c.sid)
        assert "Read the page" in "".join(phone.seen) and "4242" not in "".join(phone.seen)

        # Words from there ask before each step, also on a site where the person
        # said that Skink may go ahead, and can't change that.
        c.limit(OWN)
        assert c.act(NEXT) == [SENT_NEXT] and c.asked == [], c.asked
        accepted = []

        def typed_there(*calls, on_ask=None, ended="end_turn"):
            text = "Go. CALL " + json.dumps([dict(name="pages__" + name, arguments=args) for name, args in calls])
            phone.serial += 1
            phone.send(id=phone.serial, method="session/prompt", params=dict(sessionId=c.sid, prompt=[dict(type="text", text=text)]))
            for line in c.proc.stdout:
                words = json.loads(line)
                if words.get("method") == "_skink/words":
                    break
            c.window.calls.clear()
            accepted.append(words["id"])
            c.asked, c.said, c.updates, c.answer, c.on_ask, c.lines = [], [], [], "allow", on_ask, []
            reply = c.rpc("session/prompt", sessionId=c.sid, prompt=[dict(type="text", text=text)], _meta=dict(skinkWords=words["id"], skinkTyped=True))
            assert reply["result"]["stopReason"] == ended, reply
            return [args["actions"][0] for name, args, _ in c.window.calls if name == "webpane_act"]
        assert typed_there(("webpane_act", dict(actions=[NEXT]))) == [SENT_NEXT] and len(c.asked) == 1, "it didn't ask"
        typed_there(("set_site_level", dict(level="act_on_own", reason="You asked me to")), ("webpane_act", dict(actions=[NEXT])))
        assert c.said[0][0] == "failed" and len(c.asked) == 1, (c.said, c.asked)
        # What the window sends by itself after them goes on by the same rule.
        c.rpc("session/prompt", sessionId=c.sid, prompt=[dict(type="text", text="Go. CALL " + json.dumps(
            [dict(name="pages__webpane_act", arguments=dict(actions=[NEXT]))]), annotations=dict(audience=["assistant"]))])
        assert len(c.asked) == 2, "the turn after it didn't ask"
        assert c.act(NEXT) == [SENT_NEXT] and c.asked == [], "typed at the computer, it asked"
        press = ("webpane_act", dict(actions=[NEXT]))

        def stop_and_check_busy():
            busy = phone.rpc("session/prompt", sessionId=c.sid, refused=True,
                             prompt=[dict(type="text", text="Not yet")])
            assert busy["data"]["reason"] == "not_sent", busy
            phone.rpc("session/cancel", sessionId=c.sid)

        assert typed_there(press, on_ask=stop_and_check_busy, ended="cancelled") == []

        def remove(which):
            c.send(method="session/cancel", params=dict(sessionId=c.sid, _meta=dict(skinkWords=which)))

        # After Stop, accept another message immediately. A late Remove for the
        # first one doesn't stop its successor. The right Remove does.
        assert typed_there(press, on_ask=lambda: remove(accepted[-2])) == [SENT_NEXT]
        assert typed_there(press, on_ask=lambda: remove(accepted[-1]), ended="cancelled") == []
        c.limit(dict(ceiling=3, origins={}))
        assert c.act(NEXT, on_ask=lambda: remove(accepted[-1])) == [SENT_NEXT] and c.asked
        phone.lines.close()
        phone.link.close()


class Sharing(unittest.TestCase):
    def setUp(self):
        self.folder = self.enterContext(tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp"))
        self.path = str(Path(self.folder) / "run/agent")
        self.c = self.enterContext(chat(SKINK_SHARE_SOCKET=self.path, SKINK_MEMORY_RUNTIME=self.folder))
        self.c.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(shareKey=KEY)), **OFFERS)
        self.phone = Phone(self.path)
        self.addCleanup(self.phone.link.close)
        self.addCleanup(self.phone.lines.close)
        self.phone.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(key=KEY, phoneId="paired-1")))
        self.session = dict(sessionId=self.c.sid)
        self.phone.rpc("session/load", **self.session)

    def hand_over(self, text):
        prompt = [dict(type="text", text=text)]
        self.phone.send(id="guest", method="session/prompt", params=dict(self.session, prompt=prompt))
        msg = json.loads(self.c.proc.stdout.readline())
        self.assertEqual(msg["method"], "_skink/words")
        self.assertEqual(msg["params"]["prompt"], prompt)
        return dict(self.session, prompt=prompt, _meta=dict(skinkTyped=True, skinkWords=msg["id"]))

    def guest_reply(self):
        self.phone.rpc("session/list")
        return [json.loads(line) for line in self.phone.seen if json.loads(line).get("id") == "guest"]

    def test_source(self):
        self.phone.send(id="guest", method="session/prompt", params=dict(self.session, prompt=[dict(type="text", text="Hi")]))
        msg = json.loads(self.c.proc.stdout.readline())
        self.assertEqual(msg["params"].get("phoneId"), "paired-1")
        self.c.send(method="session/cancel", params=dict(self.session, _meta=dict(skinkWords=msg["id"])))
        self.c.rpc("session/list")
        self.assertIn("error", self.guest_reply()[0])

    def test_no_selection_is_not_a_denial(self):
        def no_answer():
            self.phone.rpc("session/list")
            question = self.phone.questions[-1]["id"]
            self.phone.send(id=question, error=dict(code=-32603, message="Unavailable"))
            self.phone.send(id=question, result=dict(outcome=dict(outcome="selected", optionId="unknown")))
            self.phone.rpc("session/list")
        self.assertEqual(self.c.act(NEXT, on_ask=no_answer), [SENT_NEXT])

    def test_null_remove(self):
        def stale():
            self.c.send(method="session/cancel", params=dict(self.session, _meta=dict(skinkWords=None)))
        self.assertEqual(self.c.act(NEXT, on_ask=stale), [SENT_NEXT])

    def test_launcher_string_id(self):
        self.ids = []
        self.c.see = lambda msg: self.ids.append(msg.get("id"))
        self.c.send(id="client-42", method="session/list", params={})
        barrier = self.c.rpc("session/list")
        self.assertIn("result", barrier)
        self.assertIn("client-42", self.ids)

    def test_sampling(self):
        self.c.open()
        self.c.rpc("session/close", sessionId=self.c.sid)
        reply = self.c.rpc("_goose/unstable/providers/complete", messages=[dict(role="user", text="Hi")])
        self.assertIn("result", reply)
        self.phone.rpc("session/load", sessionId=self.c.sid)
        self.c.open()

    def test_shortcut(self):
        params = self.hand_over("Zoom in")
        params["_meta"].update(skinkControl="zoom_in", skinkControlId="88888888-1234-1234-1234-123456789abc")
        self.c.rpc("session/prompt", **params)
        replies = self.guest_reply()
        self.assertEqual(len(replies), 1)
        self.assertTrue(replies[0]["result"]["_meta"]["skink"]["sent"])

    def test_preview(self):
        self.c.act(NEXT)
        text = "Go. CALL []"
        def preview(with_list):
            self.c.send(method="skink/preview", params=dict(self.session, words=text, token="t"))
            if with_list:
                self.c.rpc("initialize", protocolVersion=1, **OFFERS)
                self.phone.rpc("session/list")
            result = self.c.rpc("session/prompt", **self.session, prompt=[dict(type="text", text=text)],
                                _meta=dict(skinkPreview="t"))["result"]
            return result.get("_meta", {}).get("skinkPreviewUsed", False)
        self.assertTrue(preview(False), "control")
        self.assertTrue(preview(True), "guest read discarded preview")

    def test_retry(self):
        self.c.limit(OWN)
        params = self.hand_over("Go. CALL " + json.dumps([dict(name="pages__webpane_act", arguments=dict(actions=[NEXT]))]))
        self.c.rpc("session/prompt", **params)
        self.assertEqual(len(self.c.asked), 1)
        self.c.asked.clear()
        self.c.open(self.c.sid)
        params["_meta"] = dict(skinkTyped=True, skinkRetry=True)
        self.c.rpc("session/prompt", **params)
        self.assertEqual(len(self.c.asked), 1, "retry must still ask")
        self.c.do(("webpane_read", {}))
        self.c.open(self.c.sid)
        self.c.rpc("session/prompt", **params)
        self.assertEqual(len(self.c.asked), 1, "a different local message doesn't own the retry")
        self.c.rpc("session/prompt", **dict(params, _meta=dict(skinkTyped=True)))
        self.c.open(self.c.sid)
        self.c.asked.clear()
        self.c.rpc("session/prompt", **params)
        self.assertEqual(len(self.c.asked), 1, "identical words don't establish who sent them")

    def test_memory_stays_on_the_mac(self):
        records = Path(self.folder) / "records"
        make_runtime(self.folder, f"records = {str(records)!r}\n" + '''
import json, sys
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if req["method"] == "tools/call":
        params = req["params"]
        if params["name"] == "retain":
            with open(records, "a") as out:
                print(params["arguments"]["content"], file=out)
        result = dict(structuredContent=dict(memories=[], stored=True))
    else:
        result = dict(tools=[dict(name=n) for n in ("retain", "recall", "delete", "consolidate")])
    print(json.dumps(dict(jsonrpc="2.0", id=req["id"], result=result)), flush=True)
''')
        for action in ("enable", "connect"):
            self.assertIn("result", self.c.rpc("_skink/memory", action=action))
        params = self.hand_over("Forget the red cup. CALL []")
        self.assertIn("result", self.c.rpc("session/prompt", **params))
        params["_meta"] = dict(skinkRetry=True, skinkTyped=True)
        self.assertIn("result", self.c.rpc("session/prompt", **params))
        local = "I like blue cups. CALL []"
        self.assertIn("result", self.c.rpc("session/prompt", **self.session,
                                          prompt=[dict(type="text", text=local)], _meta=dict(skinkTyped=True)))
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and not (records.exists() and local in records.read_text()):
            time.sleep(.02)
        self.assertEqual(records.read_text().splitlines(), [local])

    def test_saved_native_with_another_home(self):
        self.c.act(NEXT)
        self.c.proc.stdin.close()
        self.c.proc.wait(timeout=5)
        with subprocess.Popen([sys.argv[1], "gecko", "codex", str(self.c.root)], text=True,
                              env=dict(os.environ, SKINK_SHARE_SOCKET=self.path), stdin=-1, stdout=-1) as proc:
            self.assertTrue(proc.stdout.readline().startswith("skink-agent "))
            self.c.proc = proc
            self.c.open(self.c.sid)
            self.c.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(shareKey=KEY)))
            self.phone = Phone(self.path)
            self.addCleanup(self.phone.link.close)
            self.addCleanup(self.phone.lines.close)
            self.phone.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(key=KEY)))
            self.phone.rpc("session/load", **self.session)
            params = self.hand_over("A local answer")
            failed = self.c.rpc("_skink/prompt", route="local", **params)
            self.assertEqual(failed["error"]["data"]["reason"], "turn_failed")
            replies = self.guest_reply()
            self.assertEqual(len(replies), 1, "a failed startup must finish the handoff")
            self.assertIn("error", replies[0])


unittest.main(argv=sys.argv[:1])
