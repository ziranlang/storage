# Changelog

## [Unreleased]

- Prepare large snapshots on a worker and recover committed edits after a restart on Linux and Android.

- Add `version(names)`, which tells whether documents changed without reading them.
- Add `changes()`, which counts changes and wakes the window for another process's change.
- Answer `ready`, `failed` and `version` without JSON.
- Speed up large native reads and saves by passing text directly and comparing stored bytes.

- Read and write service JSON with the raw `ziran/json` host codec instead of
  the runner's JavaScript `JSON`. Malformed requests fail as before; a reply
  value with no JSON form is now a named error rather than silently omitted.

- Pin `host 14319703`.
