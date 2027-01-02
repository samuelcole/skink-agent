"""What the agent sends the memory service, compared with a recording.

    memory_wire.py SKINK_AGENT MEMORY_AGENT [CASE...]   compares
    memory_wire.py SKINK_AGENT MEMORY_AGENT --record    records again

The recording, tests/fixtures/memory_calls.json, says what the agent does, not what
it should do. After a change that's meant to alter these calls, record again and
read the difference. The real agent runs, with a stand-in service and a loopback AI."""
import inspect
import json
import os
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from calendar import timegm
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from memory_runtime import make_runtime

RECORDING = Path(__file__).parents[1] / "fixtures/memory_calls.json"
FORMAT = [
    "What skink-agent sends its memory service over MCP: the params of each tools/call, in order.",
    "Written by tests/integration/memory_wire.py --record. Don't edit it by hand.",
    "cases.NAME.steps is what happened, numbered from 1. cases.NAME.calls is what was sent:",
    "  step: the step during which the call came.",
    "  service: 1 for the first service process that got a call, 2 for the next one, and so on.",
    "  params: as sent, but for the placeholders below.",
    "  answer: the structuredContent the stand-in service gave, or null if it gave none.",
    "<time of step N>: when that step began, or up to the next one. Later steps have later times.",
    "<chat N>: the chat's ID. <message N>: a message's ID, numbered as they first appear.",
    "A placeholder stands for one value throughout its case. Each case starts with an empty store.",
]
JUDGE = "Is this a memory?"
CELLO = "I play the cello."
PORTO = "My sister lives in Porto."
FORGET = "Forget where my sister lives."

# Notes each call before it does anything about it, and then its answer. Like
# skink-memory it asks its client's model about each message, and answers
# "Not judged yet" without one.
SERVICE = '''
import json, os, queue, sys, threading, time
from pathlib import Path
storage = Path(sys.argv[sys.argv.index("--storage") + 1])
guard, answers = threading.Lock(), {}
def note(**what):
    with guard, open(storage / "calls", "a", encoding="utf-8") as calls:
        calls.write(json.dumps(what) + "\\n")
def send(**message):
    with guard:
        print(json.dumps(dict(jsonrpc="2.0", **message)), flush=True)
def call(req):
    params = req["params"]
    answer = dict(memories=[])
    if params["name"] == "recall" and (storage / "remembered").exists():
        answer = dict(memories=json.loads((storage / "remembered").read_text(encoding="utf-8")))
        if not params["arguments"].get("with_ids"):
            for memory in answer["memories"]:
                del memory["id"]
    if params["name"] == "memory_seen":
        if (storage / "slow-to-note").exists():
            return  # no answer at all
        answer = dict(noted=True)
    if params["name"] == "retain":
        if (storage / "crash").exists():
            (storage / "crash").unlink()
            os._exit(1)
        asked = f"judge {req['id']}"
        answers[asked] = queue.Queue()
        send(id=asked, method="sampling/createMessage", params=dict(
            systemPrompt="Is this a memory?",
            messages=[dict(role="user", content=dict(type="text", text=params["arguments"]["content"]))]))
        answer = dict(stored=True)
        if "result" not in answers[asked].get():
            answer = dict(stored=False, reason="Not judged yet: no model answered.")
    note(answered=req["id"], process=os.getpid(), answer=answer)
    send(id=req["id"], result=dict(structuredContent=answer))
deadline = time.monotonic() + 60
while (storage / "hold-start").exists() and time.monotonic() < deadline:
    time.sleep(.05)
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if "method" not in req:
        answers[req["id"]].put(req)
    elif req["method"] == "tools/call":
        note(call=req["id"], process=os.getpid(), at=time.time() * 1000, params=req["params"])
        threading.Thread(target=call, args=(req,), daemon=True).start()
    else:
        send(id=req["id"], result=dict(tools=[
            dict(name=name, inputSchema=dict(properties=dict(late={}) if name == "retain" else {}))
            for name in ("retain", "recall", "delete", "consolidate") + (() if (storage / "older").exists() else ("memory_seen",))]))
os._exit(0)
'''


