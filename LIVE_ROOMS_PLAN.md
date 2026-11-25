# JamJar Live Rooms Plan — realtime / interval / hangout

Goal: bring JamJar up to the ohmstudio-desktop "live" experience. One app,
three room types the user picks when joining:

| Type       | Media path                                        | Reference                    |
|------------|---------------------------------------------------|------------------------------|
| Jam        | Realtime WebRTC A/V (Opus + H.264 RTP tracks)     | ohmstudio `Jams` / JamSession |
| Interval   | NINJAM-style interval takes, N+2 playout          | existing JamJar pipeline     |
| Hangout    | Synced YouTube/video + 2 PeerJS games + optional cam | ohmstudio `BundleHangout`  |

Decisions already made:

- Signaling: extend JamJar's own `signaling/server.js` (no ohmstudio
  server-node dependency — JamJar has no accounts, peers are `peerId` +
  `displayName`).
- Interval audio: dedicated 48 kHz capture/playout stream (already how
  JamJar works).
- Interval video: VP8 frames packaged into intervals instead of the
  current H.264 path (simpler; matches ohmstudio's libvpx stack).
- Hangouts: full parity for synced YouTube + the two games
  (battleships, three-card stud).
- UI: restyle `web/index.html` room view after ohmstudio's live-jam
  layout (big stage on top, member/peer row on the bottom).

---

## 1. Current state inventory

### JamJar (already built)

- `Source/IntervalProtocol.h` — `RoomIntervalClock`, `AvIntervalMetadata`,
  timing revisions, 48 kHz sample-exact interval math.
- `Source/AvIntervalTransport.*`, `AvIntervalPayload.*` — `NJMF`/`NJFG`
  manifest+fragment envelopes, `IntervalReassembler`, CRC32, audio-first
  ordering.
- `Source/AudioIntervalAssembler.*`, `AudioIntervalEncodePipeline.*`,
  `OpusIntervalCodec.*` — PCM → Opus → `NJAU` → fragments.
- `Source/IntervalReceivePipeline.*`, `AvIntervalPlayoutScheduler.*` —
  reassembly, decode, synchronized N+2 release.
- `Source/IntervalMediaWorker.*` — orchestration thread.
- `Source/VideoIntervalEncodePipeline.*` + `CameraIntervalBridge.*` +
  `MediaFoundationVideo.*` — H.264 interval path (to be replaced by VP8,
  see §4.4).
- `Source/RealtimeMediaWorker.*`, realtime branches in
  `NativeSignalingTransport.*` — realtime RTP A/V path exists; needs
  audit for completeness (see §4.2).
- `Source/NativeSignalingTransport.*` — WS signaling + libdatachannel;
  data channels `ninjam-control-v1` (JSON) and `ninjam-interval-v1`
  (binary). `signaling/server.js` already accepts `mode: "interval" |
  "realtime"` on join and rejects mode mismatches.
- `web/index.html` (~7.5k lines) — single-file WebView2 UI: room join,
  audio/camera setup, interval transport deck, peer list.
- `CompanionEngine.*` — bridges web UI ↔ native; room clock offset
  freezing, timing-change scheduling, remote audio/video playout.

### ohmstudio-desktop (reference, read-only)

- `client/jam/JamSession.*` — one `rtc::PeerConnection` per peer,
  Opus audio track (96 kb/s, 10 ms) + VP8 video track (~700 kb/s,
  640 px, 30 fps), offerer = joiner, `gen` stale-signal guard.
- `client/jam/JamVideo.*` — MF capture → libvpx VP8 encode → RTP
  packetize; `JamVideoDecoder` (libvpx decode) → `JamFrameStore`.
- `client/jam/JamEngine.*` — DAW aux I/O or own PortAudio stream,
  48 kHz `_send_ring` tap of the local mix.
- `client/jam/BundleJam*` — live-jam UI: header (meters, master, cams,
  pop-out, leave), local card (cam + channel strips), peer cards
  (video + fader + mute).
- `client/jam/BundleHangout.*`, `BundleHangoutPanel.*`,
  `HangoutStreamPlayer.*`, `HangoutBrowserPlayer.*` — hangout UI:
  big stream area (creator cam or external player), member squares
  that become live cams, stream URL/game controls, tip jar.
- `server-node/src/http/hangout-player.js` — builds the synced-player
  HTML page (YouTube iframe API / Twitch / HLS / direct video) with
  server-authoritative playback state `{paused, position, revision,
  videoId, serverNow}`; owner PUTs, everyone polls ~2 Hz and drift-
  corrects.
- `server-node/src/http/hangout-relay.js` — optional ffmpeg RTMP→HLS
  relay (public broadcaster addresses only).
- `server-node/src/http/games/battleships.html` (272 lines) and
  `three-card-stud.html` (176 lines) — self-contained games that use
  **PeerJS cloud** for P2P game state; hangout mode injects
  `window.__OHM_HANGOUT_GAME__ = {roomId, roomName, username, owner}`
  and prefixes PeerJS ids with `ohm-bs-`/similar so hangout games get
  fresh rooms per session.
- `server-node/src/jam-rooms.js` — room model with `kind`
  (`jam`|`hangout`), `streamMode` (`webcam`|`url`|`game`), `streamUrl`,
  `streamGame`, `streamActive`, `playback` revisioned blob, game player
  selection.

---

## 2. Target architecture

### 2.1 Room types on the signaling server

Extend `signaling/server.js` room model:

```js
room = {
  id, mode,            // existing: "interval" | "realtime"
  kind,                // NEW: "jam" | "hangout"  (default "jam")
  peers, hostPeerId,
  timing, pendingTiming,// interval rooms only
  hangout: {           // hangout rooms only
    streamMode,        // "webcam" | "url" | "game"
    streamUrl, streamTitle, streamGame, streamActive,
    ownerPeerId,
    playback: { paused, position, videoId, revision, updatedAtMs },
    gamePlayers: []
  }
}
```

- `join` accepts `kind` (default `"jam"`); interval timing rules apply
  only when `kind === "jam" && mode === "interval"`.
- New control messages (reuse existing `control` relay or add typed
  messages): `hangout-settings` (owner-only), `playback-update`
  (owner-only → bumps `revision`, stamps `serverNowMs`, broadcasts),
  `game-select` (owner picks which members play).
- Room directory (`list-rooms` / `/rooms`) exposes kind + hangout
  summary so the UI can badge rooms.

### 2.2 HTTP endpoints on the signaling server

Mirror ohmstudio's shape but keyed by `roomId` + `peerId` (no accounts;
the WebView already knows both after join — pass them as query params
or headers, validate against room membership):

