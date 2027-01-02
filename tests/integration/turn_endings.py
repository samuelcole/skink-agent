"""The ways a turn can end, each seen from four sides in one test: what the client
is sent, what a reload of the task replays, what the next request to the AI holds,
and how many page actions were sent.

The AI, the pages server and the memory service are stand-ins on this computer.
Each one can hold its reply, so a Stop or a kill lands at a known point and never
depends on timing."""
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from memory_runtime import make_runtime

ACT = "pages__webpane_act"
PRESS = {"actions": [{"ref": "e1", "do": "click", "why": "To carry on", "effect": "none"}]}
# A short text before a step is held back, so the first words are long enough to
# be shown at once.
FIRST = "Here are the first words of the answer. " + "They go on for a while. " * 9 + "They stop here."
WHOLE = FIRST + " And that's all of it."
BUTTON = {"role": "button", "name": "Next", "under": "", "secret": False,
          "clickAlwaysAsks": False, "enterAlwaysAsks": False}
FAILED = "Something went wrong, so this didn't finish. Try again."
CANCELLED = "[Cancelled before finishing.]"
WAIT = 20  # seconds, for anything that should take a moment

# Holds the agent just after it saved an answer: that is when it asks for the
# message to be remembered, and it closes the turn only after the reply. It goes
# on once the test takes the file "hold" away.
MEMORY = '''
import json, sys, time
from pathlib import Path
root = Path(sys.argv[sys.argv.index("--storage") + 1]).parent
for line in sys.stdin:
    request = json.loads(line)
    if "id" not in request:
        continue
    result = {}
    if request["method"] == "tools/list":
        names = ["retain", "recall", "delete", "consolidate", "memory_list"]
        result = {"tools": [{"name": name} for name in names]}
    elif request["method"] == "tools/call":
        if request["params"]["name"] == "retain" and (root / "hold").exists():
            (root / "held").touch()
            while (root / "hold").exists():
                time.sleep(.02)
        result = {"structuredContent": {"memories": []}}
    print(json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result}), flush=True)
'''


class AI(BaseHTTPRequestHandler):
    """Does what the last question says, and keeps every request."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        server = self.server
        if "tools" in request:  # not one of Skink's own questions beside the turn
            server.requests.append(request["messages"])
        question = [m["content"] for m in request["messages"] if m["role"] == "user"][-1]
        stepped = request["messages"][-1]["role"] == "tool"
        if "tools" in request and "fail" in question and server.failures:
            server.failures -= 1
            self.send_error(503)
            return
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            if "tools" not in request:
                self.say({"content": "OK"}, "stop")
            elif "step" in question and not stepped:
                self.say({"tool_calls": [{"index": 0, "id": "call1", "function": {
                    "name": ACT, "arguments": json.dumps(PRESS)}}]}, "tool_calls")
            elif "hold first words" in question:
                self.say({"content": FIRST})
                self.hold()
            elif "hold after" in question:
                self.hold()
            elif "hold the end" in question:
                self.say({"content": WHOLE})
                self.hold()
                self.say({}, "stop")
            elif "hold whole answer" in question:
                # Every word is there. Only the end of the reply is missing.
                self.say({"content": WHOLE})
                self.hold()
            else:
                self.say({"content": "Next." if question == "next" else WHOLE}, "stop")
            self.wfile.write(b"data: [DONE]\n\n")
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass  # stopped or killed

    def say(self, delta, finish=None):
        data = {"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
        self.wfile.write(f"data: {json.dumps(data)}\n\n".encode())
        self.wfile.flush()

    def hold(self):
        self.server.held.set()
        self.server.released.wait(2 * WAIT)


class Pages(BaseHTTPRequestHandler):
    """The browser's page tools, on a page with one button. Keeps the presses it is sent."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        result = {}
        if request["method"] == "tools/list":
            result = {"tools": [{"name": name, "description": name, "inputSchema": {"type": "object"}}
                                for name in ("webpane_act", "webpane_snapshot", "webpane_targets")]}
        elif request["method"] == "tools/call":
            name, asked = request["params"]["name"], request["params"]["arguments"]
            result = {"content": [{"type": "text", "text": "ok"}], "structuredContent": {"ok": True}}
            if name == "webpane_targets":
                count = len(asked["refs"])
                result["structuredContent"] = {
                    "origin": "https://ok.example", "document": "doc-1", "choices": [None] * count,
                    "targets": [BUTTON] * count, "around": [""] * count, "holds": [""] * count}
            elif name == "webpane_act":
                self.server.presses += asked["actions"]
        elif request["method"] == "skink/page_used":
            result = {"used": False}
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result}).encode())