class Online(BaseHTTPRequestHandler):
    """The AI, both as the one they chat with and as the judge of what to keep."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        messages = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["messages"]
        said = messages[-1]["content"]
        what = "judge" if messages[0]["content"] == JUDGE else "chat"
        ai = self.server
        ai.asked.append((what, said))
        ai.on_ask(what)
        for held, text, release in list(ai.held):
            if held == what and text in said:
                release.wait(60)
        fails = any(failing == what and text in said for failing, text in list(ai.failing))
        delta = dict(choices=[dict(index=0, delta=dict(content="OK"), finish_reason="stop")])
        try:
            self.send_response(500 if fails else 200)
            self.send_header("Content-Type", "text/event-stream")
            if ai.fallback:  # as Otari does when another provider answered
                self.send_header("Otari-Fallback", "true")
                self.send_header("Otari-Attempt-Count", "2")
                self.send_header("Otari-Provider", ai.fallback)
            self.end_headers()
            if not fails:
                self.wfile.write(f"data: {json.dumps(delta)}\n\ndata: [DONE]\n\n".encode())
        except OSError:
            pass  # the agent was killed


class Skink:
    """One person's store, over several runs of the agent."""

    def __init__(self, command, root, several, local=False):
        self.command, self.root, self.several, self.local = command, root, several, local
        self.storage = root / "store/memory"
        self.storage.mkdir(parents=True)
        self.steps, self.began, self.chats, self.serial = [], [], [], 0
        make_runtime(root / "runtime", SERVICE)
        self.env = {name: value for name, value in os.environ.items() if not name.startswith("SKINK_")}
        self.env.update(SKINK_MEMORY_RUNTIME=str(root / "runtime"), SKINK_ONLINE_MEMORY="1")
        self.ai = ThreadingHTTPServer(("127.0.0.1", 0), Online)
        self.ai.daemon_threads = True
        self.ai.asked, self.ai.held, self.ai.failing = [], [], []
        self.ai.on_ask = lambda what: None
        self.ai.fallback = None
        # Its word on who answered counts only from Otari, or from this address.
        self.env["SKINK_TEST_OTARI"] = f"http://127.0.0.1:{self.ai.server_port}"
        threading.Thread(target=self.ai.serve_forever, daemon=True).start()
        self.proc = None
        self.route = dict(api=f"http://127.0.0.1:{self.ai.server_port}/v1", model="stand-in", key="key", account="ann")
        # What the browser says about that AI with each message.
        self.facts = dict(connection="Otari", model="stand-in", servingProvider="acme", zeroRetention="yes")

    def open(self):
        self.proc = subprocess.Popen([*self.command, str(self.root / "store")], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, encoding="utf-8", env=self.env)
        self.output, self.replies = queue.Queue(), {}
        threading.Thread(target=self.read, args=(self.proc.stdout, self.output), daemon=True).start()
        if not self.local:
            self.write(self.route)
        assert self.output.get(timeout=30).startswith("skink-agent ")
        started = self.rpc("initialize", **({"_meta": {"skink": {"severalTasks": True}}} if self.several else {}))
        assert started.get("_meta", {}).get("skink", {}).get("severalTasks", False) is self.several, started

    @staticmethod
    def read(out, output):
        try:
            for line in out:
                output.put(line)
        except ValueError:
            pass  # closed
        output.put("")

    def write(self, message):
        print(json.dumps(message), file=self.proc.stdin, flush=True)

    def pump(self, done, what, seconds=60):
        """Answers the agent's own questions until done() is true."""
        until = time.monotonic() + seconds
        while not done():
            assert time.monotonic() < until, f"timed out: {what}"
            try:
                line = self.output.get(timeout=.05)
            except queue.Empty:
                continue
            assert line, f"the agent ended: {what}"
            message = json.loads(line)
            if "method" not in message:
                self.replies[message["id"]] = message
            elif "id" in message:
                self.write(dict(jsonrpc="2.0", id=message["id"],
                                result=dict(outcome=dict(outcome="selected", optionId="allow"))))

    def ask(self, method, **params):
        self.serial += 1
        self.write(dict(jsonrpc="2.0", id=self.serial, method=method, params=params))
        return self.serial

    def rpc(self, method, **params):
        asked = self.ask(method, **params)
        self.pump(lambda: asked in self.replies, method)
        assert "result" in self.replies[asked], (method, self.replies[asked])
        return self.replies[asked]["result"]

    def memory(self, action):
        return self.rpc("_skink/memory", action=action)

    def chat(self):
        self.chats.append(self.rpc("session/new", cwd=str(self.root), mcpServers=[])["sessionId"])
        return len(self.chats)

    def step(self, **what):
        # Far enough from the last one to tell their times apart.
        time.sleep(.05)
        self.began.append(int(time.time() * 1000))
        self.steps.append(what)

    def start(self, text, chat, retry=False):
        """Sends it, and waits for nothing."""
        self.step(**{"did": "try again" if retry else "type", "text": text, "chat": f"<chat {chat}>"})
        return self.ask("session/prompt" if self.local else "_skink/prompt", sessionId=self.chats[chat - 1],
                        prompt=[dict(type="text", text=text)],
                        _meta=dict(skinkTyped=True, **({} if self.local else dict(skinkAI=self.facts)), **(dict(skinkRetry=True) if retry else {})),
                        **({} if self.local else dict(route=self.route)))

    def finish(self, asked, fails=False):
        self.pump(lambda: asked in self.replies, "the turn to end")
        reply = self.replies[asked]
        assert ("error" in reply) if fails else reply.get("result", {}).get("stopReason") == "end_turn", reply

    def say(self, text, chat, retry=False, fails=False):
        self.finish(self.start(text, chat, retry), fails)

    def close(self, kill=False):
        proc, self.proc = self.proc, None
        if kill:
            proc.kill()
        proc.stdin.close()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("the agent didn't close") from None

    def restart(self, kill=False):
        self.close(kill)
        self.step(did="kill and restart" if kill else "quit and restart")

    def notes(self):
        path = self.storage / "calls"
        # Up to the last whole line: the service may be writing the next.
        written = path.read_text(encoding="utf-8").rpartition("\n")[0] if path.exists() else ""
        return [json.loads(line) for line in written.splitlines()]

    def sent(self, tool):
        return [note["params"] for note in self.notes() if "call" in note and note["params"]["name"] == tool]

    def saved(self, count):
        """Waits for so many messages to be stored, and then for anything more."""
        def stored():
            return sum(note.get("answer", {}).get("stored", False) for note in self.notes()) >= count
        self.pump(stored, f"{count} saved")
        quiet = time.monotonic() + 1
        self.pump(lambda: time.monotonic() > quiet, "quiet")

    def end(self):
        try:
            if self.proc:
                self.close(kill=True)
        finally:
            for _, _, release in self.ai.held:
                release.set()
            self.ai.shutdown()
            self.ai.server_close()

    def recorded(self):
        """The case as the recording has it, with its placeholders."""
        notes, messages, processes = self.notes(), [], []
        answers = {(note["process"], note["answered"]): note["answer"] for note in notes if "answered" in note}

        def step(at):
            """The one that began last by then, in Unix milliseconds."""
            number = sum(began <= at for began in self.began)
            assert number, f"{at} is before the first step"
            return number

        calls = []
        for note in notes:
            if "call" not in note:
                continue
            if note["process"] not in processes:
                processes.append(note["process"])
            params = note["params"]
            # Anything of another form is a change, and must not be hidden.
            said = params.get("_meta", {}).get("skink/provenance", {})
            if "chat_id" in said:
                assert said["chat_id"] in self.chats, f"not a chat of this case: {said}"
                said["chat_id"] = f"<chat {self.chats.index(said['chat_id']) + 1}>"
            if "at" in said:
                assert re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z", said["at"]), said
                whole = time.strptime(said["at"][:19], "%Y-%m-%dT%H:%M:%S")
                said["at"] = f"<time of step {step(timegm(whole) * 1000 + int(said['at'][20:23]))}>"
            if "skink/turn_id" in params.get("_meta", {}):
                message = params["_meta"]["skink/turn_id"]
                assert re.fullmatch("[0-9a-f]{32}", message), f"not a message's ID: {message}"
                if message not in messages:
                    messages.append(message)
                params["_meta"]["skink/turn_id"] = f"<message {messages.index(message) + 1}>"
            calls.append(dict(step=step(note["at"]), service=processes.index(note["process"]) + 1,
                              params=params, answer=answers.get((note["process"], note["call"]))))
        return dict(steps=self.steps, calls=calls)


