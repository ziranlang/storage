import { native } from "ziran";
import type { DocumentStorage } from "./documents";

export interface AccountScope {
  owner: string;
  node: string;
}

// Capture the exact identity once for the lifetime of this document scope.
export const accountDocuments = native("storage.accountDocuments") as (
  storage: DocumentStorage,
  scope: AccountScope
) => DocumentStorage;