class World:
    """One store, with its AI and its pages. Agents come and go."""

    def __init__(self, root, memory=False):
        self.root, self.store = Path(root), Path(root) / "store"
        self.env = dict(os.environ)
        self.memory = memory
        if memory:
            make_runtime(self.root / "runtime", MEMORY)
            self.env.update(SKINK_MEMORY_RUNTIME=str(self.root / "runtime"), SKINK_ONLINE_MEMORY="1")
        self.ai = self.serve(AI)
        self.ai.requests, self.ai.failures = [], 0
        self.ai.held, self.ai.released = threading.Event(), threading.Event()
        self.pages = self.serve(Pages)
        self.pages.presses = []
        self.sid = self.account = None

    @staticmethod
    def serve(handler):
        server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        return server

    def close(self):
        self.ai.released.set()
        for server in (self.ai, self.pages):
            server.shutdown()
            server.server_close()

    def chat(self):
        return {"cwd": str(self.root), "mcpServers": [{
            "name": "pages", "url": f"http://127.0.0.1:{self.pages.server_port}/mcp",
            "headers": [{"name": "Authorization", "value": "Bearer test-only"}]}]}

    def saved(self):
        """The task's own saved turns: each question with its answer."""
        [path] = self.store.rglob("chats.json")
        return [(t["user"], t["assistant"])
                for t in json.loads(path.read_text(encoding="utf-8"))[self.sid].get("turns", [])]

    def closed(self):
        """How each turn that the log says is over ended."""
        [path] = self.store.rglob(f"tasks/{self.sid}.jsonl")
        events = [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]
        return [e["stopReason"] for e in events if e["type"] == "turn_end"]


class Agent:
    def __init__(self, world):
        self.world, self.messages, self.serial = world, [], 0
        self.news, self.gone, self.writing = threading.Condition(), False, threading.Lock()
        self.proc = subprocess.Popen([sys.argv[1], "gecko", "--gateway", str(world.store)], env=world.env,
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, encoding="utf-8")
        self.write({"api": f"http://127.0.0.1:{world.ai.server_port}/v1", "model": "test-model",
                    "key": "test-only", **({"account": world.account} if world.account else {})})
        assert self.proc.stdout.readline().startswith("skink-agent ")
        threading.Thread(target=self.read, daemon=True).start()
        self.ask("initialize", protocolVersion=1)

    def __enter__(self):
        return self

    def __exit__(self, wrong, *_):
        if wrong:
            self.proc.kill()  # what went wrong is what to report
        if self.proc.poll() is None:
            self.proc.stdin.close()
            try:
                self.proc.wait(WAIT)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                raise

    def kill(self):
        self.proc.kill()
        self.proc.wait(WAIT)

    def read(self):
        for line in self.proc.stdout:
            message = json.loads(line)
            if message.get("method") == "session/request_permission":  # the person says yes
                self.write({"jsonrpc": "2.0", "id": message["id"],
                            "result": {"outcome": {"outcome": "selected", "optionId": "allow"}}})
            with self.news:
                self.messages.append(message)
                self.news.notify_all()
        with self.news:
            self.gone = True
            self.news.notify_all()

    def write(self, message):
        with self.writing:  # the reader answers questions
            print(json.dumps(message), file=self.proc.stdin, flush=True)

    def send(self, method, **params):
        self.serial += 1
        self.write({"jsonrpc": "2.0", "id": self.serial, "method": method, "params": params})
        return self.serial

    def until(self, found, what):
        with self.news:
            self.news.wait_for(lambda: self.gone or any(map(found, self.messages)), WAIT)
            for message in self.messages:
                if found(message):
                    return message
        raise AssertionError(f"never came: {what}")

    def reply(self, number):
        return self.until(lambda m: m.get("id") == number and "method" not in m, f"reply {number}")

    def ask(self, method, **params):
        return self.reply(self.send(method, **params))

    def prompt(self, text, retry=False, **meta):
        """Sends a message the person typed, or pressed Try again on."""
        return self.send("session/prompt", sessionId=self.world.sid, prompt=[{"type": "text", "text": text}],
                         _meta={"skinkTyped": True, **({"skinkRetry": True} if retry else {}), **meta})

    def new(self):
        self.world.sid = self.ask("session/new", **self.world.chat())["result"]["sessionId"]

    def load(self):
        self.messages.clear()
        assert "result" in self.ask("session/load", sessionId=self.world.sid, **self.world.chat())
        return shown(self.messages)

    def until_shown(self, text):
        self.until(lambda _: ("agent", text) in shown(self.messages)[0], f"the words {text[:30]!r}")


