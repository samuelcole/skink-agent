"""Words typed but not sent, which the agent keeps for the window: the box
for a new task and each task's reply. What clears them, what a restart, a
running turn or a damaged file does to them, and that no model sees them."""
import json
import signal
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

if hasattr(signal, "alarm"):
    signal.alarm(120)

# The scripted agent has a provider of its own. The real one is for settings
# and for an online model, which is played here.
scripted, real = sys.argv[1:]


class Agent:
    def __init__(self, store, source="local", binary=scripted, config=None):
        self.proc = subprocess.Popen(
            [binary, "acp", source, str(store)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8",
        )
        self.serial = 0
        self.told = []  # every notification, as it came
        if config:
            self.write(config)
        self.call("initialize", protocolVersion=1)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)

    def write(self, message):
        print(json.dumps(message), file=self.proc.stdin, flush=True)

    def ask(self, method, **params):
        self.serial += 1
        self.write({"jsonrpc": "2.0", "id": self.serial, "method": method, "params": params})
        return self.serial

    def answer(self, serial):
        while True:
            line = self.proc.stdout.readline()
            assert line, "agent disconnected"
            message = json.loads(line)
            if message.get("id") == serial and "method" not in message:
                return message
            self.told.append(line)

    def call(self, method, **params):
        reply = self.answer(self.ask(method, **params))
        assert "result" in reply, (method, params, reply)
        return reply["result"]

    def refuse(self, method, **params):
        reply = self.answer(self.ask(method, **params))
        assert "error" in reply, (method, params, reply)
        return reply["error"]

    def drafts(self):
        return self.call("skink/drafts")

    def save(self, text, ident=None):
        params = {"text": text} if ident is None else {"text": text, "id": ident}
        assert self.call("skink/drafts", action="set", **params) == {}

    def add(self, text, **params):
        return self.call("skink/items", action="add", text=text, **params)["item"]["identifier"]


# (a) Each box keeps its own words, exactly as typed, across a restart, until
# they're emptied.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "Liste d’été"
    file = store / "items" / "drafts.json"
    reply = "  and the café?\n\n東京 🧺 "
    with Agent(store) as agent:
        assert agent.drafts() == {"items": {}}
        agent.save("")
        assert not file.exists(), "reading, or emptying an empty box, writes nothing"
        ident, other = agent.add("plan a trip"), agent.add("fold the laundry")
        listed = (store / "items" / "items.json").read_bytes()
        agent.save("buy my son")
        agent.save("find a tr", ident)
        agent.save(reply, ident)
        agent.save("socks", other)
        assert (store / "items" / "items.json").read_bytes() == listed, "typing changes no task"
    with Agent(store) as agent:
        assert agent.drafts() == {"new": "buy my son", "items": {ident: reply, other: "socks"}}
        agent.save("")
        agent.save("", ident)
        assert agent.drafts() == {"items": {other: "socks"}}
    assert "buy my son" not in file.read_text(encoding="utf-8")
    with Agent(store) as agent:
        assert agent.drafts() == {"items": {other: "socks"}}
        long = "é" * 32768  # 64 KB, far more than a task's own text may be
        agent.save(long, ident)
        assert agent.drafts()["items"][ident] == long
print("PASS (a) unsent words survive a restart and go when they're emptied")

# (b) Bad requests change nothing.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad"
    with Agent(store) as agent:
        ident = agent.add("keep me")
        agent.save("kept", ident)
        before = (store / "items" / "drafts.json").read_bytes()
        for bad in (
            {"action": "set"},
            {"action": "set", "id": ident},
            {"action": "set", "text": 7},
            {"action": "set", "text": None},
            {"action": "set", "text": "nul\0"},
            {"action": "set", "text": "x" * 65537},
            {"action": "set", "text": "x", "id": "nobody"},
            {"action": "set", "text": "", "id": "nobody"},
            {"action": "set", "text": "x", "id": None},
            {"action": "set", "text": "x", "id": 7},
            {"action": "set", "text": "x", "surprise": 1},
            {"action": "clear"},
            {"action": None},
            {"text": "x"},
            {"surprise": 1},
        ):
            agent.refuse("skink/drafts", **bad)
        assert (store / "items" / "drafts.json").read_bytes() == before
    with Agent(store, "--setup", real) as agent:
        agent.refuse("skink/drafts")
print("PASS (b) malformed requests are refused and write nothing")

# (c) Completing or archiving a task keeps its words; deleting it deletes
# them, with those of the tasks under it.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "nested"
    with Agent(store) as agent:
        top = agent.add("plan a trip")
        child = agent.add("find a train", parent=top)
        other = agent.add("unrelated")
        agent.save("top words", top)
        agent.save("child words", child)
        agent.save("other words", other)
        agent.save("new words")
        # The task under it has a chat, which goes too.
        sid = agent.call("session/new", cwd=str(store), mcpServers=[])["sessionId"]
        agent.call("session/prompt", sessionId=sid, prompt=[{"type": "text", "text": "hello"}])
        agent.call("skink/items", action="update", id=child, sessionId=sid)
        log = store / "tasks" / f"{sid}.jsonl"
        assert log.is_file()
        for state in ("done", "archived", "open"):
            agent.call("skink/items", action="update", id=top, state=state)
            assert agent.drafts()["items"][top] == "top words", state
        agent.call("skink/items", action="remove", id=top)
        assert agent.drafts() == {"new": "new words", "items": {other: "other words"}}
        assert not log.exists()
        # When its words can't be deleted, nothing else is.
        blocked = store / "items" / "drafts.json.tmp"
        (blocked / "x").mkdir(parents=True)
        sid = agent.call("session/new", cwd=str(store), mcpServers=[])["sessionId"]
        agent.call("session/prompt", sessionId=sid, prompt=[{"type": "text", "text": "hello"}])
        agent.call("skink/items", action="update", id=other, sessionId=sid)
        agent.refuse("skink/items", action="remove", id=other)
        assert agent.call("skink/items")["items"][0]["sessionId"] == sid
        assert (store / "tasks" / f"{sid}.jsonl").is_file()
        assert agent.drafts()["items"] == {other: "other words"}
        (blocked / "x").rmdir()
        blocked.rmdir()
        agent.call("skink/items", action="remove", id=other)
        assert agent.drafts() == {"new": "new words", "items": {}}
    kept = (store / "items" / "drafts.json").read_text(encoding="utf-8")
    assert "top words" not in kept and "child words" not in kept
