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
const SETTLED_KEEP = 4096;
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

function validName(value: unknown): value is string {
  return (
    typeof value === "string" &&
    /^[A-Za-z0-9_.-]+$/.test(value) &&
    value !== "." &&
    value !== ".."
  );
}

function reply(value: unknown): string {
  return JSON.stringify(value);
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

// One compare-and-write expectation: either the document is expected missing
// or it is expected to hold exactly this durable text.
function parseExpected(value: unknown): { missing: boolean; text: string } | undefined {
  if (!value || typeof value !== "object" || Array.isArray(value)) {
    return undefined;
  }
  const expectation = value as Record<string, unknown>;
  if (expectation.missing === true && expectation.text === undefined) {
    return { missing: true, text: "" };
  }
  if (expectation.missing === undefined && typeof expectation.text === "string") {
    return { missing: false, text: expectation.text };
  }
  return undefined;
}

function legacyText(key: string): string | undefined {
  try {
    const text = localStorage.getItem(key);
    return text === null ? undefined : text;
  } catch {
    return undefined;
  }
}

export function prepare() {
  if (typeof indexedDB === "undefined") {
    return {
      call: () => reply({ ok: false }),
      dispose: () => {}
    };
  }
  let disposed = false;
  let state: StoreState = "opening";
  let database: IDBDatabase | undefined;
  let next = 0;
  const settled: string[] = [];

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

  function open(): void {
    let request: IDBOpenDBRequest;
    try {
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
    transaction.onabort = () => fail();
    transaction.oncomplete = () => load();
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
    expected?: { missing: boolean; text: string }
  ): string {
    if (disposed || state === "failed") {
      return reply({ ok: false });
    }
    if (state !== "ready") {
      return reply({ ok: false, pending: true });
    }
    const db = database;
    if (!db) {
      return reply({ ok: false });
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
          const matches = expected.missing
            ? current === undefined
            : current !== undefined && current.text === expected.text;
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
      return reply({ ok: true, id });
    }
    transaction.oncomplete = () => settleFlight(id, "done");
    transaction.onabort = () =>
      settleFlight(id, verdict === "conflict" ? "conflict" : "failed");
    transaction.onerror = () => {};
    return reply({ ok: true, id });
  }

  function read(namespace: string, name: string): string {
    if (disposed || state === "failed") {
      return reply({ ok: false });
    }
    if (state !== "ready") {
      return reply({ ok: false, pending: true });
    }
    const key = documentKey(namespace, name);
    if (overlay.has(key)) {
      const text = overlay.get(key);
      return text === null
        ? reply({ ok: true, missing: true, text: "" })
        : reply({ ok: true, missing: false, text });
    }
    const text = mirror.get(key);
    return text === undefined
      ? reply({ ok: true, missing: true, text: "" })
      : reply({ ok: true, missing: false, text });
  }

  function status(id: string): string {
    if (disposed) {
      return reply({ ok: false });
    }
    const flight = flights.get(id);
    return flight === undefined
      ? reply({ ok: false })
      : reply({ ok: true, state: flight.state });
  }

  open();
  return {
    call: (input: string): string => {
      if (disposed) {
        return reply({ ok: false });
      }
      const request = parseRequest(input);
      if (!request) {
        return reply({ ok: false });
      }
      if (request.op === "ready") {
        if (state === "failed") {
          return reply({ ok: false });
        }
        return reply({ ok: true, ready: state === "ready" });
      }
      if (request.op === "status" && typeof request.id === "string") {
        return status(request.id);
      }
      const namespace = request.namespace,
        name = request.name;
      if (!validName(namespace) || !validName(name)) {
        return reply({ ok: false });
      }
      if (request.op === "read") {
        return read(namespace, name);
      }
      if (request.op === "write" && typeof request.text === "string") {
        return accept(namespace, name, request.text, false);
      }
      if (request.op === "remove") {
        return accept(namespace, name, null, false);
      }
      if (request.op === "casWrite" && typeof request.text === "string") {
        const expected = parseExpected(request.expected);
        if (expected === undefined) {
          return reply({ ok: false });
        }
        return accept(namespace, name, request.text, true, expected);
      }
      if (request.op === "casRemove") {
        const expected = parseExpected(request.expected);
        if (expected === undefined) {
          return reply({ ok: false });
        }
        return accept(namespace, name, null, true, expected);
      }
      return reply({ ok: false });
    },
    dispose: () => {
      disposed = true;
      state = "failed";
      const db = database;
      database = undefined;
      try {
        db?.close();
      } catch {}
    }
  };
}
