#!/usr/bin/env python3
"""A to-do list and chat in the terminal. skink-agent does the work and keeps it.

    python skink.py /path/to/model.gguf    a model on this computer
    python skink.py --codex                OpenAI, through your signed-in Codex CLI

Add --last to go on with the newest task without showing the others.
"""
import json
import os
import re
import signal
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
AGENT = os.environ.get("SKINK_AGENT", str(ROOT / "stage/bin/skink-agent"))
STORE = os.environ.get("SKINK_STORE", str(Path.home() / ".skink-terminal"))
LOG = Path(STORE, "agent.log")  # What the model's runtime says about itself.


def plain(text):
    """Without control codes, which can drive the terminal. A model or a web page may have written this."""
    return re.sub(r"[\x00-\x08\x0b-\x1f\x7f-\x9f]", "", text)


class Agent:
    """A skink-agent process. Each message is one line of JSON-RPC."""

    def __init__(self, model):
        os.makedirs(STORE, mode=0o700, exist_ok=True)
        self.log = LOG.open("a+", encoding="utf-8", errors="replace")
        self.log_start = self.log.tell()
        # In a session of its own, so Ctrl-C reaches this program and not the agent.
        self.process = subprocess.Popen(
            [AGENT, "acp", model, STORE], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=self.log, text=True, encoding="utf-8", start_new_session=True)
        self.last_id = 0
        self.provider = "codex" if model == "--codex" else "local"
        self.speaker, self.reopening = None, False
        try:
            self.call("initialize", protocolVersion=1)
        except KeyboardInterrupt:
            self.process.kill()  # It would go on loading the model.
            self.process.wait()
            raise

    def send(self, **message):
        try:
            print(json.dumps({"jsonrpc": "2.0", **message}), file=self.process.stdin, flush=True)
        except BrokenPipeError:
            pass  # The agent is gone. call() says so when nothing comes back.

    def call(self, method, **params):
        """Send a request, show what streams in meanwhile, and return the result."""
        self.last_id += 1
        self.send(id=self.last_id, method=method, params=params)
        for line in self.process.stdout:
            message = json.loads(line)
            if message.get("method") == "session/update":
                self.show(message["params"]["update"])
            elif message.get("method") == "session/request_permission":
                print(f"\n[Not allowed: {plain(message['params']['toolCall'].get('title') or 'a tool')}]")
                self.send(id=message["id"], result={"outcome": {"outcome": "cancelled"}})
            elif message.get("id") == self.last_id and "method" not in message:
                if "error" in message:
                    raise RuntimeError(message["error"].get("data", message["error"]))
                return message["result"]
        self.log.seek(self.log_start)
        why = self.log.read().strip().splitlines()
        sys.exit(f"skink-agent stopped: {why[-1] if why else 'no reason given'} (see {LOG})"
                 + ("\nQuit Skink, or the other terminal, then try again." if "using this store" in str(why) else ""))

    def show(self, update):
        names = {"user_message_chunk": "You", "agent_message_chunk": "Skink"}
        name = names.get(update["sessionUpdate"])
        if name == "You" and not self.reopening:
            return  # They've just typed it.
        if name and name != self.speaker:
            print(f"\n{name}: ", end="")
            self.speaker = name
        if name:
            print(plain(update["content"]["text"]), end="", flush=True)

    def ask(self, session, text):
        """Send a message. Ctrl-C stops the answer, not the program."""
        def cancel(*_):
            self.send(method="session/cancel", params={"sessionId": session})

        before = signal.signal(signal.SIGINT, cancel)
        try:
            self.speaker, self.reopening = None, False
            reply = self.call("session/prompt", sessionId=session,
                              prompt=[{"type": "text", "text": text}])
            print("\n[Stopped.]" if reply["stopReason"] == "cancelled" else "")
        except RuntimeError as error:
            print(f"\n[No answer: {error}]")
        finally:
            signal.signal(signal.SIGINT, before)


def open_task(agent, task, leave="go back"):
    session = task.get("sessionId")
    if session:  # The agent sends the whole conversation again.
        agent.speaker, agent.reopening = None, True
        folders = {chat["sessionId"]: chat["cwd"] for chat in agent.call("session/list")["sessions"]}
        # It opens only with the folder it was started in, maybe by another program.
        try:
            loaded = agent.call("session/load", sessionId=session,
                                cwd=folders.get(session, STORE), mcpServers=[])
        except RuntimeError:
            if session in folders:
                raise
            raise RuntimeError("This task won't open. It was probably started with another model") from None
        print()
        previous = loaded.get("_meta", {}).get("skinkLastAnswerProvider")
        # The current provider must own this conversation to answer without
        # sharing it. If the agent doesn't know who answered last, don't guess.
        if (session in folders and previous in ("local", "codex", "online")
                and previous != agent.provider):
            if agent.provider == "codex":
                print("Your next message will be answered by OpenAI through Codex.")
            else:
                print("Your next message will be answered by the model on this computer.")
    else:
        session = agent.call("session/new", cwd=STORE, mcpServers=[])["sessionId"]
        agent.call("skink/items", action="update", id=task["identifier"], sessionId=session)
        agent.ask(session, task.get("text") or task["url"])
    while text := input(f"\nMessage (Enter to {leave}): ").strip():
        agent.ask(session, text)


def main():
    last = sys.argv[2:] == ["--last"]
    if len(sys.argv) != 2 + last or sys.argv[1].startswith("-") and sys.argv[1] != "--codex":
        sys.exit(__doc__)
    if not Path(AGENT).is_file():
        sys.exit(f"There's no agent at {AGENT}. Build it first: see README.md.")
    model = sys.argv[1]
    if model == "--codex":
        print("Online: what you type goes to OpenAI and counts toward your Codex usage.")
    else:
        print("Loading the model. Your messages stay on this computer.")
    agent = None
    try:
        agent = Agent(model)
        while True:
            tasks = agent.call("skink/items")["items"]  # The newest is at the end.
            if last:
                return open_task(agent, tasks[-1], "quit") if tasks else sys.exit("There are no tasks yet.")
            print("\nYour tasks")
            for number, task in enumerate(tasks, 1):
                print(f"  {number}. {plain(task.get('text') or task['url'])}")
            print("  + New task")
            choice = input("> ").strip()
            try:
                if choice == "+":
                    if text := input("What do you want to do? ").strip():
                        open_task(agent, agent.call("skink/items", action="add", text=text)["item"])
                elif choice.isdecimal() and 0 < int(choice) <= len(tasks):
                    open_task(agent, tasks[int(choice) - 1])
            except RuntimeError as error:
                print(f"[That didn't work: {error}]")
    except (EOFError, KeyboardInterrupt):
        print()  # Ctrl-D or Ctrl-C at a prompt. The tasks are the agent's, and stay.
    except (RuntimeError, OSError) as error:
        sys.exit(f"Can't go on: {error}")
    finally:
        if agent:
            agent.process.communicate()  # Closes its input, which ends it.


if __name__ == "__main__":
    main()
