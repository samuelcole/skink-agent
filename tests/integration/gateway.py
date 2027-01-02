"""Real ACP subprocess and isolated Chat Completions and MCP endpoints."""

import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

KEY = "test-only-bearer"
PAGE = "test-only-page-token"
TOOL = "tale_fyi_page__search_tales"
if hasattr(signal, "alarm"):
    signal.alarm(300 if "--idle" in sys.argv else 60)


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        request = json.loads(raw)
        auth = self.headers.get("Authorization")
        if self.path == "/mcp":
            assert auth == "Bearer " + PAGE
            if request["method"] == "skink/page_used":
                result = {"used": False}
            elif request["method"] == "tools/list":
                result = {
                    "tools": [
                        {
                            "name": name,
                            "description": name,
                            **(getattr(self.server, "descriptor", {}) if name == TOOL else {}),
                            "inputSchema": {"type": "object"},
                        }
                        for name in (
                            TOOL,
                            "webpane_snapshot",
                            "webpane_point",
                            "webpane_act",
                            "set_site_level",
                            "webpane_execute",
                            "webpane_open",
                            "web_search",
                        )
                    ]
                }
            else:
                self.server.calls += 1
                self.server.called = request["params"]
                text = "freesia"
                if request["params"]["name"] == "webpane_open":
                    text = json.dumps({"url": request["params"]["arguments"]["url"], "title": "A page"})
                result = {"content": [{"type": "text", "text": text}]}
                if request["params"]["arguments"].get("actions") == []:
                    result["isError"] = True
            self.send_response(200)
            self.end_headers()
            self.wfile.write(
                json.dumps(
                    {"jsonrpc": "2.0", "id": request["id"], "result": result}
                ).encode()
            )
            return
        self.server.paths.append(self.path)
        assert PAGE not in str(request) and KEY not in str(request)
        if self.path == "/independent/chat/completions":
            assert request["model"] == "another-model"
            self.server.bodies.append(raw)
        elif self.path == "/other/chat/completions":
            assert request["model"] == "other-model"
            assert "freesia" not in str(request) and "tool_call_id" not in str(request)
            assert "hello approved" in str(request)
        else:
            assert request["model"] == "test-model"
        assert request["stream"]
        prompt = request["messages"][-1]
        text = prompt["content"]
        if self.path == "/short/chat/completions":
            messages = request["messages"]
            self.server.seen.append(messages)
            if len(messages) > self.server.room:
                if self.server.bridge == "otari-stream":
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.end_headers()
                    if text == "partial":
                        self.wfile.write(b'data: {"choices":[{"delta":{"content":"Part."}}]}\n\n')
                    if text == "mixed":
                        self.wfile.write(b'data: {"choices":[{"delta":{"content":"Part."}}],'
                                         b'"error":{"code":"context_length_exceeded"}}\n\n')
                    elif text == "conflict":
                        self.wfile.write(b'data: {"status":429,"error":{"code":"context_length_exceeded"}}\n\n')
                    else:
                        self.wfile.write(b'data: {"error":{"code":"context_length_exceeded"}}\n\n')
                        if text == "late":
                            self.wfile.write(b'data: {"choices":[{"delta":{"content":"Part."}}]}\n\n')
                elif self.server.bridge == "chatgpt":
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.end_headers()
                    self.wfile.write(b'data: {"error":"ChatGPT unavailable","status":400,'
                                     b'"code":"context_length_exceeded"}\n\n')
                else:
                    self.send_response(400)
                    self.send_header("Otari-Error-Code", "context_length_exceeded")
                    self.end_headers()
                    self.wfile.write(b'{"code":"context_length_exceeded",'
                                     b'"error":{"code":"context_length_exceeded"}}')
                return
        if self.path == "/sampling/chat/completions":
            self.server.bodies.append(raw)
            if self.server.errors:
                status, body, *length = self.server.errors.pop(0)
                self.send_response(status)
                self.send_header("Content-Length", str(length[0] if length else len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
        if text == "check-history":
            assert [m["content"] for m in request["messages"][-3:]] == [
                "erase-me", "hello erase-me", "check-history"
            ]
        if auth != "Bearer " + KEY or text in (
            "unauthorized",
            "unavailable",
            "redirect",
        ):
            self.send_response({"redirect": 307, "unavailable": 503}.get(text, 401))
            self.send_header("Location", "/unexpected")
            self.end_headers()
            self.wfile.write(
                (
                    "data: "
                    + json.dumps({"choices": [{"delta": {"content": KEY}}]})
                    + "\n\n"
                ).encode()
            )
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        for name, value in getattr(self.server, "otari_headers", []):
            self.send_header(name, value)
        self.end_headers()

        def event(delta, finish=None):
            data = {"choices": [{"delta": delta, "finish_reason": finish}]}
            self.wfile.write(("data: " + json.dumps(data) + "\r\n\r\n").encode())

        if text == "cut the stream":
            event({"content": "Partial answer."})
            return
        if text == "before silence" or (prompt["role"] == "tool" and hasattr(self.server, "steps")):
            if self.server.steps:
                words, tool, args = self.server.steps.pop(0)
                call_id = getattr(self.server, "call_id", f"call{len(self.server.steps)}")
                event({"content": words})
                event({"tool_calls": [{"id": call_id, "index": 0,
                       "function": {"name": "pages__" + tool, "arguments": json.dumps(args)}}]},
                      "tool_calls")
            else:
                event({"content": ""}, "stop")
        elif text == "check answer":
            self.server.history = request["messages"]
            event({"content": "ok"}, "stop")
        elif text in ("steady", "silent"):
            event({"content": "hello "})
            if text == "silent":
                time.sleep(10)
                event({"content": "still here "})
                self.server.release.wait(140)
                return
            for _ in range(5):
                time.sleep(25)
                event({"content": "more "})
            event({"content": "finished"}, "stop")
        elif text == "echo":
            event({"content": KEY[:6]})
            event({"content": KEY[6:]}, "stop")
        elif text == "oversize":
            try:
                for _ in range(129):
                    self.wfile.write(b":" + b"x" * 65536 + b"\n")
                event({"content": "unexpected"}, "stop")
            except OSError:
                return
        elif text == "look":
            event(
                {"tool_calls": [{"id": "call1", "index": 0, "function": {"name": "pages__webpane_snapshot", "arguments": "{}"}}]},
                "tool_calls",
            )
        elif text == "search":
            self.server.site_offered = any(t["function"]["name"] == "pages__" + TOOL for t in request["tools"])
            own = {"pages__" + TOOL} if self.server.new_ui else set()
            assert {t["function"]["name"] for t in request["tools"]} == own | {
                "pages__webpane_snapshot",
                "pages__webpane_point",
                "pages__webpane_act",
                "pages__set_site_level",
                "pages__webpane_open",
                "pages__web_search",
            }
            # The UI's search is offered. In the new UI's mode comes the rule
            # for online models, never the local model's.
            rules = request["messages"][0]["content"]
            assert "Look up facts" not in rules
            assert ("don't answer them from memory" in rules) == self.server.new_ui, rules[-300:]
            event(
                {
                    "tool_calls": [
                        {
                            "id": "call1",
                            "index": 0,
                            "function": {"name": "pages__" + TOOL, "arguments": "{"},
                        }
                    ]
                }
            )
            event(
                {"tool_calls": [{"index": 0, "function": {"arguments": "}"}}]},
                "tool_calls",
            )
        else:
            if prompt["role"] == "tool":
                assert prompt["tool_call_id"] in ("call1", "open-address")
                text = "approved" if "freesia" in text else "denied"
            event({"content": "hello "})
            if text == "wait":
                self.server.release.wait(8)
                return
            event({"content": text}, "stop")
        self.wfile.write(b"data: [DONE]\r\n\r\n")


def write(p, msg):
    print(json.dumps(msg), file=p.stdin, flush=True)


def rpc(p, method, params, allow=False, cancel=False):
    write(p, {"jsonrpc": "2.0", "id": 1, "method": method, "params": params})
    chunks = []
    for line in p.stdout:
        assert KEY not in line and PAGE not in line
        msg = json.loads(line)
        if msg.get("id") == 1:
            return msg, "".join(chunks)
        if msg.get("method") == "session/request_permission":
            write(
                p,
                {
                    "jsonrpc": "2.0",
                    "id": msg["id"],
                    "result": {
                        "outcome": {
                            "outcome": "selected",
                            "optionId": "allow" if allow else "deny",
                        }
                    },
                },
            )
        elif msg.get("method") == "session/update":
            update = msg["params"]["update"]
            if update["sessionUpdate"] == "agent_message_chunk":
                chunks.append(update["content"]["text"])
                if cancel:
                    write(
                        p,
                        {
                            "jsonrpc": "2.0",
                            "method": "session/cancel",
                            "params": {"sessionId": params["sessionId"]},
                        },
                    )
    raise AssertionError("disconnected")


@contextmanager
def agent(api, store, key=KEY, mode="gecko", account=None, binary=None):
    with subprocess.Popen(
        [binary or sys.argv[1], mode, "--gateway", store],
        stdin=-1,
        stdout=-1,
        stderr=-1,
        text=True,
    ) as p:
        try:
            gateway = {"api": api, "model": "test-model", "key": key}
            if account is not None:
                gateway["account"] = account
            write(p, gateway)
            if mode == "gecko":
                assert p.stdout.readline() == "skink-agent 0.2.0\n"
            yield p
        finally:
            p.stdin.close()
            p.wait(timeout=6)
            assert KEY not in p.stderr.read()


def settings(root, **params):
    process = subprocess.run(
        [sys.argv[1], "acp", "--setup", str(root)],
        input=json.dumps({"jsonrpc": "2.0", "id": 1, "method": "skink/permissions",
                          "params": params}) + "\n",
        capture_output=True, text=True, check=True, timeout=5,
    )
    return json.loads(process.stdout)


def shared_permissions(server, directory):
    origin = "https://tale.fyi"
    root = Path(directory) / "first"
    annotation = {"destructiveHint": False}
    revision = json.dumps([TOOL, {"type": "object"}, annotation])
    assert settings(root, revision=0, access=[origin],
                    tools={origin: {"page:search_tales": revision}})["result"]["revision"] == 1
    moved = root.rename(Path(directory) / "moved")
    assert "error" in settings(moved, revision=0, access=[])
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    identity = {"origin": origin, "tool": "search_tales", "documentBound": True}
    descriptor = {"_meta": {"skink": identity}, "annotations": annotation}
    for api in ["/v1", "/api/v1"]:
        with agent(base + api, str(moved), mode="acp") as client:
            sid = rpc(client, "session/new", {"cwd": str(moved), "mcpServers": [pages]})[0]["result"]["sessionId"]

            def run(info, expected, allow=False):
                server.descriptor = info
                server.site_offered = None
                before = server.calls
                rpc(client, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "search"}]}, allow=allow)
                assert server.site_offered is False, info
                assert server.calls == before + expected, info

            # Even a matching saved grant can't offer a page tool here.
            # The local model exercises the grant itself in lookup.py.
            run(descriptor, 0)
            run(descriptor, 0, allow=True)
            run({}, 0)
            run({**descriptor, "_meta": {"skink": {"documentBound": True}}}, 0)
            run({**descriptor, "description": "different"}, 0)
            run({**descriptor, "annotations": {"destructiveHint": True}}, 0)
            run({**descriptor, "_meta": {"skink": {**identity, "origin": "https://other.example"}}}, 0)
            if api == "/api/v1":
                assert settings(moved)["result"]["tools"][origin]["page:search_tales"] == revision
                assert "result" in settings(moved, revision=1, access=[])
                run(descriptor, 0)
                assert "result" in settings(moved, revision=2, access=[origin])
                assert settings(moved)["result"]["tools"] == {}
                run(descriptor, 0)
                assert "result" in settings(moved, revision=3, acting={"ceiling": 1})
                run(descriptor, 0, allow=True)
                run({**descriptor, "annotations": {"destructiveHint": True}}, 0, allow=True)
                run({"_meta": descriptor["_meta"]}, 0, allow=True)


