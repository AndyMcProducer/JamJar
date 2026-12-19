#include "IntervalMediaWorker.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace ninjam::media
{
namespace
{

constexpr std::int64_t kMicrosPerSecond = 1'000'000;
constexpr std::int64_t kMaximumNativeIntervalDurationMicros = 12'000'000;
constexpr std::uint32_t kMaximumNativeIntervalSamples
    = static_cast<std::uint32_t> (kMaximumNativeIntervalDurationMicros / kMicrosPerSecond)
    * kIntervalAudioSampleRate;
// The native encoder writes zero pre-skip, but accepting up to one Opus-second
// keeps the decoder interoperable with valid independent encoders without
// reopening the former 15-minute decode allocation/work budget.
constexpr std::uint32_t kMaximumInboundOpusPreSkipSamples = kIntervalAudioSampleRate;
constexpr std::uint32_t kMaximumInboundDecodedSamples
    = kMaximumNativeIntervalSamples + kMaximumInboundOpusPreSkipSamples;
constexpr std::size_t kMaximumInboundDecodedPcmBytes
    = static_cast<std::size_t> (kMaximumNativeIntervalSamples) * 2u * sizeof (float);
constexpr std::size_t kMaximumTransportWireBytes = transport::kManifestWireBytes
                                                   + transport::kMaxFragmentPayloadBytes;
constexpr auto kWorkerWakePeriod = std::chrono::milliseconds { 4 };

[[nodiscard]] bool isValidPeerId (std::string_view peerId) noexcept
{
    if (peerId.empty() || peerId.size() > 128)
        return false;

    for (const auto character : peerId)
        if (static_cast<unsigned char> (character) < 0x20u)
            return false;

    return true;
}

[[nodiscard]] bool checkedAdd (std::int64_t left,
                               std::int64_t right,
                               std::int64_t& result) noexcept
{
    if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right)
        || (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right))
        return false;

    result = left + right;
    return true;
}

[[nodiscard]] std::int64_t defaultMonotonicNowMicros() noexcept
{
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds> (elapsed).count();
}

[[nodiscard]] bool finitePositive (double value) noexcept
{
    return std::isfinite (value) && value > 0.0;
}

} // namespace

const char* describeIntervalMediaWorkerError (const IntervalMediaWorkerError error) noexcept
{
    switch (error)
    {
        case IntervalMediaWorkerError::none:                              return "ok";
        case IntervalMediaWorkerError::notConfigured:                     return "the interval media worker is not configured";
        case IntervalMediaWorkerError::alreadyRunning:                    return "the interval media worker is already running";
        case IntervalMediaWorkerError::invalidSettings:                   return "the interval media worker settings are invalid";
        case IntervalMediaWorkerError::audioDeviceNotAt48k:               return "the selected audio device is not running at 48 kHz";
        case IntervalMediaWorkerError::audioPipelineConfigurationFailed:  return "the audio interval pipeline could not be configured";
        case IntervalMediaWorkerError::videoPipelineConfigurationFailed:  return "the video interval pipeline could not be configured";
        case IntervalMediaWorkerError::playoutSchedulerConfigurationFailed:return "the A/V playout scheduler could not be configured";
        case IntervalMediaWorkerError::timingChangeRejected:              return "the future BPM/BPI timing revision was rejected";
        case IntervalMediaWorkerError::inboundQueueFull:                  return "the bounded inbound interval queue is full";
        case IntervalMediaWorkerError::inboundWireTooLarge:               return "the inbound interval packet exceeds the fixed transport cap";
        case IntervalMediaWorkerError::videoQueueFull:                    return "the bounded encoded-video queue is full";
        case IntervalMediaWorkerError::videoAccessUnitInvalid:            return "the encoded H.264 access unit is invalid";
        case IntervalMediaWorkerError::receiveRejected:                   return "the inbound interval was rejected by the receive pipeline";
        case IntervalMediaWorkerError::audioEncodeFailed:                 return "an audio interval could not be encoded";
        case IntervalMediaWorkerError::videoEncodeFailed:                 return "a video interval could not be encoded";
        case IntervalMediaWorkerError::outboundManifestFailed:            return "an outbound interval manifest could not be serialized";
        case IntervalMediaWorkerError::outboundSendFailed:                return "the outbound interval callback rejected a packet";
        case IntervalMediaWorkerError::playoutRejected:                   return "a decoded interval could not be queued for synchronized playout";
    }

    return "unknown interval media worker error";
}

bool IntervalMediaWorkerSettings::isValid() const noexcept
{
    if (audioEngine == nullptr || ! isNativeIntervalDurationSupported (initialClock)
        || (captureChannels != 1 && captureChannels != 2)
        || captureDrainSamples == 0 || captureDrainSamples > 48'000u * 2u
        || maxCaptureDrainsPerIteration == 0
        || ! finitePositive (maxBufferedAudioSeconds)
        || maxBufferedAudioSeconds > 15.0 * 60.0
        || maxCompletedIntervalsPerCall == 0
        || opusBitrateBps < 6'000 || opusBitrateBps > 510'000
        || maxQueuedInboundMessages == 0 || maxQueuedInboundBytes == 0
        || maxQueuedVideoAccessUnits == 0 || maxQueuedVideoBytes == 0
        || maxQueuedVideoBytes > transport::kMaxVideoEncodedBytes
        || maxQueuedOutboundBytes < kMaximumTransportWireBytes
        || maxQueuedOutboundBytes > transport::kMaxVideoEncodedBytes
        || maxOutboundPacketsPerIteration == 0 || maxOutboundPacketsPerIteration > 256
        || playoutPreparationLookaheadMicros < 0
        || optionalVideoGraceMicros < 0
        || optionalVideoGraceMicros > playoutPreparationLookaheadMicros
        || ! playoutRequirements.isValid()
        || roomNowMicros == nullptr || monotonicNowMicros == nullptr)
        return false;

    const auto maximumSamples = maxBufferedAudioSeconds * static_cast<double> (kIntervalAudioSampleRate);
    if (! std::isfinite (maximumSamples)
        || maximumSamples < static_cast<double> (opusSamplesPerFrame)
        || maximumSamples > static_cast<double> (std::numeric_limits<std::size_t>::max()))
        return false;

    // The assembler must be able to hold a complete interval.  Rejecting an
    // enormous BPI/BPM combination is safer than allocating unbounded PCM.
    return initialClock.intervalDurationSeconds() * static_cast<double> (kIntervalAudioSampleRate)
           <= maximumSamples;
}

IntervalMediaWorker::~IntervalMediaWorker()
{
    stop();
}

bool IntervalMediaWorker::configure (IntervalMediaWorkerSettings requestedSettings,
                                      std::string* reason)
{
    stop();

    if (! requestedSettings.isValid())
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::invalidSettings);
        reportError (IntervalMediaWorkerError::invalidSettings,
                     describeIntervalMediaWorkerError (IntervalMediaWorkerError::invalidSettings));
        return false;
    }

    {
        std::scoped_lock lock { queueMutex };
        inboundQueue.clear();
        videoQueue.clear();
        timingQueue.clear();
        queuedInboundBytes = 0;
        queuedVideoBytes = 0;
    }

    settings = std::move (requestedSettings);
    outboundAudioQueue.clear();
    outboundVideoQueue.clear();
    queuedOutboundBytes = 0;
    configured.store (true, std::memory_order_release);
    captureFormatAccepted.store (false, std::memory_order_release);
    activeTimingRevision.store (settings.initialClock.revision, std::memory_order_release);
    activeReassemblies.store (0, std::memory_order_release);
    pendingPlayoutUnits.store (0, std::memory_order_release);
    queuedOutboundPackets.store (0, std::memory_order_release);
    queuedOutboundBytesForStatus.store (0, std::memory_order_release);
    outboundAudioIntervals.store (0, std::memory_order_release);
    outboundVideoIntervals.store (0, std::memory_order_release);
    outboundWirePackets.store (0, std::memory_order_release);
    outboundBackpressureCount.store (0, std::memory_order_release);
    droppedOutboundVideoIntervals.store (0, std::memory_order_release);
    inboundWirePackets.store (0, std::memory_order_release);
    receivedAudioIntervals.store (0, std::memory_order_release);
    receivedVideoIntervals.store (0, std::memory_order_release);
    releasedAudioIntervals.store (0, std::memory_order_release);
    releasedVideoIntervals.store (0, std::memory_order_release);
    captureDiscontinuities.store (0, std::memory_order_release);
    rejectedInboundPackets.store (0, std::memory_order_release);
    playoutIssues.store (0, std::memory_order_release);
    lastError.store (IntervalMediaWorkerError::none, std::memory_order_release);
    {
        std::scoped_lock lock { detailMutex };
        lastDetail.clear();
    }

    return true;
}

