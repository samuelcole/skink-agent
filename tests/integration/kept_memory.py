"""What Skink hasn't saved to memory when it closes is saved the next time."""
import json
import os
import stat
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from memory_runtime import make_runtime

agent, scripted = sys.argv[1:3]
CONTROL = "_skink/memory"
JUDGE = "Is this a memory?"

# Asks its client's model about each message, as skink-memory does. "Forget X."
# hides what mentions X from lookups, but nothing typed after it. A late message
# only does what it asks to forget.
SERVICE = '''
import json, queue, sys, threading, time
from pathlib import Path
home = Path(sys.argv[sys.argv.index("--storage") + 1])
if (home / "slow").exists():
    time.sleep(float((home / "slow").read_text()))
records = home / "records"
facts = json.loads(records.read_text()) if records.exists() else []
out, writes, answers = threading.Lock(), threading.Lock(), {}
def send(**message):
    with out:
        print(json.dumps(dict(jsonrpc="2.0", **message)), flush=True)
def call(req):
    p = req["params"]
    if p["name"] == "retain":
        text, late = p["arguments"]["content"], p["arguments"].get("late", False)
        turn = p["_meta"].get("skink/turn_id")
        with writes:
            if turn and any(f["turn"] == turn for f in facts):  # it had this one before
                return send(id=req["id"], result=dict(structuredContent=dict(stored=True)))
            asked = f"judge {req['id']}"
            answers[asked] = queue.Queue()
            send(id=asked, method="sampling/createMessage", params=dict(
                systemPrompt="Is this a memory?",
                messages=[dict(role="user", content=dict(type="text", text=text))]))
            reply = answers[asked].get()
            if (home / 'die-before-save').exists():
                import os
                os._exit(77)
            if (home / "write-failed").exists():
                return send(id=req["id"], result=dict(structuredContent=dict(
                    stored=False, reason="The memory couldn't be saved.")))
            if (home / "provisional").exists():
                return send(id=req["id"], result=dict(structuredContent=dict(
                    stored=False, forgot=True, reason="Not judged yet: only the forget was applied.")))
            if "result" not in reply:
                return send(id=req["id"], result=dict(structuredContent=dict(
                    stored=False, reason="Not judged yet: no model answered.")))
            if late and not text.startswith("Forget"):
                return send(id=req["id"], result=dict(structuredContent=dict(stored=False, reason="Too late: newer.")))
            facts.append(dict(content=text, turn=turn, late=late, judged=reply["result"]["content"]["text"],
                              provenance=p["_meta"]["skink/provenance"]))
            fresh = records.with_name("records.new")
            fresh.write_text(json.dumps(facts))
            fresh.replace(records)
            if "linger" in text and sum(f["content"] == text for f in facts) == 1:
                time.sleep(8)
    typed = lambda f: f["provenance"]["at"]
    gone = [(f["content"][7:].rstrip("."), typed(f)) for f in facts if f["content"].startswith("Forget ")]
    send(id=req["id"], result={"structuredContent": {"memories": [
        dict(content=f["content"], provenance=f["provenance"]) for f in reversed(facts)
        if not any(who in f["content"] and typed(f) < at for who, at in gone)]}})
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if "method" not in req:
        answers[req["id"]].put(req)
    elif req["method"] == "tools/call":
        threading.Thread(target=call, args=(req,), daemon=True).start()
    else:
        send(id=req["id"], result={"tools": [
            {"name": n, "inputSchema": {"properties": {"late": {}} if n == "retain" else {}},
             **({"_meta": {"skink/turn_id": True}} if n == "retain" else {})}
            for n in ["retain", "recall", "delete", "consolidate"]]})
'''


