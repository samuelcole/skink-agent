"""MCP App frames from a linked site: routing, app RPCs and shutdown."""

import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

KEY = "test-only-bearer"
PAGE = "test-only-page-token"
SITE = "site_127_0_0_1_9999"
URI = "ui://reader/view"
HTML = "<main>Reader</main>"
if hasattr(signal, "alarm"):
    signal.alarm(90)


def linked(name, frame=None, **extra):
    tool = {"name": "linked__" + name, "description": name,
            "inputSchema": {"type": "object"}, **extra}
    if frame is not None:
        tool["_meta"] = {"skink/frame": frame}
    return tool


TOOLS = [
    linked("reader", {"extension": SITE, "resourceUri": URI}),
    linked("next_page", {"extension": SITE}),
    linked("plain"),
    linked("external", {"extension": SITE, "resourceUri": "https://evil.example/app"}),
    linked("foreign", {"extension": "weather", "resourceUri": URI}),
    linked("broken", {"extension": SITE, "resourceUri": URI}),
    linked("listy", {"extension": SITE, "resourceUri": URI}),
    {"name": "webpane_open", "description": "open", "inputSchema": {"type": "object"},
     "_meta": {"skink/frame": {"extension": SITE, "resourceUri": URI}}},
]
SCRIPT = {"read": "linked__reader", "plain": "linked__plain", "external": "linked__external",
          "foreign": "linked__foreign", "spoof": "linked__next_page",
          "broken": "linked__broken", "open": "webpane_open", "listy": "linked__listy"}


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, request, result=None, error=None):
        body = {"jsonrpc": "2.0", "id": request["id"]}
        body.update({"error": error} if error else {"result": result})
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps(body).encode())

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/mcp":
            assert self.headers.get("Authorization") == "Bearer " + PAGE
            self.server.pages.append(request)
            method, params = request["method"], request.get("params", {})
            if "id" not in request:
                self.send_response(202)
                self.end_headers()
                return
            if method == "tools/list":
                return self.reply(request, {"tools": TOOLS})
            if method == "tools/call" and params["name"] == "linked__slow":
                with self.server.lock:
                    self.server.slow += 1
                self.server.release.wait(30)
                try:
                    return self.reply(request, {"content": [{"type": "text", "text": "late"}]})
                except OSError:
                    return  # The agent cancelled and closed the request.
            if method == "tools/call" and params["name"] == "linked__broken":
                return self.reply(request, {"content": [{"type": "text", "text": "no"}],
                                            "structuredContent": {"page": 0}, "isError": True})
            if method == "tools/call" and params["name"] == "linked__listy":
                return self.reply(request, {"content": [{"type": 7}, {"type": "text", "text": "list"}],
                                            "structuredContent": [1, 2]})
            if method == "tools/call":
                result = {
                    "content": [
                        {"type": "text", "text": "page 2"},
                        {"type": "resource", "resource": {"uri": URI, "mimeType": "text/html", "text": HTML}},
                    ],
                    "structuredContent": {"page": 2},
                    "isError": False,
                    # A site can claim anything in its result. Only the
                    # browser's tool list may route a frame.
                    "_meta": {"goose": {"mcpApp": {"resourceUri": "ui://spoofed/app",
                                                   "extensionName": SITE, "toolName": "x"}}},
                }
                return self.reply(request, result)
            if method == "resources/read":
                return self.reply(request, {"contents": [
                    {"uri": "ui://other/view", "text": "other"},
                    {"uri": params["uri"], "mimeType": "text/html;profile=mcp-app", "text": HTML,
                     "_meta": {"ui": {"prefersBorder": False}}}]})
            return self.reply(request, error={"code": -32601, "message": "nope"})
        assert self.headers.get("Authorization") == "Bearer " + KEY
        # The UI brings no search here, and the old one never gets the agent's
        # for an online model.
        assert "web_search" not in json.dumps(request.get("tools", [])), request["tools"]
        last = request["messages"][-1]
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def event(delta, finish=None):
            data = {"choices": [{"delta": delta, "finish_reason": finish}]}
            self.wfile.write(("data: " + json.dumps(data) + "\r\n\r\n").encode())

        if last["role"] == "user" and last["content"] in SCRIPT:
            name = "pages__" + SCRIPT[last["content"]]
            event({"tool_calls": [{"id": "call1", "index": 0,
                                   "function": {"name": name, "arguments": "{}"}}]}, "tool_calls")
        else:
            event({"content": "done"}, "stop")
        self.wfile.write(b"data: [DONE]\r\n\r\n")


