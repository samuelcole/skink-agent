"""Task state: the agent's own durable record of a task, replayed as
standard ACP updates mid-turn and across a restart, plus agent-held
preferences. Uses a scripted local provider (tests/fixtures/tasks.cpp,
built as tasks-agent) so permission timing (allow, deny, cancel) is exact,
the same way fixtures/memory.cpp keeps memory timing exact for its own
tests, instead of depending on a small real model's own tool-calling.
SKINK_TEST_MODEL is still required and checked, so CI gates this suite the
same way as the other model-dependent ones."""
import errno
import json
import os
import re
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# What the scripted model says before its tool call: over the 200 bytes that
# are held back (tests/fixtures/tasks.cpp).
LONG = "." * 200
SAID = LONG + "Looking that up..."


if hasattr(signal, "alarm"):
    signal.alarm(170)

binary, model = sys.argv[1:]
assert Path(model).is_file(), "SKINK_TEST_MODEL must exist"

MARKER = "task-test-tool-result-7f3c1a9e"
PAGE_TOKEN = "test-only-page-token"
# The race scenarios pause the agent at an exact point through a FIFO
# (SKINK_TEST_GATE_*, SKINK_TEST_STREAM_GATE); Windows has no FIFOs, and
# the agent's gates do nothing there, so those scenarios run on POSIX only.
HAS_FIFO = hasattr(os, "mkfifo")
UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")

EVIDENCE = Path(
    os.environ.get("SKINK_EVIDENCE", str(Path(tempfile.gettempdir()) / "skink-tasks-transcripts"))
)
EVIDENCE.mkdir(parents=True, exist_ok=True)


class Fixture(BaseHTTPRequestHandler):
    """A per-chat pages MCP whose one site tool needs approval: it carries
    no _meta.skink identity, so Permissions.decide() always asks. A second
    tool, webpane_point, answers through server.point_response when set
    (a callable taking the call's params and returning its "result"), for
    the passage scenarios below; any other tool call still gets the plain
    default when point_response is left unset."""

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
                    },
                    {
                        "name": "webpane_point",
                        "description": "point at a passage",
                        "inputSchema": {
                            "type": "object",
                            "properties": {"text": {"type": "string"}},
                            "required": ["text"],
                        },
                    },
                    {
                        "name": "webpane_act",
                        "description": "act on the page",
                        "inputSchema": {
                            "type": "object",
                            "properties": {"text": {"type": "string"}},
                            "required": ["text"],
                        },
                    },
                ]
            }
        else:
            assert request["method"] == "tools/call"
            self.server.tool_calls += 1
            if self.server.point_response is not None:
                result = self.server.point_response(request["params"])
            else:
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
    server.point_response = None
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

    def __init__(self, store, transcript=None, env=None):
        full_env = dict(os.environ)
        if env:
            full_env.update(env)
        self.proc = subprocess.Popen(
            [binary, "acp", "local", str(store)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            env=full_env,
        )
        self.transcript = transcript
        # The genuine live view of one task: every session/update "update"
        # body, in order, and the last _skink/task seen, for comparison
        # against a later reconnect's replay. A mid-turn session/load's own
        # replay-so-far shares this same stdout stream, so callers pause
        # capture (self.capture = False) around that section.
        self.updates = []
        self.last_task = None
        self.capture = True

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
        msg = json.loads(line)
        if self.capture and msg.get("method") == "session/update":
            self.updates.append(msg["params"]["update"])
        elif self.capture and msg.get("method") == "_skink/task":
            self.last_task = msg["params"]["task"]
        return msg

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


with tempfile.TemporaryDirectory() as root:
    agent = Agent(root)
    try:
        def ask(method, **params):
            agent.request(1, method, **params)
            while (reply := agent.recv()).get("id") != 1:
                pass
            return reply

        ask("initialize", protocolVersion=1)
        sid = ask("session/new", cwd=root, mcpServers=[])["result"]["sessionId"]
        assert "result" in ask("session/prompt", sessionId=sid, prompt=[dict(type="text", text="hello")])
        quick = ask("session/prompt", sessionId=sid, prompt=[dict(type="text", text="tiny-context zoom")],
                    _meta=dict(skinkQuick="zoom_in"))
        silent = ask("session/prompt", sessionId=sid, prompt=[dict(type="text", text="tiny-context silent")])
        assert quick.get("result", {}).get("stopReason") == "end_turn", (quick, silent)
        assert silent["error"]["data"]["reason"] == "context_too_long", silent
    finally:
        agent.close()


def save_transcript(name, transcript):
    (EVIDENCE / name).write_text("\n".join(transcript) + "\n", encoding="utf-8", newline="")


def normalize(updates, task):
    """The picture a client ends up with: text merged across chunk
    boundaries (coalescing may merge them differently live vs. replayed),
    each tool call folded to its own final known state (a tool_call
    announcing "pending" and a later tool_call_update patching it to
    "completed" is the same final picture as a replayed tool_call that
    already carries that status directly), and the task's own last known
    status plus stopReason."""
    texts = []
    tools = {}
    for u in updates:
        kind = u["sessionUpdate"]
        if kind in ("user_message_chunk", "agent_message_chunk"):
            role = "user" if kind == "user_message_chunk" else "agent"
            text = u["content"]["text"]
            if texts and texts[-1][0] == role:
                texts[-1] = (role, texts[-1][1] + text)
            else:
                texts.append((role, text))
        elif kind == "tool_call":
            # rawInput is deliberately live-only (see TaskLog): never
            # compared here, the same as MCP App _meta.goose.mcpApp and
            # rawOutput below are excluded for the same reason.
            tools[u["toolCallId"]] = {
                "title": u.get("title"),
                "kind": u.get("kind"),
                "status": u.get("status"),
                "meta": u.get("_meta"),
            }
        elif kind == "tool_call_update":
            entry = tools.setdefault(u["toolCallId"], {})
            entry["status"] = u.get("status")
            if "_meta" in u:
                entry["meta"] = u["_meta"]
    task_view = (
        {"status": task.get("status"), "stopReason": task.get("stopReason")}
        if task is not None
        else None
    )
    return texts, tools, task_view


def assert_equivalent(label, live_updates, live_task, replay_updates, replay_task):
    lt, ltool, ltask = normalize(live_updates, live_task)
    rt, rtool, rtask = normalize(replay_updates, replay_task)
    assert lt == rt, (label, "text", lt, rt)
    assert ltool == rtool, (label, "tools", ltool, rtool)
    assert ltask == rtask, (label, "task", ltask, rtask)
    assert ltask is not None and ltask["stopReason"] is not None, (
        label,
        "a finished turn's task must carry a stopReason",
    )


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
        assert a["content"]["text"] == SAID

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
        # and a read-only replay of the turn so far. Its own replayed
        # updates share this stdout stream but are not part of the
        # original client's live view, so pause capture around them.
        agent.capture = False
        agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])

        r_user = agent.recv()["params"]["update"]
        assert r_user["sessionUpdate"] == "user_message_chunk"
        assert r_user["content"]["text"] == "search-please"
        r_agent = agent.recv()["params"]["update"]
        assert r_agent["sessionUpdate"] == "agent_message_chunk"
        assert r_agent["content"]["text"] == SAID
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
        agent.capture = True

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
        # The live update itself carries the resolved permission's outcome,
        # the same as a later replay's tool_call_update does.
        expect_outcome = "allowed" if outcome == "allow" else "denied"
        assert tool_update["_meta"]["skink"]["permission"] == expect_outcome

        final_chunk = agent.recv()["params"]["update"]
        assert final_chunk["sessionUpdate"] == "agent_message_chunk"
        expect_text = "\n\n" + ("Found it." if outcome == "allow" else "Stopped.")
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
    return sid, identifier, tool_call_id, request_id, agent.updates, agent.last_task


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
        assert r_agent["content"]["text"] == SAID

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
        expect_text = "\n\n" + ("Found it." if outcome == "allow" else "Stopped.")
        assert r_final["content"]["text"] == expect_text

        idle = agent.recv()
        assert idle["method"] == "_skink/task"
        assert idle["params"]["task"]["status"] == "idle"
        assert idle["params"]["task"]["identifier"] == identifier
        # Replay's own final _skink/task carries the ended turn's stopReason
        # too, the same as the live turn-end push did.
        assert idle["params"]["task"]["stopReason"] == "end_turn"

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
    return agent.updates, agent.last_task


with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "allow"
    transcript = []
    sid, identifier, tool_call_id, request_id, live_updates, live_task = (
        run_turn_with_mid_load(store, "allow", transcript)
    )
    replay_updates, replay_task = run_restart_replay(
        store, sid, identifier, tool_call_id, request_id, "allow", transcript
    )
    assert_equivalent("allow", live_updates, live_task, replay_updates, replay_task)
    save_transcript("u1-transcript-allow.jsonl", transcript)
print("PASS (a)+(b) mid-turn load, allow, and replay after a restart; live equals replay")

with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "deny"
    transcript = []
    sid, identifier, tool_call_id, request_id, live_updates, live_task = (
        run_turn_with_mid_load(store, "deny", transcript)
    )
    replay_updates, replay_task = run_restart_replay(
        store, sid, identifier, tool_call_id, request_id, "deny", transcript
    )
    assert_equivalent("deny", live_updates, live_task, replay_updates, replay_task)
    save_transcript("u1-transcript-deny.jsonl", transcript)
print("PASS (c) the same with deny; live equals replay")


# ---------------------------------------------------------------------------
# (c) cancel while waiting: outcome cancelled, stopReason cancelled.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "cancel"
    transcript = []
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store, transcript)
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
        # The live update itself carries the resolved permission's outcome,
        # the same as a later replay's tool_call_update does.
        assert tool_update["_meta"]["skink"]["permission"] == "cancelled"

        cancelled_task = agent.recv()
        assert cancelled_task["method"] == "_skink/task"
        assert cancelled_task["params"]["task"]["status"] == "cancelled"
        assert cancelled_task["params"]["task"]["stopReason"] == "cancelled"

        prompt_reply = agent.recv()
        assert prompt_reply["id"] == 3
        assert prompt_reply["result"]["stopReason"] == "cancelled"

        assert server.tool_calls == 0

        # A restart replays the cancelled outcome from disk too.
        live_updates, live_task = agent.updates, agent.last_task
        agent.close()
        server.shutdown()
    except Exception:
        agent.close()
        server.shutdown()
        raise
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store, transcript)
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
        # Replay adds the note live never streamed.
        note_chunk = agent.recv()["params"]["update"]
        assert note_chunk["sessionUpdate"] == "agent_message_chunk"
        assert note_chunk["content"]["text"] == "\n\n[Cancelled before finishing.]"
        idle = agent.recv()
        assert idle["method"] == "_skink/task"
        assert idle["params"]["task"]["status"] == "cancelled"
        # Replay's own final _skink/task carries the ended turn's
        # stopReason too, the same as the live turn-end push did.
        assert idle["params"]["task"]["stopReason"] == "cancelled"
        load_reply = agent.recv()
        assert load_reply["id"] == 2
        # Everything but that note is still the same as live.
        assert_equivalent(
            "cancel", live_updates + [note_chunk], live_task, agent.updates, agent.last_task
        )
    finally:
        agent.close()
        server.shutdown()
    save_transcript("u1-transcript-cancel.jsonl", transcript)
print("PASS (c) cancel while waiting: outcome cancelled, stopReason cancelled; live equals replay")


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
    found_tool_call = False
    for log in tasks_dir.glob("*.jsonl"):
        found_any = True
        text = log.read_text(encoding="utf-8")
        assert MARKER not in text, (log, text)
        # No tool argument of any kind is in the log: not the literal
        # value ("x", the search fixture's own argument), and not even a
        # "rawInput" key at all.
        assert '"x"' not in text and '"rawInput"' not in text, (log, text)
        for line in text.splitlines()[1:]:
            event = json.loads(line)
            if event.get("type") == "tool_call":
                found_tool_call = True
                assert set(event.keys()) == {"type", "seq", "at", "toolCallId",
                                             "title", "kind"}, event
    assert found_any and found_tool_call
