#!/usr/bin/env python3
"""Disposable Linux proof. No real provider, no browser or public network."""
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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.request import Request, urlopen

HERE = Path(__file__).resolve()
FACT = "My favorite picnic drink is tamarind soda."
ASK = "What is my favorite picnic drink?"
KNOW = "Your favorite picnic drink is tamarind soda."
UNKNOWN = "I don't know your favorite picnic drink."
WEB = "What exact closing time is printed on the Rivet Library's current hours page?"
NO_WEB = "I can't check that live page from this client."
HELD = "Wait for the fixture, then give the picnic result."
DONE = "The picnic result is a red blanket."


def dump(value):
    return json.dumps(value, ensure_ascii=True)


def line(file, value):
    print(dump(value), file=file, flush=True)


def codex_fixture():
    """Protocol shim only: translate the real agent's Codex calls to our HTTP fixture."""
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


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, value, sse=False):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream" if sse else "application/json")
        self.end_headers()
        try:
            self.wfile.write(value.encode())
        except (BrokenPipeError, ConnectionResetError):
            pass  # expected when the terminal disconnects during the held reply

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        s = self.server
        if self.path == "/search":
            s.searches.append(body["query"])
            return self.reply(dump({"results": [{"url": "https://rivet.example/hours",
                "title": "Library hours", "snippet": "Opening times are listed on the page."}]}))
        if self.path == "/catalog":
            method = body["method"]
            s.catalog.append(method)
            # Deliberately not a browser: declare the prerequisite and refuse calls.
            result = {"tools": [{"name": "webpane_open", "description": "Open web page",
                                   "inputSchema": {"type": "object"}}]} if method == "tools/list" else {
                "isError": True, "content": [{"type": "text", "text": "No browser is connected."}]}
            return self.reply(dump({"jsonrpc": "2.0", "id": body["id"], "result": result}))
        assert self.path in ("/codex", "/v1/chat/completions"), self.path
        messages = body["messages"]
        text = messages[-1]["content"]
        tools = [t["function"]["name"] for t in body.get("tools", [])]
        prompt = dump(messages).lower()
        s.requests.append((self.path, text, tools, "recalled memories from earlier chats" in prompt,
                           "tamarind soda" in prompt, messages[-1]["role"]))
        delta = {}
        if self.path == "/codex":
            if HELD in text:
                s.inflight.set()
                s.release.wait(20)
                answer = DONE
            elif WEB in text:
                assert not tools and "pages__web_search" not in prompt
                answer = NO_WEB
            elif ASK in text:
                answer = KNOW if "tamarind soda" in prompt else UNKNOWN
            else:
                answer = "Pack a waterproof blanket."
            return self.reply(dump({"answer": answer}))
        if "you decide whether a message a person typed" in prompt:
            keep = FACT.lower() in text.lower()
            answer = dump({"keep": keep, "facts": ["The user favors tamarind soda as a picnic drink."] if keep else [],
                           "reason": "synthetic stable preference" if keep else "not a fact", "secrets": []})
        elif messages[-1]["role"] == "tool" and "rivet.example/hours" in text and "Opening times" in text:
            answer = "I found the library's hours listing, but I can't verify the closing time without opening it."
        elif WEB in text:
            if "pages__web_search" in tools:
                delta["tool_calls"] = [{"index": 0, "id": "search-1", "type": "function", "function": {
                    "name": "pages__web_search", "arguments": dump({"query": "Rivet Library hours"})}}]
            answer = NO_WEB
        elif ASK in text:
            answer = KNOW if "recalled memories from earlier chats" in prompt and "tamarind soda" in prompt else UNKNOWN
        elif FACT in text:
            answer = "I'll remember that for future picnics."
        else:
            answer = '{}'
        finish = "tool_calls" if delta else "stop"
        if not delta:
            delta["content"] = answer
        self.reply("data: " + dump({"choices": [{"delta": delta, "finish_reason": finish}]})
                   + "\n\ndata: [DONE]\n\n", sse=True)


def eventually(check, seconds=12):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if (value := check()):
            return value
        time.sleep(0.05)
    raise AssertionError("condition did not arrive before deadline")


