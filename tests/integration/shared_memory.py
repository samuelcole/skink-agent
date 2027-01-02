"""One memory for every AI: local and online ones save to it, use it and judge for it."""
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from memory_runtime import make_runtime

agent, scripted = sys.argv[1:]
CONTROL = "_skink/memory"
JUDGE = "Is this a memory?"

# Asks its client's model about each message, as skink-memory does, and keeps
# nothing of one that no model has judged: it could hold a password. Saves take
# turns, and lookups wait for none of them.
SERVICE = '''
import json, os, queue, sys, threading, time
from pathlib import Path
slow = Path(sys.argv[sys.argv.index("--storage") + 1]) / "slow"
def wait_while_held(name):
    gate = slow.with_name(name)
    deadline = time.monotonic() + 20
    while gate.exists():
        assert time.monotonic() < deadline, name
        time.sleep(.05)
wait_while_held('hold-start')
if slow.exists():
    wait, *fails = slow.read_text().split()
    time.sleep(float(wait))
    if fails:
        sys.exit(int(fails[1]) if fails[1:] else 1)
records = Path(sys.argv[sys.argv.index("--storage") + 1]) / "records"
old = records.with_name("old")  # one that knows of no late messages
facts = json.loads(records.read_text()) if records.exists() else []
out, writes, answers = threading.Lock(), threading.Lock(), {}
def send(**message):
    with out:
        print(json.dumps(dict(jsonrpc="2.0", **message)), flush=True)
def ask(req, text):
    asked = f"judge {req['id']}"
    answers[asked] = queue.Queue()
    send(id=asked, method="sampling/createMessage", params=dict(
        systemPrompt="Is this a memory?",
        messages=[dict(role="user", content=dict(type="text", text=text))]))
    return answers[asked].get()
def call(req, only):
    p = req["params"]
    if records.with_name("damaged").exists():
        wait_while_held('hold-read')
        send(id=req["id"], result=dict(isError=True, structuredContent=dict(reason="unreadable")))
        return
    if p["name"].startswith("memory_"):
        did = dict(did=p["name"], given=p["arguments"], meta=p.get("_meta"))
        did.update(memory={} if p["arguments"].get("id") == "m1" else None, forgotten=p["arguments"].get("id") == "m1")
        if p["name"] == "memory_edit":
            did["checked"] = "result" in ask(req, p["arguments"]["content"])
        if p["name"] == "memory_forget":
            args = p["arguments"]
            did = dict(forgotten=args["id"] != "gone")
            if did["forgotten"] and args.get("reason"):
                did["reason_kept"] = not (only and args["id"] == "unchecked") and "result" in ask(req, args["reason"])
        send(id=req["id"], result={"structuredContent": did})
        return
    if p["name"] == "retain":
        text = p["arguments"]["content"]
        if "crash" in text:
            os._exit(1)
        with writes:
            reply = ask(req, text)
            wait_while_held('hold-save')
            if "hang up" in text:
                time.sleep(2)
                os._exit(1)
            if "compare" in text:
                ask(req, "Is it like another?")
            if "result" not in reply:
                send(id=req["id"], result=dict(structuredContent=dict(
                    stored=False, reason="Not judged yet: no model answered.")))
                return
            if p["arguments"].get("late") and not text.startswith("Forget"):
                send(id=req["id"], result=dict(structuredContent=dict(stored=False, reason="Too late: newer.")))
                return
            if "full disk" in text:
                send(id=req["id"], result=dict(structuredContent=dict(stored=False, reason="The memory couldn't be saved.")))
                return
            if "Small talk" in text:
                send(id=req["id"], result=dict(structuredContent=dict(stored=True, kept=False)))
                return
            facts.append(dict(content=text, late=p["arguments"].get("late", False), judged=reply["result"]["content"]["text"],
                              provenance=p["_meta"]["skink/provenance"]))
            records.write_text(json.dumps(facts))
            if "went quiet" in text:
                os._exit(1)
    elif "slowly" in p["arguments"].get("query", ""):
        time.sleep(4)
    elif "vanish" in p["arguments"].get("query", ""):
        time.sleep(1.5)
        os._exit(1)
    send(id=req["id"], result={"structuredContent": {"memories": [
        dict(content=f["content"], provenance=f["provenance"]) for f in reversed(facts)]}})
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if "method" not in req:
        answers[req["id"]].put(req)
    elif req["method"] == "tools/call":
        p = req["params"]
        only = p["arguments"].pop("checked_only", False)
        with open(records.with_name("checked-only"), "a") as told:
            told.write(json.dumps([p["name"], only]) + "\\n")
        if p["name"] == "retain":
            with open(records.with_name("turns"), "a") as turns:
                turns.write(json.dumps([p["arguments"]["content"], p["_meta"].get("skink/turn_id")]) + "\\n")
        with open(records.with_name("calls"), "a") as calls:
            calls.write(json.dumps([req["params"]["name"], req["params"]["arguments"]]) + "\\n")
        threading.Thread(target=call, args=(req, only), daemon=True).start()
    else:
        send(id=req["id"], result={"tools": [
            {"name": n, "inputSchema": {"properties": {"late": {}} if n == "retain" and not old.exists() else {}}}
            for n in ["retain", "recall", "delete", "consolidate",
                "memory_list", "memory_edit", "memory_forget", "memory_restore"]]})
'''


