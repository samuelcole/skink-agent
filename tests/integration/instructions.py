"""Everything Skink sends the AI in each situation, compared with a saved copy.

    instructions.py LOOKUP_AGENT [SITUATION...]   compares
    instructions.py LOOKUP_AGENT --record         writes the saved copies again

The saved copies, tests/fixtures/instructions/*.txt, say what Skink sends, not
what it should send. They show that a change to the instructions was meant, not
that the instructions work: only a real model can show that. After a change
that's meant to alter them, record again and review the difference.

Each copy is made from the requests the stand-in AI received: the scripted one
on this computer (tests/fixtures/lookup.cpp) and a loopback one standing in for
an online AI. Nothing is read from the agent's source. The window, the search
service and the memory service are stand-ins too, so nothing here reaches the
internet. tests/fixtures/instructions/README.md says how to read a copy.
"""
import datetime
import difflib
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from memory_runtime import make_runtime

if hasattr(signal, "alarm"):
    signal.alarm(280)
HERE = Path(__file__).resolve()
SAVED = HERE.parents[1] / "fixtures/instructions"
EXAMPLE = HERE.parents[2] / "examples/terminal/skink.py"
HEADER = ("Written by tests/integration/instructions.py --record. Don't edit it by hand.\n"
          "README.md, beside this file, says how to read it.\n")
STR = {"type": "string"}


def tool(name, about, **properties):
    return {"name": name, "description": about, "inputSchema": {"type": "object", "properties": properties}}


# What the stand-in window offers. The names are the real window's. The
# descriptions are made up and short: they are the window's words, not the agent's.
WINDOW = (
    tool("webpane_open", "Stand-in window: opens a page.", url=STR),
    tool("webpane_read", "Stand-in window: the open page's text."),
    tool("webpane_snapshot", "Stand-in window: the open page's buttons and fields."),
    tool("webpane_act", "Stand-in window: presses and types on the open page.", actions={"type": "array"}),
    tool("webpane_point", "Stand-in window: highlights a passage.", text=STR),
    tool("webpane_targets", "Stand-in window: what the page's buttons are."),
    tool("set_site_level", "Stand-in window: how far Skink may go on a site."),
)
# A tool a made-up shop's page brings with it.
ORDERS = tool("shop_example_page__orders", "Made-up site: looks up an order.", id=STR)
RESULTS = [
    {"title": "Library hours", "url": "https://library.example/hours",
     "snippet": "Opening hours for every branch.", "published_at": "2026-12-01"},
    {"title": "City guide", "url": "https://guide.example/library", "snippet": "A guide to the city's libraries."},
]
HOURS = "The Central Library closes at 8 p.m. on Tuesday."
HOURS_PAGE = {"host": "library.example", "path": "/visit/hours", "title": "Hours"}
SHOP_PAGE = {"host": "shop.example", "path": "/orders", "title": "Your orders"}
QUESTION = "when does the library close today?"


def call(name, **args):
    return {"tool": "pages__" + name, "args": args}


SEARCH = call("web_search", query="central library closing time")
OPEN = call("webpane_open", url="https://library.example/hours")
READ = call("webpane_read")
POINT = call("webpane_point", text="closes at 8 p.m.")
ANSWER = {"text": "It closes at 8 p.m."}
LOOKUP = [SEARCH, OPEN, READ, POINT, ANSWER]


