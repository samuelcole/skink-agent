"""Runs examples/terminal/skink.py the way a person would, against tasks-agent,
the scripted local provider tasks.py also uses."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread

if hasattr(signal, "alarm"):
    signal.alarm(100)

binary, real = sys.argv[1:]
script = Path(__file__).resolve().parents[2] / "examples/terminal/skink.py"


def environment(store, agent=binary):
    return dict(os.environ, SKINK_AGENT=agent, SKINK_STORE=str(store), PYTHONIOENCODING="utf-8")


def run(store, typed, *args, agent=binary, env=None):
    return subprocess.run([sys.executable, str(script), *args], input=typed, text=True,
                          encoding="utf-8", capture_output=True,
                          env=dict(environment(store, agent), **(env or {})), timeout=60)


with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "store"
    first = run(store, "+\nPlan a weekend in Montreal\nWhat about the train?\n\n", "scripted")
    assert first.returncode == 0 and not first.stderr, first
    assert "Your tasks\n  + New task" in first.stdout, first.stdout
    assert first.stdout.count("Skink: OK") == 2, first.stdout
    assert "You:" not in first.stdout, first.stdout  # They've just typed it.
    print("PASS a new task is sent, answered and followed up")

    again = run(store, "1\n", "scripted")
    assert again.returncode == 0 and not again.stderr, again
    assert "  1. Plan a weekend in Montreal\n" in again.stdout, again.stdout
    said = [again.stdout.index(words) for words in
            ("You: Plan a weekend in Montreal", "You: What about the train?")]
    assert said == sorted(said) and again.stdout.count("Skink: OK") == 2, again.stdout
    print("PASS another run lists the task and shows its conversation")

    # Another program, or this one in another folder, may have started it. The
    # agent opens a conversation only with the folder it was started in.
    store = store.rename(Path(root) / "moved")
    moved = run(store, "1\nAnd back?\n\n", "scripted")
    assert moved.returncode == 0 and not moved.stderr, moved
    assert "You: What about the train?" in moved.stdout and moved.stdout.count("Skink: OK") == 3, moved.stdout
    print("PASS a task that was started in another folder goes on")

    # Someone may be watching the screen: no other task's words appear.
    run(store, "+\nBuy a birthday present\n\n", "scripted")
    last = run(store, "Something small\n\n", "scripted", "--last")
    assert last.returncode == 0 and not last.stderr, last
    assert "You: Buy a birthday present" in last.stdout and last.stdout.count("Skink: OK") == 2, last.stdout
    assert "Montreal" not in last.stdout and "Your tasks" not in last.stdout, last.stdout
    empty = run(Path(root) / "empty", "", "scripted", "--last")
    assert empty.returncode and empty.stderr == "There are no tasks yet.\n", empty
    print("PASS --last goes on with the newest task and shows no other")

    # A task from another model isn't in the agent's list of conversations.
    other = Path(root) / "other"
    run(other, "+\nName a tree\n\n", "scripted")
    chats = json.loads((other / "chats.json").read_text(encoding="utf-8"))
    (other / "codex").mkdir()
    chats = {key.replace("native", "codex"): dict(chat, cwd="/elsewhere") for key, chat in chats.items()}
    (other / "codex/chats.json").write_text(json.dumps(chats), encoding="utf-8")
    (other / "chats.json").write_text("{}", encoding="utf-8")
    (log,) = (other / "tasks").iterdir()
    log.rename(log.with_name(log.name.replace("native", "codex")))
    items = other / "items/items.json"
    items.write_text(items.read_text(encoding="utf-8").replace("native-", "codex-"), encoding="utf-8")
    for typed, args in (("1\n", ()), ("", ("--last",))):
        refused = run(other, typed, "scripted", *args)
        assert "probably started with another model" in refused.stdout + refused.stderr, refused
        assert "Traceback" not in refused.stderr and "Skink: OK" not in refused.stdout, refused
    print("PASS a task from another model says why it won't open")

    # What a model or another program wrote can't drive the terminal.
    (store / "items/items.json").write_text((store / "items/items.json").read_text(encoding="utf-8").replace(
        "Buy a", "Buy\\u001b[2J\\u009b2J\\u0007 a"), encoding="utf-8")
    codes = run(store, "+\nsay \x1b]52;c;eA==\x07this\n\n3\n", "scripted")
    assert codes.returncode == 0 and "Buy[2J2J a" in codes.stdout, codes
    assert "You: say ]52;c;eA==this" in codes.stdout, codes
    assert not set(codes.stdout) & {"\x1b", "\x07", "\x9b"}, codes
    print("PASS control codes don't reach the terminal")

    # "Your messages stay on this computer" is true only of a model's file.
    for args in (("--gateway",), ("scripted", "--lats"), ("--last",)):
        wrong = run(store, "", *args)
        assert wrong.returncode and "--codex" in wrong.stderr and not wrong.stdout, wrong
    print("PASS an option it doesn't know is refused")

    # A copy with tools would otherwise wait for ever.
    asks = Path(root) / "asks.py"
    asks.write_text("""import json, sys
