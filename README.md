# Skink agent

A local text agent for Apple silicon. Build with Xcode command line tools, CMake 3.24+ and Ninja. The first configure downloads checksum-pinned sources for [agent.cpp PR 30](https://github.com/mozilla-ai/agent.cpp/pull/30) and its llama.cpp revision. No browser or Goose checkout is needed.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGGML_CCACHE=OFF
cmake --build build --target skink-agent -j 6
python3 tests/compat.py ./build/skink-agent "$MODEL"
./build/skink-agent acp "$MODEL" "$STORE"
```

Use an absolute path to a tool-capable GGUF for MODEL and a dedicated private directory for STORE. Tested with Nemotron 3.5 Bolt E4B Q4_K_XL. The executable runs llama.cpp as a child on a private Unix socket. Close stdin to shut down both processes. One process owns the store and runs one generation at a time. Completed text turns live in plaintext in chats.json. Page tool traffic, bindings, permissions and unfinished turns are excluded. Responses can quote page text.

## Transport

One JSON-RPC message per line on stdio. The Gecko launcher uses `gecko` in place of `acp` for a single readiness line (`skink-agent 0.1.0`) after model load. ACP v1 supports initialize, session/new, session/list, session/load, session/prompt, session/cancel and session/close. session/update carries replay, streamed text and tool progress. Only the browser's per-chat loopback pages MCP is accepted. The initial tool set covers open, read, point and Tale search. Search requires session/request_permission on each call. No general MCP client or hosted inference.

The pinned renderer also calls methods under `_goose/unstable/`. defaults/read and providers/list identify the local model. config/read, config/read-all and config/upsert use process-local settings. session/info reads chat metadata and session/extensions/add binds pages. session/live-voice/availability reports unavailable. config/extensions/list, session/extensions/list and tools/list return empty lists. providers/canonical-model-info, session/system-prompt/set and config/extensions/add acknowledge compatibility requests without changing the agent. Other methods return a method error.