class ACP:
    def __init__(self, proc):
        self.proc, self.seq, self.answered = proc, 0, []

    def call(self, method, **params):
        self.seq += 1
        line(self.proc.stdin, dict(jsonrpc="2.0", id=self.seq, method=method, params=params))
        updates = []
        for raw in self.proc.stdout:
            msg = json.loads(raw)
            if msg.get("id") == self.seq and not msg.get("method"):
                return msg, updates
            if msg.get("method") == "session/update":
                content = msg["params"]["update"].get("content", {})
                if content.get("type") == "text":
                    updates.append(content["text"])
            elif "id" in msg and "method" in msg:
                m = msg["method"]
                self.answered.append(m)
                outcome = {"outcome": "selected", "optionId": "allow"} if m in (
                    "_skink/recalled", "_skink/may_send") else {"outcome": "cancelled"}
                line(self.proc.stdin, dict(jsonrpc="2.0", id=msg["id"], result={"outcome": outcome}))
        raise AssertionError(f"agent closed before {method}")

    def result(self, method, **params):
        msg, updates = self.call(method, **params)
        assert "result" in msg, (method, msg)
        return msg["result"], "".join(updates)

    def new(self, store, text, tools=()):
        item = self.result("skink/items", action="add", text=text)[0]["item"]
        sid = self.result("session/new", cwd=str(store), mcpServers=list(tools))[0]["sessionId"]
        self.result("skink/items", action="update", id=item["identifier"], sessionId=sid)
        return sid

    def ask(self, sid, text):
        stop, words = self.result("session/prompt", sessionId=sid, _meta={"skinkTyped": True},
                                  prompt=[dict(type="text", text=text)])
        print(f"Prompt {text!r}: {stop}; transcript chunks {words!r}")
        assert stop["stopReason"] == "end_turn", stop
        return words


