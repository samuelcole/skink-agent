"""Several tasks use one memory service at once: see unit/memory_service.cpp."""
import subprocess
import sys
import tempfile
from pathlib import Path

from memory_runtime import make_runtime

# Like skink-memory: saves take turns, and a lookup waits for none of them.
SERVICE = '''
import json, os, queue, sys, threading, time
out, writes = threading.Lock(), threading.Lock()
answers, saved, seen = {}, {}, []
def send(**message):
    with out:
        print(json.dumps(dict(jsonrpc="2.0", **message)), flush=True)
def ask(name, text):
    answers[name] = queue.Queue()
    send(id=name, method="sampling/createMessage", params=dict(
        messages=[dict(role="user", content=dict(type="text", text=text))]))
    reply = answers[name].get()
    return reply["result"]["content"]["text"] if "result" in reply else "nobody"
def call(req):
    p = req["params"]
    args = p["arguments"]
    if p["name"] == "memory_seen":
        seen.append(len(args["ids"]))
        if "silent" in args["ids"]:
            return
        result = dict(structuredContent=dict(noted=True))
    elif p["name"] == "recall":
        query = args["query"]
        if query.startswith("wait "):
            time.sleep(float(query.split()[1]))
        if query == "crash":
            os._exit(1)
        result = dict(structuredContent=dict(query=query, pid=os.getpid(), saved=dict(saved), seen=list(seen)),
                      isError=query == "refuse")
    else:
        text = args.get("content") or args["query"]
        with writes:
            judged = ask(f"judge {req['id']}", text)
            if "ask twice" in text:
                time.sleep(0.5)
                judged = ask(f"again {req['id']}", text)
            saved[text] = judged
        result = dict(structuredContent=dict(stored=True))
    send(id=req["id"], result=result)
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if "method" not in req:
        answers[req["id"]].put(req)
    elif req["method"] == "tools/call":
        threading.Thread(target=call, args=(req,), daemon=True).start()
    else:
        names = ["retain", "recall", "delete", "consolidate", "memory_seen"]
        send(id=req["id"], result=dict(tools=[dict(name=n) for n in names]))
'''

with tempfile.TemporaryDirectory(prefix="skink-sharing-") as tmp:
    runtime, storage = Path(tmp) / "runtime", Path(tmp) / "memory"
    make_runtime(runtime, SERVICE)
    subprocess.run([sys.argv[1], runtime, storage], check=True, timeout=90)
