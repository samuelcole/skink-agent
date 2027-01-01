"""What memory hasn't finished with when Skink closes is finished the next time it
runs: the real gateway agent and memory service, with scripted loopback AIs."""
import json
import os
import queue
import shlex
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

CELLO = "I play the cello."
PORTO = "My sister lives in Porto."
LEEDS = "My sister lives in Leeds."
JULIE = "Julie lives in Bergen."
# The service does this at once, by itself, if the name is in an earlier memory.
FORGET_JULIE = "Forget Julie."
# Only an AI can tell what this is about.
FORGET_SISTER = "Forget where my sister lives."
HELLO = "Hello again."
QUIET = 1.5  # seconds in which nothing more may happen


def serve(source, args):
    package_root = Path(source) / "src"
    assert (package_root / "skink_memory/cli.py").is_file(), source
    sys.path.insert(0, str(package_root))
    from skink_memory import cli
    from skink_memory.engine import recall_strategies

    # Facts about one subject are close and others aren't, without a model.
    recall_strategies.embed_texts = lambda model, texts: [
        [float(word in text.lower()) for word in ("cello", "sister", "julie")] for text in texts
    ]
    slow = Path(args[args.index("--storage") + 1]).parent / "slow"
    while slow.exists():
        time.sleep(.05)
    cli.main(args)


