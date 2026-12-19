"""Consecutive Codex turns continue one thread and send only new messages."""

import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

binary = Path(sys.argv[1]).resolve()
fixture = binary.parent / "fixture"
PAGE = "test-only-page-token"
if hasattr(signal, "alarm"):
    signal.alarm(60)


class Pages(BaseHTTPRequestHandler):
    """A page-tools server whose tool list the test can change between turns."""

    names = ["webpane_read"]

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert self.headers.get("Authorization") == "Bearer " + PAGE
        result = {}
        if request.get("method") == "tools/list":
            result = {
                "tools": [
                    {"name": name, "description": name, "inputSchema": {"type": "object"}}
                    for name in Pages.names
                ]
            }
        self.send_response(200)
        self.end_headers()
        self.wfile.write(
            json.dumps({"jsonrpc": "2.0", "id": request.get("id"), "result": result}).encode()
        )


def rpc(proc, index, method, **params):
    message = {"jsonrpc": "2.0", "id": index, "method": method, "params": params}
    print(json.dumps(message), file=proc.stdin, flush=True)
    for line in proc.stdout:
        reply = json.loads(line)
        if reply.get("id") == index and "method" not in reply:
            assert "result" in reply, reply
            return reply["result"]
    raise RuntimeError("agent disconnected")


server = ThreadingHTTPServer(("127.0.0.1", 0), Pages)
threading.Thread(target=server.serve_forever, daemon=True).start()
pages = {
    "name": "pages",
    "url": f"http://127.0.0.1:{server.server_port}/mcp",
    "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}],
}

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    store = root / "store"
    env = {
        **{k: os.environ[k] for k in ("SystemRoot", "TEMP", "TMP") if k in os.environ},
        "PATH": str(fixture),
        "HOME": str(root),
        "USERPROFILE": str(root),
        "ACCOUNT": "chatgpt",
        "CONFIG": json.dumps({"mcp_servers": {}}),
    }
    with subprocess.Popen(
        [binary, "acp", "--codex", store], stdin=-1, stdout=-1, text=True, env=env
    ) as proc:
        try:
            rpc(proc, 1, "initialize", protocolVersion=1)
            sid = rpc(proc, 2, "session/new", cwd=str(store), mcpServers=[pages])["sessionId"]
            for index, text in enumerate(["first", "second", "third"], 3):
                if text == "third":
                    Pages.names = ["webpane_read", "web_search"]
                result = rpc(
                    proc, index, "session/prompt", sessionId=sid,
                    prompt=[{"type": "text", "text": text}],
                )
                assert result["stopReason"] == "end_turn", result
        finally:
            proc.stdin.close()
            assert proc.wait(10) == 0
    server.shutdown()

    workspace = store / "codex" / "workspace"
    calls = (workspace / "calls").read_text().splitlines()
    inputs = [json.loads(line) for line in (workspace / "inputs").read_text().splitlines()]
    assert len(inputs) == 3, inputs
    first, second, third = (turn["messages"] for turn in inputs)
    # Remote turns carry no local-only hint, so history matches what was sent.
    assert first[-1] == {"role": "user", "content": "first"}, first[-1]
    assert calls.count("thread/start") == 1, calls

    def tools(turn):
        return [t["function"]["name"] for t in turn.get("tools", [])]

    assert tools(inputs[0]) == ["pages__webpane_read"], inputs[0]
    assert "tools" not in inputs[1], "an unchanged tool list is sent once"
    assert second == [{"role": "user", "content": "second"}], second
    # A changed tool list is sent again, still on the same thread.
    assert tools(inputs[2]) == ["pages__webpane_read", "pages__web_search"], inputs[2]
    assert third == [{"role": "user", "content": "third"}], third
print("PASS consecutive Codex turns reuse one thread and send only new messages")
