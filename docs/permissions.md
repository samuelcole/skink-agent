# Page permissions and approvals

## Rules about pages

The agent enforces these itself, whichever client is connected, before it asks for any permission. An approval can't override them.

- **Memory stays away from pages.** A call is refused when the part that leaves the computer holds recalled text: the whole of a memory of 12 to 31 characters, or any 32 characters in a row of a longer one, in any case, spacing, accents or URL encoding. That covers page tools, linked sites, addresses, the words for a site's own search and `web_search`. Words the user typed in the same chat are theirs to send. So is the address of a page a memory names, without anything added. After a restart the recalled text is gone, so the saved answers that may repeat it are checked instead. Shorter memories aren't checked, since text like "Paris" is common in calls that have nothing to do with memory. A paraphrase or a shorter part isn't caught either, nor is a memory split across arguments.
- **A bot check goes to the person.** Some checks finish on their own. If the check shows in the address or title the browser provides through `tools/list`, Skink waits up to ten seconds, watching only that information. It never interacts with the check or reloads the page. Stop interrupts the wait. If two reports half a second apart show the same new page without a check, Skink asks the model to read it. Otherwise the turn ends and the user is asked to solve the check. A page without a title doesn't count as a new page. A check visible only in the URL query goes straight to the person: the browser omits queries from these reports. A check after a page action also goes straight to the person, since the action may already have worked.
  - If the page opens on a check that needs the person, the step says which site opened, even after reopening the task. That doesn't mean the check passed. If the site returned an HTTP error, Skink marks that open in the task log without changing its HTTP result. Older logs lack the mark, so an HTTP error there still shows a failed open.
  - A changed page isn't proof of success. If the check returned an HTTP error before the page changed, the task still records a failed open but shows “The page changed” in the step list, even after reopening the task. A direct open reports HTTP errors, but these reports and a subsequent read don't give the new HTTP status. The model gets what the page says, which may be an error message. A check with an ordinary address and title can go unrecognized.
  - Tools that act on the page stay refused until a normal page tool reports a page without a check, or the agent restarts. Tools a site offers through its own server never touch the page, so they still run.
- **What's saved about a site holds nothing about the user.** `map_put` replaces account numbers, email addresses, long ids and anything typed with `{id}`, `{email}` or `{value}`, and does the same to words the user said that appear in an address below its first level, there and in the map's names and text. A query parameter's name keeps such words. Entries that haven't changed since the last save keep them too, along with single words the user typed, so one chat doesn't wear away what others learned. Typed phrases and numbers are still replaced in them, even where they were the site's own. Values typed into pages are remembered only until the agent exits. `site_tool_put` refuses a tool whose code or schema holds an email address or typed text, with the `reason` `personal_details`. The caller names the chat in `skink/provenance`, and can list words the site itself publishes in `_meta["skink/siteWords"]` so they stay.

A remembered visit names a site. Its address alone can trigger that refusal when the AI tries to open a result there. With browsing memory on, if the AI gave just a URL and the current outline shows one matching link, Skink can ask to press it instead. The window must still find that exact link on a page of the same origin. It checks the link’s address, not what the page’s own scripts may do when it is pressed.

The press needs its own yes even at “Do it for me”, and the usual checks again before acting. “You drive” still prevents the press. The question says which link Skink wants to open and keeps the browser’s warnings about forms, sensitive fields and steps it couldn't check. A click the AI called uncertain still gets the uncertainty warning. The proposed URL is never opened directly. Otherwise the refusal tells the AI to use the site's own search or a visible link without sending private details.

A Gecko client marks a message the user typed with `_meta.skinkTyped`. Without the mark, its words may not go to a page if they match a memory.

## Portable site permissions

Keep `STORE/permissions/grants.json` with Skink when moving machines. Providers and ACP clients using that store share explicit site access, site defaults and tool approvals. Per-chat control, temporary access and user gestures stay with the client. A grant does not connect a new service or transfer sign-in state.

Settings clients use a short-lived `skink-agent acp --setup STORE` process. Send one JSON-RPC `skink/permissions` request with empty params to read the version, revision, access list, acting preferences and tool grants. To save a user decision, send the latest revision and the changed sections in a new process. Stale revisions fail. Never expose the settings channel as a model tool.

An ACP client's trusted pages host can attach `_meta.skink` with `origin` (canonical HTTP(S) origin), `tool` (original tool name), and `documentBound: true` to a listed page tool. The host must derive these from the live document and reject calls after navigation or tool replacement. Never forward these values from page input. The agent requires durable site access. Read-only tools can then run, except in Gecko's new UI, where every use asks. Routine actions also require an explicit site default or a grant matching the exact description, schema and annotations. Other calls still ask. Gecko uses the same store and applies the live document, sensitivity, takeover and session checks in its own approval UI.

A saved limit below acting level 3 prevents site actions even if an ACP client would approve them. Removing persistent site access clears page tool approvals for that origin. Recalled memory retains its separate disclosure check.

