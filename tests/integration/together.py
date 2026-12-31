"""Several tasks at once, in one agent process.

Online: a stand-in AI and a page server for each task, so that every step waits
until the test lets it go on and tasks can be interleaved exactly. One AI for
all: the scripted local provider of fixtures/tasks.cpp. Each task has words of
its own, and nothing of one may turn up in another."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from unittest.mock import patch

from memory_runtime import make_runtime

online, scripted = sys.argv[1:]
KEY = "test-only-bearer"
LIMIT = 20
if hasattr(signal, "alarm"):
    signal.alarm(880)


def take(lock):
    """The lock the agent takes, held until the file is closed."""
    if os.name == "nt":
        import msvcrt
        lock.seek(0)
        msvcrt.locking(lock.fileno(), msvcrt.LK_LOCK, 1)
    else:
        import fcntl
        fcntl.flock(lock, fcntl.LOCK_EX)


def until(check, what, seconds=LIMIT):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        found = check()
        if found:
            return found
        time.sleep(0.01)
    raise AssertionError("never happened: " + what)


def until_site_file(path, matches, what, seconds=LIMIT):
    refused = None

    def ready():
        nonlocal refused
        refused = None
        try:
            text = path.read_text()
        except FileNotFoundError:
            return False
        except PermissionError as error:
            # Windows can refuse a read while the agent replaces the file.
            refused = error
            return False
        return matches(text)

    try:
        return until(ready, what, seconds)
    except AssertionError as error:
        if refused is not None:
            raise AssertionError(f"{error}; permission denied reading {path}") from refused
        raise


def site_file_read_refusals():
    guide = Path("site-guides/https-library.example.json")
    refused = PermissionError(13, "Permission denied", str(guide))
    with (patch.object(Path, "read_text", side_effect=[refused, "old", "saved"]) as read,
          patch.object(time, "monotonic", side_effect=[0, 0, .01, .02]),
          patch.object(time, "sleep")):
        assert until_site_file(guide, lambda text: text == "saved", "guide saved", seconds=.03)
        assert read.call_count == 3
    with (patch.object(Path, "read_text", side_effect=refused) as read,
          patch.object(time, "monotonic", side_effect=[0, 0, .01, .02, .03]),
          patch.object(time, "sleep")):
        try:
            until_site_file(guide, lambda text: True, "guide saved", seconds=.03)
        except AssertionError as error:
            assert "guide saved" in str(error) and str(guide) in str(error), error
            assert error.__cause__ is refused, error
            assert read.call_count == 3
        else:
            raise AssertionError("a lasting read refusal did not fail")


def piece(task, n):
    # A short beginning is held back, so the first piece is long.
    # Trailing spaces may stay buffered until the next piece arrives.
    return ("." * 200 if n == 0 else " ") + f"{task}-{n}."


class Server(ThreadingHTTPServer):
    """The AI at /v1, and each task's own pages at /mcp, told apart by their key."""

    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.guard = threading.Lock()
        self.gates, self.asked, self.used, self.problems = {}, [], [], []
        self.now = self.most = 0
        self.refusals = {}  # task: [Retry-After, ...] still to be given
        self.mute = {}  # task: set once the AI may say whether to keep its words
        self.opens = False  # whether the browser can open pages
        self.saved = False  # whether it can run a saved tool
        self.offers = []
        self.checks = {}  # task: [check observed, page moved on]
        self.listing = {}  # task: [set once its tools are asked for, set to answer]
        self.slow = {}  # task: seconds it takes to say so
        self.vague = {}  # task: how many times more it gives no answer to that
        self.told = []  # [task, the last thing it was told]
        self.keys = []  # [task, key] of each question whether to keep words
        self.sent = []  # all the messages of each request
        self.models = []  # [task, model, whether it's that question], of everything asked
        self.base = f"http://127.0.0.1:{self.server_port}"
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def gate(self, name):
        with self.guard:
            return self.gates.setdefault(name, threading.Event())

    def handle_error(self, request, address):
        if not isinstance(sys.exc_info()[1], OSError):
            self.problems.append(repr(sys.exc_info()[1]))


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/mcp":
            return self.pages(self.headers["Authorization"].removeprefix("Bearer page-"), request)
        server = self.server
        words = [m["content"] for m in request["messages"] if m["role"] == "user"][-1]
        if "second time these steps worked" in words:
            server.gate("asked for note").set()
            return self.answer("note", "", request["messages"][-1])
        # "<what to do> task-<name>", and maybe a note of Skink's below it
        what, _, task = words.split("\n\n[Skink's note")[0].rpartition(" task-")
        what = what.rsplit("\n", 1)[-1]
        if what == "branches":
            server.offers.append("pages__library_example_page__branches" in json.dumps(request.get("tools", [])))
        others = {t for t in server.tasks if t != task and "task-" + t in json.dumps(request)}
        if others:
            server.problems.append(f"{task}'s AI was told about {others}")
        with server.guard:
            server.asked.append(task)
            server.told.append([task, words])
            server.sent.append(json.dumps(request["messages"]))
            server.models.append([task, request["model"], words.startswith("Keep this? ")])
            if words.startswith("Keep this? "):
                server.keys.append([task, self.headers["Authorization"].removeprefix("Bearer ")])
            refuse = server.refusals.get(task)
            retry = refuse.pop(0) if refuse else None
        if retry == "key":
            self.send_error(401)
            return
        if retry and retry.startswith("bridge "):
            # As the window's own service for ChatGPT says it.
            frame = json.dumps({"error": "ChatGPT unavailable", "status": 429, "retryAfter": int(retry.split()[1])})
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            return self.wfile.write(f":\n\ndata: {frame}\n\n".encode())
        if words.startswith("Keep this? ") and task in server.mute:
            server.mute[task].wait(60)
        if words.startswith("Keep this? "):
            time.sleep(server.slow.get(task, 0))
        if words.startswith("Keep this? ") and server.vague.get(task):
            server.vague[task] -= 1
            retry = "120"  # refused: longer than anyone waits
        if retry is not None:
            self.send_response(429)
            if retry:
                self.send_header("Retry-After", retry)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        with server.guard:
            server.now += 1
            server.most = max(server.most, server.now)
        try:
            self.answer(what, task, request["messages"][-1])
        finally:
            with server.guard:
                server.now -= 1

    def answer(self, what, task, last):
        server = self.server
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def event(delta, finish=None):
            data = {"choices": [{"delta": delta, "finish_reason": finish}]}
            self.wfile.write(f"data: {json.dumps(data)}\n\n".encode())
            self.wfile.flush()

        what = what.removeprefix("Forget it and ")
        what = "hold" if what.endswith(", hold") else what
        if "Answer with one word" in str(last["content"]):
            event({"content": "yes"}, "stop")
        elif what == "note":
            if server.gate("wait for disconnect").is_set():
                self.connection.settimeout(40)  # beyond the wait before we send Stop
                try:
                    assert not self.connection.recv(1)
                except ConnectionError:
                    pass
                server.gate("disconnected").set()
                return
            server.gate("answer note").wait(LIMIT)
            call = {"name": "pages__webpane_map_save", "arguments": json.dumps({
                "title": "Branches", "text": "The timetable lists every branch."})}
            event({"tool_calls": [{"index": 0, "id": "topic", "type": "function", "function": call}]}, "tool_calls")
        elif what == "branches" and last["role"] == "user" and server.offers[-1]:
            call = {"name": "pages__library_example_page__branches", "arguments": "{}"}
            event({"tool_calls": [{"index": 0, "id": "saved", "type": "function", "function": call}]}, "tool_calls")
        elif what == "visit":
            route = ["home", "catalogue", "hours" if task == "ann" else "events"]
            n = sum(t == task for t, _ in server.used) % 3
            if last["role"] == "user" or n:
                call = {"name": "pages__webpane_open", "arguments": json.dumps({"url": "https://library.example/" + route[n]})}
                event({"tool_calls": [{"index": 0, "id": f"open-{n}", "type": "function", "function": call}]}, "tool_calls")
            else:
                server.gate(task).wait(LIMIT)
                event({"content": "The library opens at nine."}, "stop")
        elif what.endswith("find what I did before") and last["role"] == "user":
            call = {"name": "tasks__search", "arguments": json.dumps({"query": "watering"})}
            event({"tool_calls": [{"index": 0, "id": "call-1", "type": "function", "function": call}]},
                  "tool_calls")
        elif what == "keep searching" and "This was the last step" not in str(last["content"]):
            n = server.asked.count(task)
            call = {"name": "pages__test_page__search", "arguments": json.dumps({"q": f"{n} for {task}"})}
            event({"tool_calls": [{"index": 0, "id": f"call-{n}", "type": "function", "function": call}]},
                  "tool_calls")
        elif what == "write a call" and "This was the last step" not in str(last["content"]):
            event({"content": 'pages__test_page__search({"q": "written"})'}, "stop")
        elif what == "write a call":
            server.gate(task).wait(LIMIT)
            event({"content": f"All that {task} found."}, "stop")
        elif what == "search" and last["role"] == "user":
            call = {"name": "pages__test_page__search", "arguments": json.dumps({"q": "for " + task})}
            event({"tool_calls": [{"index": 0, "id": "call-1", "type": "function", "function": call}]},
                  "tool_calls")
        else:
            # Three pieces, each let go by itself.
            pieces = [piece(task, n) for n in range(3)]
            if last["role"] == "tool":
                pieces[2] += last["content"]
            for n, words in enumerate(pieces):
                if what == "steps":
                    server.gate(f"{task}-{n}").wait(LIMIT)
                elif what == "hold" and n == 0:
                    server.gate(task).wait(LIMIT)
                event({"content": words}, "stop" if n == 2 else None)
        self.wfile.write(b"data: [DONE]\n\n")

    def pages(self, task, request):
        result = {}
        if request["method"] == "tools/list":
            if task in self.server.listing:
                asked, answer = self.server.listing[task]
                asked.set(), answer.wait(LIMIT)
            result = {"tools": [{"name": "test_page__search", "description": "search",
                                 "inputSchema": {"type": "object"}}]}
            if self.server.saved:
                result["_meta"] = dict(skink=dict(openPage=dict(host="library.example"), savedTools=True))
            if self.server.opens:
                result["tools"].append({"name": "webpane_open", "description": "open", "inputSchema": {
                    "type": "object", "properties": {"url": {"type": "string"}}}})
            if task in self.server.checks and any(t == task for t, _ in self.server.used):
                seen, clear = self.server.checks[task]
                title = "Hours" if clear.is_set() else "Just a moment..."
                result["_meta"] = dict(skink=dict(openPage=dict(host="library.example", path="/hours", title=title)))
                seen.set()
        elif request["method"] == "tools/call":
            self.server.used.append((task, request["params"]["arguments"]))
            text = "page-of-" + task
            if request["params"]["name"] == "webpane_open":
                text = json.dumps({"url": request["params"]["arguments"]["url"], "title": "Library"})
            result = {"content": [{"type": "text", "text": text}]}
            if task in self.server.checks:
                page = dict(url="https://library.example/hours", title="Just a moment...", status=403)
                result = dict(isError=True, content=[dict(type="text", text=json.dumps(page))])
        elif request["method"] == "skink/site_file" and request["params"]["path"] == "/llms.txt":
            result = {"origin": "https://library.example", "text": "# Library\n> Every branch."}
        body = json.dumps({"jsonrpc": "2.0", "id": request.get("id"), "result": result}).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Agent:
    def __init__(self, server, store, native=False, together=True, env=None, provider=None):
        self.server, self.store, self.native = server, str(store), native
        command = [scripted, "gecko", "local", self.store] if native else [online, "gecko", "--gateway", self.store]
        self.proc = subprocess.Popen(command, stdin=-1, stdout=-1, text=True, encoding="utf-8",
                                     env={**os.environ, **(env or {})})
        if not native:
            print(json.dumps({"api": server.base + "/v1", "model": "stand-in", "key": KEY, "account": "first",
                              **({"provider": provider} if provider else {})}), file=self.proc.stdin, flush=True)
        assert self.proc.stdout.readline() == "skink-agent 0.2.0\n"
        self.serial, self.writing, self.silent = 0, threading.Lock(), set()
        self.seen = []  # every message, in order
        self.may = {}  # session: whether its words may go now, None to say nothing
        self.sessions = {}
        threading.Thread(target=self.read, daemon=True).start()
        options = {"_meta": {"skink": {"severalTasks": True}}} if together else {}
        self.initial = self.ask("initialize", protocolVersion=1, **options)

    def read(self):
        for line in self.proc.stdout:
            msg = json.loads(line)
            # The window has set its guard, unless a test keeps it from that.
            if msg.get("method") == "_skink/recalled" and msg["params"]["sessionId"] not in self.silent:
                self.answer(msg)
            if msg.get("method") == "_skink/may_send" and self.may.get(msg["params"]["sessionId"], True) is not None:
                self.answer(msg, "allow" if self.may.get(msg["params"]["sessionId"], True) else "deny")
            self.seen.append(msg)

    def write(self, msg):
        with self.writing:
            print(json.dumps(msg), file=self.proc.stdin, flush=True)

    def begin(self, method, **params):
        self.serial += 1
        self.write({"jsonrpc": "2.0", "id": self.serial, "method": method, "params": params})
        return self.serial

    def reply(self, id_, seconds=LIMIT):
        return until(lambda: next((m for m in list(self.seen) if m.get("id") == id_ and "method" not in m), None),
                     f"a reply to {id_}", seconds)

    def ask(self, method, **params):
        reply = self.reply(self.begin(method, **params))
        assert "result" in reply, (method, params, reply)
        return reply["result"]

    def new(self, task):
        pages = {"name": "pages", "url": self.server.base + "/mcp",
                 "headers": [{"name": "Authorization", "value": "Bearer page-" + task}]}
        self.sessions[task] = self.ask("session/new", cwd=self.store, mcpServers=[pages])["sessionId"]

    def prompt(self, what, task, **meta):
        if task not in self.sessions:
            self.new(task)
        return self.begin("session/prompt", sessionId=self.sessions[task],
                          prompt=[{"type": "text", "text": f"{what} task-{task}"}],
                          **({"_meta": meta} if meta else {}))

    def stop(self, task):
        self.write({"jsonrpc": "2.0", "method": "session/cancel", "params": {"sessionId": self.sessions[task]}})

    def of(self, task, method):
        sid = self.sessions[task]
        return [m["params"] for m in list(self.seen) if m.get("method") == method and m["params"]["sessionId"] == sid]

    def said(self, task):
        return "".join(p["update"]["content"]["text"] for p in self.of(task, "session/update")
                       if p["update"]["sessionUpdate"] == "agent_message_chunk")

    def statuses(self, task):
        return [p["task"]["status"] for p in self.of(task, "_skink/task")]

    def reaches(self, task, status):
        until(lambda: self.statuses(task)[-1:] == [status], f"{task} {status}, not {self.statuses(task)}")

    def listed(self):
        names = {sid: task for task, sid in self.sessions.items()}
        return {names[s["sessionId"]]: s["_meta"]["status"] for s in self.ask("session/list")["sessions"]
                if s["sessionId"] in names}

    def question(self, task):
        sid = self.sessions[task]
        return until(lambda: next((m for m in reversed(list(self.seen)) if m.get("method") == "session/request_permission"
                                   and m["params"]["sessionId"] == sid), None), task + " asking")

    def answer(self, question, choice="allow"):
        self.write({"jsonrpc": "2.0", "id": question["id"],
                    "result": {"outcome": {"outcome": "selected", "optionId": choice}}})

    def ended(self, id_, reason="end_turn"):
        reply = self.reply(id_)
        assert reply.get("result", {}).get("stopReason") == reason, reply

    def refused(self, method, **params):
        assert "error" in self.reply(self.begin(method, **params)), (method, params)


