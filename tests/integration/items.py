"""The to-do list the agent keeps: items nobody has run, items that start
from a page, the session that ran an item, finishing, archiving, putting
back and removing, and what a restart or a damaged file does to them.
Uses tasks-agent, the scripted local provider tasks.py also uses."""
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if hasattr(signal, "alarm"):
    signal.alarm(120)

# The scripted agent always has a provider, so the settings check needs the
# real one.
binary, real = sys.argv[1:]
UUID7 = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}")
STAMP = re.compile(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ")


class Agent:
    def __init__(self, store, source="local", binary=binary, client="acp", env=None):
        self.proc = subprocess.Popen(
            [binary, client, source, str(store)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8", env=env,
        )
        self.serial = 0
        if client == "gecko":
            self.proc.stdout.readline()  # says that it's ready
        self.call("initialize", protocolVersion=1)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)

    def reply(self, method, **params):
        """The reply to one request, past any notifications before it."""
        self.serial += 1
        print(json.dumps({"jsonrpc": "2.0", "id": self.serial, "method": method,
                          "params": params}), file=self.proc.stdin, flush=True)
        self.notices = []
        while True:
            line = self.proc.stdout.readline()
            assert line, "agent disconnected"
            message = json.loads(line)
            if message.get("id") == self.serial and "method" not in message:
                return message
            self.notices.append(message)

    def call(self, method, **params):
        reply = self.reply(method, **params)
        assert "result" in reply, (method, params, reply)
        return reply["result"]

    def refuse(self, method, **params):
        reply = self.reply(method, **params)
        assert "error" in reply, (method, params, reply)
        return reply["error"]

    def items(self, **params):
        return self.call("skink/items", **params)["items"]

    def item(self, **params):
        return self.call("skink/items", **params)["item"]

    def run(self, store, text):
        sid = self.call("session/new", cwd=str(store), mcpServers=[])["sessionId"]
        self.call("session/prompt", sessionId=sid, prompt=[{"type": "text", "text": text}])
        return sid


def texts(items):
    return [item.get("text") for item in items]


# (a) Add, edit, tick off, put back and archive, all across a restart.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "Liste d’été"
    with Agent(store) as agent:
        assert agent.items() == []
        laundry = agent.item(action="add", text="fold the laundry")
        assert UUID7.fullmatch(laundry["identifier"]), laundry
        assert STAMP.fullmatch(laundry["created_at"]) and laundry["state"] == "open"
        assert not {"url", "parent", "sessionId", "status", "finished_at"} & laundry.keys()
        page = agent.item(action="add", url="https://example.com/walden")
        assert page["url"] == "https://example.com/walden" and "text" not in page
        assert texts(agent.items()) == ["fold the laundry", None]
        ident = laundry["identifier"]
        shouted = agent.item(action="update", id=page["identifier"], url="HTTPS://Example.com/walden")
        assert shouted["url"] == "HTTPS://Example.com/walden"
        edited = agent.item(action="update", id=ident, text="fold the laundry 🧺")
        assert edited["text"] == "fold the laundry 🧺"
        assert edited["identifier"] == ident and edited["created_at"] == laundry["created_at"]
        done = agent.item(action="update", id=ident, state="done")
        assert STAMP.fullmatch(done["finished_at"])
    with Agent(store) as agent:
        # Ticked off but not yet archived: still on the list.
        assert agent.items()[0] == done
        archived = agent.item(action="update", id=ident, state="archived")
        assert archived["finished_at"] == done["finished_at"]
        assert texts(agent.items()) == [None]
        assert agent.items(archived=True) == [archived]
        back = agent.item(action="update", id=ident, state="open")
        assert "finished_at" not in back
        assert agent.items(archived=True) == []
    with Agent(store) as agent:
        assert [i["state"] for i in agent.items()] == ["open", "open"]
        assert agent.call("skink/items", action="remove", id=ident) == {}
        assert texts(agent.items()) == [None]
        agent.refuse("skink/items", action="update", id=ident, state="open")
        agent.refuse("skink/items", action="remove", id=ident)
print("PASS (a) add, edit, tick off, archive, put back and remove survive a restart")

# (b) Bad requests change nothing.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad"
    with Agent(store) as agent:
        ident = agent.item(action="add", text="keep me")["identifier"]
        before = (store / "items" / "items.json").read_bytes()
        for bad in (
            {"action": "add"},
            {"action": "add", "text": " \n\t"},
            {"action": "add", "text": 7},
            {"action": "add", "text": "x" * 5000},
            {"action": "add", "text": "nul\0"},
            {"action": "add", "url": "javascript:alert(1)"},
            {"action": "add", "url": "file:///etc/passwd"},
            {"action": "add", "text": "x", "page": "https://example.com"},
            {"action": "update", "id": ident, "page": 7},
            {"action": "update", "id": ident, "page": "x" * 9000},
            {"action": "update", "id": ident, "page": "javascript:alert(1)"},
            {"action": "update", "id": ident, "page": "file:///etc/passwd"},
            {"action": "add", "text": "x", "parent": "nobody"},
            {"action": "add", "text": "x", "state": "done"},
            {"action": "add", "text": "x", "identifier": ident},
            {"action": "update", "id": ident},
            {"action": "update", "id": ident, "state": "paused"},
            {"action": "update", "id": ident, "text": ""},
            {"action": "update", "id": ident, "parent": ident},
            {"action": "update", "id": ident, "sessionId": "native-99"},
            {"action": "update", "id": ident, "sessionId": "../../chats"},
            {"action": "update", "id": "nobody", "text": "x"},
            {"action": "clear"},
            {"action": None},
            {"action": "remove"},
            {"archived": "yes"},
            {"surprise": 1},
        ):
            agent.refuse("skink/items", **bad)
        assert (store / "items" / "items.json").read_bytes() == before
        assert texts(agent.items()) == ["keep me"]
    # A settings process has no chats, so it can't honor a removal.
    with Agent(store, "--setup", real) as agent:
        agent.refuse("skink/items")
print("PASS (b) malformed requests are refused and write nothing")

# (c) An item's run: status and result show on it, archiving keeps the
# transcript, and removing the item deletes chat and log.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "runs"
    with Agent(store) as agent:
        ident = agent.item(action="add", text="hello there")["identifier"]
        other = agent.item(action="add", text="other")["identifier"]
        sid = agent.run(store, "hello there")
        ran = agent.item(action="update", id=ident, sessionId=sid)
        assert ran["sessionId"] == sid and ran["status"] == "idle" and ran["result"] == "OK"
        assert UUID7.fullmatch(ran["taskIdentifier"])
        # One session belongs to one item, and an item keeps its session.
        agent.refuse("skink/items", action="update", id=other, sessionId=sid)
        second = agent.run(store, "another")
        agent.refuse("skink/items", action="update", id=ident, sessionId=second)
        agent.item(action="update", id=ident, state="archived")
    with Agent(store) as agent:
        assert agent.items(archived=True)[0]["result"] == "OK"
        agent.item(action="update", id=ident, state="open")
        agent.call("session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        replayed = [n["params"]["update"]["content"]["text"] for n in agent.notices
                    if n["method"] == "session/update"]
        assert replayed == ["hello there", "OK"], replayed
        log = store / "tasks" / f"{sid}.jsonl"
        assert log.is_file()
        agent.call("skink/items", action="remove", id=ident)
        assert not log.exists()
        assert sid not in json.loads((store / "chats.json").read_text(encoding="utf-8"))
        assert second in json.loads((store / "chats.json").read_text(encoding="utf-8"))
        # A chat deleted on its own leaves the item, with no run to show.
        agent.item(action="update", id=other, sessionId=second)
        agent.call("session/delete", sessionId=second)
        left = agent.items()
        assert texts(left) == ["other"] and "sessionId" not in left[0], left
        third = agent.run(store, "again")
        assert agent.item(action="update", id=other, sessionId=third)["sessionId"] == third
print("PASS (c) a run shows on its item, is kept by the archive and goes with a removal")

# (d) Nesting: an archived parent takes its children off the list without
# changing them, and removing it removes them and their runs.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "nested"
    with Agent(store) as agent:
        top = agent.item(action="add", text="plan a trip")["identifier"]
        child = agent.item(action="add", text="find a train", parent=top)
        assert child["parent"] == top
        agent.item(action="add", text="compare fares", parent=child["identifier"])
        agent.item(action="add", text="unrelated")
        sid = agent.run(store, "hello")
        agent.item(action="update", id=child["identifier"], sessionId=sid)
        agent.item(action="update", id=top, state="archived")
        assert texts(agent.items()) == ["unrelated"]
        assert [i["state"] for i in agent.items(archived=True)] == ["archived", "open", "open"]
        agent.item(action="update", id=top, state="open")
        assert len(agent.items()) == 4
        agent.call("skink/items", action="remove", id=top)
        assert texts(agent.items()) == ["unrelated"]
        assert not (store / "tasks" / f"{sid}.jsonl").exists()
print("PASS (d) nested items follow their parent off the list, back, and out")

# (e) A list this build can't read is an error, never an empty list, and
# is never written over.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "damaged"
    with Agent(store) as agent:
        agent.item(action="add", text="precious")
    path = store / "items" / "items.json"
    good = json.loads(path.read_text(encoding="utf-8"))
    damaged = [path.read_bytes()[:-9], b"", b"[]",
               json.dumps({**good, "version": 2}).encode(),
               json.dumps({**good, "items": [{"text": "no identifier"}]}).encode(),
               json.dumps({**good, "items": good["items"] * 2}).encode(),
               json.dumps({**good, "items": [{**good["items"][0], "parent": "gone"}]}).encode(),
               json.dumps({**good, "items": [{**good["items"][0], "page": 7}]}).encode(),
               json.dumps({**good, "items": [{**good["items"][0], "sessionId": "../x"}]}).encode(),
               json.dumps({**good, "items": [
                   {**good["items"][0], "sessionId": "native-1"},
                   {**good["items"][0], "sessionId": "native-1", "identifier": "b"},
               ]}).encode()]
    for raw in damaged:
        path.write_bytes(raw)
        with Agent(store) as agent:
            for asked in ({}, {"archived": True, "query": "precious"}):
                assert agent.refuse("skink/items", **asked)["data"] == {"reason": "items_unreadable"}, raw
            assert "data" not in agent.refuse("skink/items", archived=False, query="x")
            assert agent.refuse("skink/items", action="add", text="x")["data"] == {
                "reason": "items_unreadable"}
        assert path.read_bytes() == raw
    # A field a later build added at this version is kept through an edit.
    good["items"][0]["later"] = {"a": 1}
    path.write_text(json.dumps(good), encoding="utf-8")
    with Agent(store) as agent:
        agent.item(action="update", id=good["items"][0]["identifier"], text="still here")
    assert json.loads(path.read_text(encoding="utf-8"))["items"][0]["later"] == {"a": 1}
print("PASS (e) an unreadable list is reported and left alone")

# A folder name outside the Windows code page must not mask the list error.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "木🧺"
    with Agent(store) as agent:
        agent.item(action="add", text="precious")
        assert texts(agent.items()) == ["precious"]
    path = store / "items" / "items.json"
    path.write_bytes(b"torn")
    with Agent(store) as agent:
        error = agent.refuse("skink/items")
        assert error.get("data") == {"reason": "items_unreadable"}, error
    assert path.read_bytes() == b"torn"
print("PASS (e) the unreadable list error survives a non-ASCII path")

# (f) A chat started with another provider stays readable and removable here,
# and goes on here only once the client says the person agreed to share it.
def hand_over(store, sid, foreign="codex-1", home="codex"):
    """Makes a finished chat look like one another provider ran."""
    chats = json.loads((store / "chats.json").read_text(encoding="utf-8"))
    (store / home).mkdir(parents=True, exist_ok=True)
    (store / home / "chats.json").write_text(json.dumps({foreign: chats[sid]}), encoding="utf-8")
    log = store / "tasks" / f"{foreign}.jsonl"
    log.write_bytes((store / "tasks" / f"{sid}.jsonl").read_bytes())
    return store / home / "chats.json", log


# A failed save of the list, or of another provider's missing sequence,
# must leave the whole task intact and allow a retry in this process.
for failure in ("sequence", "list"):
    with tempfile.TemporaryDirectory() as root:
        store = Path(root)
        with Agent(store) as agent:
            sid = agent.run(store, "hello")
            if failure == "sequence":
                chats, log = hand_over(store, sid)
                sid = "codex-1"
                blocked = chats.parent / "chat-sequence.tmp"
            else:
                chats = store / "chats.json"
                log = store / "tasks" / f"{sid}.jsonl"
                blocked = store / "items" / "items.json.tmp"
            ident = agent.item(action="add", text="keep until removed")["identifier"]
            agent.item(action="update", id=ident, sessionId=sid)
            agent.call("skink/drafts", action="set", id=ident, text="not sent")
            files = [chats, log, store / "items/items.json", store / "items/drafts.json"]
            before = [file.read_bytes() for file in files]
            blocked.mkdir()
            (blocked / "stop").touch()
            agent.call("_goose/unstable/providers/complete",
                       messages=[{"role": "user", "text": "hello"}])
            agent.refuse("skink/items", action="remove", id=ident)
            assert [file.read_bytes() for file in files] == before
            assert agent.items()[0]["sessionId"] == sid
            (blocked / "stop").unlink()
            blocked.rmdir()
            agent.call("skink/items", action="remove", id=ident)
            assert not agent.items() and not log.exists()
            assert sid not in json.loads(chats.read_text(encoding="utf-8"))
            assert ident not in agent.call("skink/drafts")["items"]
            assert not (store / "items/removing").exists()
            agent.call("session/new", cwd=str(store), mcpServers=[])


# Interrupt removal of a branch that spans two providers. Two settings
# processes can start together, before the chat provider opens its store.
from concurrent.futures import ThreadPoolExecutor


def restart(store):
    with Agent(store, "--setup", real):
        pass


points = ["staging", "staged", "renaming", "before", "after", "cleanup", "full", "refused"]
if os.name == "posix" and os.geteuid() != 0:
    points.append("denied")
for point in points:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root)
        env = dict(os.environ, SKINK_TEST_REMOVAL_CRASH=point)
        with Agent(store, env=env) as agent:
            keep = agent.item(action="add", text="keep")["identifier"]
            top = agent.item(action="add", text="parent")["identifier"]
            child = agent.item(action="add", parent=top, text="child")["identifier"]
            sid = agent.run(store, "mine")
            chats, log = hand_over(store, sid)
            agent.item(action="update", id=top, sessionId=sid)
            agent.item(action="update", id=child, sessionId="codex-1")
            agent.call("skink/drafts", action="set", id=child, text="unsent")
            files = [chats, log, store / "chats.json", store / "tasks" / f"{sid}.jsonl",
                     store / "items/items.json", store / "items/drafts.json"]
            before = [file.read_bytes() for file in files]
            if point == "full":
                error = agent.refuse("skink/items", action="remove", id=top)
                assert error["data"] == {"reason": "no_space"}
                assert (store / "items/removing/list").exists()
                agent.call("skink/items", action="remove", id=top)
            elif point == "refused":
                agent.refuse("skink/items", action="remove", id=top)
                assert (store / "items/removing/list").exists()
                # Nothing was done with this one, and the reason says so.
                error = agent.refuse("skink/items", action="update", id=keep, page=None)
                assert error.get("data") == {"reason": "items_unreadable"}, error
                agent.call("skink/items", action="remove", id=top)
            elif point == "denied":
                # The draft and both transcripts are already replaced when
                # the first task log cannot be moved. Undo all three.
                (store / "tasks").chmod(0o500)
                try:
                    agent.refuse("skink/items", action="remove", id=top)
                finally:
                    (store / "tasks").chmod(0o700)
                assert [file.read_bytes() for file in files] == before
                agent.call("skink/items", action="remove", id=top)
            else:
                other = dict(os.environ, SKINK_TEST_SECOND_STORE="1")
                with Agent(store, env=other) as survivor:
                    try:
                        agent.reply("skink/items", action="remove", id=top)
                    except AssertionError:
                        pass
                    assert agent.proc.wait(timeout=10) == 73, point
                    if point == "before":
                        survivor.call("skink/drafts", action="set", id=keep, text="later")
                        expected = json.loads(before[-1])
                        expected["items"][keep] = "later"
                        assert json.loads(files[-1].read_bytes()) == expected
                        before[-1] = files[-1].read_bytes()
        with ThreadPoolExecutor(2) as pool:
            list(pool.map(restart, [store, store]))
        for _ in range(2):
            with Agent(store) as agent:
                assert not (store / "items/removing").exists()
                assert not list(store.rglob("*.tmp"))
                if point in ("staging", "staged", "renaming", "before"):
                    assert [file.read_bytes() for file in files] == before, point
                    assert len(agent.items()) == 3
                else:
                    assert [item["identifier"] for item in agent.items()] == [keep]
                    assert not agent.call("skink/drafts")["items"]
                    assert not log.exists() and not files[3].exists()
                    assert not json.loads(chats.read_bytes())
                    assert sid not in json.loads(files[2].read_bytes())