class Stand(BaseHTTPRequestHandler):
    """The window, the search service and an online AI, on one loopback port."""

    def log_message(self, *args):
        pass

    def reply(self, body):
        data = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def complete(self, request):
        """An online AI, which says what the situation wrote."""
        s = self.server
        s.online_seen.append(request)
        turn, delta = s.online.pop(0) if s.online else {"text": "Out of script."}, {}
        if "text" in turn:
            delta["content"] = turn["text"]
        if "tool" in turn:
            delta["tool_calls"] = [{"id": f"call-{len(s.online_seen)}", "index": 0, "function": {
                "name": turn["tool"], "arguments": json.dumps(turn["args"])}}]
        body = json.dumps({"choices": [{"delta": delta, "finish_reason": "tool_calls" if "tool" in turn else "stop"}]})
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(f"data: {body}\n\ndata: [DONE]\n\n".encode())

    def do_POST(self):
        s = self.server
        m = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/v1/chat/completions":
            return self.complete(m)
        if self.path == "/search":
            return self.reply({"results": RESULTS})
        done = lambda result: self.reply({"jsonrpc": "2.0", "id": m["id"], "result": result})
        if m["method"] == "tools/list":
            result = {"tools": s.tools}
            if s.open_page:
                result["_meta"] = {"skink": {"openPage": s.open_page}}
            return done(result)
        if m["method"] == "skink/page_used":
            return done({"used": s.taken})
        if m["method"] != "tools/call":
            return done({})
        name, args = m["params"]["name"], m["params"]["arguments"]
        if name == "webpane_targets":
            return done({"content": [], "structuredContent": {
                "origin": "https://" + (s.open_page or HOURS_PAGE)["host"], "document": "1",
                "targets": [None for _ in args["refs"]]}})
        s.calls.append(name)
        text, more = "ok", {}
        if name == "webpane_open":
            text = json.dumps({"url": args["url"], "title": "Your orders" if "shop" in args["url"] else "Hours"})
        elif name in ("webpane_read", "webpane_snapshot"):
            text = s.page
        elif name == "webpane_point":
            text = "Highlighted."
        elif name == ORDERS["name"]:
            text = json.dumps({"order": args.get("id"), "status": "shipped"})
        # The window's own words once the person has used the page.
        if s.taken and name != "webpane_read":
            text, more = "Not done: the user is using the page.", {"structuredContent": {"skink": "page_in_use", **(
                {"site": "https://www.shop.example"} if "_page__" in name else {})}}
        failed = bool(more)
        done({"content": [{"type": "text", "text": text}], "isError": failed,
              "structuredContent": {"ok": not failed}, **more})