def typed(skink):
    """One typed message, to an online AI."""
    skink.say(CELLO, skink.chat())
    skink.saved(1)


def typed_to_local_ai(skink):
    """One typed message, to the AI on this computer."""
    typed(skink)


def sent_again_after_a_crash(skink):
    """Memory ends without an answer. The message goes again before the next one."""
    chat = skink.chat()
    (skink.storage / "crash").touch()
    skink.say(PORTO, chat)
    skink.pump(lambda: len(skink.sent("retain")) == 1, "the first save")
    skink.memory("connect")  # or a slow start could leave out the next lookup
    skink.say(CELLO, chat)
    skink.saved(2)


def sent_again_when_not_judged(skink):
    """The AI didn't say whether to keep it. The message goes again before the next one."""
    chat = skink.chat()
    skink.ai.failing.append(("judge", PORTO))
    skink.say(PORTO, chat)
    skink.pump(lambda: any("stored" in note.get("answer", {}) for note in skink.notes()), "the first save")
    skink.ai.failing.clear()
    skink.say(CELLO, chat)
    skink.saved(2)


def try_again(skink):
    """The AI fails, something else is said in another chat, and then Try again."""
    first, second = skink.chat(), skink.chat()
    skink.ai.failing.append(("chat", PORTO))
    skink.say(PORTO, first, fails=True)
    skink.ai.failing.clear()
    skink.say(CELLO, second)
    skink.saved(1)
    skink.say(PORTO, first, retry=True)
    skink.saved(2)


