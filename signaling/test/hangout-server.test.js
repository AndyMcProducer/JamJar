"use strict";

// Drives the real server with two WebSocket peers: the owner and a guest.
const assert = require("node:assert/strict");
const test = require("node:test");
const { spawn } = require("node:child_process");
const path = require("node:path");
const WebSocket = require("ws");

const PORT = 18000 + (process.pid % 2000);
const HTTP = `http://127.0.0.1:${PORT}`;
let server;

test.before(async () => {
  server = spawn(process.execPath, [path.join(__dirname, "..", "server.js")],
    { env: { ...process.env, SIGNAL_HOST: "127.0.0.1", SIGNAL_PORT: String(PORT) }, stdio: "ignore" });
  for (let i = 0; i < 100; ++i) {
    try { if ((await fetch(`${HTTP}/healthz`)).ok) return; } catch { /* still starting */ }
    await new Promise((resolve) => setTimeout(resolve, 50));
  }
  throw new Error("server did not start");
});
test.after(() => server?.kill());

async function join(roomId, peerId) {
  const socket = new WebSocket(`ws://127.0.0.1:${PORT}`);
  const inbox = [];
  const waiting = [];
  socket.on("message", (raw) => {
    inbox.push(JSON.parse(raw));
    for (const check of [...waiting]) check();
  });
  await new Promise((resolve, reject) => { socket.once("open", resolve); socket.once("error", reject); });
  const peer = {
    peerId, socket,
    send: (message) => socket.send(JSON.stringify(message)),
    next: (type) => new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error(`no ${type} for ${peerId}`)), 2000);
      const check = () => {
        const index = inbox.findIndex((message) => message.type === type);
        if (index < 0) return;
        clearTimeout(timer);
        waiting.splice(waiting.indexOf(check), 1);
        resolve(inbox.splice(index, 1)[0]);
      };
      waiting.push(check);
      check();
    }),
  };
  peer.send({ type: "join", roomId, peerId, displayName: peerId, kind: "hangout", mode: "realtime" });
  await peer.next("welcome");
  return peer;
}

const at = (route, room, peer) => `${HTTP}/hangout/${route}?room=${room}&peer=${peer.peerId}`;
const put = (room, peer, body) => fetch(at("playback", room, peer),
  { method: "PUT", headers: { "content-type": "application/json" }, body: JSON.stringify(body) });

test("a guest can work out the owner's playback position", async () => {
  const owner = await join("sync-room", "sync-owner");
  const guest = await join("sync-room", "sync-guest");
  const streamUrl = "https://cdn.example/film.mp4";
  owner.send({ type: "hangout-settings", streamMode: "url", streamUrl, streamActive: true });
  assert.equal((await guest.next("hangout-changed")).hangout.streamActive, true);

  assert.equal((await put("sync-room", owner, { paused: false, position: 42, sourceUrl: streamUrl })).status, 200);
  await new Promise((resolve) => setTimeout(resolve, 300));
  const state = await (await fetch(at("playback", "sync-room", guest))).json();
  // the same sum the player page does
  const position = state.position + (state.serverNow - state.updatedAt) / 1000;
  assert.ok(position > 42.2 && position < 44, `position ${position}`);
  assert.equal(state.owner, false);

  assert.equal((await put("sync-room", guest, { paused: true, position: 0, sourceUrl: streamUrl })).status, 403);
  assert.equal((await put("sync-room", owner, { paused: true, position: 1, sourceUrl: "https://old.example/" })).status, 409);

  // retitling keeps everyone where they are; a new link starts over
  owner.send({ type: "hangout-settings", streamTitle: "Film night", streamUrl });
  await guest.next("hangout-changed");
  assert.equal((await (await fetch(at("playback", "sync-room", guest))).json()).position, 42);
  owner.send({ type: "hangout-settings", streamUrl: "https://cdn.example/other.mp4" });
  await guest.next("hangout-changed");
  assert.equal((await (await fetch(at("playback", "sync-room", guest))).json()).position, 0);
  owner.socket.close(); guest.socket.close();
});