print("PASS (e) tool result text never reaches STORE/tasks/, and no tool argument is logged either")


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
# (f2) A chat can't be closed or deleted while its question waits, and the
# question survives the attempt. Closed the moment its turn ends, it's gone
# until it's opened again, and then works as before.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "close"
    server = pages_server()
    chat = dict(cwd=str(store), mcpServers=[pages_entry(server)])
    agent = Agent(store)

    def until(id_):
        """The reply to one request, and what came before it."""
        before = []
        while (msg := agent.recv()).get("id") != id_ or "method" in msg:
            before.append(msg)
        return msg, before

    def ask(id_):
        agent.request(id_, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "search-please"}])
        while (msg := agent.recv()).get("method") != "session/request_permission":
            assert "method" in msg, msg
        return msg["id"]

    try:
        agent.request(1, "initialize", protocolVersion=1)
        until(1)
        agent.request(2, "session/new", **chat)
        sid = until(2)[0]["result"]["sessionId"]
        for turn in range(10):
            question = ask(3)
            for id_, method in ((4, "session/close"), (5, "session/delete")):
                agent.request(id_, method, sessionId=sid)
                assert "error" in until(id_)[0], method
            agent.answer(question, "allow")
            assert until(3)[0]["result"]["stopReason"] == "end_turn"
            assert server.tool_calls == turn + 1

            agent.request(6, "session/close", sessionId=sid)
            assert "result" in until(6)[0]
            agent.request(7, "session/close", sessionId=sid)
            assert "error" in until(7)[0]
            agent.request(8, "session/prompt", sessionId=sid,
                          prompt=[{"type": "text", "text": "search-please"}])
            assert "error" in until(8)[0]
            agent.request(9, "session/load", sessionId=sid, **chat)
            reply, before = until(9)
            assert "result" in reply
            assert before[-1]["params"]["task"]["status"] == "idle", before[-1]
            assert not any(m["method"] == "session/request_permission" for m in before)
        question = ask(3)
        agent.answer(question, "allow")
        until(3)
        agent.request(10, "session/delete", sessionId=sid)
        assert "result" in until(10)[0]
        assert not (store / "tasks" / f"{sid}.jsonl").exists()
    finally:
        agent.close()
        server.shutdown()
print("PASS (f2) a waiting chat can't be closed, and a closed one opens again")


# ---------------------------------------------------------------------------
# (f3) Stopping a chat stops that chat only, whichever was opened last.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "stop"
    server = pages_server()
    chat = dict(cwd=str(store), mcpServers=[pages_entry(server)])
    thinking = Path(root) / "thinking"
    agent = Agent(store, env={"SKINK_TEST_THINKING": str(thinking)})

    def begins(times):
        """The model has been asked this many times."""
        deadline = time.monotonic() + 30
        while (thinking.read_text().count("began") if thinking.exists() else 0) < times:
            assert time.monotonic() < deadline, "the model was never asked"
            time.sleep(.02)

    def replies(*ids):
        """What each request got, in whatever order they came."""
        got = {}
        while got.keys() != set(ids):
            msg = agent.recv()
            if "method" not in msg and msg.get("id") in ids:
                got[msg["id"]] = msg
        return got

    def reply(id_):
        return replies(id_)[id_]

    def ask(id_, sid):
        agent.request(id_, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "search-please"}])
        while (msg := agent.recv()).get("method") != "session/request_permission":
            assert "method" in msg, msg
        return msg["id"]

    try:
        agent.request(1, "initialize", protocolVersion=1)
        reply(1)
        sids = []
        for id_ in (2, 3):
            agent.request(id_, "session/new", **chat)
            sids.append(reply(id_)["result"]["sessionId"])
        for running, other in (sids, sids[::-1]):
            question = ask(4, running)
            agent.request(5, "session/cancel", sessionId=other)
            assert "result" in reply(5)
            before = server.tool_calls
            agent.answer(question, "allow")
            assert reply(4)["result"]["stopReason"] == "end_turn"
            assert server.tool_calls == before + 1
            # And its own stop still ends it, and only this turn of it.
            ask(6, running)
            agent.request(7, "session/cancel", sessionId=running)
            ended = replies(6, 7)
            assert ended[6]["result"]["stopReason"] == "cancelled", ended
            assert server.tool_calls == before + 1

            # Right after it was sent, while the model thinks, and while it
            # waits for an answer begun before the message was. A stop that
            # names no chat, or not one that's open, ends nothing.
            for began, wait in ((False, False), (False, True), (True, False), (True, True)):
                meta = {}
                thinking.unlink(missing_ok=True)
                if began:
                    agent.send(dict(jsonrpc="2.0", method="skink/preview", params=dict(
                        sessionId=running, words="wait-please", token="t")))
                    meta = dict(_meta=dict(skinkPreview="t"))
                    begins(1)
                agent.request(8, "session/prompt", sessionId=running,
                              prompt=[{"type": "text", "text": "wait-please"}], **meta)
                if wait:
                    begins(1)
                    time.sleep(.2)
                for id_, params in ((9, {}), (10, dict(sessionId=7)), (11, dict(sessionId=other))):
                    agent.request(id_, "session/cancel", **params)
                    assert "result" in reply(id_), params
                agent.request(12, "session/cancel", sessionId=running)
                ended = replies(8, 12)
                assert ended[8]["result"]["stopReason"] == "cancelled", (began, wait, ended)
                # The message waited for the answer already begun, and asked for
                # no other.
                if began or wait:
                    assert thinking.read_text() == "began\n", (began, wait, thinking.read_text())
            # None of it lingers.
            agent.request(13, "session/prompt", sessionId=running,
                          prompt=[{"type": "text", "text": "hello"}])
            assert reply(13)["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()
        server.shutdown()
print("PASS (f3) stopping a chat leaves the others alone")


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

        # read() and replace() both return {revision, identifier,
        # updated_at, values}: no "rev" field (an OMP export mints its own
        # hash in its own canonical form, not this store).
        agent.request(2, "skink/preferences", **{})
        read = agent.recv()["result"]
        assert read["revision"] == 0 and read["values"] == {}
        assert "rev" not in read and "updated_at" in read
        identifier = read["identifier"]
        assert identifier

        agent.request(3, "skink/preferences", revision=0, values={"ui.theme": "dark"})
        replaced = agent.recv()["result"]
        assert replaced["revision"] == 1 and replaced["values"] == {"ui.theme": "dark"}
        assert replaced["identifier"] == identifier and "rev" not in replaced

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
        still = agent.recv()["result"]
        assert still["revision"] == 1 and still["values"] == {"ui.theme": "dark"}
        assert still["identifier"] == identifier
    finally:
        agent.close()

    # Survives a restart of the main process.
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        restarted = agent.recv()["result"]
        assert restarted["revision"] == 1 and restarted["values"] == {"ui.theme": "dark"}
        assert restarted["identifier"] == identifier
    finally:
        agent.close()

    # Preferences grant nothing, so --setup (no provider at all) can read
    # and write them too.
    setup = subprocess.Popen(
        [binary, "acp", "--setup", str(store)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        text=True,
        encoding="utf-8",
    )
    try:
        print(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                          "params": {"protocolVersion": 1}}),
              file=setup.stdin, flush=True)
        assert json.loads(setup.stdout.readline())["id"] == 1
        print(json.dumps({"jsonrpc": "2.0", "id": 2, "method": "skink/preferences",
                          "params": {"revision": 1, "values": {"ui.theme": "dark", "ui.font": 12}}}),
              file=setup.stdin, flush=True)
        setup_reply = json.loads(setup.stdout.readline())["result"]
        assert setup_reply["revision"] == 2
        assert setup_reply["values"] == {"ui.theme": "dark", "ui.font": 12}
        assert setup_reply["identifier"] == identifier and "rev" not in setup_reply
    finally:
        setup.stdin.close()
        setup.wait(timeout=10)

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        final = agent.recv()["result"]
        assert final["revision"] == 2
        assert final["values"] == {"ui.theme": "dark", "ui.font": 12}
        assert final["identifier"] == identifier
    finally:
        agent.close()
print("PASS (g) preferences: read, replace, stale/bad-key/oversize rejections, restart, --setup")


# ---------------------------------------------------------------------------
# (h) a session/load finds a turn no process is still running (killed while
# a permission was pending): it closes that turn truthfully, once, before
# replaying. No session/request_permission is re-sent (nothing live is
# waiting for one), _skink/task reports "failed", and a second load writes
# nothing further.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "interrupted"
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store)
    sid = None
    tool_call_id = None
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
    finally:
        # kill -9: no clean shutdown, no turn_end, no permission_close ever
        # reaches the log. The process never gets a chance to write either.
        agent.proc.kill()
        agent.proc.wait(timeout=10)
        server.shutdown()
    assert sid and tool_call_id

    log = store / "tasks" / f"{sid}.jsonl"
    before_lines = log.read_text(encoding="utf-8").splitlines()
    assert not any(json.loads(line).get("type") == "turn_end" for line in before_lines[1:])

    def load_and_check():
        server = pages_server()
        pages = pages_entry(server)
        agent = Agent(store)
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])

            r_user = agent.recv()["params"]["update"]
            assert r_user["sessionUpdate"] == "user_message_chunk"
            assert r_user["content"]["text"] == "search-please"

            r_agent = agent.recv()["params"]["update"]
            assert r_agent["sessionUpdate"] == "agent_message_chunk"
            assert r_agent["content"]["text"] == SAID

            # The tool_call itself already carries the closed-out status:
            # replay folds to the latest known status, never a separate
            # pending message first.
            r_tool = agent.recv()["params"]["update"]
            assert r_tool["sessionUpdate"] == "tool_call"
            assert r_tool["toolCallId"] == tool_call_id
            assert r_tool["status"] == "failed"

            r_update = agent.recv()["params"]["update"]
            assert r_update["sessionUpdate"] == "tool_call_update"
            assert r_update["toolCallId"] == tool_call_id
            assert r_update["status"] == "failed"
            assert r_update["_meta"]["skink"]["permission"] == "expired"

            # No tool is known to blame. load_and_check() runs twice, so
            # this also proves a second load doesn't repeat the note.
            note = agent.recv()["params"]["update"]
            assert note["sessionUpdate"] == "agent_message_chunk"
            assert note["content"]["text"] == "\n\nSomething went wrong, so this didn't finish. Try again."

            failed_task = agent.recv()
            assert failed_task["method"] == "_skink/task"
            # A cold load's own final _skink/task carries the ended turn's
            # stopReason too, the same as a live turn-end push does.
            assert failed_task["params"]["task"]["status"] == "failed"
            assert failed_task["params"]["task"]["stopReason"] == "failed"

            load_reply = agent.recv()
            assert load_reply["id"] == 2 and "result" in load_reply
        finally:
            agent.close()
            server.shutdown()

    load_and_check()
    after_first_load = log.read_text(encoding="utf-8").splitlines()
    assert len(after_first_load) == len(before_lines) + 3  # permission_close, tool_status, turn_end

    load_and_check()
    after_second_load = log.read_text(encoding="utf-8").splitlines()
    assert after_second_load == after_first_load, "a second load must write nothing further"
    # Nothing was ever live to finish this turn (the process died mid-wait),
    # so there is no live sequence to compare a replay against here, unlike
    # the other scenarios: the two replays above, which load_and_check()
    # already asserted carry matching tool_call/tool_call_update/_skink/task
    # content (including the "expired" permission and "failed" stopReason),
    # are themselves the only two views that can ever exist of this turn.
print("PASS (h) a turn no process is running closes truthfully, once, before replaying")


# ---------------------------------------------------------------------------
# (i) a permission left unanswered closes with outcome expired, live and on
# replay, and the turn ends normally (the same as a deny).
# SKINK_TEST_PERMISSION_SECONDS overrides the real 90s wait for this.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "expire"
    transcript = []
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store, transcript, env={"SKINK_TEST_PERMISSION_SECONDS": "1"})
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

        # Never answered: after SKINK_TEST_PERMISSION_SECONDS, approve()
        # gives up on its own, the same way a deny unwinds the turn.
        running_again = agent.recv()
        assert running_again["method"] == "_skink/task"
        assert running_again["params"]["task"]["status"] == "running"

        tool_update = agent.recv()["params"]["update"]
        assert tool_update["sessionUpdate"] == "tool_call_update"
        assert tool_update["toolCallId"] == tool_call_id
        assert tool_update["status"] == "failed"
        # The live update itself carries the resolved permission's outcome,
        # the same as a later replay's tool_call_update does.
        assert tool_update["_meta"]["skink"]["permission"] == "expired"

        final_chunk = agent.recv()["params"]["update"]
        assert final_chunk["sessionUpdate"] == "agent_message_chunk"
        assert final_chunk["content"]["text"] == "\n\nThere was no answer, so Skink stopped there."

        idle = agent.recv()
        assert idle["method"] == "_skink/task"
        assert idle["params"]["task"]["status"] == "idle"
        assert idle["params"]["task"]["stopReason"] == "end_turn"

        prompt_reply = agent.recv()
        assert prompt_reply["id"] == 3
        assert prompt_reply["result"]["stopReason"] == "end_turn"
        assert server.tool_calls == 0
        live_updates, live_task = agent.updates, agent.last_task
    finally:
        agent.close()
        server.shutdown()

    # Replay after a restart shows the same expired outcome.
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
        agent.recv()  # user_message_chunk
        agent.recv()  # agent_message_chunk "Looking that up..."
        r_tool = agent.recv()["params"]["update"]
        assert r_tool["status"] == "failed"
        r_update = agent.recv()["params"]["update"]
        assert r_update["status"] == "failed"
        assert r_update["_meta"]["skink"]["permission"] == "expired"
        assert agent.recv()["params"]["update"]["content"]["text"] == final_chunk["content"]["text"]
        idle = agent.recv()
        assert idle["params"]["task"]["status"] == "idle"
        # Replay's own final _skink/task carries the ended turn's
        # stopReason too, the same as the live turn-end push did.
        assert idle["params"]["task"]["stopReason"] == "end_turn"
        load_reply = agent.recv()
        assert load_reply["id"] == 2
        assert_equivalent("expire", live_updates, live_task, agent.updates, agent.last_task)
    finally:
        agent.close()
        server.shutdown()
    save_transcript("u1-transcript-expire.jsonl", transcript)
