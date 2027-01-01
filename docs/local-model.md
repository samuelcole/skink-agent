# Running a local model

Tested with Nemotron 3.5 Bolt E4B Q4_K_XL. Local inference calls llama.cpp's streaming chat route directly on an in-process queue. There is no model subprocess, network listener or filesystem socket. Closing stdin shuts down the agent and its queue. A fatal model error also ends the agent.

One process owns the store and runs one generation at a time.

Completed text turns live in plaintext in chats.json. Session history search matches any whitespace-separated literal substring in saved user or assistant text, ignoring ASCII case. It excludes titles and other providers. A blank query lists all chats in scope. Use a directory controlled by the current user. New chat files use owner-only permissions and the agent holds an exclusive store lock until exit.

Page tool traffic, bindings and permissions are excluded. A turn that fails, is cut off, is cancelled or is refused for memory is saved as its visible question and a fixed note saying which, without naming the tool that failed; nothing the provider or page sent for that turn is saved. Responses can quote page text.

## Local memory limits and backoff

Before loading a local GGUF (at startup, for a `route: "local"` lazy load, and whenever a turn finds the model idle-unloaded), the agent estimates the model's footprint, with 256 MiB for the prompts of earlier chats, and refuses rather than loading into swap when free memory is below that estimate. A refusal while the agent is already serving requests (the lazy local route, or a reload after idle unload) fails that request with a JSON-RPC error whose `data` is `{"reason":"memory","required":N,"available":N}` (decimal bytes); see [Transport](protocol.md) for the startup case.

A `_skink/memory` `retain` or `delete` is refused the same way before the memory service sees it, so nothing is stored or deleted and the client can send the same call again. It is also refused, at once, while the OS reports memory pressure; `available` can then be above `required`. The local provider frees its loaded model after 10 minutes with no generation, `retain` or `delete` and transparently reloads (re-checking free memory) on the next one; a generation in progress is never interrupted for this.

On macOS a few hundred MB can still be counted against the agent after that: blocks it has freed, which the system takes back over time. While loaded, it keeps at most 256 MiB of earlier chats' prompts, instead of llama.cpp's 8 GiB. The chat in use can take about 0.8 GB more once it's some 30 messages long, which the estimate doesn't count.

The memory service's own background sampling (the `memory` session, including `_goose/unstable/providers/complete`) waits in the background, polling every couple of seconds, while the OS reports memory pressure, giving up with an error after 10 minutes; interactive chat turns never wait for this. `SKINK_TEST_MEMORY_STATE` (a file path, holding `<available-bytes> <0|1 pressured>`, re-read on every check) and `SKINK_TEST_IDLE_SECONDS` override the real OS reading and the 10-minute idle timeout; both are test-only.

The opt-in background startup load (see [Transport](protocol.md)) is this same loading machinery, just moved off the main thread and given its own `SKINK_TEST_LOAD_SECONDS` delay; a request that needs the model while that startup load is still in flight waits for it rather than loading a second time.

## Experimental local voice planning

The local provider accepts a `skink/preview` notification with `sessionId`, `words` and a one-use `token`. It can generate a draft from the last catalog, without running tools, sending output or saving a turn. Send `skink/discard` with that token on cancellation. A confirmed `session/prompt` carrying `_meta.skinkPreview` can reuse the draft only for matching messages and tools. The result then includes `_meta.skinkPreviewUsed`. The optional `_meta.skinkQuick` action can shorten the response after a matching successful browser control. It cannot execute a control by itself. If the model proposes no call, the agent reports that the control didn't work instead of asking again with tools.

[Back to the documentation index](../README.md#documentation)
