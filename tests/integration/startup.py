"""The opt-in background startup load (SKINK_BACKGROUND_LOAD=1, gecko mode,
local provider only): the ready line and every request that doesn't touch
the model (initialize, skink/items, session/new, session/load, session/list)
answer before the model finishes loading in the background; a request that
does need the model (session/prompt) waits for that load, and reports
whatever it ends in; the opt-in's own notification (_skink/model) goes out
exactly once; a cancel or stdin EOF during the wait returns promptly rather
than waiting out the whole load; and a failed startup load (too little
memory, a missing model file) still lets every later request retry, in-band,
without ever trying to load twice at once. Without the opt-in, nothing here
is reachable at all: startup is unchanged, byte-for-byte (see memory_fit.py
for its own, fuller coverage of that unchanged path)."""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

binary = Path(sys.argv[1]).resolve()
model = Path(sys.argv[2]).resolve()
if hasattr(signal, "alarm"):
    signal.alarm(290)

GiB = 1024**3
READY = "skink-agent 0.2.0\n"


def memory_state_file(root, available, pressured=False):
    path = root / "memory-state"
    path.write_text(f"{available} {1 if pressured else 0}\n")
    return path


class Agent:
    """A gecko-mode agent, read one line at a time so a reply can be told
    apart from the notifications (session/update, _skink/model) that can
    arrive interleaved with it. Replies are kept in arrival order, so a
    request that answers before another one that was sent first can still
    be told apart from one that didn't."""

