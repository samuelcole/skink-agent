"""The life of a question Skink asks before it does something: answered, stopped,
run out of time, reloaded, or asked while a page closes. Each test looks from
four sides on their own: what the client is sent, what a reload of the task
replays, what the next request to the AI holds, and what the page was sent.

The AI and the pages server are stand-ins on this computer. Where the order of
two things matters, the agent's own test gates or the pages server hold it at an
exact point. Two tests can't be held that way and say so: one sends Stop and a
yes together many times, and one goes by the clock, with a second to spare."""
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ACT = "pages__webpane_act"
SEARCH = "pages__web_search"
PRESS = {"actions": [{"ref": "e1", "do": "click", "why": "To carry on", "effect": "none"}]}
PRESSED = [{"ref": "e1", "do": "click"}]
BUTTON = {"role": "button", "name": "Next", "under": "", "secret": False,
          "clickAlwaysAsks": False, "enterAlwaysAsks": False}
ORIGIN, OTHER = "https://ok.example", "https://other.example"
ANSWER = "That's the answer."
CANCELLED = "[Cancelled before finishing.]"
WAIT = 20  # seconds, for anything that should take a moment
ALLOW, DENY = "allow", "deny"
# Too long to have been typed, so a search for it asks once something was remembered.
QUERY = "opening hours " * 30


class AI(BaseHTTPRequestHandler):
    """Presses the button when the question says "press", searches the web when
    it says "search", and says a few words after that or to anything else. Given
    the page back, it does what the test chose. Keeps every request."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        server = self.server
        reply = {"content": "OK"}  # to one of Skink's own questions beside the turn
        if "tools" in request:
            server.requests.append(request["messages"])
            reply = self.plan(request["messages"])
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.say(reply, "tool_calls" if "tool_calls" in reply else "stop")
            self.wfile.write(b"data: [DONE]\n\n")
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass  # stopped

    def plan(self, messages):
        last = max(at for at, message in enumerate(messages) if message["role"] == "user")
        question = messages[last]["content"]
        if "Handed back the page" in question:
            question = self.server.given_back
        made = [made["function"]["name"] for message in messages[last:] for made in message.get("tool_calls") or []]
        if ACT not in made and SEARCH not in made:
            if "press" in question:
                return call(ACT, PRESS)
            if "search" in question:
                return call(SEARCH, {"query": QUERY})
        return {"content": "Next." if question == "next" else ANSWER}

    def say(self, delta, finish):
        data = {"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
        self.wfile.write(f"data: {json.dumps(data)}\n\n".encode())
        self.wfile.flush()


def call(name, arguments):
    return {"tool_calls": [{"index": 0, "id": "call1", "function": {
        "name": name, "arguments": json.dumps(arguments)}}]}


class Pages(BaseHTTPRequestHandler):
    """The browser's page tools, on a page with one button. Keeps what it is sent."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        server = self.server
        origin = server.origin
        if server.hold and server.hold(request):
            server.hold = None  # once
            server.held.set()
            server.released.wait(2 * WAIT)
        result = {}
        if request["method"] == "tools/list":
            names = ["webpane_act", "webpane_snapshot", "webpane_targets", *server.more]
            result = {"tools": [{"name": name, "description": name, "inputSchema": {"type": "object"}}
                                for name in names]}
        elif request["method"] == "tools/call":
            name, asked = request["params"]["name"], request["params"]["arguments"]
            result = {"content": [{"type": "text", "text": "ok"}], "structuredContent": {"ok": True}}
            if name == "webpane_targets":
                count = len(asked["refs"])
                result["structuredContent"] = {
                    "origin": origin, "document": "doc-1", "choices": [None] * count,
                    "targets": [BUTTON] * count, "around": [""] * count, "holds": [""] * count}
            elif name == "webpane_act":
                server.presses += asked["actions"]
                if server.taken:
                    server.taken -= 1
                    result = {"isError": True, "content": [{"type": "text", "text": "They are using it."}],
                              "structuredContent": {"skink": "page_in_use", "site": origin}}
            elif name != "webpane_snapshot":
                server.others.append((name, asked))
        elif request["method"] == "skink/page_used":
            result = {"used": False}
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result}).encode())


