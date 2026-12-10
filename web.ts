// Durable browser document storage. IndexedDB is the backing store: it lifts
// the localStorage origin quota that rejected valid large Diary documents,
// commits transactions before a write counts as durable, survives reloads and
// shares one store across the origin's tabs. The legacy
// `ziran:<namespace>:document:<name>` localStorage keys are migrated in one
// atomic transaction on first open: the scoped record identity is preserved,
// a marker written in the same transaction makes the pass one-time across
// tabs. Legacy keys are left intact because an older tab can still write to
// them. Once a key is covered, IndexedDB remains authoritative.

const DATABASE = "ziran-documents";
const VERSION = 1;
const DOCUMENTS = "documents";
const META = "meta";
const MIGRATION = "documents-v2";
const CHANGES = "ziran:documents:changed";
const SETTLED_KEEP = 4096;
const WIRE_MAGIC = "ZXStorage2\n";
const LEGACY_KEY = /^ziran:([^:]*):document:([^:]+)$/;

interface StoredDocument {
  key: string;
  namespace: string;
  name: string;
  text: string;
}

interface MigrationMarker {
  name: string;
  keys: string[];
}

interface LegacyEntry {
  key: string;
  namespace: string;
  name: string;
}

interface Flight {
  key: string;
  state: "pending" | "done" | "failed" | "conflict";
  cas: boolean;
  text: string | null;
}

type StoreState = "opening" | "ready" | "failed";
type Expected = { missing: true } | { text: string } | { sha256: string };
type ServiceHost = { native(name: string): (text: string) => unknown };
type Reply = {
  ok: boolean;
  ready?: boolean;
  pending?: boolean;
  missing?: boolean;
  text?: string;
  id?: string;
  state?: Flight["state"];
};

function validName(value: unknown): value is string {
  return (
    typeof value === "string" &&
    /^[A-Za-z0-9_.-]+$/.test(value) &&
    value !== "." &&
    value !== ".."
  );
}

function reply(value: Reply, framed: boolean): string {
  if (!framed) {
    return JSON.stringify(value);
  }
  const { text, ...header } = value;
  return WIRE_MAGIC + JSON.stringify(header) + "\n" + (text ?? "");
}

function parseRequest(input: string): Record<string, unknown> | undefined {
  try {
    const value = JSON.parse(input);
    return value && typeof value === "object" && !Array.isArray(value)
      ? (value as Record<string, unknown>)
      : undefined;
  } catch {
    return undefined;
  }
}

function documentKey(namespace: string, name: string): string {
  return `ziran:${namespace}:document:${name}`;
}

// One snapshot of the legacy localStorage document keys. Failures read as an
// empty store; the migration marker still records the pass, and a later open
// migrates anything this pass could not see.
function legacyEntries(): LegacyEntry[] {
  const found: LegacyEntry[] = [];
  try {
    const length = localStorage.length;
    for (let index = 0; index < length; index++) {
      const key = localStorage.key(index);
      if (key === null) {
        continue;
      }
      const match = LEGACY_KEY.exec(key);
      if (match && validName(match[1]) && validName(match[2])) {
        found.push({ key, namespace: match[1], name: match[2] });
      }
    }
  } catch {
    return [];
  }
  return found;
}

function parseExpected(value: unknown, framed: boolean): Expected | undefined {
  if (!value || typeof value !== "object" || Array.isArray(value)) {
    return undefined;
  }
  const expectation = value as Record<string, unknown>;
  if (framed && expectation.text !== undefined) {
    return undefined;
  }
  const content = framed ? expectation.sha256 : expectation.text;
  if (expectation.missing === true && content === undefined) {
    return { missing: true };
  }
  if (expectation.missing !== undefined || typeof content !== "string") {
    return undefined;
  }
  if (framed) {
    return content.length === 64 && !/[^0-9a-f]/.test(content)
      ? { sha256: content }
      : undefined;
  }
  return { text: content };
}

function legacyText(key: string): string | undefined {
  try {
    const text = localStorage.getItem(key);
    return text === null ? undefined : text;
  } catch {
    return undefined;
  }
}

