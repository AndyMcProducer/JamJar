// Provider lookups and the synced player page for hangout rooms.
// Ported from OHM Studio's server-node/src/http/hangout-player.js.

const badRequest = (message) => { const error = new Error(message); error.status = 400; return error; };

const escaped = (value) => String(value).replace(/[&<>"']/g, (char) => ({
  "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
})[char]);

const PROVIDER_TIMEOUT_MS = 8000;
const LOOKUP_CACHE_MS = 60 * 1000;
const USER_AGENT = "jamjar-hangout/1.0";
const lookupCache = new Map();

// Cached provider lookups: a busy room re-renders its player page on every
// join, and YouTube lookups spend API quota.
async function cached(key, load) {
  const hit = lookupCache.get(key);
  if (hit && hit.expires > Date.now()) return hit.value;
  const value = await load();
  lookupCache.set(key, { value, expires: Date.now() + LOOKUP_CACHE_MS });
  if (lookupCache.size > 500) lookupCache.delete(lookupCache.keys().next().value);
  return value;
}

async function fetchJson(fetcher, url, message) {
  const response = await fetcher(url, { signal: AbortSignal.timeout(PROVIDER_TIMEOUT_MS), redirect: "manual",
    headers: { "user-agent": USER_AGENT, accept: "application/json" } });
  if (response.status !== 200) return null;
  try { return await response.json(); } catch { throw badRequest(message); }
}

function youtubeChat(video, parent) {
  const chat = new URL("https://www.youtube.com/live_chat");
  chat.searchParams.set("v", video);
  chat.searchParams.set("embed_domain", parent);
  return chat.href;
}

// The YouTube Data API key lives only in the server environment
// (YOUTUBE_API_KEY).  Without it, single live-video links still work.
async function youtubeApi(fetcher, key, resource, params) {
  const url = new URL(`https://www.googleapis.com/youtube/v3/${resource}`);
  for (const [name, value] of Object.entries(params)) url.searchParams.set(name, value);
  url.searchParams.set("key", key);
  const data = await fetchJson(fetcher, url, "YouTube could not be reached");
  if (!data) throw badRequest("YouTube could not look up this link");
  return data.items ?? [];
}

async function youtubeVideoIsLive(fetcher, key, video) {
  return cached(`yt-video:${video}`, async () => {
    const [item] = await youtubeApi(fetcher, key, "videos", { part: "snippet", id: video });
    return ["live", "upcoming"].includes(item?.snippet?.liveBroadcastContent);
  });
}

async function youtubeChannelLive(fetcher, key, channel) {
  return cached(`yt-channel:${JSON.stringify(channel)}`, async () => {
    const [found] = await youtubeApi(fetcher, key, "channels", { part: "contentDetails", ...channel });
    const uploads = found?.contentDetails?.relatedPlaylists?.uploads;
    if (!uploads) throw badRequest("This YouTube channel was not found");
    const items = await youtubeApi(fetcher, key, "playlistItems", { part: "contentDetails", playlistId: uploads, maxResults: "15" });
    const ids = items.map((item) => item.contentDetails?.videoId).filter((id) => /^[A-Za-z0-9_-]{11}$/.test(id ?? ""));
    if (!ids.length) return "";
    const videos = await youtubeApi(fetcher, key, "videos", { part: "snippet", id: ids.join(",") });
    return videos.find((video) => video.snippet?.liveBroadcastContent === "live")?.id ?? "";
  });
}

