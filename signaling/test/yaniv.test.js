"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const test = require("node:test");

// The rules are the part of the page without any DOM or network in it.
const page = fs.readFileSync(path.join(__dirname, "../games/yaniv.html"), "utf8");
const rules = page.split("/* rules:start */")[1].split("/* rules:end */")[0];
const { meld, takeable, settle, addScore, makeDeck, handTotal, createTable } = new Function(
  `${rules}; return { meld, takeable, settle, addScore, makeDeck, handTotal, createTable };`)();

let next = 0;
const card = (r, s = 0) => ({ i: next++, r, s });
const ranks = (m) => m && m.cards.map((c) => c.r);

function seeded(seed) {
  return () => {
    seed = seed + 0x6d2b79f5 | 0;
    let t = Math.imul(seed ^ seed >>> 15, 1 | seed);
    t = t + Math.imul(t ^ t >>> 7, 61 | t) ^ t;
    return ((t ^ t >>> 14) >>> 0) / 4294967296;
  };
}

test("Yaniv: single cards, sets and runs may be laid, with Jokers", () => {
  assert.equal(meld([]), null);
  assert.equal(meld([card(9)]).kind, "single");
  assert.equal(meld([card(9, 0), card(9, 1)]).kind, "set");
  assert.equal(meld([card(9, 0), card(0)]).kind, "set");
  assert.equal(meld([card(9, 0), card(8, 0)]), null);
  assert.deepEqual(ranks(meld([card(7), card(5), card(6)])), [5, 6, 7]);
  assert.equal(meld([card(5), card(6), card(7, 1)]), null);
  assert.equal(meld([card(5), card(5), card(6)]), null);
  assert.deepEqual(ranks(meld([card(5), card(0), card(7)])), [5, 0, 7]);
  assert.deepEqual(ranks(meld([card(12), card(13), card(0)])), [0, 12, 13]);
  assert.deepEqual(ranks(meld([card(5), card(6), card(0)])), [5, 6, 0]);
  assert.equal(meld([card(5), card(0), card(8)]), null);
  assert.equal(meld([card(12), card(13), card(1)]), null, "the Ace is low");
  const run = meld([card(5), card(6), card(7)]);
  assert.deepEqual(takeable(run).map((c) => c.r), [5, 7]);
  assert.equal(takeable(meld([card(4, 0), card(4, 1), card(4, 2)])).length, 3);
});

test("Yaniv: scoring, Assaf and halving", () => {
  assert.equal(handTotal([card(1), card(10), card(13), card(0)]), 21);
  assert.deepEqual(settle([{ id: 0, total: 5 }, { id: 1, total: 6 }, { id: 2, total: 20 }], 0),
    { assaf: false, best: [0], add: { 0: 0, 1: 6, 2: 20 } });
  assert.deepEqual(settle([{ id: 0, total: 5 }, { id: 1, total: 5 }, { id: 2, total: 20 }], 0),
    { assaf: true, best: [1], add: { 0: 35, 1: 0, 2: 20 } });
  assert.equal(addScore(40, 10, 100), 25);
  assert.equal(addScore(90, 10, 100), 50);
  assert.equal(addScore(50, 0, 100), 50, "a round without points halves nothing");
  assert.equal(addScore(90, 11, 100), 101);
});

test("Yaniv: only the player to move may move, with their own cards", () => {
  const table = createTable(() => {}, seeded(1));
  const [a, b] = [table.addPlayer("Ann"), table.addPlayer("Ann")];
  assert.notEqual(a.name, b.name);
  table.newRound();
  const [mover, other] = table.G.turn === 0 ? [a, b] : [b, a];
  assert.equal(table.play(other, [other.hand[0].i], "deck"), false);
  assert.equal(table.play(mover, [other.hand[0].i], "deck"), false);
  assert.equal(table.play(mover, [mover.hand[0].i, mover.hand[0].i], "deck"), false);
  assert.equal(table.play(mover, [mover.hand[0].i], other.hand[0].i), false);
  assert.equal(table.play(mover, "x", "deck"), false);
  mover.hand = [card(13), card(12)];
  assert.equal(table.call(mover), false, "20 points are too many to call");
  const seen = table.view(mover).players;
  assert.equal(seen.filter((p) => p.hand).length, 1);
  assert.equal(JSON.stringify(table.view(mover)).includes(`"i":${other.hand[0].i},`), false);
  assert.equal(table.addPlayer("Late"), null);
});

test("Yaniv: bots finish whole games and no card is lost", () => {
  for (let seed = 1; seed <= 60; seed++) {
    const random = seeded(seed), players = 2 + seed % 7;
    const table = createTable(() => {}, random);
    for (let k = 0; k < players; k++) table.addPlayer("Bot", true);
    table.G.opt.call = seed % 2 ? 7 : 5;
    let moves = 0, rounds = 0;
    while (table.G.ph !== "over") {
      table.newRound();
      moves = 0;
      rounds++;
      const dealt = makeDeck(table.alive().length > 5 ? 2 : 1).length;
      while (table.G.ph === "play") {
        const { deck, used, laid, players: all } = table.G;
        const ids = [...deck, ...used, ...laid.cards, ...all.flatMap((p) => p.hand)].map((c) => c.i);
        assert.equal(new Set(ids).size, ids.length);
        assert.ok(ids.length === dealt);
        const turn = table.G.turn;
        table.botTurn();
        assert.ok(table.G.ph !== "play" || table.G.turn !== turn, "a bot always moves");
        assert.ok(++moves < 2000, `seed ${seed}: a round never ends`);
      }
    }
    assert.equal(table.alive().length, 1);
    assert.ok(rounds < 200);
  }
});

test("Yaniv: a player who leaves does not stop the game", () => {
  const table = createTable(() => {}, seeded(5));
  const [a, b, c] = ["A", "B", "C"].map((name) => table.addPlayer(name));
  table.newRound();
  const mover = table.G.players[table.G.turn];
  table.leave(mover);
  assert.equal(table.G.ph, "play");
  assert.notEqual(table.G.players[table.G.turn], mover);
  const rest = [a, b, c].filter((p) => p !== mover);
  table.leave(rest[0]);
  assert.equal(table.G.ph, "over");
  assert.match(table.G.msg, new RegExp(`${rest[1].name} wins the game`));
  assert.ok(table.addPlayer("D"), "others may join between games");
  table.newRound();
  assert.deepEqual(table.G.players.map((p) => p.name), [rest[1].name, "D"]);
});