export function prepare(host?: ServiceHost) {
  let digest: ((text: string) => unknown) | undefined;
  let disposed = false;
  let state: StoreState = "opening";
  let database: IDBDatabase | undefined;
  let changes: BroadcastChannel | undefined;
  let refreshing = false;
  let pendingTransactions = 0;
  let next = 0;
  const settled: string[] = [];
  const changedKeys = new Set<string>();

  // Durable values, served synchronously once the store opened.
  const mirror = new Map<string, string>();

  // Accepted but not yet durable values, null for an accepted removal.
  const overlay = new Map<string, string | null>();

  // In-flight flights per key, oldest first, so a failed newest write rolls
  // the key back to its durable value while older flights stay harmless.
  const chains = new Map<string, string[]>();
  const flights = new Map<string, Flight>();

  function fail(): void {
    state = "failed";
  }

  function closeChanges(): void {
    if (disposed && !pendingTransactions) {
      changes?.close();
      changes = undefined;
    }
  }

  function finishMutation(keys: string[]): void {
    if (keys.length) {
      changes?.postMessage(keys);
    }
    pendingTransactions--;
    closeChanges();
  }

  // Notifications carry only keys. IndexedDB supplies the durable values, and
  // refreshing the mirror leaves optimistic local writes in place.
  function refreshPeers(): void {
    const db = database;
    if (!db || disposed || state !== "ready" || refreshing || !changedKeys.size) {
      return;
    }
    const keys = [...changedKeys];
    changedKeys.clear();
    refreshing = true;
    let transaction: IDBTransaction;
    try {
      transaction = db.transaction(DOCUMENTS, "readonly");
    } catch {
      fail();
      return;
    }
    const store = transaction.objectStore(DOCUMENTS);
    const rows = keys.map((key) => store.get(key));
    transaction.onabort = () => fail();
    transaction.oncomplete = () => {
      if (disposed) {
        return;
      }
      for (let i = 0; i < keys.length; i++) {
        const row = rows[i].result as StoredDocument | undefined;
        if (row === undefined) {
          mirror.delete(keys[i]);
        } else {
          mirror.set(keys[i], row.text);
        }
      }
      refreshing = false;
      refreshPeers();
    };
  }

  function observeChanges(event: MessageEvent): void {
    if (disposed || state === "failed" || !Array.isArray(event.data)) {
      return;
    }
    for (const key of event.data) {
      const match = typeof key === "string" ? LEGACY_KEY.exec(key) : null;
      if (match && validName(match[1]) && validName(match[2])) {
        changedKeys.add(key);
      }
    }
    refreshPeers();
  }

  function open(): void {
    let request: IDBOpenDBRequest;
    try {
      changes = new BroadcastChannel(CHANGES);
      changes.onmessage = observeChanges;
      request = indexedDB.open(DATABASE, VERSION);
    } catch {
      fail();
      return;
    }
    request.onupgradeneeded = () => {
      const fresh = request.result;
      if (!fresh.objectStoreNames.contains(DOCUMENTS)) {
        fresh.createObjectStore(DOCUMENTS, { keyPath: "key" });
      }
      if (!fresh.objectStoreNames.contains(META)) {
        fresh.createObjectStore(META, { keyPath: "name" });
      }
    };
    request.onerror = () => fail();
    request.onsuccess = () => {
      if (disposed) {
        request.result.close();
        return;
      }
      database = request.result;
      migrate();
    };
  }

  // The one-time migration pass. Everything below runs inside a single
  // readwrite transaction: read the marker, move every legacy key the marker
  // does not cover yet, and record the new coverage. IndexedDB serializes
  // concurrent tabs, so exactly one pass commits and the others observe the
  // committed marker and do nothing.
  function migrate(): void {
    const db = database;
    if (!db) {
      return;
    }
    let transaction: IDBTransaction;
    try {
      transaction = db.transaction([DOCUMENTS, META], "readwrite", {
        durability: "strict"
      });
    } catch {
      fail();
      return;
    }
    const covered = new Set<string>();
    const legacy = legacyEntries();
    const imported: string[] = [];
    pendingTransactions++;
    transaction.onabort = () => {
      fail();
      finishMutation([]);
    };
    transaction.oncomplete = () => {
      finishMutation(imported);
      load();
    };
    const markerRequest = transaction.objectStore(META).get(MIGRATION);
    markerRequest.onsuccess = () => {
      const marker = markerRequest.result as MigrationMarker | undefined;
      if (marker && Array.isArray(marker.keys)) {
        for (const key of marker.keys) {
          if (typeof key === "string") {
            covered.add(key);
          }
        }
      }
      const store = transaction.objectStore(DOCUMENTS);
      const fresh: LegacyEntry[] = [];
      for (const entry of legacy) {
        if (covered.has(entry.key)) {
          continue;
        }
        const text = legacyText(entry.key);
        if (text === undefined) {
          continue;
        }
        fresh.push(entry);
        // A durable row written through another path wins over the legacy
        // snapshot; a covered key the pass did not import stays untouched.
        const existingRequest = store.get(entry.key);
        existingRequest.onsuccess = () => {
          const existing = existingRequest.result as StoredDocument | undefined;
          if (existing === undefined) {
            imported.push(entry.key);
            store.put({
              key: entry.key,
              namespace: entry.namespace,
              name: entry.name,
              text
            });
          }
        };
      }
      const keys = [...covered, ...fresh.map((entry) => entry.key)];
      transaction.objectStore(META).put({ name: MIGRATION, keys });
    };
  }

  // Load the durable records into the synchronous mirror once the store is
  // usable. Reads and writes answer pending until this completed.
  function load(): void {
    const db = database;
    if (!db) {
      return;
    }
    let transaction: IDBTransaction;
    try {
      transaction = db.transaction(DOCUMENTS, "readonly");
    } catch {
      fail();
      return;
    }
    const request = transaction.objectStore(DOCUMENTS).getAll();
    request.onsuccess = () => {
      if (disposed) {
        return;
      }
      for (const row of request.result as StoredDocument[]) {
        if (row && typeof row.key === "string" && typeof row.text === "string") {
          mirror.set(row.key, row.text);
        }
      }
      state = "ready";
      refreshPeers();
    };
    transaction.onabort = () => fail();
  }

  function pruneSettled(): void {
    while (settled.length > SETTLED_KEEP) {
      const id = settled.shift();
      if (id !== undefined) {
        const flight = flights.get(id);
        if (flight && flight.state !== "pending") {
          flights.delete(id);
        }
      }
    }
  }

  // Settles one accepted flight. A compare-and-write never touched the
  // overlay, so a conflict only records the verdict; its failed transaction
  // preserved the durable row and the caller rereads and redoes the change.
  function settleFlight(id: string, outcome: "done" | "failed" | "conflict"): void {
    const flight = flights.get(id);
    if (!flight || flight.state !== "pending") {
      return;
    }
    flight.state = outcome;
    settled.push(id);
    pruneSettled();
    if (outcome === "done") {
      if (flight.text === null) {
        mirror.delete(flight.key);
      } else {
        mirror.set(flight.key, flight.text);
      }
    }
    if (flight.cas) {
      return;
    }
    const queue = chains.get(flight.key);
    if (!queue) {
      return;
    }
    const index = queue.indexOf(id);
    if (index >= 0) {
      queue.splice(index, 1);
    }
    if (queue.length > 0) {
      return;
    }
    chains.delete(flight.key);
    overlay.delete(flight.key);
  }

  // Accept one durable change. The reply names the flight; its durability
  // settles asynchronously and is polled with the status operation.
  function accept(
    namespace: string,
    name: string,
    text: string | null,
    cas: boolean,
    expected?: Expected
  ): Reply {
    if (disposed || state === "failed") {
      return { ok: false };
    }
    if (state !== "ready") {
      return { ok: false, pending: true };
    }
    const db = database;
    if (!db) {
      return { ok: false };
    }
    const key = documentKey(namespace, name);
    const id = `W${++next}`;
    if (!cas) {
      overlay.set(key, text);
      const queue = chains.get(key);
      if (queue) {
        queue.push(id);
      } else {
        chains.set(key, [id]);
      }
    }
    flights.set(id, { key, state: "pending", cas, text });
    let transaction: IDBTransaction;
    let verdict: "apply" | "conflict" = "apply";
    try {
      transaction = db.transaction(DOCUMENTS, "readwrite", {
        durability: "strict"
      });
      const store = transaction.objectStore(DOCUMENTS);
      if (cas && expected !== undefined) {
        const check = store.get(key);
        check.onsuccess = () => {
          const current = check.result as StoredDocument | undefined;
          let matches: boolean;
          try {
            if ("sha256" in expected && current !== undefined) {
              digest ??= host?.native("storage.digest");
              const actual = digest?.(current.text);
              if (typeof actual !== "string") {
                transaction.abort();
                return;
              }
              matches = actual === expected.sha256;
            } else if ("missing" in expected) {
              matches = current === undefined;
            } else {
              matches =
                "text" in expected &&
                current !== undefined &&
                current.text === expected.text;
            }
          } catch {
            transaction.abort();
            return;
          }
          if (!matches) {
            verdict = "conflict";
            // The caller rereads after a conflict, so the mirror receives
            // the durable truth this check observed.
            if (current === undefined) {
              mirror.delete(key);
            } else {
              mirror.set(key, current.text);
            }
            transaction.abort();
            return;
          }
          if (text === null) {
            store.delete(key);
          } else {
            store.put({ key, namespace, name, text });
          }
        };
      } else if (text === null) {
        store.delete(key);
      } else {
        store.put({ key, namespace, name, text });
      }
    } catch {
      settleFlight(id, "failed");
      return { ok: true, id };
    }
    pendingTransactions++;
    transaction.oncomplete = () => {
      settleFlight(id, "done");
      finishMutation([key]);
    };
    transaction.onabort = () => {
      settleFlight(id, verdict === "conflict" ? "conflict" : "failed");
      finishMutation([]);
    };
    transaction.onerror = () => {};
    return { ok: true, id };
  }

  function read(namespace: string, name: string): Reply {
    if (disposed || state === "failed") {
      return { ok: false };
    }
    if (state !== "ready") {
      return { ok: false, pending: true };
    }
    const key = documentKey(namespace, name);
    if (overlay.has(key)) {
      const text = overlay.get(key);
      return text === null
        ? { ok: true, missing: true, text: "" }
        : { ok: true, missing: false, text };
    }
    const text = mirror.get(key);
    return text === undefined
      ? { ok: true, missing: true, text: "" }
      : { ok: true, missing: false, text };
  }

  function status(id: string): Reply {
    if (disposed) {
      return { ok: false };
    }
    const flight = flights.get(id);
    return flight === undefined ? { ok: false } : { ok: true, state: flight.state };
  }

  function dispatch(input: string, framed: boolean): Reply {
    if (disposed || typeof input !== "string") {
      return { ok: false };
    }
    const end = framed ? input.indexOf("\n", WIRE_MAGIC.length) : -1;
    if (framed && end < 0) {
      return { ok: false };
    }
    const request = parseRequest(framed ? input.slice(WIRE_MAGIC.length, end) : input);
    if (!request) {
      return { ok: false };
    }
    const writes = request.op === "write" || request.op === "casWrite";
    if (
      framed &&
      (request.text !== undefined || (!writes && end + 1 !== input.length))
    ) {
      return { ok: false };
    }
    if (request.op === "ready") {
      return state === "failed"
        ? { ok: false }
        : { ok: true, ready: state === "ready" };
    }
    if (request.op === "discard") {
      return { ok: !disposed && validName(request.namespace) };
    }
    if (request.op === "status" && typeof request.id === "string") {
      return status(request.id);
    }
    const namespace = request.namespace,
      name = request.name;
    if (!validName(namespace) || !validName(name)) {
      return { ok: false };
    }
    if (request.op === "read") {
      return read(namespace, name);
    }
    const text = framed && writes ? input.slice(end + 1) : request.text;
    if (request.op === "write" && typeof text === "string") {
      return accept(namespace, name, text, false);
    }
    if (request.op === "remove") {
      return accept(namespace, name, null, false);
    }
    if (
      request.op === "casRemove" ||
      (request.op === "casWrite" && typeof text === "string")
    ) {
      const expected = parseExpected(request.expected, framed);
      if (expected !== undefined) {
        return accept(
          namespace,
          name,
          request.op === "casRemove" ? null : (text as string),
          true,
          expected
        );
      }
    }
    return { ok: false };
  }

  // `open` also records an unavailable IndexedDB provider as failed.
  open();
  return {
    call: (input: string): string => {
      const framed = typeof input === "string" && input.startsWith(WIRE_MAGIC);
      return reply(dispatch(input, framed), framed);
    },
    dispose: () => {
      disposed = true;
      state = "failed";
      if (changes) {
        changes.onmessage = null;
      }
      changedKeys.clear();
      closeChanges();
      const db = database;
      database = undefined;
      try {
        db?.close();
      } catch {}
    }
  };
}