class Online(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        name, server = self.path.split("/")[1], self.server
        messages = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["messages"]
        system, said = messages[0]["content"], messages[-1]["content"]
        answer = "OK"
        judging = "Verdict" in system or "cluster of candidate memory records" in system
        if "KeepVerdict" in system:
            said = said.removeprefix("Message:\n")
            server.judged.append((name, said))
            facts = [] if said == HELLO else ["The user asked to forget" + said[6:] if said.startswith("Forget") else said]
            answer = json.dumps(dict(keep=bool(facts), facts=facts, secrets=[], reason="scripted"))
        elif "SameThingVerdict" in system:
            answer = json.dumps(dict(new_is_about="scripted", something_else=[], still_true=[], changed=[1]))
        elif "cluster of candidate memory records" in system:
            rows = [line.split("'")[1::2][:1] + line.split("sequence=")[1].split()[:1]
                    for line in said.splitlines() if line.startswith("- id='")]
            newest = max(rows, key=lambda row: int(row[1]))[0]
            answer = json.dumps(dict(relationship="conflict", canonical_id=newest, reasoning="scripted"))
        else:
            server.chats.append((name, json.dumps(messages)))
        if server.fails and not judging:
            self.send_error(500)
            return
        # Held: no answer until the test is done with it, or the agent hangs up.
        (server.judge if judging else server.chat).wait(20)
        delta = dict(choices=[dict(index=0, delta=dict(content=answer), finish_reason="stop")])
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            self.wfile.write(f"data: {json.dumps(delta)}\n\ndata: [DONE]\n\n".encode())
        except (BrokenPipeError, ConnectionResetError):
            pass


class Pages(BaseHTTPRequestHandler):
    """The browser's page tools. A page doesn't finish loading until the test ends."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        method = request["method"]
        if "id" not in request:
            self.send_response(202)
            self.end_headers()
            return
        if method == "initialize":
            result = dict(protocolVersion="2025-03-26", capabilities=dict(tools={}), serverInfo=dict(name="pages", version="1"))
        elif method == "skink/page_used":
            result = dict(used=False)
        elif method == "tools/list":
            result = dict(tools=[dict(name=name, description=name, inputSchema=dict(type="object", properties={}))
                                 for name in ("webpane_open", "webpane_snapshot", "webpane_point")])
        else:
            self.server.opening.set()
            self.server.loaded.wait(20)
            result = dict(content=[dict(type="text", text="{}")])
        try:
            self.send_response(200)
            self.end_headers()
            self.wfile.write(json.dumps(dict(jsonrpc="2.0", id=request["id"], result=result)).encode())
        except (BrokenPipeError, ConnectionResetError):
            pass


class Agent:
    def __init__(self, skink, account):
        self.skink, self.serial = skink, 0
        self.proc = subprocess.Popen([skink.binary, "gecko", "--gateway", str(skink.root / "store")],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=skink.env)
        self.output, self.notices, self.replies = queue.Queue(), 0, {}
        self.shown = set()  # tasks whose answer is on screen
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        try:
            self.write(skink.route(account))
            assert self.output.get(timeout=10).startswith("skink-agent ")
            self.rpc("initialize", **({"_meta": {"skink": {"severalTasks": True}}} if skink.several else {}))
        except BaseException:
            self.close(kill=True)
            raise

    def read(self):
        for line in self.proc.stdout:
            self.output.put(line)
        self.output.put("")

    def write(self, message):
        print(json.dumps(message), file=self.proc.stdin, flush=True)

    def pump(self, done, what, timeout=30):
        until = time.monotonic() + timeout
        while not done():
            try:
                line = self.output.get(timeout=max(.01, min(.1, until - time.monotonic())))
            except queue.Empty:
                assert time.monotonic() < until, f"timed out: {what}"
                continue
            assert line, f"agent ended: {what}"
            message = json.loads(line)
            method, params = message.get("method"), message.get("params", {})
            if method == "_skink/recalled":
                self.write(dict(jsonrpc="2.0", id=message["id"],
                                result=dict(outcome=dict(outcome="selected", optionId="allow"))))
            elif method == "_skink/memory":
                self.notices += params.get("memorySaveFailed", False)
            elif method == "session/update" and params["update"]["sessionUpdate"] == "agent_message_chunk":
                self.shown.add(params["sessionId"])
            elif method is None and message.get("id") is not None:
                self.replies[message["id"]] = message

    def ask(self, method, **params):
        self.serial += 1
        self.write(dict(jsonrpc="2.0", id=self.serial, method=method, params=params))
        return self.serial

    def rpc(self, method, **params):
        asked = self.ask(method, **params)
        self.pump(lambda: asked in self.replies, method)
        reply = self.replies.pop(asked)
        assert "result" in reply, (method, reply)
        return reply["result"]

    def memory(self, action, **params):
        return self.rpc("_skink/memory", action=action, **params)

    def task(self, servers=()):
        return self.rpc("session/new", cwd=self.skink.tmp, mcpServers=list(servers))["sessionId"]

    def start(self, text, account="first", sid=None):
        """Sends it, and doesn't wait for anything."""
        sid = sid or self.task()
        asked = self.ask("_skink/prompt", sessionId=sid, route=self.skink.route(account),
                         prompt=[dict(type="text", text=text)], _meta=dict(skinkTyped=True))
        return sid, asked

    def say(self, text, account="first", sid=None):
        sid, asked = self.start(text, account, sid)
        self.pump(lambda: asked in self.replies, text)
        assert self.replies[asked].get("result", {}).get("stopReason") == "end_turn", self.replies[asked]
        return sid

    def reply_on_screen(self, text, account="first"):
        """Sends it, and waits for the answer and for its AI to be asked what to keep."""
        sid, _ = self.start(text, account)
        self.pump(lambda: sid in self.shown and (account, text) in self.skink.ai.judged, f"answer to {text}")
        return sid

    def listed(self):
        answer = self.memory("call", name="memory_list", arguments={})
        return sorted(memory["content"] for memory in answer["memories"])

    def quiet(self, seconds=QUIET):
        until = time.monotonic() + seconds
        self.pump(lambda: time.monotonic() > until, "quiet")

    def becomes(self, *wanted):
        """Waits for exactly these to be remembered, and for it to stay so."""
        until = time.monotonic() + 12
        while (now := self.listed()) != sorted(wanted) and time.monotonic() < until:
            self.quiet(.1)
        assert now == sorted(wanted), f"remembered {now}, not {sorted(wanted)}; judged {self.skink.ai.judged}"
        self.quiet()
        now = self.listed()
        assert now == sorted(wanted), f"then remembered {now}, not {sorted(wanted)}"

    def close(self, kill=False):
        if kill:
            self.proc.kill()
        else:
            self.proc.stdin.close()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise AssertionError("closing took more than 10 seconds") from None
        self.reader.join(timeout=5)


class Skink:
    """One person's store, over several runs of the agent."""

    def __init__(self, binary, source, interpreter, tmp, several, kill):
        self.binary, self.tmp, self.root = binary, tmp, Path(tmp)
        self.several, self.kill = several, kill
        self.ai = ThreadingHTTPServer(("127.0.0.1", 0), Online)
        self.ai.daemon_threads = True
        self.ai.judged, self.ai.chats, self.ai.fails = [], [], False
        self.ai.judge, self.ai.chat = threading.Event(), threading.Event()
        self.ai.judge.set()
        self.ai.chat.set()
        threading.Thread(target=self.ai.serve_forever, daemon=True).start()
        python = self.root / "runtime/python/bin/python3.12"
        python.parent.mkdir(parents=True)
        command = shlex.join([interpreter, "-I", "-B", str(Path(__file__).resolve()), "--serve", source])
        # Replace the agent's Python startup command, not its service flags.
        self.errors = self.root / "service.stderr"
        python.write_text(f'#!/bin/sh\nshift 6\nexec {command} "$@" 2>>{shlex.quote(str(self.errors))}\n')
        python.chmod(0o700)
        self.env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(self.root / "runtime"), SKINK_ONLINE_MEMORY="1")
        self.agent = None
        self.open(connect=False)
        self.agent.memory("enable")
        self.agent.memory("connect")

    def route(self, name):
        return dict(api=f"http://127.0.0.1:{self.ai.server_port}/{name}/v1",
                    model="stand-in", key=f"key-{name}", account=name)

    def open(self, account="first", connect=True):
        self.agent = Agent(self, account)
        if connect:
            self.agent.memory("connect")
        return self.agent

    def close(self, kill=None):
        agent, self.agent = self.agent, None
        agent.close(self.kill if kill is None else kill)
        self.ai.judge.set()
        self.ai.chat.set()
        self.slow(False)
        self.ai.judged.clear()
        self.ai.chats.clear()

    def slow(self, on=True):
        """Whether the memory service is still starting."""
        path = self.root / "store/slow"
        path.touch() if on else path.unlink(missing_ok=True)

    def logs(self):
        return sorted((self.root / "store/tasks").glob("*.jsonl"))

    def rewrite(self, change):
        """Changes the events of every task's log."""
        for log in self.logs():
            header, *events = map(json.loads, log.read_text().splitlines())
            for event in events:
                change(event)
            log.write_text("".join(json.dumps(e) + "\n" for e in [header, *events]))

    def end(self):
        try:
            if self.agent:
                self.agent.close(kill=True)
        finally:
            self.ai.judge.set()
            self.ai.chat.set()
            self.ai.shutdown()
            self.ai.server_close()


