"""Local memory follows the launcher-selected store across process restarts."""
import json
import os
import subprocess
import sys
import tempfile
from contextlib import contextmanager
from pathlib import Path

from memory_runtime import make_runtime

binary, model = sys.argv[1:]


@contextmanager
def start(mode, root, runtime):
    env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(runtime), CANARY="not for child")
    with subprocess.Popen([binary, mode, model, root], stdin=-1, stdout=-1,
                          encoding="utf-8", env=env) as proc:
        try:
            if mode == "gecko":
                assert proc.stdout.readline().strip() == "skink-agent 0.2.0"

            def rpc(method, **params):
                print(json.dumps(dict(id=1, jsonrpc="2.0", method=method, params=params)),
                      file=proc.stdin, flush=True)
                chunks = []
                for line in proc.stdout:
                    msg = json.loads(line)
                    if msg.get("id") == 1:
                        return msg, "".join(chunks)
                    if msg.get("method") == "session/update":
                        chunks.append(msg["params"]["update"]["content"]["text"])
                raise AssertionError("agent disconnected")

            assert "result" in rpc("initialize", protocolVersion=1)[0]
            yield rpc
        finally:
            proc.stdin.close()
            proc.wait(timeout=15)


def turn(rpc, text, **metadata):
    sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
    response, answer = rpc("session/prompt", sessionId=sid,
                           prompt=[dict(type="text", text=text)], _meta=metadata)
    assert response["result"]["stopReason"] == "end_turn"
    return sid, answer


# A path that isn't ASCII and has a space, like a Windows user's own folder can.
with tempfile.TemporaryDirectory(prefix="skink 待 ") as tmp:
    base = Path(tmp)
    root = base / "one"
    runtime = base / "runtime"
    make_runtime(runtime, Path(__file__).with_name("memory_child.py").read_text(encoding="utf-8"))
    records = root / "memory/records"
    control = "_skink/memory"
    marker = "zircon-larch-731"
    question = "What wood do I prefer for bookshelves? Give the exact name including the number."
    with start("acp", root, runtime) as rpc:
        for action in ("enable", "call", "connect", "import", "disable"):
            assert "error" in rpc(control, action=action)[0]
        assert not (root / "memory-enabled").exists()
    with start("gecko", root, runtime) as rpc:
        assert not rpc(control, action="status")[0]["result"]["enabled"]
        assert "result" in rpc(control, action="enable")[0]
        assert "result" in rpc(control, action="connect")[0]
        sid, _ = turn(rpc, f"I prefer {marker} bookshelves. Answer OK.", skinkTyped=True)
        fact, = json.loads(records.read_text())
        assert fact["provenance"]["chat_id"] == sid
        assert fact["provenance"]["source"] == "user_turn"
    with start("acp", root, runtime) as rpc:
        new, answer = turn(rpc, question)
        assert marker in answer.lower(), answer
        assert len(json.loads(records.read_text())) == 2
        transcript = json.loads((root / "chats.json").read_text())[new]["turns"]
        assert transcript[0]["user"] == question
    with start("gecko", root, runtime) as rpc:
        assert "result" in rpc(control, action="call", name="delete", arguments={"query":marker})[0]
        assert marker not in records.read_text()
        assert "result" in rpc(control, action="disable")[0]
        assert "error" in rpc(control, action="connect")[0]
    with start("gecko", base / "two", runtime) as rpc:
        assert not rpc(control, action="status")[0]["result"]["enabled"]
