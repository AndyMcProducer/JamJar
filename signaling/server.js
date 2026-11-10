"use strict";

// This service is deliberately a control plane. It relays SDP/ICE and a small
// set of negotiation controls, but it never accepts, buffers, or forwards A/V
// payloads. Interval audio/video travels directly between peers over WebRTC.

const http = require("node:http");
const { randomUUID } = require("node:crypto");
const { WebSocketServer, WebSocket } = require("ws");

const PORT = readIntegerEnv("SIGNAL_PORT", 8787, 1, 65535);
const HOST = process.env.SIGNAL_HOST || "127.0.0.1";
const MAX_MESSAGE_BYTES = 64 * 1024;
const MAX_SDP_BYTES = 48 * 1024;
const MAX_ICE_CANDIDATE_BYTES = 4 * 1024;
const MAX_CONTROL_BYTES = 4 * 1024;
const MAX_MESSAGES_PER_WINDOW = 120;
const RATE_WINDOW_MS = 10_000;
const MIN_BPM = 20;
const MAX_BPM = 400;
const MIN_BPI = 1;
const MAX_BPI = 256;
// The companion's bounded ASIO playout FIFO needs room for a complete PCM
// interval and its four-second preparation lead. Keep the room authority on
// the same policy so an otherwise-valid host revision never makes native
// peers stop their media path mid-session.
const MAX_INTERVAL_DURATION_MS = 12_000;
const MIN_START_LEAD_MS = 5_000;
const DEFAULT_START_LEAD_MS = 10_000;
const MAX_INITIAL_START_AHEAD_MS = 10 * 60_000;
const MIN_TIMING_CHANGE_LEAD_INTERVALS = 2;
const MAX_TIMING_CHANGE_AHEAD_INTERVALS = 1_024;
const ROOM_MODES = new Set(["interval", "realtime"]);
const ROOM_ID = /^[A-Za-z0-9][A-Za-z0-9_-]{2,63}$/;
const PEER_ID = /^[A-Za-z0-9][A-Za-z0-9_-]{2,63}$/;
const REQUEST_ID = /^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/;
const CONTROL_KINDS = new Set([
  "peer-ready",
  "ice-restart",
  "data-channel-ready",
  "av-capabilities",
  "receiver-buffer-status"
]);

const allowedOrigins = new Set(
  (process.env.SIGNAL_ALLOWED_ORIGINS || "")
    .split(",")
    .map((origin) => origin.trim())
    .filter(Boolean)
);

/** @type {Map<string, Room>} */
const rooms = new Map();
/** @type {Set<Client>} */
const clients = new Set();

const httpServer = http.createServer((request, response) => {
  if (request.method === "GET" && request.url === "/healthz") {
    const roomCount = rooms.size;
    const peerCount = [...rooms.values()].reduce(
      (count, room) => count + room.peers.size,
      0
    );
    response.writeHead(200, {
      "Content-Type": "application/json; charset=utf-8",
      "Cache-Control": "no-store"
    });
    response.end(JSON.stringify({ ok: true, rooms: roomCount, peers: peerCount }));
    return;
  }

  // The room directory contains only active public room summaries. It is a
  // discovery aid, never a media relay; browser/WebView callers can fetch it
  // before they open a native signalling session.
  if (request.method === "GET" && request.url === "/rooms") {
    const nowMs = Date.now();
    const directory = [...rooms.values()]
      .map((room) => publicRoomSummary(room, nowMs))
      .sort((left, right) => left.roomId.localeCompare(right.roomId));
    response.writeHead(200, {
      "Content-Type": "application/json; charset=utf-8",
      "Cache-Control": "no-store",
      "Access-Control-Allow-Origin": "*"
    });
    response.end(JSON.stringify({ rooms: directory, serverNowMs: nowMs }));
    return;
  }

  response.writeHead(404, {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "no-store"
  });
  response.end(JSON.stringify({ error: "not-found" }));
});

const wss = new WebSocketServer({
  server: httpServer,
  maxPayload: MAX_MESSAGE_BYTES,
  perMessageDeflate: false
});