class Online(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/mcp":
            return self.pages(request)
        name = self.path.split("/")[1]
        assert self.headers["Authorization"] == "Bearer " + getattr(self.server, "route_key", "key-" + name)
        self.server.requests.append((name, request))
        judging = request["messages"][0]["content"] == JUDGE
        if judging:
            time.sleep(3 if request["messages"][-1]["content"] == "Is it like another?" else self.server.judge_waits)
        else:
            time.sleep(self.server.chat_waits)
        if judging and (self.server.judge_fails or request["messages"][-1]["content"] == self.server.judge_skips):
            self.send_response(503)
            self.end_headers()
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        delta, reason = {"content": name if judging else "OK"}, "stop"
        last = request["messages"][-1]
        if not judging and self.server.obeys and "Begin by saying in one short sentence" in last["content"]:
            delta = {"content": "I couldn't open my memories and can't save anything right now. OK"}
        if not judging and last["role"] == "user" and last["content"].endswith("Look it up."):
            call = dict(name="pages__web_search", arguments=json.dumps(dict(query="opening hours")))
            delta, reason = {"tool_calls": [dict(index=0, id="search", type="function", function=call)]}, "tool_calls"
        for data in ({"choices": [{"delta": delta, "finish_reason": reason}]},):
            self.wfile.write(f"data: {json.dumps(data)}\n\n".encode())
        self.wfile.write(b"data: [DONE]\n\n")

    def pages(self, request):
        """The browser's own tools."""
        result = {}
        if request["method"] == "tools/list":
            result = dict(tools=[dict(name=n, inputSchema=dict(type="object")) for n in ("webpane_open", "web_search")])
        elif request["method"] == "tools/call":
            self.server.searches.append(request["params"]["arguments"])
            result = dict(content=[dict(type="text", text="Nothing found")], isError=False)
        body = json.dumps(dict(jsonrpc="2.0", id=request.get("id"), result=result)).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


with tempfile.TemporaryDirectory(prefix="skink-shared-") as tmp, \
        ThreadingHTTPServer(("127.0.0.1", 0), Online) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    server.obeys = True
    server.requests, server.judge_fails, server.judge_skips, server.judge_waits, server.chat_waits, server.searches = [], False, None, 0, 0, []
    asked, answers, ignored = [], ["allow"], []
    root, runtime = Path(tmp) / "store", Path(tmp) / "runtime"
    make_runtime(runtime, SERVICE)
    records = root / "memory/records"

    def route(name):
        return dict(api=f"http://127.0.0.1:{server.server_port}/{name}/v1",
                    model="stand-in", key="key-" + name)

    @contextmanager
    def start(online=None, allowed="1", mode="gecko", runtime_path=True):
        """The local AI, or the online one named. allowed: the window says
        that online AIs may be given what Skink remembers."""
        env = dict(os.environ)
        env.pop("SKINK_MEMORY_RUNTIME", None)
        if runtime_path:
            env["SKINK_MEMORY_RUNTIME"] = str(runtime)
        env.pop("SKINK_ONLINE_MEMORY", None)
        if allowed:
            env["SKINK_ONLINE_MEMORY"] = allowed
        command = [agent, mode, "--gateway"] if online else [scripted, mode, "unused"]
        with subprocess.Popen([*command, str(root)], stdin=-1, stdout=-1,
                              encoding="utf-8", env=env) as proc:
            def write(**message):
                print(json.dumps(dict(jsonrpc="2.0", **message)), file=proc.stdin, flush=True)

            def rpc(method, **params):
                write(id=1, method=method, params=params)
                return answered(1)

            def answered(wanted, on_question=None):
                """The reply to that request, and what was said before it."""
                chunks = []
                if wanted in early:
                    return early.pop(wanted), ""
                for line in proc.stdout:
                    msg = json.loads(line)
                    if "method" not in msg and msg.get("id") != wanted:
                        early[msg["id"]] = msg
                        continue
                    if "method" not in msg:
                        return msg, "".join(chunks)
                    if msg.get("method") == "_skink/memory":
                        assert "id" not in msg and msg["params"] == dict(memorySaveFailed=True), msg
                        lost.append(msg)
                    if msg.get("method") == "_skink/recalled" and not ignored:
                        write(id=msg["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
                    if msg.get("method") == "session/request_permission":
                        asked.append(msg["params"]["toolCall"]["title"])
                        write(id=msg["id"], result=dict(outcome=dict(outcome="selected", optionId=answers[0])))
                    update = msg.get("params", {}).get("update", {})
                    if on_question and update.get("sessionUpdate") == "user_message_chunk":
                        on_question()
                    if update.get("sessionUpdate") == "agent_message_chunk":
                        chunks.append(update["content"]["text"])
                raise AssertionError("agent disconnected")

            early = {}
            rpc.write, rpc.answered = write, answered
            try:
                if online:
                    print(json.dumps(route(online)), file=proc.stdin, flush=True)
                if mode == "gecko":
                    assert proc.stdout.readline().strip() == "skink-agent 0.2.0"
                yield rpc
            finally:
                proc.stdin.close()
                proc.wait(timeout=15)

    lost = []  # what the client was told about messages that are lost

    def losses(rpc, wanted=0):
        """How often it was told since the last look. Older messages are asked
        about behind the chat, so it can take a moment."""
        deadline = time.monotonic() + 30
        while True:
            time.sleep(.3)
            rpc(CONTROL, action="status")
            if len(lost) >= wanted or time.monotonic() > deadline:
                break
        told, lost[:] = len(lost), []
        return told

    def say(rpc, text, typed=True, sid=None, **params):
        sid = sid or rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
        reply, answer = rpc("_skink/prompt" if "route" in params else "session/prompt",
                            sessionId=sid, prompt=[dict(type="text", text=text)],
                            _meta=dict(skinkTyped=typed), **params)
        assert reply.get("result", {}).get("stopReason") == "end_turn", reply
        return sid, answer

    def facts():
        while True:
            try:
                return {f["content"]: f["judged"] for f in json.loads(records.read_text())}
            except json.JSONDecodeError:
                time.sleep(0.05)  # the service is writing it

    read_so_far = {}  # how much of each store's list earlier looks took

    def checked_only():
        """What the service was told with each call since the last look. The
        list is never deleted: the service can be adding to it for a save that
        goes on behind the chat, and Windows won't delete a file that's open."""
        path = root / "memory/checked-only"
        text = path.read_text() if path.exists() else ""
        seen, end = read_so_far.get(path, 0), text.rfind("\n") + 1  # whole lines only
        read_so_far[path] = end
        return {tuple(json.loads(line)) for line in text[seen:end].splitlines()}

    def received(name, judging=False):
        """What this server got since the last look, as chat or as judge."""
        return [r for n, r in server.requests
                if n == name and (r["messages"][0]["content"] == JUDGE) == judging]

    def called():
        return [json.loads(line) for line in (root / "memory/calls").read_text().splitlines()]

    def until(ready, what, seconds=10):
        deadline = time.monotonic() + seconds
        while not ready():
            assert time.monotonic() < deadline, what
            time.sleep(.05)

    # A person who has only ever used an online AI.
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="enable")[0]
        assert "result" in rpc(CONTROL, action="connect")[0]
        say(rpc, "I like birch spoons.")
        assert facts() == {"I like birch spoons.": "first"}
        judged, = received("first", judging=True)
        assert [m["content"] for m in judged["messages"]] == [JUDGE, "I like birch spoons."]
        assert not judged.get("tools")
        # Some online models think at length first, which counts as their reply.
        chat, = received("first")
        assert (chat["max_tokens"], judged["max_tokens"]) == (4096, 4096)
        # Words nobody typed are neither saved nor looked up.
        server.requests.clear()
        say(rpc, "A page said this.", typed=False)
        assert len(facts()) == 1 and "birch" not in json.dumps(received("first"))
        assert not received("first", judging=True)

    # Two accounts at one server are two AIs: what one gave no answer about
    # is never sent to the other. Use a separate store so these messages
    # don't displace the spoons from the next check's five newest memories.
    original = root, records
    root = Path(tmp) / "accounts"
    records = root / "memory/records"
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="enable")[0]
        ann, bob = (dict(route("second"), account=name) for name in ("ann", "bob"))
        def judged(text):
            deadline = time.monotonic() + 10
            while text not in facts():
                assert time.monotonic() < deadline, f"never saved: {text}"
                time.sleep(.1)
            return [r["messages"][1]["content"] for r in received("second", judging=True)]

        assert "result" in rpc(CONTROL, action="connect")[0]
        server.judge_fails = True
        say(rpc, "Forget the stew.", route=ann)
        server.judge_fails = False
        server.requests.clear()
        say(rpc, "I like tin trays.", route=bob)
        assert judged("I like tin trays.") == ["I like tin trays."]
        # Its own account is still asked again. It's late by then.
        server.requests.clear()
        say(rpc, "I like oat cakes.", route=ann)
        assert judged("I like oat cakes.") == ["Forget the stew.", "I like oat cakes."]
        assert [f["late"] for f in json.loads(records.read_text())] == [False, True, False]

        # An address alone cannot identify the account on a new route. The
        # original provider instance may retry; another one may not.
        server.judge_fails = True
        server.route_key = "first-key"
        say(rpc, "Forget my trumpet.", route=dict(route("second"), key=server.route_key))
        server.judge_fails = False
        server.requests.clear()
        server.route_key = "second-key"
        say(rpc, "I like violas.", route=dict(route("second"), key=server.route_key))
        assert judged("I like violas.") == ["I like violas."]
        del server.route_key

        # What waits for one account makes the other's older message late, also
        # before either was saved.
        server.judge_fails = True
        say(rpc, "Forget the kale.", route=ann)
        say(rpc, "Forget the leeks.", route=bob)
        server.judge_fails = False
        say(rpc, "I like figs.", route=ann)
        judged("I like figs.")
        assert {f["content"]: f["late"] for f in json.loads(records.read_text())}["Forget the kale."] is True
    root, records = original

    # After a restart, in another task.
    with start("first") as rpc:
        assert rpc(CONTROL, action="status")[0]["result"]["enabled"]
        server.requests.clear()
        sid, _ = say(rpc, "What spoons do I like?")
        assert "I like birch spoons." in json.dumps(received("first"))
        # What was looked up for one message isn't sent again with the next,
        # to the same AI or to another.
        for name in ("first", "second"):
            server.requests.clear()
            say(rpc, "And now?", typed=False, sid=sid, **({} if name == "first" else dict(route=route(name))))
            again, = received(name)
            assert "What spoons do I like?" in json.dumps(again) and "birch" not in json.dumps(again), again

        # The service is told that the model is an online one: it may hold
        # memories that nobody has looked for passwords in.
        rpc(CONTROL, action="call", name="delete", arguments=dict(query="nothing"))
        assert checked_only() == {("retain", True), ("recall", True), ("delete", True)}
        # Another online AI answers one message, and judges it. The next
        # message goes back to the first, whose provider outlives the other's.
        server.requests.clear()
        say(rpc, "I like slate roofs.", route=route("second"))
        assert "I like birch spoons." in json.dumps(received("second"))
        assert not received("first")
        assert facts()["I like slate roofs."] == "second"
        server.requests.clear()
        say(rpc, "I like tin cups.")
        assert "I like slate roofs." in json.dumps(received("first"))
        assert not received("second") and not received("second", judging=True)
        assert facts()["I like tin cups."] == "first"

        # No answer from the judge: nothing is kept, until that AI is asked
        # again, right before its next message. Another AI is never asked
        # instead, and once that has judged a later one, it's too late: what's
        # saved could undo a later correction or Forget.
        server.judge_fails = True
        say(rpc, "I like oat bread.")
        server.judge_fails = False
        server.requests.clear()
        say(rpc, "I like brick walls.", route=route("second"))
        time.sleep(1)
        assert "I like oat bread." not in facts() and "oat bread" not in json.dumps(received("second", judging=True))
        assert "oat bread" not in "".join(p.read_text() for p in (root / "memory").iterdir() if p.is_file() and p.name not in ("calls", "turns"))
        def saved(text):
            deadline = time.monotonic() + 10
            while text not in facts():
                assert time.monotonic() < deadline, f"never saved: {text}"
                time.sleep(.1)
            time.sleep(.5)

        say(rpc, "I like clay pots.")
        saved("I like clay pots.")
        assert "I like oat bread." not in facts(), "it was saved after a later one"
        server.judge_fails = True
        say(rpc, "I like rye bread.")
        say(rpc, "I like plum jam.")
        server.judge_fails = False
        say(rpc, "I like pine tables.")
        saved("I like pine tables.")
        assert list(facts())[-3:] == ["I like rye bread.", "I like plum jam.", "I like pine tables."]
        assert facts()["I like rye bread."] == "first"
        # The window's own changes to the list win too, and so does a message
        # that waits for another AI.
        meta = {"skink/provenance": dict(source="user_turn", chat_id="settings", at="2026-01-02T00:00:00Z", site=None, fragment=None)}
        # A "Forget ..." that waited is still done, but late.
        def late():
            return {f["content"]: f["late"] for f in json.loads(records.read_text())}

        for n, change in enumerate((("memory_forget", dict(id="m1")), ("memory_edit", dict(id="m1", content="I like soup.")), None)):
            server.judge_fails = True
            say(rpc, f"I like stew {n}.")
            say(rpc, f"Forget dish {n}.")
            deadline = time.monotonic() + 10
            while f"Forget dish {n}." not in (root / "memory/calls").read_text().split('["retain", ')[-1]:
                assert time.monotonic() < deadline, "it was never sent"
                time.sleep(.05)
            time.sleep(.5)
            if not change:
                say(rpc, "Forget the stew.", route=route("second"))
            server.judge_fails = False
            if change:
                assert "result" in rpc(CONTROL, action="call", name=change[0], arguments=change[1], _meta=meta)[0]
            say(rpc, f"I like bowl {n}.")
            saved(f"I like bowl {n}.")
            assert f"I like stew {n}." not in facts(), change
            assert late().get(f"Forget dish {n}.") is True and late()[f"I like bowl {n}."] is False, change
        # So does a change made while Skink still answers an earlier message.
        # A call that changes nothing doesn't count.
        for n, (name, given) in enumerate((("memory_forget", dict(id="m1")), ("memory_edit", dict(id="m1", content="I like soup.")),
                                           ("memory_restore", dict(id="m1")), ("memory_list", {}), ("memory_forget", dict(id="gone")),
                                           ("memory_edit", dict(id="gone", content="I like soup.")))):
            changed = given.get("id") == "m1"
            for text in (f"I like broth {n}.", f"Forget bread {n}."):
                server.chat_waits = 2
                sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
                server.requests.clear()
                rpc.write(id=3, method="session/prompt", params=dict(
                    sessionId=sid, prompt=[dict(type="text", text=text)], _meta=dict(skinkTyped=True)))
                deadline = time.monotonic() + 10
                while not received("first"):
                    assert time.monotonic() < deadline, "it was never answered"
                    time.sleep(.05)
                assert "result" in rpc(CONTROL, action="call", name=name, arguments=given, _meta=meta)[0]
                assert rpc.answered(3)[0]["result"]["stopReason"] == "end_turn"
                server.chat_waits = 0
            say(rpc, f"I like cups {n}.")
            saved(f"I like cups {n}.")
            assert (f"I like broth {n}." in facts()) != changed, name
            assert late().get(f"Forget bread {n}.") is changed, name
        # While it answers about nothing, everything waits.
        server.judge_fails = True
        outage = ["Forget the harp.", "I like flutes.", "I like bells.", "I like gongs.", "I like drums."]
        for text in outage:
            say(rpc, text)
            time.sleep(.7)
        assert not set(outage) & set(facts())
        server.judge_fails = False
        say(rpc, "I like lutes.")
        saved("I like lutes.")
        assert list(facts())[-6:] == [*outage, "I like lutes."] and not late()["Forget the harp."]
        # A question to another AI, which is nothing to keep, isn't newer.
        server.judge_fails = True
        say(rpc, "I like oboes.")
        server.judge_fails = False
        say(rpc, "Small talk?", route=route("second"))
        time.sleep(1)
        say(rpc, "I like horns.")
        saved("I like horns.")
        assert list(facts())[-2:] == ["I like oboes.", "I like horns."] and "Small talk?" not in facts()
        # None of these was given up. The late fact was, but the service gives
        # the same answer when nothing is lost, so nobody is told.
        assert losses(rpc) == 0
        # The service couldn't store it, and nobody asks again.
        say(rpc, "I like a full disk.")
        assert losses(rpc, 1) == 1 and "I like a full disk." not in facts()
        # One it never answers about, though it does about others, is given up.
        server.requests.clear()
        server.judge_skips = "I like glass beads."
        for text in ("I like glass beads.", "I like wax.", "I like silk.", "I like cork.", "I like felt."):
            say(rpc, text)
            deadline = time.monotonic() + 10
            while text != server.judge_skips and text not in facts():
                assert time.monotonic() < deadline, "it was never saved"
                time.sleep(.1)
            time.sleep(.5)
        server.judge_skips = None
        asked_about = [r for r in received("first", judging=True) if r["messages"][-1]["content"] == "I like glass beads."]
        assert len(asked_about) == 3 and "I like glass beads." not in facts(), len(asked_about)
        assert losses(rpc, 1) == 1

    # Only so many wait. The oldest goes for each that comes after that.
    with start("second") as rpc:
        server.judge_fails = True
        for n in range(100):
            say(rpc, f"I like number {n}.")
        assert losses(rpc) == 0
        say(rpc, "I like number 100.")
        assert losses(rpc, 1) == 1
        server.judge_fails = False

    # The local AI has the same memory, and what it's told goes in it too.
    checked_only()
    with start() as rpc:
        server.requests.clear()
        answer = say(rpc, "What do I like? SHOW")[1]
        assert "I like cork." in answer and "I like felt." in answer
        # It also sends what the last agent was closed with, in order and without
        # the one given up. That can take a while. This service refuses what's
        # late, unless it's a Forget.
        until(lambda: any(name == "retain" and given["content"] == "What do I like? SHOW" for name, given in called()),
              "what was left to be sent", 120)
        sent = [c[1]["content"] for c in called() if c[0] == "retain"]
        assert sent[-101:-1] == [f"I like number {n}." for n in range(1, 101)], sent[-103:]
        def wait_for_retain(text):
            until(lambda: any(name == "retain" and args["content"] == text for name, args in called()),
                  f"no retain for {text!r}")

        shelves = "I like cedar shelves. SHOW"
        say(rpc, shelves)
        # The previous question can still be saving when this reply comes back.
        # Read the flags only after this turn's own retain has reached memory.
        wait_for_retain(shelves)
        assert not server.requests
        flags = checked_only()
        assert flags == {("retain", False), ("recall", False)}, flags
        # One message goes online from the local AI's own agent.
        spoons = "Which spoons are mine?"
        say(rpc, spoons, route=route("first"))
        wait_for_retain(spoons)
        flags = checked_only()
        assert flags == {("retain", True), ("recall", True)}, flags
    with start("second") as rpc:
        say(rpc, "What shelves do I like?")
        assert "I like cedar shelves." in json.dumps(received("second"))

    # Once a chat has recalled something, a search asks before it leaves, with
    # an online AI too.
    with start("first") as rpc:
        pages = dict(name="pages", url=f"http://127.0.0.1:{server.server_port}/mcp",
                     headers=[dict(name="Authorization", value="Bearer fixture")])
        for typed, answer, asks, searches in ((False, "allow", 0, 1), (True, "deny", 1, 0), (True, "allow", 1, 1)):
            asked.clear(), server.searches.clear()
            answers[0] = answer
            sid = rpc("session/new", cwd="/", mcpServers=[pages])[0]["result"]["sessionId"]
            say(rpc, "Look it up.", typed=typed, sid=sid)
            assert (len(asked), len(server.searches)) == (asks, searches), (typed, answer, asked, server.searches)
    assert not list(root.glob("gateways/*/memory*"))

    # A window that doesn't say an online AI may have memory: one that tells
    # people it stays private. Only the local AI has it then, also when a
    # message goes online from the local AI's own agent.
    with start(allowed=None) as rpc:
        say(rpc, "I like pewter mugs.")
        assert "I like pewter mugs." in say(rpc, "What mugs do I like? SHOW")[1]
        server.requests.clear()
        before = facts()
        say(rpc, "Which mugs do I like?", route=route("first"))
        assert len(server.requests) == 1 and "pewter" not in json.dumps(server.requests), server.requests
        assert facts() == before
        say(rpc, "I like walnut bowls.")
        assert facts().keys() - before.keys() == {"I like walnut bowls."}
        server.requests.clear()
        denied = rpc(CONTROL, action="call", name="memory_forget", route=route("first"),
                     arguments=dict(id="m1", reason="No longer true"))[0]
        assert denied["result"] == dict(forgotten=True, reason_kept=False)
        assert not server.requests
    # Nor when it says no, nor for a client that isn't a window.
    for options in (dict(allowed=None), dict(allowed="0"), dict(mode="acp")):
        with start("first", **options) as rpc:
            server.requests.clear()
            before = facts()
            for control in (dict(action="connect"), dict(action="enable"),
                            dict(action="call", name="recall", arguments=dict(query="bowls"))):
                assert "error" in rpc(CONTROL, **control)[0], (options, control)
            say(rpc, "Which bowls do I like?")
            assert len(server.requests) == 1 and "walnut" not in json.dumps(server.requests), (options, server.requests)
            assert facts() == before

    starting = "memory of earlier chats isn't ready yet"
    # The window knows where the runtime will be before it is downloaded. An
    # enabled store may already contain memories from an earlier installation.
    installed = runtime.with_name("installed")
    question, known = "Which bowls do I like?", "I like walnut bowls."
    runtime.rename(installed)
    for excluded in (dict(allowed=None), dict(runtime_path=False)):
        with start("first", **excluded) as rpc:
            server.requests.clear()
            say(rpc, question)
            sent, = received("first")
            assert starting not in json.dumps(sent) and known not in json.dumps(sent), sent
    with start("first") as rpc:
        assert rpc(CONTROL, action="status")[0]["result"]["enabled"]
        # An absent runtime has no failure reason. The launcher doesn't send
        # the download status to the agent, so failure looks the same until
        # the runtime is installed. A service that fails to start is tested below.
        assert rpc(CONTROL, action="connect")[0]["error"].get("data") is None
        server.requests.clear()
        say(rpc, question)
        sent, = received("first")
        assert starting in sent["messages"][-1]["content"], sent
        assert known not in json.dumps(sent), sent
        server.requests.clear()
        say(rpc, question, typed=False)
        sent, = received("first")
        assert starting not in json.dumps(sent) and known not in json.dumps(sent)
        assert "result" in rpc(CONTROL, action="disable")[0]
        server.requests.clear()
        say(rpc, question)
        sent, = received("first")
        assert starting not in json.dumps(sent) and known not in json.dumps(sent)
        assert "result" in rpc(CONTROL, action="enable")[0]
        installed.rename(runtime)
        assert rpc(CONTROL, action="connect")[0]["result"]["tools"]
        server.requests.clear()
        say(rpc, question)
        sent, = received("first")
        assert known in json.dumps(sent) and starting not in json.dumps(sent), sent

    # Memory can take a minute to start. Messages go ahead meanwhile, and what
    # they said is saved afterwards, judged by the AI each was said to.
    slow = root / "memory/slow"
    slow.write_text("8")
    with start("first") as rpc:
        server.requests.clear()
        began = time.monotonic()
        rpc.write(id=2, method=CONTROL, params=dict(action="connect"))
        sid, _ = say(rpc, "I like maple trays.")
        say(rpc, "I like copper pans.", sid=sid, route=route("second"))
        assert time.monotonic() - began < 7, "messages waited for memory"
        for name in ("first", "second"):
            sent, = received(name)
            assert starting in sent["messages"][-1]["content"] and "Recalled" not in json.dumps(sent), sent
        assert not {"I like maple trays.", "I like copper pans."} & facts().keys()
        assert rpc.answered(2)[0]["result"]["tools"]
        deadline = time.monotonic() + 10
        while "I like copper pans." not in facts():
            assert time.monotonic() < deadline, facts()
            time.sleep(.1)
        assert (facts()["I like maple trays."], facts()["I like copper pans."]) == ("first", "second")
        server.requests.clear()
        say(rpc, "What pans do I like?")
        sent, = received("first")
        assert "I like copper pans." in json.dumps(sent) and starting not in json.dumps(sent)
        assert list(facts())[-1] == "What pans do I like?"

    # Once it has started, a question waits a little for what was typed before
    # then, or it would be answered from older memories alone.
    slow.unlink()
    startup, save = root / "memory/hold-start", root / "memory/hold-save"
    startup.touch()
    save.touch()
    with start("first") as rpc:
        server.requests.clear()
        say(rpc, "I like amber beads.")
        say(rpc, "I like silver rings.")
        startup.unlink()
        until(lambda: received("first", judging=True), "it was never judged")
        server.requests.clear()
        question = "What rings do I like?"
        sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
        rpc.write(id=3, method="session/prompt", params=dict(
            sessionId=sid, prompt=[dict(type="text", text=question)], _meta=dict(skinkTyped=True)))

        # Watch the lookup itself, not the chat and the later save of the question.
        def looked_up():
            return any(tool == "recall" and args.get("query") == question for tool, args in called())

        def check_wait():
            # Start observing only once the agent has echoed the question.
            try:
                time.sleep(1)
                assert not looked_up(), "it didn't wait for the earlier messages"
            finally:
                save.unlink()
            until(looked_up, "it kept waiting after the saves were released", seconds=5)

        assert rpc.answered(3, on_question=check_wait)[0]["result"]["stopReason"] == "end_turn"
        assert not save.exists(), "the agent never echoed the question"
        sent, = received("first")
        assert "I like silver rings." in json.dumps(sent), sent
    # When it can't start, the AI is told so once in each chat, and not that it's
    # starting. After that it only hears not to deny it. The window hears why.
    begin, cannot = "Begin by saying in one short sentence", "memories of earlier chats couldn't be opened"
    # A running service can discover damage during a lookup, without exiting.
    damaged = records.with_name("damaged")
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="connect")[0]
        damaged.touch()
        slow.write_text("0 fail 3")
        server.requests.clear()
        say(rpc, "Which cups?")
        assert begin in received("first")[0]["messages"][-1]["content"]
        assert rpc(CONTROL, action="connect")[0]["error"]["data"] == dict(reason="unreadable")
        damaged.unlink()
        slow.write_text("0")
        assert "result" in rpc(CONTROL, action="connect")[0]
    # A cancelled lookup can get its refusal after nobody is waiting for it.
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="connect")[0]
        damaged.touch()
        slow.write_text("0 fail 3")
        held = records.with_name("hold-read")
        held.touch()
        before = len(called())
        sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
        rpc.write(id=3, method="session/prompt", params=dict(
            sessionId=sid, prompt=[dict(type="text", text="Which cups?")], _meta=dict(skinkTyped=True)))
        until(lambda: len(called()) > before, "no lookup")
        rpc.write(method="session/cancel", params=dict(sessionId=sid))
        assert rpc.answered(3)[0]["result"]["stopReason"] == "cancelled"
        held.unlink()
        until(lambda: rpc(CONTROL, action="connect")[0].get("error", {}).get("data") == dict(reason="unreadable"),
              "the cached tools still say the store works")
        damaged.unlink()
    for code, reason in ((3, "unreadable"), (1, "start")):
        slow.write_text(f"3 fail {code}")
        with start("first") as rpc:
            assert rpc(CONTROL, action="connect")[0]["error"]["data"] == dict(reason=reason)
            server.requests.clear()
            began = time.monotonic()
            sid, _ = say(rpc, "What mugs do I like?")
            say(rpc, "And bowls?", sid=sid)
            say(rpc, "Which spoons?" + "a" * 1001)
            assert time.monotonic() - began < 4, "messages waited for memory"
            first, second, other = [sent["messages"][-1]["content"] for sent in received("first")]
            assert all(cannot in text and starting not in text for text in (first, second, other))
            assert begin in first and begin in other and begin not in second, (first, second, other)
            for text in (first, second, other):
                assert "can't save that change right now" in text
                assert "Never say or imply that you noted it" in text
            # A browser receipt isn't a model reply. The next question still
            # needs the first warning, but not the question after that.
            server.requests.clear()
            server.searches.clear()
            sid = rpc("session/new", cwd="/", mcpServers=[pages])[0]["result"]["sessionId"]
            say(rpc, "Open https://example.org/", sid=sid)
            assert server.searches and not received("first"), server.searches
            say(rpc, "Which mugs?", sid=sid)
            assert begin in received("first")[-1]["messages"][-1]["content"], "browser receipt consumed the warning"
            say(rpc, "Which bowls?", sid=sid)
            assert begin not in received("first")[-1]["messages"][-1]["content"]
            # An AI that leaves it out is asked again.
            server.obeys = False
            sid, _ = say(rpc, "Which plates?")
            server.obeys = True
            for due in (True, False):
                say(rpc, "Which trays?", sid=sid)
                assert (begin in received("first")[-1]["messages"][-1]["content"]) == due, due
            # One that was stopped before its answer never said it.
            server.requests.clear()
            server.chat_waits = 2
            sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
            rpc.write(id=3, method="session/prompt", params=dict(
                sessionId=sid, prompt=[dict(type="text", text="Which forks?")], _meta=dict(skinkTyped=True)))
            deadline = time.monotonic() + 10
            while not received("first"):
                assert time.monotonic() < deadline, "it was never asked"
                time.sleep(.05)
            rpc.write(method="session/cancel", params=dict(sessionId=sid))
            assert rpc.answered(3)[0]["result"]["stopReason"] == "cancelled"
            server.chat_waits = 0
            say(rpc, "Which knives?", sid=sid)
            assert begin in received("first")[-1]["messages"][-1]["content"]
            # Once it works again, nobody hears of it.
            slow.write_text("0")
            assert rpc(CONTROL, action="connect")[0]["result"]["tools"]
            server.requests.clear()
            say(rpc, "Which spoons do I like?", sid=sid)
            assert cannot not in received("first")[0]["messages"][-1]["content"]

    # It doesn't wait for one that doesn't start.
    slow.write_text("0 fail")
    with start("first") as rpc:
        server.judge_waits = 2
        say(rpc, "I like opal rings.")
        began = time.monotonic()
        say(rpc, "Which opal rings do I like?")
        assert time.monotonic() - began < 4, "it waited for nothing"
        # Then the download is there, and what was typed meanwhile is saved.
        slow.write_text("0")
        assert rpc(CONTROL, action="connect")[0]["result"]["tools"]
        deadline = time.monotonic() + 10
        while not received("first", judging=True):
            assert time.monotonic() < deadline, "it was never judged"
            time.sleep(.05)
        server.requests.clear()
        say(rpc, "Which rings are opal?")
        sent, = received("first")
        assert "I like opal rings." in json.dumps(sent), sent
    slow.write_text("4")
    # Not for long, not after Stop, and not again for the same ones.
    with start("first") as rpc:
        server.requests.clear()
        server.judge_waits = 25
        say(rpc, "I like jade pins.")
        deadline = time.monotonic() + 10
        while not received("first", judging=True):
            assert time.monotonic() < deadline, "it was never judged"
            time.sleep(.05)
        sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
        server.requests.clear()
        rpc.write(id=3, method="session/prompt", params=dict(
            sessionId=sid, prompt=[dict(type="text", text="What pins do I like?")], _meta=dict(skinkTyped=True)))
        time.sleep(1)
        assert not received("first"), "it didn't wait"
        began = time.monotonic()
        rpc.write(method="session/cancel", params=dict(sessionId=sid))
        assert rpc.answered(3)[0]["result"]["stopReason"] == "cancelled"
        assert time.monotonic() - began < 1 and not received("first")
        for least, most in ((7, 10), (0, 2)):
            began = time.monotonic()
            say(rpc, "Which pins do I like?")
            assert least <= time.monotonic() - began < most, time.monotonic() - began
    server.judge_waits = 0

    # Nor do messages wait for the window's own requests to memory, which are
    # done in turn, or for a slow judge.
    slow.write_text("5")
    with start("first") as rpc:
        sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
        recall = dict(action="call", name="recall", arguments=dict(query="mugs"))
        rpc.write(id=2, method=CONTROL, params=recall)
        assert rpc(CONTROL, action="status")[0]["result"]["enabled"]
        began = time.monotonic()
        say(rpc, "I like enamel mugs.", sid=sid)
        assert time.monotonic() - began < 4
        assert "I like enamel mugs." not in json.dumps(rpc.answered(2)[0]["result"])
    slow.write_text("3")
    with start("first") as rpc:
        server.judge_waits = 6
        say(rpc, "I like linen cloths.")
        deadline = time.monotonic() + 10
        while "linen" not in json.dumps(received("first", judging=True)):
            assert time.monotonic() < deadline, "it was never judged"
            time.sleep(.1)
        began = time.monotonic()
        rpc.write(id=2, method=CONTROL, params=recall)
        assert rpc(CONTROL, action="status")[0]["result"]["enabled"]
        say(rpc, "What cloths do I like?", typed=False)
        assert time.monotonic() - began < 1
        assert "I like linen cloths." in json.dumps(rpc.answered(2)[0]["result"])
        assert time.monotonic() - began > 1, "the judge was too quick to show anything"
    server.judge_waits = 0
    # A request that's waiting is answered when memory is turned off.
    slow.write_text("60")
    with start("first") as rpc:
        rpc.write(id=2, method=CONTROL, params=recall)
        began = time.monotonic()
        assert "result" in rpc(CONTROL, action="disable")[0]
        assert "error" in rpc.answered(2)[0] and "error" in rpc(CONTROL, **recall)[0]
        assert "result" in rpc(CONTROL, action="enable")[0]
        rpc.write(id=3, method=CONTROL, params=recall)
        assert rpc(CONTROL, action="status")[0]["result"]["enabled"]
    assert time.monotonic() - began < 5, "closing waited for memory"

    # A save or a call of the window's never makes a message wait or fail, and
    # page guides go first, in the order they were asked for.
    def canceller(rpc):
        def cancel(text, wait=.5, **params):
            """Says it, and cancels that a moment later."""
            sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
            rpc.write(id=3, method="_skink/prompt" if params else "session/prompt",
                      params=dict(sessionId=sid, prompt=[dict(type="text", text=text)],
                                  _meta=dict(skinkTyped=True), **params))
            wait() if callable(wait) else time.sleep(wait)
            began = time.monotonic()
            rpc.write(method="session/cancel", params=dict(sessionId=sid))
            reply = rpc.answered(3)[0]["result"]["stopReason"]
            assert time.monotonic() - began < 3
            return reply
        return cancel

    guides = ["map_delete", "map_get", "site_tool_delete", "site_tool_get"]
    slow.write_text("3")
    with start("first") as rpc:
        (root / "memory/calls").unlink()
        rpc.write(id=10, method=CONTROL, params=recall)
        for n, name in enumerate(guides):
            rpc.write(id=11 + n, method=CONTROL, params=dict(action="call", name=name, arguments=dict(origin="https://a.example")))
        for n in range(5):
            assert "result" in rpc.answered(10 + n)[0]
        assert [name for name, _ in called()] == [*guides, "recall"]
        # The service is idle now, and a save of the window's is slow.
        server.judge_waits = 3
        hats = dict(source="user_turn", chat_id="a", at="2026-01-01T00:00:00Z", site=None, fragment=None)
        rpc.write(id=2, method=CONTROL, params=dict(action="call", name="retain", arguments=dict(content="I like felt hats."),
                                                    _meta={"skink/provenance": hats}))
        until(lambda: ["retain", {"content": "I like felt hats."}] in called(), "it was never saved")
        began = time.monotonic()
        say(rpc, "What hats do I like?", typed=False)
        assert "result" in rpc(CONTROL, action="enable")[0]
        assert time.monotonic() - began < 1
        recalls = "Recalled memories from earlier chats"
        # A message gets its memories while that save is being judged.
        server.requests.clear()
        say(rpc, "Which spoons?")
        assert "I like felt hats." not in facts(), "it waited for the save"
        assert recalls in json.dumps(received("first"))
        assert "result" in rpc.answered(2)[0]
        server.judge_waits = 0
        until(lambda: "Which spoons?" in facts(), "it was never saved")
        slow.write_text("60")  # should the service end below, it isn't back in time

        cancel = canceller(rpc)

        def remembers():
            server.requests.clear()
            say(rpc, "Which spoons?")
            assert recalls in json.dumps(received("first")), "the service ended"

        # Cancelling a message ends its own lookup, or its wait for the
        # window, and not the service. Its AI is never asked.
        server.requests.clear()
        assert cancel("Look slowly.") == "cancelled" and not received("first")
        remembers()
        ignored.append(True)
        server.requests.clear()
        assert cancel("Which spoons?") == "cancelled" and not received("first")
        ignored.clear()
        remembers()
        # A lookup that's too slow: the AI is told, and not that it's starting.
        server.requests.clear()
        say(rpc, "Take it slowly.")
        told = json.dumps(received("first"))
        assert "didn't answer in time" in told and "still starting" not in told
        assert recalls not in told
        remembers()
        # Cancelled while it's being judged: nothing is saved of it yet. The
        # next one is judged by its own AI only, and is newer once it's saved.
        server.requests.clear()
        server.judge_waits = 3
        cancel("I like tin whistles.", lambda: until(lambda: received("first", judging=True), "never judged"))
        server.judge_waits = 0
        say(rpc, "I like linen.", route=route("second"))
        until(lambda: "I like linen." in facts(), "the next one was never saved")
        assert facts()["I like linen."] == "second"
        assert "tin whistles" not in json.dumps(received("second", judging=True))
        remembers()
        assert "I like tin whistles." not in facts()
        # The window's list doesn't wait for the AI after that, and with the same
        # AI, both are saved in order. So is a "Forget ...".
        for text in ("I like tin drums.", "Forget the drums."):
            time.sleep(1)  # for what's still being saved
            server.requests.clear()
            server.judge_waits = 3
            cancel(text, lambda: until(lambda: received("first", judging=True), "never judged"))
            began = time.monotonic()
            assert "result" in rpc(CONTROL, action="call", name="memory_list", arguments={})[0]
            assert time.monotonic() - began < 1, "the list waited"
            server.judge_waits = 0
            say(rpc, f"I like jute. {text}")
            until(lambda: f"I like jute. {text}" in facts(), "the next one was never saved")
            assert list(facts())[-2:] == [text, f"I like jute. {text}"]
        # Cancelled once its AI has judged it: the service saves it all the
        # same. It goes again only as late, which does what it asks to forget.
        for text in ("I like to compare maps.", "Forget to compare globes."):
            server.requests.clear()
            cancel(text, lambda: until(lambda: len(received("first", judging=True)) == 2, "never compared"))
            until(lambda: text in facts(), "the service dropped it")
            say(rpc, f"I like twine. {text}")
            until(lambda: f"I like twine. {text}" in facts(), "the next one was never saved")
            assert called().count(["retain", {"content": text}]) == 1, "it was sent twice"
            assert called().count(["retain", {"content": text, "late": True}]) == 1

    # A service that ends is started again for what's left.
    slow.write_text("3")
    with start("first") as rpc:
        for text in ("I like jade rings.", "This will crash it.", "I like onyx pins."):
            say(rpc, text)
        slow.unlink()
        until(lambda: "I like onyx pins." in facts(), "what came after it was lost")
        assert "I like jade rings." in facts() and "This will crash it." not in facts()

    # It ends after it saved one, and before it says so: that isn't sent again,
    # nor is anything from before the agent itself was started again.
    with start("first") as rpc:
        sent = lambda text: called().count(["retain", {"content": text}])
        say(rpc, "The line went quiet.")
        say(rpc, "I like opal.")
        until(lambda: "I like opal." in facts(), "what came after it was lost")
        assert "The line went quiet." in facts() and sent("The line went quiet.") == 1
        assert called().count(["retain", {"content": "The line went quiet.", "late": True}]) == 1
        server.judge_fails = True
        say(rpc, "I like amber.")
        until(lambda: sent("I like amber.") == 1, "it was never sent")
        time.sleep(.5)
        server.judge_fails = False
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="connect")[0]
        say(rpc, "I like pearls.")
        until(lambda: "I like pearls." in facts(), "it was never saved")
        assert sent("I like amber.") == 1 and "I like amber." not in facts()

    # Each message has a random ID, and keeps it however often it's sent, so
    # that the service can tell it from the same words said again.
    sends = {}
    for line in (root / "memory/turns").read_text().splitlines():
        text, turn = json.loads(line)
        if text in ("I like felt hats.", "I like wool hats."):
            assert turn is None  # the window's own call, passed on as it came
            continue
        assert re.fullmatch("[0-9a-f]{32}", turn or ""), (text, turn)
        sends.setdefault(text, []).append(turn)
    for text in ("The line went quiet.", "I like to compare maps.", "Forget to compare globes."):
        assert len(sends[text]) == 2 and len(set(sends[text])) == 1, sends[text]
    owners = {turn: text for text, turns in sends.items() for turn in turns}
    assert len(owners) == sum(len(set(turns)) for turns in sends.values()), "two messages share an ID"
    with start("first") as rpc:
        for n in (1, 2):
            say(rpc, "I like jet beads.")
            until(lambda: sent("I like jet beads.") == n, "it was never sent")
    said = [turn for text, turn in map(json.loads, (root / "memory/turns").read_text().splitlines()) if "jet beads" in text]
    assert len(set(said)) == 2, "said twice, it's two messages"

    # A service that doesn't know of late messages isn't sent any.
    # What is isn't sent at all then.
    (root / "memory/old").touch()
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="connect")[0]
        server.judge_fails = True
        say(rpc, "I like quartz.")
        until(lambda: sent("I like quartz.") == 1, "it was never sent")
        time.sleep(.5)
        server.judge_fails = False
        assert "result" in rpc(CONTROL, action="call", name="memory_forget", arguments=dict(id="m1"))[0]
        say(rpc, "I like agate.")
        until(lambda: "I like agate." in facts(), "it was never saved")
        assert "I like quartz." not in facts() and sent("I like quartz.") == 1
        assert losses(rpc, 1) == 1
    (root / "memory/old").unlink()

    # It ends while a save waits for a cancelled one's place, or while nobody
    # is calling. What it never saw is saved by the next one.
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="connect")[0]
        cancel = canceller(rpc)
        server.requests.clear()
        server.judge_waits = 3
        cancel("I like to hang up.", lambda: until(lambda: received("first", judging=True), "never judged"))
        server.judge_waits = 0
        say(rpc, "I like silver bells.")
        until(lambda: "I like silver bells." in facts(), "a save that waited was lost")
        assert "I like to hang up." not in facts()
        long = "I like brass bells. " + "And more of them. " * 60
        assert cancel("Please vanish.") == "cancelled"
        time.sleep(2)
        say(rpc, long)
        until(lambda: long in facts(), "a save for a service that had ended was lost")
        # The AI hears that memory is starting again, and not nothing.
        assert cancel("Please vanish.") == "cancelled"
        time.sleep(2)
        slow.write_text("5")
        server.requests.clear()
        say(rpc, "Which bells?")
        assert starting in json.dumps(received("first"))
        slow.unlink()

    # The person's own list of what Skink remembers. Only the window can see it
    # or change it: no AI is offered these or told of them. The AI in use is asked
    # about the new words of an edit and the reason for a forget, and nothing else.
    slow.unlink(missing_ok=True)
    now = dict(source="user_turn", chat_id="settings", at="2026-01-02T00:00:00Z", site=None, fragment=None)
    listing = [("memory_list", dict(query="hats", limit=2)), ("memory_edit", dict(id="m1", content="I like straw hats.")),
               ("memory_restore", dict(id="m1"))]
    for online in ("first", None):
        with start(online) as rpc:
            assert "result" in rpc(CONTROL, action="connect")[0]
            server.requests.clear()
            checked_only()  # what earlier checks left is none of these
            selected = route(online) if online else "local"
            for name, arguments in listing:
                meta = {"skink/provenance": now} if name == "memory_edit" else {}
                reply = rpc(CONTROL, action="call", name=name, arguments=arguments, _meta=meta,
                            **({"route": selected} if name == "memory_edit" else {}))[0]
                looked = dict(checked=True) if name == "memory_edit" else {}
                assert {k: v for k, v in reply.get("result", {}).items() if k not in ("memory", "forgotten")} == dict(did=name, given=arguments, meta=meta, **looked), (online, reply)
            asked = [r["messages"][-1]["content"] for r in received("first", judging=True)]
            assert len(server.requests) == len(asked) and asked == (["I like straw hats."] if online else []), asked
            assert ("memory_edit", bool(online)) in checked_only()

            def forget(key="m1", via=selected, **args):
                return rpc(CONTROL, action="call", name="memory_forget", arguments=dict(id=key, **args),
                           _meta={}, **({"route": via} if via else {}))[0]["result"]

            server.requests.clear()
            reason = "é" * 300
            assert forget(reason=reason) == dict(forgotten=True, reason_kept=True)
            assert checked_only() == {("memory_forget", bool(online))}
            assert [r["messages"][-1]["content"] for r in received("first", judging=True)] == ([reason] if online else [])
            server.requests.clear()
            assert forget("unchecked", reason="Old entry") == dict(forgotten=True, reason_kept=not online)
            assert forget("gone", reason="Already gone") == dict(forgotten=False)
            checked_only()
            for args in ({}, {"reason": ""}, {"reason": " \t\n\u3000"}):
                assert forget(**args) == dict(forgotten=True)
                assert called()[-1] == ["memory_forget", {"id": "m1"}]
                assert checked_only() == {("memory_forget", False)}
            assert not server.requests

            # The window can change AI without restarting the agent. Neither
            # a missing route nor a failed local load may use the startup AI.
            edit = dict(action="call", name="memory_edit", arguments=listing[1][1], _meta={"skink/provenance": now})
            for via in (None, {"model": "missing"}, "local", route("second")):
                remote = via == route("second")
                available = remote or (via == "local" and not online)
                assert forget(via=via, reason="New check") == dict(forgotten=True, reason_kept=available)
                assert rpc(CONTROL, **edit, **({"route": via} if via else {}))[0]["result"]["checked"] == available
                assert [name for name, _ in server.requests] == (["second", "second"] if remote else [])
                server.requests.clear()
            assert forget("unchecked", via=route("second"), reason="Old entry") == dict(forgotten=True, reason_kept=False)
            assert not server.requests
            if online:
                # Without an answer it's saved all the same, and a slow one
                # doesn't end the service.
                edit["route"] = selected
                server.judge_fails = True
                assert rpc(CONTROL, **edit)[0]["result"]["checked"] is False
                assert forget(reason="I lost them.") == dict(forgotten=True, reason_kept=False)
                server.judge_fails = False
                server.judge_waits = 6
                assert rpc(CONTROL, **edit)[0]["result"]["checked"] is True
                assert forget(reason="I lost them.") == dict(forgotten=True, reason_kept=True)
                server.judge_waits = 0
                server.requests.clear()
            assert "error" in rpc(CONTROL, action="call", name="consolidate", arguments={})[0]
            if online:
                pages = dict(name="pages", url=f"http://127.0.0.1:{server.server_port}/mcp",
                             headers=[dict(name="Authorization", value="Bearer fixture")])
                sid = rpc("session/new", cwd="/", mcpServers=[pages])[0]["result"]["sessionId"]
                say(rpc, "What is on my list?", sid=sid)
                sent, = received(online)
                assert "pages__web_search" in json.dumps(sent["tools"]), sent
                assert "memory_forget" not in json.dumps(sent)
                assert not any(name in json.dumps(sent) for name, _ in listing), sent
    # In turn: forgetting something comes after a save asked for before it, so
    # that save can't bring it back.
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="connect")[0]
        (root / "memory/calls").write_text("")
        slow_save = dict(action="call", name="retain", arguments=dict(content="I like wool hats."),
                         _meta={"skink/provenance": now})
        server.judge_waits = 2
        rpc.write(id=2, method=CONTROL, params=recall)
        rpc.write(id=3, method=CONTROL, params=slow_save)
        rpc.write(id=4, method=CONTROL, params=dict(action="call", name="memory_forget", arguments=dict(id="m1")))
        # Read meanwhile: a pipe on Windows holds less than these answers, and
        # the agent would wait for room.
        replies = []
        reader = threading.Thread(target=lambda: replies.extend(rpc.answered(n)[0] for n in (2, 3, 4)), daemon=True)
        reader.start()
        # The service does calls side by side, so the save has to be done, and
        # not only sent, by the time the other arrives.
        until(lambda: "memory_forget" in [name for name, _ in called()], "it was never forgotten")
        assert "I like wool hats." in facts(), "it didn't wait for the save"
        server.judge_waits = 0
        reader.join(10)
        assert len(replies) == 3 and all("result" in reply for reply in replies), replies
        assert [name for name, _ in called()] == ["recall", "retain", "memory_forget"]

    # What the user said in a chat stays out of a site's map, also when the
    # chat is deleted before the map is saved.
    slow.write_text("4")
    with start("first") as rpc:
        rpc("session/new", cwd="/", mcpServers=[])
        sid, _ = say(rpc, "I live at Quillfeather Lodge.")
        body = dict(version=1, sections=[dict(id="s", title="Results", url="/search/site/quillfeather")])
        rpc.write(id=2, method=CONTROL, params=dict(action="call", name="map_put", arguments=dict(origin="https://a.example", body=body),
                                                    _meta={"skink/provenance": dict(chat_id=sid)}))
        rpc("session/new", cwd="/", mcpServers=[])
        assert "result" in rpc("session/delete", sessionId=sid)[0]
        assert "result" in rpc.answered(2)[0]
        saved = [arguments for name, arguments in called() if name == "map_put"]
        assert "/search/site/{value}" in json.dumps(saved) and "quillfeather" not in json.dumps(saved), saved

    # Turned off, or the window closed, while it's starting: neither waits.
    slow.write_text("60")
    with start("first") as rpc:
        rpc.write(id=2, method=CONTROL, params=dict(action="connect"))
        say(rpc, "I like zinc jugs.")
        began = time.monotonic()
        assert "result" in rpc(CONTROL, action="disable")[0]
        assert "error" in rpc.answered(2)[0]
        assert "result" in rpc(CONTROL, action="enable")[0]
        rpc.write(id=3, method=CONTROL, params=dict(action="connect"))
        assert rpc(CONTROL, action="status")[0]["result"]["enabled"]
        assert time.monotonic() - began < 5
    assert time.monotonic() - began < 10 and "I like zinc jugs." not in facts()

    # Asked for while a start that will fail is under way, as when a person
    # tries again: it gets a start of its own.
    slow.write_text("2 fails")
    with start("first") as rpc:
        rpc.write(id=2, method=CONTROL, params=dict(action="connect"))
        time.sleep(1)
        slow.unlink()
        assert "result" in rpc(CONTROL, action="connect")[0]
        assert "result" in rpc.answered(2)[0]

    # It can't start: said so, and chats go on.
    slow.write_text("not a number")
    with start("first") as rpc:
        server.requests.clear()
        assert "error" in rpc(CONTROL, action="connect")[0]
        say(rpc, "I like glass bowls.")
        assert starting not in json.dumps(received("first"))

    # A message that waits because no worker could be started for it isn't
    # overtaken by a later one, which would make it too late to save. Asking for
    # the service again is enough to save it.
    slow.unlink()
    blocked = Path(tmp) / "no-worker"
    os.environ["SKINK_TEST_MEMORY_THREAD"] = str(blocked)
    for tree, then in (("ash", "say more"), ("yew", "connect")):
        with start("first") as rpc:
            assert "result" in rpc(CONTROL, action="enable")[0]
            assert "result" in rpc(CONTROL, action="connect")[0]
            held = root / "memory/hold-save"  # the service stays busy with a stopped save
            held.touch()
            server.judge_waits = 2
            server.requests.clear()
            sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
            rpc.write(id=3, method="session/prompt", params=dict(
                sessionId=sid, prompt=[dict(type="text", text="I like stopped clocks.")], _meta=dict(skinkTyped=True)))
            until(lambda: received("first", judging=True), "it was never judged")
            rpc.write(method="session/cancel", params=dict(sessionId=sid))
            rpc.answered(3)
            blocked.touch()
            waits = f"I like {tree} trees."
            say(rpc, waits, route=route("second"))
            blocked.unlink()
            server.judge_waits = 0
            held.unlink()
            time.sleep(1)  # the service is done with it
            assert not records.exists() or waits not in facts()
            if then == "connect":
                assert "result" in rpc(CONTROL, action="connect")[0]
                until(lambda: records.exists() and waits in facts(), "it was never saved")
                continue
            longer = "I like elm trees. " * 60  # too long to look anything up for
            say(rpc, longer, route=route("second"))
            until(lambda: records.exists() and waits in facts() and longer.strip() in {f.strip() for f in facts()},
                  "the one that waited was lost")
            assert [f[:10] for f in facts()][-2:] == [waits[:10], longer[:10]], [f[:20] for f in facts()][-3:]
    del os.environ["SKINK_TEST_MEMORY_THREAD"]
