"""Exercise the running agent, its children and private store on all three OSes."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

import psutil

binary = Path(sys.argv[1]).resolve()
model = Path(sys.argv[2]).resolve()
fixture = binary.parent / "fixture"
assert (fixture / ("codex.exe" if os.name == "nt" else "codex")).is_file()


def exercise(root, source):
    store = root / "chat store 日本語"
    args = [binary, "gecko", source, store]
    env = dict(
        os.environ,
        HOME=str(root),
        USERPROFILE=str(root),
        PATH=str(fixture),
        ACCOUNT="chatgpt",
        CONFIG='{"mcp_servers":{}}',
    )
    remote = source == "--codex"
    subprocess.run(
        args, env=env, input=b"", capture_output=True, check=True, timeout=30
    )
    for forced in (True, False):
        with subprocess.Popen(
            args, stdin=-1, stdout=-1, env=env, text=True, encoding="utf-8"
        ) as proc:
            try:
                assert proc.stdout.readline() == "skink-agent 0.2.0\n"
                agent = psutil.Process(proc.pid)
                children = agent.children()
                assert len(children) == int(remote), children
                if sys.platform != "darwin":
                    assert not [
                        c
                        for c in agent.net_connections()
                        if c.status == psutil.CONN_LISTEN
                    ]
                rejected = subprocess.run(
                    args,
                    check=False,
                    input=b"",
                    capture_output=True,
                    env=env,
                    timeout=10,
                )
                assert rejected.returncode == 4, rejected
                assert rejected.stdout.split() == [b"skink-agent", b"in", b"use"]
                if forced:
                    proc.kill()
                else:
                    proc.stdin.close()
                code = proc.wait(10)
                assert (code != 0) == forced
                for child in children:
                    child.wait(10)
            finally:
                if proc.poll() is None:
                    proc.kill()
        if remote:
            assert (store / "codex/workspace/calls").is_file()


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    exercise(root, model)
    exercise(root, "--codex")
print("PASS Unicode store, concurrent access, forced exit, restart and shutdown")
