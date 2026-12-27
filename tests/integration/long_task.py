"""Load more than a context of saved turns, then continue twice with a real GGUF."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

binary, model = sys.argv[1:]
at = "2026-01-01T12:00:00Z"
sid = "native-1"
# Alternating digits and letters use at least one token per pair on both
# test models. Keep the recent half small even on the CPU build.
turns = [{"user": "7a" * 2048, "assistant": "8b" * 2048} for _ in range(9)]
turns += [{"user": "Hello", "assistant": "Hello"} for _ in range(9)]


def rpc(index, method, **params):
    print(json.dumps({"jsonrpc": "2.0", "id": index, "method": method, "params": params}),
          file=proc.stdin, flush=True)
    replies = []
    for line in proc.stdout:
        msg = json.loads(line)
        if msg.get("method") == "session/update":
            update = msg["params"]["update"]
            if update["sessionUpdate"] == "agent_message_chunk":
                replies.append(update["content"]["text"])
        if msg.get("id") == index:
            assert "result" in msg, msg
            return replies
    raise AssertionError("agent disconnected")


with tempfile.TemporaryDirectory() as directory:
    store = Path(directory)
    (store / "tasks").mkdir()
    log = store / "tasks" / (sid + ".jsonl")
    lines = [{"type": "task", "version": 1, "identifier": "01900000-0000-7000-8000-000000000001",
              "created_at": at, "provenance": {"providerId": "native", "modelId": "local"}}]
    for turn in turns:
        lines.extend([{"type": "turn_start", "question": turn["user"]},
                      {"type": "text", "text": turn["assistant"]},
                      {"type": "turn_end", "stopReason": "end_turn"}])
    for seq, line in enumerate(lines[1:], 1):
        line.update(seq=seq, at=at)
    original = "".join(json.dumps(line) + "\n" for line in lines)
    log.write_text(original)
    history = store / "chats.json"
    history.write_text(json.dumps({sid: {"cwd": directory, "title": sid, "createdAt": at,
                                         "updatedAt": at, "started": True, "turns": turns}}))
    (store / "chat-sequence").write_text("1")
    with subprocess.Popen([binary, "acp", model, directory], stdin=-1, stdout=-1, text=True) as proc:
        try:
            rpc(1, "initialize", protocolVersion=1)
            replay = rpc(2, "session/load", sessionId=sid, cwd=directory, mcpServers=[])
            assert replay == [turn["assistant"] for turn in turns]
            for index, word in enumerate(("marigold", "violet"), 3):
                reply = rpc(index, "session/prompt", sessionId=sid, prompt=[
                    {"type": "text", "text": f"Repeat the word {word} and nothing else."}])
                assert word in "".join(reply).lower(), reply
        finally:
            proc.stdin.close()
            assert proc.wait(15) == 0
    assert log.read_text().startswith(original)
    saved = json.loads(history.read_text())[sid]["turns"]
    assert saved[:-2] == turns