@contextmanager
def agent(tasks, prepare=None, **options):
    with tempfile.TemporaryDirectory(prefix="skink-together-") as store:
        server = Server()
        server.tasks = tasks
        if prepare:
            prepare(Path(store))
        client = Agent(server, store, **options)
        try:
            yield client, server
            client.proc.stdin.close()
            assert client.proc.wait(timeout=10) == 0
        finally:
            for gate in list(server.gates.values()):
                gate.set()
            if client.proc.poll() is None:
                client.proc.kill()
                client.proc.wait()
            server.shutdown()
        assert not server.problems, server.problems


def removing_beside(env, finish):
    """Bob's task is deleted while Ann's is being answered. finish() has hers
    end at the worst moment. Neither her answer nor the deletion is lost."""
    with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder:
        gate, pause = Path(folder, "gate"), Path(folder, "pause")
        env = {name: value.format(pause=pause) for name, value in env.items()}
        with agent(["ann", "bob"], native=True, env={**env, "SKINK_TEST_GATE": str(gate)}) as (client, _):
            client.ended(client.prompt("say", "bob"))
            item = client.ask("skink/items", action="add", text="bob")["item"]["identifier"]
            client.ask("skink/items", action="update", id=item, sessionId=client.sessions["bob"])
            a = client.prompt("gate-please", "ann")
            until(lambda: Path(f"{gate}.reached").exists(), "ann's AI to be at work")
            finish(client, item, gate, pause)
            client.ended(a)
            chats = lambda: json.loads(Path(client.store, "chats.json").read_text())
            ann = client.sessions["ann"]
            assert [turn["user"] for turn in chats()[ann]["turns"]] == ["gate-please task-ann"], chats()
            # A request also has the agent finish what it was undoing.
            if client.ask("skink/items")["items"]:
                assert len(chats()) == 2 and len(chats()[ann]["turns"]) == 1, chats()
                client.ask("skink/items", action="remove", id=item)
            assert list(chats()) == [ann] and len(chats()[ann]["turns"]) == 1, chats()
            assert not Path(client.store, "items/removing").exists()


def deleting_loses_no_answer():
    def finish(client, item, gate, pause):
        removed = client.begin("skink/items", action="remove", id=item)
        until(lambda: Path(f"{pause}.reached").exists(), "the files to be half moved")
        gate.touch()
        time.sleep(1)  # long enough for her answer to be saved, if nothing holds it
        pause.touch()
        assert "result" in client.reply(removed)

    removing_beside({"SKINK_TEST_REMOVAL_PAUSE": "{pause}"}, finish)


def a_failed_delete_loses_no_answer():
    def finish(client, item, gate, _):
        error = client.reply(client.begin("skink/items", action="remove", id=item))["error"]
        assert error["data"] == {"reason": "no_space"}, error
        assert Path(client.store, "items/removing/list").exists()
        gate.touch()

    removing_beside({"SKINK_TEST_REMOVAL_CRASH": "full"}, finish)


def a_delete_that_fails_beside_an_ending_answer():
    """Her answer is ready while the files are half moved, and then neither the
    deletion nor undoing it finds room, for a moment."""
    def finish(client, item, gate, pause):
        removed = client.begin("skink/items", action="remove", id=item)
        until(lambda: Path(f"{pause}.reached").exists(), "the files to be half moved")
        gate.touch()
        time.sleep(1)  # she waits for the store now
        pause.touch()
        assert client.reply(removed)["error"]["data"] == {"reason": "no_space"}

    removing_beside({"SKINK_TEST_REMOVAL_PAUSE": "{pause}", "SKINK_TEST_REMOVAL_CRASH": "full"}, finish)


def with_a_page(client, task):
    """The change that says the person closed this task's last page."""
    item = client.ask("skink/items", action="add", text=task)["item"]["identifier"]
    client.ask("skink/items", action="update", id=item, sessionId=client.sessions[task], page="https://library.example/")
    return dict(action="update", id=item, page=None, closedPage=True)


def closing_a_page_beside_an_ending_answer():
    """It stops its own task, if that was handed the page back, and no other."""
    with agent(["ann", "bob", "cat"]) as (client, server):
        for task in ("ann", "bob", "cat"):
            client.new(task)
        closes = {task: with_a_page(client, task) for task in ("ann", "cat")}
        for n in range(6):
            # Handed back, ann's turn hasn't got to its AI. Cat's isn't about the page.
            server.listing["ann"] = [threading.Event(), threading.Event()]
            for task in ("bob", "cat"):
                server.gates.pop(task, None)
            if not n:
                a = client.prompt("say", "ann", skinkHandBack=True)
                assert server.listing["ann"][0].wait(LIMIT)
            b, c = client.prompt("hold", "bob"), client.prompt("hold", "cat")
            until(lambda: server.now == 2, "bob and cat at work")
            before = {task: client.said(task) for task in ("bob", "cat")}
            threading.Thread(target=server.gate("bob").set).start()
            ids = [client.begin("skink/items", **closes[task]) for task in ("cat", "ann")]
            for id_ in ids:
                assert "result" in client.reply(id_), client.reply(id_)
            server.gate("cat").set(), server.listing["ann"][1].set()
            if not n:
                client.ended(a, "cancelled")
            for task, id_ in (("bob", b), ("cat", c)):
                client.ended(id_)
                assert client.said(task).endswith(f"{task}-2.") and client.said(task) != before[task], client.said(task)


def closing_a_page_after_a_failed_delete():
    """An answer is saved, which first finishes undoing a deletion, just as the
    page of a chat that isn't open is closed. Neither waits for the other for
    good."""
    with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder:
        gate, saving = Path(folder, "gate"), Path(folder, "saving")
        env = {"SKINK_TEST_GATE": str(gate), "SKINK_TEST_REMOVAL_CRASH": "full", "SKINK_TEST_UNDO_PAUSE": str(saving)}
        with agent(["ann", "bob", "cat"], native=True, env=env) as (client, _):
            client.ended(client.prompt("say", "bob")), client.ended(client.prompt("say", "cat"))
            gone, closes = with_a_page(client, "bob")["id"], with_a_page(client, "cat")
            client.ask("session/close", sessionId=client.sessions["cat"])
            a = client.prompt("gate-please", "ann")
            until(lambda: Path(f"{gate}.reached").exists(), "ann's AI to be at work")
            assert "error" in client.reply(client.begin("skink/items", action="remove", id=gone))
            gate.touch()
            until(lambda: Path(f"{saving}.reached").exists(), "her answer to find the deletion")
            closed = client.begin("skink/items", **closes)
            time.sleep(0.5)
            saving.touch()
            assert "result" in client.reply(closed, 5)
            client.ended(a)
            chats = json.loads(Path(client.store, "chats.json").read_text())
            assert len(chats) == 3 and len(chats[client.sessions["ann"]]["turns"]) == 1, chats


def stopping_while_another_process_has_the_list():
    """An answer is saved, which first undoes a deletion, but another process
    has the list and doesn't give it back. Another task, already with an AI of
    its own, still stops. One that hasn't read the list yet would wait for it."""
    with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder:
        gate, saving = Path(folder, "gate"), Path(folder, "saving")
        env = {"SKINK_TEST_GATE": str(gate), "SKINK_TEST_REMOVAL_CRASH": "full", "SKINK_TEST_UNDO_PAUSE": str(saving)}
        with agent(["ann", "bob", "cat"], native=True, env=env) as (client, server):
            client.ended(client.prompt("say", "bob"))
            gone = with_a_page(client, "bob")["id"]
            # Before there is a deletion to find: the first to find it is paused.
            c = on(client, server, "cat", "one", "hold")
            until(lambda: "cat" in server.asked, "cat's AI to be at work")
            a = client.prompt("gate-please", "ann")
            until(lambda: Path(f"{gate}.reached").exists(), "ann's AI to be at work")
            assert "error" in client.reply(client.begin("skink/items", action="remove", id=gone))
            gate.touch()
            until(lambda: Path(f"{saving}.reached").exists(), "her answer to find the deletion")
            with open(Path(client.store, "items/lock"), "r+") as lock:
                take(lock)
                saving.touch()
                time.sleep(0.5)
                client.stop("cat")
                assert client.reply(c, 12)["result"]["stopReason"] == "cancelled"
            assert client.reply(a, 12)


def an_answer_waits_for_the_list():
    """As above, for longer than a change waits. The answer isn't given up for
    that, whether the person stops waiting or not."""
    for stops in (False, True):
        with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder:
            gate, saving = Path(folder, "gate"), Path(folder, "saving")
            env = {"SKINK_TEST_GATE": str(gate), "SKINK_TEST_REMOVAL_CRASH": "full", "SKINK_TEST_UNDO_PAUSE": str(saving)}
            with agent(["ann", "bob", "cat"], native=True, env=env) as (client, _):
                client.ended(client.prompt("say", "bob"))
                gone = with_a_page(client, "bob")["id"]
                a = client.prompt("gate-please", "ann")
                until(lambda: Path(f"{gate}.reached").exists(), "ann's AI to be at work")
                assert "error" in client.reply(client.begin("skink/items", action="remove", id=gone))
                gate.touch()
                until(lambda: Path(f"{saving}.reached").exists(), "her answer to find the deletion")
                with open(Path(client.store, "items/lock"), "r+") as lock:
                    take(lock)
                    saving.touch()
                    time.sleep(8)
                    if stops:
                        start = time.monotonic()
                        client.stop("ann")
                        client.ended(a, "cancelled")
                        assert time.monotonic() - start < 5, "Stop waited too long"
                    else:
                        assert not [m for m in client.seen if m.get("id") == a and "method" not in m], client.seen[-1]
                if stops:
                    continue
                client.ended(a)
                turns = json.loads(Path(client.store, "chats.json").read_text())[client.sessions["ann"]]["turns"]
                assert len(turns) == 1 and turns[0]["assistant"] and "didn't finish" not in turns[0]["assistant"], turns


def an_answer_waits_though_the_delete_fails_beside_it():
    """As above, but the deletion only fails once her answer is being saved, so
    she can't see it coming."""
    with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder:
        gate, pause, undo = (Path(folder, name) for name in ("gate", "pause", "undo"))
        env = {"SKINK_TEST_GATE": str(gate), "SKINK_TEST_REMOVAL_PAUSE": str(pause),
               "SKINK_TEST_REMOVAL_CRASH": "full", "SKINK_TEST_UNDO_PAUSE": str(undo)}
        with agent(["ann", "bob"], native=True, env=env) as (client, _):
            client.ended(client.prompt("say", "bob"))
            gone = with_a_page(client, "bob")["id"]
            a = client.prompt("gate-please", "ann")
            until(lambda: Path(f"{gate}.reached").exists(), "ann's AI to be at work")
            removed = client.begin("skink/items", action="remove", id=gone)
            until(lambda: Path(f"{pause}.reached").exists(), "the files to be half moved")
            gate.touch()
            time.sleep(1)  # she waits for the store now
            pause.touch()
            until(lambda: Path(f"{undo}.reached").exists(), "her answer to find the deletion")
            with open(Path(client.store, "items/lock"), "r+") as lock:
                take(lock)
                undo.touch()
                time.sleep(8)
                assert not [m for m in client.seen if m.get("id") == a and "method" not in m], client.seen[-1]
            assert "error" in client.reply(removed)
            client.ended(a)
            turns = json.loads(Path(client.store, "chats.json").read_text())[client.sessions["ann"]]["turns"]
            assert len(turns) == 1 and turns[0]["assistant"] and "didn't finish" not in turns[0]["assistant"], turns


def opening_another_chat_while_the_list_is_held():
    """The chat is another AI's, whose own file isn't open yet. Another process
    left a deletion unfinished and has the list. Stop still gets through."""
    with agent(["ann", "bob"]) as (client, server):
        a = client.prompt("hold", "ann")
        until(lambda: "ann" in server.asked, "ann at work")
        items = Path(client.store, "items")
        items.mkdir(exist_ok=True)
        with open(items / "lock", "a+") as lock:
            take(lock)
            (items / "removing").mkdir()
            opened = client.begin("session/load", sessionId="codex-1", cwd=client.store, mcpServers=[])
            time.sleep(0.5)
            client.stop("ann")
            try:
                assert client.reply(a, 8)["result"]["stopReason"] == "cancelled"
                assert "error" in client.reply(opened)
            finally:
                (items / "removing").rmdir()


def deleting_a_task_as_it_ends():
    """The list is locked by another process as a task's deletion comes, and
    the task ends meanwhile. The agent goes on, for it and for the others."""
    with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder:
        gate = Path(folder, "gate")
        with agent(["ann", "bob"], native=True, env={"SKINK_TEST_GATE": str(gate)}) as (client, _):
            client.new("ann"), client.new("bob")
            item = client.ask("skink/items", action="add", text="ann")["item"]["identifier"]
            client.ask("skink/items", action="update", id=item, sessionId=client.sessions["ann"])
            a = client.prompt("gate-please", "ann")
            # Before that she reads the list herself, and would wait for the lock.
            until(lambda: Path(f"{gate}.reached").exists(), "ann's AI to be at work")
            with open(Path(client.store, "items/lock"), "r+") as lock:
                take(lock)
                removed = client.begin("skink/items", action="remove", id=item)
                time.sleep(1)  # the agent waits for the lock
                gate.touch()
                client.ended(a)
                time.sleep(0.5)
            reply = client.reply(removed, 5)
            assert client.proc.poll() is None, "the agent ended"
            if "error" in reply:
                client.ask("skink/items", action="remove", id=item)
            assert client.ask("skink/items")["items"] == []
            client.ended(client.prompt("say", "bob"))


