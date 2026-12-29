# Site guides (on trial)

When the window's `webpane_open` takes `search`, a site the user names can be searched with the site's own search.

With `SKINK_SITE_SUGGESTIONS=1` too, a question that names no site can lead to one the user told Skink about: "What should I make next?" can search their favorite woodworking plan site for something a friend wants. The local model decides in a few short questions (`src/memory/favorites.cpp`). Only memories of what the user typed count, the words are never a whole memory, and the user is asked before anything is opened. Online models never do this.

Skink can remember where a site's own search is, so it can open the results directly. This is off unless the launcher sets `SKINK_SITE_GUIDES=1`. Off, nothing is learned, shown or changed, but a site can still be forgotten.

Only an ACP client can call `skink/site-guides`, never a page or a model:

- `{"action": "search", "site": "https://shop.example", "path": "/search", "key": "q"}` says that a search on that site worked. The reply is `{"kept": true}` or `{"kept": false}`. The client must send no words the person typed. The agent keeps only a public `https` site with a plain path and a plain key, and never says why it refused.
- `{"action": "forget", "site": "https://shop.example"}` removes what's known about the site.

## Settings

In `gecko` mode, Settings has two `_skink/memory` actions for these files. They work during a turn and with learning off, without a provider or memory service. Neither is a page or model tool.

- `{"action":"site_search_list"}` returns `sites` (up to 50 objects with just `origin`, sorted by origin), `total` (all sites with valid notes) and `more`. Pass the last origin as `after` for the next page.
- `{"action":"site_search_remove","origin":"https://shop.example"}` deletes that site's file and returns `removed` (false if already absent). This does not rewrite earlier chats.

A site's name, search path or box name can itself contain a word the person typed.

## Storage and use

Guides are in `STORE/site-guides`, one file for each site, shared by every task. A model sees a site's guide when the person's message names the site by its address, or when the site opens. That includes online models. The guide is marked as untrusted hints, and it approves nothing.

If the person only named the site, a search from its guide opens as it is. A page they typed on that site still comes first (see `asTyped`). If the site has no such page (404 or 410), the model is told to open the typed address. If the search fails in any other way and that's the only site they named, the turn ends, so nothing opens another site instead. A search that fails three times in a row is dropped.

[Back to the documentation index](../README.md#documentation)
