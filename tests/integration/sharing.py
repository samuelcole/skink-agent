"""Two clients of one agent: the window, on stdin and stdout, and a second one
on a socket. Both number their requests from 1, so any reply that went to the
wrong one would be taken for its own."""
import json
import os
import socket
import stat
import sys
import tempfile
import threading
from contextlib import contextmanager
from pathlib import Path

from together import LIMIT, Agent, agent, piece, remembering, run, until


KEY = "test-only-" + "k" * 32


class Second(Agent):
    def __init__(self, window, key=KEY):
        self.window, self.store, self.sessions = window, window.store, window.sessions
        self.link = socket.socket(socket.AF_UNIX)
        self.link.connect(os.environ["SKINK_SHARE_SOCKET"])
        self.lines = self.link.makefile("rw", encoding="utf-8")
        self.serial, self.writing, self.silent = 0, threading.Lock(), set()
        self.seen, self.over = [], threading.Event()
        threading.Thread(target=self.read, daemon=True).start()
        if key:
            self.ask("initialize", protocolVersion=1, _meta={"skink": {"key": key}})

    def read(self):
        for line in self.lines:
            self.seen.append(json.loads(line))
        self.over.set()

    def write(self, msg):
        with self.writing:
            print(json.dumps(msg), file=self.lines, flush=True)

    def load(self, task, **more):
        return self.ask("session/load", sessionId=self.sessions[task], **more)

    def types(self, what, task):
        """Types there. The window gets it, to send or not."""
        mine = self.prompt(what, task)
        return mine, until(lambda: next((m for m in self.window.seen if m.get("method") == "_skink/words" and
                                         m["id"] not in self.window.handled), None), "the window hears it")

    def leave(self):
        self.link.shutdown(socket.SHUT_RDWR)
        assert self.over.wait(LIMIT)


def sends(window, words, **meta):
    """The window puts them in its own next message."""
    window.handled.add(words["id"])
    p = words["params"]
    return window.begin("session/prompt", sessionId=p["sessionId"], prompt=p["prompt"],
                        _meta={"skinkWords": words["id"], **meta})


@contextmanager
def sharing(started=agent, *args, **options):
    with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder:
        path = Path(folder) / "run/agent"
        os.environ["SKINK_SHARE_SOCKET"] = str(path)
        try:
            with started(*args, **options) as (window, server):
                assert stat.S_IMODE(path.parent.stat().st_mode) == 0o700
                window.handled = set()
                window.ask("initialize", protocolVersion=1, _meta={"skink": {"severalTasks": True, "shareKey": KEY}})
                second = Second(window)
                yield window, second, server
            # The window has closed stdin, and that ends it for everyone.
            assert second.over.wait(LIMIT) and not path.exists()
        finally:
            del os.environ["SKINK_SHARE_SOCKET"]
        for client in (window, second):
            replies = [m["id"] for m in client.seen if "method" not in m]
            assert len(replies) == len(set(replies)) and set(replies) <= set(range(1, client.serial + 1)), replies
        private = [m for m in second.seen if m.get("method") not in
                   (None, "session/update", "_skink/task", "session/request_permission")]
        assert not private, private
        only_what_it_shows(second.seen, window.store)


def only_what_it_shows(seen, store):
    """Whatever a second client hears of a task: no page's text, no tool's
    name, arguments or result, and no place on this computer."""
    for m in seen:
        assert store not in json.dumps(m), m
        update = m.get("params", {}).get("update")
        if update:
            kind = update["sessionUpdate"]
            if kind in ("tool_call", "tool_call_update"):
                assert set(update) <= {"sessionUpdate", "toolCallId", "status", "_meta"}, m
                assert set(update.get("_meta", {"skink": 0})) == {"skink"}, m
                assert set((update.get("_meta") or {"skink": {}})["skink"]) <= {"step"}, m
            else:
                assert kind in ("user_message_chunk", "agent_message_chunk"), m
                assert set(update) == {"sessionUpdate", "content"} and set(update["content"]) == {"type", "text"}, m
        if m.get("method") == "_skink/task":
            task = m["params"]["task"]
            assert set(task) <= {"status", "stopReason", "waiting"} and task.get("waiting", True) is True, m


def asked(client, task):
    return [p["update"]["content"]["text"] for p in client.of(task, "session/update")
            if p["update"]["sessionUpdate"] == "user_message_chunk"]