bool IntervalMediaWorker::start (std::string* reason)
{
    if (! configured.load (std::memory_order_acquire))
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::notConfigured);
        return false;
    }

    if (running.exchange (true, std::memory_order_acq_rel))
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::alreadyRunning);
        return false;
    }

    if (! initialisePipelines (reason))
    {
        running.store (false, std::memory_order_release);
        return false;
    }

    workerThread = std::thread ([this] { workerLoop(); });
    return true;
}

void IntervalMediaWorker::stop()
{
    const auto wasRunning = running.exchange (false, std::memory_order_acq_rel);
    if (wasRunning)
        queueWake.notify_all();

    if (workerThread.joinable())
        workerThread.join();

    if (! wasRunning)
        return;

    audioEncoder.reset();
    videoEncoder.reset();
    playoutScheduler.reset();
    receivePipeline.reset();
    clocks.clear();
    pendingTiming.clear();
    peerTakeTargets.clear();
    lastPeerTakeTarget.clear();
    pendingAudioOutbound.clear();
    pendingVideoOutbound.clear();
    outboundAudioQueue.clear();
    outboundVideoQueue.clear();
    queuedOutboundBytes = 0;
    captureAnchorValid = false;
    lastCaptureEndRoomMicros = 0;
    captureFormatAccepted.store (false, std::memory_order_release);
    activeReassemblies.store (0, std::memory_order_release);
    pendingPlayoutUnits.store (0, std::memory_order_release);
    queuedOutboundPackets.store (0, std::memory_order_release);
    queuedOutboundBytesForStatus.store (0, std::memory_order_release);
}

bool IntervalMediaWorker::isConfigured() const noexcept
{
    return configured.load (std::memory_order_acquire);
}

bool IntervalMediaWorker::isRunning() const noexcept
{
    return running.load (std::memory_order_acquire);
}

IntervalMediaWorkerStatus IntervalMediaWorker::getStatus() const
{
    IntervalMediaWorkerStatus status;
    status.configured = configured.load (std::memory_order_acquire);
    status.running = running.load (std::memory_order_acquire);
    status.captureFormatAccepted = captureFormatAccepted.load (std::memory_order_acquire);
    status.activeTimingRevision = activeTimingRevision.load (std::memory_order_acquire);
    status.activeReassemblies = activeReassemblies.load (std::memory_order_acquire);
    status.pendingPlayoutUnits = pendingPlayoutUnits.load (std::memory_order_acquire);
    status.queuedOutboundPackets = queuedOutboundPackets.load (std::memory_order_acquire);
    status.queuedOutboundBytes = queuedOutboundBytesForStatus.load (std::memory_order_acquire);
    status.outboundAudioIntervals = outboundAudioIntervals.load (std::memory_order_acquire);
    status.outboundVideoIntervals = outboundVideoIntervals.load (std::memory_order_acquire);
    status.outboundWirePackets = outboundWirePackets.load (std::memory_order_acquire);
    status.outboundBackpressureCount = outboundBackpressureCount.load (std::memory_order_acquire);
    status.droppedOutboundVideoIntervals = droppedOutboundVideoIntervals.load (std::memory_order_acquire);
    status.inboundWirePackets = inboundWirePackets.load (std::memory_order_acquire);
    status.receivedAudioIntervals = receivedAudioIntervals.load (std::memory_order_acquire);
    status.receivedVideoIntervals = receivedVideoIntervals.load (std::memory_order_acquire);
    status.releasedAudioIntervals = releasedAudioIntervals.load (std::memory_order_acquire);
    status.releasedVideoIntervals = releasedVideoIntervals.load (std::memory_order_acquire);
    status.captureDiscontinuities = captureDiscontinuities.load (std::memory_order_acquire);
    status.rejectedInboundPackets = rejectedInboundPackets.load (std::memory_order_acquire);
    status.playoutIssues = playoutIssues.load (std::memory_order_acquire);
    status.lastError = lastError.load (std::memory_order_acquire);

    {
        std::scoped_lock lock { queueMutex };
        status.queuedInboundMessages = inboundQueue.size();
        status.queuedInboundBytes = queuedInboundBytes;
        status.queuedVideoAccessUnits = videoQueue.size();
        status.queuedVideoBytes = queuedVideoBytes;
    }

    {
        std::scoped_lock lock { detailMutex };
        status.lastDetail = lastDetail;
    }

    return status;
}

bool IntervalMediaWorker::submitInboundWire (std::string peerId,
                                              std::vector<std::uint8_t> wire,
                                              std::string* reason)
{
    if (! configured.load (std::memory_order_acquire))
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::notConfigured);
        return false;
    }

    if (! isValidPeerId (peerId) || wire.empty() || wire.size() > kMaximumTransportWireBytes)
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::inboundWireTooLarge);
        reportError (IntervalMediaWorkerError::inboundWireTooLarge,
                     "Rejected a malformed or oversized inbound interval packet.");
        return false;
    }

    bool queued = false;
    {
        std::scoped_lock lock { queueMutex };
        if (inboundQueue.size() < settings.maxQueuedInboundMessages
            && queuedInboundBytes <= settings.maxQueuedInboundBytes
            && wire.size() <= settings.maxQueuedInboundBytes - queuedInboundBytes)
        {
            queuedInboundBytes += wire.size();
            inboundQueue.push_back ({ std::move (peerId), std::move (wire) });
            queued = true;
        }
    }

    if (! queued)
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::inboundQueueFull);
        reportError (IntervalMediaWorkerError::inboundQueueFull,
                     "Dropped an inbound interval packet because the bounded worker queue is full.");
        return false;
    }

    queueWake.notify_one();
    return true;
}

bool IntervalMediaWorker::submitH264AccessUnit (H264CaptureAccessUnit accessUnit,
                                                 std::string* reason)
{
    if (! configured.load (std::memory_order_acquire))
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::notConfigured);
        return false;
    }

    if (! settings.enableVideoCapture)
    {
        if (reason != nullptr)
            *reason = "Video capture is disabled for this interval worker.";
        return false;
    }

    if (accessUnit.captureRoomPtsMicros <= 0 || accessUnit.durationMicros == 0
        || accessUnit.bytes.empty() || accessUnit.bytes.size() > transport::kMaxVideoEncodedBytes
        || accessUnit.codecConfig.size() > transport::kMaximumVideoCodecConfigBytes)
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::videoAccessUnitInvalid);
        reportError (IntervalMediaWorkerError::videoAccessUnitInvalid,
                     "Rejected an invalid H.264 capture access unit.");
        return false;
    }

    const auto bytes = accessUnit.bytes.size() + accessUnit.codecConfig.size();
    if (bytes < accessUnit.bytes.size())
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::videoAccessUnitInvalid);
        return false;
    }

    bool queued = false;
    {
        std::scoped_lock lock { queueMutex };
        if (videoQueue.size() < settings.maxQueuedVideoAccessUnits
            && queuedVideoBytes <= settings.maxQueuedVideoBytes
            && bytes <= settings.maxQueuedVideoBytes - queuedVideoBytes)
        {
            queuedVideoBytes += bytes;
            videoQueue.push_back (std::move (accessUnit));
            queued = true;
        }
    }

    if (! queued)
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::videoQueueFull);
        reportError (IntervalMediaWorkerError::videoQueueFull,
                     "Dropped an encoded camera access unit because the bounded video queue is full.");
        return false;
    }

    queueWake.notify_one();
    return true;
}

