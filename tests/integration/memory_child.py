"""Persistent stdio fixture for the local-only memory test."""
import json
import os
from pathlib import Path
import sys

assert "CANARY" not in os.environ and os.environ["HF_HUB_OFFLINE"] == "1"
runtime = next(p for p in Path(__file__).resolve().parents if p.name == "python").parent
assert Path(os.environ["SENTENCE_TRANSFORMERS_HOME"]).resolve() == runtime / "hf-cache/hub"
records = Path(sys.argv[sys.argv.index("--storage") + 1]) / "records"
facts = json.loads(records.read_text()) if records.exists() else []
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req:
        continue
    if req["method"] == "initialize":
        assert "sampling" in req["params"]["capabilities"]
        result = {}
    elif req["method"] == "tools/list":
        result = {"tools": [{"name": n} for n in ["retain", "recall", "delete", "consolidate", "memory_list"]]}
    else:
        p = req["params"]
        if p["name"] == "retain":
            if p["arguments"]["content"].startswith("待"):
                import time
                records.with_name("pending").write_text(p["arguments"]["content"])
                time.sleep(60)
            facts.append(dict(content=p["arguments"]["content"], provenance=p["_meta"]["skink/provenance"]))
            records.write_text(json.dumps(facts))
        if p["name"] == "recall":
            with records.with_name("queries").open("a") as queries:
                queries.write(json.dumps(p["arguments"]["query"]) + "\n")
        if p["name"] == "delete":
            facts = [f for f in facts if p["arguments"]["query"] not in f["content"]]
            records.write_text(json.dumps(facts))
        # "quiet": nothing resembles the question enough to be recalled.
        given = [] if p["name"] == "recall" and records.with_name("quiet").exists() else facts
        if p["name"] == "memory_list":
            given = facts[::-1][:p["arguments"]["limit"]]
        result = {"structuredContent": {"memories": given, "found": p["name"] == "site_tool_get"}}
    print(json.dumps(dict(jsonrpc="2.0", id=req["id"], result=result)), flush=True)