wss.on("connection", (socket, request) => {
  const origin = request.headers.origin;
  // Browser clients carry Origin; native signalling clients commonly do not.
  // Origin is therefore an additional browser check, not authentication.
  if (allowedOrigins.size > 0 && origin && !allowedOrigins.has(origin)) {
    socket.close(1008, "origin-not-allowed");
    return;
  }

  /** @type {Client} */
  const client = {
    id: randomUUID(),
    socket,
    roomId: null,
    peerId: null,
    displayName: null,
    joinedAtMs: 0,
    windowStartedAtMs: Date.now(),
    messagesInWindow: 0,
    violations: 0
  };
  clients.add(client);

  socket.on("message", (raw, isBinary) => {
    try {
      if (isBinary) {
        protocolViolation(client, "binary-not-accepted", "Only JSON control messages are accepted.");
        return;
      }

      const byteLength = Buffer.byteLength(raw);
      if (byteLength > MAX_MESSAGE_BYTES) {
        protocolViolation(client, "message-too-large", "Control message exceeds the size limit.");
        return;
      }

      if (!checkRateLimit(client)) {
        protocolViolation(client, "rate-limited", "Too many control messages.");
        return;
      }

      let message;
      try {
        message = JSON.parse(raw.toString());
      } catch {
        protocolViolation(client, "invalid-json", "Message must be valid JSON.");
        return;
      }

      if (!isRecord(message)) {
        protocolViolation(client, "invalid-message", "Message must be a JSON object.");
        return;
      }

      handleMessage(client, message);
    } catch (error) {
      // Avoid exposing implementation details to unauthenticated peers.
      console.error("[signal] message handler error", error);
      sendError(client, "server-error", "The control message could not be processed.");
    }
  });

  socket.on("close", () => {
    leaveRoom(client, "disconnect");
    clients.delete(client);
  });

  socket.on("error", () => {
    // The close handler performs all cleanup. Socket errors are expected when a
    // peer drops a network connection, so avoid noisy per-peer logs here.
  });

  sendJson(client, {
    type: "hello",
    protocolVersion: 1,
    serverNowMs: Date.now(),
    maxMessageBytes: MAX_MESSAGE_BYTES
  });
});

const timingTicker = setInterval(() => {
  const nowMs = Date.now();
  for (const room of rooms.values()) {
    applyDueTimingChange(room, nowMs);
  }
}, 250);
timingTicker.unref();

httpServer.listen(PORT, HOST, () => {
  console.log(`[signal] listening on ws://${HOST}:${PORT}`);
});

for (const signal of ["SIGINT", "SIGTERM"]) {
  process.on(signal, () => {
    console.log(`[signal] ${signal} received; closing control-plane connections`);
    clearInterval(timingTicker);
    for (const client of clients) {
      client.socket.close(1001, "server-shutdown");
    }
    httpServer.close(() => process.exit(0));
    setTimeout(() => process.exit(0), 2_000).unref();
  });
}

/**
 * @param {Client} client
 * @param {Record<string, unknown>} message
 */
function handleMessage(client, message) {
  const type = readType(message.type);
  if (!type) {
    protocolViolation(client, "missing-type", "Message type is required.", message.requestId);
    return;
  }

  switch (type) {
    case "join":
      joinRoom(client, message);
      return;
    case "leave":
      leaveRoom(client, "leave");
      sendJson(client, { type: "left", requestId: readRequestId(message.requestId) });
      return;
    case "ping":
      sendJson(client, {
        type: "pong",
        requestId: readRequestId(message.requestId),
        serverNowMs: Date.now()
      });
      return;
    case "get-room-state":
      sendRoomState(client, message.requestId);
      return;
    case "list-rooms":
      sendRoomDirectory(client, message.requestId);
      return;
    case "schedule-timing":
      scheduleTimingChange(client, message);
      return;
    case "offer":
    case "answer":
      relaySessionDescription(client, type, message);
      return;
    case "ice-candidate":
      relayIceCandidate(client, message);
      return;
    case "control":
      relayControl(client, message);
      return;
    default:
      protocolViolation(client, "unsupported-type", "Unsupported control message type.", message.requestId);
  }
}

