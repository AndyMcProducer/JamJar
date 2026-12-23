"use strict";

const assert = require("node:assert/strict");
const test = require("node:test");
const { EventEmitter } = require("node:events");
const fs = require("node:fs/promises");
const path = require("node:path");
const { hangoutSource, hangoutPlayerPage } = require("../hangout-player");
const { HangoutRelay, relayTarget } = require("../hangout-relay");
const { cleanStreamUrl } = require("../hangout-settings");

test("hangout players resolve videos, live URLs and playlists to provider embeds", async () => {
  const youtube = await hangoutSource("https://www.youtube.com/watch?v=M7lc1UVf-VE&list=PL123_ab", "studio.example");
  assert.equal(youtube.kind, "iframe");
  const url = new URL(youtube.url);
  assert.equal(url.pathname, "/embed/M7lc1UVf-VE");
  assert.equal(url.searchParams.get("list"), "PL123_ab");
  assert.equal((await hangoutSource("https://youtu.be/M7lc1UVf-VE", "studio.example")).url, "https://www.youtube.com/embed/M7lc1UVf-VE?autoplay=1");
  assert.match((await hangoutSource("https://youtube.com/playlist?list=PL123", "studio.example")).url, /embed\/videoseries\?list=PL123/);
  const twitch = new URL((await hangoutSource("https://www.twitch.tv/some_channel", "studio.example")).url);
  assert.equal(twitch.searchParams.get("channel"), "some_channel");
  assert.equal(twitch.searchParams.get("parent"), "studio.example");
  assert.equal(new URL((await hangoutSource("https://twitch.tv/videos/1234", "studio.example")).url).searchParams.get("video"), "v1234");
  assert.equal((await hangoutSource("https://cdn.example/live.m3u8", "studio.example")).kind, "hls");
  assert.equal((await hangoutSource("rtmp://broadcast.example/live/key", "studio.example")).kind, "rtmp");
  await assert.rejects(hangoutSource("javascript:alert(1)", "studio.example"));
  await assert.rejects(hangoutSource("https://youtube.com/watch?v=invalid", "studio.example"));
});

const reply = (status, body) => ({ status, ok: status === 200, json: async () => body });

test("hearthis track links use the provider player and reject injected embed URLs", async () => {
  const source = await hangoutSource("https://hearthis.at/artist/some-set/", "studio.example", async (url) => {
    assert.equal(url.origin, "https://hearthis.at");
    assert.equal(url.searchParams.get("url"), "https://hearthis.at/artist/some-set/");
    return reply(200, { html: '<iframe src="https://hearthis.at/embed/123/transparent_black/?autoplay=1&amp;style=2"></iframe>' });
  });
  assert.equal(source.kind, "iframe");
  assert.match(source.url, /autoplay=1&style=2/);
  assert.equal(source.chat, undefined);
  await assert.rejects(hangoutSource("https://hearthis.at/artist/other-set/", "studio.example", async () =>
    reply(200, { html: '<iframe src="https://malicious.example/"></iframe>' })));
});

test("hearthis live and profile links use the hearthis live player, and embed codes are accepted", async () => {
  const noFetch = async () => { throw new Error("no lookup expected"); };
  for (const link of ["https://hearthis.at/live-dj/live/", "https://hearthis.at/live-dj/", "https://hearthis.at/live-dj/embedlive/"]) {
    const live = await hangoutSource(link, "studio.example", noFetch);
    assert.equal(live.kind, "iframe");
    assert.equal(live.url, "https://hearthis.at/live-dj/embedlive/");
    assert.equal(live.link, "https://hearthis.at/live-dj/live/");
    assert.equal(live.chat, undefined);
    assert.equal(live.chatFeed, "https://api-v2.hearthis.at/live-dj/live/comments/?per_page=50");
    const page = hangoutPlayerPage(live);
    assert.match(page, /id="feed"/);
    assert.match(page, /Chat on hearthis\.at/);
  }
  assert.equal((await hangoutSource("https://hearthis.at/live-dj/live/", "studio.example", noFetch, { chat: false })).chatFeed, undefined);
  const pasted = cleanStreamUrl('<iframe src="https://hearthis.at/live-dj/embedlive/" width="100%" height="360" allowfullscreen></iframe>');
  assert.equal(pasted, "https://hearthis.at/live-dj/embedlive/");
  assert.throws(() => cleanStreamUrl("<iframe width=1></iframe>"));
  assert.throws(() => cleanStreamUrl('<iframe src="javascript:alert(1)"></iframe>'));
});

