import { print } from "ziran";
import { documents } from "../documents";

const store = documents("checkpoint-recovery");
if (
  store.read("pending").text !== "committed" ||
  store.read("staging").text !== "committed" ||
  store.read("renamed").text !== "committed" ||
  store.read("replaced").text !== "newer"
) {
  throw "journal recovery failed";
}
print("PASS SIGKILL before and after rename, recovery and newer document preserved");