class Online(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        name = self.path.split("/")[1]
        judging = request["messages"][0]["content"] == JUDGE
        self.server.requests.append((name, judging, json.dumps(request)))
        time.sleep(self.server.judge_waits if judging else self.server.chat_waits)
        try:
            if self.server.judge_fails if judging else self.server.chat_fails:
                self.send_response(503 if judging else 401)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            chunk = {"choices": [{"delta": {"content": name if judging else "OK"}, "finish_reason": "stop"}]}
            self.wfile.write(f"data: {json.dumps(chunk)}\n\ndata: [DONE]\n\n".encode())
        except (BrokenPipeError, ConnectionResetError):
            pass  # the agent was killed


class Skink:
    """One person's store, and stand-ins for the AIs and the memory service."""

    def __init__(self, tmp):
        self.root, self.runtime = Path(tmp) / "store", Path(tmp) / "runtime"
        self.home = self.root / "memory"
        make_runtime(self.runtime, SERVICE)
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Online)
        self.server.daemon_threads = True
        self.server.requests, self.server.judge_waits, self.server.chat_waits, self.server.judge_fails = [], 0, 0, False
        self.server.chat_fails = False
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        with self.run() as rpc:
            assert "result" in rpc(CONTROL, action="enable")[0]
            assert "result" in rpc(CONTROL, action="connect")[0]

    @contextmanager
    def run(self, online="first", slow=False, kill=False, identified=True):
        """Opens Skink with that AI, or the local one, and closes it. slow: the
        memory service doesn't get ready while it's open, or for that long."""
        (self.home / "slow").unlink(missing_ok=True)
        if slow:
            (self.home / "slow").write_text("60" if slow is True else str(slow))
        env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(self.runtime), SKINK_ONLINE_MEMORY="1")
        command = [agent, "gecko", "--gateway"] if online else [scripted, "gecko", "unused"]
        with subprocess.Popen([*command, str(self.root)], stdin=-1, stdout=-1,
                              encoding="utf-8", env=env) as proc:
            guarded, failures = [], []

            def rpc(method, **params):
                print(json.dumps(dict(jsonrpc="2.0", id=1, method=method, params=params)), file=proc.stdin, flush=True)
                for line in proc.stdout:
                    msg = json.loads(line)
                    if msg.get("method") == CONTROL:
                        failures.append(msg["params"])
                    if msg.get("method") == "_skink/recalled":
                        guarded.append(msg["params"])
                        print(json.dumps(dict(jsonrpc="2.0", id=msg["id"], result=dict(
                            outcome=dict(outcome="selected", optionId="allow")))), file=proc.stdin, flush=True)
                    if "method" not in msg and msg.get("id") == 1:
                        return msg, ""
                raise AssertionError("the agent ended")

            def stop():
                print(json.dumps(dict(jsonrpc="2.0", method="session/cancel", params=dict(sessionId=rpc.sid))),
                      file=proc.stdin, flush=True)

            rpc.stop, rpc.guarded, rpc.failures = stop, guarded, failures
            try:
                if online:
                    print(json.dumps(dict(api=f"http://127.0.0.1:{self.server.server_port}/{online}/v1",
                                          model="stand-in", key="key-" + online,
                                          **(dict(account=online) if identified else {}))), file=proc.stdin, flush=True)
                assert proc.stdout.readline().strip() == "skink-agent 0.2.0"
                yield rpc
            finally:
                if kill:
                    proc.kill()
                else:
                    proc.stdin.close()
                proc.wait(timeout=15)

    def say(self, rpc, *texts, to=None, account=None, key=None):
        """to: another online AI, for these messages alone. account: who is
        signed in to it."""
        route = dict(route=dict(api=f"http://127.0.0.1:{self.server.server_port}/{to}/v1",
                                model="stand-in", key=key or "key-" + (account or to),
                                account=to if account is None else account)) if to else {}
        for text in texts:
            sid = rpc.sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
            reply, _ = rpc("_skink/prompt" if to else "session/prompt", sessionId=sid,
                           prompt=[dict(type="text", text=text)], _meta=dict(skinkTyped=True), **route)
            assert reply.get("result", {}).get("stopReason") == "end_turn", reply
        return sid

    def facts(self):
        records = self.home / "records"
        return [(f["content"], f["late"]) for f in json.loads(records.read_text())] if records.exists() else []

    def saved(self, *texts):
        """Waits until these are there. Returns everything that is."""
        deadline = time.monotonic() + 12
        while not set(texts) <= {text for text, _ in self.facts()}:
            assert time.monotonic() < deadline, f"never saved: {texts}, only {self.facts()}"
            time.sleep(.05)
        time.sleep(.5)
        return self.facts()

    def asked(self, name, judging):
        return "\n".join(r for n, j, r in self.server.requests if n == name and j == judging)

    def lists(self):
        """Each AI has a list of its own, beside its chats."""
        return sorted(self.root.rglob("memory-waiting.json"))

    def waiting(self):
        """What's still to be saved, for any AI."""
        found = []
        for path in self.lists():
            try:
                found += json.loads(path.read_text())["waiting"]
            except FileNotFoundError:
                pass  # emptied since
        return found

    def none_wait(self):
        deadline = time.monotonic() + 5
        while self.waiting():
            assert time.monotonic() < deadline, self.waiting()
            time.sleep(.05)


def chat_does_not_wait_for_startup(skink):
    with skink.run(slow=True) as rpc:
        began = time.monotonic()
        skink.say(rpc, "Who is my dentist?")
        took = time.monotonic() - began
        assert "memory is still starting" in skink.asked("first", False)
        assert took < 1.5, f"chat waited {took:.2f} s for memory"


def retry_skips_its_own_waiting_question(skink):
    question = "Which flowers bloom in May?"
    with skink.run(slow=True, kill=True) as rpc:
        sid = skink.say(rpc, question)
    skink.server.requests.clear()
    skink.server.judge_waits = 20
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        assert "result" in rpc("session/load", sessionId=sid, cwd="/", mcpServers=[])[0]
        reply, _ = rpc("session/prompt", sessionId=sid, prompt=[dict(type="text", text=question)],
                       _meta=dict(skinkTyped=True))
        assert reply.get("result", {}).get("stopReason") == "end_turn", reply
        given = skink.asked("first", False)
        assert question in given and "The user said: " + question not in given, given
        assert question in skink.asked("first", True) and not skink.facts()


def failed_move_keeps_the_source_list(skink):
    words = "Forget the harp."
    with skink.run(slow=True) as rpc:
        skink.say(rpc, words)
    source, = skink.lists()
    before = json.loads(source.read_text())["waiting"]
    assert len(before) == 1
    # A directory cannot be replaced by an ordinary file, even as root.
    target = skink.root / "memory-waiting.json"
    target.mkdir()
    try:
        with skink.run(None, slow=True) as rpc:
            skink.say(rpc, "I like clay cups.")
        assert source.exists() and json.loads(source.read_text())["waiting"] == before
    finally:
        target.rmdir()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved(words) == [(words, False)]
        skink.none_wait()


def failed_transfer_does_not_process_a_copy(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Forget the harp.")
    target = skink.root / "memory-waiting.json"
    target.mkdir()
    (target / "block").touch()
    try:
        with skink.run(None) as rpc:
            assert "result" in rpc(CONTROL, action="connect")[0]
            assert "result" in rpc(CONTROL, action="call", name="recall", arguments={"query": "harp"})[0]
            assert not skink.facts(), "judged without owning the durable entry"
    finally:
        (target / "block").unlink()
        target.rmdir()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("Forget the harp.") == [("Forget the harp.", False)]


def no_account_cannot_replay_online(skink):
    with skink.run(slow=True, identified=False) as rpc:
        skink.say(rpc, "Forget the harp.")
    skink.server.requests.clear()
    with skink.run(identified=False) as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "What do I like?")
        assert "harp" not in json.dumps(skink.server.requests)
        assert len(skink.waiting()) == 1


def anonymous_routes_are_distinct(skink):
    with skink.run(None, slow=1) as rpc:
        skink.server.judge_fails = True
        skink.say(rpc, 'Forget the harp.', to='first', account='', key='key-a')
        rpc(CONTROL, action='connect')
        until(lambda: 'the harp' in skink.asked('first', True))
        time.sleep(.5)
        skink.server.requests.clear()
        skink.server.judge_fails = False
        skink.say(rpc, 'What do I like?', to='first', account='', key='key-b')
        skink.saved('What do I like?')
        assert 'harp' not in json.dumps(skink.server.requests)