print("PASS (i) a permission left unanswered closes with outcome expired, live and on "
     "replay; live equals replay")


# ---------------------------------------------------------------------------
# (j) C1: atomic replay against live output. A mid-turn load lands exactly
# between two live chunks (a real rendezvous via SKINK_TEST_STREAM_GATE,
# not a race of chance): the replay at that instant shows precisely what
# was logged so far, nothing more and nothing less, and the chunk released
# right after is still delivered live exactly once, never folded into the
# replay and never dropped.
# ---------------------------------------------------------------------------
def reach_gate(path):
    """Waits until the agent is blocked on the gate, and returns the open gate:
    one byte written to it lets the agent go on."""
    for _ in range(1000):
        try:
            return os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as error:
            assert error.errno == errno.ENXIO, error  # nobody is reading yet
            time.sleep(0.01)
    raise AssertionError("the agent never reached the gate")


def release_gate(path):
    with open(path, "wb") as f:
        f.write(b"x")


if HAS_FIFO:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "atomic"
        gate = Path(root) / "gate"
        os.mkfifo(gate)
        server = pages_server()
        pages = pages_entry(server)
        agent = Agent(store, env={"SKINK_TEST_STREAM_GATE": str(gate)})
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
            sid = agent.recv()["result"]["sessionId"]
            agent.request(3, "session/prompt", sessionId=sid,
                          prompt=[{"type": "text", "text": "stream-please"}])
            agent.recv()  # user_message_chunk
            agent.recv()  # _skink/task running

            first = agent.recv()["params"]["update"]
            assert first["content"]["text"] == LONG + "Looking "
            release_gate(gate)  # let "that " through

            second = agent.recv()["params"]["update"]
            assert second["content"]["text"] == "that "
            # The worker is now blocked on the gate, strictly between the
            # second chunk (already logged and sent) and the third (not yet
            # produced at all): load here, deterministically, right in the
            # middle of the turn.

            agent.capture = False
            agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
            replay = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 4 and "result" in msg:
                    break
                replay.append(msg)
            agent.capture = True

            r_user = replay[0]["params"]["update"]
            assert r_user["sessionUpdate"] == "user_message_chunk"
            assert r_user["content"]["text"] == "stream-please"
            # Exactly the two already-logged chunks, coalesced, never a
            # partial piece and never the third one that hasn't happened yet.
            r_agent_texts = [
                m["params"]["update"]["content"]["text"]
                for m in replay[1:]
                if m.get("method") == "session/update"
                and m["params"]["update"]["sessionUpdate"] == "agent_message_chunk"
            ]
            assert "".join(r_agent_texts) == LONG + "Looking that ", r_agent_texts
            r_task = [m for m in replay if m.get("method") == "_skink/task"][-1]
            assert r_task["params"]["task"]["status"] == "running"
            # Nothing waiting yet either: no tool call has even been placed.
            assert not any(m.get("method") == "session/request_permission" for m in replay)

            release_gate(gate)  # let "up..." and the tool call through

            third = agent.recv()["params"]["update"]
            assert third["sessionUpdate"] == "agent_message_chunk"
            assert third["content"]["text"] == "up..."
            tool_call = agent.recv()["params"]["update"]
            assert tool_call["sessionUpdate"] == "tool_call"
            tool_call_id = tool_call["toolCallId"]
            waiting = agent.recv()
            assert waiting["params"]["task"]["status"] == "waiting"
            permission = agent.recv()
            request_id = permission["id"]
            agent.answer(request_id, "allow")
            agent.recv()  # _skink/task running
            tool_update = agent.recv()["params"]["update"]
            assert tool_update["toolCallId"] == tool_call_id
            assert tool_update["status"] == "completed"
            final_chunk = agent.recv()["params"]["update"]
            assert final_chunk["content"]["text"] == "\n\nFound it."
            idle = agent.recv()
            assert idle["params"]["task"]["status"] == "idle"
            reply = agent.recv()
            assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"

            live_updates, live_task = agent.updates, agent.last_task
        finally:
            agent.close()
            server.shutdown()

        # A later, fully independent cold reload (no gate, no race at all)
        # must show exactly the same final picture as the live run above: the
        # replay-batch-plus-subsequent-live sequence the peek actually saw is
        # not a separate, lesser view, it is the same turn.
        server = pages_server()
        pages = pages_entry(server)
        agent = Agent(store)
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
            while True:
                msg = agent.recv()
                if msg.get("id") == 2 and "result" in msg:
                    break
            assert_equivalent("atomic", live_updates, live_task, agent.updates, agent.last_task)
        finally:
            agent.close()
            server.shutdown()
    print("PASS (j) C1: a mid-turn load lands between two live chunks with no "
         "duplicate and no gap; replay-then-live equals a cold reload")
else:
    print("SKIP (j) needs a FIFO test gate, which this platform lacks")


# ---------------------------------------------------------------------------
# (k) C2: a resolved permission is never re-sent. Answer it, then peek with
# no artificial delay at all between the two: the peek must never see
# session/request_permission again, only the already-resolved picture.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "no-resend"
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
        agent.recv()  # agent_message_chunk
        agent.recv()  # tool_call
        agent.recv()  # _skink/task waiting
        permission = agent.recv()
        request_id = permission["id"]

        # Pipeline the answer immediately followed by the peek, with
        # nothing read in between: whichever the worker gets to first,
        # the peek's own synchronous reply can race ahead of, or land
        # behind, the turn's own completion on this one stdout stream.
        # Collect everything until both are seen, in whichever order, and
        # check the one property that must hold regardless: never a
        # second session/request_permission for this already-resolved id.
        agent.answer(request_id, "allow")
        agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
        seen_tool_done = seen_idle = seen_load_reply = seen_prompt_reply = False
        while not (seen_load_reply and seen_prompt_reply):
            msg = agent.recv()
            if msg.get("method") == "session/request_permission":
                assert msg["id"] != request_id, "an already-resolved permission was re-sent"
            if msg.get("method") == "session/update":
                u = msg["params"]["update"]
                if u["sessionUpdate"] == "tool_call_update" and u.get("status") == "completed":
                    seen_tool_done = True
            if msg.get("method") == "_skink/task" and msg["params"]["task"]["status"] == "idle":
                seen_idle = True
            if msg.get("id") == 4 and "result" in msg:
                seen_load_reply = True
            if msg.get("id") == 3:
                assert msg["result"]["stopReason"] == "end_turn"
                seen_prompt_reply = True
        assert seen_tool_done and seen_idle
    finally:
        agent.close()
        server.shutdown()
print("PASS (k) C2: an answered permission is never re-sent by a racing peek")


# ---------------------------------------------------------------------------
# (l) C3: an assistant-only turn (an annotated prompt part with no "user"
# in its audience) sends no live user_message_chunk, and replay shows none
# either; the turn and its own text are still logged and replayed.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "assistant-only"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(
            3,
            "session/prompt",
            sessionId=sid,
            prompt=[{
                "type": "text",
                "text": "a nudge the model sees but the person never typed",
                "annotations": {"audience": ["assistant"]},
            }],
        )
        running = agent.recv()
        assert running["method"] == "_skink/task"
        assert running["params"]["task"]["status"] == "running"
        chunk = agent.recv()["params"]["update"]
        assert chunk["sessionUpdate"] == "agent_message_chunk"
        assert chunk["content"]["text"] == "OK"
        idle = agent.recv()
        assert idle["params"]["task"]["status"] == "idle"
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
        live_updates, live_task = agent.updates, agent.last_task
    finally:
        agent.close()

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while True:
            msg = agent.recv()
            if msg.get("id") == 2 and "result" in msg:
                break
        assert not any(
            u["sessionUpdate"] == "user_message_chunk" for u in agent.updates
        ), agent.updates
        assert_equivalent("assistant-only", live_updates, live_task, agent.updates, agent.last_task)
    finally:
        agent.close()
print("PASS (l) C3: an assistant-only turn carries no live or replayed question")


# ---------------------------------------------------------------------------
# (m) C4: a shortcut (skinkControl) turn carries no question live, and
# replay shows none either: the two are equal. Also: a repeated shortcut
# and a repeated import of the exact same control never duplicate its
# receipt in the log.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "shortcut"
    agent = Agent(store)
    control_id = "88888888-1234-1234-1234-123456789abc"
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        sid = agent.recv()["result"]["sessionId"]
        p = dict(sessionId=sid, prompt=[{"type": "text", "text": "closer"}])
        agent.request(3, "session/prompt",
                      **dict(p, _meta=dict(skinkControl="zoom_in", skinkControlId=control_id)))
        chunk = agent.recv()["params"]["update"]
        assert chunk["sessionUpdate"] == "agent_message_chunk"
        assert chunk["content"]["text"] == "Shortcut · zoom in"
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"

        # Retried with the exact same id: not logged a second time, and
        # (A6) no live answer chunk this time either - the same nothing
        # a replay of the already-logged receipt would send a second
        # time, so live stays equal to replay for a retry too.
        agent.request(4, "session/prompt",
                      **dict(p, _meta=dict(skinkControl="zoom_in", skinkControlId=control_id)))
        retry_reply = agent.recv()
        assert retry_reply["id"] == 4 and retry_reply["result"]["stopReason"] == "end_turn"

        live_updates, live_task = agent.updates, agent.last_task
    finally:
        agent.close()

    log = store / "tasks" / f"{sid}.jsonl"
    receipts = [
        json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()[1:]
        if json.loads(line).get("type") == "turn_start"
        and json.loads(line).get("controlId") == control_id
    ]
    assert len(receipts) == 1, "a retried shortcut must not duplicate its receipt"
    # The real words are still kept for the record; only "echo" marks it
    # as never shown live or replayed as a question.
    assert receipts[0]["question"] == "closer" and receipts[0]["echo"] is False

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while True:
            msg = agent.recv()
            if msg.get("id") == 2 and "result" in msg:
                break
        assert not any(
            u["sessionUpdate"] == "user_message_chunk" for u in agent.updates
        ), agent.updates
        assert [t for t in agent.updates if t["sessionUpdate"] == "agent_message_chunk"]
    finally:
        agent.close()
print("PASS (m) C4: a shortcut turn carries no question live or replayed, "
     "and a retry never duplicates its receipt")


# ---------------------------------------------------------------------------
# (n) C5: log robustness. A torn line (no trailing newline merged with
# garbage) and a wholly malformed line are both skipped, never thrown on;
# one bad log must never fail session/load or session/list for anyone else.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "robust"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        good_sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=good_sid,
                      prompt=[{"type": "text", "text": "hello there"}])
        agent.recv()
        agent.recv()
        agent.recv()
        agent.recv()
        assert agent.recv()["id"] == 3

        agent.request(4, "session/new", cwd=str(store), mcpServers=[])
        bad_sid = agent.recv()["result"]["sessionId"]
        agent.request(5, "session/prompt", sessionId=bad_sid,
                      prompt=[{"type": "text", "text": "hello there"}])
        agent.recv()
        agent.recv()
        agent.recv()
        agent.recv()
        assert agent.recv()["id"] == 5
    finally:
        agent.close()

    bad_log = store / "tasks" / f"{bad_sid}.jsonl"
    with open(bad_log, "ab") as f:
        f.write(b'{"type":"text","seq":99')  # torn: no trailing newline
        f.write(b'not even json\n')  # garbage line, newline-terminated
        f.write(b'{"type":"turn_start","seq":100,"at":"x","question":"z"}\n')

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1

        # The good session still loads cleanly.
        agent.request(2, "session/load", sessionId=good_sid, cwd=str(store), mcpServers=[])
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                break
        assert "result" in msg

        # The bad session's own load never throws either: the reader
        # skips the unparseable lines and still returns what it can.
        agent.request(3, "session/load", sessionId=bad_sid, cwd=str(store), mcpServers=[])
        while True:
            msg = agent.recv()
            if msg.get("id") == 3:
                break
        assert "result" in msg

        # session/list is never taken down by the one bad log either.
        agent.request(4, "session/list", cwd=str(store))
        listed = agent.recv()["result"]["sessions"]
        assert {s["sessionId"] for s in listed} == {good_sid, bad_sid}
    finally:
        agent.close()
