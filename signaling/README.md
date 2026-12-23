# JamJar signalling service

This is a small, self-hostable WebSocket control plane for the JamJar
Companion. It coordinates room membership, WebRTC SDP/ICE negotiation, host
election, room transport mode, and (for interval rooms) the authoritative
interval clock. It never carries audio or video payloads: those travel directly
between peers over WebRTC.

## Run locally

Use Node.js 20 or newer. From this directory:

```powershell
npm install
npm start
```

The default endpoint is `ws://127.0.0.1:8787`; its health endpoint is
`http://127.0.0.1:8787/healthz`. `npm test` runs the hangout tests.

Environment variables:

| Variable | Default | Purpose |
| --- | --- | --- |
| `SIGNAL_HOST` | `127.0.0.1` | Address on which the HTTP/WebSocket server listens. |
| `SIGNAL_PORT` | `8787` | TCP port (1–65535). |
| `SIGNAL_ALLOWED_ORIGINS` | unset | Optional comma-separated browser `Origin` allowlist. It checks browser clients that provide an `Origin`; native peers normally do not, so this is not authentication. |
| `YOUTUBE_API_KEY` | unset | Optional. Finds a YouTube channel's current live video, for hangout links that name a channel. |
| `JAMJAR_FFMPEG_COMMAND` | `ffmpeg` | The ffmpeg program that relays RTMP links into hangouts. The Docker image includes ffmpeg. |

For a public deployment, terminate TLS in a reverse proxy and expose the
service as `wss://…`. This prototype deliberately has no authentication or
room authorization; do not expose it as an open public service without adding
those controls and TURN credentials appropriate to the deployment.

## Docker with the existing Cloudflare tunnel

`docker-compose.yml` runs the service as `jamjar-signaling` and joins the
existing external Docker network `server-node_default`, which is also used by
the OHM Cloudflare tunnel. It intentionally does **not** publish a host port.

From WSL:

```bash
cd "/mnt/e/Web stuff/JamJar/signaling"
docker compose up -d --build
docker compose ps
```

Create a Cloudflare Tunnel public-hostname route with the service URL
`http://jamjar-signaling:8787`. Cloudflare handles the external TLS and WebSocket
upgrade, so JamJar clients use `wss://jamjar.connectall.cc` as their signalling
URL. For a local development server, pass an explicit `signalingUrl` of
`ws://127.0.0.1:8787` in the `room.join` command, or start JamJar with the
environment variable `JAMJAR_SIGNALING_URL` set to it.
The tunnel carries signalling only; configure a TURN server separately for
peers that cannot establish a direct WebRTC connection.

## Public room directory and transport modes

`GET /rooms` returns only active room summaries. It is CORS-enabled so the
bundled WebView can show a room picker before it opens a native signalling
connection. Only rooms whose creator sent `"listed": true` (the default) in the
join message appear in the directory — unlisted rooms still work normally for
their members, they just aren't advertised. It never exposes peer IDs, SDP, ICE,
chat, or media:

```json
{
  "rooms": [
    {
      "roomId": "friday-jam",
      "mode": "interval",
      "peerCount": 3,
      "hostDisplayName": "Alice",
      "bpm": 120,
      "bpi": 16,
      "currentIntervalId": 42
    },
    {
      "roomId": "live-check",
      "mode": "realtime",
      "peerCount": 2,
      "hostDisplayName": "Bob",
      "bpm": null,
      "bpi": null,
      "currentIntervalId": null
    }
  ],
  "serverNowMs": 1760000000000
}
```

Every room has one immutable mode, chosen by its creator:

- `interval` is JamJar's NINJAM-style mode. It has BPM/BPI, an authoritative
  room clock, and delayed interval A/V delivery over reliable DataChannels.
- `realtime` has no BPM/BPI clock and rejects `schedule-timing`. It is reserved
  for JamJar's direct RTP A/V path; the signalling server still carries only
  SDP/ICE.

Clients may also send `{ "type": "list-rooms" }` over their already-open
signalling WebSocket and receive `{ "type": "room-list", "rooms": [...] }`.

## Hangouts

A room created with `"kind": "hangout"` has a shared stage that its owner
controls. If the owner leaves, the next host takes over. The owner sends
`hangout-settings` with any of these fields; one bad value rejects the whole
message, and everyone gets `hangout-changed` when it is accepted:

| Field | Meaning |
| --- | --- |
| `streamMode` | `webcam`, `url` or `game`. |
| `streamActive` | Whether the stage is running. |
| `streamUrl`, `streamTitle` | The link to play (YouTube, Twitch, hearthis.at, a video file, HLS or RTMP) and its title. |
| `streamChat` | Show the provider's live chat beside the video. |
| `streamBg` | Stage background, `#rrggbb`. |
| `tipJarEnabled`, `tipJarUrl` | A PayPal tip link. |
| `streamGame`, `gamePlayers` | a game of `hangout-games.js` (the apps get that list as `games` in the hangout state), and up to its most players including the owner (empty means everyone). |

Members open these pages in the app, always with `?room=…&peer=…`:

- `GET /hangout/player` is the player for the current link.
- `GET`/`PUT /hangout/playback` holds the shared play/pause state and position.
  Only the owner may `PUT`; everyone else follows it.
- `GET /hangout/game?game=…` is the current game.
- `GET /hangout/stream/…` serves a relayed RTMP link as HLS.

Unlike the rest of this service, an RTMP relay does carry media: ffmpeg runs on
the server and every viewer downloads the stream from it.

## STUN and TURN