async function youtubeSource(url, host, parent, fetcher, key) {
  const parts = url.pathname.split("/").filter(Boolean);
  const list = url.searchParams.get("list");
  let video = host === "youtu.be" ? parts[0] : url.searchParams.get("v")
    ?? (["live", "shorts", "embed"].includes(parts[0]) ? parts[1] : "");
  let liveLink = parts[0] === "live" && Boolean(video);
  if (!video && !list) {
    // a channel: @handle, /channel/UC..., /c/name or /user/name, optionally ending in /live
    let channel = null;
    if (parts[0]?.startsWith("@") && /^@[\w.-]{1,100}$/.test(parts[0])) channel = { forHandle: parts[0] };
    else if (parts[0] === "channel" && /^UC[\w-]{22}$/.test(parts[1] ?? "")) channel = { id: parts[1] };
    else if (["c", "user"].includes(parts[0]) && /^[\w.-]{1,100}$/.test(parts[1] ?? "")) channel = { forUsername: parts[1] };
    if (!channel) throw badRequest("Use a YouTube video, live stream, channel or playlist link");
    if (!key) {
      if (channel.id) {
        const embed = new URL("https://www.youtube.com/embed/live_stream");
        embed.searchParams.set("channel", channel.id);
        embed.searchParams.set("autoplay", "1");
        return { kind: "iframe", url: embed.href, platform: "YouTube", link: url.href };
      }
      throw badRequest("Paste the YouTube live video link (Share on the live stream), not the channel link");
    }
    video = await youtubeChannelLive(fetcher, key, channel);
    if (!video) return { kind: "offline", platform: "YouTube", link: url.href, message: "This YouTube channel isn't live right now." };
    liveLink = true;
  }
  if (video && !/^[A-Za-z0-9_-]{11}$/.test(video)) throw badRequest("Invalid YouTube video ID");
  if (list && !/^[A-Za-z0-9_-]+$/.test(list)) throw badRequest("Invalid YouTube playlist ID");
  const embed = new URL(`https://www.youtube.com/embed/${video || "videoseries"}`);
  if (list) embed.searchParams.set("list", list);
  embed.searchParams.set("autoplay", "1");
  const source = { kind: "iframe", url: embed.href, platform: "YouTube", link: url.href };
  // chat only for live streams: a video's chat frame otherwise just says
  // that chat is unavailable.  Without a key only /live/<id> links are known.
  if (video && (liveLink || key && await youtubeVideoIsLive(fetcher, key, video))) source.chat = youtubeChat(video, parent);
  return source;
}

const TWITCH_RESERVED = new Set(["directory", "videos", "settings", "subscriptions", "inventory", "wallet", "downloads", "search", "p", "jobs", "turbo"]);

function twitchSource(url, parent) {
  const parts = url.pathname.split("/").filter(Boolean);
  const video = url.searchParams.get("video") ?? (parts[0] === "videos" ? parts[1] : parts[1] === "v" ? parts[2] : "");
  const channel = url.searchParams.get("channel") ?? (video ? "" : parts[0] === "popout" ? parts[1] : parts[0]);
  if (video && !/^v?\d+$/.test(video) || !video && (!/^[A-Za-z0-9_]{1,25}$/.test(channel ?? "") || TWITCH_RESERVED.has(channel.toLowerCase()))) {
    throw badRequest("Use a Twitch channel or video link");
  }
  const embed = new URL("https://player.twitch.tv/");
  embed.searchParams.set(video ? "video" : "channel", video ? `v${video.replace(/^v/, "")}` : channel);
  embed.searchParams.set("parent", parent);
  embed.searchParams.set("autoplay", "true");
  const source = { kind: "iframe", url: embed.href, platform: "Twitch", link: url.href };
  if (!video) {
    const chat = new URL(`https://www.twitch.tv/embed/${channel.toLowerCase()}/chat`);
    chat.searchParams.set("parent", parent);
    chat.searchParams.set("darkpopout", "");
    source.chat = chat.href;
  }
  return source;
}

function hearthisEmbed(src) {
  const embed = new URL(String(src).replace(/&amp;/g, "&"));
  if (embed.protocol !== "https:" || embed.hostname !== "hearthis.at" || !embed.pathname.startsWith("/embed/")) {
    throw badRequest("Invalid hearthis.at player");
  }
  return embed;
}

async function hearthisSource(url, fetcher) {
  if (url.pathname.startsWith("/embed/")) return { kind: "iframe", url: hearthisEmbed(url.href).href, platform: "hearthis.at", link: url.href };
  const parts = url.pathname.split("/").filter(Boolean);
  const user = parts[0] ?? "";
  if ((parts.length === 1 || parts.length === 2 && ["live", "embedlive"].includes(parts[1])) && /^[\w-]{1,80}$/.test(user)) {
    // a profile or live link: hearthis.at's live player (16:9 video, its
    // own "not live" state).  Its chat has no embed: the live chat messages
    // are the live set's comments, read from the public API by the page
    // (read-only; posting needs a hearthis.at login, on their live page).
    return { kind: "iframe", url: `https://hearthis.at/${user}/embedlive/`, platform: "hearthis.at",
      link: `https://hearthis.at/${user}/live/`, siteChat: true,
      chatFeed: `https://api-v2.hearthis.at/${user}/live/comments/?per_page=50` };
  }
  const endpoint = new URL("https://hearthis.at/oembed/?format=json");
  endpoint.searchParams.set("url", url.href);
  const data = await fetchJson(fetcher, endpoint, "The hearthis.at player is unavailable for this link");
  if (!data) throw badRequest("The hearthis.at player is unavailable for this link");
  const src = /<iframe\b[^>]*\bsrc=["']([^"']+)["']/i.exec(data.html ?? "")?.[1];
  if (!src) throw badRequest("The hearthis.at link has no embeddable player");
  return { kind: "iframe", url: hearthisEmbed(src).href, platform: "hearthis.at", link: url.href };
}

