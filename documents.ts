import { native, service } from "ziran";
import { zx_storage_local } from "./client.c";
import type { RemovableDocuments } from "./client";

export type {
  DocumentWrite,
  DocumentVersion,
  DocumentStorage,
  RemovableDocuments
} from "./client";

const storage = service("storage");
const digest = native("storage.digest");

export function documents(namespace: string): RemovableDocuments {
  return zx_storage_local(namespace, storage, digest) as RemovableDocuments;
}
