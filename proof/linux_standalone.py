#!/usr/bin/env python3
"""Disposable Linux proof: skink-agent and skink-memory with no Skink Gecko.

    linux_standalone.py AGENT MEMORY_RUNTIME [MODEL.gguf]

Everything the agent talks to is a stand-in on 127.0.0.1 in this file: an
online AI (Chat Completions, and a Codex CLI shim), a search service, and a
"pages" endpoint that is deliberately not a browser. Each phase runs on its own
and prints what it saw as OBS lines; a phase that could not observe anything is
a HARNESS-ERROR, never a result. Scripted AI answers start with "SCRIPTED:" so
they can't be mistaken for the agent's own words.
"""
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.request import Request, urlopen

HERE = Path(__file__).resolve()
FACT = "My favorite picnic drink is tamarind soda."
ASK = "What is my favorite picnic drink?"
KNOW = "SCRIPTED: Your favorite picnic drink is tamarind soda."
UNKNOWN = "SCRIPTED: I don't know your favorite picnic drink."
WEB = "What exact closing time is printed on the Rivet Library's current hours page?"
NO_WEB = "SCRIPTED: I have no tool to look that up."
HELD = "Wait for the fixture, then give the picnic result."
DONE = "SCRIPTED: The picnic result is a red blanket."
SHOP = "Find a shop for my favorite picnic drink."
SEARCH, OPEN = "pages__web_search", "pages__webpane_open"
OBSERVED, ERRORS = [], []


def dump(value):
    return json.dumps(value, ensure_ascii=True)


def line(file, value):
    print(dump(value), file=file, flush=True)


def obs(point, text):
    OBSERVED.append((point, text))
    print(f"OBS [{point}] {text}", flush=True)


def codex_fixture():
    """Stands in for the Codex CLI: passes the agent's turn to the loopback AI."""
    assert sys.argv[2:4] == ["app-server", "--stdio"], sys.argv[1:]
    replies = {"account/read": {"account": {"type": "chatgpt"}},
               "config/read": {"config": {"mcp_servers": {}}},
               "model/list": {"data": [{"model": "test", "isDefault": True}]},
               "thread/start": {"thread": {"id": "thread"}},
               "turn/start": {"turn": {"id": "turn"}}}
    for raw in sys.stdin:
        req = json.loads(raw)
        if "id" not in req:
            continue
        method = req["method"]
        line(sys.stdout, {"id": req["id"], "result": replies.get(method, {})})
        if method != "turn/start":
            continue
        data = req["params"]["input"][0]["text"].encode()
        with urlopen(Request(os.environ["FIXTURE"] + "/codex", data=data), timeout=25) as r:
            answer = json.load(r)["answer"]
        ids = {"threadId": "thread", "turnId": "turn"}
        line(sys.stdout, {"method": "item/agentMessage/delta", "params":
             dict(ids, delta=dump({"action": "", "arguments": "", "text": answer}))})
        line(sys.stdout, {"method": "turn/completed", "params":
             dict(ids, turn={"id": "turn", "status": "completed"})})


def words(content):
    if isinstance(content, list):
        return " ".join(part.get("text", "") for part in content if isinstance(part, dict))
    return content or ""


