#pragma once

#include "AudioEngine.h"
#include "OpusIntervalCodec.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ninjam::media
{

// A deliberately separate worker for a live room. It never touches the ASIO
// callback, room BPM/BPI, interval manifests, or the WebView. The existing
// interval worker remains the owner of all NINJAM-style capture and playout.
struct RealtimeMediaWorkerCallbacks
{
    std::function<bool(std::span<const std::uint8_t> opusPacket,
                       std::int64_t captureTimestampMicros,
                       std::string* reason)> sendOpusPacket;
};

struct RealtimeMediaWorkerSettings
{
    AudioEngine* audioEngine = nullptr;
    std::uint8_t captureChannels = 2;
    int opusBitrateBps = 96'000;
    std::size_t maximumInboundPackets = 256;
    RealtimeMediaWorkerCallbacks callbacks;
    // Optional per-peer linear gain lookup (mute/solo already resolved by the
    // owner). Missing peers mix at unity.
    std::function<std::unordered_map<std::string, float>()> peerMixGains;
    // Optional per-peer pan (-1..+1, see ninjam::panToBalanceGains). Missing
    // peers sit in the centre.
    std::function<std::unordered_map<std::string, float>()> peerMixPans;

    [[nodiscard]] bool isValid() const noexcept;
};

struct RealtimeMediaWorkerStatus
{
    bool configured = false;
    bool running = false;
    bool captureFormatAccepted = false;
    std::uint64_t encodedPackets = 0;
    std::uint64_t sentPackets = 0;
    std::uint64_t receivedPackets = 0;
    std::uint64_t decodedPackets = 0;
    std::uint64_t droppedInboundPackets = 0;
    std::uint64_t captureDiscontinuities = 0;
    std::uint64_t queuedOutputFrames = 0;
    std::uint64_t droppedOutputFrames = 0;
    std::string lastError;
};

class RealtimeMediaWorker final
{
public:
    RealtimeMediaWorker() = default;
    ~RealtimeMediaWorker();

    RealtimeMediaWorker(const RealtimeMediaWorker&) = delete;
    RealtimeMediaWorker& operator= (const RealtimeMediaWorker&) = delete;

    [[nodiscard]] bool configure (RealtimeMediaWorkerSettings settings,
                                  std::string* reason = nullptr);
    [[nodiscard]] bool start (std::string* reason = nullptr);
    void stop();

    [[nodiscard]] bool submitInboundOpus (std::string peerId,
                                          std::span<const std::uint8_t> packet,
                                          std::int64_t timestampMicros,
                                          std::string* reason = nullptr);
    [[nodiscard]] RealtimeMediaWorkerStatus getStatus() const;

private:
    struct InboundPacket
    {
        std::string peerId;
        std::vector<std::uint8_t> bytes;
        std::int64_t timestampMicros = 0;
    };

    struct PendingSourceFrame
    {
        std::string peerId;
        std::array<float, opusSamplesPerFrame * 2> interleaved {};
    };

    // Per-peer decoded-frame FIFO. Frames leave in capture order, so a peer's
    // audio stays gapless regardless of how network jitter groups arrivals.
    struct PeerAudioQueue
    {
        static constexpr std::size_t maximumBufferedFrames = 50; // ~1 s at 20 ms
        std::deque<std::array<float, opusSamplesPerFrame * 2>> frames;
        std::array<float, opusSamplesPerFrame * 2> lastFrame {};
        bool hasLastFrame = false;
        std::int64_t lastArrivalMicros = 0;
    };

    void workerLoop();
    void drainLocalCapture();
    void processInboundPackets();
    void releaseMixedRemoteAudio (bool force = false);
    void mixOneOutputFrame();
    void setError (std::string detail);
    [[nodiscard]] static std::int64_t samplesToMicros (std::uint64_t samples) noexcept;

    RealtimeMediaWorkerSettings settings;
    std::thread worker;
    std::atomic<bool> configured { false };
    std::atomic<bool> running { false };
    std::atomic<bool> captureFormatAccepted { false };

    mutable std::mutex inboundMutex;
    std::deque<InboundPacket> inboundPackets;

    mutable std::mutex statusMutex;
    std::string lastError;
    std::atomic<std::uint64_t> encodedPackets { 0 };
    std::atomic<std::uint64_t> sentPackets { 0 };
    std::atomic<std::uint64_t> receivedPackets { 0 };
    std::atomic<std::uint64_t> decodedPackets { 0 };
    std::atomic<std::uint64_t> droppedInboundPackets { 0 };
    std::atomic<std::uint64_t> captureDiscontinuities { 0 };
    std::atomic<std::uint64_t> queuedOutputFrames { 0 };
    std::atomic<std::uint64_t> droppedOutputFrames { 0 };

    OpusIntervalEncoder encoder;
    std::unordered_map<std::string, OpusIntervalDecoder> decoders;
    std::array<std::array<float, opusSamplesPerFrame>, 2> capturePlanar {};
    std::array<float, opusSamplesPerFrame * 2> captureInterleaved {};
    std::array<std::uint8_t, opusMaximumPacketBytes> encodedPacket {};
    std::size_t capturedFrames = 0;
    std::uint64_t captureFrameSequence = 0;
    bool captureSequenceValid = false;
    std::unordered_map<std::string, PeerAudioQueue> peerAudio;
    // Jitter-buffer depth target in 48 kHz output samples (~100 ms). The
    // worker only queues another 20 ms mix frame while the playout ring
    // sits below this, so network jitter is absorbed before the device.
    static constexpr int targetQueuedPlayoutSamples = 4'800;
};

} // namespace ninjam::media
