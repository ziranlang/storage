import { service } from "ziran/host";
import { documentClient } from "./client";
import type { RemovableDocuments } from "./client";

export type {
  DocumentWrite,
  DocumentVersion,
  DocumentStorage,
  RemovableDocuments
} from "./client";

const storage = service("storage");

export function documents(namespace: string): RemovableDocuments {
  return documentClient(namespace, storage);
}