def service_interrupted_before_commit(skink):
    (skink.home / 'die-before-save').touch()
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        skink.say(rpc, 'I play the cello.')
    (skink.home / 'die-before-save').unlink()
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        skink.none_wait()
        rpc(CONTROL, action='status')
        assert skink.facts() == [('I play the cello.', False)] and rpc.failures == []


def anonymous_route_cannot_recall_recovered_words(skink):
    with skink.run(slow=True, identified=False) as rpc:
        skink.say(rpc, 'Forget the harp.')
    skink.server.requests.clear()
    # Local judgment can pick up an online message. Until that save succeeds,
    # routing another question to the same URL proves nothing about its user.
    (skink.home / 'write-failed').touch()
    with skink.run(None) as rpc:
        rpc(CONTROL, action='connect')
        skink.say(rpc, 'What do I like?', to='first', account='')
        given = skink.asked('first', False)
        assert 'What do I like?' in given and 'harp' not in given


def above_the_save_limit(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "a" * 4001)
        assert rpc.failures == []  # it's never sent to memory, so nothing failed
        assert not skink.waiting()


def mismatched_log_provider(skink):
    with skink.run(None, slow=True) as rpc:
        skink.say(rpc, "I like brass bells.")
    local, = skink.waiting()
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like oak.")
    online = next(p for p in skink.lists() if p.parent != skink.root)
    entry, = json.loads(online.read_text())["waiting"]
    online.write_text(json.dumps(dict(waiting=[dict(local, ai=entry["ai"])])))
    skink.server.requests.clear()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "What do I like?")
        assert "brass bells" not in json.dumps(skink.server.requests)
        assert rpc.failures == [{"memorySaveFailed": True}]


def stop_then_quit(skink):
    skink.server.chat_waits = 6
    with skink.run() as rpc:
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "Forget the lyre."))
        say.start()
        until(lambda: "Forget the lyre." in skink.asked("first", False))
        rpc.stop()
    say.join()
    assert not skink.waiting(), "quit kept a message the person stopped"


def stop_with_unwritable_queue(skink):
    skink.server.chat_waits = 6
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, 'Forget the lyre.'))
        say.start()
        until(lambda: 'Forget the lyre.' in skink.asked('first', False))
        path, = skink.lists()
        # Stand in for a queue that couldn't be replaced when Stop arrived.
        backup = path.read_bytes()
        path.unlink()
        path.mkdir()
        (path / 'obstruction').touch()
        rpc.stop()
        say.join()
        assert rpc.failures == [], 'the person stopped it, so nothing is lost'
    (path / 'obstruction').unlink()
    path.rmdir()
    path.write_bytes(backup)
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        skink.none_wait()
        assert not skink.facts(), 'Stop was undone after restart'


