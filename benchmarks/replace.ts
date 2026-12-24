// Replace a long history with a small index. Time the read, submission and
// durable receipt separately. The next iteration changes the final byte.
import { print } from "ziran";
import { documents, type DocumentWrite } from "../documents";

const storage = documents("storage-bench-replace");

function settle(write: DocumentWrite | undefined) {
  if (!write) {
    throw "rejected";
  }
  const until = Date.now() + 10000;
  while (!write.done()) {
    if (write.conflict() || write.failed() || Date.now() > until) {
      throw "write failed";
    }
  }
}

const rows = '{"habit":"walk","checked":true},'.repeat(393216);
for (let i = 0; i < 7; i++) {
  const text = rows + String(i);
  settle(storage.write("record", text));
  const start = Date.now();
  const saved = storage.read("record");
  const ready = Date.now();
  if (!saved.ok || saved.missing) {
    throw "read failed";
  }
  const next = storage.writeIf("record", "index", { text: saved.text });
  const sent = Date.now();
  settle(next);
  const end = Date.now();
  if (saved.text !== text || storage.read("record").text !== "index") {
    throw "mismatch";
  }
  print(`read=${ready - start} submit=${sent - ready} durable=${end - ready}`);
}