/** @param {Client} client @param {Record<string, unknown>} message */
function joinRoom(client, message) {
  const requestId = readRequestId(message.requestId);
  if (client.roomId) {
    sendError(client, "already-joined", "Leave the current room before joining another.", requestId);
    return;
  }

  const roomId = readIdentifier(message.roomId, ROOM_ID);
  const peerId = readIdentifier(message.peerId, PEER_ID);
  const displayName = readDisplayName(message.displayName);
  const requestedMode = readRoomMode(message.mode);
  if (!roomId || !peerId || displayName === null || requestedMode === null) {
    protocolViolation(client, "invalid-join", "roomId, peerId, displayName, or room mode is invalid.", requestId);
    return;
  }

  let room = rooms.get(roomId);
  if (room?.peers.has(peerId)) {
    sendError(client, "peer-id-in-use", "That peerId is already connected to this room.", requestId);
    return;
  }

  if (room && requestedMode !== undefined && requestedMode !== room.mode) {
    sendError(client, "room-mode-mismatch", "That room uses a different transport mode.", requestId);
    return;
  }

  const nowMs = Date.now();
  if (!room) {
    const mode = requestedMode || "interval";
    const initialTiming = mode === "interval" ? readInitialTiming(message.initialTiming, nowMs) : undefined;
    if (initialTiming === null) {
      protocolViolation(client, "invalid-initial-timing", "Initial interval-room timing is invalid.", requestId);
      return;
    }
    room = {
      id: roomId,
      mode,
      peers: new Map(),
      hostPeerId: peerId,
      timing: mode === "interval" ? (initialTiming || makeDefaultTiming(nowMs)) : null,
      pendingTiming: null
    };
    rooms.set(roomId, room);
  }

  client.roomId = roomId;
  client.peerId = peerId;
  client.displayName = displayName;
  client.joinedAtMs = nowMs;
  room.peers.set(peerId, client);
  applyDueTimingChange(room, nowMs);

  sendJson(client, {
    type: "welcome",
    requestId,
    self: publicPeer(client),
    room: publicRoom(room, nowMs),
    serverNowMs: nowMs
  });
  broadcastRoom(room, "peer-joined", {
    roomId: room.id,
    peer: publicPeer(client),
    hostPeerId: room.hostPeerId,
    serverNowMs: nowMs
  }, client.peerId);
}

/** @param {Client} client @param {string} reason */
function leaveRoom(client, reason) {
  if (!client.roomId || !client.peerId) {
    return;
  }

  const room = rooms.get(client.roomId);
  const leavingPeer = publicPeer(client);
  const roomId = client.roomId;
  const wasHost = room?.hostPeerId === client.peerId;

  client.roomId = null;
  client.peerId = null;
  client.displayName = null;
  client.joinedAtMs = 0;

  if (!room) {
    return;
  }

  room.peers.delete(leavingPeer.peerId);
  const nowMs = Date.now();
  if (room.peers.size === 0) {
    rooms.delete(roomId);
    return;
  }

  broadcastRoom(room, "peer-left", {
    roomId,
    peerId: leavingPeer.peerId,
    reason,
    serverNowMs: nowMs
  });

  if (wasHost) {
    room.hostPeerId = electHost(room);
    broadcastRoom(room, "host-changed", {
      roomId,
      hostPeerId: room.hostPeerId,
      serverNowMs: nowMs
    });
  }
}

/** @param {Client} client @param {unknown} requestId */
function sendRoomState(client, requestId) {
  const room = requireRoom(client, requestId);
  if (!room) {
    return;
  }
  const nowMs = Date.now();
  applyDueTimingChange(room, nowMs);
  sendJson(client, {
    type: "room-state",
    requestId: readRequestId(requestId),
    room: publicRoom(room, nowMs),
    serverNowMs: nowMs
  });
}

/** @param {Client} client @param {unknown} requestId */
function sendRoomDirectory(client, requestId) {
  const nowMs = Date.now();
  const directory = [...rooms.values()]
    .map((room) => publicRoomSummary(room, nowMs))
    .sort((left, right) => left.roomId.localeCompare(right.roomId));
  sendJson(client, {
    type: "room-list",
    requestId: readRequestId(requestId),
    rooms: directory,
    serverNowMs: nowMs
  });
}

