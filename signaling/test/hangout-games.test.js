"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const test = require("node:test");
const { HANGOUT_GAMES } = require("../hangout-games");

test("every hangout game has a page, and every page is in the list", () => {
  const pages = fs.readdirSync(path.join(__dirname, "../games")).filter((name) => name.endsWith(".html"));
  assert.deepEqual(HANGOUT_GAMES.map((game) => `${game.id}.html`).sort(), pages.sort());
  for (const { id, name, maxPlayers } of HANGOUT_GAMES) {
    assert.match(id, /^[a-z0-9-]{1,64}$/);
    assert.ok(name && name.length <= 40);
    assert.ok(maxPlayers >= 1 && maxPlayers <= 8);
  }
});