def shown(messages):
    """What a client has on screen after these messages, and the task's status.
    How words were split over messages, and everything else in them, is left out."""
    screen, steps, status = [], {}, None
    for message in messages:
        if message.get("method") == "_skink/task":
            task = message["params"]["task"]
            status = (task["status"], task.get("stopReason"))
        if message.get("method") != "session/update":
            continue
        update = message["params"]["update"]
        kind = update["sessionUpdate"]
        if kind in ("user_message_chunk", "agent_message_chunk"):
            who, text = kind.split("_")[0], update["content"]["text"]
            if update.get("_meta", {}).get("skink", {}).get("retry"):
                # Try again takes the place of the question before it and its note.
                while screen.pop()[0] != "user":
                    pass
            if who == "agent" and screen and screen[-1][0] == "agent":
                text = screen.pop()[1] + text
            screen.append((who, text))
        elif kind == "tool_call":
            steps[update["toolCallId"]] = len(screen)
            screen.append(("step", update["title"], update["status"]))
        elif kind == "tool_call_update" and "status" in update:
            at = steps[update["toolCallId"]]
            screen[at] = ("step", screen[at][1], update["status"])
    return screen, status


def told(request):
    """What an AI was told, without Skink's own instructions. Its note of what was
    done on pages is cut to what it says was done."""
    out = []
    for message in request:
        if message["role"] == "system":
            continue
        if message.get("content"):
            out.append((message["role"], re.sub(r"\n\n\[Skink's note: .* done on pages: (.*?)\. Don't .*\]$",
                                               r"\n(done on pages: \1)", message["content"])))
        out += [("call", call["function"]["name"]) for call in message.get("tool_calls") or []]
    return out


def next_request(world, agent):
    """What the AI is told with the message after."""
    assert agent.reply(agent.prompt("next"))["result"]["stopReason"] == "end_turn"
    return told(world.ai.requests[-1])


def after_restart(world):
    """What a new process replays, and then what it tells the AI."""
    with Agent(world) as agent:
        return agent.load(), next_request(world, agent)


def check(**sides):
    """Compares every side, so one that is wrong doesn't hide another."""
    wrong = [f"  {side}:\n    expected {expected}\n    got      {got}"
             for side, (got, expected) in sides.items() if got != expected]
    assert not wrong, "\n" + "\n".join(wrong)


NEXT = [("user", "next"), ("agent", "Next.")]
PRESSED = [{"ref": "e1", "do": "click"}]
STEP = ("step", ACT, "completed")
DID = "\n(done on pages: Clicked \u201cNext\u201d)"


def stop_after_the_first_words(world):
    question = "hold first words"
    talk = [("user", question), ("assistant", CANCELLED), ("user", "next")]
    with Agent(world) as agent:
        agent.new()
        prompt = agent.prompt(question)
        agent.until_shown(FIRST)
        agent.ask("session/cancel", sessionId=world.sid)
        reply = agent.reply(prompt)
        live = shown(agent.messages)
        request_before_restart = next_request(world, agent)
    replay, request = after_restart(world)
    check(
        reply=(reply.get("result"), {"stopReason": "cancelled"}),
        live=(live, ([("user", question), ("agent", FIRST)], ("cancelled", "cancelled"))),
        replay=(replay, ([("user", question), ("agent", FIRST + "\n\n" + CANCELLED), *NEXT], ("idle", "end_turn"))),
        # The AI isn't told its own unfinished words, only that it was stopped.
        request_before_restart=(request_before_restart, talk),
        request=(request, talk + [("assistant", "Next."), ("user", "next")]),
        presses=(world.pages.presses, []))


def stop_after_a_step(world):
    question = "step, then hold after"
    talk = [("user", question), ("assistant", CANCELLED + DID), ("user", "next")]
    with Agent(world) as agent:
        agent.new()
        prompt = agent.prompt(question)
        assert world.ai.held.wait(WAIT), "the AI was never asked what comes after the step"
        agent.ask("session/cancel", sessionId=world.sid)
        reply = agent.reply(prompt)
        live = shown(agent.messages)
        request_before_restart = next_request(world, agent)
    replay, request = after_restart(world)
    check(
        reply=(reply.get("result"), {"stopReason": "cancelled"}),
        live=(live, ([("user", question), STEP], ("cancelled", "cancelled"))),
        replay=(replay, ([("user", question), STEP, ("agent", CANCELLED), *NEXT], ("idle", "end_turn"))),
        request_before_restart=(request_before_restart, talk),
        request=(request, talk + [("assistant", "Next."), ("user", "next")]),
        presses=(world.pages.presses, PRESSED))


