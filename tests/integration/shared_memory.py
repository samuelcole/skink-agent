"""One memory for every AI: local and online ones save to it, use it and judge for it."""
import json
import os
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
# the message as typed when no model answers.
SERVICE = '''
import json, sys, time
from pathlib import Path
slow = Path(sys.argv[sys.argv.index("--storage") + 1]) / "slow"
if slow.exists():
    time.sleep(float(slow.read_text()))
records = Path(sys.argv[sys.argv.index("--storage") + 1]) / "records"
facts = json.loads(records.read_text()) if records.exists() else []
def send(**message):
    print(json.dumps(dict(jsonrpc="2.0", **message)), flush=True)
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    result = {}
    if req["method"] == "tools/list":
        result = {"tools": [{"name": n} for n in ["retain", "recall", "delete", "consolidate"]]}
    elif req["method"] == "tools/call":
        p = req["params"]
        if p["name"] == "retain":
            text = p["arguments"]["content"]
            send(id="judge", method="sampling/createMessage", params=dict(
                systemPrompt="Is this a memory?",
                messages=[dict(role="user", content=dict(type="text", text=text))]))
            reply = json.loads(sys.stdin.readline())
            judged = reply["result"]["content"]["text"] if "result" in reply else "nobody"
            facts.append(dict(content=text, judged=judged,
                              provenance=p["_meta"]["skink/provenance"]))
            records.write_text(json.dumps(facts))
        result = {"structuredContent": {"memories": [
            dict(content=f["content"], provenance=f["provenance"]) for f in reversed(facts)]}}
    send(id=req["id"], result=result)
'''


class Online(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/mcp":
            return self.pages(request)
        name = self.path.split("/")[1]
        assert self.headers["Authorization"] == "Bearer key-" + name
        self.server.requests.append((name, request))
        judging = request["messages"][0]["content"] == JUDGE
        if judging:
            time.sleep(self.server.judge_waits)
        if judging and self.server.judge_fails:
            self.send_response(503)
            self.end_headers()
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        delta, reason = {"content": name if judging else "OK"}, "stop"
        last = request["messages"][-1]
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
    server.requests, server.judge_fails, server.judge_waits, server.searches = [], False, 0, []
    asked, answers = [], ["allow"]
    root, runtime = Path(tmp) / "store", Path(tmp) / "runtime"
    make_runtime(runtime, SERVICE)
    records = root / "memory/records"

    def route(name):
        return dict(api=f"http://127.0.0.1:{server.server_port}/{name}/v1",
                    model="stand-in", key="key-" + name)

    @contextmanager
    def start(online=None, allowed="1", mode="gecko"):
        """The local AI, or the online one named. allowed: the window says
        that online AIs may be given what Skink remembers."""
        env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(runtime))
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

            def answered(wanted):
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
                    if msg.get("method") == "_skink/recalled":
                        write(id=msg["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
                    if msg.get("method") == "session/request_permission":
                        asked.append(msg["params"]["toolCall"]["title"])
                        write(id=msg["id"], result=dict(outcome=dict(outcome="selected", optionId=answers[0])))
                    update = msg.get("params", {}).get("update", {})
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

    def say(rpc, text, typed=True, sid=None, **params):
        sid = sid or rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
        reply, answer = rpc("_skink/prompt" if "route" in params else "session/prompt",
                            sessionId=sid, prompt=[dict(type="text", text=text)],
                            _meta=dict(skinkTyped=typed), **params)
        assert reply.get("result", {}).get("stopReason") == "end_turn", reply
        return sid, answer

    def facts():
        return {f["content"]: f["judged"] for f in json.loads(records.read_text())}

    def received(name, judging=False):
        """What this server got since the last look, as chat or as judge."""
        return [r for n, r in server.requests
                if n == name and (r["messages"][0]["content"] == JUDGE) == judging]

    # A person who has only ever used an online AI.
    with start("first") as rpc:
        assert "result" in rpc(CONTROL, action="enable")[0]
        assert "result" in rpc(CONTROL, action="connect")[0]
        say(rpc, "I like birch spoons.")
        assert facts() == {"I like birch spoons.": "first"}
        judged, = received("first", judging=True)
        assert [m["content"] for m in judged["messages"]] == [JUDGE, "I like birch spoons."]
        assert not judged.get("tools")
        # Words nobody typed are neither saved nor looked up.
        server.requests.clear()
        say(rpc, "A page said this.", typed=False)
        assert len(facts()) == 1 and "birch" not in json.dumps(received("first"))
        assert not received("first", judging=True)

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

        # No answer from the judge: the service's own rules decide.
        server.judge_fails = True
        say(rpc, "I like oat bread.")
        server.judge_fails = False
        assert facts()["I like oat bread."] == "nobody"

    # The local AI has the same memory, and what it's told goes in it too.
    with start() as rpc:
        server.requests.clear()
        answer = say(rpc, "What do I like? SHOW")[1]
        assert "I like birch spoons." in answer and "I like slate roofs." in answer
        say(rpc, "I like cedar shelves. SHOW")
        assert not server.requests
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

    # Memory can take a minute to start. Messages go ahead meanwhile, and what
    # they said is saved afterwards, judged by the AI each was said to.
    slow, starting = root / "memory/slow", "memory of earlier chats isn't ready yet"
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

    # It can't start: said so, and chats go on.
    slow.write_text("not a number")
    with start("first") as rpc:
        server.requests.clear()
        assert "error" in rpc(CONTROL, action="connect")[0]
        say(rpc, "I like glass bowls.")
        assert starting not in json.dumps(received("first"))
