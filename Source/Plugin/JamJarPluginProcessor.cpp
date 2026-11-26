#include "JamJarPluginProcessor.h"

#include "JamJarPluginEditor.h"

namespace ninjam
{

JamJarPluginAudioProcessor::JamJarPluginAudioProcessor()
{
    // JamJar is an insert-style effect: it passes the host's dry signal
    // through while mixing in remote jam audio, the local monitor send, and
    // the room metronome. A stereo main input and output are required; extra
    // buses are tolerated but ignored by the engine's fixed stereo lanes.
    juce::ignoreUnused (engine);
}

JamJarPluginAudioProcessor::~JamJarPluginAudioProcessor() = default;

void JamJarPluginAudioProcessor::prepareToPlay (double sampleRate,
                                                int samplesPerBlock)
{
    engine.preparePluginAudio (sampleRate, samplesPerBlock);
    pluginSampleRate.store (sampleRate, std::memory_order_relaxed);

    // The engine adds no delay to the host path: the dry signal is summed
    // back into the same block and monitor/remote/metronome content is
    // generated at the current output position. Report zero so the host
    // does not shift this track when compensating other plugins.
    setLatencySamples (0);

    // Channel counts are only known inside processBlock; start with a sane
    // bound and grow there if a host ever exceeds it.
    inputPointers.assign (64, nullptr);
    outputPointers.assign (64, nullptr);
}

void JamJarPluginAudioProcessor::releaseResources()
{
    engine.releasePluginAudio();
    pluginSampleRate.store (0.0, std::memory_order_relaxed);
}

double JamJarPluginAudioProcessor::getTailLengthSeconds() const
{
    const auto rate = pluginSampleRate.load (std::memory_order_relaxed);
    if (rate <= 0.0)
        return 0.0;

    return static_cast<double> (engine.getRemotePlayoutQueuedSamples()) / rate;
}

void JamJarPluginAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer,
                                               juce::MidiBuffer& midiMessages)
{
    juce::ignoreUnused (midiMessages);
    juce::ScopedNoDenormals noDenormals;

    const auto numSamples = buffer.getNumSamples();
    const auto numChannels = buffer.getNumChannels();

    if (static_cast<int> (inputPointers.size()) < numChannels)
    {
        inputPointers.resize (static_cast<size_t> (numChannels));
        outputPointers.resize (static_cast<size_t> (numChannels));
    }

    // Snapshot the host's dry signal before anything touches the buffer:
    // processBlock is in-place and the engine clears its output channels,
    // which would destroy the input the capture ring, monitor send, and the
    // dry passthrough below all still need.
    if (dryBuffer.getNumChannels() < numChannels || dryBuffer.getNumSamples() < numSamples)
        dryBuffer.setSize (numChannels, numSamples);

    for (int channel = 0; channel < numChannels; ++channel)
    {
        dryBuffer.copyFrom (channel, 0, buffer, channel, 0, numSamples);
        inputPointers[static_cast<size_t> (channel)] = dryBuffer.getReadPointer (channel);
        outputPointers[static_cast<size_t> (channel)] = buffer.getWritePointer (channel);
    }

    // The engine clears every output channel and writes monitor/playout/
    // metronome content only, exactly as it does under the standalone device
    // callback. Its input pointers reference the dry snapshot, so nothing it
    // writes can corrupt what it reads.
    engine.processPluginAudioBlock (inputPointers.data(), numChannels,
                                    outputPointers.data(), numChannels,
                                    numSamples);

    // Dry passthrough: the standalone app has no host mix to preserve, but a
    // plugin must never swallow the DAW's signal.
    const auto channelsToCopy = juce::jmin (numChannels, dryBuffer.getNumChannels());
    for (int channel = 0; channel < channelsToCopy; ++channel)
    {
        const auto* dry = dryBuffer.getReadPointer (channel);
        auto* output = buffer.getWritePointer (channel);
        juce::FloatVectorOperations::add (output, dry, numSamples);
    }
}

juce::AudioProcessorEditor* JamJarPluginAudioProcessor::createEditor()
{
    return new JamJarPluginEditor (*this);
}

void JamJarPluginAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    juce::ignoreUnused (destData);
}

void JamJarPluginAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    juce::ignoreUnused (data, sizeInBytes);
}

bool JamJarPluginAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto& mainIn = layouts.getMainInputChannelSet();
    const auto& mainOut = layouts.getMainOutputChannelSet();
    const auto stereo = juce::AudioChannelSet::stereo();

    const auto inputOk = mainIn == stereo || mainIn == juce::AudioChannelSet::disabled();
    return inputOk && mainOut == stereo;
}

} // namespace ninjam

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new ninjam::JamJarPluginAudioProcessor();
}
