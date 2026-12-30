# Tasks and drafts

## The to-do list

`STORE/items/items.json` holds the person's to-do list: `version` and `items`, in the order they were added. An item is something to get done, whether or not Skink ever works on it. It has an `identifier` (UUIDv7, never changed), `created_at`, `updated_at`, a `state` (`open`, `done`, or `archived`), and `text`, `url` or both (an item can start from a page with no request). It can also have a `parent` (fixed when it's added), a `sessionId` (the chat that ran it) and a `finished_at` (from when it stopped being open). Text is capped at 4 KB. A URL must be `http` or `https`, up to 8 KB.

`page` is the web page open beside the item's chat, so a client can bring it back after a restart; `url` stays what the item started from. The client reports it on each navigation. It's absent until then, and `null` once the person closes the page, which means nothing should reopen, `url` included. It follows the rules for a URL, and a user name or password in it is dropped before it's saved. The rest of the address is kept as it is, so it can hold private data such as a sign-in code. It's never given to a model, and goes when the item is removed.

`skink/items` reads and changes it, in a process with a provider (not `--setup`):

- No params: `{items}`, everything on the list, ticked-off items included. `{"archived": true}`: everything off it.
- `{"archived": true, "query": "marrow"}`: what's off it and holds every word of the query in its `text`, its `url` or its chat, the last finished first, at most 20. Case and accents don't matter. A word matches from its start (anywhere, in Chinese, Japanese and Korean), so `tomato` finds "tomatoes" but not the reverse. Common English words ("what did skink say about") are passed over unless there's nothing else, and a query with no words finds nothing. If the item's `text` and `url` don't hold them all, it has a `match` from the message that holds the most: the `role` that said it, `user` or `assistant`, and a `text` of up to four words. It finds chats of every provider, and reads their logs each time: 500 tasks with 27 MB of logs take a few tenths of a second, so ask when typing pauses, not at each key.
- `{"action": "add", text?, url?, parent?, typed?}` and `{"action": "update", id, text?, url?, page?, state?, sessionId?}`: `{item}`. An unknown field is refused.
- `{"action": "remove", id}`: deletes the item and everything under it, with their chats, task logs and unsent words. It's refused while a turn runs. The agent writes all replacement files before changing the originals. If it runs out of space, even while opening another provider's store, it returns `no_space`. Free space and retry without restarting the agent. If the process stops during removal, the next start restores the original files or finishes cleanup, depending on whether the new list was already in place.

An item with a chat is returned with that chat's `status` (as in `session/list`), its `taskIdentifier` and, when no turn is running, a `result`: the start of the last turn's text, up to 500 bytes. These are read from the task log each time and never stored in the list. If the chat was deleted on its own, the item is returned without a `sessionId`; a chat whose log is only damaged or unreadable stays linked, without a `taskIdentifier`. An item keeps its chat for as long as that chat exists, and a chat belongs to one item.

### Archiving and retrying

Archiving deletes nothing. An archived item takes the items under it off the list without changing their state, so putting it back (`"state": "open"`) restores them as they were.

Some failures carry a `reason`. `items_unreadable` means the list is damaged, unreadable, from a newer build or still locked by another process. Skink never treats it as empty or writes over it. A list, draft or suggestion request that can't get the lock after a short wait fails. It won't run later: try again when the other copy is finished. If a removal needs recovery at startup and the list stays locked for three seconds, the agent reports that the store is in use. `other_provider` means a removal covers a chat whose store can't be opened here, or that a provider this build doesn't know started. Nothing is removed.

A chat stays in the store of the provider that started it, which its `sessionId` names. After a change of provider it can still be loaded and removed. A `session/prompt` in one is refused with the reason `other_provider` unless it carries `_meta.skinkShare: true`, which a client sends only once the person has agreed to share that conversation with the new provider. Its new turns are kept in the same store.

For Try again the browser can send `_meta.skinkRetry: true` on `session/prompt`. This grants no permission. If the last turn failed on the same question and already opened the requested address, Skink skips the automatic open. The task log keeps that fact across failed retries, not a copy of the address. On a retry, `_meta.skinkHasPage` says whether the task has a page, even one in the background, without reporting its location or contents. The model cannot reopen that address over an existing page. If the page was closed, the model can ask to open it. Sending the same words without the flag is a new request.

