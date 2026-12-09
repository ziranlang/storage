import { parseJson } from "ziran";
import { isObject } from "../json/json";

// One accepted change. Providers accept the request and settle its durability
// asynchronously; done() reports the change durably committed and failed()
// reports it permanently failed. Callers keep polling across frames and may
// surface success only after done(). A settled handle answers without
// touching the provider again. conflict() reports a compare-and-write whose
// durable row no longer matched the expectation: the durable data is
// preserved and the caller rereads and redoes the change.
export interface DocumentWrite {
  done: () => boolean;
  failed: () => boolean;
  conflict: () => boolean;
}

// One durable snapshot expectation: either the document is expected missing
// or it is expected to hold exactly this durable text.
export interface DocumentVersion {
  missing?: boolean;
  text?: string;
}

export interface ReadableDocuments {
  ready: () => boolean;
  failed: () => boolean;
  read: (name: string) => { ok: boolean; missing: boolean; text: string };
}

export interface DocumentStorage extends ReadableDocuments {
  write: (name: string, text: string) => DocumentWrite | undefined;
  remove: (name: string) => DocumentWrite | undefined;
  writeIf: (
    name: string,
    text: string,
    expected: DocumentVersion
  ) => DocumentWrite | undefined;
  removeIf: (name: string, expected: DocumentVersion) => DocumentWrite | undefined;
}

export interface RemovableDocuments extends DocumentStorage {}

type Request = Record<string, unknown>;
type Invoke = (request: Request) => Request | undefined;

function decode(response: string | undefined): Request | undefined {
  if (response === undefined) {
    return undefined;
  }
  const parsed = parseJson(response);
  return parsed.ok && isObject(parsed.value) ? parsed.value : undefined;
}

function settled(done: boolean): DocumentWrite {
  return {
    done: () => done,
    failed: () => false,
    conflict: () => false
  };
}

function conflicting(): DocumentWrite {
  return {
    done: () => false,
    failed: () => false,
    conflict: () => true
  };
}

// Polls the provider for the durability of one accepted write. A reply
// without the pending marker means the provider is gone or lost the flight,
// so the write counts as failed instead of pending forever.
function ticket(invoke: Invoke, id: string): DocumentWrite {
  let state: "pending" | "done" | "failed" | "conflict" = "pending";
  function poll(): "pending" | "done" | "failed" | "conflict" {
    if (state !== "pending") {
      return state;
    }
    const reply = invoke({ op: "status", id });
    if (reply !== undefined && reply.ok === true) {
      if (reply.state === "done") {
        state = "done";
      }
      if (reply.state === "failed") {
        state = "failed";
      }
      if (reply.state === "conflict") {
        state = "conflict";
      }
    } else if (reply === undefined || reply.pending !== true) {
      state = "failed";
    }
    return state;
  }
  return {
    done: () => poll() === "done",
    failed: () => poll() === "failed",
    conflict: () => poll() === "conflict"
  };
}

// Repeats one change request while the provider is still opening its store,
// then follows the accepted flight until it settles. Rejection is terminal:
// polling that handle must never resubmit a failed change to a recovered host.
function retrying(invoke: Invoke, request: Request): DocumentWrite {
  let accepted: DocumentWrite | undefined;
  let rejected = false;
  function poll(): "pending" | "done" | "failed" | "conflict" {
    if (rejected) {
      return "failed";
    }
    if (accepted === undefined) {
      const reply = invoke(request);
      if (reply !== undefined && reply.ok === true) {
        if (reply.conflict === true) {
          accepted = conflicting();
        } else if (typeof reply.id === "string") {
          accepted = ticket(invoke, reply.id);
        } else {
          accepted = settled(true);
        }
      } else if (reply === undefined || reply.pending !== true) {
        rejected = true;
        return "failed";
      }
    }
    if (accepted === undefined) {
      return "pending";
    }
    if (accepted.done()) {
      return "done";
    }
    if (accepted.conflict()) {
      return "conflict";
    }
    return accepted.failed() ? "failed" : "pending";
  }
  return {
    done: () => poll() === "done",
    failed: () => poll() === "failed",
    conflict: () => poll() === "conflict"
  };
}

// Compose the same durable write and CAS handles over an explicit document
// transport, for example when a host grants one private directory to a guest.
export function documentClient(
  namespace: string,
  transport: (request: string) => string | undefined
): RemovableDocuments {
  function invoke(request: Request): Request | undefined {
    return decode(transport(JSON.stringify(request)));
  }

  function accept(
    reply: Record<string, unknown> | undefined,
    request: Record<string, unknown>
  ): DocumentWrite | undefined {
    if (reply !== undefined && reply.ok === true) {
      return typeof reply.id === "string" ? ticket(invoke, reply.id) : settled(true);
    }
    if (reply !== undefined && reply.ok === false && reply.pending === true) {
      return retrying(invoke, request);
    }
    return undefined;
  }
  function compare(
    reply: Record<string, unknown> | undefined,
    request: Record<string, unknown>
  ): DocumentWrite | undefined {
    if (reply !== undefined && reply.ok === true) {
      if (reply.conflict === true) {
        return conflicting();
      }
      return typeof reply.id === "string" ? ticket(invoke, reply.id) : settled(true);
    }
    if (reply !== undefined && reply.ok === false && reply.pending === true) {
      return retrying(invoke, request);
    }
    return undefined;
  }
  function validVersion(
    expected: DocumentVersion
  ): Record<string, unknown> | undefined {
    if (expected.missing === true && expected.text === undefined) {
      return { missing: true };
    }
    if (expected.missing === undefined && typeof expected.text === "string") {
      return { text: expected.text };
    }
    return undefined;
  }
  return {
    read: (name: string) => {
      const reply = invoke({ op: "read", namespace, name });
      return reply !== undefined &&
        reply.ok === true &&
        typeof reply.missing === "boolean" &&
        typeof reply.text === "string"
        ? { ok: true, missing: reply.missing, text: reply.text }
        : { ok: false, missing: false, text: "" };
    },
    write: (name: string, text: string) => {
      const request = { op: "write", namespace, name, text };
      return accept(invoke(request), request);
    },
    remove: (name: string) => {
      const request = { op: "remove", namespace, name };
      return accept(invoke(request), request);
    },
    writeIf: (name: string, text: string, expected: DocumentVersion) => {
      const version = validVersion(expected);
      if (version === undefined) {
        return undefined;
      }
      const request = { op: "casWrite", namespace, name, text, expected: version };
      return compare(invoke(request), request);
    },
    removeIf: (name: string, expected: DocumentVersion) => {
      const version = validVersion(expected);
      if (version === undefined) {
        return undefined;
      }
      const request = { op: "casRemove", namespace, name, expected: version };
      return compare(invoke(request), request);
    },
    ready: () => {
      const reply = invoke({ op: "ready" });
      return reply !== undefined && reply.ok === true && reply.ready === true;
    },
    failed: () => {
      const reply = invoke({ op: "ready" });
      return reply === undefined || reply.ok !== true;
    }
  };
}
