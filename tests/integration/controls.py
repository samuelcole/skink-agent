"""Exercise offline control persistence using a local model and a private store."""
import json
import subprocess
import sys
import tempfile
import signal

if hasattr(signal, "alarm"):
    signal.alarm(90)
binary, model = sys.argv[1:]
assert not model.startswith("--")


def request(method, params, reject=False):
    print(json.dumps(dict(id=1, jsonrpc="2.0", method=method, params=params)),
          file=proc.stdin, flush=True)
    messages = []
    for line in proc.stdout:
        reply = json.loads(line)
        if reply.get("id") == 1:
            assert ("error" in reply) == reject, reply
            return reply.get("result"), messages
        if reply["method"] != "session/update":
            # A turn also sends _skink/task notifications now; only
            # session/update carries chat text.
            continue
        messages.append(reply["params"]["update"]["content"]["text"])
    raise RuntimeError("disconnected")


first = dict(id="88888888-1234-1234-1234-123456789abc", words="closer", action="zoom_in")
with tempfile.TemporaryDirectory() as root:
    for restart in (False, True):
        with subprocess.Popen([binary, "acp", model, root], stdin=-1, stdout=-1, encoding="utf-8") as proc:
            try:
                request("initialize", {"protocolVersion": 1})
                base = dict(cwd=root, mcpServers=[])
                if not restart:
                    sid = request("session/new", base)[0]["sessionId"]
                    p = dict(sessionId=sid, prompt=[dict(type="text", text="closer")])
                    result, chunks = request("session/prompt", dict(p, _meta=dict(skinkControl="zoom_in", skinkControlId=first["id"])))
                    assert chunks == ["Shortcut · zoom in"], chunks
                    assert result["stopReason"] == "end_turn"
                    request("session/prompt", dict(p, _meta=dict(skinkControl="unknown")), True)
                else:
                    action = dict(words="further", action="zoom_out", id="12345678-1234-1234-1234-123456789abc")
                    load = dict(base, sessionId=sid, _meta=dict(skinkOffline=[first, action]))
                    for _ in range(2):
                        _, replay = request("session/load", load)
                        # A shortcut or offline receipt is never echoed live
                        # (only its answer is), and replay now matches that
                        # exactly: no "closer"/"further" user chunk either.
                        assert replay == ["Shortcut · zoom in", "Shortcut · zoom out"], replay
                    # With no pages server, even a plausible model reply
                    # must never become a receipt for another control.
                    result, chunks = request("session/prompt", dict(
                        sessionId=sid, prompt=[dict(type="text", text="Zoom in.")],
                        _meta=dict(skinkQuick="zoom_in")))
                    assert result["stopReason"] == "end_turn"
                    # Unlike the shortcut-receipt turns above, this is a real
                    # run() turn, so it also streams its own question live.
                    assert chunks == ["Zoom in.", "I couldn't apply that browser control."], chunks
                    action["action"] = "delete"
                    request("session/load", load, True)
            finally:
                proc.stdin.close()
        assert proc.returncode == 0
print("Local controls recorded, reloaded once and invalid actions refused")