- `GET /hangout/player?room=<id>&peer=<pid>` → synced player HTML page
  (port of `hangout-player.js`; YouTube iframe API, HLS via hls.js,
  direct video; `playbackUrl` points back at our server).
- `GET /hangout/playback?room=<id>&peer=<pid>` → `{paused, position,
  videoId, revision, serverNowMs, owner}` (any member).
- `PUT /hangout/playback?room=<id>&peer=<pid>` → owner-only update;
  bumps revision, returns new state.
- `GET /hangout/game?room=<id>&peer=<pid>&game=<name>` → game HTML with
  injected `__JAMJAR_HANGOUT_GAME__ = {roomId, roomName, peerId,
  displayName, owner}`; roomId derived from `roomId:playbackRevision`
  like ohmstudio so restart = fresh PeerJS room.
- `POST /hangout/stream` (owner) → set streamMode/url/game/active;
  broadcasts `hangout-changed` to room peers over WS.
- RTMP→HLS relay (`hangout-relay.js` port): **phase 2, optional** —
  requires ffmpeg on the server host. Direct YouTube/HLS/video URLs
  work without it.

CORS: the WebView page is loaded from a custom scheme/file, so either
serve `index.html` assets through the signaling server's HTTP or add
`Access-Control-Allow-Origin: *` on the hangout endpoints (they're
room-scoped and carry no credentials — acceptable for v1; revisit if
rooms become private).

### 2.3 Client data flow (web UI ↔ native)

- Room join already flows `CompanionEngine.handleRoomJoin` with
  `mode`. Add `kind`; hangout rooms skip `IntervalMediaWorker` /
  `RealtimeMediaWorker` media startup unless the user also enables cam.
- Hangout state (stream settings, playback revisions, member list)
  arrives over the existing WS as room broadcasts — expose to the page
  via the same bridge mechanism the UI already uses for room state
  (check `WebViewHost`/bridge event names during implementation).
- The synced player and games are **iframes inside index.html** pointing
  at the signaling server's `/hangout/player` and `/hangout/game`
  endpoints — no native media work needed for YouTube/HLS (WebView2
  plays it). PeerJS in games needs outbound internet; it already does.
- Optional "webcam" hangout mode reuses the existing realtime video
  path for the creator's cam → member squares (like ohmstudio).

### 2.4 Interval video: VP8 instead of H.264

`CodecKind` currently has opus/h264/vp9/av1 — add `vp8 = 5`.

Port/adapt:

- New `Vp8IntervalCodec` wrapper around libvpx (JamJar doesn't link
  vpx yet — add `third_party/libvpx` like ohmstudio's
  `libvpx-install`, or use the MF H.264 path as fallback in phase 1).
- Generalize `TimestampedH264AccessUnit` → `TimestampedVideoAccessUnit`
  (codec-kind field, config blob semantics per codec). `NJVU` table is
  already generic.
- `VideoIntervalEncodePipeline`: group VP8 frames by room interval;
  require first frame of each interval to be a VP8 keyframe exactly at
  the boundary (same rule as H.264 IDR). VP8 alt-ref/invisible frames
  must be disabled (`g_lag_in_frames=0`, no alt-ref) so every interval
  is independently decodable.
