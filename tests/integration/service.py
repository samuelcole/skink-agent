"""The agent by itself: nobody is on stdin, windows come and go on the socket,
and tasks go on without one."""
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import types
from contextlib import contextmanager
from pathlib import Path

from memory_runtime import make_runtime
from together import LIMIT, SERVICE, Server, online, piece, run, scripted, until

# Its helpers, without its own checks.
sharing = types.ModuleType("sharing")
source = Path(__file__).with_name("sharing.py").read_text(encoding="utf-8")
exec(source[:source.index("\nrun([")], sharing.__dict__)
Second, KEY = sharing.Second, sharing.KEY
LOOK = 0.2


class Service:
    """Started and left alone. sessions is shared by every window it gets."""

    def __init__(self, folder, server, binary=online, more=None):
        self.folder, self.server, self.store, self.sessions = Path(folder), server, str(Path(folder) / "store"), {}
        self.path = self.folder / "run/agent"
        os.environ["SKINK_SHARE_SOCKET"] = str(self.path)
        env = {**os.environ, "SKINK_SERVICE": "1", "SKINK_TEST_APP_LOOK_MS": str(int(LOOK * 1000)), **(more or {})}
        source = ["local"] if binary != online else ["--gateway"]
        self.proc = subprocess.Popen([binary, "gecko", *source, self.store], env=env, stdin=-1, stdout=-1, text=True)
        if source == ["--gateway"]:
            print(json.dumps({"api": server.base + "/v1", "model": "stand-in", "key": "test-only"}), file=self.proc.stdin, flush=True)
        self.proc.stdin.close()
        assert self.proc.stdout.readline() == "skink-agent 0.2.0\n"

    def key(self):
        file = Path(str(self.path) + ".window")
        assert file.stat().st_mode & 0o777 == 0o600
        return file.read_text()

    def window(self):
        return Window(self)

    def ends(self, seconds=LIMIT):
        assert self.proc.wait(seconds) == 0, self.proc.returncode
        assert self.proc.stdout.read() == "", "it said something with nobody there"
        assert not self.path.exists()


class Window(Second):
    def __init__(self, service, key=None):
        super().__init__(service, key=None)
        self.server, self.handled = service.server, set()
        self.first = self.begin("initialize", protocolVersion=1, _meta={"skink": {
            "windowKey": key or service.key(), "severalTasks": True, "shareKey": KEY}})

    def read(self):
        for line in self.lines:
            msg = json.loads(line)
            if msg.get("method") == "_skink/recalled":
                self.answer(msg)
            self.seen.append(msg)
        self.over.set()

    def ready(self):
        assert "result" in self.reply(self.first), self.seen
        return self

    # Its pages are its own, and go with it.
    def load(self, task):
        return self.ask("session/load", sessionId=self.sessions[task], cwd=self.store)


@contextmanager
def service(tasks=("ann", "bob"), prepare=False, **options):
    with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder:
        server = Server()
        server.tasks = list(tasks)
        if prepare:  # memory is on
            memory = Path(folder) / "store/memory"
            memory.mkdir(parents=True)
            (memory / "slow").write_text("")
            (memory.parent / "memory-enabled").write_bytes(b"1\n")
        it = None
        try:
            it = Service(folder, server, **options)
            yield it, server
            if it.proc.poll() is None:
                it.proc.terminate()
                it.ends()
        finally:
            for gate in list(server.gates.values()):
                gate.set()
            if it and it.proc.poll() is None:
                it.proc.kill()
                it.proc.wait()
            server.shutdown()
            os.environ.pop("SKINK_SHARE_SOCKET", None)
        assert not server.problems, server.problems


def one_window_at_a_time():
    with service() as (it, server):
        # With the wrong secret, or the guests' own, it's nobody at all.
        for key in ("x" * 64, KEY):
            other = Window(it, key=key)
            assert "error" in other.reply(other.first)
            other.refused("session/list")
        window = it.window().ready()
        guest = Second(it)
        guest.refused("session/new", cwd=it.store, mcpServers=[])
        late = it.window()
        assert late.reply(late.first)["error"]["data"] == {"reason": "window_open"}
        late.refused("session/list")
        # A guest can't become the window either, while there is one.
        assert "error" in guest.reply(guest.begin("initialize", protocolVersion=1, _meta={"skink": {"windowKey": it.key()}}))
        window.ended(window.prompt("say", "ann"))
        window.leave()
        # The next one brings a secret of its own for its guests.
        later = it.window().ready()
        later.ask("initialize", protocolVersion=1, _meta={"skink": {"windowKey": it.key(), "severalTasks": True, "shareKey": "y" * 32}})
        Second(later, key="y" * 32)
        old = Second(later, key=None)
        old.refused("initialize", protocolVersion=1, _meta={"skink": {"key": KEY}})