from memory_runtime import make_runtime

    def __init__(self, store, source, env):
        self.proc = subprocess.Popen(
            [binary, "gecko", source, str(store)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            env=env,
            text=True,
        )
        self.serial = 0
        self.log = []  # every message read, in arrival order
        self.pending = {}  # request id -> index into self.log, not yet claimed

    def ready(self):
        line = self.proc.stdout.readline()
        assert line == READY, line

    def send(self, method, **params):
        self.serial += 1
        msg = {
            "jsonrpc": "2.0",
            "id": self.serial,
            "method": method,
            "params": params,
        }
        print(json.dumps(msg), file=self.proc.stdin, flush=True)
        return self.serial

    def _read_one(self):
        line = self.proc.stdout.readline()
        assert line, "agent disconnected"
        message = json.loads(line)
        self.log.append(message)
        if "id" in message and "method" not in message:
            self.pending[message["id"]] = len(self.log) - 1
        return message

    def wait(self, request_id):
        while request_id not in self.pending:
            self._read_one()
        return self.log[self.pending.pop(request_id)]

    def call(self, method, **params):
        return self.wait(self.send(method, **params))

    def notifications(self, method):
        return [m for m in self.log if m.get("method") == method]

    def wait_for_notification(self, method, index=0):
        """Reads until the notification at this 0-based index exists."""
        while len(self.notifications(method)) <= index:
            self._read_one()
        return self.notifications(method)[index]

    def close(self, timeout=30):
        self.proc.stdin.close()
        return self.proc.wait(timeout)


def prompt_params(sid, text="Repeat the word marigold and nothing else."):
    return dict(sessionId=sid, prompt=[{"type": "text", "text": text}])


# 1-8. The whole fast path: the ready line, initialize's own "loading"
# status, every model-free request answering at once (even one, items,
# sent while a prompt is itself waiting), the prompt itself only finishing
# once the (artificially delayed) load actually ends, and the opt-in's own
# notification landing exactly once, with the final "ready" status.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    env = dict(os.environ, SKINK_BACKGROUND_LOAD="1", SKINK_TEST_LOAD_SECONDS="2")
    agent = Agent(root / "store", model, env)
    try:
        began = time.monotonic()
        agent.ready()
        assert time.monotonic() - began < 1, "the ready line waited for the load"

        began = time.monotonic()
        init = agent.call("initialize", protocolVersion=1)
        assert time.monotonic() - began < 1, "initialize waited for the load"
        status = init["result"]["_meta"]["skink"]["model"]
        assert status == {"state": "loading"}, status

        began = time.monotonic()
        items = agent.call("skink/items")
        assert time.monotonic() - began < 1, "an empty items list waited for the load"
        assert items["result"]["items"] == [], items

        added = agent.call("skink/items", action="add", text="write the report")
        assert added["result"]["item"]["text"] == "write the report", added

        began = time.monotonic()
        new = agent.call(
            "session/new", cwd=str(root / "store"), mcpServers=[]
        )
        assert time.monotonic() - began < 1, "session/new waited for the load"
        sid = new["result"]["sessionId"]

        began = time.monotonic()
        loaded = agent.call(
            "session/load", sessionId=sid, cwd=str(root / "store"), mcpServers=[]
        )
        assert time.monotonic() - began < 1, "session/load waited for the load"
        assert loaded["result"]["_meta"]["workingDir"] == str(root / "store"), loaded

        began = time.monotonic()
        listed = agent.call("session/list")
        assert time.monotonic() - began < 1, "session/list waited for the load"
        assert listed["result"]["sessions"] == [], listed

        prompt_began = time.monotonic()
        prompt_id = agent.send("session/prompt", **prompt_params(sid))

        # Sent after the prompt, while it's still waiting on the load: a
        # request that doesn't need the model must still answer at once,
        # with the prompt's own reply nowhere in sight yet.
        assert prompt_id not in agent.pending, "the prompt answered too soon"
        began = time.monotonic()
        agent.call("skink/items")
        assert time.monotonic() - began < 1, "items waited behind a waiting prompt"
        assert prompt_id not in agent.pending, "items should answer before the prompt"

        prompt = agent.wait(prompt_id)
        elapsed = time.monotonic() - prompt_began
        assert elapsed >= 1.5, f"the prompt finished before the load could have: {elapsed}"
        assert prompt["result"]["stopReason"] == "end_turn", prompt

        ready_models = agent.notifications("_skink/model")
        assert len(ready_models) == 1, ready_models
        assert ready_models[0]["params"] == {"state": "ready"}, ready_models
    finally:
        assert agent.close() == 0
print("PASS the ready line, every model-free request and items-while-waiting all answer before the load ends")

# While the model loads: the first-day suggestions are listed and one is
# accepted at once, and a chat that ChatGPT started opens at once. Going on with
# it here is refused at once without a yes. With one it waits for the load, and
# stays in the store it came from.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    store = root / "store"
    cwd = str(store)
    foreign = "codex-1"
    env = dict(os.environ, SKINK_BACKGROUND_LOAD="1")
    agent = Agent(store, model, env)
    try:
        agent.ready()
        sid = agent.call("session/new", cwd=cwd, mcpServers=[])["result"]["sessionId"]
        first = "Repeat the word marigold and nothing else."
        assert "result" in agent.call("session/prompt", **prompt_params(sid, first))
    finally:
        assert agent.close() == 0
    chats = json.loads((store / "chats.json").read_text(encoding="utf-8"))
    (store / "codex").mkdir(exist_ok=True)
    theirs = store / "codex" / "chats.json"
    theirs.write_text(json.dumps({foreign: chats[sid]}), encoding="utf-8")
    (store / "tasks" / f"{foreign}.jsonl").write_bytes(
        (store / "tasks" / f"{sid}.jsonl").read_bytes()
    )

    agent = Agent(store, model, dict(env, SKINK_TEST_LOAD_SECONDS="8"))
    try:
        agent.ready()
        began = time.monotonic()
        init = agent.call("initialize", protocolVersion=1)
        assert init["result"]["_meta"]["skink"]["model"] == {"state": "loading"}, init

        offered = agent.call("skink/suggestions")["result"]["suggestions"]
        assert len(offered) == 3, offered
        taken = agent.call(
            "skink/suggestions", action="accept", id=offered[0]["identifier"]
        )["result"]["item"]
        assert taken["text"] == offered[0]["text"], taken
        assert len(agent.call("skink/suggestions")["result"]["suggestions"]) == 2

        agent.call("session/load", sessionId=foreign, cwd=cwd, mcpServers=[])
        replayed = json.dumps(agent.notifications("session/update"))
        assert first in replayed, replayed
        before = theirs.read_bytes()
        words = "Now repeat the word heron and nothing else."
        refused = agent.call("session/prompt", **prompt_params(foreign, words))
        assert refused["error"]["data"] == {"reason": "other_provider"}, refused
        assert theirs.read_bytes() == before, "a refusal changed the chat"
        assert time.monotonic() - began < 4, "something waited for the load"
        assert not agent.notifications("_skink/model"), "the load ended too soon to tell"

        prompt_id = agent.send(
            "session/prompt",
            **prompt_params(foreign, words),
            _meta={"skinkShare": True},
        )
        # A waiting turn holds up neither list.
        assert len(agent.call("skink/suggestions")["result"]["suggestions"]) == 2
        dismissed = agent.call(
            "skink/suggestions", action="dismiss", id=offered[1]["identifier"]
        )
        assert "result" in dismissed, dismissed
        assert len(agent.call("skink/items")["result"]["items"]) == 1
        assert not agent.notifications("_skink/model"), "the load ended too soon to tell"
        assert prompt_id not in agent.pending, "the prompt answered too soon"

        prompt = agent.wait(prompt_id)
        assert prompt["result"]["stopReason"] == "end_turn", prompt
        assert agent.notifications("_skink/model")[0]["params"] == {"state": "ready"}
        turns = json.loads(theirs.read_text(encoding="utf-8"))[foreign]["turns"]
        assert [turn["user"] for turn in turns] == [first, words], turns
        assert turns[1]["assistant"].strip(), turns
        ours = json.loads((store / "chats.json").read_text(encoding="utf-8"))
        assert foreign not in ours, "the chat moved to this provider's store"
    finally:
        assert agent.close() == 0
print("PASS suggestions and another provider's chat work while the model loads")

# 9. A cancel sent while a prompt is waiting on the load returns promptly,
# the ordinary cancelled path, rather than waiting out the whole load.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    env = dict(os.environ, SKINK_BACKGROUND_LOAD="1", SKINK_TEST_LOAD_SECONDS="6")
    agent = Agent(root / "store", model, env)
    try:
        agent.ready()
        sid = agent.call("session/new", cwd=str(root / "store"), mcpServers=[])[
            "result"
        ]["sessionId"]
        began = time.monotonic()
        prompt_id = agent.send("session/prompt", **prompt_params(sid))
        time.sleep(0.3)  # let the worker thread actually start waiting
        cancel = agent.call("session/cancel", sessionId=sid)
        assert cancel["result"] == {}, cancel
        prompt = agent.wait(prompt_id)
        elapsed = time.monotonic() - began
        assert elapsed < 3, f"cancel waited out the load: {elapsed}"
        assert prompt["result"]["stopReason"] == "cancelled", prompt
    finally:
        assert agent.close() == 0
print("PASS cancelling a prompt that's waiting on the load returns promptly, as cancelled")

# 10. Closing stdin while the load is still in flight (no request ever
# waiting on it) exits 0 promptly too: the destructor's own abandon flag,
# not a cancelled request, is what breaks the delay here.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    env = dict(os.environ, SKINK_BACKGROUND_LOAD="1", SKINK_TEST_LOAD_SECONDS="8")
    agent = Agent(root / "store", model, env)
    began = time.monotonic()
    agent.ready()
    code = agent.close(timeout=5)
    elapsed = time.monotonic() - began
    assert code == 0, code
    assert elapsed < 5, f"stdin EOF mid-load didn't exit promptly: {elapsed}"
print("PASS stdin EOF mid-load exits 0 promptly, not after the whole load")

# 11. _skink/memory's retain/delete path (Inference::prepare) waits for the
# startup load too, rather than refusing at once under pressure with a
# required figure the load hasn't set yet.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB, pressured=True)
    # The service starts first, so there has to be one.
    runtime = root / "runtime"
    make_runtime(runtime, Path(__file__).with_name("memory_child.py").read_text(encoding="utf-8"))
    env = dict(
        os.environ,
        SKINK_MEMORY_RUNTIME=str(runtime),
        SKINK_BACKGROUND_LOAD="1",
        SKINK_TEST_LOAD_SECONDS="2",
        SKINK_TEST_MEMORY_STATE=str(state),
    )
    agent = Agent(root / "store", model, env)
    try:
        agent.ready()
        assert "result" in agent.call("_skink/memory", action="enable")

        began = time.monotonic()
        retain_id = agent.send(
            "_skink/memory", action="call", name="retain",
            arguments={"content": "I like tea."},
        )
        refusal = agent.wait(retain_id)
        elapsed = time.monotonic() - began
        assert elapsed >= 1.5, f"refused before the load could have finished: {elapsed}"
        data = refusal["error"]["data"]
        assert data["reason"] == "memory", refusal
        assert data["required"] > 0, "required was never set by the load that just ran"
        assert data["available"] == 64 * GiB, data
    finally:
        assert agent.close() == 0
print("PASS a retain under pressure waits for the startup load, reporting the real required figure")

# 12. Too little memory for the startup load: the notification and a later
# request both report "memory", in-band, exactly the same structured data;
# the items list is unaffected; and once memory frees up, a fresh request
# (not one that was itself waiting) retries on its own and succeeds,
# sending no second notification for that retry.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 1 * GiB)
    env = dict(
        os.environ, SKINK_BACKGROUND_LOAD="1", SKINK_TEST_MEMORY_STATE=str(state)
    )
    agent = Agent(root / "store", model, env)
    try:
        agent.ready()
        agent.call("initialize", protocolVersion=1)
        listed = agent.call("skink/items")
        assert listed["result"]["items"] == [], listed
        sid = agent.call("session/new", cwd=str(root / "store"), mcpServers=[])[
            "result"
        ]["sessionId"]

        failed = agent.call("session/prompt", **prompt_params(sid))
        data = failed["error"]["data"]
        assert data["reason"] == "memory", failed
        assert data["available"] == 1 * GiB, data
        required = data["required"]
        assert required > data["available"], data

        # The prompt's own error and this notification come from two
        # independent threads with no ordering between them: wait for the
        # notification itself rather than assuming the reply already
        # implied it had arrived.
        agent.wait_for_notification("_skink/model")
        models = agent.notifications("_skink/model")
        assert len(models) == 1, models
        assert models[0]["params"] == {
            "state": "failed",
            "reason": "memory",
            "required": required,
            "available": 1 * GiB,
        }, models

        memory_state_file(root, 64 * GiB)
        retry = agent.call("session/prompt", **prompt_params(sid, "hello again"))
        assert retry["result"]["stopReason"] == "end_turn", retry
        # The retry loaded on its own; it must never repeat the startup
        # notification.
        assert agent.notifications("_skink/model") == models, agent.notifications(
            "_skink/model"
        )
    finally:
        assert agent.close() == 0
print("PASS too little memory for the startup load fails in-band and the agent recovers once memory frees up")

# 13. A missing local model file: the same shape as scenario 12, but for the
# file being missing rather than memory, and recovering once the file is
# actually there.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    missing = root / "models" / "missing.gguf"
    env = dict(os.environ, SKINK_BACKGROUND_LOAD="1")
    agent = Agent(root / "store", missing, env)
    try:
        agent.ready()
        agent.call("initialize", protocolVersion=1)
        listed = agent.call("skink/items")
        assert listed["result"]["items"] == [], listed
        sid = agent.call("session/new", cwd=str(root / "store"), mcpServers=[])[
            "result"
        ]["sessionId"]

        failed = agent.call("session/prompt", **prompt_params(sid))
        assert failed["error"]["data"] == {"reason": "model_missing"}, failed

        agent.wait_for_notification("_skink/model")
        models = agent.notifications("_skink/model")
        assert len(models) == 1, models
        assert models[0]["params"] == {
            "state": "failed",
            "reason": "model_missing",
        }, models

        missing.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(model, missing)
        retry = agent.call("session/prompt", **prompt_params(sid, "hello again"))
        assert retry["result"]["stopReason"] == "end_turn", retry
        assert agent.notifications("_skink/model") == models, agent.notifications(
            "_skink/model"
        )
    finally:
        assert agent.close() == 0
print("PASS a missing local model file fails in-band and the agent recovers once the file is there")

# 14. A model file that exists but won't load (corrupt) gets the generic
# load_failed startup reason, with no special in-band reason of its own: a
# prompt against it falls back to the ordinary turn_failed, the process
# stays up, the list still works, and a good file in its place recovers.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    corrupt = root / "models" / "corrupt.gguf"
    corrupt.parent.mkdir(parents=True, exist_ok=True)
    corrupt.write_bytes(b"not a real gguf file")
    env = dict(os.environ, SKINK_BACKGROUND_LOAD="1")
    agent = Agent(root / "store", corrupt, env)
    try:
        agent.ready()
        listed = agent.call("skink/items")
        assert listed["result"]["items"] == [], listed
        sid = agent.call("session/new", cwd=str(root / "store"), mcpServers=[])[
            "result"
        ]["sessionId"]

        failed = agent.call("session/prompt", **prompt_params(sid))
        assert failed["error"]["data"] == {"reason": "turn_failed"}, failed

        agent.wait_for_notification("_skink/model")
        models = agent.notifications("_skink/model")
        assert len(models) == 1, models
        assert models[0]["params"] == {
            "state": "failed",
            "reason": "load_failed",
        }, models

        shutil.copy(model, corrupt)
        retry = agent.call("session/prompt", **prompt_params(sid, "hello again"))
        assert retry["result"]["stopReason"] == "end_turn", retry
        assert agent.notifications("_skink/model") == models, agent.notifications(
            "_skink/model"
        )
    finally:
        assert agent.close() == 0
print("PASS a corrupt model file fails as load_failed/turn_failed, and a good file in its place recovers")

# 15. Without the opt-in, none of this is reachable: no _meta on initialize,
# no _skink/model ever, and a startup refusal still exits 3 with the exact
# memory line on stdout, before the ready line - unchanged (memory_fit.py
# covers this path more fully; this just confirms the opt-in's own
# machinery never activates by accident).
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 1 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    env.pop("SKINK_BACKGROUND_LOAD", None)
    run = subprocess.run(
        [binary, "gecko", model, root / "store"],
        input=b"",
        capture_output=True,
        env=env,
        timeout=30,
    )
    assert run.returncode == 3, run
    out = run.stdout.decode()
    assert out.startswith("skink-agent memory "), out
    _, _, required_s, available_s = out.strip().split(" ")
    assert int(available_s) == 1 * GiB, out
    assert int(required_s) > int(available_s), out
    assert out.count("\n") == 1, out  # exactly the one line, nothing else
    assert "_skink" not in out and "_meta" not in out, out
print("PASS without the opt-in, startup is unchanged: no _meta, no _skink/model, the same exit 3")

# 16. Without the opt-in, but with plenty of memory: the ordinary
# synchronous startup still works, and initialize still carries no _meta.
with tempfile.TemporaryDirectory() as root:
    root = Path(root)
    state = memory_state_file(root, 64 * GiB)
    env = dict(os.environ, SKINK_TEST_MEMORY_STATE=str(state))
    env.pop("SKINK_BACKGROUND_LOAD", None)
    agent = Agent(root / "store", model, env)
    try:
        agent.ready()
        init = agent.call("initialize", protocolVersion=1)
        assert "_meta" not in init["result"], init
    finally:
        assert agent.close() == 0
print("PASS without the opt-in, initialize carries no _meta even when startup succeeds")