class World:
    """One store, with its AI and its pages. Agents come and go."""

    def __init__(self, root):
        self.root, self.store = Path(root), Path(root) / "store"
        self.env = dict(os.environ)
        self.ai = self.serve(AI)
        self.ai.requests, self.ai.given_back = [], "press"
        self.pages, self.other_pages = self.window(ORIGIN), self.window(OTHER)
        self.sid = None

    @staticmethod
    def serve(handler):
        server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        return server

    def window(self, origin):
        """A page of its own, for one task."""
        pages = self.serve(Pages)
        pages.origin, pages.presses, pages.others, pages.more, pages.taken = origin, [], [], [], 0
        pages.hold, pages.held, pages.released = None, threading.Event(), threading.Event()
        return pages

    def close(self):
        self.pages.released.set()
        for server in (self.ai, self.pages, self.other_pages):
            server.shutdown()
            server.server_close()

    def chat(self, pages=None):
        return {"cwd": str(self.root), "mcpServers": [{
            "name": "pages", "url": f"http://127.0.0.1:{(pages or self.pages).server_port}/mcp",
            "headers": [{"name": "Authorization", "value": "Bearer test-only"}]}]}

    def log(self):
        [path] = self.store.rglob(f"tasks/{self.sid}.jsonl")
        return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


class Agent:
    def __init__(self, world, several=False, **env):
        self.world, self.messages, self.serial = world, [], 0
        self.news, self.gone, self.writing = threading.Condition(), False, threading.Lock()
        self.proc = subprocess.Popen([sys.argv[1], "gecko", "--gateway", str(world.store)],
                                     env={**world.env, **env},
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, encoding="utf-8")
        self.write({"api": f"http://127.0.0.1:{world.ai.server_port}/v1", "model": "test-model",
                    "key": "test-only"})
        assert self.proc.stdout.readline().startswith("skink-agent ")
        threading.Thread(target=self.read, daemon=True).start()
        self.ask("initialize", protocolVersion=1, **({"_meta": {"skink": {"severalTasks": True}}} if several else {}))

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
        assert wrong or self.proc.returncode == 0, f"the agent ended with {self.proc.returncode}"

    def read(self):
        for line in self.proc.stdout:
            message = json.loads(line)
            # The window lets an online AI hear what was remembered. That question
            # isn't one of the agent's own to the person.
            if message.get("method") == "_skink/recalled":
                self.write(says(message, ALLOW))
            with self.news:
                self.messages.append(message)
                self.news.notify_all()
        with self.news:
            self.gone = True
            self.news.notify_all()

    def write(self, *messages):
        """All of them in one write, so they arrive together and in this order."""
        with self.writing:
            self.proc.stdin.write("".join(json.dumps(message) + "\n" for message in messages))
            self.proc.stdin.flush()

    def request(self, method, **params):
        self.serial += 1
        return {"jsonrpc": "2.0", "id": self.serial, "method": method, "params": params}

    def send(self, method, **params):
        self.write(self.request(method, **params))
        return self.serial

    def until(self, found, what, wait=WAIT):
        with self.news:
            self.news.wait_for(lambda: self.gone or any(map(found, self.messages)), wait)
            for message in self.messages:
                if found(message):
                    return message
        raise AssertionError(f"never came: {what}")

    def reply(self, number):
        return self.until(lambda m: m.get("id") == number and "method" not in m, f"reply {number}")

    def ask(self, method, **params):
        return self.reply(self.send(method, **params))

    def prompt(self, text, **meta):
        """Sends a message the person typed."""
        return self.send("session/prompt", sessionId=self.world.sid, prompt=[{"type": "text", "text": text}],
                         _meta={"skinkTyped": True, **meta})

    def hand_back(self):
        """What the window sends when the person gives the page back with its button."""
        return self.send("session/prompt", sessionId=self.world.sid,
                         prompt=[{"type": "text", "text": "Handed back the page"}], _meta={"skinkHandBack": True})

    def item(self, sid, origin=ORIGIN):
        """Puts a task on the list, with its page open. Returns what closes that page."""
        item = self.ask("skink/items", action="add", text="Book")["result"]["item"]["identifier"]
        assert "result" in self.ask("skink/items", action="update", id=item, sessionId=sid, page=origin + "/")
        return {"action": "update", "id": item, "page": None, "closedPage": True}

    def new(self, pages=None):
        self.world.sid = self.ask("session/new", **self.world.chat(pages))["result"]["sessionId"]

    def load(self):
        self.messages.clear()
        assert "result" in self.ask("session/load", sessionId=self.world.sid, **self.world.chat())
        return shown(self.messages, self.world.sid)

    def question(self, after=0):
        """Waits for a question to the person, and returns it."""
        def found(message):
            return message.get("method") == "session/request_permission" and \
                self.messages.index(message) >= after
        return self.until(found, "a question")

    def stop(self):
        return self.request("session/cancel", sessionId=self.world.sid)