/** @param {Client} client @param {Record<string, unknown>} message */
function scheduleTimingChange(client, message) {
  const requestId = readRequestId(message.requestId);
  const room = requireRoom(client, requestId);
  if (!room) {
    return;
  }
  const nowMs = Date.now();
  applyDueTimingChange(room, nowMs);

  if (room.mode !== "interval" || room.timing === null) {
    sendError(client, "timing-not-supported", "Realtime rooms do not use BPM/BPI interval timing.", requestId);
    return;
  }

  if (room.hostPeerId !== client.peerId) {
    sendError(client, "not-room-host", "Only the elected room host can schedule timing changes.", requestId);
    return;
  }
  if (room.pendingTiming) {
    sendError(client, "timing-change-pending", "Wait for the pending timing change to take effect.", requestId);
    return;
  }

  const bpm = readBpm(message.bpm);
  const bpi = readBpi(message.bpi);
  if (bpm === null || bpi === null || !hasSupportedIntervalDuration(bpm, bpi)) {
    protocolViolation(
      client,
      "invalid-timing",
      "BPM/BPI is outside the accepted range or produces an interval longer than 12 seconds.",
      requestId
    );
    return;
  }

  const currentIntervalId = intervalIdAt(room.timing, nowMs);
  const earliest = currentIntervalId + MIN_TIMING_CHANGE_LEAD_INTERVALS;
  const requestedIntervalId = message.effectiveIntervalId === undefined
    ? earliest
    : readNonNegativeInteger(message.effectiveIntervalId);
  if (
    requestedIntervalId === null ||
    requestedIntervalId < earliest ||
    requestedIntervalId > currentIntervalId + MAX_TIMING_CHANGE_AHEAD_INTERVALS
  ) {
    sendError(
      client,
      "invalid-effective-interval",
      `effectiveIntervalId must be between ${earliest} and ${currentIntervalId + MAX_TIMING_CHANGE_AHEAD_INTERVALS}.`,
      requestId
    );
    return;
  }

  const effectiveEpochMs = intervalStartAt(room.timing, requestedIntervalId);
  room.pendingTiming = {
    firstIntervalId: requestedIntervalId,
    epochMs: effectiveEpochMs,
    bpm,
    bpi,
    revision: room.timing.revision + 1
  };

  const payload = {
    roomId: room.id,
    timing: publicTiming(room.timing),
    pendingTiming: publicTiming(room.pendingTiming),
    scheduledByPeerId: client.peerId,
    serverNowMs: nowMs
  };
  broadcastRoom(room, "timing-scheduled", payload);
  sendJson(client, { type: "schedule-accepted", requestId, ...payload });
}

/** @param {Client} client @param {"offer" | "answer"} type @param {Record<string, unknown>} message */
function relaySessionDescription(client, type, message) {
  const requestId = readRequestId(message.requestId);
  const room = requireRoom(client, requestId);
  if (!room) {
    return;
  }
  const recipient = findRecipient(room, message.to, client, requestId);
  if (!recipient) {
    return;
  }
  const sdp = readBoundedString(message.sdp, MAX_SDP_BYTES);
  if (sdp === null) {
    protocolViolation(client, "invalid-sdp", "SDP is missing or exceeds the size limit.", requestId);
    return;
  }

  sendJson(recipient, {
    type,
    from: client.peerId,
    sdp,
    requestId,
    serverNowMs: Date.now()
  });
  sendJson(client, { type: "relay-accepted", relayType: type, requestId });
}

/** @param {Client} client @param {Record<string, unknown>} message */
function relayIceCandidate(client, message) {
  const requestId = readRequestId(message.requestId);
  const room = requireRoom(client, requestId);
  if (!room) {
    return;
  }
  const recipient = findRecipient(room, message.to, client, requestId);
  if (!recipient) {
    return;
  }
  const candidate = readIceCandidate(message.candidate);
  if (candidate === undefined) {
    protocolViolation(client, "invalid-ice-candidate", "ICE candidate is invalid or too large.", requestId);
    return;
  }

  sendJson(recipient, {
    type: "ice-candidate",
    from: client.peerId,
    candidate,
    requestId,
    serverNowMs: Date.now()
  });
  sendJson(client, { type: "relay-accepted", relayType: "ice-candidate", requestId });
}