def long_question_while_starting(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Who is my dentist? " + "a" * 1000)
        assert "memory is still starting" in skink.asked("first", False)


def forget_while_starting_with_slow_judge(skink):
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like Julie.")
        skink.saved("I like Julie.")
    skink.server.judge_waits = 20
    with skink.run(slow=1, kill=True) as rpc:
        skink.say(rpc, "Forget Julie.")
        until(lambda: "Forget Julie." in skink.asked("first", True))
        skink.server.requests.clear()
        skink.say(rpc, "Who do I like?")
        given = skink.asked("first", False)
        assert "I like Julie." not in given or "The user said: Forget Julie." in given


def closed_before_memory_started(skink):
    said = ["I like birch spoons.", "Forget the harp.", "I like slate roofs."]
    with skink.run(slow=True) as rpc:
        skink.say(rpc, *said)
    # And closed once more, with one more thing said.
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like tin cups.")
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        # In order, once each, and none as late: nothing newer went ahead.
        assert skink.saved("I like tin cups.") == [(text, False) for text in [*said, "I like tin cups."]]
        skink.none_wait()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like clay pots.")
        assert len(skink.saved("I like clay pots.")) == 5
        assert not rpc.failures


def forgotten_before_the_next_lookup(skink):
    with skink.run() as rpc:
        skink.say(rpc, "I like Julie.")
        skink.saved("I like Julie.")
    with skink.run() as rpc:  # it is looked up, until it's forgotten
        rpc(CONTROL, action="connect")
        skink.server.requests.clear()
        skink.say(rpc, "Who do I like?")
        assert "I like Julie." in skink.asked("first", False)
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Forget Julie.")
    # Judging it takes longer than a message waits.
    skink.server.judge_waits = 14
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.server.requests.clear()
        began = time.monotonic()
        skink.say(rpc, "Who do I like?")
        took = time.monotonic() - began
        given = skink.asked("first", False)
        # Its own AI knows of both, and which is newer.
        assert 0 < given.find("The user said: Forget Julie.") < given.find("I like Julie."), given
        assert 7 < took < 12, f"it waited {took:.1f} s"
        # A page can't be told either, and only what's saved has a receipt.
        told = rpc.guarded[-1]
        assert "Forget Julie." in told["contents"], told
        receipts = [r["content"] for r in told["receipts"]]
        assert "I like Julie." in receipts and not any("Forget" in r for r in receipts), told
        # Another AI hears nothing of it, so it isn't given what's older either.
        # And nothing waits for the same one twice.
        began = time.monotonic()
        skink.say(rpc, "Who does the user like?", to="second")
        assert time.monotonic() - began < 3, "it waited again"
        assert skink.waiting(), "it was judged too soon to tell"
        assert skink.asked("second", False) and "Julie" not in skink.asked("second", False) + skink.asked("second", True)
        skink.server.judge_waits = 0
        skink.saved("Forget Julie.")
        skink.server.requests.clear()
        skink.say(rpc, "And who do I like now?")
        given = skink.asked("first", False)
        assert "And who do I like now?" in given and "I like Julie." not in given, given


def only_a_pointer_waits(skink):
    words = "My locker opens with quillfeather."
    with skink.run(slow=True) as rpc:
        sid = skink.say(rpc, words)
        entry, = skink.waiting()  # there before Skink is closed
    assert entry["task"] == sid, entry
    if os.name == "posix":
        path, = skink.lists()
        mode = stat.S_IMODE(path.stat().st_mode)
        assert mode == 0o600, oct(mode)
    holding = {"tasks" if p.parent.name == "tasks" else p.name for p in skink.root.rglob("*")
               if p.is_file() and b"quillfeather" in p.read_bytes()}
    assert holding == {"tasks", "chats.json"}, holding
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved(words)
        skink.none_wait()


def only_its_own_ai_judges_it(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like oat bread.", "Forget the stew.")
    skink.server.requests.clear()
    with skink.run("second") as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like brick walls.")
        skink.saved("I like brick walls.")
        time.sleep(1)
    assert "brick walls" in skink.asked("second", True)
    for words in ("oat bread", "the stew"):
        assert words not in skink.asked("second", True) + skink.asked("second", False), words
    assert len(skink.waiting()) == 2
    # Something newer was saved meanwhile, so what waited is late.
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert ("Forget the stew.", True) in skink.saved("Forget the stew.")
        assert "I like oat bread." not in dict(skink.facts())
        skink.none_wait()
        rpc(CONTROL, action='status')
        assert rpc.failures == [], "nobody is told of a late fact"


def another_account_never_judges_it(skink):
    """Two accounts at one server are two AIs."""
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.server.judge_fails = True
        skink.say(rpc, "Forget the stew.", to="second", account="ann")
        until(lambda: "the stew" in skink.asked("second", True))
        time.sleep(1)
        skink.server.judge_fails = False
        skink.server.requests.clear()
        skink.say(rpc, "I like brick walls.", to="second", account="bob")
        skink.saved("I like brick walls.")
        assert "the stew" not in skink.asked("second", True), "the other account was asked"
        assert len(skink.waiting()) == 1
        skink.say(rpc, "I like oat bread.", to="second", account="ann")
        assert ("Forget the stew.", True) in skink.saved("Forget the stew.", "I like oat bread.")
        skink.none_wait()


def stopped_while_it_waits(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Forget the harp.")
    skink.server.judge_waits = 14
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        until(lambda: "the harp" in skink.asked("first", True))
        began = time.monotonic()
        threading.Timer(1, lambda: rpc.stop()).start()
        quietly(skink.say, rpc, "Which harp do I like?")
        assert .5 < time.monotonic() - began < 4, "Stop didn't end the wait"
        assert "Which harp" not in skink.asked("first", False)
    # Closing Skink ends it too, and it's still there the next time.
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "Which harp do I like?"))
        say.start()
        time.sleep(1.5)
        assert "Which harp" not in skink.asked("first", False), "it didn't wait"
        began = time.monotonic()
    say.join()
    assert time.monotonic() - began < 4, "closing waited for the AI"
    assert skink.waiting()
    skink.server.judge_waits = 0
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved("Forget the harp.")
        skink.none_wait()


def memory_does_not_start(skink):
    """Nothing is being saved then, so nothing waits for it for long."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like tin cups.")
    with skink.run(slow=True) as rpc:
        began = time.monotonic()
        skink.say(rpc, "Which cups do I like?")
        assert time.monotonic() - began < 4, "it waited for nothing"
    assert len(skink.waiting()) == 2


def the_local_ais_words_stay_here(skink):
    with skink.run(None, slow=True) as rpc:
        skink.say(rpc, "I like zinc jugs.")
    assert len(skink.waiting()) == 1
    skink.server.requests.clear()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like flutes.")
        skink.saved("I like flutes.")
        time.sleep(1)
    assert "zinc jugs" not in json.dumps(skink.server.requests)
    assert len(skink.waiting()) == 1


def the_ai_on_this_mac_may_judge_it(skink):
    with skink.run() as rpc:
        skink.say(rpc, "I like Julie.")
        skink.saved("I like Julie.")
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like oat bread.", "Forget Julie.")
    skink.server.requests.clear()
    with skink.run(None) as rpc:
        rpc(CONTROL, action="connect")
        # In order, and nobody else was asked.
        assert skink.saved("Forget Julie.")[1:] == [("I like oat bread.", False), ("Forget Julie.", False)]
        skink.none_wait()
    assert not skink.server.requests


def an_older_message_after_a_forget(skink):
    # Both wait, each for its own AI, and the newer one is judged first.
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like Julie.")
    with skink.run("second", slow=True) as rpc:
        skink.say(rpc, "Forget Julie.")
    with skink.run("second") as rpc:
        rpc(CONTROL, action="connect")
        skink.saved("Forget Julie.")
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert "I like Julie." not in dict(skink.facts())
        skink.server.requests.clear()
        skink.say(rpc, "Who do I like?")
        assert "I like Julie." not in skink.asked("first", False)


def a_late_forget_never_wins(skink):
    """What was typed since stands, however late the "Forget ..." is saved."""
    with skink.run() as rpc:
        skink.say(rpc, "I like Julie.")
        skink.saved("I like Julie.")
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Forget Julie.")
    typed = skink.waiting()[0]["at"]
    with skink.run("second") as rpc:
        skink.say(rpc, "Julie and I are back together.")
        skink.saved("Julie and I are back together.")
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert ("Forget Julie.", True) in skink.saved("Forget Julie.")
        # Saved with the time it was typed, not the time it was saved.
        at = {f["content"]: f["provenance"]["at"] for f in json.loads((skink.home / "records").read_text())}
        assert at["Forget Julie."] == typed < at["Julie and I are back together."]
        skink.server.requests.clear()
        skink.say(rpc, "How are things with Julie?")
        given = skink.asked("first", False)
        assert 0 < given.find("back together") < given.find("Forget Julie."), given
        # And nothing it says is taken as newer from now on.
        skink.say(rpc, "Julie moved in.")
        assert ("Julie moved in.", False) in skink.saved("Julie moved in.")


def service_cannot_save(skink):
    (skink.home / "write-failed").touch()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "Forget the harp.")
        assert rpc.failures == [{"memorySaveFailed": True}]
        assert len(skink.waiting()) == 1
    (skink.home / "write-failed").unlink()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("Forget the harp.") == [("Forget the harp.", False)]


def provisional_forget_does_not_make_itself_late(skink):
    text = "Forget Julie. I play the cello."
    (skink.home / "provisional").touch()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, text)
        assert len(skink.waiting()) == 1
    (skink.home / "provisional").unlink()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved(text) == [(text, False)]


def startup_finishes_during_answer(skink):
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like Julie.")
    skink.server.chat_waits = 1
    skink.server.judge_fails = True
    with skink.run(slow=.25) as rpc:
        skink.say(rpc, "Forget Julie.")
        until(lambda: "Forget Julie." in skink.asked("first", True))
        skink.server.requests.clear()
        skink.say(rpc, "Who do I like?")
        given = skink.asked("first", False)
        assert "I like Julie." not in given or "The user said: Forget Julie." in given


def failed_order_marker_cannot_undo_a_forget(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like Julie.")
    marker = skink.root / "memory-newest"
    marker.mkdir()
    with skink.run("second") as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "Forget Julie.")
        skink.saved("Forget Julie.")
        rpc(CONTROL, action="status")
        warnings = rpc.failures
    marker.rmdir()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert skink.facts() == [("Forget Julie.", False)], skink.facts()
    assert warnings == [{"memorySaveFailed": True}]


def rollback_between_fact_and_forget(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, 'I like Julie.')
    (skink.root / 'memory-clock').write_text(str(int(time.time() * 1000) + 60000))
    with skink.run('second') as rpc:
        rpc(CONTROL, action='connect')
        skink.say(rpc, 'Forget Julie.')
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        skink.none_wait()
        assert skink.facts() == [('Forget Julie.', False)]


def a_clock_that_was_ahead(skink):
    """What's typed now is new, whatever memory's newest time says."""
    (skink.root / "memory-newest").write_text("2199-01-01T00:00:00.000Z\n")
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like sundials.")
        assert skink.saved("I like sundials.") == [("I like sundials.", False)]
    # Nor what waits over a restart, once the clock is right again.
    (skink.root / "memory-newest").write_text("2199-01-01T00:00:00.000Z\n")
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like hourglasses.")
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("I like hourglasses.")[1:] == [("I like hourglasses.", False)]
    assert (skink.root / "memory-newest").read_text() < "2199"
    # Of two things typed while it was wrong, the newer one still stands.
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like spinets.")
    path, = skink.lists()
    entry, = skink.waiting()
    path.write_text(json.dumps(dict(waiting=[dict(entry, at="2199-01-01T00:00:00.000Z")])))
    (skink.root / "memory-newest").write_text("2199-01-02T00:00:00.000Z\n")
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert "I like spinets." not in dict(skink.facts()), "it won over what came later"
        skink.say(rpc, "I like metronomes.")
        assert ("I like metronomes.", False) in skink.saved("I like metronomes.")


def its_task_is_deleted_while_open(skink):
    # Deleting a task keeps its memories, and what it asked to forget.
    with skink.run() as rpc:
        skink.say(rpc, "I like Julie.")
        skink.saved("I like Julie.")
    with skink.run(slow=5) as rpc:
        for text in ("I like rye bread.", "Forget Julie."):
            sid = skink.say(rpc, text)
            assert "result" in rpc("session/delete", sessionId=sid)[0]
        assert len(skink.facts()) == 1, "memory was ready too soon to show anything"
        assert skink.saved("Forget Julie.")[1:] == [("I like rye bread.", False), ("Forget Julie.", False)]
        skink.none_wait()
        rpc(CONTROL, action='status')
        assert not rpc.failures, rpc.failures


def the_waiting_list_cannot_be_written(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like blue tiles.")
        path, = skink.lists()
        path.unlink()
        path.mkdir()
        skink.say(rpc, "Forget the tiles.")
        assert rpc.failures == [{"memorySaveFailed": True}], rpc.failures


def its_task_was_deleted(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like plum jam.")
        sid = skink.say(rpc, "I like rye bread.")
    assert len(skink.waiting()) == 2
    with skink.run(slow=True) as rpc:
        assert "result" in rpc("session/delete", sessionId=sid)[0]
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("I like plum jam.") == [("I like plum jam.", False)]
        skink.none_wait()
        assert rpc.failures == [{"memorySaveFailed": True}], rpc.failures


def nobody_judged_it_for_a_week(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like bells.", "I like gongs.")
    path, = skink.lists()
    kept = json.loads(path.read_text())
    old, _ = kept["waiting"]
    old["at"] = (datetime.now(timezone.utc) - timedelta(days=8)).strftime("%Y-%m-%dT%H:%M:%S.000Z")
    path.write_text(json.dumps(kept))
    # Its own AI didn't come back in that time, and now another one is used.
    with skink.run("second") as rpc:
        rpc(CONTROL, action="status")
        assert rpc.failures == [{"memorySaveFailed": True}], rpc.failures
    assert len(skink.waiting()) == 1
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("I like gongs.") == [("I like gongs.", False)]


def killed_while_saving(skink):
    # The AI was still judging it: nothing was stored, so it's saved as usual.
    skink.server.judge_waits = 6
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "I like lutes."))
        say.start()
        until(lambda: "I like lutes." in skink.asked("first", True))
    say.join()
    skink.server.judge_waits = 0
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("I like lutes.") == [("I like lutes.", False)]
    # The service already stored it, but the agent died before it heard so.
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "Forget the linger."))
        say.start()
        until(lambda: ("Forget the linger.", False) in skink.facts())
    say.join()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert skink.facts() == [('I like lutes.', False), ('Forget the linger.', False)], skink.facts()


def another_agent_forgets_meanwhile(skink):
    """An agent that has been running since before doesn't undo it."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Julie is my cousin.")
    with skink.run() as first:
        with skink.run("second") as second:
            second(CONTROL, action="connect")
            skink.say(second, "Forget Julie.")
            skink.saved("Forget Julie.")
        first(CONTROL, action="connect")
        skink.none_wait()
        assert ("Julie is my cousin.", False) not in skink.facts(), skink.facts()


def list_change_before_the_clock_goes_back(skink):
    """It still counts as newer than what waits."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Julie is my cousin.")
        ahead = int(time.time() * 1000) + 60000
    (skink.root / "memory-clock").write_text(str(ahead))
    with skink.run("second") as rpc:
        rpc(CONTROL, action="connect")
        now = dict(source="user_turn", chat_id="settings", at="2026-01-02T00:00:00Z", site=None, fragment=None)
        assert "result" in rpc(CONTROL, action="call", name="retain", arguments=dict(content="Forget Julie."),
                               _meta={"skink/provenance": now})[0]
    assert int((skink.root / "memory-clock").read_text()) > ahead
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert ("Julie is my cousin.", False) not in skink.facts(), skink.facts()


def turned_off_with_a_hidden_list(skink):
    """What can't be looked for may still be there, so that isn't a success."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like harps.")
    path, = skink.lists()
    with skink.run("second") as rpc:
        path.parent.chmod(0)
        try:
            assert "error" in rpc(CONTROL, action="disable")[0]
            assert "error" in rpc(CONTROL, action="enable")[0]
        finally:
            path.parent.chmod(0o700)
        assert "result" in rpc(CONTROL, action="enable")[0]
        assert not skink.waiting()