def says(question, option):
    """The person's answer to a question, as the window sends it."""
    return {"jsonrpc": "2.0", "id": question["id"],
            "result": {"outcome": {"outcome": "selected", "optionId": option}}}


def shown(messages, sid):
    """What a client has on screen for a task after these messages: the words,
    each step with what became of it and of its question, the questions that
    were put to the person, and the task's status. How words were split over
    messages, and everything else in them, is left out.

    Everything must be addressed to this task, and only a waiting task may name
    a question it is waiting for. A question is named by the step
    it's about. It counts only if it comes as the window expects it: just after
    the task is said to be waiting for that very question, about a step the task
    has shown. Otherwise it's listed as it came, which no test expects."""
    screen, steps, status, questions, waiting = [], {}, None, [], None
    for message in messages:
        if "method" not in message:
            continue
        assert message["params"]["sessionId"] == sid, f"sent to another task: {message}"
        if message["method"] == "_skink/task":
            task = message["params"]["task"]
            status = (task["status"], task.get("stopReason"))
            # The window shows a question for as long as the task names one.
            assert task["status"] == "waiting" or "waiting" not in task, f"still names a question: {task}"
            waiting = task.get("waiting")
        if message["method"] == "session/request_permission":
            about = message["params"]["toolCall"]
            expected = {"requestId": message["id"], "toolCallId": about.get("toolCallId"), "title": about.get("title")}
            in_order = waiting == expected and about.get("toolCallId") in steps and \
                screen[steps[about["toolCallId"]]][1] == about["title"]
            questions.append(about["title"] if in_order else ("out of order", waiting, expected))
        if message["method"] != "_skink/task":
            waiting = None
        if message["method"] != "session/update":
            continue
        update = message["params"]["update"]
        kind = update["sessionUpdate"]
        if kind in ("user_message_chunk", "agent_message_chunk"):
            who, text = kind.split("_")[0], update["content"]["text"]
            if who == "agent" and screen and screen[-1][0] == "agent":
                text = screen.pop()[1] + text
            screen.append((who, text))
        elif kind == "tool_call":
            steps[update["toolCallId"]] = len(screen)
            screen.append(("step", update["title"], update["status"], None, []))
        elif kind == "tool_call_update":
            at = steps[update["toolCallId"]]
            skink = update.get("_meta", {}).get("skink", {})
            _, title, state, answer, lines = screen[at]
            screen[at] = ("step", title, update.get("status", state), skink.get("permission", answer),
                          [(line["status"], line["text"]) for line in skink.get("steps", [])] or lines)
    return {"screen": screen, "status": status, "questions": questions}


def offers(messages):
    """How many times the client was offered the page to hand back."""
    return sum("handBack" in message.get("params", {}).get("update", {}).get("_meta", {}).get("skink", {})
               for message in messages)