def a_task_outlives_its_window():
    with service() as (it, server):
        window = it.window().ready()
        window.prompt("steps", "ann")
        server.gate("ann-0").set()
        until(lambda: window.said("ann") == piece("ann", 0), "the first piece")
        window.leave()
        for n in (1, 2):
            server.gate(f"ann-{n}").set()
        later = it.window().ready()
        until(lambda: later.listed()["ann"] == "idle", "it to end by itself")
        # What came while it got here is said again by loading it, as always.
        live = later.said("ann")
        later.load("ann")
        whole = "".join(piece("ann", n) for n in range(3))
        assert whole.endswith(live) and later.said("ann") == live + whole, (live, later.said("ann"))
        # What the first one asked is answered to nobody: both count from 1.
        replies = [m["id"] for m in later.seen if "method" not in m]
        assert len(replies) == len(set(replies)), replies
        later.ended(later.prompt("say", "ann"))


def a_question_waits_for_the_next_window():
    with service() as (it, server):
        window = it.window().ready()
        window.prompt("search", "ann")
        question = window.question("ann")
        window.leave()
        later = it.window().ready()
        assert later.listed()["ann"] == "waiting"
        assert not server.used
        later.load("ann")
        assert later.question("ann") == question  # all it showed before
        later.answer(question)
        until(lambda: later.statuses("ann")[-1] == "idle", "the end")
        assert server.used == [("ann", {"q": "for ann"})], server.used
        # The old answer again does nothing more.
        later.answer(question)
        later.ended(later.prompt("say", "ann"))
        assert len(server.used) == 1


def words_need_a_window():
    with service() as (it, server):
        window = it.window().ready()
        window.ended(window.prompt("say", "ann"))
        guest = Second(window)
        guest.load("ann")
        waiting, _ = guest.types("say", "ann")
        asked = len(server.asked)
        window.leave()
        for mine in (waiting, guest.prompt("say", "ann")):
            assert guest.reply(mine)["error"]["data"] == {"reason": "not_sent", "closed": True}
        assert len(server.asked) == asked
        # It can still look, and stop things.
        assert guest.listed()["ann"] == "idle"
        guest.over.clear()


def told_to_end():
    with service(binary=scripted) as (it, server):
        it.window().ready()
        it.proc.send_signal(signal.SIGTERM)
        it.ends()


def what_waits_is_saved_first():
    with tempfile.TemporaryDirectory(prefix="skink-") as folder:
        folder = Path(folder)
        # It starts once it's let go.
        held = "    time.sleep(float((folder / \"slow\").read_text()))\n"
        assert held in SERVICE
        make_runtime(folder / "runtime", SERVICE.replace(held, "    while not (folder / \"go\").exists():\n        time.sleep(0.02)\n"))
        env = {"SKINK_MEMORY_RUNTIME": str(folder / "runtime"), "SKINK_ONLINE_MEMORY": "1", "SKINK_TEST_THINKING": str(folder / "thinking")}

        with service(more=env, prepare=True) as (it, server):
            window = it.window().ready()
            for task in ("ann", "bob"):
                window.ended(window.prompt("say", task, skinkTyped=True))
            log = Path(it.store) / "memory/log"
            saved = lambda: [e[2] for e in map(json.loads, log.read_text().splitlines()) if e[1] == "saved"] if log.exists() else []
            assert saved() == [], "nothing was waiting"
            it.proc.terminate()
            time.sleep(1)
            assert it.proc.poll() is None, "it ended with saves waiting"
            (Path(it.store) / "memory/go").touch()
            it.ends(30)
            assert saved() == ["say task-ann", "say task-bob"], saved()


def its_app_is_deleted():
    quiet = lambda it: (time.sleep(LOOK * 5), it.proc.poll())[1] is None
    with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as apps:
        app, other = Path(apps) / "Skink.app", Path(apps) / "My lizard.app"
        app.mkdir()
        program = app / "agent"
        shutil.copy2(scripted, program)
        with service(binary=str(program)) as (it, server):
            assert quiet(it)
            app.rename(other)
            assert quiet(it), "it was only renamed"
            other.rename(app)
            fresh = app / "new"
            shutil.copy2(scripted, fresh)
            fresh.replace(program)
            assert quiet(it), "it was only updated"
        with service(binary=str(program)) as (it, server):
            window = it.window().ready()
            if sys.platform == "darwin":
                trash = Path(apps) / ".Trash"
                trash.mkdir()
                app.rename(trash / app.name)
            else:
                shutil.rmtree(app)
            assert quiet(it), "somebody still uses it"
            window.leave()
            it.ends()


run([
    ("one window at a time", one_window_at_a_time),
    ("a task outlives its window", a_task_outlives_its_window),
    ("a question waits for the next window", a_question_waits_for_the_next_window),
    ("words need a window", words_need_a_window),
    ("told to end", told_to_end),
    ("what waits is saved first", what_waits_is_saved_first),
    ("its app is deleted", its_app_is_deleted),
])