def opens_an_address(server, store):
    """An online model isn't asked, or told, when the person only wants a page opened."""
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    with agent(base + "/v1", store) as p:
        sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0]["result"]["sessionId"]
        ask = lambda text: rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": text}]})[1]
        before = server.calls
        assert ask("open example.org/a") == "Opened example.org."
        assert server.calls == before + 1 and server.paths == [], server.paths
        def load():
            return rpc(p, "session/load", {"sessionId": sid, "cwd": store,
                                          "mcpServers": [pages]})[0]["result"]

        loaded = load()
        assert "skinkLastAnswerProvider" not in loaded["_meta"], loaded
        log = Path(store) / "tasks" / (sid + ".jsonl")
        lines = log.read_text(encoding="utf-8").splitlines(keepends=True)
        log.write_text("".join(line for line in lines if json.loads(line).get("type") != "tool_call"),
                       encoding="utf-8")
        assert "skinkLastAnswerProvider" not in load()["_meta"]
        assert ask("open example.org/a and tell me more").startswith("hello ")
        assert server.calls == before + 2 and len(server.paths) == 1, server.paths
        assert ask("world") == "hello world"
        assert rpc(p, "session/delete", {"sessionId": sid})[0]["result"] is not None
    # A crash after the save loses the log's last line, and with it the mark that
    # no AI was asked. The task is still finished. Who had its words is unknown.
    ai = {"connection": "Otari", "model": "test-model", "servingProvider": "safe", "zeroRetention": "yes"}
    target = {"connection": "ChatGPT", "model": "fixture", "servingProvider": "OpenAI",
              "zeroRetention": "no", "account": "second-account"}
    crossing = lambda p: rpc(p, "_skink/chat_provenance", {
        "sessionId": sid, "account": "first-account", "target": target})[0]["result"]["retentionCrossing"]
    with agent(base + "/v1", store, account="first-account") as p:
        sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0]["result"]["sessionId"]
        assert rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "open example.org/a"}],
                                         "_meta": {"skinkAI": ai}})[1] == "Opened example.org."
        assert crossing(p) == "none"
    log = Path(store) / "tasks" / (sid + ".jsonl")
    *kept, last = log.read_text(encoding="utf-8").splitlines(keepends=True)
    assert json.loads(last).get("noAISend") is True, last
    log.write_text("".join(kept), encoding="utf-8")
    with agent(base + "/v1", store, account="first-account") as p:
        assert "result" in rpc(p, "session/load", {"sessionId": sid, "cwd": store, "mcpServers": [pages]})[0]
        closed = json.loads(log.read_text(encoding="utf-8").splitlines()[-1])
        assert (closed["type"], closed["stopReason"]) == ("turn_end", "end_turn"), closed
        assert crossing(p) == "unknown"
    server.paths.clear()


