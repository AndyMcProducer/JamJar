#include "AudioEngine.h"

#include <array>
#include <cctype>
#include <cmath>
#include <limits>

namespace ninjam
{

namespace
{

constexpr double targetSampleRate = 48'000.0;
constexpr int maximumPublishedChannels = 64;
constexpr double metronomeMinimumBpm = 20.0;
constexpr double metronomeMaximumBpm = 400.0;
constexpr double metronomeTwoPi = 6.28318530717958647692;

bool isTargetSampleRate (double rate) noexcept
{
    return std::abs (rate - targetSampleRate) < 0.5;
}

std::int64_t currentWallClockMicros() noexcept
{
    return static_cast<std::int64_t> (juce::Time::getCurrentTime().toMilliseconds()) * 1'000;
}

bool isValidMetronomePlan (const double bpm,
                           const std::uint32_t beatsPerInterval,
                           const std::int64_t roomEpochMicros) noexcept
{
    return std::isfinite (bpm)
        && bpm >= metronomeMinimumBpm
        && bpm <= metronomeMaximumBpm
        && beatsPerInterval > 0
        && beatsPerInterval <= 256
        && roomEpochMicros > 0;
}

bool supportsTargetSampleRate (juce::AudioIODevice& device)
{
    if (isTargetSampleRate (device.getCurrentSampleRate()))
        return true;

    for (const auto rate : device.getAvailableSampleRates())
        if (isTargetSampleRate (rate))
            return true;

    return false;
}

juce::String maskToHex (const juce::BigInteger& mask)
{
    return mask.toString (16).toLowerCase();
}

bool parseChannelMask (const juce::String& source, juce::BigInteger& destination)
{
    const auto text = source.trim();

    // Channel masks are passed as compact hexadecimal strings rather than
    // JavaScript numbers so a many-channel ASIO device never loses a bit to
    // IEEE-754 rounding. Keep the accepted surface deliberately small.
    if (text.isEmpty() || text.length() > 16)
        return false;

    for (const auto character : text)
        if (! std::isxdigit (static_cast<unsigned char> (character)))
            return false;

    juce::BigInteger parsed;
    parsed.parseString (text, 16);

    if (parsed.getHighestBit() < 0 || parsed.getHighestBit() >= maximumPublishedChannels)
        return false;

    destination = std::move (parsed);
    return true;
}

int nthEnabledChannel (const juce::BigInteger& channels, const int ordinal) noexcept
{
    auto index = channels.findNextSetBit (0);

    for (int remaining = ordinal; index >= 0 && remaining > 0; --remaining)
        index = channels.findNextSetBit (index + 1);

    return index;
}

juce::String channelLabel (const juce::StringArray& names, const int first, const int second)
{
    const auto displayName = [&names] (const int index)
    {
        const auto name = names[index].trim();
        return name.isNotEmpty() ? name : "Channel " + juce::String (index + 1);
    };

    if (second < 0)
        return "CH " + juce::String (first + 1) + " / " + displayName (first);

    return "STEREO PAIR / CH " + juce::String (first + 1) + " + CH " + juce::String (second + 1)
         + " / " + displayName (first) + " + " + displayName (second);
}

void appendChannelOption (juce::Array<juce::var>& destination,
                          const juce::BigInteger& mask,
                          const juce::String& label)
{
    auto* item = new juce::DynamicObject();
    item->setProperty ("id", maskToHex (mask));
    item->setProperty ("name", label);
    destination.add (juce::var { item });
}

void appendChannelOptions (juce::Array<juce::var>& destination,
                           const juce::StringArray& names,
                           const juce::BigInteger& activeChannels)
{
    const auto count = juce::jmin (names.size(), maximumPublishedChannels);

    if (count <= 0)
        return;

    // Always include the device's current active layout, even when it is an
    // unusual non-consecutive ASIO map. It is then possible to show exactly
    // what the driver opened rather than silently replacing it in the UI.
    if (activeChannels.getHighestBit() >= 0 && activeChannels.getHighestBit() < count)
    {
        const auto first = nthEnabledChannel (activeChannels, 0);
        const auto second = nthEnabledChannel (activeChannels, 1);
        const auto third = nthEnabledChannel (activeChannels, 2);
        const auto currentLabel = first >= 0 && second >= 0 && third < 0
            ? "CURRENT / " + channelLabel (names, first, second)
            : "CURRENT / " + maskToHex (activeChannels);
        appendChannelOption (destination, activeChannels, currentLabel);
    }

    for (int channel = 0; channel < count; ++channel)
    {
        juce::BigInteger single;
        single.setBit (channel);
        appendChannelOption (destination, single, channelLabel (names, channel, -1));

        if (channel + 1 < count)
        {
            juce::BigInteger pair;
            pair.setBit (channel);
            pair.setBit (channel + 1);
            appendChannelOption (destination, pair, channelLabel (names, channel, channel + 1));
        }
    }
}

} // namespace

AudioEngine::CaptureRing::CaptureRing()
    : sourceSequences (static_cast<std::size_t> (capacitySamples), 0),
      streamGenerations (static_cast<std::size_t> (capacitySamples), 0)
{
    samples.clear();
}

void AudioEngine::CaptureRing::copyRange (int destinationStart,
                                          const float* const* input,
                                          int inputChannels,
                                          int sourceStart,
                                          int numSamples) noexcept
{
    for (int channel = 0; channel < channelCount; ++channel)
    {
        auto* destination = samples.getWritePointer (channel, destinationStart);

        if (input != nullptr && channel < inputChannels && input[channel] != nullptr)
            juce::FloatVectorOperations::copy (destination, input[channel] + sourceStart, numSamples);
        else
            juce::FloatVectorOperations::clear (destination, numSamples);
    }
}

void AudioEngine::CaptureRing::stampRange (int destinationStart,
                                           std::uint64_t firstSourceSequence,
                                           std::uint32_t generation,
                                           int numSamples) noexcept
{
    for (int sample = 0; sample < numSamples; ++sample)
    {
        const auto index = static_cast<std::size_t> (destinationStart + sample);
        sourceSequences[index] = firstSourceSequence + static_cast<std::uint64_t> (sample);
        streamGenerations[index] = generation;
    }
}

void AudioEngine::CaptureRing::copyReadRange (float* const* destination,
                                              int destinationChannels,
                                              int destinationStart,
                                              int sourceStart,
                                              int numSamples) const noexcept
{
    const auto channelsToCopy = juce::jmin (destinationChannels, channelCount);

    for (int channel = 0; channel < channelsToCopy; ++channel)
        juce::FloatVectorOperations::copy (destination[channel] + destinationStart,
                                           samples.getReadPointer (channel, sourceStart),
                                           numSamples);
}

int AudioEngine::CaptureRing::contiguousReadableSamples (int start1,
                                                          int size1,
                                                          int start2,
                                                          int size2,
                                                          std::uint64_t& firstSequence,
                                                          std::uint32_t& generation) const noexcept
{
    auto countContiguous = [&] (int start, int count, int alreadyRead) noexcept
    {
        for (int sample = 0; sample < count; ++sample)
        {
            const auto index = static_cast<std::size_t> (start + sample);
            const auto sequence = sourceSequences[index];
            const auto sampleGeneration = streamGenerations[index];

            if (alreadyRead == 0 && sample == 0)
            {
                firstSequence = sequence;
                generation = sampleGeneration;
                continue;
            }

            const auto expectedSequence = firstSequence
                                        + static_cast<std::uint64_t> (alreadyRead + sample);

            if (sampleGeneration != generation || sequence != expectedSequence)
                return sample;
        }

        return count;
    };

    const auto firstCount = countContiguous (start1, size1, 0);

    if (firstCount < size1)
        return firstCount;

    const auto secondCount = countContiguous (start2, size2, firstCount);
    return firstCount + secondCount;
}

void AudioEngine::CaptureRing::push (const float* const* input,
                                     int inputChannels,
                                     int numSamples) noexcept
{
    if (numSamples <= 0)
        return;

    const auto firstSourceSequence = nextSourceSequence.fetch_add (
        static_cast<std::uint64_t> (numSamples), std::memory_order_relaxed);
    const auto generation = writeGeneration.load (std::memory_order_relaxed);

    int start1 = 0;
    int size1 = 0;
    int start2 = 0;
    int size2 = 0;
    fifo.prepareToWrite (numSamples, start1, size1, start2, size2);

    const auto written = size1 + size2;

    if (written < numSamples)
        droppedSamples.fetch_add (static_cast<std::uint64_t> (numSamples - written),
                                  std::memory_order_relaxed);

    if (written <= 0)
        return;

    copyRange (start1, input, inputChannels, 0, size1);
    copyRange (start2, input, inputChannels, size1, size2);
    stampRange (start1, firstSourceSequence, generation, size1);
    stampRange (start2, firstSourceSequence + static_cast<std::uint64_t> (size1), generation, size2);
    fifo.finishedWrite (written);
}

AudioEngine::CaptureRing::ReadResult AudioEngine::CaptureRing::pop (float* const* destination,
                                                                      int destinationChannels,
                                                                      int maxSamples) noexcept
{
    ReadResult result;
    result.totalDroppedSamples = droppedSamples.load (std::memory_order_relaxed);
    result.totalDiscontinuities = discontinuityCount.load (std::memory_order_relaxed);

    const auto channelsToCopy = juce::jmin (destinationChannels, channelCount);

    if (destination == nullptr || channelsToCopy <= 0 || maxSamples <= 0)
        return result;

    for (int channel = 0; channel < channelsToCopy; ++channel)
        if (destination[channel] == nullptr)
            return result;

    int start1 = 0;
    int size1 = 0;
    int start2 = 0;
    int size2 = 0;
    fifo.prepareToRead (maxSamples, start1, size1, start2, size2);

    if (size1 + size2 <= 0)
        return result;

    std::uint64_t firstSequence = 0;
    std::uint32_t generation = 0;
    const auto contiguous = contiguousReadableSamples (start1, size1, start2, size2,
                                                        firstSequence, generation);

    if (contiguous <= 0)
        return result;

    const auto firstRange = juce::jmin (contiguous, size1);
    copyReadRange (destination, destinationChannels, 0, start1, firstRange);

    if (const auto secondRange = contiguous - firstRange; secondRange > 0)
        copyReadRange (destination, destinationChannels, firstRange, start2, secondRange);

    fifo.finishedRead (contiguous);

    result.samplesRead = contiguous;
    result.firstSampleSequence = firstSequence;
    result.nextSampleSequence = firstSequence + static_cast<std::uint64_t> (contiguous);
    result.streamGeneration = generation;
    result.discontinuityBefore = ! hasExpectedReadSequence
                              || generation != expectedReadGeneration
                              || firstSequence != expectedReadSequence;

    expectedReadSequence = result.nextSampleSequence;
    expectedReadGeneration = generation;
    hasExpectedReadSequence = true;
    return result;
}

void AudioEngine::CaptureRing::markDiscontinuity() noexcept
{
    writeGeneration.fetch_add (1, std::memory_order_relaxed);
    discontinuityCount.fetch_add (1, std::memory_order_relaxed);
}

int AudioEngine::CaptureRing::getReadySamples() const noexcept
{
    return fifo.getNumReady();
}

std::uint64_t AudioEngine::CaptureRing::getDroppedSamples() const noexcept
{
    return droppedSamples.load (std::memory_order_relaxed);
}

std::uint64_t AudioEngine::CaptureRing::getDiscontinuityCount() const noexcept
{
    return discontinuityCount.load (std::memory_order_relaxed);
}

AudioEngine::RemotePlayoutRing::RemotePlayoutRing()
{
    samples.clear();
}

AudioEngine::RemotePlayoutRing::WriteResult AudioEngine::RemotePlayoutRing::beginWrite (
    int requestedSamples,
    int& start1,
    int& size1,
    int& start2,
    int& size2) noexcept
{
    WriteResult result;

    if (requestedSamples <= 0)
    {
        result.clearPending = clearRequestGeneration.load (std::memory_order_acquire)
                           != clearedGeneration.load (std::memory_order_acquire);
        result.totalDroppedSamples = droppedSamples.load (std::memory_order_relaxed);
        result.totalDiscontinuities = discontinuityCount.load (std::memory_order_relaxed);
        return result;
    }

    producerWriteActive.store (true, std::memory_order_release);
    const auto requestedClearGeneration = clearRequestGeneration.load (std::memory_order_acquire);
    result.clearPending = requestedClearGeneration
                       != clearedGeneration.load (std::memory_order_acquire);

    // A clear is performed by the sole FIFO consumer (the device callback),
    // so a producer never races AbstractFifo::reset(). Drop new material until
    // that callback has observed the request rather than accidentally playing
    // it on the obsolete room-clock generation.
    if (result.clearPending)
    {
        result.droppedSamples = requestedSamples;
        result.totalDroppedSamples = droppedSamples.fetch_add (
            static_cast<std::uint64_t> (requestedSamples), std::memory_order_relaxed)
                                  + static_cast<std::uint64_t> (requestedSamples);
        result.totalDiscontinuities = discontinuityCount.load (std::memory_order_relaxed);
        return result;
    }

    const auto cappedRequest = juce::jmin (requestedSamples, capacitySamples);
    fifo.prepareToWrite (cappedRequest, start1, size1, start2, size2);

    const auto writable = size1 + size2;
    result.samplesQueued = writable;
    result.droppedSamples = requestedSamples - writable;

    if (result.droppedSamples > 0)
        droppedSamples.fetch_add (static_cast<std::uint64_t> (result.droppedSamples),
                                  std::memory_order_relaxed);

    result.totalDroppedSamples = droppedSamples.load (std::memory_order_relaxed);
    result.totalDiscontinuities = discontinuityCount.load (std::memory_order_relaxed);
    return result;
}

void AudioEngine::RemotePlayoutRing::finishWrite (WriteResult& result,
                                                   int writtenSamples) noexcept
{
    if (writtenSamples > 0)
        fifo.finishedWrite (writtenSamples);

    producerWriteActive.store (false, std::memory_order_release);

    // beginWrite has already accounted for a bounded FIFO shortfall. Retain
    // the values here in case a caller starts inspecting the result after the
    // callback has concurrently updated the counters.
    result.totalDroppedSamples = droppedSamples.load (std::memory_order_relaxed);
    result.totalDiscontinuities = discontinuityCount.load (std::memory_order_relaxed);
}

void AudioEngine::RemotePlayoutRing::copyWriteRange (int destinationStart,
                                                      const float* const* source,
                                                      int sourceChannels,
                                                      int sourceStart,
                                                      int numSamples) noexcept
{
    for (int channel = 0; channel < channelCount; ++channel)
    {
        auto* destination = samples.getWritePointer (channel, destinationStart);

        // A mono peer should sound centered in a stereo output. Missing
        // channels beyond a single mono source are silence, never stale FIFO
        // samples from a preceding interval.
        const auto sourceChannel = sourceChannels == 1 ? 0 : channel;
        if (source != nullptr && sourceChannel < sourceChannels && source[sourceChannel] != nullptr)
            juce::FloatVectorOperations::copy (destination,
                                               source[sourceChannel] + sourceStart,
                                               numSamples);
        else
            juce::FloatVectorOperations::clear (destination, numSamples);
    }
}

AudioEngine::RemotePlayoutRing::WriteResult AudioEngine::RemotePlayoutRing::push (
    const float* const* source,
    int sourceChannels,
    int numSamples) noexcept
{
    int start1 = 0;
    int size1 = 0;
    int start2 = 0;
    int size2 = 0;
    auto result = beginWrite (numSamples, start1, size1, start2, size2);

    if (result.samplesQueued > 0)
    {
        copyWriteRange (start1, source, sourceChannels, 0, size1);
        copyWriteRange (start2, source, sourceChannels, size1, size2);
    }

    finishWrite (result, result.samplesQueued);
    return result;
}

AudioEngine::RemotePlayoutRing::WriteResult AudioEngine::RemotePlayoutRing::pushSilence (
    int numSamples) noexcept
{
    int start1 = 0;
    int size1 = 0;
    int start2 = 0;
    int size2 = 0;
    auto result = beginWrite (numSamples, start1, size1, start2, size2);

    if (result.samplesQueued > 0)
    {
        for (int channel = 0; channel < channelCount; ++channel)
        {
            juce::FloatVectorOperations::clear (samples.getWritePointer (channel, start1), size1);
            juce::FloatVectorOperations::clear (samples.getWritePointer (channel, start2), size2);
        }
    }

    finishWrite (result, result.samplesQueued);
    return result;
}

void AudioEngine::RemotePlayoutRing::mixInto (float* const* output,
                                               int outputChannels,
                                               int numSamples,
                                               int firstOutputChannel,
                                               int secondOutputChannel) noexcept
{
    const auto requestedClearGeneration = clearRequestGeneration.load (std::memory_order_acquire);
    const auto completedClearGeneration = clearedGeneration.load (std::memory_order_acquire);

    if (requestedClearGeneration != completedClearGeneration)
    {
        // Never reset AbstractFifo here: its producer could be between
        // prepareToWrite() and finishedWrite(). A pending writer causes this
        // short callback to output local monitoring/silence only; on a later
        // callback we drain the completed FIFO as its sole consumer. New
        // producer calls observe the pending generation and drop themselves.
        if (! producerWriteActive.load (std::memory_order_acquire))
        {
            int start1 = 0;
            int size1 = 0;
            int start2 = 0;
            int size2 = 0;
            fifo.prepareToRead (capacitySamples, start1, size1, start2, size2);

            const auto discarded = size1 + size2;
            if (discarded > 0)
                fifo.finishedRead (discarded);

            discontinuityCount.fetch_add (1, std::memory_order_relaxed);
            // If another clear arrives during the drain, retaining the older
            // acknowledgement leaves the newer generation pending for the
            // following callback.
            clearedGeneration.store (requestedClearGeneration, std::memory_order_release);
        }

        return;
    }

    if (output == nullptr || outputChannels <= 0 || numSamples <= 0)
        return;

    int start1 = 0;
    int size1 = 0;
    int start2 = 0;
    int size2 = 0;
    fifo.prepareToRead (numSamples, start1, size1, start2, size2);

    const auto readable = size1 + size2;
    if (readable < numSamples)
        underrunSamples.fetch_add (static_cast<std::uint64_t> (numSamples - readable),
                                   std::memory_order_relaxed);

    const std::array<int, channelCount> physicalChannels {
        firstOutputChannel,
        secondOutputChannel,
    };

    const auto mixRange = [&] (int sourceStart, int destinationStart, int count) noexcept
    {
        for (int channel = 0; channel < channelCount; ++channel)
        {
            const auto physicalChannel = physicalChannels[static_cast<std::size_t> (channel)];
            if (physicalChannel < 0 || physicalChannel >= outputChannels)
                continue;

            auto* destination = output[physicalChannel];
            if (destination == nullptr)
                continue;

            const auto* source = samples.getReadPointer (channel, sourceStart);
            for (int sample = 0; sample < count; ++sample)
                destination[destinationStart + sample] += source[sample];
        }
    };

    mixRange (start1, 0, size1);
    mixRange (start2, size1, size2);

    if (readable > 0)
        fifo.finishedRead (readable);
}

void AudioEngine::RemotePlayoutRing::requestClear() noexcept
{
    clearRequestGeneration.fetch_add (1, std::memory_order_acq_rel);
}

int AudioEngine::RemotePlayoutRing::getReadySamples() const noexcept
{
    return fifo.getNumReady();
}

std::uint64_t AudioEngine::RemotePlayoutRing::getDroppedSamples() const noexcept
{
    return droppedSamples.load (std::memory_order_relaxed);
}

std::uint64_t AudioEngine::RemotePlayoutRing::getUnderrunSamples() const noexcept
{
    return underrunSamples.load (std::memory_order_relaxed);
}

std::uint64_t AudioEngine::RemotePlayoutRing::getDiscontinuityCount() const noexcept
{
    return discontinuityCount.load (std::memory_order_relaxed);
}

AudioEngine::AudioEngine()
{
    const auto testTone = juce::SystemStats::getEnvironmentVariable ("JAMJAR_TEST_TONE", {});
    for (auto& lane : micFadeScratch)
        lane.assign (micFadeScratchSamples, 0.0f);
    captureTestToneEnabled = testTone.isNotEmpty() && testTone != "0";
    if (captureTestToneEnabled)
        for (auto& lane : captureTestToneScratch)
            lane.assign (16384, 0.0f);
}

bool AudioEngine::renderCaptureTestTone (const int numSamples,
                                         const std::uint64_t blockStartOutputSample) noexcept
{
    if (! captureTestToneEnabled || numSamples <= 0
        || numSamples > static_cast<int> (captureTestToneScratch[0].size()))
        return false;

    for (auto& lane : captureTestToneScratch)
        std::fill (lane.begin(), lane.begin() + numSamples, 0.0f);

    const auto snapshot = readMetronomeSnapshot();
    const auto deviceSampleRate = sampleRate.load (std::memory_order_relaxed);
    if (! isValidMetronomePlan (snapshot.bpm, snapshot.beatsPerInterval, snapshot.roomEpochMicros)
        || ! (deviceSampleRate > 0.0))
        return true; // silence until an authoritative room clock exists

    const auto microsPerSample = 1'000'000.0 / deviceSampleRate;
    const auto intervalMicros = static_cast<double> (snapshot.beatsPerInterval) * 60'000'000.0 / snapshot.bpm;
    const auto blockStartRoomMicros = static_cast<double> (snapshot.anchorRoomMicros)
                                    + (static_cast<double> (blockStartOutputSample)
                                       - static_cast<double> (snapshot.anchorOutputSample)) * microsPerSample;
    const auto increment = static_cast<float> (metronomeTwoPi * 660.0 / deviceSampleRate);

    for (int sample = 0; sample < numSamples; ++sample)
    {
        const auto relative = blockStartRoomMicros + sample * microsPerSample
                            - static_cast<double> (snapshot.roomEpochMicros);
        if (relative < 0.0)
            continue;

        const auto intervalId = static_cast<std::int64_t> (std::floor (relative / intervalMicros));
        const auto intoInterval = relative - static_cast<double> (intervalId) * intervalMicros;
        if (intoInterval >= 400'000.0) // 400 ms burst at the top of each interval
            continue;

        const auto level = 0.1f * static_cast<float> (1 + intervalId % 4);
        const auto value = std::sin (captureTestTonePhase) * level;
        captureTestTonePhase += increment;
        if (captureTestTonePhase >= static_cast<float> (metronomeTwoPi))
            captureTestTonePhase -= static_cast<float> (metronomeTwoPi);
        captureTestToneScratch[0][static_cast<std::size_t> (sample)] = value;
        captureTestToneScratch[1][static_cast<std::size_t> (sample)] = value;
    }

    return true;
}

AudioEngine::~AudioEngine()
{
    stop();
}

juce::Result AudioEngine::start (const DeviceRoute* savedRoute)
{
    if (pluginHostMode.load (std::memory_order_acquire))
        return juce::Result::fail ("JamJar audio is driven by the host inside a plugin.");

    if (running.load (std::memory_order_acquire))
        return juce::Result::ok();

    // Request input and output. Without a saved route JUCE selects the best
    // available defaults, and the user can later choose an ASIO device
    // through device.select.
    auto routeHasOutputMask = false;
    juce::String error;

    if (savedRoute != nullptr && savedRoute->type.isNotEmpty())
    {
        juce::XmlElement route ("DEVICESETUP");
        route.setAttribute ("deviceType", savedRoute->type);
        route.setAttribute ("audioInputDeviceName", savedRoute->input);
        route.setAttribute ("audioOutputDeviceName", savedRoute->output);
        route.setAttribute ("audioDeviceRate", targetSampleRate);
        if (savedRoute->bufferSize > 0)
            route.setAttribute ("audioDeviceBufferSize", savedRoute->bufferSize);

        juce::BigInteger mask;
        if (parseChannelMask (savedRoute->inputChannels, mask))
            route.setAttribute ("audioDeviceInChans", mask.toString (2));
        if (parseChannelMask (savedRoute->outputChannels, mask))
        {
            route.setAttribute ("audioDeviceOutChans", mask.toString (2));
            routeHasOutputMask = true;
        }

        error = deviceManager.initialise (2, 2, &route, true);
    }
    else
    {
        error = deviceManager.initialise (2, 2, nullptr, true);
    }

    if (error.isNotEmpty())
        return juce::Result::fail (error);

    // Prefer the codec's native rate when the already-open default device
    // explicitly advertises it. If a driver declines the request, retain the
    // working default rather than failing startup or changing the device UI.
    if (auto* device = deviceManager.getCurrentAudioDevice();
        device != nullptr && supportsTargetSampleRate (*device)
                         && ! isTargetSampleRate (device->getCurrentSampleRate()))
    {
        auto preferredSetup = deviceManager.getAudioDeviceSetup();
        preferredSetup.sampleRate = targetSampleRate;
        juce::ignoreUnused (deviceManager.setAudioDeviceSetup (preferredSetup, true));
    }

    // Some Windows endpoint defaults expose only channel 1 despite a stereo
    // endpoint being available. Automatic routes should begin with a real
    // CH 1 + CH 2 pair; an explicit channel choice remains untouched.
    if (! routeHasOutputMask || ! isUsingRoute (*savedRoute))
        ensureAutomaticStereoOutputPair();

    deviceManager.addAudioCallback (this);
    running.store (true, std::memory_order_release);
    return juce::Result::ok();
}

bool AudioEngine::isUsingRoute (const DeviceRoute& route)
{
    if (deviceManager.getCurrentAudioDevice() == nullptr
        || deviceManager.getCurrentAudioDeviceType() != route.type)
        return false;

    const auto setup = deviceManager.getAudioDeviceSetup();
    return (route.input.isEmpty() || setup.inputDeviceName == route.input)
        && (route.output.isEmpty() || setup.outputDeviceName == route.output);
}

void AudioEngine::stop()
{
    if (! running.exchange (false, std::memory_order_acq_rel))
        return;

    deviceManager.removeAudioCallback (this);
    deviceManager.closeAudioDevice();
}

AudioDeviceStatus AudioEngine::getStatus() const
{
    AudioDeviceStatus status;
    status.running = running.load (std::memory_order_acquire);
    status.deviceType = deviceManager.getCurrentAudioDeviceType();

    const auto setup = deviceManager.getAudioDeviceSetup();
    status.inputDevice = setup.inputDeviceName;
    status.outputDevice = setup.outputDeviceName;
    status.sampleRate = sampleRate.load (std::memory_order_relaxed);
    status.blockSize = blockSize.load (std::memory_order_relaxed);
    status.inputPeak = inputPeak.load (std::memory_order_relaxed);
    status.outputPeak = outputPeak.load (std::memory_order_relaxed);
    status.queuedCaptureSamples = captureRing.getReadySamples();
    const auto droppedCaptureSamples = captureRing.getDroppedSamples();
    status.droppedCaptureSamples = droppedCaptureSamples > static_cast<std::uint64_t> (std::numeric_limits<int>::max())
                                ? std::numeric_limits<int>::max()
                                : static_cast<int> (droppedCaptureSamples);
    status.captureDiscontinuityCount = captureRing.getDiscontinuityCount();
    status.queuedRemotePlayoutSamples = remotePlayoutRing.getReadySamples();
    const auto droppedRemotePlayoutSamples = remotePlayoutRing.getDroppedSamples();
    status.droppedRemotePlayoutSamples = droppedRemotePlayoutSamples
                                      > static_cast<std::uint64_t> (std::numeric_limits<int>::max())
                                       ? std::numeric_limits<int>::max()
                                       : static_cast<int> (droppedRemotePlayoutSamples);
    status.remotePlayoutUnderrunSamples = remotePlayoutRing.getUnderrunSamples();
    status.remotePlayoutDiscontinuityCount = remotePlayoutRing.getDiscontinuityCount();
    status.is48kHzCompatible = is48kHzCompatible.load (std::memory_order_relaxed);
    status.deviceErrorCount = deviceErrorCount.load (std::memory_order_relaxed);
    return status;
}

juce::var AudioEngine::listDevices()
{
    auto* root = new juce::DynamicObject();
    juce::Array<juce::var> types;
    const auto setup = deviceManager.getAudioDeviceSetup();

    root->setProperty ("selectedType", deviceManager.getCurrentAudioDeviceType());
    root->setProperty ("selectedInput", setup.inputDeviceName);
    root->setProperty ("selectedOutput", setup.outputDeviceName);

    for (auto* type : deviceManager.getAvailableDeviceTypes())
    {
        if (type == nullptr)
            continue;

        type->scanForDevices();

        auto* description = new juce::DynamicObject();
        description->setProperty ("name", type->getTypeName());
        description->setProperty ("separateInputsAndOutputs", type->hasSeparateInputsAndOutputs());

        juce::Array<juce::var> inputs;
        for (const auto& name : type->getDeviceNames (true))
            inputs.add (name);

        juce::Array<juce::var> outputs;
        for (const auto& name : type->getDeviceNames (false))
            outputs.add (name);

        description->setProperty ("inputs", juce::var { inputs });
        description->setProperty ("outputs", juce::var { outputs });
        types.add (juce::var { description });
    }

    root->setProperty ("types", juce::var { types });

    juce::Array<juce::var> inputChannels;
    juce::Array<juce::var> outputChannels;
    juce::Array<juce::var> bufferSizes;
    auto hasControlPanel = false;

    if (auto* device = deviceManager.getCurrentAudioDevice())
    {
        const auto activeInputs = device->getActiveInputChannels();
        const auto activeOutputs = device->getActiveOutputChannels();

        appendChannelOptions (inputChannels, device->getInputChannelNames(), activeInputs);
        appendChannelOptions (outputChannels, device->getOutputChannelNames(), activeOutputs);

        for (const auto size : device->getAvailableBufferSizes())
            bufferSizes.add (size);
        hasControlPanel = device->hasControlPanel();

        root->setProperty ("selectedInputChannels", maskToHex (activeInputs));
        root->setProperty ("selectedOutputChannels", maskToHex (activeOutputs));
    }
    else
    {
        root->setProperty ("selectedInputChannels", juce::String {});
        root->setProperty ("selectedOutputChannels", juce::String {});
    }

    root->setProperty ("inputChannels", juce::var { inputChannels });
    root->setProperty ("outputChannels", juce::var { outputChannels });
    root->setProperty ("bufferSizes", juce::var { bufferSizes });
    root->setProperty ("hasControlPanel", hasControlPanel);
    return juce::var { root };
}

juce::Result AudioEngine::selectDevice (const juce::String& requestedType,
                                        const juce::String& requestedInput,
                                        const juce::String& requestedOutput,
                                        const juce::String& requestedInputChannelMask,
                                        const juce::String& requestedOutputChannelMask,
                                        const int requestedBufferSize)
{
    if (pluginHostMode.load (std::memory_order_acquire))
        return juce::Result::fail ("JamJar audio devices are managed by the host inside a plugin.");

    // The open panel belongs to the current device object; replacing the
    // device now would destroy it underneath its own window.
    if (controlPanelOpen)
        return juce::Result::fail ("Close the driver's control panel first.");

    juce::BigInteger inputChannelMask;
    juce::BigInteger outputChannelMask;
    const auto hasInputChannelMask = requestedInputChannelMask.trim().isNotEmpty();
    const auto hasOutputChannelMask = requestedOutputChannelMask.trim().isNotEmpty();

    if (hasInputChannelMask && ! parseChannelMask (requestedInputChannelMask, inputChannelMask))
        return juce::Result::fail ("The requested input channel layout is invalid.");

    if (hasOutputChannelMask && ! parseChannelMask (requestedOutputChannelMask, outputChannelMask))
        return juce::Result::fail ("The requested output channel layout is invalid.");

    const auto wasRunning = running.load (std::memory_order_acquire);

    // An explicit device selection is the recovery path when the operating
    // system's default route could not be opened at startup. Do not retry that
    // same default route and return early before applying the musician's
    // chosen driver/device.
    if (! wasRunning && requestedType.isEmpty())
    {
        if (const auto result = start(); result.failed())
            return result;
    }

    if (requestedType.isNotEmpty())
    {
        auto typeFound = false;
        for (auto* type : deviceManager.getAvailableDeviceTypes())
            if (type != nullptr && type->getTypeName() == requestedType)
            {
                typeFound = true;
                break;
            }

        if (! typeFound)
            return juce::Result::fail ("The requested audio driver is not available on this computer.");

        deviceManager.setCurrentAudioDeviceType (requestedType, true);
    }

    auto setup = deviceManager.getAudioDeviceSetup();

    if (requestedInput.isNotEmpty())
        setup.inputDeviceName = requestedInput;

    if (requestedOutput.isNotEmpty())
        setup.outputDeviceName = requestedOutput;

    if (requestedBufferSize > 0)
        setup.bufferSize = requestedBufferSize;

    if (hasInputChannelMask)
    {
        setup.inputChannels = inputChannelMask;
        setup.useDefaultInputChannels = false;
    }

    if (hasOutputChannelMask)
    {
        setup.outputChannels = outputChannelMask;
        setup.useDefaultOutputChannels = false;
    }
    else if (requestedType.isNotEmpty() || requestedOutput.isNotEmpty())
    {
        // A driver/device change must not carry a stale mono bitmask from the
        // previous endpoint. Let the new endpoint open its normal route, then
        // normalize that automatic route to CH 1 + CH 2 below when available.
        setup.outputChannels.clear();
        setup.useDefaultOutputChannels = true;
    }

    // Opus operates natively at 48 kHz. Ask for it first, then fall back to
    // the selected device's previous setup if it does not support that rate.
    // This keeps a device picker from becoming unusable for 44.1 kHz-only
    // hardware; the future worker can surface the compatibility flag instead.
    const auto fallbackSetup = setup;
    auto preferredSetup = setup;
    preferredSetup.sampleRate = targetSampleRate;

    if (const auto preferredError = deviceManager.setAudioDeviceSetup (preferredSetup, true);
        preferredError.isEmpty())
    {
        if (! hasOutputChannelMask)
            ensureAutomaticStereoOutputPair();

        // start() normally attaches this callback after opening the default
        // device. An explicit selection can instead be the first successful
        // route, so attach it here only once a real device is open. JUCE calls
        // audioDeviceAboutToStart when a callback is added to an open device.
        if (! running.load (std::memory_order_acquire)
            && deviceManager.getCurrentAudioDevice() != nullptr)
        {
            deviceManager.addAudioCallback (this);
            running.store (true, std::memory_order_release);
        }

        return juce::Result::ok();
    }

    const auto fallbackError = deviceManager.setAudioDeviceSetup (fallbackSetup, true);
    if (fallbackError.isNotEmpty())
        return juce::Result::fail (fallbackError);

    if (! hasOutputChannelMask)
        ensureAutomaticStereoOutputPair();

    if (! running.load (std::memory_order_acquire)
        && deviceManager.getCurrentAudioDevice() != nullptr)
    {
        deviceManager.addAudioCallback (this);
        running.store (true, std::memory_order_release);
    }

    return juce::Result::ok();
}

juce::Result AudioEngine::showControlPanel()
{
    if (pluginHostMode.load (std::memory_order_acquire))
        return juce::Result::fail ("JamJar audio devices are managed by the host inside a plugin.");

    if (controlPanelOpen)
        return juce::Result::fail ("The driver's control panel is already open.");

    auto* device = deviceManager.getCurrentAudioDevice();
    if (device == nullptr || ! device->hasControlPanel())
        return juce::Result::fail ("This audio driver has no control panel.");

    controlPanelOpen = true;
    const auto needsReopen = device->showControlPanel();
    controlPanelOpen = false;

    // A panel that returns at once leaves its window open, and the driver
    // asks for a reset by itself when a setting changes; JUCE handles that.
    if (! needsReopen)
        return juce::Result::ok();

    // Size 0 asks for the driver's preferred size, i.e. the one just picked
    // in the panel, rather than the size that was in use before it.
    auto setup = deviceManager.getAudioDeviceSetup();
    setup.bufferSize = 0;
    deviceManager.closeAudioDevice();
    const auto error = deviceManager.setAudioDeviceSetup (setup, true);
    return error.isEmpty() ? juce::Result::ok() : juce::Result::fail (error);
}

void AudioEngine::setMicMuted (const bool shouldBeMuted) noexcept
{
    micMuted.store (shouldBeMuted, std::memory_order_relaxed);
}

bool AudioEngine::isMicMuted() const noexcept
{
    return micMuted.load (std::memory_order_relaxed);
}

std::array<const float*, 2> AudioEngine::applyMicMute (const std::array<const float*, 2> inputs,
                                                       const int numSamples) noexcept
{
    const auto target = micMuted.load (std::memory_order_relaxed) ? 0.0f : 1.0f;

    if (micSendGain != target && numSamples > 0 && numSamples <= micFadeScratchSamples)
    {
        constexpr auto step = 1.0f / 480.0f; // 10 ms at 48 kHz
        std::array<const float*, 2> faded {};
        auto endGain = micSendGain;

        for (std::size_t channel = 0; channel < inputs.size(); ++channel)
        {
            auto gain = micSendGain;
            auto* scratch = micFadeScratch[channel].data();
            for (int sample = 0; sample < numSamples; ++sample)
            {
                gain = target > gain ? juce::jmin (target, gain + step)
                                     : juce::jmax (target, gain - step);
                scratch[sample] = inputs[channel] != nullptr ? inputs[channel][sample] * gain : 0.0f;
            }
            endGain = gain;
            faded[channel] = inputs[channel] != nullptr ? scratch : nullptr;
        }

        micSendGain = endGain;
        return faded;
    }

    micSendGain = target;
    // Consumers treat a null lane as silence, so streams keep running.
    return target > 0.0f ? inputs : std::array<const float*, 2> {};
}

void AudioEngine::setLocalMonitorGain (float gain) noexcept
{
    localMonitorGain.store (juce::jlimit (0.0f, 1.0f, gain), std::memory_order_relaxed);
}

float AudioEngine::getLocalMonitorGain() const noexcept
{
    return localMonitorGain.load (std::memory_order_relaxed);
}

void AudioEngine::configureMetronome (const bool requestedEnabled,
                                      const double requestedBpm,
                                      const std::uint32_t requestedBeatsPerInterval,
                                      const std::int64_t requestedRoomEpochMicros,
                                      const std::int64_t anchorRoomMicros) noexcept
{
    const auto planIsValid = isValidMetronomePlan (requestedBpm,
                                                   requestedBeatsPerInterval,
                                                   requestedRoomEpochMicros);
    const auto enabled = requestedEnabled && planIsValid;
    const auto safeBpm = planIsValid ? requestedBpm : 120.0;
    const auto safeBpi = planIsValid ? requestedBeatsPerInterval : 16U;
    const auto safeEpoch = planIsValid ? requestedRoomEpochMicros : 0;
    const auto safeAnchor = anchorRoomMicros > 0 ? anchorRoomMicros : currentWallClockMicros();

    // A control-thread writer marks the snapshot unstable while replacing
    // fields. The audio callback retries instead of ever taking a lock.
    metronomeConfigurationGeneration.fetch_add (1, std::memory_order_acq_rel);
    metronomeEnabled.store (enabled, std::memory_order_relaxed);
    metronomeBpm.store (safeBpm, std::memory_order_relaxed);
    metronomeBeatsPerInterval.store (safeBpi, std::memory_order_relaxed);
    metronomeRoomEpochMicros.store (safeEpoch, std::memory_order_relaxed);
    metronomeAnchorRoomMicros.store (safeAnchor, std::memory_order_relaxed);
    metronomeAnchorOutputSample.store (outputSampleSequence.load (std::memory_order_acquire),
                                       std::memory_order_relaxed);
    metronomeConfigurationGeneration.fetch_add (1, std::memory_order_release);
}

void AudioEngine::setMetronomeGain (const float gain) noexcept
{
    // Keep gain in the same seqlock-protected snapshot as the timing plan.
    // This prevents a callback from pairing a newly requested gain with a
    // partly-updated plan while room timing changes are being applied.
    metronomeConfigurationGeneration.fetch_add (1, std::memory_order_acq_rel);
    metronomeGain.store (juce::jlimit (0.0f, 1.0f, gain), std::memory_order_relaxed);
    metronomeConfigurationGeneration.fetch_add (1, std::memory_order_release);
}

MetronomeStatus AudioEngine::getMetronomeStatus() const noexcept
{
    const auto snapshot = readMetronomeSnapshot();
    MetronomeStatus status;
    status.enabled = snapshot.enabled;
    status.gain = snapshot.gain;
    status.bpm = snapshot.bpm;
    status.beatsPerInterval = snapshot.beatsPerInterval;
    status.available = running.load (std::memory_order_acquire)
                    && sampleRate.load (std::memory_order_relaxed) > 0.0
                    && (playoutOutputChannel0.load (std::memory_order_acquire) >= 0
                        || playoutOutputChannel1.load (std::memory_order_acquire) >= 0);
    return status;
}

AudioEngine::MetronomeSnapshot AudioEngine::readMetronomeSnapshot() const noexcept
{
    MetronomeSnapshot snapshot;

    // A bounded retry is sufficient because configuration writes are rare.
    // Returning a disabled snapshot on the exceptionally unlucky overlap is
    // preferable to emitting a click from a torn timing plan.
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        const auto before = metronomeConfigurationGeneration.load (std::memory_order_acquire);
        if ((before & 1U) != 0U)
            continue;

        snapshot.enabled = metronomeEnabled.load (std::memory_order_relaxed);
        snapshot.bpm = metronomeBpm.load (std::memory_order_relaxed);
        snapshot.beatsPerInterval = metronomeBeatsPerInterval.load (std::memory_order_relaxed);
        snapshot.roomEpochMicros = metronomeRoomEpochMicros.load (std::memory_order_relaxed);
        snapshot.anchorRoomMicros = metronomeAnchorRoomMicros.load (std::memory_order_relaxed);
        snapshot.anchorOutputSample = metronomeAnchorOutputSample.load (std::memory_order_relaxed);
        snapshot.gain = metronomeGain.load (std::memory_order_relaxed);

        const auto after = metronomeConfigurationGeneration.load (std::memory_order_acquire);
        if (before == after)
        {
            snapshot.generation = after;
            return snapshot;
        }
    }

    return {};
}

void AudioEngine::reanchorMetronome (const std::int64_t roomNowMicros) noexcept
{
    // A reopened ASIO/WASAPI route gets a new relationship between callback
    // sample positions and wall-clock room time. Preserve the user's clock
    // plan and enable flag, but force the callback to calculate fresh beat
    // offsets for this device generation.
    metronomeConfigurationGeneration.fetch_add (1, std::memory_order_acq_rel);
    metronomeAnchorRoomMicros.store (roomNowMicros > 0 ? roomNowMicros : currentWallClockMicros(),
                                     std::memory_order_relaxed);
    metronomeAnchorOutputSample.store (outputSampleSequence.load (std::memory_order_acquire),
                                       std::memory_order_relaxed);
    metronomeConfigurationGeneration.fetch_add (1, std::memory_order_release);
}

void AudioEngine::mixMetronomeInto (float* const* output,
                                    const int outputChannels,
                                    const int numSamples,
                                    const int firstOutputChannel,
                                    const int secondOutputChannel,
                                    const std::uint64_t blockStartOutputSample) noexcept
{
    const auto snapshot = readMetronomeSnapshot();
    const auto deviceSampleRate = sampleRate.load (std::memory_order_relaxed);
    const auto planIsValid = snapshot.enabled
                          && isValidMetronomePlan (snapshot.bpm,
                                                   snapshot.beatsPerInterval,
                                                   snapshot.roomEpochMicros)
                          && std::isfinite (deviceSampleRate)
                          && deviceSampleRate > 0.0
                          && numSamples > 0;

    if (! planIsValid)
    {
        callbackMetronomeGeneration = snapshot.generation;
        callbackMetronomeHasNextBeat = false;
        callbackMetronomeClickSamplesRemaining = 0;
        return;
    }

    const auto microunitsPerSample = 1'000'000.0 / deviceSampleRate;
    const auto blockStartRoomMicros = static_cast<double> (snapshot.anchorRoomMicros)
                                    + (static_cast<double> (blockStartOutputSample)
                                       - static_cast<double> (snapshot.anchorOutputSample))
                                          * microunitsPerSample;
    const auto beatDurationMicros = 60'000'000.0 / snapshot.bpm;
    if (! std::isfinite (blockStartRoomMicros)
        || ! std::isfinite (beatDurationMicros)
        || beatDurationMicros <= 0.0)
    {
        callbackMetronomeHasNextBeat = false;
        callbackMetronomeClickSamplesRemaining = 0;
        return;
    }

    if (callbackMetronomeGeneration != snapshot.generation)
    {
        callbackMetronomeGeneration = snapshot.generation;
        callbackMetronomeHasNextBeat = false;
        callbackMetronomeClickSamplesRemaining = 0;
    }

    const auto beatAt = [&] (const double roomMicros) noexcept -> std::int64_t
    {
        const auto relative = (roomMicros - static_cast<double> (snapshot.roomEpochMicros))
                            / beatDurationMicros;
        if (! std::isfinite (relative))
            return 0;

        const auto bounded = juce::jlimit (static_cast<double> (std::numeric_limits<std::int64_t>::min() / 4),
                                           static_cast<double> (std::numeric_limits<std::int64_t>::max() / 4),
                                           std::floor (relative));
        return static_cast<std::int64_t> (bounded);
    };

    if (! callbackMetronomeHasNextBeat)
    {
        callbackMetronomeNextBeat = beatAt (blockStartRoomMicros) + 1;
        callbackMetronomeHasNextBeat = true;
    }

    // A suspended/blocked device must not replay an unbounded history of
    // clicks when it returns. Skip directly to the first future beat.
    const auto earliestUsefulBeat = beatAt (blockStartRoomMicros) - 1;
    if (callbackMetronomeNextBeat < earliestUsefulBeat)
        callbackMetronomeNextBeat = earliestUsefulBeat + 1;

    const auto mixClickRange = [&] (const int offset, const int count) noexcept
    {
        for (int sample = 0; sample < count; ++sample)
        {
            if (callbackMetronomeClickSamplesRemaining <= 0)
                return;

            const auto remaining = static_cast<float> (callbackMetronomeClickSamplesRemaining);
            const auto total = static_cast<float> (juce::jmax (1, callbackMetronomeClickTotalSamples));
            const auto envelope = remaining / total;
            const auto value = std::sin (callbackMetronomeClickPhase)
                             * callbackMetronomeClickGain * envelope * envelope;
            callbackMetronomeClickPhase += callbackMetronomeClickPhaseIncrement;
            if (callbackMetronomeClickPhase >= static_cast<float> (metronomeTwoPi))
                callbackMetronomeClickPhase -= static_cast<float> (metronomeTwoPi);
            --callbackMetronomeClickSamplesRemaining;

            const auto destinationIndex = offset + sample;
            if (output != nullptr && firstOutputChannel >= 0 && firstOutputChannel < outputChannels
                && output[firstOutputChannel] != nullptr)
            {
                output[firstOutputChannel][destinationIndex] += value;
            }

            if (output != nullptr && secondOutputChannel >= 0 && secondOutputChannel < outputChannels
                && secondOutputChannel != firstOutputChannel && output[secondOutputChannel] != nullptr)
            {
                output[secondOutputChannel][destinationIndex] += value;
            }
        }
    };

    const auto startClick = [&] (const bool accent) noexcept
    {
        callbackMetronomeClickTotalSamples = juce::jmax (
            1, static_cast<int> (std::round (deviceSampleRate * (accent ? 0.045 : 0.030))));
        callbackMetronomeClickSamplesRemaining = callbackMetronomeClickTotalSamples;
        callbackMetronomeClickPhase = 0.0f;
        callbackMetronomeClickPhaseIncrement = static_cast<float> (
            metronomeTwoPi * (accent ? 1'850.0 : 1'250.0) / deviceSampleRate);
        callbackMetronomeClickGain = snapshot.gain * (accent ? 1.0f : 0.72f);
    };

    auto offset = 0;
    while (offset < numSamples)
    {
        const auto nextBeatRoomMicros = static_cast<double> (snapshot.roomEpochMicros)
                                       + static_cast<double> (callbackMetronomeNextBeat) * beatDurationMicros;
        const auto rawBeatOffset = (nextBeatRoomMicros - blockStartRoomMicros) / microunitsPerSample;

        if (! std::isfinite (rawBeatOffset) || rawBeatOffset >= static_cast<double> (numSamples))
        {
            mixClickRange (offset, numSamples - offset);
            break;
        }

        auto beatOffset = rawBeatOffset <= 0.0 ? 0 : static_cast<int> (std::ceil (rawBeatOffset));
        beatOffset = juce::jlimit (offset, numSamples - 1, beatOffset);
        mixClickRange (offset, beatOffset - offset);

        const auto beatWithinInterval = callbackMetronomeNextBeat >= 0
            ? static_cast<std::uint64_t> (callbackMetronomeNextBeat)
                  % static_cast<std::uint64_t> (snapshot.beatsPerInterval)
            : 1U;
        startClick (beatWithinInterval == 0U);
        ++callbackMetronomeNextBeat;
        offset = beatOffset;
    }
}

CaptureDrainResult AudioEngine::drainCapturedAudio (float* const* destination,
                                                     int destinationChannels,
                                                     int maxSamples) noexcept
{
    const auto drained = captureRing.pop (destination, destinationChannels, maxSamples);

    CaptureDrainResult result;
    result.samplesRead = drained.samplesRead;
    result.firstSampleSequence = drained.firstSampleSequence;
    result.nextSampleSequence = drained.nextSampleSequence;
    result.streamGeneration = drained.streamGeneration;
    result.totalDroppedSamples = drained.totalDroppedSamples;
    result.totalDiscontinuities = drained.totalDiscontinuities;
    result.discontinuityBefore = drained.discontinuityBefore;
    return result;
}

RemotePlayoutWriteResult AudioEngine::queueRemotePlayout (const float* const* source,
                                                           int sourceChannels,
                                                           int numSamples) noexcept
{
    const auto queued = remotePlayoutRing.push (source, sourceChannels, numSamples);

    RemotePlayoutWriteResult result;
    result.samplesQueued = queued.samplesQueued;
    result.droppedSamples = queued.droppedSamples;
    result.totalDroppedSamples = queued.totalDroppedSamples;
    result.totalDiscontinuities = queued.totalDiscontinuities;
    result.clearPending = queued.clearPending;
    return result;
}

RemotePlayoutWriteResult AudioEngine::queueRemotePlayoutSilence (int numSamples) noexcept
{
    const auto queued = remotePlayoutRing.pushSilence (numSamples);

    RemotePlayoutWriteResult result;
    result.samplesQueued = queued.samplesQueued;
    result.droppedSamples = queued.droppedSamples;
    result.totalDroppedSamples = queued.totalDroppedSamples;
    result.totalDiscontinuities = queued.totalDiscontinuities;
    result.clearPending = queued.clearPending;
    return result;
}

void AudioEngine::clearRemotePlayout() noexcept
{
    remotePlayoutRing.requestClear();
}

std::uint64_t AudioEngine::getOutputSampleSequence() const noexcept
{
    return outputSampleSequence.load (std::memory_order_acquire);
}

void AudioEngine::ensureAutomaticStereoOutputPair()
{
    auto* device = deviceManager.getCurrentAudioDevice();
    if (device == nullptr || device->getOutputChannelNames().size() < 2)
        return;

    const auto activeOutputs = device->getActiveOutputChannels();
    if (nthEnabledChannel (activeOutputs, 1) >= 0)
        return;

    juce::BigInteger stereoPair;
    stereoPair.setBit (0);
    stereoPair.setBit (1);

    const auto automaticSetup = deviceManager.getAudioDeviceSetup();
    auto stereoSetup = automaticSetup;
    stereoSetup.outputChannels = stereoPair;
    stereoSetup.useDefaultOutputChannels = false;

    // A device can legitimately expose only one usable output even if it
    // advertises more names. In that case restore its working automatic route.
    if (deviceManager.setAudioDeviceSetup (stereoSetup, true).isNotEmpty())
        juce::ignoreUnused (deviceManager.setAudioDeviceSetup (automaticSetup, true));
}

void AudioEngine::audioDeviceAboutToStart (juce::AudioIODevice* device)
{
    if (device == nullptr)
        return;

    const auto activeInputs = device->getActiveInputChannels();
    const auto activeOutputs = device->getActiveOutputChannels();
    captureInputChannel0.store (nthEnabledChannel (activeInputs, 0), std::memory_order_release);
    captureInputChannel1.store (nthEnabledChannel (activeInputs, 1), std::memory_order_release);
    playoutOutputChannel0.store (nthEnabledChannel (activeOutputs, 0), std::memory_order_release);
    playoutOutputChannel1.store (nthEnabledChannel (activeOutputs, 1), std::memory_order_release);

    captureRing.markDiscontinuity();
    remotePlayoutRing.requestClear();
    sampleRate.store (device->getCurrentSampleRate(), std::memory_order_relaxed);
    blockSize.store (device->getCurrentBufferSizeSamples(), std::memory_order_relaxed);
    is48kHzCompatible.store (supportsTargetSampleRate (*device), std::memory_order_relaxed);
    reanchorMetronome (currentWallClockMicros());
}

void AudioEngine::audioDeviceStopped()
{
    remotePlayoutRing.requestClear();
    captureInputChannel0.store (-1, std::memory_order_release);
    captureInputChannel1.store (-1, std::memory_order_release);
    playoutOutputChannel0.store (-1, std::memory_order_release);
    playoutOutputChannel1.store (-1, std::memory_order_release);
    sampleRate.store (0.0, std::memory_order_relaxed);
    blockSize.store (0, std::memory_order_relaxed);
    inputPeak.store (0.0f, std::memory_order_relaxed);
    outputPeak.store (0.0f, std::memory_order_relaxed);
    is48kHzCompatible.store (false, std::memory_order_relaxed);
}

void AudioEngine::audioDeviceError (const juce::String& message)
{
    // Do not retain or format strings on a driver thread. The UI can surface the
    // error count along with the result returned by device.select/start.
    juce::ignoreUnused (message);
    deviceErrorCount.fetch_add (1, std::memory_order_relaxed);
}

void AudioEngine::setPluginHostMode (bool enabled) noexcept
{
    pluginHostMode.store (enabled, std::memory_order_release);
}

bool AudioEngine::isPluginHostMode() const noexcept
{
    return pluginHostMode.load (std::memory_order_acquire);
}

void AudioEngine::setRealtimeAudioEndpoint (RealtimeAudioEndpoint* endpoint) noexcept
{
    realtimeAudioEndpoint.store (endpoint, std::memory_order_release);
}

void AudioEngine::prepareForPlugin (double pluginSampleRate, int maximumBlockSize)
{
    juce::ignoreUnused (maximumBlockSize);

    captureInputChannel0.store (0, std::memory_order_release);
    captureInputChannel1.store (1, std::memory_order_release);
    playoutOutputChannel0.store (0, std::memory_order_release);
    playoutOutputChannel1.store (1, std::memory_order_release);

    captureRing.markDiscontinuity();
    remotePlayoutRing.requestClear();
    sampleRate.store (pluginSampleRate, std::memory_order_relaxed);
    blockSize.store (maximumBlockSize, std::memory_order_relaxed);
    is48kHzCompatible.store (pluginSampleRate == 48000.0, std::memory_order_relaxed);
    running.store (true, std::memory_order_release);
    reanchorMetronome (currentWallClockMicros());
}

void AudioEngine::releaseForPlugin()
{
    remotePlayoutRing.requestClear();
    captureInputChannel0.store (-1, std::memory_order_release);
    captureInputChannel1.store (-1, std::memory_order_release);
    playoutOutputChannel0.store (-1, std::memory_order_release);
    playoutOutputChannel1.store (-1, std::memory_order_release);
    sampleRate.store (0.0, std::memory_order_relaxed);
    blockSize.store (0, std::memory_order_relaxed);
    inputPeak.store (0.0f, std::memory_order_relaxed);
    outputPeak.store (0.0f, std::memory_order_relaxed);
    is48kHzCompatible.store (false, std::memory_order_relaxed);
    running.store (false, std::memory_order_release);
}

void AudioEngine::audioDeviceIOCallbackWithContext (const float* const* inputChannelData,
                                                     int totalNumInputChannels,
                                                     float* const* outputChannelData,
                                                     int totalNumOutputChannels,
                                                     int numSamples,
                                                     const juce::AudioIODeviceCallbackContext& context)
{
    juce::ignoreUnused (context);
    processAudioBlock (inputChannelData, totalNumInputChannels,
                       outputChannelData, totalNumOutputChannels, numSamples);
}

void AudioEngine::processAudioBlock (const float* const* inputChannelData,
                                     int totalNumInputChannels,
                                     float* const* outputChannelData,
                                     int totalNumOutputChannels,
                                     int numSamples) noexcept
{
    const std::array<int, CaptureRing::channelCount> inputChannels {
        captureInputChannel0.load (std::memory_order_acquire),
        captureInputChannel1.load (std::memory_order_acquire),
    };
    const std::array<int, RemotePlayoutRing::channelCount> outputChannels {
        playoutOutputChannel0.load (std::memory_order_acquire),
        playoutOutputChannel1.load (std::memory_order_acquire),
    };
    std::array<const float*, CaptureRing::channelCount> selectedInputs {};

    for (int channel = 0; channel < CaptureRing::channelCount; ++channel)
    {
        const auto physicalChannel = inputChannels[static_cast<std::size_t> (channel)];
        if (inputChannelData != nullptr && physicalChannel >= 0
            && physicalChannel < totalNumInputChannels)
        {
            selectedInputs[static_cast<std::size_t> (channel)] = inputChannelData[physicalChannel];
        }
    }

    const auto blockStartOutputSample = outputSampleSequence.fetch_add (
        static_cast<std::uint64_t> (juce::jmax (0, numSamples)), std::memory_order_release);
    if (renderCaptureTestTone (numSamples, blockStartOutputSample))
    {
        selectedInputs[0] = captureTestToneScratch[0].data();
        selectedInputs[1] = captureTestToneScratch[1].data();
    }
    const auto sentInputs = applyMicMute (selectedInputs, numSamples);
    captureRing.push (sentInputs.data(), static_cast<int> (sentInputs.size()), numSamples);

    auto inputMax = 0.0f;
    for (const auto* input : selectedInputs)
    {
        if (input == nullptr)
            continue;

        for (int sample = 0; sample < numSamples; ++sample)
            inputMax = juce::jmax (inputMax, std::abs (input[sample]));
    }

    inputPeak.store (inputMax, std::memory_order_relaxed);

    const auto gain = localMonitorGain.load (std::memory_order_relaxed);

    for (int channel = 0; channel < totalNumOutputChannels; ++channel)
    {
        auto* output = outputChannelData != nullptr ? outputChannelData[channel] : nullptr;

        if (output == nullptr)
            continue;

        juce::FloatVectorOperations::clear (output, numSamples);
    }

    if (gain > 0.0f)
    {
        for (int channel = 0; channel < RemotePlayoutRing::channelCount; ++channel)
        {
            const auto physicalChannel = outputChannels[static_cast<std::size_t> (channel)];
            auto* output = outputChannelData != nullptr && physicalChannel >= 0
                         && physicalChannel < totalNumOutputChannels
                         ? outputChannelData[physicalChannel]
                         : nullptr;
            const auto* input = selectedInputs[static_cast<std::size_t> (channel)];

            if (output == nullptr || input == nullptr)
                continue;

            for (int sample = 0; sample < numSamples; ++sample)
                output[sample] = input[sample] * gain;
        }
    }

    remotePlayoutRing.mixInto (outputChannelData,
                               totalNumOutputChannels,
                               numSamples,
                               outputChannels[0],
                               outputChannels[1]);

    // A realtime endpoint (e.g. the Sonobus/AOO peer) taps the selected
    // capture lanes and mixes its received audio into the output pair. It
    // runs on this callback thread, so it must stay allocation- and
    // lock-free; AudioEngine only guarantees the pointers stay valid for
    // the duration of the call.
    if (auto* endpoint = realtimeAudioEndpoint.load (std::memory_order_acquire))
    {
        endpoint->audioInputAvailable (sentInputs[0],
                                       sentInputs[1],
                                       numSamples);

        auto* endpointOutL = outputChannelData != nullptr
                           && outputChannels[0] >= 0
                           && outputChannels[0] < totalNumOutputChannels
                           ? outputChannelData[outputChannels[0]] : nullptr;
        auto* endpointOutR = outputChannelData != nullptr
                           && outputChannels[1] >= 0
                           && outputChannels[1] < totalNumOutputChannels
                           ? outputChannelData[outputChannels[1]] : nullptr;
        endpoint->audioOutputRequested (endpointOutL, endpointOutR, numSamples);
    }

    // The metronome is mixed after local monitoring and delayed remote audio,
    // directly into the selected native output pair. It never enters the
    // capture ring, so it cannot be recorded into or transmitted as a take.
    mixMetronomeInto (outputChannelData,
                      totalNumOutputChannels,
                      numSamples,
                      outputChannels[0],
                      outputChannels[1],
                      blockStartOutputSample);

    auto outputMax = 0.0f;
    for (int channel = 0; channel < totalNumOutputChannels; ++channel)
    {
        const auto* output = outputChannelData != nullptr ? outputChannelData[channel] : nullptr;
        if (output == nullptr)
            continue;

        for (int sample = 0; sample < numSamples; ++sample)
            outputMax = juce::jmax (outputMax, std::abs (output[sample]));
    }

    outputPeak.store (outputMax, std::memory_order_relaxed);
}

} // namespace ninjam