print("PASS (n) C5: a torn line and a garbage line are skipped, isolated per session")


# ---------------------------------------------------------------------------
# (o) C6: a first turn shows in session/list as soon as it starts, before
# it ever commits to chats.json; a session with no turn stays unlisted.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "first-turn"
    server = pages_server()
    pages = pages_entry(server)
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1

        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        empty_sid = agent.recv()["result"]["sessionId"]

        agent.request(3, "session/new", cwd=str(store), mcpServers=[pages])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(4, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "search-please"}])
        agent.recv()  # user_message_chunk
        waiting_task = agent.recv()
        assert waiting_task["params"]["task"]["status"] == "running"

        # Still busy, nothing committed to chats.json yet, but the task
        # log already has a turn_start: list it now, from a second
        # in-flight request on the same connection... in this harness,
        # from this same connection, right after the turn_start.
        agent.request(5, "session/list", cwd=str(store))
        # The worker keeps running concurrently; read until the list
        # reply itself arrives, keeping whatever live updates come first.
        listed = None
        while listed is None:
            msg = agent.recv()
            if msg.get("id") == 5:
                listed = msg["result"]["sessions"]
        ids = {s["sessionId"] for s in listed}
        assert sid in ids, ids
        assert empty_sid not in ids, ids
        (entry,) = [s for s in listed if s["sessionId"] == sid]
        assert entry["_meta"]["status"] in ("running", "waiting")

        # Drain the rest of the turn so the process exits cleanly.
        while True:
            msg = agent.recv()
            if msg.get("method") == "session/request_permission":
                agent.answer(msg["id"], "deny")
            if msg.get("id") == 4:
                break
    finally:
        agent.close()
        server.shutdown()
print("PASS (o) C6: a first turn is listed as soon as it starts; an empty session stays unlisted")


# ---------------------------------------------------------------------------
# (p) A5: a mid-turn load carrying _meta.skinkOffline is refused with an
# error, not silently ignored (there is no busy-session import path, and
# importing receipts into the wrong turn's replay would be a silent
# surprise, not a refusal the client could act on).
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "peek-no-offline"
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
        agent.recv()  # agent_message_chunk
        agent.recv()  # tool_call
        agent.recv()  # _skink/task waiting
        permission = agent.recv()
        request_id = permission["id"]

        agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages],
                      _meta=dict(skinkOffline=[{"id": "88888888-1234-1234-1234-123456789abc",
                                                "words": "x", "action": "zoom_in"}]))
        refused = agent.recv()
        assert "error" in refused and refused["id"] == 4

        # The turn itself is unaffected: still answerable normally.
        agent.answer(request_id, "deny")
        agent.recv()  # _skink/task running
        agent.recv()  # tool_call_update
        agent.recv()  # agent_message_chunk "Stopped."
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()
        server.shutdown()
print("PASS (p) A5: a mid-turn load carrying _meta.skinkOffline is refused, not ignored")


# ---------------------------------------------------------------------------
# (q) G1: a production-code gate (SKINK_TEST_GATE_TEXT, inert unless set),
# not a fixture-side race, forces a peek to land between chat.task.text()
# and its live update() for the very same chunk, both under taskStream. The
# peek must block for the whole section - no data at all until released -
# and the chunk is still delivered live exactly once, with the replay that
# follows showing that same single copy, never torn or doubled.
# ---------------------------------------------------------------------------
if HAS_FIFO:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "gate-text"
        gate = Path(root) / "gate"
        os.mkfifo(gate)
        agent = Agent(store, env={"SKINK_TEST_GATE_TEXT": str(gate)})
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/new", cwd=str(store))
            sid = agent.recv()["result"]["sessionId"]
            agent.request(3, "session/prompt", sessionId=sid,
                          prompt=[{"type": "text", "text": "hi"}])
            agent.recv()  # user_message_chunk
            agent.recv()  # _skink/task running
            held = reach_gate(gate)
            # The worker is now blocked in the gate: "OK" is already logged
            # under taskStream, but update() hasn't sent it yet, and taskStream
            # itself isn't released until it does.

            agent.capture = False
            agent.request(4, "session/load", sessionId=sid, cwd=str(store))
            ready, _, _ = select.select([agent.proc.stdout], [], [], 0.3)
            assert not ready, "a peek must block for the whole gated section"

            os.write(held, b"x")
            os.close(held)

            live_chunk = agent.recv()["params"]["update"]
            assert live_chunk["sessionUpdate"] == "agent_message_chunk"
            assert live_chunk["content"]["text"] == "OK"

            replay = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 4 and "result" in msg:
                    break
                replay.append(msg)
            agent.capture = True
            r_texts = [
                m["params"]["update"]["content"]["text"]
                for m in replay
                if m.get("method") == "session/update"
                and m["params"]["update"]["sessionUpdate"] == "agent_message_chunk"
            ]
            assert r_texts == ["OK"], r_texts

            idle = agent.recv()
            assert idle["method"] == "_skink/task"
            assert idle["params"]["task"]["status"] == "idle"
            reply = agent.recv()
            assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
        finally:
            agent.close()
    print("PASS (q) G1: a peek gated between text() and update() blocks for the whole "
         "section, and the chunk is delivered live exactly once")
else:
    print("SKIP (q) needs a FIFO test gate, which this platform lacks")


# ---------------------------------------------------------------------------
# (r) G2/A1: a permission that times out (SKINK_TEST_PERMISSION_SECONDS) is
# marked resolved immediately after the wait gives up, before the new
# SKINK_TEST_GATE_APPROVE gate - a test can land a peek deterministically in
# the exact window the timeout race used to leave open, and it must never
# see the permission re-sent.
# ---------------------------------------------------------------------------
if HAS_FIFO:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "gate-approve"
        gate = Path(root) / "gate"
        os.mkfifo(gate)
        server = pages_server()
        pages = pages_entry(server)
        agent = Agent(store, env={"SKINK_TEST_PERMISSION_SECONDS": "1",
                                  "SKINK_TEST_GATE_APPROVE": str(gate)})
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
            agent.recv()  # tool_call
            agent.recv()  # _skink/task waiting
            permission = agent.recv()
            assert permission["method"] == "session/request_permission"

            # Never answered: approve() waits out SKINK_TEST_PERMISSION_SECONDS,
            # then - per A1 - marks the permission resolved right away, before
            # it ever reaches the gate just below. Give the real 1-second timer
            # time to actually elapse first: peeking a permission that's still
            # genuinely pending is a different, already-covered case (scenario
            # (a)/(b)/(k)) where a re-send is correct, not this one.
            time.sleep(1.5)
            agent.capture = False
            agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
            replay = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 4 and "result" in msg:
                    break
                replay.append(msg)
            agent.capture = True
            # A1's whole point: this peek must never see the already-timed-out
            # permission re-sent, however it lands relative to the gate.
            assert not any(m.get("method") == "session/request_permission" for m in replay)

            release_gate(gate)

            agent.recv()  # _skink/task running
            tool_update = agent.recv()["params"]["update"]
            assert tool_update["status"] == "failed"
            agent.recv()  # agent_message_chunk "Can't search."
            agent.recv()  # _skink/task idle
            reply = agent.recv()
            assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
        finally:
            agent.close()
            server.shutdown()
    print("PASS (r) G2/A1: a timed-out permission is marked resolved before a racing peek "
         "can ever see it re-sent")
else:
    print("SKIP (r) needs a FIFO test gate, which this platform lacks")


# ---------------------------------------------------------------------------
# (s) G3/R1: a peek gated right after turnRunning is cleared but before the
# terminal _skink/task is sent must report the turn's real, finished status
# (from idleTaskStatus), never a stale "running" for a turn that's already
# over.
# ---------------------------------------------------------------------------
if HAS_FIFO:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "gate-closeturn"
        gate = Path(root) / "gate"
        os.mkfifo(gate)
        agent = Agent(store, env={"SKINK_TEST_GATE_CLOSETURN": str(gate)})
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/new", cwd=str(store))
            sid = agent.recv()["result"]["sessionId"]
            agent.request(3, "session/prompt", sessionId=sid,
                          prompt=[{"type": "text", "text": "hi"}])
            agent.recv()  # user_message_chunk
            agent.recv()  # _skink/task running
            agent.recv()  # agent_message_chunk "OK"
            # The worker reaches the gate right after sending that very
            # chunk, with nothing else in between. testGate() opens the FIFO
            # for reading, which POSIX blocks until a writer attaches; opening
            # it for writing here therefore itself blocks until the worker is
            # actually parked at the gate (turnRunning already false,
            # closeTurn's own terminal _skink/task not yet sent) - no sleep,
            # no race, and nothing is written yet, so the worker stays parked
            # until released below, well after the peek this is for.
            held = open(gate, "wb")
            agent.capture = False
            agent.request(4, "session/load", sessionId=sid, cwd=str(store))
            replay = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 4 and "result" in msg:
                    break
                replay.append(msg)
            agent.capture = True
            r_task = [m for m in replay if m.get("method") == "_skink/task"][-1]
            # R1: never "running" here - the turn is already finished, even
            # though the live _skink/task telling the original caller so
            # hasn't gone out yet.
            assert r_task["params"]["task"]["status"] == "idle", r_task
            assert r_task["params"]["task"]["stopReason"] == "end_turn"

            held.write(b"x")
            held.close()

            idle = agent.recv()
            assert idle["method"] == "_skink/task"
            assert idle["params"]["task"]["status"] == "idle"
            reply = agent.recv()
            assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
        finally:
            agent.close()
    print("PASS (s) G3/R1: a peek gated right after turnRunning clears reports the turn's "
         "real, finished status, never a stale running")
else:
    print("SKIP (s) needs a FIFO test gate, which this platform lacks")


# ---------------------------------------------------------------------------
# (t) S1: the newline guard actually runs. A torn fragment (no trailing
# newline, the hallmark of a process that died mid-write) is healed on the
# very next append, and a real turn through the agent afterward still
# replays and lists correctly; a second load writes nothing more.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "torn"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "hi"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "OK"
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    data = log_path.read_bytes()
    assert data.endswith(b"\n")
    # Simulate a process that died mid-write: a torn fragment with no
    # trailing newline, appended by hand underneath the agent entirely.
    with open(log_path, "ab") as f:
        f.write(b'{"type":"text","seq":99')

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        # A fresh process: load the session (reading straight through the
        # torn fragment) before resuming it.
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        while True:
            msg = agent.recv()
            if msg.get("id") == 2 and "result" in msg:
                break
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "hi again"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "OK"
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()

    sizes = []
    for attempt in range(2):
        agent = Agent(store)
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/list", cwd=str(store))
            listed = agent.recv()["result"]["sessions"]
            assert any(s["sessionId"] == sid for s in listed), listed

            agent.request(3, "session/load", sessionId=sid, cwd=str(store))
            texts = []
            questions = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 3 and "result" in msg:
                    break
                if msg.get("method") == "session/update":
                    u = msg["params"]["update"]
                    if u["sessionUpdate"] == "agent_message_chunk":
                        texts.append(u["content"]["text"])
                    elif u["sessionUpdate"] == "user_message_chunk":
                        questions.append(u["content"]["text"])
            # Both turns ("hi" -> "OK" and "hi again" -> "OK") replay fine:
            # the torn fragment between them was healed on the "hi again"
            # append (S1's newline guard), not silently left corrupting
            # every read after it. Counting "OK" alone doesn't actually
            # discriminate this: a bug that merges the torn fragment into
            # the "hi again" turn_start (so that whole line, and so the
            # question it would have replayed, is skipped) still leaves
            # the "OK" text that follows it on its own, separate line -
            # the count stays 2 either way. The question itself is what a
            # merged, skipped turn_start actually loses.
            assert "".join(texts).count("OK") == 2, texts
            assert questions == ["hi", "hi again"], questions
        finally:
            agent.close()
        sizes.append(log_path.stat().st_size)
    # A second load writes nothing more: healing the newline happens once,
    # on the next real append, not on every load.
    assert sizes[0] == sizes[1], sizes
print("PASS (t) S1: a torn fragment never blocks a real turn afterward; replay and "
     "session/list both show it, and a second load writes nothing more")


