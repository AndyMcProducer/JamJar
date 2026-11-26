#pragma once

#include "JamJarPluginProcessor.h"

#include "../NativeRoomView.h"

#include <juce_audio_processors/juce_audio_processors.h>

namespace ninjam
{

class JamJarPluginEditor final : public juce::AudioProcessorEditor
{
public:
    explicit JamJarPluginEditor (JamJarPluginAudioProcessor& processor);
    ~JamJarPluginEditor() override = default;

    void resized() override;

private:
    JamJarPluginAudioProcessor& processor;
    NativeRoomView view;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (JamJarPluginEditor)
};

} // namespace ninjam