def words_never_cross():
    """Two answers, one piece of each at a time."""
    with agent(["ann", "bob"]) as (client, server):
        a, b = client.prompt("steps", "ann"), client.prompt("steps", "bob")
        client.reaches("ann", "running"), client.reaches("bob", "running")
        expected = {"ann": "", "bob": ""}
        for n in range(3):
            assert client.listed() == {"ann": "running", "bob": "running"}
            for task in ("ann", "bob") if n % 2 else ("bob", "ann"):
                server.gate(f"{task}-{n}").set()
                expected[task] += piece(task, n)
                until(lambda: client.said(task) == expected[task], f"{task}'s piece {n}")
        client.ended(a), client.ended(b)
        for task in ("ann", "bob"):
            assert client.said(task) == expected[task]
            asked = [p["update"]["content"]["text"] for p in client.of(task, "session/update")
                     if p["update"]["sessionUpdate"] == "user_message_chunk"]
            assert asked == ["steps task-" + task], asked


def answers_find_their_task():
    """Two questions open at once, the later one answered first, and a third
    task that nobody has to answer."""
    with agent(["ann", "bob", "cat"]) as (client, server):
        a, b = client.prompt("search", "ann"), client.prompt("search", "bob")
        first, second = client.question("ann"), client.question("bob")
        assert client.listed() == {"ann": "waiting", "bob": "waiting"}
        client.ended(client.prompt("say", "cat"))
        assert server.used == []
        client.answer(second)
        client.ended(b)
        assert server.used == [("bob", {"q": "for bob"})], server.used
        assert client.listed()["ann"] == "waiting"
        client.answer(first)
        client.ended(a)
        assert server.used[1:] == [("ann", {"q": "for ann"})], server.used
        for task in ("ann", "bob"):
            assert "page-of-" + task in client.said(task), client.said(task)
        # Refusing one refuses nothing for the other.
        a, b = client.prompt("search", "ann"), client.prompt("search", "bob")
        until(lambda: client.question("ann")["id"] != first["id"], "ann asks again")
        until(lambda: client.question("bob")["id"] != second["id"], "bob asks again")
        client.answer(client.question("ann"), "deny")
        client.answer(client.question("bob"))
        client.ended(a), client.ended(b)
        assert server.used[2:] == [("bob", {"q": "for bob"})], server.used


@contextmanager
def one_waits(may):
    """Eve waits behind four others. Whether her words may go is asked as they would."""
    tasks = ["ann", "bob", "cat", "dan"]
    with agent(tasks + ["eve", "fay"]) as (client, server):
        client.new("eve")
        ids = {task: client.prompt("hold", task) for task in tasks}
        until(lambda: server.now == 4, "four at once")
        client.may[client.sessions["eve"]] = may
        ids["eve"] = client.prompt("say", "eve")
        client.reaches("eve", "queued")
        assert not client.of("eve", "_skink/may_send"), "asked while it still waits"
        yield client, server, ids
        assert not server.problems, server.problems


def not_sent(client, server, ids):
    reply = client.reply(ids["eve"])
    assert reply.get("result") == {"stopReason": "cancelled", "_meta": {"skink": {"notSent": True}}}, reply
    assert "eve" not in server.asked, "her words went out"
    assert len(client.of("eve", "_skink/may_send")) == 1, client.of("eve", "_skink/may_send")
    assert client.listed()["eve"] == "cancelled", client.listed()
    # Her place is free again, and the others go on.
    more = client.prompt("say", "fay")
    client.ended(more)
    for task in ("bob", "cat", "dan"):
        server.gate(task).set()
        client.ended(ids[task])
    # Sent again, it goes: nothing is left of the no.
    client.may.clear()
    client.ended(client.prompt("say", "eve"))
    assert "eve" in server.asked


def a_waiting_task_asks_before_it_goes():
    with one_waits(True) as (client, server, ids):
        server.gate("ann").set()
        client.ended(ids["eve"])
        assert len(client.of("eve", "_skink/may_send")) == 1, "not asked once"
        # Those who never waited aren't asked about.
        assert all(not client.of(task, "_skink/may_send") for task in ("ann", "bob", "cat", "dan"))
        for task in ("bob", "cat", "dan"):
            server.gate(task).set()
            client.ended(ids[task])


def a_no_keeps_a_waiting_task_unsent():
    with one_waits(False) as (client, server, ids):
        server.gate("ann").set()
        not_sent(client, server, ids)


def no_answer_keeps_a_waiting_task_unsent():
    with one_waits(None) as (client, server, ids):
        server.gate("ann").set()
        until(lambda: client.of("eve", "_skink/may_send") or "eve" in server.asked, "Eve's turn")
        time.sleep(1)
        assert "eve" not in server.asked, "sent before an answer"
        not_sent(client, server, ids)


def a_lost_window_keeps_a_waiting_task_unsent():
    with one_waits(None) as (client, server, ids):
        server.gate("ann").set()
        until(lambda: client.of("eve", "_skink/may_send") or "eve" in server.asked, "Eve's turn")
        client.proc.stdin.close()
        client.proc.wait(LIMIT)
        assert "eve" not in server.asked, "her words went out"


def a_place_comes_before_the_cancel():
    """Her AI loses its mark as a place frees up: the window's cancel is read too late."""
    with one_waits(None) as (client, server, ids):
        server.gate("ann").set()
        asks = until(lambda: next((m for m in list(client.seen) if m.get("method") == "_skink/may_send"), None)
                     or "eve" in server.asked, "Eve's turn")
        assert "eve" not in server.asked, "sent before the window's cancel was read"
        client.answer(asks, "deny")
        client.stop("eve")
        not_sent(client, server, ids)


def stopped_while_it_asks():
    """Stop isn't a no: the turn ends as any stopped one."""
    with one_waits(None) as (client, server, ids):
        server.gate("ann").set()
        until(lambda: client.of("eve", "_skink/may_send") or "eve" in server.asked, "Eve's turn")
        client.stop("eve")
        assert client.reply(ids["eve"]).get("result") == {"stopReason": "cancelled"}, client.reply(ids["eve"])
        assert "eve" not in server.asked
        for task in ("bob", "cat", "dan"):
            server.gate(task).set()
            client.ended(ids[task])


def one_at_a_time_never_asks():
    with agent(["ann"], together=False) as (client, server):
        client.new("ann")
        client.may[client.sessions["ann"]] = False
        client.ended(client.prompt("say", "ann"))
        client.ended(client.prompt("say", "ann"))
        assert not any(m.get("method") == "_skink/may_send" for m in client.seen)


def a_fifth_waits():
    tasks = ["ann", "bob", "cat", "dan", "eve", "fay"]
    with agent(tasks) as (client, server):
        ids = {}
        for task in tasks[:4]:
            ids[task] = client.prompt("hold", task)
        until(lambda: server.now == 4, "four at once")
        for task in tasks[4:]:
            ids[task] = client.prompt("hold", task)
            client.reaches(task, "queued")
            # The window uses running to distinguish work already underway
            # from prompts to withdraw when the person chooses local.
            assert "running" not in client.statuses(task), client.statuses(task)
        assert client.listed() == {**dict.fromkeys(tasks[:4], "running"), "eve": "queued", "fay": "queued"}
        # Looking in on a waiting one says so too.
        client.ask("session/load", sessionId=client.sessions["eve"], cwd=client.store, mcpServers=[])
        assert client.statuses("eve")[-1] == "queued"
        # One that waits can be stopped, and what was asked is kept.
        client.stop("eve")
        client.ended(ids["eve"], "cancelled")
        assert "eve" not in server.asked
        assert client.listed()["eve"] == "cancelled"
        server.gate("bob").set()
        client.ended(ids["bob"])
        client.reaches("fay", "running")
        until(lambda: "fay" in server.asked, "fay's turn")
        for task in tasks:
            server.gate(task).set()
        for task in ("ann", "cat", "dan", "fay"):
            client.ended(ids[task])
        assert server.most == 4, server.most


def what_never_left_is_not_shared():
    """Eve's task was stopped while it waited, so its AI never got her words.
    Looking through completed tasks later doesn't hand them over unasked. Ann's
    went to that AI, so hers are found."""
    tasks = ["ann", "bob", "cat", "dan"]
    with agent([]) as (client, server):
        def complete(task):
            item = client.ask("skink/items", action="add", text="a job")["item"]["identifier"]
            client.ask("skink/items", action="update", id=item, sessionId=client.sessions[task])
            client.ask("skink/items", action="update", id=item, state="archived")
        ids = {task: client.prompt("watering roses, hold" if task == "ann" else "hold", task, skinkTyped=True) for task in tasks}
        until(lambda: server.now == 4, "four at once")
        e = client.prompt("watering the blue orchid, hold", "eve", skinkTyped=True)
        client.reaches("eve", "queued")
        client.stop("eve")
        client.ended(e, "cancelled")
        # Fay waits too, but is answered.
        f = client.prompt("watering ferns, hold", "fay", skinkTyped=True)
        client.reaches("fay", "queued")
        for task in (*tasks, "fay"):
            server.gate(task).set()
        for id_ in (*ids.values(), f):
            client.ended(id_)
        for task in ("ann", "eve", "fay"):
            complete(task)
        before = len(server.sent)
        client.ended(client.prompt("find what I did before", "gus", skinkTyped=True))
        later = " ".join(server.sent[before:])
        assert "roses" in later and "ferns" in later, "what went there isn't found: " + later[-500:]
        assert "orchid" not in later, "what never left was shared"


def the_list_meanwhile():
    """Other tasks can be renamed and removed. The one that runs can't go."""
    with agent(["ann", "bob"]) as (client, server):
        items = {}
        for task in ("ann", "bob"):
            client.new(task)
            items[task] = client.ask("skink/items", action="add", text=task)["item"]["identifier"]
            client.ask("skink/items", action="update", id=items[task], sessionId=client.sessions[task])
        a = client.prompt("hold", "ann")
        client.reaches("ann", "running")
        client.ended(client.prompt("say", "bob"))
        client.ask("_goose/unstable/session/rename", sessionId=client.sessions["bob"], title="Bob's")
        client.refused("skink/items", action="remove", id=items["ann"])
        client.ask("skink/items", action="remove", id=items["bob"])
        left = client.ask("skink/items", archived=False)["items"]
        assert [(i["identifier"], i["status"]) for i in left] == [(items["ann"], "running")], left
        assert client.listed() == {"ann": "running"}
        server.gate("ann").set()
        client.ended(a)


def the_macs_own_ai_is_missing():
    """A message for it fails by itself, and leaves the others alone."""
    with agent(["ann", "bob"]) as (client, server):
        a = client.prompt("hold", "ann")
        client.reaches("ann", "running")
        client.new("bob")
        b = client.begin("_skink/prompt", sessionId=client.sessions["bob"], route="local",
                         prompt=[{"type": "text", "text": "say task-bob"}])
        assert client.reply(b)["error"]["data"]["reason"] == "turn_failed"
        assert client.listed() == {"ann": "running", "bob": "failed"}
        client.ended(client.prompt("say", "bob"))
        server.gate("ann").set()
        client.ended(a)


def questions_hold_no_place():
    tasks = ["ann", "bob", "cat", "dan", "eve"]
    with agent(tasks) as (client, server):
        ids = {task: client.prompt("search", task) for task in tasks[:4]}
        asked = {task: client.question(task) for task in tasks[:4]}
        client.ended(client.prompt("say", "eve"))
        for task in tasks[:4]:
            client.answer(asked[task])
            client.ended(ids[task])


def each_has_its_own_steps():
    """Ann's task takes every step it may. Meanwhile Bob says no in his, and
    Cat's is made to answer without tools. Neither takes a step from Ann's or
    stops what it does, nor a step of Dan's that waits for his yes."""
    with agent(["ann", "bob", "cat", "dan"]) as (client, server):
        def asks(task):
            return [m for m in list(client.seen) if m.get("method") == "session/request_permission"
                    and m["params"]["sessionId"] == client.sessions[task]]

        def allow(n):
            until(lambda: len(asks("ann")) == n, f"Ann's question {n}, not {len(asks('ann'))}")
            client.answer(asks("ann")[-1])

        a, d = client.prompt("keep searching", "ann"), client.prompt("search", "dan")
        for n in range(1, 4):
            allow(n)
        until(lambda: len(asks("ann")) == 4, "Ann's fourth question")
        client.question("dan")
        c = client.prompt("write a call", "cat")
        until(lambda: server.asked.count("cat") == 2, "Cat's task to be asked for its answer")
        b = client.prompt("search", "bob")
        client.answer(client.question("bob"), "deny")
        client.ended(b)
        # Cat's is still being asked, and Bob's has just been refused.
        for n in range(4, 8):
            allow(n)
        until(lambda: len(asks("ann")) == 8, "Ann's eighth question")
        client.answer(client.question("dan"))
        client.ended(d)
        server.gate("cat").set()
        client.ended(c)
        for n in range(8, 12):
            allow(n)
        client.ended(a)
        # Twelve requests, the last of them for the answer.
        assert {task: server.asked.count(task) for task in server.tasks} == {
            "ann": 12, "bob": 1, "cat": 2, "dan": 2}, server.asked
        assert [args["q"] for task, args in server.used if task == "ann"] == [f"{n} for ann" for n in range(1, 12)]
        assert [task for task, _ in server.used if task != "ann"] == ["dan"], server.used
        assert client.said("bob") == "Stopped.", client.said("bob")
        assert "All that cat found." in client.said("cat"), client.said("cat")
        assert "page-of-ann" in client.said("ann") and "page-of-dan" in client.said("dan")