/** @param {Client} client @param {Record<string, unknown>} message */
function relayControl(client, message) {
  const requestId = readRequestId(message.requestId);
  const room = requireRoom(client, requestId);
  if (!room) {
    return;
  }
  const kind = readBoundedString(message.kind, 64);
  const data = message.data === undefined ? {} : message.data;
  if (!kind || !CONTROL_KINDS.has(kind) || !isControlData(data)) {
    protocolViolation(client, "invalid-control", "Control kind or data is invalid.", requestId);
    return;
  }
  const encodedData = JSON.stringify(data);
  if (Buffer.byteLength(encodedData) > MAX_CONTROL_BYTES) {
    protocolViolation(client, "control-too-large", "Control data exceeds the size limit.", requestId);
    return;
  }

  const to = message.to;
  if (to === "*") {
    broadcastRoom(room, "control", {
      from: client.peerId,
      kind,
      data,
      requestId,
      serverNowMs: Date.now()
    }, client.peerId);
    sendJson(client, { type: "relay-accepted", relayType: "control", requestId });
    return;
  }

  const recipient = findRecipient(room, to, client, requestId);
  if (!recipient) {
    return;
  }
  sendJson(recipient, {
    type: "control",
    from: client.peerId,
    kind,
    data,
    requestId,
    serverNowMs: Date.now()
  });
  sendJson(client, { type: "relay-accepted", relayType: "control", requestId });
}

/** @param {Room} room @param {number} nowMs */
function applyDueTimingChange(room, nowMs) {
  if (room.mode !== "interval" || !room.pendingTiming || nowMs < room.pendingTiming.epochMs) {
    return;
  }

  room.timing = room.pendingTiming;
  room.pendingTiming = null;
  broadcastRoom(room, "timing-applied", {
    roomId: room.id,
    timing: publicTiming(room.timing),
    serverNowMs: nowMs
  });
}

/** @param {Room} room */
function electHost(room) {
  return [...room.peers.values()]
    .sort((left, right) => left.joinedAtMs - right.joinedAtMs || left.peerId.localeCompare(right.peerId))[0]
    .peerId;
}

/** @param {Client} client @param {unknown} requestId */
function requireRoom(client, requestId) {
  if (!client.roomId) {
    sendError(client, "not-joined", "Join a room before sending this message.", readRequestId(requestId));
    return null;
  }
  const room = rooms.get(client.roomId);
  if (!room) {
    sendError(client, "room-not-found", "The room is no longer active.", readRequestId(requestId));
    return null;
  }
  return room;
}

/** @param {Room} room @param {unknown} target @param {Client} sender @param {string | undefined} requestId */
function findRecipient(room, target, sender, requestId) {
  const peerId = readIdentifier(target, PEER_ID);
  if (!peerId || peerId === sender.peerId) {
    sendError(sender, "invalid-recipient", "Recipient must be another active peer in this room.", requestId);
    return null;
  }
  const recipient = room.peers.get(peerId);
  if (!recipient) {
    sendError(sender, "peer-not-found", "Recipient is not active in this room.", requestId);
    return null;
  }
  return recipient;
}

/** @param {Room} room @param {string} type @param {Record<string, unknown>} payload @param {string | undefined} exceptPeerId */
function broadcastRoom(room, type, payload, exceptPeerId) {
  for (const [peerId, client] of room.peers) {
    if (peerId !== exceptPeerId) {
      sendJson(client, { type, ...payload });
    }
  }
}

/** @param {Client} client @param {Record<string, unknown>} payload */
function sendJson(client, payload) {
  if (client.socket.readyState !== WebSocket.OPEN) {
    return;
  }
  const encoded = JSON.stringify(payload);
  if (Buffer.byteLength(encoded) > MAX_MESSAGE_BYTES) {
    console.error("[signal] refused oversize outbound control message");
    return;
  }
  client.socket.send(encoded, { binary: false });
}

/** @param {Client} client @param {string} code @param {string} message @param {string | undefined} requestId */
function sendError(client, code, message, requestId) {
  sendJson(client, { type: "error", code, message, requestId });
}

/** @param {Client} client @param {string} code @param {string} message @param {unknown} requestId */
function protocolViolation(client, code, message, requestId) {
  client.violations += 1;
  sendError(client, code, message, readRequestId(requestId));
  if (client.violations >= 3 && client.socket.readyState === WebSocket.OPEN) {
    client.socket.close(1008, "protocol-violations");
  }
}