def distinct_after_clock_rollback(skink):
    future = int(time.time() * 1000) + 60000
    (skink.root / 'memory-clock').write_text(str(future))
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        sid = skink.say(rpc, 'I play the viola.')
        reply = rpc('session/prompt', sessionId=sid, prompt=[dict(type='text', text='I play the flute.')], _meta=dict(skinkTyped=True))[0]
        assert 'result' in reply
    with skink.run() as rpc:
        rpc(CONTROL, action='connect')
        skink.say(rpc, 'I play the harp.')
    assert int((skink.root / 'memory-clock').read_text()) == future + 3
    records = json.loads((skink.home / 'records').read_text())
    assert len({r['provenance']['at'] for r in records}) == 3


def killed_while_answering(skink):
    skink.server.chat_waits = 6
    for text, stopped in (("Forget the lyre.", False), ("I like stopped clocks.", True)):
        with skink.run(kill=True) as rpc:
            say = threading.Thread(target=lambda: quietly(skink.say, rpc, text))
            say.start()
            until(lambda: text in skink.asked("first", False))
            assert len(skink.waiting()) == 1
            if stopped:  # by the person, so there's nothing to remember
                rpc.stop()
                until(lambda: not skink.waiting())
        say.join()
        assert len(skink.waiting()) == (not stopped)
        skink.server.chat_waits, was = 0, skink.server.chat_waits
        with skink.run() as rpc:
            rpc(CONTROL, action="connect")
            skink.none_wait()
        skink.server.chat_waits = was
    assert skink.facts() == [("Forget the lyre.", False)]


