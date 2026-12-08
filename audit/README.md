# Storage source security audit

An internal authored source review of this module, kept separate from tests,
benchmarks and self-reporting. It records what was reviewed, the findings with
line and run evidence, and the limits of the review. This is not an external
independent audit and makes no such claim.

## Scope and method

Reviewed files (SHA-256 in report.json): accounts.ts, documents.ts, posix.c,
service.json, web.ts, zx-package.json at the module git HEAD
f867391e57fa8af70ea3bf678c081b92a4f281bb, with the fixes below applied on top
and hashed after editing. The review covered the native POSIX and browser
provider boundaries, name validation and path construction, atomicity and
durability of writes and removals, isolation between namespaces and accounts,
resource bounds and error semantics.

Method: full line review of each file, then focused verification. The browser
provider was exercised directly with a temporary probe (22/22 checks shared
with the http review, including the new dispose guard; desktop_run cafeefee6f14e63f4622c835f5f90a77e01c,
deleted after the review) and the native provider end to end through the guest
API in a temporary XDG_DATA_HOME: 9/9 checks for write/read with embedded NUL,
missing read, overwrite, removal semantics, invalid-name rejection and 0700
directory permissions (desktop_run 294abaf4b3dde00b081ece58a984fa627642). posix.c compiles clean with
-Wall -Wextra (desktop_run e097220287d68878e33d36c84dfec9fbec0b). No exploit or reproduction work was
performed and none is needed here.

Verified strengths recorded during review, not findings: the shared name
validator (charset, no '.', '..', no separators, embedded-NUL rejection via
the strlen comparison in call()) blocks path traversal and browser key
collisions; read_document validates UTF-8 by exact round trip so invalid bytes
fail instead of silently rewriting a document; writes use 0600 temporary files
created in the destination directory, fsync the file, replace the destination
atomically with rename and fsync the parent directory; the write loop handles
EINTR and partial writes; the fread growth loop guards SIZE_MAX/2.

## Findings

See report.json for the machine-readable list with evidence. Summary:

- STOR-1 (low, fixed): the browser provider honored operations after dispose;
  fixed with the standard disposed guard and covered by the probe.
- STOR-2 (low, accepted): no size bound on reads or writes; exposure is self-
  inflicted within the private data directory, and a cap is an owner API
  decision that was not changed unilaterally.
- STOR-3 (low, accepted): native writes are durable (fsync file, atomic
  rename, fsync directory) while browser localStorage is best-effort and can
  be silently evicted.
- STOR-4 (low, accepted): a failed directory fsync reports ok:false after the
  rename or unlink already took effect; ok:false means 'not guaranteed'.
- STOR-5 (low, accepted): namespace and account isolation is a guest-level
  naming convention (sha256 account prefix), not host-enforced confinement.
- STOR-6 (low, open): no standing test suite ships with this module; the
  evidence above comes from review probes that were removed after the audit.

## Exclusions

- POSIX filesystem and browser storage internals were not line-audited; they
  are verified behaviorally at this integration boundary.
- No side-channel, timing, fuzzing or penetration testing was performed; the
  owner scoped this audit to source review with safe boundary coverage.
- The mesh envelope, account selection and transport layers are owned
  elsewhere and were not reviewed here.

## Verification log

- desktop_run cafeefee6f14e63f4622c835f5f90a77e01c: temporary browser-provider probe, 22/22 checks
  (validation matrix, NUL roundtrip, dispose guard), deleted after the review.
- desktop_run 294abaf4b3dde00b081ece58a984fa627642: native posix.c provider end to end through the guest
  API in a temporary XDG_DATA_HOME, 9/9 checks, 0700 directories verified;
  probe and temporary data deleted after the review.
- desktop_run e097220287d68878e33d36c84dfec9fbec0b: protocol.c, curl.c and posix.c compile clean with
  -Wall -Wextra.
