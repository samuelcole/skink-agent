# Site guides (on trial)

When the window's `webpane_open` takes `search`, a site the user names can be searched with the site's own search.

With `SKINK_SITE_SUGGESTIONS=1` too, a question that names no site can lead to one the user told Skink about: "What should I make next?" can search their favorite woodworking plan site for something a friend wants. The local model decides in a few short questions (`src/memory/favorites.cpp`). Only memories of what the user typed count, the words are never a whole memory, and the user is asked before anything is opened. Online models never do this.

Skink can remember where a site's own search is, so it can open the results directly. This is off unless the launcher sets `SKINK_SITE_GUIDES=1`. Off, nothing is learned, shown or changed, but a site can still be forgotten.

Only an ACP client can call `skink/site-guides`, never a page or a model:

- `{"action": "search", "site": "https://shop.example", "path": "/search", "key": "q"}` says that a search on that site worked. The reply is `{"kept": true}` or `{"kept": false}`. The client must send no words the person typed. The agent keeps only a public `https` site with a plain path and a plain key, and never says why it refused.
- `{"action": "forget", "site": "https://shop.example"}` removes what's known about the site.

## Settings

In `gecko` mode, Settings has three `_skink/memory` actions for these files. They work during a turn and with learning off, without a provider or memory service. None is a page or model tool.