bool IntervalMediaWorker::scheduleTimingChange (ScheduledRoomTimingChange change,
                                                 std::string* reason)
{
    if (! configured.load (std::memory_order_acquire))
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::notConfigured);
        return false;
    }

    if (! isNativeIntervalDurationSupported (change.clock)
        || change.effectiveFromInterval != change.clock.firstIntervalId)
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::timingChangeRejected);
        return false;
    }

    {
        std::scoped_lock lock { queueMutex };
        if (timingQueue.size() >= 8)
        {
            if (reason != nullptr)
                *reason = "Too many future BPM/BPI revisions are already queued.";
            return false;
        }

        timingQueue.push_back ({ std::move (change) });
    }

    queueWake.notify_one();
    return true;
}

bool IntervalMediaWorker::initialisePipelines (std::string* reason)
{
    const auto now = settings.roomNowMicros();
    if (now <= 0)
    {
        if (reason != nullptr)
            *reason = "The room clock callback returned an invalid timestamp.";
        reportError (IntervalMediaWorkerError::invalidSettings,
                     "The room clock callback returned an invalid timestamp.");
        return false;
    }

    // The transport protocol has deliberately broad standalone limits, but a
    // native companion admits only a 12-second room interval. Cap decode work
    // again here so a malformed inner Opus pre-skip cannot grow from a valid
    // manifest into the transport's old 15-minute default.
    auto receiveSettings = settings.receiveSettings;
    receiveSettings.maxDecodedSamplesPerChannel = std::min (
        receiveSettings.maxDecodedSamplesPerChannel, kMaximumInboundDecodedSamples);
    receiveSettings.maxDecodedPcmBytes = std::min (receiveSettings.maxDecodedPcmBytes,
                                                    kMaximumInboundDecodedPcmBytes);
    receivePipeline = std::make_unique<receive::IntervalReceivePipeline> (std::move (receiveSettings));
    clocks.clear();
    clocks.push_back (settings.initialClock);
    pendingTiming.clear();
    peerTakeTargets.clear();
    lastPeerTakeTarget.clear();
    activeClock = settings.initialClock;

    playout::AvIntervalPlayoutSchedulerSettings schedulerSettings;
    schedulerSettings.initialClock = settings.initialClock;
    schedulerSettings.delayIntervals = settings.playoutDelayIntervals;
    schedulerSettings.requirements = settings.playoutRequirements;
    schedulerSettings.optionalVideoGraceMicros = settings.optionalVideoGraceMicros;
    schedulerSettings.dropQueuedDataCrossingTimingChange = settings.perPeerIntervalClocks;
    if (const auto schedulerError = playoutScheduler.configure (schedulerSettings);
        schedulerError != playout::AvPlayoutSchedulerError::none)
    {
        if (reason != nullptr)
            *reason = playout::describeAvPlayoutSchedulerError (schedulerError);
        reportError (IntervalMediaWorkerError::playoutSchedulerConfigurationFailed,
                     playout::describeAvPlayoutSchedulerError (schedulerError));
        return false;
    }

    const auto firstInterval = now <= activeClock.roomEpochMicros
        ? activeClock.firstIntervalId
        : activeClock.intervalIdAtMicros (now);
    if (! configureEncodersForClock (activeClock, firstInterval, reason))
        return false;

    capturePlanar[0].assign (settings.captureDrainSamples, 0.0f);
    capturePlanar[1].assign (settings.captureDrainSamples, 0.0f);
    captureInterleaved.assign (settings.captureDrainSamples * settings.captureChannels, 0.0f);
    pendingAudioOutbound.clear();
    pendingVideoOutbound.clear();
    captureAnchorValid = false;
    lastCaptureEndRoomMicros = 0;
    activeTimingRevision.store (activeClock.revision, std::memory_order_release);
    return true;
}

bool IntervalMediaWorker::configureEncodersForClock (const RoomIntervalClock& clock,
                                                      const std::uint64_t firstIntervalId,
                                                      std::string* reason)
{
    if (! clock.isValid() || firstIntervalId < clock.firstIntervalId)
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::invalidSettings);
        return false;
    }

    const auto bufferedSamples = static_cast<double> (settings.maxBufferedAudioSeconds)
                               * static_cast<double> (kIntervalAudioSampleRate);
    if (! std::isfinite (bufferedSamples)
        || bufferedSamples > static_cast<double> (std::numeric_limits<std::size_t>::max()))
    {
        if (reason != nullptr)
            *reason = describeIntervalMediaWorkerError (IntervalMediaWorkerError::invalidSettings);
        return false;
    }

    AudioIntervalEncodePipelineSettings audioSettings;
    audioSettings.assembler.clock = clock;
    audioSettings.assembler.channels = settings.captureChannels;
    audioSettings.assembler.maxBufferedSamplesPerChannel = static_cast<std::size_t> (
        std::ceil (bufferedSamples));
    audioSettings.assembler.maxIntervalsPerCall = settings.maxCompletedIntervalsPerCall;
    audioSettings.codec.channels = settings.captureChannels;
    audioSettings.codec.bitrateBps = settings.opusBitrateBps;
    audioSettings.maxEncodedIntervalsPerCall = settings.maxCompletedIntervalsPerCall;
    if (const auto audioResult = audioEncoder.configure (audioSettings, firstIntervalId);
        ! audioResult)
    {
        if (reason != nullptr)
            *reason = audioResult.detail.empty()
                ? describeAudioIntervalEncodePipelineError (audioResult.error)
                : audioResult.detail;
        reportError (IntervalMediaWorkerError::audioPipelineConfigurationFailed,
                     reason != nullptr ? *reason
                                       : describeAudioIntervalEncodePipelineError (audioResult.error));
        return false;
    }

    if (! settings.enableVideoCapture)
    {
        videoEncoder.reset();
        return true;
    }

    video::VideoIntervalEncodePipelineSettings videoSettings;
    videoSettings.clock = clock;
    videoSettings.maxQueuedAccessUnits = settings.maxQueuedVideoAccessUnits;
    videoSettings.maxQueuedBytes = settings.maxQueuedVideoBytes;
    videoSettings.maxIntervalsPerCall = settings.maxCompletedIntervalsPerCall;
    if (const auto videoResult = videoEncoder.configure (videoSettings, firstIntervalId);
        ! videoResult)
    {
        if (reason != nullptr)
            *reason = describeVideoIntervalEncodeError (videoResult.error);
        reportError (IntervalMediaWorkerError::videoPipelineConfigurationFailed,
                     reason != nullptr ? *reason
                                       : describeVideoIntervalEncodeError (videoResult.error));
        return false;
    }

    return true;
}

bool IntervalMediaWorker::processTimingCommands (const std::int64_t nowRoomMicros)
{
    std::deque<PendingTimingCommand> commands;
    {
        std::scoped_lock lock { queueMutex };
        commands.swap (timingQueue);
    }

    for (auto& command : commands)
    {
        const auto result = playoutScheduler.scheduleTimingChange (command.change, nowRoomMicros);
        if (! result)
        {
            reportError (IntervalMediaWorkerError::timingChangeRejected,
                         playout::describeAvPlayoutSchedulerError (result.error));
            continue;
        }

        const auto duplicate = std::any_of (pendingTiming.begin(), pendingTiming.end(),
                                            [&command] (const ScheduledRoomTimingChange& pending)
                                            {
                                                return pending.effectiveFromInterval
                                                           == command.change.effectiveFromInterval
                                                    && pending.clock.revision
                                                           == command.change.clock.revision;
                                            });
        if (! duplicate)
        {
            clocks.push_back (command.change.clock);
            pendingTiming.push_back (std::move (command.change));
        }
    }

    std::sort (clocks.begin(), clocks.end(), [] (const RoomIntervalClock& left,
                                                  const RoomIntervalClock& right)
    {
        return left.firstIntervalId < right.firstIntervalId;
    });
    std::sort (pendingTiming.begin(), pendingTiming.end(), [] (const ScheduledRoomTimingChange& left,
                                                                const ScheduledRoomTimingChange& right)
    {
        return left.effectiveFromInterval < right.effectiveFromInterval;
    });
    return true;
}

