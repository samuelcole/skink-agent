# Transport

One JSON-RPC message per line on stdio. The Gecko launcher uses `gecko` in place of `acp` for a single readiness line (`skink-agent 0.2.0`) when ready, or `skink-agent memory <required> <available>` (decimal bytes) in place of it, with exit code 3, when the local model's estimated footprint does not fit in free memory. Standalone `acp` reports the same refusal as a stderr sentence with the GB figures, also exit code 3.

When another process has the store, the line is `skink-agent in use` and the exit code is 4; `acp` says so on stderr. On Windows that answer takes about two seconds, in case a virus scanner only has the lock file open for a moment. Other startup failures exit with code 1.

ACP v1 supports initialize, session/new, session/list, session/load, session/prompt, session/cancel, session/delete and session/close. session/update carries replay, streamed text and tool progress.

A failed turn replies with an error whose `data.reason` is `turn_failed`, or `memory` for a memory refusal; a cut-off or cancelled turn replies `max_tokens` or `cancelled`. A prompt part that is not well-formed text or a resource gets a short visible note and `end_turn`, without starting or saving a turn. Only the browser's per-chat loopback pages MCP is accepted.

The browser can offer pane open, read, point and close, web search, saved site tools, linked server tools and the open page's own tools. Gecko sets SKINK_BROWSER_APPROVALS=1 when its browser gate handles site tool approval. Standalone ACP asks for each call unless the client supplies a matching, document-bound grant. No general MCP client.

When choosing a page tool in Gecko, the model can propose one observation with `skinkExpectedEffect`: `mediaStart` or a target ref from the current snapshot, such as `e7`. The agent doesn't add this property to a saved tool, which runs outside the page observer, or if the page already declares that name. The agent removes its own property before permission and dispatch and sends only the proposal in `tools/call`'s `_meta.skink.expectedEffect`, outside `arguments`. It grants no permission or user gesture. The host can return `_meta.skink.observedEffect`: `mediaStarted`, the matching ref if it became visible, or `unknown`. A page's result cannot supply this metadata. An unmatched proposal ends the turn with uncertainty rather than another attempt. A transition doesn't prove its cause. An omitted proposal doesn't establish what the person intended. The model still gets the result and can make unsupported claims.

On a successful page tool call, Gecko can also send `_meta.skink.playbackStarted` even without a proposal. It is `true` if Skink observed audio or video starting, `false` if Skink did not observe a start, and `null` if it couldn't check. The agent passes that fact to the current model, including an online one. No player identity, playback position, volume or mute state is sent. A media timeline can advance silently. Without a requested media check the browser samples on return, waiting for a second sample only when needed to see progress. It can miss a delayed start. Skink checks audio and video elements in the top document only. A player in a frame or shadow root, or a detached player created with `new Audio()`, can start without being observed. A `false` result is not proof that nothing played.

## Background loading

With `SKINK_BACKGROUND_LOAD=1`, in `gecko` mode with the local provider only, startup no longer waits for the model: the ready line comes at once, and the whole startup load (file check, memory estimate, load, probe) runs on its own thread, so neither a missing model file nor too little free memory stops the process from starting. Without the opt-in, the background loading rules in this section do not apply; startup and every reply are exactly as they were.

`initialize`'s result gains `_meta: {skink: {model: M}}`, where `M` is `{state: "loading"|"ready"|"failed", reason?, required?, available?}`. `reason` is `"memory"` (with `required` and `available`, decimal bytes, the same figures the exit-3 refusal above carries), `"model_missing"`, or `"load_failed"` for anything else. Exactly one `_skink/model` notification, the same shape as `M`, goes out when that startup load ends; it and `initialize`'s own `_meta` are ordered on the wire so that applying both in arrival order always gives that load's true state. It describes the startup load only: a later retry (below) reports its outcome in its own reply and doesn't change `M`.

`initialize`, `skink/items`, `session/new`, `session/load` and `session/list` never touch the model, so none of them wait on this load. The usual one-turn-at-a-time rule still applies to a client that hasn't asked for [several tasks at once](#several-tasks-at-once), and a prompt waiting on the load counts as a running turn: until it ends, `session/new`, a `session/load` of any other session, `session/delete`, `session/close` and removing an item are refused.

