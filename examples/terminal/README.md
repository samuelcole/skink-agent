# A terminal client

[`skink.py`](skink.py) is a to-do list and chat in about 170 lines of Python. It uses only the standard library. Read it to see what a client has to do, or start from it: give it a look of your own, put your tasks on a different screen, or add them from a script.

It keeps no tasks or messages itself. The agent does, so you can delete this program, write another, and go on with the same work.

## What you need

- Python 3.9 or later, on macOS or Linux.
- The agent. From the top of the repository, with the tools under [Build](../../README.md#build):

  ```sh
  cmake --preset cpu -DBUILD_TESTING=OFF
  cmake --build build/cpu --target skink-agent
  cmake --install build/cpu --component Agent --prefix stage
  ```

- A model, one of:
  - **On your computer:** a GGUF file that supports tools. Nothing is downloaded for you. It has to fit in free memory.
  - **Online:** the [Codex CLI](https://github.com/openai/codex), signed in with ChatGPT. Your messages go to OpenAI and count toward your usage there.

## Run it

```sh
python3 examples/terminal/skink.py /path/to/model.gguf
python3 examples/terminal/skink.py --codex
```

Add `--last` to go straight to the newest task. The others never appear, which helps when someone can see your screen.

Type a task's number to open it, or `+` for a new one. Ctrl-C stops an answer. Enter goes back to the list, and Ctrl-D there quits.

This is a real run with a local model, Nemotron 3.5 Bolt E4B. The agent was stopped and started again in the middle. The path to the model is shortened.

```
$ python3 examples/terminal/skink.py Nemotron-3.5-Bolt-E4B.gguf
Loading the model. Your messages stay on this computer.

Your tasks
  + New task
> +
What do you want to do? I have three days in Montreal with only a small backpack. It rains on Saturday, I walk a lot, and Sunday is a nice dinner. What five things should I pack?

Skink: 1. Waterproof jacket
2. Comfortable walking shoes
3. Layers of clothing
4. Umbrella
5. Smart-casual outfit for Sunday dinner

Message (Enter to go back): 

Your tasks
  1. I have three days in Montreal with only a small backpack. It rains on Saturday, I walk a lot, and Sunday is a nice dinner. What five things should I pack?
  + New task
> 

$ python3 examples/terminal/skink.py Nemotron-3.5-Bolt-E4B.gguf
Loading the model. Your messages stay on this computer.

Your tasks
  1. I have three days in Montreal with only a small backpack. It rains on Saturday, I walk a lot, and Sunday is a nice dinner. What five things should I pack?
  + New task
> 1

You: I have three days in Montreal with only a small backpack. It rains on Saturday, I walk a lot, and Sunday is a nice dinner. What five things should I pack?
Skink: 1. Waterproof jacket
2. Comfortable walking shoes
3. Layers of clothing
4. Umbrella
5. Smart-casual outfit for Sunday dinner

Message (Enter to go back): I can only take one pair of shoes. Which pair, and why?

Skink: You should pack comfortable walking shoes because you walk a lot during your trip.

Message (Enter to go back): 

Your tasks
  1. I have three days in Montreal with only a small backpack. It rains on Saturday, I walk a lot, and Sunday is a nice dinner. What five things should I pack?
  + New task
> 
```

## How it works

1. Start `skink-agent acp MODEL STORE` and send `initialize`. Each message is one line of JSON-RPC.
2. `skink/items` lists the tasks and adds one. This is Skink's own addition to the protocol.
3. For a new task, `session/new` starts a conversation, and `skink/items` links it to the task.
4. `session/prompt` sends a message. The answer arrives in pieces as `session/update`, then the reply says why it ended.
5. `session/load` sends a whole conversation again, in the same `session/update` messages. That's how a task reopens. It needs the folder the conversation was started in, which `session/list` gives.
6. `session/cancel` stops an answer. The task stays.

The requests apart from `skink/items` are standard [Agent Client Protocol](https://agentclientprotocol.com). The agent adds `_meta.skinkLastAnswerProvider` to `session/load` when it knows what kind of AI last answered.

## Go on with a task from another program

[Skink](https://github.com/samuelcole/skink-gecko), a browser, runs the same agent. A task started there goes on here, and the new messages are there when it opens again:

1. Quit Skink. Only one agent can use a folder at a time, so the example won't start while the browser is open.
2. Back up its folder. The next step uses your real tasks, not a copy. On a Mac:

   ```sh
   cp -R "$HOME/Library/Application Support/Skink/native" "$HOME/skink-tasks-backup"
   ```

3. Start the example on that folder:

   ```sh
   SKINK_STORE="$HOME/Library/Application Support/Skink/native" python3 examples/terminal/skink.py /path/to/model.gguf
   ```

4. Open the task, write, then quit the example before you open Skink.

This was tried on a Mac with a test copy of the browser, the same version of the agent on both sides, and a model on the same computer on both sides. Other pairs of versions haven't been tried. With a local model, a task started with an online one is listed but may not open.

If the task can go on here but a different AI answered last, the example names the one that will answer next before asking you to type. Some tasks won't show this notice: their record may not identify the last AI or may not distinguish an AI answer from a tool confirmation. The example can't use Otari or change which tasks can continue.

## Settings

| Variable | Default | |
| --- | --- | --- |
| `SKINK_STORE` | `~/.skink-terminal` | Where the agent keeps tasks, conversations and `agent.log`. They aren't encrypted |
| `SKINK_AGENT` | `stage/bin/skink-agent` in this repository | The agent to run |

## If it doesn't work

- **"There's no agent at …"** Build and install it as above, or set `SKINK_AGENT`.
- **"Not enough free memory …"** Close something, or use a smaller model.
- **"Another skink-agent is using this store"** Skink or another copy of the example has it open. Quit that one, or set `SKINK_STORE` to another folder.
- **"Skink agent startup failed"** Check that the model's path is right, or that `codex login` worked. `agent.log` may say more.
- **"This task won't open"** or **"No answer: {'reason': 'other_provider'}"** The task was started with another model provider. This example doesn't send a conversation from one to another. Run it the way you did when you started the task.

It has no web access or tools, and doesn't turn on memory. If you give it tools, it refuses each one that asks for permission, until you write that question.