// Platforms whose live streams cannot be shown outside their own apps.
const UNSUPPORTED_PLATFORMS = [
  { platform: "TikTok", hosts: ["tiktok.com", "vm.tiktok.com", "vt.tiktok.com", "m.tiktok.com"],
    message: "TikTok doesn't allow its LIVE streams to be played outside TikTok." },
  { platform: "Instagram", hosts: ["instagram.com", "instagr.am"],
    message: "Instagram doesn't allow its Live broadcasts to be played outside Instagram." },
];

async function hangoutSource(rawUrl, parent, fetcher = fetch, { youtubeKey = process.env.YOUTUBE_API_KEY ?? "", chat = true } = {}) {
  const url = new URL(rawUrl);
  const host = url.hostname.toLowerCase().replace(/^www\./, "");
  let source;
  if (["youtube.com", "m.youtube.com", "youtu.be", "youtube-nocookie.com"].includes(host)) {
    source = await youtubeSource(url, host, parent, fetcher, youtubeKey);
  } else if (host === "twitch.tv" || host === "m.twitch.tv" || host === "player.twitch.tv") {
    source = twitchSource(url, parent);
  } else if (host === "hearthis.at") {
    source = await hearthisSource(url, fetcher);
  } else if (UNSUPPORTED_PLATFORMS.some((entry) => entry.hosts.includes(host))) {
    const entry = UNSUPPORTED_PLATFORMS.find((item) => item.hosts.includes(host));
    if (url.protocol !== "https:" && url.protocol !== "http:") throw badRequest("Unsupported stream URL");
    url.protocol = "https:";
    return { kind: "unsupported", platform: entry.platform, link: url.href, message: entry.message };
  } else if (["rtmp:", "rtmps:"].includes(url.protocol)) {
    return { kind: "rtmp", url: rawUrl };
  } else {
    if (!["http:", "https:"].includes(url.protocol)) throw badRequest("Unsupported stream URL");
    return { kind: /\.m3u8(?:$|\?)/i.test(rawUrl) ? "hls" : "video", url: rawUrl };
  }
  // the room creator's "Show live chat" tick box
  if (!chat) {
    delete source.chat;
    delete source.chatFeed;
  }
  return source;
}

// JamJar hosts this page in a JUCE WebBrowserComponent. The "hangoutChat"
// event asks it to widen the view for the chat column. Provider links go
// through window.open, which JamJar passes to the system browser after
// checking the host. In a normal browser the event is simply not sent.
const NATIVE_SCRIPT = "const native=(chat)=>{try{window.__JUCE__?.backend?.emitEvent('hangoutChat',chat);}catch{}};"
  + "function openLink(url){window.open(url,'_blank','noopener');}";

function hangoutCardPage(source, title) {
  const offline = source.kind === "offline";
  const config = JSON.stringify({ link: source.link, offline }).replace(/</g, "\\u003c");
  return `<!doctype html><html lang="en"><head><meta charset="utf-8"><title>${escaped(title)}</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>html,body{margin:0;width:100%;height:100%;overflow:hidden;background:#101318;color:#ddd;font:14px sans-serif}main{height:100%;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:14px;text-align:center;padding:0 24px;box-sizing:border-box}h1{margin:0;font-size:20px;color:#fff}p{margin:0;max-width:34em;color:#aab}button{background:#313844;color:#fff;border:1px solid #78808b;padding:8px 16px;border-radius:4px;cursor:pointer}</style>
</head><body><main><h1>${escaped(source.platform)}</h1><p>${escaped(source.message)}</p>${offline ? "<p>The player starts by itself when the stream goes live.</p>" : ""}${source.link ? `<button id="open">Open on ${escaped(source.platform)}</button>` : ""}</main>
<script>const config=${config};${NATIVE_SCRIPT}native(false);document.getElementById('open')?.addEventListener('click',()=>openLink(config.link));
if(config.offline)setTimeout(()=>location.reload(),30000);</script></body></html>`;
}

