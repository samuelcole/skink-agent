# Skink agent

A standalone ACP text agent with local GGUF, Codex and compatible Chat Completions gateways. Targets Apple silicon on macOS and x86-64 on Linux and Windows. No browser or Goose checkout is needed.

## Build

Use CMake 3.24+, Ninja, a C++20 compiler and libcurl with TLS support. The first configure downloads checksum-pinned sources for [agent.cpp PR 30](https://github.com/mozilla-ai/agent.cpp/pull/30), its llama.cpp revision and libuv. Python 3.12 is used for the tests.

- **macOS** — Install the Xcode command line tools and Ninja. Use the `metal` preset for Apple silicon acceleration or `cpu` to match CI.
- **Linux** — On Ubuntu 24.04 install `build-essential cmake ninja-build libcurl4-openssl-dev`. The Linux launcher uses glibc 2.34 or newer.
- **Windows** — In an x64 Visual Studio developer shell, install Ninja and run `vcpkg install curl:x64-windows`. Set `CMAKE_TOOLCHAIN_FILE` to the absolute path of `scripts/buildsystems/vcpkg.cmake` under that vcpkg installation before configuring. Keep the runtime DLLs next to `skink-agent.exe`.

From the repository root, activate a Python 3.12 environment. Set `MODEL` to the absolute path of a tool-capable GGUF and `STORE` to a private chat directory. On Windows also install `pywin32==311`. These commands use a POSIX shell.

```sh
python -m pip install psutil==7.0.0
cmake --preset cpu -DSKINK_TEST_MODEL="$MODEL"
cmake --build --preset cpu --parallel 4
ctest --preset cpu
cmake --install build/cpu --component Agent --prefix stage
./stage/bin/skink-agent acp "$MODEL" "$STORE"
```

Use `metal` in place of `cpu` throughout for accelerated builds. Reuse the same build directory for incremental builds. The Agent component stages the executable and Windows runtime DLLs under `bin/`. To build just the agent without Python, configure with `-DBUILD_TESTING=OFF` and run `cmake --build build/cpu --target skink-agent`.

Tested with Nemotron 3.5 Bolt E4B Q4_K_XL. Local inference calls llama.cpp's streaming chat route directly on an in-process queue. There is no model subprocess, network listener or filesystem socket. Closing stdin shuts down the agent and its queue. A fatal model error also ends the agent. One process owns the store and runs one generation at a time. Completed text turns live in plaintext in chats.json. Session history search matches any whitespace-separated literal substring in saved user or assistant text, ignoring ASCII case. It excludes titles and other providers. A blank query lists all chats in scope. Use a directory controlled by the current user. New chat files use owner-only permissions and the agent holds an exclusive store lock until exit. Page tool traffic, bindings and permissions are excluded. A turn that fails, is cut off, is cancelled or is refused for memory is saved as its visible question and a fixed note saying which, naming the failed tool when its name is plain; nothing the provider or page sent for that turn is saved. Responses can quote page text.

## Source layout

The executable starts one session backed by the internal `skink-core` library. Under `src/`, `acp/` handles requests and replies, `agent/` manages live chats and turns, `tools/` handles page access and permissions, and `storage/` persists completed transcripts. The local, gateway and Codex adapters live in `providers/`. OS-specific file operations live in `platform/`. Dependency pins and installation rules live in `cmake/`.

## Provider selection

Use `--setup` in place of MODEL to serve empty provider defaults for onboarding. This mode opens no store and cannot start chats.

Use `--codex` to send prompts, tool definitions and tool results to OpenAI via an installed Codex CLI signed in with ChatGPT. Use a trusted PATH with absolute directories and the signed-in user’s home directory. Windows needs a native `codex.exe` on PATH. Command shell wrappers are not launched. The agent opens a persistent app-server and requests ephemeral threads with the default model. It disables CLI integrations including shell, web search and MCP, checks the effective MCP settings, and accepts only text or a proposed action from the current Skink tool list. Skink handles execution and approvals. A cancelled generation closes the connection. The next turn reconnects. Completed chats live separately in STORE/codex/chats.json.

When the browser offers a page snapshot, form actions and site-level changes, all providers receive those tools through the same catalog. The browser owns the references, approvals and user takeover checks. No general script tool is exposed.

## Verification

CTest runs core unit checks, simulated Codex and gateway tests, and a staged startup check with an empty PATH. The native Codex fixture stays in the build tree. Keep it off your regular PATH. Without `SKINK_TEST_MODEL` the local, lifecycle, memory-fit and tasks suites are omitted. Use `ctest --preset cpu -R gateway` to exercise one adapter.

`tests/integration/tasks.py` exercises task records and preferences (`tests/fixtures/tasks.cpp`, built as `tasks-agent`, is a scripted local provider like `fixtures/memory.cpp`'s, so a tool call's approval timing is exact): a pending permission, a mid-turn `session/load` that replays the turn so far and re-sends the same permission request, a restart that replays the same sequence from disk with the tool's final status, a denied and a cancelled turn, that loading a different session while busy is still refused, that no tool result text ever reaches `STORE/tasks/`, that `session/delete` removes the log, and preferences (read, replace, a stale revision, a bad key, an oversize value, and a restart in both the main process and `--setup`).

`tests/integration/memory_fit.py` exercises the local memory limits above (startup refusal in both modes, a lazy local-route refusal, idle unload and reload, and a memory-session generation backing off under pressure) using the `SKINK_TEST_MEMORY_STATE` and `SKINK_TEST_IDLE_SECONDS` test-only overrides described there, never the real OS reading.

The CI matrix uses a checksum-pinned Qwen 2.5 0.5B Instruct Q4_K_M model on CPU. It checks setup, real local turns, streaming, Stop and recovery, history replay, gateway isolation, exclusive storage, forced exit and restart. The local model needs to follow the test’s short repetition prompt. On Windows install `pywin32==311` for the file permission check, use `python` and include the `.exe` suffix.

The signed-in Codex CLI was exercised on macOS for streaming, cancellation, reconnection and replay. Windows and Linux use the offline CLI fixture. To exercise real remote inference with synthetic prompts, run `python3 tests/integration/compat.py ./build/cpu/skink-agent --codex`. This uses your ChatGPT account.

## Chat Completions gateways

Launch with `--gateway` in place of MODEL. Before waiting for readiness, the trusted launcher must write one JSON line to private stdin with `api` (for example `https://gateway.example/v1`), `model` (the selected tool-capable model ID) and `key` (the bearer credential). Keep this line out of logs and shell arguments. The launcher owns sign-in, model discovery, user consent and termination on revocation.

The agent sends streamed requests to `api` plus `/chat/completions`. Use HTTPS, or HTTP on loopback for development. Omit the trailing slash. Redirects and failed requests never switch providers. The agent stores chats in `STORE/gateways/<SHA-256 of api>/chats.json`. Models and accounts at the same API share that history.

In Gecko mode the trusted launcher may send `_skink/prompt` on private stdin with the ordinary prompt fields and a `route` containing the same gateway configuration or the string `local` for the installed Nemotron model. The launcher verifies the model and confirms sharing before switching destinations. The original store owns the conversation. A change of destination replays only committed visible messages from this chat. Tool payloads, voice receipts and private recall context stay behind. Ordinary `session/prompt` ignores route fields.

Run `python3 tests/integration/gateway.py ./build/cpu/skink-agent` for two simulated gateways and a page tool on loopback.

## Adding a provider

Implement `Provider` from `src/providers/provider.h` and select it in `selectProvider`. Choose a stable provider ID, display name and isolated history directory. Keep the existing local store at its original path. The agent locks the store before calling `start()`. Return the active model ID only once the provider is ready. If startup fails, throw without falling back to another destination.

`generate()` receives one chat step with the session ID, typed messages, tool definitions and a streaming callback. These references are borrowed for that call. Return an assistant message with text or proposed tool calls. The agent loop handles approvals and execution. Keep credentials and protocol state inside the adapter, observe the shared stop flag during I/O, and release resources on destruction. Adapters can reuse `ChatPayload` for Chat Completions messages or supply their own encoding.

## Transport

One JSON-RPC message per line on stdio. The Gecko launcher uses `gecko` in place of `acp` for a single readiness line (`skink-agent 0.2.0`) when ready, or `skink-agent memory <required> <available>` (decimal bytes) in place of it, with exit code 3, when the local model's estimated footprint does not fit in free memory. Standalone `acp` reports the same refusal as a stderr sentence with the GB figures, also exit code 3. Other startup failures are unchanged. ACP v1 supports initialize, session/new, session/list, session/load, session/prompt, session/cancel, session/delete and session/close. session/update carries replay, streamed text and tool progress. A failed turn replies with an error whose `data.reason` is `turn_failed`, or `memory` for a memory refusal; a cut-off or cancelled turn replies `max_tokens` or `cancelled`. A prompt part that is not well-formed text or a resource gets a short visible note and `end_turn`, without starting or saving a turn. Only the browser's per-chat loopback pages MCP is accepted. The browser can offer pane open, read, point and close, web search, saved site tools, linked server tools and Tale search. Gecko sets SKINK_BROWSER_APPROVALS=1 when its browser gate handles site tool approval. Standalone ACP asks for each call unless the client supplies a matching, document-bound grant. No general MCP client.

A live `session/prompt` turn also streams its own question as a `user_message_chunk`, before any agent text, the same shape a replay sends it in: a client watching the same task that didn't send the prompt sees it too. session/load replays the task log described below, not chats.json, as standard ACP session/updates. A session/load of the session that is currently busy *in this same process* is answered, not refused, with a read-only replay of the turn so far: it flushes any buffered streamed text first, and if a permission is pending, re-sends the exact same `session/request_permission` (same id) afterward, so answering it resolves the one wait either client saw it from. Loading or creating any other session while busy is still refused. `_skink/task` notifies `{sessionId, task: {identifier, status: "idle"|"running"|"waiting"|"cancelled"|"failed", stopReason?, waiting?: {requestId, toolCallId, title}}}` after a replay, at the start of a turn, when a permission opens or closes, and when a turn ends. `session/list` entries' `_meta` carry the same `taskIdentifier` and `status`.

A `session/load` that is not that same-process, currently-busy case can still find a task log whose last turn never closed: no process is running it (a crash, a kill, an update). Before replaying, the agent closes that turn truthfully, once: any permission still open gets `permission_close` with outcome `expired`; any tool call still pending gets `tool_status` `failed`; the turn itself gets `turn_end` with stopReason `failed`. `_skink/task` then reports `status: failed` for it, never `waiting` or `running`. A second load of the same session finds the turn already closed and writes nothing further.

Only the local provider accepts assistant-only text resources under `skink-memory://recall/` for the current turn. It also supports `_goose/unstable/providers/complete` for memory requests without chat history or tools.

Closing a session releases the live binding and keeps its transcript. The browser asks for confirmation before session/delete removes a record. Use `_goose/unstable/session/rename` with `sessionId` and `title` to rename a chat. Both edits replace the provider’s history file before reporting success. Each store keeps its highest reserved ID in `chat-sequence`. Keep this file with `chats.json` when moving the store. Deleting a transcript leaves independent memory records alone.

The pinned renderer also calls methods under `_goose/unstable/`. defaults/read and providers/list identify the active provider and model. config/read, config/read-all and config/upsert use process-local settings. session/info reads chat metadata and session/extensions/add binds pages. session/live-voice/availability reports unavailable. config/extensions/list and session/extensions/list return empty lists. In the browser, tools/list, tools/call and resources/read serve a linked site's MCP App: they list the site's linked tools under the extension name the browser gives it, call only those tools, and read only `ui://` resources, all through the chat's pages server, which checks them against the site the chat is linked to. Eight such calls can run at once, and stopping the agent cancels them. Elsewhere tools/list returns an empty list. A linked tool call opens the site's app only when the browser's tool list names a `ui://` resource for it; nothing in a tool's result can. The model reads only a result's text blocks. providers/canonical-model-info, session/system-prompt/set and config/extensions/add acknowledge compatibility requests without changing the agent. Other methods return a method error.

### Local browser controls and history

The native provider also accepts browser_control and browser_choose from the chat's pages server. The browser checks the active document and acting settings. WebMCP uses the site permissions below. The Codex provider retains the original tool list.

For a completed local shortcut, the browser sends the visible text with a session/prompt metadata field `_meta.skinkControl` containing a reversible action name and `_meta.skinkControlId` containing a UUID shared with any retry. The agent records a receipt without inference or tool execution. A session/load request can include up to 64 pending receipts in `_meta.skinkOffline` with id (UUID), words and action. Imports deduplicate by UUID in that chat. Run `python3 tests/integration/controls.py ./build/skink-agent "$MODEL"` to check restart and replay.

### Local memory

The launcher selects a private store directory per Skink. Use the same directory for Gecko and subsequent local ACP sessions. Use another directory for a different Skink. Keep the runtime separate from the data. On macOS the launcher sets `SKINK_MEMORY_RUNTIME` to the absolute path of the verified runtime directory containing `python/bin/python3.12` and `hf-cache`. Only use a trusted installation. The agent launches the existing memory service over stdio with offline embeddings and local sampling. No service command is read from a transcript, the store or a prompt.

A fresh store starts off. Only the Gecko launcher with a local provider accepts the private memory controls. The agent keeps the consent marker in `memory-enabled` and the service data in `memory/` under the selected store. ACP clients can use already enabled memory by sending a normal user prompt. They cannot enable, disable, import or delete memory. The agent uses visible user text for recall and retains it once after a successful turn. Assistant-only context and shortcut receipts do not become user memories. Missing memory service or a failed lookup leaves the chat usable.

Hidden context stays out of the transcript. The answer the user saw remains in history. A flag on the turn preserves the disclosure requirement when a chat is reloaded. After recall, an ACP client must answer a fresh `session/request_permission` for each outbound tool call. Only an explicit one-time allow dispatches it. Gecko must acknowledge registration of its disclosure guard before the agent uses recalled context.

### Portable site permissions

Keep `STORE/permissions/grants.json` with Skink when moving machines. Providers and ACP clients using that store share explicit site access, site defaults and tool approvals. Per-chat control, temporary access and user gestures stay with the client. A grant does not connect a new service or transfer sign-in state.

Settings clients use a short-lived `skink-agent acp --setup STORE` process. Send one JSON-RPC `skink/permissions` request with empty params to read the version, revision, access list, acting preferences and tool grants. To save a user decision, send the latest revision and the changed sections in a new process. Stale revisions fail. Never expose the settings channel as a model tool.

### Task records

`STORE/tasks/<sessionId>.jsonl` is the agent's own durable record of a task as it happens: a header line (`identifier`, an RFC 9562 UUIDv7, minted once; `created_at`; `provenance`), then one JSON object per event (`turn_start`, `text`, `tool_call`, `tool_status`, `permission_open`, `permission_close`, `turn_end`), each with its own `seq` and `at`. Streamed text is coalesced into one `text` event per run of chunks, never one event per chunk. `session/new` creates the log with its header; `session/delete` removes it. It is replayed to a client (see Transport) exactly as it happened, mid-turn or after a restart, so a client that opens a session from anywhere sees the same state.

The log never holds tool result content (page text), headers, recall resources or model-only nudges: it exists to show a person what happened, never to replay page data. It is never read back into the model: a restart's or a destination switch's chat history is still built only from the committed, visible turns in `chats.json`, unchanged by this unit. A failed, cut-off or cancelled turn's `text` event is the real text that streamed before it stopped, which is not the same as the short note `chats.json` keeps for the model to see on its next turn.

### Preferences

Agent-held UI preferences live in `STORE/preferences/preferences.json`, keyed like a memory record so they are portable the same way (Open Memory Protocol, see `skink-memory`'s `CONTRACT.md`): a `version`, a `revision`, an `identifier` (UUIDv7, minted once and kept across every later revision), a `rev` (a SHA-256 hash over the identifier, revision and the canonical `values`), `updated_at` and the `values` object itself. Keys match `^[a-z][a-zA-Z0-9.]{0,63}$`; a value is any JSON; the serialized `values` are capped at 64 KB.

A `skink/preferences` request works like `skink/permissions` above (empty params to read; the latest `revision` and the new `values` to replace, failing on a stale revision), but unlike permissions, preferences grant nothing, so this works in the long-running main process too, not only `--setup`, and the replace lock is released after each call rather than held for the process's life.

A tool's permission request waits up to 90 seconds for an answer before closing with outcome `expired` (see Task records). `SKINK_TEST_PERMISSION_SECONDS` overrides that wait, the same way `SKINK_TEST_IDLE_SECONDS` overrides the local model's idle-unload timeout above; test-only.

An ACP client's trusted pages host can attach `_meta.skink` with `origin` (canonical HTTP(S) origin), `tool` (original tool name), and `documentBound: true` to a listed page tool. The host must derive these from the live document and reject calls after navigation or tool replacement. Never forward these values from page input. The agent requires durable site access. Read-only tools can then run. Routine actions also require an explicit site default or a grant matching the exact description, schema and annotations. Other calls still ask. Gecko uses the same store and applies the live document, sensitivity, takeover and session checks in its own approval UI.

### Local memory limits and backoff

Before loading a local GGUF (at startup, for a `route: "local"` lazy load, and whenever a turn finds the model idle-unloaded), the agent estimates the model's footprint and refuses rather than loading into swap when free memory would fall under the estimate plus 1 GiB of headroom. A refusal while the agent is already serving requests (the lazy local route, or a reload after idle unload) fails that request with a JSON-RPC error whose `data` is `{"reason":"memory","required":N,"available":N}` (decimal bytes); see Transport for the startup case. The local provider frees its loaded model after 10 minutes with no generation and transparently reloads (re-checking free memory) on the next one; a generation in progress is never interrupted for this. The memory service's own background sampling (the `memory` session, including `_goose/unstable/providers/complete`) waits in the background, polling every couple of seconds, while the OS reports memory pressure, giving up with an error after 10 minutes; interactive chat turns never wait for this. `SKINK_TEST_MEMORY_STATE` (a file path, holding `<available-bytes> <0|1 pressured>`, re-read on every check) and `SKINK_TEST_IDLE_SECONDS` override the real OS reading and the 10-minute idle timeout; both are test-only.

### Experimental local voice planning

The local provider accepts a `skink/preview` notification with `sessionId`, `words` and a one-use `token`. It can generate a draft from the last catalog, without running tools, sending output or saving a turn. Send `skink/discard` with that token on cancellation. A confirmed `session/prompt` carrying `_meta.skinkPreview` can reuse the draft only for matching messages and tools. The result then includes `_meta.skinkPreviewUsed`. The optional `_meta.skinkQuick` action can shorten the response after a matching successful browser control. It cannot execute a control by itself.

A saved limit below acting level 3 prevents site actions even if an ACP client would approve them. Removing persistent site access clears page tool approvals for that origin. Recalled memory retains its separate disclosure check.
