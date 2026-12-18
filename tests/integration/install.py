"""Run the staged executable away from the build tree and toolchain."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

stage = tempfile.TemporaryDirectory()
prefix = Path(stage.name)
subprocess.run(
    [sys.argv[1], "--install", sys.argv[2], "--component", "Agent", "--prefix", prefix],
    check=True,
)
binary = prefix / "bin" / ("skink-agent.exe" if os.name == "nt" else "skink-agent")
assert not (binary.parent / "unrelated.dll").exists()
for path in prefix.rglob("*"):
    assert path in (binary, binary.parent) or (
        os.name == "nt"
        and path.parent == binary.parent
        and path.suffix.lower() == ".dll"
    ), path
with tempfile.TemporaryDirectory() as root:
    env = {k: os.environ[k] for k in ("SystemRoot", "TEMP", "TMP") if k in os.environ}
    env.update(PATH="", HOME=root, USERPROFILE=root)
    reply = subprocess.run(
        [binary, "gecko", "--setup", root],
        cwd=root,
        env=env,
        input="",
        capture_output=True,
        text=True,
        check=True,
        timeout=30,
    )
    assert reply.stdout == "skink-agent 0.2.0\n"

stage.cleanup()