def repeated_site_call(server, store):
    # On a shortened completion the same action can come back with only
    # a different model-side observation. It must not run again.
    server.room, server.seen, server.bridge = 4, [], None
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    with agent(base + "/short", store) as p:
        sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0]["result"]["sessionId"]
        def ask(text):
            server.seen.clear()
            return rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": text}]}, allow=True)[0]
        assert "result" in ask("first")
        server.call_id = "same"
        server.steps = [("", TOOL, {}), ("", TOOL, {"skinkExpectedEffect": "mediaStart"})]
        before = server.calls
        repeated = ask("before silence")
        assert len(server.seen) == 3 and not server.steps, (len(server.seen), server.steps, repeated)
        assert "error" in repeated and server.calls == before + 1, (repeated, server.calls - before)

        # Some gateways number calls afresh on each reply. Different site
        # arguments still identify a distinct step after history shortening.
        sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0]["result"]["sessionId"]
        server.room = 6
        assert "result" in ask("first") and "result" in ask("second")
        server.steps = [("", TOOL, {"query": "one"}), ("", TOOL, {"query": "two"})]
        before = server.calls
        distinct = ask("before silence")
        assert not server.steps and any(len(m) > server.room for m in server.seen)
        assert server.calls == before + 2, (distinct, server.calls - before)
        del server.steps, server.call_id, server.room


def long_task(server, store):
    server.room = 4  # system, previous question and answer, newest question
    server.seen = []
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    with agent(base + "/short", store, mode="acp") as p:
        sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0]["result"]["sessionId"]

        def ask(text):
            server.seen.clear()
            return rpc(p, "session/prompt", {
                "sessionId": sid, "prompt": [{"type": "text", "text": text}],
            }, allow=True)

        for text in ("first", "second", "third", "fourth", "fifth"):
            server.bridge = {"fourth": "otari-stream", "fifth": "chatgpt"}.get(text)
            reply, chunks = ask(text)
            assert chunks == "hello " + text, (text, reply, chunks)
        full, short = server.seen[0], server.seen[-1]
        assert full[0]["role"] == "system" and full[0]["content"]
        assert short[0]["content"].startswith(full[0]["content"])
        assert "Earlier messages in this task are missing" in short[0]["content"]
        assert "Earlier messages in this task are missing" not in full[0]["content"]
        assert short[1:] == full[-(len(short)-1):] and short[1]["role"] == "user"
        assert [m["content"] for m in full if m["role"] == "user"] == [
            "first", "second", "third", "fourth", "fifth"]
        # The click fits; its result takes the next generation over the
        # limit. Only the generation may repeat, never the click.
        server.room = len(full) + 2
        click = ("The next page lists freesias.", "webpane_act", {"actions": [
            {"ref": "e1", "do": "click", "why": "Next", "effect": "none"}]})
        server.steps = [click]
        before = server.calls
        reply, chunks = ask("before silence")
        assert "result" in reply and server.calls == before + 1, reply
        assert len(server.seen) == 3
        assert server.seen[1][-3:] == server.seen[2][-3:]
        user, call, result = server.seen[2][-3:]
        assert user["content"] == "before silence"
        assert call["tool_calls"][0]["id"] == result["tool_call_id"]
        # An empty answer on a new turn must not claim the previous action.
        server.room = 2
        empty, _ = ask("before silence")
        assert "error" in empty, empty
        # Even if the shorter completion echoes the call, it must not run.
        server.call_id = "same"
        server.room = len(server.seen[0]) + 2
        reordered = {"actions": [{"do": "click", "ref": "e1", "effect": "none", "why": "Next"}]}
        server.steps = [click, (*click[:2], reordered)]
        before = server.calls
        repeated, _ = ask("before silence")
        assert len(server.seen) == 3 and not server.steps
        assert "error" in repeated and server.calls == before + 1, repeated
        del server.steps, server.call_id
        server.room = 0
        reply, chunks = ask("alone")
        assert not chunks and reply["error"]["data"]["reason"] == "context_too_long"
        assert [m["role"] for m in server.seen[-1]] == ["system", "user"]
        assert server.seen[-1][-1]["content"] == "alone"
        server.bridge = "otari-stream"
        reply, chunks = ask("partial")
        assert len(server.seen) == 1, "replayed after streaming text"
        assert "error" in reply and chunks == "Part.", (reply, chunks)
        conflict, _ = ask("conflict")
        assert len(server.seen) == 1 and conflict["error"]["data"]["reason"] == "turn_failed"
        for text in ("mixed", "late"):
            mixed, _ = ask(text)
            assert len(server.seen) == 1 and mixed["error"]["data"]["reason"] == "turn_failed", text


