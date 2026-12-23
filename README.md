# JamJar

A Windows-first native companion for an interval-based P2P music session. The
interface is a bundled WebView2 page, while timing-critical work stays native:
ASIO audio I/O, room timing, Opus/media workers, and WebRTC data channels.

## Getting the source

JamJar uses a pinned `libdatachannel` submodule. Clone it with its dependencies:

```powershell
git clone --recurse-submodules https://github.com/AndyMcProducer/JamJar.git
cd JamJar
```

For an existing checkout, initialise the pinned dependency with:

```powershell
git submodule update --init --recursive
```

## Current working milestone

- JUCE 8/WebView2 desktop shell with a bundled `web/index.html` control
  surface.
- Native ASIO device manager, input meter, local-monitor control, and a
  preallocated single-producer/single-consumer capture handoff. A worker sees
  capture sequence/discontinuity information rather than silently joining
  audio across an overrun or device restart.
- `libdatachannel` 0.24.6 compiled as a static native dependency, including
  its WebSocket client for the native signalling connection.
- Native-to-WebView bridge with a deliberately narrow command/event surface.
- An honest WebView dashboard: it starts offline and empty, then renders only
  the native device state, input meter, authoritative room clock, and
  signalling roster. It contains no simulated peers, levels, or interval
  progress; per-peer gain/mute/solo controls remain absent until that native
  mixer exists.
- A self-hostable signalling service that elects a host, owns BPM/BPI timing
  revisions, and relays SDP/ICE only. It never transports media bytes.
- A real native WebRTC data-channel path: two local native peers have been
  tested joining a room, negotiating, delivering an interval packet directly,
  and receiving a server-authoritative BPM/BPI schedule change.
- Bounded, checksummed interval manifests/fragments and inner Opus/H.264
  payload containers. Audio packet boundaries and video access-unit PTS/keyframe
  information survive P2P transfer.
- A native 48 kHz audio path: microphone/ASIO capture is assembled into Opus
  intervals, sent through direct data channels, decoded on the receiving
  worker, and mixed into the receiving ASIO output at its N+2 boundary.
- Explicit-only Media Foundation webcam/H.264 capture. The user must turn on
  the Camera A/V switch before Windows is asked to open a camera. Each emitted
  video take begins with a boundary keyframe, so a late P-frame cannot poison
  a future interval.
- A native remote-video presenter that decodes a complete H.264 interval
  before its N+2 boundary, converts it into a bounded JPEG frame sequence,
  and exposes frames to the WebView through one fixed local resource route.
  The page preloads those frames but starts rendering them only at the shared
  delayed boundary; video is explicitly **not** a second live-call path.
- The first WebView presentation is a single remote-video spotlight. Audio is
  still mixed for every peer; a selectable multi-camera tile view is a UI
  extension rather than a limitation of the synchronized interval transport.
- Camera width, height, and frame rate travel in the existing v1 interval
  manifest reserved bytes, so receivers configure Media Foundation from the
  actual remote format rather than assuming 720p/15 fps.

The native shell and media path build and launch. Automated verification does
not open a physical camera or ASIO device: that requires the user's explicit
camera action and installed hardware. Internet deployment likewise still needs
TLS, STUN/TURN, and authentication appropriate to the room host.

## Interval model

The room owner defines BPM, BPI, and a future shared epoch:

```text
interval duration = BPI * 60 / BPM
120 BPM * 16 BPI = 8 seconds
```

Each outgoing A/V segment carries its room interval ID, timing revision, 48 kHz
audio sample count, and video PTS. Playback is scheduled for a later interval
(N+2 by default), keeping a peer's picture and sound locked together.
Tempo/BPI changes are queued by the room server for a later boundary; never
applied to the currently-recording interval.

The current native playout FIFO holds a full interval plus its four-second
preparation window, so this build accepts interval lengths up to 12 seconds.
That still retains BPM and BPI; choose their combination accordingly (the
default 120 BPM / 16 BPI is an 8-second interval). Remote video presentation
is additionally bounded to 240 JPEG frames, 16 MiB per interval, and the
latest three prepared intervals.

Every inbound manifest is checked against the authoritative room clock before
fragment reassembly or codec decode: its epoch, revision, rounded interval
boundary, 48 kHz sample count, and video capture window must all match the
current BPM/BPI segment. This keeps malformed media within the same 12-second
native resource budget.

## Build

The local toolchain and SDK locations are already configured in `CMakeLists.txt`:

- JUCE: `C:/SDKs/JUCE`
- WebView2 SDK: the installed NuGet package under `%USERPROFILE%/.nuget/packages`
- libdatachannel: `third_party/libdatachannel` with pinned submodules

From a Visual Studio x64 developer prompt:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug --target NINJAMCompanion
```

The Debug executable is placed at:

```text
build/NINJAMCompanion_artefacts/Debug/JamJar.exe
```

On this machine, point CMake at the installed Ninja explicitly if another
Ninja appears first on `PATH`:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_MAKE_PROGRAM=C:/SDKs/ninja/ninja.exe -DCMAKE_BUILD_TYPE=Debug
```

## Local signalling service

The companion defaults to `wss://jamjar.connectall.cc`. For a local development
room, start the self-hosted control plane and pass
`ws://127.0.0.1:8787` as the explicit `signalingUrl` in the `room.join` command:

```powershell
cd signaling
npm install
npm start
```

For an internet-facing room, put the service behind TLS (`wss://`), configure
STUN/TURN endpoints and relay credentials on that service (see
[signaling/README.md](signaling/README.md)),
and add authentication before exposing it publicly.

## Verification

The ordinary unit/integration-free suite is run with:

```powershell
ctest --test-dir build -C Debug --output-on-failure
```

It covers BPM/BPI boundaries, capture interval assembly, Opus codec behavior,
audio/video payload framing, packet reassembly, audio/video encode and receive
pipelines, and A/V playout timing.

The opt-in localhost integration executable additionally requires the local
signalling service to be running. Configure it once with
`-DNINJAM_BUILD_LOCAL_INTEGRATION_TESTS=ON`, then run:

```powershell
build/integration-tests/NINJAMNativeSignalingTransportIntegration.exe
```

It verifies two native peers negotiate direct data channels, transfer a binary
interval envelope peer-to-peer, and receive the same queued BPM/BPI update.

## Video implementation choice

For the Windows native path, use Media Foundation for webcam capture and H.264
encode/decode. Keep ASIO as the only audio device API, and build libopus with
MSVC in the project tree. The installed FFmpeg development bundle is GPL/v3,
so it should not be embedded in a closed-source build.

## Licensing to settle before release

JUCE and ASIO both have distribution/licensing requirements. Before distributing
a proprietary build, choose compatible JUCE and Steinberg ASIO licensing; do not
treat this prototype configuration as release-ready licensing advice.