- Receive: `IntervalReceivePipeline` accepts `video+vp8`; presenter
  decodes VP8 → NV12/I420 → existing JPEG/WIC snapshot path (or feed
  frames to the WebView as JPEGs like `RemoteVideoPresenter` does).
- Reuse `CameraIntervalBridge` structure but swap the capture/encode
  backend: MF capture (RGB32) → libvpx encode → timestamped AUs, with
  the same boundary-keyframe retiming logic (request keyframe ~250 ms
  before each interval boundary).

Phase option: ship interval mode first with **audio-only** (NINJAM
classic) and add VP8 video in a later milestone — audio interval path
is fully built and tested today.

### 2.5 Realtime ("Jam") mode audit

`RealtimeMediaWorker` + realtime RTP branches exist but were never
exercised end-to-end in this repo. Before UI work:

- Trace `NativeSignalingTransport` realtime offer/answer → RTP audio
  (Opus) + video (H.264) tracks; confirm sender/receiver workers.
- Confirm `RealtimeVideoPresenter` feeds the WebView preview.
- Fill gaps; this is the smallest workstream if the skeleton is sound.

### 2.6 UI layout (web/index.html)

Restructure the in-room view to match ohmstudio's live jam:

```
┌────────────────────────────────────────────────────┐
│ header: room name · mode badge · clock · peers · ⚙ │
├──────────────────────────────────────────┬─────────┤
│                                          │ transport│
│            STAGE (large)                 │  deck    │
│   local cam / selected peer cam /        │ (interval│
│   hangout player / game iframe           │  mode    │
│                                          │  only)   │
├──────────────────────────────────────────┴─────────┤
│ peer filmstrip: avatar/cam squares + mute/gain     │
└────────────────────────────────────────────────────┘
```

- Join screen gains a **type selector**: Jam (realtime) / Interval
  (BPM+beats-per-interval, host sets tempo) / Hangout.
- Interval rooms show the existing transport deck (BPM/BPI, interval
  lane, host tempo form); realtime rooms hide it.
- Hangout rooms show stream bar (URL input for owner, "Play/Pause for
  everyone", game picker) + stage iframe + member squares.
- Peer squares double as cam previews in hangout "webcam" mode and as
  the video grid in jam mode.

---

## 3. Workstreams & milestones

**M1 — Signaling server: room kinds + hangout state**
`signaling/server.js`: kind field, hangout sub-state, owner-only
settings, playback revision broadcast, directory summary. Node smoke
tests (server has none today — add `signaling/test/*.test.mjs` using
`node:test`).

**M2 — Hangout HTTP endpoints + player/game pages**
Port `hangout-player.js` (rename globals `OHM_HANGOUT_GAME` →
`JAMJAR_HANGOUT_GAME`), `battleships.html`, `three-card-stud.html`
into `signaling/`; adapt PeerJS prefix and config injection; playback
GET/PUT keyed by room+peer. Verify two browser peers stay in sync.

**M3 — Realtime mode completion**
Audit + finish `RealtimeMediaWorker`/RTP path; two-instance test on
`ws://127.0.0.1:8787` like the interval test.

**M4 — Interval VP8 video**
Add libvpx dep, `Vp8IntervalCodec`, generalize video pipeline types,
boundary-keyframe capture path, VP8 presenter. (Audio interval path
unchanged.)

**M5 — UI restructure**
New room layout in `index.html`, mode/kind selector, hangout panel +
iframes, peer filmstrip. This is the biggest single chunk — do it
after M1–M3 so there's something real to lay out.

**M6 — Hangout "webcam" mode + polish**
Creator cam → member squares via realtime video path; thumbnails;
optional RTMP relay if ffmpeg is acceptable on the server.

---

## 4. Risks / open questions

- **PeerJS dependency**: both games broker through PeerJS cloud
  (free, public). Works today, but it's an external dependency and
  rate-limited; a self-hosted PeerServer or migrating game transport
  onto our data channels is a later option.
- **YouTube in WebView2**: iframe embed + `enablejsapi` should work;
  autoplay may need a user gesture — the player page already has an
  "Enable playback and sound" fallback button. Verify early (M2).
- **CORS/auth**: hangout endpoints are unauthenticated room-scoped;
  fine for public rooms, needs tokens if private rooms matter.
- **VP8 in intervals**: libvpx adds a dependency to JamJar's CMake;
  keep H.264 path behind the codec-kind field so both can coexist
  during transition.
- **Realtime mode maturity**: unknown completeness — M3 may reveal
  the realtime path is closer to scaffold than working; budget
  accordingly.
- **Scope**: this is several milestones of work. M1+M2 (hangouts) and
  M5 (layout) are independently shippable; M3/M4 can land in either
  order.
