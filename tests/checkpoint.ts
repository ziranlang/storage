import { print } from "ziran";
import { documents, type DocumentWrite } from "../documents";
import { accountDocuments } from "../accounts";
import { sha256 } from "../../crypto/sha256";

const files = documents("checkpoint-test");
const scope = { owner: "fixture", node: "local" };
const store = accountDocuments(files, scope);
const name = "record";
const value = "row🌍\u0000".repeat(62000);
const original = "日" + value + "🌎";
const zeros = "0".repeat(64);

function wait(w: DocumentWrite | undefined, conflict = false) {
  if (!w) {
    throw "rejected";
  }
  const until = Date.now() + 10000;
  while (!w.done() && !w.conflict()) {
    if (w.failed() || Date.now() > until) {
      throw "failed";
    }
  }
  if (w.conflict() !== conflict) {
    throw "conflict";
  }
}

wait(store.write(name, original));
const read = store.read(name);
if (!read.checkpoint) {
  throw "unsupported";
}
const spec = {
  suffix: "-data",
  start: 1,
  end: 1 + value.length,
  prefix: "[",
  ending: "]"
};
if (
  read.checkpoint({ ...spec, start: 1.5 }) ||
  read.checkpoint({ ...spec, start: 5 })
) {
  throw "accepted fractional or split-surrogate range";
}
const write = read.checkpoint(spec);
const stale = read.checkpoint({ ...spec, suffix: "-old" });
if (!write || !stale) {
  throw "preparation failed";
}
if (read.checkpoint({ ...spec, suffix: "../bad" })) {
  throw "unsafe path";
}
const receipt = write("new-" + zeros, 4);
wait(receipt);
const body = "[" + value + "]";
const head = "new-" + sha256(body);
if (receipt?.digest?.() !== sha256(body)) {
  throw "receipt digest";
}
if (store.read(name).text !== head || store.read(name + "-data").text !== body) {
  throw "snapshot mismatch";
}
wait(stale(zeros, 0), true);
if (!store.read(name + "-old").missing || !files.read(name).missing) {
  throw "leaked snapshot";
}
wait(store.writeIf(name, "updated", { text: head, journal: true }));
wait(store.writeIf(name, "wrong", { text: head, journal: true }), true);
if (store.read(name).text !== "updated") {
  throw "stale overwrite";
}
const collision = store.read(name).checkpoint?.({ ...spec, start: 0, end: 1 });
if (!collision) {
  throw "collision preparation";
}
const blocked = collision(zeros, 0);
const limit = Date.now() + 5000;
while (blocked && !blocked.failed()) {
  if (blocked.done() || blocked.conflict() || Date.now() > limit) {
    throw "unexpected collision result";
  }
}
if (store.read(name + "-data").text !== body || store.read(name).text !== "updated") {
  throw "overwrote a published generation";
}
print("PASS checkpoint, scoped edit, digest, stale writers, journal");