test("Twitch channels and YouTube live links come with their chat embeds", async () => {
  const twitch = await hangoutSource("https://www.twitch.tv/Some_Channel", "studio.example");
  const chat = new URL(twitch.chat);
  assert.equal(chat.origin + chat.pathname, "https://www.twitch.tv/embed/some_channel/chat");
  assert.equal(chat.searchParams.get("parent"), "studio.example");
  assert.equal((await hangoutSource("https://www.twitch.tv/videos/1234", "studio.example")).chat, undefined);
  await assert.rejects(hangoutSource("https://www.twitch.tv/directory", "studio.example"));
  assert.equal((await hangoutSource("https://www.twitch.tv/Some_Channel", "studio.example", fetch, { chat: false })).chat, undefined);
  assert.ok(!hangoutPlayerPage({ ...twitch, chat: undefined }, {}).includes("chat-frame"));
  const live = await hangoutSource("https://www.youtube.com/live/M7lc1UVf-VE", "studio.example", fetch, { youtubeKey: "" });
  const ytChat = new URL(live.chat);
  assert.equal(ytChat.origin + ytChat.pathname, "https://www.youtube.com/live_chat");
  assert.equal(ytChat.searchParams.get("v"), "M7lc1UVf-VE");
  assert.equal(ytChat.searchParams.get("embed_domain"), "studio.example");
  assert.equal((await hangoutSource("https://youtu.be/M7lc1UVf-VE", "studio.example", fetch, { youtubeKey: "" })).chat, undefined);
  const page = hangoutPlayerPage(twitch, {});
  assert.match(page, /id="chat-frame"/);
  assert.match(page, /hangoutChat/);
});

test("YouTube channel links find the running live video with the server key", async () => {
  const calls = [];
  const fetcher = async (url) => {
    calls.push(url);
    assert.equal(url.searchParams.get("key"), "server-key");
    if (url.pathname.endsWith("/channels")) return reply(200, { items: [{ contentDetails: { relatedPlaylists: { uploads: "UUabc" } } }] });
    if (url.pathname.endsWith("/playlistItems")) return reply(200, { items: [{ contentDetails: { videoId: "AAAAAAAAAAA" } }, { contentDetails: { videoId: "M7lc1UVf-VE" } }] });
    return reply(200, { items: [{ id: "AAAAAAAAAAA", snippet: { liveBroadcastContent: "none" } }, { id: "M7lc1UVf-VE", snippet: { liveBroadcastContent: "live" } }] });
  };
  const source = await hangoutSource("https://www.youtube.com/@SomeArtistTest/live", "studio.example", fetcher, { youtubeKey: "server-key" });
  assert.equal(new URL(source.url).pathname, "/embed/M7lc1UVf-VE");
  assert.equal(new URL(source.chat).searchParams.get("v"), "M7lc1UVf-VE");
  assert.equal(calls[0].searchParams.get("forHandle"), "@SomeArtistTest");
  assert.ok(!JSON.stringify(source).includes("server-key"));
  await assert.rejects(hangoutSource("https://www.youtube.com/@SomeOtherArtist", "studio.example", fetch, { youtubeKey: "" }), /live video link/);
  const channel = await hangoutSource("https://www.youtube.com/channel/UCabcdefghijklmnopqrstuv/live", "studio.example", fetch, { youtubeKey: "" });
  assert.match(channel.url, /embed\/live_stream\?channel=UCabcdefghijklmnopqrstuv/);
});