bool IntervalMediaWorker::transitionThroughPendingTiming (const std::int64_t roomPtsMicros)
{
    while (! pendingTiming.empty()
           && roomPtsMicros >= pendingTiming.front().clock.roomEpochMicros)
    {
        const auto change = pendingTiming.front();
        const auto boundary = change.clock.roomEpochMicros;

        // Finish the old revision exactly through its final boundary before
        // resetting independently decodable Opus/H.264 state for the new one.
        if (audioEncoder.isConfigured())
        {
            const auto result = audioEncoder.advanceTo (boundary, pendingAudioOutbound);
            if (! result)
            {
                reportError (IntervalMediaWorkerError::audioEncodeFailed,
                             result.detail.empty()
                                 ? describeAudioIntervalEncodePipelineError (result.error)
                                 : result.detail);
                return false;
            }
        }

        if (settings.enableVideoCapture && videoEncoder.isConfigured())
        {
            const auto result = videoEncoder.advanceTo (boundary, pendingVideoOutbound);
            if (! result)
            {
                reportError (IntervalMediaWorkerError::videoEncodeFailed,
                             describeVideoIntervalEncodeError (result.error));
                return false;
            }
        }

        std::string reason;
        if (! configureEncodersForClock (change.clock, change.effectiveFromInterval, &reason))
            return false;

        activeClock = change.clock;
        activeTimingRevision.store (activeClock.revision, std::memory_order_release);
        pendingTiming.erase (pendingTiming.begin());
    }

    return true;
}

void IntervalMediaWorker::workerLoop()
{
    while (running.load (std::memory_order_acquire))
    {
        const auto nowRoom = settings.roomNowMicros();
        const auto nowMonotonic = settings.monotonicNowMicros();
        if (nowRoom <= 0 || nowMonotonic <= 0)
        {
            reportError (IntervalMediaWorkerError::invalidSettings,
                         "A worker clock callback returned an invalid timestamp.");
            break;
        }

        (void) processTimingCommands (nowRoom);
        drainCapturedAudio (nowRoom);

        // If capture was quiet over a room boundary, close the old revision
        // before accepting new-timestamp video. Never let a camera frame move
        // the encoder revision ahead of older ASIO capture still in its FIFO.
        const auto audioStatus = settings.audioEngine != nullptr
            ? settings.audioEngine->getStatus() : AudioDeviceStatus {};
        if (audioStatus.queuedCaptureSamples == 0)
            (void) transitionThroughPendingTiming (nowRoom);

        processQueuedVideo (nowRoom);

        processInboundWires (nowRoom, nowMonotonic);
        if (receivePipeline != nullptr)
        {
            (void) receivePipeline->evictExpired (nowMonotonic);
            activeReassemblies.store (receivePipeline->activeStreams(), std::memory_order_release);
        }
        pollPlayout (nowRoom);
        flushOutbound();

        std::unique_lock lock { queueMutex };
        queueWake.wait_for (lock, kWorkerWakePeriod, [this]
        {
            return ! running.load (std::memory_order_acquire)
                || ! inboundQueue.empty() || ! videoQueue.empty() || ! timingQueue.empty();
        });
    }
}

void IntervalMediaWorker::drainCapturedAudio (const std::int64_t nowRoomMicros)
{
    if (settings.audioEngine == nullptr)
        return;

    const auto audioStatus = settings.audioEngine->getStatus();
    const bool at48k = audioStatus.running
                    && std::abs (audioStatus.sampleRate - static_cast<double> (kIntervalAudioSampleRate)) < 0.5;
    captureFormatAccepted.store (at48k, std::memory_order_release);

    std::array<float*, 2> planarPointers {
        capturePlanar[0].data(),
        capturePlanar[1].data(),
    };

    for (std::size_t drainIndex = 0; drainIndex < settings.maxCaptureDrainsPerIteration;
         ++drainIndex)
    {
        const auto drained = settings.audioEngine->drainCapturedAudio (planarPointers.data(),
                                                                         settings.captureChannels,
                                                                         static_cast<int> (settings.captureDrainSamples));
        if (drained.samplesRead <= 0)
            break;

        if (! at48k)
        {
            reportError (IntervalMediaWorkerError::audioDeviceNotAt48k,
                         "Captured PCM was discarded because the selected device is not running at 48 kHz.");
            continue;
        }

        const auto frames = static_cast<std::size_t> (drained.samplesRead);
        if (drained.discontinuityBefore)
        {
            captureDiscontinuities.fetch_add (1, std::memory_order_relaxed);
            captureAnchorValid = false;
        }

        // AudioEngine provides an exact sample sequence but deliberately does
        // not take wall-clock timestamps on the ASIO callback.  Anchor the
        // sequence at this worker drain using the post-drain FIFO depth, then
        // retain the sample clock between drains.  This keeps device clock
        // jitter off the room timeline while clearly surfacing discontinuities.
        if (! captureAnchorValid)
        {
            const auto remaining = settings.audioEngine->getStatus().queuedCaptureSamples;
            const auto estimatedAgeSamples = static_cast<std::uint64_t> (frames)
                                            + static_cast<std::uint64_t> (std::max (0, remaining));
            const auto ageMicros = samplesToMicros (estimatedAgeSamples);
            captureAnchorRoomMicros = nowRoomMicros > ageMicros ? nowRoomMicros - ageMicros
                                                                 : activeClock.roomEpochMicros;
            captureAnchorSequence = drained.firstSampleSequence;
            captureAnchorValid = true;
        }

        const auto sampleDelta = drained.firstSampleSequence >= captureAnchorSequence
            ? drained.firstSampleSequence - captureAnchorSequence
            : 0;
        std::int64_t captureStart = captureAnchorRoomMicros;
        if (! checkedAdd (captureStart, samplesToMicros (sampleDelta), captureStart))
        {
            reportError (IntervalMediaWorkerError::audioEncodeFailed,
                         "The capture sample sequence cannot be represented on the room timeline.");
            captureAnchorValid = false;
            continue;
        }

        // Discard pre-epoch capture while still draining the real-time FIFO.
        if (captureStart < activeClock.roomEpochMicros)
            continue;

        const auto values = frames * settings.captureChannels;
        if (values > captureInterleaved.size())
            continue;

        for (std::size_t frame = 0; frame < frames; ++frame)
            for (std::size_t channel = 0; channel < settings.captureChannels; ++channel)
                captureInterleaved[frame * settings.captureChannels + channel]
                    = capturePlanar[channel][frame];

        if (drained.discontinuityBefore && lastCaptureEndRoomMicros > 0
            && captureStart > lastCaptureEndRoomMicros && audioEncoder.isConfigured())
        {
            // A dropout may skip across a queued BPM/BPI boundary. Finish the
            // old revision at that boundary first; filling the gap on the old
            // clock would run its encoder past the point where the new
            // revision must begin.
            if (! transitionThroughPendingTiming (captureStart))
                return;

            const auto gapResult = audioEncoder.advanceTo (captureStart, pendingAudioOutbound);
            if (! gapResult)
            {
                reportError (IntervalMediaWorkerError::audioEncodeFailed,
                             gapResult.detail.empty()
                                 ? describeAudioIntervalEncodePipelineError (gapResult.error)
                                 : gapResult.detail);
            }
        }

        appendCapturedFrames (captureStart, 0, frames);
    }
}