test("hearthis live rooms serve the player with its chat, which the owner can switch off", async () => {
  const owner = await join("hearthis-room", "hearthis-owner");
  owner.send({ type: "hangout-settings", streamMode: "url", streamUrl: "https://hearthis.at/live-dj/live/", streamActive: true });
  await owner.next("hangout-accepted");
  let page = await (await fetch(at("player", "hearthis-room", owner))).text();
  assert.match(page, /https:\/\/hearthis\.at\/live-dj\/embedlive\//);
  assert.match(page, /id="feed"/);
  owner.send({ type: "hangout-settings", streamChat: false });
  await owner.next("hangout-accepted");
  page = await (await fetch(at("player", "hearthis-room", owner))).text();
  assert.doesNotMatch(page, /id="feed"/);
  // a link the provider rules refuse becomes a readable card
  owner.send({ type: "hangout-settings", streamUrl: "https://youtube.com/watch?v=bad" });
  await owner.next("hangout-accepted");
  page = await (await fetch(at("player", "hearthis-room", owner))).text();
  assert.match(page, /Invalid YouTube video ID/);
  owner.socket.close();
});

test("games share one lobby per session and respect the player list", async () => {
  const owner = await join("game-room", "game-owner");
  const guest = await join("game-room", "game-guest");
  const lobby = async (peer) => {
    const response = await fetch(at("game", "game-room", peer) + "&game=battleships");
    if (!response.ok) return null;
    return JSON.parse(/__JAMJAR_HANGOUT_GAME__=(\{.*?\});<\/script>/.exec(await response.text())[1]);
  };
  owner.send({ type: "hangout-settings", streamMode: "game", streamGame: "battleships", streamActive: true });
  await owner.next("hangout-accepted");
  const [first, second] = [await lobby(owner), await lobby(guest)];
  assert.equal(first.roomId, second.roomId);
  assert.deepEqual([first.owner, second.owner], [true, false]);
  owner.send({ type: "hangout-settings", gamePlayers: ["game-owner"] });
  await owner.next("hangout-accepted");
  assert.equal(await lobby(guest), null);
  owner.send({ type: "hangout-settings", gamePlayers: ["game-guest"] });
  assert.equal((await owner.next("error")).code, "invalid-game-players");
  owner.send({ type: "hangout-settings", streamMode: "webcam", streamGame: "", streamActive: false });
  assert.deepEqual((await owner.next("hangout-accepted")).hangout.gamePlayers, []);
  owner.send({ type: "hangout-settings", streamMode: "game", streamGame: "battleships", streamActive: true });
  await owner.next("hangout-accepted");
  assert.notEqual((await lobby(owner)).roomId, first.roomId);
  owner.send({ type: "hangout-settings", streamGame: "yaniv" });
  const { hangout } = await owner.next("hangout-accepted");
  assert.ok(hangout.games.some((game) => game.id === "yaniv" && game.name === "Yaniv"), "the app's menu");
  const yaniv = await fetch(at("game", "game-room", owner) + "&game=yaniv");
  assert.equal(yaniv.status, 200);
  assert.match(await yaniv.text(), /<title>Yaniv<\/title>/);
  owner.socket.close(); guest.socket.close();
});

test("only the owner changes settings, bad links change nothing, and tips go to PayPal", async () => {
  const owner = await join("rules-room", "rules-owner");
  const guest = await join("rules-room", "rules-guest");
  guest.send({ type: "hangout-settings", streamTitle: "mine" });
  assert.equal((await guest.next("error")).code, "not-hangout-owner");
  for (const tipJarUrl of ["http://paypal.me/x", "https://paypal.me.evil.example/x", "https://user@paypal.me/x", "https://paypal.com/x?next=https://evil.example"]) {
    owner.send({ type: "hangout-settings", tipJarUrl });
    assert.equal((await owner.next("error")).code, "invalid-tip-jar");
  }
  owner.send({ type: "hangout-settings", streamTitle: "changed", streamMode: "url", streamActive: true });
  assert.equal((await owner.next("error")).code, "missing-stream-url");
  owner.send({ type: "hangout-settings", tipJarUrl: "https://paypal.me/jamjar", tipJarEnabled: true });
  const { hangout } = await owner.next("hangout-accepted");
  assert.equal(hangout.streamTitle, "");
  assert.equal(hangout.tipJarUrl, "https://paypal.me/jamjar");
  assert.equal(owner.socket.readyState, WebSocket.OPEN);
  owner.socket.close(); guest.socket.close();
});
