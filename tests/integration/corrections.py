"""A memory the person corrects in their list, and the tasks that had it before."""
import json
import os
from contextlib import contextmanager
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from memory_runtime import make_runtime

CONTROL = "_skink/memory"
NOTE = "What's true now about the person"

# A memory service with the person's list. It recalls only what shares a word
# with the question.
SERVICE = '''
import json, sys, time
from pathlib import Path
store = Path(sys.argv[sys.argv.index("--storage") + 1]) / "facts"
log = lambda what: store.with_name("log").open("a").write(what + "\\n")
log("start")
facts = json.loads(store.read_text()) if store.exists() else []
words = lambda text: {w for w in "".join(c if c.isalnum() else " " for c in text.lower()).split() if len(w) > 3} - {"show", "call", "what", "user"}
shown = lambda f: not f.get("gone") and not f.get("forgotten")
view = lambda f: {k: f[k] for k in ("id", "content", "provenance", "checked", "edited", "forgotten") if k in f}
def add(content, provenance):
    facts.append({"id": f"m{len(facts)}", "content": content, "provenance": provenance,
                  **({} if "unchecked" in content else {"checked": True})})
    return facts[-1]
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if req["method"] == "initialize":
        result = {}
    elif req["method"] == "tools/list":
        result = {"tools": [{"name": n} for n in ["retain", "recall", "delete", "consolidate", "memory_list", "memory_edit", "memory_forget", "memory_restore"]]}
        for tool in result["tools"]:
            if tool["name"] in ("recall", "memory_list"):
                field = "with_ids" if tool["name"] == "recall" else "current_of"
                tool["inputSchema"] = {"properties": {} if store.with_name("older").exists() else {field: {}}}
    else:
        name, args, meta = req["params"]["name"], req["params"]["arguments"], req["params"].get("_meta", {})
        fact = next((f for f in facts if f["id"] == args.get("id")), None)
        if name == "retain":
            # In the same words, it's the same memory, said again.
            if (same := next((f for f in facts if not f.get("gone") and f["content"] == args["content"]), None)):
                same.pop("forgotten", None)
                same["provenance"] = meta["skink/provenance"]
            else:
                # As the real one does when its AI says what this is news about.
                old = [f["id"] for f in facts if "diet" in args["content"] and "vegan" in f["content"]]
                fresh = add(args["content"], meta["skink/provenance"])
                fresh["news"] = old
                if args["content"] == "I live in Lisbon.":
                    for prior in facts:
                        if prior["content"] == "I live in London.":
                            prior.update(gone=True, successor=fresh["id"])
            answer = {"stored": True, "kept": "?" not in args["content"]}
        elif name == "recall":
            found = [f for f in facts if shown(f) and (words(f["content"]) & words(args["query"]) or f["content"] == args["query"])
                     and (f.get("checked") or f.get("edited") or not args.get("checked_only"))][-5:]
            found.sort(key=lambda f: f["content"] != args["query"])
            # Forgotten between the list and this.
            if (race := store.with_name("race")).exists() and found and found[0].get("edited") and found[0]["content"] == args["query"]:
                race.unlink()
                found[0]["forgotten"] = True
            placed = []
            for f in found:
                newer = [n for n in facts if f["id"] in n.get("news", []) and not n.get("gone") and n["provenance"]["at"] > f["provenance"]["at"]]
                score = 1.0 if f["content"] == args["query"] else 0.5
                placed += [dict(view(g), score=score) for g in newer[-1:] + [f] if all(g["id"] != one["id"] for one in placed)]
            if (outranked := store.with_name("outranked")).exists():
                placed.insert(0, dict(json.loads(outranked.read_text()), id="", score=1.5))
            answer = {"memories": [{k: v for k, v in f.items() if k != "id" or args.get("with_ids")} for f in placed]}
        elif name == "memory_list":
            log("list")
            if (slow := store.with_name("slow")).exists():
                slow.unlink()
                time.sleep(7)
            if (each := store.with_name("each")).exists():
                time.sleep(float(each.read_text()))
            newest = sorted(facts, key=lambda f: ((f["provenance"] or {"at": ""})["at"], facts.index(f)), reverse=True)
            start = next((i + 1 for i, f in enumerate(newest) if f["id"] == args["after"]), len(newest)) if "after" in args else 0
            rest = [view(f) for f in newest[start:] if shown(f)]
            if "current_of" in args:
                current = args["current_of"]
                while (after := next((f.get("successor") for f in facts if f["id"] == current), None)):
                    current = after
                rest = [f for f in rest if f["id"] == current]
            answer = {"memories": rest[:args["limit"]], "total": len(rest), "more": len(rest) > args["limit"]}
        elif name == "memory_edit":
            answer = {"memory": None}
            if fact and shown(fact):
                fact["gone"] = True
                replacement = add(args["content"], meta["skink/provenance"])
                fact["successor"] = replacement["id"]
                replacement.pop("checked", None)
                # An older service did not identify direct edits.
                if "unchecked" not in args["content"]:
                    replacement["edited"] = True
                answer = {"memory": view(replacement)}
        elif name == "memory_forget":
            fact["forgotten"] = True
            answer = {"forgotten": True}
        else:
            del fact["forgotten"]
            answer = {"memory": view(fact)}
        store.write_text(json.dumps(facts))
        if name == "memory_edit" and (die := store.with_name("die")).exists():
            die.unlink()
            sys.exit(1)
        result = {"structuredContent": answer}
    print(json.dumps(dict(jsonrpc="2.0", id=req["id"], result=result)), flush=True)
'''


