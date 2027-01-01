# Preferences and file storage

## Preferences

Agent-held UI preferences live in `STORE/preferences/preferences.json`, keyed like a memory record so they are portable the same way (Open Memory Protocol, see `skink-memory`'s `CONTRACT.md`): a `version`, a `revision`, an `identifier` (UUIDv7, minted once and kept across every later revision), `updated_at` and the `values` object itself. There is no `rev`/hash field here: an OMP export mints its own, over whatever it exports, in its own canonical form. Keys match `^[a-z][a-zA-Z0-9.]{0,63}$`; a value is any JSON; the serialized `values` are capped at 64 KB.

A `skink/preferences` request works like [`skink/permissions`](permissions.md#portable-site-permissions) (empty params to read; the latest `revision` and the new `values` to replace, failing on a stale revision), but unlike permissions, preferences grant nothing, so this works in the long-running main process too, not only `--setup`, and the replace lock is released after each call rather than held for the process's life (so a read, unlike a permissions read, is not actually `const`: it can mint and persist the file's identifier on its very first call).

Both a read and a replace return `{revision, identifier, updated_at, values}`; loading an existing file requires `updated_at` to be present, same as the other required fields, and a replace always writes a clean document (only the fields above), so a stale field from an older file (such as a onetime `rev`) is dropped rather than carried forward forever.

A read against a store it can't actually write to (a read-only directory, say) still answers with the stored or default values; it just never persists a freshly-minted identifier in that case. A file that exists but won't parse, or is missing a required field (truncated by a crash mid-write, or hand-edited) is treated as revision 0, the same as a missing file, rather than failing every later read and write forever; a read logs this to stderr, and a replace at revision 0 writes a clean document over it. That verdict is only ever about bytes actually read, though: an I/O failure reading an otherwise-present file (no permission, too many open files, a mid-read error) throws instead, since the real document was never actually seen, and a replace must never be allowed to overwrite real data a call only failed to read.

A document whose `version` is higher than this build understands throws too, for the same reason: this build has no way to know what it would be discarding. So does a file over 128 KB, whatever its version, checked before it is read: size alone never makes a document disposable.

## Failed turns

The agent writes failed-turn diagnostics to `STORE/turn-errors.log`. Each line has the UTC time, a fixed error kind, and a fixed step. It contains no exception messages, conversation or page text, URLs, names, identifiers, account details, or keys. The agent does not send this file or add its contents to messages or saved chats. It also prints the fixed kind and step to stderr.

The file is owner-only on creation and starts over before it would grow beyond 16 KiB. Removing `STORE` removes the log; the next failure in a fresh store starts a new log. If another writer holds the lock, the agent skips the entry rather than delaying the reply. A diagnostic write that fails does not change the reply.

## Writing files safely

`chats.json`, `preferences.json`, `permissions.json` and the sequence counters alongside them are all written through the same helper: a `.tmp` file, flushed, then renamed into place, so a power loss can never leave the file a later start reads holding less than what the write that renamed it to that path actually reported as saved. "Flushed" on POSIX means `fcntl(F_FULLFSYNC)` on macOS, where a plain `fsync` can return before the drive's own cache has actually written the data out, falling back to `fsync` only when `F_FULLFSYNC` itself isn't supported on that filesystem at all (any other failure is this write's own, not silently answered with the weaker guarantee instead); elsewhere on POSIX it's `fsync` directly.

On POSIX, the directory holding the renamed-into-place file is flushed too, the same way, so the rename itself survives a power loss along with the bytes it points to; on Windows it's `FlushFileBuffers` on the file alone, with no directory-flush equivalent used here. A task log's own append heals a torn trailing line first, by writing a newline to close it off; a failed read of that trailing line, a failed heal, and a failed append itself are each a thrown error on every platform, never silently ignored.

The brief, auto-releasing lock these three stores take while writing (`withFileLock`, distinct from `Permissions`' own process-held lock) opens its lock file with `O_NOFOLLOW` on POSIX, so it is never written through a symlink an attacker left in its place; Windows' `CreateFileW` has no equivalent flag used here, so this protection is POSIX-only.

[Back to the documentation index](../README.md#documentation)
