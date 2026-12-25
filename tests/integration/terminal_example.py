"""Runs examples/terminal/skink.py the way a person would, against tasks-agent,
the scripted local provider tasks.py also uses."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if hasattr(signal, "alarm"):
    signal.alarm(100)

binary, real = sys.argv[1:]
script = Path(__file__).resolve().parents[2] / "examples/terminal/skink.py"


def environment(store, agent=binary):
    return dict(os.environ, SKINK_AGENT=agent, SKINK_STORE=str(store), PYTHONIOENCODING="utf-8")


def run(store, typed, *args, agent=binary):
    return subprocess.run([sys.executable, str(script), *args], input=typed, text=True,
                          encoding="utf-8", capture_output=True, env=environment(store, agent), timeout=60)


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
        assert "Quit Skink Gecko" in second.stderr, second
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
        until(lambda: children(example.pid), example)
        (agent,) = children(example.pid)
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
