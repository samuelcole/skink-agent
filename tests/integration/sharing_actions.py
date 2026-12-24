"""Which questions about a page a second client can answer.

The window here gives every question the other answer, after the second client
has. So what happens to the page tells whose answer counted."""
import json
import socket
import sys
import tempfile
from pathlib import Path

from acting import NEXT, OFFERS, SENT_NEXT, chat

KEY = "test-only-" + "k" * 32


class Phone:
    def __init__(self, path):
        self.link = socket.socket(socket.AF_UNIX)
        self.link.settimeout(20)
        self.link.connect(path)
        self.lines, self.serial, self.questions = self.link.makefile("rw", encoding="utf-8"), 0, []

    def send(self, **msg):
        print(json.dumps(dict(jsonrpc="2.0", **msg)), file=self.lines, flush=True)

    def rpc(self, method, **params):
        self.serial += 1
        self.send(id=self.serial, method=method, params=params)
        for line in self.lines:
            msg = json.loads(line)
            if msg.get("method") == "session/request_permission":
                self.questions.append(msg)
            if msg.get("id") == self.serial and "method" not in msg:
                assert "result" in msg, (method, msg)
                return msg["result"]

    def answer(self, choice):
        self.rpc("session/list")  # the question has come by now
        self.send(id=self.questions[-1]["id"], result=dict(outcome=dict(outcome="selected", optionId=choice)))
        self.rpc("session/list")  # and the answer has been read


with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder:
    path = str(Path(folder) / "run/agent")
    with chat(SKINK_SHARE_SOCKET=path) as c:
        c.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(shareKey=KEY)), **OFFERS)
        phone = Phone(path)
        phone.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(key=KEY)))
        phone.rpc("session/load", sessionId=c.sid, cwd=str(c.root))
        big = dict(NEXT, effect="pays")
        form = dict(NEXT, ref="form")
        for step, sent, counts in ((NEXT, SENT_NEXT, True), (big, SENT_NEXT, False),
                                   (form, dict(SENT_NEXT, ref="form"), False)):
            for theirs, ours in (("allow", "deny"), ("deny", "allow")):
                done = c.act(step, answer=ours, on_ask=lambda: phone.answer(theirs))
                assert len(c.asked) == 1, c.asked
                assert done == ([sent] if (theirs if counts else ours) == "allow" else []), (step, theirs, done, c.said)
                told = phone.questions[-1]["params"]
                assert told["toolCall"]["_meta"]["skink"]["ask"]["steps"], told
                waits = told.get("_meta", {}).get("skink", {}).get("atTheComputer", False)
                assert waits is not counts, told
        # Its initialize, without the window's offer, takes nothing from the window.
        phone.rpc("initialize", protocolVersion=1, _meta=dict(skink=dict(key=KEY)))
        c.limit(dict(ceiling=4, origins={"https://library.example": dict(ceiling=4, useAsDefault=True)}))
        assert c.act(NEXT) == [SENT_NEXT] and c.asked == [], c.asked
        phone.link.close()
print("ok")