def told(request):
    """What an AI was told, without Skink's own instructions."""
    out = []
    for message in request:
        if message["role"] == "system":
            continue
        if message.get("content"):
            out.append((message["role"], message["content"]))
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


@contextmanager
def gate(folder, name="gate"):
    """A place where the agent stops until the test says go: see docs/testing.md.
    Gives a function that waits for the agent to get there, and holds it until
    the function given back is called."""
    path = os.path.join(folder, name)
    os.mkfifo(path)

    def arrive():
        # Opening it for writing works only once the agent is waiting to read it.
        deadline = time.monotonic() + WAIT
        while True:
            try:
                held = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
                break
            except OSError:
                assert time.monotonic() < deadline, "the agent never got to the gate"
                time.sleep(.01)

        def go():
            os.write(held, b"g")
            os.close(held)
        return go
    yield path, arrive


def listed(agent):
    """The task's status in a list. Asked after a message, it says how things
    stand once the agent has dealt with that message."""
    [task] = agent.ask("session/list")["result"]["sessions"]
    return task["_meta"]["status"]


def listed_as(agent, sid):
    """The same, for one task of several."""
    return {task["sessionId"]: task["_meta"]["status"]
            for task in agent.ask("session/list")["result"]["sessions"]}.get(sid)


def closes(world):
    """How each question in the task's log was closed."""
    return [event["outcome"] for event in world.log() if event["type"] == "permission_close"]


QUESTION = "press it"
LEFT = [("skipped", "Left \u201cNext\u201d alone")]
DONE = [("completed", "Clicked \u201cNext\u201d")]
NEXT = [("user", "next"), ("agent", "Next.")]
NO_ANSWER = "There was no answer, so Skink stopped there."
NOT_DONE = ("Not done: the user didn't answer in time. They didn't say no. Don't try it again now. "
            "Tell them it wasn't done because there was no answer.")
# In the process that asked, an online AI's own steps stay in the conversation.
UNANSWERED = [("user", QUESTION), ("call", ACT), ("tool", NOT_DONE), ("assistant", NO_ANSWER), ("user", "next")]


def step(status, answer, lines, name=ACT):
    return ("step", name, status, answer, lines)


def a_yes_with_stop_right_behind_it(world):
    """The yes is taken first, and Stop comes while the question is being closed.
    The yes was given, but it's no longer wanted by the time of the press."""
    talk = [("user", QUESTION), ("assistant", CANCELLED), ("user", "next")]
    with gate(world.root) as (path, arrive), Agent(world, SKINK_TEST_GATE_APPROVE=path) as agent:
        agent.new()
        prompt = agent.prompt(QUESTION)
        question = agent.question()
        # If the agent looks at the button again before it hears of the Stop, the
        # page keeps it waiting until it has.
        world.pages.hold = lambda request: request.get("params", {}).get("name") == "webpane_targets"
        agent.write(says(question, ALLOW))
        go = arrive()  # it has the yes, and nothing else can be heard until it goes on
        stop = agent.stop()
        agent.write(stop)
        go()
        agent.reply(stop["id"])
        world.pages.released.set()
        reply = agent.reply(prompt)
        live = shown(agent.messages, world.sid)
        request_before_restart = next_request(world, agent)
    replay, request = after_restart(world)
    stopped = [("user", QUESTION), step("failed", "allowed", LEFT)]
    check(
        reply=(reply.get("result"), {"stopReason": "cancelled"}),
        live=(live, {"screen": stopped, "status": ("cancelled", "cancelled"), "questions": [ACT]}),
        replay=(replay, {"screen": stopped + [("agent", CANCELLED), *NEXT],
                         "status": ("idle", "end_turn"), "questions": []}),
        closes=(closes(world), ["allowed"]),
        request_before_restart=(request_before_restart, talk),
        request=(request, talk + [("assistant", "Next."), ("user", "next")]),
        presses=(world.pages.presses, []))


