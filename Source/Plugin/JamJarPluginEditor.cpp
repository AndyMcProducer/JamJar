#include "JamJarPluginEditor.h"

namespace ninjam
{

JamJarPluginEditor::JamJarPluginEditor (JamJarPluginAudioProcessor& p)
    : juce::AudioProcessorEditor (p),
      processor (p),
      view (processor.getEngine())
{
    setSize (1220, 780);
    setResizeLimits (960, 640, 3840, 2160);
    addAndMakeVisible (view);
    view.setBounds (getLocalBounds());
}

void JamJarPluginEditor::resized()
{
    view.setBounds (getLocalBounds());
}

} // namespace ninjam