def closed_while_saving(skink, before, said, after):
    """Closes right after the reply to said, while its AI is asked what to keep."""
    agent = skink.agent
    for text in before:
        agent.say(text)
    skink.ai.judge.clear()
    agent.reply_on_screen(said)
    skink.close()
    agent = skink.open()
    agent.becomes(*after)
    assert skink.ai.judged == [("first", said)], skink.ai.judged
    assert not agent.notices


def remembers(skink):
    closed_while_saving(skink, [CELLO], PORTO, [CELLO, PORTO])


def forgets_by_name(skink):
    agent = skink.agent
    agent.say(CELLO)
    agent.say(JULIE)
    skink.close()
    skink.slow()
    agent = skink.open(connect=False)
    agent.say(FORGET_JULIE)
    skink.close()
    skink.open().becomes(CELLO)


def forgets(skink):
    closed_while_saving(skink, [CELLO, PORTO], FORGET_SISTER, [CELLO])


def slow_memory_keeps_order(skink):
    skink.close()
    skink.slow()
    agent = skink.open(connect=False)
    for text in (CELLO, PORTO, FORGET_SISTER, JULIE):
        agent.say(text)
    skink.close()
    agent = skink.open()
    agent.becomes(CELLO, JULIE)
    assert [said for _, said in skink.ai.judged] == [CELLO, PORTO, FORGET_SISTER, JULIE], skink.ai.judged


