"""The suggestions the agent keeps for the to-do list: the first-day ones seeded
once on a store nothing has been written to, listed, accepted onto the list,
dismissed for good, the record of which were picked and which cleared, and what
a damaged file does to them. Uses tasks-agent, the
scripted local provider items.py also uses."""
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

if hasattr(signal, "alarm"):
    signal.alarm(120)

binary, real = sys.argv[1:]
UUID7 = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}")
STAMP = re.compile(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ")

RECIPE = "Find a simple weeknight pasta recipe and open it."
NEWS = "Open today's top news story and sum it up in three lines."
BOOK = "Find a well-reviewed book to read this weekend."
# Seeded book, news, recipe in one write; the list is newest first, and
# ties in the stamp keep the order they were written in, reversed.
FIRST_DAY = [RECIPE, NEWS, BOOK]


class Agent:
    def __init__(self, store, source="local", binary=binary):
        self.proc = subprocess.Popen(
            [binary, "acp", source, str(store)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8",
        )
        self.serial = 0
        self.call("initialize", protocolVersion=1)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)

    def reply(self, method, **params):
        """The reply to one request, past any notifications before it."""
        self.serial += 1
        print(json.dumps({"jsonrpc": "2.0", "id": self.serial, "method": method,
                          "params": params}), file=self.proc.stdin, flush=True)
        self.notices = []
        while True:
            line = self.proc.stdout.readline()
            assert line, "agent disconnected"
            message = json.loads(line)
            if message.get("id") == self.serial and "method" not in message:
                return message
            self.notices.append(message)

    def call(self, method, **params):
        reply = self.reply(method, **params)
        assert "result" in reply, (method, params, reply)
        return reply["result"]

    def refuse(self, method, **params):
        reply = self.reply(method, **params)
        assert "error" in reply, (method, params, reply)
        return reply["error"]

    def suggestions(self, **params):
        return self.call("skink/suggestions", **params)["suggestions"]

    def items(self, **params):
        return self.call("skink/items", **params)["items"]


def texts(rows):
    return [row.get("text") for row in rows]


def store_file(store):
    return store / "items" / "suggestions.json"


# (a) Starting and closing the agent writes nothing. The first list on a store
# nothing has been written to seeds the three first-day suggestions once, and a
# restart doesn't seed again.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "fresh"
    with Agent(store):
        pass
    assert not store_file(store).exists(), "start alone wrote the suggestions"
    assert not (store / "items" / "items.json").exists()
    with Agent(store) as agent:
        listed = agent.suggestions()
        assert texts(listed) == FIRST_DAY, listed
        for row in listed:
            assert UUID7.fullmatch(row["identifier"]), row
            assert STAMP.fullmatch(row["created_at"]), row
            assert row["source"] == "first_day"
            assert "reason" not in row and "key" not in row and "url" not in row, row
        assert agent.items() == []
        first_ids = [row["identifier"] for row in listed]
    with Agent(store) as agent:
        again = agent.suggestions()
        assert [row["identifier"] for row in again] == first_ids, again
print("PASS (a) starting writes nothing; a fresh store seeds once, in order")

# (a2) A store whose item list has been written gets no first-day seeds.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "has-items"
    with Agent(store) as agent:
        agent.call("skink/items", action="add", text="already here")
    with Agent(store) as agent:
        assert agent.suggestions() == []
    assert not store_file(store).exists(), "a store with items got seeds"
print("PASS (a2) a store with an existing item list gets no seeds")

# (a3) A store that can't be written to still lists, with nothing offered and
# nothing broken. Skipped when running as root, which can write anywhere.
if os.name == "posix" and os.geteuid() != 0:
    with tempfile.TemporaryDirectory() as root:
        store = Path(root) / "readonly"
        (store / "items").mkdir(parents=True)
        (store / "items").chmod(0o500)
        try:
            with Agent(store) as agent:
                assert agent.suggestions() == []
        finally:
            (store / "items").chmod(0o700)
    print("PASS (a3) a store that can't be written still lists, empty")

# (b) Accepting one puts it on the list, and removes it from the suggestions.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "accept"
    with Agent(store) as agent:
        recipe = next(r for r in agent.suggestions() if r["text"] == RECIPE)
        item = agent.call("skink/suggestions", action="accept",
                          id=recipe["identifier"])["item"]
        assert UUID7.fullmatch(item["identifier"]), item
        assert item["text"] == RECIPE and item["state"] == "open", item
        assert "source" not in item and "key" not in item and "reason" not in item, item
        assert RECIPE not in texts(agent.suggestions())
        assert texts(agent.items()) == [RECIPE]
        error = agent.refuse("skink/suggestions", action="accept", id=recipe["identifier"])
        assert error["code"] == -32602, error
    with Agent(store) as agent:
        assert RECIPE not in texts(agent.suggestions())
        assert texts(agent.items()) == [RECIPE]
        assert agent.items()[0]["identifier"] == item["identifier"]
        # Accepting doesn't dismiss: the idea is not in the dismissed list.
    saved = json.loads(store_file(store).read_text(encoding="utf-8"))
    assert {"source": "first_day", "key": "recipe"} not in saved["dismissed"], saved
print("PASS (b) accepting a suggestion adds it to the list, once, across a restart")

# (b2) The item is the commit point. Even if recording the pick fails,
# the window may run the item once, not again on retry or after archiving.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "half"
    with Agent(store) as agent:
        first = agent.call("skink/suggestions")["suggestions"][0]["identifier"]
        # Where the new file would be written, so saving it fails.
        blocked = store / "items" / "suggestions.json.tmp"
        (blocked / "x").mkdir(parents=True)
        item = agent.call("skink/suggestions", action="accept", id=first)["item"]
        assert item["identifier"] == first and agent.items() == [item]
        agent.refuse("skink/suggestions", action="accept", id=first)
        assert RECIPE not in texts(agent.suggestions())
        agent.call("skink/items", action="update", id=first, state="archived")
    with Agent(store) as agent:
        assert RECIPE not in texts(agent.suggestions())
        (blocked / "x").rmdir()
        blocked.rmdir()
        agent.refuse("skink/suggestions", action="accept", id=first)
        assert not agent.items()
        assert [i["identifier"] for i in agent.items(archived=True)] == [first]
print("PASS (b2) a committed item isn't offered or run again")

# (c) Dismissing one removes it, and it stays gone across a restart with the
# rest untouched. The dismissal itself is written down.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "dismiss"
    with Agent(store) as agent:
        news = next(r for r in agent.suggestions() if r["text"] == NEWS)
        assert agent.call("skink/suggestions", action="dismiss", id=news["identifier"]) == {}
        assert NEWS not in texts(agent.suggestions())
        error = agent.refuse("skink/suggestions", action="dismiss", id=news["identifier"])
        assert error["code"] == -32602, error
        left = [r["identifier"] for r in agent.suggestions()]
        assert agent.items() == []
    saved = json.loads(store_file(store).read_text(encoding="utf-8"))
    assert {"source": "first_day", "key": "news"} in saved["dismissed"], saved
    with Agent(store) as agent:
        assert [r["identifier"] for r in agent.suggestions()] == left
        assert NEWS not in texts(agent.suggestions())
print("PASS (c) a dismissed suggestion stays gone across a restart")

# (d) Bad requests change nothing: there is no ACP way to add a suggestion,
# and accept or dismiss need exactly one id.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "bad"
    with Agent(store) as agent:
        ident = agent.suggestions()[0]["identifier"]
        before = store_file(store).read_bytes()
        for bad in (
            {"action": "add", "text": "sneaky"},
            {"action": "propose", "text": "sneaky"},
            {"action": "clear"},
            {"action": None},
            {"action": "accept"},
            {"action": "dismiss"},
            {"action": "accept", "id": ident, "text": "x"},
            {"action": "dismiss", "id": ident, "archived": True},
            {"action": "accept", "id": "nobody"},
            {"action": "dismiss", "id": "nobody"},
            {"action": "dismiss", "id": 7},
            {"action": "dismiss", "identifier": ident},
            {"text": "x"},
            {"surprise": 1},
        ):
            error = agent.refuse("skink/suggestions", **bad)
            assert error["code"] == -32602, (bad, error)
        assert store_file(store).read_bytes() == before
        assert len(agent.suggestions()) == 3
        assert agent.items() == []
    # A settings process has no chats, so it can't honor a suggestion.
    with Agent(store, "--setup", real) as agent:
        agent.refuse("skink/suggestions")
print("PASS (d) malformed requests are refused and write nothing")

# (e) The list never has more than three, and a reason shows when a stored
# suggestion has one. ACP can't add a fourth, so the store file gets one.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "cap"
    with Agent(store) as agent:
        agent.suggestions()
    path = store_file(store)
    saved = json.loads(path.read_text(encoding="utf-8"))
    saved["suggestions"].append({
        "identifier": "0196f4c0-0000-7000-8000-000000000001",
        "source": "later",
        "key": "extra",
        "text": "A fourth, newest suggestion.",
        "reason": "Because you asked for one.",
        "created_at": "2030-01-01T00:00:00Z",
    })
    path.write_text(json.dumps(saved), encoding="utf-8")
    with Agent(store) as agent:
        capped = agent.suggestions()
        assert len(capped) == 3, capped
        assert capped[0]["text"] == "A fourth, newest suggestion.", capped
        assert capped[0]["reason"] == "Because you asked for one.", capped
        assert "key" not in capped[0] and capped[0]["source"] == "later", capped
        # Newest first: the fourth, then the two newest seeds; the oldest seed
        # (book) is the one left off.
        assert texts(capped) == ["A fourth, newest suggestion.", RECIPE, NEWS], capped
print("PASS (e) the list is capped at three and shows a stored reason")

# (f) A list this build can't read is an error, never an empty list, and is
# never written over.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "damaged"
    with Agent(store) as agent:
        agent.suggestions()
    path = store_file(store)
    good = json.loads(path.read_text(encoding="utf-8"))
    first = good["suggestions"][0]
    damaged = [
        path.read_bytes()[:-9],
        b"",
        b"[]",
        json.dumps({**good, "version": 2}).encode(),
        json.dumps({**good, "suggestions": "nope"}).encode(),
        json.dumps({**good, "dismissed": {}}).encode(),
        json.dumps({**good, "suggestions": [{k: v for k, v in first.items()
                                             if k != "identifier"}]}).encode(),
        json.dumps({**good, "suggestions": good["suggestions"] * 2}).encode(),
        json.dumps({**good, "suggestions": [{**first, "url": "https://example.com"}]}).encode(),
        json.dumps({**good, "suggestions": [{k: v for k, v in first.items()
                                             if k != "text"}]}).encode(),
        json.dumps({**good, "suggestions": [{**first, "reason": 3}]}).encode(),
        json.dumps({**good, "suggestions": [{**first, "key": ""}]}).encode(),
        json.dumps({**good, "dismissed": [{"source": "first_day"}]}).encode(),
        json.dumps({**good, "suggestions": [{**first, "checked": "yes"}]}).encode(),
        json.dumps({**good, "decided": {}}).encode(),
        json.dumps({**good, "decided": [{"source": "first_day", "outcome": "picked"}]}).encode(),
        json.dumps({**good, "decided": [{"source": "first_day", "outcome": 3,
                                         "at": "2030-01-01T00:00:00Z"}]}).encode(),
        json.dumps({**good, "decided": [{"source": "first_day", "outcome": "picked", "text": 3,
                                         "at": "2030-01-01T00:00:00Z"}]}).encode(),
    ]
    for raw in damaged:
        path.write_bytes(raw)
        with Agent(store) as agent:
            assert agent.refuse("skink/suggestions")["data"] == {
                "reason": "suggestions_unreadable"}, raw
            assert agent.refuse("skink/suggestions", action="accept",
                                id=first["identifier"])["data"] == {
                "reason": "suggestions_unreadable"}, raw
            assert agent.refuse("skink/suggestions", action="dismiss",
                                id=first["identifier"])["data"] == {
                "reason": "suggestions_unreadable"}, raw
            assert agent.items() == []
        assert path.read_bytes() == raw
print("PASS (f) an unreadable list is reported and left alone")

# A folder name outside the Windows code page must not mask the suggestions error.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "木🧺"
    with Agent(store) as agent:
        assert RECIPE in texts(agent.suggestions())
    path = store_file(store)
    path.write_bytes(b"torn")
    with Agent(store) as agent:
        error = agent.refuse("skink/suggestions")
        assert error.get("data") == {"reason": "suggestions_unreadable"}, error
    assert path.read_bytes() == b"torn"
print("PASS (f) the unreadable suggestions error survives a non-ASCII path")

# (g) Accepting while the item list can't be read fails with items_unreadable,
# and the suggestion stays listed: it's only taken off after its item is added.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "items-damaged"
    with Agent(store) as agent:
        recipe = next(r for r in agent.suggestions() if r["text"] == RECIPE)
    items_file = store / "items" / "items.json"
    items_file.write_text("torn", encoding="utf-8")
    with Agent(store) as agent:
        error = agent.refuse("skink/suggestions", action="accept", id=recipe["identifier"])
        assert error["code"] == -32603, error
        assert error["data"] == {"reason": "items_unreadable"}, error
        assert agent.refuse("skink/suggestions")["data"] == {"reason": "items_unreadable"}
        assert items_file.read_text(encoding="utf-8") == "torn"
    items_file.unlink()
    with Agent(store) as agent:
        item = agent.call("skink/suggestions", action="accept",
                          id=recipe["identifier"])["item"]
        assert item["text"] == RECIPE, item
        assert RECIPE not in texts(agent.suggestions())
print("PASS (g) an accept that can't add the item keeps the suggestion listed")


def decided(store):
    """The record without its times, each checked to be one."""
    rows = json.loads(store_file(store).read_text(encoding="utf-8")).get("decided", [])
    for row in rows:
        assert STAMP.fullmatch(row["at"]), row
    return [{k: v for k, v in row.items() if k != "at"} for row in rows]


def row(number, **fields):
    return {"identifier": f"0196f4c0-0000-7000-8000-{number:012}", "source": "later",
            "key": f"idea-{number}", "created_at": "2030-01-01T00:00:00Z", **fields}


# (h) Picking and clearing are both on record, in order, after a restart. One
# nobody answered isn't, and no reply ever carries the record.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "record"
    said = []
    with Agent(store) as agent:
        ids = {r["text"]: r["identifier"] for r in agent.suggestions()}
        assert decided(store) == []
        said.append(agent.reply("skink/suggestions", action="dismiss", id=ids[NEWS]))
    with Agent(store) as agent:
        said.append(agent.reply("skink/suggestions", action="accept", id=ids[RECIPE]))
        # Neither a second try nor a bad one is another decision.
        agent.refuse("skink/suggestions", action="accept", id=ids[RECIPE])
        agent.refuse("skink/suggestions", action="dismiss", id=ids[NEWS])
    expected = [{"source": "first_day", "text": NEWS, "outcome": "cleared"},
                {"source": "first_day", "text": RECIPE, "outcome": "picked"}]
    with Agent(store) as agent:
        said += [agent.reply("skink/suggestions"), agent.reply("skink/items")]
        assert texts(said[2]["result"]["suggestions"]) == [BOOK], said
        assert decided(store) == expected, decided(store)
        # What becomes of the task afterwards doesn't change what was picked.
        agent.call("skink/items", action="remove", id=agent.items()[0]["identifier"])
    assert decided(store) == expected, decided(store)
    for reply in said:
        assert not any(word in json.dumps(reply) for word in ("decided", "cleared", "picked")), reply
    assert NEWS not in json.dumps(said), said
print("PASS (h) what was picked and what was cleared are on record after a restart")

# (h2) A pick or a clear that can't be saved isn't on record either.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "record-half"
    with Agent(store) as agent:
        first = agent.suggestions()[0]["identifier"]
        blocked = store / "items" / "suggestions.json.tmp"
        (blocked / "x").mkdir(parents=True)
        agent.refuse("skink/suggestions", action="dismiss", id=first)
        assert decided(store) == []
        agent.call("skink/suggestions", action="accept", id=first)
        assert decided(store) == []
        (blocked / "x").rmdir()
        blocked.rmdir()
        assert RECIPE not in texts(agent.suggestions())
        assert [r["outcome"] for r in decided(store)] == ["picked"]
print("PASS (h2) a decision that wasn't saved isn't on record")

# (h3) An outcome from a later version doesn't hide the suggestions, and stays
# on record when something else is decided.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "later-version"
    with Agent(store) as agent:
        first = agent.suggestions()[0]["identifier"]
    saved = json.loads(store_file(store).read_text(encoding="utf-8"))
    later = {"source": "first_day", "outcome": "ignored", "at": "2030-01-01T00:00:00Z", "why": "new"}
    saved["decided"] = [later]
    store_file(store).write_text(json.dumps(saved), encoding="utf-8")
    with Agent(store) as agent:
        assert len(agent.suggestions()) == 3
        agent.call("skink/suggestions", action="dismiss", id=first)
    kept = json.loads(store_file(store).read_text(encoding="utf-8"))["decided"]
    assert kept[0] == later and [r["outcome"] for r in kept] == ["ignored", "cleared"], kept
print("PASS (h3) a later version's outcome is kept and hides nothing")

# (i) The words are kept only when they're known to hold no password: Skink's
# own, or checked by whoever proposed them. Otherwise only the rest is kept.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "secrets"
    with Agent(store) as agent:
        agent.suggestions()
    path = store_file(store)
    saved = json.loads(path.read_text(encoding="utf-8"))
    secret = "Log in to the pool with otter-lamp-42."
    link = "https://pool.example/in?code=otter-lamp-42"
    saved["suggestions"] = [
        row(1, text=secret), row(2, url=link), row(3, text=secret, checked=False),
        row(4, text="Find a swimming class.", checked=True),
        row(5, url="https://pool.example/hours", checked=True)]
    path.write_text(json.dumps(saved), encoding="utf-8")
    with Agent(store) as agent:
        for number, action in enumerate(("dismiss", "accept", "accept", "dismiss", "accept"), 1):
            agent.call("skink/suggestions", action=action, id=row(number)["identifier"])
    assert decided(store) == [
        {"source": "later", "outcome": "cleared"},
        {"source": "later", "outcome": "picked"},
        {"source": "later", "outcome": "picked"},
        {"source": "later", "text": "Find a swimming class.", "outcome": "cleared"},
        {"source": "later", "url": "https://pool.example/hours", "outcome": "picked"},
    ], decided(store)
    assert "otter-lamp" not in path.read_text(encoding="utf-8")
print("PASS (i) words that may hold a password are never on record")

# (j) Only the newest 200 are kept: older ones say little about now.
with tempfile.TemporaryDirectory() as root:
    store = Path(root) / "many"
    with Agent(store) as agent:
        first = agent.suggestions()[0]["identifier"]
    path = store_file(store)
    saved = json.loads(path.read_text(encoding="utf-8"))
    saved["decided"] = [{"source": "later", "text": f"Idea {n}", "outcome": "cleared",
                         "at": "2030-01-01T00:00:00Z"} for n in range(200)]
    path.write_text(json.dumps(saved), encoding="utf-8")
    with Agent(store) as agent:
        agent.call("skink/suggestions", action="accept", id=first)
    kept = decided(store)
    assert len(kept) == 200 and kept[0]["text"] == "Idea 1", (len(kept), kept[0])
    assert kept[-1] == {"source": "first_day", "text": RECIPE, "outcome": "picked"}, kept[-1]
print("PASS (j) the record keeps the newest 200")
