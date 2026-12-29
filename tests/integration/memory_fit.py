"""Local models refuse to load into too little free memory, back off while the
machine is busy, and free themselves when idle."""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import psutil

from memory_runtime import make_runtime

MEMORY_NOTE = ("This Mac" if sys.platform == "darwin" else "This device") + " ran short of memory. Close some apps and try again."

binary, model = sys.argv[1:]
binary = Path(binary).resolve()
model = Path(model).resolve()
if hasattr(signal, "alarm"):
    signal.alarm(890)

GiB = 1024**3


def memory_state_file(root, available, pressured=False):
    path = root / "memory-state"
    path.write_text(f"{available} {1 if pressured else 0}\n")
    return path


def rpc_write(proc, method, params, index=None):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if index is not None:
        message["id"] = index
    print(json.dumps(message), file=proc.stdin, flush=True)


def rpc(proc, index, method, **params):
    rpc_write(proc, method, params, index)
    for line in proc.stdout:
        message = json.loads(line)
        if message.get("id") == index:
            return message
    raise RuntimeError("agent disconnected")


# 1. gecko startup refuses a model that doesn't fit in free memory, printing
# the memory line instead of the ready line and exiting 3.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 1 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    run = subprocess.run(
        [binary, "gecko", model, root / "store"],
        input=b"",
        capture_output=True,
        env=env,
        timeout=30,
    )
    assert run.returncode == 3, run
    out = run.stdout.decode()
    assert out.startswith("skink-agent memory "), out
    _, _, required_s, available_s = out.strip().split(" ")
    required, available = int(required_s), int(available_s)
    assert available == 1 * GiB, available
    assert required > available, (required, available)
    # The store itself still opens (and its directory still exists) before
    # the model load is attempted; only the model load is refused.
    assert not (root / "store" / "chats.json").exists()
print("PASS gecko refuses to load a model that doesn't fit in free memory")

# 2. acp startup reports the same refusal on stderr instead.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 1 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    run = subprocess.run(
        [binary, "acp", model, root / "store"],
        input=b"",
        capture_output=True,
        env=env,
        timeout=30,
    )
    assert run.returncode == 3, run
    assert not run.stdout, run.stdout
    assert b"GB" in run.stderr, run.stderr
print("PASS acp reports the same refusal on stderr")

# 3. Plenty of free memory: loads and reports the ready line as normal.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS a model that fits loads normally")

# 3b. The estimate itself is the boundary: learn the model's `required` from a
# refusal, then confirm one byte less refuses and exactly that much loads.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 1 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    probe = subprocess.run(
        [binary, "gecko", model, root / "store"],
        input=b"",
        capture_output=True,
        env=env,
        timeout=30,
    )
    assert probe.returncode == 3, probe
    required = int(probe.stdout.decode().split()[2])

    memory_state_file(root, required - 1)
    run = subprocess.run(
        [binary, "gecko", model, root / "store"],
        input=b"",
        capture_output=True,
        env=env,
        timeout=30,
    )
    assert run.returncode == 3, run

    memory_state_file(root, required)
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS the estimate is the boundary: one byte less refuses, exactly enough loads")

