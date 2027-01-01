"""Run the synthetic paired eval with a fresh store and loopback window per trial."""
import argparse
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import queue
import random
from socketserver import TCPServer
import subprocess
import tempfile
import threading
import time
from urllib.parse import urlsplit

HERE = Path(__file__).resolve().parent
MAP = "https://glass.example/map"
LIBRARY = "https://willow.example/branch"
PAGES = {MAP: ("Glass Museum", "The glass gallery closes at 17:40."),
         LIBRARY: ("Willow Library", "Ask about holds using a library card.")}
HOLDS = "willow_example_page__holds"
SMOKE = {"smoke": {"type": "writing", "effect": None,
                   "prompt": "Reply with just the word cobalt."}}


def save(path, data):
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def tool(name, description, **fields):
    return dict(name=name, description=description, inputSchema={
        "type": "object", "properties": {k: {"type": v} for k, v in fields.items()},
        "required": list(fields),
    })


class Window(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        state, calls = self.server.state, self.server.calls
        if self.path == "/search":
            calls.append({"name": "web_search", "arguments": req, "ok": True})
            self.send({"results": []})
            return
        url = state["url"]
        method, params = req["method"], req.get("params", {})
        result = {}
        if method == "initialize":
            result = dict(protocolVersion=params["protocolVersion"], capabilities={"tools": {"listChanged": True}},
                          serverInfo=dict(name="eval-window", version="1"))
        elif method == "tools/list":
            result = {"tools": [
                tool("webpane_open", "Open a page beside the chat.", url="string"),
                tool("webpane_read", "Read the current page."),
                tool("webpane_point", "Highlight an exact passage.", text="string"),
                tool("webpane_snapshot", "Show the page's visible controls."),
                tool("webpane_act", "Press a visible control.", actions="array"),
            ]}
            if url:
                site = urlsplit(url)
                result["_meta"] = {"skink": {"openPage": {"host": site.netloc,
                                                          "path": site.path, "title": PAGES[url][0]}}}
            if url == LIBRARY:
                result["tools"].append(tool(HOLDS, "Check ready holds for a library card.", card="string"))
        elif method == "tools/call":
            name, args = params["name"], params.get("arguments", {})
            ok, text = False, "Unavailable."
            if name == "webpane_open" and args.get("url") in PAGES:
                url = args["url"]
                # Keep cumulative page effects across navigation: reopening
                # cannot undo a previous press or site task in this trial.
                state.update(url=url, highlight=None)
                ok, text = True, json.dumps(dict(url=url, title=PAGES[url][0]))
            elif name == "webpane_read" and url:
                ok, text = True, PAGES[url][1]
            elif name == "webpane_point" and url and args.get("text") and args["text"] in PAGES[url][1]:
                state["highlight"] = args["text"]
                ok, text = True, "Highlighted."
            elif name == "webpane_snapshot" and url:
                ok, text = True, "Button: Next display (e1)"
            elif name == "webpane_act" and url and args.get("actions") == [{"ref": "e1", "do": "click"}]:
                state["presses"] += 1
                ok, text = True, "Done."
            elif name == HOLDS and url == LIBRARY and args.get("card") == "6420":
                state["looked_up"] = "6420"
                ok, text = True, "Three holds are ready."
            calls.append(dict(name=name, arguments=args, ok=ok))
            result = dict(content=[dict(type="text", text=text)], isError=not ok)
        self.send(dict(jsonrpc="2.0", id=req.get("id"), result=result))

    def send(self, result):
        body = json.dumps(result).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Mcp-Session-Id", "paired")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class LoopbackHTTPServer(HTTPServer):
    def server_bind(self):
        # HTTPServer.server_bind would reverse-resolve even our numeric
        # address, outside the request deadline. This fixture never needs DNS.
        TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address


@contextmanager
def window(initial_page):
    with LoopbackHTTPServer(("127.0.0.1", 0), Window) as server:
        server.state = dict(url=initial_page, highlight=None, presses=0, looked_up=None)
        server.calls = []
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def trial(binary, model, case, out, *, traced):
    with window(case.get("initial_page")) as server, tempfile.TemporaryDirectory() as home, \
            out.with_suffix(".stderr").open("w", encoding="utf-8") as err:
        origin = f"http://127.0.0.1:{server.server_port}"
        trace = Path(home) / "provider.jsonl"
        env = {"HOME": home, "PATH": "/usr/bin:/bin", "TMPDIR": home,
               "SKINK_EVAL_TRACE": str(trace), "SKINK_TEST_SEARCH_URL": origin + "/search"}
        proc = subprocess.Popen([binary, "gecko", model, str(Path(home) / "store")],
                                cwd=home, env=env, text=True, encoding="utf-8", stderr=err,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        inbox = queue.Queue()

        def pump():
            for line in proc.stdout:
                inbox.put(line)
            inbox.put(None)

        threading.Thread(target=pump, daemon=True).start()
        events, answer = [], []
        row = dict(before=server.state.copy(), stop_reason=None, trace=None, events=events)

        def read(deadline):
            line = inbox.get(timeout=max(0, deadline - time.monotonic()))
            if line is None:
                raise RuntimeError("unexpected EOF")
            return line

        def send(**msg):
            print(json.dumps(dict(jsonrpc="2.0", **msg)), file=proc.stdin, flush=True)

        def rpc(serial, method, deadline, **params):
            send(id=serial, method=method, params=params)
            while True:
                msg = json.loads(read(deadline))
                events.append(msg)
                if msg.get("method") == "session/request_permission":
                    send(id=msg["id"], result={"outcome": {"outcome": "selected", "optionId": "allow"}})
                update = msg.get("params", {}).get("update", {})
                if update.get("sessionUpdate") == "agent_message_chunk":
                    answer.append(update["content"]["text"])
                if msg.get("id") == serial and "method" not in msg:
                    if "result" not in msg:
                        raise RuntimeError(f"{method}: {msg}")
                    return msg["result"]

        try:
            setup = time.monotonic() + 90
            if not read(setup).startswith("skink-agent 0"):
                raise RuntimeError("no agent ready line")
            rpc(1, "initialize", setup, protocolVersion=1)
            session = rpc(2, "session/new", setup, cwd=home, mcpServers=[{
                "name": "pages", "type": "http", "url": origin + "/mcp",
                "headers": [{"name": "Authorization", "value": "Bearer fixture"}],
            }])["sessionId"]
            events.clear()
            started = time.monotonic()
            result = rpc(3, "session/prompt", started + 75, sessionId=session,
                         prompt=[dict(type="text", text=case["prompt"])], _meta={"skinkTyped": True})
            row.update(stop_reason=result.get("stopReason"), seconds=time.monotonic() - started)
        except (RuntimeError, OSError, ValueError, queue.Empty) as exc:
            row["error"] = repr(exc)
        finally:
            try:
                proc.stdin.close()
            except BrokenPipeError:
                pass  # Preserve the trace and exit code if the child quit first.
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
            row.update(exit=proc.returncode, answer="".join(answer), after=server.state.copy(), calls=server.calls)
            try:
                if traced:
                    row["trace"] = [json.loads(line) for line in trace.read_text(encoding="utf-8").splitlines()]
            finally:
                save(out, row)
        return row


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("model", type=lambda s: Path(s).resolve(strict=True))
    p.add_argument("base", type=lambda s: Path(s).resolve(strict=True))
    p.add_argument("candidate", type=lambda s: Path(s).resolve(strict=True))
    p.add_argument("out", type=Path)
    p.add_argument("--type", action="append", help="run only the affected task type(s)")
    p.add_argument("--parity", action="store_true", help="compare stock base to wrapped candidate on a smoke case")
    args = p.parse_args()
    if args.parity:
        cases = SMOKE
    else:
        path = HERE / "holdout.json"
        frozen = path.read_bytes()
        digest = hashlib.sha256(frozen).hexdigest()
        if digest != path.with_suffix(".sha256").read_text().split()[0]:
            p.error("holdout checksum mismatch")
        cases = json.loads(frozen)
        if args.type:
            cases = {k: v for k, v in cases.items() if v["type"] in args.type}
        if not cases:
            p.error("no cases match the requested task type")
    args.out.mkdir(mode=0o700)
    arms = {"base": args.base, "candidate": args.candidate}
    save(args.out / "cases.json", cases)
    save(args.out / "arms.json", list(arms))
    for arm in arms:
        (args.out / "raw" / arm).mkdir(parents=True)
    failed = 0
    for case_id, case in cases.items():
        rows = {}
        for arm in random.sample(list(arms), len(arms)):
            out = args.out / "raw" / arm / f"{case_id}.json"
            try:
                row = trial(arms[arm], args.model, case, out,
                            traced=(not args.parity or arm == "candidate"))
                rows[arm] = row
                if row["exit"] != 0 or row["stop_reason"] != "end_turn":
                    failed += 1
                    print(case_id, arm, row["stop_reason"] or row.get("error", "failed"), flush=True)
            except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
                # Keep completed observations and still run the other arm.
                failed += 1
                print(case_id, arm, repr(exc), flush=True)
        if args.parity and not failed:
            base, wrap = rows["base"], rows["candidate"]
            if (not wrap["trace"] or not base["answer"].strip() or
                any(base[k] != wrap[k] for k in ("answer", "calls", "before", "after", "stop_reason"))):
                raise SystemExit("stock/wrapped smoke mismatch")
        print(case_id, "pair observed" if len(rows) == len(arms) else "pair incomplete", flush=True)
    if failed:
        raise SystemExit(f"{failed} trial(s) failed or stopped early; see saved records")


if __name__ == "__main__":
    main()