def try_again_twice(world):
    question = "step, may fail"
    world.ai.failures = 2
    with Agent(world) as agent:
        agent.new()
        replies, asked = [], []
        for retry in (False, True, True):
            before = len(world.ai.requests)
            reply = agent.reply(agent.prompt(question, retry))
            replies.append(reply["result"]["stopReason"] if "result" in reply else reply["error"]["data"])
            asked.append(told(world.ai.requests[before]))
        live = shown(agent.messages)
        # Neither this process nor a new one may tell the AI about the failures.
        request_before_restart = next_request(world, agent)
    replay, request = after_restart(world)
    talk = [("user", question), ("assistant", WHOLE), ("user", "next")]
    answered = [("user", question), STEP, ("agent", WHOLE)]
    check(
        replies=(replies, [{"reason": "turn_failed"}] * 2 + ["end_turn"]),
        live=(live, (answered, ("idle", "end_turn"))),
        replay=(replay, (answered + NEXT, ("idle", "end_turn"))),
        each_try=(asked, [[("user", question)]] * 3),
        # In the same process an online AI's own steps stay in the conversation.
        request_before_restart=([m for m in request_before_restart if m[0] != "tool"],
                                [talk[0], ("call", ACT), *talk[1:]]),
        request=(request, talk + [("assistant", "Next."), ("user", "next")]),
        presses=(world.pages.presses, PRESSED))


def killed_before_the_answer_is_saved(world):
    question = "step, then hold whole answer"
    with Agent(world) as agent:
        agent.new()
        agent.prompt(question)
        agent.until_shown(WHOLE)
        assert (world.saved(), world.closed()) == ([], []), "killed too late to test this"
        agent.kill()
        live = shown(agent.messages)
    replay, request = after_restart(world)
    check(
        live=(live, ([("user", question), STEP, ("agent", WHOLE)], ("running", None))),
        replay=(replay, ([("user", question), STEP, ("agent", FAILED)], ("failed", "failed"))),
        request=(request, [("user", question), ("assistant", FAILED + DID), ("user", "next")]),
        presses=(world.pages.presses, PRESSED))


def kill_after_the_save(world, question, unwritable=False, kill=True, **meta):
    """Kills the agent after it saved the answer and before it closed the turn.
    Returns what the client was shown. unwritable: the log can't be written at
    the save. kill=False: the agent goes on and closes the turn."""
    hold, held = world.store / "hold", world.store / "held"
    with Agent(world) as agent:
        for action in ("enable", "connect"):
            assert "result" in agent.ask("_skink/memory", action=action), action
        hold.touch()
        agent.new()
        prompt = agent.prompt(question, **meta)
        agent.until_shown(WHOLE)
        if unwritable:
            assert world.ai.held.wait(WAIT), "the AI never held its reply"
            [log] = world.store.rglob(f"tasks/{world.sid}.jsonl")
            log.chmod(0o400)
            world.ai.released.set()
        deadline = time.monotonic() + WAIT
        while not held.exists() and time.monotonic() < deadline:
            time.sleep(.02)
        assert held.exists(), "the agent never asked memory to keep the message"
        assert (world.saved(), world.closed()) == ([(question, WHOLE)], []), "killed at the wrong time to test this"
        if unwritable:
            assert WHOLE not in log.read_text(encoding="utf-8"), "the log was written"
            log.chmod(0o600)
        if kill:
            agent.kill()
        else:
            hold.unlink()
            assert agent.reply(prompt)["result"]["stopReason"] == "end_turn"
        live = shown(agent.messages)
    hold.unlink(missing_ok=True)
    return live


def listed(world):
    """The task's status in a list, which reads it without opening the task."""
    with Agent(world) as agent:
        [task] = agent.ask("session/list")["result"]["sessions"]
        return task["_meta"]["status"]


def killed_after_the_answer_is_saved(world):
    question = "step, then answer"
    live = kill_after_the_save(world, question)
    before = listed(world)
    replay, request = after_restart(world)
    check(
        live=(live, ([("user", question), STEP, ("agent", WHOLE)], ("running", None))),
        replay=(replay, ([("user", question), STEP, ("agent", WHOLE)], ("idle", "end_turn"))),
        listed=(before, "idle"),
        request=(request, [("user", question), ("assistant", WHOLE), ("user", "next")]),
        presses=(world.pages.presses, PRESSED))