# ---------------------------------------------------------------------------
# (u) S4: a line that's valid JSON but not an object with a string "type"
# (a bare null, a bare number) is skipped like a parse failure, not treated
# as a legitimate event.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-type"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "hi"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "OK"
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write("null\n")
        f.write("123\n")
        # A well-formed event (an object with a string "type") can still
        # carry a field of the wrong JSON type, or be missing one this
        # code expects, from a hand-edited or partly-written line.
        # open()'s own controlId.get<string>() used to throw on the
        # first of these (probe: type_error.302); replayTaskLocked's own
        # toolCallId.at() used to throw on the second (a missing field).
        # Neither may make the rest of the log unreadable.
        f.write(json.dumps({"type": "turn_start", "seq": 100, "controlId": 42}) + "\n")
        f.write(json.dumps({"type": "tool_call", "seq": 101, "title": "broken"}) + "\n")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        texts = []
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                # A graceful JSON-RPC error (the load threw) must still be
                # reported as a clear failure here, never a hang waiting
                # for messages that an agent stuck mid-load will never
                # send.
                assert "result" in msg, msg
                break
            if msg.get("method") == "session/update":
                u = msg["params"]["update"]
                if u["sessionUpdate"] == "agent_message_chunk":
                    texts.append(u["content"]["text"])
        # The dangling turn_start shows no question, so it gets no note.
        assert "".join(texts) == "OK", texts

        # A real turn afterward still works: open()'s own maxSeq/receipt
        # scan, and this very session, survived the malformed lines
        # above intact.
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "hi again"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "OK"
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()

# A second reader of log events: an open turn (a turn_start with no
# matching turn_end) whose tool_status is missing toolCallId used to make
# closeInterruptedTurn throw trying to close it out on the next load. R2:
# a later tool_status missing "status" entirely must be skipped whole,
# never overwriting the real "completed" status already logged for the
# same tool.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-field-open-turn"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write(json.dumps({"type": "turn_start", "seq": 50, "question": "hi"}) + "\n")
        f.write(json.dumps({"type": "tool_call", "seq": 51, "toolCallId": "t1",
                            "title": "x", "kind": "other"}) + "\n")
        f.write(json.dumps({"type": "tool_status", "seq": 52, "toolCallId": "t1",
                            "status": "completed"}) + "\n")
        f.write(json.dumps({"type": "tool_status", "seq": 53, "toolCallId": "t1"}) + "\n")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        tool_status = update_status = None
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                assert "result" in msg, msg
                break
            if msg.get("method") == "session/update":
                u = msg["params"]["update"]
                if u["sessionUpdate"] == "tool_call":
                    tool_status = u["status"]
                elif u["sessionUpdate"] == "tool_call_update":
                    update_status = u["status"]
        # R2: the completed tool stays completed - the status-less
        # tool_status above is skipped whole, never overwriting it.
        assert tool_status == "completed", tool_status
        assert update_status == "completed", update_status
    finally:
        agent.close()

# A third: a closed turn whose turn_end has no stopReason at all used to
# make idleTaskStatus throw computing the next load's own terminal status.
# R3: that turn_end must never count as a closed outcome of "idle" either
# - it reports failed, the same as closeInterruptedTurn would write.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-field-turn-end"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write(json.dumps({"type": "turn_start", "seq": 50, "question": "hi"}) + "\n")
        f.write(json.dumps({"type": "turn_end", "seq": 51}) + "\n")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        final_status = final_stop_reason = None
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                assert "result" in msg, msg
                break
            if msg.get("method") == "_skink/task":
                final_status = msg["params"]["task"]["status"]
                final_stop_reason = msg["params"]["task"].get("stopReason")
        assert final_status == "failed", final_status
        assert final_stop_reason == "failed", final_stop_reason
    finally:
        agent.close()

# A fourth: a turn_start's echo present but not a bool. A3: that must
# fall back to the suppressing value (false) - a corrupt receipt must
# never show its question on replay, even though a genuinely absent
# echo still means an ordinary turn, shown as usual.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-echo"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write(json.dumps({"type": "turn_start", "seq": 50, "question": "secret",
                            "echo": "nope"}) + "\n")
        f.write(json.dumps({"type": "text", "seq": 51, "text": "OK"}) + "\n")
        f.write(json.dumps({"type": "turn_end", "seq": 52, "stopReason": "end_turn"}) + "\n")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        saw_question = False
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                assert "result" in msg, msg
                break
            if msg.get("method") == "session/update":
                u = msg["params"]["update"]
                if u["sessionUpdate"] == "user_message_chunk":
                    saw_question = True
        assert not saw_question
    finally:
        agent.close()

# A fifth: an open turn whose permission_open has an empty requestId and
# whose tool_status has an empty toolCallId. A4: both are skipped whole,
# so closeInterruptedTurn, closing this turn out on the next load, never
# writes permissionClose("") or toolStatus("") itself - "" is never used
# as a map key for either.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-ids-open-turn"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write(json.dumps({"type": "turn_start", "seq": 50, "question": "hi"}) + "\n")
        f.write(json.dumps({"type": "permission_open", "seq": 51, "requestId": "",
                            "toolCallId": "t1"}) + "\n")
        f.write(json.dumps({"type": "tool_status", "seq": 52, "toolCallId": "",
                            "status": "pending"}) + "\n")
    with open(log_path, encoding="utf-8") as f:
        before_lines = f.readlines()

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                assert "result" in msg, msg
                break
    finally:
        agent.close()

    with open(log_path, encoding="utf-8") as f:
        after_lines = f.readlines()
    for line in after_lines[len(before_lines):]:
        event = json.loads(line)
        if event.get("type") == "permission_close":
            assert event.get("requestId") != "", event
        if event.get("type") == "tool_status":
            assert event.get("toolCallId") != "", event

# A sixth: a closed turn's seq is a float, and the next one's is a JSON
# integer too big for a C++ int. N3: both are ignored outright, like a
# missing seq, never folded into this log's own next sequence number -
# never truncated or wrapped into something that could collide with a
# real one.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-seq"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store))
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()

    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write(json.dumps({"type": "turn_start", "seq": 1.5, "question": "hi"}) + "\n")
        f.write(json.dumps({"type": "turn_end", "seq": 99999999999,
                            "stopReason": "end_turn"}) + "\n")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store))
        while True:
            msg = agent.recv()
            if msg.get("id") == 2:
                assert "result" in msg, msg
                break
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "hi again"}])
        agent.recv()  # user_message_chunk
        agent.recv()  # _skink/task running
        agent.recv()  # agent_message_chunk "OK"
        agent.recv()  # _skink/task idle
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()

    with open(log_path, encoding="utf-8") as f:
        lines = [json.loads(line) for line in f if line.strip()]
    new_seqs = [e["seq"] for e in lines[3:] if "seq" in e]
    assert new_seqs, "expected at least one event written after the bad-seq lines"
    for s in new_seqs:
        assert isinstance(s, int) and 0 <= s < 1_000_000, new_seqs

print("PASS (u) S4: a bare null or number line, a well-typed event with a wrong-typed "
     "or missing field, an open turn's tool_status missing toolCallId, a closed "
     "turn's turn_end missing stopReason, a wrong-typed echo, and empty ids in an open "
     "turn, are all skipped whole rather than defaulted or thrown on")


# ---------------------------------------------------------------------------
# (v) R1: a receipt is only counted as logged on a turn_end whose stopReason
# is end_turn. closeInterruptedTurn's own turn_end("failed"), written for a
# receipt torn by a crash right after its turn_start, must never be read
# back later as "this receipt is already answered" - a retry with the same
# controlId still has to write the real answer.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "torn-receipt"
    control_id = "99999999-1234-1234-1234-123456789abc"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()

    # Simulate a process that died right after writing a receipt's
    # turn_start, before the rest of that one atomic write (its text and
    # turn_end) ever landed: by hand, not through the agent, which never
    # writes a turn_start on its own.
    log_path = store / "tasks" / f"{sid}.jsonl"
    with open(log_path, "a", encoding="utf-8", newline="") as f:
        f.write(json.dumps({"type": "turn_start", "seq": 50, "question": "closer",
                           "echo": False, "controlId": control_id}) + "\n")

    # A fresh process loads it: closeInterruptedTurn finds the turn still
    # open and closes it with its own turn_end("failed") - a real line now
    # on disk, appended after this same open() scan already ran.
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while True:
            msg = agent.recv()
            if msg.get("id") == 2 and "result" in msg:
                break
    finally:
        agent.close()

    lines = [json.loads(line) for line in log_path.read_text(encoding="utf-8").splitlines()[1:]]
    turn_ends = [e for e in lines if e.get("type") == "turn_end"]
    assert turn_ends and turn_ends[-1]["stopReason"] == "failed", turn_ends

    # Another fresh process: this open() rescans the whole file, now
    # including that turn_end("failed"). Before the fix, any turn_end
    # right after a turn_start with a controlId counted as a logged
    # receipt; the retry below would then see hasReceipt=true and write
    # nothing. After the fix, only stopReason end_turn counts, so the
    # retry still goes through: a live answer chunk, and a fresh
    # turn_start/text/turn_end receipt actually logged for this id.
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while True:
            msg = agent.recv()
            if msg.get("id") == 2 and "result" in msg:
                break
        p = dict(sessionId=sid, prompt=[{"type": "text", "text": "closer"}])
        agent.request(3, "session/prompt",
                      **dict(p, _meta=dict(skinkControl="zoom_in", skinkControlId=control_id)))
        chunk = agent.recv()["params"]["update"]
        assert chunk["sessionUpdate"] == "agent_message_chunk", chunk
        assert chunk["content"]["text"] == "Shortcut · zoom in"
        reply = agent.recv()
        assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
    finally:
        agent.close()

    lines = [json.loads(line) for line in log_path.read_text(encoding="utf-8").splitlines()[1:]]
    receipts = [e for e in lines
               if e.get("type") == "turn_start" and e.get("controlId") == control_id
               and e.get("echo") is False]
    # The torn one from the first process, plus the real one the retry
    # above just wrote: the retry was never silently skipped.
    assert len(receipts) == 2, receipts
print("PASS (v) R1: a receipt torn by a crash and closed as failed by "
     "closeInterruptedTurn is never counted as already answered")