function hangoutPlayerPage(source, { title = "", authorization = "", playbackUrl = "", sourceUrl = "", owner = false, initial = null } = {}) {
  if (source.kind === "unsupported" || source.kind === "offline") return hangoutCardPage(source, title);
  const provider = source.kind === "iframe" ? new URL(source.url).hostname : "";
  const youtube = provider === "www.youtube.com";
  const twitch = provider === "player.twitch.tv";
  const sync = Boolean(playbackUrl) && (source.kind !== "iframe" || youtube || twitch);
  const embed = new URL(source.url, "http://localhost");
  if (youtube && sync) embed.searchParams.set("enablejsapi", "1");
  const config = JSON.stringify({ ...source, authorization, playbackUrl, sourceUrl, owner, initial, sync, youtube, twitch }).replace(/</g, "\\u003c");
  const player = source.kind === "iframe"
    ? `<iframe id="provider" src="${escaped(embed.href)}" allow="autoplay; fullscreen; encrypted-media; picture-in-picture" allowfullscreen referrerpolicy="strict-origin-when-cross-origin"></iframe>`
    : `<video${!sync ? " controls autoplay" : ""} playsinline></video>`;
  const stage = `<div id="stage">${player}${source.siteChat && !source.chatFeed ? `<button id="site-chat">Chat on ${escaped(source.platform)}</button>` : ""}</div>`;
  const chat = source.chat
    ? `<aside id="chat"><iframe id="chat-frame" src="${escaped(source.chat)}" title="Live chat" referrerpolicy="strict-origin-when-cross-origin"></iframe></aside>`
    : source.chatFeed
      ? `<aside id="chat" class="feed"><div id="feed-head">${escaped(source.platform)} live chat</div><ol id="feed" aria-live="polite"></ol><button id="feed-post">Chat on ${escaped(source.platform)}</button></aside>`
      : "";
  return `<!doctype html><html lang="en"><head><meta charset="utf-8"><title>${escaped(title)}</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>html,body{margin:0;width:100%;height:100%;overflow:hidden;background:#101318;color:#ddd;font:14px sans-serif}iframe,video{display:block;border:0;width:100%;height:100%;object-fit:contain}body{display:flex}#stage{position:relative;flex:1;min-width:0;height:100%}#site-chat{position:absolute;top:44px;right:12px;z-index:1;padding:4px 10px;opacity:.85}#chat{flex:0 0 min(340px,40%);height:100%;border-left:1px solid #2a303a;background:#18181b}#chat iframe{object-fit:fill}body.chat-hidden #chat{display:none}#chat.feed{display:flex;flex-direction:column;background:#141820}#feed-head{padding:12px 14px;font-weight:bold;color:#fff;border-bottom:1px solid #2a303a}#feed{flex:1;overflow-y:auto;margin:0;padding:8px 12px;list-style:none}#feed li{display:flex;gap:8px;margin:0 0 10px;line-height:1.35}#feed img{width:28px;height:28px;border-radius:50%;flex:none;background:#2a303a}#feed b{color:#8fc3ff;font-weight:600;margin-right:6px}#feed p{margin:0;overflow-wrap:anywhere}#feed time{display:block;font-size:11px;color:#778}#feed-empty{color:#778}#feed-post{margin:8px 12px 12px}#chat-toggle{position:absolute;top:44px;right:12px;z-index:2;padding:4px 10px;opacity:.85}body:not(.chat-hidden) #chat-toggle{right:calc(min(340px,40%) + 12px)}#status{position:absolute;top:12px;left:16px;pointer-events:none}#controls{position:absolute;bottom:12px;left:16px;display:flex;gap:8px}button{background:#313844;color:#fff;border:1px solid #78808b;padding:7px 14px;border-radius:4px;cursor:pointer}[hidden]{display:none!important}</style>
</head><body>${stage}${chat}<div id="status" role="status"></div><div id="controls"><button id="shared" hidden>Pause for everyone</button><button id="sound" hidden>Enable playback and sound</button></div>${source.chat || source.chatFeed ? '<button id="chat-toggle">Hide chat</button>' : ""}
${source.kind === "iframe" ? "" : '<script src="https://cdn.jsdelivr.net/npm/hls.js@1.6.9/dist/hls.min.js"></script>'}
<script>const config=${config},video=document.querySelector('video'),status=document.getElementById('status'),shared=document.getElementById('shared'),sound=document.getElementById('sound');
let adapter=null,state=config.initial,owner=config.owner,ready=false,applyingUntil=0,lastRevision=-1,posting=Promise.resolve(),polling=false;
const now=()=>performance.now();let stateReceived=now();
function displayControls(){shared.hidden=!config.sync||!owner;shared.textContent=state?.paused?'Play for everyone':'Pause for everyone';if(video){video.controls=owner||!config.sync;if(video.controls)document.getElementById('controls').style.bottom='76px';}}
function autoplayBlocked(){sound.hidden=false;status.textContent='Click Enable playback and sound to join the video.';}
function targetPosition(){return state.position+(state.paused?0:Math.max(0,state.serverNow-state.updatedAt)/1000+(now()-stateReceived)/1000);}
function applyState(force=false){if(!ready||!state||!config.sync)return;displayControls();if(owner&&lastRevision>=0&&!force)return;
const desired=targetPosition(),changed=lastRevision!==state.revision;applyingUntil=now()+900;
if(config.youtube&&state.videoId&&adapter.id()!==state.videoId){adapter.load(state.videoId,desired);}
else if(Number.isFinite(desired)&&adapter.seekable()&&(force||changed||Math.abs(adapter.time()-desired)>1.5))adapter.seek(desired);
if(state.paused)adapter.pause();else adapter.play();lastRevision=state.revision;}
async function poll(){if(polling||!config.sync)return;polling=true;try{const response=await fetch(config.playbackUrl,{headers:{Authorization:config.authorization},cache:'no-store'});if(!response.ok){status.textContent='Shared playback is unavailable.';return;}
const next=await response.json();if(next.sourceUrl!==config.sourceUrl)return;state=next;stateReceived=now();owner=next.owner;applyState();}catch{status.textContent='Reconnecting shared playback\u2026';}finally{polling=false;}}
function publish(paused){if(!ready||!owner||!config.sync||now()<applyingUntil)return;const body={paused,position:Math.max(0,adapter.time()||0),sourceUrl:config.sourceUrl,videoId:config.youtube?adapter.id():''};
posting=posting.catch(()=>{}).then(async()=>{const response=await fetch(config.playbackUrl,{method:'PUT',headers:{Authorization:config.authorization,'content-type':'application/json'},body:JSON.stringify(body)});if(!response.ok)throw new Error('Shared playback update failed');state=await response.json();stateReceived=now();lastRevision=state.revision;displayControls();status.textContent='';}).catch(error=>{status.textContent=error.message;});}
shared.addEventListener('click',()=>{applyingUntil=0;const pause=!state?.paused;if(pause)adapter.pause();else adapter.play();publish(pause);});
sound.addEventListener('click',()=>{sound.hidden=true;status.textContent='';applyingUntil=now()+900;adapter?.unmute();if(state?.paused){adapter?.play();setTimeout(()=>adapter?.pause(),100);}else if(config.sync)applyState(true);else adapter?.play();});
function playerReady(){ready=true;displayControls();applyState(true);poll();if(config.sync)setInterval(poll,500);}
if(video){adapter={time:()=>video.currentTime,seek:(t)=>{try{video.currentTime=t;}catch{}},seekable:()=>Number.isFinite(video.duration)&&video.duration>0&&video.seekable.length>0&&video.seekable.end(video.seekable.length-1)>0,pause:()=>video.pause(),play:()=>video.play().catch(autoplayBlocked),unmute:()=>{video.muted=false;}};
video.addEventListener('loadedmetadata',()=>{if(!ready)playerReady();else applyState(true);});
video.addEventListener('playing',()=>{status.textContent='';sound.hidden=true;publish(false);});video.addEventListener('pause',()=>publish(true));video.addEventListener('seeked',()=>publish(video.paused));video.addEventListener('ended',()=>publish(true));
video.addEventListener('error',()=>{status.textContent='This stream could not be played. Check the link and try again.';});
if(config.kind==='hls'&&window.Hls&&Hls.isSupported()){const hls=new Hls({liveSyncDurationCount:2,backBufferLength:10,xhrSetup:(xhr,url)=>{if(config.authorization&&new URL(url,location.href).origin===location.origin)xhr.setRequestHeader('Authorization',config.authorization);}});hls.loadSource(config.url);hls.attachMedia(video);hls.on(Hls.Events.MANIFEST_PARSED,()=>{if(!config.sync)adapter.play();});hls.on(Hls.Events.ERROR,(_,data)=>{if(data.fatal)status.textContent='The live stream is unavailable. Check that the broadcaster is online.';});}
else{video.src=config.url;if(!config.sync)adapter.play();}}
else if(config.youtube&&config.sync){window.onYouTubeIframeAPIReady=()=>{const player=new YT.Player('provider',{events:{onReady:()=>{adapter={time:()=>player.getCurrentTime(),seek:t=>player.seekTo(t,true),seekable:()=>player.getDuration()>0,pause:()=>player.pauseVideo(),play:()=>player.playVideo(),unmute:()=>player.unMute(),id:()=>player.getVideoData().video_id||'',load:(id,t)=>player.loadVideoById(id,t)};playerReady();},onStateChange:event=>{if(event.data===1)publish(false);else if(event.data===2||event.data===0)publish(true);},onAutoplayBlocked:autoplayBlocked}});};const script=document.createElement('script');script.src='https://www.youtube.com/iframe_api';document.head.append(script);}
else if(config.twitch&&config.sync){const script=document.createElement('script');script.src='https://player.twitch.tv/js/embed/v1.js';script.onload=()=>{const url=new URL(config.url),host=document.createElement('div');host.id='twitch';host.style.height='100%';document.getElementById('provider').replaceWith(host);const player=new Twitch.Player('twitch',{width:'100%',height:'100%',parent:[location.hostname],video:url.searchParams.get('video')||undefined,channel:url.searchParams.get('channel')||undefined});player.addEventListener(Twitch.Player.READY,()=>{adapter={time:()=>player.getCurrentTime(),seek:t=>player.seek(t),seekable:()=>Boolean(url.searchParams.get('video')),pause:()=>player.pause(),play:()=>player.play(),unmute:()=>player.setMuted(false)};playerReady();});player.addEventListener(Twitch.Player.PLAY,()=>publish(false));player.addEventListener(Twitch.Player.PAUSE,()=>publish(true));};document.head.append(script);}
displayControls();
${NATIVE_SCRIPT}const chatToggle=document.getElementById('chat-toggle'),siteChat=document.getElementById('site-chat');
function showChat(on){document.body.classList.toggle('chat-hidden',!on);if(chatToggle)chatToggle.textContent=on?'Hide chat':'Show chat';native(on);try{localStorage.setItem('jamjar-hangout-chat',on?'1':'0');}catch{}}
if(chatToggle){let on=true;try{on=localStorage.getItem('jamjar-hangout-chat')!=='0';}catch{}showChat(on);chatToggle.addEventListener('click',()=>showChat(document.body.classList.contains('chat-hidden')));}else native(false);
siteChat?.addEventListener('click',()=>openLink(config.link));
if(config.chatFeed){const list=document.getElementById('feed'),decode=(text)=>{const area=document.createElement('textarea');area.innerHTML=String(text??'');return area.value;},seen=new Set();let first=true;
document.getElementById('feed-post').addEventListener('click',()=>openLink(config.link));
const add=(entry)=>{if(!entry||seen.has(entry.id))return;seen.add(entry.id);const item=document.createElement('li'),avatar=document.createElement('img'),body=document.createElement('div'),name=document.createElement('b'),text=document.createElement('p'),time=document.createElement('time');
const thumb=String(entry.user?.thumb_url??'');if(thumb.startsWith('https://img.hearthis.at/'))avatar.src=thumb;avatar.alt='';name.textContent=decode(entry.user?.username??'');text.append(name,decode(entry.comment));time.textContent=String(entry.timestamp??'').slice(11,16);body.append(text,time);item.append(avatar,body);list.append(item);};
async function pollFeed(){try{const response=await fetch(config.chatFeed,{cache:'no-store'});if(!response.ok)return;const entries=(await response.json()).flatMap(entry=>[entry,...(Array.isArray(entry.replies)?entry.replies:[])]).sort((a,b)=>String(a.timestamp).localeCompare(String(b.timestamp)));
const stick=list.scrollHeight-list.scrollTop-list.clientHeight<40;entries.forEach(add);if(!seen.size&&first){const empty=document.createElement('li');empty.id='feed-empty';empty.textContent='No messages yet.';list.append(empty);}else document.getElementById('feed-empty')?.remove();if(first||stick)list.scrollTop=list.scrollHeight;first=false;}catch{}}
pollFeed();setInterval(pollFeed,5000);}</script></body></html>`;
}

module.exports = { hangoutSource, hangoutPlayerPage };