/** @param {Client} client */
function checkRateLimit(client) {
  const nowMs = Date.now();
  if (nowMs - client.windowStartedAtMs >= RATE_WINDOW_MS) {
    client.windowStartedAtMs = nowMs;
    client.messagesInWindow = 0;
  }
  client.messagesInWindow += 1;
  return client.messagesInWindow <= MAX_MESSAGES_PER_WINDOW;
}

/** @param {RoomTiming} timing */
function publicTiming(timing) {
  return {
    firstIntervalId: timing.firstIntervalId,
    epochMs: timing.epochMs,
    bpm: timing.bpm,
    bpi: timing.bpi,
    revision: timing.revision,
    intervalDurationMs: intervalDurationMs(timing)
  };
}

/** @param {Room} room @param {number} nowMs */
function publicRoom(room, nowMs) {
  return {
    roomId: room.id,
    mode: room.mode,
    hostPeerId: room.hostPeerId,
    peers: [...room.peers.values()].map(publicPeer),
    timing: room.timing ? publicTiming(room.timing) : null,
    pendingTiming: room.pendingTiming ? publicTiming(room.pendingTiming) : null,
    currentIntervalId: room.timing ? intervalIdAt(room.timing, nowMs) : null
  };
}

/** @param {Room} room @param {number} nowMs */
function publicRoomSummary(room, nowMs) {
  const host = room.peers.get(room.hostPeerId);
  return {
    roomId: room.id,
    mode: room.mode,
    peerCount: room.peers.size,
    hostDisplayName: host?.displayName || "Anonymous",
    bpm: room.timing ? room.timing.bpm : null,
    bpi: room.timing ? room.timing.bpi : null,
    currentIntervalId: room.timing ? intervalIdAt(room.timing, nowMs) : null
  };
}

/** @param {Client} client */
function publicPeer(client) {
  return {
    peerId: client.peerId,
    displayName: client.displayName,
    joinedAtMs: client.joinedAtMs
  };
}

/** @param {number} nowMs */
function makeDefaultTiming(nowMs) {
  const epochMs = Math.ceil((nowMs + DEFAULT_START_LEAD_MS) / 1_000) * 1_000;
  return { firstIntervalId: 0, epochMs, bpm: 120, bpi: 16, revision: 1 };
}

/** @param {unknown} value @param {number} nowMs */
function readInitialTiming(value, nowMs) {
  if (value === undefined) {
    return undefined;
  }
  if (!isRecord(value)) {
    return null;
  }
  const bpm = readBpm(value.bpm);
  const bpi = readBpi(value.bpi);
  const epochMs = readInteger(value.epochMs);
  if (
    bpm === null ||
    bpi === null ||
    !hasSupportedIntervalDuration(bpm, bpi) ||
    epochMs === null ||
    epochMs < nowMs + MIN_START_LEAD_MS ||
    epochMs > nowMs + MAX_INITIAL_START_AHEAD_MS
  ) {
    return null;
  }
  return { firstIntervalId: 0, epochMs, bpm, bpi, revision: 1 };
}

/** @param {RoomTiming} timing */
function intervalDurationMs(timing) {
  return (timing.bpi * 60_000) / timing.bpm;
}

/** @param {number} bpm @param {number} bpi */
function hasSupportedIntervalDuration(bpm, bpi) {
  return Number.isFinite(bpm) && Number.isInteger(bpi)
    && (bpi * 60_000) / bpm <= MAX_INTERVAL_DURATION_MS;
}

/** @param {RoomTiming} timing @param {number} nowMs */
function intervalIdAt(timing, nowMs) {
  if (nowMs <= timing.epochMs) {
    return timing.firstIntervalId;
  }
  return timing.firstIntervalId + Math.floor((nowMs - timing.epochMs) / intervalDurationMs(timing));
}

/** @param {RoomTiming} timing @param {number} intervalId */
function intervalStartAt(timing, intervalId) {
  return timing.epochMs + (intervalId - timing.firstIntervalId) * intervalDurationMs(timing);
}

/** @param {unknown} value */
function readType(value) {
  return readBoundedString(value, 64);
}

/** @param {unknown} value */
function readRoomMode(value) {
  if (value === undefined) {
    return undefined;
  }
  return typeof value === "string" && ROOM_MODES.has(value) ? value : null;
}

/** @param {unknown} value */
function readRequestId(value) {
  return typeof value === "string" && REQUEST_ID.test(value) ? value : undefined;
}