def forgotten_before_the_next_question(skink):
    """The first question after a restart isn't answered with what they asked to forget."""
    agent = skink.agent
    agent.say(PORTO)
    skink.ai.judge.clear()
    agent.reply_on_screen(FORGET_SISTER)
    skink.close()
    agent = skink.open()
    agent.say("Where does my sister live?")
    given = "\n".join(chat for _, chat in skink.ai.chats)
    assert "My sister lives in Porto" not in given, given


def only_once(skink):
    """What was finished isn't asked about again, however often Skink starts."""
    skink.agent.say(CELLO)
    skink.agent.say(HELLO)
    for _ in range(2):
        skink.close()
        agent = skink.open()
        agent.becomes(CELLO)
        assert not skink.ai.judged and not agent.notices, skink.ai.judged
    lines = "".join(log.read_text() for log in skink.logs())
    assert lines.count('"memory_done"') == 2, lines


def later_remember_stands(skink):
    """A "Forget ..." that's finished late leaves what was said after it."""
    agent = skink.agent
    agent.say(PORTO)
    skink.ai.judge.clear()
    agent.reply_on_screen(FORGET_SISTER)
    skink.close()
    agent = skink.open("second")
    agent.say(LEEDS, "second")
    assert LEEDS in agent.listed(), agent.listed()
    assert ("second", FORGET_SISTER) not in skink.ai.judged, "another account was asked"
    agent.say(HELLO)
    agent.becomes(LEEDS)
    assert ("first", FORGET_SISTER) in skink.ai.judged, skink.ai.judged


def later_forget_stands(skink):
    """Something to remember that's finished late doesn't undo a newer "Forget ..."."""
    skink.ai.judge.clear()
    skink.agent.reply_on_screen(PORTO)
    skink.close()
    agent = skink.open("second")
    agent.say(FORGET_SISTER, "second")
    agent.say(HELLO)
    agent.becomes()


def clock_set_back(skink):
    """What's said after the clock was set back still counts as newer."""
    agent = skink.agent
    agent.say(PORTO)
    skink.ai.judge.clear()
    agent.reply_on_screen(FORGET_SISTER)
    skink.close()

    def ahead(event):
        if event.get("question") == FORGET_SISTER and "memory" in event:
            event["memory"]["at"] = stamp(timedelta(hours=1))
    skink.rewrite(ahead)
    agent = skink.open("second")
    agent.say(LEEDS, "second")
    agent.say(HELLO)
    agent.becomes(LEEDS)


def stamp(since_now):
    return (datetime.now(timezone.utc) + since_now).strftime("%Y-%m-%dT%H:%M:%S.000Z")


def turned_off_and_on(skink):
    """What waited when memory was turned off isn't saved once it's on again."""
    agent = skink.agent
    agent.say(CELLO)
    skink.ai.judge.clear()
    agent.reply_on_screen(PORTO)
    skink.close()
    agent = skink.open("second")
    agent.memory("disable")
    agent.memory("enable")
    agent.memory("connect")
    agent.say(JULIE)
    agent.becomes(CELLO, JULIE)
    skink.close()
    agent = skink.open()
    agent.becomes(CELLO, JULIE)
    assert not skink.ai.judged, skink.ai.judged


def said_while_off(skink):
    agent = skink.agent
    agent.memory("disable")
    agent.say(PORTO)
    skink.close()
    agent = skink.open(connect=False)
    agent.memory("enable")
    agent.memory("connect")
    agent.becomes()
    assert not skink.ai.judged, skink.ai.judged


def turned_on_again_while_on(skink):
    """The window can send this at every start. It drops nothing."""
    skink.ai.judge.clear()
    skink.agent.reply_on_screen(PORTO)
    skink.close()
    agent = skink.open(connect=False)
    agent.memory("enable")
    agent.memory("connect")
    agent.becomes(PORTO)


