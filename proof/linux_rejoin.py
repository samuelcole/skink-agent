#!/usr/bin/env python3
"""Second disposable proof: the agent keeps working after its client leaves, and a client can come back.

    linux_rejoin.py AGENT MEMORY_RUNTIME

The agent is not changed. A small keeper process starts it once and holds its
pipes. Clients reach it through a private Unix socket in a throwaway folder,
and come and go. Nothing listens on a network and nothing is installed.

The keeper does three things a real service would have to do, and no more:
keep the agent's pipes open, let one client at a time talk through them, and
throw away replies meant for a client that has left. It keeps no tasks, makes
no decisions and answers nothing on a person's behalf.

    --keeper SOCKET LOG MODE SOURCE STORE   the keeper itself
    --attach                                stdin and stdout joined to the keeper, for the unchanged terminal client
"""
import contextlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from http.server import ThreadingHTTPServer

import linux_standalone as base
from linux_standalone import ASK, DONE, FACT, HELD, KNOW, SHOP, UNKNOWN, dump, events, eventually, has, obs

HERE = Path(__file__).resolve()


class Keeper:
    def __init__(self, path, log, mode, source, store):
        self.log = open(log, "a", encoding="utf-8")
        self.began = time.monotonic()
        self.lock, self.writing = threading.Lock(), threading.Lock()
        self.client, self.visit, self.count, self.owners = None, 0, 0, {}
        self.agent = subprocess.Popen([os.environ["KEEPER_AGENT"], mode, source, store],
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        if conf := os.environ.get("KEEPER_CONF"):  # the launcher's one private line
            self.agent.stdin.write(conf.encode() + b"\n")
            self.agent.stdin.flush()
        if mode == "gecko":
            self.agent.stdout.readline()
        self.note("started", pid=self.agent.pid)
        threading.Thread(target=self.from_agent, daemon=True).start()
        signal.signal(signal.SIGTERM, lambda *_: self.agent.stdin.close())
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(path)
        os.chmod(path, 0o600)
        server.listen(1)
        while True:
            conn, _ = server.accept()
            with self.lock:
                if self.client is not None:
                    conn.sendall(b'{"keeper":"busy"}\n')
                    conn.close()
                    self.note("refused")
                    continue
                self.visit += 1
                self.client = conn
                threading.Thread(target=self.from_client, args=(conn, self.visit), daemon=True).start()
            self.note("attached", client=self.visit)

    def note(self, event, **more):
        self.log.write(dump(dict(more, event=event, at=round(time.monotonic() - self.began, 2))) + "\n")
        self.log.flush()

    def from_agent(self):
        for raw in self.agent.stdout:
            msg = json.loads(raw)
            with self.lock:
                if "id" in msg and "method" not in msg:  # a reply to some client's request
                    visit, original = self.owners.pop(msg["id"], (None, None))
                    if visit != self.visit or self.client is None:
                        self.note("reply-dropped")
                        continue
                    msg["id"] = original
                if self.client is not None:
                    try:
                        self.client.sendall(dump(msg).encode() + b"\n")
                        continue
                    except OSError:
                        pass
                # Nobody is there. Updates are in the task's own log. A question is simply not heard.
                if "id" in msg:
                    self.note("unheard", method=msg.get("method"),
                              title=((msg.get("params") or {}).get("toolCall") or {}).get("title"))
        self.note("agent-ended", code=self.agent.wait())
        os._exit(0)

    def from_client(self, conn, visit):
        try:
            for raw in conn.makefile("rb"):
                msg = json.loads(raw)
                if "id" in msg and "method" in msg:  # ids are each client's own, so give the agent one of ours
                    with self.lock:
                        self.count += 1
                        self.owners[f"k{self.count}"] = (visit, msg["id"])
                        msg["id"] = f"k{self.count}"
                with self.writing:
                    self.agent.stdin.write(dump(msg).encode() + b"\n")
                    self.agent.stdin.flush()
        except (OSError, ValueError):
            pass
        with self.lock:
            if self.visit == visit:
                self.client = None
        with contextlib.suppress(OSError):
            conn.close()
        self.note("detached", client=visit)


def attach():
    link = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    link.connect(os.environ["SKINK_PROOF_SOCKET"])

    def up():
        while chunk := os.read(0, 65536):
            link.sendall(chunk)
        os._exit(0)  # the client closed its end, or died

    threading.Thread(target=up, daemon=True).start()
    while chunk := link.recv(65536):
        os.write(1, chunk)
    os._exit(0)


class Client:
    """A client on the keeper's socket. Says yes only to the requests named in `allow`."""

    def __init__(self, path, allow=(), gecko=False):
        self.link = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.link.connect(str(path))
        self.buffer, self.seq, self.allow, self.gecko = b"", 0, set(allow), gecko
        self.asked, self.said, self.shown, self.steps, self.tasks, self.replies = [], [], [], [], [], {}
        self.hello = self.call("initialize", protocolVersion=1)

    def send(self, method, **params):
        self.seq += 1
        self.link.sendall((dump(dict(jsonrpc="2.0", id=self.seq, method=method, params=params)) + "\n").encode())
        return self.seq

    def until(self, done, seconds):
        """Reads what arrives, answering the agent's questions, until `done()` or time runs out."""
        end = time.monotonic() + seconds
        while not done():
            while b"\n" not in self.buffer:
                if done():  # it may come true without anything arriving here
                    return True
                if time.monotonic() >= end:
                    return False
                if not select.select([self.link], [], [], 0.1)[0]:
                    continue
                chunk = self.link.recv(65536)
                if not chunk:
                    raise EOFError("the keeper hung up")
                self.buffer += chunk
            raw, self.buffer = self.buffer.split(b"\n", 1)
            msg = json.loads(raw)
            if "method" in msg and "id" in msg:
                title = ((msg.get("params") or {}).get("toolCall") or {}).get("title", "")
                self.asked.append(msg["method"] + (f"({title})" if title else ""))
                outcome = ({"outcome": "selected", "optionId": "allow"} if msg["method"] in self.allow
                           else {"outcome": "cancelled"})
                self.link.sendall((dump(dict(jsonrpc="2.0", id=msg["id"], result={"outcome": outcome})) + "\n").encode())
            elif msg.get("method") == "session/update":
                update = msg["params"]["update"]
                content = update.get("content")  # a tool step carries a list here
                text = content.get("text", "") if isinstance(content, dict) else ""
                (self.said if update.get("sessionUpdate") == "agent_message_chunk" else self.shown).append(text)
                if step := (update.get("_meta") or {}).get("skink", {}).get("step"):
                    self.steps.append(step)
            elif msg.get("method") == "_skink/task":
                self.tasks.append(msg["params"]["task"].get("status"))
            elif "id" in msg:
                self.replies[msg["id"]] = msg
        return True

    def call(self, method, seconds=60, **params):
        wanted = self.send(method, **params)
        assert self.until(lambda: wanted in self.replies, seconds), f"no reply to {method} in {seconds}s"
        return self.replies[wanted]

    def result(self, method, seconds=60, **params):
        msg = self.call(method, seconds, **params)
        assert "result" in msg, (method, msg)
        return msg["result"]

    def new(self, store, text, pages=()):
        item = self.result("skink/items", action="add", text=text)["item"]
        sid = self.result("session/new", cwd=str(store), mcpServers=list(pages))["sessionId"]
        self.result("skink/items", action="update", id=item["identifier"], sessionId=sid)
        return sid

    def type(self, sid, text):
        """Sends what the person typed and doesn't wait."""
        return self.send("session/prompt", sessionId=sid, prompt=[dict(type="text", text=text)],
                         **({"_meta": {"skinkTyped": True}} if self.gecko else {}))

    def ask(self, sid, text, seconds=60):
        wanted = self.type(sid, text)
        assert self.until(lambda: wanted in self.replies, seconds), "no end to the turn"
        return self.replies[wanted].get("result", self.replies[wanted].get("error")), "".join(self.said)

    def leave(self):
        with contextlib.suppress(OSError):
            self.link.shutdown(socket.SHUT_RDWR)
        self.link.close()


class Kept:
    def __init__(self, sock, log, proc):
        self.sock, self.log, self.proc = sock, log, proc

    def notes(self, event=None):
        try:
            rows = [json.loads(row) for row in Path(self.log).read_text().splitlines()]
        except FileNotFoundError:
            rows = []
        return [r for r in rows if event in (None, r["event"])]

    @property
    def pid(self):
        return self.notes("started")[0]["pid"]

    def gone(self, visit):
        return eventually(lambda: any(n["client"] == visit for n in self.notes("detached")), 10)


class Rejoin(base.Proof):
    def __init__(self, *args):
        super().__init__(*args)
        self.attach = self.root / "skink-agent-attached"
        self.attach.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{HERE}" --attach\n')
        self.attach.chmod(0o700)

    def running(self, pid):
        try:
            state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[-1].split()[0]
            return state != "Z" and Path(f"/proc/{pid}/exe").resolve() == self.binary
        except (FileNotFoundError, PermissionError):
            return False

    @contextlib.contextmanager
    def keeper(self, name, mode, source, **env):
        store = self.root / name
        store.mkdir()
        sock, log, err = (self.root / f"{name}.{kind}" for kind in ("sock", "keeper", "stderr"))
        conf = {"KEEPER_CONF": dump(self.conf)} if source == "--gateway" else {}
        with err.open("ab") as errors:
            proc = subprocess.Popen([sys.executable, "-u", str(HERE), "--keeper", sock, log, mode, source, store],
                                    env=dict(self.env, KEEPER_AGENT=str(self.binary), **conf, **env), stderr=errors)
        kept = Kept(sock, log, proc)
        try:
            assert eventually(sock.exists, 60), "the keeper never opened its socket"
            yield kept, store
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=40)
            except subprocess.TimeoutExpired:
                proc.kill()
            ended = kept.notes("agent-ended")
            tail = err.read_text(errors="replace")[-600:].strip()
            print(f"--- keeper for {name}: {[(n['event'], n.get('client', n.get('method', n.get('code')))) for n in kept.notes()]}"
                  + (f"\n{tail}\n--- end stderr" if tail else ""), flush=True)
            obs("K", f"{name}: one agent process for the whole phase, ended only when the keeper let go of it: "
                     f"{len(kept.notes('started')) == 1 and bool(ended)} (exit {ended[0]['code'] if ended else '?'})")

    def via(self, kept):
        return dict(SKINK_AGENT=str(self.attach), SKINK_PROOF_SOCKET=str(kept.sock))

    # ---- phases -------------------------------------------------------

    def terminal_leaves(self):
        """The unchanged terminal client, killed mid-answer, then started again later."""
        s = self.server
        with self.keeper("terminal-kept", "acp", "--codex") as (kept, store):
            s.inflight.clear()
            s.release.clear()
            term = subprocess.Popen(self.terminal, env=dict(self.env, SKINK_STORE=str(store), **self.via(kept)),
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            term.stdin.write(f"+\n{HELD}\n\n")
            term.stdin.flush()
            assert s.inflight.wait(20), "the held request never reached the AI"
            term.kill()
            term.wait(timeout=5)
            left = kept.gone(1)
            obs("R1", f"unchanged terminal client killed while the AI was still answering: the keeper saw it leave "
                      f"{bool(left)}; the agent is still running {self.running(kept.pid)}")
            s.release.set()
            (log,) = eventually(lambda: list((store / "tasks").glob("*.jsonl")), 10)
            sid = log.stem
            done = eventually(lambda: has(store, sid, "turn_end"), 20)
            ends = [e.get("stopReason") for e in events(store, sid) if e.get("type") == "turn_end"]
            obs("R1", f"with nobody attached the AI then answered: the task finished and was saved {bool(done)} ({ends})")
            back = self.cli(store, "1\n\n", **self.via(kept))
            obs("R1", f"the terminal client started again and reached the same running agent {self.running(kept.pid)}: "
                      f"task listed {HELD in back.stdout}; result shown {DONE in back.stdout}; "
                      f"'Cancelled' shown {'Cancelled' in back.stdout}")
            more = self.cli(store, "+\nPlan a dry picnic.\n\n", **self.via(kept))
            obs("R1", f"a third visit gave the same agent a new task and got its answer: "
                      f"{'SCRIPTED: Pack a waterproof blanket.' in more.stdout}; visits the keeper counted: "
                      f"{len(kept.notes('attached'))}")
        alone = self.cli(store, "\n")
        obs("R1", f"after the keeper stopped, a plain terminal run with its own agent lists both tasks: "
                  f"{HELD in alone.stdout and 'Plan a dry picnic.' in alone.stdout}")

    def back_while_working(self):
        """Come back before the answer exists, and watch it arrive."""
        s = self.server
        with self.keeper("back-early", "acp", "--gateway") as (kept, store):
            s.inflight.clear()
            s.release.clear()
            since = len(s.requests)
            first = Client(kept.sock)
            sid = first.new(store, HELD)
            first.type(sid, HELD)
            assert first.until(s.inflight.is_set, 20), "the held request never reached the AI"
            first.leave()
            kept.gone(1)
            print(f"    after the first client left: log {[(e['type'], e.get('stopReason')) for e in events(store, sid)]}; "
                  f"keeper {[(n['event'], n['at']) for n in kept.notes()]}", flush=True)
            self.digest(since)
            second = Client(kept.sock)
            listed = [(t.get("_meta") or {}).get("status") for t in second.result("session/list")["sessions"]
                      if t["sessionId"] == sid]
            other = second.call("session/new", cwd=str(store), mcpServers=[])
            loaded = second.call("session/load", sessionId=sid, cwd=str(store), mcpServers=[])
            second.until(lambda: False, 1)
            before = ("".join(second.shown), "".join(second.said), list(second.tasks))
            s.release.set()
            arrived = second.until(lambda: DONE in "".join(second.said), 20)
            second.until(lambda: second.tasks[-1:] not in ([], ["running"]), 5)
            second.leave()
            print(f"    before the release: shown {before[0]!r} said {before[1]!r} tasks {before[2]}; load {loaded}; "
                  f"new {other}; after: said {''.join(second.said)!r} tasks {second.tasks}; "
                  f"log {[(e['type'], e.get('stopReason')) for e in events(store, sid)]}", flush=True)
            self.digest(since)
            obs("R2", f"a second client attached while the first one's task was still running: initialize answered "
                      f"{'result' in second.hello}; the task list says {listed}; opening the task "
                      f"{'worked' if 'result' in loaded else loaded.get('error')} and replayed the question "
                      f"{HELD in before[0]} with no answer yet {before[1] == ''}, status {before[2]}")
            obs("R2", f"starting another task meanwhile: {'allowed' if 'result' in other else 'refused'} "
                      f"(one task at a time unless a client asks for several)")
            obs("R2", f"when the AI answered, the new client saw it arrive live {bool(arrived)}; statuses it was sent "
                      f"after that: {second.tasks[len(before[2]):]}")

    def memory_and_questions(self):
        """Gecko's protocol through the keeper: saving, recall and a question, each with nobody attached."""
        s = self.server
        yes = {"_skink/recalled"}
        with self.keeper("questions", "gecko", "--gateway", SKINK_ONLINE_MEMORY="1") as (kept, store):
            one = Client(kept.sock, yes, gecko=True)
            one.result("_skink/memory", action="enable")
            one.result("_skink/memory", 240, action="connect")
            told = one.new(store, FACT)
            one.type(told, FACT)
            one.leave()  # straight away: nobody hears the answer or waits for memory
            kept.gone(1)
            saved = eventually(lambda: has(store, told, "memory_done"), 90)
            two = Client(kept.sock, yes, gecko=True)
            _, answer = two.ask(two.new(store, ASK), ASK)
            obs("R3", f"a fact typed just before leaving: memory finished with it while nobody was attached "
                      f"{bool(saved)}; a later client's separate task answered {answer!r}")

            since = len(s.requests)
            asks = two.new(store, ASK)
            two.type(asks, ASK)
            two.leave()  # before the agent can ask its client about the recall
            kept.gone(2)
            ended = eventually(lambda: has(store, asks, "turn_end"), 30)
            unheard = [n["method"] for n in kept.notes("unheard")]
            sent = self.digest(since)
            obs("R3", f"a question typed just before leaving, which needs a memory: the agent asked its client "
                      f"{unheard} and nobody heard; the turn ended {bool(ended)}; the fact reached the AI "
                      f"{any(r['fact'] and not r['judging'] for r in sent)}; the saved answer is "
                      f"{[e.get('text') for e in events(store, asks) if e.get('type') == 'text']}")

            for comes_back in (True, False):
                s.hold.set()
                s.inflight.clear()
                s.release.clear()
                searched, heard = len(s.searches), len(kept.notes("unheard"))
                asker = Client(kept.sock, yes, gecko=True)
                shop = asker.new(store, SHOP, self.pages)
                asker.type(shop, SHOP)
                mark = len(s.requests)
                if not asker.until(s.inflight.is_set, 30):
                    self.digest(mark)
                    raise AssertionError(f"the held request never reached the AI: asked {asker.asked} said {asker.said} "
                                         f"tasks {asker.tasks} replies {asker.replies} pages {s.pages[-6:]} "
                                         f"log {[(e['type'], e.get('stopReason')) for e in events(store, shop)]}")
                asker.leave()
                kept.gone(len(kept.notes("attached")))
                began = time.monotonic()
                s.release.set()  # the AI now wants to search, and the agent must ask the person first
                missed = eventually(lambda: [n for n in kept.notes("unheard")[heard:]
                                             if n["method"] == "session/request_permission"], 20)
                if comes_back:
                    time.sleep(8)
                    late = Client(kept.sock, {"session/request_permission"}, gecko=True)
                    opened = late.call("session/load", sessionId=shop, cwd=str(store), mcpServers=self.pages)
                    again = late.until(lambda: any(a.startswith("session/request_permission") for a in late.asked), 15)
                    finished = late.until(lambda: "SCRIPTED: after the search" in "".join(late.said), 30)
                    late.until(lambda: late.tasks[-1:] not in ([], ["running"], ["waiting"]), 5)
                    late.leave()
                    kept.gone(len(kept.notes("attached")))
                    obs("R4", f"the agent needed a yes (a web search in a task that used a memory) while nobody was "
                              f"attached: it asked {bool(missed)} ({missed[0]['title'] if missed else ''}) and nobody "
                              f"heard. A client came back 8 seconds later and opened the task "
                              f"({'ok' if 'result' in opened else opened.get('error')}): the same question was put "
                              f"again {bool(again)} {late.asked}; after its yes the search ran "
                              f"{s.searches[searched:]}, steps {late.steps}, and the answer arrived {bool(finished)}: "
                              f"{''.join(late.said)[:200]!r}")
                else:
                    ended = eventually(lambda: has(store, shop, "turn_end"), 130)
                    waited = time.monotonic() - began
                    kinds = [(e["type"], e.get("outcome", e.get("stopReason", e.get("status"))))
                             for e in events(store, shop) if "permission" in e["type"] or e["type"] == "turn_end"]
                    late = Client(kept.sock, gecko=True)
                    late.call("session/load", sessionId=shop, cwd=str(store), mcpServers=self.pages)
                    late.until(lambda: False, 1)
                    late.leave()
                    obs("R4", f"the same, and nobody came back: the agent asked {bool(missed)}; the turn ended "
                              f"{bool(ended)} after {waited:.0f}s; the task's log says {kinds}; no search was made "
                              f"{s.searches[searched:] == []}; a client that opens the task later is shown steps "
                              f"{late.steps} and {''.join(late.said)[:300]!r}")
            s.hold.clear()


def main():
    if sys.argv[1:2] == ["--keeper"]:
        return Keeper(*sys.argv[2:7])
    if sys.argv[1:2] == ["--attach"]:
        return attach()
    binary, runtime = (Path(p).resolve() for p in sys.argv[1:3])

    def late(*_):
        raise TimeoutError("phase ran out of time")

    signal.signal(signal.SIGALRM, late)
    with tempfile.TemporaryDirectory(prefix="skink-rejoin-", dir=Path.home()) as work, \
            ThreadingHTTPServer(("127.0.0.1", 0), base.Fixture) as server:
        server.inflight, server.release, server.hold = threading.Event(), threading.Event(), threading.Event()
        server.requests, server.searches, server.pages = [], [], []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        proof = Rejoin(binary, runtime, None, Path(work), server)
        for seconds, phase in ((30, proof.habitat), (180, proof.terminal_leaves), (150, proof.back_while_working),
                               (600, proof.memory_and_questions)):
            print(f"\n=== {phase.__name__}", flush=True)
            signal.alarm(seconds)
            try:
                phase()
            except BaseException:  # noqa: a phase that can't observe is reported, and the rest still run
                base.ERRORS.append(phase.__name__)
                traceback.print_exc()
                print(f"HARNESS-ERROR in {phase.__name__}", flush=True)
            finally:
                signal.alarm(0)
                server.release.set()
        server.shutdown()
    print("\n=== summary")
    for point, text in sorted(base.OBSERVED, key=lambda o: o[0]):
        print(f"[{point}] {text}")
    print(f"phases that could not observe: {base.ERRORS or 'none'}")
    sys.exit(1 if base.ERRORS else 0)


if __name__ == "__main__":
    main()
