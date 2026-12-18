"""Exercise actual approval and dispatch across a restart with scripted generation."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import time
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

calls = []


def send(**msg):
    print(json.dumps(dict(jsonrpc="2.0", **msg)), file=proc.stdin, flush=True)

def rpc(method, **params):
    send(id=1, method=method, params=params)
    for line in proc.stdout:
        msg = json.loads(line)
        if msg.get("id") == 1:
            return msg
        if msg.get("id") == 2:
            assert msg["result"]["stopReason"] == "end_turn"
            continue
        if msg["method"] == "session/request_permission":
            approvals.append(msg["id"])
            if len(approvals) == 1:
                send(id=msg["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
            elif load:
                send(id=msg["id"], error=dict(code=-32601, message="Unavailable"))
            else:
                send(id=msg["id"], result=dict(outcome=dict(outcome="selected", optionId="deny")))
        elif msg["method"] == "_skink/recalled":
            send(id=msg["id"], error=dict(code=-32601, message="Unavailable"))
    raise AssertionError("agent disconnected")

class Server(BaseHTTPRequestHandler):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if request["method"] == "tools/list":
            result = dict(tools=[dict(name="webpane_open", inputSchema=dict(type="object"))])
        else:
            calls.append(request["params"]["name"])
            result = dict(content=[dict(type="text", text="ok")])
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps(dict(id=request["id"], result=result, jsonrpc="2.0")).encode())


with tempfile.TemporaryDirectory() as root, ThreadingHTTPServer(("127.0.0.1", 0), Server) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    pages = dict(name="pages", url=f"http://127.0.0.1:{server.server_port}/mcp",
                 headers=[dict(name="Authorization", value="Bearer fixture")])
    for mode in ("acp", "acp", "gecko"):
        load = (Path(root) / "chats.json").exists()
        with subprocess.Popen([sys.argv[1], mode, "local", root],
                              text=True, stdin=-1, stdout=-1) as proc:
            try:
                if mode == "gecko":
                    assert proc.stdout.readline().startswith("skink-agent ")
                approvals = []
                calls.clear()

                rpc("initialize", protocolVersion=1)
                if load:
                    rpc("session/load", sessionId=sid, cwd=root, mcpServers=[pages])
                else:
                    sid = rpc("session/new", cwd=root, mcpServers=[pages])["result"]["sessionId"]
                prompt = [dict(type="text", text="Open the page.")]
                if not load:
                    prompt.insert(0, dict(type="resource", annotations=dict(audience=["assistant"]),
                                          resource=dict(uri="skink-memory://recall/0",
                                                        mimeType="text/plain", text="hidden-canary")))
                reply = rpc("session/prompt", sessionId=sid, prompt=prompt)
                if mode == "gecko":
                    assert "error" in reply and not calls
                else:
                    assert reply["result"]["stopReason"] == "end_turn"
                    assert len(set(approvals)) == 2 and calls == ["webpane_open"], (approvals, calls)
                assert "hidden-canary" not in (Path(root) / "chats.json").read_text()
            finally:
                proc.stdin.close()
    server.shutdown()


# Interrupt a hung retain. The next process must see durable opt-out.
with tempfile.TemporaryDirectory() as root:
    runtime = Path(root) / "runtime"
    child = runtime / "python/bin/python3.12"
    child.parent.mkdir(parents=True)
    child.write_text(f"#!{sys.executable}\n" + Path(__file__).with_name("memory_child.py").read_text())
    child.chmod(0o700)
    env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(runtime))
    with subprocess.Popen([sys.argv[1], "gecko", "local", root], text=True, env=env,
                          stdin=-1, stdout=-1) as proc:
        try:
            assert proc.stdout.readline().startswith("skink-agent ")
            control = "_skink/memory"
            rpc("initialize", protocolVersion=1)
            assert "result" in rpc(control, action="enable")
            sid = rpc("session/new", cwd=root, mcpServers=[])["result"]["sessionId"]
            send(id=2, method="session/prompt", params=dict(sessionId=sid, _meta=dict(skinkTyped=True),
                 prompt=[dict(type="text", text="待" * 1400),
                         dict(type="text", text="private", annotations=dict(audience=["assistant"]))]))
            receipt = Path(root) / "memory/pending"
            deadline = time.monotonic() + 5
            while not receipt.exists():
                assert time.monotonic() < deadline, "retain did not start"
                time.sleep(0.01)
            assert receipt.read_text() == "待" * 1400
            assert "result" in rpc(control, action="disable")
            assert not (Path(root) / "memory-enabled").exists()
            assert not rpc(control, action="status")["result"]["enabled"]
        finally:
            proc.stdin.close()