def one_is_stopped():
    with agent(["ann", "bob", "cat"]) as (client, server):
        a, b, c = client.prompt("hold", "ann"), client.prompt("hold", "bob"), client.prompt("search", "cat")
        client.question("cat")
        until(lambda: server.now == 2, "both thinking")
        client.stop("ann")
        client.ended(a, "cancelled")
        assert client.listed() == {"ann": "cancelled", "bob": "running", "cat": "waiting"}
        client.stop("cat")
        client.ended(c, "cancelled")
        # One that runs can't be deleted or closed. The others can, and one can
        # be opened or begun meanwhile.
        client.refused("session/delete", sessionId=client.sessions["bob"])
        client.refused("session/close", sessionId=client.sessions["bob"])
        client.refused("session/prompt", sessionId=client.sessions["bob"], prompt=[{"type": "text", "text": "more"}])
        client.ask("session/delete", sessionId=client.sessions["ann"])
        client.ask("session/close", sessionId=client.sessions["cat"])
        client.ask("session/load", sessionId=client.sessions["cat"], cwd=client.store, mcpServers=[])
        client.new("new")
        assert client.listed()["bob"] == "running"
        server.gate("bob").set()
        client.ended(b)
        assert client.said("bob") == "".join(piece("bob", n) for n in range(3))


def quitting(crash):
    """Every task that hadn't ended is there afterwards, and says so."""
    tasks = ["ann", "bob", "cat", "dan", "eve", "fay"]
    with tempfile.TemporaryDirectory(prefix="skink-together-") as store:
        server = Server()
        server.tasks = tasks
        client = Agent(server, store)
        client.ended(client.prompt("say", "fay"))
        for task in tasks[:3]:
            client.prompt("hold", task)
        client.prompt("steps", "dan")
        until(lambda: server.now == 4, "four at once")
        client.prompt("hold", "eve")
        client.reaches("eve", "queued")
        if crash:
            client.proc.kill()
        else:
            client.proc.stdin.close()
        client.proc.wait(timeout=10)
        for task in tasks:
            server.gate(task).set()
        again = Agent(server, store)
        again.sessions = client.sessions
        ended = "failed" if crash else "cancelled"
        listed = again.listed()
        assert listed.pop("fay") not in ("failed", "cancelled")
        assert listed == dict.fromkeys(tasks[:5], ended), listed
        for task in tasks[:5]:
            again.ask("session/load", sessionId=client.sessions[task], cwd=again.store, mcpServers=[])
            asked = [p["update"]["content"]["text"] for p in again.of(task, "session/update")
                     if p["update"]["sessionUpdate"] == "user_message_chunk"]
            assert asked and asked[0].endswith("task-" + task), asked
            assert again.statuses(task)[-1] == ended
        again.proc.stdin.close()
        assert again.proc.wait(timeout=10) == 0
        server.shutdown()
        assert not server.problems, server.problems


def too_many_requests():
    with agent(["ann", "bob", "cat"]) as (client, server):
        # The server says how long, and the task waits that long, then goes on.
        server.refusals["ann"] = ["1", "1"]
        start = time.monotonic()
        a = client.prompt("say", "ann")
        client.reaches("ann", "queued")
        client.ended(client.prompt("say", "bob"))
        client.ended(a)
        assert 2 <= time.monotonic() - start < 10
        assert server.asked.count("ann") == 3
        assert client.statuses("ann")[-2] == "running", client.statuses("ann")
        # Nor does it ask sooner when ChatGPT is the one that says so.
        server.refusals["ann"] = ["bridge 3"]
        before, start = server.asked.count("ann"), time.monotonic()
        client.ended(client.prompt("say", "ann"))
        assert 3 <= time.monotonic() - start < 10 and server.asked.count("ann") - before == 2
        server.refusals["ann"] = ["bridge 61"]
        before, start = server.asked.count("ann"), time.monotonic()
        assert client.reply(client.prompt("say", "ann"))["error"]["data"]["reason"] == "limit_reached"
        assert time.monotonic() - start < 3 and server.asked.count("ann") - before == 1
        # Stop works meanwhile.
        server.refusals["cat"] = ["30"]
        c = client.prompt("say", "cat")
        client.reaches("cat", "queued")
        start = time.monotonic()
        client.stop("cat")
        client.ended(c, "cancelled")
        assert time.monotonic() - start < 3
        # Not for ever, and not when it asks for longer than anyone would wait.
        server.refusals["bob"] = ["0"] * 20
        before = server.asked.count("bob")
        assert client.reply(client.prompt("say", "bob"))["error"]["data"]["reason"] == "limit_reached"
        assert server.asked.count("bob") - before == 5, server.asked
        server.refusals["bob"] = ["3600"]
        start = time.monotonic()
        assert client.reply(client.prompt("say", "bob"))["error"]["data"]["reason"] == "limit_reached"
        assert time.monotonic() - start < 3


def a_page_check_holds_no_place():
    with tempfile.TemporaryDirectory() as folder:
        log = Path(folder) / "thinking"
        with agent(["ann", "bob"], native=True, env={"SKINK_TEST_THINKING": str(log)}) as (client, server):
            server.opens = True
            seen, clear = server.checks["ann"] = threading.Event(), threading.Event()
            a = client.prompt("open https://library.example/hours and say", "ann", skinkTyped=True)
            assert seen.wait(5), (client.said("ann"), server.used)
            b = client.prompt("wait-please", "bob")
            # Bob must actually start thinking before Ann's check can clear.
            until(lambda: log.exists() and "began" in log.read_text(), "bob thinks during the check", 5)
            clear.set()
            client.reaches("ann", "queued")
            assert client.listed() == {"ann": "queued", "bob": "running"}
            client.stop("bob")
            client.ended(b, "cancelled")
            client.ended(a)
            assert client.said("ann") == "Found it.", client.said("ann")  # fixture's reply after a tool
            assert server.used == [("ann", {"url": "https://library.example/hours"})], server.used


def one_ai_for_all():
    """An AI that only one task can have: it goes round, whoever waits for the
    person gives it up, and a typed reply goes first."""
    tasks = ["ann", "bob", "cat", "dan"]
    with tempfile.TemporaryDirectory() as folder, \
            agent(tasks, native=True, env={"SKINK_TEST_THINKING": str(Path(folder) / "log")}) as (client, server):
        log = Path(folder) / "log"
        began = lambda: log.read_text().count("began") if log.exists() else 0
        a = client.prompt("wait-please", "ann")
        until(lambda: began() == 1, "ann thinks")
        b = client.prompt("search-please", "bob")
        client.reaches("bob", "queued")
        c = client.prompt("wait-please", "cat")
        client.reaches("cat", "queued")
        assert client.listed() == {"ann": "running", "bob": "queued", "cat": "queued"}
        client.stop("ann")
        client.ended(a, "cancelled")
        # Bob asks, and Cat has the AI meanwhile.
        question = client.question("bob")
        until(lambda: began() == 2, "cat thinks")
        client.reaches("cat", "running")
        d = client.prompt("say", "dan")
        client.reaches("dan", "queued")
        # What was allowed is done at once. Only the thinking after it waits,
        # behind who came before.
        client.answer(question)
        until(lambda: server.used == [("bob", {"q": "x"})], "bob's search")
        client.reaches("bob", "queued")
        # Ann's typed reply passes them both.
        e = client.prompt("wait-please", "ann", skinkReply=True)
        client.reaches("ann", "queued")
        client.stop("cat")
        client.ended(c, "cancelled")
        until(lambda: began() == 3, "ann goes first")
        assert client.listed() == {"ann": "running", "bob": "queued", "cat": "cancelled", "dan": "queued"}
        client.stop("ann")
        client.ended(e, "cancelled")
        client.ended(d), client.ended(b)
        order = [m["id"] for m in client.seen if m.get("id") in (b, d) and "method" not in m]
        assert order == [d, b], order


def replies_keep_their_order():
    """Two typed replies go ahead of a new task, the first one first."""
    with agent(["ann", "bob", "cat", "dan"], native=True) as (client, server):
        running = {"ann": client.prompt("wait-please", "ann")}
        client.reaches("ann", "running")
        for task in ("cat", "bob", "dan"):
            client.new(task)
        running["cat"] = client.prompt("wait-please", "cat")
        client.reaches("cat", "queued")
        # Back to back: the long reply can take longer to log than the short one.
        running["bob"] = client.prompt("wait-please " + "word " * 3000, "bob", skinkReply=True)
        running["dan"] = client.prompt("wait-please", "dan", skinkReply=True)
        for task in ("bob", "dan"):
            client.reaches(task, "queued")
        for done, following in (("ann", "bob"), ("bob", "dan"), ("dan", "cat")):
            client.stop(done)
            client.ended(running[done], "cancelled")
            until(lambda: "running" in client.listed().values(), "the next one")
            assert client.listed()[following] == "running", client.listed()
        client.stop("cat")
        client.ended(running["cat"], "cancelled")


# Asks the client's AI about each save, and logs what it's asked for.
SERVICE = """
import json, os, queue, sys, threading, time
from pathlib import Path
folder = Path(sys.argv[sys.argv.index("--storage") + 1])
if (folder / "slow").exists():
    delay = (folder / "slow").read_text()
    if delay == "hold":
        while (folder / "slow").exists():
            time.sleep(0.01)
    else:
        wait, *fails = delay.split()
        time.sleep(float(wait))
        if fails:
            sys.exit(int(fails[0]))
out, answers, facts = threading.Lock(), {}, []
def send(**message):
    with out:
        print(json.dumps(dict(jsonrpc="2.0", **message)), flush=True)
def log(what):
    with out, open(folder / "log", "a") as file:
        file.write(json.dumps([os.getpid(), *what]) + "\\n")
def call(req):
    p = req["params"]
    if p["name"] == "retain" and (folder / "die").exists():
        (folder / "die").unlink()
        os._exit(1)
    if p["name"] == "retain" and (folder / "damaged").exists():
        return send(id=req["id"], result=dict(isError=True, structuredContent=dict(reason="unreadable")))
    if p["name"] == "memory_edit":
        log(["asking about an edit"])
    if p["name"] == "memory_forget" and p["arguments"].get("reason"):
        log(["forgotten"])
        asked = f"judge {req['id']}"
        answers[asked] = queue.Queue()
        send(id=asked, method="sampling/createMessage", params=dict(messages=[
            dict(role="user", content=dict(type="text", text="Keep this? " + p["arguments"]["reason"]))]))
        kept = "result" in answers[asked].get()
        return send(id=req["id"], result={"structuredContent": dict(forgotten=True, reason_kept=kept)})
    if p["name"] in ("retain", "memory_edit"):
        asked = f"judge {req['id']}"
        answers[asked] = queue.Queue()
        send(id=asked, method="sampling/createMessage", params=dict(messages=[
            dict(role="user", content=dict(type="text", text="Keep this? " + p["arguments"]["content"]))]))
        if "error" in answers[asked].get():
            log(["unjudged", p["arguments"]["content"]])
            return send(id=req["id"], result={"structuredContent": {"stored": False, "reason": "Not judged yet"}})
    said = p.get("_meta", {}).get("skink/provenance", {})
    if p["name"] == "retain":
        facts.append(dict(content=p["arguments"]["content"], provenance=said))
        log(["saved", p["arguments"]["content"], p["arguments"].get("late", False), said["at"]])
    else:
        log([p["name"], said.get("at")])
    send(id=req["id"], result={"structuredContent": {"memories": facts}})
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if "method" not in req:
        answers[req["id"]].put(req)
    elif req["method"] == "tools/call":
        threading.Thread(target=call, args=(req,), daemon=True).start()
    else:
        send(id=req["id"], result={"tools": [dict(name=n, inputSchema={"properties": {"late": {}}}) for n in [
            "retain", "recall", "delete", "consolidate", "memory_list", "memory_edit", "memory_forget"]]})
"""


