# Skink agent

A text agent with local GGUF, Codex and compatible Chat Completions gateways for Apple silicon. Build with Xcode command line tools, CMake 3.24+ and Ninja. The first configure downloads checksum-pinned sources for [agent.cpp PR 30](https://github.com/mozilla-ai/agent.cpp/pull/30) and its llama.cpp revision. No browser or Goose checkout is needed.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGGML_CCACHE=OFF
cmake --build build --target skink-agent -j 6
python3 tests/compat.py ./build/skink-agent "$MODEL"
./build/skink-agent acp "$MODEL" "$STORE"
```

Use an absolute path to a tool-capable GGUF for MODEL and a dedicated private directory for STORE. Tested with Nemotron 3.5 Bolt E4B Q4_K_XL. The executable runs llama.cpp as a child on a private Unix socket. Close stdin to shut down both processes. One process owns the store and runs one generation at a time. Completed text turns live in plaintext in chats.json. Page tool traffic, bindings, permissions and unfinished turns are excluded. Responses can quote page text.

## Provider selection

Use `--setup` in place of MODEL to serve empty provider defaults for onboarding. This mode opens no store and cannot start chats.

Use `--codex` to send prompts, tool definitions and tool results to OpenAI via an installed Codex CLI signed in with ChatGPT. Use a trusted PATH and HOME. The agent opens a persistent app-server and requests ephemeral threads with the default model. It disables CLI integrations including shell, web search and MCP, checks the effective MCP settings, and accepts only text or a proposed action from the current Skink tool list. Skink handles execution and approvals. A cancelled generation closes the connection. The next turn reconnects. Completed chats live separately in STORE/codex/chats.json.

Run `python3 tests/isolation.py ./build/skink-agent` for offline CLI checks. To exercise real remote inference with synthetic prompts, run `python3 tests/compat.py ./build/skink-agent --codex`. This uses your ChatGPT account.

## Chat Completions gateways

Launch with `--gateway` in place of MODEL. Before waiting for readiness, the trusted launcher must write one JSON line to private stdin with `api` (for example `https://gateway.example/v1`), `model` (the selected tool-capable model ID) and `key` (the bearer credential). Keep this line out of logs and shell arguments. The launcher owns sign-in, model discovery, user consent and termination on revocation.

The agent sends streamed requests to `api` plus `/chat/completions`. Use HTTPS, or HTTP on loopback for development. Omit the trailing slash. Redirects and failed requests never switch providers. The agent stores chats in `STORE/gateways/<SHA-256 of api>/chats.json`. Models and accounts at the same API share that history.

Run `python3 tests/gateway.py ./build/skink-agent` for two simulated gateways and a page tool on loopback.

## Adding a provider

Implement `Provider` from `provider.h` and select it in `selectProvider`. Choose a stable provider ID, display name and isolated history directory. Keep the existing local store at its original path. The agent locks the store before calling `start()`. Return the active model ID only once the provider is ready. If startup fails, throw without falling back to another destination.

`generate()` receives one chat step with the session ID, typed messages, tool definitions and a streaming callback. These references are borrowed for that call. Return an assistant message with text or proposed tool calls. The agent loop handles approvals and execution. Keep credentials and protocol state inside the adapter, observe the shared stop flag during I/O, and release resources on destruction. Adapters can reuse `ChatPayload` for Chat Completions messages or supply their own encoding.

## Transport

One JSON-RPC message per line on stdio. The Gecko launcher uses `gecko` in place of `acp` for a single readiness line (`skink-agent 0.2.0`) when ready. ACP v1 supports initialize, session/new, session/list, session/load, session/prompt, session/cancel and session/close. session/update carries replay, streamed text and tool progress. Only the browser's per-chat loopback pages MCP is accepted. The browser can offer pane open, read, point and close, web search, saved site tools, linked server tools and Tale search. Tale search requires session/request_permission on each call. No general MCP client.

Only the local provider accepts assistant-only text resources under `skink-memory://recall/` for the current turn. It also supports `_goose/unstable/providers/complete` for memory requests without chat history or tools.

The pinned renderer also calls methods under `_goose/unstable/`. defaults/read and providers/list identify the active provider and model. config/read, config/read-all and config/upsert use process-local settings. session/info reads chat metadata and session/extensions/add binds pages. session/live-voice/availability reports unavailable. config/extensions/list, session/extensions/list and tools/list return empty lists. providers/canonical-model-info, session/system-prompt/set and config/extensions/add acknowledge compatibility requests without changing the agent. Other methods return a method error.

### Local browser controls and history

The native provider also accepts browser_control and browser_choose from the chat's pages server. The browser checks the active document and acting settings. Each page-defined WebMCP invocation requires a fresh ACP permission decision. The Codex provider retains the original tool list.

For a completed local shortcut, the browser sends the visible text with a session/prompt metadata field `_meta.skinkControl` containing a reversible action name and `_meta.skinkControlId` containing a UUID shared with any retry. The agent records a receipt without inference or tool execution. A session/load request can include up to 64 pending receipts in `_meta.skinkOffline` with id (UUID), words and action. Imports deduplicate by UUID in that chat. Run `python3 tests/controls.py ./build/skink-agent "$MODEL"` to check restart and replay.