def restart_before_memory_started(skink):
    """Skink quits while memory is still starting, so the message was never sent."""
    chat = skink.chat()
    skink.close()
    (skink.storage / "hold-start").touch()
    skink.open()
    skink.rpc("session/load", sessionId=skink.chats[chat - 1], cwd=str(skink.root), mcpServers=[])
    skink.say(PORTO, chat)
    skink.restart()
    (skink.storage / "hold-start").unlink()
    skink.open()
    skink.memory("connect")
    skink.saved(1)


def restart_while_saving(skink):
    """Skink is killed after the message was sent, and before memory answered."""
    chat, release = skink.chat(), threading.Event()
    skink.ai.held.append(("judge", PORTO, release))
    skink.start(PORTO, chat)
    skink.pump(lambda: ("judge", PORTO) in skink.ai.asked, "the save")
    skink.restart(kill=True)
    release.set()
    skink.ai.held.clear()
    skink.open()
    skink.memory("connect")
    skink.saved(1)


def forget(skink):
    """Something to remember, and then "Forget ..." typed in the same chat."""
    chat = skink.chat()
    skink.say(PORTO, chat)
    skink.saved(1)
    skink.say(FORGET, chat)
    skink.saved(2)


def two_tasks(skink):
    """Two tasks at work at once. The second is answered first."""
    first, second = skink.chat(), skink.chat()
    answer = {text: threading.Event() for text in (PORTO, CELLO)}
    skink.ai.held += [("chat", text, event) for text, event in answer.items()]
    asked = {}
    for text, chat in ((PORTO, first), (CELLO, second)):
        asked[text] = skink.start(text, chat)
        skink.pump(lambda: any(what == "chat" and text in said for what, said in skink.ai.asked), "the AI to be asked")
    answer[CELLO].set()
    skink.finish(asked[CELLO])
    answer[PORTO].set()
    skink.finish(asked[PORTO])
    skink.saved(2)