# ---------------------------------------------------------------------------
# (w) A1: the real gap - wait_for giving up on a timeout, with
# pendingPermissionGuard free until resolved is set just after - is where an
# observer used to be able to see "sent but not yet resolved" and treat an
# already-expired permission as still pending. A peek gated to land exactly
# there must still report it as not pending, from the deadline alone.
# ---------------------------------------------------------------------------
if HAS_FIFO:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "gate-approve-timeout"
        gate = Path(root) / "gate"
        os.mkfifo(gate)
        server = pages_server()
        pages = pages_entry(server)
        agent = Agent(store, env={"SKINK_TEST_PERMISSION_SECONDS": "1",
                                  "SKINK_TEST_GATE_APPROVE_TIMEOUT": str(gate)})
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
            agent.recv()  # tool_call
            agent.recv()  # _skink/task waiting
            permission = agent.recv()
            assert permission["method"] == "session/request_permission"

            # The worker's own wait_for gives up after ~1 second (the real
            # timer, not the gate) and is now parked right in the gap this
            # gate exists to land a peek in: opening the FIFO for writing
            # blocks, deterministically, until that happens.
            held = open(gate, "wb")
            agent.capture = False
            agent.request(4, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
            replay = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 4 and "result" in msg:
                    break
                replay.append(msg)
            agent.capture = True
            # A1's whole point, landed in the exact gap this time: this peek
            # must never see the already-timed-out permission re-sent.
            assert not any(m.get("method") == "session/request_permission" for m in replay)

            held.write(b"x")
            held.close()

            agent.recv()  # _skink/task running
            tool_update = agent.recv()["params"]["update"]
            assert tool_update["status"] == "failed"
            agent.recv()  # agent_message_chunk "Can't search."
            agent.recv()  # _skink/task idle
            reply = agent.recv()
            assert reply["id"] == 3 and reply["result"]["stopReason"] == "end_turn"
        finally:
            agent.close()
            server.shutdown()
    print("PASS (w) A1: a peek landed in the real gap between wait_for giving up and "
         "resolved being set still reports an expired permission as not pending")
else:
    print("SKIP (w) needs a FIFO test gate, which this platform lacks")


# ---------------------------------------------------------------------------
# (x) turnEnd() throwing (a disk error) must never report the turn's live
# terminal status as idle/cancelled: the log itself has no turn_end for it,
# so a later read calls it failed regardless of the real stopReason, and the
# live status sent right after must already agree with that.
# ---------------------------------------------------------------------------
if HAS_FIFO:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "turnend-throws"
        gate = Path(root) / "gate"
        os.mkfifo(gate)
        agent = Agent(store, env={"SKINK_TEST_GATE_TEXT": str(gate)})
        log_path = None
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/new", cwd=str(store))
            sid = agent.recv()["result"]["sessionId"]
            log_path = store / "tasks" / f"{sid}.jsonl"
            agent.request(3, "session/prompt", sessionId=sid,
                          prompt=[{"type": "text", "text": "hi"}])
            agent.recv()  # user_message_chunk
            agent.recv()  # _skink/task running

            # Lands exactly after task.text("OK") buffered it but before the
            # live chunk is sent (same rendezvous as (q)): the file is made
            # unwritable while the worker is held there, so closeTurn's own
            # turnEnd() - which flushes that buffered text first - fails
            # deterministically, not by chance.
            held = open(gate, "wb")
            os.chmod(log_path, 0o400)
            held.write(b"x")
            held.close()

            chunk = agent.recv()["params"]["update"]
            assert chunk["content"]["text"] == "OK"

            task = agent.recv()["params"]["task"]
            assert task["status"] == "failed", task
            assert task["stopReason"] == "failed", task

            reply = agent.recv()
            assert reply["id"] == 3
        finally:
            if log_path is not None:
                try:
                    os.chmod(log_path, 0o600)
                except OSError:
                    pass
            agent.close()
    print("PASS (x): a turnEnd() that throws sends failed live, never idle/cancelled, "
         "for a turn the log itself has no turn_end for")
else:
    print("SKIP (x) needs a FIFO test gate, which this platform lacks")


# ---------------------------------------------------------------------------
# (y) A corrupt preferences.json (truncated, hand-edited, or from some other
# version) must never make every later read or write fail forever: read()
# answers with defaults, and a replace() at the revision an invalid file
# counts as (0) writes a clean document over it.
# ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad-prefs"
    prefs_path = store / "preferences" / "preferences.json"

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        assert agent.recv()["result"]["revision"] == 0
    finally:
        agent.close()

    assert prefs_path.is_file(), prefs_path
    prefs_path.write_text("{not even json", encoding="utf-8", newline="")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        read = agent.recv()["result"]
        assert read["revision"] == 0 and read["values"] == {}, read

        agent.request(3, "skink/preferences", revision=0, values={"ui.theme": "dark"})
        replaced = agent.recv()["result"]
        assert replaced["revision"] == 1, replaced
        assert replaced["values"] == {"ui.theme": "dark"}, replaced
    finally:
        agent.close()

    doc = json.loads(prefs_path.read_text(encoding="utf-8"))
    assert doc["revision"] == 1 and doc["values"] == {"ui.theme": "dark"}, doc

    # An I/O failure reading an otherwise-present file (unreadable, not
    # invalid) must never be treated as revision 0 either: that would let
    # a replace() at revision 0 silently overwrite a real document this
    # call only failed to read, losing it. It must error instead, and the
    # real document on disk must come through untouched.
    # Windows has no POSIX permission bits to make a file unreadable this way.
    if os.name != "nt":
        before = prefs_path.read_bytes()
        os.chmod(prefs_path, 0o000)
        try:
            agent = Agent(store)
            try:
                agent.request(1, "initialize", protocolVersion=1)
                assert agent.recv()["id"] == 1
                agent.request(2, "skink/preferences", **{})
                assert "error" in agent.recv()

                agent.request(3, "skink/preferences", revision=1,
                              values={"ui.theme": "light"})
                assert "error" in agent.recv()
            finally:
                agent.close()
        finally:
            os.chmod(prefs_path, 0o600)
        assert prefs_path.read_bytes() == before, "an unreadable file must never be overwritten"

    # A document from a newer version than this build understands is a
    # real error too, never "invalid": overwriting it at revision 0 could
    # lose fields a newer build wrote that this one doesn't know to keep.
    future = {"version": 2, "revision": 0, "identifier": "future-id",
              "updated_at": "2030-01-01T00:00:00Z",
              "values": {"a.field.from.the.future": True}}
    prefs_path.write_text(json.dumps(future), encoding="utf-8", newline="")

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        assert "error" in agent.recv()

        agent.request(3, "skink/preferences", revision=0, values={"ui.theme": "dark"})
        assert "error" in agent.recv()
    finally:
        agent.close()
    assert json.loads(prefs_path.read_text(encoding="utf-8")) == future, \
        "a newer-version document must never be overwritten"

    # R1: a newer-version document that also happens to be over the usual
    # 128 KB size limit must still error, never be silently defaulted
    # away by the size check alone - version is checked first, so size
    # can never hide a version this build must not touch.
    huge = {"version": 2, "revision": 0, "identifier": "future-id-huge",
            "updated_at": "2030-01-01T00:00:00Z",
            "values": {"a.field.from.the.future": "x" * (200 * 1024)}}
    prefs_path.write_text(json.dumps(huge), encoding="utf-8", newline="")
    assert prefs_path.stat().st_size > 128 * 1024

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        assert "error" in agent.recv()

        agent.request(3, "skink/preferences", revision=0, values={"ui.theme": "dark"})
        assert "error" in agent.recv()
    finally:
        agent.close()
    assert json.loads(prefs_path.read_text(encoding="utf-8")) == huge, \
        "a newer-version document over the size limit must never be overwritten either"

    # An oversize document of this same version is real data too (a build
    # with a larger value cap could have written it): size alone never
    # makes a document disposable, so it errors rather than defaulting.
    big = {"version": 1, "revision": 5, "identifier": "same-version-big",
           "updated_at": "2030-01-01T00:00:00Z",
           "values": {"ui.big": "x" * (140 * 1024)}}
    prefs_path.write_text(json.dumps(big), encoding="utf-8", newline="")
    assert prefs_path.stat().st_size > 128 * 1024

    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "skink/preferences", **{})
        assert "error" in agent.recv(), "an oversize document must not read as defaults"

        agent.request(3, "skink/preferences", revision=0, values={"ui.theme": "dark"})
        assert "error" in agent.recv()
    finally:
        agent.close()
    assert json.loads(prefs_path.read_text(encoding="utf-8")) == big, \
        "an oversize same-version document must never be overwritten"
print("PASS (y): a corrupt preferences.json reads as defaults and a replace at "
     "revision 0 writes a clean document over it, but an unreadable, newer-version, "
     "or oversize file errors instead of being silently overwritten")


# ---------------------------------------------------------------------------
# (z) The passage kept beside a completed webpane_point call: see Task
# records. Equality to the call's own argument, length, UTF-8 and url/site
# rules; never from another tool or a refused/denied/failed call; live
# equals replay, mid-turn and after a restart; a damaged line loses only
# what's damaged.
# ---------------------------------------------------------------------------
POINT_TEXT = "The exact line that answers the question."
QUERY_TOKEN = "deadquerytoken99"
CRED_TOKEN = "deadcredtoken88"
FRAG_TOKEN = "deadfragtoken77"


def point_result(text, url=None, is_error=False, structured=True):
    out = {"content": [{"type": "text", "text": text}]}
    if structured:
        passage = {"text": text}
        if url is not None:
            passage["url"] = url
        out["structuredContent"] = {"passage": passage}
    if is_error:
        out["isError"] = True
    return out


def echo(url=None, is_error=False, structured=True):
    return lambda params: point_result(params["arguments"]["text"], url, is_error, structured)


def passage_of(update):
    return update.get("_meta", {}).get("skink", {}).get("passage")


def corrupt(path, fix):
    """Edits every tool_status line's own "passage" in place with fix."""
    lines = []
    for line in path.read_text(encoding="utf-8").splitlines(keepends=True):
        event = json.loads(line)
        if event.get("type") == "tool_status" and "passage" in event:
            fix(event["passage"])
            line = json.dumps(event) + "\n"
        lines.append(line)
    path.write_text("".join(lines), encoding="utf-8", newline="")


def load_replay(store, sid, transcript):
    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while agent.recv().get("id") != 2:
            pass
        return agent.updates, agent.last_task
    finally:
        agent.close()


def run_point(store, transcript, trigger, point_response):
    """One webpane_point call, needing no permission (not a "_page__" tool):
    its own final tool_call_update, the raw log, and the live view."""
    server = pages_server()
    server.point_response = point_response
    pages = pages_entry(server)
    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": trigger}])
        assert agent.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent.recv()["params"]["task"]["status"] == "running"
        tool_call = agent.recv()["params"]["update"]
        assert tool_call["sessionUpdate"] == "tool_call"
        update = agent.recv()["params"]["update"]
        assert update["sessionUpdate"] == "tool_call_update"
        assert update["toolCallId"] == tool_call["toolCallId"]
        agent.recv()  # agent_message_chunk: "Found it." or "Can't search."
        idle = agent.recv()
        assert idle["params"]["task"]["status"] == "idle"
        reply = agent.recv()
        assert reply["id"] == 3
        log = (store / "tasks" / f"{sid}.jsonl").read_text(encoding="utf-8")
        return sid, update, log, agent.updates, agent.last_task
    finally:
        agent.close()
        server.shutdown()


def run_point_chain(store, transcript, outcome, point_response):
    """point-chain-please: a search needing permission, then (only if allowed)
    a webpane_point call in the same turn, so a passage and an unrelated
    permission are shown never to touch each other's own tool call."""
    server = pages_server()
    server.point_response = point_response
    pages = pages_entry(server)
    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
        sid = agent.recv()["result"]["sessionId"]
        agent.request(3, "session/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "point-chain-please"}])
        assert agent.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent.recv()["params"]["task"]["status"] == "running"
        search_call = agent.recv()["params"]["update"]
        assert search_call["sessionUpdate"] == "tool_call"
        waiting = agent.recv()
        request_id = waiting["params"]["task"]["waiting"]["requestId"]
        agent.recv()  # session/request_permission
        # A mid-turn peek, same mechanism as (a)/(b), landing in the one
        # deterministic window this turn blocks in: before point has run.
        agent.capture = False
        agent.request(9, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages])
        assert agent.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent.recv()["params"]["update"]["sessionUpdate"] == "tool_call"
        r_waiting = agent.recv()
        assert r_waiting["params"]["task"]["waiting"]["requestId"] == request_id
        r_permission = agent.recv()
        assert r_permission["id"] == request_id
        load_reply = agent.recv()
        assert load_reply["id"] == 9 and "result" in load_reply
        agent.capture = True
        agent.answer(request_id, outcome)
        assert agent.recv()["params"]["task"]["status"] == "running"
        search_update = agent.recv()["params"]["update"]
        assert search_update["sessionUpdate"] == "tool_call_update"
        point_update = None
        if outcome == "allow":
            point_call = agent.recv()["params"]["update"]
            assert point_call["sessionUpdate"] == "tool_call"
            point_update = agent.recv()["params"]["update"]
            assert point_update["sessionUpdate"] == "tool_call_update"
        final = agent.recv()["params"]["update"]
        assert final["sessionUpdate"] == "agent_message_chunk"
        if outcome == "deny":
            assert final["content"]["text"] == "Stopped."
        idle = agent.recv()
        assert idle["params"]["task"]["status"] == "idle"
        reply = agent.recv()
        assert reply["id"] == 3
        return search_update, point_update
    finally:
        agent.close()
        server.shutdown()


def chain_response(params):
    if params["name"] == "webpane_point":
        return point_result(params["arguments"]["text"], "https://example.org/chain")
    return {"content": [{"type": "text", "text": MARKER}]}


def chain_response_second(params):
    if params["name"] == "webpane_point":
        return point_result(params["arguments"]["text"], "https://example.org/second")
    return {"content": [{"type": "text", "text": MARKER}]}