class Skink:
    """One agent, its stand-ins and its folder. requests is what each AI was sent, in order."""

    def __init__(self, binary, root, mode="gecko", tools=WINDOW, open_page=None, taken=False, page=HOURS,
                 flags=(), memories=None, unreadable=False, source="user_turn", pages=True):
        self.binary, self.root, self.mode, self.connects = binary, Path(root), mode, pages
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Stand)
        s = self.server
        s.tools, s.open_page, s.taken, s.page = list(tools), open_page, taken, page
        s.online, s.online_seen, s.calls = [], [], []
        threading.Thread(target=s.serve_forever, daemon=True).start()
        self.base = f"http://127.0.0.1:{s.server_port}"
        self.script, self.log = self.root / "script.json", self.root / "requests.jsonl"
        self.log.touch()
        self.store = self.root / "store"
        self.env = {name: value for name, value in os.environ.items() if not name.startswith("SKINK_")}
        self.env.update(SKINK_TEST_SCRIPT=str(self.script), SKINK_TEST_REQUESTS=str(self.log),
                        SKINK_TEST_SEARCH_URL=self.base + "/search", **{name: "1" for name in flags})
        self.typed = bool(memories or unreadable)
        if self.typed:
            service = "raise SystemExit(3)\n" if unreadable else HERE.with_name("memory_child.py").read_text(encoding="utf-8")
            make_runtime(self.root / "runtime", service)
            (self.store / "memory").mkdir(parents=True)
            (self.store / "memory-enabled").write_bytes(b"1\n")  # exactly this, on Windows too
            (self.store / "memory/records").write_text(json.dumps([dict(content=words, provenance=dict(
                source=source, site="https://shop.example" if source == "observed" else None,
                at=f"2026-01-{day:02d}T13:00:00Z", fragment=None, chat_id="another-chat"))
                for day, words in enumerate(memories or [], 1)]), encoding="utf-8")
            self.env["SKINK_MEMORY_RUNTIME"] = str(self.root / "runtime")
        self.proc, self.serial, self.said, self.asked = None, 0, "", []

    def start(self, script=()):
        self.script.write_text(json.dumps(list(script)), encoding="utf-8")
        self.proc = subprocess.Popen([self.binary, self.mode, "local", str(self.store)], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, text=True, encoding="utf-8", env=self.env)
        if self.mode == "gecko":
            assert self.proc.stdout.readline().startswith("skink-agent ")
        self.rpc("initialize", protocolVersion=1)

    def send(self, **message):
        print(json.dumps(dict(jsonrpc="2.0", **message)), file=self.proc.stdin, flush=True)

    def rpc(self, method, **params):
        self.serial += 1
        self.send(id=self.serial, method=method, params=params)
        for line in self.proc.stdout:
            m = json.loads(line)
            if m.get("method") == "_skink/recalled":  # the window lets what was recalled through
                self.send(id=m["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
            elif m.get("method") == "session/request_permission":
                self.asked.append(m["params"]["toolCall"]["title"])
                self.send(id=m["id"], result=dict(outcome=dict(outcome="selected", optionId="allow")))
            elif m.get("method") == "session/update":
                update = m["params"]["update"]
                if update["sessionUpdate"] == "agent_message_chunk":
                    self.said += update["content"]["text"]
            elif m.get("id") == self.serial:
                assert "result" in m, m
                return m["result"]
        raise AssertionError("the agent closed before replying")

    @property
    def servers(self):
        return [dict(name="pages", type="http", url=self.base + "/mcp",
                     headers=[dict(name="Authorization", value="Bearer x")])] if self.connects else []

    def open(self, sid=None):
        where = dict(cwd=str(self.root), mcpServers=self.servers)
        self.sid = sid or self.rpc("session/new", **where)["sessionId"]
        if sid:
            self.rpc("session/load", sessionId=sid, **where)

    def ask(self, words, says, online=None, **meta):
        """One message, answered with says. online is what an online AI says, when it's the one asked."""
        self.said = ""
        if self.typed:
            meta.setdefault("skinkTyped", True)
        extra = dict(_meta=meta) if meta else {}
        prompt = [dict(type="text", text=words)]
        if online is None:
            ended = self.rpc("session/prompt", sessionId=self.sid, prompt=prompt, **extra)
        else:
            self.server.online = list(online)
            ended = self.rpc("_skink/prompt", sessionId=self.sid, prompt=prompt, **extra,
                             route=dict(api=self.base + "/v1", model="stand-in", key="test-only"))
        assert ended["stopReason"] == "end_turn", ended
        assert self.said.startswith(says), (says, self.said)  # Skink may add a line of its own

    def stop(self):
        if self.proc:
            self.proc.stdin.close()
            assert self.proc.wait(30) == 0
            self.proc = None

    def requests(self, online_first=False):
        """Every request so far, as (who was asked, the request)."""
        local = [json.loads(line) for line in self.log.read_text(encoding="utf-8").splitlines()]
        online = [("the online AI", online_request(r)) for r in self.server.online_seen]
        local = [("the AI on this computer", fixture_request(r)) for r in local]
        return online + local if online_first else local + online


@contextmanager
def skink(binary, script=(), **options):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as root:
        s = Skink(binary, root, **options)
        try:
            s.start(script)
            s.open()
            yield s
            s.stop()
        finally:
            if s.proc:  # Windows can't clear the folder away while the agent runs
                s.proc.kill()
                s.proc.wait(30)
            s.server.shutdown()


def fixture_request(seen):
    """A request as tests/fixtures/lookup.cpp wrote it down: what the agent hands the
    AI on this computer, before that AI's own chat template."""
    messages = []
    for said, m in zip(seen["messages"], seen["beside"], strict=True):
        extra = {k: m[k] for k in ("tool_call_id", "tool_name", "reasoning_content") if m[k]}
        messages.append(dict(role=said["role"], content=said["content"], extra=extra, calls=[
            (c["name"], c["arguments"], dict(id=c["id"])) for c in m["calls"]]))
    more = dict(maxTokens=seen["maxTokens"], **({"speakOnly": True} if seen["speakOnly"] else {}))
    return dict(messages=messages, tools=[(*r, {}) for r in seen["rest"] if len(r) == 3] or None, more=more)


ABSENT = "(absent)"


def apart(whole, inner, shown):
    """(what is under inner at each of shown, all the rest of whole as it is nested)."""
    rest = json.loads(json.dumps(whole))  # a copy
    held = rest.get(inner) if isinstance(rest, dict) else None
    if not isinstance(held, dict):
        return [ABSENT] * len(shown), rest
    return [held.pop(key, ABSENT) for key in shown], rest


def online_request(body):
    """A request as the online AI's service received it. Nothing in it is left out, and
    what was inside what stays so: a field that moves, goes or appears changes the copy."""
    messages = []
    for m in body["messages"]:
        extra = {k: v for k, v in m.items() if k not in ("role", "content", "tool_calls")}
        calls = [(*apart(c, "function", ("name", "arguments")),) for c in m.get("tool_calls", [])]
        messages.append(dict(role=m.get("role", ABSENT), content=m.get("content", ABSENT), extra=extra,
                             calls=[(name, arguments, rest) for (name, arguments), rest in calls]))
        if "tool_calls" in m and not m["tool_calls"]:
            extra["tool_calls"] = m["tool_calls"]
    tools = None
    if "tools" in body:
        tools = []
        for t in body["tools"]:
            (name, description, parameters), rest = apart(t, "function", ("name", "description", "parameters"))
            tools.append((name, description, json.dumps(parameters), rest))
    return dict(messages=messages, tools=tools,
                more={k: v for k, v in body.items() if k not in ("messages", "tools")})


situations = {}
# Nothing the stand-ins say is worded like one of Skink's own dates, so only Skink's are replaced.
assert not any(words in json.dumps([RESULTS, HOURS, QUESTION]) for words in ("Today is", "Tomorrow is", ", completed "))


def situation(test):
    situations[test.__name__] = test
    return test


SAYS = ANSWER["text"]
SHIPPED = "Order 3 has shipped."
NO = {"text": "no"}  # to a question Skink asks the AI on the side


@situation
def no_page(binary):
    """The AI on this computer, in the browser with no page open, looks a fact up."""
    with skink(binary, LOOKUP) as s:
        s.ask(QUESTION, SAYS)
        assert s.server.calls == ["webpane_open", "webpane_read", "webpane_point"], s.server.calls
        return s.requests()


@situation
def page_open(binary):
    """The AI on this computer, with a page open beside the chat, reads it before it searches."""
    with skink(binary, [READ, POINT, NO, ANSWER], open_page=HOURS_PAGE) as s:
        s.ask(QUESTION, SAYS)
        assert s.server.calls == ["webpane_read", "webpane_point"], s.server.calls
        return s.requests()


@situation
def page_taken(binary):
    """The AI on this computer, when the person starts using the page before it can be opened."""
    with skink(binary, [SEARCH, OPEN, ANSWER], taken=True) as s:
        s.ask(QUESTION, SAYS)
        assert s.server.calls == ["webpane_open"], s.server.calls
        return s.requests()


@situation
def address_and_tool(binary):
    """The AI on this computer, asked for a page's own tool by the page's address."""
    with skink(binary, [ANSWER]) as s:
        s.ask("use the lookup tool on http://127.0.0.1:9/tool.html", SAYS)
        return s.requests()


@situation
def page_open_address_named(binary):
    """The AI on this computer, with a page open, asked about a page by its address."""
    with skink(binary, [READ, POINT, NO, ANSWER], open_page=HOURS_PAGE) as s:
        s.ask("What does https://library.example/visit/hours say about Tuesday?", SAYS)
        assert s.server.calls == ["webpane_read", "webpane_point"], s.server.calls
        return s.requests()


@situation
def page_with_tools(binary):
    """The AI on this computer opens a page that brings a tool of its own, and uses it."""
    script = [call("webpane_open", url="https://shop.example/orders"), call(ORDERS["name"], id="3"), {"text": SHIPPED}]
    with skink(binary, script, tools=(*WINDOW, ORDERS)) as s:
        s.ask("where is my order 3 at shop.example?", SHIPPED)
        assert s.server.calls == ["webpane_open", ORDERS["name"]] and len(s.asked) == 1, (s.server.calls, s.asked)
        return s.requests()


@situation
def page_controls(binary):
    """The AI on this computer, in a window that offers zoom, scrolling and the page's named links."""
    controls = (tool("browser_control", "Stand-in window: zooms and scrolls.", action=STR),
                tool("browser_choose", "Stand-in window: follows a named link or button.", target=STR))
    with skink(binary, [call("browser_control", action="zoom_in"), {"text": "Zoomed in."}],
               tools=(*WINDOW, *controls), open_page=HOURS_PAGE) as s:
        s.ask("make the page bigger", "Zoomed in.")
        assert s.server.calls == ["browser_control"], s.server.calls
        return s.requests()


@situation
def earlier_task(binary):
    """The AI on this computer, when an earlier task is finished and put away."""
    script = [ANSWER, {"tool": "tasks__search", "args": {"query": "library"}}, {"text": "yes"},
              {"tool": "tasks__read", "args": {"task": 1}}, ANSWER]
    with skink(binary, script) as s:
        item = s.rpc("skink/items", action="add", text="Library hours")["item"]
        s.rpc("skink/items", action="update", id=item["identifier"], sessionId=s.sid)
        s.ask(QUESTION, SAYS)
        s.rpc("skink/items", action="update", id=item["identifier"], state="archived")
        s.open()
        s.ask("what did I find out about the library before?", SAYS, skinkTyped=True)
        return s.requests()[1:]  # from the new chat on


# What lets a site the person has visited be remembered, and an online AI hear of it.
REMEMBERS = dict(flags=("SKINK_SITE_LEARNING", "SKINK_ONLINE_MEMORY", "SKINK_SITE_EPISODES", "SKINK_BROWSING_MEMORY"),
                 source="observed", memories=["Visited shop.example. Visited on 7 days."])


@situation
def remembered_site(binary):
    """The AI on this computer, when a remembered site fits the question."""
    with skink(binary, [ANSWER], **REMEMBERS) as s:
        s.ask("Where can I get a new lamp?", SAYS, privateBrowsing=False)
        return s.requests()


@situation
def memory_unreadable(binary):
    """The AI on this computer, when Skink's memories couldn't be opened."""
    with skink(binary, [ANSWER], unreadable=True) as s:
        s.ask(QUESTION, SAYS)
        return s.requests()


@situation
def online(binary):
    """An online AI, in the browser with no page open, looks a fact up."""
    with skink(binary) as s:
        s.ask(QUESTION, SAYS, online=LOOKUP)
        assert s.server.calls == ["webpane_open", "webpane_read", "webpane_point"], s.server.calls
        return s.requests()


@situation
def online_remembered_site(binary):
    """An online AI, when a remembered site fits the question."""
    with skink(binary, **REMEMBERS) as s:
        s.ask("Where can I get a new lamp?", SAYS, online=[ANSWER], privateBrowsing=False)
        return s.requests()


@situation
def online_page_with_tools(binary):
    """An online AI, on a page that brings a tool of its own, uses it."""
    script = [call(ORDERS["name"], id="3"), {"text": SHIPPED}]
    with skink(binary, tools=(*WINDOW, ORDERS), open_page=SHOP_PAGE) as s:
        s.ask("where is my order 3?", SHIPPED, online=script)
        assert s.server.calls == [ORDERS["name"]] and len(s.asked) == 1, (s.server.calls, s.asked)
        return s.requests()


@situation
def online_page_taken(binary):
    """An online AI, when the person is using the page its tool was for."""
    script = [call(ORDERS["name"], id="3"), {"text": "I haven't looked up your order yet."}]
    with skink(binary, tools=(*WINDOW, ORDERS), open_page=SHOP_PAGE, taken=True) as s:
        s.ask("where is my order 3?", "I haven't looked up your order yet.", online=script)
        return s.requests()


@situation
def terminal_resumed(binary):
    """The AI on this computer, when a task begun in the browser with an online AI goes on in a terminal."""
    with skink(binary, pages=False) as s:
        item = s.rpc("skink/items", action="add", text="Plan a picnic")["item"]
        s.rpc("skink/items", action="update", id=item["identifier"], sessionId=s.sid)
        s.ask("Plan a picnic", "Pack a blanket.", online=[{"text": "Pack a blanket."}])
        s.stop()
        s.script.write_text(json.dumps([ANSWER]), encoding="utf-8")
        # As a person would: the example program, which starts the agent itself.
        ran = subprocess.run([sys.executable, str(EXAMPLE), "scripted", "--last"], input="Show me that passage.\n\n",
                             text=True, encoding="utf-8", capture_output=True, timeout=120,
                             env=dict(s.env, SKINK_AGENT=binary, SKINK_STORE=str(s.store), PYTHONIOENCODING="utf-8"))
        assert ran.returncode == 0 and "Skink: " + SAYS in ran.stdout, ran
        return s.requests(online_first=True)


class NewDay(Exception):
    """The run crossed midnight, here or in UTC, so no one day is the right one."""


def clock():
    """Today here, and today in UTC, by this test's own clock and never the agent's."""
    return datetime.date.today(), datetime.datetime.now(datetime.timezone.utc).date()


def long(day):
    return f"{day:%A}, {day:%B} {day.day}, {day.year}"


def lines(text):
    """text on several lines, so that a changed sentence is a changed line. A line
    that begins with a space goes on from the one before, and a real line break has
    a mark before it, so two different texts never look the same."""
    assert "\u21b5" not in text, "the mark for a line break is in the text itself"
    text = re.sub(r"(?<=[.!?]) (?=\S)", "\n ", text.replace("\n", "\u21b5\n"))
    assert not re.search(r"[ \t]$", text, re.M), "a line would end in a space, which editors remove: " + repr(text[-80:])
    return text


def shown(message):
    extra = " " + json.dumps(message["extra"], sort_keys=True) if message.get("extra") else ""
    words = message["content"]
    return [f"--- {message['role']}{extra} ---",
            lines(words) if isinstance(words, str) and words else "(no words)" if words == "" else f"(words: {json.dumps(words)})",
            *(f"(calls {name} with {arguments} {json.dumps(rest, sort_keys=True)})"
              for name, arguments, rest in message["calls"])]


def render(about, requests):
    """The saved copy for one situation. A request says in full only what an earlier
    one to the same AI didn't: the earlier one it shares most of its start with."""
    out, earlier = [about, HEADER], {}
    for who, request in requests:
        past = earlier.setdefault(who, [])
        out.append(f"===== to {who}, request {len(past) + 1} =====")
        messages = request["messages"]

        def shared(n):
            return sum(1 for old, new in zip(past[n]["messages"], messages) if old == new)
        like = max(range(len(past)), key=lambda n: (shared(n), n), default=None)
        if like is not None and not shared(like):
            like = None
        old = past[like] if like is not None else dict(messages=[], tools=ABSENT)
        same = []

        def as_before():
            if same:
                out.append((f"(message {same[0]}" if len(same) == 1 else f"(messages {same[0]} to {same[-1]}") +
                           f": as in request {like + 1})")
                same.clear()
        for at, message in enumerate(messages):
            if at < len(old["messages"]) and old["messages"][at] == message:
                same.append(at + 1)
            else:
                as_before()
                out += shown(message)
        as_before()
        if request["tools"] == old["tools"]:
            out.append(f"--- tools: as in request {like + 1} ---")
        else:
            out.append("--- tools ---" if request["tools"] else
                       "--- tools: none ---" if request["tools"] is None else "--- tools: an empty list ---")
            for name, description, parameters, rest in request["tools"] or []:
                out += [f"{name} {parameters}" + (f" {json.dumps(rest, sort_keys=True)}" if rest else ""),
                        "  " + lines(description if isinstance(description, str) and description else f"(description: {json.dumps(description)})").replace("\n", "\n  ")]
        if request["more"] != old.get("more", {}):
            out += ["--- also sent ---", json.dumps(request["more"], sort_keys=True)]
        past.append(request)
    return "\n".join(out) + "\n"


def steady(text, today, utc):
    """text with the three things that differ from day to day replaced, and only where
    they are the right day by the test's own clock. A wrong date stays as it is, and so
    fails the comparison. Any other date, in a page or a message, is left alone."""
    tomorrow = today + datetime.timedelta(1)
    for words, name in ((f"Today is {long(today)}", "Today is <today>"),
                        (f"Tomorrow is {long(tomorrow)}", "Tomorrow is <tomorrow>"),
                        (f'", completed {utc.isoformat()}', '", completed <date>')):
        text = text.replace(words, name)
    return text


def sent(binary, name):
    """What Skink sends in one situation, as its saved copy would have it."""
    test = situations[name]
    for _ in range(2):
        before = clock()
        requests = test(binary)
        if clock() == before:
            return steady(render(test.__doc__, requests), *before)
    raise NewDay  # twice in a row: the clock is being changed


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")  # a copy's marks, on any console
    binary, wanted = sys.argv[1], sys.argv[2:]
    record = "--record" in wanted
    chosen = [name for name in wanted if name != "--record"] or list(situations)
    assert not set(chosen) - set(situations), f"no such situation: {set(chosen) - set(situations)}"
    assert not record or chosen == list(situations), "--record takes every situation"
    # Each situation has its own agent, stand-ins and folder.
    with ThreadPoolExecutor(4) as pool:
        got = dict(zip(chosen, pool.map(lambda name: outcome(binary, name), chosen)))
    failed = []
    for name, text in got.items():
        path = SAVED / f"{name}.txt"
        if isinstance(text, Exception):
            failed.append(name)
            print(f"FAIL {name} - it didn't run: {type(text).__name__} {str(text)[:600]}")
        elif record:
            SAVED.mkdir(exist_ok=True)
            changed = not path.exists() or path.read_text(encoding="utf-8") != text
            path.write_text(text, encoding="utf-8", newline="\n")
            print(f"{'wrote' if changed else 'same '} {path.relative_to(HERE.parents[2])}")
        elif not path.exists():
            failed.append(name)
            print(f"FAIL {name} - there is no saved copy")
        elif path.read_text(encoding="utf-8") != text:
            failed.append(name)
            print(f"FAIL {name} - what Skink sends isn't the saved copy. '-' is saved, '+' is sent:")
            print("\n".join(difflib.unified_diff(path.read_text(encoding="utf-8").splitlines(), text.splitlines(),
                                                 "saved", "sent", lineterm="", n=1)))
        else:
            print(f"ok   {name}")
    if chosen == list(situations):
        for path in sorted(SAVED.glob("*.txt")):
            if path.stem not in situations and record:
                path.unlink()
                print(f"removed {path.name}")
            elif path.stem not in situations:
                failed.append(path.name)
                print(f"FAIL {path.name} - a saved copy of no situation")
    if failed:
        print("If the change was meant, write the saved copies again and review the difference:\n"
              f"  python3 tests/integration/instructions.py {binary} --record")
        sys.exit(f"{len(failed)} failed: {', '.join(failed)}")


def outcome(binary, name):
    try:
        return sent(binary, name)
    except Exception as error:  # reported by name, with the others still compared
        return error


if __name__ == "__main__":
    main()
