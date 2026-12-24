# Document storage

`documents(namespace)` supplies `read(name)`, `write(name, text)`,
`remove(name)` and `ready()` operations through a host service.
Importing only storage interfaces does not select a provider. The execution
core has no document hooks or filesystem implementation.

`readBytes(name)` and `writeBytes(name, bytes)` store byte arrays in the same
documents. The provider converts them natively and keeps the lowercase
hexadecimal text format, so existing hex documents read back as bytes. Byte
writes return the same durable write handle. A document that is not
hexadecimal text reads with no `bytes`.

The document protocol, write tickets and account names compile from C99 into
ZX. The `client` and `accounts` entries run on the ZX engine alone. For
`documents` the host supplies persistence. Native `writeIf` queues the expected
UTF-8 bytes until the worker compares them with the file under the namespace
lock. Framed providers and conditional removal use digests. IndexedDB compares
UTF-16 code units, including unpaired surrogates.

Native and Android providers keep the existing document paths under
`$XDG_DATA_HOME/ziran/<namespace>/`, or `$HOME/.local/share/ziran/<namespace>/`.
Android's host supplies its private data directory. The browser provider keeps
the scoped record identity `ziran:<namespace>:document:<name>` in the origin's
IndexedDB database `ziran-documents`, which lifts the localStorage quota that
rejected valid large Diary documents. Migration copies each eligible legacy
localStorage key at most once, using a marker recorded in the IndexedDB
transaction. Existing IndexedDB rows take precedence. The old keys stay in
place, including any updates an old tab writes after migration. Subsequent
document reads and writes use IndexedDB and report failure when unavailable.

The browser provider is C (`web.c`) compiled into the app's WebAssembly, with
`web-adapter.js` making only the IndexedDB, localStorage and BroadcastChannel
calls. Document texts stay JavaScript strings that the C provider holds by
handle, so reads and writes never copy them through WebAssembly memory.

Names contain nonempty ASCII letters, digits, `_`, `-` and `.`, excluding `.`
and `..`. Missing reads succeed with `missing:true`; invalid names, unavailable
hosts, disposed providers, invalid UTF-8 and IO failures report failure.

Reads stay synchronous and answer from the provider while it is ready; before
that (while the store opens and migrates) reads report failure and `ready()`
returns false. `write` and `remove` accept the change and return a
`DocumentWrite` handle, or `undefined` when the change was rejected. The
handle settles asynchronously. Poll `done()` and `failed()` across frames
until one is true, and surface success only after `done()`. Browser `done()`
follows completion of a transaction with the strict durability hint. Native
hosts apply every change on one background thread in submission order, so a
call returns before its file write. Native `done()` follows the atomic
filesystem change and successful sync. A plain write or remove is visible to
reads at once; a read of a document whose conditional change is being applied
waits for that change. Window close, process exit and Android `onPause` wait
for the accepted changes to finish. `discard(prefix)` drops accepted changes
that have not started, optionally only names with that prefix, for example on
an account switch; their handles report `failed()`. The browser applies each
change in its own IndexedDB transaction, so it has none to drop. A plain
write or remove can immediately appear in that browser instance's read view.
If the transaction fails and no later write is pending, reads show the last
committed value. While the store opens, `write` and `remove` return a handle
that repeats the request when the provider is ready.
Once `failed()` is true, that handle never submits the request again. A caller
that wants to retry starts a new write or remove request.
Shared read-modify-write documents use the conditional operations instead.
`writeIf(name, text, expected)` and `removeIf(name, expected)` take one
expectation, `{missing:true}` or `{text}`, and evaluate it against the durable
row inside the same transaction that applies the change, so concurrent tabs
serialize through IndexedDB instead of losing outbox or receipt updates to a
last-write race. The handle reports a mismatch through `conflict()`: the
durable data is preserved, the provider refreshes its view with the durable
row it observed, and the caller rereads and redoes the change. `done()` again
means the change committed durably. On native hosts, a namespace lock covers
comparison and mutation and is shared by all current provider writers.
Each browser instance keeps a synchronous read view. Reopening the store or
retrying after a compare conflict refreshes the relevant durable value.

`version(names)` returns a text that differs after any of up to eight documents
changed, in this process or another one. It reads no document, so code that
follows outside changes compares it first and reads only when it differs. Take
it before the reads. Undefined means unknown: read the documents.

`changes()` returns a count that grows after any document of the namespace
changed, in this process or another one. The first call starts watching. From
then on a change also wakes the window, so a frame handler can return
`{nextFrame}` and sleep until its own work is due:

```ts
const count = storage.changes();
if (count === undefined || count !== seen) {
  seen = count;
  reread();
}
```

Linux and Android watch the folder and the browser follows its other tabs.
Undefined means that this host can't wake a window, such as Windows, a terminal
program or a runtime from before `changes`: compare `version` on a timer there.
Your own accepted write counts once it is in the file.

`ready()` reports a usable store. `failed()` reports a provider that is
permanently unavailable (no host provider, IndexedDB unavailable or disposed);
callers distinguish that from the still-opening state. These operations do
not provide transactions across several documents.

`DocumentStorage` is the read/write contract; `RemovableDocuments` also
supports removal. Hosts may supply their own implementations.
`accountDocuments(storage, {owner,node})` captures an exact identity/server
pair and prefixes names with its SHA-256 digest. It never selects an account
or copies guest data.

`documentClient` implements the same document protocol over a caller-supplied
string transport. An embedding host can bind that transport to one private
directory without giving the guest a general filesystem binding.

## Checkpoints on Linux and Android

A stable native `read(name)` can provide `checkpoint`. Pass an inclusive
`start` and exclusive `end` in UTF-16 units, ASCII `prefix` and `ending`,
and a filename `suffix`. The storage worker streams that range into a private
file in 64 KiB chunks and hashes the framed bytes with OpenSSL SHA-256.
This keeps the original document readable while the worker prepares a snapshot.

Call the returned function once with the new document and the UTF-8 byte
offset of 64 ASCII zeros. The worker substitutes the digest, publishes the
snapshot at `name + suffix` without replacing an existing file, and commits
the new document only if the original file version still matches. The receipt
exposes `digest()` after `done()`. A stale or evicted preparation reports a
conflict. Each host retains up to eight outstanding preparations.

Use `writeIf(name, text, {text: previous, journal: true})` for subsequent
small edits. The native worker uses the existing `ziran/sqlite` transaction
helper with FULL synchronization for the new head (up to 16 MiB). It projects
the committed text back to the ordinary document. If interrupted, the next
access replays the pending edit only against its original version. Other
providers retain their usual conditional write protocol. The public document
format is unchanged. Applications control when obsolete snapshots can be removed.
