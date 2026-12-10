# Storage source review

This internal review covers the maintained guest API and native and browser
providers. `report.json` records the reviewed source hashes and findings.
The scope covers document names, account prefixes, write ordering and
failure reporting. It includes the migration to IndexedDB and the conditional
write protocol used by account records and outboxes.

Current native providers write through a 0600 file beside the destination,
sync it, rename it and sync the namespace directory. The namespace directory
lock covers the compare and mutation together and is shared by all current
native writers. A compare mismatch leaves the original bytes intact and
returns a distinct conflict. The path validator rejects embedded NULs before
all document operations. Existing native documents retain the same paths.
[Linux `flock(2)`](https://man7.org/linux/man-pages/man2/flock.2.html)

Browser writes settle on transaction completion with the strict durability
hint. Conditional changes read and apply in the same transaction. A failed
plain write clears its overlay and exposes the last committed value, even
when another pending write just committed. Migration copies eligible legacy
keys while recording their coverage in the same transaction. Existing
IndexedDB rows win. The legacy values remain intact because older tabs can
still update their own store. [Indexed Database API 3.0](https://w3c.github.io/IndexedDB/)

The browser's synchronous read view is local to one provider instance. It
loads the store when opened and refreshes affected keys after peers commit.
The same-origin channel carries only namespace and document keys. A receiver
validates the keys and reads current values from IndexedDB, so a notification
cannot supply document contents. Locally pending changes remain visible until
they settle. Origin storage is subject to browser quota and eviction policy.
All clients sharing the origin or native user account have authority to
access the underlying documents. Account prefixes are namespacing. The
provider stores plaintext; application-layer encryption is outside this
review. [WHATWG Storage Standard](https://storage.spec.whatwg.org/)

The `client` package entry uses an explicit document transport. Each client
binds its requests and pending write tickets to that transport. The receiving
provider enforces the namespace and document scope and determines when a
change is durable. The default `documents()` entry uses the same `storage`
host binding. The source follow-up examined the request and ticket paths,
and a native private document fixture exercised conditional updates and
scope isolation (`6141cfa03734571b85efb05fd78c0a0ac7ef`).

Native local checks exercised nine rounds of eight competing writers and
confirmed exactly one durable winner per round and embedded-NUL rejection
(`78351bb82cd93a06b36b8d85161b512e3016`, native portion). The private Chromium
probe exercised cross-document compare conflict, an abort after a previous
commit and a fresh provider reading the durable winner
(`13642b318ca773761d426ddd7dc5a8847cd0`). These checks exercised the module
boundary on the local filesystems and browser under test. Browser and
filesystem internals, interpreter internals, side channels and power-loss
recovery were outside the review.

The dependency follow-up reviewed `42b2e1d` against the previous manifest.
The crypto revision includes additional HMAC variants and an HMAC refactor.
Storage derives its account document prefix with the same SHA-256
implementation. The Storage provider sources matched their review hashes.

The Android host dependency follow-up reviewed `6b2d15c`.
The shared host resolves app Java classes through the application class
loader on native-created threads. The provider source files matched
their review hashes and the manifest pins match the current cohort.

The package dependency follow-up reviewed `dcbfadd`. The
manifest aligns the exact dependency commits with the shared C bytes
revision. The previously reviewed provider source hashes matched.

The SDK follow-up reviewed `1537614`. The package manifest pins match the
SDK cohort. The existing provider source hashes match the preceding review.

The declaration refresh advances the peer manifest pins for ziran/crypto-
module@58955b1a25ea, ziran/host@3e9b517b8be8.

Source follow-up at `0801e4a`. Compared documents.ts with its prior reviewed
fingerprint. The only source change is the import of fixed host or UI
bindings from the canonical core. The called binding, arguments, and
provider implementations are identical.

The C client follow-up used `d2b486f` as its comparison baseline. It traced
request construction, scoped name derivation and transport ownership through
opening retries, accepted tickets and terminal replies. The POSIX and
IndexedDB providers matched their previous fingerprints. Local Linux and
WebAssembly checks compared results and wire bytes for 256 cases
(`081f7d16a659d6bab070e2fa1f3578ccc42b`). A separate fixture exercised
conditional writes and account isolation on POSIX and IndexedDB
(`f426d6a4b4ee5fc8286cd1f5d03d26c0238f`).

## Follow-up 2026-12-10

Source baseline `0263619`. The typed client converts Lua byte strings to UTF-8 text before building document requests and account scope hashes. TypeScript strings keep their text representation. Name validation, comparison tokens, the SHA-256 scope prefix and transport ownership use the existing provider rules.

Local checks compared 256 request ordering and value cases and exercised Lua on Linux and TypeScript with real Linux and browser providers.

## Versioned document service framing

The `documents()` client sends a `ZXStorage2` marker, a JSON header and a raw
string body. The host string preserves the body length, including embedded NULs
and newlines. A missing marker in a reply causes the framed client to fail. The
explicit `documentClient()` transport and raw JSON service calls retain their
existing request and reply formats.

Conditional changes send an explicit missing expectation or a lowercase SHA-256
digest of the expected document. Linux and Android compare the digest of the
persisted UTF-8 bytes under the namespace lock. The browser compares the digest
of the durable IndexedDB string's UTF-16LE code units inside the existing
readwrite transaction. The typed Wasm digest completes synchronously before the
transaction writes. Both providers retain their existing persisted data format.
The digest represents content equality and depends on SHA-256 collision
resistance. The review covers the provider boundary and calls to the digest
implementations.

Reviewed source `ea61242`. Linux and Chromium matched 256 legacy scripts and passed framed CAS, Unicode, large-body and durable replay checks. Habits matched all 230 lines of the 116-step fixture with memory and framed POSIX documents, with 134 reads and 92 writes. Android built both ARM ABIs. The ten paired Alpha trials matched captured pixels, CSS and the saved document after normalizing generated fields. The standard repository build and formatting checks passed locally.

The manifest follow-up at `ea8b2214b78c` verified the description edit.
All other manifest fields and reviewed source fingerprints matched.

## Background provider follow-up 2026-12-10

Native hosts now apply document changes on one background thread in
submission order with the unchanged compare-and-write sequence. A 26-line
provider fixture matched the previous synchronous provider, and the Habits
116-step real-storage check matched all 229 step and summary lines with
receipts polled to settlement. ASan, UBSan and TSan were clean. Forty kill -9
trials during 2 MB writes always left the old or the new document intact, and
both Android ARM builds linked the worker and the pause flush. An interrupted
write leaves its temporary file behind (STORAGE-BG-1).

## Browser peer refresh follow-up 2026-12-10

Reviewed source `3bc5e7e`. IndexedDB commit and migration completion trigger
key notifications. Read-only transactions refresh the durable mirror while
keeping local overlays and transactional compare-and-write unchanged.
Disposal prevents new operations and keeps the channel until already accepted
writes can publish their committed keys. Private Chromium checks exercised
the original stale read, cross-realm updates and removal, concurrent writes,
conditional conflicts, origin isolation and settlement after disposal. All
38 assertions passed (`a4beb1c962fdd3d55f7a0867c804ca237b83`).

## Browser C provider follow-up 2026-12-10

Reviewed source `a385bec`. The browser provider now implements request
validation, migration, overlays, flight settlement, conditional writes and
peer refresh in C. Its JavaScript adapter supplies the browser API calls.
Document strings stay behind owned handles; replacement, rejected requests
and late transaction callbacks release those handles. Names, database keys,
migration markers and both request formats retain their previous meaning.

A current-tree linked package matched the previous TypeScript implementation
on all 3,167 differential lines, including 3,000 malformed JSON mutations.
Private Chromium suites matched on 36, 38 and 37 assertions. ASan and UBSan
were clean on the differential and the 25-round handle lifetime run: each
settled round held 1,133 handles, and disposal plus pending write settlement
left only 12 permanent reply handles. Core and consuming app checks passed
locally. The native and Android providers were unchanged.
