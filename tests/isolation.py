"""Exercise Codex startup without a network or user account."""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

fake = """#!/usr/bin/env python3
import json, os, sys
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    with open("calls", "a") as log:
        print(req["method"], file=log)
    result = {
        "initialize": {},
        "account/read": {"account": {"type": os.environ["ACCOUNT"]}},
        "config/read": {"config": json.loads(os.environ["CONFIG"])},
        "model/list": {"data": [{"model": "test", "isDefault": True}]},
    }[req["method"]]
    print(json.dumps({"id": req["id"], "result": result}), flush=True)
"""


def check(config, ready=False, account="chatgpt"):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        cli = root / "codex"
        cli.write_text(fake)
        cli.chmod(0o700)
        result = subprocess.run(
            [sys.argv[1], "gecko", "--codex", root / "store"],
            env={
                "PATH": directory + ":" + os.environ["PATH"],
                "HOME": directory,
                "ACCOUNT": account,
                "CONFIG": json.dumps(config),
            },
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