void IntervalMediaWorker::appendCapturedFrames (std::int64_t captureStartRoomMicros,
                                                std::size_t firstFrame,
                                                std::size_t frameCount)
{
    while (frameCount != 0)
    {
        if (! transitionThroughPendingTiming (captureStartRoomMicros))
            return;

        std::size_t framesForClock = frameCount;
        if (! pendingTiming.empty())
        {
            const auto boundary = pendingTiming.front().clock.roomEpochMicros;
            std::int64_t fullEnd = 0;
            if (! checkedAdd (captureStartRoomMicros, samplesToMicros (frameCount), fullEnd))
            {
                reportError (IntervalMediaWorkerError::audioEncodeFailed,
                             "The captured PCM block exceeds the representable room timeline.");
                return;
            }
            if (captureStartRoomMicros < boundary && fullEnd > boundary)
            {
                const auto deltaMicros = boundary - captureStartRoomMicros;
                const auto numerator = static_cast<long double> (deltaMicros)
                                     * static_cast<long double> (kIntervalAudioSampleRate);
                const auto exactFrames = numerator / static_cast<long double> (kMicrosPerSecond);
                framesForClock = static_cast<std::size_t> (std::clamp<long double> (
                    std::ceil (exactFrames), 1.0L, static_cast<long double> (frameCount)));
            }
        }

        const auto valueOffset = firstFrame * settings.captureChannels;
        const auto valueCount = framesForClock * settings.captureChannels;
        TimestampedAudioPcm pcm;
        pcm.channels = settings.captureChannels;
        pcm.sampleRate = kIntervalAudioSampleRate;
        pcm.captureStartRoomPtsMicros = captureStartRoomMicros;
        pcm.interleavedSamples = std::span<const float> (captureInterleaved).subspan (valueOffset,
                                                                                        valueCount);

        const auto result = audioEncoder.append (pcm, pendingAudioOutbound);
        if (! result)
        {
            reportError (IntervalMediaWorkerError::audioEncodeFailed,
                         result.detail.empty()
                             ? describeAudioIntervalEncodePipelineError (result.error)
                             : result.detail);
            return;
        }

        const auto elapsed = samplesToMicros (framesForClock);
        if (! checkedAdd (captureStartRoomMicros, elapsed, lastCaptureEndRoomMicros))
        {
            reportError (IntervalMediaWorkerError::audioEncodeFailed,
                         "The captured PCM block exceeds the representable room timeline.");
            return;
        }
        captureStartRoomMicros = lastCaptureEndRoomMicros;
        firstFrame += framesForClock;
        frameCount -= framesForClock;
    }
}

void IntervalMediaWorker::processQueuedVideo (const std::int64_t nowRoomMicros)
{
    std::deque<H264CaptureAccessUnit> queued;
    {
        std::scoped_lock lock { queueMutex };
        queued.swap (videoQueue);
        queuedVideoBytes = 0;
    }

    std::deque<H264CaptureAccessUnit> deferred;
    for (auto& accessUnit : queued)
    {
        if (! pendingTiming.empty()
            && accessUnit.captureRoomPtsMicros >= pendingTiming.front().clock.roomEpochMicros)
        {
            // The audio FIFO still contains samples from the old revision.
            // Preserve the camera AU until audio's timestamped drain crosses
            // the same boundary; never mislabel it with old BPM/BPI metadata.
            deferred.push_back (std::move (accessUnit));
            continue;
        }
        appendVideoAccessUnit (std::move (accessUnit));
    }

    if (! deferred.empty())
    {
        std::size_t deferredBytes = 0;
        for (const auto& accessUnit : deferred)
        {
            const auto bytes = accessUnit.bytes.size() + accessUnit.codecConfig.size();
            if (bytes < accessUnit.bytes.size()
                || bytes > std::numeric_limits<std::size_t>::max() - deferredBytes)
            {
                deferredBytes = std::numeric_limits<std::size_t>::max();
                break;
            }
            deferredBytes += bytes;
        }

        bool restored = false;
        {
            std::scoped_lock lock { queueMutex };
            if (videoQueue.size() <= settings.maxQueuedVideoAccessUnits
                && deferred.size() <= settings.maxQueuedVideoAccessUnits - videoQueue.size()
                && queuedVideoBytes <= settings.maxQueuedVideoBytes
                && deferredBytes <= settings.maxQueuedVideoBytes - queuedVideoBytes)
            {
                while (! deferred.empty())
                {
                    // Reverse push_front restores the original FIFO order in
                    // front of camera AUs submitted while this worker tick ran.
                    videoQueue.push_front (std::move (deferred.back()));
                    deferred.pop_back();
                }
                queuedVideoBytes += deferredBytes;
                restored = true;
            }
        }
        if (! restored)
            reportError (IntervalMediaWorkerError::videoQueueFull,
                         "Dropped camera frames while waiting for the matching audio timing revision.");
    }

    if (settings.enableVideoCapture && videoEncoder.isConfigured()
        && nowRoomMicros >= activeClock.roomEpochMicros)
    {
        const auto result = videoEncoder.advanceTo (nowRoomMicros, pendingVideoOutbound);
        if (! result)
        {
            // A boundary keyframe retimed up to keyframeLeadMicros early can
            // finalize the previous interval ahead of the room clock's current
            // time. The next worker tick resumes normally, so this race is
            // not an encode failure and must not latch lastError.
            if (result.error != video::VideoIntervalEncodeError::advanceBeforeTimeline)
                reportError (IntervalMediaWorkerError::videoEncodeFailed,
                             describeVideoIntervalEncodeError (result.error));
        }
    }
}

void IntervalMediaWorker::appendVideoAccessUnit (H264CaptureAccessUnit&& accessUnit)
{
    if (! settings.enableVideoCapture || ! videoEncoder.isConfigured())
        return;

    if (accessUnit.captureRoomPtsMicros < activeClock.roomEpochMicros)
        return;

    const video::TimestampedH264AccessUnit input {
        accessUnit.captureRoomPtsMicros,
        accessUnit.durationMicros,
        accessUnit.randomAccess,
        accessUnit.bytes,
        accessUnit.codecConfig,
        accessUnit.width,
        accessUnit.height,
        accessUnit.frameRate,
        accessUnit.codec,
    };
    const auto result = videoEncoder.append (input, pendingVideoOutbound);
    if (! result)
        reportError (IntervalMediaWorkerError::videoEncodeFailed,
                     describeVideoIntervalEncodeError (result.error));
}

void IntervalMediaWorker::processInboundWires (const std::int64_t nowRoomMicros,
                                               const std::int64_t nowMonotonicMicros)
{
    std::deque<InboundWire> queued;
    {
        std::scoped_lock lock { queueMutex };
        queued.swap (inboundQueue);
        queuedInboundBytes = 0;
    }

    for (auto& inbound : queued)
    {
        if (! running.load (std::memory_order_acquire))
            return;
        processInboundWire (std::move (inbound), nowRoomMicros, nowMonotonicMicros);
    }
}