/** @param {unknown} value @param {RegExp} pattern */
function readIdentifier(value, pattern) {
  return typeof value === "string" && pattern.test(value) ? value : null;
}

/** @param {unknown} value */
function readDisplayName(value) {
  if (value === undefined) {
    return "Anonymous";
  }
  if (typeof value !== "string") {
    return null;
  }
  const displayName = value.trim();
  if (!displayName || displayName.length > 48 || /[\u0000-\u001F\u007F]/.test(displayName)) {
    return null;
  }
  return displayName;
}

/** @param {unknown} value */
function readBpm(value) {
  return typeof value === "number" && Number.isFinite(value) && value >= MIN_BPM && value <= MAX_BPM
    ? value
    : null;
}

/** @param {unknown} value */
function readBpi(value) {
  return typeof value === "number" && Number.isInteger(value) && value >= MIN_BPI && value <= MAX_BPI
    ? value
    : null;
}

/** @param {unknown} value */
function readNonNegativeInteger(value) {
  return typeof value === "number" && Number.isSafeInteger(value) && value >= 0 ? value : null;
}

/** @param {unknown} value */
function readInteger(value) {
  return typeof value === "number" && Number.isSafeInteger(value) ? value : null;
}

/** @param {unknown} value @param {number} maxLength */
function readBoundedString(value, maxLength) {
  return typeof value === "string" && value.length > 0 && value.length <= maxLength ? value : null;
}

/** @param {unknown} value */
function readIceCandidate(value) {
  if (value === null) {
    return null;
  }
  if (!isRecord(value)) {
    return null;
  }
  const candidate = readBoundedString(value.candidate, MAX_ICE_CANDIDATE_BYTES);
  const sdpMid = value.sdpMid === undefined || value.sdpMid === null
    ? null
    : readBoundedString(value.sdpMid, 128);
  const sdpMLineIndex = value.sdpMLineIndex === undefined || value.sdpMLineIndex === null
    ? null
    : readNonNegativeInteger(value.sdpMLineIndex);
  const usernameFragment = value.usernameFragment === undefined
    ? undefined
    : readBoundedString(value.usernameFragment, 256);
  if (
    !candidate ||
    sdpMid === null && value.sdpMid !== undefined && value.sdpMid !== null ||
    sdpMLineIndex === null && value.sdpMLineIndex !== undefined && value.sdpMLineIndex !== null ||
    usernameFragment === null ||
    (sdpMid === null && sdpMLineIndex === null)
  ) {
    return undefined;
  }
  return { candidate, sdpMid, sdpMLineIndex, usernameFragment };
}

/** @param {unknown} value @param {number} depth */
function isControlData(value, depth = 0) {
  if (value === null || typeof value === "boolean") {
    return true;
  }
  if (typeof value === "number") {
    return Number.isFinite(value);
  }
  if (typeof value === "string") {
    return value.length <= 512;
  }
  if (!isRecord(value) || depth >= 2) {
    return false;
  }
  const entries = Object.entries(value);
  return entries.length <= 24 && entries.every(([key, child]) => key.length <= 64 && isControlData(child, depth + 1));
}

/** @param {unknown} value */
function isRecord(value) {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function readIntegerEnv(name, fallback, min, max) {
  const value = Number.parseInt(process.env[name] || "", 10);
  return Number.isInteger(value) && value >= min && value <= max ? value : fallback;
}

/**
 * @typedef {object} Client
 * @property {string} id
 * @property {import("ws").WebSocket} socket
 * @property {string | null} roomId
 * @property {string | null} peerId
 * @property {string | null} displayName
 * @property {number} joinedAtMs
 * @property {number} windowStartedAtMs
 * @property {number} messagesInWindow
 * @property {number} violations
 */

/**
 * @typedef {object} RoomTiming
 * @property {number} firstIntervalId
 * @property {number} epochMs
 * @property {number} bpm
 * @property {number} bpi
 * @property {number} revision
 */

/**
 * @typedef {object} Room
 * @property {string} id
 * @property {"interval" | "realtime"} mode
 * @property {Map<string, Client>} peers
 * @property {string} hostPeerId
 * @property {RoomTiming | null} timing
 * @property {RoomTiming | null} pendingTiming
 */
