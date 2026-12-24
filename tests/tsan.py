"""Runs integration/together.py with Clang's thread checker, which reports two
threads that use the same data without a lock. Not part of ctest.

    python3 tests/tsan.py build/cpu

Needs a finished build. It compiles Skink's own files again beside it, in about
a minute, and links the llama.cpp that is already there, which isn't checked."""
import json
import os
import shlex
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

build = Path(sys.argv[1]).resolve()
out, tests = build / "tsan", Path(__file__).resolve().parent
out.mkdir(exist_ok=True)
FLAGS = ["-fsanitize=thread", "-g", "-O1"]


def compile_one(entry):
    words = shlex.split(entry["command"])
    mine = str(out / entry["output"].replace("/", "_"))
    words[words.index("-o") + 1] = mine
    subprocess.run([*words, *FLAGS], cwd=build, check=True)
    return entry["output"], mine


def ninja(*args):
    return subprocess.run(["ninja", "-t", *args], cwd=build, check=True, capture_output=True, text=True).stdout


commands = [e for e in json.loads(ninja("compdb"))
            if e["output"].endswith(".o") and e["output"].startswith(("src/", "tests/CMakeFiles/tasks-agent.dir/"))]
assert commands
with ThreadPoolExecutor(6) as pool:
    objects = dict(pool.map(compile_one, commands))
# As a library: the scripted agent's own provider takes the place of one in it.
core = out / "libskink-core.a"
core.unlink(missing_ok=True)
subprocess.run(["ar", "rcs", core, *(mine for built, mine in objects.items()
                                     if built.startswith("src/CMakeFiles/skink-core.dir/"))], check=True)
agents = []
for target in ("skink-agent", "tests/tasks-agent"):
    steps = ninja("commands", target).splitlines()
    link = steps[-1].split("&&")[1] if "&&" in steps[-1] else steps[-1]
    words = [str(core) if word.endswith("libskink-core.a") else objects.get(word, word)
             for word in shlex.split(link)]
    words[words.index("-o") + 1] = str(out / Path(target).name)
    subprocess.run([*words, *FLAGS], cwd=build, check=True)
    agents.append(str(out / Path(target).name))
for old in out.glob("report.*"):
    old.unlink()
options = f"log_path={out}/report exitcode=0 " + os.environ.get("TSAN_OPTIONS", "")
ended = subprocess.run([sys.executable, str(tests / "integration/together.py"), *agents],
                       env={**os.environ, "TSAN_OPTIONS": options}).returncode
reports = [p.read_text() for p in out.glob("report.*")]
for report in reports:
    print(report)
print(sum(r.count("WARNING: ThreadSanitizer") for r in reports), "reports")
sys.exit(bool(ended or reports))