void IntervalMediaWorker::processInboundWire (InboundWire&& inbound,
                                              const std::int64_t nowRoomMicros,
                                              const std::int64_t nowMonotonicMicros)
{
    ++inboundWirePackets;
    std::int64_t deadline = nowMonotonicMicros;
    transport::IntervalStreamManifest manifest;
    const auto hasManifest = transport::deserializeManifest (inbound.wire, manifest);
    if (hasManifest)
    {
        std::string timingReason;
        bool timingValid = false;
        if (settings.perPeerIntervalClocks)
        {
            // The sender's epoch and interval numbering are its own; only the
            // revision's shared BPM/BPI must agree with ours.
            const auto* revisionClock = clockForTimingRevision (manifest.av.timingRevision);
            timingValid = revisionClock != nullptr
                && transport::validateManifestAgainstPeerTiming (
                    manifest, revisionClock->bpm, revisionClock->beatsPerInterval,
                    kMaximumNativeIntervalDurationMicros,
                    kMaximumNativeVideoPresentationFrames, &timingReason);
        }
        else
        {
            const auto* clock = clockForRevision (manifest.av.intervalId, manifest.av.timingRevision);
            timingValid = clock != nullptr
                && transport::validateManifestAgainstRoomClock (
                    manifest, *clock, kMaximumNativeIntervalDurationMicros,
                    kMaximumNativeVideoPresentationFrames, &timingReason);
        }

        std::uint64_t playoutIntervalId = manifest.av.intervalId;
        if (timingValid && settings.perPeerIntervalClocks
            && ! localTargetForPeerTake (inbound.peerId, manifest.av.intervalId,
                                         manifest.av.timingRevision, nowRoomMicros,
                                         true, playoutIntervalId))
        {
            // The take was recorded at a tempo that no longer matches the
            // local interval it would land in (a BPM/BPI change is crossing).
            // Skip it quietly: the next take at the new tempo will play.
            ++rejectedInboundPackets;
            if (settings.callbacks.onDiagnostic)
                settings.callbacks.onDiagnostic ("Skipped a peer take that crosses a local BPM/BPI change.");
            return;
        }

        if (! timingValid)
        {
            ++rejectedInboundPackets;
            reportError (IntervalMediaWorkerError::receiveRejected,
                         timingReason.empty()
                             ? "The inbound interval manifest does not match the authoritative room BPM/BPI clock."
                             : std::move (timingReason));
            return;
        }

        {
            auto playoutManifest = manifest;
            playoutManifest.av.intervalId = playoutIntervalId;
            deadline = monotonicDeadlineForManifest (playoutManifest, nowRoomMicros, nowMonotonicMicros);
        }
        if (receivePipeline == nullptr)
            return;
        auto result = receivePipeline->submitWire (inbound.peerId, inbound.wire,
                                                   nowMonotonicMicros, deadline);
        if (! result.succeeded())
        {
            ++rejectedInboundPackets;
            reportError (IntervalMediaWorkerError::receiveRejected,
                         result.detail.empty() ? describeIntervalReceiveError (result.error) : result.detail);
            return;
        }

        if (result.status == receive::IntervalReceiveStatus::manifestAccepted
            || result.status == receive::IntervalReceiveStatus::manifestDuplicate)
        {
            const auto expectedStream = manifest.stream == transport::StreamKind::audio
                ? playout::AvPlayoutStream::audio
                : playout::AvPlayoutStream::video;
            const auto expectation = playoutScheduler.expectStream (inbound.peerId,
                                                                      playoutIntervalId,
                                                                      manifest.av.timingRevision,
                                                                      expectedStream,
                                                                      nowRoomMicros);
            if (! expectation)
            {
                if (expectation.issue.has_value() && settings.callbacks.onPlayoutIssue)
                    settings.callbacks.onPlayoutIssue (*expectation.issue);
                reportError (IntervalMediaWorkerError::playoutRejected,
                             playout::describeAvPlayoutSchedulerError (expectation.error));
            }
        }
        return;
    }

    if (receivePipeline == nullptr)
        return;
    auto result = receivePipeline->submitWire (inbound.peerId, inbound.wire,
                                               nowMonotonicMicros, deadline);
    if (! result.succeeded())
    {
        // Fragment rejections are normal for a malicious/stale packet but are
        // still counted and exposed through worker diagnostics. They must not
        // overwrite lastError/lastDetail: a lost or rejected manifest is the
        // actionable signal, and late fragments would otherwise mask it.
        ++rejectedInboundPackets;
        if (settings.callbacks.onDiagnostic)
            settings.callbacks.onDiagnostic (result.detail.empty()
                                                 ? describeIntervalReceiveError (result.error)
                                                 : result.detail);
        return;
    }

    if (result.audio.has_value())
        submitReceivedAudio (std::move (*result.audio), nowRoomMicros);
    else if (result.video.has_value())
        submitReceivedVideo (std::move (*result.video), nowRoomMicros);
}

void IntervalMediaWorker::submitReceivedAudio (receive::ReceivedAudioInterval&& audio,
                                               const std::int64_t nowRoomMicros)
{
    if (audio.channels == 0
        || audio.interleavedPcm.size()
               != static_cast<std::size_t> (audio.validSamplesPerChannel) * audio.channels)
    {
        ++rejectedInboundPackets;
        reportError (IntervalMediaWorkerError::receiveRejected,
                     "Decoded audio does not match its manifest sample count.");
        return;
    }

    const auto byteCount = audio.interleavedPcm.size() * sizeof (float);
    if (audio.interleavedPcm.size() > std::numeric_limits<std::size_t>::max() / sizeof (float))
    {
        ++rejectedInboundPackets;
        return;
    }

    playout::OpaqueAvIntervalSegment segment;
    segment.peerId = audio.peerId;
    segment.metadata = audio.metadata;
    if (settings.perPeerIntervalClocks && ! restampPeerTake (segment.peerId, segment.metadata, nowRoomMicros))
    {
        ++rejectedInboundPackets;
        return;
    }
    segment.stream = playout::AvPlayoutStream::audio;
    segment.payload.resize (byteCount);
    if (byteCount != 0)
        std::memcpy (segment.payload.data(), audio.interleavedPcm.data(), byteCount);

    const auto submit = playoutScheduler.submit (std::move (segment), nowRoomMicros);
    if (! submit)
    {
        if (submit.issue.has_value() && settings.callbacks.onPlayoutIssue)
            settings.callbacks.onPlayoutIssue (*submit.issue);
        reportError (IntervalMediaWorkerError::playoutRejected,
                     playout::describeAvPlayoutSchedulerError (submit.error));
        return;
    }

    ++receivedAudioIntervals;
}

void IntervalMediaWorker::submitReceivedVideo (receive::ReceivedVideoInterval&& video,
                                               const std::int64_t nowRoomMicros)
{
    if (video.encodedPayload.empty())
    {
        ++rejectedInboundPackets;
        reportError (IntervalMediaWorkerError::receiveRejected,
                     "Decoded video has no retained H.264 payload.");
        return;
    }

    playout::OpaqueAvIntervalSegment segment;
    segment.peerId = video.peerId;
    segment.metadata = video.metadata;
    if (settings.perPeerIntervalClocks && ! restampPeerTake (segment.peerId, segment.metadata, nowRoomMicros))
    {
        ++rejectedInboundPackets;
        return;
    }
    segment.stream = playout::AvPlayoutStream::video;
    segment.codec = video.codec;
    segment.payload = std::move (video.encodedPayload);

    const auto submit = playoutScheduler.submit (std::move (segment), nowRoomMicros);
    if (! submit)
    {
        if (submit.issue.has_value() && settings.callbacks.onPlayoutIssue)
            settings.callbacks.onPlayoutIssue (*submit.issue);
        reportError (IntervalMediaWorkerError::playoutRejected,
                     playout::describeAvPlayoutSchedulerError (submit.error));
        return;
    }

    ++receivedVideoIntervals;
}

