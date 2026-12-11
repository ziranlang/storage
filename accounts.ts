import { zx_storage_account } from "./accounts.c";
import { encodeUtf8 } from "../text/utf8";
import type { DocumentStorage } from "./documents";

export interface AccountScope {
  owner: string;
  node: string;
}

// Capture the exact identity once for the lifetime of this document scope.
export const accountDocuments: (
  storage: DocumentStorage,
  scope: AccountScope
) => DocumentStorage = (storage: DocumentStorage, scope: AccountScope) =>
  zx_storage_account(storage, scope, encodeUtf8) as DocumentStorage;