def names(tools):
    return sorted(t.get("function", t).get("name", "?") for t in tools or [])


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, value, sse=False, status=200):
        self.send_response(status)
        self.send_header("Content-Type", "text/event-stream" if sse else "application/json")
        self.end_headers()
        try:
            self.wfile.write(value.encode())
        except (BrokenPipeError, ConnectionResetError):
            pass  # the agent hung up, as when its client went away

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        s = self.server
        if self.path == "/search":  # in place of the public search service
            s.searches.append(body["query"])
            return self.reply(dump({"results": [{"url": "https://rivet.example/hours",
                "title": "Library hours", "snippet": "Opening times are listed on the page."}]}))
        if self.path == "/mcp":  # what a client hands the agent as "pages". Not a browser.
            method = body.get("method", "")
            s.pages.append(method + (":" + body["params"].get("name", "") if method == "tools/call" else ""))
            if "id" not in body:
                return self.reply("", status=202)
            if method == "tools/list":
                result = {"tools": [{"name": "webpane_open", "description": "Open a web page",
                                     "inputSchema": {"type": "object", "properties": {"url": {"type": "string"}}}}]}
            elif method == "skink/page_used":
                result = {"used": False}
            else:
                result = {"isError": True, "content": [{"type": "text", "text": "No browser is connected."}]}
            return self.reply(dump({"jsonrpc": "2.0", "id": body["id"], "result": result}))
        assert self.path in ("/codex", "/v1/chat/completions"), self.path
        messages = body["messages"]
        last = messages[-1]
        text = words(last.get("content"))
        tools = names(body.get("tools"))
        prompt = dump(messages).lower()
        system = " ".join(words(m.get("content")) for m in messages if m.get("role") == "system")
        called = next((m["tool_calls"][0]["function"]["name"] for m in reversed(messages)
                       if m.get("role") == "assistant" and m.get("tool_calls")), "")
        judging = "you decide whether a message a person typed" in prompt
        s.requests.append(dict(path=self.path, role=last.get("role"), text=text, tools=tools, system=system,
                               recalled="recalled memories from earlier chats" in prompt,
                               fact="tamarind soda" in prompt, judging=judging, called=called))
        call = None
        if self.path == "/codex":
            if HELD in text:
                s.inflight.set()
                s.release.wait(20)
                answer = DONE
            elif WEB in text:
                answer = NO_WEB
            elif ASK in text:
                answer = KNOW if "tamarind soda" in prompt else UNKNOWN
            elif FACT in text:
                answer = "SCRIPTED: Noted."
            else:
                answer = "SCRIPTED: Pack a waterproof blanket."
            return self.reply(dump({"answer": answer}))
        if judging:  # skink-memory asking the chat's AI what to keep
            keep = FACT.lower() in text.lower()
            answer = dump({"keep": keep, "facts": ["The user's favorite picnic drink is tamarind soda."] if keep else [],
                           "reason": "synthetic", "secrets": []})
        elif last.get("role") == "tool" and SHOP.lower() in prompt:
            answer = "SCRIPTED: after the search step the agent told me: " + text[:160]
        elif SHOP.lower() in prompt and called:
            answer = "SCRIPTED: nothing more to do."
        elif SHOP.lower() in prompt:  # the second proof: a search that needs the person's yes
            if getattr(s, "hold", None) and s.hold.is_set():
                s.inflight.set()
                s.release.wait(30)
            if SEARCH in tools:
                call = (SEARCH, {"query": "fizzy drink shops open today"})
            answer = NO_WEB
        elif HELD in text:
            s.inflight.set()
            s.release.wait(20)
            answer = DONE
        elif last.get("role") == "tool":
            if called == SEARCH and "rivet.example" in text and OPEN in tools:
                call = (OPEN, {"url": "https://rivet.example/hours"})
            elif called == SEARCH:
                answer = "SCRIPTED: The search gave me nothing I could open."
            elif called == OPEN:
                answer = "SCRIPTED: I found a listing for the library's hours but could not open the page."
            else:
                answer = "SCRIPTED: Done."
        elif WEB in text:
            if SEARCH in tools:
                call = (SEARCH, {"query": "Rivet Library hours"})
            answer = NO_WEB
        elif ASK in text:
            answer = KNOW if "tamarind soda" in prompt else UNKNOWN
        elif FACT in text:
            answer = "SCRIPTED: Noted."
        else:
            answer = "SCRIPTED: OK."
        if call:
            delta = {"tool_calls": [{"index": 0, "id": f"call-{len(s.requests)}", "type": "function",
                                     "function": {"name": call[0], "arguments": dump(call[1])}}]}
        else:
            delta = {"content": answer}
        self.reply("data: " + dump({"choices": [{"delta": delta, "finish_reason": "tool_calls" if call else "stop"}]})
                   + "\n\ndata: [DONE]\n\n", sse=True)


