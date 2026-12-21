"""Task state: the agent's own durable record of a task, replayed as
standard ACP updates mid-turn and across a restart, plus agent-held
preferences. Uses a scripted local provider (tests/fixtures/tasks.cpp,
built as tasks-agent) so permission timing (allow, deny, cancel) is exact,
the same way fixtures/memory.cpp keeps memory timing exact for its own
tests, instead of depending on a small real model's own tool-calling.
SKINK_TEST_MODEL is still required and checked, so CI gates this suite the
same way as the other model-dependent ones."""
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

if hasattr(signal, "alarm"):
    signal.alarm(170)

binary, model = sys.argv[1:]
assert Path(model).is_file(), "SKINK_TEST_MODEL must exist"

MARKER = "task-test-tool-result-7f3c1a9e"
PAGE_TOKEN = "test-only-page-token"
UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")

EVIDENCE = Path(
    os.environ.get("SKINK_EVIDENCE", str(Path.home() / ".skink-dev/evidence/SKK-429"))
)
EVIDENCE.mkdir(parents=True, exist_ok=True)


class Fixture(BaseHTTPRequestHandler):
    """A per-chat pages MCP whose one site tool needs approval: it carries
    no _meta.skink identity, so Permissions.decide() always asks."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert self.headers.get("Authorization") == "Bearer " + PAGE_TOKEN
        self.server.calls.append(request["method"])
        if request["method"] == "tools/list":
            result = {
                "tools": [
                    {
                        "name": "test_page__search",
                        "description": "search the test site",
                        "inputSchema": {
                            "type": "object",
                            "properties": {"q": {"type": "string"}},
                            "required": ["q"],
                        },
                    }
                ]
            }
        else:
            assert request["method"] == "tools/call"
            self.server.tool_calls += 1
            # Never repeated anywhere in STORE/tasks/: see scenario (e).
            result = {"content": [{"type": "text", "text": MARKER}]}
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(
            json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result}).encode()
        )


def pages_server():
    server = ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    server.calls = []
    server.tool_calls = 0
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def pages_entry(server):
    return {
        "name": "pages",
        "url": f"http://127.0.0.1:{server.server_port}/mcp",
        "headers": [{"name": "Authorization", "value": "Bearer " + PAGE_TOKEN}],
    }


class Agent:
    """One running tasks-agent process. Records every line sent and
    received, in true chronological order, for the saved transcripts."""

    def __init__(self, store, transcript=None):
        self.proc = subprocess.Popen(
            [binary, "acp", "local", str(store)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )
        self.transcript = transcript

    def send(self, msg):
        line = json.dumps(msg)
        if self.transcript is not None:
            self.transcript.append(">" + line)
        print(line, file=self.proc.stdin, flush=True)

    def recv(self):
        line = self.proc.stdout.readline()
        assert line, "agent disconnected"
        if self.transcript is not None:
            self.transcript.append("<" + line.rstrip("\n"))
        return json.loads(line)

    def request(self, id_, method, **params):
        self.send({"jsonrpc": "2.0", "id": id_, "method": method, "params": params})

    def answer(self, id_, outcome):
        self.send(
            {
                "jsonrpc": "2.0",
                "id": id_,
                "result": {"outcome": {"outcome": "selected", "optionId": outcome}},
            }
        )

    def close(self):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)


def save_transcript(name, transcript):
    (EVIDENCE / name).write_text("\n".join(transcript) + "\n")


# ---------------------------------------------------------------------------
# (a) + (b): a pending approval, a mid-turn session/load that replays the
# turn so far and re-sends the same permission request, then a restart that
# replays the same sequence from disk with the tool's final status.
# ---------------------------------------------------------------------------
def run_turn_with_mid_load(store, outcome, transcript):
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1

        agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
        sid = agent.recv()["result"]["sessionId"]

        agent.request(
            3,
            "session/prompt",
            sessionId=sid,
            prompt=[{"type": "text", "text": "search-please"}],
        )

        user_chunk = agent.recv()
        assert user_chunk["method"] == "session/update"
        u = user_chunk["params"]["update"]
        assert u["sessionUpdate"] == "user_message_chunk"
        assert u["content"]["text"] == "search-please"

        running = agent.recv()
        assert running["method"] == "_skink/task"
        task = running["params"]["task"]
        assert task["status"] == "running" and "stopReason" not in task
        identifier = task["identifier"]
        assert UUID.fullmatch(identifier), identifier
        assert identifier[14] == "7"  # RFC 9562 version nibble
        assert identifier[19] in "89ab"  # RFC 9562 variant bits

        a = agent.recv()["params"]["update"]
        assert a["sessionUpdate"] == "agent_message_chunk"
        assert a["content"]["text"] == "Looking that up..."

        tool_call = agent.recv()["params"]["update"]
        assert tool_call["sessionUpdate"] == "tool_call"
        assert tool_call["status"] == "pending"
        tool_call_id = tool_call["toolCallId"]

        waiting = agent.recv()
        assert waiting["method"] == "_skink/task"
        task = waiting["params"]["task"]
        assert task["status"] == "waiting" and task["identifier"] == identifier
        assert task["waiting"]["toolCallId"] == tool_call_id

        permission = agent.recv()
        assert permission["method"] == "session/request_permission"
        request_id = permission["id"]
        assert permission["params"]["toolCall"]["toolCallId"] == tool_call_id
        assert task["waiting"]["requestId"] == request_id

        # Mid-turn session/load: allowed while busy, for the same session,
        # and a read-only replay of the turn so far.
        agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])

        r_user = agent.recv()["params"]["update"]
        assert r_user["sessionUpdate"] == "user_message_chunk"
        assert r_user["content"]["text"] == "search-please"
        r_agent = agent.recv()["params"]["update"]
        assert r_agent["sessionUpdate"] == "agent_message_chunk"
        assert r_agent["content"]["text"] == "Looking that up..."
        r_tool = agent.recv()["params"]["update"]
        assert r_tool["sessionUpdate"] == "tool_call" and r_tool["toolCallId"] == tool_call_id
        assert r_tool["status"] == "pending"

        r_waiting = agent.recv()
        assert r_waiting["method"] == "_skink/task"
        assert r_waiting["params"]["task"]["status"] == "waiting"
        assert r_waiting["params"]["task"]["waiting"]["requestId"] == request_id

        r_permission = agent.recv()
        assert r_permission["method"] == "session/request_permission"
        assert r_permission["id"] == request_id  # the same id, re-sent
        assert r_permission["params"]["toolCall"]["toolCallId"] == tool_call_id

        load_reply = agent.recv()
        assert load_reply["id"] == 4 and "result" in load_reply

        # Answer the re-sent request; it resolves the one wait, as usual.
        agent.answer(request_id, outcome)

        running_again = agent.recv()
        assert running_again["method"] == "_skink/task"
        assert running_again["params"]["task"]["status"] == "running"

        tool_update = agent.recv()["params"]["update"]
        assert tool_update["sessionUpdate"] == "tool_call_update"
        assert tool_update["toolCallId"] == tool_call_id
        expect_status = "completed" if outcome == "allow" else "failed"
        assert tool_update["status"] == expect_status

        final_chunk = agent.recv()["params"]["update"]
        assert final_chunk["sessionUpdate"] == "agent_message_chunk"
        expect_text = "Found it." if outcome == "allow" else "Can't search."
        assert final_chunk["content"]["text"] == expect_text

        idle = agent.recv()
        assert idle["method"] == "_skink/task"
        assert idle["params"]["task"]["status"] == "idle"
        assert idle["params"]["task"]["stopReason"] == "end_turn"

        prompt_reply = agent.recv()
        assert prompt_reply["id"] == 3
        assert prompt_reply["result"]["stopReason"] == "end_turn"

        assert server.tool_calls == (1 if outcome == "allow" else 0)
    finally:
        agent.close()
        server.shutdown()
    return sid, identifier, tool_call_id, request_id


def run_restart_replay(store, sid, identifier, tool_call_id, request_id, outcome, transcript):
    """(b): a fresh process, loading the same session, replays the same
    sequence from disk, with the tool's final status and the permission's
    outcome, and no live-wait anything (nothing is busy)."""
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1

        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])

        r_user = agent.recv()["params"]["update"]
        assert r_user["sessionUpdate"] == "user_message_chunk"
        assert r_user["content"]["text"] == "search-please"

        r_agent = agent.recv()["params"]["update"]
        assert r_agent["sessionUpdate"] == "agent_message_chunk"
        assert r_agent["content"]["text"] == "Looking that up..."

        r_tool = agent.recv()["params"]["update"]
        assert r_tool["sessionUpdate"] == "tool_call" and r_tool["toolCallId"] == tool_call_id
        expect_status = "completed" if outcome == "allow" else "failed"
        assert r_tool["status"] == expect_status

        r_update = agent.recv()["params"]["update"]
        assert r_update["sessionUpdate"] == "tool_call_update"
        assert r_update["toolCallId"] == tool_call_id
        assert r_update["status"] == expect_status
        expect_outcome = "allowed" if outcome == "allow" else "denied"
        assert r_update["_meta"]["skink"]["permission"] == expect_outcome

        r_final = agent.recv()["params"]["update"]
        assert r_final["sessionUpdate"] == "agent_message_chunk"
        expect_text = "Found it." if outcome == "allow" else "Can't search."
        assert r_final["content"]["text"] == expect_text

        idle = agent.recv()
        assert idle["method"] == "_skink/task"
        assert idle["params"]["task"]["status"] == "idle"
        assert idle["params"]["task"]["identifier"] == identifier

        load_reply = agent.recv()
        assert load_reply["id"] == 2 and "result" in load_reply

        # session/list carries the same identifier and an idle status too.
        agent.request(3, "session/list", cwd=str(store))
        listed = agent.recv()["result"]["sessions"]
        (entry,) = [s for s in listed if s["sessionId"] == sid]
        assert entry["_meta"]["taskIdentifier"] == identifier
        assert entry["_meta"]["status"] == "idle"
    finally:
        agent.close()
        server.shutdown()


with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "allow"
    transcript = []
    sid, identifier, tool_call_id, request_id = run_turn_with_mid_load(
        store, "allow", transcript
    )
    run_restart_replay(store, sid, identifier, tool_call_id, request_id, "allow", transcript)
    save_transcript("u1-transcript-allow.jsonl", transcript)
print("PASS (a)+(b) mid-turn load, allow, and replay after a restart")

with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "deny"
    transcript = []
    sid, identifier, tool_call_id, request_id = run_turn_with_mid_load(
        store, "deny", transcript
    )
    run_restart_replay(store, sid, identifier, tool_call_id, request_id, "deny", transcript)
    save_transcript("u1-transcript-deny.jsonl", transcript)
print("PASS (c) the same with deny")


# ---------------------------------------------------------------------------
# (c) cancel while waiting: outcome cancelled, stopReason cancelled.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "cancel"
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "search-please"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "Looking that up..."
        tool_call = agent.recv()["params"]["update"]
        tool_call_id = tool_call["toolCallId"]
        waiting = agent.recv()
        assert waiting["params"]["task"]["status"] == "waiting"
        permission = agent.recv()
        assert permission["method"] == "session/request_permission"

        agent.request(5, "session/cancel", sessionId=sid)
        cancel_ack = agent.recv()
        assert cancel_ack["id"] == 5 and "result" in cancel_ack

        # The permission's own close (outcome "cancelled") always returns
        # the task to "running" first, the same as a normal resolution
        # does; the turn's own end (detected separately, the next time a
        # stopped check runs) is what actually reports "cancelled".
        running_again = agent.recv()
        assert running_again["method"] == "_skink/task"
        assert running_again["params"]["task"]["status"] == "running"

        tool_update = agent.recv()["params"]["update"]
        assert tool_update["sessionUpdate"] == "tool_call_update"
        assert tool_update["toolCallId"] == tool_call_id
        assert tool_update["status"] == "failed"

        cancelled_task = agent.recv()
        assert cancelled_task["method"] == "_skink/task"
        assert cancelled_task["params"]["task"]["status"] == "cancelled"
        assert cancelled_task["params"]["task"]["stopReason"] == "cancelled"

        prompt_reply = agent.recv()
        assert prompt_reply["id"] == 3
        assert prompt_reply["result"]["stopReason"] == "cancelled"

        assert server.tool_calls == 0

        # A restart replays the cancelled outcome from disk too.
        agent.close()
        server.shutdown()
    except Exception:
        agent.close()
        server.shutdown()
        raise
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
        agent.recv()  # user_message_chunk
        agent.recv()  # agent_message_chunk "Looking that up..."
        r_tool = agent.recv()["params"]["update"]
        assert r_tool["sessionUpdate"] == "tool_call" and r_tool["toolCallId"] == tool_call_id
        assert r_tool["status"] == "failed"
        r_update = agent.recv()["params"]["update"]
        assert r_update["status"] == "failed"
        assert r_update["_meta"]["skink"]["permission"] == "cancelled"
        idle = agent.recv()
        assert idle["method"] == "_skink/task"
        assert idle["params"]["task"]["status"] == "cancelled"
        load_reply = agent.recv()
        assert load_reply["id"] == 2
    finally:
        agent.close()
        server.shutdown()
print("PASS (c) cancel while waiting: outcome cancelled, stopReason cancelled")


# ---------------------------------------------------------------------------
# (d) loading a different session while busy is still refused.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "busy"
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
        first = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/new", cwd=str(store), mcpServers=[])
        second = agent.recv()["result"]["sessionId"]

        agent.request(4, "session/prompt", sessionId=first,
                      prompt=[{"type": "text", "text": "search-please"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk
        agent.recv()  # tool_call
        agent.recv()  # _skink/task waiting
        agent.recv()  # session/request_permission

        # Loading a different session (or the same one with a new()) while
        # busy is refused, unlike a session/load of the busy session itself.
        agent.request(5, "session/load", sessionId=second, cwd=str(store), mcpServers=[])
        refused = agent.recv()
        assert "error" in refused and refused["id"] == 5

        agent.request(6, "session/new", cwd=str(store), mcpServers=[])
        refused_new = agent.recv()
        assert "error" in refused_new and refused_new["id"] == 6

        agent.request(7, "session/cancel", sessionId=first)
        agent.recv()  # ack
        agent.recv()  # _skink/task cancelled
        agent.recv()  # the id=4 prompt reply (cancelled)
    finally:
        agent.close()
        server.shutdown()
print("PASS (d) a different session stays refused while another is busy")


# ---------------------------------------------------------------------------
# (e) no tool result text ever reaches STORE/tasks/.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "no-leak"
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "search-please"}])
        agent.recv()
        agent.recv()
        agent.recv()
        agent.recv()
        waiting = agent.recv()
        request_id = waiting["params"]["task"]["waiting"]["requestId"]
        agent.recv()  # session/request_permission
        agent.answer(request_id, "allow")
        agent.recv()  # _skink/task running
        agent.recv()  # tool_call_update
        agent.recv()  # agent_message_chunk "Found it."
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
        assert server.tool_calls == 1
    finally:
        agent.close()
        server.shutdown()
    tasks_dir = store / "tasks"
    assert tasks_dir.is_dir()
    found_any = False
    for log in tasks_dir.glob("*.jsonl"):
        found_any = True
        text = log.read_text()
        assert MARKER not in text, (log, text)
    assert found_any
print("PASS (e) tool result text never reaches STORE/tasks/")


# ---------------------------------------------------------------------------
# (f) session/delete removes the log.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "delete"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "hello there"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "OK"
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3
        log = store / "tasks" / f"{sid}.jsonl"
        assert log.is_file()
        agent.request(4, "session/delete", sessionId=sid)
        assert "result" in agent.recv()
        assert not log.exists()
    finally:
        agent.close()
print("PASS (f) session/delete removes the task log")


# ---------------------------------------------------------------------------
# (g) preferences: read empty, replace, a stale revision fails, a bad key
# and an oversize value are rejected, and a value survives a restart (main
# process and --setup).
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "prefs"

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1

        agent.request(2, "skink/preferences", **{})
        read = agent.recv()
        assert read["result"] == {"revision": 0, "values": {}}

        agent.request(3, "skink/preferences", revision=0, values={"ui.theme": "dark"})
        replaced = agent.recv()
        assert replaced["result"] == {"revision": 1, "values": {"ui.theme": "dark"}}

        # A stale revision fails.
        agent.request(4, "skink/preferences", revision=0, values={"ui.theme": "light"})
        stale = agent.recv()
        assert "error" in stale

        # A bad key and an oversize value are rejected; the revision stays 1.
        agent.request(5, "skink/preferences", revision=1, values={"Bad-Key": 1})
        assert "error" in agent.recv()
        agent.request(6, "skink/preferences", revision=1, values={"ui.big": "x" * 70000})
        assert "error" in agent.recv()

        agent.request(7, "skink/preferences", **{})
        still = agent.recv()
        assert still["result"] == {"revision": 1, "values": {"ui.theme": "dark"}}
    finally:
        agent.close()

    # Survives a restart of the main process.
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        restarted = agent.recv()
        assert restarted["result"] == {"revision": 1, "values": {"ui.theme": "dark"}}
    finally:
        agent.close()

    # Preferences grant nothing, so --setup (no provider at all) can read
    # and write them too.
    setup = subprocess.Popen(
        [binary, "acp", "--setup", str(store)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        text=True,
    )
    try:
        print(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                          "params": {"protocolVersion": 1}}),
              file=setup.stdin, flush=True)
        assert json.loads(setup.stdout.readline())["id"] == 1
        print(json.dumps({"jsonrpc": "2.0", "id": 2, "method": "skink/preferences",
                          "params": {"revision": 1, "values": {"ui.theme": "dark", "ui.font": 12}}}),
              file=setup.stdin, flush=True)
        setup_reply = json.loads(setup.stdout.readline())
        assert setup_reply["result"] == {
            "revision": 2,
            "values": {"ui.theme": "dark", "ui.font": 12},
        }
    finally:
        setup.stdin.close()
        setup.wait(timeout=10)

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        final = agent.recv()
        assert final["result"] == {
            "revision": 2,
            "values": {"ui.theme": "dark", "ui.font": 12},
        }
    finally:
        agent.close()
print("PASS (g) preferences: read, replace, stale/bad-key/oversize rejections, restart, --setup")
