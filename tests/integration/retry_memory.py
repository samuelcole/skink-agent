"""Try again keeps its first place in memory: the real gateway agent and memory
service, with a scripted loopback AI and no models."""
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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

OLD = "Julie lives in Porto."
NEW = "Julie lives in Leeds."
FORGET = "Forget Julie."
OTHER = "I play the cello."
ASK = "Where does Julie live?"

# What's said in another task after OLD failed, what then happens to OLD's own
# task, and whether OLD should be remembered at the end.
CASES = {
    "correction": ([NEW], ["retry"], False),
    "forget": ([NEW, FORGET], ["retry"], False),
    "unrelated": ([OTHER], ["retry"], True),
    # The first retry fails too. It came after the "Forget ...", the words didn't.
    "retry of a retry": ([FORGET], ["retry fails", "retry"], False),
    "retry after a restart": ([FORGET], ["restart", "retry"], False),
    "correction, retry after a restart": ([NEW], ["restart", "retry"], False),
    "unrelated, retry after a restart": ([OTHER], ["restart", "retry"], True),
    "retry of a retry after a restart": ([FORGET], ["retry fails", "restart", "retry"], False),
    # Saying it again is news, as ever. So is a retry of a try that had begun to
    # answer: the agent doesn't take that for the same question.
    "typed again": ([FORGET], ["type"], True),
    "retry of a partial answer": ([FORGET], ["unmatched retry"], True),
}
# "Forget ..." first, and OLD right after it, in the same second.
SAME_SECOND = {
    "just after a forget": ([], ["retry"], True),
    # A known limit: the log has the first try's time only to the second, so the
    # "Forget ..." looks newer, and what was said after it stays hidden.
    "just after a forget, retry after a restart": ([], ["restart", "retry"], False),
}


def serve(source, args):
    package_root = Path(source) / "src"
    assert (package_root / "skink_memory/cli.py").is_file(), source
    sys.path.insert(0, str(package_root))
    from skink_memory import cli
    from skink_memory.engine import recall_strategies

    # Facts about one subject are close and others aren't, without a model.
    recall_strategies.embed_texts = lambda model, texts: [
        [float(word in text.lower()) for word in ("julie", "cello")] for text in texts
    ]
    cli.main(args)


