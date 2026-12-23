"use strict";

const assert = require("node:assert/strict");
const test = require("node:test");
const { createHmac } = require("node:crypto");
const { createIceServers } = require("../ice-servers");

test("STUN works without any settings, and no relay is invented", () => {
  const servers = createIceServers({})();
  assert.equal(servers.length, 1);
  assert.ok(servers[0].urls.every((url) => url.startsWith("stun:")));
  assert.deepEqual(createIceServers({ SIGNAL_STUN_URLS: "" })(), []);
});

test("a shared secret gives each member a signed login that expires", () => {
  const issue = createIceServers({ SIGNAL_TURN_URLS: "turn:relay.example:3478?transport=udp", SIGNAL_TURN_SECRET: "shh" });
  const now = 1_800_000_000_000;
  const [, first] = issue(now);
  const [, second] = issue(now);
  assert.equal(Number(first.username.split(":")[0]), now / 1000 + 86_400);
  assert.equal(first.credential, createHmac("sha1", "shh").update(first.username).digest("base64"));
  assert.notEqual(first.username, second.username);
  assert.ok(!JSON.stringify(first).includes("shh"));
});

test("a fixed login is passed on, and incomplete settings are refused", () => {
  const TURN = "turn:relay.example:3478";
  assert.deepEqual(createIceServers({ SIGNAL_TURN_URLS: TURN, SIGNAL_TURN_USERNAME: "u", SIGNAL_TURN_CREDENTIAL: "p" })()[1],
    { urls: [TURN], username: "u", credential: "p" });
  assert.throws(() => createIceServers({ SIGNAL_TURN_URLS: TURN }));
  assert.throws(() => createIceServers({ SIGNAL_TURN_URLS: TURN, SIGNAL_TURN_USERNAME: "u" }));
  assert.throws(() => createIceServers({ SIGNAL_TURN_SECRET: "shh" }));
  assert.throws(() => createIceServers({ SIGNAL_TURN_URLS: "https://relay.example" }));
});
