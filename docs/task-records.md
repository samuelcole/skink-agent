# Task records

`STORE/tasks/<sessionId>.jsonl` is the agent's own durable record of a task as it happens, written by every provider (local, gateway and Codex alike): a header line (`identifier`, an RFC 9562 UUIDv7, minted once; `created_at`; `provenance`), then one JSON object per event (`turn_start`, `text`, `tool_call`, `tool_status`, `permission_open`, `permission_close`, `turn_end`), each with its own `seq` and `at`.

Streamed text is coalesced into one `text` event per run of chunks. A request for the person to take over has its own `text` event with `needsEyes` set to `bot_check` or `sign_in`. Replay keeps the words but drops the mark after a later `turn_start`, `hand_back` or `page_closed`. A `turn_start` carries the turn's `question`; one with no visible question (an assistant-only nudge) logs it empty, and a shortcut or offline-control receipt (see [Local browser controls and history](protocol.md#local-browser-controls-and-history)) logs the real words but is marked `"echo": false` - in both cases, replay sends no `user_message_chunk` for it, matching what live already never did.

A receipt's `turn_start`, `text` and `turn_end` are one single `appendStore` call, not three, so a reader never sees it half-logged; that one call is still not crash-atomic against the OS (a write can still be torn mid-line), but replay tolerates a torn receipt regardless, because its `echo: false` already means no `user_message_chunk` would go out for it either way - only a receipt actually counted as logged (its `turn_end`'s own `stopReason` is `end_turn`, not whatever `closeInterruptedTurn` closes a torn one with) is ever treated as already answered.

## Tool calls

A `tool_call`'s logged `title` is capped at 256 *bytes*, backing up over a trailing UTF-8 continuation byte rather than splitting a code point.

A tool call's own id (and a permission's) is a fresh UUIDv7 (`TaskLog::mintIdentifier()`), not a per-process counter, so a step from one process never collides with one a later process on the same chat already used - unlike the page-list request's own `page-` id, which is still just a counter. The log never holds a tool's arguments, except the host of a page it opened (`site`, see [Looking things up](lookup.md)): a typed-in form value, a password or a tokened URL in `rawInput` must never become part of this durable record.

The live `tool_call` update (sent over the wire, never logged) still carries the full, real `rawInput`; a later replay of the same call simply has no `rawInput` key, rather than an invented empty one. A session key is checked against `^[A-Za-z0-9._:-]{1,128}$` (and rejected if it contains `..`) before it is ever used to build a log path. `session/new` creates the log before persisting the session's `chats.json` entry, removing the log again if persisting that entry fails: a crash in between leaves at most an unused sequence number, never a `chats.json` entry with no task log ever able to back it.

## Failures and interruptions

When a named tool failed the turn, its `turn_end` carries that sanitized name as `tool`. It is replayed to a client (see [Transport](protocol.md)) exactly as it happened, mid-turn or after a restart, so a client that opens a session from anywhere sees the same state: a live view and its replay are equal, except for an MCP App tool's `_meta.goose.mcpApp`, `rawOutput` and `rawInput` (all three sent live only, never logged at all), the unsupported-prompt reply below (live-only by design: nothing happened worth recording), and the closing note of most turns that didn't finish.