class Online(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        messages = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["messages"]
        system, said = messages[0]["content"], messages[-1]["content"]
        answer, ends = "OK", True
        if "KeepVerdict" in system:
            said = said.removeprefix("Message:\n")
            facts = [] if said == ASK else ["The user asked to forget Julie." if said == FORGET else said]
            answer = json.dumps(dict(keep=bool(facts), facts=facts, secrets=[], reason="scripted"))
        elif "SameThingVerdict" in system:
            answer = json.dumps(dict(new_is_about="Julie", something_else=[], still_true=[], changed=[1]))
        elif "cluster of candidate memory records" in system:
            # Porto and Leeds can't both stand: the newest does, as the service asks.
            rows = [line.split("'")[1::2][:1] + line.split("sequence=")[1].split()[:1]
                    for line in said.splitlines() if line.startswith("- id='")]
            newest = max(rows, key=lambda row: int(row[1]))[0]
            answer = json.dumps(dict(relationship="conflict", canonical_id=newest, reasoning="scripted"))
        else:
            self.server.chats.append(json.dumps(messages))
            asked = said.endswith(OLD)  # after what it was given from memory
            if asked and self.server.fails == "at once":
                self.send_error(500)
                return
            ends = not asked or self.server.fails != "partway"
        delta = dict(choices=[dict(index=0, delta=dict(content=answer), finish_reason="stop" if ends else None)])
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(f"data: {json.dumps(delta)}\n\n".encode() + (b"data: [DONE]\n\n" if ends else b""))


class Agent:
    def __init__(self, agent, root, port, env, several):
        self.proc = subprocess.Popen([agent, "gecko", "--gateway", str(root / "store")],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env)
        self.output = queue.Queue()
        self.route = dict(api=f"http://127.0.0.1:{port}/v1", model="stand-in", key="key", account="ann")
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        try:
            self.write(self.route)
            assert self.output.get(timeout=10).startswith("skink-agent ")
            meta = {"_meta": {"skink": {"severalTasks": True}}} if several else {}
            started = self.rpc("initialize", **meta)
            assert started.get("_meta", {}).get("skink", {}).get("severalTasks", False) is several, started
            self.rpc("_skink/memory", action="enable")
            self.rpc("_skink/memory", action="connect")
        except BaseException:
            self.close()
            raise

    def read(self):
        for line in self.proc.stdout:
            self.output.put(line)
        self.output.put("")

    def write(self, message):
        print(json.dumps(message), file=self.proc.stdin, flush=True)

    def rpc(self, method, fails=False, **params):
        self.write(dict(jsonrpc="2.0", id=1, method=method, params=params))
        while True:
            try:
                line = self.output.get(timeout=30)
            except queue.Empty:
                raise AssertionError(f"no reply to {method}") from None
            assert line, f"agent disconnected during {method}"
            reply = json.loads(line)
            if reply.get("method") == "_skink/recalled":
                self.write(dict(jsonrpc="2.0", id=reply["id"],
                                result=dict(outcome=dict(outcome="selected", optionId="allow"))))
            elif reply.get("id") == 1 and "method" not in reply:
                assert ("error" if fails else "result") in reply, reply
                return reply.get("result")

    def say(self, sid, text, retry=False, fails=False):
        meta = dict(skinkTyped=True, **(dict(skinkRetry=True) if retry else {}))
        self.rpc("_skink/prompt", fails, sessionId=sid, route=self.route,
                 prompt=[dict(type="text", text=text)], _meta=meta)

    def listed(self):
        answer = self.rpc("_skink/memory", action="call", name="memory_list", arguments={})
        return {memory["content"] for memory in answer["memories"]}

    def close(self):
        self.proc.stdin.close()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.reader.join(timeout=5)


def next_second():
    # One task at a time, and the task log always, keep times to the second.
    time.sleep(1.02 - time.time() % 1)


def check(binary, source, interpreter, several, name):
    since, steps, remembered = (CASES | SAME_SECOND)[name]
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Online) as ai:
        ai.chats, ai.fails = [], "partway" if "unmatched retry" in steps else "at once"
        serving = threading.Thread(target=ai.serve_forever, daemon=True)
        serving.start()
        root = Path(tmp)
        python = root / "runtime/python/bin/python3.12"
        python.parent.mkdir(parents=True)
        command = shlex.join([interpreter, "-I", "-B", str(Path(__file__).resolve()), "--serve", source])
        # Replace the agent's Python startup command, not its service flags.
        errors = root / "service.stderr"
        python.write_text(f'#!/bin/sh\nshift 6\nexec {command} "$@" 2>>{shlex.quote(str(errors))}\n')
        python.chmod(0o700)
        env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(root / "runtime"), SKINK_ONLINE_MEMORY="1")
        chat = dict(cwd=tmp, mcpServers=[])
        agent = None
        try:
            agent = Agent(binary, root, ai.server_port, env, several)
            sid = agent.rpc("session/new", **chat)["sessionId"]
            other = agent.rpc("session/new", **chat)["sessionId"]
            if name in SAME_SECOND:
                next_second()
                second = int(time.time())
                agent.say(other, FORGET)
            agent.say(sid, OLD, fails=True)
            if name in SAME_SECOND:
                assert int(time.time()) == second, "too slow to test two messages in one second"
            for text in since:
                next_second()
                agent.say(other, text)
            before = agent.listed()
            assert OLD not in before, before
            for step in steps:
                next_second()
                if step == "restart":
                    agent.close()
                    agent = Agent(binary, root, ai.server_port, env, several)
                    agent.rpc("session/load", sessionId=sid, **chat)
                    continue
                ai.fails = "at once" if step == "retry fails" else ""
                agent.say(sid, OLD, retry=step != "type", fails=step == "retry fails")
            [log] = root.rglob(f"tasks/{sid}.jsonl")
            starts = [event for event in map(json.loads, log.read_text().splitlines())
                      if event["type"] == "turn_start"]
            matched = [event.get("retry", False) for event in starts]
            assert matched == [False] + [step.startswith("retry") for step in steps if step != "restart"], matched
            after = agent.listed()
            asked = len(ai.chats)
            agent.say(agent.rpc("session/new", **chat)["sessionId"], ASK)
            told = OLD in ai.chats[asked]
            print(f"severalTasks={several} {name}: before={sorted(before)} after={sorted(after)} "
                  f"told={told}", flush=True)
            assert after == before | ({OLD} if remembered else set()), (before, after)
            assert told is remembered, ai.chats[asked]
        except Exception:
            if errors.exists():
                print(errors.read_text()[-3000:], file=sys.stderr)
            raise
        finally:
            if agent:
                agent.close()
            ai.shutdown()
            serving.join()


if __name__ == "__main__":
    if sys.argv[1] == "--serve":
        serve(sys.argv[2], sys.argv[3:])
    else:
        source = os.environ.get("SKINK_TEST_MEMORY_SOURCE")
        interpreter = os.environ.get("SKINK_TEST_MEMORY_PYTHON")
        if os.name == "nt" or not (source and interpreter):
            print("Skipped: retry-memory needs a Unix skink-memory checkout and its Python "
                  "(SKINK_TEST_MEMORY_SOURCE and SKINK_TEST_MEMORY_PYTHON).")
            sys.exit(77)
        binary = str(Path(sys.argv[1]).resolve(strict=True))
        source = str(Path(source).resolve(strict=True))
        # Keep the venv entry point; resolving its symlink loses the venv.
        interpreter = os.path.abspath(interpreter)
        failures = []
        for several in (False, True):
            # One at a time, times are only to the second even without a restart.
            for name in CASES | (SAME_SECOND if several else {}):
                try:
                    check(binary, source, interpreter, several, name)
                except Exception:
                    traceback.print_exc()
                    failures.append((several, name))
        assert not failures, failures
        print("PASS a retry is remembered as of its first try")
