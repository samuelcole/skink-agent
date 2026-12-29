"""Sites the person visits: kept with memory on, erased for good, told only to the local model."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from datetime import datetime, timedelta
from pathlib import Path

from memory_runtime import make_runtime

binary = sys.argv[1]
SHOP, NEWS = "https://lantern-shop.example", "https://morning-news.example"
NOW = int(time.time() * 1000)
# FROM BEFORE has the scripted model answer yes to a yes-or-no question.
ASKS = "Which sites FROM BEFORE do I read? SHOW"


@contextmanager
def start(root, runtime, model="native", on=True, mode="gecko"):
    env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(runtime), SKINK_ONLINE_MEMORY="1")
    env.pop("SKINK_VISITS", None)
    if on:
        env["SKINK_VISITS"] = "1"
    with subprocess.Popen([binary, mode, model, str(root)], stdin=-1, stdout=-1, encoding="utf-8", env=env) as proc:
        def send(**message):
            print(json.dumps(dict(jsonrpc="2.0", **message)), file=proc.stdin, flush=True)

        def rpc(method, **params):
            send(id=1, method=method, params=params)
            said, guarded = "", []
            for line in proc.stdout:
                m = json.loads(line)
                if m.get("method") == "_skink/recalled":
                    guarded += m["params"]["contents"]
                    send(id=m["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
                elif m.get("id") == 1:
                    return m, said, guarded
                update = m.get("params", {}).get("update", {})
                if update.get("sessionUpdate") == "agent_message_chunk":
                    said += update["content"]["text"]
            raise AssertionError("agent disconnected")

        try:
            if mode == "gecko":
                assert proc.stdout.readline().startswith("skink-agent ")
            assert "result" in rpc("initialize", protocolVersion=1)[0]
            rpc.send = send
            yield rpc
        finally:
            proc.stdin.close()
            proc.wait(timeout=15)


def visits(rpc, action, **more):
    answer = rpc("skink/visits", action=action, **more)[0]
    assert "result" in answer, answer
    return answer["result"]


def ask(rpc, text=ASKS):
    sid = rpc("session/new", cwd="/", mcpServers=[])[0]["result"]["sessionId"]
    answer, said, guarded = rpc("session/prompt", sessionId=sid, prompt=[dict(type="text", text=text)], _meta=dict(skinkTyped=True))
    assert answer["result"]["stopReason"] == "end_turn", answer
    return said, guarded


with tempfile.TemporaryDirectory(prefix="skink 待 ") as tmp:
    base = Path(tmp)
    root, runtime = base / "one", base / "runtime"
    make_runtime(runtime, Path(__file__).with_name("memory_child.py").read_text(encoding="utf-8"))
    file = root / "visits.json"

    with start(root, runtime) as rpc:
        # With memory off, nothing is saved.
        assert visits(rpc, "visit", site=SHOP, at=NOW) == dict(kept=False)
        assert not file.exists()
        assert "result" in rpc("_skink/memory", action="enable")[0]
        assert "result" in rpc("_skink/memory", action="connect")[0]
        # From before memory worked: the window can miss that it failed for a while.
        assert visits(rpc, "visit", site="https://before.example", at=NOW) == dict(kept=False)
        NOW = int(time.time() * 1000) + 1
        assert visits(rpc, "visit", site=SHOP, at=NOW) == dict(kept=True)
        assert visits(rpc, "visit", site=SHOP, at=NOW + 1000) == dict(kept=False)  # one a day
        assert visits(rpc, "visit", site=NEWS, at=NOW) == dict(kept=True)
        for bad in (SHOP + "/ana-lee", "file:///etc", "https://ana@shop.example", "nonsense", ""):
            assert visits(rpc, "visit", site=bad, at=NOW) == dict(kept=False), bad
        assert visits(rpc, "visit", site="https://old.example", at=NOW - 3 * 86400000) == dict(kept=False)
        assert visits(rpc, "list")["visits"] == [dict(site=SHOP, at=NOW), dict(site=NEWS, at=NOW)]
        # The browser hasn't compared them with its history yet.
        said, guarded = ask(rpc)
        assert SHOP not in said and SHOP not in guarded, said
        visits(rpc, "remove", visits=[])
        said, guarded = ask(rpc)
        assert SHOP in said and NEWS in said and '"days_visited":1' in said, said
        assert "usual_time" not in said, said
        assert {SHOP, NEWS} <= set(guarded), guarded
        assert SHOP not in ask(rpc, "What is a prime number? SHOW")[0]

    # How often, and around when.
    morning = datetime.now().replace(hour=8, minute=10, second=0, microsecond=0) - timedelta(days=1)
    days = [int((morning - timedelta(days=n)).timestamp() * 1000) for n in range(4)]
    file.write_text(json.dumps(dict(version=1, visits=[
        dict(site="https://ancient.example", at=NOW - 91 * 86400000), dict(site=SHOP, at=NOW), *(dict(site=NEWS, at=at) for at in days)])))
    with start(root, runtime) as rpc:
        assert len(visits(rpc, "list")["visits"]) == 5
        visits(rpc, "remove", visits=[])
        assert "ancient" not in file.read_text()
        said, _ = ask(rpc)
        line = next(json.loads(row) for row in said.splitlines() if row.startswith("{") and NEWS in row)
        assert (line["days_visited"], line["usual_time"]) == (4, "around 08 AM"), line
        # Cleared from the history: gone from the disk, not only hidden.
        visits(rpc, "remove", visits=[dict(site=NEWS, at=at) for at in days])
        assert NEWS not in file.read_text() and SHOP in file.read_text()

    # Memory that's on but doesn't work remembers nothing, and nothing is told.
    broken = base / "broken"
    make_runtime(broken, "raise SystemExit(3)\n")
    before = file.read_bytes()
    with start(root, broken) as rpc:
        assert "error" in rpc("_skink/memory", action="connect")[0]
        assert visits(rpc, "visit", site="https://later.example", at=NOW) == dict(kept=False)
        visits(rpc, "remove", visits=[])
        said, guarded = ask(rpc)
        assert SHOP not in said and SHOP not in guarded, said
    assert file.read_bytes() == before

    # The service dies while nothing is asked of it. Nobody has noticed yet, and
    # the window still thinks that memory works.
    dies, frail = base / "dies", base / "frail"
    # Its last words are still in the pipe, where the system has signals.
    make_runtime(frail, "import os, signal, sys\nfrom pathlib import Path\n"
                 "def die(*_):\n    os.write(1, b'{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\"}\\n')\n    os._exit(0)\n"
                 "signal.signal(signal.SIGTERM, die)\n"
                 "Path(sys.argv[sys.argv.index('--storage') + 1], 'pid').write_text(str(os.getpid()))\n"
                 + Path(__file__).with_name("memory_child.py").read_text(encoding="utf-8"))
    with start(dies, frail) as rpc:
        assert "result" in rpc("_skink/memory", action="enable")[0]
        assert "result" in rpc("_skink/memory", action="connect")[0]
        assert visits(rpc, "visit", site=SHOP, at=int(time.time() * 1000) + 1) == dict(kept=True)
        os.kill(int((dies / "memory/pid").read_text()), signal.SIGTERM)
        time.sleep(1)
        missed = int(time.time() * 1000)
        assert visits(rpc, "visit", site=NEWS, at=missed) == dict(kept=False)
        # Nor once it's back. A later one is.
        assert "result" in rpc("_skink/memory", action="connect")[0]
        assert visits(rpc, "visit", site=NEWS, at=missed) == dict(kept=False)
        assert visits(rpc, "visit", site=NEWS, at=int(time.time() * 1000) + 1) == dict(kept=True)
        assert [each["site"] for each in visits(rpc, "list")["visits"]] == [SHOP, NEWS]
        # One that's only slow to read what it's sent holds nothing up, and
        # loses no visit.
        if hasattr(signal, "SIGSTOP"):
            pid = int((dies / "memory/pid").read_text())
            os.kill(pid, signal.SIGSTOP)
            try:
                # More than fits in the pipe.
                rpc.send(id=2, method="_skink/memory", params=dict(
                    action="call", name="recall", arguments=dict(query="long " * 60000)))
                time.sleep(0.5)
                began = time.monotonic()
                slow = visits(rpc, "visit", site="https://slow.example", at=int(time.time() * 1000))
                took = time.monotonic() - began
            finally:
                os.kill(pid, signal.SIGCONT)
            assert slow == dict(kept=True) and took < 0.5, (slow, took)

    # An online model is told nothing, whatever the message. lookup.py has one
    # that may use memory, and a chat that goes from the local model to it.
    with start(root, runtime, "codex") as rpc:
        visits(rpc, "remove", visits=[])
        said, guarded = ask(rpc)
        assert "Which sites" in said and SHOP not in said and SHOP not in guarded, said

    # Switched off, or with memory off, they can still be erased.
    with start(root, runtime, on=False) as rpc:
        visits(rpc, "remove", visits=[])
        assert visits(rpc, "visit", site=NEWS, at=NOW) == dict(kept=False)
        assert SHOP not in ask(rpc)[0]
        assert "result" in rpc("_skink/memory", action="disable")[0]
        assert visits(rpc, "forget", site=SHOP) == dict(removed=True)
        assert not any(b"lantern-shop.example" in each.read_bytes() for each in [file] if each.exists())
        assert visits(rpc, "forget", site=SHOP) == dict(removed=False)

    file.write_text("{damaged")
    with start(root, runtime) as rpc:
        assert visits(rpc, "list") == dict(visits=[])
        visits(rpc, "remove", visits=[])
        assert not file.exists()

    # Another program that uses the agent has no say.
    with start(root, runtime, mode="acp") as rpc:
        assert "error" in rpc("skink/visits", action="list")[0]
print("ok")
