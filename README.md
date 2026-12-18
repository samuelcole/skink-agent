# Skink agent

A standalone ACP text agent with local GGUF, Codex and compatible Chat Completions gateways. Targets Apple silicon on macOS and x86-64 on Linux and Windows. No browser or Goose checkout is needed.

## Build

Use CMake 3.24+, Ninja, a C++20 compiler and libcurl with TLS support. The first configure downloads checksum-pinned sources for [agent.cpp PR 30](https://github.com/mozilla-ai/agent.cpp/pull/30), its llama.cpp revision and libuv. Python 3.12 is used for the tests.

- **macOS** — Install the Xcode command line tools and Ninja. Metal is available by default. Add `-DGGML_METAL=OFF` for the CPU configuration used in CI.
- **Linux** — On Ubuntu 24.04 install `build-essential cmake ninja-build libcurl4-openssl-dev`. The Linux launcher uses glibc 2.34 or newer.
- **Windows** — In an x64 Visual Studio developer shell, install Ninja and run `vcpkg install curl:x64-windows`. Set `CMAKE_TOOLCHAIN_FILE` to the absolute path of `scripts/buildsystems/vcpkg.cmake` under that vcpkg installation before configuring. Keep the runtime DLLs next to `skink-agent.exe`.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGGML_CCACHE=OFF
cmake --build build --target skink-agent -j 6
python3 tests/compat.py ./build/skink-agent "$MODEL"
./build/skink-agent acp "$MODEL" "$STORE"
```

Use an absolute path to a tool-capable GGUF for MODEL and a dedicated private directory for STORE. Tested with Nemotron 3.5 Bolt E4B Q4_K_XL. Local inference calls llama.cpp's streaming chat route directly on an in-process queue. There is no model subprocess, network listener or filesystem socket. Closing stdin shuts down the agent and its queue. A fatal model error also ends the agent. One process owns the store and runs one generation at a time. Completed text turns live in plaintext in chats.json. Use a directory controlled by the current user. New chat files use owner-only permissions and the agent holds an exclusive store lock until exit. Page tool traffic, bindings, permissions and unfinished turns are excluded. Responses can quote page text.

## Provider selection

Use `--setup` in place of MODEL to serve empty provider defaults for onboarding. This mode opens no store and cannot start chats.

Use `--codex` to send prompts, tool definitions and tool results to OpenAI via an installed Codex CLI signed in with ChatGPT. Use a trusted PATH with absolute directories and the signed-in user’s home directory. Windows needs a native `codex.exe` on PATH. Command shell wrappers are not launched. The agent opens a persistent app-server and requests ephemeral threads with the default model. It disables CLI integrations including shell, web search and MCP, checks the effective MCP settings, and accepts only text or a proposed action from the current Skink tool list. Skink handles execution and approvals. A cancelled generation closes the connection. The next turn reconnects. Completed chats live separately in STORE/codex/chats.json.

## Verification

Build the separate native Codex fixture for offline tests. Keep it out of your regular PATH. With the model and executable paths adjusted for your system, run

```sh
cmake --build build --target codex-fixture
python3 tests/isolation.py ./build/skink-agent
python3 tests/gateway.py ./build/skink-agent
python3 -m pip install psutil==7.0.0
python3 tests/lifecycle.py ./build/skink-agent "$MODEL"
```

The CI matrix uses a checksum-pinned Qwen 2.5 0.5B Instruct Q4_K_M model on CPU. It checks setup, real local turns, streaming, Stop and recovery, history replay, gateway isolation, exclusive storage, forced exit and restart. The local model needs to follow the test’s short repetition prompt. On Windows install `pywin32==311` for the file permission check, use `python` and include the `.exe` suffix.

The signed-in Codex CLI was exercised on macOS for streaming, cancellation, reconnection and replay. Windows and Linux use the offline CLI fixture. To exercise real remote inference with synthetic prompts, run `python3 tests/compat.py ./build/skink-agent --codex`. This uses your ChatGPT account.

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