@contextmanager
def start(root, runtime, provider="local"):
    env = dict(os.environ, SKINK_MEMORY_RUNTIME=str(runtime), SKINK_ONLINE_MEMORY="1")
    with subprocess.Popen([sys.argv[1], "gecko", provider, str(root)], encoding="utf-8", env=env, stdin=-1, stdout=-1) as proc:
        try:
            assert proc.stdout.readline().startswith("skink-agent ")

            def rpc(method, lost=False, **params):
                print(json.dumps(dict(jsonrpc="2.0", id=1, method=method, params=params)), file=proc.stdin, flush=True)
                said, given = "", []
                for line in proc.stdout:
                    msg = json.loads(line)
                    if msg.get("id") == 1:
                        assert ("error" if lost else "result") in msg, msg
                        return msg.get("result"), said, given
                    if msg.get("method") == "_skink/recalled":
                        assert all("id" not in r for r in msg["params"].get("receipts", []))
                        given += msg["params"]["contents"]
                        print(json.dumps(dict(jsonrpc="2.0", id=msg["id"], result=dict(outcome=dict(
                            outcome="selected", optionId="deny" if refused else "allow")))), file=proc.stdin, flush=True)
                    update = msg.get("params", {}).get("update", {})
                    if update.get("sessionUpdate") == "agent_message_chunk":
                        answered.append(time.monotonic())
                        said += update["content"]["text"]
                raise AssertionError("agent disconnected")

            rpc("initialize", protocolVersion=1)
            rpc(CONTROL, action="enable")
            rpc(CONTROL, action="connect")
            yield rpc
        finally:
            proc.stdin.close()
            proc.wait(timeout=15)


def new(rpc):
    return rpc("session/new", cwd="/", mcpServers=[])[0]["sessionId"]


def ask(rpc, sid, text, show=True):
    """What the AI was sent with a message: with SHOW, its answer is that. With
    CALL [], its answer is only OK."""
    _, said, given = rpc("session/prompt", sessionId=sid, _meta=dict(skinkTyped=True),
                         prompt=[dict(type="text", text=text + (" SHOW" if show else " CALL []"))])
    return said, given


def call(rpc, name, at=None, lost=False, **arguments):
    meta = {"skink/provenance": dict(source="user_turn", chat_id="settings", at=at or f"2030-01-01T00:00:{next(clock):02}Z", site=None, fragment=None)}
    return rpc(CONTROL, lost=lost, action="call", name=name, arguments=arguments, _meta=meta)[0]


def note(said):
    """The lines under the note, or none."""
    if NOTE not in said:
        return []
    lines = said[said.index(NOTE):].split("\n\n")[0].splitlines()[1:]
    return [json.loads(line) for line in lines]