def closed_while_answering(skink):
    skink.server.chat_waits = 4
    with skink.run() as rpc:
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "Forget the lyre."))
        say.start()
        until(lambda: "Forget the lyre." in skink.asked("first", False))
    say.join()
    skink.server.chat_waits = 0
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved("Forget the lyre.")


def its_line_was_lost(skink):
    """A power cut can lose the end of a log. Then its number is used again."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like oboes.")
    entry, = skink.waiting()
    log = skink.root / "tasks" / (entry["task"] + ".jsonl")
    lines = [json.loads(line) for line in log.read_text().splitlines()]
    for line in lines:
        if line.get("seq") == entry["seq"]:
            line.update(at="2026-01-01T00:00:00.000Z", question="Nobody said this.")
    log.write_text("".join(json.dumps(line) + "\n" for line in lines))
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert not skink.facts() and "Nobody said" not in skink.asked("first", True)


def a_damaged_list(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like fifes.")
    path, = skink.lists()
    for n, damage in enumerate(("{\"waiting\": [", "[]", "{\"waiting\": [{\"task\": \"../../x\", \"seq\": -1}, 7]}")):
        path.write_text(damage)
        with skink.run() as rpc:
            rpc(CONTROL, action="connect")
            skink.say(rpc, f"I like drums {n}.")
            skink.saved(f"I like drums {n}.")
            skink.none_wait()
            assert rpc.failures == [{"memorySaveFailed": True}], rpc.failures


def its_log_cannot_be_read(skink):
    """That may pass. Only a deleted task takes its words along."""
    if os.name != "posix" or os.geteuid() == 0:
        return  # nothing here keeps this user from reading it
    with skink.run(slow=True) as rpc:
        sid = skink.say(rpc, "I like bagpipes.")
    log = skink.root / "tasks" / f"{sid}.jsonl"
    log.chmod(0)
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert not skink.facts() and len(skink.waiting()) == 1
    log.chmod(0o600)
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert skink.saved("I like bagpipes.") == [("I like bagpipes.", False)]
        skink.none_wait()


def turned_off_with_another_ai(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like harps.")
    path, = skink.lists()
    kept = path.read_text()
    with skink.run("second") as rpc:
        assert "result" in rpc(CONTROL, action="disable")[0]
        assert not skink.waiting()
        # As an agent that was running all along would leave it.
        path.write_text(kept)
        assert "result" in rpc(CONTROL, action="enable")[0]
        assert not skink.waiting()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like cymbals.")
        assert skink.saved("I like cymbals.") == [("I like cymbals.", False)]


def turned_off(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like harps.")
        assert len(skink.waiting()) == 1
        assert "result" in rpc(CONTROL, action="disable")[0]
        assert not skink.waiting()
    with skink.run() as rpc:
        rpc(CONTROL, action="enable")
        rpc(CONTROL, action="connect")
        skink.say(rpc, "I like cymbals.")
        assert skink.saved("I like cymbals.") == [("I like cymbals.", False)]


def killed_before_it_heard_of_a_save(skink):
    """Another AI's message may be in memory though its agent never heard so."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Forget Julie.")
    newer = "Julie and I linger together."
    with skink.run("second", kill=True) as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, newer))
        say.start()
        until(lambda: newer in dict(skink.facts()))
    say.join()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        assert ("Forget Julie.", True) in skink.saved("Forget Julie."), skink.facts()


