# Memory

The launcher selects a private store directory per Skink. Use the same directory for Gecko and subsequent local ACP sessions. Use another directory for a different Skink. Keep the runtime separate from the data. The launcher sets `SKINK_MEMORY_RUNTIME` to the absolute path of the verified runtime directory containing `python/bin/python3.12` (`python/python.exe` on Windows) and `hf-cache`.

Only use a trusted installation. The agent launches the existing memory service over stdio with offline embeddings. There is one memory per store, in `STORE/memory`, whichever model answers: what the user tells one model, local or online, can be recalled for any other. The model that answers a message also judges what in it to keep, without chat history or tools, and an online one is sent that message again for it, with up to 20 similar memories to compare it with.

When it gives no answer, or the person stops the turn first, nothing is saved, because the message could hold a password. The agent asks the same model again, up to three times in all, once that model has judged a later message, or [the next time it runs](#what-was-typed-before-skink-closed). The turn ends once that is done. An online model gets none of this unless the launcher sets `SKINK_ONLINE_MEMORY=1` in `gecko` mode: only a client that tells people their memories can go online may set it.

Without it, memory is for the local model alone, also when one message in its agent is routed online. No service command is read from a transcript, the store or a prompt.

## Enabling memory

A fresh store starts off. Only the Gecko launcher accepts the private memory controls, with a local provider, or a gateway one when `SKINK_ONLINE_MEMORY=1`. Codex has no memory. The agent keeps the consent marker in `STORE/memory-enabled`. Turning memory off deletes it, or empties it if it can't be deleted; an empty one means off. If neither works, that's an error, and memory is off only until the next start.

ACP clients can use already enabled memory by sending a normal user prompt. They cannot enable, disable, import or delete memory. The agent uses visible user text for recall and retains it once after a successful turn. Assistant-only context and shortcut receipts do not become user memories. Recalled memories are listed newest first. When there are several and the newest is something the user said, the model is told it's how things stand now and the older ones are background, so an answer takes in "Forget Julie" or "I'm over my cold".

For automatic recall, a hit marked `forgotten: true` or a request marked `matched_forget: true` stays out of the model's input, reminders and receipts. It doesn't take one of the five places or count toward the 4,000 characters. The service can still return it to an explicit launcher lookup. The agent and browser disclosure guards cover eligible marked hits even after the prompt fills. The agent still asks for ten hits and applies the same checks on provenance, relevance and individual length. A request without that flag stays eligible: it can be the only warning when no fact was marked. Older services omit the flag, so the request can still repeat the words. Nothing is removed from past chats. The agent doesn't ask for source excerpts on automatic recall.

**Which AIs had a memory.** The service keeps a list for each memory: see "Which AIs had a memory" in `skink-memory`'s `CONTRACT.md`. The agent tells it with `memory_seen`, right before the AI is asked: once for the memories in the prompt, and once with `kind: "chat"` when a chat whose earlier answers used memories goes to an AI that hasn't had it, or when task search gives an AI such a chat. It waits for an answer for at most 250 ms and then goes on. One that never comes doesn't count against the service. Nothing is sent when that AI is already noted for this chat. Calls that can ask an AI carry the same facts in `_meta["skink/ai"]`. Online they're the ones the browser sent with the message (`_meta.skinkAI`), and without those the AI is unknown. The AI on this computer is `ThisComputer` with its model file's name. If Otari answers a question of the service's from another provider, the reply names that one. If it answers the chat from another, `memory_seen` names that one too, for the same memories, once the answer is there; the answer doesn't wait for it. A service that doesn't list `memory_seen` gets none of this. A turn's `recalledIds` in `chats.json` are the memories first used in it, as IDs only.

With the local model, if an older one shares a word with it, such as a name, the newest, up to 200 characters, is repeated right before the question, because a small model otherwise skips it. With a page open beside the chat, that reminder waits, because it also makes a small model answer from memory without reading the page. If the model then answers without using a tool and shares a word with the newest memory, such as a name, that answer isn't shown, and it's asked once more with the reminder. So while a reminder waits, a reply without a tool appears all at once, not word by word.

If asking again fails before any of the second answer is on screen, the first one is shown. A page's newer claim doesn't get that weight. Missing memory service or a failed lookup leaves the chat usable.

## Saving while the service starts

The memory service can take a minute to start, so it does that behind the chat. A message waits two seconds at most for it, then goes ahead, and the model is told that memory is still starting. What was said meanwhile is saved in order once the service works, each message judged only by the provider it was sent to. Words typed only to open an address, which went to no AI, are neither judged nor saved. One that its AI gave no answer about, or that was stopped, is asked about again right before the next message to that AI.

While that AI answers about nothing, everything waits; one it doesn't answer about while it does about others is given up after the third try. If it has answered about others after only one of those tries, it's asked again first.

In `gecko` mode, the client is told of each message that's lost while the agent runs, with the notification `_skink/memory` and `{"memorySaveFailed": true}`: one that was given up, that the service failed on twice or couldn't store, that was the oldest of more than 100 waiting, or whose account was left before its AI was asked. It doesn't say which. One that was given up counts as lost even if the service did what it asked to forget: no AI has judged the rest of it. So is one that was typed more than a week ago, once for all of those. Nobody is told of a late fact that's lost, because the service gives the same answer when there was nothing to lose, nor of a message over 4,000 characters, which is never sent.

Everything the person types, and every change they make to their list, has a place in line. The service takes a message that comes after something newer as the person saying it again, which would undo a later correction or "Forget …". So such a message is sent with `late: true`, and the service saves it as of when it was typed: it replaces only what's older, and anything newer wins over it. If the person has asked since to forget what it says, it stays hidden from the start: it never shows in their list, so it can't be restored there, only said again. A service from before that only does what a late message asks to forget, and loses a late fact or correction, so an app ships with a service that keeps them before it asks for several tasks.

Try again on a message that failed without an answer or a step isn't the person saying it again. The retry keeps its own place in line, but its words are sent with the time of the first try and `late: true`, however many retries it took. So a correction or "Forget …" since then stands, and nothing says that the retried words weren't kept. Typing the words again does count as saying them again. After a restart, or once the task has been loaded again (`session/load`), the time comes from the task log, which has it to the millisecond for a message that was to be remembered. For one from before that was logged, it has only the second. So if something else was said or forgotten just before that first try, in the same second, it counts as newer then, and what the retry says of it can stay hidden. The retry's own line in the log has the first try's time too, so this also holds if Skink closes before it's saved. A retry that [isn't matched to its failed try](tasks.md#archiving-and-retrying), for example because that one had begun to answer, is saved as a new message.

Every message and `memory_edit` carries the time it came, to the millisecond, and no two have the same. Late are a message that was still being answered when the list changed, one that waited while something said to another AI was saved, one whose AI took more than ten seconds to say what to keep while something newer waited, and one that may have been stored already, because it was stopped after its AI had answered or the service ended.

## What was typed before Skink closed

Skink can close, or crash, before a message is saved. So with memory on, a typed message's `turn_start` in the [task's log](task-records.md) has `memory`: the random `id` the service knows it by, and when it came. The log already had its words. Once the service has saved it, or it's given up, a `memory_done` line with that `id` follows. The `turn_end` of a turn that the person stopped, that failed, or that said nothing to remember has `memory: false` instead.