def remember(skink, *facts):
    """What a lookup finds from now on."""
    (skink.storage / "remembered").write_text(json.dumps([
        dict(id=f"{number:032x}", content=fact, score=.9,
             provenance=dict(source="user_turn", chat_id="earlier", at=f"2026-12-0{number}T10:00:00Z", site=None, fragment=None))
        for number, fact in enumerate(facts, 1)]), encoding="utf-8")


def remembered(skink):
    """Two memories fit. The AI is noted for them before it's asked, and once. Then
    the chat goes on with another AI, after a restart, and nothing fits any more."""
    remember(skink, "The user's sister lives in Porto.", "The user plays the cello.")
    noted = []
    skink.ai.on_ask = lambda what: what == "chat" and noted.append(
        sum("answered" in note and note["answer"] == dict(noted=True) for note in skink.notes()))
    chat = skink.chat()
    skink.say(PORTO, chat)
    skink.saved(1)
    assert noted == [1], f"the AI was asked before it was noted: {noted}"
    (skink.storage / "remembered").unlink()
    skink.say(CELLO, chat)
    skink.saved(2)
    assert noted == [1, 1], f"noted again for the same AI: {noted}"
    skink.restart()
    skink.open()
    skink.memory("connect")
    skink.rpc("session/load", sessionId=skink.chats[chat - 1], cwd=str(skink.root), mcpServers=[])
    skink.route = dict(skink.route, model="another")
    skink.facts = dict(skink.facts, model="another", zeroRetention="no")
    skink.say("And now?", chat)
    skink.saved(3)
    assert noted == [1, 1, 2], f"the other AI wasn't noted before it was asked: {noted}"


def remembered_by_an_older_service(skink):
    """A memory service that keeps no lists gets none of what's for them."""
    (skink.storage / "older").touch()
    skink.memory("disable")
    skink.memory("enable")
    skink.restart()
    skink.open()
    skink.memory("connect")
    remember(skink, "The user plays the cello.")
    skink.say(CELLO, skink.chat())
    skink.saved(1)


def remembered_but_not_noted(skink):
    """Memory never says that it noted the AI. The message goes all the same."""
    (skink.storage / "slow-to-note").touch()
    remember(skink, "The user plays the cello.")
    asked = []
    skink.ai.on_ask = lambda what: asked.append(time.monotonic())
    began = time.monotonic()
    skink.say(CELLO, skink.chat())
    assert asked and asked[0] - began < 5, "the message waited"
    skink.saved(1)


def remembered_by_the_first_ai(skink):
    """The message goes to the AI that Skink started with, so it names no route."""
    remember(skink, "The user plays the cello.")
    chat = skink.chat()
    skink.step(did="type", text=CELLO, chat=f"<chat {chat}>", route="none")
    skink.finish(skink.ask("session/prompt", sessionId=skink.chats[chat - 1], prompt=[dict(type="text", text=CELLO)],
                           _meta=dict(skinkTyped=True, skinkAI=skink.facts)))
    skink.saved(1)
    for tool in ("memory_seen", "retain"):
        assert [params["_meta"].get("skink/ai") for params in skink.sent(tool)] == [skink.facts], tool


