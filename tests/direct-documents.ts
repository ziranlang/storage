import { print } from "ziran";
import { documents } from "../documents";
import type { DocumentWrite } from "../documents";

function settle(write: DocumentWrite | undefined, conflict = false) {
  if (write === undefined) {
    throw "write rejected";
  }
  const until = Date.now() + 5000;
  while (!write.done() && !write.conflict()) {
    if (write.failed() || Date.now() > until) {
      throw "write failed";
    }
  }
  if (write.conflict() !== conflict || write.done() === conflict) {
    throw "wrong receipt";
  }
}

const store = documents("direct-documents-test");
const name = "sample.json";
const body = "\u0000é\n界🌎".repeat(65536);
if (!store.read(name).missing) {
  throw "expected an empty private profile";
}
settle(store.writeIf(name, body, { missing: true }));
if (store.read(name).text !== body) {
  throw "text changed";
}
settle(store.writeIf(name, "stale", { text: "" }), true);
settle(store.writeIf(name, "stale", { missing: true }), true);
settle(store.writeIf(name, "stale", { text: body.slice(0, -2) }), true);
settle(store.writeIf(name, "stale", { text: body + "!" }), true);
settle(store.writeIf(name, "stale", { text: body.slice(0, -2) + "🌍" }), true);
if (store.read(name).text !== body) {
  throw "conflict replaced data";
}
const first = store.writeIf(name, "", { text: body });
const second = store.writeIf(name, "stale", { text: body });
settle(first);
settle(second, true);
const empty = store.read(name);
if (!empty.ok || empty.missing || empty.text !== "") {
  throw "empty document lost";
}
if (store.write("bad\u0000name", "invalid") !== undefined) {
  throw "invalid name accepted";
}
settle(store.writeIf(name, "replaced", { text: "" }));
if (store.read(name).text !== "replaced") {
  throw "empty expectation failed";
}
settle(store.write(name, body));
settle(store.removeIf(name, { text: body }));
if (!store.read(name).missing) {
  throw "remove failed";
}
print(
  "PASS unicode, empty documents, conflicts, invalid names and conditional removal"
);
