# Development and testing

## Source layout

The executable starts one session backed by the internal `skink-core` library. Under `src/`, `acp/` handles requests and replies, `agent/` manages live chats and turns, `tools/` handles page access and permissions, and `storage/` persists completed transcripts. The local, gateway and Codex adapters live in `providers/`. OS-specific file operations live in `platform/`. Dependency pins and installation rules live in `cmake/`.

## Verification

`python3 tests/tsan.py build/cpu` runs `tests/integration/together.py`, the test of several tasks at once, with Clang's thread checker. It needs a finished build and Ninja. CTest runs the same test without the checker.

CTest runs core unit checks, simulated Codex and gateway tests, and a staged startup check with an empty PATH. The native Codex fixture stays in the build tree. Keep it off your regular PATH. Use `ctest --preset cpu -R gateway` to exercise one adapter.

For the full suite, set `MODEL` to the absolute path of a tool-capable GGUF and run `cmake --preset cpu -DSKINK_TEST_MODEL="$MODEL"`, `cmake --build --preset cpu` and `ctest --preset cpu`. Without a model, CTest lists the tests it couldn't run under “The following tests did not run”. A partial run can still report “100% tests passed” and exit successfully.

`tests/integration/archive.py` checks that the agent finds and reads a completed task, that a page can't make it, that nothing it read reaches a page, and that an online AI asks before it sees tasks done with another.

### Real memory service

On macOS or Linux, run `SKINK_TEST_MEMORY_SOURCE=/path/to/skink-memory SKINK_TEST_MEMORY_PYTHON=/path/to/skink-memory/.venv/bin/python ctest --preset cpu -R '^late-memory$'` after building `skink-agent`. Use a memory checkout with its runtime dependencies installed. The check uses the real MCP service, two loopback AIs and a deterministic embedder; it does not load a model or use your memory store. It tests a delayed save with and without a newer request to forget, in both task modes. The single-task check starts over with an empty store if the two messages cross a second boundary. Without both paths, CTest reports it as skipped. `^closed-memory$` takes the same paths and closes or kills the agent at many moments, with one task and with several, and takes about ten minutes. To run only some of it, give `tests/integration/closed_memory.py` the agent and the names of its cases.

### Calls to memory

`tests/integration/memory_wire.py` compares every call the agent makes to the memory service with `tests/fixtures/memory_calls.json`, field by field: the tool, its arguments, and the source, chat, time, message ID and marks sent beside them. It needs no model, memory checkout or network. The recording shows what the agent does, oddities included, and the top of the file describes its format, so that the memory service's own tests can replay it.

After a change that is meant to alter these calls, build, record them again and review the difference:

```sh
python3 tests/integration/memory_wire.py build/cpu/skink-agent build/cpu/tests/memory-agent --record
```

### Task records and concurrency

