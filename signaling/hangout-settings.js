"use strict";

// Owner-supplied hangout settings: validated as a whole before anything in
// the room changes. Rules follow OHM Studio's server-node/src/jam-rooms.js.

const STREAM_MODES = new Set(["none", "webcam", "url", "game"]);
const HANGOUT_GAMES = new Set(["battleships", "three-card-stud", "yaniv"]);
const GAME_MAX_PLAYERS = Object.freeze({ battleships: 8, "three-card-stud": 8, yaniv: 8 });
const MAX_URL_LENGTH = 2048;
const MAX_TITLE_LENGTH = 120;
const DEFAULT_STREAM_BG = "#101318";

function invalid(code, message) {
  const error = new Error(message);
  error.code = code;
  error.status = 400;
  return error;
}

/** Accepts a plain link or a pasted provider embed code (<iframe src="...">). */
function cleanStreamUrl(value) {
  if (typeof value !== "string") throw invalid("invalid-stream-url", "The stream URL must be text.");
  let text = value.trim();
  if (/^<iframe\b/i.test(text)) {
    const src = /^<iframe\b[^>]*?\bsrc=["']([^"']+)["']/i.exec(text)?.[1];
    if (!src) throw invalid("invalid-stream-url", "The embed code has no player address.");
    text = src.replace(/&amp;/g, "&");
  }
  if (!text) return "";
  if (text.length > MAX_URL_LENGTH) throw invalid("invalid-stream-url", "The stream URL is too long.");
  let url;
  try { url = new URL(text); } catch { throw invalid("invalid-stream-url", "The stream URL is not a valid link."); }
  if (!["http:", "https:", "rtmp:", "rtmps:"].includes(url.protocol)) {
    throw invalid("invalid-stream-url", "The stream URL must use http, https, rtmp or rtmps.");
  }
  return text;
}

/** Tip jars open in every member's browser, so only plain PayPal links pass. */
function cleanTipJarUrl(value) {
  const message = "The tip jar must be a plain https PayPal link.";
  if (typeof value !== "string") throw invalid("invalid-tip-jar", message);
  const text = value.trim();
  if (!text) return "";
  let url;
  try { url = new URL(text); } catch { throw invalid("invalid-tip-jar", message); }
  const host = url.hostname.toLowerCase();
  const paypal = host === "paypal.com" || host.endsWith(".paypal.com") || host === "paypal.me" || host === "www.paypal.me";
  const redirects = ["redirect", "redirect_uri", "return_url", "url", "next", "continue", "target"];
  if (text.length > 512 || url.protocol !== "https:" || !paypal || url.port || url.username || url.password || url.hash
    || [...url.searchParams.keys()].some((key) => redirects.includes(key.toLowerCase()))) {
    throw invalid("invalid-tip-jar", message);
  }
  return url.href;
}

function readBoolean(message, key) {
  if (typeof message[key] !== "boolean") throw invalid("invalid-setting", `${key} must be true or false.`);
  return message[key];
}

/**
 * Returns the validated changes and whether they start a new playback session.
 * Throws an Error with `code` and a message fit for the owner to read.
 * @param {object} hangout current state @param {Map<string, unknown>} peers
 * @param {Record<string, unknown>} message
 */
function hangoutPatch(hangout, peers, message) {
  const patch = {};
  if (message.streamMode !== undefined) {
    if (!STREAM_MODES.has(message.streamMode)) throw invalid("invalid-stream-mode", "streamMode must be none, webcam, url, or game.");
    patch.streamMode = message.streamMode;
  }
  if (message.streamUrl !== undefined) patch.streamUrl = cleanStreamUrl(message.streamUrl);
  if (message.streamTitle !== undefined) {
    if (typeof message.streamTitle !== "string" || message.streamTitle.length > MAX_TITLE_LENGTH || /[\r\n\t]/.test(message.streamTitle)) {
      throw invalid("invalid-stream-title", `The stream title must be one line of at most ${MAX_TITLE_LENGTH} characters.`);
    }
    patch.streamTitle = message.streamTitle.trim();
  }
  if (message.streamGame !== undefined) {
    if (message.streamGame !== "" && !HANGOUT_GAMES.has(message.streamGame)) throw invalid("invalid-stream-game", "Unknown hangout game.");
    patch.streamGame = message.streamGame;
  }
  if (message.streamBg !== undefined) {
    if (typeof message.streamBg !== "string" || !/^#[0-9a-fA-F]{6}$/.test(message.streamBg.trim())) {
      throw invalid("invalid-stream-bg", "The background colour must be #rrggbb.");
    }
    patch.streamBg = message.streamBg.trim().toLowerCase();
  }
  for (const key of ["streamActive", "streamChat", "tipJarEnabled"]) {
    if (message[key] !== undefined) patch[key] = readBoolean(message, key);
  }
  if (message.tipJarUrl !== undefined) patch.tipJarUrl = cleanTipJarUrl(message.tipJarUrl);

  const next = { ...hangout, ...patch };
  const maxPlayers = GAME_MAX_PLAYERS[next.streamGame] ?? 8;
  if (message.gamePlayers !== undefined) {
    if (!Array.isArray(message.gamePlayers) || !message.gamePlayers.every((id) => typeof id === "string" && peers.has(id))) {
      throw invalid("invalid-game-players", "Game players must be in this room.");
    }
    const players = [...new Set(message.gamePlayers)];
    if (players.length > maxPlayers) throw invalid("invalid-game-players", `This game supports up to ${maxPlayers} players.`);
    if (players.length && !players.includes(hangout.ownerPeerId)) {
      throw invalid("invalid-game-players", "The hangout owner must stay in the game.");
    }
    patch.gamePlayers = players;
  } else if (patch.streamGame === "") {
    // A stopped game must not leave a stale roster behind for the next one.
    patch.gamePlayers = [];
  }

  if (next.streamActive && next.streamMode === "url" && !next.streamUrl) {
    throw invalid("missing-stream-url", "Enter a stream URL before starting.");
  }
  if (next.streamActive && next.streamMode === "game") {
    if (!HANGOUT_GAMES.has(next.streamGame)) throw invalid("missing-stream-game", "Choose a game before starting.");
    if (!(patch.gamePlayers ?? hangout.gamePlayers).length && peers.size > maxPlayers) {
      throw invalid("too-many-players", `This game supports up to ${maxPlayers} players; choose who will play before starting.`);
    }
  }

  // Only a real source change restarts shared playback: renaming the stream
  // or toggling the chat must not send everyone back to the beginning.
  const restart = ["streamMode", "streamUrl", "streamGame", "streamActive"]
    .some((key) => patch[key] !== undefined && patch[key] !== hangout[key]);
  return { patch, restart };
}

module.exports = { HANGOUT_GAMES, DEFAULT_STREAM_BG, cleanStreamUrl, cleanTipJarUrl, hangoutPatch };