def temperature(server, store):
    reason = "This model doesn't support the temperature field. Remove temperature and try again."
    message = "No model accepted the request (2 attempts): " + reason
    rejected = json.dumps({"error": {"code": "all_candidates_rejected", "message": message}}).encode()
    with agent(f"http://127.0.0.1:{server.server_port}/sampling", store) as p:
        sid = rpc(p, "session/new", {"cwd": store, "mcpServers": []})[0]["result"]["sessionId"]

        def ask(*errors):
            server.bodies = []
            server.errors = list(errors)
            return rpc(p, "session/prompt", {
                "sessionId": sid, "prompt": [{"type": "text", "text": "sample"}],
            })

        for failure in [
            (400, rejected.replace(b"all_candidates_rejected", b"other")),
            (400, rejected.replace(b"temperature field", b"tools field")),
            (400, rejected[:-1]),
            (400, rejected + b"\x00garbage"),
            (400, rejected, len(rejected) + 1),  # valid JSON but interrupted transfer
            (400, rejected + b" " * 4096),
            (503, rejected),
        ]:
            reply, chunks = ask(failure)
            assert "error" in reply and not chunks and len(server.bodies) == 1
            assert json.loads(server.bodies[0])["temperature"] == 0

        refusal = (400, rejected)
        # Only retry the temperature refusal. The second status ends the turn.
        for status, reason in [(401, "key_refused"), (429, "limit_reached")]:
            reply, chunks = ask(refusal, (status, b"{}"))
            assert not chunks and len(server.bodies) == 2, (status, len(server.bodies))
            first, retry = server.bodies
            assert json.loads(first)["temperature"] == 0
            assert "temperature" not in json.loads(retry)
            assert reply["error"]["data"] == {"reason": reason}, (status, reply)
        reply, chunks = ask(refusal, refusal)
        assert "error" in reply and not chunks and len(server.bodies) == 2, len(server.bodies)
        assert ask(refusal)[1] == "hello sample"
        first, retry = server.bodies
        assert b',"temperature":0' in first
        assert retry == first.replace(b',"temperature":0', b'', 1)
        assert ask()[1] == "hello sample"
        assert len(server.bodies) == 1 and "temperature" not in json.loads(server.bodies[0])

        route = {"api": f"http://127.0.0.1:{server.server_port}/independent",
                 "model": "another-model", "key": KEY}
        server.bodies.clear()
        assert rpc(p, "_skink/prompt", {
            "sessionId": sid, "prompt": [{"type": "text", "text": "next"}], "route": route,
        })[1] == "hello next"
        assert len(server.bodies) == 1 and json.loads(server.bodies[0])["temperature"] == 0


def empty_followup(server, store):
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    params = {"cwd": store, "mcpServers": [pages]}
    point = {"text": "freesia"}
    press = {"actions": [{"ref": "e1", "do": "click", "why": "Next", "effect": "none"}]}
    answer = ("The flower is a freesia.", "webpane_point", point)
    unavailable = [("Submitted.", "webpane_act", press)]
    for steps, finished in [
        ([], False),
        ([("Opening the page.", "webpane_open", {"url": "https://example.org/"})], False),
        ([("I'll check.", "webpane_point", point)], False),
        ([answer, ("I'll look again.", "webpane_open", {"url": "https://example.org/"})], False),
        ([("I'll click Next to check.", "webpane_act", press)], False),
        ([("Submitted.", "webpane_act", {"actions": []})], False),
        (unavailable, False),
        ([answer], True),
        ([("The next page lists freesias.", "webpane_act", press)], True),
        ([answer, ("It is yellow.", "webpane_point", point), ("", "webpane_point", point)], True),
    ]:
        server.steps = steps.copy()
        # An unlisted call returns a tool result without reaching the page.
        servers = dict(params, mcpServers=[]) if steps is unavailable else params
        words = "\n\n".join(text for text, _, _ in steps if text)

        def ask(text):
            return rpc(p, "session/prompt", {"sessionId": sid,
                       "prompt": [{"type": "text", "text": text}]}, allow=True)

        with agent(base + "/v1", store, mode="acp") as p:
            sid = rpc(p, "session/new", servers)[0]["result"]["sessionId"]
            before = server.calls
            result, shown = ask("before silence")
            assert server.calls == before + (0 if steps is unavailable else len(steps)), steps
            assert shown == words, (steps, shown)
            if finished:
                assert result.get("result", {}).get("stopReason") == "end_turn", (steps, result)
            else:
                assert result["error"]["data"]["reason"] == "turn_failed", result
            expected = words if finished else "Something went wrong, so this didn't finish. Try again."
            assert ask("check answer")[1] == "ok"
            saved = server.history[-2]["content"]
            if finished:
                assert [m["content"] for m in server.history if m["role"] == "assistant"
                        and m["content"]] == [words], server.history[-2]
            else:
                # A press may also leave a note for the AI about what was tried.
                assert saved.startswith(expected), saved
        with agent(base + "/v1", store, mode="acp") as p:
            replay = words if finished else "\n\n".join(filter(None, (words, expected)))
            assert rpc(p, "session/load", dict(servers, sessionId=sid))[1] == replay + "ok"
            assert ask("check answer")[1] == "ok"
            assert server.history[-4]["role"] == "assistant"
            assert server.history[-4]["content"] == saved, server.history[-4]
    del server.steps


