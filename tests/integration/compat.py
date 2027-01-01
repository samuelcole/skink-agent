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
    agent_chunks = 0
    for line in proc.stdout:
        message = json.loads(line)
        assert message["jsonrpc"] == "2.0"
        if message.get("method") == "session/update":
            update = message["params"]["update"]
            chunks.append(update["content"]["text"])
            # A live turn now also streams its own question as a
            # user_message_chunk (so a client watching the same task from
            # elsewhere sees it too), so cancel on the first real *agent*
            # chunk, not just the first update of any kind.
            if update["sessionUpdate"] == "agent_message_chunk":
                agent_chunks += 1
                if cancel and agent_chunks == 1:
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
        env = os.environ.copy()
        if not restart and model != "--codex":
            # Even a one-chunk reply must still be in flight when we cancel.
            env["SKINK_TEST_WAIT_FOR_CANCEL"] = "1"
        with subprocess.Popen(
            [binary, "acp", model, store], stdin=-1, stdout=-1, text=True, env=env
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
                    # The cancelled turn is now recorded too: its question
                    # and the real text streamed before the cutoff replay
                    # ahead of the later marigold turn, with the note live
                    # never streamed right after that text.
                    assert len(replay) == 5
                    assert "count from 1 to 500" in replay[0].lower()
                    assert replay[1] == partial
                    assert replay[2] == "\n\n[Cancelled before finishing.]"
                    assert "marigold" in replay[-1].lower()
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
                    partial = "".join(chunks[1:])  # skip the echoed question
                    assert partial and result["stopReason"] == "cancelled", (
                        result, chunks
                    )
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
                        and "marigold" in "".join(chunks[1:]).lower()
                    )
            finally:
                proc.stdin.close()
                assert proc.wait(10) == 0
    history = Path(store, "codex" if model == "--codex" else "", "chats.json")
    if os.name == "nt":
        import win32security as security

        descriptor = security.GetFileSecurity(
            str(history), security.DACL_SECURITY_INFORMATION
        )
        control, _ = descriptor.GetSecurityDescriptorControl()
        assert control & security.SE_DACL_PROTECTED, (
            "chat file must block inherited permissions"
        )
        acl = descriptor.GetSecurityDescriptorDacl()
        assert acl is not None and acl.GetAceCount() == 1
        (kind, flags), mask, identity = acl.GetAce(0)
        assert kind == security.ACCESS_ALLOWED_ACE_TYPE and flags == 0
        assert security.ConvertSidToStringSid(identity) == "S-1-3-4"  # OWNER RIGHTS
        assert mask == 0x1F01FF  # FILE_ALL_ACCESS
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