@contextmanager
def remembering(slow=0, more=None, **options):
    """An agent whose memory is on, and what its memory service did."""
    with tempfile.TemporaryDirectory(prefix="skink-together-") as folder:
        make_runtime(Path(folder) / "runtime", SERVICE)
        thinking = Path(folder) / "thinking"
        env = {"SKINK_MEMORY_RUNTIME": str(Path(folder) / "runtime"), "SKINK_ONLINE_MEMORY": "1",
               "SKINK_TEST_THINKING": str(thinking), **(more or {})}

        def prepare(store):
            (store / "memory").mkdir()
            (store / "memory/slow").write_text(str(slow))
            (store / "memory-enabled").write_bytes(b"1\n")

        # Recalled words name other tasks, so nothing is checked for that here.
        with agent([], env=env, prepare=prepare, **options) as (client, server):
            log = Path(client.store) / "memory/log"
            client.log = lambda: [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
            client.saved = lambda: [entry[2] for entry in client.log() if entry[1] == "saved"]
            client.began = lambda: thinking.read_text().count("began") if thinking.exists() else 0
            if not slow:
                client.ask("_skink/memory", action="connect")
            yield client, server


def learning_together():
    with remembering(more={"SKINK_SITE_LEARNING": "1", "SKINK_SITE_AUTHORING": "1"}) as (client, server):
        server.opens = True
        tasks = ("ann", "bob")
        prompts = [client.prompt("visit", task, skinkTyped=True, privateBrowsing=False) for task in tasks]
        until(lambda: len(server.used) == 6, "both routes")
        for task in tasks:
            server.gate(task).set()
        for prompt in prompts:
            client.ended(prompt)
        guide = Path(client.store, "site-guides/https-library.example.json")
        until_site_file(guide, lambda text: {"/hours", "/events"} <= {
            s["url"] for s in json.loads(text)["guide"]["sections"]}, "both routes saved")


def saved_tools_only_when_idle():
    with remembering(more={"SKINK_SITE_LEARNING": "1", "SKINK_SITE_AUTHORING": "1"}) as (client, server):
        server.saved = True
        folder = Path(client.store, "site-guides")
        folder.mkdir(exist_ok=True)
        tool = dict(name="branches", description="List the branches.", code="return window.branches;",
                    inputSchema=dict(type="object", properties={}), readsOnly=False, destructive=False, revision="r1")
        (folder / "https-library.example.tools").write_text(json.dumps(dict(version=1, site="https://library.example", tools=[tool])))
        client.new("ann")
        client.new("bob")

        def ask():
            server.offers.clear()
            prompt = client.prompt("branches", "ann", skinkTyped=True, privateBrowsing=False)
            until(lambda: server.offers, "a request with the page open")
            return prompt

        idle = ask()
        assert server.offers[0], "saved tool missing on idle visit"
        client.answer(client.question("ann"))
        client.ended(idle)
        assert server.used == [("ann", {})], server.used
        server.used.clear()
        busy = client.prompt("hold", "bob")
        until(lambda: "bob" in server.asked, "other task running")
        skipped = ask()
        assert not server.offers[0], "saved tool offered alongside another task"
        client.ended(skipped)
        server.gate("bob").set()
        client.ended(busy)
        client.seen.clear()
        interrupted = ask()
        question = client.question("ann")
        client.ended(client.prompt("say", "bob"))
        client.answer(question)
        client.ended(interrupted)
        assert not server.used, "an old yes ran a saved tool after another task started"
        # One that only reads asks nothing, and waits for the same.
        (folder / "https-library.example.tools").write_text(json.dumps(dict(version=1, site="https://library.example", tools=[dict(tool, readsOnly=True)])))
        client.seen.clear()
        client.ended(ask())
        assert server.offers[0] and server.used == [("ann", {})], (server.offers, server.used)
        server.used.clear()
        server.asked.clear()
        server.gate("bob").clear()
        busy = client.prompt("hold", "bob")
        until(lambda: "bob" in server.asked, "the other task running again")
        client.ended(ask())
        assert not any(server.offers) and not server.used, "a tool that only reads ran alongside another task"
        server.gate("bob").set()
        client.ended(busy)
        assert "session/request_permission" not in str(client.seen), client.seen


def notes_only_when_idle():
    with remembering(more={"SKINK_SITE_LEARNING": "1", "SKINK_SITE_AUTHORING": "1"}) as (client, server):
        server.opens = True
        server.gate("ann").set()
        client.new("bob")
        guide = Path(client.store, "site-guides/https-library.example.json")

        def visit():
            client.ended(client.prompt("visit", "ann", skinkTyped=True, privateBrowsing=False))

        visit()
        busy = client.prompt("hold", "bob")
        until(lambda: "bob" in server.asked, "other task running")
        visit()
        until_site_file(guide, lambda text: any(w["x-skink"]["runs"] == 2 for w in
                        json.loads(text)["guide"]["workflows"]), "steps learned twice")
        asked = server.gate("asked for note")
        assert not asked.is_set()
        server.gate("bob").set()
        client.ended(busy)
        visit()
        assert asked.wait(5), "idle visit never asked"
        # The answer is held, but the next message must not have to wait for it.
        new = client.prompt("say", "bob")
        assert client.reply(new, seconds=4)["result"]["stopReason"] == "end_turn"
        assert "Branches" not in guide.read_text()
        # An idle online request can outlive thirty seconds, but Stop in
        # another chat still ends it immediately, even without a new message.
        server.gate("wait for disconnect").set()
        disconnected = server.gate("disconnected")
        asked.clear()
        disconnected.clear()
        visit()
        assert asked.wait(5), "interrupted question never retried"
        assert not disconnected.wait(32), "idle online question was cut short"
        client.stop("bob")
        assert disconnected.wait(4), "Stop did not end the idle question"
        server.gate("wait for disconnect").clear()
        asked.clear()
        server.gate("answer note").set()
        visit()
        assert asked.wait(5), "interrupted question never retried"
        until_site_file(guide, lambda text: "Branches" in text, "note saved")


def looking_things_up():
    """One task is stopped while the window hasn't answered for its memories.
    Another looks something up meanwhile, and the memory service stays."""
    with remembering() as (client, server):
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        client.new("bob")
        client.silent.add(client.sessions["bob"])
        b = client.prompt("say", "bob", skinkTyped=True)
        until(lambda: any(m.get("method") == "_skink/recalled" for m in client.seen), "bob's memories")
        client.ended(client.prompt("say", "cat", skinkTyped=True))
        before = server.asked.count("bob")
        client.stop("bob")
        client.ended(b, "cancelled")
        assert server.asked.count("bob") == before
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        assert client.saved() == ["say task-ann", "say task-cat", "say task-dan"], client.log()
        assert len({pid for pid, *_ in client.log()}) == 1, client.log()


def forget_never_waits_long():
    """Older words that haven't gone to the AI yet can still be stopped, so a
    newer message gives them a moment. Then it's saved without them, before its
    own answer ends: a crash after that can't lose a "Forget ...". Words that
    come after it are late, which can't undo it. Nothing of a turn that was
    stopped before its AI had it is sent anywhere."""
    with remembering() as (client, server):
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        for bob in ("stops", "goes on in time", "goes on too late"):
            before = len(client.saved())
            client.new("bob"), client.new("cat")
            client.silent.add(client.sessions["bob"])
            seen = len(client.seen)
            b = client.prompt("say", "bob", skinkTyped=True)
            asks = lambda: next((m for m in client.seen[seen:] if m.get("method") == "_skink/recalled"
                                 and m["params"]["sessionId"] == client.sessions["bob"]), None)
            until(asks, "bob's memories")
            asked, start = server.asked.count("bob"), time.monotonic()
            c = client.prompt("Forget it and say", "cat", skinkTyped=True)
            if bob == "goes on in time":
                time.sleep(0.7)
                client.answer(asks())
            client.ended(c)
            assert time.monotonic() - start < 4, "it waited too long"
            forget = "Forget it and say task-cat"
            assert client.saved()[before:] == (["say task-bob", forget] if bob == "goes on in time" else [forget]), client.log()
            if bob != "goes on in time":
                assert server.asked.count("bob") == asked, "sent before it had to be"
            if bob == "stops":
                client.stop("bob")
                client.ended(b, "cancelled")
                time.sleep(0.5)
                assert server.asked.count("bob") == asked and len(client.saved()) == before + 1, client.log()
            else:
                if bob == "goes on too late":
                    client.answer(asks())
                client.ended(b)
        late = [entry[2] for entry in client.log() if entry[1] == "saved" and entry[3]]
        assert late == ["say task-bob"] and client.saved()[-1] == late[0], client.log()


def two_unsaved_turns(client, server):
    # Hold ann at recall until bob has started. Otherwise bob can spend
    # the whole timeout judging ann before the test even starts its clock.
    client.ended(client.prompt("say", "dan", skinkTyped=True))
    client.silent.add(client.sessions["ann"])
    a = client.prompt("hold", "ann", skinkTyped=True)
    asks = until(lambda: next((m for m in client.seen if m.get("method") == "_skink/recalled"
                               and m["params"]["sessionId"] == client.sessions["ann"]), None), "ann's memories")
    b = client.prompt("hold", "bob", skinkTyped=True)
    until(lambda: "bob" in server.asked, "bob at work")
    client.answer(asks)
    until(lambda: "ann" in server.asked, "ann at work")
    assert client.saved() == ["say task-dan"], client.log()
    return a, b


def forget_passes_an_ai_that_hangs():
    """An AI that never says whether to keep a long task's words holds a newer
    "Forget ..." up for a moment only. They're late then."""
    with remembering() as (client, server):
        client.new("ann"), client.new("bob"), client.new("cat")
        server.mute["ann"] = threading.Event()
        a, b = two_unsaved_turns(client, server)
        start = time.monotonic()
        client.ended(client.prompt("Forget it and say", "cat", skinkTyped=True))
        took = time.monotonic() - start
        assert 9 < took < 14, took
        assert client.saved() == ["say task-dan", "Forget it and say task-cat"], client.log()
        server.mute["ann"].set()
        for task, id_ in (("ann", a), ("bob", b)):
            server.gate(task).set()
            client.ended(id_)
        client.ended(client.prompt("say", "cat", skinkTyped=True))
        saved = lambda: {entry[2]: entry[3] for entry in client.log() if entry[1] == "saved"}
        until(lambda: len(saved()) == 5, "the late ones")
        assert saved() == {"say task-dan": False, "Forget it and say task-cat": False, "hold task-ann": True, "hold task-bob": True,
                         "say task-cat": False}, client.log()


def a_cancelled_local_message_is_not_remembered_before_use():
    with remembering(native=True) as (client, server):
        a = client.prompt("wait-please", "ann")
        until(lambda: client.began() == 1, "ann thinks")
        b = client.prompt("say", "bob", skinkTyped=True)
        client.reaches("bob", "queued")
        # Hold Bob at recall even after Cat finishes, before generation.
        client.silent.add(client.sessions["bob"])
        c = client.prompt("say", "cat", skinkTyped=True, skinkReply=True)
        client.reaches("cat", "queued")
        client.stop("ann")
        client.ended(a, "cancelled")
        client.ended(c)
        client.stop("bob")
        client.ended(b, "cancelled")
        assert client.saved() == ["say task-cat"], client.log()


def forget_passes_a_save_already_under_way():
    with remembering() as (client, server):
        server.mute["ann"] = threading.Event()
        a = client.prompt("say", "ann", skinkTyped=True)
        until(lambda: server.asked.count("ann") == 2, "ann's own save")
        start = time.monotonic()
        b = client.prompt("Forget it and say", "bob", skinkTyped=True)
        try:
            until(lambda: "Forget it and say task-bob" in client.saved(), "the newer forget", 14)
            assert time.monotonic() - start < 14
        finally:
            server.mute["ann"].set()
        client.ended(a)
        client.ended(b)
        until(lambda: "say task-ann" in client.saved(), "ann saved late")
        assert [entry[3] for entry in client.log() if entry[1] == "saved"] == [False, True], client.log()


def forget_passes_a_save_that_is_tried_again():
    """Its AI gave no answer about ann's words. It's asked again before it's
    asked about bob's, hangs, and bob's are a "Forget ..."."""
    with remembering() as (client, server):
        server.vague["ann"] = 1
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        until(lambda: any(entry[1] == "unjudged" for entry in client.log()), "ann's words to stay unjudged")
        server.mute["ann"] = threading.Event()
        try:
            client.ended(client.prompt("Forget it and say", "bob", skinkTyped=True))
            until(lambda: client.saved() == ["Forget it and say task-bob"], "the newer forget", 14)
        finally:
            server.mute["ann"].set()
        until(lambda: client.saved()[1:] == ["say task-ann"], "ann's words, late")
        assert client.log()[-1][3], client.log()


def forget_passes_all_that_is_tried_again():
    """Two older messages are asked about again, and each takes its AI eight
    seconds. What's newer waits ten for both, not for each."""
    with remembering() as (client, server):
        server.vague.update(ann=1, bob=1)
        for task in ("ann", "bob"):
            client.ended(client.prompt("say", task, skinkTyped=True))
            until(lambda: [entry[1] for entry in client.log()].count("unjudged") == (1 if task == "ann" else 2), task + "'s words to stay unjudged")
            if task == "ann":
                server.vague["ann"] = 1  # and again as bob's come
        server.slow.update(ann=8, bob=8)
        client.ended(client.prompt("Forget it and say", "cat", skinkTyped=True))
        until(lambda: "Forget it and say task-cat" in client.saved(), "the newer forget", 13)
        until(lambda: {"say task-ann", "say task-bob"} <= set(client.saved()), "the older ones, late", 40)


def forget_passes_a_save_that_tried_another_again_first():
    """Bob's worker asks about ann's words again before it saves his own, and
    each takes nine seconds. Cat's "Forget ..." waits for its lookup, and then
    not for both."""
    with remembering() as (client, server):
        server.vague["ann"] = 1
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        until(lambda: "unjudged" in [entry[1] for entry in client.log()], "ann's words to stay unjudged")
        client.new("cat")
        server.slow.update(ann=9, bob=9)
        asked = len(server.keys)
        client.ended(client.prompt("say", "bob", skinkTyped=True))
        until(lambda: len(server.keys) > asked, "ann's words to be asked about again")
        start = time.monotonic()
        client.prompt("Forget it and say", "cat", skinkTyped=True)
        until(lambda: "Forget it and say task-cat" in client.saved(), "the newer forget", 25)
        took = time.monotonic() - start
        assert took < 14, took
        until(lambda: {"say task-ann", "say task-bob"} <= set(client.saved()), "the older ones", 40)
        late = {entry[2]: entry[3] for entry in client.log() if entry[1] == "saved"}
        assert late["say task-bob"] and not late["Forget it and say task-cat"], client.log()


def forget_passes_a_save_that_was_put_off_before():
    """As above, but ann's words take longer than the time there is. They had
    theirs, and don't get it again before cat's "Forget ..."."""
    with remembering() as (client, server):
        server.vague["ann"] = 1
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        until(lambda: "unjudged" in [entry[1] for entry in client.log()], "ann's words to stay unjudged")
        client.new("cat")
        server.slow.update(ann=15, bob=8)
        asked = len(server.keys)
        client.ended(client.prompt("say", "bob", skinkTyped=True))
        until(lambda: len(server.keys) > asked, "ann's words to be asked about again")
        start = time.monotonic()
        client.prompt("Forget it and say", "cat", skinkTyped=True)
        until(lambda: "Forget it and say task-cat" in client.saved(), "the newer forget", 40)
        took = time.monotonic() - start
        assert took < 15, took
        until(lambda: {"say task-ann", "say task-bob"} <= set(client.saved()), "the older ones", 60)


def a_third_no_answer_is_the_last():
    """Ann waits for the person, so her words are asked about ahead of bob's,
    and by themselves after them. Those count too."""
    with remembering() as (client, server):
        server.vague["ann"] = 3
        unjudged = lambda: [entry[1] for entry in client.log()].count("unjudged")
        a = client.prompt("search", "ann", skinkTyped=True)
        client.question("ann")
        client.ended(client.prompt("say", "bob", skinkTyped=True))
        until(lambda: unjudged() == 2, "ann's words to be asked about twice")
        client.ended(client.prompt("say", "cat", skinkTyped=True))
        until(lambda: unjudged() == 3 and "say task-cat" in client.saved(), "the third time")
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        until(lambda: "say task-dan" in client.saved(), "dan's words")
        time.sleep(1)
        assert "search task-ann" not in client.saved(), client.log()
        client.stop("ann")
        client.ended(a, "cancelled")


def forget_passes_what_went_ahead_and_what_is_tried_again():
    """Bob's words are saved ahead of what cat's are looked up with, and ann's
    are tried again ahead of cat's own. Both share one ten seconds."""
    with remembering() as (client, server):
        server.vague["ann"] = 1
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        until(lambda: "unjudged" in [entry[1] for entry in client.log()], "ann's words to stay unjudged")
        b = client.prompt("search", "bob", skinkTyped=True)
        client.question("bob")
        server.slow.update(ann=8, bob=8)
        start = time.monotonic()
        client.ended(client.prompt("Forget it and say", "cat", skinkTyped=True))
        until(lambda: "Forget it and say task-cat" in client.saved(), "the newer forget", 20)
        assert time.monotonic() - start < 14, time.monotonic() - start
        until(lambda: {"say task-ann", "search task-bob"} <= set(client.saved()), "the older ones", 30)
        client.stop("bob")
        client.ended(b, "cancelled")


def what_the_time_ran_out_for_is_not_lost():
    """Its AI hangs over ann's words until the time is up, so bob's weren't
    asked about. They still are, once hers have been, whatever is said next."""
    with remembering() as (client, server):
        for task in ("ann", "bob"):
            server.vague.update(ann=1, bob=1)
            client.ended(client.prompt("say", task, skinkTyped=True))
            until(lambda: [entry[1] for entry in client.log()].count("unjudged") == (1 if task == "ann" else 3), task + "'s words to stay unjudged")
        server.vague.clear()
        server.mute["ann"] = threading.Event()
        try:
            client.ended(client.prompt("Forget it and say", "cat", skinkTyped=True))
            until(lambda: client.saved() == ["Forget it and say task-cat"], "the newer forget", 14)
        finally:
            server.mute["ann"].set()
        until(lambda: {"say task-ann", "say task-bob"} <= set(client.saved()), "both older ones")


def nor_a_fourth_once_its_task_ends():
    """As above, but ann's task ends after the second time, which is when
    she's asked about for the third."""
    with remembering() as (client, server):
        server.vague["ann"] = 3
        unjudged = lambda: [entry[1] for entry in client.log()].count("unjudged")
        a = client.prompt("search", "ann", skinkTyped=True)
        client.question("ann")
        client.ended(client.prompt("say", "bob", skinkTyped=True))
        until(lambda: unjudged() == 2, "ann's words to be asked about twice")
        time.sleep(0.3)  # until they're put aside again
        client.answer(client.question("ann"))
        client.ended(a)
        until(lambda: unjudged() == 3, "the third time", 5)
        for task in ("cat", "dan"):
            client.ended(client.prompt("say", task, skinkTyped=True))
            until(lambda: "say task-" + task in client.saved(), task + "'s words")
        time.sleep(1)
        assert [task for task, _ in server.keys].count("ann") == 3 and "search task-ann" not in client.saved(), client.log()


def none_is_left_without_a_word(together):
    """The AI gives no answer about ann's words or bob's, then answers about
    cat's. Ann's have had three tries by then, but it has answered about
    another only once. They're asked about again, and saved or given up."""
    tasks = ["ann", "bob", "cat", "dan", "eve", "fay"]
    for tries in (3, 99):
        with remembering(together=together) as (client, server):
            server.vague.update(ann=tries, bob=1)
            told = lambda: sum(bool(m["params"].get("memorySaveFailed")) for m in list(client.seen)
                               if m.get("method") == "_skink/memory")
            for task in tasks:
                client.ended(client.prompt("say", task, skinkTyped=True))
                if task not in ("ann", "bob"):
                    until(lambda: "say task-" + task in client.saved(), task + "'s words")
            time.sleep(1)
            kept = [task for task in tasks if "say task-" + task in client.saved()]
            asked = [task for task, _ in server.keys].count("ann")
            expected = (tasks, 0) if tries == 3 else (tasks[1:], 1)
            assert (kept, told()) == expected, (tries, kept, told(), asked)
            assert asked == 4, (tries, asked)


def each_is_asked_about_with_its_own_key():
    """ChatGPT's key says which message a question is for, so that the window
    can refuse one. A later message to the same account doesn't lend its own."""
    for together in (True, False):
        with remembering(together=together) as (client, server):
            def say(task, key):
                client.new(task)
                client.ended(client.begin("_skink/prompt", sessionId=client.sessions[task], _meta=dict(skinkTyped=True),
                                          prompt=[dict(type="text", text="say task-" + task)],
                                          route=dict(api=server.base + "/other/v1", model="stand-in", key=key, account="one")))
            server.vague["ann"] = 1
            say("ann", "key-of-ann")
            until(lambda: "unjudged" in [entry[1] for entry in client.log()], "ann's words to stay unjudged")
            say("bob", "key-of-bob")
            until(lambda: client.saved() == ["say task-ann", "say task-bob"], "both")
            assert server.keys == [["ann", "key-of-ann"], ["ann", "key-of-ann"], ["bob", "key-of-bob"]], server.keys


def a_replaced_model_is_asked_nothing_more():
    """The person changes Otari's model, perhaps because the old one may store
    what it's sent. What that one hadn't judged goes to the new one instead."""
    for together in (False, True):
        with remembering(together=together) as (client, server):
            def say(task, model, account="one", what="say"):
                client.new(task)
                return client.begin("_skink/prompt", sessionId=client.sessions[task], _meta=dict(skinkTyped=True),
                                    prompt=[dict(type="text", text=f"{what} task-{task}")],
                                    route=dict(api=server.base + "/other/v1", model=model, key="key-" + account, account=account))
            server.vague["ann"] = 1
            client.ended(say("ann", "old"))
            until(lambda: "unjudged" in [entry[1] for entry in client.log()], "ann's words to stay unjudged")
            before = len(server.models)
            b = say("bob", "new", what="hold")
            until(lambda: "bob" in server.asked, "bob's turn")
            if together:  # one for another account, meanwhile
                client.ended(say("cat", "third", "two"))
            server.gate("bob").set()
            client.ended(b)
            client.ended(say("dan", "new"))  # cat's can have taken bob's words along
            until(lambda: {"say task-ann", "hold task-bob"} <= set(client.saved()), "both")
            after = [one for one in server.models[before:] if one[0] != "cat"]
            assert {model for _, model, _ in after} == {"new"}, (together, after)
            assert {"ann", "bob"} <= {task for task, _, keeps in after if keeps}, (together, after)


def quit_during_note():
    with remembering(more={"SKINK_SITE_LEARNING": "1", "SKINK_SITE_AUTHORING": "1"}) as (client, server):
        server.opens = True
        server.gate("ann").set()
        server.gate("wait for disconnect").set()
        for _ in range(2):
            client.ended(client.prompt("visit", "ann", skinkTyped=True, privateBrowsing=False))
        assert server.gate("asked for note").wait(5), "no question after the answer"
        assert not server.gate("disconnected").wait(32), "writer stopped before quit"
        client.proc.stdin.close()
        assert server.gate("disconnected").wait(4), "quit left the question running"
        assert client.proc.wait(timeout=5) == 0
        guide = Path(client.store, "site-guides/https-library.example.json")
        assert "Branches" not in guide.read_text()


def sign_out_during_note():
    """The window has already received the answer and dropped the live turn."""
    with remembering(more={"SKINK_SITE_LEARNING": "1", "SKINK_SITE_AUTHORING": "1"}) as (client, server):
        server.opens = True
        server.gate("ann").set()
        server.gate("wait for disconnect").set()
        client.ended(on(client, server, "bob", "other"))
        for _ in range(2):
            client.ended(on(client, server, "ann", "one", "visit", typed=True, privateBrowsing=False))
        assert server.gate("asked for note").wait(5), "no question after the answer"
        disconnected = server.gate("disconnected")
        leave(client, server, "other")
        assert not disconnected.wait(32), "writer stopped before leaving its own account"
        leave(client, server, "one")
        assert disconnected.wait(4), "sign-out left the question running"
        client.ended(client.prompt("say", "cat"))
        guide = Path(client.store, "site-guides/https-library.example.json")
        assert "workflows" in guide.read_text() and "Branches" not in guide.read_text()


def no_writing_after_switch():
    for switch in ("account", "model", "private"):
        with remembering(more={"SKINK_SITE_LEARNING": "1", "SKINK_SITE_AUTHORING": "1"}) as (client, server):
            server.opens = True
            server.gate("ann").set()
            server.gate("answer note").set()
            client.ended(on(client, server, "ann", "other" if switch == "account" else "one",
                            model="other" if switch == "model" else "stand-in", typed=True,
                            privateBrowsing=switch == "private"))
            for _ in range(2):
                client.ended(on(client, server, "ann", "one", "visit", typed=True, privateBrowsing=False))
            guide = Path(client.store, "site-guides/https-library.example.json")
            until(lambda: guide.exists() and any(w["x-skink"]["runs"] == 2 for w in
                  json.loads(guide.read_text())["guide"]["workflows"]), "steps learned twice")
            assert not server.gate("asked for note").wait(0.5), switch


def on(client, server, task, account, what="say", typed=False, model="stand-in", **meta):
    if task not in client.sessions:
        client.new(task)
    return client.begin("_skink/prompt", sessionId=client.sessions[task], _meta=dict(skinkTyped=typed, **meta),
                        prompt=[dict(type="text", text=f"{what} task-{task}")],
                        route=dict(api=server.base + "/other/v1", model=model, key="key-" + account, account=account))


def leave(client, server, account):
    client.ask("_skink/leave", api=server.base + "/other/v1", account=account)


def signed_out(client, id_):
    error = client.reply(id_).get("error", {})
    assert error.get("data", {}).get("reason") == "signed_out", client.reply(id_)


def saved_sign_in_stop():
    def item(client):
        return client.ask("skink/items")["items"][0]

    with agent(["ann"], provider="Otari") as (client, server):
        client.new("ann")
        sid = client.sessions["ann"]
        entry = client.ask("skink/items", action="add", text="ann")["item"]
        client.ask("skink/items", action="update", id=entry["identifier"], sessionId=sid)
        server.refusals["ann"] = ["key"]
        reply = client.reply(client.prompt("say", "ann"))
        assert reply["error"]["data"]["reason"] == "key_refused", reply
        assert item(client).get("stopReason") == dict(reason="key_refused", provider="Otari"), item(client)
        assert client.initial["_meta"]["skink"]["stopReason"] is True
        route = dict(api=server.base + "/other/v1", model="stand-in", account="private-account",
                     key="private-key", provider="ChatGPT")
        for index, reason in enumerate(("signed_out", "key_refused", "sign_in_changed")):
            server.asked.clear()
            request = client.begin("_skink/prompt", sessionId=sid, route=route,
                                   prompt=[dict(type="text", text="hold task-ann")],
                                   _meta=dict(skinkRetry=index == 1))
            until(lambda: "ann" in server.asked, "a fresh request")
            assert "stopReason" not in item(client)
            client.ask("_skink/leave", api=route["api"], account=route["account"], reason=reason)
            signed_out(client, request)
            expected = dict(reason=reason, provider="ChatGPT")
            assert item(client)["stopReason"] == expected
            log = Path(client.store, "tasks", sid + ".jsonl")
            event = json.loads(log.read_text().splitlines()[-1])
            assert set(event) == {"type", "seq", "at", "stopReason", "signIn"}, event
            assert event["signIn"] == expected, event
        client.proc.stdin.close()
        assert client.proc.wait(timeout=10) == 0
        again = Agent(server, client.store)
        try:
            assert item(again)["stopReason"] == expected
            # An older log has only the original string. A malformed field
            # must not let arbitrary names through on read, either.
            original = log.read_text()
            lines = original.splitlines()
            for saved in (None, dict(reason="signed_out", provider="private-account")):
                event.pop("signIn", None)
                if saved:
                    event["signIn"] = saved
                lines[-1] = json.dumps(event)
                log.write_text("\n".join(lines) + "\n")
                old = item(again)
                assert old["status"] == "failed" and "stopReason" not in old, old
            log.write_text(original)
            again.sessions["ann"] = sid
            again.ask("session/load", sessionId=sid, cwd=again.store, mcpServers=[])
            again.ended(again.prompt("say", "ann"))
            assert "stopReason" not in item(again)
            # Older windows and unknown labels never supply displayable names.
            for provider in (None, "private-account"):
                if provider is None:
                    route.pop("provider")
                else:
                    route["provider"] = provider
                server.refusals["ann"] = ["key"]
                again.refused("_skink/prompt", sessionId=sid, route=route,
                              prompt=[dict(type="text", text="say task-ann")])
                assert "stopReason" not in item(again)
                assert "signIn" not in json.loads(log.read_text().splitlines()[-1])
        finally:
            again.proc.stdin.close()
            assert again.proc.wait(timeout=10) == 0


def leaving_ends_only_that_accounts_tasks():
    """One task waits for its AI's first word, one for the person and one for a
    place in line. All three end at once, and say why. Another account's go on."""
    with agent(["ann", "bob", "cat", "dan", "eve", "fay"]) as (client, server):
        a = on(client, server, "ann", "one", "hold")
        b = on(client, server, "bob", "one", "search")
        question = client.question("bob")
        others = [on(client, server, task, "two", "hold") for task in ("cat", "dan", "eve")]
        until(lambda: {"ann", "cat", "dan", "eve"} <= set(server.asked), "four at work")
        f = on(client, server, "fay", "one")
        client.reaches("fay", "queued")
        before = len(server.asked)
        leave(client, server, "one")
        for task, id_ in (("ann", a), ("bob", b), ("fay", f)):
            signed_out(client, id_)
            client.reaches(task, "failed")
        client.answer(question)  # too late
        for task, id_ in zip(("cat", "dan", "eve"), others):
            server.gate(task).set()
            client.ended(id_)
            assert client.said(task).endswith(piece(task, 2)), client.said(task)
        assert len(server.asked) == before and not server.used, (server.asked, server.used)
        assert client.proc.poll() is None
        # Signed in again: a new connection isn't the one that was left.
        client.ended(on(client, server, "ann", "one"))


def leaving_an_unused_account_does_nothing():
    with agent(["ann", "bob"]) as (client, server):
        a = on(client, server, "ann", "one", "hold")
        until(lambda: "ann" in server.asked, "ann's turn")
        leave(client, server, "two")
        assert "error" in client.reply(client.begin("_skink/leave", account="one"))
        client.ask("_skink/leave", api=server.base + "/another/v1", account="one")
        server.gate("ann").set()
        client.ended(a)
        client.ended(on(client, server, "bob", "one"))


def a_stop_before_leaving_stays_a_stop():
    with agent(["ann"]) as (client, server):
        a = on(client, server, "ann", "one", "hold")
        until(lambda: "ann" in server.asked, "ann's turn")
        client.stop("ann")
        leave(client, server, "one")
        client.ended(a, "cancelled")


def told_of_a_loss(client):
    return [m for m in list(client.seen) if m.get("method") == "_skink/memory" and m["params"].get("memorySaveFailed")]


def leaving_drops_what_wasnt_saved():
    """Its AI is being asked whether to keep one task's words, and gave no
    answer about another's. Neither is asked again, there or anywhere else."""
    with remembering() as (client, server):
        server.vague["ann"] = 1
        client.ended(on(client, server, "ann", "one", typed=True))
        until(lambda: "unjudged" in [entry[1] for entry in client.log()], "ann's words to stay unjudged")
        server.mute["bob"] = threading.Event()
        b = on(client, server, "bob", "two", typed=True)
        keeping = lambda task: [one for one in server.models if one[0] == task and one[2]]
        until(lambda: keeping("bob"), "bob's words to be judged")
        leave(client, server, "one")
        until(lambda: told_of_a_loss(client), "the window to hear of ann's")
        told = len(told_of_a_loss(client))
        leave(client, server, "two")
        until(lambda: len(told_of_a_loss(client)) > told, "the window to hear of bob's")
        client.reply(b)
        before = [len(keeping("ann")), len(keeping("bob"))]
        server.mute.pop("bob").set()
        for account in ("one", "two", "three"):
            client.ended(on(client, server, "cat-" + account, account, typed=True))
        until(lambda: len(client.saved()) == 3, "the new ones")
        time.sleep(0.5)
        assert [len(keeping("ann")), len(keeping("bob"))] == before, server.models
        assert client.saved() == ["say task-cat-one", "say task-cat-two", "say task-cat-three"], client.log()


def leaving_the_first_ai():
    """The AI the agent was started with is an account too. What the person
    changes in their list is never judged by it afterwards."""
    with remembering() as (client, server):
        client.ended(on(client, server, "ann", "one"))
        before = len(server.asked)
        client.ask("_skink/leave", api=server.base + "/v1", account="first")
        error = client.reply(client.prompt("say", "bob"))["error"]
        assert error["data"]["reason"] == "signed_out", error
        assert "error" in client.reply(client.begin("_skink/memory", action="call", name="retain", arguments={"content": "say task-dan"}))
        assert len(server.asked) == before, server.told
        client.ended(on(client, server, "cat", "one"))


def memory_found_damaged_while_older_words_are_saved():
    """Bob asks to forget something, and ann's words go first. That's when the
    memories turn out to be damaged, and bob's AI has to know."""
    with remembering() as (client, server):
        a = client.prompt("search", "ann", skinkTyped=True)
        client.question("ann")
        memory = Path(client.store, "memory")
        (memory / "damaged").touch()
        (memory / "slow").write_text("0 3")
        client.ended(client.prompt("Forget it and say", "bob", skinkTyped=True))
        told = [words for task, words in server.told if task == "bob" and not words.startswith("Keep this? ")]
        assert len(told) == 1 and "Begin by saying in one short sentence that you couldn't open your memories" in told[0] \
            and "Never say or imply that you noted it" in told[0], told
        client.stop("ann")
        client.ended(a, "cancelled")


def memory_found_damaged_while_a_task_waits_for_the_macs_ai():
    """Bob gave the Mac's AI up for ann's save, and cat's typed reply has it.
    He stops waiting for the save after a while, and only then it turns out
    that the memories are damaged. Bob's AI has to know, once he has it."""
    with tempfile.TemporaryDirectory(prefix="skink-gate-") as folder, \
            remembering(native=True, more={"SKINK_TEST_SYSTEM_PROMPT": str(Path(folder, "told"))}) as (client, server):
        a = client.prompt("Forget it and search-please", "ann", skinkTyped=True)
        client.question("ann")
        client.new("cat")
        server.listing["bob"] = [threading.Event(), threading.Event()]
        b = client.prompt("say", "bob", skinkTyped=True)
        assert server.listing["bob"][0].wait(LIMIT)
        c = client.prompt("wait-please", "cat", skinkReply=True)
        client.reaches("cat", "queued")
        server.listing["bob"][1].set()
        until(lambda: client.began() == 1, "cat thinks")
        time.sleep(14)  # longer than bob waits for the save
        assert client.saved() == [] and client.statuses("bob")[-1] == "queued", (client.log(), client.statuses("bob"))
        (Path(client.store, "memory") / "damaged").touch()
        client.stop("cat")
        client.ended(c, "cancelled")
        client.ended(b)
        told = Path(folder, "told").read_text()
        assert "say task-bob" in told and "you couldn't open your memories" in told, told[-600:]
        client.stop("ann")
        client.ended(a, "cancelled")


def the_macs_ai_forgets_first():
    """As nothing_answers_from_before_a_forget, for the Mac's own AI. The task
    told to forget waits for the person, so the AI is free. The next task has it,
    and gives it to that save, not to the third, which waits behind it."""
    with remembering(native=True) as (client, _):
        a = client.prompt("Forget it and search-please", "ann", skinkTyped=True)
        client.question("ann")
        assert [entry[1] for entry in client.log()] == ["recall"], client.log()
        client.new("bob"), client.new("cat")
        client.silent.add(client.sessions["bob"])  # so bob keeps the AI once it has looked things up
        start = time.monotonic()
        b = client.prompt("say", "bob", skinkTyped=True)
        c = client.prompt("wait-please", "cat")
        until(lambda: len([1 for entry in client.log() if entry[1] == "recall"]) == 2, "bob's memories")
        assert time.monotonic() - start < 5, "it waited for the third task"
        assert [entry[1:3] for entry in client.log()] == [
            ["recall", None], ["saved", "Forget it and search-please task-ann"], ["recall", None]], client.log()
        assert client.began() == 0 and client.statuses("cat")[-1] == "queued", client.statuses("cat")
        for task, id_ in (("bob", b), ("cat", c), ("ann", a)):
            client.stop(task)
            client.ended(id_, "cancelled")


def opening_an_address_is_not_remembered():
    """Typed only to open an address, which no AI is asked about: the words go
    to none afterwards either. Anything more is the AI's, and is remembered."""
    for together in (False, True):
        with remembering(together=together) as (client, server):
            server.opens = True
            client.new("ann")

            def typed(text):
                client.ended(client.begin("session/prompt", sessionId=client.sessions["ann"], _meta={"skinkTyped": True},
                                          prompt=[{"type": "text", "text": text}]))

            typed("open https://library.example/hours")
            assert server.used == [("ann", {"url": "https://library.example/hours"})], server.used
            time.sleep(1)
            assert server.asked == [] and client.saved() == [], (server.asked, client.log())
            typed("open https://library.example/hours and say task-ann")
            until(lambda: client.saved() == ["open https://library.example/hours and say task-ann"], "what was asked of the AI")


def words_put_off_are_not_lost():
    """An AI that says nothing about an older task's words. However often they
    make way for newer ones, also once their own task has ended, they're saved
    as soon as it does, and nobody has to say anything more."""
    with remembering() as (client, server):
        client.new("ann"), client.new("bob")
        server.mute["ann"] = threading.Event()
        a = client.prompt("hold", "ann", skinkTyped=True)
        until(lambda: "ann" in server.asked, "ann at work")
        for n in range(1, 5):
            if n == 3:
                server.gate("ann").set()
                client.ended(a)
            start = time.monotonic()
            client.ended(client.prompt("say", "bob", skinkTyped=True))
            until(lambda: client.saved() == ["say task-bob"] * n, "bob's words")
            assert time.monotonic() - start < 16, "ann's words held bob's up"
        # As long as it needs, once nothing waits.
        time.sleep(12)
        asked = server.asked.count("ann")
        time.sleep(3)
        assert server.asked.count("ann") == asked, "asked again and again"
        server.mute["ann"].set()
        until(lambda: client.saved() == ["say task-bob"] * 4 + ["hold task-ann"], "ann's words")
        assert client.log()[-1][3], "ann's words weren't late"


def words_put_off_after_their_task_ended():
    """A newer task on another AI takes the words of two older ones along. The
    first one's AI uses up the time, and by then the second task has ended."""
    with remembering() as (client, server):
        client.new("ann"), client.new("bob"), client.new("cat")
        server.mute["ann"] = threading.Event()
        a, b = client.prompt("hold", "ann", skinkTyped=True), client.prompt("hold", "bob", skinkTyped=True)
        until(lambda: {"ann", "bob"} <= set(server.asked), "both at work")
        c = client.begin("_skink/prompt", sessionId=client.sessions["cat"], _meta=dict(skinkTyped=True),
                         prompt=[dict(type="text", text="say task-cat")],
                         route=dict(api=server.base + "/other/v1", model="stand-in", key=KEY))
        until(lambda: server.asked.count("ann") == 2, "ann's words being judged")
        server.gate("bob").set()
        client.ended(b)
        client.ended(c)
        until(lambda: "hold task-bob" in client.saved(), "bob's words, with nothing more said")
        server.mute["ann"].set()
        server.gate("ann").set()
        client.ended(a)
        until(lambda: "hold task-ann" in client.saved(), "ann's words")
        assert len(client.saved()) == 3, client.log()


def a_reply_does_not_wait_for_a_save_behind_it():
    """A reply goes ahead of a save that waits for the only AI. The save can't
    go on before the reply is done, so the reply doesn't wait for it."""
    with remembering(slow=3, native=True) as (client, server):
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        a = client.prompt("wait-please", "ann")
        until(lambda: client.began() == 1, "ann thinks")
        client.ask("_skink/memory", action="connect")
        time.sleep(0.5)  # dan's words wait in line now
        b = client.prompt("say", "bob", skinkTyped=True, skinkReply=True)
        client.reaches("bob", "queued")
        start = time.monotonic()
        client.stop("ann")
        client.ended(a, "cancelled")
        until(lambda: client.said("bob"), "bob's answer")
        took = time.monotonic() - start
        client.ended(b)
        assert took < 5, took


def a_stopped_task_does_not_wait():
    """A task whose words are being saved for a newer one is stopped."""
    with remembering() as (client, server):
        client.new("ann"), client.new("bob")
        server.mute["ann"] = threading.Event()
        a = client.prompt("hold", "ann", skinkTyped=True)
        until(lambda: "ann" in server.asked, "ann at work")
        b = client.prompt("say", "bob", skinkTyped=True)
        until(lambda: server.asked.count("ann") == 2, "ann's words being judged")
        server.gate("ann").set()
        until(lambda: "ann-2" in client.said("ann"), "ann's whole answer")
        time.sleep(0.3)
        start = time.monotonic()
        client.stop("ann")
        client.reply(a)
        took = time.monotonic() - start
        server.mute["ann"].set()
        client.ended(b)
        assert took < 1.5, took


def an_online_task_waits_for_the_macs_save():
    """What was said to the Mac's own AI is still waiting to be saved, and can
    be a "Forget ...". An online task gives it a moment before it looks up
    what Skink remembers."""
    with remembering(slow=9, native=True) as (client, server):
        # Memory is still starting, so these are saved later, and then ann has the AI.
        client.ended(client.prompt("Forget it and say", "dan", skinkTyped=True))
        client.ended(client.prompt("say", "cat", skinkTyped=True))
        a = client.prompt("wait-please", "ann")
        until(lambda: client.began() == 1, "ann thinks")
        client.ask("_skink/memory", action="connect")
        client.new("bob")
        b = client.begin("_skink/prompt", sessionId=client.sessions["bob"], _meta=dict(skinkTyped=True),
                         prompt=[dict(type="text", text="say task-bob")],
                         route=dict(api=server.base + "/v1", model="stand-in", key=KEY))
        time.sleep(1.5)
        assert "bob" not in server.asked, "it didn't wait"
        client.stop("ann")
        client.ended(a, "cancelled")
        client.ended(b)
        steps = [entry[1] for entry in client.log()]
        assert steps[:3] == ["saved", "saved", "recall"], client.log()


def the_macs_ai_saves_what_was_typed_while_memory_started():
    """The question waits for that, and gives the Mac's only AI to it meanwhile."""
    with remembering(slow="hold", native=True) as (client, server):
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        client.ended(client.prompt("Forget it and say", "cat", skinkTyped=True))
        assert not client.log(), "memory had started already"
        began = time.monotonic()
        b = client.prompt("say", "bob", skinkTyped=True)
        client.reaches("bob", "running")
        (Path(client.store) / "memory/slow").unlink()
        client.ended(b)
        assert time.monotonic() - began < 6, "it waited for nothing"
        steps = [entry[1:3] for entry in client.log()]
        assert [step for step, _ in steps[:3]] == ["saved", "saved", "recall"], client.log()


def nothing_answers_from_before_a_forget():
    """A task still at work, or waiting for the person, was told to forget
    something. A newer one looks up its memories only once that's saved."""
    for what in ("Forget it and hold", "Forget it and search"):
        with remembering() as (client, server):
            client.new("ann"), client.new("bob")
            a = client.prompt(what, "ann", skinkTyped=True)
            if "search" in what:
                question = client.question("ann")
            else:
                until(lambda: "ann" in server.asked, "ann at work")
            assert client.saved() == [], client.log()
            client.ended(client.prompt("say", "bob", skinkTyped=True))
            steps = [entry[1] for entry in client.log()]
            assert steps == ["recall", "saved", "recall", "saved"], client.log()
            assert client.saved() == [f"{what} task-ann", "say task-bob"], client.log()
            if "search" in what:
                client.answer(question)
            server.gate("ann").set()
            client.ended(a)
            assert len(client.saved()) == 2, client.log()
            assert not any(entry[3] for entry in client.log() if entry[1] == "saved"), client.log()


def the_service_ends_meanwhile():
    """The memory service dies over the first of several tasks' words. The rest
    is saved by the next one, in order, whoever's turn it was."""
    for stops in (False, True):
        with remembering() as (client, server):
            client.new("ann"), client.new("bob"), client.new("cat")
            held = two_unsaved_turns(client, server)
            if stops:
                server.mute["ann"] = threading.Event()
                c = client.prompt("say", "cat", skinkTyped=True)
                until(lambda: server.asked.count("ann") == 2, "ann's words being judged")
                client.stop("cat")
                client.ended(c, "cancelled")
                server.mute["ann"].set()
            else:
                (Path(client.store) / "memory/die").touch()
                client.ended(client.prompt("Forget it and say", "cat", skinkTyped=True))
            wanted = ["hold task-bob"] if stops else ["hold task-bob", "Forget it and say task-cat"]
            on_time = lambda: [entry[2] for entry in client.log() if entry[1] == "saved" and not entry[3]]
            until(lambda: [text for text in on_time() if text in wanted] == wanted, "the rest")
            for task, id_ in zip(("ann", "bob"), held):
                server.gate(task).set()
                client.ended(id_)
            assert client.saved().count("hold task-bob") == 1, client.log()


def memory_turned_off():
    """While one task runs and another is being saved."""
    with remembering() as (client, server):
        a = client.prompt("hold", "ann", skinkTyped=True)
        until(lambda: "ann" in server.asked, "ann thinks")
        # The AI is asked about the save with bob's words alone, and holds that.
        server.gate("bob").set()
        b = client.prompt("hold", "bob", skinkTyped=True)
        until(lambda: client.said("bob"), "bob's answer")
        began = time.monotonic()
        client.ask("_skink/memory", action="disable")
        assert time.monotonic() - began < 5
        client.ended(a, "cancelled")
        assert client.reply(b)["result"]["stopReason"] in ("cancelled", "end_turn")
        saved = client.saved()
        assert not client.ask("_skink/memory", action="status")["enabled"]
        client.ended(client.prompt("say", "bob", skinkTyped=True))
        client.ended(client.prompt("say", "cat", skinkTyped=True))
        assert client.saved() == saved, "saved while it was off"
        client.ask("_skink/memory", action="enable")
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        until(lambda: client.saved() == [*saved, "say task-dan"], "a save once it's on again")


def saves_wait_in_line():
    """The only AI judges what to keep too. With tasks waiting for it, a save
    waits behind them, and what needs no AI goes past."""
    with remembering(slow=3, native=True) as (client, server):
        # Memory is still starting, so this is saved later.
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        a = client.prompt("wait-please", "ann")
        until(lambda: client.began() == 1, "ann thinks")
        b = client.prompt("wait-please", "bob")
        client.reaches("bob", "queued")
        recall = dict(action="call", name="recall", arguments=dict(query="x"))
        client.ask("_skink/memory", **recall)
        time.sleep(0.5)
        client.ask("_skink/memory", **recall)
        assert client.saved() == []
        c = client.prompt("wait-please", "cat")
        client.reaches("cat", "queued")
        client.stop("ann")
        client.ended(a, "cancelled")
        until(lambda: client.began() == 2, "bob's turn")
        assert client.saved() == []
        client.stop("bob")
        client.ended(b, "cancelled")
        until(lambda: client.saved() == ["say task-dan"], "the save")
        until(lambda: client.began() == 3, "cat's turn")
        client.stop("cat")
        client.ended(c, "cancelled")


def changes_keep_their_order():
    """What the person changes in Skink's memories comes after what was said
    before it, or that would undo it. An edit is judged by the only AI too."""
    with remembering(slow=3, native=True) as (client, server):
        def ask(name, **arguments):
            return client.begin("_skink/memory", action="call", name=name, arguments=arguments, route="local")

        done = lambda: [entry[1] for entry in client.log()]
        client.ended(client.prompt("say", "dan", skinkTyped=True))
        a = client.prompt("wait-please", "ann")
        until(lambda: client.began() == 1, "ann thinks")
        client.ask("_skink/memory", action="connect")
        asked = [ask("memory_forget", id="m1"), ask("memory_edit", id="m2", content="x"), ask("memory_list")]
        client.reply(ask("recall", query="x"))
        time.sleep(0.5)
        assert set(done()) == {"recall"}, done()
        client.stop("ann")
        client.ended(a, "cancelled")
        for id_ in asked:
            assert "result" in client.reply(id_)
        wanted = ["saved", "memory_forget", "asking about an edit", "memory_edit", "memory_list"]
        assert [what for what in done() if what != "recall"] == wanted, done()
        # With no save before it, an edit still waits for its place.
        b = client.prompt("wait-please", "bob")
        until(lambda: client.began() == 2, "bob thinks")
        # An online check doesn't wait for the local AI. A local edit does.
        online = dict(api=server.base + "/other/v1", model="stand-in", key="key-one", account="one")
        def forget():
            return client.begin("_skink/memory", action="call", name="memory_forget", route=online,
                                arguments=dict(id="m1", reason="say task-note"))
        assert client.reply(forget())["result"] == dict(forgotten=True, reason_kept=True)
        assert server.keys == [["note", "key-one"]]
        edit = ask("memory_edit", id="m2", content="y")
        queued = forget()
        client.reply(ask("recall", query="x"))
        time.sleep(0.5)
        assert done().count("asking about an edit") == 1, done()
        leave(client, server, "one")
        client.stop("bob")
        client.ended(b, "cancelled")
        assert "result" in client.reply(edit)
        assert client.reply(queued)["result"] == dict(forgotten=True, reason_kept=False)
        assert server.keys == [["note", "key-one"]]


def words_keep_their_time():
    """What was typed in a task that's still at work is saved before what was
    typed later in another, so nothing is late, and a newer task knows of it. The
    times are the agent's own, on one clock."""
    with remembering() as (client, server):
        client.new("ann"), client.new("bob"), client.new("cat"), client.new("dan")
        a = client.prompt("hold", "ann", skinkTyped=True)
        b = client.prompt("say", "bob", skinkTyped=True)
        client.ended(b)
        assert client.saved() == ["hold task-ann", "say task-bob"], client.log()
        # Still while ann runs. The window's clock says something else.
        client.ended(client.prompt("Forget ann and say", "cat", skinkTyped=True))
        until(lambda: len(client.saved()) == 3, "the request to forget")
        old = {"source": "user_turn", "chat_id": "list", "at": "2020-01-01T00:00:00.000Z", "site": None, "fragment": None}
        client.ask("_skink/memory", action="call", name="memory_edit", arguments=dict(id="m1", content="x"),
                   route=dict(api=server.base + "/v1", model="stand-in", key=KEY, account="first"),
                   _meta={"skink/provenance": old})
        # Stopped with nothing newer saved: not remembered, as with one task.
        d = client.prompt("hold", "dan", skinkTyped=True)
        until(lambda: client.statuses("dan")[-1:] == ["running"], "dan at work")
        client.stop("dan")
        client.ended(d, "cancelled")
        server.gate("ann").set()
        client.ended(a)
        client.ended(client.prompt("say", "bob", skinkTyped=True))
        until(lambda: len(client.saved()) >= 4, "the last save")
        saved = [entry[2:] for entry in client.log() if entry[1] == "saved"]
        assert [text for text, *_ in saved] == ["hold task-ann", "say task-bob", "Forget ann and say task-cat", "say task-bob"], saved
        assert not any(late for _, late, _ in saved), saved
        edited = [entry[2] for entry in client.log() if entry[1] == "memory_edit"]
        times = [datetime.fromisoformat(at.replace("Z", "+00:00"))
                 for at in [*(at for *_, at in saved[:3]), *edited, saved[3][2]]]
        assert len(times) == 5 and times == sorted(set(times)), (saved, edited)


def words_and_edits_share_a_clock():
    with remembering(together=False) as (client, server):
        client.new("ann")
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        until(lambda: len(client.saved()) == 1, "the first save")
        # The window's clock says the edit was made long before the message.
        old = {"source": "user_turn", "chat_id": "list", "at": "2020-01-01T00:00:00.000Z",
               "site": None, "fragment": None}
        client.ask("_skink/memory", action="call", name="memory_edit",
                   arguments=dict(id="m1", content="x"),
                   route=dict(api=server.base + "/v1", model="stand-in", key=KEY, account="first"),
                   _meta={"skink/provenance": old})
        client.ended(client.prompt("say", "ann", skinkTyped=True))
        until(lambda: len(client.saved()) == 2, "the second save")
        stamped = [entry[-1] for entry in client.log() if entry[1] in ("saved", "memory_edit")]
        times = [datetime.fromisoformat(at.replace("Z", "+00:00")) for at in stamped]
        assert len(times) == 3 and times == sorted(set(times)), stamped


def todays_window():
    """One that doesn't ask for several tasks gets one at a time, as ever."""
    for native in (False, True):
        with agent(["ann", "bob"], native=native, together=False) as (client, server):
            client.new("ann"), client.new("bob")
            a = client.prompt("search-please" if native else "search", "ann")
            client.question("ann")
            for method, params in (
                ("session/prompt", {"prompt": [{"type": "text", "text": "say task-bob"}]}),
                ("session/load", {"cwd": client.store, "mcpServers": []}),
                ("session/delete", {}), ("session/close", {}),
            ):
                client.refused(method, sessionId=client.sessions["bob"], **params)
            client.refused("session/new", cwd=client.store, mcpServers=[])
            client.answer(client.question("ann"))
            client.ended(a)
            client.ended(client.prompt("say", "bob"))
            assert not any("queued" in json.dumps(m) for m in client.seen)
    # A server that has too much to do fails the turn at once.
    with agent(["ann"], together=False) as (client, server):
        server.refusals["ann"] = ["1"]
        assert client.reply(client.prompt("say", "ann"))["error"]["data"]["reason"] == "limit_reached"
        assert server.asked == ["ann"]


chosen = os.environ.get("SKINK_TEST_ONLY")
failed = []
for name, check in [
    ("words never cross", words_never_cross),
    ("a delete that fails beside an ending answer", a_delete_that_fails_beside_an_ending_answer),
    ("closing a page beside an ending answer", closing_a_page_beside_an_ending_answer),
    ("closing a page after a failed delete", closing_a_page_after_a_failed_delete),
    *([("deleting a task as it ends", deleting_a_task_as_it_ends)] if os.name == "posix" else []),
    ("answers find their task", answers_find_their_task),
    ("a fifth waits", a_fifth_waits),
    ("what never left is not shared", what_never_left_is_not_shared),
    ("the list meanwhile", the_list_meanwhile),
    ("the Mac's own AI is missing", the_macs_own_ai_is_missing),
    ("questions hold no place", questions_hold_no_place),
    ("each has its own steps", each_has_its_own_steps),
    ("one is stopped", one_is_stopped),
    ("quitting", lambda: quitting(False)),
    ("a crash", lambda: quitting(True)),
    ("deleting loses no answer", deleting_loses_no_answer),
    ("a failed delete loses no answer", a_failed_delete_loses_no_answer),
    ("too many requests", too_many_requests),
    ("a page check holds no place", a_page_check_holds_no_place),
    ("one AI for all", one_ai_for_all),
    ("replies keep their order", replies_keep_their_order),
    ("site file read refusals", site_file_read_refusals),
    ("learning together", learning_together),
    ("saved tools only when idle", saved_tools_only_when_idle),
    ("notes only when idle", notes_only_when_idle),
    ("sign out during note", sign_out_during_note),
    ("quit during note", quit_during_note),
    ("no writing after switch", no_writing_after_switch),
    ("looking things up", looking_things_up),
    ("forget never waits long", forget_never_waits_long),
    ("forget passes an AI that hangs", forget_passes_an_ai_that_hangs),
    ("forget passes a save already under way", forget_passes_a_save_already_under_way),
    ("forget passes a save that is tried again", forget_passes_a_save_that_is_tried_again),
    ("forget passes all that is tried again", forget_passes_all_that_is_tried_again),
    ("forget passes a save that tried another again first", forget_passes_a_save_that_tried_another_again_first),
    ("forget passes a save that was put off before", forget_passes_a_save_that_was_put_off_before),
    ("a third no answer is the last", a_third_no_answer_is_the_last),
    ("nor a fourth once its task ends", nor_a_fourth_once_its_task_ends),
    ("none is left without a word", lambda: none_is_left_without_a_word(True)),
    ("none is left without a word, one at a time", lambda: none_is_left_without_a_word(False)),
    ("forget passes what went ahead and what is tried again", forget_passes_what_went_ahead_and_what_is_tried_again),
    ("what the time ran out for is not lost", what_the_time_ran_out_for_is_not_lost),
    ("each is asked about with its own key", each_is_asked_about_with_its_own_key),
    ("a replaced model is asked nothing more", a_replaced_model_is_asked_nothing_more),
    ("saved sign-in stop", saved_sign_in_stop),
    ("leaving ends only that account's tasks", leaving_ends_only_that_accounts_tasks),
    ("leaving an unused account does nothing", leaving_an_unused_account_does_nothing),
    ("a stop before leaving stays a stop", a_stop_before_leaving_stays_a_stop),
    ("leaving drops what wasn't saved", leaving_drops_what_wasnt_saved),
    ("leaving the first AI", leaving_the_first_ai),
    ("memory found damaged while older words are saved", memory_found_damaged_while_older_words_are_saved),
    ("an answer waits for the list", an_answer_waits_for_the_list),
    ("an answer waits though the delete fails beside it", an_answer_waits_though_the_delete_fails_beside_it),
    ("opening another chat while the list is held", opening_another_chat_while_the_list_is_held),
    ("stopping while another process has the list", stopping_while_another_process_has_the_list),
    ("memory found damaged while a task waits for the Mac's AI", memory_found_damaged_while_a_task_waits_for_the_macs_ai),
    ("the Mac's AI forgets first", the_macs_ai_forgets_first),
    ("opening an address is not remembered", opening_an_address_is_not_remembered),
    ("no local save before use", a_cancelled_local_message_is_not_remembered_before_use),
    ("words put off are not lost", words_put_off_are_not_lost),
    ("words put off after their task ended", words_put_off_after_their_task_ended),
    ("a reply does not wait for a save behind it", a_reply_does_not_wait_for_a_save_behind_it),
    ("a waiting task asks before it goes", a_waiting_task_asks_before_it_goes),
    ("a no keeps a waiting task unsent", a_no_keeps_a_waiting_task_unsent),
    ("no answer keeps a waiting task unsent", no_answer_keeps_a_waiting_task_unsent),
    ("a lost window keeps a waiting task unsent", a_lost_window_keeps_a_waiting_task_unsent),
    ("a place comes before the cancel", a_place_comes_before_the_cancel),
    ("stopped while it asks", stopped_while_it_asks),
    ("one at a time never asks", one_at_a_time_never_asks),
    ("a stopped task does not wait", a_stopped_task_does_not_wait),
    ("an online task waits for the Mac's save", an_online_task_waits_for_the_macs_save),
    ("the Mac's AI saves what was typed while memory started", the_macs_ai_saves_what_was_typed_while_memory_started),
    ("nothing answers from before a forget", nothing_answers_from_before_a_forget),
    ("the service ends meanwhile", the_service_ends_meanwhile),
    ("memory turned off", memory_turned_off),
    ("saves wait in line", saves_wait_in_line),
    ("changes keep their order", changes_keep_their_order),
    ("words keep their time", words_keep_their_time),
    ("words and edits share a clock, one at a time", words_and_edits_share_a_clock),
    ("today's window", todays_window),
]:
    if chosen and chosen != name:
        continue
    try:
        check()
        print("ok  ", name, flush=True)
    except (AssertionError, IndexError, KeyError) as error:
        failed.append(name)
        print("FAIL", name, "-", str(error)[:600], flush=True)
sys.exit(bool(failed))
