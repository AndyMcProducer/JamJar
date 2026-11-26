#pragma once

#include "../CompanionEngine.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>

namespace ninjam
{

// VST3/AU wrapper around the same CompanionEngine the standalone app uses.
// The host supplies audio through processBlock -> AudioEngine::processAudioBlock;
// the editor hosts the shared NativeRoomView so there is exactly one native
// UI codebase across app and plugin.
class JamJarPluginAudioProcessor final : public juce::AudioProcessor
{
public:
    JamJarPluginAudioProcessor();
    ~JamJarPluginAudioProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void processBlock (juce::AudioBuffer<float>& buffer,
                       juce::MidiBuffer& midiMessages) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "JamJar"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    double getTailLengthSeconds() const override;

    CompanionEngine& getEngine() noexcept { return engine; }

private:
    CompanionEngine engine { true };
    std::atomic<double> pluginSampleRate { 0.0 };
    std::vector<const float*> inputPointers;
    std::vector<float*> outputPointers;
    // processBlock is in-place: the engine clears the buffer while writing its
    // own output, so the host's dry signal must be copied aside first.
    juce::AudioBuffer<float> dryBuffer;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (JamJarPluginAudioProcessor)
};

} // namespace ninjam