The agent reads the logs as it starts, and sends what has neither, oldest first and as `late`, with the time it was typed. That includes a message whose answer was cut off by closing. The service does nothing about an `id` it has finished with, so a message is saved once however Skink closed. The first question waits for these, as for anything typed while the service starts.

- Each goes only to the account it was said to, once that account is used again and to the model then chosen there, or to the model on this computer. An online AI without an account can't be told from another at the same address, so its messages wait for the model on this computer.
- After seven days it's given up, and the client is told. The service forgets an `id` after eight.
- Deleting a task drops what it has waiting, and so does turning memory off. Leaving an account gives up what waits for it.
- Only a message whose words had reached its AI is sent, which a `sent` line in the log says. One that was still waiting its turn isn't, nor an address that Skink was only opening, nor one in a log from before this.
- After a power cut, the end of a log can be missing.

## Settings requests

The client's own calls wait in the same line, with map and site tool calls ahead of the rest.

`memory_list`, `memory_edit`, `memory_forget` and `memory_restore` (see `skink-memory`'s `CONTRACT.md`) are for the person's own list of what Skink remembers: they work without a loaded model, and no AI is ever offered them. `memory_edit` asks the AI in use whether the new words tell a password, so it can take as long as that AI does. Without an answer the words are saved unchecked, and an online AI isn't given them.

For `memory_edit` and `memory_forget`, the window sends the current AI in `_skink/memory`'s top-level `params.route`, just like `_skink/prompt`: `"local"` or a gateway configuration. This applies even if the AI hasn't changed. The route stays with the agent. If it's missing, unavailable or not allowed to use memory, the agent refuses the check rather than asking the AI it started with. The service saves the edit unchecked or forgets without keeping the reason.

`memory_forget` needs no AI for a blank reason. The window must omit `reason` or send a string of at most 300 characters. Older services reject a reason and forget nothing. A service that accepts a reason marks the memory forgotten before asking the AI in use to check it for passwords, codes and card numbers. With an online AI, `checked_only` keeps the service from asking about an unchecked memory.

The reply waits for the check. If the check is skipped, fails or finds a secret, the service replies `forgotten: true, reason_kept: false`. If memory is turned off or the service ends before the reply arrives, the window gets an error even if the mark was already saved.

A runtime too old to have them doesn't name them in `connect`'s answer.

## Connection failures

`connect` is answered once the service works or can't start. Then its error's `data.reason` is `unreadable` if the person's memories are there and can't be read (the service exits with status 3 and changes nothing), or `start` for anything else.

If a running service returns a tool error with `structuredContent.reason` set to `unreadable`, the agent drops that connection and checks again on the next start. Without a runtime, as during its download, there's no reason. After either, each message has the service tried again, but none waits for it. If Gecko gives the agent a runtime path that doesn't exist yet, the model gets the same not-ready note as during startup. The agent can't tell an unfinished download from a failed one; Gecko knows the download state.

## What the person sees

The model is asked to explain once per chat that it couldn't open its memories, and to say it can't save a change whenever asked to remember or forget something. This guides the model, not a check on its reply. It counts as explained only once the reply sent to the person says so in English.

Until then, such as after a browser receipt, the model is asked again. A failure first detected during a save comes after the reply. A message that's stopped before its answer is finished doesn't count. None of this makes the agent busy, and with the local model a message goes first: a save that's being judged stops and starts over after it.

If the service ends with work left, it's started again. Closing the agent or turning memory off ends a start or a save at once, and waiting calls get an error. What isn't saved by then is saved the next time the agent runs, unless memory was turned off.

## Disclosure and history

Hidden context stays out of the transcript. The answer the user saw remains in history. A flag on the turn preserves the disclosure requirement when a chat is reloaded. After recall, an ACP client must answer a fresh `session/request_permission` for each outbound tool call. Only an explicit one-time allow dispatches it. Gecko must acknowledge registration of its disclosure guard before the agent uses recalled context.

[Back to the documentation index](../README.md#documentation)
