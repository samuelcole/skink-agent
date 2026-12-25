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
    calls = []

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert self.headers.get("Authorization") == "Bearer " + PAGE
        result = {}
        if request.get("method") == "tools/call":
            Pages.calls.append(request["params"]["name"])
            result = {"content": [{"type": "text", "text": "The page."}]}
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


def rpc(proc, index, method, said=None, **params):
    message = {"jsonrpc": "2.0", "id": index, "method": method, "params": params}
    print(json.dumps(message), file=proc.stdin, flush=True)
    for line in proc.stdout:
        reply = json.loads(line)
        update = reply.get("params", {}).get("update", {})
        if said is not None and update.get("sessionUpdate") == "agent_message_chunk":
            said.append(update["content"]["text"])
        if reply.get("id") == index and "method" not in reply:
            assert "result" in reply, reply
            return reply["result"]
    raise RuntimeError("agent disconnected")


def environment(root):
    return {
        **{k: os.environ[k] for k in ("SystemRoot", "TEMP", "TMP") if k in os.environ},
        "PATH": str(fixture),
        "HOME": str(root),
        "USERPROFILE": str(root),
        "ACCOUNT": "chatgpt",
        "CONFIG": json.dumps({"mcp_servers": {}}),
    }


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
    env = environment(root)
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
    # Outside the new UI there is no rule about searching.
    assert "from memory" not in json.dumps(inputs), inputs[0]
    # A changed tool list is sent again, still on the same thread.
    assert tools(inputs[2]) == ["pages__webpane_read", "pages__web_search"], inputs[2]
    assert third == [{"role": "user", "content": "third"}], third

# Words and an action in one reply: the words are shown, and the action runs, once.
# If it keeps doing that until the last step, the turn still ends in a sentence.
for ask, ends in (("Both", "marigold"), ("Both every time", "I couldn't finish that. Try asking again.")):
    Pages.names, Pages.calls = ["webpane_read"], []
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        store = root / "store"
        with subprocess.Popen(
            [binary, "acp", "--codex", store], stdin=-1, stdout=-1, text=True, env=environment(root)
        ) as proc:
            try:
                rpc(proc, 1, "initialize", protocolVersion=1)
                sid = rpc(proc, 2, "session/new", cwd=str(store), mcpServers=[pages])["sessionId"]
                said = []
                result = rpc(proc, 3, "session/prompt", said, sessionId=sid, prompt=[{"type": "text", "text": ask}])
            finally:
                proc.stdin.close()
                assert proc.wait(10) == 0
        said = "".join(said)
        assert result["stopReason"] == "end_turn", (ask, result)
        # Each reply's words are a paragraph of their own.
        words = said.split("\n\n")
        assert words[-1] == ends and len(words) > 1 and set(words[:-1]) == {"Let me read it."}, (ask, said)
        inputs = [json.loads(line) for line in (store / "codex" / "workspace" / "inputs").read_text().splitlines()]
        if ask == "Both":
            assert Pages.calls == ["webpane_read"], Pages.calls
            # The same thread goes on: only the tool's answer is new.
            assert [m["role"] for m in inputs[1]["messages"]] == ["tool"], inputs[1]
        else:
            assert 1 < len(Pages.calls) < len(inputs), (len(Pages.calls), len(inputs))

# In the new UI, ChatGPT gets the agent's search and the rule about using it.
Pages.names = ["webpane_open", "webpane_read", "webpane_point"]
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    store = root / "store"
    with subprocess.Popen(
        [binary, "gecko", "--codex", store], stdin=-1, stdout=-1, text=True, env=environment(root)
    ) as proc:
        try:
            assert proc.stdout.readline().startswith("skink-agent ")
            rpc(proc, 1, "initialize", protocolVersion=1)
            sid = rpc(proc, 2, "session/new", cwd=str(store), mcpServers=[pages])["sessionId"]
            rpc(proc, 3, "session/prompt", sessionId=sid, prompt=[{"type": "text", "text": "hours?"}])
        finally:
            proc.stdin.close()
            assert proc.wait(10) == 0
    server.shutdown()
    sent = json.loads((store / "codex" / "workspace" / "inputs").read_text().splitlines()[0])
    assert "pages__web_search" in [t["function"]["name"] for t in sent["tools"]], sent["tools"]
    assert "don't answer them from memory" in sent["messages"][0]["content"]
    assert sent["messages"][-1] == {"role": "user", "content": "hours?"}, sent["messages"][-1]
print("PASS consecutive Codex turns reuse one thread and send only new messages")