For a turn that was cancelled, cut off, refused or failed, replay adds one more `agent_message_chunk` after whatever text the turn streamed, saying why it has no answer: the same note `chats.json` keeps for it, after a blank line when there is text above it. A turn a crash interrupted gets the generic failure note, unless its answer was [already saved](#recovery-after-a-crash). Live streams it only for a turn that was cut off (`stopReason` `max_tokens`), where `_meta.skink.goOn: true` says part of an answer is above it, so the client can offer to go on, by sending those words as a message.

A turn that asked its AI 60 times and was still getting somewhere on a page ends with `max_turn_requests`, and its note and `goOn` are streamed the same way. For the rest, the client that asked learns the outcome from the `session/prompt` reply. A call that was cut off while the model wrote it never runs. What such a turn had already done on pages goes in `chats.json` beside the note, for the model alone: its history holds nothing else of that turn, and it could do it all again. That covers a step that may have happened, and leaves out one the person refused or that never ran.

## Recovery after a crash

After a crash, loading the task restores the question, failure note and page actions to `chats.json` before closing the log.

If the agent died after saving the answer but before writing `turn_end`, the turn did finish. Its entry in `chats.json` has a `stopReason` (`end_turn` or `max_turn_requests`), saved in the same write as the answer, and loading the task closes the log with that. The answer's text goes to the log just before that write, so replay shows it. Without the field, as in a turn that failed or one an older agent saved, the log closes as `failed`. Other facts that only `turn_end` has, such as `noAISend`, are lost, so which AI had that turn's words can be unknown.

The `priorTurns` count recorded at `turn_start` prevents a duplicate if the transcript was already saved. Older logs without this count still replay but don't change the transcript. A [retry](tasks.md#archiving-and-retrying) keeps both attempts in the log and transcript. The agent uses the retry's `priorTurns` to omit the preceding failed pair from the AI's history, including after a restart or a change of AI. It never infers a retry from repeated text. A `disclosure` record keeps only whether the chat has used recall, never the recalled text. Recovery of a new turn with a missing or unreadable flag keeps the disclosure requirement.

## Actions in progress

An `action_start` records a possible attempt just before dispatch, identified by the call and the step within it.

A `tool_step` replaces it with the outcome (`uncertain` distinguishes an unknown result from a definite failure); other page tools use `action_end`, empty when not sent. These records use the same short descriptions as a live interruption, not the arguments. This tells the model not to repeat work; it can't verify what reached the site. A turn that shows no question (an assistant-only nudge, or a torn receipt) gets no note.

One hidden turn is replayed without its words. When an answer came from a page and nothing on the page was pointed at, the browser's old window asks for that in a second turn with no question, and keeps what the model says there off the screen, unless pointing failed and the words say something new. The log holds those words, so replay works out from the log which turn that was: the turn has no question, and it comes right after a question that ended with an answer, whole or cut off at the length limit, and whose last successful page read had no successful point, open or close after it. Its tool calls are still replayed.

The log is never changed for this, so chats saved by earlier builds come back right too. Other hidden turns show their words live, and are replayed in full.

The log can't settle two rare cases. If the person took over the page while the answer was being written, no highlight was asked for, so another hidden turn right after it is taken for one and its words are left out. And if the agent itself refused the point as too long, the window never heard of it, so words after that are replayed though they weren't shown.

## What the log leaves out

The log never holds tool *result* content either: page text, MCP response content or `rawOutput`, with one exception. A completed `pages__webpane_point` call's own `tool_status` keeps `"passage"`: `{text, site?, url?}`. `text` is the call's own `text` argument, not anything the model said about it - kept only when the browser's own `structuredContent.passage.text` on that same call confirms the exact same words, a non-empty string at most 8000 bytes (the browser allows 2,000 characters, in any script), and without the marks Skink puts where it left out part of a long page; otherwise the whole passage is left out, never shortened or guessed at.

`url` is kept only when it's http(s), at most 2048 bytes, with no user name, password or query string and no backslash, percent sign, control character or space before the path (any of those could point the address, or the site worked out from it, somewhere else once reopened); its fragment is dropped, but the rest of the address, path included, is kept as it is - so a private link whose own secret sits in its path would be stored right along with it.

`site` is the host of that same `url`, worked out fresh by the agent (see [Looking things up](lookup.md)) on write and on replay alike: kept even when `url` itself is left out for its query, credentials or length, left out together with `url` when the host is confusable or not http(s) at all, and - since any `url` key there, however it reads, is what decides it - only ever taken from a damaged log line's own stored `site` when that line has no `url` key at all. It is sent live and replayed as `_meta.skink.passage` on the `tool_call_update`, merged with that update's own `step` and `permission`, and only once the step's own status is `completed`; a damaged or oversize `text` drops the whole passage, but the tool's own status still replays regardless.

Agent *text*, by contrast, is logged exactly as shown to the person, and that text can itself quote a tool's result or a browser's error text verbatim - `chats.json` already keeps the same distinction for its own committed turns, and this log is no different. It is never read back into the model: a restart's or a destination switch's chat history is still built only from the committed, visible turns in `chats.json`, unchanged by this unit.

A failed, cut-off or cancelled turn's `text` event is the real text that streamed before it stopped, which is not the same as the short note `chats.json` keeps for the model to see on its next turn. A prompt whose content the agent can't use at all (not well-formed text or a recognized resource) gets a short live `agent_message_chunk` and an `end_turn` reply, but starts no turn and writes nothing to this log or to `chats.json`: there is nothing true a later reload could replay for it.

## Reading a damaged or unfinished log

Readers tolerate a damaged log: each line is parsed on its own, and a line that fails to parse, or that parses but isn't a JSON object with a string `type` (a bare `null` or number, for instance), is skipped (and counted, except for a trailing partial line with no terminating newline - the ordinary sign of a process that died mid-write, not a warning worth raising), never thrown on, so one bad log can never fail `session/load` or `session/list` for any other chat.

A writer-side append always leaves the file ending in a newline before adding the next line, so a torn fragment from a killed process can never merge with whatever is appended next. There is exactly one case this tolerance doesn't cover: the header line itself. A session whose process died before finishing the write of that very first line - so the log never got past being created at all - leaves a log this build genuinely cannot open; unlike every event after it, the header isn't skipped and retried past, because without it there's no `identifier` to open the log as in the first place.

A chat with a first turn already started, but not yet committed to `chats.json` (its log has a `turn_start` the transcript doesn't have yet), still appears in `session/list`: `chats.json` itself tracks a `started` flag, set once at that first `turn_start`, so listing a session that's only just begun never needs to open its task log at all.

`STORE/tasks/` and [`STORE/preferences/`](storage.md#preferences) are the two places this unit adds: the first holds a task's own turns and the agent's own text, never a tool's arguments; the second holds whatever values an ACP client has chosen to store as UI preferences. Neither is sent anywhere outside the local store; both are as portable as `chats.json` and the memory store already are.

[Back to the documentation index](../README.md#documentation)

## Memory

An online send adds `sent` just before the attempt, even when it didn't have to wait. It does not prove that the AI got the words. `sent` may also carry `ai`, the new window's checked model, connection, serving provider when known, and retention as known at that moment. Never infer yesterday's retention from today's catalog. A turn supplying a snapshot marks `expectSent` on `turn_start`. Its `turn_end` can say `noAISend: true` when nothing went to an AI, as with a direct page opening. Otherwise a missing `sent` row (including a failed write followed by a crash) makes retention unknown, not the previous AI's. The marker contains no page or conversation data. Old logs may lack these fields; old readers skip them.

On the official Otari completion route, `otari_attempt` marks a request about to leave and `otari_result` with the same local `id` marks a completed reply. Its optional `provider` is the serving instance from `Otari-Provider`; `hosted` is `yes`, `no` or `unknown` based on `Otari-Deployment-Paid`. `singleAttempt` says the response also accounts for the only upstream recipient, not just the winner of a fallback. Missing, malformed or duplicate headers do not attest hosted use. Requests that fail or stop without a complete reply leave the attempt unresolved. None of the records carries a credential, raw headers, or a training verdict, and nothing is added to messages sent to the provider or to memory storage.

Deferred comparisons can happen without an open task log. The `otari_memory_attempt` and `otari_memory_result` rows carry the same facts without sequence numbers, with a `work` id for the existing memory job. `otari_memory_done` attests the comparisons for that job were tracked to their end, not that they succeeded. A missing or untracked job, an unmatched attempt, or pending `otari_lesson_pending` without `otari_lesson_done` leaves the training policy uncertain. Old logs without response facts don't support a no-training claim; replay ignores the bookkeeping rows.

`turn_start` can have `memory` (`id` and `at`), `turn_end` can have `memory: false`, and a `memory_done` line names an `id`: see [What was typed before Skink closed](memory.md#what-was-typed-before-skink-closed). A `memory_done` line has no `seq` and can come anywhere after its `turn_start`, also while the task isn't open. Replay skips it, as an older agent does.