# Run gateway.py <agent> --idle separately: use the real production clocks.
def idle(server, store):
    with agent(f"http://127.0.0.1:{server.server_port}/v1", store) as p:
        for text in ("steady", "silent", "wait"):
            sid = rpc(p, "session/new", {"cwd": store, "mcpServers": []})[0]["result"]["sessionId"]
            start = time.monotonic()
            reply, chunks = rpc(p, "session/prompt", {
                "sessionId": sid, "prompt": [{"type": "text", "text": text}],
            }, cancel=text == "wait")
            elapsed = time.monotonic() - start
            print(text, round(elapsed, 1), reply, chunks, flush=True)
            if text == "steady":
                assert reply["result"]["stopReason"] == "end_turn"
                assert chunks.endswith("finished") and elapsed >= 125
            elif text == "silent":
                server.release.set()
                # The last chunk arrived ten seconds after the first.
                assert "error" in reply and 129 <= elapsed < 145
                server.release.clear()
            else:
                server.release.set()
                assert reply["result"]["stopReason"] == "cancelled" and elapsed < 5


def chat_provenance(server, store):
    api = f"http://127.0.0.1:{server.server_port}/v1"
    method = "_skink/chat_provenance"

    def kind(p, expected, account="first-account"):
        before = len(server.paths)
        reply, chunks = rpc(p, method, {"sessionId": sid, "account": account})
        assert reply.get("result") == {"priorUse": expected}, reply
        assert not chunks and len(server.paths) == before

    def prompt(p, words):
        return rpc(p, "session/prompt", {"sessionId": sid,
                                          "prompt": [{"type": "text", "text": words}]})

    with agent(api, store, account="first-account") as p:
        sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        kind(p, "unknown")  # creating a chat with an online default sends nothing
        assert prompt(p, "world")[1] == "hello world"
        kind(p, "online")
        kind(p, "unknown", "different-account")
    with agent(api, store, account="first-account") as p:
        assert "result" in rpc(p, "session/load", {"sessionId": sid, "cwd": store})[0]
        kind(p, "online")
        assert "error" in prompt(p, "unauthorized")[0]
        kind(p, "unknown")  # do not inherit an older online answer
        assert prompt(p, "world")[1] == "hello world"
        kind(p, "online")

    log = next(Path(store).rglob(f"{sid}.jsonl"))
    original = log.read_text()
    rows = original.splitlines()
    latest = max(i for i, row in enumerate(rows) if json.loads(row).get("type") == "turn_start")
    memory_id = "00000000-0000-4000-8000-000000000001"
    at = "2026-01-01T00:00:00Z"
    for damage, expected in (("bad line", "unknown"), ("sent without answer", "unknown"),
                             ("fixed reply with note", "unknown"), ("local", "local"),
                             ("memory done", "online"), ("missing send record", "unknown")):
        changed = rows[:]
        start = json.loads(changed[latest])
        if damage == "bad line":
            changed += ["{\"type\":\"turn_st"]
        elif damage == "sent without answer":
            changed = changed[:latest + 1] + [json.dumps({"type": "sent", "provider": start["provider"],
                                                         "seq": start["seq"] + 1})]
        elif damage == "memory done":
            changed += [json.dumps({"type": "memory_done", "id": memory_id, "at": at})]
        elif damage == "missing send record":
            start["memory"] = {"id": memory_id, "at": at}
            changed[latest] = json.dumps(start)
            kept = [json.loads(row) for row in changed[latest:] if json.loads(row)["type"] != "sent"]
            changed[latest:] = [json.dumps(dict(event, seq=start["seq"] + i)) for i, event in enumerate(kept)]
        else:
            for i in range(latest, len(changed)):
                event = json.loads(changed[i])
                if damage == "fixed reply with note" and event["type"] == "text":
                    event["text"] = "Stopped.\n\nThe page is still open."
                if damage == "local" and "provider" in event:
                    event["provider"] = "native"
                changed[i] = json.dumps(event)
        log.write_text("\n".join(changed) + "\n")
        with agent(api, store) as p:
            assert "result" in rpc(p, "session/load", {"sessionId": sid, "cwd": store})[0]
            kind(p, expected)
    log.write_text(original)
    with agent(api, store, mode="acp") as p:
        assert "error" in rpc(p, method, {"sessionId": sid, "account": "first-account"})[0]

    quick = {"connection": "Otari", "model": "test-model", "servingProvider": "safe", "zeroRetention": "yes"}
    target = {"connection": "ChatGPT", "model": "fixture", "servingProvider": "OpenAI",
              "zeroRetention": "no", "account": "second-account"}
    with agent(api, store, account="first-account") as p:
        sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        def say(words, ai):
            return rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": words}],
                                              "_meta": {"skinkAI": ai}})
        def crossing(destination=target):
            return rpc(p, method, {"sessionId": sid, "account": "first-account", "target": destination})[0]["result"]
        assert say("world", quick)[1] == "hello world"
        log = next(Path(store).rglob(f"{sid}.jsonl"))
        rows = [json.loads(row) for row in log.read_text().splitlines()]
        sent = [row for row in rows if row["type"] == "sent"]
        assert len(sent) == 1 and sent[0].get("ai") == quick, sent
        assert [r["type"] for r in rows].index("sent") < [r["type"] for r in rows].index("text")
        assert crossing() == {"priorUse": "online", "retentionCrossing": "fromZero"}
        assert crossing(dict(quick, account="first-account"))["retentionCrossing"] == "none"
        assert "error" in say("unauthorized", quick)[0]
        assert crossing() == {"priorUse": "unknown", "retentionCrossing": "fromZero"}
        assert say("world", dict(quick, zeroRetention="bogus"))[1] == "hello world"
        sent = [json.loads(row) for row in log.read_text().splitlines() if json.loads(row)["type"] == "sent"]
        assert "ai" not in sent[-1], sent[-1]
        sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        assert "error" in say("unauthorized", quick)[0]
        assert crossing()["retentionCrossing"] == "possiblyFromZero"
        assert say("world", dict(quick, zeroRetention="no"))[1] == "hello world"
        assert crossing()["retentionCrossing"] == "none"
        assert say("world", quick)[1] == "hello world"
        assert crossing()["retentionCrossing"] == "fromZero"
        assert say("world", quick)[1] == "hello world"
        log = next(Path(store).rglob(f"{sid}.jsonl"))
        rows = log.read_text().splitlines()
        last_sent = max(i for i, row in enumerate(rows) if json.loads(row)["type"] == "sent")
        without_sent = rows[:last_sent] + rows[last_sent + 1:]
        log.write_text("\n".join(without_sent) + "\n")
        assert crossing()["retentionCrossing"] == "unknown"  # a failed append leaves a sequence gap
        # A crash following the failed write means no later sequence was
        # allocated; a restart can close that turn without a gap in the log.
        renumbered = [json.loads(without_sent[0])] + [dict(json.loads(row), seq=i)
                                                      for i, row in enumerate(without_sent[1:], 1)]
        log.write_text("\n".join(map(json.dumps, renumbered)) + "\n")
        assert crossing() == {"priorUse": "unknown", "retentionCrossing": "unknown"}

        sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        assert prompt(p, "world")[1] == "hello world"
        assert crossing(dict(target, account="first-account"))["retentionCrossing"] == "none"
        assert crossing()["retentionCrossing"] == "unknown"

        sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        unmarked = dict(quick, zeroRetention="unknown")
        continuation = dict(unmarked, account="first-account")
        assert say("world", quick)[1] == "hello world"
        assert crossing(continuation)["retentionCrossing"] == "fromZero"
        assert say("world", unmarked)[1] == "hello world"
        assert crossing(continuation)["retentionCrossing"] == "none"
        assert crossing()["retentionCrossing"] == "fromZero"

        # Mark the last answered turn as having used a page tool. Keep the
        # real send/disclosure/answer rows and renumber the added tool row.
        log = next(Path(store).rglob(f"{sid}.jsonl"))
        head, *tail = [json.loads(row) for row in log.read_text().splitlines()]
        last_answer = max(i for i, row in enumerate(tail) if row["type"] == "text")
        tail.insert(last_answer, {"type": "tool", "toolCallId": "page-read"})
        def write_tail(events):
            log.write_text(json.dumps(head) + "\n" + "\n".join(
                json.dumps(dict(event, seq=i)) for i, event in enumerate(events, 1)) + "\n")
        write_tail(tail)
        assert crossing(continuation)["retentionCrossing"] == "none", "the same unknown AI already answered with a tool"
        assert crossing(dict(continuation, model="another-model"))["retentionCrossing"] == "fromZero"
        assert crossing(dict(continuation, account="different-account"))["retentionCrossing"] == "fromZero"
        assert crossing()["retentionCrossing"] == "fromZero"
        last_sent = max(i for i, row in enumerate(tail) if row["type"] == "sent")
        write_tail(tail[:last_sent] + tail[last_sent + 1:])
        assert crossing(continuation)["retentionCrossing"] == "unknown"

    with agent(api, store, mode="acp", account="first-account") as p:
        sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        assert rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "world"}],
                                          "_meta": {"skinkAI": quick}})[1] == "hello world"
        log = next(Path(store).rglob(f"{sid}.jsonl"))
        assert not any("ai" in json.loads(row) for row in log.read_text().splitlines())

    # An official-route stand-in must leave response facts in the local task,
    # not only the model selection facts that were known before it answered.
    # The identical response from a custom server must not attest anything.
    provider_header, paid_header = "Otari-Provider", "Otari-Deployment-Paid"
    paid = [(provider_header, "fireworks"), (paid_header, "true"),
            ("Otari-Attempt-Count", "1"), ("Otari-Fallback", "false")]
    previous = os.environ.pop("SKINK_TEST_OTARI", None)
    try:
        for case, headers, hosted, proven in (
            ("custom", paid, None, False),
            ("listed", paid, "yes", True),
            ("own key", [(paid_header, "false"), paid[0], *paid[2:]], "no", False),
            ("missing", [], "unknown", False),
            ("contradictory", [*paid, (paid_header, "false")], "unknown", False),
            ("unlisted", [(provider_header, "unknown-hosted"), *paid[1:]], "yes", False),
            ("routed retry", [*paid[:2], ("Otari-Attempt-Count", "2"), ("Otari-Fallback", "true")], "yes", False),
        ):
            if case != "custom":
                os.environ["SKINK_TEST_OTARI"] = api.removesuffix("/v1")
            server.otari_headers = headers
            with agent(api, store, account="first-account") as p:
                sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
                assert rpc(p, "session/prompt", {"sessionId": sid,
                           "prompt": [{"type": "text", "text": "world"}],
                           "_meta": {"skinkAI": quick}})[1] == "hello world"
                crossing = rpc(p, method, {"sessionId": sid, "account": "first-account", "target": target})[0]["result"]
                assert crossing["retentionCrossing"] == "fromZero", (case, crossing)
                assert (crossing.get("priorOtariNoTraining") is True) == proven, (case, crossing)
            log = next(Path(store).rglob(f"{sid}.jsonl"))
            results = [row for line in log.read_text().splitlines()
                       if (row := json.loads(line))["type"] == "otari_result"]
            assert [result["hosted"] for result in results] == ([] if hosted is None else [hosted]), (case, results)
            if not proven:
                continue
            assert results[0]["provider"] == "fireworks", results
            if old := os.environ.get("SKINK_TEST_R6_AGENT"):
                original_replay = log.read_text()
                head, *tail = original_replay.splitlines()
                opening = [{"type": "turn_start", "question": "Open a page", "expectSent": True},
                           {"type": "text", "text": "Opened a page."},
                           {"type": "turn_end", "stopReason": "end_turn", "noAISend": True}]
                events = opening + [json.loads(row) for row in tail]
                log.write_text(head + "\n" + "\n".join(json.dumps(dict(event, seq=i))
                               for i, event in enumerate(events, 1)) + "\n")
                print(f"Replay with noAISend using {Path(old).resolve()}", flush=True)
                with agent(api, store, account="first-account", binary=old) as p:
                    reply, chunks = rpc(p, "session/load", {"sessionId": sid, "cwd": store})
                    assert "result" in reply and "hello world" in chunks and "Opened a page." in chunks, (reply, chunks)
                log.write_text(original_replay)
            with agent(api, store, account="first-account") as p:
                assert "result" in rpc(p, "session/load", {"sessionId": sid, "cwd": store})[0]
                def hosted_crossing():
                    return rpc(p, method, {"sessionId": sid, "account": "first-account", "target": target})[0]["result"]
                assert hosted_crossing().get("priorOtariNoTraining") is True
                original = log.read_text()
                head, *tail = original.splitlines()
                prior = [{"type": "turn_start", "question": "An older queued turn"},
                         {"type": "text", "text": "An older answer"},
                         {"type": "turn_end", "stopReason": "end_turn"}]
                events = prior + [json.loads(row) for row in tail]
                log.write_text(head + "\n" + "\n".join(json.dumps(dict(event, seq=i))
                               for i, event in enumerate(events, 1)) + "\n")
                assert hosted_crossing() == {"priorUse": "online", "retentionCrossing": "fromZero"}
                log.write_text(original)
                server.otari_headers = [(provider_header, "deepinfra"), *paid[1:]]
                def say_again(words):
                    return rpc(p, "session/prompt", {"sessionId": sid,
                               "prompt": [{"type": "text", "text": words}], "_meta": {"skinkAI": quick}})
                assert say_again("two hosted providers")[1] == "hello two hosted providers"
                assert hosted_crossing().get("priorOtariNoTraining") is True
                server.otari_headers = [(paid_header, "false"), paid[0], *paid[2:]]
                assert say_again("mixed keys")[1] == "hello mixed keys"
                assert "priorOtariNoTraining" not in hosted_crossing()
                sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
                server.otari_headers = paid
                assert say_again("before the cut")[1] == "hello before the cut"
                assert hosted_crossing().get("priorOtariNoTraining") is True
                say_again("cut the stream")
                assert "priorOtariNoTraining" not in hosted_crossing()
                assert say_again("after an interrupted send")[1] == "hello after an interrupted send"
                assert "priorOtariNoTraining" not in hosted_crossing()
                rows = [json.loads(line) for line in next(Path(store).rglob(f"{sid}.jsonl")).read_text().splitlines()]
                attempts = {row["id"] for row in rows if row["type"] == "otari_attempt"}
                answered = {row["id"] for row in rows if row["type"] == "otari_result"}
                assert len(attempts - answered) == 1, (attempts, answered)
    finally:
        del server.otari_headers
        os.environ.pop("SKINK_TEST_OTARI", None)
        if previous is not None:
            os.environ["SKINK_TEST_OTARI"] = previous

    if old := os.environ.get("SKINK_TEST_R6_AGENT"):
        with agent(api, store, account="first-account") as p:
            sid = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
            assert rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "world"}],
                                              "_meta": {"skinkAI": quick}})[1] == "hello world"
        with agent(api, store, account="first-account", binary=old) as p:
            reply, chunks = rpc(p, "session/load", {"sessionId": sid, "cwd": store})
            assert "result" in reply and "hello world" in chunks, (reply, chunks)


