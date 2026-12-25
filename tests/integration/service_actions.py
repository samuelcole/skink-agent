"""A question about a page outlives its window. A yes in the next one does
nothing unless the page is still the one that was shown."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from http.server import ThreadingHTTPServer
from pathlib import Path

from acting import NEXT, OFFERS, ORIGIN, PLAIN, SENT_NEXT, Window as Pages


class Window:
    def __init__(self, path):
        self.link = socket.socket(socket.AF_UNIX)
        self.link.settimeout(20)
        self.link.connect(path)
        self.lines, self.serial, self.seen = self.link.makefile("rw", encoding="utf-8"), 0, []
        assert "result" in self.rpc("initialize", protocolVersion=1, **OFFERS,
                                    _meta=dict(skink=dict(windowKey=Path(path + ".window").read_text())))

    def send(self, **msg):
        print(json.dumps(dict(jsonrpc="2.0", **msg)), file=self.lines, flush=True)

    def until(self, wanted):
        for line in self.lines:
            self.seen.append(json.loads(line))
            if wanted(self.seen[-1]):
                return self.seen[-1]
        raise AssertionError("agent disconnected")

    def rpc(self, method, **params):
        self.serial += 1
        mine = self.serial
        self.send(id=mine, method=method, params=params)
        return self.until(lambda msg: msg.get("id") == mine and "method" not in msg)

    def question(self):
        return self.until(lambda msg: msg.get("method") == "session/request_permission")

    def leave(self):
        self.link.shutdown(socket.SHUT_RDWR)
        self.lines.close()
        self.link.close()


@contextmanager
def pages():
    with ThreadingHTTPServer(("127.0.0.1", 0), Pages) as it:
        it.daemon_threads = True
        it.calls, it.described, it.results, it.during, it.looking = [], [], [], None, None
        it.page, it.empty, it.around, it.holds, it.shows = dict(origin=ORIGIN, document="doc-1"), {}, "", "", None
        it.targets = dict(e1=PLAIN)
        threading.Thread(target=it.serve_forever, args=(0.02,), daemon=True).start()
        it.close = lambda: (it.shutdown(), it.server_close())
        yield it


def pressed(meanwhile):
    """What the page is sent when the yes comes from the window after."""
    with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder, pages() as old, pages() as new:
        path = str(Path(folder) / "run/agent")
        env = {k: v for k, v in os.environ.items() if k != "SKINK_BROWSER_APPROVALS"}
        with subprocess.Popen([sys.argv[1], "gecko", "local", folder + "/store"], stdin=subprocess.DEVNULL, stdout=-1,
                              encoding="utf-8", env={**env, "SKINK_SHARE_SOCKET": path, "SKINK_SERVICE": "1"}) as proc:
            try:
                assert proc.stdout.readline().startswith("skink-agent ")
                where = lambda server: dict(cwd=folder, mcpServers=[dict(
                    name="pages", url=f"http://127.0.0.1:{server.server_port}/mcp",
                    headers=[dict(name="Authorization", value="Bearer fixture")])])
                first = Window(path)
                sid = first.rpc("session/new", **where(old))["result"]["sessionId"]
                script = json.dumps([dict(name="pages__webpane_act", arguments=dict(actions=[NEXT]))])
                first.send(id=99, method="session/prompt", params=dict(
                    sessionId=sid, prompt=[dict(type="text", text="Go. CALL " + script)]))
                asked = first.question()
                first.leave()
                meanwhile(old)
                second = Window(path)
                # Its own page looks just the same, and is another one.
                second.send(id=50, method="session/load", params=dict(sessionId=sid, **where(new)))
                assert second.question() == asked, second.seen
                second.send(id=asked["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
                deadline = time.monotonic() + 20
                while next(s for s in second.rpc("session/list")["result"]["sessions"]
                           if s["sessionId"] == sid)["_meta"]["status"] in ("waiting", "running"):
                    assert time.monotonic() < deadline, "it never ended"
                    time.sleep(0.05)
                assert new.calls == [], new.calls
                return [args["actions"][0] for name, args, _ in old.calls if name == "webpane_act"]
            finally:
                proc.terminate()
                proc.wait(20)


def changes(**what):
    return lambda server: [setattr(server, name, value) for name, value in what.items()]


# Still there, just as it was: this is what the others are measured against.
assert pressed(lambda server: None) == [SENT_NEXT]
for name, meanwhile in (
    ("it closed with the window", lambda server: server.close()),
    ("no page is open there", changes(page=None)),
    ("another document", changes(page=dict(origin=ORIGIN, document="doc-2"))),
    ("another site", changes(page=dict(origin="https://other.example", document="doc-1"))),
    ("another button", changes(targets=dict(e1=dict(PLAIN, name="Pay now")))),
    ("no such button", changes(targets={})),
):
    done = pressed(meanwhile)
    assert done == [], (name, done)
    print("ok  ", name, flush=True)
