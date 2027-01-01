"""Turns that don't finish: a failed, cut-off or cancelled turn keeps its
question and a fixed note in history and chats.json, a failure replies with a
tagged error, an unsupported prompt part gets a visible note, and a reload
shows the same note the live turn never streamed."""

import json
import os
import re
import shutil
import stat
import signal
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

KEY = "test-only-bearer"
PAGE = "test-only-page-token"
if hasattr(signal, "alarm"):
    signal.alarm(60)

requests = []
tool_calls = []
FAILED = "Something went wrong, so this didn't finish. Try again."


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/mcp":
            if request["method"] == "tools/list":
                result = {"tools": [
                    {"name": "webpane_open", "description": "open",
                     "inputSchema": {"type": "object"}},
                    # A linked tool's name comes from the page server, and
                    # can be anything: odd characters or over-length must
                    # never reach a failure note unsanitized.
                    {"name": "linked__bad name<", "description": "odd",
                     "inputSchema": {"type": "object"}},
                    {"name": "linked__" + "a" * 64, "description": "long",
                     "inputSchema": {"type": "object"}},
                ]}
                self.send_response(200)
                self.end_headers()
                self.wfile.write(json.dumps(
                    {"jsonrpc": "2.0", "id": request["id"], "result": result}
                ).encode())
                return
            tool_calls.append(request["params"])
            if request["params"].get("arguments", {}).get("url") == "https://ok.example/":
                result = {"content": [{"type": "text", "text": "opened"}]}
                self.send_response(200)
                self.end_headers()
                self.wfile.write(json.dumps(
                    {"jsonrpc": "2.0", "id": request["id"], "result": result}
                ).encode())
                return
            # A malformed tools/call reply makes Session::mcp()'s json::parse
            # throw, the same way a broken transport would.
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"page":"private page text", "memory":"private memory", BROKEN}')
            return
        requests.append(request)
        last = request["messages"][-1]
        prompt = last["content"]

        def event(delta, finish=None):
            data = {"choices": [{"delta": delta, "finish_reason": finish}]}
            self.wfile.write(("data: " + json.dumps(data) + "\r\n\r\n").encode())

        if last.get("role") == "tool" and prompt == "opened":
            # The provider itself fails on the very next completion, right
            # after a tool call that had already succeeded.
            self.send_response(503)
            self.end_headers()
            return
        if prompt in recovered:
            prompt = "ok"
        if prompt == "drop connection":
            return
        if prompt == "partial reply":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            event({"content": "Here is the first part."})
            self.wfile.write(b'data: {"error":"disconnected"}\n\n')
            return
        if prompt.startswith("billing "):
            _, status, header, code, nested = prompt.split()
            self.send_response(int(status))
            if header != "absent":
                for value in header.split(","):
                    self.send_header("otari-error-code", value)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            body = {"detail": "raw words from the service: insufficient_funds",
                    "error": {"code": nested, "message": "raw words"}}
            if code != "absent":
                body["code"] = code
            raw = json.dumps(body).encode()
            if nested == "large":
                raw = json.dumps({"code": code}).encode() + b" " * 4096
            elif nested == "duplicate":
                raw = b'{"code":"pricing_required","code":"insufficient_funds"}'
            self.wfile.write(raw)
            return
        if prompt.startswith("status "):
            self.send_response(int(prompt.split()[1]))
            self.end_headers()
            self.wfile.write(b'{"error": {"message": "raw words from the service"}}')
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if prompt.startswith("bridge "):
            frame = {"error": "ChatGPT unavailable"}
            if prompt != "bridge old":
                frame["status"] = json.loads(prompt.split()[1])
            self.wfile.write(b':\n\ndata: ' + json.dumps(frame).encode() + b'\n\n')
            return
        if prompt == "cutoff":
            # Avoid a trailing character that matches the fake bearer key's
            # first letter: Stream holds back a possible credential prefix.
            event({"content": "chunk"})
            event({"content": ""}, "length")
        elif prompt == "cutoff-silent":
            event({"content": ""}, "length")
        elif prompt in ("cutoff-in-call", "cutoff-after-call"):
            # The arguments break off, or happen to be whole already.
            event({"content": "Opening it"})
            event({"tool_calls": [{"id": "call1", "index": 0,
                                    "function": {"name": "pages__webpane_open",
                                                 "arguments": '{"url":"https://ok.exam' if prompt == "cutoff-in-call"
                                                 else '{"url":"https://ok.example/"}'}}]}, "length")
        elif prompt == "break-tool" or prompt.startswith("break-tool secret-words "):
            event({"tool_calls": [{"id": "call1", "index": 0,
                                    "function": {"name": "pages__webpane_open",
                                                 "arguments": "{}"}}]}, "tool_calls")
        elif prompt == "succeed-then-fail" or prompt.startswith("succeed-then-fail secret-words "):
            event({"tool_calls": [{"id": "call1", "index": 0,
                                    "function": {"name": "pages__webpane_open",
                                                 "arguments": '{"url":"https://ok.example/"}'}}]},
                  "tool_calls")
        elif prompt == "break-odd-tool":
            event({"tool_calls": [{"id": "call1", "index": 0,
                                    "function": {"name": "pages__linked__bad name<",
                                                 "arguments": "{}"}}]}, "tool_calls")
        elif prompt == "break-long-tool":
            event({"tool_calls": [{"id": "call1", "index": 0,
                                    "function": {"name": "pages__linked__" + "a" * 64,
                                                 "arguments": "{}"}}]}, "tool_calls")
        else:
            event({"content": "ok"}, "stop")
        self.wfile.write(b"data: [DONE]\r\n\r\n")