def stop_with_a_yes_right_behind_it(world):
    """Both arrive in one piece, Stop first. The yes counts for nothing, then and
    later: the same press asks again.

    Which of the two the agent has dealt with when the question closes isn't the
    test's to choose: the yes can be taken while the question is still open, or
    come too late to be taken at all. So it's done many times over. On a Mac the
    yes was taken about one time in three."""
    times = 20
    talk = [("user", QUESTION), ("assistant", CANCELLED)] * times + [("user", "next")]
    with Agent(world) as agent:
        agent.new()
        replies, lives = [], []
        for _ in range(times):
            seen = len(agent.messages)
            prompt = agent.prompt(QUESTION)
            question = agent.question(seen)
            stop = agent.stop()
            agent.write(stop, says(question, ALLOW))
            replies.append(agent.reply(prompt).get("result"))
            lives.append(shown(agent.messages[seen:], world.sid))
        request_before_restart = next_request(world, agent)
        presses_then = list(world.pages.presses)
        # Asked again, it's a new question, and only its own yes presses.
        seen = len(agent.messages)
        again = agent.prompt(QUESTION)
        second = agent.question(seen)
        waiting = listed(agent)
        agent.write(says(second, ALLOW))
        assert agent.reply(again)["result"]["stopReason"] == "end_turn"
        later = shown(agent.messages[seen:], world.sid)
    replay, request = after_restart(world)
    stopped = [("user", QUESTION), step("failed", "cancelled", LEFT)]
    pressed = [("user", QUESTION), step("completed", "allowed", DONE), ("agent", ANSWER)]
    check(
        replies=(replies, [{"stopReason": "cancelled"}] * times),
        lives=(lives, [{"screen": stopped, "status": ("cancelled", "cancelled"), "questions": [ACT]}] * times),
        asked_again=((second["id"] != question["id"], waiting), (True, "waiting")),
        later=(later, {"screen": pressed, "status": ("idle", "end_turn"), "questions": [ACT]}),
        replay=(replay, {"screen": (stopped + [("agent", CANCELLED)]) * times + NEXT + pressed,
                         "status": ("idle", "end_turn"), "questions": []}),
        closes=(closes(world), ["cancelled"] * times + ["allowed"]),
        request_before_restart=(request_before_restart, talk),
        request=(request, talk + [("assistant", "Next."), ("user", QUESTION), ("assistant", ANSWER),
                                  ("user", "next")]),
        presses=((presses_then, world.pages.presses), ([], PRESSED)))


def a_question_that_ran_out_is_reloaded(world):
    """Reloaded at once when the time is up, before the agent has done anything
    about it, then once the turn is over, then by a new process. The question is
    never put again, and each reload shows what the client was shown."""
    talk = [("user", QUESTION), ("assistant", NO_ANSWER), ("user", "next")]
    with gate(world.root) as (path, arrive), \
            Agent(world, SKINK_TEST_PERMISSION_SECONDS="1", SKINK_TEST_GATE_APPROVE_TIMEOUT=path) as agent:
        agent.new()
        prompt = agent.prompt(QUESTION)
        agent.question()
        go = arrive()  # the time is up
        before = len(agent.messages)
        assert "result" in agent.ask("session/load", sessionId=world.sid, **world.chat())
        after = len(agent.messages)
        at_once = shown(agent.messages[before:after], world.sid)
        go()
        reply = agent.reply(prompt)
        live = shown(agent.messages[:before] + agent.messages[after:], world.sid)
        status_after = listed(agent)
        reloaded = agent.load()
        request_after_reload = next_request(world, agent)
    replay, request = after_restart(world)
    ran_out = [("user", QUESTION), step("failed", "expired", LEFT), ("agent", NO_ANSWER)]
    check(
        reply=(reply.get("result"), {"stopReason": "end_turn"}),
        live=(live, {"screen": ran_out, "status": ("idle", "end_turn"), "questions": [ACT]}),
        at_once=(at_once, {"screen": [("user", QUESTION), step("pending", None, [])],
                           "status": ("running", None), "questions": []}),
        status_after=(status_after, "idle"),
        reloaded=(reloaded, {"screen": ran_out, "status": ("idle", "end_turn"), "questions": []}),
        replay=(replay, {"screen": ran_out + NEXT, "status": ("idle", "end_turn"), "questions": []}),
        closes=(closes(world), ["expired"]),
        request_after_reload=(request_after_reload, talk),
        request=(request, talk + [("assistant", "Next."), ("user", "next")]),
        presses=(world.pages.presses, []))


