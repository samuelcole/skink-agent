"""Whether a press on a page asks the person first, goes ahead, or is refused.

Every row is one chat. It sets how far Skink may go on a site, which AI
answers, which window is connected and what that window offers, has the AI make
a press, and compares what happened: the questions the person was sent, the
presses the page was sent, and whether the call was reported as done. Nothing
here reads the instructions the AI was given.

The AI is scripted and the window is a stand-in on this computer. The stand-in
offers the tools and says what the page is. It never asks or refuses by itself,
so every question and refusal is the agent's.

How a row's result is written:
  a question is the names of the steps it showed, in order. "(unsure)" after a
  name means Skink told the person it can't say the step is harmless.
  "go further: act_on_own" is the question about a site's level.
  a press is the name of what the window was sent to press, counted as it
  arrives, whatever the window then answers. "(own yes)" after it means it was
  sent as approved by a question about it alone. "(unchecked)" means the agent
  passed the call on without looking at the page, for the window to decide.

A row that asked runs again for each of its questions, with a yes to those
before it and a no to that one. The same must happen up to that question, and
then nothing: no press, no further question, and the call is told of the no.
A call that failed is told apart by what the AI was told became of it: refused
because the site is at "You drive", refused because the settings can't be
read, or stopped because the level was lowered. Any other failure fails the row.

Mixes that can't occur, so they have no row:
- A press when the window doesn't offer the tool that presses. A row shows that
  such a call reaches neither the person nor the page.
- A press in answer to a look at a page (a message for the AI alone). A look is
  given no tools.
- The agent counting the page as the person's as a message starts. It forgets
  that before every message, and finds out again when the window sends a press
  back. Rows show what happens then.
- A question at "You drive". The press is refused before anyone is asked.
- "Do it for me" in a window that doesn't offer it, in the old window, or with
  another client. The first counts as "Ask me first"; the other two do their
  own asking, and rows show the agent passes their presses on.
- Being told it may press to find an answer (below), for an online AI, in the
  old window or with another client. Only the computer's own AI is told, and
  only in the new window.
- That note together with "Do it for me" on the same site, unless something
  changes in the middle of the message. Each such change has a row: the level
  is raised, the person changes the setting, or the page moves to another site.

Not repeated here, because tests/integration/acting.py has them and the level
doesn't change them: password and card fields, which are never typed into;
choosing from a list; a page that changed between the question and the press;
and what the question says.

Left out on purpose: a page whose title repeats the sentence that tells the AI
it may press. Today that makes every press in the message ask, also at "Do it
for me". It comes from how the agent finds out what it said, not from a rule
about pages, and checking it would mean copying the instructions here."""
import json
import os
import subprocess
import sys
import tempfile
import threading
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

WAIT = 30  # seconds, for anything that should take a moment

LIBRARY, SHOP = "https://library.example", "https://shop.example"
OPEN = "library.example"  # the page the window says is open as a message starts
YOU_DRIVE, ASK_FIRST, FOR_ME = 1, 3, 4  # as the settings save them
UNREADABLE = "{"

ACT, LEVEL = "pages__webpane_act", "pages__set_site_level"
TOOLS = ("webpane_open", "webpane_read", "webpane_snapshot", "webpane_act", "webpane_point",
         "set_site_level", "webpane_targets", "webpane_close")
PLAIN = {"role": "button", "under": "Your visit", "secret": False,
         "clickAlwaysAsks": False, "enterAlwaysAsks": False}
# The scripted AI, asked about one button, says only "Remove" could do harm.
ON_THE_PAGE = {
    "next": dict(PLAIN, name="Next"),
    "more": dict(PLAIN, name="More"),
    "remove": dict(PLAIN, name="Remove"),
    "hold": dict(PLAIN, name="Place hold", clickAlwaysAsks="form"),
    "search": dict(PLAIN, role="textbox", name="Search"),
    # What the window says about a box in a form that is sent with Enter.
    "title": dict(PLAIN, role="textbox", name="Title", enterAlwaysAsks="form"),
    "pay": dict(PLAIN, name="Continue", clickAlwaysAsks="sensitive", enterAlwaysAsks="sensitive"),
    "unchecked": {"role": "button", "name": "Open"},  # the window didn't say whether it asks
}
WHY = {"why": "To carry on", "effect": "none"}


def click(ref):
    return dict(ref=ref, do="click", **WHY)


TYPE = dict(ref="search", do="type", text="made-up words", **WHY)
ENTER = dict(ref="search", do="press", key="Enter", **WHY)
TAKEN = {"isError": True, "content": [{"type": "text", "text": "They are using it."}],
         "structuredContent": {"skink": "page_in_use", "site": LIBRARY}}


def press(*actions):
    """The AI's call that does these on the page."""
    return {"name": ACT, "arguments": {"actions": list(actions)}}