def stopped(skink):
    """A message whose answer they stopped isn't saved, as ever."""
    agent = skink.agent
    agent.say(CELLO)
    skink.ai.chat.clear()
    sid, asked = agent.start(PORTO)
    agent.pump(lambda: any(PORTO in chat for _, chat in skink.ai.chats), "its AI is asked")
    agent.write(dict(jsonrpc="2.0", method="session/cancel", params=dict(sessionId=sid)))
    agent.pump(lambda: asked in agent.replies, "the stop")
    assert agent.replies[asked]["result"]["stopReason"] == "cancelled", agent.replies[asked]
    skink.close()
    agent = skink.open()
    agent.becomes(CELLO)
    assert not skink.ai.judged, skink.ai.judged


def closed_while_answering(skink):
    agent = skink.agent
    agent.say(PORTO)
    skink.ai.chat.clear()
    agent.start(FORGET_SISTER)
    agent.pump(lambda: any(FORGET_SISTER in chat for _, chat in skink.ai.chats), "its AI is asked")
    skink.close()
    agent = skink.open()
    agent.becomes()


def closed_while_a_page_opens(skink):
    """An address that only Skink itself was opening went to no AI, and still doesn't."""
    pages = ThreadingHTTPServer(("127.0.0.1", 0), Pages)
    pages.daemon_threads = True
    pages.opening, pages.loaded = threading.Event(), threading.Event()
    threading.Thread(target=pages.serve_forever, daemon=True).start()
    try:
        agent = skink.agent
        agent.say(CELLO)
        sid = agent.task([dict(name="pages", url=f"http://127.0.0.1:{pages.server_port}/mcp",
                               headers=[dict(name="Authorization", value="Bearer " + "a" * 64)])])
        agent.start("Open https://private.example/reset?code=canary-7", sid=sid)
        agent.pump(pages.opening.is_set, "the page to open")
        assert not any("canary-7" in chat for _, chat in skink.ai.chats), skink.ai.chats
        threading.Timer(.5, pages.loaded.set).start()  # quitting waits for it
        skink.close()
        agent = skink.open()
        agent.becomes(CELLO)
        assert not skink.ai.judged and not agent.notices, skink.ai.judged
    finally:
        pages.loaded.set()
        pages.shutdown()
        pages.server_close()


def tried_again(skink):
    """A question cut off by a crash is replaced by its next try, as ever, also
    once its words are saved. Quitting counts as a stop, and its question stays."""
    skink.ai.chat.clear()
    sid, _ = skink.agent.start(PORTO)
    skink.agent.pump(lambda: any(PORTO in chat for _, chat in skink.ai.chats), "its AI is asked")
    skink.close()
    agent = skink.open()
    agent.becomes(PORTO)
    agent.rpc("session/load", sessionId=sid, cwd=skink.tmp, mcpServers=[])
    asked = agent.ask("_skink/prompt", sessionId=sid, route=skink.route("first"),
                      prompt=[dict(type="text", text=PORTO)], _meta=dict(skinkTyped=True, skinkRetry=True))
    agent.pump(lambda: asked in agent.replies, "the next try")
    starts = [line for log in skink.logs() for line in log.read_text().splitlines() if '"turn_start"' in line]
    assert [json.loads(line).get("retry", False) for line in starts] == [False, skink.kill], starts