void IntervalMediaWorker::pollPlayout (const std::int64_t nowRoomMicros)
{
    std::vector<playout::SynchronizedAvInterval> released;
    std::vector<playout::AvPlayoutIssue> issues;
    (void) playoutScheduler.prepare (nowRoomMicros,
                                     settings.playoutPreparationLookaheadMicros,
                                     released,
                                     issues);
    pendingPlayoutUnits.store (playoutScheduler.pendingUnits(), std::memory_order_release);

    for (const auto& issue : issues)
    {
        ++playoutIssues;
        if (settings.callbacks.onPlayoutIssue)
            settings.callbacks.onPlayoutIssue (issue);
    }

    // prepare() sorts by boundary, peer, interval, and revision. Group every
    // source that is due at a common boundary into one FIFO mix plan. A
    // sequential AudioEngine ring must receive that group as one PCM block;
    // queuing peer A and peer B separately would play them back-to-back.
    for (std::size_t groupStart = 0; groupStart < released.size();)
    {
        const auto boundary = released[groupStart].playoutBoundaryRoomMicros;
        auto groupEnd = groupStart + 1;
        while (groupEnd < released.size()
               && released[groupEnd].playoutBoundaryRoomMicros == boundary)
            ++groupEnd;

        RemoteAudioPlayout audioPlan;
        audioPlan.playoutBoundaryRoomMicros = boundary;
        audioPlan.intervalId = released[groupStart].intervalId;
        audioPlan.timingRevision = released[groupStart].timingRevision;
        std::vector<RemoteVideoPlayout> videoPlans;

        for (auto intervalIndex = groupStart; intervalIndex < groupEnd; ++intervalIndex)
        {
            auto& interval = released[intervalIndex];
            if (interval.audio.has_value())
            {
                auto& segment = *interval.audio;
                const auto channelCount = segment.metadata.audioSampleCount == 0
                    ? std::size_t { 0 }
                    : (segment.payload.size()
                           / (static_cast<std::size_t> (segment.metadata.audioSampleCount) * sizeof (float)));
                if ((channelCount != 1 && channelCount != 2)
                    || segment.payload.size()
                           != static_cast<std::size_t> (segment.metadata.audioSampleCount)
                                * channelCount * sizeof (float))
                {
                    reportError (IntervalMediaWorkerError::playoutRejected,
                                 "Scheduled decoded audio had an invalid PCM layout.");
                }
                else
                {
                    RemoteAudioSource source;
                    source.peerId = std::move (segment.peerId);
                    source.metadata = segment.metadata;
                    source.channels = static_cast<std::uint8_t> (channelCount);
                    source.interleavedPcm.resize (segment.payload.size() / sizeof (float));
                    if (! segment.payload.empty())
                        std::memcpy (source.interleavedPcm.data(), segment.payload.data(), segment.payload.size());
                    audioPlan.sources.push_back (std::move (source));
                    ++releasedAudioIntervals;
                }
            }

            if (interval.video.has_value())
            {
                auto& segment = *interval.video;
                RemoteVideoPlayout video;
                video.peerId = std::move (segment.peerId);
                video.metadata = segment.metadata;
                video.playoutBoundaryRoomMicros = interval.playoutBoundaryRoomMicros;
                video.codec = segment.codec;
                video.encodedIntervalPayload = std::move (segment.payload);
                videoPlans.push_back (std::move (video));
            }
        }

        // The ASIO FIFO handoff is the deadline-critical operation. A full
        // H.264 decode/JPEG conversion can take a meaningful part of the
        // preparation horizon, so queue audio before invoking any visual
        // presentation callback for this same musical boundary.
        if (! audioPlan.sources.empty() && settings.callbacks.onRemoteAudio)
            settings.callbacks.onRemoteAudio (std::move (audioPlan));

        for (auto& video : videoPlans)
        {
            // H.264/JPEG preparation remains in the same lookahead horizon,
            // with the exact target boundary retained for the WebView gate.
            ++releasedVideoIntervals;
            if (settings.callbacks.onRemoteVideo)
                settings.callbacks.onRemoteVideo (std::move (video));
        }

        groupStart = groupEnd;
    }

}

bool IntervalMediaWorker::queueOutboundInterval (
    const bool audio,
    const std::uint64_t intervalId,
    std::vector<std::vector<std::uint8_t>> wirePackets)
{
    if (wirePackets.empty())
        return false;

    std::size_t intervalBytes = 0;
    for (const auto& wire : wirePackets)
    {
        if (wire.empty() || wire.size() > kMaximumTransportWireBytes
            || wire.size() > settings.maxQueuedOutboundBytes - intervalBytes)
        {
            reportError (IntervalMediaWorkerError::outboundSendFailed,
                         "An outbound interval packet is invalid or exceeds the bounded P2P send queue.");
            return false;
        }
        intervalBytes += wire.size();
    }

    const auto discardVideo = [this]
    {
        if (outboundVideoQueue.empty())
            return false;

        const auto& discarded = outboundVideoQueue.front();
        queuedOutboundBytes -= std::min (queuedOutboundBytes, discarded.remainingBytes);
        outboundVideoQueue.pop_front();
        ++droppedOutboundVideoIntervals;
        return true;
    };

    // Video is always expendable before audio. A partially sent video stream
    // simply expires at the remote reassembly deadline; keeping it must never
    // block a later Opus interval.
    while (intervalBytes > settings.maxQueuedOutboundBytes - queuedOutboundBytes
           && discardVideo())
    {
    }

    if (intervalBytes > settings.maxQueuedOutboundBytes - queuedOutboundBytes)
    {
        if (! audio)
        {
            ++droppedOutboundVideoIntervals;
            reportDiagnostic ("Deferred video interval was dropped because the bounded direct P2P send queue is full.");
            publishOutboundQueueStatus();
            return false;
        }

        // There is no video left to discard. Replace the oldest local audio
        // take so the queue can recover after a prolonged disconnected or
        // saturated direct path instead of permanently wedging future audio.
        while (intervalBytes > settings.maxQueuedOutboundBytes - queuedOutboundBytes
               && ! outboundAudioQueue.empty())
        {
            const auto& discarded = outboundAudioQueue.front();
            queuedOutboundBytes -= std::min (queuedOutboundBytes, discarded.remainingBytes);
            outboundAudioQueue.pop_front();
            reportDiagnostic ("An older local audio interval was replaced after direct P2P send back-pressure.");
        }
    }

    if (intervalBytes > settings.maxQueuedOutboundBytes - queuedOutboundBytes)
    {
        reportError (IntervalMediaWorkerError::outboundSendFailed,
                     "The bounded direct P2P send queue cannot retain this local audio interval.");
        publishOutboundQueueStatus();
        return false;
    }

    PendingOutboundInterval queued;
    queued.intervalId = intervalId;
    queued.remainingBytes = intervalBytes;
    queued.wirePackets = std::move (wirePackets);
    if (audio)
        outboundAudioQueue.push_back (std::move (queued));
    else
        outboundVideoQueue.push_back (std::move (queued));

    queuedOutboundBytes += intervalBytes;
    publishOutboundQueueStatus();
    return true;
}

bool IntervalMediaWorker::sendNextOutboundIntervalPacket (const bool audio)
{
    auto& queue = audio ? outboundAudioQueue : outboundVideoQueue;
    if (queue.empty())
        return false;

    auto& interval = queue.front();
    if (interval.nextPacket >= interval.wirePackets.size())
    {
        queue.pop_front();
        publishOutboundQueueStatus();
        return true;
    }

    const auto& wire = interval.wirePackets[interval.nextPacket];
    std::string reason;
    if (! settings.callbacks.sendIntervalWire
        || ! settings.callbacks.sendIntervalWire (wire, &reason))
    {
        ++outboundBackpressureCount;
        reportDiagnostic (reason.empty()
                              ? "Direct P2P DataChannel is back-pressured; retaining interval packets for retry."
                              : "Direct P2P DataChannel is waiting: " + reason);
        return false;
    }

    ++outboundWirePackets;
    queuedOutboundBytes -= std::min (queuedOutboundBytes, wire.size());
    interval.remainingBytes -= std::min (interval.remainingBytes, wire.size());
    ++interval.nextPacket;
    if (interval.nextPacket == interval.wirePackets.size())
    {
        if (audio)
            ++outboundAudioIntervals;
        else
            ++outboundVideoIntervals;
        queue.pop_front();
    }

    publishOutboundQueueStatus();
    return true;
}

void IntervalMediaWorker::publishOutboundQueueStatus() noexcept
{
    std::size_t packetCount = 0;
    const auto countPackets = [&packetCount] (const auto& queue)
    {
        for (const auto& interval : queue)
            packetCount += interval.wirePackets.size() - std::min (interval.nextPacket,
                                                                     interval.wirePackets.size());
    };
    countPackets (outboundAudioQueue);
    countPackets (outboundVideoQueue);
    queuedOutboundPackets.store (packetCount, std::memory_order_release);
    queuedOutboundBytesForStatus.store (queuedOutboundBytes, std::memory_order_release);
}