def eventually(check, seconds=12):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if (value := check()):
            return value
        time.sleep(0.05)
    return None


class ACP:
    """A client on the agent's pipes. Says yes only to the requests named in `allow`."""

    def __init__(self, proc, allow=()):
        self.proc, self.seq, self.asked, self.steps, self.allow = proc, 0, [], [], set(allow)

    def send(self, method, **params):
        self.seq += 1
        line(self.proc.stdin, dict(jsonrpc="2.0", id=self.seq, method=method, params=params))

    def call(self, method, **params):
        self.send(method, **params)
        said = []
        for raw in self.proc.stdout:
            msg = json.loads(raw)
            if msg.get("id") == self.seq and "method" not in msg:
                return msg, "".join(said)
            if msg.get("method") == "session/update":
                update = msg["params"]["update"]
                if update.get("sessionUpdate") == "agent_message_chunk":
                    said.append(update.get("content", {}).get("text", ""))
                if step := (update.get("_meta") or {}).get("skink", {}).get("step"):
                    self.steps.append(step)
            elif "id" in msg and "method" in msg:
                m = msg["method"]
                title = (msg.get("params", {}).get("toolCall") or {}).get("title", "")
                self.asked.append(m + (f"({title})" if title else ""))
                outcome = {"outcome": "selected", "optionId": "allow"} if m in self.allow else {"outcome": "cancelled"}
                line(self.proc.stdin, dict(jsonrpc="2.0", id=msg["id"], result={"outcome": outcome}))
        raise AssertionError(f"agent closed before answering {method}")

    def result(self, method, **params):
        msg, _ = self.call(method, **params)
        assert "result" in msg, (method, msg)
        return msg["result"]

    def new(self, store, text, pages=()):
        item = self.result("skink/items", action="add", text=text)["item"]
        sid = self.result("session/new", cwd=str(store), mcpServers=list(pages))["sessionId"]
        self.result("skink/items", action="update", id=item["identifier"], sessionId=sid)
        return sid

    def prompt(self, sid, text):
        """Typed by the person. `skinkTyped` is how a Gecko-protocol client says so."""
        msg, said = self.call("session/prompt", sessionId=sid, _meta={"skinkTyped": True},
                              prompt=[dict(type="text", text=text)])
        return msg.get("result", msg.get("error")), said


def events(store, sid):
    try:
        return [json.loads(row) for row in (store / "tasks" / f"{sid}.jsonl").read_text().splitlines() if row.strip()]
    except (FileNotFoundError, json.JSONDecodeError):
        return []


def has(store, sid, kind):
    return any(e.get("type") == kind for e in events(store, sid))


