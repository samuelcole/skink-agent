# What Skink sends the AI

Each `.txt` file here is one situation: everything the AI was sent while Skink handled one made-up message. `tests/integration/instructions.py` runs the situations and fails when what Skink sends differs from these copies.

They show what Skink sends, not whether it helps. Only a run with a real model shows that.

## When the test fails

If you meant to change what the AI is told, build, write the copies again and read the difference before you commit it:

```sh
python3 tests/integration/instructions.py build/cpu/tests/lookup-agent --record
git diff tests/fixtures/instructions
```

If you didn't, the difference the test prints shows what changed.

## Reading a copy

The first line says what the situation is. Then comes each request, in the order the AI received it.

- `--- system ---`, `--- user ---`, `--- assistant ---` and `--- tool ---` start a message. Skink's notes to the AI are inside the user's message and the tools' results, as they are sent.
- A line that begins with a space goes on from the line before. The copy starts a new line after each sentence, so that a changed sentence is one changed line.
- `↵` marks a line break that is in what was sent.
- `(messages 1 to 4: as in request 2)` stands for messages that are the same as in an earlier request. `--- tools: as in request 2 ---` does the same for the tools.
- `--- tools ---` lists each tool the AI was offered: its name and inputs on one line, and its description below.
- `--- the AI's calls so far ---` lists the tools the AI on this computer had called. For an online AI each call is under the message that made it.
- `--- also sent ---` is the rest of a request to an online AI.

## What is replaced

Only what differs from one day to the next. Nothing else in a request does: the stand-ins' address and the run's folder are not in one.

| In the copy | Stands for |
| --- | --- |
| `<today>` | today's date, as in "Saturday, January 2, 2027" |
| `<tomorrow>` | tomorrow's date, in the same form |
| `completed <date>` | the day a task was completed, when that is today |

## What is made up

The window, the search service, the memory service and the online AI are stand-ins on this computer. The window's tools have the real window's names and short made-up descriptions. Tool descriptions that Skink writes itself, such as the search tool's, are the real ones. What each AI answers is scripted.