def turned_on_by_two(skink):
    """Turning on what another agent already turned on takes nothing from it."""
    with skink.run() as rpc:
        assert "result" in rpc(CONTROL, action="disable")[0]
    with skink.run("second") as second:
        with skink.run(slow=True) as first:
            assert "result" in first(CONTROL, action="enable")[0]
            skink.say(first, "Forget Julie.")
        assert len(skink.waiting()) == 1
        assert "result" in second(CONTROL, action="enable")[0]
        assert len(skink.waiting()) == 1, "it was dropped"
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved("Forget Julie.")


def superseded_words_are_not_recalled(skink):
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Julie is my cousin.")
    with skink.run("second") as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "Forget Julie.")
        skink.saved("Forget Julie.")
    skink.server.judge_waits = 14
    skink.server.requests.clear()
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        skink.say(rpc, "Who is Julie?")
        given = skink.asked("first", False)
        assert "Who is Julie?" in given and "my cousin" not in given, given
        assert "isn't ready yet" in given, given


def try_again_saves_once(skink):
    """After a crash the message is saved, and Try again is the same message."""
    text = "Julie is my cousin."
    skink.server.chat_waits = 6
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, text))
        say.start()
        until(lambda: text in skink.asked("first", False))
        sid = rpc.sid
    say.join()
    skink.server.chat_waits = 0
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved(text)
        skink.say(rpc, "Forget Julie.")
        skink.saved("Forget Julie.")
        assert "result" in rpc("session/load", sessionId=sid, cwd="/", mcpServers=[])[0]
        for fails in (True, False):  # also when trying again fails first
            skink.server.chat_fails = fails
            reply, _ = rpc("session/prompt", sessionId=sid, prompt=[dict(type="text", text=text)],
                           _meta=dict(skinkTyped=True, skinkRetry=True))
            assert ("error" in reply) == fails, reply
        skink.none_wait()
        time.sleep(.5)
        assert [t for t, _ in skink.facts()] == [text, "Forget Julie."], skink.facts()
        # Said again, not tried again, it's a new message.
        rpc("session/prompt", sessionId=sid, prompt=[dict(type="text", text=text)], _meta=dict(skinkTyped=True))
        until(lambda: len(skink.facts()) == 3)


def clock_back_between_two_running(skink):
    ahead = int(time.time() * 1000) + 60000
    (skink.root / "memory-clock").write_text(str(ahead))
    with skink.run(slow=6) as first:
        skink.say(first, "Forget Julie.")
        time.sleep(1)  # until its service has read how long to wait
        with skink.run("second") as second:
            second(CONTROL, action="connect")
            skink.say(second, "Julie and I are back together.")
            assert skink.saved("Julie and I are back together.") == [("Julie and I are back together.", False)]
        assert ("Forget Julie.", True) in skink.saved("Forget Julie."), skink.facts()


def failed_answer_with_unwritable_list(skink):
    """An answer that failed leaves nothing to remember, whatever the list says."""
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "I like tin cups.")
        skink.server.chat_waits, skink.server.chat_fails = 3, True
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "I like stale bread."))
        say.start()
        until(lambda: len(skink.waiting()) == 2 and "stale bread" in skink.asked("first", False))
        path, = skink.lists()
        backup = path.read_bytes()
        path.unlink()
        path.mkdir()
        (path / "obstruction").touch()
        say.join()
    (path / "obstruction").unlink()
    path.rmdir()
    path.write_bytes(backup)
    skink.server.chat_waits, skink.server.chat_fails = 0, False
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert skink.facts() == [("I like tin cups.", False)], skink.facts()
        rpc(CONTROL, action="status")
        assert rpc.failures == [], "nothing was lost"


def no_account_recalls_its_own(skink):
    skink.server.judge_waits = 20
    with skink.run(slow=.25, kill=True, identified=False) as rpc:
        skink.say(rpc, "Forget the harp.")
        until(lambda: "the harp" in skink.asked("first", True))
        skink.server.requests.clear()
        skink.say(rpc, "Which one do I like?")
        assert "The user said: Forget the harp." in skink.asked("first", False), skink.asked("first", False)


def list_change_killed_before_the_clock_goes_back(skink):
    (skink.root / "memory-clock").write_text(str(int(time.time() * 1000) + 60000))
    with skink.run(slow=True) as rpc:
        skink.say(rpc, "Julie is my cousin.")
    text = "Forget Julie. No linger."
    now = dict(source="user_turn", chat_id="settings", at="2026-01-02T00:00:00Z", site=None, fragment=None)
    with skink.run("second", kill=True) as rpc:
        rpc(CONTROL, action="connect")
        call = threading.Thread(target=lambda: quietly(lambda: rpc(
            CONTROL, action="call", name="retain", arguments=dict(content=text), _meta={"skink/provenance": now})))
        call.start()
        until(lambda: text in dict(skink.facts()))
    call.join()
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.none_wait()
        assert "Julie is my cousin." not in dict(skink.facts()), skink.facts()


def stopped_after_its_answer(skink):
    """The answer is there, so what was asked still counts, also after a restart."""
    skink.server.judge_waits = 6
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, "Forget the lyre."))
        say.start()
        until(lambda: "the lyre" in skink.asked("first", True))
        rpc.stop()
        say.join()
        assert len(skink.waiting()) == 1
    skink.server.judge_waits = 0
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved("Forget the lyre.")