def run_restart_ids(store, transcript):
    """A step's own id must stay unique across a restart, since the log
    outlives the counter that used to make it: one process keeps a
    passage, a second process (a fresh counter) completes a step with no
    passage and then one with a different passage, and a third process's
    replay must still show each passage on only its own step."""
    # Process 1: a lone point call, kept with its own passage.
    server1 = pages_server()
    server1.point_response = echo("https://example.org/first")
    pages1 = pages_entry(server1)
    agent1 = Agent(store, transcript)
    try:
        agent1.request(1, "initialize", protocolVersion=1)
        assert agent1.recv()["id"] == 1
        agent1.request(2, "session/new", cwd=str(store), mcpServers=[pages1])
        sid = agent1.recv()["result"]["sessionId"]
        agent1.request(3, "session/prompt", sessionId=sid,
                       prompt=[{"type": "text", "text": "point-please"}])
        assert agent1.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent1.recv()["params"]["task"]["status"] == "running"
        first_call = agent1.recv()["params"]["update"]
        first_update = agent1.recv()["params"]["update"]
        agent1.recv()  # agent_message_chunk
        assert agent1.recv()["params"]["task"]["status"] == "idle"
        assert agent1.recv()["id"] == 3
    finally:
        agent1.close()
        server1.shutdown()
    first_id = first_call["toolCallId"]
    assert passage_of(first_update) == {"text": POINT_TEXT, "site": "example.org",
                                        "url": "https://example.org/first"}

    # Process 2: a fresh counter, continuing the same session with a step
    # that completes without a passage (the search, needing permission)
    # and then one with a different passage.
    server2 = pages_server()
    server2.point_response = chain_response_second
    pages2 = pages_entry(server2)
    agent2 = Agent(store, transcript)
    try:
        agent2.request(1, "initialize", protocolVersion=1)
        assert agent2.recv()["id"] == 1
        agent2.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[pages2])
        assert agent2.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent2.recv()["params"]["update"]["sessionUpdate"] == "tool_call"
        assert agent2.recv()["params"]["update"]["sessionUpdate"] == "tool_call_update"
        assert agent2.recv()["params"]["update"]["sessionUpdate"] == "agent_message_chunk"
        assert agent2.recv()["params"]["task"]["status"] == "idle"
        assert agent2.recv()["id"] == 2

        agent2.request(3, "session/prompt", sessionId=sid,
                       prompt=[{"type": "text", "text": "point-chain-please"}])
        assert agent2.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent2.recv()["params"]["task"]["status"] == "running"
        search_call = agent2.recv()["params"]["update"]
        waiting = agent2.recv()
        request_id = waiting["params"]["task"]["waiting"]["requestId"]
        agent2.recv()  # session/request_permission
        agent2.answer(request_id, "allow")
        assert agent2.recv()["params"]["task"]["status"] == "running"
        search_update = agent2.recv()["params"]["update"]
        point_call = agent2.recv()["params"]["update"]
        point_update = agent2.recv()["params"]["update"]
        agent2.recv()  # agent_message_chunk
        assert agent2.recv()["params"]["task"]["status"] == "idle"
        assert agent2.recv()["id"] == 3
    finally:
        agent2.close()
        server2.shutdown()
    search_id, point_id = search_call["toolCallId"], point_call["toolCallId"]
    assert search_update["_meta"]["skink"]["permission"] == "allowed"
    assert passage_of(search_update) is None
    assert passage_of(point_update) == {"text": POINT_TEXT, "site": "example.org",
                                        "url": "https://example.org/second"}
    assert len({first_id, search_id, point_id}) == 3, "every id must be its own"

    # Process 3: a third process's replay shows the same three steps, each
    # passage (and the permission) still only on its own step.
    replayed, _ = load_replay(store, sid, transcript)
    by_id = {}
    for u in replayed:
        if u["sessionUpdate"] in ("tool_call", "tool_call_update"):
            by_id.setdefault(u["toolCallId"], {}).update(u)
    assert passage_of(by_id[first_id]) == passage_of(first_update)
    assert passage_of(by_id[search_id]) is None
    assert by_id[search_id]["_meta"]["skink"]["permission"] == "allowed"
    assert passage_of(by_id[point_id]) == passage_of(point_update)


with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "passages"
    transcript = []

    # Success: a kept url with its fragment dropped, and the site worked out
    # from it; a mid-turn peek sees the same passage; a restart's replay is
    # equal to what the live client already saw.
    sid, update, log, live_updates, live_task = run_point(
        store, transcript, "point-please",
        echo("https://example.org/seen#" + FRAG_TOKEN),
    )
    assert passage_of(update) == {"text": POINT_TEXT, "site": "example.org",
                                  "url": "https://example.org/seen"}, passage_of(update)
    assert "step" in update["_meta"]["skink"]  # beside it, not replaced
    assert FRAG_TOKEN not in log

    agent = Agent(store, transcript)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while agent.recv().get("id") != 2:
            pass
    finally:
        agent.close()
    assert_equivalent("(z) passage", live_updates, live_task, agent.updates, agent.last_task)
    save_transcript("z-passage-restart.txt", transcript)

    # A mid-turn peek lands, by real rendezvous, exactly once the point
    # call's own tool_call_update is logged and sent live but before this
    # turn's reply: the replayed passage there must already equal the
    # live one, not wait for the turn (or a restart) to finish first.
    if HAS_FIFO:
        gate = Path(root) / "point-gate"
        os.mkfifo(gate)
        server = pages_server()
        server.point_response = echo("https://example.org/midturn")
        pages = pages_entry(server)
        agent = Agent(store, transcript, env={"SKINK_TEST_POINT_GATE": str(gate)})
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/new", cwd=str(store), mcpServers=[pages])
            mid_sid = agent.recv()["result"]["sessionId"]
            agent.request(3, "session/prompt", sessionId=mid_sid,
                          prompt=[{"type": "text", "text": "point-please"}])
            assert agent.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
            assert agent.recv()["params"]["task"]["status"] == "running"
            assert agent.recv()["params"]["update"]["sessionUpdate"] == "tool_call"
            mid_update = agent.recv()["params"]["update"]
            assert mid_update["sessionUpdate"] == "tool_call_update"

            agent.capture = False
            agent.request(9, "session/load", sessionId=mid_sid, cwd=str(store), mcpServers=[pages])
            replay = []
            while True:
                msg = agent.recv()
                if msg.get("id") == 9 and "result" in msg:
                    break
                replay.append(msg)
            agent.capture = True
            r_task = [m for m in replay if m.get("method") == "_skink/task"][-1]
            assert r_task["params"]["task"]["status"] == "running"
            r_update = next(
                m["params"]["update"] for m in replay
                if m.get("method") == "session/update"
                and m["params"]["update"].get("sessionUpdate") == "tool_call_update")
            assert passage_of(r_update) == passage_of(mid_update)

            release_gate(gate)
            agent.recv()  # agent_message_chunk
            assert agent.recv()["params"]["task"]["status"] == "idle"
            assert agent.recv()["id"] == 3
        finally:
            agent.close()
            server.shutdown()

    # A site the browser sends is ignored; only the host of url counts.
    _, u, _, *_ = run_point(
        store, transcript, "point-please",
        lambda p: {"content": [{"type": "text", "text": p["arguments"]["text"]}],
                   "structuredContent": {"passage": {"text": p["arguments"]["text"],
                                                      "url": "https://good.example/seen",
                                                      "site": "evil.example"}}},
    )
    assert passage_of(u) == {"text": POINT_TEXT, "site": "good.example",
                             "url": "https://good.example/seen"}

    # The query string and credentials themselves never reach STORE, but the
    # site worked out from that same url does.
    for label, url, token in (
        ("query", f"https://example.org/seen?t={QUERY_TOKEN}", QUERY_TOKEN),
        ("credentials", f"https://user:{CRED_TOKEN}@example.org/seen", CRED_TOKEN),
    ):
        _, u, lg, *_ = run_point(store, transcript, "point-please", echo(url))
        assert passage_of(u) == {"text": POINT_TEXT, "site": "example.org"}, (label, passage_of(u))
        assert token not in lg, label

    # Not http(s), or too long to keep: the url is left out either way, but
    # the site is kept when the address at least parses.
    for label, url, keeps_site in (
        ("non-http", "ftp://example.org/seen", False),
        ("overlong", "https://example.org/" + "p" * 2100, True),
    ):
        _, u, _, *_ = run_point(store, transcript, "point-please", echo(url))
        want = {"text": POINT_TEXT, "site": "example.org"} if keeps_site else {"text": POINT_TEXT}
        assert passage_of(u) == want, (label, passage_of(u))

    # A backslash before the path could point the url somewhere else once
    # reopened, so it's confusable: both the url and the site it would
    # otherwise give are left out. An "@" in the path itself is ordinary
    # and kept, url and site both.
    _, u, _, *_ = run_point(store, transcript, "point-please",
                            echo(r"https://good.example\@other.example/"))
    assert passage_of(u) == {"text": POINT_TEXT}
    _, u, _, *_ = run_point(store, transcript, "point-please",
                            echo("https://good.example/seen@other"))
    assert passage_of(u) == {"text": POINT_TEXT, "site": "good.example",
                             "url": "https://good.example/seen@other"}

    # A percent-encoded host is confusable too, the same as a backslash:
    # site is left out along with url. Every other confusable character,
    # and a port, IPv6 or upper-case scheme kept whole, are in the unit
    # tests (tests/unit/passage.cpp); this just proves the round trip.
    _, u, _, *_ = run_point(store, transcript, "point-please", echo("https://ex%61mple.com/seen"))
    assert passage_of(u) == {"text": POINT_TEXT}

    # Text that isn't exactly the call's own argument, or is but is too
    # long, or the whole shape is wrong, or the tool itself failed, or the
    # browser sent nothing: the whole passage is left out, never guessed at.
    _, u, _, *_ = run_point(store, transcript, "point-please",
                            lambda p: point_result("not what was asked", "https://example.org/seen"))
    assert passage_of(u) is None
    _, u, _, *_ = run_point(store, transcript, "point-long-please", echo())
    assert passage_of(u) is None
    for label, result in (
        ("passage-not-object", {"content": [{"type": "text", "text": POINT_TEXT}],
                                "structuredContent": {"passage": "oops"}}),
        ("text-not-string", {"content": [{"type": "text", "text": POINT_TEXT}],
                             "structuredContent": {"passage": {"text": 1}}}),
        ("no-text-field", {"content": [{"type": "text", "text": POINT_TEXT}],
                           "structuredContent": {"passage": {}}}),
        ("structuredContent-not-object", {"content": [{"type": "text", "text": POINT_TEXT}],
                                         "structuredContent": "oops"}),
    ):
        _, u, _, *_ = run_point(store, transcript, "point-please", lambda p, r=result: r)
        assert passage_of(u) is None, label
    _, u, _, *_ = run_point(store, transcript, "point-please",
                            echo("https://example.org/seen", is_error=True))
    assert u["status"] == "failed" and passage_of(u) is None
    _, u, _, *_ = run_point(store, transcript, "point-please", None)  # no structuredContent at all
    assert passage_of(u) is None

    # Only exactly pages__webpane_point: a passage from a call to another
    # tool, even sending and returning the very same text a point call
    # would, is never kept. Only the tool's own name can reject it.
    _, other_update, other_log, *_ = run_point(
        store, transcript, "other-tool-please", echo("https://example.org/other"))
    assert passage_of(other_update) is None
    assert '"passage"' not in other_log

    # A permission and a passage, each for its own tool call in the same
    # turn, never touch each other; a search denied before the point call
    # ends the turn before the model can request a point or show a passage.
    search_allow, point_allow = run_point_chain(store, transcript, "allow", chain_response)
    assert search_allow["_meta"]["skink"]["permission"] == "allowed"
    assert "passage" not in search_allow["_meta"]["skink"]
    assert point_allow["status"] == "completed"
    assert passage_of(point_allow) == {"text": POINT_TEXT, "site": "example.org",
                                       "url": "https://example.org/chain"}
    assert "permission" not in point_allow.get("_meta", {}).get("skink", {})

    search_deny, point_deny = run_point_chain(store, transcript, "deny", chain_response)
    assert search_deny["_meta"]["skink"]["permission"] == "denied"
    assert point_deny is None and passage_of(search_deny) is None

    # A step's own id stays unique across a restart, even though the
    # counter that used to make it starts over with every process.
    run_restart_ids(store, transcript)

    # A damaged tool_status line loses only what's damaged. A bad "text"
    # drops the whole passage but keeps the status.
    sid_c, *_ = run_point(store, transcript, "point-please", echo("https://example.org/seen"))
    corrupt(store / "tasks" / f"{sid_c}.jsonl", lambda p: p.__setitem__("text", 12345))
    c_updates, _ = load_replay(store, sid_c, transcript)
    c_update = next(u for u in c_updates if u.get("sessionUpdate") == "tool_call_update")
    assert c_update["status"] == "completed" and passage_of(c_update) is None

    # A bad "site", with no stored url to work it out from fresh, drops
    # only the site.
    sid_s, *_ = run_point(store, transcript, "point-please",
                          echo(f"https://example.org/seen?t={QUERY_TOKEN}"))
    corrupt(store / "tasks" / f"{sid_s}.jsonl", lambda p: p.__setitem__("site", "x" * 300))
    s_updates, _ = load_replay(store, sid_s, transcript)
    s_update = next(u for u in s_updates if u.get("sessionUpdate") == "tool_call_update")
    assert s_update["status"] == "completed" and passage_of(s_update) == {"text": POINT_TEXT}

    # A "site" that disagrees with the url stored beside it gives way to
    # the url's own host, worked out fresh rather than trusted as stored.
    sid_m, *_ = run_point(store, transcript, "point-please", echo("https://example.org/seen"))
    corrupt(store / "tasks" / f"{sid_m}.jsonl", lambda p: p.__setitem__("site", "evil.example"))
    m_updates, _ = load_replay(store, sid_m, transcript)
    m_update = next(u for u in m_updates if u.get("sessionUpdate") == "tool_call_update")
    assert passage_of(m_update) == {"text": POINT_TEXT, "site": "example.org",
                                     "url": "https://example.org/seen"}

    # Beside any other tool's call, a passage isn't one.
    sid_o, *_ = run_point(store, transcript, "point-please", echo("https://example.org/seen"))
    path = store / "tasks" / f"{sid_o}.jsonl"
    before = path.read_text(encoding="utf-8")
    after = before.replace('"title":"pages__webpane_point"', '"title":"pages__webpane_read"')
    assert after != before
    path.write_text(after, encoding="utf-8", newline="")
    o_updates, _ = load_replay(store, sid_o, transcript)
    o_update = next(u for u in o_updates if u.get("sessionUpdate") == "tool_call_update")
    assert o_update["status"] == "completed" and passage_of(o_update) is None

    # An invalid UTF-8 byte fails the whole line's own JSON parse, not a
    # check of ours, so the status it carried is lost too, not just the
    # passage.
    sid_u, *_ = run_point(store, transcript, "point-please", echo("https://example.org/seen"))
    path = store / "tasks" / f"{sid_u}.jsonl"
    raw = path.read_bytes()
    i = raw.index(POINT_TEXT.encode())
    path.write_bytes(raw[:i] + b"\xff" + raw[i + 1:])
    u_updates, _ = load_replay(store, sid_u, transcript)
    u_call = next(u for u in u_updates if u.get("sessionUpdate") == "tool_call")
    assert u_call["status"] == "pending"

    # A cancelled turn leaves no passage either: cancelling while the
    # chained search's own permission is still pending, before the point
    # call ever runs, leaves no trace of it in the log.
    server_x = pages_server()
    server_x.point_response = chain_response
    pages_x = pages_entry(server_x)
    agent_x = Agent(store, transcript)
    try:
        agent_x.request(1, "initialize", protocolVersion=1)
        assert agent_x.recv()["id"] == 1
        agent_x.request(2, "session/new", cwd=str(store), mcpServers=[pages_x])
        cancel_sid = agent_x.recv()["result"]["sessionId"]
        agent_x.request(3, "session/prompt", sessionId=cancel_sid,
                        prompt=[{"type": "text", "text": "point-chain-please"}])
        assert agent_x.recv()["params"]["update"]["sessionUpdate"] == "user_message_chunk"
        assert agent_x.recv()["params"]["task"]["status"] == "running"
        assert agent_x.recv()["params"]["update"]["sessionUpdate"] == "tool_call"
        assert agent_x.recv()["params"]["task"]["status"] == "waiting"
        assert agent_x.recv()["method"] == "session/request_permission"

        agent_x.request(5, "session/cancel", sessionId=cancel_sid)
        assert "result" in agent_x.recv()
        assert agent_x.recv()["params"]["task"]["status"] == "running"
        cancel_update = agent_x.recv()["params"]["update"]
        assert cancel_update["sessionUpdate"] == "tool_call_update"
        assert cancel_update["status"] == "failed"
        assert agent_x.recv()["params"]["task"]["status"] == "cancelled"
        assert agent_x.recv()["id"] == 3
    finally:
        agent_x.close()
        server_x.shutdown()
    cancel_log = (store / "tasks" / f"{cancel_sid}.jsonl").read_text(encoding="utf-8")
    assert '"passage"' not in cancel_log
    types = [json.loads(line)["type"] for line in cancel_log.splitlines() if line.strip()]
    assert types.count("tool_call") == 1  # the point call itself never ran

    # A turn cancelled after the point call completed keeps that call's
    # passage. The test holds both ends of the gate, so the turn can't end
    # before the cancel, wherever the cancel finds it.
    if HAS_FIFO:
        gate_y = Path(root) / "cancel-gate"
        os.mkfifo(gate_y)
        held = os.open(gate_y, os.O_RDWR)
        server_y = pages_server()
        server_y.point_response = echo("https://example.org/cancelled")
        agent_y = Agent(store, transcript, env={"SKINK_TEST_POINT_GATE": str(gate_y)})
        try:
            agent_y.request(1, "initialize", protocolVersion=1)
            assert agent_y.recv()["id"] == 1
            agent_y.request(2, "session/new", cwd=str(store), mcpServers=[pages_entry(server_y)])
            cancel2_sid = agent_y.recv()["result"]["sessionId"]
            agent_y.request(3, "session/prompt", sessionId=cancel2_sid,
                            prompt=[{"type": "text", "text": "point-please"}])
            while (point_live := agent_y.recv()["params"].get("update", {})).get(
                    "sessionUpdate") != "tool_call_update":
                pass
            assert passage_of(point_live) is not None
            agent_y.request(5, "session/cancel", sessionId=cancel2_sid)
            while agent_y.recv().get("id") != 5:
                pass
            os.write(held, b"\n")
            while agent_y.recv().get("id") != 3:
                pass
            assert agent_y.last_task["status"] == "cancelled", agent_y.last_task
        finally:
            agent_y.close()
            server_y.shutdown()
            os.close(held)
        replayed_y, _ = load_replay(store, cancel2_sid, transcript)
        replayed_update = next(u for u in replayed_y if u.get("sessionUpdate") == "tool_call_update")
        assert passage_of(replayed_update) == passage_of(point_live)

    # Removing the item and its parent, not only session/delete, takes
    # the passage's own log down with it too.
    sid_p, update_p, *_ = run_point(store, transcript, "point-please",
                                    echo("https://example.org/parent"))
    assert passage_of(update_p) is not None
    agent_i = Agent(store, transcript)
    try:
        agent_i.request(1, "initialize", protocolVersion=1)
        assert agent_i.recv()["id"] == 1
        agent_i.request(2, "skink/items", action="add", text="plan a trip")
        top = agent_i.recv()["result"]["item"]["identifier"]
        agent_i.request(3, "skink/items", action="add", text="find a train", parent=top)
        child = agent_i.recv()["result"]["item"]["identifier"]
        agent_i.request(4, "skink/items", action="update", id=child, sessionId=sid_p)
        assert "result" in agent_i.recv()
        agent_i.request(5, "skink/items", action="remove", id=top)
        assert "result" in agent_i.recv()
    finally:
        agent_i.close()
    assert not (store / "tasks" / f"{sid_p}.jsonl").exists()

    # Removing the task deletes it with the log: nothing under STORE can
    # keep the passage once the chat itself is gone.
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/delete", sessionId=sid)
        assert "result" in agent.recv()
    finally:
        agent.close()
    assert not (store / "tasks" / f"{sid}.jsonl").exists()