def both_watch():
    """It joins in the middle, and then has everything once."""
    with sharing(agent, ["ann", "bob"]) as (window, second, server):
        a = window.prompt("steps", "ann")
        server.gate("ann-0").set()
        until(lambda: window.said("ann") == piece("ann", 0), "the first piece")
        assert not second.of("ann", "session/update")
        before = len(window.seen)
        second.load("ann")
        assert second.said("ann") == piece("ann", 0)
        assert second.statuses("ann") == ["running"]
        assert len(window.seen) == before, window.seen[before:]
        for n in (1, 2):
            server.gate(f"ann-{n}").set()
        window.ended(a)
        whole = "".join(piece("ann", n) for n in range(3))
        for client in (window, second):
            until(lambda: client.statuses("ann")[-1] == "idle", "the end")
            assert client.said("ann") == whole and asked(client, "ann") == ["steps task-ann"]
        window.ended(window.prompt("say", "bob"))
        assert not second.of("bob", "session/update") and not second.of("bob", "_skink/task")


def big_questions_wait_for_the_window():
    """A site's own tool doesn't say what it does, so the second client sees
    the question but can't settle it, with a yes or a no. The window can."""
    with sharing(agent, ["ann", "bob"]) as (window, second, server):
        for n, choice in enumerate(["allow", "deny"], 1):
            a = window.prompt("search", "ann")
            if n == 1:
                window.question("ann")
                second.load("ann")
            until(lambda: len({m["id"] for m in second.seen if m.get("method") == "session/request_permission"}) == n,
                  "the question")
            question = second.question("ann")
            assert question["params"]["_meta"]["skink"]["atTheComputer"] is True
            assert set(question["params"]["toolCall"]) == {"toolCallId"}, question
            assert window.question("ann")["id"] == question["id"]
            assert "_meta" not in window.question("ann")["params"]
            used = len(server.used)
            for tried in ("allow", "deny"):
                second.answer(question, tried)
            second.ask("session/list")
            assert window.listed()["ann"] == "waiting" and len(server.used) == used
            window.answer(question, choice)
            window.ended(a)
            for client in (window, second):
                until(lambda: client.statuses("ann")[-3:] == ["waiting", "running", "idle"], "it's settled")
            assert len(server.used) == 1
        # Nor one in a chat it hasn't opened.
        b = window.prompt("search", "bob")
        question = window.question("bob")
        second.answer(question)
        second.ask("session/list")
        assert window.listed()["bob"] == "waiting"
        window.answer(question, "deny")
        window.ended(b)
        assert len(server.used) == 1


def it_goes_on_with_a_task():
    """What's typed there goes to the window, which sends it with its own pages."""
    with sharing(agent, ["ann"]) as (window, second, server):
        window.ended(window.prompt("say", "ann"))
        pages = [{"name": "pages", "url": "http://127.0.0.1:1/mcp", "headers": []}]
        second.load("ann", mcpServers=pages)
        typed, words = second.types("search", "ann")
        assert words["params"] == {"sessionId": window.sessions["ann"],
                                   "prompt": [{"type": "text", "text": "search task-ann"}]}, words
        assert window.listed()["ann"] == "idle" and server.asked == ["ann"], "nothing starts by itself"
        a = sends(window, words)
        assert second.reply(typed)["result"] == {"_meta": {"skink": {"sent": True}}}
        window.answer(window.question("ann"))
        window.ended(a)
        assert server.used == [("ann", {"q": "for ann"})]
        for client in (window, second):
            until(lambda: client.statuses("ann")[-1] == "idle", "the end")
            assert asked(client, "ann") == ["say task-ann", "search task-ann"]
            assert "page-of-ann" in client.said("ann")
        # The task remembers which words came from there.
        logs = [json.loads(line) for file in Path(window.store).rglob("*.jsonl")
                for line in file.read_text(encoding="utf-8").splitlines()]
        turns = [e for e in logs if e.get("type") == "turn_start"]
        assert [e.get("elsewhere", False) for e in turns] == [False, True], turns
        # Stop works from there too, and closing it there closes nothing here.
        a = window.prompt("hold", "ann")
        until(lambda: second.statuses("ann")[-1] == "running", "it runs")
        second.stop("ann")
        window.ended(a, "cancelled")
        second.ask("session/close", sessionId=window.sessions["ann"])
        heard = len(second.seen)
        window.ended(window.prompt("say", "ann"))
        assert len(second.seen) == heard
        second.refused("session/prompt", sessionId=window.sessions["ann"], prompt=[{"type": "text", "text": "x"}])