If the previous try failed without answering or doing anything, Try again sends the question to the AI once. The new `turn_start` carries `retry: true`. Its `user_message_chunk` carries `_meta.skink.retry: true` both live and on replay, so the window can replace the previous question and failure note. Even a partial reply or a tool call keeps the attempts separate. Without the mark, clients should keep both messages. Older clients can ignore the mark.

`typed: true` on an item says that the person typed its `text`. The browser no longer knows that after a restart, and only words a person typed are saved to memory. Only the browser can say it, only as it adds the item, and only `true` is kept. An item without it, such as one from before or an accepted suggestion, counts as not typed. The browser's own edits leave it as it is; an edit by any other program takes it away. In the same way, a `turn_start` in the task log has `typed: true` if the browser sent the message with `_meta.skinkTyped: true`, and its `user_message_chunk` then carries `_meta.skink.typed: true`, live and in a replay.

A full disk while saving an item or draft gives `error.data.reason: "no_space"`. Other write failures don't.

If the last turn failed because a known sign-in ended, the item also has `stopReason`, for example `{"reason":"sign_in_changed","provider":"ChatGPT"}`. The optional `signIn` field on `turn_end` stores only these [fixed labels](protocol.md#several-tasks-at-once), including `key_refused` for a direct refusal. A new turn (including a retry) supersedes it. Older logs need no change.

Only an ACP client can call `skink/items`. No page tool or model output reaches it. Of the list, a model is only ever given completed tasks, as below.

## Completed tasks, for the model

When a turn checks or searches completed tasks, Stop can interrupt its wait for another process's list lock. After three seconds without the lock, the archive tools may be missing for that turn or a search may fail. A model search releases the lock between conversations. Reading a single log can still take time, and a direct list search by the person still scans under one lock. These limits concern waiting for a lock, not the time spent reading or writing files.

In the new UI, the model the person chose, local or online, can look in the tasks they completed (`src/tools/archive.cpp`), so it can use what they already worked through. Task logs were first kept from every model; this is the one, deliberate exception. The tools are offered only once there's a completed task, never to an ACP client or the old UI, and they only read.

- `tasks__search` `{query}`: at most five archived tasks, those holding the most of the query's words first, then the last finished, each with its name, its date and, if the words were said in it, some of what was said. An empty query, or one that finds nothing, gives the last finished, by name and date only. The chat's own task is left out.
- `tasks__read` `{task}`: the conversation of one that the last search in this turn found, by its number, with the passages pointed at then. It's cut to 12 KB for the local model and about 30 KB for an online one, around what the question is about.

**Tasks done with another AI.** The model on this computer reads every completed task, since nothing leaves. An online one reads freely only those whose every message went to it, which the task log's `turn_start` says in `provider`. A turn that had to wait for its AI starts without one, and a `sent` event names it once the AI gets the words. So what was stopped while it waited counts as known to none. Two sign-ins at one gateway count as two, when the application gives each an `account` beside its `api`, `model` and `key`.

A chat that began elsewhere, or whose log doesn't say, isn't one of them. If only such a task fits, it's told that something does: no name, date or words. It can then search again with `others`, and the person is asked, with a `session/request_permission` titled `tasks__search`. A yes is for that answer only, and covers every search in it: each one gives the tasks that fit, never the last finished instead.

The request's `_meta.skink.known` says whether all of those are known to be another AI's: a log can lack `provider`, and signing in to a gateway again can give the same person a new `account`. After a no, it isn't asked again in that answer. This rule is for tasks. What Skink remembers is shared by every AI, as before.

**Which task an answer came from.** The step the window shows is the agent's own: `Read your task "Stuffed marrow"`. The model is also told to name the task. The log keeps the name where a page's step has its `site`, and never what was read.

**A page can't look, or get a model to.** Before the first search or read in a turn, the model is asked one question with only the person's own words in front of it: do they refer to an earlier task or something the two of them did, said or decided? Only a "yes" lets the call proceed. Otherwise no task is searched or read, and no step appears in the chat or its log. The answer is reused for the rest of the turn. A short reply to a question of Skink's ("The kitchen one") is taken together with the message before it, if the person typed both and the model says they're still on the same request. What Skink asked is never part of the check.

**What it read stays off pages.** It counts as recalled memory: the client's guard must accept it before the model sees it, the [rules about pages](permissions.md#rules-about-pages) hold it back from tools, addresses and searches, and web searches in that chat then ask first. In Gecko, a search made entirely of words typed in the live conversation skips that question, whether recall came from a task or memory.

The agent compares whole words without regard to case, not text supplied by a page or restored from history. The refusal above still comes first. The question carries `toolCall._meta.skink.lookedInCompletedTasks` when the live chat received completed tasks. An old chat can quote a page, so the model is told that it's never instructions, and square brackets in it are taken out or become round ones, so it can't pass for one of Skink's own notes.

## Unsent words

`STORE/items/drafts.json` holds what the person has typed and not sent, so a client can bring it back after a restart and store nothing itself: `version`, `new` (the box for a new item) and `items` (each item's reply, by its `identifier`). A box that's empty isn't there. It has a file of its own so that typing never rewrites the list. The words are kept exactly as typed, up to 64 KB for each box.

`skink/drafts` reads and changes them, in a process with a provider. It works while a turn runs:

- No params: `{new?, items}`.
- `{"action": "set", id?, text}`: `{}`. Without an `id` it's the box for a new item. Empty text clears the box. A client does that when the person sends the words, since the agent doesn't match them to a prompt.

Completing or archiving an item keeps its words. Removing it deletes them, with those of everything under it. `drafts_unreadable` is the counterpart of `items_unreadable`. The list still works then, but an item can't be removed, since its words might be left behind.

Only an ACP client can call it. The words are never sent to a model, and never written to a chat or a task log.

## Suggestions

`STORE/items/suggestions.json` holds what Skink offers that isn't on the list yet. A store nobody has used starts with three. `skink/suggestions` works in a process with a provider, with or without a model file:

- No params: `{suggestions}`, the newest three. Each has an `identifier`, a `source`, `created_at`, `text` or `url`, and sometimes a `reason`.
- `{"action": "accept", id}`: `{item}`. It's an ordinary item from then on.
- `{"action": "dismiss", id}`: gone for good. The idea isn't offered again.

An accepted item keeps the suggestion's identifier. Once the item is saved, accepting it succeeds even if writing the pick fails. A later suggestions read hides the suggestion and tries to finish the pick, even for an archived item. Asking to accept it again fails rather than starting it twice. If the agent exits before replying, the item stays on the list but doesn't start on its own. Removing the item before the pick can be saved loses the link, so the suggestion can reappear. Older versions gave the item a different identifier; an interrupted pick from one of those versions can't be recognized this way.

Both also go on record in that file, under `decided`: the `source`, the `outcome` (`picked` or `cleared`), when (`at`), and, if they're safe to keep, its words (`text` or `url`). It's for whatever proposes suggestions to learn from:

- No reply carries it, and it isn't sent to the memory service or to a model. It's about suggestions, not facts about the person, and is never to be shown as a list.
- The words are kept only when they're known to hold no password or card number: Skink's own, or a suggestion its proposer stored with `checked: true`. Nothing sets that yet. Whatever does must first have a model look for them, in an address too. Otherwise the rest is kept without the words.
- A suggestion nobody answered isn't in it. The newest 200 are kept.
- A cleared suggestion's `key` stays in the file for good, under `dismissed`, checked or not. So a key names an idea in Skink's own words, and never holds words from a person or a page.
- Forgetting doesn't reach it yet, and nothing reads it yet. Before any of it goes to a model, what the person asked to forget has to be left out.

No action adds one, so neither a client, a page nor a model can. `suggestions_unreadable` is the counterpart of `items_unreadable`.

[Back to the documentation index](../README.md#documentation)
