import assert from "node:assert/strict";
import { test } from "node:test";
import { TEMPLATES } from "./bots.ts";
import { decode, encode, MAX_SOURCE } from "./share.ts";

test("a bot survives the trip through a link", async () => {
  for (const code of [...TEMPLATES.map((t) => t.code), "", "// 価格 £ 🙂\n"]) {
    const link = await encode(code);
    assert.match(link, /^[\w-]*$/); // needs no escaping
    assert.equal(await decode(link), code);
  }
});

test("damaged or oversized links give null", async () => {
  const good = await encode(TEMPLATES[0].code);
  for (const bad of ["%%%", "abc", good.slice(0, good.length / 2)]) assert.equal(await decode(bad), null);
  assert.equal(await decode(await encode("x".repeat(MAX_SOURCE + 1))), null);
  assert.equal(await decode(await encode("x".repeat(50_000_000))), null);
});