def try_again(skink, *since, after, restarted=False, at_once=False):
    """A message fails, other things are said, and it's tried again just before
    Skink closes. It's saved as of its first try, so what was said since stands."""
    agent = skink.agent
    sid = agent.task()
    if at_once:  # said in the same second as the first try, and before it
        time.sleep(1.05 - time.time() % 1)
        for text in since:
            agent.say(text)
    skink.ai.fails = True
    _, asked = agent.start(PORTO, sid=sid)
    agent.pump(lambda: asked in agent.replies, "the first try to fail")
    skink.ai.fails = False
    if not at_once:
        for text in since:
            time.sleep(1.02 - time.time() % 1)  # the log has whole seconds
            agent.say(text)
    time.sleep(1.02 - time.time() % 1)
    if restarted:
        skink.close()
        agent = skink.open()
        agent.rpc("session/load", sessionId=sid, cwd=skink.tmp, mcpServers=[])
    skink.ai.judged.clear()
    skink.ai.judge.clear()
    agent.ask("_skink/prompt", sessionId=sid, route=skink.route("first"),
              prompt=[dict(type="text", text=PORTO)], _meta=dict(skinkTyped=True, skinkRetry=True))
    agent.pump(lambda: ("first", PORTO) in skink.ai.judged, "its AI to be asked what to keep")
    starts = [json.loads(line) for line in (skink.root / f"store/tasks/{sid}.jsonl").read_text().splitlines()
              if '"turn_start"' in line]
    assert [start.get("retry", False) for start in starts] == [False, True], starts
    skink.close()
    agent = skink.open()
    agent.becomes(*after)
    assert ("first", PORTO) in skink.ai.judged and not agent.notices, skink.ai.judged
    assert starts[1]["memory"]["at"] == starts[0]["memory"]["at"], starts


def tried_again_after_a_correction(skink):
    try_again(skink, LEEDS, after=[LEEDS])


def tried_again_after_a_forget(skink):
    try_again(skink, LEEDS, FORGET_SISTER, after=[])


def tried_again_after_something_else(skink):
    try_again(skink, CELLO, after=[CELLO, PORTO])


def tried_again_after_a_correction_and_a_restart(skink):
    try_again(skink, LEEDS, after=[LEEDS], restarted=True)


def tried_again_after_a_forget_and_a_restart(skink):
    try_again(skink, LEEDS, FORGET_SISTER, after=[], restarted=True)


def tried_again_after_something_else_and_a_restart(skink):
    try_again(skink, CELLO, after=[CELLO, PORTO], restarted=True)


def tried_again_as_the_newer_of_one_second(skink):
    """What was said just before the first try, in the same second, is older."""
    try_again(skink, LEEDS, after=[PORTO], restarted=True, at_once=True)


def task_deleted(skink, taken_up=False):
    agent = skink.agent
    agent.say(CELLO)
    skink.ai.judge.clear()
    sid = agent.reply_on_screen(PORTO)
    skink.close()
    agent = skink.open(connect=False)
    if taken_up:  # it waits for the service by now
        skink.slow()
        agent.ask("_skink/memory", action="connect")
    agent.rpc("session/delete", sessionId=sid)
    skink.slow(False)
    agent.memory("connect")
    agent.say(HELLO)
    agent.becomes(CELLO)
    assert PORTO not in [said for _, said in skink.ai.judged], skink.ai.judged


def task_deleted_in_line(skink):
    task_deleted(skink, taken_up=True)


def several_tasks(skink):
    """Two tasks at work when it closes. What they said is saved in order."""
    agent = skink.agent
    agent.say(PORTO)
    skink.ai.judge.clear()
    one, _ = agent.start(CELLO)
    agent.pump(lambda: one in agent.shown, CELLO)
    two, _ = agent.start(FORGET_SISTER)
    agent.pump(lambda: any(FORGET_SISTER in chat for _, chat in skink.ai.chats), FORGET_SISTER, 40)
    agent.pump(lambda: two in agent.shown, FORGET_SISTER)
    skink.close()
    agent = skink.open()
    agent.becomes(CELLO)
    assert [said for _, said in skink.ai.judged] == [CELLO, FORGET_SISTER], skink.ai.judged


def signed_out(skink, named=True):
    """Signing in to the same account again later doesn't bring it back."""
    skink.ai.judge.clear()
    skink.agent.reply_on_screen(PORTO, "second")
    skink.close()
    agent = skink.open()
    agent.rpc("_skink/leave", api=skink.route("second")["api"] if named else "", account="second")
    agent.say(HELLO, "second")
    agent.becomes()
    assert ("second", PORTO) not in skink.ai.judged, skink.ai.judged
    assert agent.notices == 1, agent.notices


