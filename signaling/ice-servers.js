"use strict";

// The STUN and TURN servers handed to each member when they join, so relays
// can change without a new app release. STUN tells an app its public address;
// TURN relays the (still encrypted) media when no direct path works.

const { createHmac, randomBytes } = require("node:crypto");

const DEFAULT_STUN_URLS = "stun:stun.l.google.com:19302,stun:stun.cloudflare.com:3478";
const LOGIN_LIFETIME_SECONDS = 24 * 60 * 60;

function readUrls(name, value, pattern) {
  const urls = value.split(",").map((url) => url.trim()).filter(Boolean);
  if (urls.length > 4 || urls.some((url) => url.length > 512 || !pattern.test(url))) {
    throw new Error(`${name} must be up to 4 comma-separated ${name.includes("TURN") ? "turn: or turns:" : "stun:"} addresses.`);
  }
  return urls;
}

/**
 * Reads the settings once at startup; a mistake stops the service rather than
 * silently leaving people without a relay.
 * @param {NodeJS.ProcessEnv} env
 * @returns {(nowMs?: number) => {urls: string[], username?: string, credential?: string}[]}
 */
function createIceServers(env = process.env) {
  const stun = readUrls("SIGNAL_STUN_URLS", env.SIGNAL_STUN_URLS ?? DEFAULT_STUN_URLS, /^stun:[^\s?]+$/i);
  const turn = readUrls("SIGNAL_TURN_URLS", env.SIGNAL_TURN_URLS ?? "", /^turns?:[^\s?]+(\?transport=(udp|tcp))?$/i);
  const secret = env.SIGNAL_TURN_SECRET || "";
  const username = env.SIGNAL_TURN_USERNAME || "";
  const credential = env.SIGNAL_TURN_CREDENTIAL || "";
  if (turn.length === 0 && (secret || username || credential)) {
    throw new Error("SIGNAL_TURN_URLS is required when a TURN login is set.");
  }
  if (turn.length > 0 && !secret && !(username && credential)) {
    throw new Error("Set SIGNAL_TURN_SECRET, or both SIGNAL_TURN_USERNAME and SIGNAL_TURN_CREDENTIAL.");
  }

  return (nowMs = Date.now()) => {
    const servers = [];
    if (stun.length > 0) servers.push({ urls: stun });
    if (turn.length > 0 && secret) {
      // The "TURN REST" login coturn checks with use-auth-secret: the user
      // name says when it expires and the password is signed by the secret.
      const user = `${Math.floor(nowMs / 1000) + LOGIN_LIFETIME_SECONDS}:${randomBytes(6).toString("hex")}`;
      servers.push({ urls: turn, username: user, credential: createHmac("sha1", secret).update(user).digest("base64") });
    } else if (turn.length > 0) {
      servers.push({ urls: turn, username, credential });
    }
    return servers;
  };
}

module.exports = { createIceServers, DEFAULT_STUN_URLS };