def run(binary, runtime, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    conf = dict(api=base + "/v1", model="fixture", key="only-test", account="fixture-account")
    env = dict(os.environ, SKINK_AGENT=str(binary), FIXTURE=base, SKINK_MEMORY_RUNTIME=str(runtime),
               SKINK_TEST_SEARCH_URL=base + "/search", SKINK_ONLINE_MEMORY="1")
    assert Path("/sys/class/net/lo").exists() and list(Path("/sys/class/net").iterdir()) == [Path("/sys/class/net/lo")]
    assert sys.platform == "linux" and not any(os.getenv(k) for k in ("DISPLAY", "WAYLAND_DISPLAY"))
    assert not any(shutil.which(c) for c in ("skink-gecko", "skink", "codex"))
    print(f"Isolation: {os.uname().sysname} {os.uname().machine}, no display, PATH has no Gecko or Codex, only loopback")
    codex = root / "codex"
    codex.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{HERE}" --codex-fixture "$@"\n')
    codex.chmod(0o700)
    env["PATH"] = f"{root}:{env['PATH']}"
    terminal = [sys.executable, "-u", str(HERE.parents[1] / "examples/terminal/skink.py"), "--codex"]

    def cli(store, text):
        proc = subprocess.run(terminal, env=dict(env, SKINK_STORE=str(store)), input=text,
                              text=True, capture_output=True, timeout=30)
        print(f"terminal exit={proc.returncode}\n{proc.stdout}{proc.stderr}")
        assert proc.returncode == 0, proc.stderr
        return proc.stdout

    print("POINT 2: unmodified terminal -> agent -> Codex shim -> loopback AI")
    assert "Skink: Pack a waterproof blanket." in cli(root / "terminal", "+\nPlan a dry picnic.\n\n")
    print("POINT 4: hold a real provider call and kill only the terminal client")
    for disconnect in (False, True):
        server.inflight.clear()
        server.release.clear()
        store = root / ("disconnected" if disconnect else "still-connected")
        with subprocess.Popen(terminal, env=dict(env, SKINK_STORE=str(store)), stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
            proc.stdin.write(f"+\n{HELD}\n\n")
            proc.stdin.flush()
            assert server.inflight.wait(10), "the hold never reached the provider"
            if disconnect:
                child_list = Path(f"/proc/{proc.pid}/task/{proc.pid}/children")
                (pid,) = child_list.read_text().split()
                assert Path(f"/proc/{pid}/exe").resolve() == binary
                proc.kill()
                proc.wait(timeout=5)
                print(f"terminal exit={proc.returncode}; waited for agent {pid} before releasing the provider")
                def ended():
                    stat = Path(f"/proc/{pid}/stat")
                    try:
                        return stat.read_text().rsplit(")", 1)[-1].split()[0] == "Z"
                    except FileNotFoundError:
                        return True
                try:
                    eventually(ended)
                finally:
                    server.release.set()
            else:
                server.release.set()
                out, err = proc.communicate(timeout=15)
                assert proc.returncode == 0 and DONE in out, (proc.returncode, out, err)
        resumed = cli(store, "1\n\n")
        assert HELD in resumed and (DONE in resumed) != disconnect, resumed
        print(f"POINT 4 {'FAIL: work lost after frontend disconnected' if disconnect else 'CONTROL: result kept on completion'}")

    @contextlib.contextmanager
    def gateway(store, mode):
        store.mkdir(exist_ok=True)
        with subprocess.Popen([binary, mode, "--gateway", store], env=env, text=True,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                line(proc.stdin, conf)
                if mode == "gecko":
                    assert proc.stdout.readline().startswith("skink-agent ")
                acp = ACP(proc)
                acp.result("initialize", protocolVersion=1)
                yield acp
            finally:
                proc.stdin.close()
                print(f"{mode} agent exit={proc.wait(timeout=25)}")
                assert proc.returncode == 0

    print("POINT 6: no browser, no catalog; ordinary terminal and raw gateway")
    assert NO_WEB in cli(root / "terminal-web", f"+\n{WEB}\n\n")
    with gateway(root / "gateway", "acp") as acp:
        msg, _ = acp.call("_skink/memory", action="enable")
        assert "error" in msg, msg
        print(f"POINT 3 raw ACP memory enable refused: {msg['error']}")
        sid = acp.new(root / "gateway", WEB)
        assert NO_WEB in acp.ask(sid, WEB)
    assert not server.searches
    with gateway(root / "catalog-control", "gecko") as acp:
        store = root / "catalog-control"
        sid = acp.new(store, WEB)
        assert NO_WEB in acp.ask(sid, WEB) and not server.searches
        catalog = [{"name": "pages", "type": "http", "url": base + "/catalog",
                    "headers": [{"name": "Authorization", "value": "Bearer fixture"}]}]
        sid = acp.new(store, WEB, catalog)
        assert "can't verify the closing time" in acp.ask(sid, WEB)
        assert server.searches == ["Rivet Library hours"] and "tools/call" not in server.catalog
    print("POINT 6 control: agent sent the query to its own search backend only when a catalog declared page-open; no page was opened")

    print("POINTS 1, 3, 5: use real memory and gateway; browser-protocol client, no browser or page catalog")
    memory_python = runtime / "python/bin/python3.12"
    assert memory_python.is_file(), runtime
    memory_env = dict(os.environ, HF_HOME=str(runtime / "hf-cache"), HF_HUB_OFFLINE="1",
                      SENTENCE_TRANSFORMERS_HOME=str(runtime / "hf-cache/hub"))
    with subprocess.Popen([runtime / "python/bin/skink-memory", "--storage", root / "memory-startup",
                           "--llm", "none"], env=memory_env, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as memory:
        try:
            mcp = ACP(memory)
            mcp.result("initialize", protocolVersion="2025-06-18", capabilities={},
                       clientInfo={"name": "proof", "version": "1"})
            line(memory.stdin, {"jsonrpc": "2.0", "method": "notifications/initialized"})
            standalone = mcp.result("tools/list")[0]
            assert {"retain", "recall"} <= {t["name"] for t in standalone["tools"]}
        finally:
            memory.stdin.close()
            print(f"standalone memory exit={memory.wait(timeout=25)}")
            assert memory.returncode == 0
    store = root / "agent-memory"
    with gateway(store, "gecko") as acp:
        acp.result("_skink/memory", action="enable")
        tools = acp.result("_skink/memory", action="connect")[0]
        assert {"retain", "recall"} <= {t["name"] for t in tools["tools"]}, tools
        sid = acp.new(store, ASK)
        assert UNKNOWN in acp.ask(sid, ASK)
        original = acp.new(store, FACT)
        assert "remember that" in acp.ask(original, FACT)
        def saved():
            return any(json.loads(row).get("type") == "memory_done"
                       for row in (store / "tasks" / f"{original}.jsonl").read_text().splitlines())
        eventually(saved, 40)
        listed = acp.result("_skink/memory", action="call", name="memory_list", arguments={})[0]
        assert "tamarind soda" in dump(listed).lower(), listed
        assert KNOW in acp.ask(acp.new(store, ASK), ASK)
        assert "_skink/recalled" in acp.answered, acp.answered
        assert any(recalled and has_fact and ASK in text for _, text, _, recalled, has_fact, _ in server.requests)
    with gateway(store, "gecko") as acp:
        items = acp.result("skink/items")[0]["items"]
        assert any(item["sessionId"] == original for item in items)
        _, history = acp.result("session/load", sessionId=original, cwd=str(store), mcpServers=[])
        assert FACT in history and "remember that" in history, history
        acp.result("_skink/memory", action="connect")
        assert KNOW in acp.ask(acp.new(store, ASK), ASK)
        assert "_skink/recalled" in acp.answered, acp.answered
    print("POINTS 1, 3, 5 diagnostic: real MCP startup, save and cross-task recall, replay and cross-task recall after restart")


def main():
    if sys.argv[1:2] == ["--codex-fixture"]:
        codex_fixture()
        return
    signal.alarm(260)
    binary, runtime = (Path(p).resolve() for p in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="skink-proof-", dir=Path.home()) as work, \
            ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        server.inflight, server.release = threading.Event(), threading.Event()
        server.requests, server.searches, server.catalog = [], [], []
        handler = threading.Thread(target=server.serve_forever, daemon=True)
        handler.start()
        try:
            run(binary, runtime, Path(work), server)
        finally:
            server.release.set()
            server.shutdown()
            handler.join()


if __name__ == "__main__":
    main()
