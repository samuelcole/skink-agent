"""Exercise the real binary and an installed GGUF or signed-in Codex CLI without a browser or relay."""

import json
import os
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

binary, model = sys.argv[1:]
if hasattr(signal, "alarm"):
    signal.alarm(180)


def write(method, params, index=None):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if index is not None:
        message["id"] = index
    print(json.dumps(message), file=proc.stdin, flush=True)


def rpc(index, method, cancel=False, **params):
    write(method, params, index)
    chunks = []
    for line in proc.stdout:
        message = json.loads(line)
        assert message["jsonrpc"] == "2.0"
        if message.get("method") == "session/update":
            update = message["params"]["update"]
            chunks.append(update["content"]["text"])
            if cancel and len(chunks) == 1:
                write("session/cancel", {"sessionId": params["sessionId"]})
        if message.get("id") == index:
            return message["result"], chunks
    raise RuntimeError("agent disconnected")


with tempfile.TemporaryDirectory() as root:
    store = Path(root, "unopened")
    requests = [
        {"jsonrpc": "2.0", "id": i, "method": method, "params": {}}
        for i, method in enumerate(
            [
                "_goose/unstable/defaults/read",
                "_goose/unstable/providers/list",
                "session/new",
            ]
        )
    ]
    run = subprocess.run(
        [binary, "acp", "--setup", store],
        input="".join(json.dumps(req) + "\n" for req in requests),
        capture_output=True,
        text=True,
        check=True,
        timeout=5,
    )
    defaults, providers, chat = map(json.loads, run.stdout.splitlines())
    assert defaults["result"] == {}
    assert providers["result"] == {"entries": []}
    assert "error" in chat and not store.exists()


with tempfile.TemporaryDirectory() as store:
    sid = None
    other = (
        Path(store, "chats.json")
        if model == "--codex"
        else Path(store, "codex", "chats.json")
    )
    other.parent.mkdir(exist_ok=True)
    other.write_text('{"unrelated":"untouched"}')
    for restart in (False, True):
        with subprocess.Popen(
            [binary, "acp", model, store], stdin=-1, stdout=-1, text=True
        ) as proc:
            try:
                init = rpc(1, "initialize", protocolVersion=1)[0]
                assert init["protocolVersion"] == 1
                assert init["agentInfo"]["version"] == "0.2.0"
                defaults = rpc(10, "_goose/unstable/defaults/read")[0]
                entries = rpc(11, "_goose/unstable/providers/list")[0]["entries"]
                (provider,) = entries
                remote = model == "--codex"
                expected = "codex" if remote else "native"
                assert provider["providerId"] == expected
                assert provider["providerName"] == ("Codex" if remote else "Local GGUF")
                assert (
                    provider["defaultModel"]
                    and provider["available"]
                    and provider["configured"]
                )
                assert defaults == {
                    "providerId": expected,
                    "modelId": provider["defaultModel"],
                }
                if restart:
                    sessions = rpc(2, "session/list", cwd=store)[0]["sessions"]
                    assert [s["sessionId"] for s in sessions] == [sid]
                    metadata = sessions[0]["_meta"]
                    assert all(metadata[k] == v for k, v in defaults.items())
                    _, replay = rpc(
                        3, "session/load", cwd=store, sessionId=sid, mcpServers=[]
                    )
                    assert len(replay) == 2 and "marigold" in replay[-1].lower()
                else:
                    sid = rpc(2, "session/new", cwd=store, mcpServers=[])[0][
                        "sessionId"
                    ]
                    assert sid == expected + "-1"
                    result, chunks = rpc(
                        3,
                        "session/prompt",
                        cancel=True,
                        sessionId=sid,
                        prompt=[
                            {"type": "text", "text": "Count from 1 to 500 in words."}
                        ],
                    )
                    assert chunks and result["stopReason"] == "cancelled"
                    result, chunks = rpc(
                        4,
                        "session/prompt",
                        sessionId=sid,
                        prompt=[
                            {
                                "type": "text",
                                "text": "Repeat the word marigold and nothing else.",
                            }
                        ],
                    )
                    assert (
                        result["stopReason"] == "end_turn"
                        and "marigold" in "".join(chunks).lower()
                    )
            finally:
                proc.stdin.close()
                assert proc.wait(10) == 0
    history = Path(store, "codex" if model == "--codex" else "", "chats.json")
    if os.name == "nt":
        powershell = Path(
            os.environ["SystemRoot"], "System32/WindowsPowerShell/v1.0/powershell.exe"
        )
        subprocess.run(
            [
                powershell,
                "-NoProfile",
                "-NonInteractive",
                "-Command",
                """$acl = Get-Acl -LiteralPath $env:CHAT_FILE
             $rules = $acl.GetAccessRules($true, $true, [System.Security.Principal.SecurityIdentifier])
             if (!$acl.AreAccessRulesProtected -or $rules.Count -ne 1 -or $rules[0].IdentityReference.Value -ne 'S-1-3-4') {exit 1}""",
            ],
            env=dict(os.environ, CHAT_FILE=str(history)),
            check=True,
            timeout=15,
        )
    else:
        assert history.stat().st_mode & 0o077 == 0
    assert other.read_text() == '{"unrelated":"untouched"}'
print("PASS ACP initialize, stream, cancel, follow-up, process exit, list and replay")

with tempfile.TemporaryDirectory() as store:
    directory = Path(store, "codex") if model == "--codex" else Path(store)
    directory.mkdir(exist_ok=True)
    (directory / "chats.json").write_text('{"text":"private-marker')
    failed = subprocess.run(
        [binary, "acp", model, store], capture_output=True, timeout=10, check=False
    )
    assert failed.returncode and b"private-marker" not in failed.stderr