void IntervalMediaWorker::flushOutbound()
{
    // Materialise complete streams as manifest + fragments once, then retain
    // them in a bounded queue. Retrying individual packets is essential for
    // a reliable SCTP DataChannel: a video interval must not make a later
    // audio take disappear merely because the channel has applied flow
    // control for a few worker ticks.
    for (auto& interval : pendingAudioOutbound)
    {
        std::vector<std::vector<std::uint8_t>> wirePackets;
        wirePackets.reserve (interval.fragments.size() + 1);
        wirePackets.push_back (std::move (interval.manifestWire));
        for (auto& fragment : interval.fragments)
            wirePackets.push_back (std::move (fragment.wireBytes));
        (void) queueOutboundInterval (true, interval.metadata.intervalId, std::move (wirePackets));
    }
    pendingAudioOutbound.clear();

    for (auto& interval : pendingVideoOutbound)
    {
        std::vector<std::uint8_t> manifestWire;
        std::string reason;
        if (! transport::serializeManifest (interval.manifest, manifestWire, &reason))
        {
            reportError (IntervalMediaWorkerError::outboundManifestFailed,
                         reason.empty() ? "Could not serialize a video interval manifest." : reason);
            continue;
        }

        std::vector<std::vector<std::uint8_t>> wirePackets;
        wirePackets.reserve (interval.fragments.size() + 1);
        wirePackets.push_back (std::move (manifestWire));
        for (auto& fragment : interval.fragments)
            wirePackets.push_back (std::move (fragment.wireBytes));
        (void) queueOutboundInterval (false, interval.metadata.intervalId, std::move (wirePackets));
    }
    pendingVideoOutbound.clear();

    for (std::size_t packet = 0; packet < settings.maxOutboundPacketsPerIteration; ++packet)
    {
        // The next audio take preempts a partially sent video interval.
        if (! outboundAudioQueue.empty())
        {
            if (! sendNextOutboundIntervalPacket (true))
                break;
            continue;
        }
        if (! outboundVideoQueue.empty())
        {
            if (! sendNextOutboundIntervalPacket (false))
                break;
            continue;
        }
        break;
    }
}

void IntervalMediaWorker::reportError (const IntervalMediaWorkerError error, std::string detail)
{
    lastError.store (error, std::memory_order_release);
    reportDiagnostic (std::move (detail));
}

void IntervalMediaWorker::reportDiagnostic (std::string detail)
{
    {
        std::scoped_lock lock { detailMutex };
        lastDetail = detail;
    }

    if (settings.callbacks.onDiagnostic)
        settings.callbacks.onDiagnostic (detail);
}

const RoomIntervalClock* IntervalMediaWorker::clockForInterval (const std::uint64_t intervalId) const noexcept
{
    if (clocks.empty())
        return nullptr;

    const RoomIntervalClock* result = &clocks.front();
    for (const auto& clock : clocks)
    {
        if (clock.firstIntervalId > intervalId)
            break;
        result = &clock;
    }
    return result;
}

const RoomIntervalClock* IntervalMediaWorker::clockForRevision (const std::uint64_t intervalId,
                                                                 const std::uint64_t revision) const noexcept
{
    const auto* clock = clockForInterval (intervalId);
    return clock != nullptr && clock->revision == revision ? clock : nullptr;
}

bool IntervalMediaWorker::playoutBoundaryFor (const std::uint64_t intervalId,
                                              const std::uint64_t revision,
                                              std::int64_t& boundaryRoomMicros) const noexcept
{
    if (clockForRevision (intervalId, revision) == nullptr
        || intervalId > std::numeric_limits<std::uint64_t>::max() - settings.playoutDelayIntervals)
        return false;

    const auto* playoutClock = clockForInterval (intervalId + settings.playoutDelayIntervals);
    if (playoutClock == nullptr)
        return false;

    boundaryRoomMicros = playoutClock->intervalStartMicros (intervalId + settings.playoutDelayIntervals);
    return boundaryRoomMicros >= playoutClock->roomEpochMicros;
}

std::int64_t IntervalMediaWorker::monotonicDeadlineForManifest (
    const transport::IntervalStreamManifest& manifest,
    const std::int64_t nowRoomMicros,
    const std::int64_t nowMonotonicMicros) const noexcept
{
    std::int64_t boundary = 0;
    if (! playoutBoundaryFor (manifest.av.intervalId, manifest.av.timingRevision, boundary)
        || boundary <= nowRoomMicros)
        return nowMonotonicMicros;

    const auto delta = boundary - nowRoomMicros;
    return nowMonotonicMicros > std::numeric_limits<std::int64_t>::max() - delta
        ? std::numeric_limits<std::int64_t>::max()
        : nowMonotonicMicros + delta;
}

const RoomIntervalClock* IntervalMediaWorker::clockForTimingRevision (
    const std::uint64_t revision) const noexcept
{
    for (const auto& clock : clocks)
        if (clock.revision == revision)
            return &clock;
    return nullptr;
}

std::uint64_t IntervalMediaWorker::localIntervalAtMicros (const std::int64_t roomMicros) const noexcept
{
    const RoomIntervalClock* owner = clocks.empty() ? &activeClock : &clocks.front();
    for (const auto& clock : clocks)
        if (clock.roomEpochMicros <= roomMicros)
            owner = &clock;
    return owner->intervalIdAtMicros (roomMicros);
}

bool IntervalMediaWorker::localTargetForPeerTake (const std::string& peerId,
                                                  const std::uint64_t senderIntervalId,
                                                  const std::uint64_t timingRevision,
                                                  const std::int64_t nowRoomMicros,
                                                  const bool assign,
                                                  std::uint64_t& localIntervalId)
{
    const PeerTakeKey key { peerId, senderIntervalId, timingRevision };
    if (const auto existing = peerTakeTargets.find (key); existing != peerTakeTargets.end())
    {
        localIntervalId = existing->second;
        return true;
    }

    if (! assign || clocks.empty())
        return false;

    // The take plays in the first local interval that starts after it can be
    // fully received and handed to the output FIFO. During the count-in the
    // first local interval itself is a candidate.
    const auto earliest = nowRoomMicros + settings.playoutPreparationLookaheadMicros
                        + settings.peerTakeArrivalMarginMicros;
    auto candidate = nowRoomMicros < clocks.front().roomEpochMicros
        ? clocks.front().firstIntervalId
        : localIntervalAtMicros (nowRoomMicros) + 1u;
    for (int guard = 0; guard < 64; ++guard, ++candidate)
    {
        const auto* clock = clockForInterval (candidate);
        if (clock != nullptr && clock->intervalStartMicros (candidate) >= earliest)
            break;
    }

    // Never stack two takes from one peer onto a single local interval.
    if (const auto last = lastPeerTakeTarget.find (peerId);
        last != lastPeerTakeTarget.end() && candidate <= last->second)
        candidate = last->second + 1u;

    const auto* targetClock = clockForInterval (candidate);
    if (targetClock == nullptr || targetClock->revision != timingRevision)
        return false;

    // Forget mappings whose local interval has already played.
    const auto current = localIntervalAtMicros (nowRoomMicros);
    for (auto iterator = peerTakeTargets.begin(); iterator != peerTakeTargets.end();)
        iterator = iterator->second + 4u < current ? peerTakeTargets.erase (iterator) : std::next (iterator);

    peerTakeTargets.emplace (key, candidate);
    lastPeerTakeTarget[peerId] = candidate;
    localIntervalId = candidate;
    return true;
}

bool IntervalMediaWorker::restampPeerTake (const std::string& peerId,
                                           AvIntervalMetadata& metadata,
                                           const std::int64_t nowRoomMicros)
{
    std::uint64_t localIntervalId = 0;
    if (! localTargetForPeerTake (peerId, metadata.intervalId, metadata.timingRevision,
                                  nowRoomMicros, false, localIntervalId))
        return false;

    const auto* clock = clockForInterval (localIntervalId);
    if (clock == nullptr || clock->revision != metadata.timingRevision)
        return false;

    const auto localStart = clock->intervalStartMicros (localIntervalId);
    const auto shift = localStart - metadata.intervalStartRoomMicros;
    metadata.intervalId = localIntervalId;
    metadata.roomEpochMicros = clock->roomEpochMicros;
    metadata.intervalStartRoomMicros = localStart;
    metadata.audioCaptureStartRoomPtsMicros += shift;
    metadata.videoCaptureStartRoomPtsMicros += shift;
    metadata.videoCaptureEndRoomPtsMicros += shift;
    return true;
}

std::int64_t IntervalMediaWorker::samplesToMicros (const std::uint64_t samples) noexcept
{
    const auto micros = static_cast<long double> (samples) * static_cast<long double> (kMicrosPerSecond)
                      / static_cast<long double> (kIntervalAudioSampleRate);
    if (! std::isfinite (static_cast<double> (micros))
        || micros > static_cast<long double> (std::numeric_limits<std::int64_t>::max()))
        return std::numeric_limits<std::int64_t>::max();

    return static_cast<std::int64_t> (std::llround (micros));
}

} // namespace ninjam::media
