import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";

const cases = [
  [new URL("../vite.config.ts", import.meta.url), '"http://127.0.0.1:8787"'],
  [new URL("./dev-server.mjs", import.meta.url), '"http://127.0.0.1:8787"'],
  [new URL("../../host-tools/src/config.rs", import.meta.url), "board_url: None"],
];

test("local Web entry points do not assume a fixed board address", async () => {
  for (const [sourceUrl, expectedDefault] of cases) {
    const source = await readFile(sourceUrl, "utf8");
    assert.match(source, new RegExp(expectedDefault.replaceAll(".", "\\.")));
    assert.doesNotMatch(source, /172\.29\.203\.1/);
  }
});