- `{"action":"site_search_list"}` returns `sites` (up to 50, sorted by origin), `total` (all sites with valid notes) and `more`. Each site has `origin`, `search` (whether a search address is saved) and, if the AI wrote notes, `title` (the first note's). Pass the last origin as `after` for the next page.
- `{"action":"site_search_remove","origin":"https://shop.example"}` deletes that site's file and returns `removed` (false if already absent). This does not rewrite earlier chats.
- `{"action":"site_search_clear"}` deletes every site's file, damaged ones too, and returns `{}`. What a task under way would have learned is dropped as well. The window sends it when the person clears their browsing data.

Forgetting a memory does not change these files. A memory's words that Skink used in a task are kept out of what that task teaches, but a name saved earlier, because the person said it, stays until the site's file is removed.

A site's name, search path or box name can itself contain a word the person typed.

## Storage and use

Guides are in `STORE/site-guides`, one file for each site, shared by every task. A model sees a site's guide when the person's message names the site by its address, or when the site opens. That includes online models. The guide is marked as untrusted hints, and it approves nothing.

If the person only named the site, a search or a page from its guide opens as it is. A page they typed on that site still comes first (see `asTyped`). If the site has no such page (404 or 410), the model is told to open the typed address. If the search fails in any other way and that's the only site they named, the turn ends, so nothing opens another site instead. A search that fails three times in a row is dropped. With `SKINK_SITE_LEARNING=1`, opening one in a chat that used a memory asks first, unless every word in it was typed by the person there.

## Learning how a site works

`SKINK_SITE_LEARNING=1` also has Skink keep how a site was used, and read the site's own guide. This works with one task or several (`severalTasks` in [the protocol](protocol.md)). With several tasks, `SKINK_SITE_AUTHORING=1` allows notes and saved tools only for a task running alone. If another task starts, even briefly, the agent drops the offer on its next check and refuses an outstanding yes. The window must also check before running the tool, since another task can start while the call is on its way. Learning works in `gecko` mode without `SKINK_BROWSER_APPROVALS`, only while memory is on, and only for a message whose `_meta.privateBrowsing` is exactly `false`: a missing or odd value counts as private.

With both `SKINK_SITE_LEARNING=1` and `SKINK_SITE_EPISODES=1`, the new browser window can also send `skink/site-episode` over its own connection. The window checks for an ordinary window and working memory before observing. `start` returns the generation to send back with `learn`, so forgetting a site invalidates unfinished runs. A run has one public HTTPS origin and up to 32 steps: a path without a query, then clicks and typing identified by role and name. A typed value is never accepted, even as an optional field. The same learner marks these steps as done by hand. They start no model turn and give no permission to act.

With `SKINK_BROWSING_MEMORY=1` as well, `skink/site-episode` accepts `observe` with an origin, generation and `observation` containing `chatId`, `at` and `text`. A site-only stay adds `kind: "stay"`, uses local time with offset and must say `Visited <host>.` for that origin. A stay may add `title` only from the front page, up to 120 characters on one line. The agent sends `skink/stay` and, when present, `skink/frontTitle` with the browsing observation to memory. It does not put visits in the guide. A single day's stay isn't recalled. When a matching site is recalled, both local and online AIs are asked to use the site the person names first, otherwise a site they use that fits, and to read the live page. This grants no permission to use the site.

What's learned, in the same file for each site:

- A turn that finished saves the pages it opened and the buttons it used, by name. Nothing is asked of the AI. A search address is saved only when one of its fields held what was typed on that site before the page came, whatever the field is called. A page that was already open isn't what typing led to. The site's own address is kept.
- Nothing is typed into a password box, so nothing from one is learned. Other typed text becomes `{value}` wherever a page shows it the way it was typed, and the rest of the task is kept, as in goose. Text of one or two characters isn't looked for, and `Val` or `Mai`, which are also part of Skink's own `{value}` and `{email}`, only as a whole word: after typing `Mai`, `/maitran` stays. A page that writes it differently isn't caught: after typing `482913`, a button called "Code 482-913" is saved, and after "Ana Marlowe", so is `/AnaMarlowe`. Nor is a password or code the person only said, if a button has it, or the rest of a typed text once its long number is `{id}`. Whether that's enough has to be decided before site learning is turned on. If a memory, or a long part of one, is in a name, nothing from that task is saved for that site. An ordinary word that a longer search or a memory shares with the site, such as `events`, can stay. Numbers and ids in addresses become `{n}`, and what the page's title says it's about becomes `{name}`. The name of a link or anything else that isn't a control is left out (`{link}`).
- A word the person only said stays in the first part of an address and in the name of a button or a box, as in goose: asking about an event keeps `/events`, and "write to Marlowe" can keep `/marlowe`. Elsewhere, as in `/team/marlowe` or a tab's name, it's left out until the same steps work in a task where nobody said it. Typing the word in a later task blanks it there, but what was saved before stays, as in goose. There's no list of harmless words. The rule is the same whether or not the person is signed in.
- A word they said also stays in a later part of an address if the site itself publishes it, in its `/llms.txt` or in the page's own menus. That holds only for a word already in the address. The window sends the menus' text as `_meta.skink.navigation` beside the result of opening or reading a page. It's compared in memory during that turn, and never saved, logged, shown to the AI or sent on. The window must leave out menus in the page's header, where a site can greet the person by name, and send none from a private window.
- A site's own tool that ran is one of the steps, by name only. Tools alone teach nothing, since they aren't steps that another task can repeat.
- A turn that failed, was stopped or refused, ended on a page step that didn't work, used a linked service, met a bot check, was taken over, or opened an address that only a memory named teaches nothing. One the person also wrote in this chat is theirs. Nor does a site that only a memory named.

With several tasks, Skink skips the question if another task was running when this one started, another message arrived, or the AI is busy. It gives up if anyone needs the AI during the question. The steps are already saved, and a later visit can try again.

The question uses the same AI and account as the answer. With several tasks, the window remembers which accounts it gave the agent even after a turn ends. When it sends `_skink/leave`, the agent stops that account's question and discards a late reply. Leaving another account doesn't stop it. This can't recall words already sent. A client that doesn't send `_skink/leave` can still miss a sign-out just after a chat's answer.

With `SKINK_SITE_AUTHORING=1` as well, the AI may also write a note. It does nothing alone. The second time the same steps work, the same AI is asked once, after the task has ended, for what the steps don't show. Nothing is added to the finished task. It has 10 seconds, and a new message, Stop or quitting ends it, with nothing saved but the steps. It sees the person's message, the steps that worked and what that site's own pages returned in that turn, taken before Skink adds anything to a result. It doesn't see its other calls, its answer, any page's tools, Skink's notes or the site's `/llms.txt`. The note is written in English, and is refused if it holds a word the person said, unless the site's steps showed it in a task where nobody did. It can't call a tool then. Its words can only become a topic of the guide, after the same checks.

The shape follows WebMCP's proposed site guides (webmcp#340), with Skink's own fields under `x-skink`.

When a page opens, the agent asks the window's pages server for the site's `/llms.txt` with the method `skink/site_file` and `{"origin": "https://example.org", "path": "/llms.txt"}`. It isn't a tool, so no model is offered it. The window answers `{"origin", "text"}`, or `{}` if there's none. It must fetch only while that site is the open page's, without cookies, without following a redirect, and never from a private address. The agent ignores an answer for another origin or over 1 MB. The text is shown as the site's own, inside a frame it can't close, and stays in memory for that chat only. A long one is split into parts and listed, never cut.

With a guide to load, the model gets `webpane_guide_read`: a saved `topic` or `workflow` by name, or a `link`. Only `/llms.txt` and links written in it, on the same site, can be loaded, so a model can't send words of its own in an address.

For local diagnosis, `SKINK_AUTHORING_DIAGNOSTICS=1` writes fixed reason codes to standard error, such as `site-authoring: tool-body`, `topic-private`, `deadline` or `cancelled`. It does not log the site, the reply or the rejected words.

## Tools Skink writes for a site

With `SKINK_SITE_AUTHORING=1` beside `SKINK_SITE_LEARNING=1`, the question after the second success, which comes once the task has ended, can also be answered with a tool: `pages__webpane_tool_save` is the only tool that can be called then, at most twice, and the reply to a refused one says why. It's offered only once, instead of a note, and only for the open site. Nothing is run when it's saved. The agent asks for a function body, not a whole function. It rejects a leading anonymous function declaration or a bare arrow with zero or one plain parameter, so the AI can correct it. This is not a JavaScript parser or a check that the code works. Nothing is added to the finished task. Without that setting, no tool is asked for, and one saved earlier is never offered, named or run.

A tool is a WebMCP definition (`name`, `description`, `inputSchema`) with `code`, the body of an async JavaScript function of `input`, and the AI's own word on `readsOnly` and `destructive`, which decides nothing. It's checked for what the person said or typed, and what a memory holds. A number of four digits or more, such as a card number, code, phone number or date, is refused however it's spaced or punctuated in the tool. So is one typed part by part into neighboring boxes. One of four or five digits isn't looked for inside a longer number, or in a word such as `shop1800`. A word of one or two characters isn't looked for: `in` and `if` are in most code. A date written in another order, a number spelled out in words or in another script's digits, one with an escape such as `\n` inside it, and one the code puts together as it runs aren't caught. Nor is one from a later message once a chat has held 5,000 numbers. Nor is a number or name that only the page showed: those the AI is told to take as input. Tools are in `STORE/site-guides`, in a `.tools` file beside the site's notes. A site has 12 at most, and a 13th is refused.

The agent never runs one. It offers them only if the window's pages server says it can, with `_meta.skink.savedTools: true` in its `tools/list` reply, and only on a public site where this chat's level lets Skink act. They join the site's own list as `<host>_page__<name>`, marked as made by Skink. The site's guide names them under the same conditions. If the level is lowered in the middle of a message, the AI is sent neither the tools nor their names from then on. A tool of the site's own with the same name wins.

**Every run asks first**, whatever the site's level, and shows the exact input. A memory can't go into the input. After a yes, the agent checks again that the tool is still saved unchanged and that Skink may still act there. If not, it doesn't run. Both `session/request_permission` and `tools/call` carry `_meta.skink.savedTool`: `{origin, name, description, code, inputSchema, readsOnly, destructive, revision}`. The window must run exactly that code, only while that origin is open, and return its result as the site's data. When the tool itself failed, the window returns `isError` with `structuredContent.skink: "saved_tool_failed"`. After three of those in a row it isn't offered again.

[Back to the documentation index](../README.md#documentation)