def a_yes_after_the_time_is_up(world):
    """It counts for nothing, and it doesn't answer the next question either.

    The yes is sent a second after the time is up. An agent stalled for longer
    than that would fail this wrongly, and one that listens less than a second
    too long would pass."""
    limit, spare = 1, 1
    talk = [("user", QUESTION), ("assistant", NO_ANSWER), ("user", "next")]
    with Agent(world, SKINK_TEST_PERMISSION_SECONDS=str(limit)) as agent:
        agent.new()
        prompt = agent.prompt(QUESTION)
        question = agent.question()
        # By the clock, whatever the agent has said by then: an agent that goes
        # on listening past its own time must not pass. Its clock started a
        # moment before this one.
        time.sleep(limit + spare)
        agent.write(says(question, ALLOW))
        reply = agent.reply(prompt)
        live = shown(agent.messages, world.sid)
        request_before_restart = next_request(world, agent)
        presses_then = list(world.pages.presses)
        # The old yes is no answer to a new question about the same press.
        seen = len(agent.messages)
        again = agent.prompt(QUESTION)
        second = agent.question(seen)
        agent.write(says(question, ALLOW))
        still = (listed(agent), list(world.pages.presses))
        agent.write(says(second, ALLOW))
        assert agent.reply(again)["result"]["stopReason"] == "end_turn"
        later = shown(agent.messages[seen:], world.sid)
    replay, request = after_restart(world)
    ran_out = [("user", QUESTION), step("failed", "expired", LEFT), ("agent", NO_ANSWER)]
    pressed = [("user", QUESTION), step("completed", "allowed", DONE), ("agent", ANSWER)]
    check(
        reply=(reply.get("result"), {"stopReason": "end_turn"}),
        live=(live, {"screen": ran_out, "status": ("idle", "end_turn"), "questions": [ACT]}),
        still_asking=(still, ("waiting", [])),
        later=(later, {"screen": pressed, "status": ("idle", "end_turn"), "questions": [ACT]}),
        replay=(replay, {"screen": ran_out + NEXT + pressed,
                         "status": ("idle", "end_turn"), "questions": []}),
        closes=(closes(world), ["expired", "allowed"]),
        request_before_restart=(request_before_restart, UNANSWERED),
        request=(request, talk + [("assistant", "Next."), ("user", QUESTION), ("assistant", ANSWER),
                                  ("user", "next")]),
        presses=((presses_then, world.pages.presses), ([], PRESSED)))


LEFT_TO_THEM = "Skink left ok.example to you."
LEFT_STEP = [("user", QUESTION), step("failed", "allowed", LEFT), ("agent", LEFT_TO_THEM)]
LOOKED = step("completed", None, [], "pages__webpane_snapshot")
GIVEN_BACK = [("user", QUESTION), ("assistant", LEFT_TO_THEM), ("user", "Handed back the page"),
              ("assistant", CANCELLED), ("user", "next")]


FINISHED = ('Finished.\n1. Done: click button "Next".\nThe page may have changed. Take a fresh '
            'webpane_snapshot before acting again.')


def leave_a_step(world, agent):
    """The person takes the page as Skink goes to press, so the press is left to
    them and the page is theirs to hand back. Returns what closes the page."""
    agent.new()
    closing = agent.item(world.sid)
    world.pages.taken = 1
    prompt = agent.prompt(QUESTION)
    agent.write(says(agent.question(), ALLOW))
    assert agent.reply(prompt)["result"]["stopReason"] == "end_turn"
    assert (shown(agent.messages, world.sid)["screen"], offers(agent.messages)) == (LEFT_STEP, 1), shown(agent.messages, world.sid)
    assert world.pages.presses == PRESSED, "the page was never asked to press"
    return closing


