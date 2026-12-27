"""A worker for memory that can't be started mustn't leave later requests waiting for it."""
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time

from memory_runtime import make_runtime

CONTROL = "_skink/memory"


def listen(out, lines):
    try:
        for line in out:
            lines.put(json.loads(line))
    except ValueError:
        pass  # closed at the end of the check


def check(started_first, why):
    with tempfile.TemporaryDirectory() as root:
        root = Path(root)
        runtime, blocked = root / "runtime", root / "no-worker"
        make_runtime(runtime, Path(__file__).with_name("memory_child.py").read_text(encoding="utf-8"))
        (root / "memory").mkdir()
        env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(runtime), SKINK_TEST_MEMORY_THREAD=str(blocked))
        with subprocess.Popen([sys.argv[1], "gecko", "local", str(root)], encoding="utf-8", env=env,
                              stdin=-1, stdout=-1) as proc:
            lines, replies = queue.Queue(), []
            assert proc.stdout.readline().startswith("skink-agent ")
            threading.Thread(target=listen, args=(proc.stdout, lines), daemon=True).start()

            def rpc(number, method, wait=10, **params):
                print(json.dumps(dict(jsonrpc="2.0", id=number, method=method, params=params)), file=proc.stdin, flush=True)
                deadline = time.monotonic() + wait
                while not any(m["id"] == number for m in replies):
                    try:
                        read(deadline - time.monotonic())
                    except queue.Empty:
                        raise AssertionError(f"no answer to request {number}, {method} {params.get('action', '')}") from None
                return next(m for m in replies if m["id"] == number)

            def read(wait):
                m = lines.get(timeout=max(wait, 0))
                if "id" in m and "method" not in m:
                    replies.append(m)

            try:
                rpc(1, "initialize", protocolVersion=1)
                assert "result" in rpc(2, CONTROL, action="enable")
                if started_first:
                    assert "result" in rpc(3, CONTROL, action="connect")
                sid = rpc(4, "session/new", cwd=str(root), mcpServers=[])["result"]["sessionId"]
                ask = dict(action="call", name="recall", arguments=dict(query="ferns")) if started_first else dict(action="connect")
                blocked.write_text(why)
                # The last worker can still be at it, and answers what comes meanwhile.
                deadline = time.monotonic() + 10
                for number in range(100, 1000):
                    if "error" in rpc(number, CONTROL, **ask):
                        break
                    assert time.monotonic() < deadline, "a worker could still be started"
                    time.sleep(.05)
                # What's said meanwhile gets its answer, and is saved once a worker starts.
                said = rpc(6, "session/prompt", sessionId=sid, _meta=dict(skinkTyped=True),
                           prompt=[dict(type="text", text="My favourite fern is a maidenhair. SHOW")])
                assert said.get("result", {}).get("stopReason") == "end_turn", said
                blocked.unlink()
                assert "result" in rpc(7, CONTROL, **ask), replies[-1]
                records, deadline = root / "memory/records", time.monotonic() + 10
                while not (records.exists() and "maidenhair" in records.read_text(encoding="utf-8")):
                    assert time.monotonic() < deadline, "the message was never saved"
                    time.sleep(.05)
                try:
                    while True:
                        read(.5)
                except queue.Empty:
                    pass
                numbers = [m["id"] for m in replies]
                assert len(numbers) == len(set(numbers)), f"answered twice: {numbers}"
            finally:
                proc.stdin.close()


failed = 0
for name, started_first, why in (("before the service has started", False, ""), ("while it's running", True, ""),
                                 ("for lack of memory", False, "memory")):
    try:
        check(started_first, why)
        print("PASS: a worker that can't start", name)
    except AssertionError as problem:
        failed += 1
        print("FAIL: a worker that can't start", name + ":", problem)
sys.exit(failed)