## Approval timeouts

A tool's permission request waits up to 90 seconds for an answer before closing with outcome `expired` (see [Task records](task-records.md)). `SKINK_TEST_PERMISSION_SECONDS` overrides that wait, the same way `SKINK_TEST_IDLE_SECONDS` overrides the local model's [idle-unload timeout](local-model.md#local-memory-limits-and-backoff); test-only.

## Clicking and typing on pages

In Gecko's new window the agent decides whether `webpane_act` and `set_site_level` run. The old window (`SKINK_BROWSER_APPROVALS=1`) and plain ACP clients ask for themselves, and nothing here applies to them.

How far Skink may go on a site has three levels: `guide` (it shows people where, and never acts), `act_with_ok` (every batch asks) and `act_on_own` (it acts, and each step is reported). Those names are for models. People read "You drive", "Ask me first" and "Do it for me". The person's limit is `ceiling` in `grants.json`, overall or per origin.

A site starts at `act_with_ok`, or lower if the limit is; `useAsDefault: true` on a site starts it at its limit. A setting that's missing or makes no sense counts as `act_with_ok`, and settings that can't be read stop every action. A site's own tools read it the same way, so a tool the person already approved still runs where a nonsense limit used to refuse it.

`set_site_level` moves within the limit for one chat and one site. Moving up asks first unless `askBeforeRaising` is `false` or the site starts at `act_on_own`. When the person changes a site's settings, the new ones replace whatever level a chat had there. Nothing a page or a model says can raise the limit.

Even at `act_on_own` an action asks if it isn't declared harmless (`effect` is anything but `none`) or types a line break. Plain typing that the model is only `unsure` about is the exception: it goes ahead, because sending still asks. It also asks if a click, or pressing Enter or Space, would send a `POST` form, is in a form or on a page with password, card or payment fields, or couldn't be checked.

Skink never types into a password or card field, or presses a key that would change one (Space, Backspace, Delete or an arrow, which moves a list), at any level: a batch that would is sent back, and the user fills it in. That's for now, and `neverTypes()` in `src/tools/page_actions.cpp` is the one place that decides it.

The model can say what an action will do in `happens`, before it picks `effect`. When the effect is `unsure`, the question carries that as `agent.guess`, on one line. It's the model's own text, which a page can influence, so the window shows it as plain text, labeled as a guess, and it never changes whether the action asks.

When the local AI's check says a proposed step doesn't fit the request, Skink asks about that exact control instead of refusing. It asks separately even at `act_on_own`, and an earlier yes never covers it. Allow once lets only that step go ahead; Deny or no answer leaves it undone.

An action that always asks never shares a yes, at either level. A list ends before it, it gets a question of its own, and a no ends the batch. After a yes it runs, and the actions behind it are handed back to the model, which has to look at the page again before proposing them.

If the person says no when Skink asks to go further on a site, the agent remembers it for that site in that chat and refuses to ask again, until they change that site's setting themselves or the agent restarts. A question that ran out of time isn't a no.

A button that acts only through a page's script looks like any other, so nothing but the model's word says it's harmless. A small model called a "Remove" button harmless and took a listing down. So before a press that nobody would be asked about, and before a press shares a question with others, the agent asks the model about that button alone (`surelyHarmless()`): its name, the words around it and what the person asked for. Anything but a plain no, or no answer within 20 seconds, counts as `unsure`. This can still miss one, which is an accepted risk at `act_on_own`. At `act_with_ok` every action is in a question anyway.

The window supplies the facts. Before deciding, the agent calls `webpane_targets` with the batch's `refs`; it's never offered to a model. Neither is `webpane_tool_run` in this window: a site's saved code doesn't go by these levels yet. The answer's `structuredContent` has the live page's `origin`, a `document` ID that changes whenever the page does, and `targets`, one for each ref: `role`, `name`, `under`, `secret` (`false`, or `true` for a password or card field), and `clickAlwaysAsks` and `enterAlwaysAsks` (`false`, `"form"` or `"sensitive"`), or `null` if the ref names nothing now.

If several things to press share its name, `alike` says how many, `nth` which one it is and `near` the words in its row. `goes` is where a link leads, only for comparing. Beside `targets`, `empty` lists the boxes next to each button with nothing in them, and `around` the words near it. Without a usable answer nothing is done. The question's `toolCall._meta.skink.ask` keeps apart what the `browser` found, the `page`'s own words and what the `agent` says.

Steps then go to `webpane_act` one at a time, with `_meta.skink` holding `origin`, `document`, `approved` (true only for an action that had its own question) and `expect`, which is the window's own answer for that ref, unchanged. At the moment it acts, the window must check that the page is still `origin` and `document`, describe the element again, compare every field with `expect` (`under` and both always-asks fields included), and refuse the step if anything differs, whether or not it was approved: a page can turn a harmless form into a payment while the question is up. It must also refuse one that has to ask when `approved` is `false`. It answers with `structuredContent`: `{"ok": true}`, or `{"ok": false, "reason": …}`.

The agent also looks again just before each step, and the limit is read again, and the first step that doesn't happen ends the batch. An answer with `structuredContent.skink` goes to the model as it is, followed by the steps already done. The new level a `set_site_level` call reports in `_meta.skink.level` is live only: the task record doesn't keep it.

A question about a button can say the task already pressed it. The agent keeps a bounded, in-memory record only after a confirmed click. It matches the browser's opaque page key and the control's name and context, not snapshot refs or row order. For a button that is the only one with its name, match only if its main section or page body fits uncut and contains something that distinguishes it. The browser returns opaque keys for the page and that context privately with the target lookup and successful click; the agent sends only a per-step flag in a question it would already ask. The record and key go neither to a model nor to the task log. If the match is unclear or the agent has restarted, the ordinary question remains. Nothing about when to ask or what a yes covers changes.

**A Deny lasts.** When the person presses Deny on a question about pressing a button or another control, the agent remembers each one in that question for the rest of the task, in memory only. If the local model tries one again after a later message, the agent first asks the model whether that message asks for it after all (`stillDenied()`). A no means no question and no press: the model is told which one and why, and answers the message. If the person asked for something to be done and nothing was, Skink says itself what it held back. Anything else brings the question back, always on its own, and never the press without a yes, even at `act_on_own`. A new question that the button would help with isn't asking for it. A yes forgets the Deny. No answer in time, or a message instead of an answer, isn't one.

It's the same control if its role, name, heading and the words beside it are, and its row if several share its name, at the same address (the browser's page key, or the same document from a window that sends none). That's looser than the match for a press already done, because a mistake here only leaves out a question. One of several with the same name and nothing readable in its row can't be told apart, so it's asked about again. So is one with words beside it that change by themselves, such as a clock. The agent keeps the last 64. Online models aren't held to this yet: they get the question as before, though a Deny given while one was answering counts once the local model answers.