A client that wants those to keep working holds the prompt itself until `M` is no longer `loading`. `session/prompt` and anything else that does need the model waits for a load in progress instead, polling the turn's own stop flag so a `session/cancel` (or stdin closing) still returns promptly. A wait that ends because that load failed reports the same failure in-band - `"memory"` as ever, or `"model_missing"` only with the opt-in on (off, a missing file still falls back to the ordinary `turn_failed`) - without starting a second load.

A request that instead finds no load in flight, even right after one failed, retries on its own exactly as the idle-unload path already does, and sends no further `_skink/model` for that retry. `SKINK_TEST_LOAD_SECONDS` delays the startup load for a test, the same way `SKINK_TEST_IDLE_SECONDS` delays the [idle unload](local-model.md#local-memory-limits-and-backoff); test-only, and interruptible by the process shutting down.

## Live sessions and replay

A live `session/prompt` turn also streams its own question as a `user_message_chunk`, before any agent text, the same shape a replay sends it in: a client watching the same task that didn't send the prompt sees it too. session/load replays the [task log](task-records.md), not chats.json, as standard ACP session/updates. A session/load of the session whose turn is currently running *in this same process* is answered, not refused, with a read-only replay of the turn so far: it flushes any buffered streamed text first, and if a permission is pending and not yet resolved, re-sends the exact same `session/request_permission` (same id) afterward, so answering it resolves the one wait either client saw it from.

A session/load that instead finds this same session only busy with the memory service's own background sampling (`providers/complete`; see [Local memory limits and backoff](local-model.md#local-memory-limits-and-backoff)) is not a read-only peek at all: it stops that sampling, joins the worker, and then proceeds through an ordinary, full load, the same as it would for a session nothing was doing.

Otherwise the peek's own final `_skink/task` reports "running" only while a turn is actually in flight; once it's finished (even if the live notification saying so hasn't gone out quite yet) it reports the turn's real, already-decided outcome instead, the same one a fresh reload would read off disk - a peek never reports "running" for a turn that has already ended.

Loading or creating any other session while busy is still refused. `_skink/task` notifies `{sessionId, task: {identifier, status: "idle"|"running"|"waiting"|"cancelled"|"failed", stopReason?, waiting?: {requestId, toolCallId, title}}}` after a replay, at the start of a turn, when a permission opens or closes, and when a turn ends; `session/list` entries' `_meta` carry the same `taskIdentifier` and `status`, reporting "waiting" only for a permission that's actually been sent and isn't resolved yet.

A `session/load` that is not that same-process, currently-busy case can still find a task log whose last turn never closed: no process is running it (a crash, a kill, an update). Before replaying, the agent closes that turn truthfully, once: any permission still open gets `permission_close` with outcome `expired`; any tool call still pending gets `tool_status` `failed`; the turn itself gets `turn_end` with stopReason `failed`.

`_skink/task` then reports `status: failed` for it, never `waiting` or `running`. A second load of the same session finds the turn already closed and writes nothing further. `session/list` reports that same `failed` status for an idle session whose log ends this way too, not only on an explicit load. A session whose own first turn has only just started - logged, but not yet committed to `chats.json` - already appears in `session/list` once its task log shows a `turn_start`; a session with no turn at all stays unlisted.

`_skink/chat_provenance` (`{sessionId, account}`, new Gecko client only) returns
`{priorUse: "online" | "local" | "unknown"}` for an idle, bound chat. The
window supplies the account ID it already holds for the chat's previous
route, not a credential. The latest completed turn must identify the AI and
show an ordinary answer. An online result also requires that exact account
in the log: a choice or a send attempt alone isn't proof. An incomplete turn,
ambiguous output (including tool turns), or a damaged or missing log yields
`unknown`. With optional `target: {account, connection, model, servingProvider?, zeroRetention}`,
there is a `retentionCrossing` classification: `none`, `fromZero`,
`possiblyFromZero`, or `unknown`. It considers every possible recipient after
a completed turn from an AI known to keep data, including a turn that used
tools. A completed reply with tools from an AI whose retention is unknown
also clears the crossing for that exact account and AI only. A turn that
is explicitly marked as not sent does not establish a
recipient. `fromZero` still needs an ordinary answer from a checked
zero-retention offering. An attempt to that offering alone is `possiblyFromZero`.
Legacy rows may be unknown; continuing the same legacy account does not by
itself cross a boundary. A checked zero-retention target is not a retention
crossing. With `fromZero`, `priorOtariNoTraining: true` may also be present.
It says the task log can account for every prior relevant Otari request and
match it to a documented hosted provider that does not train on messages.
Absent means the window must not make that claim. It never changes when to
ask. This is a read, not permission to send. Neither reply contains text,
serving-provider names, addresses, accounts, or models.

Gecko chrome can attach `_meta.skinkAI` to either of its prompt methods. It
contains `{connection, model, servingProvider?, zeroRetention}`. `connection`
is `Otari` or `ChatGPT`; `zeroRetention` is `yes`, `no`, or `unknown`. The agent
accepts it only from the new Gecko client, checks the model against the prompt's
actual route and treats missing or malformed data as unknown. The transcript
keeps this snapshot on `sent`, not in the provider request or memory store.

An ordinary `session/load` reply can include `_meta.skinkLastAnswerProvider`: `local`, `codex` or `online` (a gateway). It describes the provider recorded with the last answer's replayed text, not the provider that started the task or the one that will answer next. It skips shortcut receipts and failure notes. It is absent when the latest answer lacks a known provider, matches a fixed Skink reply, or belongs to a turn with tool activity: the log doesn't always distinguish an AI's text from Skink's own reply. It exposes no provider address, account or model name and changes no routing or sharing rules.

When Skink asks the person to pass a bot check or fill a protected field, the `agent_message_chunk` containing just that request (including any leading paragraph break) carries `update._meta.skink.needsEyes` with `{"reason":"bot_check"}` or `{"reason":"sign_in"}`. The words are ordinary text. A window may replace them with a way to see the page only if it can still identify the exact document that prompted the request in this session and turn. For `sign_in`, remember the document that supplied the protected field in `webpane_targets`: another page may have opened before the request arrives. The reason also covers codes and card fields. If the document changed or is uncertain, show the words, including after a restart without that page. Discard the cue on navigation, hand-back or a new turn. It never grants permission.

## Session history and compatibility methods

Only the local provider accepts assistant-only text resources under `skink-memory://recall/` for the current turn. It also supports `_goose/unstable/providers/complete` for memory requests without chat history or tools.

Closing a session releases the live binding and keeps its transcript. The browser asks for confirmation before session/delete removes a record. Use `_goose/unstable/session/rename` with `sessionId` and `title` to rename a chat. Both edits replace the provider’s history file before reporting success. Each store keeps its highest reserved ID in `chat-sequence`. Keep this file with `chats.json` when moving the store. Deleting a transcript leaves independent memory records alone.

The pinned renderer also calls methods under `_goose/unstable/`. defaults/read and providers/list identify the active provider and model. config/read, config/read-all and config/upsert use process-local settings. session/info reads chat metadata and session/extensions/add binds pages. session/live-voice/availability reports unavailable. config/extensions/list and session/extensions/list return empty lists.

In the browser, tools/list, tools/call and resources/read serve a linked site's MCP App: they list the site's linked tools under the extension name the browser gives it, call only those tools, and read only `ui://` resources, all through the chat's pages server, which checks them against the site the chat is linked to. Eight such calls can run at once, and stopping the agent cancels them.

Elsewhere tools/list returns an empty list. A linked tool call opens the site's app only when the browser's tool list names a `ui://` resource for it; nothing in a tool's result can. The model reads only a result's text blocks. providers/canonical-model-info, session/system-prompt/set and config/extensions/add acknowledge compatibility requests without changing the agent.

Other methods return a method error.

## Several tasks at once

A client that can show several tasks at work says so in `initialize`: `_meta: {skink: {severalTasks: true}}`, and the result's `_meta.skink.severalTasks` repeats it. Without that, one turn runs at a time, and every request that has to wait for it is refused, as before. With it:

- A prompt is refused only while its own chat has a turn. `session/new`, and loading, closing, deleting or removing any other chat, work while tasks run. Turning memory off stops every task, and new prompts are refused until it's off, a moment later.
- Up to four tasks use an online AI at a time. The AI on this computer, and Codex, take one at a time. The rest wait in line (`src/agent/line.h`). A task keeps its place until its turn ends or it asks the person something. Then the next one goes on. What the person allows is done at once, and only the next question to the AI waits for a place again, behind those already waiting.
- A task that waits has the status `queued`, in `_skink/task`, `session/list` and the to-do list. What was asked is already in its task record, so after a crash it's still there, as `failed`.
- A task that had to wait for an online AI sends the request `_skink/may_send` (`{sessionId}`) just before its first words go there, because the client may have learned meanwhile that they mustn't. Only an answer in the shape of a permission's `allow`, within five seconds, lets them go. After anything else no AI is given the words, they aren't remembered, and the turn ends as `cancelled` with `_meta: {skink: {notSent: true}}`. A task that got its place at once isn't asked about, nor is one that waits again later in its turn.
- When `initialize` returns `_meta.skink.stopReason: true` (several tasks in `gecko` mode), the window can include `reason` on `_skink/leave`: `signed_out` (the default), `key_refused` or `sign_in_changed`. Older agents require exactly `api` and `account`. A `provider` label (`ChatGPT` or `Otari`) on the startup gateway configuration or a prompt's route lets [the task list](tasks.md) identify the sign-in. This label never selects where a message goes.
- `_skink/leave` (`{api, account}`, `gecko` mode only) says that the person signed out of an online account, or that its sign-in was replaced or refused. Every task on it ends at once, with the error reason `signed_out`, and nothing more is sent to it: a request under way is cut off, and what it hadn't been asked to save yet is dropped, which the client is told of (see [Memory](memory.md)). Other tasks go on. It carries no key and grants nothing. An account nobody uses is no error. With an empty `api` it only gives up what was typed to that account [before Skink closed](memory.md#what-was-typed-before-skink-closed): the window may not know the address of one it hasn't used since. An older agent does nothing then. A later prompt with the same account makes a new connection.
- `_meta: {skinkReply: true}` on a prompt puts it ahead of everyone who waits, for a reply the person typed to a task's question. Several of them keep their order.
- When a server answers 429 (too many requests), the step is asked again after the server's own `Retry-After`, or after 1, 2, 4 and 8 seconds if it gives none. The task is `queued` meanwhile and can be stopped. After five tries, or if the server wants more than a minute, the turn fails.
- On the computer's own AI, a memory that has to be judged waits in the same line. Requests to memory that need no AI don't.

One process does all of it, so a crash ends every running task. Each is still in the list, and says so.

## Local browser controls and history

For a single click in `session/request_permission`, `toolCall._meta.skink.ask.steps[0].agent.effect` can be `open_link`. Only the agent sets this, after matching an address to a live link of the same origin. It is not an input to `webpane_act`: that spelling from the model is treated as `unsure`. The window says “open” instead of “press” for this link, still shows `browser.alwaysAsks` warnings and still asks every time. Older windows show the uncertainty warning. See [Rules about pages](permissions.md#rules-about-pages).

The native provider also accepts browser_control and browser_choose from the chat's pages server. The browser checks the active document and acting settings. WebMCP uses [site permissions](permissions.md). Online providers never get these two controls. They get a page's own tools only in the new UI (see [Looking things up](lookup.md)).

For a completed local shortcut, the browser sends the visible text with a session/prompt metadata field `_meta.skinkControl` containing a reversible action name and `_meta.skinkControlId` containing a UUID shared with any retry. The agent records a receipt without inference or tool execution, but never echoes the shortcut's own words as a live question.

A session/load request can include up to 64 pending receipts in `_meta.skinkOffline` with id (UUID), words and action. Imports deduplicate by UUID in that chat; the task log's own receipt for a UUID (see [Task records](task-records.md)) is what actually decides whether to log one again, not `chats.json`'s separate import record, so a retry, a repeat within one array, or a crash after an import but before its own log line, can never duplicate it.

A receipt's turn is always written as one atomic append of its three events (start, text, end), never as three separate writes a crash could split, and only counts as logged at all once that end event is in place - a receipt counts as already logged by its UUID alone after that, with no need to re-scan the log to check. A repeated shortcut whose receipt is already logged sends no live answer chunk the second time either, the same nothing a later replay of the single already-logged receipt would show: live stays equal to replay for a retry, not just for the first try.

Run `python3 tests/integration/controls.py ./build/skink-agent "$MODEL"` to check restart and replay.

[Back to the documentation index](../README.md#documentation)