for line in sys.stdin:
    message = json.loads(line)
    if message.get("method") == "session/prompt":
        print(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "session/request_permission", "params": {"toolCall": {"title": "Open a page"}}}), flush=True)
        assert json.loads(sys.stdin.readline())["result"]["outcome"]["outcome"] == "cancelled"
        result = {"stopReason": "end_turn"}
    else:
        result = {"items": [], "item": {"identifier": "a", "text": "hello"}, "sessionId": "native-1"}
    print(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": result}), flush=True)
""", encoding="utf-8")
    # Windows cannot start a shebang script as an executable. Run this one
    # stand-in through Python; keep real pipes and the example's ACP loop.
    launch = """import os, runpy, subprocess, sys
popen = subprocess.Popen
def start(args, **options):
    assert args[0] == os.environ['SKINK_AGENT'], args
    return popen([sys.executable, *args], **options)
subprocess.Popen = start
runpy.run_path(sys.argv.pop(1), run_name='__main__')
"""
    asked = subprocess.run([sys.executable, "-c", launch, str(script), "scripted"],
                           input="+\nhello\n\n", text=True, encoding="utf-8", capture_output=True,
                           env=environment(Path(root) / "asked", str(asks)), timeout=60)
    assert asked.returncode == 0 and not asked.stderr and "[Not allowed: Open a page]" in asked.stdout, asked
    assert not (Path(root) / "asked" / "agent.log").read_text(encoding="utf-8"), asked
    print("PASS a request for permission is refused, not left waiting")

    usage = run(store, "")
    assert usage.returncode and "--codex" in usage.stderr and not usage.stdout, usage
    print("PASS nothing starts until a model is chosen")

    # The agent's own log stays out of the chat, and says why it didn't start.
    missing = run(store, "", str(store / "missing.gguf"), agent=real)
    assert missing.returncode and "stopped: Skink agent startup failed" in missing.stderr, missing
    assert len(missing.stderr.splitlines()) == 1, missing
    unbuilt = run(store, "", "scripted", agent=str(store / "nothing"))
    assert unbuilt.returncode and "Build it first" in unbuilt.stderr, unbuilt
    print("PASS an agent that can't start says why")

    # The agent takes at most 4 KB for a task's words.
    long = run(store, "+\n" + "x" * 5000 + "\n+\nshorter\n\n", "scripted")
    assert long.returncode == 0 and not long.stderr, long
    assert "[That didn't work" in long.stdout and "Skink: OK" in long.stdout, long.stdout
    (store / "items/items.json").write_text("torn", encoding="utf-8")
    torn = run(store, "", "scripted")
    assert torn.returncode and "items_unreadable" in torn.stderr, torn
    assert "Traceback" not in torn.stderr, torn
    print("PASS a refused request is reported, not a crash")

class OnlineAI(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        self.rfile.read(int(self.headers["Content-Length"]))
        assert self.path == "/v1/chat/completions", self.path
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(b'data: {"choices":[{"delta":{"content":"Pack a blanket."},'
                         b'"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')


@contextmanager
def connect(store, agent, model, env, mode):
    with subprocess.Popen([agent, mode, model, str(store)], text=True, encoding="utf-8", env=env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as app:
        if mode == "gecko":
            assert app.stdout.readline().startswith("skink-agent ")

        def call(method, **params):
            print(json.dumps(dict(jsonrpc="2.0", id=1, method=method, params=params)),
                  file=app.stdin, flush=True)
            for line in app.stdout:
                reply = json.loads(line)
                if reply.get("id") == 1:
                    assert "result" in reply, reply
                    return reply["result"]
            raise AssertionError("agent closed before replying")

        call("initialize", protocolVersion=1)
        yield call
        app.stdin.close()
        assert app.wait(timeout=15) == 0


def browser_task(store, port, agent=binary, model="scripted", env=None):
    # Start the same provider as the example, but speak the browser protocol
    # to route just this turn to a stand-in gateway.
    with connect(store, agent, model, env, "gecko") as call:
        item = call("skink/items", action="add", text="Plan a picnic")["item"]
        sid = call("session/new", cwd=str(store), mcpServers=[])["sessionId"]
        call("skink/items", action="update", id=item["identifier"], sessionId=sid)
        result = call("_skink/prompt", sessionId=sid,
                      prompt=[{"type": "text", "text": "Plan a picnic"}],
                      route={"api": f"http://127.0.0.1:{port}/v1", "model": "test-online",
                             "key": "fixture-bearer", "account": "fixture-account"})
        assert result["stopReason"] == "end_turn", result
        if model == "scripted":
            call("session/prompt", sessionId=sid,
                 prompt=[{"type": "text", "text": "Zoom in"}],
                 _meta={"skinkControl": "zoom_in",
                        "skinkControlId": "1c9c7d44-f13f-4441-b1a5-615f17335412"})
        # A shortcut receipt isn't an AI answer, and the raw gateway/account
        # identity must not leak in the load result.
        loaded = call("session/load", sessionId=sid, cwd=str(store), mcpServers=[])
        assert loaded["_meta"] == {"workingDir": str(store), "extensionResults": [],
                                   "skinkLastAnswerProvider": "online"}, loaded


with tempfile.TemporaryDirectory() as root, ThreadingHTTPServer(("127.0.0.1", 0), OnlineAI) as server:
    store = Path(root) / "store"
    codex_store = Path(root) / "codex-store"
    fixture = Path(real).resolve().parent / "fixture"
    assert (fixture / ("codex.exe" if os.name == "nt" else "codex")).is_file()
    codex_env = dict(PATH=str(fixture), HOME=root, USERPROFILE=root,
                     ACCOUNT="chatgpt", CONFIG='{"mcp_servers": {}}')
    thread = Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        browser_task(store, server.server_port)
        browser_task(codex_store, server.server_port, real, "--codex",
                     dict(os.environ, **codex_env))
    finally:
        server.shutdown()
        thread.join()

    resumed = run(store, "Then what?\n\n", "scripted", "--last")
    assert resumed.returncode == 0 and not resumed.stderr, resumed
    old_answer = resumed.stdout.index("Skink: Pack a blanket.")
    prompt = resumed.stdout.index("Message (Enter to quit):", old_answer)
    assert resumed.stdout.index("Skink: OK", prompt) > prompt, resumed.stdout
    notice = "Your next message will be answered by the model on this computer."
    assert resumed.stdout.count(notice) == 1 and notice in resumed.stdout[old_answer:prompt], resumed.stdout
    print("PASS a gateway-to-local continuation names the next AI before the prompt")

    same = run(store, "\n", "scripted", "--last")
    assert same.returncode == 0 and not same.stderr, same
    assert "Skink: OK" in same.stdout and notice not in same.stdout, same.stdout
    print("PASS the same AI doesn't get a switch notice")

    # An older answer still has a provider, but the last answer doesn't.
    # The example must not say the older provider answered last.
    (log,) = (store / "tasks").glob("*.jsonl")
    events = [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]
    latest = max(i for i, event in enumerate(events) if event.get("type") == "turn_start")
    assert events[latest].pop("provider") == "native"
    malformed = events[:latest] + [dict(events[latest], controlId=None)] + events[latest + 1:]
    def fixed(words):
        return [dict(event, provider="native") if i == latest else
                dict(event, text=words) if i > latest and event.get("type") == "text" else event
                for i, event in enumerate(events)]

    def action_record(kind):
        history = fixed("I clicked the button.")
        history.insert(latest + 1, {"type": kind, "action": 1})
        return history

    guessed = {}
    for case, history in (("missing provider", events),
                          ("missing turn start", events[:latest] + events[latest + 1:]),
                          ("malformed receipt", malformed),
                          ("fixed reply", fixed("That didn't work. Try asking again.")),
                          ("empty fallback", fixed("Nothing to add.")),
                          ("page fallback", fixed("That didn't work. Check the page before trying again.")),
                          ("action correction", fixed("That isn't done. Skink didn't press or type anything on this page.")),
                          ("action start only", action_record("action_start")),
                          ("action end only", action_record("action_end")),
                          ("length fallback", fixed("The AI ran out of room before it could answer. Try asking for something shorter."))):
        log.write_text("".join(json.dumps(event) + "\n" for event in history), encoding="utf-8")
        with connect(store, binary, "scripted", None, "acp") as call:
            sid = call("skink/items")["items"][0]["sessionId"]
            meta = call("session/load", sessionId=sid, cwd=str(store), mcpServers=[])["_meta"]
            if "skinkLastAnswerProvider" in meta:
                guessed[case] = meta["skinkLastAnswerProvider"]
        unknown = run(store, "\n", "scripted", "--last")
        assert unknown.returncode == 0 and not unknown.stderr, unknown
        assert "Skink: Pack a blanket." in unknown.stdout, unknown.stdout
        if notice in unknown.stdout:
            guessed[case + " notice"] = True
    if not guessed:
        print("PASS an older known answer does not stand in for a newer unknown answer")

    codex = run(codex_store, "Then what?\n\n", "--codex", "--last", agent=real, env=codex_env)
    assert codex.returncode == 0 and not codex.stderr, codex
    old_answer = codex.stdout.index("Skink: Pack a blanket.")
    prompt = codex.stdout.index("Message (Enter to quit):", old_answer)
    codex_notice = "Your next message will be answered by OpenAI through Codex."
    assert codex_notice in codex.stdout[old_answer:prompt], codex.stdout
    assert "Skink: marigold" in codex.stdout[prompt:], codex.stdout
    print("PASS a gateway-to-Codex continuation names the next AI before the prompt")

    system = Path(root) / "system.txt"
    page = run(store, "Show me that passage.\n\n", "scripted", "--last",
               env={"SKINK_TEST_SYSTEM_PROMPT": str(system)})
    assert page.returncode == 0 and "Skink: OK" in page.stdout, page
    instructions = system.read_text(encoding="utf-8")
    assert "cannot browse the web, open pages, or highlight passages" in instructions, instructions
    assert "ask which page to open before controlling it" not in instructions, instructions
    assert "pages__" not in instructions, instructions
    print("PASS the instructions for a resumed terminal task don't offer browser actions")

    events = [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()]
    assert events[-1]["type"] == "turn_end"
    events.insert(-1, {"type": "hand_back", "tool": "pages__webpane_open",
                       "url": "https://library.example/hours", "asked": "When does the library close?",
                       "text": ""})
    log.write_text("".join(json.dumps(event) + "\n" for event in events), encoding="utf-8")
    page = run(store, "Write a birthday greeting.\n\n", "scripted", "--last",
               env={"SKINK_TEST_SYSTEM_PROMPT": str(system)})
    assert page.returncode == 0 and "Skink: OK" in page.stdout, page
    instructions = system.read_text(encoding="utf-8")
    page_promise = ("The page you hadn't opened yet is being opened now" in instructions
                    or "search, open its page and read it" in instructions
                    or "Write a birthday greeting." not in instructions)
    assert not guessed and not page_promise, (guessed, instructions if page_promise else "")
    new_events = [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()][len(events):]
    assert new_events and new_events[-1]["type"] == "turn_end", new_events
    assert not any(event["type"] == "hand_back" for event in new_events), new_events
    print("PASS a terminal message neither promises nor re-offers a saved browser step")


def children(pid):
    found = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True)
    return [int(child) for child in found.stdout.split()]


def start(store, agent=binary, **extra):
    return subprocess.Popen(
        [sys.executable, str(script), "scripted"], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True,
        env=dict(environment(store, agent), **extra))


def until(ready, example):
    end = time.monotonic() + 30
    while not ready():
        assert example.poll() is None and time.monotonic() < end, "it never got that far"
        time.sleep(0.02)


# Ctrl-C in a terminal goes to the whole foreground process group. This one
# must stop the answer and leave both the example and its agent running.
if os.name == "posix":
    # A shell's background job ignores Ctrl-C, and so would what it starts.
    signal.signal(signal.SIGINT, signal.default_int_handler)
    with tempfile.TemporaryDirectory() as root:
        store, thinking = Path(root) / "store", Path(root) / "thinking"
        example = start(store, SKINK_TEST_THINKING=str(thinking))
        print("+\nwait-please", file=example.stdin, flush=True)
        until(thinking.exists, example)
        second = run(store, "", "scripted")
        assert second.returncode and "is using this store" in second.stderr, second
        assert "Quit Skink," in second.stderr, second
        os.killpg(example.pid, signal.SIGINT)
        out, errors = example.communicate("hello again\n", timeout=30)
        assert example.returncode == 0 and not errors, (out, errors)
        assert "[Stopped.]" in out and out.index("[Stopped.]") < out.index("Skink: OK"), out
        (item,) = json.loads((store / "items/items.json").read_text(encoding="utf-8"))["items"]
        assert item["text"] == "wait-please", item
    print("PASS Ctrl-C stops the answer, and the task goes on")

    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "store"
        store.mkdir()
        (store / "agent.log").write_text("a reason from an earlier run\n")
        example = start(store)
        for line in example.stdout:
            if "+ New task" in line:
                break
        (agent,) = children(example.pid)
        os.kill(agent, signal.SIGKILL)
        time.sleep(0.5)  # so that its end of the pipe has closed
        out, errors = example.communicate("+\nhello\n", timeout=30)
        assert example.returncode and errors.startswith("skink-agent stopped: no reason given"), errors
        assert "Traceback" not in errors, errors
    print("PASS an agent that dies is reported, not a crash")

    # Ctrl-C while the model loads leaves no agent behind to hold the store.
    with tempfile.TemporaryDirectory() as root:
        slow = Path(root) / "slow"
        slow.write_text("#!/bin/sh\nexec sleep 60\n")
        slow.chmod(0o755)
        example = start(Path(root) / "store", str(slow))
        # Kept from the look that found it: pgrep can miss a process for a
        # moment while it becomes another program, as this one does.
        found = []
        until(lambda: found.extend(children(example.pid)) or found, example)
        (agent,) = found
        time.sleep(0.5)
        os.killpg(example.pid, signal.SIGINT)
        out, errors = example.communicate(timeout=30)
        assert example.returncode == 0 and not errors, (out, errors)
        try:
            os.kill(agent, 0)
        except ProcessLookupError:
            pass
        else:
            raise AssertionError("the agent is still running")
    print("PASS Ctrl-C while the model loads stops the agent too")
