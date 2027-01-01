# Model providers

## Provider selection

For local inference, pass the path to a [GGUF model](local-model.md) as `MODEL`.

Use `--setup` in place of MODEL to serve empty provider defaults for onboarding. This mode opens no store and cannot start chats.

Use `--codex` to send prompts, tool definitions and tool results to OpenAI via an installed Codex CLI signed in with ChatGPT. Use a trusted PATH with absolute directories and the signed-in user’s home directory. Windows needs a native `codex.exe` on PATH. Command shell wrappers are not launched. The agent opens a persistent app-server and requests ephemeral threads with the default model. It disables CLI integrations including shell, web search and MCP, checks the effective MCP settings, and accepts only text or a proposed action from the current Skink tool list.

Skink handles execution and approvals. A cancelled generation closes the connection. The next turn reconnects. Completed chats live separately in STORE/codex/chats.json.

When the browser offers a page snapshot, form actions and site-level changes, all providers receive those tools through the same catalog. The browser owns the references and user takeover checks, and in the old window the approvals too (see [Clicking and typing on pages](permissions.md#clicking-and-typing-on-pages)). No general script tool is exposed.

## Chat Completions gateways

A gateway's address names its chat store. One address has moved: requests for `https://otari.ai` go to `https://api.otari.ai/api/v1`, and its chats stay where they were.

A refused request ends the turn with `key_refused` (401), `limit_reached` (429), or `model_refused` (other 4xx except 408, 409 and 425). On the final request without tools, a generic `model_refused` counts as no answer instead, since some services require the tool list. An Otari 402 with `insufficient_funds` in both `Otari-Error-Code` and the JSON `code` keeps `error.data.reason` as `model_refused` for older clients and adds `error.data.refusal: "otari_credit"`.

Only the client knows which service handled the turn, so the recorded refusal stays generic. Missing or conflicting codes stay generic. The browser’s ChatGPT adapter starts sending keepalives before it knows the status, so it can supply the same number in a `data: {"error":"ChatGPT unavailable","status":401}` event instead. Without a status, the failure stays generic.

Launch with `--gateway` in place of MODEL. Before waiting for readiness, the trusted launcher must write one JSON line to private stdin with `api` (for example `https://gateway.example/v1`), `model` (the selected tool-capable model ID) and `key` (the bearer credential). Keep this line out of logs and shell arguments. The launcher owns sign-in, model discovery, user consent and termination on revocation.

The agent sends streamed requests to `api` plus `/chat/completions`. Use HTTPS, or HTTP on loopback for development. Omit the trailing slash. Redirects and failed requests never switch providers. The agent stores chats in `STORE/gateways/<SHA-256 of api>/chats.json`. Models and accounts at the same API share that history.

In Gecko mode the trusted launcher may send `_skink/prompt` on private stdin with the ordinary prompt fields and a `route` containing the same gateway configuration or the string `local` for the installed Nemotron model. The launcher verifies the model and confirms sharing before switching destinations. The original store owns the conversation. A change of destination replays only committed visible messages from this chat. Tool payloads, voice receipts and private recall context stay behind. Ordinary `session/prompt` ignores route fields.

Chat Completions requests start with `temperature: 0`. If a gateway returns HTTP 400 with `all_candidates_rejected` and explicitly says the model doesn't support the temperature field, the agent retries once without that field. After a successful reply, that gateway instance omits the field on later requests. A new instance starts with zero again. Local requests always keep zero.

Run `python3 tests/integration/gateway.py ./build/cpu/skink-agent` for simulated gateways and a page tool on loopback.

## Long conversations

When the local model or a gateway explicitly rejects the input for length before producing output, Skink retries that generation with half as many earlier turns, down to none. It keeps the instructions and the entire current turn, including calls and results. The model is told when earlier messages are missing. The saved conversation and what a client can replay don't change. If the input still doesn't fit, `error.data.reason` is `context_too_long`. An answer cut short during generation still ends with `max_tokens`.

For Otari this requires HTTP 400 with `context_length_exceeded` in both `Otari-Error-Code` and the JSON `code`, with no conflicting `error.code`, or a stream error with that `error.code`. The browser's ChatGPT adapter sends the same code with status 400 in its error frame. A generic refusal, a rate limit or HTTP 413 doesn't trigger a retry.

## Adding a provider

Implement `Provider` from `src/providers/provider.h` and select it in `selectProvider`. Choose a stable provider ID, display name and isolated history directory. Keep the existing local store at its original path. The agent locks the store before calling `start()`. Return the active model ID only once the provider is ready. If startup fails, throw without falling back to another destination.

`generate()` receives one chat step with the session ID, typed messages, tool definitions and a streaming callback. These references are borrowed for that call. Return an assistant message with text or proposed tool calls. The agent loop handles approvals and execution. Keep credentials and protocol state inside the adapter, observe the shared stop flag during I/O, and release resources on destruction. Adapters can reuse `ChatPayload` for Chat Completions messages or supply their own encoding.

[Back to the documentation index](../README.md#documentation)
