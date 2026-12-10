import { native, service } from "ziran";
import type { RemovableDocuments } from "./client";

export type {
  DocumentWrite,
  DocumentVersion,
  DocumentStorage,
  RemovableDocuments
} from "./client";

const storage = service("storage");
const localDocuments = native("storage.localDocuments") as (
  namespace: string,
  transport: (request: string) => string | undefined
) => RemovableDocuments;

export function documents(namespace: string): RemovableDocuments {
  return localDocuments(namespace, storage);
}