print("PASS (c) words go with a deleted task, not with a completed one")

# (d) Words this build can't read are reported and never written over. The
# list still works, but a task can't be deleted while its words may be there.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "damaged"
    with Agent(store) as agent:
        ident = agent.add("precious")
        agent.save("half a thought", ident)
    path = store / "items" / "drafts.json"
    good = json.loads(path.read_text(encoding="utf-8"))
    unreadable = {"reason": "drafts_unreadable"}
    for raw in (path.read_bytes()[:-9], b"", b"[]",
                json.dumps({**good, "version": 2}).encode(),
                json.dumps({**good, "new": 7}).encode(),
                json.dumps({**good, "items": []}).encode(),
                json.dumps({**good, "items": {ident: 7}}).encode()):
        path.write_bytes(raw)
        with Agent(store) as agent:
            assert agent.refuse("skink/drafts")["data"] == unreadable, raw
            assert agent.refuse("skink/drafts", action="set", text="x")["data"] == unreadable, raw
            assert agent.refuse("skink/items", action="remove", id=ident)["data"] == unreadable, raw
            assert len(agent.call("skink/items")["items"]) == 1
            agent.call("skink/items", action="update", id=ident, state="open")
        assert path.read_bytes() == raw
    # A field a later build added at this version is kept through a save.
    path.write_text(json.dumps({**good, "later": {"a": 1}}), encoding="utf-8")
    with Agent(store) as agent:
        agent.save("more", ident)
    assert json.loads(path.read_text(encoding="utf-8"))["later"] == {"a": 1}
print("PASS (d) unreadable words are reported and left alone")

# A folder name outside the Windows code page must not mask the draft error.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "木🧺"
    with Agent(store) as agent:
        agent.save("half a thought")
        assert agent.drafts()["new"] == "half a thought"
    path = store / "items" / "drafts.json"
    path.write_bytes(b"torn")
    with Agent(store) as agent:
        error = agent.refuse("skink/drafts")
        assert error.get("data") == {"reason": "drafts_unreadable"}, error
    assert path.read_bytes() == b"torn"
print("PASS (d) the unreadable draft error survives a non-ASCII path")

# (e) Words typed before the first task leave a new store new: it still gets
# its first-day suggestions.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "fresh"
    with Agent(store) as agent:
        agent.save("my first")
        assert len(agent.call("skink/suggestions")["suggestions"]) == 3
print("PASS (e) unsent words don't cost the first-day suggestions")


class Model(BaseHTTPRequestHandler):
    """An online model that keeps what it's sent, and answers when it's let."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        self.server.sent.append(self.rfile.read(int(self.headers["Content-Length"])).decode())
        self.server.asked.set()
        self.server.release.wait(20)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        event = {"choices": [{"delta": {"content": "Hello."}, "finish_reason": "stop"}]}
        self.wfile.write(f"data: {json.dumps(event)}\n\ndata: [DONE]\n\n".encode())


# (f) They can be saved while a turn runs, and the model never sees them, nor
# does the conversation, then or in the next turn.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "running"
    server = ThreadingHTTPServer(("127.0.0.1", 0), Model)
    server.sent, server.asked, server.release = [], threading.Event(), threading.Event()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    config = {"api": f"http://127.0.0.1:{server.server_port}/v1", "model": "test-model", "key": "test-only"}
    with Agent(store, "--gateway", real, config) as agent:
        ident = agent.add("say hello")
        agent.save("marzipan for a new task")
        sid = agent.call("session/new", cwd=str(store), mcpServers=[])["sessionId"]
        agent.call("skink/items", action="update", id=ident, sessionId=sid)
        prompt = lambda text: agent.ask("session/prompt", sessionId=sid, prompt=[{"type": "text", "text": text}])
        turn = prompt("say hello")
        assert server.asked.wait(20), "the model was never asked"
        agent.save("marzipan as a reply", ident)
        assert agent.drafts()["items"] == {ident: "marzipan as a reply"}
        assert not server.release.is_set(), "the turn was still running"
        server.release.set()
        assert "result" in agent.answer(turn)
        assert "result" in agent.answer(prompt("and again"))
        assert agent.drafts() == {"new": "marzipan for a new task", "items": {ident: "marzipan as a reply"}}
        assert "Hello." in "".join(agent.told) and "marzipan" not in "".join(agent.told)
    assert len(server.sent) >= 2 and "say hello" in server.sent[0], server.sent
    assert "marzipan" not in "".join(server.sent)
    holding = [p.name for p in store.rglob("*") if p.is_file() and "marzipan" in p.read_text(encoding="utf-8", errors="ignore")]
    assert holding == ["drafts.json"], holding
    server.shutdown()
print("PASS (f) words saved during a turn stay out of the model and the conversation")