def a_page_closes_under_a_question_about_something_else(world):
    """Given the page back, Skink asks about a web search, and then the page is
    closed. The work on the page ends, but the question was never about the
    page: it stays open, its yes still counts, and the search is made."""
    world.pages.more = ["web_search"]
    world.ai.given_back = "search"
    with Agent(world) as agent:
        closing = leave_a_step(world, agent)
    # As if something remembered had been used in this chat. Only then does a
    # search nobody typed ask first.
    [chats] = world.store.rglob("chats.json")
    kept = json.loads(chats.read_text(encoding="utf-8"))
    for turn in kept[world.sid]["turns"]:
        turn["recalled"] = True
    chats.write_text(json.dumps(kept), encoding="utf-8")
    with Agent(world) as agent:
        opened = (agent.load()["screen"], offers(agent.messages))
        seen = len(agent.messages)
        prompt = agent.hand_back()
        question = agent.question(seen)
        closed = agent.ask("skink/items", **closing)
        still = listed(agent)
        agent.write(says(question, ALLOW))
        reply = agent.reply(prompt)
        live = agent.messages[seen:]
        request_before_restart = next_request(world, agent)
    with Agent(world) as agent:
        replay, replayed = agent.load(), list(agent.messages)
        request = next_request(world, agent)
    searched = step("completed", "allowed", [], SEARCH)
    check(
        opened=(opened, (LEFT_STEP, 1)),
        asks=(question["params"]["toolCall"]["title"], SEARCH),
        closed=("result" in closed, True),
        still_asking=(still, "waiting"),
        reply=(reply.get("result"), {"stopReason": "cancelled"}),
        live=((shown(live, world.sid), offers(live)),
              ({"screen": [("user", ""), LOOKED, searched], "status": ("cancelled", "cancelled"),
               "questions": [SEARCH]}, 0)),
        replay=((replay, offers(replayed)),
                ({"screen": LEFT_STEP + [("user", ""), LOOKED, searched, ("agent", CANCELLED), *NEXT],
                  "status": ("idle", "end_turn"), "questions": []}, 0)),
        closes=(closes(world), ["allowed", "allowed"]),
        request_before_restart=(request_before_restart, GIVEN_BACK),
        request=(request, GIVEN_BACK + [("assistant", "Next."), ("user", "next")]),
        searches=(world.pages.others, [("web_search", {"query": QUERY})]),
        presses=(world.pages.presses, PRESSED))


def a_page_closes_under_a_question_about_it(world):
    """Given the page back, Skink asks about a press on it, and then the page is
    closed. The question goes with the page, and a yes after that presses nothing."""
    with Agent(world) as agent:
        closing = leave_a_step(world, agent)
        seen = len(agent.messages)
        prompt = agent.hand_back()
        question = agent.question(seen)
        closed = agent.ask("skink/items", **closing)
        agent.write(says(question, ALLOW))
        reply = agent.reply(prompt)
        live = agent.messages[seen:]
        request_before_restart = next_request(world, agent)
    with Agent(world) as agent:
        replay, replayed = agent.load(), list(agent.messages)
        request = next_request(world, agent)
    withdrawn = step("failed", "cancelled", LEFT)
    check(
        asks=(question["params"]["toolCall"]["title"], ACT),
        closed=("result" in closed, True),
        reply=(reply.get("result"), {"stopReason": "cancelled"}),
        live=((shown(live, world.sid), offers(live)),
              ({"screen": [("user", ""), LOOKED, withdrawn], "status": ("cancelled", "cancelled"), "questions": [ACT]}, 0)),
        replay=((replay, offers(replayed)),
                ({"screen": LEFT_STEP + [("user", ""), LOOKED, withdrawn, ("agent", CANCELLED), *NEXT],
                  "status": ("idle", "end_turn"), "questions": []}, 0)),
        closes=(closes(world), ["allowed", "cancelled"]),
        # In the process that asked, an online AI's own steps stay in the conversation.
        request_before_restart=(request_before_restart,
                                [GIVEN_BACK[0], ("call", ACT), ("tool", "They are using it."), *GIVEN_BACK[1:]]),
        request=(request, GIVEN_BACK + [("assistant", "Next."), ("user", "next")]),
        # Only the first one, which the page refused because the person was using it.
        presses=(world.pages.presses, PRESSED))


