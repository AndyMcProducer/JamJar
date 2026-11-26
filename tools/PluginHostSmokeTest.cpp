// Minimal headless VST3 host smoke test for JamJar.
// Loads the plugin through JUCE's headless VST3 format, calls
// prepareToPlay, streams silence+sine through processBlock, and reports
// channel counts, latency, and tail length. No editor, no audio device.
//
// Usage: JamJarPluginHostTest [path-to-JamJar.vst3]

#include <juce_audio_processors_headless/juce_audio_processors_headless.h>
#include <juce_events/juce_events.h>

#include <cmath>
#include <iostream>

using namespace juce;

int main (int argc, char* argv[])
{
    const String pluginPath = argc > 1
        ? String::fromUTF8 (argv[1])
        : "C:/Program Files/Common Files/VST3/JamJar.vst3";

    ScopedJuceInitialiser_GUI initialiser;
    auto* messageManager = MessageManager::getInstance();
    if (messageManager == nullptr)
    {
        std::cerr << "FAIL: no JUCE message manager\n";
        return 2;
    }

    VST3PluginFormatHeadless format;
    OwnedArray<PluginDescription> types;
    format.findAllTypesForFile (types, pluginPath);

    if (types.isEmpty())
    {
        std::cerr << "FAIL: no VST3 plugin types found at " << pluginPath << "\n";
        return 3;
    }

    std::cout << "Found " << types.size() << " plugin type(s) in " << pluginPath << "\n";
    for (const auto* type : types)
        std::cout << "  - " << type->name << " [" << type->pluginFormatName << "]\n";

    std::unique_ptr<AudioPluginInstance> instance;
    String creationError;
    format.createPluginInstanceAsync (*types.getFirst(), 48'000.0, 512,
        [&instance, &creationError] (std::unique_ptr<AudioPluginInstance> created,
                                     const String& error)
        {
            instance = std::move (created);
            creationError = error;
        });

    for (int waited = 0; waited < 100 && instance == nullptr && creationError.isEmpty(); ++waited)
        messageManager->runDispatchLoopUntil (50);

    if (instance == nullptr)
    {
        std::cerr << "FAIL: plugin instantiation failed: " << creationError << "\n";
        return 4;
    }

    std::cout << "Instantiated: " << instance->getName() << "\n";

    instance->enableAllBuses();
    instance->prepareToPlay (48'000.0, 512);

    std::cout << "  buses: in=" << instance->getTotalNumInputChannels()
              << " out=" << instance->getTotalNumOutputChannels() << "\n";

    const int channels = jmax (2, instance->getTotalNumOutputChannels());
    const int blockSize = 512;
    AudioBuffer<float> buffer (channels, blockSize);
    MidiBuffer midi;

    // Feed a 220 Hz sine on channel 0 plus silence elsewhere; a working
    // insert should pass it through to the output.
    double phase = 0.0;
    const double phaseStep = 2.0 * juce::MathConstants<double>::pi * 220.0 / 48'000.0;
    double peakIn = 0.0;
    double peakOut = 0.0;

    for (int block = 0; block < 2'000; ++block)
    {
        for (int ch = 0; ch < channels; ++ch)
        {
            auto* dst = buffer.getWritePointer (ch);
            for (int i = 0; i < blockSize; ++i)
            {
                const float sample = ch == 0 ? static_cast<float> (0.25 * std::sin (phase)) : 0.0f;
                dst[i] = sample;
                peakIn = jmax (peakIn, static_cast<double> (std::abs (sample)));
                phase += phaseStep;
            }
        }

        // AudioProcessor::processBlock works in place on the buffer.
        instance->processBlock (buffer, midi);
        midi.clear();

        for (int ch = 0; ch < jmin (channels, buffer.getNumChannels()); ++ch)
        {
            const auto* src = buffer.getReadPointer (ch);
            for (int i = 0; i < blockSize; ++i)
                peakOut = jmax (peakOut, static_cast<double> (std::abs (src[i])));
        }
    }

    instance->releaseResources();

    const auto latency = instance->getLatencySamples();
    const auto tail = instance->getTailLengthSeconds();

    std::cout << "Processed 2000 blocks @48kHz/512\n";
    std::cout << "  peakIn=" << peakIn << " peakOut=" << peakOut << "\n";
    std::cout << "  latencySamples=" << latency << " tailSeconds=" << tail << "\n";

    const bool passThrough = peakOut > peakIn * 0.5;
    std::cout << (passThrough ? "PASS" : "FAIL")
              << ": host audio " << (passThrough ? "passed through" : "did NOT reach the output")
              << " the plugin\n";

    return passThrough ? 0 : 5;
}
