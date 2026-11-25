const { spawn } = require("node:child_process");
const { lookup } = require("node:dns/promises");
const { BlockList, isIP } = require("node:net");
const os = require("node:os");
const path = require("node:path");
const fs = require("node:fs/promises");
const badRequest = (message) => { const error = new Error(message); error.status = 400; return error; };
const notFound = (message) => { const error = new Error(message); error.status = 404; return error; };

const privateNetworks = new BlockList();
for (const [network, prefix] of [["0.0.0.0", 8], ["10.0.0.0", 8], ["127.0.0.0", 8],
  ["169.254.0.0", 16], ["172.16.0.0", 12], ["192.168.0.0", 16], ["100.64.0.0", 10],
  ["224.0.0.0", 4], ["240.0.0.0", 4]]) privateNetworks.addSubnet(network, prefix, "ipv4");
for (const [network, prefix] of [["::", 128], ["::1", 128], ["fc00::", 7], ["fe80::", 10],
  ["ff00::", 8]]) privateNetworks.addSubnet(network, prefix, "ipv6");

async function relayTarget(rawUrl, resolver = lookup) {
  const url = new URL(rawUrl);
  if (!["rtmp:", "rtmps:"].includes(url.protocol)) throw badRequest("Invalid RTMP stream");
  const host = url.hostname.replace(/^\[|\]$/g, "");
  const resolved = isIP(host) ? { address: host, family: isIP(host) } : await resolver(host);
  if (privateNetworks.check(resolved.address, resolved.family === 6 ? "ipv6" : "ipv4")) {
    throw badRequest("RTMP streams must use a public broadcaster address");
  }
  url.hostname = resolved.family === 6 ? `[${resolved.address}]` : resolved.address;
  return { url: url.href, host };
}

class HangoutRelay {
  constructor({ logger, spawnProcess = spawn, resolver = lookup } = {}) {
    this.logger = logger;
    this.spawnProcess = spawnProcess;
    this.resolver = resolver;
    this.relays = new Map();
  }

  async ensure(jam) {
    const wanted = jam.kind === "hangout" && jam.streamActive && jam.streamMode === "url"
      && /^rtmps?:\/\//i.test(jam.streamUrl);
    const current = this.relays.get(jam.id);
    if (!wanted || current && current.url !== jam.streamUrl) await this.remove(jam.id);
    if (!wanted) return;
    if (this.relays.has(jam.id)) return this.relays.get(jam.id).ready;
    const relay = { url: jam.streamUrl, directory: "", process: null, error: "", ready: null };
    this.relays.set(jam.id, relay);
    relay.ready = (async () => {
      try {
        const target = await relayTarget(jam.streamUrl, this.resolver);
        relay.directory = await fs.mkdtemp(path.join(os.tmpdir(), "ohm-hangout-"));
        const args = ["-nostdin", "-hide_banner", "-loglevel", "error", "-rw_timeout", "15000000",
          "-protocol_whitelist", "rtmp,rtmps,tcp,tls", "-rtmp_tcurl", jam.streamUrl];
        if (jam.streamUrl.startsWith("rtmps:")) args.push("-tls_verify", "1", "-verifyhost", target.host);
        args.push("-i", target.url, "-map", "0:v:0?", "-map", "0:a:0?", "-c:v", "libx264",
          "-preset", "veryfast", "-tune", "zerolatency", "-vf", "scale=1280:720:force_original_aspect_ratio=decrease",
          "-r", "30", "-g", "60", "-c:a", "aac", "-b:a", "128k", "-f", "hls", "-hls_time", "2",
          "-hls_list_size", "5", "-hls_flags", "delete_segments+independent_segments+temp_file",
          "-hls_segment_filename", "segment-%09d.ts", "stream.m3u8");
        relay.process = this.spawnProcess(process.env.JAMJAR_FFMPEG_COMMAND || "ffmpeg", args,
          { cwd: relay.directory, windowsHide: true, stdio: ["ignore", "ignore", "pipe"] });
        relay.process.stderr?.on("data", () => {}); // Stream keys must never reach logs.
        relay.process.on("error", () => { relay.error = "The RTMP decoder could not start"; });
        relay.process.on("exit", (code) => { if (code) relay.error = "The broadcaster is unavailable"; });
      } catch (error) {
        relay.error = error.message;
      }
    })();
    return relay.ready;
  }

  async file(jam, name) {
    if (!/^(stream\.m3u8|segment-\d{9}\.ts)$/.test(name)) throw notFound("Stream file not found");
    await this.ensure(jam);
    const relay = this.relays.get(jam.id);
    if (!relay?.directory || relay.error) throw notFound(relay?.error || "Stream is starting");
    try { return await fs.readFile(path.join(relay.directory, name)); }
    catch { throw notFound("Stream is starting"); }
  }

  async remove(id) {
    const relay = this.relays.get(id);
    if (!relay) return;
    this.relays.delete(id);
    await relay.ready;
    const child = relay.process;
    if (child && child.exitCode === null && child.signalCode === null) {
      await new Promise((resolve) => {
        const timer = setTimeout(() => { child.kill("SIGKILL"); resolve(); }, 2000);
        child.once("exit", () => { clearTimeout(timer); resolve(); });
        child.kill();
      });
    }
    if (relay.directory) await fs.rm(relay.directory, { recursive: true, force: true });
  }

  async sync(rooms) {
    for (const [id, relay] of this.relays) {
      const jam = rooms.get(id);
      if (!jam || !jam.streamActive || jam.streamMode !== "url" || jam.streamUrl !== relay.url) {
        await this.remove(id);
      }
    }
  }

  async stop() { await Promise.all([...this.relays.keys()].map((id) => this.remove(id))); }
}

module.exports = { HangoutRelay, relayTarget };