print("PASS (z) the passage kept beside a completed webpane_point call: equality, "
     "length, UTF-8, url and site rules, live equals replay (mid-turn and restart), "
     "no leak to another tool or a failed/denied call, and a damaged line losing "
     "only what's damaged")


# ---------------------------------------------------------------------------
# (aa) The old window asks for a highlight in a hidden turn of its own when an
# answer came from a page and nothing was pointed at. It keeps that turn's
# words off the screen, unless pointing failed and they say something new.
# Logs already saved hold those words, so replay leaves them out, and the log
# itself stays as it is.
# ---------------------------------------------------------------------------
def saved_turn(question, *steps, stop="end_turn"):
    """One turn's events. A step is the agent's text, or (tool, status)."""
    events = [{"type": "turn_start", "question": question}]
    for step in steps:
        if isinstance(step, str):
            events.append({"type": "text", "text": step})
            continue
        saved_turn.calls += 1
        key = f"tool-{saved_turn.calls}"
        events += [
            {"type": "tool_call", "toolCallId": key, "title": step[0], "kind": "other"},
            {"type": "tool_status", "toolCallId": key, "status": "pending"},
            {"type": "tool_status", "toolCallId": key, "status": step[1]},
        ]
    return events + [{"type": "turn_end", "stopReason": stop}]


saved_turn.calls = 0
READ = ("pages__webpane_read", "completed")
POINTED = ("pages__webpane_point", "completed")
MISSED = ("pages__webpane_point", "failed")
ANSWERED = saved_turn("When?", READ, "Open today.")
REOPENED = [
    ("highlighted", ANSWERED + saved_turn("", POINTED, "Open today."), "Open today."),
    ("missed, answer repeated", ANSWERED + saved_turn("", MISSED, " Open today.\n"), "Open today."),
    ("missed, says where to look", ANSWERED + saved_turn("", "Hm.", MISSED, "Look below ", "the title."),
     "Open today.Look below the title."),
    ("missed, then highlighted", ANSWERED + saved_turn("", MISSED, "Look below.", POINTED, "Done."), "Open today."),
    ("never tried", ANSWERED + saved_turn("", "Open today."), "Open today."),
    ("stopped", ANSWERED + saved_turn("", MISSED, "Look below.", stop="cancelled"), "Open today."),
    # After a cut-off answer too, which has its closing note first.
    ("cut off", saved_turn("When?", READ, "Open today.", stop="max_tokens")
     + saved_turn("", POINTED, "Open today."),
     "Open today.\n\nThis answer was cut short."),
    # Other hidden turns stream their words like any answer.
    ("read failed", saved_turn("When?", ("pages__webpane_read", "failed"), "I can't tell.")
     + saved_turn("", "Learned."), "I can't tell.Learned."),
    ("opened another page", saved_turn("When?", READ, ("pages__webpane_open", "completed"), "Open today.")
     + saved_turn("", "Learned."), "Open today.Learned."),
    ("already highlighted", saved_turn("When?", READ, POINTED, "Open today.") + saved_turn("", "Learned."),
     "Open today.Learned."),
    ("no page read", saved_turn("Hi", "Hello.") + saved_turn("", "Learned."), "Hello.Learned."),
    ("only the next turn", ANSWERED + saved_turn("", POINTED, "Open today.") + saved_turn("", "Learned."),
     "Open today.Learned."),
    ("question stopped", saved_turn("When?", READ, "Open", stop="cancelled") + saved_turn("", "Learned."), None),
    ("asked again", ANSWERED + saved_turn("", POINTED, "Open today.") + saved_turn("When?", "Open today."),
     "Open today.Open today."),
]
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "highlight-turns"
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/new", cwd=str(store), mcpServers=[])
        sid = agent.recv()["result"]["sessionId"]
    finally:
        agent.close()
    log_path = store / "tasks" / f"{sid}.jsonl"
    header = log_path.read_bytes().splitlines(keepends=True)[0]
    wrong = []
    for label, events, expected in REOPENED:
        saved = header + b"".join(
            json.dumps({**event, "seq": seq, "at": "2026-12-20T00:00:00Z"}).encode() + b"\n"
            for seq, event in enumerate(events, 1)
        )
        log_path.write_bytes(saved)
        agent = Agent(store)
        try:
            agent.request(1, "initialize", protocolVersion=1)
            assert agent.recv()["id"] == 1
            agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
            while agent.recv().get("id") != 2:
                pass
            shown = "".join(u["content"]["text"] for u in agent.updates
                            if u["sessionUpdate"] == "agent_message_chunk")
            calls = sum(u["sessionUpdate"] == "tool_call" for u in agent.updates)
        finally:
            agent.close()
        # A stopped question has its closing note between the two.
        right = shown == expected if expected is not None else (
            shown.startswith("Open\n\n") and shown.endswith("Learned."))
        if not right:
            wrong.append((label, shown, expected))
        assert calls == sum(e["type"] == "tool_call" for e in events), label
        assert log_path.read_bytes() == saved, (label, "the log must not change")
    assert not wrong, wrong

    # The passage that turn pointed at still comes back; only its words don't.
    passage = {"text": "Open today", "site": "example.org", "url": "https://example.org/hours"}
    events = ANSWERED + saved_turn("", POINTED, "Learned.")
    [*_, pointed] = [e for e in events if e["type"] == "tool_status"]
    pointed["passage"] = passage
    log_path.write_bytes(header + b"".join(
        json.dumps({**event, "seq": seq, "at": "2026-12-20T00:00:00Z"}).encode() + b"\n"
        for seq, event in enumerate(events, 1)))
    agent = Agent(store)
    try:
        agent.request(1, "initialize", protocolVersion=1)
        assert agent.recv()["id"] == 1
        agent.request(2, "session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        while agent.recv().get("id") != 2:
            pass
        kept = [u["_meta"]["skink"]["passage"] for u in agent.updates
                if "passage" in u.get("_meta", {}).get("skink", {})]
        shown = "".join(u["content"]["text"] for u in agent.updates
                        if u["sessionUpdate"] == "agent_message_chunk")
    finally:
        agent.close()
    assert kept == [passage], kept
    assert "Learned." not in shown, shown
print("PASS (aa) a reopened chat leaves out what a highlight turn kept off the screen, "
      "and keeps the passage it pointed at")