clock = iter(range(60))
answered = []  # when each piece of an answer came
refused = []  # not empty: the window doesn't take what was recalled
with tempfile.TemporaryDirectory(prefix="skink corrections ") as tmp:
    root, runtime = Path(tmp) / "store", Path(tmp) / "runtime"
    make_runtime(runtime, SERVICE)
    log = lambda what: (root / "memory/log").read_text().split().count(what)
    facts = lambda: json.loads((root / "memory/facts").read_text())
    find = lambda words: next(f["id"] for f in reversed(facts()) if words in f["content"] and not f.get("gone"))
    diet = "What may I eat?"  # shares no word with the diet

    # An answer that used a memory gets an additive correction. A later
    # mention of the same word without that memory does not count.
    with start(root, runtime) as rpc:
        origin, reader, unrelated = new(rpc), new(rpc), new(rpc)
        ask(rpc, origin, "I enjoy walking.", show=False)
        ask(rpc, unrelated, "Who enjoys walking?")
        ask(rpc, unrelated, "Is Paris in France?")
        ask(rpc, origin, "I live in Paris.", show=False)
        place = find("I live in Paris.")
        said, _ = ask(rpc, reader, "Where in Paris?")
        assert '"id":' not in said
        call(rpc, "memory_edit", id=place, content="I do not live in Paris.")
        negative = note(ask(rpc, reader, diet)[0])
        call(rpc, "memory_edit", id=find("not live"), content="I live in London.")
        leaked = note(ask(rpc, unrelated, diet)[0])
        used = json.loads((root / "chats.json").read_text())[reader]["turns"][0].get("memoryIds")
        # Both the geography question and the residence match Paris.
        assert negative == ["I do not live in Paris."] and not leaked, (negative, leaked)
        assert set(used) == {find("Is Paris in France?"), place}, used
        call(rpc, "retain", content="I live in Lisbon.", at="2035-01-01T00:00:00Z")
        assert note(ask(rpc, origin, diet)[0]) == ["I live in Lisbon."]
        call(rpc, "memory_forget", id=find("I live in Lisbon."))
        assert not note(ask(rpc, origin, diet)[0])
        # Only the turn that was given a memory has its id: not a later one, and
        # not one whose memories were held back.
        turns = lambda sid: json.loads((root / "chats.json").read_text())[sid]["turns"]
        assert len(turns(reader)) == 2 and not turns(reader)[1].get("memoryIds"), turns(reader)
        ask(rpc, origin, "I own a sailboat.", show=False)
        held = new(rpc)
        refused.append(True)
        said, _ = ask(rpc, held, "Which sailboat?")
        refused.clear()
        assert "I own a sailboat." not in said and not turns(held)[0].get("memoryIds"), turns(held)

        # Forgotten after the list was read: recall says so, and that counts.
        call(rpc, "memory_edit", id=find("I own a sailboat"), content="I own a rowboat.")
        assert note(ask(rpc, origin, diet)[0]) == ["I own a rowboat."]
        (root / "memory/race").touch()
        said, guarded = ask(rpc, origin, diet)
        assert not (root / "memory/race").exists() and not note(said) and "rowboat" not in str(guarded), said
        # Also when a page said the same: those aren't the person's words.
        call(rpc, "memory_restore", id=find("rowboat"))
        assert note(ask(rpc, origin, diet)[0]) == ["I own a rowboat."]
        (root / "memory/outranked").write_text(json.dumps(dict(content="I own a rowboat.", provenance=dict(
            source="observed", chat_id="native-9", at="2020-01-01T00:00:00Z", site="https://a.test", fragment=None))))
        assert note(ask(rpc, origin, diet)[0]) == ["I own a rowboat."]
        (root / "memory/race").touch()
        said, _ = ask(rpc, origin, diet)
        assert not (root / "memory/race").exists() and not note(said), said
        (root / "memory/outranked").unlink()
    root = Path(tmp) / "two-edits"
    with start(root, runtime) as rpc:
        owner, reader = new(rpc), new(rpc)
        ask(rpc, owner, "My sister Ana lives in Porto.", show=False)
        assert "Ana lives in Porto" in ask(rpc, reader, "Which sister?")[0]
    # SHOW echoes everything. Give the saved answer just the part it used.
    path = root / "chats.json"
    chats = json.loads(path.read_text())
    chats[reader]["turns"][0]["assistant"] = "Your sister lives in Porto."
    path.write_text(json.dumps(chats))
    with start(root, runtime) as rpc:
        rpc("session/load", sessionId=reader, cwd="/", mcpServers=[])
        call(rpc, "memory_edit", id=find("Ana lives"), content="My sister Anna lives in Porto.")
        assert not note(ask(rpc, reader, diet)[0])
        call(rpc, "memory_edit", id=find("Anna lives"), content="My sister Anna lives in Madrid.")
        assert note(ask(rpc, reader, diet)[0]) == ["My sister Anna lives in Madrid."]
    root = Path(tmp) / "replaced"
    # The answer to an edit is lost, and before its task is opened again, another
    # one replaces the new words.
    with start(root, runtime) as rpc:
        owner = new(rpc)
        ask(rpc, owner, "I live in Paris.", show=False)
        (root / "memory/die").touch()
        call(rpc, "memory_edit", id=find("Paris"), content="I live in London.", lost=True)
    with start(root, runtime) as rpc:
        call(rpc, "retain", content="I live in Lisbon.", at="2035-01-01T00:00:00Z")
        rpc("session/load", sessionId=owner, cwd="/", mcpServers=[])
        assert note(ask(rpc, owner, diet)[0]) == ["I live in Lisbon."]
    # The answer is lost long ago, and the new words were forgotten before the
    # task was opened again. Taken back, they still belong to it, also with a
    # service that can't say what replaced a memory.
    for older in (False, True):
        root = Path(tmp) / f"returned {older}"
        with start(root, runtime) as rpc:
            owner = new(rpc)
            ask(rpc, owner, "I live in Paris.", show=False)
            (root / "memory/die").touch()
            call(rpc, "memory_edit", id=find("Paris"), content="I live in London.", at="2026-01-01T00:00:00Z", lost=True)
        if older:
            (root / "memory/older").touch()
        with start(root, runtime) as rpc:
            london = find("London")
            call(rpc, "memory_forget", id=london)
            rpc("session/load", sessionId=owner, cwd="/", mcpServers=[])
            for _ in range(3):
                assert not note(ask(rpc, owner, diet)[0])
            call(rpc, "memory_restore", id=london)
            assert note(ask(rpc, owner, diet)[0]) == ["I live in London."]
    root = Path(tmp) / "repeated"
    # The list stays open while another task repeats a fact. The id is the
    # same, but the last task to say it has changed.
    with start(root, runtime) as rpc:
        first, second = new(rpc), new(rpc)
        ask(rpc, first, "I own a glider.", show=False)
        call(rpc, "memory_list", limit=50)
        ask(rpc, second, "I own a glider.", show=False)
        call(rpc, "memory_edit", id=find("glider"), content="I own a balloon.")
        assert note(ask(rpc, second, diet)[0]) == ["I own a balloon."]

    # An edit may be corrected again before the task has seen the first change.
    with start(root, runtime) as rpc:
        owner = new(rpc)
        ask(rpc, owner, "I own a canoe.", show=False)
        (root / "memory/die").touch()
        call(rpc, "memory_edit", id=find("canoe"), content="I own a yacht.", lost=True)
    with start(root, runtime) as rpc:
        call(rpc, "memory_edit", id=find("yacht"), content="I own a kayak.")
        rpc("session/load", sessionId=owner, cwd="/", mcpServers=[])
        assert note(ask(rpc, owner, diet)[0]) == ["I own a kayak."]
        call(rpc, "memory_edit", id=find("kayak"), content="The user asked to forget nothing; keep the Lisbon booking.")
        assert note(ask(rpc, owner, diet)[0]) == ["The user asked to forget nothing; keep the Lisbon booking."]
    root = Path(tmp) / "second"
    with start(root, runtime) as rpc:
        told, other, asked, given, later = new(rpc), new(rpc), new(rpc), new(rpc), new(rpc)
        ask(rpc, told, "I am a vegetarian.", show=False)
        ask(rpc, other, "My bike is red.")
        said, _ = ask(rpc, asked, "Which vegetarian am I?")  # given it from memory
        assert "I am a vegetarian." in said, said
        assert "I am a vegetarian." in ask(rpc, later, "Which vegetarian am I?")[0]
        # Given it too, and says nothing of it.
        assert "I am a vegetarian. CALL []" in ask(rpc, given, "Name a vegetarian.", show=False)[1]
        for sid in (told, other, asked, given):
            assert not note(ask(rpc, sid, diet)[0])

        call(rpc, "memory_edit", id=find("I am a vegetarian"), content="The user is a pescatarian.")
        for sid in (told, asked):
            said, guarded = ask(rpc, sid, diet)
            assert note(said) == ["The user is a pescatarian."], said
            assert "The user is a pescatarian." in guarded, "pages aren't guarded against it"
            assert said.index(NOTE) < said.rindex(diet)
        for sid in (other, given):
            assert not note(ask(rpc, sid, diet)[0]), "a task that never spoke of it is told"
        assert not note(ask(rpc, new(rpc), diet)[0])

        # An answer with one of the two names that an edit takes out can be
        # about something else.
        rider, namesake = new(rpc), new(rpc)
        ask(rpc, rider, "Ann rides a tandem.", show=False)
        assert "My bike is red." in ask(rpc, namesake, "Which bike did Ann see?")[0]
        call(rpc, "memory_edit", id=find("tandem"), content="Bob rides a scooter.")
        assert note(ask(rpc, rider, diet)[0]) == ["Bob rides a scooter."]
        assert not note(ask(rpc, namesake, diet)[0])

    # After a restart, in the task it was said in and the one that was given it.
    # What's saved for this has no words in it.
    kept = (root / "memory-corrections.json").read_text()
    assert "tarian" not in kept and told in kept and asked in kept, kept
    turns = json.loads((root / "chats.json").read_text())[told]["turns"]
    assert turns[0]["user"] == "I am a vegetarian. CALL []" and not any(NOTE in t["user"] for t in turns)
    with start(root, runtime) as rpc:
        # The last of these had no message between the edit and the restart.
        for sid in (told, asked, later):
            rpc("session/load", sessionId=sid, cwd="/", mcpServers=[])
            assert note(ask(rpc, sid, diet)[0]) == ["The user is a pescatarian."]

        # Only the last correction counts, and none once it's forgotten.
        call(rpc, "memory_edit", id=find("pescatarian"), content="The user is a vegan.")
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]
        vegan = find("vegan")
        call(rpc, "memory_forget", id=vegan)
        assert not note(ask(rpc, told, diet)[0])
        lists = log("list")
        assert not note(ask(rpc, told, diet)[0])
        assert log("list") == lists, "it still looks for a forgotten one"
        call(rpc, "memory_restore", id=vegan)
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]

        # A slow memory service costs one message its note, and isn't ended.
        starts = log("start")
        (root / "memory/slow").touch()
        began = time.monotonic()
        assert not note(ask(rpc, told, diet)[0])
        # Saving the message, after that, waits its turn at the same service.
        assert answered[-1] - began < 5, "the answer waited"
        time.sleep(6)
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]
        assert log("start") == starts, "the memory service was ended"

        # Under 450 newer memories, in a service that takes a second a page. A
        # message that runs out of time leaves the rest to the next one.
        crowd = [dict(id=f"n{i}", content=f"Boat {i}", checked=True, provenance=dict(
            source="user_turn", chat_id="native-9", site=None, fragment=None,
            at=f"2031-01-01T{i // 60:02}:{i % 60:02}:00Z")) for i in range(450)]
        crowd[7]["provenance"] = None  # as an import can have
        crowded = facts() + crowd
    (root / "memory/facts").write_text(json.dumps(crowded))
    (root / "memory/each").write_text("1")
    with start(root, runtime) as rpc:
        rpc("session/load", sessionId=told, cwd="/", mcpServers=[])
        notes = []
        for _ in range(4):
            began = time.monotonic()
            notes.append(note(ask(rpc, told, diet)[0]))
            assert answered[-1] - began < 5, "the answer waited"
        assert notes[0] == [] and notes[-1] == ["The user is a vegan."], notes
        (root / "memory/each").unlink()
        lists = log("list")
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]
        assert log("list") == lists + 1, "it looks from the top again"
        # Dated anew, it's above its place now. One message goes without.
        call(rpc, "retain", content="The user is a vegan.", at="2032-01-01T00:00:00Z")
        notes = [note(ask(rpc, told, diet)[0]) for _ in range(3)]
        assert notes[1:] == [["The user is a vegan."]] * 2, notes
        # So it is when its place is unknown here, as in a restored store.
        saved = root / "memory-corrections.json"
        places = json.loads(saved.read_text())
        for item in places["items"]:
            item["below"] = "elsewhere"
        saved.write_text(json.dumps(places))
        notes = [note(ask(rpc, told, diet)[0]) for _ in range(3)]
        assert notes[1:] == [["The user is a vegan."]] * 2, notes

        # Something newer that they said counts, in this task or another. A
        # request to forget it leaves nothing to tell.
        call(rpc, "retain", content="The user has a fruit diet.", at="2033-01-01T00:00:00Z")
        assert note(ask(rpc, told, diet)[0]) == ["The user has a fruit diet."]
        call(rpc, "memory_forget", id=find("fruit diet"))
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]
        call(rpc, "retain", content="The user asked to forget their diet.", at="2034-01-01T00:00:00Z")
        assert not note(ask(rpc, told, diet)[0])
        call(rpc, "memory_forget", id=find("asked to forget"))
        # Something newer that only resembles it is never told as the fact.
        stranger = dict(content="The boat is vegan.", checked=True, provenance=dict(
            source="user_turn", chat_id="native-9", at="2034-02-01T00:00:00Z", site=None, fragment=None))
        for other in (stranger, dict(stranger, provenance=None)):
            (root / "memory/outranked").write_text(json.dumps(other))
            assert not note(ask(rpc, told, diet)[0])
        # Something older isn't news, such as a message that was saved late.
        late = dict(stranger, provenance=dict(stranger["provenance"], at="2020-01-01T00:00:00Z"))
        (root / "memory/outranked").write_text(json.dumps(late))
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]
        (root / "memory/outranked").unlink()
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]
        # Forgotten, and typed again in the same words: it's back.
        call(rpc, "memory_forget", id=vegan)
        assert not note(ask(rpc, told, diet)[0])
        call(rpc, "retain", content="The user is a vegan.", at="2035-01-01T00:00:00Z")
        assert note(ask(rpc, told, diet)[0]) == ["The user is a vegan."]

        # An edit can be saved though its answer never comes.
        aged = new(rpc)
        ask(rpc, aged, "I am 41.", show=False)
        (root / "memory/die").touch()
        call(rpc, "memory_edit", id=find("I am 41"), content="The user is 42.", lost=True)
        for _ in range(3):  # the service starts again
            if notes := note(ask(rpc, aged, "How many candles?")[0]):
                break
            time.sleep(1)
        assert notes == ["The user is 42."], notes

        # What nobody looked for passwords in is for the AI on this computer.
        call(rpc, "memory_edit", id=vegan, content="The user is unchecked.")
        assert note(ask(rpc, told, diet)[0]) == ["The user is unchecked."]

    # An online AI gets direct edits, but not unmarked words from an older service.
    online = "gateway-" + "a" * 64
    with start(root, runtime, online) as rpc:
        sid = new(rpc)
        ask(rpc, sid, "I play the tuba.")
        call(rpc, "memory_edit", id=find("tuba"), content="The user plays the flute.")
        assert note(ask(rpc, sid, diet)[0]) == ["The user plays the flute."]
        call(rpc, "memory_edit", id=find("flute"), content="The user has an unchecked flute.")
        said, _ = ask(rpc, sid, diet)
        assert not note(said) and "unchecked" not in said, said

    # Back in the list since, though Skink quit before it could look.
    saved = root / "memory-corrections.json"
    items = json.loads(saved.read_text())
    for item in items["items"]:
        item["gone"] = True
    saved.write_text(json.dumps(items))
    with start(root, runtime) as rpc:
        rpc("session/load", sessionId=told, cwd="/", mcpServers=[])
        assert note(ask(rpc, told, diet)[0]) == ["The user is unchecked."]

    # A deleted task leaves nothing behind.
    with start(root, runtime) as rpc:
        rpc("session/delete", sessionId=told)
        assert told not in (root / "memory-corrections.json").read_text()
        # Nor does one removed with its item in the list.
        assert asked in (root / "memory-corrections.json").read_text()
        item = rpc("skink/items", action="add", text="What I may eat")[0]["item"]["identifier"]
        rpc("skink/items", action="update", id=item, sessionId=asked)
        rpc("skink/items", action="remove", id=item)
        assert asked not in (root / "memory-corrections.json").read_text()
        # Nor later, when what was said in it is corrected.
        gone = new(rpc)
        ask(rpc, gone, "I own a trampoline.", show=False)
        rpc("session/delete", sessionId=gone)
        call(rpc, "memory_edit", id=find("trampoline"), content="I own a slide.")
        assert gone not in (root / "memory-corrections.json").read_text()
print("ok")
