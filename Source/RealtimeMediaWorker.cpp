#include "RealtimeMediaWorker.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>
#include <utility>

namespace ninjam::media
{
namespace
{

constexpr auto workerSleep = std::chrono::milliseconds (2);
constexpr auto mixWindowMicros = std::int64_t { 10'000 };
constexpr int maximumCaptureDrainsPerIteration = 8;
constexpr int maximumInboundPacketsPerIteration = 64;

[[nodiscard]] std::int64_t monotonicNowMicros() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds> (now).count();
}

void setReason (std::string* reason, std::string text)
{
    if (reason != nullptr)
        *reason = std::move (text);
}

} // namespace

bool RealtimeMediaWorkerSettings::isValid() const noexcept
{
    return audioEngine != nullptr
        && (captureChannels == 1 || captureChannels == 2)
        && opusBitrateBps >= 6'000 && opusBitrateBps <= 512'000
        && maximumInboundPackets >= 16 && maximumInboundPackets <= 4'096
        && static_cast<bool> (callbacks.sendOpusPacket);
}

RealtimeMediaWorker::~RealtimeMediaWorker()
{
    stop();
}

bool RealtimeMediaWorker::configure (RealtimeMediaWorkerSettings requested,
                                      std::string* reason)
{
    stop();
    if (! requested.isValid())
    {
        setReason (reason, "Realtime audio settings are invalid.");
        setError ("Realtime audio settings are invalid.");
        return false;
    }

    OpusIntervalCodecSettings codec;
    codec.channels = requested.captureChannels;
    codec.bitrateBps = requested.opusBitrateBps;
    codec.application = OPUS_APPLICATION_AUDIO;
    if (const auto result = encoder.configure (codec); ! result)
    {
        const auto detail = std::string { "Could not configure realtime Opus encoder: " } + result.message();
        setReason (reason, detail);
        setError (detail);
        return false;
    }

    settings = std::move (requested);
    decoders.clear();
    capturedFrames = 0;
    captureFrameSequence = 0;
    captureSequenceValid = false;
    pendingMix.clear();
    nextMixReleaseMicros = 0;
    captureFormatAccepted.store (false, std::memory_order_release);
    configured.store (true, std::memory_order_release);
    setError ({});
    return true;
}

bool RealtimeMediaWorker::start (std::string* reason)
{
    if (! configured.load (std::memory_order_acquire))
    {
        setReason (reason, "Configure realtime audio before starting it.");
        return false;
    }
    if (running.exchange (true, std::memory_order_acq_rel))
    {
        setReason (reason, "Realtime audio is already running.");
        return false;
    }

    try
    {
        worker = std::thread ([this] { workerLoop(); });
        return true;
    }
    catch (const std::exception& error)
    {
        running.store (false, std::memory_order_release);
        const auto detail = std::string { "Could not start realtime audio worker: " } + error.what();
        setReason (reason, detail);
        setError (detail);
        return false;
    }
}

void RealtimeMediaWorker::stop()
{
    running.store (false, std::memory_order_release);
    if (worker.joinable())
        worker.join();

    if (settings.audioEngine != nullptr)
        settings.audioEngine->clearRemotePlayout();

    std::scoped_lock lock (inboundMutex);
    inboundPackets.clear();
    pendingMix.clear();
    decoders.clear();
}

bool RealtimeMediaWorker::submitInboundOpus (std::string peerId,
                                              const std::span<const std::uint8_t> packet,
                                              const std::int64_t timestampMicros,
                                              std::string* reason)
{
    if (! running.load (std::memory_order_acquire))
    {
        setReason (reason, "Realtime audio is not running.");
        return false;
    }
    if (peerId.empty() || peerId.size() > 64 || packet.empty()
        || packet.size() > opusMaximumPacketBytes || timestampMicros < 0)
    {
        setReason (reason, "Received an invalid realtime Opus packet.");
        return false;
    }

    InboundPacket inbound;
    inbound.peerId = std::move (peerId);
    inbound.bytes.assign (packet.begin(), packet.end());
    inbound.timestampMicros = timestampMicros;

    std::scoped_lock lock (inboundMutex);
    if (inboundPackets.size() >= settings.maximumInboundPackets)
    {
        inboundPackets.pop_front();
        droppedInboundPackets.fetch_add (1, std::memory_order_relaxed);
    }
    inboundPackets.push_back (std::move (inbound));
    receivedPackets.fetch_add (1, std::memory_order_relaxed);
    return true;
}

RealtimeMediaWorkerStatus RealtimeMediaWorker::getStatus() const
{
    RealtimeMediaWorkerStatus status;
    status.configured = configured.load (std::memory_order_acquire);
    status.running = running.load (std::memory_order_acquire);
    status.captureFormatAccepted = captureFormatAccepted.load (std::memory_order_acquire);
    status.encodedPackets = encodedPackets.load (std::memory_order_relaxed);
    status.sentPackets = sentPackets.load (std::memory_order_relaxed);
    status.receivedPackets = receivedPackets.load (std::memory_order_relaxed);
    status.decodedPackets = decodedPackets.load (std::memory_order_relaxed);
    status.droppedInboundPackets = droppedInboundPackets.load (std::memory_order_relaxed);
    status.captureDiscontinuities = captureDiscontinuities.load (std::memory_order_relaxed);
    status.queuedOutputFrames = queuedOutputFrames.load (std::memory_order_relaxed);
    status.droppedOutputFrames = droppedOutputFrames.load (std::memory_order_relaxed);
    std::scoped_lock lock (statusMutex);
    status.lastError = lastError;
    return status;
}

void RealtimeMediaWorker::workerLoop()
{
    while (running.load (std::memory_order_acquire))
    {
        drainLocalCapture();
        processInboundPackets();
        releaseMixedRemoteAudio();
        std::this_thread::sleep_for (workerSleep);
    }

    processInboundPackets();
    releaseMixedRemoteAudio (true);
}

void RealtimeMediaWorker::drainLocalCapture()
{
    if (settings.audioEngine == nullptr)
        return;

    const auto audioStatus = settings.audioEngine->getStatus();
    const auto at48k = audioStatus.running
        && std::abs (audioStatus.sampleRate - static_cast<double> (opusIntervalSampleRate)) < 0.5;
    captureFormatAccepted.store (at48k, std::memory_order_release);

    std::array<float*, 2> planar { capturePlanar[0].data(), capturePlanar[1].data() };
    for (int index = 0; index < maximumCaptureDrainsPerIteration; ++index)
    {
        const auto drained = settings.audioEngine->drainCapturedAudio (
            planar.data(), settings.captureChannels, static_cast<int> (opusSamplesPerFrame));
        if (drained.samplesRead <= 0)
            break;

        if (! at48k)
            continue;

        if (drained.discontinuityBefore || ! captureSequenceValid
            || (captureSequenceValid && drained.firstSampleSequence != captureFrameSequence + capturedFrames))
        {
            (void) encoder.reset();
            capturedFrames = 0;
            captureFrameSequence = drained.firstSampleSequence;
            captureSequenceValid = true;
            captureDiscontinuities.fetch_add (1, std::memory_order_relaxed);
        }

        for (int frame = 0; frame < drained.samplesRead; ++frame)
        {
            const auto outputOffset = (capturedFrames + static_cast<std::size_t> (frame))
                                    * settings.captureChannels;
            for (std::uint8_t channel = 0; channel < settings.captureChannels; ++channel)
                captureInterleaved[outputOffset + channel] = capturePlanar[channel][frame];
        }
        capturedFrames += static_cast<std::size_t> (drained.samplesRead);

        while (capturedFrames >= opusSamplesPerFrame)
        {
            OpusPcmFrame frame;
            frame.timing.intervalId = 0;
            frame.timing.frameIndex = 0;
            frame.timing.sampleOffset = 0;
            frame.timing.captureRoomPtsMicros = samplesToMicros (captureFrameSequence);
            frame.channels = settings.captureChannels;
            frame.samples = std::span<const float> { captureInterleaved.data(),
                                                       opusSamplesPerFrame * settings.captureChannels };
            OpusEncodedFrame encoded;
            const auto result = encoder.encode (frame, encodedPacket, encoded);
            if (! result)
            {
                setError (std::string { "Realtime Opus encode failed: " } + result.message());
                break;
            }

            encodedPackets.fetch_add (1, std::memory_order_relaxed);
            std::string sendReason;
            if (settings.callbacks.sendOpusPacket (encoded.payload, frame.timing.captureRoomPtsMicros,
                                                   &sendReason))
                sentPackets.fetch_add (1, std::memory_order_relaxed);
            else if (! sendReason.empty())
                setError (sendReason);

            captureFrameSequence += opusSamplesPerFrame;
            capturedFrames -= opusSamplesPerFrame;
            if (capturedFrames != 0)
            {
                const auto values = capturedFrames * settings.captureChannels;
                std::move (captureInterleaved.begin() + static_cast<std::ptrdiff_t> (
                               opusSamplesPerFrame * settings.captureChannels),
                           captureInterleaved.begin() + static_cast<std::ptrdiff_t> (
                               opusSamplesPerFrame * settings.captureChannels + values),
                           captureInterleaved.begin());
            }
        }
    }
}

void RealtimeMediaWorker::processInboundPackets()
{
    std::deque<InboundPacket> pending;
    {
        std::scoped_lock lock (inboundMutex);
        const auto count = std::min<std::size_t> (inboundPackets.size(), maximumInboundPacketsPerIteration);
        for (std::size_t index = 0; index < count; ++index)
        {
            pending.push_back (std::move (inboundPackets.front()));
            inboundPackets.pop_front();
        }
    }

    for (auto& inbound : pending)
    {
        auto [iterator, inserted] = decoders.try_emplace (inbound.peerId);
        auto& decoder = iterator->second;
        if (inserted)
        {
            OpusIntervalCodecSettings codec;
            codec.channels = 2;
            codec.bitrateBps = settings.opusBitrateBps;
            if (const auto result = decoder.configure (codec); ! result)
            {
                setError (std::string { "Could not configure a realtime Opus decoder: " } + result.message());
                decoders.erase (iterator);
                continue;
            }
        }

        OpusEncodedFrame encoded;
        encoded.timing.intervalId = 0;
        encoded.timing.frameIndex = 0;
        encoded.timing.sampleOffset = 0;
        encoded.timing.captureRoomPtsMicros = inbound.timestampMicros;
        encoded.channels = 2;
        encoded.payload = inbound.bytes;

        PendingSourceFrame decoded;
        decoded.peerId = std::move (inbound.peerId);
        OpusDecodedFrame decodedInfo;
        const auto result = decoder.decode (encoded, decoded.interleaved, decodedInfo);
        if (! result)
        {
            setError (std::string { "Realtime Opus decode failed: " } + result.message());
            continue;
        }

        decodedPackets.fetch_add (1, std::memory_order_relaxed);
        pendingMix.push_back (std::move (decoded));
        if (nextMixReleaseMicros == 0)
            nextMixReleaseMicros = monotonicNowMicros() + mixWindowMicros;
    }
}

void RealtimeMediaWorker::releaseMixedRemoteAudio (const bool force)
{
    if (pendingMix.empty() || settings.audioEngine == nullptr)
        return;
    if (! force && monotonicNowMicros() < nextMixReleaseMicros)
        return;

    std::array<float, opusSamplesPerFrame> left {};
    std::array<float, opusSamplesPerFrame> right {};
    const auto mixGains = settings.peerMixGains ? settings.peerMixGains()
                                              : std::unordered_map<std::string, float> {};
    const auto gain = 1.0f / static_cast<float> (pendingMix.size());
    for (const auto& source : pendingMix)
    {
        const auto mixIterator = mixGains.find (source.peerId);
        const auto sourceGain = mixIterator != mixGains.end() ? mixIterator->second : 1.0f;
        const auto effectiveGain = gain * std::clamp (sourceGain, 0.0f, 2.0f);
        for (std::size_t frame = 0; frame < opusSamplesPerFrame; ++frame)
        {
            left[frame] += source.interleaved[frame * 2] * effectiveGain;
            right[frame] += source.interleaved[frame * 2 + 1] * effectiveGain;
        }
    }

    const std::array<const float*, 2> planar { left.data(), right.data() };
    const auto queued = settings.audioEngine->queueRemotePlayout (planar.data(), 2,
                                                                    static_cast<int> (opusSamplesPerFrame));
    if (queued.samplesQueued == static_cast<int> (opusSamplesPerFrame))
        queuedOutputFrames.fetch_add (opusSamplesPerFrame, std::memory_order_relaxed);
    else
    {
        droppedOutputFrames.fetch_add (opusSamplesPerFrame, std::memory_order_relaxed);
        settings.audioEngine->clearRemotePlayout();
    }

    pendingMix.clear();
    nextMixReleaseMicros = 0;
}

void RealtimeMediaWorker::setError (std::string detail)
{
    std::scoped_lock lock (statusMutex);
    lastError = std::move (detail);
}

std::int64_t RealtimeMediaWorker::samplesToMicros (const std::uint64_t samples) noexcept
{
    constexpr auto scale = static_cast<long double> (1'000'000.0L)
                         / static_cast<long double> (opusIntervalSampleRate);
    const auto micros = static_cast<long double> (samples) * scale;
    if (micros >= static_cast<long double> (std::numeric_limits<std::int64_t>::max()))
        return std::numeric_limits<std::int64_t>::max();
    return static_cast<std::int64_t> (micros);
}

} // namespace ninjam::media