offers = []
questions = []
recovered = set()


def write(p, msg):
    print(json.dumps(msg), file=p.stdin, flush=True)


def rpc(p, method, params):
    write(p, {"jsonrpc": "2.0", "id": 1, "method": method, "params": params})
    chunks = []
    questions.clear()
    del offers[:]  # whether the reply can be gone on with, for each note about one
    for line in p.stdout:
        msg = json.loads(line)
        if msg.get("id") == 1:
            return msg, chunks
        if msg.get("method") == "session/update":
            update = msg["params"]["update"]
            if update["sessionUpdate"] == "user_message_chunk":
                questions.append(update.get("_meta", {}).get("skink", {}))
            if update["sessionUpdate"] == "agent_message_chunk":
                # Keep the sessionId alongside the text: a chunk must land
                # in the session it belongs to, not just land somewhere.
                chunks.append((msg["params"]["sessionId"], update["content"]["text"]))
                if "goOn" in update.get("_meta", {}).get("skink", {}):
                    offers.append(update["_meta"]["skink"]["goOn"])
    raise AssertionError("agent disconnected")


with tempfile.TemporaryDirectory() as store, ThreadingHTTPServer(
    ("127.0.0.1", 0), Fixture
) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_port}"
    pages = {"name": "pages", "url": base + "/mcp",
             "headers": [{"name": "Authorization", "value": "Bearer " + PAGE}]}
    with subprocess.Popen(
        [sys.argv[1], "acp", "--gateway", store], stdin=-1, stdout=-1, text=True
    ) as p:
        try:
            write(p, {"api": base + "/v1", "model": "test-model", "key": KEY})

            # A cut-off (max_tokens) turn says so, live and after a reload.
            cutoff = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0][
                "result"
            ]["sessionId"]
            result, chunks = rpc(
                p, "session/prompt",
                {"sessionId": cutoff, "prompt": [{"type": "text", "text": "cutoff"}]},
            )
            assert result["result"]["stopReason"] == "max_tokens"
            assert chunks == [(cutoff, "chunk"), (cutoff, "\n\nThis answer was cut short.")]
            assert offers == [True], offers
            _, reload_chunks = rpc(
                p, "session/load", {"sessionId": cutoff, "cwd": store, "mcpServers": [pages]},
            )
            assert reload_chunks == [
                (cutoff, "chunk"),
                (cutoff, "\n\nThis answer was cut short."),
            ]
            assert offers == [True], offers
            sessions = rpc(p, "session/list", {"cwd": store})[0]["result"]["sessions"]
            assert any(s["sessionId"] == cutoff for s in sessions)
            del requests[:]
            rpc(
                p, "session/prompt",
                {"sessionId": cutoff, "prompt": [{"type": "text", "text": "ok"}]},
            )
            history = [m["content"] for m in requests[-1]["messages"]]
            # What it said is there to go on from.
            assert "cutoff" in history and "chunk\n\nThis answer was cut short." in history, history

            def ended(prompt):
                """A new chat's one turn: its reply, and what it said live and after a reload."""
                sid = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0]["result"]["sessionId"]
                reply, live = rpc(p, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": prompt}]})
                offered = list(offers)
                _, again = rpc(p, "session/load", {"sessionId": sid, "cwd": store, "mcpServers": [pages]})
                assert offers == offered, (prompt, offers, offered)
                return reply, "".join(t for _, t in live), "".join(t for _, t in again), offered

            assert not (Path(store) / "turn-errors.log").exists()

            # With nothing written there's nothing to go on from.
            silent = ("The AI ran out of room before it could answer. "
                      "Try asking for something shorter.")
            reply, live, again, offered = ended("cutoff-silent")
            assert reply["result"]["stopReason"] == "max_tokens" and live == again == silent and not offered, (reply, live, again)

            # Cut off while it writes a call, that call never runs.
            for prompt in ("cutoff-in-call", "cutoff-after-call"):
                del tool_calls[:]
                reply, live, again, offered = ended(prompt)
                assert reply["result"]["stopReason"] == "max_tokens" and not tool_calls, (reply, tool_calls)
                assert live == again == "Opening it\n\nThis answer was cut short." and offered == [True], (live, again)

            # The service said no, so the same thing won't work again - or,
            # for a rate limit, won't work again yet. Out of reach, it may.
            # Its own words are never shown.
            # The browser can already be sending keepalives before the
            # service answers. Older versions sent the error without a status.
            for status, reason in ((401, "key_refused"), (429, "limit_reached"),
                                   (403, "model_refused"), (408, "turn_failed"),
                                   (500, "turn_failed"), ('"401"', "turn_failed"),
                                   ("old", "turn_failed")):
                reply, live, again, _ = ended(f"bridge {status}")
                assert reply["error"]["data"] == {"reason": reason}, (status, reply)
                assert live == "" and "ChatGPT unavailable" not in again
            for status, reason, note in (
                (400, "model_refused", "The AI service turned this down."),
                (402, "model_refused", "The AI service turned this down."),
                (404, "model_refused", "The AI service turned this down."),
                (401, "key_refused", "The AI service didn't accept your key."),
                (429, "limit_reached", "The AI service turned this down because of a request limit."),
                *((s, "turn_failed", FAILED) for s in (302, 408, 409, 425, 500, 503)),
            ):
                reply, live, again, _ = ended(f"status {status}")
                assert reply["error"]["data"] == {"reason": reason}, (status, reply)
                assert live == "" and again == note, (status, live, again)
                assert "raw words" not in json.dumps(reply), reply

            # Otari uses 402 for a missing price too. Neither prose nor a
            # contradictory code should send someone looking for credit.
            funds, price = "insufficient_funds", "pricing_required"
            length = "context_length_exceeded"
            for status, header, code, nested, reason in (
                (400, length, length, length, "context_too_long"),
                (400, length, "absent", length, "model_refused"),
                (400, "absent", length, length, "model_refused"),
                (400, length, length, price, "model_refused"),
                (400, price, length, length, "model_refused"),
                (400, length, length, "large", "model_refused"),
                (400, length + "," + length, length, length, "model_refused"),
                (400, length, "all_candidates_rejected", length, "model_refused"),
                (413, "request_too_large", "request_too_large", length, "model_refused"),
                (402, funds, funds, funds, "otari_credit"),
                (402, price, price, price, "model_refused"),
                (402, price, funds, funds, "model_refused"),
                (402, funds, price, funds, "model_refused"),
                (402, funds, funds, price, "model_refused"),
                (402, funds, funds, "large", "model_refused"),
                (402, funds, funds, "duplicate", "model_refused"),
                (402, funds + "," + price, funds, funds, "model_refused"),
                (402, "absent", "absent", funds, "model_refused"),
                (402, "absent", funds, funds, "model_refused"),
                (402, funds, "absent", funds, "model_refused"),
                (403, funds, funds, funds, "model_refused"),
                (401, funds, funds, funds, "key_refused"),
                (429, funds, funds, funds, "limit_reached"),
            ):
                before = len(requests)
                reply, live, again, _ = ended(f"billing {status} {header} {code} {nested}")
                assert len(requests) == before + 1, "retried a refusal"
                data = reply["error"]["data"]
                if reason == "context_too_long":
                    assert data == {"reason": reason}, reply
                    assert again == "That was too much for the AI to read at once. Try asking for less."
                elif reason == "otari_credit":
                    # Older windows check only reason. Keep their recovery action.
                    assert data == {"reason": "model_refused", "refusal": reason}, reply
                    assert again == "The AI service turned this down.", again
                else:
                    assert data == {"reason": reason}, reply
                assert live == "" and "raw words" not in json.dumps([reply, again])

            # The live subtype and service text don't belong in saved history.
            logs = list(Path(store).rglob("tasks/*.jsonl"))
            chats = list(Path(store).rglob("chats.json"))
            assert logs and chats
            for path in logs + chats:
                saved = path.read_bytes()
                assert b"raw words" not in saved and b"otari_credit" not in saved, path.name

            # A genuine failure (a tool's transport breaking) is recorded,
            # but still replies with a tagged protocol error: the client's
            # chat UI already finishes a reply with data.reason ==
            # "turn_failed" as a failed turn, and provider auth/credit
            # failures need to keep surfacing as errors too.
            failing = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0][
                "result"
            ]["sessionId"]
            result, chunks = rpc(
                p, "session/prompt",
                {"sessionId": failing,
                 "prompt": [{"type": "text", "text": "break-tool"}]},
            )
            assert "result" not in result
            assert result["error"]["data"]["reason"] == "turn_failed"
            assert not chunks  # no live note chunk for this path
            _, reload_chunks = rpc(
                p, "session/load", {"sessionId": failing, "cwd": store, "mcpServers": [pages]},
            )
            assert reload_chunks == [
                (failing, FAILED)
            ]
            sessions = rpc(p, "session/list", {"cwd": store})[0]["result"]["sessions"]
            assert any(s["sessionId"] == failing for s in sessions)
            del requests[:]
            rpc(
                p, "session/prompt",
                {"sessionId": failing, "prompt": [{"type": "text", "text": "ok"}]},
            )
            history = [m["content"] for m in requests[-1]["messages"]]
            assert "break-tool" in history and any(m.startswith(FAILED) for m in history)

            # A later failure shouldn't blame a tool either.
            # Here the tool call succeeds, and only the *next* completion
            # (after that success) fails: the saved note must be the
            # generic one, naming no tool at all.
            succeeded = rpc(p, "session/new", {"cwd": store, "mcpServers": [pages]})[0][
                "result"
            ]["sessionId"]
            result, chunks = rpc(
                p, "session/prompt",
                {"sessionId": succeeded,
                 "prompt": [{"type": "text", "text": "succeed-then-fail"}]},
            )
            assert "result" not in result
            assert result["error"]["data"]["reason"] == "turn_failed"
            _, reload_chunks = rpc(
                p, "session/load", {"sessionId": succeeded, "cwd": store, "mcpServers": [pages]},
            )
            assert reload_chunks == [
                (succeeded, FAILED)
            ]
            del requests[:]
            rpc(
                p, "session/prompt",
                {"sessionId": succeeded, "prompt": [{"type": "text", "text": "ok"}]},
            )
            history = [m["content"] for m in requests[-1]["messages"]]
            assert "succeed-then-fail" in history
            assert FAILED in history

            # Unusual and long names stay out of the note too.
            for failure in ["break-odd-tool", "break-long-tool"]:
                odd = rpc(
                    p, "session/new", {"cwd": store, "mcpServers": [pages]}
                )[0]["result"]["sessionId"]
                result, chunks = rpc(
                    p, "session/prompt",
                    {"sessionId": odd,
                     "prompt": [{"type": "text", "text": failure}]},
                )
                assert "result" not in result
                assert result["error"]["data"]["reason"] == "turn_failed"
                _, reload_chunks = rpc(
                    p, "session/load", {"sessionId": odd, "cwd": store, "mcpServers": [pages]},
                )
                assert reload_chunks == [
                    (odd, FAILED)
                ]
                del requests[:]
                rpc(
                    p, "session/prompt",
                    {"sessionId": odd, "prompt": [{"type": "text", "text": "ok"}]},
                )
                history = [m["content"] for m in requests[-1]["messages"]]
                assert failure in history
                # The call may have reached the page, so that's kept too.
                (note,) = [m for m in history if m.startswith(FAILED)]
                assert "pages: Tried to use a page's own tool. Don't" in note, note
                # Never the raw tool name, whatever the sanitizer would
                # have let through.
                assert not any("linked__" in m for m in history)

            # record() can itself throw (e.g. a disk or permission error
            # saving the note). That must not escape the catch handler and
            # take the worker thread, and the whole process, down with it:
            # the turn's real reply must still go out and the agent must
            # still answer afterward. Only meaningful with real POSIX
            # permission bits; skip elsewhere rather than fake it.
            if os.name == "posix" and os.geteuid() != 0:
                readonly = rpc(
                    p, "session/new", {"cwd": store, "mcpServers": [pages]}
                )[0]["result"]["sessionId"]
                (chat_dir,) = {f.parent for f in Path(store).rglob("chats.json.lock")}
                mode = chat_dir.stat().st_mode
                chat_dir.chmod(0o500)  # read + execute, no write
                try:
                    result, chunks = rpc(
                        p, "session/prompt",
                        {"sessionId": readonly,
                         "prompt": [{"type": "text", "text": "break-tool"}]},
                    )
                    assert "result" not in result
                    assert result["error"]["data"]["reason"] == "turn_failed"
                    assert p.poll() is None  # the process is still alive
                    # And the JSON-RPC loop is still fully responsive.
                    assert "sessions" in rpc(p, "session/list", {"cwd": store})[0][
                        "result"
                    ]
                finally:
                    chat_dir.chmod(mode)

            # A prompt with a content part that is neither text nor a
            # recognized resource gets a clear, visible reply and never
            # starts a turn: no completion request ever reaches the
            # fixture, and the session stays out of the list (no turn was
            # ever committed).
            note = "Skink can't read part of that message, so nothing was done with it."
            unsupported = rpc(
                p, "session/new", {"cwd": store, "mcpServers": [pages]}
            )[0]["result"]["sessionId"]
            before = len(requests)
            result, chunks = rpc(
                p, "session/prompt",
                {"sessionId": unsupported,
                 "prompt": [{"type": "image", "data": "aGk=", "mimeType": "image/png"}]},
            )
            assert result["result"]["stopReason"] == "end_turn"
            assert chunks == [(unsupported, note)]
            assert len(requests) == before
            sessions = rpc(p, "session/list", {"cwd": store})[0]["result"]["sessions"]
            assert not any(s["sessionId"] == unsupported for s in sessions)

            # A malformed part (not even an object) must be rejected the
            # same visible way, never thrown as a bare protocol error.
            malformed = rpc(
                p, "session/new", {"cwd": store, "mcpServers": [pages]}
            )[0]["result"]["sessionId"]
            before = len(requests)
            result, chunks = rpc(
                p, "session/prompt",
                {"sessionId": malformed, "prompt": ["not-an-object"]},
            )
            assert result["result"]["stopReason"] == "end_turn"
            assert chunks == [(malformed, note)]
            assert len(requests) == before
            sessions = rpc(p, "session/list", {"cwd": store})[0]["result"]["sessions"]
            assert not any(s["sessionId"] == malformed for s in sessions)
        finally:
            p.stdin.close()
            p.wait(timeout=6)

        # A routed local turn can fail before run() ever starts a turn at
        # all, while the local model itself is loading (no GGUF file here).
        # That failure must be recorded and tagged exactly as a failure
        # inside run() would be, never a bare, unrecorded protocol error.
        # _skink/prompt requires a browser client, so this needs gecko mode.
        with subprocess.Popen(
            [sys.argv[1], "gecko", "--gateway", store], stdin=-1, stdout=-1,
            text=True,
        ) as p:
            try:
                write(p, {"api": base + "/v1", "model": "test-model", "key": KEY})
                assert p.stdout.readline() == "skink-agent 0.2.0\n"
                local = rpc(
                    p, "session/new", {"cwd": store, "mcpServers": [pages]}
                )[0]["result"]["sessionId"]
                result, chunks = rpc(
                    p, "_skink/prompt",
                    {"sessionId": local, "route": "local",
                     "prompt": [{"type": "text", "text": "route-local"}]},
                )
                assert "result" not in result
                assert result["error"]["data"]["reason"] == "turn_failed"
                assert not chunks  # no live note chunk for this path either
                assert p.poll() is None  # the process is still alive
                # The turn never reached run(), but its question and the
                # reason still replay.
                update_kinds = []
                write(p, {"jsonrpc": "2.0", "id": 1, "method": "session/load",
                          "params": {"sessionId": local, "cwd": store,
                                     "mcpServers": [pages]}})
                for line in p.stdout:
                    msg = json.loads(line)
                    if msg.get("id") == 1:
                        break
                    if msg.get("method") == "session/update":
                        u = msg["params"]["update"]
                        update_kinds.append((u["sessionUpdate"], u["content"]["text"]))
                assert update_kinds == [
                    ("user_message_chunk", "route-local"),
                    ("agent_message_chunk",
                     FAILED),
                ], update_kinds
                sessions = rpc(p, "session/list", {"cwd": store})[0]["result"][
                    "sessions"
                ]
                assert any(s["sessionId"] == local for s in sessions)
                del requests[:]
                rpc(
                    p, "session/prompt",
                    {"sessionId": local, "prompt": [{"type": "text", "text": "ok"}]},
                )
                history = [m["content"] for m in requests[-1]["messages"]]
                assert "route-local" in history
                # It also keeps who typed the question. A button's words aren't
                # the person's here either.
                other = rpc(
                    p, "session/new", {"cwd": store, "mcpServers": [pages]}
                )[0]["result"]["sessionId"]
                for meta in ({"skinkTyped": True}, {"skinkTyped": False},
                             {"skinkTyped": True, "skinkHandBack": True}):
                    rpc(p, "_skink/prompt",
                        {"sessionId": other, "route": "local", "_meta": meta,
                         "prompt": [{"type": "text", "text": "route-local"}]})
                [log] = Path(store).rglob(f"tasks/{other}.jsonl")
                events = map(json.loads, log.read_text(encoding="utf-8").splitlines())
                marks = [e.get("typed") for e in events if e.get("type") == "turn_start"]
                assert marks == [True, None, None], marks
                assert (
                    FAILED in history
                )
            finally:
                p.stdin.close()
                p.wait(timeout=6)
    # This fixture refuses the completion after every successful open. Only a
    # verified retry gets straight to the answer, even after a normal restart.
    question = "Open https://ok.example/ and summarize it"

    def opens():
        return [c for c in tool_calls if c.get("name") == "webpane_open"]

    def ask(text, retry=False):
        params = {"sessionId": sid, "prompt": [{"type": "text", "text": text}]}
        if retry:
            params["_meta"] = {"skinkRetry": True}
        return rpc(p, "session/prompt", params)[0]

    for restart in (False, True):
        with subprocess.Popen([sys.argv[1], "gecko", "--gateway", store],
                              stdin=-1, stdout=-1, text=True) as p:
            try:
                write(p, {"api": base + "/v1", "model": "test-model", "key": KEY})
                assert p.stdout.readline() == "skink-agent 0.2.0\n"
                chat = {"cwd": store, "mcpServers": [pages]}
                if not restart:
                    retry_cases = {}
                    for text in ("billing 402 " + " ".join(["insufficient_funds"] * 3),
                                 "bridge 401", "bridge 403", "drop connection"):
                        sid = rpc(p, "session/new", chat)[0]["result"]["sessionId"]
                        retry_cases[text] = sid
                        assert "error" in ask(text)
                        assert "error" in ask(text, True)
                        copies = [m["content"] for m in requests[-1]["messages"]].count(text)
                        assert copies == 1, (text, copies)
                        assert questions == [{"retry": True}], questions
                        recovered.add(text)
                        # Switch providers for the successful retry. Both flags survive.
                        reply, _ = rpc(p, "_skink/prompt", dict(
                            sessionId=sid, route=dict(api=base + "/other/v1", model="test-model",
                                                      key=KEY, account="other"),
                            prompt=[dict(type="text", text=text)],
                            _meta=dict(skinkRetry=True, skinkTyped=True)))
                        assert "result" in reply, reply
                        assert [m["content"] for m in requests[-1]["messages"]].count(text) == 1
                        assert questions == [{"retry": True, "typed": True}], questions
                        assert "result" in ask("switch back")
                        assert [m["content"] for m in requests[-1]["messages"]].count(text) == 1
                        [log] = Path(store).rglob(f"tasks/{sid}.jsonl")
                        events = map(json.loads, log.read_text().splitlines())
                        assert [e.get("retry") for e in events if e["type"] == "turn_start"] == [None, True, True, None]
                    sid = rpc(p, "session/new", chat)[0]["result"]["sessionId"]
                    assert "error" in ask("status 403")
                    assert "error" in ask("status 403")  # old window or typed again
                    assert [m["content"] for m in requests[-1]["messages"]].count("status 403") == 2
                    assert "retry" not in questions[0]
                    assert "result" in ask("different", True)
                    assert "retry" not in questions[0]
                    old_sid = sid
                    assert "error" in ask("partial reply")
                    recovered.add("partial reply")
                    assert "result" in ask("partial reply", True)
                    assert "retry" not in questions[0]
                    assert [m["content"] for m in requests[-1]["messages"]].count("partial reply") == 2
                    damaged = sid = rpc(p, "session/new", chat)[0]["result"]["sessionId"]
                    assert "error" in ask("succeed-then-fail")
                    [log] = Path(store).rglob(f"tasks/{sid}.jsonl")
                    lines = log.read_text().splitlines()
                    assert any(json.loads(line)["type"] == "tool_call" for line in lines)
                    # A torn tool record is unreadable, not proof nothing happened.
                    log.write_text("".join((line[:10] if json.loads(line)["type"].startswith("tool_")
                                            else line) + "\n" for line in lines))
                else:
                    opened_sid = sid
                    sid = damaged
                    assert "result" in rpc(p, "session/load", dict(chat, sessionId=sid))[0]
                    recovered.add("succeed-then-fail")
                    assert "result" in ask("succeed-then-fail", True)
                    assert "retry" not in questions[0], questions
                    assert [m["content"] for m in requests[-1]["messages"]].count("succeed-then-fail") == 2
                    # No retry fields: preserve two independently typed failures.
                    sid = old_sid
                    assert "result" in rpc(p, "session/load", dict(chat, sessionId=sid))[0]
                    assert all("retry" not in q for q in questions)
                    assert "result" in ask("next")
                    assert [m["content"] for m in requests[-1]["messages"]].count("status 403") == 2
                    for text, sid in retry_cases.items():
                        assert "result" in rpc(p, "session/load", dict(chat, sessionId=sid))[0]
                        assert [q.get("retry") for q in questions] == [None, True, True, None], questions
                        assert questions[2]["typed"] is True
                        assert "result" in ask("next")
                        assert [m["content"] for m in requests[-1]["messages"]].count(text) == 1
                    sid = opened_sid
                tool_calls.clear()
                if not restart:
                    sid = rpc(p, "session/new", chat)[0]["result"]["sessionId"]
                    assert "error" in ask(question, True)  # no previous turn
                    assert "error" in ask(question)  # old window, or fresh request
                    assert "error" in ask(question + " briefly", True)
                    assert "error" in ask(question, True)  # different question
                    assert len(opens()) == 4, tool_calls
                    # A retry with the missing local model fails before run().
                    failed_start, _ = rpc(p, "_skink/prompt", {
                        "sessionId": sid, "route": "local", "_meta": {"skinkRetry": True},
                        "prompt": [{"type": "text", "text": question}]})
                    assert failed_start["error"]["data"]["reason"] == "turn_failed"
                    # Closing the page is not a new turn. Try again still
                    # mustn't repeat an already successful open after restart.
                    item = rpc(p, "skink/items", dict(action="add", text=question))[0]["result"]["item"]
                    fields = dict(action="update", id=item["identifier"])
                    assert "result" in rpc(p, "skink/items", dict(fields, sessionId=sid))[0]
                    assert "result" in rpc(p, "skink/items", dict(fields, page=None, closedPage=True))[0]
                else:
                    assert "result" in rpc(p, "session/load", dict(chat, sessionId=sid))[0]
                    assert "result" in ask(question, True)
                    assert "retry" not in questions[0]  # the previous try opened a page
                    assert not opens(), tool_calls
                    assert "error" in ask(question, True)  # last turn succeeded
                    assert len(opens()) == 1
                    failed = "Open https://broken.example/ and summarize it"
                    assert "error" in ask(failed)
                    assert "error" in ask(failed, True)  # open itself failed
                    assert len(opens()) == 3
            finally:
                p.stdin.close()
                p.wait(timeout=6)
    # Exercise the installed-app transport and a fresh store, independently
    # of the replay tests. Assert every byte except the shape of the UTC time.
    with tempfile.TemporaryDirectory() as parent:
        isolated = Path(parent) / "native"
        log = isolated / "turn-errors.log"
        timestamp = rb"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z "
        expected = [b"kind=http stage=completion", b"kind=runtime stage=tool",
                    b"kind=http stage=completion"]
        private = "secret-words secret-name secret-account https://private.example/"
        for restart in (False, True):
            with tempfile.TemporaryFile() as stderr, subprocess.Popen(
                [sys.argv[1], "gecko", "--gateway", str(isolated)],
                stdin=-1, stdout=-1, stderr=stderr, text=True,
            ) as p:
                try:
                    write(p, {"api": base + "/v1", "model": "test-model", "key": KEY})
                    assert p.stdout.readline().startswith("skink-agent ")
                    assert not log.exists()

                    def ask(prompt):
                        sid = rpc(p, "session/new", {
                            "cwd": parent, "mcpServers": [pages],
                        })[0]["result"]["sessionId"]
                        return rpc(p, "session/prompt", {
                            "sessionId": sid,
                            "prompt": [{"type": "text", "text": prompt}],
                        })[0]

                    assert ask("ok")["result"]["stopReason"] == "end_turn"
                    assert not log.exists()
                    for prompt in ("status 503", "break-tool", "succeed-then-fail"):
                        assert ask(prompt + " " + private)["error"]["data"] == {
                            "reason": "turn_failed",
                        }
                    if not log.exists():
                        raise AssertionError("failed turns did not create a diagnostic file")
                    assert re.fullmatch(b"".join(timestamp + line + b"\n" for line in expected),
                                        log.read_bytes()), "diagnostics must match the exact allowlist"
                    stderr.seek(0)
                    assert stderr.read().splitlines() == [
                        b"skink-agent: turn failed " + line for line in expected
                    ]
                    if os.name != "nt":
                        assert stat.S_IMODE(log.stat().st_mode) == 0o600
                    if not restart:
                        # Seed only valid-format entries near the cap; the next
                        # failure must discard them rather than grow the file.
                        old = b"2000-01-01T00:00:00Z kind=http stage=completion\n"
                        log.write_bytes(old * (16384 // len(old)))
                        assert ask("status 503 " + private)["error"]["data"] == {
                            "reason": "turn_failed",
                        }
                        data = log.read_bytes()
                        assert len(data) <= 16384 and old not in data
                        assert re.fullmatch(timestamp + expected[0] + b"\n", data)
                    else:
                        if os.name != "nt":
                            import fcntl

                            # Keep a second process's writer lock held while the
                            # failed turn replies and other session work proceeds.
                            before = log.read_bytes()
                            with log.open("r+b") as locked:
                                fcntl.flock(locked, fcntl.LOCK_EX | fcntl.LOCK_NB)
                                watchdog = threading.Timer(5, p.kill)
                                watchdog.start()
                                try:
                                    assert ask("status 503 " + private)["error"]["data"] == {
                                        "reason": "turn_failed",
                                    }
                                    assert "sessions" in rpc(p, "session/list", {
                                        "cwd": parent,
                                    })[0]["result"]
                                    assert ask("ok")["result"]["stopReason"] == "end_turn"
                                finally:
                                    watchdog.cancel()
                            assert log.read_bytes() == before
                        # An unwritable log cannot change the protocol error.
                        log.unlink()
                        log.mkdir()
                        assert ask("status 503 " + private)["error"]["data"] == {
                            "reason": "turn_failed",
                        }
                        assert log.is_dir() and not list(log.iterdir())
                finally:
                    p.stdin.close()
                    p.wait(timeout=6)
            if not restart:
                shutil.rmtree(isolated)
                assert not log.exists()
    server.shutdown()
print("PASS cut-off, failed and unsupported-content turns are recorded and never go silent")