def signed_out_without_its_address(skink):
    signed_out(skink, named=False)


def waited_too_long(skink):
    """After a week it's dropped, and the person is told."""
    skink.ai.judge.clear()
    skink.agent.reply_on_screen(PORTO)
    skink.close()

    def older(event):
        if "memory" in event and event["type"] == "turn_start":
            event["memory"]["at"] = stamp(timedelta(days=-7, hours=-2))
    skink.rewrite(older)
    agent = skink.open()
    agent.becomes()
    assert not skink.ai.judged, skink.ai.judged
    assert agent.notices == 1, agent.notices


def log_from_before(skink):
    """Release 6 wrote no note, so nothing of its logs is taken up."""
    skink.ai.judge.clear()
    skink.agent.reply_on_screen(PORTO)
    skink.close()
    skink.rewrite(lambda event: event.pop("memory", None))
    agent = skink.open()
    agent.becomes()
    assert not skink.ai.judged and not agent.notices, skink.ai.judged


def damaged_note(skink):
    skink.ai.judge.clear()
    skink.agent.reply_on_screen(PORTO)
    skink.close()
    bad = iter([7, {}, {"id": "x", "at": "now", "on": 1}])

    def damage(event):
        if "memory" in event:
            event["memory"] = next(bad, [])
    skink.rewrite(damage)
    agent = skink.open()
    agent.say(CELLO)
    agent.becomes(CELLO)


# Each runs with one task at a time and with several, and both quits and kills.
CASES = [remembers, forgets_by_name, forgets, slow_memory_keeps_order, forgotten_before_the_next_question,
         only_once, later_remember_stands, later_forget_stands, clock_set_back, turned_off_and_on,
         said_while_off, turned_on_again_while_on, stopped, closed_while_answering, closed_while_a_page_opens, tried_again,
         tried_again_after_a_correction, tried_again_after_a_forget, tried_again_after_something_else,
         tried_again_after_a_correction_and_a_restart, tried_again_after_a_forget_and_a_restart,
         tried_again_after_something_else_and_a_restart, tried_again_as_the_newer_of_one_second,
         task_deleted, task_deleted_in_line,
         several_tasks, signed_out, signed_out_without_its_address, waited_too_long, log_from_before, damaged_note]


def check(case, several, kill, *paths):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        skink = Skink(*paths, tmp, several, kill)
        try:
            case(skink)
        except Exception:
            if skink.errors.exists():
                print(skink.errors.read_text()[-1500:], file=sys.stderr)
            raise
        finally:
            skink.end()


if __name__ == "__main__":
    if sys.argv[1] == "--serve":
        serve(sys.argv[2], sys.argv[3:])
    else:
        source = os.environ.get("SKINK_TEST_MEMORY_SOURCE")
        interpreter = os.environ.get("SKINK_TEST_MEMORY_PYTHON")
        if os.name == "nt" or not (source and interpreter):
            print("Skipped: closed-memory needs a Unix skink-memory checkout and its Python "
                  "(SKINK_TEST_MEMORY_SOURCE and SKINK_TEST_MEMORY_PYTHON).")
            sys.exit(77)
        binary = str(Path(sys.argv[1]).resolve(strict=True))
        source = str(Path(source).resolve(strict=True))
        # Keep the venv entry point; resolving its symlink loses the venv.
        interpreter = os.path.abspath(interpreter)
        wanted = sys.argv[2:]
        failures = []
        for case in CASES:
            if wanted and case.__name__ not in wanted:
                continue
            for several in (False, True):
                if case is several_tasks and not several:
                    continue
                for kill in (False, True):
                    name = f"{case.__name__} ({'several tasks' if several else 'one task'}, {'killed' if kill else 'quit'})"
                    began = time.monotonic()
                    try:
                        check(case, several, kill, binary, source, interpreter)
                        print(f"ok   {name} {time.monotonic() - began:.1f} s", flush=True)
                    except Exception as error:
                        traceback.print_exc()
                        print(f"FAIL {name}: {error}", flush=True)
                        failures.append(name)
        assert not failures, failures
