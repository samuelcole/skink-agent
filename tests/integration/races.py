"""Several shared agents started for one store at once, with different AIs: one
gets it, the others say so, and whoever starts after it's gone gets it."""
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
from pathlib import Path

binary, scripted = sys.argv[1:]
signal.alarm(100)
KEY = "test-only-" + "k" * 32
READY, TAKEN = "skink-agent 0.2.0\n", "skink-agent in use\n"


def start(root, ai, *source):
    # Every other one is the local AI, whose chats are in the store itself.
    if not source and ai % 2:
        source = ["local"]
    env = {**os.environ, "SKINK_SHARE_SOCKET": str(root / "run/agent")}
    proc = subprocess.Popen([scripted if source == ["local"] else binary, "gecko", *(source or ["--gateway"]), root / "store"], env=env, text=True,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if not source:
        # Nothing asks it anything, so nothing has to answer there. Each AI
        # keeps its chats in a folder of its own.
        config = {"api": f"http://127.0.0.1:9/{ai}/v1", "model": "stand-in", "key": "test-only"}
        proc.stdin.write(json.dumps(config) + "\n")
        proc.stdin.flush()
    return proc


def answers(root, proc):
    """It does what an agent does, for its own window and for another client."""
    def ask(lines, **params):
        lines.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": params}) + "\n")
        lines.flush()
    ask(proc.stdin, protocolVersion=1, _meta={"skink": {"severalTasks": True, "shareKey": KEY}})
    assert "result" in json.loads(proc.stdout.readline())
    with socket.socket(socket.AF_UNIX) as link:
        link.settimeout(10)
        link.connect(str(root / "run/agent"))
        lines = link.makefile("rw", encoding="utf-8")
        ask(lines, protocolVersion=1, _meta={"skink": {"key": KEY}})
        assert "result" in json.loads(lines.readline())


def refused(proc):
    said = proc.communicate(timeout=20)[0]
    assert (proc.returncode, said) == (4, TAKEN), (proc.returncode, said)


def leaves(proc):
    proc.communicate(timeout=20)
    assert proc.returncode == 0, proc.returncode


with tempfile.TemporaryDirectory(prefix="skink-", dir="/tmp") as folder:
    root = Path(folder)
    for round_ in range(6):
        # From the second round on, the last one was killed and left its socket.
        assert (root / "run/agent").exists() == (round_ > 0)
        procs = [start(root, ai) for ai in range(8)]
        said = [proc.stdout.readline() for proc in procs]
        assert sorted(said) == sorted([READY] + [TAKEN] * 7), said
        first = procs.pop(said.index(READY))
        for proc in procs:
            assert proc.wait(20) == 4, proc.returncode
        answers(root, first)
        # Another AI, or the same one, changes nothing.
        for ai in (0, 9):
            refused(start(root, ai))
        # Settings run beside it.
        leaves(start(root, 0, "--setup"))
        first.kill()
        first.wait()
    # The system lets go of a dead one's lock, so there's no wait and no cleaning up.
    # One that ends by itself leaves nothing in the way either.
    for ai in (2, 3, 4, 5):
        last = start(root, ai)
        assert last.stdout.readline() == READY, ai
        answers(root, last)
        refused(start(root, ai + 1))
        leaves(last)
        assert not (root / "run/agent").exists()
print("ok")
