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
- `(calls NAME with INPUTS {…})` under an assistant's message is a tool call it made. The braces hold the rest of the call as it was sent, such as its ID, with `"function": {}` where its name and inputs were. A tool's result names the call it answers in the braces of its `--- tool {…} ---` line, so a call and its result can be paired.
- `--- tools ---` lists each tool the AI was offered: its name and inputs on one line, with anything else sent about it in braces, and its description below.
- `--- also sent ---` is the rest of the request.

A request to the online AI is the body its service received, with nothing left out. A request to the AI on this computer is what the agent hands that AI, written down by the scripted stand-in (`tests/fixtures/lookup.cpp`). It is not the text the real model's chat template then makes of it.

## What is replaced

Three things differ from one day to the next. Each is replaced only where it is the right day by the test's own clock, so a wrong date stays in the text and fails the test. Dates anywhere else are left as they are.

| In the copy | Stands for |
| --- | --- |
| `Today is <today>` | "Today is" and today's date here, as in "Saturday, January 2, 2027" |
| `Tomorrow is <tomorrow>` | "Tomorrow is" and tomorrow's date, in the same form |
| `", completed <date>` | after a task's name, the day it was completed, which is today in UTC |

The stand-ins' address and the run's folder are not in any request.

## What is made up

The window, the search service, the memory service and the online AI are stand-ins on this computer. The window's tools have the real window's names and short made-up descriptions. Tool descriptions that Skink writes itself, such as the search tool's, are the real ones. What each AI answers is scripted.