Members get the servers in `SIGNAL_STUN_URLS` and `SIGNAL_TURN_URLS` as
`iceServers` in `welcome`, and again in `peer-joined`. STUN lets two apps find a
direct path across the internet; TURN relays the encrypted media when there is
none. Changing them needs a restart of this service, not a new app release.

| Variable | Default | Purpose |
| --- | --- | --- |
| `SIGNAL_STUN_URLS` | Google and Cloudflare | Up to 4 comma-separated `stun:` addresses. Empty turns STUN off. |
| `SIGNAL_TURN_URLS` | unset | Up to 4 `turn:` addresses. The app relays over UDP only and uses at most two. |
| `SIGNAL_TURN_SECRET` | unset | coturn's `static-auth-secret`. Members get logins that expire after 24 hours. |
| `SIGNAL_TURN_USERNAME`, `SIGNAL_TURN_CREDENTIAL` | unset | A fixed login instead of a secret. Every member receives it. |

Keep the logins in an uncommitted `.env` file. To check a relay, start JamJar
with `JAMJAR_RELAY_ONLY=1`: it then connects only through TURN.

## Interval-clock model

The first peer in a room becomes the host. The server creates (or validates
the creator's requested) timing object:

```json
{
  "firstIntervalId": 0,
  "epochMs": 1760000000000,
  "bpm": 120,
  "bpi": 16,
  "revision": 1,
  "intervalDurationMs": 8000
}
```

`epochMs` is deliberately in the future. The duration is always
`BPI * 60000 / BPM`. The room host alone may send `schedule-timing`; the
service schedules it no earlier than two interval boundaries ahead, gives it a
new revision, and broadcasts it before it takes effect. A timing segment starts
at its exact old-clock boundary, so an A/V interval can be identified by the
same `intervalId` and `revision` on every peer.

This native companion profile accepts intervals of up to 12 seconds. The
signalling service enforces the same limit for room creation and tempo changes,
so a host cannot schedule a BPM/BPI combination that exceeds the companion's
bounded ASIO playout window.

If the host disconnects, the earliest joined remaining peer becomes host
(peer ID breaks a tie). A room is deleted when its final peer leaves.

## Wire protocol (JSON over WebSocket)

Messages are JSON objects and max out at 64 KiB. Room and peer IDs must match
`[A-Za-z0-9][A-Za-z0-9_-]{2,63}`. The server sends a `hello` message first.
Optional `requestId` values are reflected in replies to correlate requests.

### Join and presence

```jsonc
// Client → server. `mode` is immutable once the room exists. `initialTiming`
// is honored only when creating an interval room.
{
  "type": "join",
  "requestId": "join-1",
  "roomId": "friday-jam",
  "peerId": "alice-9f3",
  "displayName": "Alice",
  "mode": "interval",
  "initialTiming": { "bpm": 120, "bpi": 16, "epochMs": 1760000000000 },
  "listed": true
}

// Server → joining peer
{ "type": "welcome", "self": { "peerId": "alice-9f3" }, "room": { "hostPeerId": "alice-9f3", "mode": "interval", "timing": {} } }

// Server → existing peers
{ "type": "peer-joined", "roomId": "friday-jam", "peer": { "peerId": "alice-9f3" } }
```

Use `{ "type": "leave" }` to leave without disconnecting. The server emits
`peer-left` and, when necessary, `host-changed`. `{ "type": "get-room-state" }`
returns the current peers, current timing, and any pending timing change.

### Timing changes

Only the elected host may send:

```json
{
  "type": "schedule-timing",
  "requestId": "tempo-2",
  "bpm": 105,
  "bpi": 12,
  "effectiveIntervalId": 42
}
```

`effectiveIntervalId` is optional; without it the server chooses the earliest
safe boundary. It must be at least two intervals after the current interval,
and only one timing change may be pending. The resulting `timing-scheduled`
event contains both the current and pending timing segment. At the exact
boundary, the server broadcasts `timing-applied`.

### WebRTC signalling relay

SDP and ICE are relayed only to a named peer in the same room:

```jsonc
// Client → server
{ "type": "offer", "to": "bob-2c7", "sdp": "v=0\r\n..." }
{ "type": "answer", "to": "alice-9f3", "sdp": "v=0\r\n..." }
{
  "type": "ice-candidate",
  "to": "bob-2c7",
  "candidate": {
    "candidate": "candidate:...",
    "sdpMid": "0",
    "sdpMLineIndex": 0,
    "usernameFragment": "…"
  }
}
```

Recipients receive the same message type plus `from` and `serverNowMs`.
An ICE end-of-candidates marker is represented by `"candidate": null`.

The narrow `control` relay supports only these tiny negotiation/status kinds:
`peer-ready`, `ice-restart`, `data-channel-ready`, `av-capabilities`, and
`receiver-buffer-status`. It may target a peer or use `"to": "*"` to send the
control to every other room peer. Its structured JSON data is capped at 4 KiB.

Do **not** send encoded audio, video frames, interval chunks, blobs, or base64
media through this server. After SDP/ICE establishes a peer connection, send
the NINJAM interval manifest and fragmented A/V payloads over direct WebRTC
data channels.

## Validation and limits

- Binary WebSocket frames are rejected.
- SDP, ICE, and control messages are individually capped; the generic limit is
  64 KiB.
- The service accepts at most 120 messages per peer per 10 seconds.
- Three malformed/prohibited messages close the connection with policy code
  `1008`.
- Peer IDs are unique within a room. Disconnect/leave removes membership and
  reevaluates host election immediately.

Errors have the form `{ "type": "error", "code": "…", "message": "…" }`.