class Proof:
    def __init__(self, binary, runtime, model, root, server):
        self.binary, self.runtime, self.model, self.root, self.server = binary, runtime, model, root, server
        self.base = f"http://127.0.0.1:{server.server_port}"
        self.conf = dict(api=self.base + "/v1", model="fixture", key="only-test", account="fixture-account")
        shim = root / "codex"
        shim.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{HERE}" --codex-fixture "$@"\n')
        shim.chmod(0o700)
        self.env = dict(os.environ, SKINK_AGENT=str(binary), FIXTURE=self.base, PATH=f"{root}:{os.environ['PATH']}",
                        SKINK_MEMORY_RUNTIME=str(runtime), SKINK_TEST_SEARCH_URL=self.base + "/search")
        self.terminal = [sys.executable, "-u", str(HERE.parents[1] / "examples/terminal/skink.py"), "--codex"]
        self.pages = [{"name": "pages", "type": "http", "url": self.base + "/mcp",
                       "headers": [{"name": "Authorization", "value": "Bearer fixture"}]}]

    def cli(self, store, typed, **env):
        proc = subprocess.run(self.terminal, env=dict(self.env, SKINK_STORE=str(store), **env), input=typed,
                              text=True, capture_output=True, timeout=60)
        print(f"--- terminal exit={proc.returncode}\n{proc.stdout}{proc.stderr}--- end terminal", flush=True)
        return proc

    @contextlib.contextmanager
    def agent(self, store, mode, source, allow=(), **env):
        store.mkdir(parents=True, exist_ok=True)
        err = store.with_name(store.name + ".stderr")
        with err.open("ab") as log, subprocess.Popen(
                [self.binary, mode, source, store], env={k: v for k, v in dict(self.env, **env).items() if v is not None},
                text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log) as proc:
            try:
                if source == "--gateway":  # the launcher's one private line: address, model and key
                    line(proc.stdin, self.conf)
                if mode == "gecko":
                    ready = proc.stdout.readline()
                    assert ready.startswith("skink-agent 0"), ready
                acp = ACP(proc, allow)
                acp.result("initialize", protocolVersion=1)
                yield acp
            finally:
                with contextlib.suppress(OSError):
                    proc.stdin.close()
                try:
                    code = proc.wait(timeout=40)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    code = f"killed after 40s ({proc.wait()})"
                tail = err.read_text(errors="replace")[-1500:].strip()
                print(f"--- {mode} {source if source.startswith('--') else 'MODEL'} agent exit={code}"
                      + (f"\n{tail}\n--- end stderr" if tail else ""), flush=True)

    def digest(self, since):
        """What the agent sent the stand-in AI since `since`: tools offered, and any tool results."""
        for r in self.server.requests[since:]:
            print(f"    AI request via {r['path']}: last={r['role']} tools={r['tools']} judging={r['judging']} "
                  f"recalled={r['recalled']} fact_in_prompt={r['fact']}"
                  + (f" result_of={r['called']} text={r['text'][:500]!r}" if r["role"] == "tool" else ""), flush=True)
        return self.server.requests[since:]

    # ---- phases -------------------------------------------------------

    def habitat(self):
        nets = sorted(p.name for p in Path("/sys/class/net").iterdir())
        assert sys.platform == "linux" and nets == ["lo"], nets
        assert not any(os.getenv(k) for k in ("DISPLAY", "WAYLAND_DISPLAY"))
        found = [c for c in ("skink-gecko", "skink", "Skink", "codex") if shutil.which(c)]
        assert not found, found
        other = [c for c in ("firefox", "google-chrome", "chromium") if shutil.which(c)]
        release = dict(row.split("=", 1) for row in Path("/etc/os-release").read_text().splitlines() if "=" in row)
        obs("P1", f"habitat: {release.get('PRETTY_NAME', '?')} {os.uname().machine}, no display, no Skink Gecko or Codex "
                  f"on PATH, network interfaces {nets}. Other browsers the runner image ships, never started: {other}")
        linked = subprocess.run(["ldd", str(self.binary)], capture_output=True, text=True).stdout
        gui = [row.split()[0] for row in linked.splitlines() if any(w in row for w in ("X11", "gtk", "wayland", "xul"))]
        obs("P1", f"skink-agent built with BUILD_TESTING=OFF links {len(linked.splitlines())} shared libraries, "
                  f"desktop ones: {gui or 'none'}")

    def memory_alone(self):
        env = dict(PATH="/usr/bin:/bin", HOME=str(self.root), HF_HOME=str(self.runtime / "hf-cache"), HF_HUB_OFFLINE="1",
                   SENTENCE_TRANSFORMERS_HOME=str(self.runtime / "hf-cache/hub"))
        began = time.monotonic()
        with subprocess.Popen([self.runtime / "python/bin/skink-memory", "--storage", self.root / "memory-alone",
                               "--llm", "none"], env=env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                mcp = ACP(proc)
                mcp.result("initialize", protocolVersion="2025-06-18", capabilities={},
                           clientInfo={"name": "proof", "version": "1"})
                line(proc.stdin, {"jsonrpc": "2.0", "method": "notifications/initialized"})
                tools = sorted(t["name"] for t in mcp.result("tools/list")["tools"])
                at = time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime())
                meta = {"skink/provenance": {"source": "user_turn", "chat_id": "proof", "at": at, "site": None, "fragment": None}}
                kept = mcp.result("tools/call", name="retain", arguments={"content": "I live in Lisbon."}, _meta=meta)
                found = mcp.result("tools/call", name="recall", arguments={"query": "Where do I live?"})
                got = [m["content"] for m in found["structuredContent"]["memories"]]
            finally:
                proc.stdin.close()
                code = proc.wait(timeout=40)
        obs("P1", f"skink-memory from its own source and lockfile, run by itself with no agent and no network: started in "
                  f"{time.monotonic() - began:.0f}s, offers {len(tools)} tools, retain -> {kept.get('structuredContent')}, "
                  f"recall('Where do I live?') -> {got}, exit {code}")

    def terminal_task(self):
        out = self.cli(self.root / "terminal", "+\nPlan a dry picnic.\n\n")
        ok = out.returncode == 0 and "Skink: SCRIPTED: Pack a waterproof blanket." in out.stdout
        obs("P2", f"unmodified examples/terminal/skink.py gave a task to the agent and showed the stand-in AI's answer: {ok}")
        again = self.cli(self.root / "terminal", "1\n\n")
        obs("P5", "a second terminal run (a new agent process) listed that task and replayed question and answer: "
                  f"{'Plan a dry picnic.' in again.stdout and 'SCRIPTED: Pack a waterproof blanket.' in again.stdout}")

    def terminal_memory(self):
        since = len(self.server.requests)
        store = self.root / "terminal-memory"
        out = self.cli(store, f"+\n{FACT}\n\n+\n{ASK}\n\n")
        sent = self.digest(since)
        obs("P3", f"terminal client (acp mode, Codex route), memory runtime present: told the fact in one task, asked in "
                  f"the next. Answer had the fact: {KNOW in out.stdout}. Fact in what the AI was sent for the question: "
                  f"{sent[-1]['fact'] if sent else '?'}. STORE/memory exists: {(store / 'memory').exists()}")

    def disconnect(self):
        s = self.server

        def held(store):
            s.inflight.clear()
            s.release.clear()
            proc = subprocess.Popen(self.terminal, env=dict(self.env, SKINK_STORE=str(store)), stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            proc.stdin.write(f"+\n{HELD}\n\n")
            proc.stdin.flush()
            assert s.inflight.wait(15), "the held request never reached the AI"
            (pid,) = Path(f"/proc/{proc.pid}/task/{proc.pid}/children").read_text().split()
            assert Path(f"/proc/{pid}/exe").resolve() == self.binary
            return proc, int(pid)

        def gone(pid):
            try:
                return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[-1].split()[0] == "Z"
            except FileNotFoundError:
                return True

        try:
            # Control: the client stays. Meanwhile a second client tries the same store.
            store = self.root / "stays"
            proc, pid = held(store)
            second = self.cli(store, "")
            obs("P4", f"a second client on the same store while the first works: exit {second.returncode}, "
                      f"says {second.stderr.strip().splitlines()[-1:]}")
            s.release.set()
            out, _ = proc.communicate(timeout=20)
            later = self.cli(store, "1\n\n").stdout
            obs("P4", f"control, client stays connected: answer shown {DONE in out}; reopened later shows it {DONE in later}")

            # The client is killed while the AI is still answering.
            store = self.root / "client-killed"
            proc, pid = held(store)
            proc.kill()
            proc.wait(timeout=5)
            ended = eventually(lambda: gone(pid), 15)
            obs("P4", f"client killed mid-answer (AI not yet released): agent process ended by itself within 15s: {bool(ended)}")
            s.release.set()
            back = self.cli(store, "1\n\n").stdout
            obs("P4", f"connect again (a new agent): task listed {HELD in back}; result there {DONE in back}; "
                      f"shows '[Cancelled before finishing.]' {'[Cancelled before finishing.]' in back}")

            # The agent itself is killed mid-answer, as in a crash or reboot.
            store = self.root / "agent-killed"
            proc, pid = held(store)
            os.kill(pid, signal.SIGKILL)
            out, err = proc.communicate(timeout=20)
            s.release.set()
            back = self.cli(store, "1\n\n")
            tail = back.stdout.split(HELD)[-1].strip().splitlines()[:2]
            obs("P5", f"agent killed (SIGKILL) mid-answer: client said {err.strip().splitlines()[-1:]}; after restart the "
                      f"task is listed {HELD in back.stdout}, result there {DONE in back.stdout}, replay then shows {tail}")
        finally:
            s.release.set()

    def pipes_kept(self):
        """Is it the turn that needs a client, or only the pipe? Keep the pipe open, stop being a client."""
        s, store = self.server, self.root / "pipes-kept"
        s.inflight.clear()
        s.release.clear()
        try:
            with self.agent(store, "acp", "--codex") as acp:
                sid = acp.new(store, HELD)
                acp.send("session/prompt", sessionId=sid, prompt=[dict(type="text", text=HELD)])
                assert s.inflight.wait(15), "the held request never reached the AI"
                # From here nothing reads the agent's output or writes to it. The pipes stay open.
                s.release.set()
                finished = eventually(lambda: has(store, sid, "turn_end"), 20)
                end = [e for e in events(store, sid) if e.get("type") == "turn_end"]
            back = self.cli(store, "1\n\n").stdout
            obs("P4", f"same agent, pipes held open by a supervisor, nobody reading or writing after the prompt: turn "
                      f"finished and was logged {bool(finished)} ({[e.get('stopReason') for e in end]}); a client that "
                      f"connects afterwards sees the result: {DONE in back}")
        finally:
            s.release.set()

    def web(self, label, mode, pages, search=True, terminal=False):
        s = self.server
        since, searched, paged = len(s.requests), len(s.searches), len(s.pages)
        if terminal:
            out = self.cli(self.root / label, f"+\n{WEB}\n\n")
            said, asked, steps, ended = out.stdout.split("Skink: ")[-1].splitlines()[0], [], [], out.returncode
        else:
            env = {} if search else {"SKINK_TEST_SEARCH_URL": None}
            with self.agent(self.root / label, mode, "--gateway", allow={"session/request_permission"}, **env) as acp:
                sid = acp.new(self.root / label, WEB, pages)
                ended, said = acp.prompt(sid, WEB)
                asked, steps = acp.asked, acp.steps
        sent = self.digest(since)
        about = sorted({piece.strip() for r in sent for piece in r["system"].replace("\n", " ").split(". ")
                        if any(w in piece.lower() for w in ("browse", "web search", "look up", "look things up"))})
        results = [(r["called"], r["text"][:400]) for r in sent if r["role"] == "tool"]
        obs("P6", f"{label}: tools offered to the AI {sent[0]['tools'] if sent else '?'}; agent's own search requests "
                  f"{s.searches[searched:]}; calls to the pages endpoint {s.pages[paged:]}; asked the client "
                  f"{asked}; steps shown {steps}; tool results the agent gave the AI {results}; ended {ended}; "
                  f"person saw {said!r}")
        for piece in about[:4]:
            print(f"    instructions to the AI mention: {piece[:300]!r}", flush=True)

    def web_all(self):
        self.web("web terminal, no pages", "acp", [], terminal=True)
        self.web("web acp client, online AI, no pages", "acp", [])
        self.web("web acp client, online AI, pages endpoint that only lists open-a-page", "acp", self.pages)
        self.web("web gecko-protocol client, online AI, no pages", "gecko", [])
        self.web("web gecko-protocol client, online AI, pages endpoint that only lists open-a-page", "gecko", self.pages)
        self.web("web same, search service unreachable", "gecko", self.pages, search=False)

    def memory_acp(self):
        """An ordinary client with an online AI, with everything but Gecko's protocol in place."""
        store = self.root / "memory-acp"
        store.mkdir()
        (store / "memory-enabled").write_text("1\n")  # the consent marker, written by hand
        since = len(self.server.requests)
        with self.agent(store, "acp", "--gateway", SKINK_ONLINE_MEMORY="1") as acp:
            status, _ = acp.call("_skink/memory", action="status")
            enable, _ = acp.call("_skink/memory", action="enable")
            first = acp.new(store, FACT)
            acp.prompt(first, FACT)
            time.sleep(3)
            _, said = acp.prompt(acp.new(store, ASK), ASK)
            start = [e for e in events(store, first) if e.get("type") == "turn_start"]
        sent = self.digest(since)
        obs("P3", f"acp client, online AI, memory runtime present, consent marker written by hand, SKINK_ONLINE_MEMORY=1: "
                  f"memory status -> {status.get('error', status.get('result'))}; enable -> "
                  f"{enable.get('error', enable.get('result'))}; the typed fact's log entry is marked for memory: "
                  f"{any('memory' in e for e in start)}; AI asked what to keep: {any(r['judging'] for r in sent)}; "
                  f"STORE/memory exists: {(store / 'memory').exists()}; later task answered {said!r}")

    def memory_gecko(self):
        """The same agent and memory, with a client that speaks Gecko's private protocol. No browser, no pages."""
        store = self.root / "memory-gecko"
        yes = {"_skink/recalled", "_skink/may_send"}
        since = len(self.server.requests)
        with self.agent(store, "gecko", "--gateway", allow=yes, SKINK_ONLINE_MEMORY="1") as acp:
            acp.result("_skink/memory", action="enable")
            began = time.monotonic()
            tools = acp.result("_skink/memory", action="connect")
            obs("P1", f"agent started skink-memory itself (offline embeddings, stripped environment) in "
                      f"{time.monotonic() - began:.0f}s; it offers {len(tools['tools'])} tools")
            _, before = acp.prompt(acp.new(store, ASK), ASK)
            original = acp.new(store, FACT)
            _, told = acp.prompt(original, FACT)
            saved = eventually(lambda: has(store, original, "memory_done"), 90)
            listed = acp.result("_skink/memory", action="call", name="memory_list", arguments={})
            _, after = acp.prompt(acp.new(store, ASK), ASK)
            asked = list(acp.asked)
        sent = self.digest(since)
        in_store = "tamarind soda" in dump(listed).lower()
        obs("P3", f"gecko-protocol client, online AI, SKINK_ONLINE_MEMORY=1: before the fact was told, a task answered "
                  f"{before!r}; the fact was told ({told!r}); memory saved it {bool(saved)} (in the person's list: "
                  f"{in_store}); a later, separate task answered {after!r}")
        obs("P3", f"to do that the agent asked its client {sorted(set(asked))}; the AI was asked what to keep "
                  f"{sum(r['judging'] for r in sent)} times; recalled text reached the AI for the later task: "
                  f"{any(r['recalled'] and r['fact'] and ASK in r['text'] for r in sent)}")
        with self.agent(store, "gecko", "--gateway", allow=yes, SKINK_ONLINE_MEMORY="1") as acp:
            items = acp.result("skink/items")["items"]
            _, history = acp.call("session/load", sessionId=original, cwd=str(store), mcpServers=[])
            acp.result("_skink/memory", action="connect")
            listed = acp.result("_skink/memory", action="call", name="memory_list", arguments={})
            _, after = acp.prompt(acp.new(store, ASK), ASK)
        obs("P5", f"after stopping and starting the agent: {len(items)} tasks listed, the fact's task replays its answer "
                  f"{'SCRIPTED: Noted.' in history}, the memory is still in the person's list "
                  f"{'tamarind soda' in dump(listed).lower()}, and a new task answered {after!r}")
        since = len(self.server.requests)
        with self.agent(store, "gecko", "--gateway", SKINK_ONLINE_MEMORY="1") as acp:  # a client that says yes to nothing
            acp.result("_skink/memory", action="connect")
            ended, said = acp.prompt(acp.new(store, ASK), ASK)
            asked = list(acp.asked)
        sent = self.digest(since)
        obs("P3", f"same store, client that does not acknowledge '_skink/recalled': asked {sorted(set(asked))}; turn "
                  f"ended {ended}; person saw {said!r}; the fact reached the AI: {any(r['fact'] for r in sent)}")

    def memory_local(self):
        """Exploratory: the only route to memory with no Gecko protocol at all is a model on the machine."""
        if not self.model:
            return obs("P3", "local model route: not run (no model file given)")
        store = self.root / "memory-local"
        store.mkdir()
        (store / "memory-enabled").write_text("1\n")  # the consent marker, written by hand
        with self.agent(store, "acp", str(self.model)) as acp:
            first = acp.new(store, FACT)
            ended, told = acp.prompt(first, FACT)
            marked = any("memory" in e for e in events(store, first) if e.get("type") == "turn_start")
            saved = eventually(lambda: has(store, first, "memory_done"), 200)
            kept = [p.name for p in (store / "memory").rglob("*") if p.is_file() and p.suffix in (".json", ".jsonl")
                    and "tamarind" in p.read_text(errors="replace").lower()] if (store / "memory").exists() else []
            _, after = acp.prompt(acp.new(store, ASK), ASK)
        obs("P3", f"exploratory, acp client with a tiny real model on the machine (Qwen2.5 0.5B) and the consent marker "
                  f"written by hand: typed fact marked for memory {marked}; first turn ended {ended}; memory finished with "
                  f"it {bool(saved)}; store files holding the fact {kept}; a later task answered {after[:200]!r}")


def main():
    if sys.argv[1:2] == ["--codex-fixture"]:
        return codex_fixture()
    binary, runtime = (Path(p).resolve() for p in sys.argv[1:3])
    model = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None

    def late(*_):
        raise TimeoutError("phase ran out of time")

    signal.signal(signal.SIGALRM, late)
    with tempfile.TemporaryDirectory(prefix="skink-proof-", dir=Path.home()) as work, \
            ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        server.inflight, server.release = threading.Event(), threading.Event()
        server.requests, server.searches, server.pages = [], [], []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        proof = Proof(binary, runtime, model, Path(work), server)
        for seconds, phase in ((30, proof.habitat), (180, proof.memory_alone), (90, proof.terminal_task),
                               (90, proof.terminal_memory), (180, proof.disconnect), (120, proof.pipes_kept),
                               (300, proof.web_all), (120, proof.memory_acp), (420, proof.memory_gecko),
                               (420, proof.memory_local)):
            print(f"\n=== {phase.__name__}", flush=True)
            signal.alarm(seconds)
            try:
                phase()
            except BaseException:  # noqa: a phase that can't observe is reported, and the rest still run
                ERRORS.append(phase.__name__)
                traceback.print_exc()
                print(f"HARNESS-ERROR in {phase.__name__}", flush=True)
            finally:
                signal.alarm(0)
                server.release.set()
        server.shutdown()
    print("\n=== summary")
    for point, text in sorted(OBSERVED, key=lambda o: o[0]):
        print(f"[{point}] {text}")
    print(f"phases that could not observe: {ERRORS or 'none'}")
    sys.exit(1 if ERRORS else 0)


if __name__ == "__main__":
    main()
