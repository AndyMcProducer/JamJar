const badRequest = (message) => { const error = new Error(message); error.status = 400; return error; };

const escaped = (value) => String(value).replace(/[&<>"']/g, (char) => ({
  "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
})[char]);

async function hangoutSource(rawUrl, parent, fetcher = fetch) {
  const url = new URL(rawUrl);
  const host = url.hostname.toLowerCase().replace(/^www\./, "");
  if (["youtube.com", "m.youtube.com", "youtu.be", "youtube-nocookie.com"].includes(host)) {
    const parts = url.pathname.split("/").filter(Boolean);
    const video = host === "youtu.be" ? parts[0] : url.searchParams.get("v")
      ?? (["live", "shorts", "embed"].includes(parts[0]) ? parts[1] : "");
    const list = url.searchParams.get("list");
    if (!video && !list) throw badRequest("Use a YouTube video, live stream or playlist link");
    if (video && !/^[A-Za-z0-9_-]{11}$/.test(video)) throw badRequest("Invalid YouTube video ID");
    if (list && !/^[A-Za-z0-9_-]+$/.test(list)) throw badRequest("Invalid YouTube playlist ID");
    const embed = new URL(`https://www.youtube.com/embed/${video || "videoseries"}`);
    if (list) embed.searchParams.set("list", list);
    embed.searchParams.set("autoplay", "1");
    return { kind: "iframe", url: embed.href };
  }
  if (host === "twitch.tv" || host === "player.twitch.tv") {
    const parts = url.pathname.split("/").filter(Boolean);
    const video = url.searchParams.get("video") ?? (parts[0] === "videos" ? parts[1] : "");
    const channel = url.searchParams.get("channel") ?? (video ? "" : parts[0]);
    if (video && !/^v?\d+$/.test(video) || !video && !/^[A-Za-z0-9_]+$/.test(channel ?? "")) {
      throw badRequest("Use a Twitch channel or video link");
    }
    const embed = new URL("https://player.twitch.tv/");
    embed.searchParams.set(video ? "video" : "channel", video ? `v${video.replace(/^v/, "")}` : channel);
    embed.searchParams.set("parent", parent);
    embed.searchParams.set("autoplay", "true");
    return { kind: "iframe", url: embed.href };
  }
  if (host === "hearthis.at") {
    if (url.pathname.startsWith("/embed/")) return { kind: "iframe", url: url.href };
    const endpoint = new URL("https://hearthis.at/oembed/?format=json");
    endpoint.searchParams.set("url", url.href);
    const response = await fetcher(endpoint, { signal: AbortSignal.timeout(8000), redirect: "error" });
    if (!response.ok) throw badRequest("The hearthis.at player is unavailable for this link");
    const data = await response.json();
    const src = /<iframe\b[^>]*\bsrc=["']([^"']+)["']/i.exec(data.html ?? "")?.[1];
    if (!src) throw badRequest("The hearthis.at link has no embeddable player");
    const embed = new URL(src.replace(/&amp;/g, "&"));
    if (embed.protocol !== "https:" || embed.hostname !== "hearthis.at" || !embed.pathname.startsWith("/embed/")) {
      throw badRequest("Invalid hearthis.at player");
    }
    return { kind: "iframe", url: embed.href };
  }
  if (["rtmp:", "rtmps:"].includes(url.protocol)) return { kind: "rtmp", url: rawUrl };
  if (!["http:", "https:"].includes(url.protocol)) throw badRequest("Unsupported stream URL");
  return { kind: /\.m3u8(?:$|\?)/i.test(rawUrl) ? "hls" : "video", url: rawUrl };
}

function hangoutPlayerPage(source, { title = "", authorization = "", playbackUrl = "", sourceUrl = "", owner = false, initial = null } = {}) {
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
  return `<!doctype html><html lang="en"><head><meta charset="utf-8"><title>${escaped(title)}</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>html,body{margin:0;width:100%;height:100%;overflow:hidden;background:#101318;color:#ddd;font:14px sans-serif}iframe,video{display:block;border:0;width:100%;height:100%;object-fit:contain}#status{position:absolute;top:12px;left:16px;pointer-events:none}#controls{position:absolute;bottom:12px;left:16px;display:flex;gap:8px}button{background:#313844;color:#fff;border:1px solid #78808b;padding:7px 14px;border-radius:4px;cursor:pointer}[hidden]{display:none!important}</style>
</head><body>${player}<div id="status" role="status"></div><div id="controls"><button id="shared" hidden>Pause for everyone</button><button id="sound" hidden>Enable playback and sound</button></div>
${source.kind === "iframe" ? "" : '<script src="https://cdn.jsdelivr.net/npm/hls.js@1.6.9/dist/hls.min.js"></script>'}
<script>const config=${config},video=document.querySelector('video'),status=document.getElementById('status'),shared=document.getElementById('shared'),sound=document.getElementById('sound');
let adapter=null,state=config.initial,owner=config.owner,ready=false,applyingUntil=0,lastRevision=-1,posting=Promise.resolve(),polling=false;
const now=()=>performance.now();let stateReceived=now();
function displayControls(){shared.hidden=!config.sync||!owner;shared.textContent=state?.paused?'Play for everyone':'Pause for everyone';if(video)video.controls=owner||!config.sync;}
function autoplayBlocked(){sound.hidden=false;status.textContent='Click Enable playback and sound to join the video.';}
function targetPosition(){return state.position+(state.paused?0:Math.max(0,state.serverNow-state.updatedAt)/1000+(now()-stateReceived)/1000);}
function applyState(force=false){if(!ready||!state||!config.sync)return;displayControls();if(owner&&lastRevision>=0&&!force)return;
const desired=targetPosition(),changed=lastRevision!==state.revision;applyingUntil=now()+900;
if(config.youtube&&state.videoId&&adapter.id()!==state.videoId){adapter.load(state.videoId,desired);}
else if(Number.isFinite(desired)&&adapter.seekable()&&(force||changed||Math.abs(adapter.time()-desired)>1.5))adapter.seek(desired);
if(state.paused)adapter.pause();else adapter.play();lastRevision=state.revision;}
async function poll(){if(polling||!config.sync)return;polling=true;try{const response=await fetch(config.playbackUrl,{headers:{Authorization:config.authorization},cache:'no-store'});if(!response.ok){status.textContent='Shared playback is unavailable.';return;}
const next=await response.json();if(next.sourceUrl!==config.sourceUrl)return;state=next;stateReceived=now();owner=next.owner;applyState();}catch{status.textContent='Reconnecting shared playback�';}finally{polling=false;}}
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
displayControls();</script></body></html>`;
}

module.exports = { hangoutSource, hangoutPlayerPage };