def one_that_waits_is_stopped_there():
    """Sent from there while four others run, and stopped before its turn: its
    words are kept, and so is where they came from."""
    others = ["bob", "cat", "dan", "eve"]
    with sharing(agent, ["ann", *others]) as (window, second, server):
        window.ended(window.prompt("say", "ann"))
        second.load("ann")
        ids = [window.prompt("hold", task) for task in others]
        until(lambda: server.now == 4, "four at once")
        typed, words = second.types("hold", "ann")
        a = sends(window, words)
        assert "result" in second.reply(typed)
        until(lambda: second.statuses("ann")[-1] == "queued", "it waits")
        second.stop("ann")
        window.ended(a, "cancelled")
        assert server.asked.count("ann") == 1 and window.listed()["ann"] == "cancelled"
        for task, one in zip(others, ids):
            server.gate(task).set()
            window.ended(one)
        turns = [e for file in Path(window.store).rglob("*.jsonl")
                 for e in map(json.loads, file.read_text(encoding="utf-8").splitlines())
                 if e.get("type") == "turn_start" and "task-ann" in json.dumps(e)]
        assert [e.get("elsewhere", False) for e in turns] == [False, True], turns


def the_window_decides_what_is_sent():
    with sharing(agent, ["ann", "bob"]) as (window, second, server):
        window.new("ann"), window.new("bob")
        second.load("ann")
        typed, words = second.types("say", "ann")
        window.handled.add(words["id"])
        # Not other words than were typed, in another task, or for words nobody typed.
        sid, text = window.sessions["ann"], words["params"]["prompt"]
        for session, prompt, which in ((sid, [{"type": "text", "text": "say it task-ann"}], words["id"]),
                                       (window.sessions["bob"], text, words["id"]), (sid, text, "words-9"),
                                       (sid, text, 1)):
            window.refused("session/prompt", sessionId=session, prompt=prompt, _meta={"skinkWords": which})
        # It can't answer for the window.
        second.write({"jsonrpc": "2.0", "id": words["id"], "error": {"code": 1, "message": "x"}})
        second.ask("session/list")
        assert not [m for m in second.seen if m.get("id") == typed]
        window.write({"jsonrpc": "2.0", "id": words["id"], "error": {"code": -32603, "message": "Not sent. Sign in."}})
        assert second.reply(typed)["error"]["data"] == {"reason": "not_sent", "message": "Not sent. Sign in."}
        # Once only.
        window.refused("session/prompt", sessionId=sid, prompt=text, _meta={"skinkWords": words["id"]})
        assert server.asked == [] and second.statuses("ann")[-1:] != ["running"]
        # It can't fill the agent with what the window hasn't sent.
        many = [second.prompt("say", "ann") for _ in range(17)]
        assert "error" in second.reply(many[-1])