def answered_by_another_provider(skink):
    """Otari passes the message on to another provider, and then the next one in the
    same chat, when nothing fits any more."""
    remember(skink, "The user plays the cello.")
    skink.ai.fallback = "other"
    chat = skink.chat()
    skink.say(CELLO, chat)
    skink.saved(1)
    (skink.storage / "remembered").unlink()
    skink.say(PORTO, chat)
    skink.saved(2)
    noted = [params["_meta"]["skink/ai"]["servingProvider"] for params in skink.sent("memory_seen")]
    assert noted == ["acme", "other"], noted


CASES = [typed, typed_to_local_ai, sent_again_after_a_crash, sent_again_when_not_judged, try_again,
         restart_before_memory_started, restart_while_saving, forget, two_tasks,
         remembered, remembered_by_an_older_service, remembered_but_not_noted,
         remembered_by_the_first_ai, answered_by_another_provider]


def run(case, several, agent, scripted):
    local = case is typed_to_local_ai
    command = [scripted, "gecko", "unused"] if local else [agent, "gecko", "--gateway"]
    with tempfile.TemporaryDirectory(prefix="skink-wire-", ignore_cleanup_errors=True) as tmp:
        skink = Skink(command, Path(tmp), several, local)
        try:
            skink.open()
            skink.memory("enable")
            skink.memory("connect")
            case(skink)
            return dict(about=inspect.getdoc(case), **skink.recorded())
        finally:
            skink.end()


def differences(wanted, got, where=""):
    """Each field that isn't as recorded."""
    if isinstance(wanted, dict) and isinstance(got, dict):
        for name in [*wanted, *(name for name in got if name not in wanted)]:
            at = f"{where}.{name}" if where else name
            if name not in got:
                yield f"{at}: {json.dumps(wanted[name])} is missing"
            elif name not in wanted:
                yield f"{at}: {json.dumps(got[name])} is new"
            else:
                yield from differences(wanted[name], got[name], at)
    elif isinstance(wanted, list) and isinstance(got, list):
        if len(wanted) != len(got):
            yield f"{where}: {len(got)} instead of {len(wanted)}"
        for number, (one, other) in enumerate(zip(wanted, got), 1):
            yield from differences(one, other, f"{where}[{number}]")
    elif type(wanted) is not type(got) or wanted != got:
        yield f"{where}: {json.dumps(got)} instead of {json.dumps(wanted)}"


def main(agent, scripted, *wanted):
    record = "--record" in wanted
    names = [case.__name__ for case in CASES]
    chosen = [name for name in wanted if name != "--record"] or names
    assert set(chosen) <= set(names), f"the cases are {names}"
    assert not record or chosen == names, "--record takes every case"
    recording = {} if record else json.loads(RECORDING.read_text(encoding="utf-8"))["cases"]
    assert record or list(recording) == names, "the recording has other cases: record again"
    failed = []
    for case in CASES:
        name = case.__name__
        if name not in chosen:
            continue
        # The calls are the same whether or not the client takes several tasks.
        for several in (True,) if case is two_tasks else (True, False):
            mode = f"{name} ({'several tasks' if several else 'one task'})"
            try:
                got = run(case, several, agent, scripted)
                changes = list(differences(recording.setdefault(name, got), got))
            except Exception:
                traceback.print_exc()
                changes = ["it didn't finish"]
            print("FAIL" if changes else "PASS", mode, flush=True)
            for change in changes:
                print("    ", change, flush=True)
            if changes:
                failed.append(mode)
    if failed:
        sys.exit(f"Not as recorded: {', '.join(failed)}")
    if record:
        text = json.dumps(dict(format=FORMAT, cases=recording), indent=2)
        RECORDING.write_text(text + "\n", encoding="utf-8", newline="\n")
        print("Recorded", RECORDING)


if __name__ == "__main__":
    main(*sys.argv[1:])
