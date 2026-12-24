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


class Second(Agent):
    def __init__(self, window):
        self.store, self.sessions = window.store, window.sessions
        self.link = socket.socket(socket.AF_UNIX)
        self.link.connect(os.environ["SKINK_SHARE_SOCKET"])
        self.lines = self.link.makefile("rw", encoding="utf-8")
        self.serial, self.writing, self.silent = 0, threading.Lock(), set()
        self.seen, self.over = [], threading.Event()
        threading.Thread(target=self.read, daemon=True).start()
        self.ask("initialize", protocolVersion=1)

    def read(self):
        for line in self.lines:
            self.seen.append(json.loads(line))
        self.over.set()

    def write(self, msg):
        with self.writing:
            print(json.dumps(msg), file=self.lines, flush=True)

    def load(self, task, **more):
        return self.ask("session/load", sessionId=self.sessions[task], cwd=self.store, **more)

    def leave(self):
        self.link.shutdown(socket.SHUT_RDWR)
        assert self.over.wait(LIMIT)


@contextmanager
def sharing(started=agent, *args, **options):
    with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder:
        path = Path(folder) / "run/agent"
        os.environ["SKINK_SHARE_SOCKET"] = str(path)
        try:
            with started(*args, **options) as (window, server):
                assert stat.S_IMODE(path.parent.stat().st_mode) == 0o700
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
    """What it says is done with the window's pages, whichever loaded last."""
    with sharing(agent, ["ann"]) as (window, second, server):
        window.ended(window.prompt("say", "ann"))
        pages = [{"name": "pages", "url": "http://127.0.0.1:1/mcp", "headers": []}]
        second.load("ann", mcpServers=pages)
        a = second.prompt("search", "ann")
        window.answer(window.question("ann"))
        second.ended(a)
        assert server.used == [("ann", {"q": "for ann"})]
        for client in (window, second):
            until(lambda: client.statuses("ann")[-1] == "idle", "the end")
            assert asked(client, "ann") == ["say task-ann", "search task-ann"]
            assert "page-of-ann" in client.said("ann")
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


def it_leaves():
    """Its task goes on, and it can come back."""
    with sharing(agent, ["ann"]) as (window, second, server):
        window.new("ann")
        second.load("ann")
        second.prompt("hold", "ann")
        window.reaches("ann", "running")
        second.leave()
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
        second.load("ann")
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
        second.ask("initialize", protocolVersion=1)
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
        b = second.prompt("say", "bob", skinkTyped=True)
        guard = until(lambda: next((m for m in window.seen if m.get("method") == "_skink/recalled"
                                    and m["params"]["sessionId"] == window.sessions["bob"]), None), "bob's memories")
        second.answer(guard)
        second.ask("session/list")
        assert "bob" not in server.asked
        window.answer(guard)
        second.ended(b)
        assert "bob" in server.asked


run([
    ("both watch", both_watch),
    ("big questions wait for the window", big_questions_wait_for_the_window),
    ("it goes on with a task", it_goes_on_with_a_task),
    ("it leaves", it_leaves),
    ("what it may not do", what_it_may_not_do),
    ("memories are the window's", memories_are_the_windows),
])