def only_with_the_key():
    """Any program of this user can open the socket. It gets nothing without
    the key, which only the window's own door has."""
    with sharing(agent, ["ann"]) as (window, second, server):
        window.new("ann")
        sid = window.sessions["ann"]
        for key in (None, "", "wrong", KEY[:-1], 7, {}):
            other = Second(window, None)
            if key is not None:
                other.refused("initialize", protocolVersion=1, _meta={"skink": {"key": key}})
            for method, params in (("initialize", {}), ("session/list", {}), ("skink/items", {}),
                                   ("session/load", {"sessionId": sid, "cwd": window.store}),
                                   ("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "x"}]})):
                other.refused(method, **params)
            other.stop("ann")
            assert not [m for m in other.seen if "method" in m], other.seen
            other.leave()
        # Whatever it sends, everyone else goes on.
        for bad in ("x", "[]", "{}", '{"id": 1}', '{"id": 1, "method": 7}', *(
                    json.dumps({"id": 1, "method": "initialize", "params": params})
                    for params in ([], ["a"], "x", None, {"_meta": []}, {"_meta": {"skink": []}}, {"_meta": {"skink": "x"}}))):
            other = Second(window, None)
            print(bad, file=other.lines, flush=True)
            other.refused("session/list")
            other.leave()
        assert not [m for m in window.seen if m.get("method") == "_skink/words"]
        # Nor can someone who has it choose another.
        second.ask("initialize", protocolVersion=1, _meta={"skink": {"shareKey": "x" * 40}})
        third = Second(window, None)
        third.refused("initialize", protocolVersion=1, _meta={"skink": {"key": "x" * 40}})


def it_leaves():
    """Its task goes on, and it can come back."""
    with sharing(agent, ["ann"]) as (window, second, server):
        window.new("ann")
        second.load("ann")
        _, words = second.types("hold", "ann")
        second.leave()
        sends(window, words)
        window.reaches("ann", "running")
        again = Second(window)
        again.load("ann")
        server.gate("ann").set()
        for client in (window, again):
            client.reaches("ann", "idle")
            assert client.said("ann") == "".join(piece("ann", n) for n in range(3))


def what_it_may_not_do():
    with sharing(agent, ["ann", "bob"]) as (window, second, server):
        window.ended(window.prompt("say", "ann"))
        item = window.ask("skink/items", action="add", text="ann")["item"]["identifier"]
        assert [i["identifier"] for i in second.ask("skink/items", archived=False)["items"]] == [item]
        sid = window.sessions["ann"]
        words = [{"type": "text", "text": "say task-ann"}]
        # It's told no more than a list shows, and can name no folder.
        window.ask("skink/items", action="update", id=item, sessionId=sid)
        (row,) = second.ask("skink/items")["items"]
        assert set(row) == {"identifier", "state", "text", "sessionId", "status"}, row
        for one in second.ask("session/list")["sessions"]:
            assert set(one) <= {"sessionId", "title", "updatedAt", "_meta"} and set(one["_meta"]) == {"status"}, one
        assert second.load("ann", cwd="/somewhere/else") == {}
        for method, params in (
            ("skink/items", {"action": "remove", "id": item}),
            ("skink/items", {"action": "add", "text": "x"}),
            ("skink/preferences", {}), ("skink/permissions", {}), ("skink/drafts", {}),
            ("_skink/memory", {"action": "connect"}),
            ("_skink/prompt", {"sessionId": sid, "prompt": words, "route": "local"}),
            ("session/new", {"cwd": window.store, "mcpServers": []}),
            ("session/delete", {"sessionId": sid}),
            ("_goose/unstable/session/rename", {"sessionId": sid, "title": "x"}),
            ("_goose/unstable/session/extensions/add", {"sessionId": sid, "extension": {}}),
            ("session/prompt", {"sessionId": sid, "prompt": [{"type": "resource", "resource": {}}]}),
        ):
            second.refused(method, **params)
        with second.writing:
            print("nonsense\n[]\n7\nnull", file=second.lines, flush=True)
        # It can't take several tasks at once from the window.
        second.ask("initialize", protocolVersion=1, _meta={"skink": {"key": KEY}})
        a, b = window.prompt("hold", "ann"), window.prompt("hold", "bob")
        until(lambda: server.now == 2, "both at once")
        for task in ("ann", "bob"):
            server.gate(task).set()
        window.ended(a), window.ended(b)
        assert window.ask("skink/items", archived=False)["items"]


def memories_are_the_windows():
    """Only the window hears that memories are used, and only it can say that
    they're kept off its pages."""
    with sharing(remembering) as (window, second, server):
        window.ended(window.prompt("say", "ann", skinkTyped=True))
        window.new("bob")
        second.load("bob")
        window.silent.add(window.sessions["bob"])
        b = sends(window, second.types("say", "bob")[1], skinkTyped=True)
        guard = until(lambda: next((m for m in window.seen if m.get("method") == "_skink/recalled"
                                    and m["params"]["sessionId"] == window.sessions["bob"]), None), "bob's memories")
        second.answer(guard)
        second.ask("session/list")
        assert "bob" not in server.asked
        window.answer(guard)
        window.ended(b)
        assert "bob" in server.asked


run([
    ("both watch", both_watch),
    ("big questions wait for the window", big_questions_wait_for_the_window),
    ("it goes on with a task", it_goes_on_with_a_task),
    ("one that waits is stopped there", one_that_waits_is_stopped_there),
    ("the window decides what is sent", the_window_decides_what_is_sent),
    ("only with the key", only_with_the_key),
    ("it leaves", it_leaves),
    ("what it may not do", what_it_may_not_do),
    ("memories are the window's", memories_are_the_windows),
])