print("PASS removal survives failed writes, interrupted renames and concurrent recovery")


# An agent that starts while another one is still finishing an interrupted
# removal waits for it, however long that takes.
if os.name == "posix":
    import fcntl
    import threading
    with tempfile.TemporaryDirectory() as root:
        store = Path(root)
        with Agent(store, env=dict(os.environ, SKINK_TEST_REMOVAL_CRASH="staged")) as agent:
            top = agent.item(action="add", text="kept")["identifier"]
            try:
                agent.reply("skink/items", action="remove", id=top)
            except AssertionError:
                pass
            assert agent.proc.wait(timeout=10) == 73
        with open(store / "items/lock", "a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            # A stalled recovery must not hang startup or open a partial store.
            refused = subprocess.run([binary, "gecko", "local", str(store)], input="",
                                     capture_output=True, text=True, timeout=6)
            assert refused.returncode == 4 and refused.stdout.strip() == "skink-agent in use", refused
            began = time.monotonic()
            threading.Timer(1, fcntl.flock, (lock, fcntl.LOCK_UN)).start()
            with Agent(store) as agent:
                assert time.monotonic() - began > 0.9, "it didn't wait"
                assert [item["identifier"] for item in agent.items()] == [top]
    print("PASS a start waits for another agent's recovery")


GATEWAY = "a" * 64
for foreign, home in (("codex-1", "codex"), (f"gateway-{GATEWAY}-1", f"gateways/{GATEWAY}")):
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "providers"
        cwd = str(store)
        with Agent(store) as agent:
            sid = agent.run(store, "hello")
        chats, log = hand_over(store, sid, foreign, home)
        with Agent(store) as agent:
            ident = agent.item(action="add", text="ran elsewhere")["identifier"]
            agent.item(action="update", id=ident, sessionId=foreign)
            before = chats.read_bytes()
            agent.call("session/load", sessionId=foreign, cwd=cwd, mcpServers=[])
            assert "hello" in json.dumps(agent.notices), agent.notices
            words = [{"type": "text", "text": "go on"}]
            for meta in ({}, {"_meta": {"skinkShare": "yes"}}):
                error = agent.refuse("session/prompt", sessionId=foreign, prompt=words, **meta)
                assert error["data"] == {"reason": "other_provider"}, error
            assert chats.read_bytes() == before, "reading, and a refusal, change nothing"
            agent.call("session/prompt", sessionId=foreign, prompt=words, _meta={"skinkShare": True})
            turns = json.loads(chats.read_text(encoding="utf-8"))[foreign]["turns"]
            assert [t["user"] for t in turns] == ["hello", "go on"], turns
            assert foreign not in json.loads((store / "chats.json").read_text(encoding="utf-8"))
        with Agent(store) as agent:
            agent.call("skink/items", action="remove", id=ident)
            assert agent.items() == [] and not log.exists()
            assert json.loads(chats.read_text(encoding="utf-8")) == {}
            assert sid in json.loads((store / "chats.json").read_text(encoding="utf-8"))

# A chat that another process may still be running isn't touched, not even to
# close the turn it left open.
if os.name == "posix":
    import fcntl

    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "providers"
        with Agent(store) as agent:
            sid = agent.run(store, "hello")
        chats, log = hand_over(store, sid)
        lines = log.read_bytes().splitlines(keepends=True)
        assert json.loads(lines[-1])["type"] == "turn_end", lines[-1]
        log.write_bytes(b"".join(lines[:-1]))
        with open(store / "codex" / "chats.json.lock", "w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            with Agent(store) as agent:
                before = log.read_bytes()
                agent.refuse("session/load", sessionId="codex-1", cwd=str(store), mcpServers=[])
                assert log.read_bytes() == before, "a refused load wrote to the log"
            with Agent(store, client="gecko") as agent:
                ident = agent.item(action="add", text="hello")["identifier"]
                agent.item(action="update", id=ident, sessionId="codex-1", page="https://example.org/")
                agent.refuse("skink/items", action="update", id=ident, page=None, closedPage=True)
                assert log.read_bytes() == before, "a refused close wrote to the log"
                assert agent.items()[0]["page"] == "https://example.org/"
                # The other process gives an item its chat just as it's closed.
                ident = agent.item(action="add", text="later")["identifier"]
                agent.item(action="update", id=ident, page="https://example.org/")
                saved = store / "items" / "items.json"
                with open(store / "items" / "lock", "r+") as listed:
                    fcntl.flock(listed, fcntl.LOCK_EX)
                    print(json.dumps({"jsonrpc": "2.0", "id": 900, "method": "skink/items", "params": {
                        "action": "update", "id": ident, "page": None, "closedPage": True}}), file=agent.proc.stdin, flush=True)
                    time.sleep(0.5)  # it's waiting for the list by now
                    doc = json.loads(saved.read_text(encoding="utf-8"))
                    first, last = doc["items"]
                    last["sessionId"] = first.pop("sessionId")
                    saved.write_text(json.dumps(doc), encoding="utf-8")
                refused = json.loads(agent.proc.stdout.readline())
                assert refused["id"] == 900 and "error" in refused, refused
                assert log.read_bytes() == before, "wrote to a chat another process has"
                assert agent.items()[1]["page"] == "https://example.org/"

# A store that can't be opened, or a provider this build doesn't know, blocks
# the whole removal rather than leaving a transcript behind.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "providers"
    with Agent(store) as agent:
        top = agent.item(action="add", text="mixed")["identifier"]
        mine = agent.item(action="add", text="ran here", parent=top)["identifier"]
        away = agent.item(action="add", text="ran elsewhere", parent=top)["identifier"]
        sid = agent.run(store, "hello")
        agent.item(action="update", id=mine, sessionId=sid)
        log = store / "tasks" / f"{sid}.jsonl"
        (store / "tasks" / "codex-1.jsonl").write_bytes(log.read_bytes())
        agent.item(action="update", id=away, sessionId="codex-1")
        (store / "codex").mkdir()
        (store / "codex" / "chats.json").write_text("torn", encoding="utf-8")
        assert agent.refuse("skink/items", action="remove", id=top)["data"] == {"reason": "other_provider"}
        (store / "tasks" / "later-1.jsonl").write_bytes(log.read_bytes())
        extra = agent.item(action="add", text="from a later build")["identifier"]
        agent.item(action="update", id=extra, sessionId="later-1")
        assert agent.refuse("skink/items", action="remove", id=extra)["data"] == {"reason": "other_provider"}
        assert len(agent.items()) == 4 and log.exists()
print("PASS (f) another provider's chat can be read and removed, and continues only after a yes")

# (g) A chat whose log can't be read still exists: its item keeps the link,
# and a removal deletes it or refuses, never leaves it behind.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "unreadable"
    with Agent(store) as agent:
        ident = agent.item(action="add", text="damaged run")["identifier"]
        sid, spare = agent.run(store, "hello"), agent.run(store, "spare")
        agent.item(action="update", id=ident, sessionId=sid)
        log = store / "tasks" / f"{sid}.jsonl"
        log.write_text("torn", encoding="utf-8")
        assert agent.items()[0]["sessionId"] == sid
        agent.refuse("skink/items", action="update", id=ident, sessionId=spare)
        agent.call("skink/items", action="remove", id=ident)
        assert not log.exists()
        assert sid not in json.loads((store / "chats.json").read_text(encoding="utf-8"))

        away = agent.item(action="add", text="ran elsewhere")["identifier"]
        foreign = store / "tasks" / "codex-1.jsonl"
        foreign.write_bytes((store / "tasks" / f"{spare}.jsonl").read_bytes())
        agent.item(action="update", id=away, sessionId="codex-1")
        foreign.write_text("torn", encoding="utf-8")
        assert agent.items()[0]["sessionId"] == "codex-1"
        agent.call("skink/items", action="remove", id=away)
        assert not foreign.exists() and agent.items() == []
        agent.item(action="add", text="ran elsewhere")
        # A tasks folder that can't be read costs the results, not the list.
        if os.name == "posix" and os.geteuid() != 0:
            (store / "tasks").chmod(0)
            try:
                assert texts(agent.items()) == ["ran elsewhere"]
            finally:
                (store / "tasks").chmod(0o700)
print("PASS (g) an unreadable chat keeps its item and is never left behind by a removal")

# (h) The page beside an item's chat: kept apart from the url it started
# from, on disk once reported even if the agent is killed, and closed is
# remembered as closed rather than as never opened.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "pages"
    with Agent(store) as agent:
        started = agent.item(action="add", url="https://example.com/walden")
        ident = started["identifier"]
        other = agent.item(action="add", text="read outside")["identifier"]
        assert "page" not in started
        agent.item(action="update", id=ident, page="https://example.com/1")
        shown = agent.item(action="update", id=ident, page="https://example.com/2?q=a@b#c")
        assert shown["page"] == "https://example.com/2?q=a@b#c"
        assert shown["url"] == "https://example.com/walden"
        assert "page" not in agent.items()[1]
        agent.proc.kill()
        agent.proc.wait(timeout=10)
    with Agent(store) as agent:
        assert agent.items()[0] == shown
        closed = agent.item(action="update", id=ident, page=None)
        assert closed["page"] is None and closed["url"] == "https://example.com/walden"
        for given, kept in (
            ("https://sam:secret@example.com/a", "https://example.com/a"),
            ("HTTP://a@b@example.com", "HTTP://example.com"),
            ("https:///sam:secret@example.com/a", "https:///example.com/a"),
            ("https://\\sam:secret@example.com/a", "https://\\example.com/a"),
            ("https://sam:secret@example.com", "https://example.com"),
            ("https://" + "x" * 8184, "https://" + "x" * 8184),
            ("https://example.com\\@evil.example/", "https://example.com\\@evil.example/"),
            ("https://example.com/@sam", "https://example.com/@sam"),
        ):
            assert agent.item(action="update", id=other, page=given)["page"] == kept, given
    saved = (store / "items" / "items.json").read_text(encoding="utf-8")
    assert "secret" not in saved
    with Agent(store) as agent:
        first, second = agent.items()
        assert "page" in first and first["page"] is None
        assert second["page"] == "https://example.com/@sam"
        agent.call("skink/items", action="remove", id=other)
    assert "@sam" not in (store / "items" / "items.json").read_text(encoding="utf-8")
print("PASS (h) an item's page survives a kill, stays closed, and goes with the item")

# (i) Finding a task that's off the list by what was said in it, whichever
# provider ran it, with the words that matched.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "find"

    def say(sid, question, answer):
        """Gives a finished chat other words, as another turn would log them."""
        log = store / "tasks" / f"{sid}.jsonl"
        lines = [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]
        for event in lines[1:]:
            if event["type"] == "turn_start":
                event["question"] = question
            if event["type"] == "text":
                event["text"] = answer
        log.write_text("".join(json.dumps(line) + "\n" for line in lines), encoding="utf-8")

    def ran(text, answer, state="archived", foreign=None):
        ident = agent.item(action="add", text=text)["identifier"]
        sid = agent.run(store, text)
        if foreign:
            hand_over(store, sid, foreign)
            sid = foreign
        say(sid, text, answer)
        agent.item(action="update", id=ident, sessionId=sid)
        agent.item(action="update", id=ident, state=state)
        return ident

    def find(query):
        return [(i["text"], i.get("match")) for i in agent.items(archived=True, query=query)]

    with Agent(store) as agent:
        ran("What’s Walden about?", "He went to\nsuck out all the **marrow** of life, he says.")
        ran("Hold two places in Saturday’s pottery class", "Both places are held.")
        ran("Plan a trip", "Le café près de la gare. 東京駅の近くです。", foreign="codex-1")
        ran("Still open, about marrow", "marrow", state="open")
        agent.item(action="update", state="archived", id=agent.item(
            action="add", url="https://example.com/gardening")["identifier"])
        walden = "What’s Walden about?"
        said = {"role": "assistant", "text": "marrow of life, he"}
        assert find("marrow") == [(walden, said)], find("marrow")
        assert find("MARR") == [(walden, said)], "found while it's still being typed"
        assert find("what did skink say about marrow in walden?") == [(walden, said)]
        assert find("walden") == [(walden, None)], "its own name says why"
        assert find("saturdays pottery") == [] and len(find("saturday's pottery")) == 1
        assert find("arrow") == [], "a word is matched from its start"
        assert find("marrow pottery") == [], "every word has to be in one task"
        assert find("cafe")[0] == ("Plan a trip", {"role": "assistant", "text": "café près de la"})
        assert find("京駅")[0][0] == "Plan a trip"
        ran("Letters", "Ame\u0301lie sent a para\u00adphrase, the shop\u2018s own.", foreign="codex-2")
        assert find("amélie")[0] == ("Letters", {"role": "assistant", "text": "Ame\u0301lie sent a para\u00adphrase"})
        assert len(find("paraphrase")) == len(find("shop")) == 1
        ran("Notes", "あ" * 50 + "大阪城へ行くWalden")
        assert find("大阪")[0][1]["text"].startswith("大阪城"), find("大阪")
        assert [name for name, _ in find("walden")] == ["Notes", walden], "a word beside Japanese"
        # Letters stored in pieces: the quote still starts at the match.
        ran("Pieces", "\u1100\u1161\u11ab\u1103\u1161 か\u3099大仏")
        assert find("다")[0][1]["text"] == "\u1103\u1161 か\u3099大仏", find("다")
        assert find("大仏")[0][1]["text"] == "大仏", find("大仏")
        # The words come from the message that holds most of them.
        ran("Two parts", "a heron", state="open")
        both = agent.items()[-1]
        log = store / "tasks" / f"{both['sessionId']}.jsonl"
        lines = log.read_text(encoding="utf-8").splitlines()
        lines += [json.dumps({"type": "turn_start", "question": "Handed back the page", "handedBack": True}),
                  json.dumps({"type": "turn_end", "stopReason": "end_turn"}),
                  json.dumps({"type": "turn_start", "question": "and?"}),
                  json.dumps({"type": "text", "text": "The bittern and the heron"}),
                  json.dumps({"type": "turn_end", "stopReason": "end_turn"})]
        log.write_text("\n".join(lines) + "\n", encoding="utf-8")
        agent.item(action="update", id=both["identifier"], state="archived")
        assert find("heron bittern")[0][1]["text"] == "bittern and the heron"
        assert find("handed") == [], "what a button sends isn't something they said"
        assert agent.items(archived=True, query="gardening")[0]["url"].endswith("/gardening")
        assert find("") == [] and find(" ?! ") == []
        assert len(find("what about")) == 1, "words this common still count on their own"
        assert "match" not in (store / "items" / "items.json").read_text(encoding="utf-8")
        for bad in ({"query": "x"}, {"archived": False, "query": "x"},
                    {"archived": True, "query": 7}, {"archived": True, "query": "x" * 5000},
                    {"archived": True, "query": "x", "limit": 3}):
            agent.refuse("skink/items", **bad)
        # One log that can't be read costs only what was said in it.
        for log in (store / "tasks").glob("*.jsonl"):
            log.write_text("torn", encoding="utf-8")
        assert find("marrow") == [] and find("walden") == [(walden, None)]
        # The newest first, and no more than a screenful.
        for n in range(25):
            ident = agent.item(action="add", text=f"note {n}")["identifier"]
            agent.item(action="update", id=ident, state="archived")
        assert len(find("note")) == 20 and find("note")[0][0] == "note 24"
print("PASS (i) a task off the list is found by what was said in it")

# (j) Who typed it. After a restart the browser no longer knows which words the
# person typed, and what they typed is remembered. So the item and each message
# keep that, and only ever from the browser: nothing else gets the mark.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "typed"
    say = lambda words: dict(prompt=[{"type": "text", "text": words}], cwd=str(store), mcpServers=[])
    with Agent(store, client="gecko") as agent:
        typed = agent.item(action="add", text="my bike is green", typed=True)
        assert typed["typed"] is True, typed
        for other in (agent.item(action="add", text="found on a page"),
                      agent.item(action="add", text="not typed", typed=False),
                      agent.item(action="add", url="https://example.com/walden")):
            assert "typed" not in other, other
        for wrong in ("yes", 1, None):
            agent.refuse("skink/items", action="add", text="x", typed=wrong)
        agent.refuse("skink/items", action="add", url="https://example.com/", typed=True)
        # An edit is the person's own, but some of the old words can still be there.
        ident = agent.items()[1]["identifier"]
        agent.refuse("skink/items", action="update", id=ident, text="y", typed=True)
        assert "typed" not in agent.item(action="update", id=ident, text="found on a page, and more")
        assert agent.item(action="update", id=typed["identifier"], text="my bike is red")["typed"] is True
        sid = agent.call("session/new", cwd=str(store), mcpServers=[])["sessionId"]
        for words, meta in (("my cat is Tom", {"skinkTyped": True}), ("from a page", {"skinkTyped": False}),
                            ("no word about it", {}), ("odd", {"skinkTyped": True, "skinkHandBack": True})):
            agent.call("session/prompt", sessionId=sid, prompt=say(words)["prompt"], _meta=meta)
    log = store / "tasks" / f"{sid}.jsonl"
    # A log from before the mark, or a damaged one, says nothing about it.
    lines = [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]
    starts = [line for line in lines if line.get("type") == "turn_start"]
    assert [start.get("typed") for start in starts] == [True, None, None, None], starts
    with Agent(store, client="gecko") as agent:
        assert [item.get("typed") for item in agent.items()] == [True, None, None, None]
        agent.call("session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        said = [n["params"]["update"] for n in agent.notices if n.get("params", {}).get("update", {}).get("sessionUpdate") == "user_message_chunk"]
        assert [(u["content"]["text"], u.get("_meta")) for u in said] == [
            ("my cat is Tom", {"skink": {"typed": True}}), ("from a page", None), ("no word about it", None), ("", None)], said
    starts[0]["typed"] = "yes"
    log.write_text("".join(json.dumps(line) + "\n" for line in lines), encoding="utf-8")
    with Agent(store, client="gecko") as agent:
        agent.call("session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        assert '"typed"' not in json.dumps(agent.notices), agent.notices
    # Another program's words aren't known to be a person's.
    with Agent(store) as agent:
        assert agent.item(action="update", id=typed["identifier"], state="done")["typed"] is True
        assert "typed" not in agent.item(action="update", id=typed["identifier"], text="from a script")
        agent.refuse("skink/items", action="add", text="x", typed=True)
        sid = agent.run(store, "from a script")
    assert '"typed"' not in (store / "tasks" / f"{sid}.jsonl").read_text(encoding="utf-8")
print("PASS (j) the item and its messages keep who typed them")