def crashed_then_forgotten(skink, text):
    """A task whose question was saved after a crash, and then forgotten."""
    skink.server.chat_waits = 6
    with skink.run(kill=True) as rpc:
        rpc(CONTROL, action="connect")
        say = threading.Thread(target=lambda: quietly(skink.say, rpc, text))
        say.start()
        until(lambda: text in skink.asked("first", False))
        sid = rpc.sid
    say.join()
    skink.server.chat_waits = 0
    with skink.run() as rpc:
        rpc(CONTROL, action="connect")
        skink.saved(text)
        skink.say(rpc, "Forget Julie.")
        skink.saved("Forget Julie.")
    return sid


def try_again(rpc, sid, text):
    return rpc("session/prompt", sessionId=sid, prompt=[dict(type="text", text=text)],
               _meta=dict(skinkTyped=True, skinkRetry=True))[0]


def tried_again_words_are_not_recalled(skink):
    text = "Julie is my cousin."
    sid = crashed_then_forgotten(skink, text)
    skink.server.judge_waits = 14
    for slow in (1, False):  # and still not after another restart
        with skink.run(slow=slow, kill=True) as rpc:
            if slow:
                skink.say(rpc, "I like tin cups.")
                assert "result" in rpc("session/load", sessionId=sid, cwd="/", mcpServers=[])[0]
                assert "result" in try_again(rpc, sid, text)
            rpc(CONTROL, action="connect")
            skink.server.requests.clear()
            skink.say(rpc, "Who is Julie?")
            given = skink.asked("first", False)
            assert "Who is Julie?" in given and "my cousin" not in given, given


def tried_again_while_memory_was_off(skink):
    text = "Julie is my cousin."
    sid = crashed_then_forgotten(skink, text)
    with skink.run() as rpc:
        assert "result" in rpc(CONTROL, action="disable")[0]
        assert "result" in rpc("session/load", sessionId=sid, cwd="/", mcpServers=[])[0]
        skink.server.chat_fails = True
        assert "error" in try_again(rpc, sid, text)
        skink.server.chat_fails = False
        assert "result" in rpc(CONTROL, action="enable")[0]
        rpc(CONTROL, action="connect")
        assert "result" in try_again(rpc, sid, text)
        skink.none_wait()
        time.sleep(.5)
        assert [t for t, _ in skink.facts()] == [text, "Forget Julie."], skink.facts()


def turned_on_while_another_does(skink):
    """Agents take turns to turn memory on, so none clears what another began."""
    if os.name != "posix":
        return
    import fcntl
    with skink.run() as rpc:
        assert "result" in rpc(CONTROL, action="disable")[0]
        turn = skink.root / "memory-order"
        turn.mkdir(exist_ok=True)
        with open(turn / "chats.json.lock", "w") as other:
            fcntl.flock(other, fcntl.LOCK_EX)
            assert "error" in rpc(CONTROL, action="enable")[0]
        assert "result" in rpc(CONTROL, action="enable")[0]


def quietly(call, *args):
    try:
        call(*args)
    except Exception:
        pass  # Skink was killed


def until(done):
    deadline = time.monotonic() + 12
    while not done():
        assert time.monotonic() < deadline, "it never happened"
        time.sleep(.05)


def check(case):
    began = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="skink-kept-", ignore_cleanup_errors=True) as tmp:
        try:
            case(Skink(tmp))
            failed = ""
        except Exception:
            failed = traceback.format_exc()
    print(f"{'FAIL' if failed else 'ok  '} {case.__name__} {time.monotonic() - began:.1f} s\n{failed}", end="", flush=True)
    return not failed


CASES = [rollback_between_fact_and_forget, anonymous_routes_are_distinct, service_interrupted_before_commit,
         anonymous_route_cannot_recall_recovered_words, stop_with_unwritable_queue, distinct_after_clock_rollback, service_cannot_save, provisional_forget_does_not_make_itself_late, startup_finishes_during_answer,
         failed_order_marker_cannot_undo_a_forget, no_account_cannot_replay_online, above_the_save_limit,
         failed_transfer_does_not_process_a_copy, mismatched_log_provider, stop_then_quit,
         long_question_while_starting, forget_while_starting_with_slow_judge,
         chat_does_not_wait_for_startup, retry_skips_its_own_waiting_question,
         failed_move_keeps_the_source_list, closed_before_memory_started, forgotten_before_the_next_lookup, only_a_pointer_waits,
         only_its_own_ai_judges_it, another_account_never_judges_it,
         stopped_while_it_waits, memory_does_not_start, the_local_ais_words_stay_here,
         the_ai_on_this_mac_may_judge_it, an_older_message_after_a_forget, a_late_forget_never_wins, a_clock_that_was_ahead,
         its_task_is_deleted_while_open, its_task_was_deleted, the_waiting_list_cannot_be_written,
         nobody_judged_it_for_a_week, killed_while_saving,
         killed_while_answering, closed_while_answering, its_line_was_lost, a_damaged_list,
         its_log_cannot_be_read, turned_off, turned_off_with_another_ai,
         killed_before_it_heard_of_a_save, turned_on_by_two, superseded_words_are_not_recalled,
         try_again_saves_once, clock_back_between_two_running, failed_answer_with_unwritable_list,
         no_account_recalls_its_own, list_change_killed_before_the_clock_goes_back, stopped_after_its_answer,
         tried_again_words_are_not_recalled, tried_again_while_memory_was_off, turned_on_while_another_does,
         another_agent_forgets_meanwhile, list_change_before_the_clock_goes_back,
         *([] if sys.platform == "win32" else [turned_off_with_a_hidden_list])]
wanted = sys.argv[3:]
with ThreadPoolExecutor(5) as pool:
    passed = list(pool.map(check, [c for c in CASES if not wanted or c.__name__ in wanted]))
sys.exit(not all(passed))
