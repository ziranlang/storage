import { zx_storage_client } from "./client.c";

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
  digest?: () => string | undefined;
}

// One durable snapshot expectation: either the document is expected missing
// or it is expected to hold exactly this durable text.
export interface DocumentVersion {
  journal?: boolean;
  missing?: boolean;
  text?: string;
}

export type CheckpointCommit = (
  text: string,
  digestByteOffset: number
) => DocumentWrite | undefined;

export interface DocumentRead {
  ok: boolean;
  missing: boolean;
  text: string;
  checkpoint?: (spec: {
    start: number;
    end: number;
    suffix: string;
    prefix: string;
    ending: string;
  }) => CheckpointCommit | undefined;
}

export interface ReadableDocuments {
  ready: () => boolean;
  failed: () => boolean;
  read: (name: string) => DocumentRead;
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
  discard?: (prefix?: string) => boolean;
  // A text that differs after any of these documents changed, here or in
  // another process. It reads no document, so a poll can skip its reads while
  // it stays equal. Undefined means unknown: read the documents.
  version?: (names: string[]) => string | undefined;
  // A count that grows after any document of the namespace changed, here or in
  // another process. The first call starts watching. From then on a change also
  // wakes the window, so a frame handler can sleep with nextFrame. Undefined
  // means this host can't wake the window: compare version() on a timer.
  changes?: () => number | undefined;
}

export interface RemovableDocuments extends DocumentStorage {}

export interface ByteDocuments extends RemovableDocuments {
  readBytes: (name: string) => { ok: boolean; missing: boolean; bytes?: number[] };
  writeBytes: (name: string, bytes: number[]) => DocumentWrite | undefined;
}

export const documentClient = zx_storage_client as (
  namespace: string,
  transport: (request: string) => string | undefined
) => RemovableDocuments;