test("TikTok and Instagram live links show an open-in-app card", async () => {
  for (const [link, platform] of [["https://www.tiktok.com/@artist/live", "TikTok"], ["https://www.instagram.com/artist/live/", "Instagram"]]) {
    const source = await hangoutSource(link, "studio.example");
    assert.equal(source.kind, "unsupported");
    assert.equal(source.platform, platform);
    const page = hangoutPlayerPage(source, { title: "Room" });
    assert.match(page, new RegExp(`Open on ${platform}`));
    assert.ok(!page.includes("<iframe"));
  }
});

test("player markup escapes titles and URLs and limits media authorization to the server origin", () => {
  const html = hangoutPlayerPage({ kind: "iframe", url: 'https://example.com/?x=" onload="alert(1)' }, { title: "<script>alert(1)</script>" });
  assert.ok(!html.includes("<script>alert(1)</script>"));
  assert.ok(html.includes("&lt;script&gt;"));
  assert.ok(!html.includes(' onload="'));
  const hls = hangoutPlayerPage({ kind: "hls", url: "/hangout/stream/stream.m3u8" }, { authorization: "Bearer test" });
  assert.match(hls, /\.origin===location.origin/);
  assert.match(hls, /video controls autoplay/);
});

test("RTMP relay pins public addresses and refuses local or unsupported targets", async () => {
  const target = await relayTarget("rtmp://broadcast.example/live/key", async () => ({ address: "93.184.216.34", family: 4 }));
  assert.equal(target.url, "rtmp://93.184.216.34/live/key");
  assert.equal(target.host, "broadcast.example");
  for (const address of ["127.0.0.1", "192.168.1.1", "169.254.169.254", "10.0.0.1", "::1", "::ffff:127.0.0.1"]) {
    await assert.rejects(relayTarget(`rtmp://${address.includes(":") ? `[${address}]` : address}/live/key`));
  }
  await assert.rejects(relayTarget("file:///etc/passwd"));
});

test("RTMP relay shares a decoder between viewers and removes it when the stream stops", async () => {
  const calls = [];
  const relay = new HangoutRelay({ resolver: async () => ({ address: "93.184.216.34", family: 4 }),
    spawnProcess: (command, args, options) => {
      const child = new EventEmitter();
      child.stderr = new EventEmitter();
      child.exitCode = null;
      child.signalCode = null;
      child.kill = (signal = "SIGTERM") => { child.signalCode = signal; child.emit("exit", null); };
      calls.push({ command, args, options, child });
      return child;
    },
  });
  const room = { id: "relay-test", kind: "hangout", streamActive: true, streamMode: "url", streamUrl: "rtmp://broadcast.example/live/key" };
  try {
    await Promise.all([relay.ensure(room), relay.ensure(room)]);
    assert.equal(calls.length, 1);
    assert.ok(calls[0].args.includes("rtmp://93.184.216.34/live/key"));
    await fs.writeFile(path.join(calls[0].options.cwd, "stream.m3u8"), "#EXTM3U\n");
    assert.equal((await relay.file(room, "stream.m3u8")).toString(), "#EXTM3U\n");
    await assert.rejects(relay.file(room, "../key"));
    room.streamActive = false;
    await relay.sync(new Map([[room.id, room]]));
    assert.equal(calls[0].child.signalCode, "SIGTERM");
    await assert.rejects(fs.stat(calls[0].options.cwd));
    assert.equal(relay.relays.size, 0);
  } finally { await relay.stop(); }
});

test("every player page carries a script that parses", async () => {
  const sources = [
    await hangoutSource("https://www.twitch.tv/some_channel", "studio.example"),
    await hangoutSource("https://www.youtube.com/live/M7lc1UVf-VE", "studio.example", fetch, { youtubeKey: "" }),
    await hangoutSource("https://hearthis.at/live-dj/live/", "studio.example"),
    await hangoutSource("https://www.tiktok.com/@artist/live", "studio.example"),
    { kind: "hls", url: "/hangout/stream/stream.m3u8" },
  ];
  for (const source of sources) {
    for (const script of hangoutPlayerPage(source, { playbackUrl: "/hangout/playback" }).matchAll(/<script>([\s\S]*?)<\/script>/g)) {
      assert.doesNotThrow(() => new Function(script[1]), source.kind + " " + (source.platform ?? ""));
    }
  }
});