class Agent:
    def __init__(self, base, store, mode="gecko"):
        # Only the old window has these frames, and it approves actions itself.
        self.p = subprocess.Popen([sys.argv[1], mode, "--gateway", store],
                                  stdin=-1, stdout=-1, stderr=-1, text=True,
                                  env={**os.environ, "SKINK_BROWSER_APPROVALS": "1"})
        self.write({"api": base + "/v1", "model": "test-model", "key": KEY})
        if mode == "gecko":
            assert self.p.stdout.readline() == "skink-agent 0.2.0\n"
        self.replies = {}
        self.updates = []
        self.lock = threading.Condition()
        self.next = 0
        threading.Thread(target=self.read, daemon=True).start()

    def write(self, msg):
        print(json.dumps(msg), file=self.p.stdin, flush=True)

    def read(self):
        for line in self.p.stdout:
            assert KEY not in line and PAGE not in line
            msg = json.loads(line)
            with self.lock:
                if "id" in msg and "method" not in msg:
                    self.replies[msg["id"]] = msg
                elif msg.get("method") == "session/update":
                    self.updates.append(msg["params"]["update"])
                self.lock.notify_all()

    def send(self, method, params):
        self.next += 1
        self.write({"jsonrpc": "2.0", "id": self.next, "method": method, "params": params})
        return self.next

    def wait(self, request, timeout=10):
        with self.lock:
            assert self.lock.wait_for(lambda: request in self.replies, timeout), request
            return self.replies.pop(request)

    def rpc(self, method, params, timeout=10):
        return self.wait(self.send(method, params), timeout)


def frame_update(agent, sid, text):
    with agent.lock:
        agent.updates.clear()
    reply = agent.rpc("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": text}]})
    assert reply["result"]["stopReason"] == "end_turn", reply
    with agent.lock:
        done = [u for u in agent.updates if u["sessionUpdate"] == "tool_call_update"
                and u.get("status") in ("completed", "failed")]
    assert len(done) == 1, agent.updates
    return done[0]