def level(to):
    """The AI's call that changes how far it may go on the open site, for this chat."""
    return {"name": LEVEL, "arguments": {"level": to, "reason": "It's quicker"}}


def site(limit, start_there=False, **more):
    return dict(ceiling=limit, useAsDefault=start_there, **more)


def saved(overall=None, sites=None, **more):
    """What the person chose in Settings: a limit overall, and one for each site."""
    acting = dict(more)
    if overall is not None:
        acting["ceiling"] = overall
    if sites is not None:
        acting["origins"] = sites
    return acting


class Window(BaseHTTPRequestHandler):
    """The browser's side: the tools, the open page, and what is on it."""

    def log_message(self, *args):
        pass

    def do_POST(self):
        world = self.server.world
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        result = {}
        if request["method"] == "tools/list":
            result = {"tools": [{"name": name, "description": name, "inputSchema": {"type": "object"}}
                                for name in world.tools]}
            if world.open:
                result["_meta"] = {"skink": {"openPage": {"host": world.open, "path": "/", "title": "A made-up page"}}}
        elif request["method"] == "tools/call":
            name, given = request["params"]["name"], request["params"]["arguments"]
            result = {"content": [{"type": "text", "text": "ok"}], "isError": False,
                      "structuredContent": {"ok": True}}
            if name == "webpane_targets":
                for change in world.at_first_look:
                    world.change(*change)
                world.at_first_look = ()
                count = len(given["refs"])
                result = {"content": [], "structuredContent": {
                    "origin": world.at, "document": "doc-1", "choices": [None] * count,
                    "targets": [ON_THE_PAGE.get(ref) for ref in given["refs"]],
                    "around": [""] * count, "holds": [""] * count}}
            elif name == "webpane_act":
                # Counted as it arrives, whatever the window then answers.
                about = request["params"].get("_meta", {}).get("skink")
                mark = (" (unchecked)" if about is None else " (own yes)" if about.get("approved") else "")
                with world.order:
                    world.events += [("pressed", ON_THE_PAGE.get(action.get("ref"), {}).get("name", "?") + mark)
                                     for action in given["actions"]]
                    if world.taken_at == world.presses:
                        world.events.append(("the window said", "the person is using the page"))
                        result = TAKEN
                    world.presses += 1
                for change in world.during:
                    world.change(*change)
                world.during = ()
        elif request["method"] == "skink/page_used":
            result = {"used": False}
        body = json.dumps({"jsonrpc": "2.0", "id": request.get("id"), "result": result}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class World:
    """One store, its settings and its window."""

    def __init__(self, root):
        self.root = Path(root)
        self.order, self.events = threading.Lock(), []
        self.tools, self.open, self.at = TOOLS, None, LIBRARY
        self.taken_at, self.presses = None, 0
        self.during, self.at_first_look, self.at_question = (), (), ()
        self.window = ThreadingHTTPServer(("127.0.0.1", 0), Window)
        self.window.daemon_threads, self.window.world = True, self
        threading.Thread(target=self.window.serve_forever, args=(0.02,), daemon=True).start()

    def close(self):
        self.window.shutdown()
        self.window.server_close()

    def change(self, what, to):
        """saved: the person's settings. open: the page open as a message starts.
        at: the site the page is on. tools: what the window offers.
        taken: the person is using the page when this press arrives, counted
        from 0 at the change, so the window sends it back undone."""
        if what == "saved" and to is None:
            pass  # nothing chosen yet
        elif what == "saved":
            folder = self.root / "permissions"
            folder.mkdir(exist_ok=True)
            text = to if isinstance(to, str) else json.dumps(
                {"version": 1, "revision": 1, "access": [], "tools": {}, "acting": to})
            (folder / "new").write_text(text, encoding="utf-8")
            os.replace(folder / "new", folder / "grants.json")
        elif what == "taken":
            self.taken_at, self.presses = to, 0
        else:
            assert what in ("open", "at", "tools"), what
            setattr(self, what, to)

    def chat(self):
        return {"cwd": str(self.root), "mcpServers": [{
            "name": "pages", "url": f"http://127.0.0.1:{self.window.server_port}/mcp",
            "headers": [{"name": "Authorization", "value": "Bearer test-only"}]}]}


class Agent:
    """ai: "local" is the computer's own AI, "online" one that isn't.
    window: "new", "new, asks only" (it doesn't offer "Do it for me"), "old",
    or "another client" (not a browser)."""

    def __init__(self, world, ai, window):
        self.world, self.answers, self.serial, self.sid = world, [], 0, None
        self.messages, self.news, self.gone = [], threading.Condition(), False
        self.writing = threading.Lock()
        browser = window != "another client"
        env = {k: v for k, v in os.environ.items() if k != "SKINK_BROWSER_APPROVALS"}
        if window == "old":
            env["SKINK_BROWSER_APPROVALS"] = "1"
        self.proc = subprocess.Popen(
            [sys.argv[1], "gecko" if browser else "acp", "local" if ai == "local" else "codex", str(world.root)],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, encoding="utf-8")
        if browser:
            stalled = threading.Timer(WAIT, self.proc.kill)  # so a start that hangs is named
            stalled.start()
            started = self.proc.stdout.readline()
            stalled.cancel()
            assert started.startswith("skink-agent "), f"the agent didn't start: {started!r}"
        threading.Thread(target=self.read, daemon=True).start()
        offers = {"clientCapabilities": {"_meta": {"skink": {"onItsOwn": True}}}} if window == "new" else {}
        assert "result" in self.ask("initialize", protocolVersion=1, **offers)
        self.sid = self.ask("session/new", **world.chat())["result"]["sessionId"]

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

    def read(self):
        for line in self.proc.stdout:
            message = json.loads(line)
            if message.get("method") == "session/request_permission":
                with self.world.order:
                    self.world.events.append(("asked", question(message["params"]["toolCall"])))
                for change in self.world.at_question:  # while the question is up
                    self.world.change(*change)
                self.world.at_question = ()
                self.write({"jsonrpc": "2.0", "id": message["id"],
                            "result": {"outcome": {"outcome": "selected", "optionId":
                                                   self.answers.pop(0) if self.answers else "allow"}}})
            with self.news:
                self.messages.append(message)
                self.news.notify_all()
        with self.news:
            self.gone = True
            self.news.notify_all()

    def write(self, message):
        with self.writing:  # the reader answers questions
            print(json.dumps(message), file=self.proc.stdin, flush=True)

    def ask(self, method, **params):
        self.serial += 1
        number = self.serial
        self.write({"jsonrpc": "2.0", "id": number, "method": method, "params": params})
        found = lambda m: m.get("id") == number and "method" not in m
        with self.news:
            self.news.wait_for(lambda: self.gone or any(map(found, self.messages)), WAIT)
            for message in self.messages:
                if found(message):
                    return message
        raise AssertionError(f"no reply to {method}")

    def say(self, calls, words="Go.", text=None, **meta):
        """One message in which the AI makes exactly these calls. Returns what
        happened, in order (the questions and the presses), and how each call
        that was made ended. text: the whole message, when it goes on with calls
        from an earlier one."""
        with self.world.order:
            self.world.events.clear()
        with self.news:
            self.messages.clear()
        reply = self.ask("session/prompt", sessionId=self.sid, _meta=meta,
                         prompt=[{"type": "text", "text": text or f"{words} CALL {json.dumps(calls)}"}])
        assert "result" in reply, reply
        # The agent also looks at the page by itself, before going on with a
        # step and after one. Those aren't the AI's calls.
        status, names = {}, [call["name"] for call in calls]
        for message in self.messages:
            update = message.get("params", {}).get("update", {})
            if update.get("sessionUpdate") == "tool_call" and update["title"] not in names:
                continue
            if update.get("sessionUpdate") == "tool_call" or update.get("toolCallId") in status:
                status[update["toolCallId"]] = ending(update, status.get(update["toolCallId"]))
        with self.world.order:
            events = list(self.world.events)
        return events, list(status.values())


def ending(update, before):
    """How a call ended, from what the agent said became of it: its status, the
    person's answer, and for one that failed, which refusal the AI was given."""
    if "status" not in update:
        return before
    said = "".join(part["content"]["text"] for part in update.get("content", []))
    if update["status"] != "failed":
        return update["status"]
    about = update.get("_meta", {}).get("skink", {})
    if about.get("permission") == "denied":
        return "denied"
    if about.get("left") is True:
        return "left to the person"
    for name, words in (('refused: "You drive"', "(guide) there"),
                        ("refused: settings unreadable", "couldn't be read from the user's settings"),
                        ("stopped: the level was lowered", "lowered how far you may act")):
        if words in said:
            return name
    return "failed: " + said[:120]  # no row expects this


def question(call):
    """A question as the person is shown it: what it is about, without the wording."""
    ask = call.get("_meta", {}).get("skink", {}).get("ask")
    if not ask:
        return "the client's own question"
    if ask["kind"] == "level":
        return "go further: " + ask["browser"]["to"]
    assert ask["kind"] == "actions", ask
    return ", ".join(step["page"]["name"] + ("" if step["agent"]["effect"] == "none" else f" ({step['agent']['effect']})")
                     for step in ask["steps"])


def asks(*names):
    """One question that shows these steps. After a yes, all of them are pressed."""
    return [("asked", ", ".join(names)), *(("pressed", name) for name in names)], "completed"


def goes_ahead(*names):
    """Pressed with no question."""
    return [("pressed", name) for name in names], "completed"


def happens(*events, ended="completed"):
    """Anything else, in order: ("asked", …) and ("pressed", …)."""
    return list(events), ended


# Nobody is asked and nothing is pressed, and the AI is told why.
REFUSED = ([], 'refused: "You drive"')
UNREAD = ([], "refused: settings unreadable")
failures, rows = [], 0


def row(name, expected, calls=None, *, ai="local", window="new", before=(), at_first_look=(), at_question=(),
        during=(), words="Go.", text=None, meta=None, **world_at_start):
    """One chat. world_at_start, before, at_first_look and during are changes to
    the world: see World.change. before: done before the message that counts,
    each either a change or an earlier message (its calls, or all that Agent.say
    takes, and as "ends" how its last call must end if not completed).
    at_first_look: made as the agent first looks at the page in that message,
    which is after the AI was told what it may do. at_question: made while its
    first question is up. during: made as its first press reaches the window."""
    global rows
    rows += 1
    calls = [press(click("next"))] if calls is None else calls

    def run(answers):
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
            world = World(folder)
            try:
                for change in world_at_start.items():
                    world.change(*change)
                with Agent(world, ai, window) as agent:
                    for step in before:
                        if isinstance(step, tuple):
                            world.change(*step)
                        else:
                            step = dict(step) if isinstance(step, dict) else dict(calls=step)
                            ends = step.pop("ends", "completed")
                            _, endings = agent.say(**step)
                            assert len(endings) == len(step["calls"]) and endings[-1] == ends, (
                                f"the message before ended {endings}, not {ends}")
                    world.at_first_look, world.at_question, world.during = at_first_look, at_question, during
                    agent.answers = list(answers)
                    return agent.say(calls, words, text, **(meta or {}))
            finally:
                world.close()

    try:
        events, endings = run([])
        got = events, endings[-1] if len(endings) == len(calls) else "never made"
        wrong = [] if got == expected else [f"expected {expected}", f"got      {got}"]
        # A no to each question in turn, after a yes to those before it: the
        # same happens up to that question, then nothing, and the call it
        # belongs to is told of the no.
        questions = [at for at, (kind, _) in enumerate(events) if kind == "asked"]
        for number, at in enumerate([] if wrong else questions):
            got = run(["allow"] * number + ["deny"])
            if (got[0], got[1][-1:]) != (events[:at + 1], ["denied"]):
                wrong = [f"after a no to question {number + 1}, expected {(events[:at + 1], ['denied'])}",
                         f"got      {(got[0], got[1][-1:])}"]
                break
    except Exception:
        wrong = traceback.format_exc().splitlines()
    if wrong:
        failures.append(name)
        print("FAIL", name, *wrong, sep="\n    ", flush=True)


# --- The rows ---------------------------------------------------------------

AT_THE_LIMIT = saved(FOR_ME, {LIBRARY: site(FOR_ME, True)})
MAY_GO_FURTHER = saved(FOR_ME, {LIBRARY: site(FOR_ME)})
BOTH_AIS = ("local", "online")


def the_sites_level_decides():
    """No page is open as the message starts, so only the setting counts."""
    for ai in BOTH_AIS:
        for name, setting, expected in (
                ("nothing saved", None, asks("Next")),
                ("a limit of You drive", saved(YOU_DRIVE), REFUSED),
                ("the old level 2, which is You drive now", saved(2), REFUSED),
                ("a limit of Ask me first", saved(ASK_FIRST), asks("Next")),
                ("a limit of Do it for me, nothing for the site", saved(FOR_ME), asks("Next")),
                ("the site starts at Do it for me", AT_THE_LIMIT, goes_ahead("Next")),
                ("the site may go as far as Do it for me", MAY_GO_FURTHER, asks("Next")),
                ("the site starts at its limit, Ask me first", saved(FOR_ME, {LIBRARY: site(ASK_FIRST, True)}), asks("Next")),
                ("the site is at You drive", saved(FOR_ME, {LIBRARY: site(YOU_DRIVE)}), REFUSED),
                ("the site starts at You drive", saved(FOR_ME, {LIBRARY: site(YOU_DRIVE, True)}), REFUSED),
                ("the site's own setting counts, not the overall one: higher", saved(YOU_DRIVE, {LIBRARY: site(FOR_ME, True)}), goes_ahead("Next")),
                ("the site's own setting counts, not the overall one: may go further", saved(YOU_DRIVE, {LIBRARY: site(FOR_ME)}), asks("Next")),
                ("a site with nothing chosen keeps the overall limit", saved(YOU_DRIVE, {LIBRARY: {}}), REFUSED),
                ("another site's setting", saved(FOR_ME, {SHOP: site(FOR_ME, True)}), asks("Next")),
                ("the same site over http", saved(FOR_ME, {"http://library.example": site(FOR_ME, True)}), asks("Next")),
                ("a limit that makes no sense", saved(5), asks("Next")),
                ("a site setting that makes no sense", saved(FOR_ME, {LIBRARY: FOR_ME}), asks("Next")),
                ("settings that can't be read", UNREADABLE, UNREAD)):
            row(f"level: {name}, {ai} AI", expected, ai=ai, saved=setting)


def the_window_and_the_client():
    for ai in BOTH_AIS:
        who = f", {ai} AI"
        # A window that doesn't offer "Do it for me" gets "Ask me first" at most.
        for name, setting, expected in (("Do it for me", AT_THE_LIMIT, asks("Next")),
                                        ("nothing saved", None, asks("Next")),
                                        ("You drive", saved(YOU_DRIVE), REFUSED)):
            row(f"window that asks only: {name}{who}", expected, ai=ai, window="new, asks only", saved=setting)
        # The old window and other clients ask for themselves. The agent passes
        # the call on as it is, whatever is saved.
        for window in ("old", "another client"):
            for name, setting in (("Do it for me", AT_THE_LIMIT), ("nothing saved", None),
                                  ("You drive", saved(YOU_DRIVE)), ("unreadable", UNREADABLE)):
                row(f"{window}: {name}{who}", goes_ahead("Next (unchecked)", "More (unchecked)"),
                    [press(click("next"), click("more"))], ai=ai, window=window, saved=setting, open=OPEN)
    # Without the tool that presses there is nothing to decide.
    row("the window offers no tool that presses", ([], "never made"),
        tools=tuple(name for name in TOOLS if name != "webpane_act"), open=OPEN)


def the_level_changes_in_the_chat():
    for ai in BOTH_AIS:
        who = f", {ai} AI"
        further = ("asked", "go further: act_on_own")
        for name, expected, calls, more in (
                ("raised with a yes, then a press", happens(further, ("pressed", "Next")),
                 [level("act_on_own"), press(click("next"))], dict(saved=MAY_GO_FURTHER)),
                ("raised where they needn't be asked", goes_ahead("Next"),
                 [level("act_on_own"), press(click("next"))],
                 dict(saved=saved(FOR_ME, {LIBRARY: site(FOR_ME, askBeforeRaising=False)}))),
                ("raised past the limit", asks("Next"),
                 [level("act_on_own"), press(click("next"))], dict(saved=saved(ASK_FIRST))),
                ("raised in a window that asks only", asks("Next"),
                 [level("act_on_own"), press(click("next"))], dict(saved=MAY_GO_FURTHER, window="new, asks only")),
                ("lowered to Ask me first", asks("Next"),
                 [level("act_with_ok"), press(click("next"))], dict(saved=AT_THE_LIMIT)),
                ("lowered to You drive", REFUSED,
                 [level("guide"), press(click("next"))], dict(saved=AT_THE_LIMIT)),
                ("lowered, then raised again with nobody asked", goes_ahead("Next"),
                 [level("guide"), level("act_on_own"), press(click("next"))], dict(saved=AT_THE_LIMIT)),
                ("raised from You drive as far as it goes", happens(("asked", "go further: act_with_ok"), *asks("Next")[0]),
                 [level("guide"), level("act_with_ok"), press(click("next"))], dict(saved=None)),
                ("raised in an earlier message", goes_ahead("Next"),
                 None, dict(saved=MAY_GO_FURTHER, before=[[level("act_on_own")]])),
                ("lowered in an earlier message", REFUSED,
                 None, dict(saved=AT_THE_LIMIT, before=[[level("guide")]])),
                ("raised for another site", asks("Next"),
                 None, dict(saved=saved(FOR_ME, {SHOP: site(FOR_ME)}),
                            before=[("at", SHOP), [level("act_on_own")], ("at", LIBRARY)])),
                ("raised, then the person changed the site's setting", asks("Next"),
                 None, dict(saved=MAY_GO_FURTHER, before=[
                     [level("act_on_own")], ("saved", saved(FOR_ME, {LIBRARY: site(FOR_ME, askBeforeRaising=False)}))])),
                ("raised, then the person lowered the limit", REFUSED,
                 None, dict(saved=MAY_GO_FURTHER, before=[[level("act_on_own")], ("saved", saved(YOU_DRIVE))])),
                ("the person raised the site in the middle of a message", happens(
                    ("asked", "Next"), ("pressed", "Next"), ("pressed", "More")),
                 [press(click("next")), press(click("more"))], dict(during=[("saved", AT_THE_LIMIT)])),
                ("the person lowered the site in the middle of a message", happens(("pressed", "Next"), ended=REFUSED[1]),
                 [press(click("next")), press(click("more"))],
                 dict(saved=AT_THE_LIMIT, during=[("saved", saved(YOU_DRIVE))])),
                ("the person lowered the site in the middle of a list",
                 happens(("pressed", "Next"), ended="stopped: the level was lowered"),
                 [press(click("next"), click("more"))],
                 dict(saved=AT_THE_LIMIT, during=[("saved", saved(YOU_DRIVE))])),
                ("the person lowered the site to Ask me first in the middle of a list",
                 happens(("pressed", "Next"), ended="stopped: the level was lowered"),
                 [press(click("next"), click("more"))],
                 dict(saved=AT_THE_LIMIT, during=[("saved", saved(ASK_FIRST))])),
                ("the person lowered the site while the question was up",
                 happens(("asked", "Next"), ended="stopped: the level was lowered"),
                 None, dict(at_question=[("saved", saved(YOU_DRIVE))])),
                ("the person raised the site while the question was up", asks("Next"),
                 None, dict(at_question=[("saved", AT_THE_LIMIT)]))):
            row(f"in the chat: {name}{who}", expected, calls, ai=ai, **more)


# What the AI can do in one call, and what becomes of it at each level.
KINDS = {
    "one press": [click("next")],
    "two presses": [click("next"), click("more")],
    "typing": [TYPE],
    "typing, then a press": [TYPE, click("next")],
    "Enter in a box": [ENTER],
    "a press that may do harm": [click("remove")],
    "a press, then one that may do harm": [click("next"), click("remove")],
    "a press that sends a form": [click("hold")],
    "Enter in a form's box": [dict(ENTER, ref="title")],
    "typing, then Enter in a form's box": [dict(TYPE, ref="title"), dict(ENTER, ref="title")],
    "a press, one that sends a form, then another": [click("next"), click("hold"), click("more")],
    "a press beside a card field": [click("pay")],
    "a press the window said nothing about": [click("unchecked")],
    "a press the AI says sends something": [dict(click("next"), effect="sends")],
    "a press the AI is unsure of": [dict(click("next"), effect="unsure")],
    "typing the AI is unsure of": [dict(TYPE, effect="unsure")],
    "typing with a line break": [dict(TYPE, text="made-up\nwords")],
}
def alone(name, shown=None):
    """A question about this step only, and after a yes it is sent as approved."""
    return [("asked", shown or name), ("pressed", name + " (own yes)")]


ALONE = alone("Remove", "Remove (unsure)")
FORM = happens(*alone("Place hold"))
# These ask alone at every level.
ALWAYS = {
    "a press that sends a form": FORM,
    "Enter in a form's box": happens(*alone("Title")),
    "a press beside a card field": happens(*alone("Continue")),
    "a press the window said nothing about": happens(*alone("Open")),
    "a press the AI says sends something": happens(*alone("Next", "Next (sends)")),
    "a press the AI is unsure of": happens(*alone("Next", "Next (unsure)")),
    "typing with a line break": happens(*alone("Search")),
}
AT_ASK_FIRST = {  # every list asks, and what may do harm never shares a yes
    "one press": asks("Next"),
    "two presses": asks("Next", "More"),
    "typing": asks("Search"),
    "typing, then a press": asks("Search", "Next"),
    "Enter in a box": asks("Search"),
    # By itself it's asked about anyway, so nothing is judged.
    "a press that may do harm": asks("Remove"),
    "a press, then one that may do harm": happens(("asked", "Next"), ("pressed", "Next"), *ALONE),
    "typing, then Enter in a form's box": happens(("asked", "Title"), ("pressed", "Title"), *alone("Title")),
    # What comes after the one that asks alone is handed back to the AI.
    "a press, one that sends a form, then another": happens(("asked", "Next"), ("pressed", "Next"), *alone("Place hold")),
    "typing the AI is unsure of": happens(*alone("Search", "Search (unsure)")),
    **ALWAYS,
}
AT_FOR_ME = {  # only what may do harm asks
    "one press": goes_ahead("Next"),
    "two presses": goes_ahead("Next", "More"),
    "typing": goes_ahead("Search"),
    "typing, then a press": goes_ahead("Search", "Next"),
    "Enter in a box": goes_ahead("Search"),
    "a press that may do harm": happens(*ALONE),
    "a press, then one that may do harm": happens(("pressed", "Next"), *ALONE),
    "typing, then Enter in a form's box": happens(("pressed", "Title"), *alone("Title")),
    "a press, one that sends a form, then another": happens(("pressed", "Next"), *alone("Place hold")),
    "typing the AI is unsure of": goes_ahead("Search"),
    **ALWAYS,
}
# Told it may press to find an answer, and then at "Do it for me": every press
# asks. Typing alone doesn't.
AT_FOR_ME_AFTER_THE_NOTE = {**AT_ASK_FIRST, "typing": goes_ahead("Search"),
                            "typing the AI is unsure of": goes_ahead("Search")}


def each_kind_of_press():
    elsewhere = saved(FOR_ME, {SHOP: site(FOR_ME, True)})
    for kind, actions in KINDS.items():
        for ai in BOTH_AIS:
            for name, expected, more in (
                    ("You drive", REFUSED, dict(saved=saved(YOU_DRIVE))),
                    ("You drive, a page open", REFUSED, dict(saved=saved(YOU_DRIVE), open=OPEN)),
                    ("Ask me first", AT_ASK_FIRST[kind], {}),
                    ("Ask me first, a page open", AT_ASK_FIRST[kind], dict(open=OPEN)),
                    ("Do it for me", AT_FOR_ME[kind], dict(saved=AT_THE_LIMIT)),
                    ("Do it for me, a page open", AT_FOR_ME[kind], dict(saved=AT_THE_LIMIT, open=OPEN))):
                row(f"{kind} at {name}, {ai} AI", expected, [press(*actions)], ai=ai, **more)
        # The page open as the message starts is at "Ask me first". The press
        # lands on another site, which is at "Do it for me".
        row(f"{kind} at Do it for me, after the note, local AI", AT_FOR_ME_AFTER_THE_NOTE[kind],
            [press(*actions)], saved=elsewhere, open=OPEN, at=SHOP)
        row(f"{kind} at Do it for me, a page open elsewhere, online AI", AT_FOR_ME[kind],
            [press(*actions)], ai="online", saved=elsewhere, open=OPEN, at=SHOP)


def the_person_takes_the_page():
    """The window sends a press back undone when the person is using the page.
    What is left of the call is theirs, and nothing more is sent."""
    in_use = ("the window said", "the person is using the page")
    two = [press(click("next"), click("more"))]
    for ai in BOTH_AIS:
        for name, expected, calls, more in (
                ("at the first press of a list, Do it for me",
                 happens(("pressed", "Next"), in_use, ended="left to the person"), two, dict(saved=AT_THE_LIMIT, taken=0)),
                ("at the second press of a list, Do it for me",
                 happens(("pressed", "Next"), ("pressed", "More"), in_use, ended="left to the person"),
                 two, dict(saved=AT_THE_LIMIT, taken=1)),
                ("at the first press of a list, Ask me first",
                 happens(("asked", "Next, More"), ("pressed", "Next"), in_use, ended="left to the person"),
                 two, dict(taken=0)),
                ("at the one that asks alone, after a press",
                 happens(("pressed", "Next"), *alone("Place hold"), in_use, ended="left to the person"),
                 [press(click("next"), click("hold"))], dict(saved=AT_THE_LIMIT, taken=1)),
                ("and the AI's next call is never made",
                 happens(("pressed", "Next"), in_use, ended="never made"),
                 [press(click("next")), press(click("more"))], dict(saved=AT_THE_LIMIT, taken=0))):
            row(f"the person takes the page {name}, {ai} AI", expected, calls, ai=ai, **more)


def told_it_may_press_to_find_an_answer():
    """The local AI is told it may press something to find an answer only where
    every press asks anyway: a page is open as the message starts, and its site
    is at "Ask me first". After that no press in the message goes unasked.

    In each row the press lands on another site, at "Do it for me". So it asks
    only if the AI was told that."""
    def elsewhere(**sites):
        return saved(FOR_ME, {SHOP: site(FOR_ME, True), **sites})
    http = "http://library.example"
    for name, expected, more in (
            ("a page open at Ask me first", asks("Next"), {}),
            ("the same, with a limit of Ask me first overall", asks("Next"),
             dict(saved=saved(ASK_FIRST, {SHOP: site(FOR_ME, True)}))),
            ("the same, and the open site may go further", asks("Next"),
             dict(saved=elsewhere(**{LIBRARY: site(FOR_ME), http: site(FOR_ME)}))),
            ("an online AI", goes_ahead("Next"), dict(ai="online")),
            ("no page open", goes_ahead("Next"), dict(open=None)),
            ("the open site is at Do it for me", goes_ahead("Next"),
             dict(saved=elsewhere(**{LIBRARY: site(FOR_ME, True), http: site(FOR_ME, True)}))),
            ("the open site is at You drive", goes_ahead("Next"),
             dict(saved=elsewhere(**{LIBRARY: site(YOU_DRIVE), http: site(YOU_DRIVE)}))),
            # The window doesn't say whether a page is http or https, so both have to ask.
            ("only https is at Ask me first", goes_ahead("Next"), dict(saved=elsewhere(**{http: site(FOR_ME, True)}))),
            ("only http is at Ask me first", goes_ahead("Next"), dict(saved=elsewhere(**{LIBRARY: site(FOR_ME, True)}))),
            ("only https is above You drive", goes_ahead("Next"), dict(saved=elsewhere(**{http: site(YOU_DRIVE)}))),
            ("the settings can't be read until after it was told", goes_ahead("Next"),
             dict(saved=UNREADABLE, at_first_look=[("saved", elsewhere())])),
            ("the open site was raised in an earlier message", goes_ahead("Next"),
             dict(saved=elsewhere(**{LIBRARY: site(FOR_ME), http: site(FOR_ME)}),
                  before=[("at", LIBRARY), [level("act_on_own")], ("at", SHOP)])),
            ("the open site was lowered in an earlier message", asks("Next"),
             dict(saved=elsewhere(**{LIBRARY: site(FOR_ME, True)}),
                  before=[("at", LIBRARY), [level("act_with_ok")], ("at", SHOP)])),
            ("the open site was lowered to You drive in an earlier message", goes_ahead("Next"),
             dict(saved=elsewhere(**{LIBRARY: site(FOR_ME, True)}),
                  before=[("at", LIBRARY), [level("guide")], ("at", SHOP)]))):
        row(f"told it may press: {name}", expected, **dict(dict(saved=elsewhere(), open=OPEN, at=SHOP), **more))


def the_note_lasts_one_message():
    """Whatever changes after the AI was told, the message's presses ask. The
    person's next message starts afresh."""
    further = ("asked", "go further: act_on_own")
    both = [press(click("next")), press(click("more"))]
    one_by_one = [("asked", "Next"), ("pressed", "Next"), ("asked", "More"), ("pressed", "More")]
    elsewhere = saved(FOR_ME, {SHOP: site(FOR_ME, True)})
    # REDO: the scripted AI makes the call again when a message goes on with it.
    left = [("taken", 0), dict(calls=[press(click("next"))], words="Go. REDO", ends="left to the person")]
    for name, expected, calls, more in (
            ("the level is raised in the middle", happens(further, *one_by_one),
             [level("act_on_own"), *both], dict(saved=MAY_GO_FURTHER)),
            ("the level is raised in the middle, one list", happens(further, *asks("Next", "More")[0]),
             [level("act_on_own"), press(click("next"), click("more"))], dict(saved=MAY_GO_FURTHER)),
            ("the person raises the site in the middle", happens(*one_by_one),
             both, dict(during=[("saved", AT_THE_LIMIT)])),
            ("the page moves to a site at Do it for me in the middle", happens(*one_by_one),
             both, dict(saved=saved(FOR_ME, {SHOP: site(FOR_ME, True)}), during=[("at", SHOP)])),
            # The same three with no page open as the message starts.
            ("no page open, and the level is raised in the middle", happens(further, ("pressed", "Next"), ("pressed", "More")),
             [level("act_on_own"), *both], dict(saved=MAY_GO_FURTHER, open=None)),
            ("no page open, and the person raises the site in the middle",
             happens(("asked", "Next"), ("pressed", "Next"), ("pressed", "More")),
             both, dict(during=[("saved", AT_THE_LIMIT)], open=None)),
            ("no page open, and the page moves to a site at Do it for me in the middle",
             happens(("asked", "Next"), ("pressed", "Next"), ("pressed", "More")),
             both, dict(saved=saved(FOR_ME, {SHOP: site(FOR_ME, True)}), during=[("at", SHOP)], open=None)),
            # The next message.
            ("the next message, with the site now at Do it for me", goes_ahead("Next"),
             None, dict(before=[[press(click("next"))], ("saved", AT_THE_LIMIT)])),
            ("the next message, with no page open, on a site at Do it for me", goes_ahead("Next"),
             None, dict(saved=saved(FOR_ME, {SHOP: site(FOR_ME, True)}),
                        before=[[press(click("next"))], ("open", None), ("at", SHOP)])),
            ("the next message, raised in the one before", goes_ahead("Next"),
             None, dict(saved=MAY_GO_FURTHER, before=[[level("act_on_own"), press(click("next"))]])),
            ("the next message is Try again, with the site now at Do it for me", goes_ahead("Next"),
             None, dict(before=[[press(click("next"))], ("saved", AT_THE_LIMIT)], meta=dict(skinkRetry=True))),
            ("the next message still has the page open at Ask me first", asks("Next"),
             None, dict(saved=elsewhere, before=[[press(click("next"))], ("at", SHOP)])),
            # The person took the page at the press, so it was left to them. A
            # message that goes on with it is about more than the open page:
            # the AI isn't told it may press, and the site's own level decides.
            ("a new message after a press was left to them", asks("Next"),
             None, dict(saved=elsewhere, before=[*left, ("at", SHOP)])),
            ("going on when they hand the page back", goes_ahead("Next"),
             None, dict(saved=elsewhere, before=[*left, ("at", SHOP)], text="Handed back the page",
                        meta=dict(skinkHandBack=True))),
            ("going on when they write to keep going", goes_ahead("Next"),
             None, dict(saved=elsewhere, before=[*left, ("at", SHOP)], text="keep going"))):
        row(f"after being told: {name}", expected, calls, **dict(dict(open=OPEN), **more))


for group in (the_sites_level_decides, the_window_and_the_client, the_level_changes_in_the_chat,
              each_kind_of_press, the_person_takes_the_page, told_it_may_press_to_find_an_answer, the_note_lasts_one_message):
    failed, ran = len(failures), rows
    group()
    print("FAIL" if len(failures) > failed else "ok  ", group.__name__, f"({rows - ran} rows)", flush=True)
sys.exit(f"failed: {len(failures)} of {rows} rows" if failures else 0)