def another_tasks_page_closes_under_a_question(world):
    """Two tasks, each with a page of its own. One is given its page back and asks
    about a press on it, and then the other's page is closed. The question stays
    open, and its yes presses on the page it was about."""
    with Agent(world, several=True) as agent:
        agent.new(world.other_pages)
        closing = agent.item(world.sid, OTHER)
        leave_a_step(world, agent)
        seen = len(agent.messages)
        prompt = agent.hand_back()
        question = agent.question(seen)
        closed = agent.ask("skink/items", **closing)
        still = listed_as(agent, world.sid)
        agent.write(says(question, ALLOW))
        reply = agent.reply(prompt)
        live = agent.messages[seen:]
        request_before_restart = next_request(world, agent)
    with Agent(world) as agent:
        replay, replayed = agent.load(), list(agent.messages)
        request = next_request(world, agent)
    pressed = [("user", ""), LOOKED, step("completed", "allowed", DONE), ("agent", ANSWER)]
    talk = [*GIVEN_BACK[:3], ("assistant", ANSWER), ("user", "next")]
    check(
        closed=("result" in closed, True),
        still_asking=(still, "waiting"),
        reply=(reply.get("result"), {"stopReason": "end_turn"}),
        live=((shown(live, world.sid), offers(live)),
              ({"screen": pressed, "status": ("idle", "end_turn"), "questions": [ACT]}, 0)),
        # The offer made before the page was given back is still in the record.
        replay=((replay, offers(replayed)),
                ({"screen": LEFT_STEP + pressed + NEXT, "status": ("idle", "end_turn"), "questions": []}, 1)),
        closes=(closes(world), ["allowed", "allowed"]),
        # In the process that asked, an online AI's own steps stay in the conversation,
        # and with them the look Skink took at the page when it was given back.
        request_before_restart=(request_before_restart, [
            ("user", QUESTION), ("call", ACT), ("tool", "They are using it."), ("assistant", LEFT_TO_THEM),
            ("user", "Handed back the page"), ("call", "pages__webpane_snapshot"), ("tool", "ok"),
            ("call", ACT), ("tool", FINISHED), ("assistant", ANSWER), ("user", "next")]),
        request=(request, talk + [("assistant", "Next."), ("user", "next")]),
        # The one the page refused, and the one after the yes. Nothing on the other page.
        presses=((world.pages.presses, world.other_pages.presses), (PRESSED * 2, [])))

TESTS = (a_yes_with_stop_right_behind_it, stop_with_a_yes_right_behind_it,
         a_question_that_ran_out_is_reloaded, a_yes_after_the_time_is_up,
         a_page_closes_under_a_question_about_something_else, a_page_closes_under_a_question_about_it,
         another_tasks_page_closes_under_a_question)
# These two hold the agent at one of its gates, which do nothing on Windows.
GATED = (a_yes_with_stop_right_behind_it, a_question_that_ran_out_is_reloaded)
chosen = [test for test in TESTS if not sys.argv[2:] or test.__name__ in sys.argv[2:]]
assert chosen, f"no such test: {sys.argv[2:]}"
failed = []
for test in chosen:
    if test in GATED and not hasattr(os, "mkfifo"):
        print("skip", test.__name__, "(Windows has no gates)", flush=True)
        continue
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        world = World(folder)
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
