"""The real gateway agent and memory service, with two loopback AIs and no models."""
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


OLDER = "My sister lives in Porto. Julie will be at Tom's."
PORTO = "The user's sister lives in Porto."
JULIE = "Julie will be at Tom's."
NEWER = "I play the cello."
FORGET = "Forget Julie. " + NEWER
RETRY = "Hello again."


def serve(source, args):
    package_root = Path(source) / "src"
    assert (package_root / "skink_memory/cli.py").is_file(), source
    sys.path.insert(0, str(package_root))
    from skink_memory import cli
    from skink_memory.engine import recall_strategies

    # Give unrelated fixture facts orthogonal embeddings, without loading a model.
    recall_strategies.embed_texts = lambda model, texts: [
        [float(word in text.lower()) for word in ("porto", "julie", "cello")] for text in texts
    ]
    cli.main(args)


class Online(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        name = self.path.split("/")[1]
        assert self.headers["Authorization"] == f"Bearer key-{name}"
        messages = json.loads(self.rfile.read(int(self.headers["Content-Length"])))["messages"]
        system, said = messages[0]["content"], messages[-1]["content"]
        answer = "OK"
        if "KeepVerdict" in system:
            said = said.removeprefix("Message:\n")
            self.server.judged.append((name, said))
            if said == OLDER:
                assert name == "first", "the other AI was asked to judge the older turn"
                if not self.server.retry:
                    self.send_response(503)
                    self.end_headers()
                    return
            facts = {OLDER: [PORTO, JULIE], NEWER: [NEWER],
                     FORGET: ["The user asked to forget Julie.", NEWER], RETRY: []}[said]
            answer = json.dumps(dict(keep=bool(facts), facts=facts, secrets=[], reason="scripted"))
        elif "SameThingVerdict" in system:
            answer = json.dumps(dict(new_is_about="scripted", something_else=[1],
                                     still_true=[], changed=[]))
        delta = dict(choices=[dict(index=0, delta=dict(content=answer), finish_reason="stop")])
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(f"data: {json.dumps(delta)}\n\ndata: [DONE]\n\n".encode())


def check(agent, source, interpreter, newer, several):
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Online) as ai:
        ai.retry, ai.judged = False, []
        serving = threading.Thread(target=ai.serve_forever, daemon=True)
        serving.start()
        try:
            root = Path(tmp)
            python = root / "runtime/python/bin/python3.12"
            python.parent.mkdir(parents=True)
            command = shlex.join([interpreter, "-I", "-B", str(Path(__file__).resolve()), "--serve", source])
            # Replace the agent's Python startup command, not its service flags.
            errors = root / "service.stderr"
            python.write_text(f'#!/bin/sh\nshift 6\nexec {command} "$@" 2>{shlex.quote(str(errors))}\n')
            python.chmod(0o700)

            def route(name):
                return dict(api=f"http://127.0.0.1:{ai.server_port}/{name}/v1",
                            model="stand-in", key=f"key-{name}", account=name)

            env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(root / "runtime"), SKINK_ONLINE_MEMORY="1")
            with subprocess.Popen([agent, "gecko", "--gateway", str(root / "store")],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env) as proc:
                output = queue.Queue()

                def read():
                    for line in proc.stdout:
                        output.put(line)
                    output.put("")

                reader = threading.Thread(target=read, daemon=True)
                reader.start()

                def write(message):
                    print(json.dumps(message), file=proc.stdin, flush=True)

                def rpc(method, **params):
                    write(dict(jsonrpc="2.0", id=1, method=method, params=params))
                    while True:
                        try:
                            line = output.get(timeout=30)
                        except queue.Empty:
                            raise AssertionError(f"no reply to {method}") from None
                        assert line, f"agent disconnected during {method}"
                        reply = json.loads(line)
                        if reply.get("method") == "_skink/recalled":
                            write(dict(jsonrpc="2.0", id=reply["id"],
                                       result=dict(outcome=dict(outcome="selected", optionId="allow"))))
                        elif reply.get("id") == 1 and "method" not in reply:
                            assert "result" in reply, reply
                            return reply["result"]

                def listed():
                    result = rpc("_skink/memory", action="call", name="memory_list", arguments={})
                    return {memory["content"] for memory in result["memories"]}

                try:
                    write(route("first"))
                    assert output.get(timeout=10).startswith("skink-agent ")
                    initialized = rpc("initialize", **(
                        {"_meta": {"skink": {"severalTasks": True}}} if several else {}
                    ))
                    assert initialized.get("_meta", {}).get("skink", {}).get(
                        "severalTasks", False) is several, initialized
                    rpc("_skink/memory", action="enable")
                    rpc("_skink/memory", action="connect")
                    sid = rpc("session/new", cwd=tmp, mcpServers=[])["sessionId"]

                    def say(name, text):
                        result = rpc("_skink/prompt", sessionId=sid, route=route(name),
                                     prompt=[dict(type="text", text=text)], _meta=dict(skinkTyped=True))
                        assert result["stopReason"] == "end_turn", result

                    second = time.time_ns() // 10**9
                    say("first", OLDER)
                    assert not listed() and ai.judged == [("first", OLDER)], ai.judged
                    say("second", newer)
                    same_second = time.time_ns() // 10**9 == second
                    assert listed() == {NEWER}, (newer, ai.judged)
                    assert ai.judged == [("first", OLDER), ("second", newer)], ai.judged
                    if not several and not same_second:
                        # Start over in an empty store before testing the delayed
                        # save: a pair across two seconds wouldn't test the collision.
                        return False
                    ai.retry = True
                    say("first", RETRY)
                    memories = listed()
                    print(f"severalTasks={several} {newer!r}: same_second={same_second}; "
                          f"judgements={ai.judged!r}; remembered={sorted(memories)!r}", flush=True)
                    assert ai.judged == [("first", OLDER), ("second", newer),
                                         ("first", OLDER), ("first", RETRY)], ai.judged
                    expected = {NEWER, PORTO} | ({JULIE} if newer == NEWER else set())
                    assert memories == expected, (memories, expected)
                    return True
                except Exception:
                    if errors.exists():
                        print(errors.read_text(), file=sys.stderr)
                    raise
                finally:
                    proc.stdin.close()
                    try:
                        proc.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                    reader.join(timeout=5)
        finally:
            ai.shutdown()
            serving.join()


if __name__ == "__main__":
    if sys.argv[1] == "--serve":
        serve(sys.argv[2], sys.argv[3:])
    else:
        source = os.environ.get("SKINK_TEST_MEMORY_SOURCE")
        interpreter = os.environ.get("SKINK_TEST_MEMORY_PYTHON")
        if os.name == "nt" or not (source and interpreter):
            print("Skipped: late-memory needs a Unix skink-memory checkout and its Python "
                  "(SKINK_TEST_MEMORY_SOURCE and SKINK_TEST_MEMORY_PYTHON).")
            sys.exit(77)
        agent = str(Path(sys.argv[1]).resolve(strict=True))
        source = str(Path(source).resolve(strict=True))
        # Keep the venv entry point; resolving its symlink loses the venv.
        interpreter = os.path.abspath(interpreter)
        failures = []
        for several in (False, True):
            for newer in (NEWER, FORGET):
                try:
                    for _ in range(6):
                        if check(agent, source, interpreter, newer, several):
                            break
                    else:
                        raise AssertionError("could not send both messages in the same second")
                except AssertionError:
                    traceback.print_exc()
                    failures.append((several, newer))
        assert not failures, failures