### Reporting what happened

What the agent knows, it says itself instead of leaving it to the model:

- **Each step has a line in the chat**, in `_meta.skink.steps` on `tool_call_update`: `{"text", "status"}`, with status `completed`, `failed` or `skipped`. It names what was pressed, never what was typed. The whole list is sent each time, and again on replay.
- **When the page looks the same after a press**, the answer ends with what Skink pressed and says it couldn't see a change. The local model judges which sentences answer a separate question, such as which item costs least. Only those go before the notice. It can misjudge a sentence, especially one that also describes the press.
- **Steps that weren't reached** are repeated to the model with its next look at the page, and if it stops there the answer ends with "Not done yet: …".
- **Pressing to find an answer.** The local model is told it may press one button or link to answer a question only if a page is open when the message comes and its site is at `act_with_ok`, over http as well as https, where every press asks. It can't reliably tell a question from a request, so nothing rests on that: after this note no press in the message goes unasked. Ordinary presses sent as one list share one question that names each, as they do anywhere at `act_with_ok`. A step that always asks still gets its own question. That holds on another site and at a higher level too. From the person's next message on, the site's own level decides, also after a retry or a hand-back. Everywhere else it's still told to press nothing for a question.
- **A box left empty beside a button** is told to the model once, before the press, and shown in the question. Whether it matters is for them to judge.
- **A password, code or card field** is named as the person's to fill in.
- **Text to be typed** loses every character that nobody can see, so it's what the question showed.

A person can write instead of answering. The window sends `deny` with `_meta.skink.replied: true`: nothing is done, the turn ends without a word, and their message comes next. It's never a yes, and never remembered as a no.

If the person uses the page partway through a `webpane_act` call, the agent leaves the remaining steps to them without answering from the old snapshot. Hand back, or a typed request the local model recognizes as continuing that action, requires a new snapshot. If that read fails, the turn stops. The agent doesn't replay the action: the model proposes the next step, which goes by the site's limit again.

If the model answers after Hand back without trying a step, the agent says what it didn't do. It names up to three controls and counts the rest, without quoting what it was going to type. If it knows no names, it adds nothing. A smaller retry that never reaches the page doesn't replace the original list. If the model defers a different control, the answer also lists it under `Not done yet`, sharing the three-name limit.

The notice survives switching tasks and taking the page again. Stopping at an approval question keeps Hand back available, even after a restart. If an earlier step ran before that question, the new offer covers only the steps that haven't run. Refusing or letting the question expire ends that offer. The notice itself needs the original control names, so it stays in memory and isn't added after a restart.

When a lookup leaves a page to the person, it can still answer from what it read. No later call in that same reply can press, type, highlight, open a page, change the site's limit or run a site tool. Even if the person approves a search in between, the agent checks with the window before treating the page as handed back.

[Back to the documentation index](../README.md#documentation)