def exercise(server, store):
    base = f"http://127.0.0.1:{server.server_port}"
    mcp = {
        "name": "pages",
        "url": base + "/mcp",
        "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}],
    }
    sessions = []
    for path in ["/api/v1", "/v1"]:
        with agent(base + path, store) as p:
            assert rpc(p, "session/list", {})[0]["result"]["sessions"] == []
            sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [mcp]})[0][
                "result"
            ]["sessionId"]
            sessions.append(sid)

            def prompt(text, sid=sid, p=p, **kw):
                return rpc(
                    p,
                    "session/prompt",
                    {"sessionId": sid, "prompt": [{"type": "text", "text": text}]},
                    **kw,
                )

            server.release.clear()
            assert prompt("wait", cancel=True)[0]["result"]["stopReason"] == "cancelled"
            server.release.set()
            for failure in [
                "unauthorized",
                "unavailable",
                "redirect",
                "echo",
                "oversize",
            ]:
                response, chunks = prompt(failure)
                assert "error" in response and not chunks
            assert prompt("world")[1] == "hello world"
            before = server.calls
            requests = len(server.paths)
            reply, chunks = prompt("search")
            assert reply["result"]["stopReason"] == "end_turn" and chunks == "Stopped.", chunks
            assert len(server.paths) == requests + 1, "asked again after denial"
            assert server.calls == before
            # An automatic highlight is not consent to retry a denied tool.
            reply, chunks = rpc(p, "session/prompt", {
                "sessionId": sid,
                "prompt": [{"type": "text", "text": "search", "annotations": {"audience": ["assistant"]}}],
            }, allow=True)
            assert reply["result"]["stopReason"] == "end_turn" and not chunks
            assert server.calls == before
            assert prompt("search", allow=True)[1] == "hello approved"
            assert "_meta" not in server.called, server.called
            # An online AI is given the whole of a long page, not a list of parts.
            prompt("look", allow=True)
            assert server.called == {"name": "webpane_snapshot", "arguments": {}, "_meta": {"skink": {"online": True}}}, server.called
            assert server.calls == before + 2
            route = {"api": base + "/other", "model": "other-model", "key": KEY}
            turn = {"sessionId": sid, "prompt": [{"type": "text", "text": "next"}],
                    "route": route}
            assert "error" in rpc(p, "_skink/prompt", dict(turn, route={**route, "api": "file:///tmp"}))[0]
            assert rpc(p, "_skink/prompt", turn)[1] == "hello next"
            assert server.paths.pop() == "/other/chat/completions"
            assert rpc(p, "session/prompt", turn)[1] == "hello next"
            assert server.paths[-1] == path + "/chat/completions"
        assert set(server.paths) == {path + "/chat/completions"}
        server.paths.clear()
    assert sessions[0] != sessions[1]
    with agent(base + "/api/v1", store) as p:
        assert [
            s["sessionId"] for s in rpc(p, "session/list", {})[0]["result"]["sessions"]
        ] == sessions[:1]
    files = list(Path(store).rglob("chats.json"))
    assert len(files) == 2
    note = "Something went wrong, so this didn't finish. Try again."
    for file in files:
        text = file.read_text()
        # A failed turn is recorded now, but never with a credential or any
        # content the provider actually sent: only the fixed note.
        assert all(s not in text for s in (KEY, PAGE, KEY[:6], KEY[6:], "unexpected"))
        (entry,) = json.loads(text).values()
        turns = entry["turns"]
        for failure in ["unauthorized", "unavailable", "redirect", "echo", "oversize"]:
            (turn,) = [t for t in turns if t["user"] == failure]
            assert turn["assistant"] == ("The AI service didn't accept your key." if failure == "unauthorized" else note)
    rename = "_goose/unstable/session/rename"
    first, foreign = sessions
    with agent(base + "/api/v1", store) as p:
        init = rpc(p, "initialize", {"protocolVersion": 1})[0]["result"]
        assert "delete" in init["agentCapabilities"]["sessionCapabilities"]
        assert "error" in rpc(p, rename, {"sessionId": foreign, "title": "wrong"})[0]
        assert "error" in rpc(p, "session/delete", {"sessionId": foreign})[0]
        assert "error" in rpc(p, rename, {"sessionId": first, "title": "  "})[0]
        assert "result" in rpc(p, rename, {"sessionId": first, "title": "Orchid"})[0]
        second = rpc(p, "session/new", {"cwd": store, "mcpServers": []})[0]["result"]["sessionId"]
        assert prompt("erase-me", sid=second, p=p)[1] == "hello erase-me"
        path = next(file for file in files if second in json.loads(file.read_text()))

        def search(query, **params):
            params["_meta"] = {"query": query}
            rows = rpc(p, "session/list", params)[0]["result"]["sessions"]
            return {row["sessionId"] for row in rows}

        assert search("ERASE") == {second}
        assert search("missing\u00a0ERASE\u3000other") == {second}
        assert search("Orchid") == set()
        assert search("approved") == {first}
        assert search("world\tERASE") == {first, second}
        assert search("  ") == {first, second}
        assert search("% _") == set()
        assert search("erase", cwd=store + "/elsewhere") == set()
        original = path.read_bytes()
        blocked = path.with_suffix(".json.tmp")
        blocked.mkdir()
        (blocked / "keep").touch()
        assert "error" in rpc(p, "session/delete", {"sessionId": second})[0]
        assert "error" in rpc(p, rename, {"sessionId": first, "title": "Lost"})[0]
        assert path.read_bytes() == original
        rows = rpc(p, "session/list", {})[0]["result"]["sessions"]
        assert {r["sessionId"] for r in rows} == {first, second}
        assert next(r for r in rows if r["sessionId"] == first)["title"] == "Orchid"
        (blocked / "keep").unlink()
        blocked.rmdir()
    # An older writer could save a chat without advancing the sequence.
    path.with_name("chat-sequence").write_text("1")
    with agent(base + "/api/v1", store) as p:
        assert "result" in rpc(p, "session/load", {"sessionId": second, "cwd": store})[0]
        assert prompt("check-history", sid=second, p=p)[1] == "hello check-history"
        assert "result" in rpc(p, "session/delete", {"sessionId": second})[0]
        assert "error" in rpc(p, "session/delete", {"sessionId": second})[0]
        assert "error" in prompt("deleted", sid=second, p=p)[0]
        assert "erase-me" not in path.read_text()
        assert search("erase") == set()
    with agent(base + "/api/v1", store) as p:
        row, = rpc(p, "session/list", {})[0]["result"]["sessions"]
        assert row["sessionId"] == first and row["title"] == "Orchid"
        assert "error" in rpc(p, "session/load", {"sessionId": second, "cwd": store})[0]
        assert "result" in rpc(p, "session/delete", {"sessionId": first})[0]
        assert json.loads(path.read_text()) == {}
    with agent(base + "/api/v1", store) as p:
        third = rpc(p, "session/new", {"cwd": store})[0]["result"]["sessionId"]
        assert third not in (first, second)
    with agent(base + "/v1", store) as p:
        row, = rpc(p, "session/list", {})[0]["result"]["sessions"]
        assert row["sessionId"] == foreign and row["title"] != "wrong"
    for api in [
        "http://example.org/v1",
        "https://user@host/v1",
        "https://host/v1?test",
        "file:///tmp",
        "http://127.0.0.1.example.org/v1",
    ]:
        r = subprocess.run(
            [sys.argv[1], "gecko", "--gateway", store],
            input=json.dumps({"api": api, "key": KEY, "model": "m"}) + "\n",
            text=True,
            capture_output=True,
            timeout=5,
            check=False,
        )
        assert r.returncode and not r.stdout and KEY not in r.stderr


with (
    tempfile.TemporaryDirectory() as store,
    ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server,
):
    server.paths = []
    server.calls = 0
    server.release = threading.Event()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        server.new_ui = True
        if "--idle" in sys.argv:
            idle(server, store)
            sys.exit(0)
        if "--chat-provenance" in sys.argv:
            chat_provenance(server, store)
            sys.exit(0)
        exercise(server, store)
        with tempfile.TemporaryDirectory() as other:
            repeated_site_call(server, other)
        server.new_ui = False  # a plain ACP client
        shared_permissions(server, store)
        with tempfile.TemporaryDirectory() as other:
            server.paths.clear()
            opens_an_address(server, other)
        with tempfile.TemporaryDirectory() as other:
            long_task(server, other)
        with tempfile.TemporaryDirectory() as other:
            temperature(server, other)
        with tempfile.TemporaryDirectory() as other:
            empty_followup(server, other)
        print(
            "PASS streaming, cancellation, recovery, tool approvals, isolation and invalid destinations"
        )
    finally:
        server.shutdown()