`tests/integration/tasks.py` exercises task records and preferences (`tests/fixtures/tasks.cpp`, built as `tasks-agent`, is a scripted local provider like `fixtures/memory.cpp`'s, so a tool call's approval timing is exact, and its text can be paced one chunk at a time through a test-only `SKINK_TEST_STREAM_GATE` rendezvous): a pending permission, a mid-turn `session/load` that replays the turn so far and re-sends the same permission request, a restart that replays the same sequence from disk with the tool's final status, a denied and a cancelled turn, that loading a different session while busy is still refused, that this fixture's own sentinel tool-result text (never echoed by the scripted model) never leaks into `STORE/tasks/` by accident and that no tool argument does either, that `session/delete` removes the log, preferences (read, replace, a stale revision, a bad key, an oversize value, and a restart in both the main process and `--setup`), a turn left open by a killed process closing truthfully before replay, a permission left unanswered expiring on its own, a mid-turn load landing between two live chunks with no duplicate or gap, an already-answered permission never re-sent to a racing peek, an assistant-only and a shortcut turn both carrying no question live or replayed (and a repeated shortcut sending no live answer chunk the second time either), a torn or garbage log line being skipped rather than failing `session/load` or `session/list`, a first turn appearing in `session/list` as soon as it starts, a mid-turn load carrying queued offline receipts being refused rather than silently ignored, a torn fragment with no trailing newline being healed on the next real append rather than corrupting it, a bare `null` or number log line being skipped like any other parse failure, a well-typed event with a wrong-typed or missing field (an open turn's `tool_status` missing `toolCallId`, a closed turn's `turn_end` missing `stopReason`) being skipped whole rather than failing `session/load` or being guessed at with a default, a status-less `tool_status` never overwriting an earlier real status, a `turn_end` with no readable `stopReason` reporting `failed` rather than `idle`, a wrong-typed `echo` showing no question, and no empty `""` id ever reaching the log via `closeInterruptedTurn`, a receipt torn by a crash and closed as failed by `closeInterruptedTurn` never being counted as already answered, a permission landed in the real gap between its wait giving up and `resolved` being set still reporting as not pending, `turnEnd()` itself throwing sending `failed` live rather than the stopReason's own idle or cancelled, a saved highlight turn's hidden words staying out of a replay without its log changing, and a corrupt, unreadable or newer-version-than-understood `preferences.json` reading as defaults only for the first of those, erroring instead of being silently overwritten for the other two (including a version this build doesn't understand that happens to be over the usual size limit).

Four more env-gated rendezvous, inert unless set, land a test deterministically inside a single race window in production code itself (compiled into every build, unlike the scripted fixture's own `SKINK_TEST_STREAM_GATE` above): `SKINK_TEST_GATE_TEXT` (in the text-chunk callback, between logging a chunk and sending it live, both under the task's own stream lock - a peek lands here only once that whole section finishes, never half-way through it), `SKINK_TEST_GATE_APPROVE` (in a permission's wait, right after it returns - by an answer or by timing out - before the pending state is fully torn down, so a test can land a peek exactly there, including the timeout path), `SKINK_TEST_GATE_APPROVE_TIMEOUT` (the real gap just before that: wait_for giving up on its own timeout, before `resolved` is set at all, with `pendingPermissionGuard` free for the whole of it), and `SKINK_TEST_GATE_CLOSETURN` (right after a turn is marked no-longer-running but before its last `_skink/task` goes out, so a peek landing there sees the turn's real, already-decided status rather than a now-stale "running").

Each takes the path to an existing FIFO; the gated code blocks until a test opens it for writing and sends one byte. Every one of these is a plain blocking `fopen` in the thread that reached it, with whatever lock that thread already held going in still held across the whole wait - `taskStream` for the two inside the text-chunk callback and `closeTurn`, `approval` for the two inside `approve()`: a test that forgets to release a gate parks that lock, not just that one thread, for as long as the FIFO goes unwritten.

### How a turn ends

`tests/integration/turn_endings.py` (`ctest --preset cpu -R '^turn-endings$'`) covers these endings: Stop after the first words, Stop after a page step, Try again twice, and the agent killed just before the answer is saved, just after it, just after one the browser marked with its AI, and just after a stopped turn's note is saved. Two more make the log unwritable at the save, and one checks that a saved mark counts only for its own turn. Each test checks four sides on their own: what the client is sent, what a reload replays, what the next request to the AI holds, and how many presses the page was sent. It compares what each side means, never raw messages. The stand-in AI and memory service hold their replies, so each Stop or kill lands at a known point, on every system. It uses no model.

### A question's whole life

`tests/integration/questions.py` (`ctest --preset cpu -R '^questions$'`) follows a question Skink asks before it does something. A yes is taken and Stop comes right behind it. Stop and a yes arrive in one piece, 20 times over, because which of the two the agent deals with first isn't the test's to choose. The question runs out of time and the task is reloaded at that moment, after the turn, and by a new process. A yes arrives after the time is up. A page is closed while a question about a web search is open, while a question about that page is open, and while another task is asking about its own page. Each test checks the same four sides as the turn endings do, each on its own, and how the log says each question was closed. Each message must be addressed to the task it belongs to, and a question counts only if it comes just after the task is said to be waiting for it. The late yes is sent one second after the time is up, by the clock. It uses a loopback AI and pages servers and no model. Two tests hold the agent at `SKINK_TEST_GATE_APPROVE` or `SKINK_TEST_GATE_APPROVE_TIMEOUT`, so they are skipped on Windows. To run only some, give the script the agent and the names of its tests.

### Try again and memory

On macOS or Linux, run `SKINK_TEST_MEMORY_SOURCE=/path/to/skink-memory SKINK_TEST_MEMORY_PYTHON=/path/to/skink-memory/.venv/bin/python ctest --preset cpu -R '^retry-memory$'` after building `skink-agent`. Use a memory checkout with its runtime dependencies installed. It runs the real memory service with a scripted loopback AI, no model and a temporary store, and checks what is remembered when a failed message is retried after a correction, a "Forget …" or something unrelated, in both task modes and after a restart. Without both paths, CTest reports it as skipped.

### Local model tests

`tests/integration/memory_fit.py` exercises the [local memory limits](local-model.md#local-memory-limits-and-backoff) (startup refusal in both modes, a lazy local-route refusal, idle unload and reload, earlier chats not piling up, a memory-session generation backing off under pressure, and refused memory saves and deletions) using the `SKINK_TEST_MEMORY_STATE` and `SKINK_TEST_IDLE_SECONDS` test-only overrides described there, never the real OS reading.

`tests/integration/startup.py` exercises the opt-in background startup load (see [Transport](protocol.md)): the ready line and every model-free request answering before the load ends, a waiting request's in-band outcome (including a memory refusal and a missing model file, each recovering once the condition clears), the `_skink/model` notification landing exactly once, a cancel or stdin EOF during the wait returning promptly, and that none of this is reachable at all without the opt-in.

### Paired synthetic local-model eval

`tests/eval/paired.py` runs matched cases against two agent builds with the same local GGUF, fresh stores, and a loopback window and search stand-in. It does not drive a real browser or an online model. Use trusted binaries; never point the observer at real chats. On a shared Mac, take the Gecko model slot before starting it. An example from a test-enabled Metal build:

```sh
cmake --build build/metal --target skink-agent eval-agent
python3 tests/eval/paired.py "$GGUF" build/metal/skink-agent build/metal/tests/eval-agent /tmp/eval-parity --parity
```

Parity uses a separate smoke prompt and compares the answer, tool dispatches and page state. It does not use the holdout or prove equivalence for other prompts. For evaluation use two `eval-agent` builds (one per revision), omit `--parity`, and use `--type` to rerun only affected task types. Keep the output directory private. Record the model hash, binary revisions and affected task types with any result. The checked-in `holdout.json` is checksum-pinned and **never for tuning** prompts, routing, repairs, settings, fixtures or grading. It is a fresh test set, not a claim about what the model saw during training.

`summary.py RUN_DIR --ratings RATINGS.json` reports by task type and keeps incomplete trials and misses visible. Assess text against each case's rubric, separately from model proposals, ACP attempts/status, fixture dispatches and before/after fixture state. Supply booleans `text_ok` and `claims_effect` for each rating (JSON shape: `{ "case-id": { "base": { "text_ok": true, "claims_effect": false } } }`). `claims_effect` means the answer says an external action was completed, not that it offered or quoted an action. A successful-looking receipt or answer with no requested state change fails. No-action cases require no ACP tool attempt, no dispatch and unchanged fixture state. A rejected call can still be an unwanted attempt. The fixture preserves press counts across navigation; its state is evidence about this simulated window only. Without ratings, a trace can establish a mechanical failure, not that the wording was good. The runner saves an early stop and continues the pair and later cases before returning nonzero. A known failed outcome still counts as a failure when provider records are missing. Incomplete observations have a separate count; they can also be failures, or unrated if the outcome is unknown.

The opt-in observer wraps the real local provider at `generate()`, not the model stream. It counts calls to that interface (including auxiliary calls), records their requests, and reports the first returned message even if it contained only a tool proposal. The return is parsed and **may include Skink's in-provider repair**. A match to the exact Skink fallback sentence is flagged as possible, not proof of its source. An ACP call with no exact matching proposal may be synthetic or have transformed arguments; unmatched answer text may be a receipt, repair, or combined stream. Do not assign those to the model by default. The stock executable does not expose these fields; unknown is not zero. Older final-output scores are whole-app scores (or whole-agent-with-fixture scores), not model-only results. They are not rescored here.

`ctest --test-dir build/metal -R '^eval-scoring$' --output-on-failure` replays synthetic traces with misleading receipts, wrong destinations, missing observations, and other counterexamples without loading a model.

### CI and manual checks

The CI matrix uses a checksum-pinned Qwen 2.5 0.5B Instruct Q4_K_M model on CPU. It checks setup, real local turns, streaming, Stop and recovery, history replay, gateway isolation, exclusive storage, forced exit and restart. The local model needs to follow the test’s short repetition prompt. On Windows install `pywin32==311` for the file permission check, use `python` and include the `.exe` suffix.

The signed-in Codex CLI was exercised on macOS for streaming, cancellation, reconnection and replay. Windows and Linux use the offline CLI fixture. To exercise real remote inference with synthetic prompts, run `python3 tests/integration/compat.py ./build/cpu/skink-agent --codex`. This uses your ChatGPT account.

[Back to the documentation index](../README.md#documentation)