def killed_after_a_marked_answer_is_saved(world):
    """The browser said which AI the message went to. After a crash the answer
    still counts as that AI's when the browser asks who had the chat's words."""
    question, world.account = "answer", "first-account"
    ai = {"connection": "Otari", "model": "test-model", "servingProvider": "safe", "zeroRetention": "yes"}
    kill_after_the_save(world, question, skinkAI=ai)
    with Agent(world) as agent:
        replay = agent.load()
        had = agent.ask("_skink/chat_provenance", sessionId=world.sid, account=world.account, target={
            "connection": "ChatGPT", "model": "other", "servingProvider": "OpenAI", "zeroRetention": "no",
            "account": "second-account"}).get("result")
    check(
        replay=(replay, ([("user", question), ("agent", WHOLE)], ("idle", "end_turn"))),
        had=(had, {"priorUse": "online", "retentionCrossing": "fromZero"}))


def killed_after_the_log_could_not_be_written(world):
    """The answer is saved, but its words aren't in the log for a reload to show.
    The task mustn't look finished with no answer."""
    question = "hold the end"
    kill_after_the_save(world, question, unwritable=True)
    replay, request = after_restart(world)
    check(
        replay=(replay, ([("user", question), ("agent", FAILED)], ("failed", "failed"))),
        request=(request, [("user", question), ("assistant", WHOLE), ("user", "next")]))


def log_writable_again_before_the_close(world):
    """Words that couldn't be written at the save go in when the turn closes."""
    question = "hold the end"
    kill_after_the_save(world, question, unwritable=True, kill=False)
    with Agent(world) as agent:
        replay = agent.load()
    check(replay=(replay, ([("user", question), ("agent", WHOLE)], ("idle", "end_turn"))))


def a_mark_counts_only_for_its_own_turn(world):
    """The newest saved turn must be the one the log left open."""
    kill_after_the_save(world, "answer")
    [path] = world.store.rglob("chats.json")
    saved = json.loads(path.read_text(encoding="utf-8"))

    def status(change):
        chats = json.loads(json.dumps(saved))
        change(chats[world.sid]["turns"])
        path.write_text(json.dumps(chats), encoding="utf-8")
        return listed(world)

    check(
        its_own=(status(lambda turns: None), "idle"),
        another_question=(status(lambda turns: turns[-1].update(user="other")), "failed"),
        a_later_turn=(status(lambda turns: turns.append(dict(turns[-1]))), "failed"))


def killed_after_a_note_is_saved(world):
    """A stopped turn saves its note the way a finished one saves its answer."""
    question = "hold first words"
    with Agent(world) as agent:
        agent.new()
        prompt = agent.prompt(question)
        agent.until_shown(FIRST)
        agent.ask("session/cancel", sessionId=world.sid)
        agent.reply(prompt)
    # As a kill between the two writes leaves the log: without its last line.
    [log] = world.store.rglob(f"tasks/{world.sid}.jsonl")
    *kept, last = log.read_bytes().splitlines(keepends=True)
    assert json.loads(last)["type"] == "turn_end", last
    log.write_bytes(b"".join(kept))
    assert (world.saved(), world.closed()) == ([(question, CANCELLED)], []), "not what a kill leaves"
    replay, request = after_restart(world)
    check(
        replay=(replay, ([("user", question), ("agent", FIRST + "\n\n" + FAILED)], ("failed", "failed"))),
        request=(request, [("user", question), ("assistant", CANCELLED), ("user", "next")]))


failed = []
for test in (stop_after_the_first_words, stop_after_a_step, try_again_twice,
             killed_before_the_answer_is_saved, killed_after_the_answer_is_saved,
             killed_after_a_marked_answer_is_saved, killed_after_the_log_could_not_be_written,
             log_writable_again_before_the_close, a_mark_counts_only_for_its_own_turn,
             killed_after_a_note_is_saved):
    # A killed agent's memory service can hold the folder a moment longer.
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        world = World(folder, memory=test in (
            killed_after_the_answer_is_saved, killed_after_a_marked_answer_is_saved,
            killed_after_the_log_could_not_be_written, log_writable_again_before_the_close,
            a_mark_counts_only_for_its_own_turn))
        try:
            test(world)
            print("ok  ", test.__name__, flush=True)
        except Exception:
            failed.append(test.__name__)
            print("FAIL", test.__name__, flush=True)
            traceback.print_exc(file=sys.stdout)
        finally:
            world.close()
sys.exit(f"failed: {', '.join(failed)}" if failed else 0)
