"""Which questions about a page a second client can answer.

The window here gives every question the other answer, after the second client
has. So what happens to the page tells whose answer counted."""
import json
import socket
import sys
import tempfile
from pathlib import Path

from acting import NEXT, OFFERS, ORIGIN, OWN, SENT_NEXT, chat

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
print("ok")
