"""Exercise Codex startup without a network or user account."""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

binary = Path(sys.argv[1]).resolve()
fixture = binary.parent / "fixture"
assert (fixture / ("codex.exe" if os.name == "nt" else "codex")).is_file()


def environment(root, config, account="chatgpt"):
    return {
        **{k: os.environ[k] for k in ("SystemRoot", "TEMP", "TMP") if k in os.environ},
        "PATH": str(fixture),
        "HOME": str(root),
        "USERPROFILE": str(root),
        "ACCOUNT": account,
        "CONFIG": json.dumps(config),
    }


def check(config, ready=False, account="chatgpt"):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        result = subprocess.run(
            [binary, "gecko", "--codex", root / "store"],
            env=environment(root, config, account),
            input="",
            text=True,
            capture_output=True,
            check=False,
            timeout=8,
        )
        calls = (root / "store/codex/workspace/calls").read_text().splitlines()
        assert ("model/list" in calls) == ready, (config, calls)
        assert (result.returncode == 0) == ready, result.stderr
        assert result.stdout == ("skink-agent 0.2.0\n" if ready else "")


check({})
check({"mcp_servers": None})
check({"mcp_servers": []})
check({"mcp_servers": {"demo": {}}})
check({"mcp_servers": {"demo": {"enabled": True}}})
check({"mcp_servers": {}}, account="apiKey")
check({"mcp_servers": {}}, ready=True)
check({"mcp_servers": {"demo": {"enabled": False}}}, ready=True)

# Unknown provider flags must fail before opening a store or launching a worker.
with tempfile.TemporaryDirectory() as root:
    store = Path(root, "store")
    result = subprocess.run(
        [sys.argv[1], "gecko", "--unknown", store],
        input="",
        text=True,
        capture_output=True,
        timeout=5,
        check=False,
    )
    assert result.returncode and not result.stdout and not store.exists()

with tempfile.TemporaryDirectory() as home:
    subprocess.run(
        [sys.executable, Path(__file__).with_name("compat.py"), binary, "--codex"],
        env=environment(home, {"mcp_servers": {}}),
        check=True,
        timeout=45,
    )

if os.name == "posix":
    import fcntl

    with (
        tempfile.TemporaryDirectory() as directory,
        tempfile.TemporaryFile() as private,
    ):
        root = Path(directory)
        env = environment(root, {"mcp_servers": {}})
        fd = fcntl.fcntl(private, fcntl.F_DUPFD, 64)
        try:
            env["SENTINEL_FD"] = str(fd)
            subprocess.run(
                [binary, "gecko", "--codex", root / "store"],
                pass_fds=(fd,),
                input=b"",
                env=env,
                check=True,
                timeout=10,
            )
        finally:
            os.close(fd)
        # The app tells someone that Skink is already open from these words.
        with open(root / "store/codex/chats.json.lock") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            for mode, out in (("gecko", b"skink-agent in use\n"), ("acp", b"")):
                busy = subprocess.run(
                    [binary, mode, "--codex", root / "store"],
                    input=b"",
                    env={k: v for k, v in env.items() if k != "SENTINEL_FD"},
                    capture_output=True,
                    check=False,
                    timeout=10,
                )
                assert (busy.returncode, busy.stdout) == (4, out), busy
                assert str(root).encode() not in busy.stderr, busy
        (root / "codex").write_text("not executable")
        env["PATH"] = os.pathsep.join([str(root), str(fixture)])
        del env["SENTINEL_FD"]
        subprocess.run(
            [binary, "gecko", "--codex", root / "store"],
            input=b"",
            env=env,
            check=True,
            timeout=10,
        )