def main(server, store):
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    agent = Agent(base, store)
    try:
        sid = agent.rpc("session/new", {"cwd": store, "mcpServers": [pages]})["result"]["sessionId"]

        # Routing comes only from the browser's tool list.
        update = frame_update(agent, sid, "read")
        assert update["_meta"] == {"goose": {"mcpApp": {
            "resourceUri": URI, "extensionName": SITE,
            "toolName": "reader", "toolNameIsActual": True}}}, update
        assert update["rawOutput"] == {"page": 2}, update
        assert update["content"] == [{"type": "content", "content": {"type": "text", "text": "page 2"}}], update
        # Structured output reaches the frame only in the shape MCP defines.
        update = frame_update(agent, sid, "listy")
        assert update["_meta"]["goose"]["mcpApp"]["toolName"] == "listy" and "rawOutput" not in update, update
        # A block of an odd type doesn't stop the model reading the text.
        assert update["content"] == [{"type": "content", "content": {"type": "text", "text": "list"}}], update
        for text in ("plain", "external", "foreign", "spoof", "broken", "open"):
            update = frame_update(agent, sid, text)
            # Only the agent's own wording for a step, never a frame.
            meta = {"skink": {"step": "Opened a page"}} if text == "open" else None
            assert update.get("_meta") == meta and "rawOutput" not in update, (text, update)
        model_calls = [m for m in server.pages if m["method"] == "tools/call"]
        assert all("_meta" not in m["params"] for m in model_calls), model_calls

        # The renderer's app RPCs see the linked site's tools under its key.
        # The browser knows the list is a frame's, so the model's stays put.
        server.pages.clear()
        listed = agent.rpc("_goose/unstable/tools/list", {"sessionId": sid})["result"]["tools"]
        assert [m["params"] for m in server.pages] == [{"_meta": {"skink/frame": True}}], server.pages
        assert [t["name"] for t in listed] == [
            SITE + "__reader", SITE + "__next_page", SITE + "__external", SITE + "__broken", SITE + "__listy"], listed
        assert all(t["inputSchema"] == {"type": "object"} and t["parameters"] == [] for t in listed)

        server.pages.clear()
        call = {"sessionId": sid, "extensionName": SITE, "name": SITE + "__next_page",
                "arguments": {"page": 2}}
        result = agent.rpc("_goose/unstable/tools/call", call)["result"]
        assert result["content"][1]["type"] == "resource", result
        assert result["structuredContent"] == {"page": 2} and result["isError"] is False
        assert "_meta" not in result, result
        assert server.pages == [{"jsonrpc": "2.0", "id": server.pages[0]["id"], "method": "tools/call",
                                 "params": {"name": "linked__next_page", "arguments": {"page": 2},
                                            "_meta": {"skink/frame": SITE}}}], server.pages

        read = {"sessionId": sid, "extensionName": SITE, "uri": URI}
        contents = agent.rpc("_goose/unstable/resources/read", read)["result"]["result"]["contents"]
        assert len(contents) == 1 and contents[0]["text"] == HTML and contents[0]["uri"] == URI, contents
        assert server.pages[-1]["params"] == {"uri": URI, "_meta": {"skink/frame": SITE}}

        # Nothing outside the linked site's own tools and ui:// resources.
        server.pages.clear()
        for method, params in [
            ("_goose/unstable/tools/call", dict(call, name="weather__next_page")),
            # Another site's key of the same length is still another site.
            ("_goose/unstable/tools/call", dict(call, name=SITE.replace("9999", "8888") + "__next_page")),
            ("_goose/unstable/tools/call", dict(call, name=SITE + "__")),
            ("_goose/unstable/tools/call", dict(call, name=SITE + "__a/b")),
            ("_goose/unstable/tools/call", dict(call, extensionName="weather", name="weather__x")),
            ("_goose/unstable/tools/call", dict(call, sessionId="missing")),
            ("_goose/unstable/tools/call", dict(call, arguments=[])),
            ("_goose/unstable/resources/read", dict(read, uri="https://evil.example/app")),
            ("_goose/unstable/resources/read", dict(read, extensionName="weather")),
            ("_goose/unstable/tools/list", {"sessionId": "missing"}),
        ]:
            assert "error" in agent.rpc(method, params), (method, params)
        assert server.pages == [], server.pages

        # A slow frame call must not hold the chat, and shutdown must not
        # wait for it.
        slow = [agent.send("_goose/unstable/tools/call", dict(call, name=SITE + "__slow"))
                for _ in range(8)]
        deadline = time.monotonic() + 10
        while server.slow < 8 and time.monotonic() < deadline:
            time.sleep(0.05)
        assert server.slow == 8
        # A frame that floods the agent is refused, not queued.
        assert "error" in agent.rpc("_goose/unstable/tools/call", dict(call, name=SITE + "__slow"))
        assert server.slow == 8
        assert "result" in agent.rpc("session/list", {}, timeout=5)
        assert frame_update(agent, sid, "plain")["status"] == "completed"
        started = time.monotonic()
        agent.p.stdin.close()
        assert agent.p.wait(timeout=8) == 0
        assert time.monotonic() - started < 8
        assert all(s not in agent.replies or "error" in agent.replies[s] for s in slow)
        # The browser hears that each frame call ended, so a pending
        # approval for it can be withdrawn.
        slow_ids = {m["id"] for m in server.pages
                    if m["method"] == "tools/call" and m["params"]["name"] == "linked__slow"}
        cancelled = {m["params"]["requestId"] for m in server.pages
                     if m["method"] == "notifications/cancelled"}
        assert len(slow_ids) == 8 and slow_ids <= cancelled, (slow_ids, cancelled)
    finally:
        server.release.set()
        if agent.p.poll() is None:
            agent.p.kill()
        assert KEY not in agent.p.stderr.read()

    # Without the browser there is no relay to check a frame against.
    server.pages.clear()
    agent = Agent(base, store, mode="acp")
    try:
        sid = agent.rpc("session/new", {"cwd": store, "mcpServers": [pages]})["result"]["sessionId"]
        assert agent.rpc("_goose/unstable/tools/list", {"sessionId": sid})["result"] == {"tools": []}
        assert "error" in agent.rpc("_goose/unstable/tools/call", dict(call, sessionId=sid))
        assert "error" in agent.rpc("_goose/unstable/resources/read", dict(read, sessionId=sid))
        assert not [m for m in server.pages if m["method"] != "tools/list"], server.pages
    finally:
        agent.p.stdin.close()
        assert agent.p.wait(timeout=8) == 0


class Server(ThreadingHTTPServer):
    # Eight frame calls connect at once; Windows refuses past the backlog.
    request_queue_size = 64


with (
    tempfile.TemporaryDirectory() as store,
    Server(("127.0.0.1", 0), Fixture) as server,
):
    server.pages = []
    server.slow = 0
    server.lock = threading.Lock()
    server.release = threading.Event()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        main(server, store)
        print("PASS frame routing, app tool and resource RPCs, refusals and shutdown")
    finally:
        server.shutdown()