# 4. A request routed to the local model that doesn't fit in free memory fails
# with a JSON-RPC error carrying structured memory data, not a generic one.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    models = root / "models"
    models.mkdir()
    shutil.copy(model, models / "NVIDIA-Nemotron-3.5-Bolt-E4B-UD-Q4_K_XL.gguf")
    state = memory_state_file(root, 1 * GiB)
    fixture = binary.parent / "fixture"
    env = dict(
        os.environ,
        HOME=str(root),
        USERPROFILE=str(root),
        PATH=str(fixture),
        ACCOUNT="chatgpt",
        CONFIG='{"mcp_servers":{}}',
        SKINK_TEST_MEMORY_STATE=str(state),
    )
    with subprocess.Popen(
        [binary, "gecko", "--codex", root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            new = rpc(proc, 1, "session/new", cwd=str(root / "store"), mcpServers=[])
            sid = new["result"]["sessionId"]
            rpc_write(
                proc,
                "_skink/prompt",
                {
                    "sessionId": sid,
                    "route": "local",
                    "prompt": [{"type": "text", "text": "hello"}],
                },
                2,
            )
            reply = None
            for line in proc.stdout:
                message = json.loads(line)
                if message.get("id") == 2:
                    reply = message
                    break
            assert reply is not None and "error" in reply, reply
            data = reply["error"]["data"]
            assert data["reason"] == "memory", data
            assert data["available"] == 1 * GiB, data
            assert data["required"] > data["available"], data
            # The refusal came before the turn started; it still replays.
            rpc_write(
                proc,
                "session/load",
                {"sessionId": sid, "cwd": str(root / "store"), "mcpServers": []},
                3,
            )
            replay = []
            for line in proc.stdout:
                message = json.loads(line)
                if message.get("id") == 3:
                    break
                if message.get("method") == "session/update":
                    replay.append(message["params"]["update"]["content"]["text"])
            assert replay == [
                "hello",
                MEMORY_NOTE,
            ], replay
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS a local route that doesn't fit fails with structured memory data")

# 5. Idle for longer than the (test-shortened) timeout frees the model's
# memory, and the next turn transparently reloads it.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB)
    env = dict(
        os.environ,
        SKINK_TEST_MEMORY_STATE=str(state),
        SKINK_TEST_IDLE_SECONDS="2",
    )
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            agent = psutil.Process(proc.pid)
            sid = rpc(proc, 1, "session/new", cwd=str(root / "store"), mcpServers=[])[
                "result"
            ]["sessionId"]
            result = rpc(
                proc,
                2,
                "session/prompt",
                sessionId=sid,
                prompt=[
                    {"type": "text", "text": "Repeat the word marigold and nothing else."}
                ],
            )
            assert result["result"]["stopReason"] == "end_turn", result
            loaded_rss = agent.memory_info().rss
            time.sleep(4)  # past SKINK_TEST_IDLE_SECONDS and a few poll cycles
            unloaded_rss = agent.memory_info().rss
            assert unloaded_rss < loaded_rss - 50 * 1024 * 1024, (
                loaded_rss,
                unloaded_rss,
            )
            result = rpc(
                proc,
                3,
                "session/prompt",
                sessionId=sid,
                prompt=[
                    {"type": "text", "text": "Repeat the word marigold and nothing else."}
                ],
            )
            assert result["result"]["stopReason"] == "end_turn", result
            reloaded_rss = agent.memory_info().rss
            assert reloaded_rss > unloaded_rss + 50 * 1024 * 1024, (
                unloaded_rss,
                reloaded_rss,
            )
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS an idle local model unloads and reloads transparently")

# 5b. Going from chat to chat doesn't keep every earlier one in memory: with
# llama.cpp's default limit (8 GB), each of these adds about 98 MB with the
# shipped model. With a much smaller model this passes either way.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            agent = psutil.Process(proc.pid)
            used = []
            for chat in range(8):
                sid = rpc(proc, 10 + 2 * chat, "session/new", cwd=str(root / "store"), mcpServers=[])["result"]["sessionId"]
                diary = " ".join(f"Day {day}: walked {(day + chat) * 7 % 23} miles in rain." for day in range(90))
                result = rpc(
                    proc,
                    11 + 2 * chat,
                    "session/prompt",
                    sessionId=sid,
                    prompt=[{"type": "text", "text": f"Trip {chat}. Reply with only the word thanks. {diary}"}],
                )
                assert result["result"]["stopReason"] == "end_turn", result
                used.append(agent.memory_info().rss // 1024**2)
            assert used[-1] - used[1] < 400, f"MB in use after each chat: {used}"
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS earlier chats don't pile up in memory")

# 6. A memory-session generation waits out memory pressure instead of loading
# into swap, and proceeds once the pressure clears.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB, pressured=True)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"

            def clear_pressure():
                time.sleep(3)
                memory_state_file(root, 64 * GiB, pressured=False)

            threading.Thread(target=clear_pressure, daemon=True).start()
            start = time.monotonic()
            result = rpc(
                proc,
                1,
                "_goose/unstable/providers/complete",
                messages=[{"role": "user", "text": "Say hi."}],
            )
            elapsed = time.monotonic() - start
            assert "result" in result, result
            assert elapsed >= 3, elapsed
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS a memory-session generation waits out pressure and then proceeds")

# 7. A sample triggered by retainTurn from inside an already-running chat turn
# (the model is already resident) must never wait out memory pressure, unlike
# work that arrives on its own (scenario 6). A real memory-service child is
# faked the same way tests/integration/memory.py does, with make_runtime.
# On "retain" it sends its
# own sampling/createMessage request first, as the real service sometimes
# does, so the agent's reply really does flow through MemoryService::sample.
SAMPLING_MEMORY_CHILD = '''
import json
import os
import sys

for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    method = req["method"]
    if method == "initialize":
        result = {}
    elif method == "tools/list":
        result = {"tools": [{"name": n} for n in ("retain", "recall", "delete", "consolidate")]}
    else:
        name = req["params"]["name"]
        with open(os.path.join(os.environ["HOME"], "calls"), "a") as calls:
            calls.write(name + "\\n")
        if name == "retain":
            sample_id = "sample-1"
            print(json.dumps({
                "jsonrpc": "2.0",
                "id": sample_id,
                "method": "sampling/createMessage",
                "params": {"messages": [
                    {"role": "user", "content": {"type": "text", "text": "Summarize."}}
                ]},
            }), flush=True)
            for sample_line in sys.stdin:
                if json.loads(sample_line).get("id") == sample_id:
                    break
        result = {"structuredContent": {"memories": [], "found": name == "site_tool_get"}}
    print(json.dumps({"jsonrpc": "2.0", "id": req["id"], "result": result}), flush=True)
'''

with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    runtime = root / "runtime"
    make_runtime(runtime, SAMPLING_MEMORY_CHILD)
    state = memory_state_file(root, 64 * GiB, pressured=True)
    env = dict(
        os.environ,
        SKINK_MEMORY_RUNTIME=str(runtime),
        SKINK_TEST_MEMORY_STATE=str(state),
    )
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            assert "result" in rpc(proc, 1, "_skink/memory", action="enable")
            assert "result" in rpc(proc, 2, "_skink/memory", action="connect")
            sid = rpc(proc, 3, "session/new", cwd=str(root / "store"), mcpServers=[])[
                "result"
            ]["sessionId"]
            start = time.monotonic()
            result = rpc(
                proc,
                4,
                "session/prompt",
                sessionId=sid,
                prompt=[
                    {"type": "text", "text": "Repeat the word marigold and nothing else."}
                ],
                _meta={"skinkTyped": True},
            )
            elapsed = time.monotonic() - start
            assert result["result"]["stopReason"] == "end_turn", result
            # Pressure stays on here, so a sample that waited would block for
            # the full 10-minute pressure timeout. The bound leaves room for a
            # slow CPU runner's generation (2.6-4.6 s on CI).
            assert elapsed < 60, elapsed
            status = rpc(proc, 5, "_skink/memory", action="status")
            assert status["result"]["enabled"], status
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS an in-turn memory sample never waits out pressure, and memory stays on")

# 8. A session/prompt that reloads an idle-unloaded model into too little
# free memory fails with the same structured memory error as the lazy local
# route (scenario 4), not a generic one and not a hang: this is the
# MemoryRefusal thrown deep inside Inference::complete, propagating out
# through agent_cpp::Agent::run_loop and Session::run's own catch.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB)
    env = dict(
        os.environ,
        SKINK_TEST_MEMORY_STATE=str(state),
        SKINK_TEST_IDLE_SECONDS="2",
    )
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            sid = rpc(proc, 1, "session/new", cwd=str(root / "store"), mcpServers=[])[
                "result"
            ]["sessionId"]
            result = rpc(
                proc,
                2,
                "session/prompt",
                sessionId=sid,
                prompt=[
                    {"type": "text", "text": "Repeat the word marigold and nothing else."}
                ],
            )
            assert result["result"]["stopReason"] == "end_turn", result
            time.sleep(4)  # past SKINK_TEST_IDLE_SECONDS: the model unloads
            memory_state_file(root, 1 * GiB)  # too little free to reload into
            rpc_write(
                proc,
                "session/prompt",
                {
                    "sessionId": sid,
                    "prompt": [{"type": "text", "text": "hello again"}],
                },
                3,
            )
            reply = None
            for line in proc.stdout:
                message = json.loads(line)
                if message.get("id") == 3:
                    reply = message
                    break
            assert reply is not None and "error" in reply, reply
            data = reply["error"]["data"]
            assert data["reason"] == "memory", data
            assert data["available"] == 1 * GiB, data
            assert data["required"] > data["available"], data

            # A reload shows why the question has no answer.
            reload_chunks = []
            rpc_write(
                proc,
                "session/load",
                {"sessionId": sid, "cwd": str(root / "store"), "mcpServers": []},
                4,
            )
            for line in proc.stdout:
                message = json.loads(line)
                if message.get("id") == 4:
                    break
                if message.get("method") == "session/update":
                    update = message["params"]["update"]
                    if update["sessionUpdate"] == "agent_message_chunk":
                        reload_chunks.append(update["content"]["text"])
            # The first turn's own reply comes from a real model.
            note = MEMORY_NOTE
            assert reload_chunks[-1:] == [note], reload_chunks
            assert reload_chunks.count(note) == 1, reload_chunks
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS reloading an idle-unloaded model into too little memory fails structured, not a hang")

# 9. A memory save or forget that needs an idle-unloaded model that no longer
# fits says so, before the memory service sees the call, so that the client
# can send the same call again without storing anything twice.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    runtime = root / "runtime"
    make_runtime(runtime, SAMPLING_MEMORY_CHILD)
    state = memory_state_file(root, 64 * GiB)
    env = dict(
        os.environ,
        SKINK_MEMORY_RUNTIME=str(runtime),
        SKINK_TEST_MEMORY_STATE=str(state),
        SKINK_TEST_IDLE_SECONDS="2",
    )
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"],
        stdin=-1,
        stdout=-1,
        env=env,
        text=True,
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            assert "result" in rpc(proc, 1, "_skink/memory", action="enable")
            assert "result" in rpc(proc, 2, "_skink/memory", action="connect")
            calls = root / "store/memory/calls"
            time.sleep(4)  # past SKINK_TEST_IDLE_SECONDS: the model unloads
            memory_state_file(root, 1 * GiB)
            save = dict(action="call", name="retain", arguments={"content": "I like tea."})
            forget = dict(action="call", name="delete", arguments={"query": "tea"})
            for index, params in ((3, save), (4, forget)):
                reply = rpc(proc, index, "_skink/memory", **params)
                data = reply.get("error", {}).get("data")
                assert data and data["reason"] == "memory", reply
                assert data["available"] == 1 * GiB, data
                assert data["required"] > data["available"], data
            # Under pressure too, at once: waiting would hold up the chat.
            memory_state_file(root, 64 * GiB, pressured=True)
            began = time.monotonic()
            reply = rpc(proc, 6, "_skink/memory", **save)
            assert reply.get("error", {}).get("data", {}).get("reason") == "memory", reply
            assert time.monotonic() - began < 10, "a save under pressure waited"
            assert not calls.exists(), calls.read_text()
            memory_state_file(root, 64 * GiB)
            assert "result" in rpc(proc, 5, "_skink/memory", **save)
            assert calls.read_text() == "retain\n", calls.read_text()
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS a refused memory save says why, stores nothing, and can be sent again")

# 10. A save that's judged behind the chat uses the same model. A message goes
# first: the judge stops, and starts over when the chat is done. Cancelling a
# message, turning memory off and closing don't wait for the judge either.
BEHIND_MEMORY_CHILD = SAMPLING_MEMORY_CHILD.replace(
    "Summarize.", "Write every whole number from 1 to 80, separated by commas."
).replace(
    """                if json.loads(sample_line).get("id") == sample_id:
                    break
""",
    """                reply = json.loads(sample_line)
                if reply.get("id") == sample_id:
                    with open(os.path.join(os.environ["HOME"], "calls"), "a") as calls:
                        calls.write("judged\\n" if "result" in reply else "nobody\\n")
                    break
""",
)
assert BEHIND_MEMORY_CHILD.count("judged") == 1
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    runtime = root / "runtime"
    make_runtime(runtime, BEHIND_MEMORY_CHILD)
    state = memory_state_file(root, 64 * GiB)
    env = dict(
        os.environ,
        SKINK_MEMORY_RUNTIME=str(runtime),
        SKINK_TEST_MEMORY_STATE=str(state),
    )
    calls = root / "store/memory/calls"
    save = dict(action="call", name="retain", arguments={"content": "I like tea."})

    def judging(after):
        """Wait until the judge has the model."""
        deadline = time.monotonic() + 30
        while not calls.exists() or calls.read_text().count("retain") <= after:
            assert time.monotonic() < deadline, "the save never began"
            time.sleep(0.05)
        time.sleep(0.5)

    def ask(proc, index, sid):
        prompt = [{"type": "text", "text": "Repeat the word marigold and nothing else."}]
        rpc_write(proc, "session/prompt", {"sessionId": sid, "prompt": prompt}, index)

    def reply_to(proc, index):
        for line in proc.stdout:
            message = json.loads(line)
            if message.get("id") == index:
                return message
        raise RuntimeError("agent disconnected")

    with subprocess.Popen(
        [binary, "gecko", model, root / "store"], stdin=-1, stdout=-1, env=env, text=True
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            assert "result" in rpc(proc, 1, "_skink/memory", action="enable")
            assert "result" in rpc(proc, 2, "_skink/memory", action="connect")
            sid = rpc(proc, 3, "session/new", cwd=str(root / "store"), mcpServers=[])["result"]["sessionId"]
            rpc_write(proc, "_skink/memory", save, 4)
            judging(0)
            ask(proc, 5, sid)
            assert reply_to(proc, 5)["result"]["stopReason"] == "end_turn"
            assert calls.read_text() == "retain\n", "the message waited for the judge"
            assert "result" in reply_to(proc, 4)
            assert calls.read_text() == "retain\njudged\n", calls.read_text()
            rpc_write(proc, "_skink/memory", save, 6)
            judging(1)
            began = time.monotonic()
            assert "result" in rpc(proc, 7, "_skink/memory", action="disable")
            assert time.monotonic() - began < 5, "turning memory off waited for the judge"
            assert "result" in rpc(proc, 8, "_skink/memory", action="enable")
            rpc_write(proc, "_skink/memory", save, 9)
            judging(2)
            ask(proc, 10, sid)
            began = time.monotonic()
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
        assert time.monotonic() - began < 5, "closing waited for the judge"
        assert calls.read_text().count("judged") == 1, calls.read_text()
print("PASS a chat goes before a save that's being judged, and nothing waits for the judge")

# 11. While the Mac is short of memory, a message that's still to be saved
# waits for the model. The window's requests go ahead of it in their own order,
# and it's saved once there is room.
PRESSED_MEMORY_CHILD = BEHIND_MEMORY_CHILD.replace("1 to 80", "1 to 20").replace(
    "for line in sys.stdin:\n",
    """import time
while not os.path.exists(os.path.join(os.environ["HOME"], "go")):  # it starts when told
    time.sleep(0.05)
for line in sys.stdin:
""",
    1,
).replace(
    """        if name == "retain":
""",
    """        if name == "map_get":
            time.sleep(1)
        if name == "retain":
""",
)
assert PRESSED_MEMORY_CHILD.count("time.sleep") == 2
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    runtime = root / "runtime"
    make_runtime(runtime, PRESSED_MEMORY_CHILD)
    state = memory_state_file(root, 64 * GiB)
    env = dict(
        os.environ,
        SKINK_MEMORY_RUNTIME=str(runtime),
        SKINK_TEST_MEMORY_STATE=str(state),
    )
    calls = root / "store/memory/calls"
    with subprocess.Popen(
        [binary, "gecko", model, root / "store"], stdin=-1, stdout=-1, env=env, text=True
    ) as proc:
        try:
            assert proc.stdout.readline() == "skink-agent 0.2.0\n"
            assert "result" in rpc(proc, 1, "_skink/memory", action="enable")
            sid = rpc(proc, 2, "session/new", cwd=str(root / "store"), mcpServers=[])["result"]["sessionId"]
            prompt = [{"type": "text", "text": "Repeat the word marigold and nothing else."}]
            meta = {"skinkTyped": True}
            answer = rpc(proc, 3, "session/prompt", sessionId=sid, prompt=prompt, _meta=meta)
            assert answer["result"]["stopReason"] == "end_turn", answer
            assert not calls.exists(), "the service had started already"
            memory_state_file(root, 64 * GiB, pressured=True)
            (root / "store/memory/go").touch()
            assert "result" in rpc(proc, 4, "_skink/memory", action="connect")
            time.sleep(1)
            origin = {"origin": "https://a.example"}
            began = time.monotonic()
            for index, name in ((5, "map_get"), (6, "site_tool_get")):
                rpc_write(proc, "_skink/memory", dict(action="call", name=name, arguments=origin), index)
            time.sleep(0.5)
            assert "result" in rpc(proc, 7, "_skink/memory", action="call", name="map_list", arguments={})
            assert time.monotonic() - began < 4, "requests waited for the save"
            assert calls.read_text().split() == ["map_get", "site_tool_get", "map_list"], calls.read_text()
            memory_state_file(root, 64 * GiB)
            # On a busy machine the judge writes only a few words a second.
            deadline = time.monotonic() + 80
            while not calls.read_text().endswith("retain\njudged\n"):
                assert time.monotonic() < deadline, calls.read_text()
                time.sleep(0.2)
        finally:
            proc.stdin.close()
            assert proc.wait(30) == 0
print("PASS a save waits for room while requests go ahead of it, in order")
