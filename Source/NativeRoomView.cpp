#include "NativeRoomView.h"
#include "CountryFlags.h"

#include <juce_graphics/juce_graphics.h>
#include <juce_data_structures/juce_data_structures.h>

#include <cmath>
#include <optional>
#include <thread>

namespace ninjam
{

namespace
{

const juce::Colour bgColour     { 0xff0b1016 };
const juce::Colour panelColour  { 0xff111a24 };
const juce::Colour lineColour   { 0xff22303d };
const juce::Colour textColour   { 0xffe8eef6 };
const juce::Colour mutedColour  { 0xff7d8b99 };
const juce::Colour limeColour   { 0xffc7fa4c };
const juce::Colour amberColour  { 0xfff9bf5a };
const juce::Colour cyanColour   { 0xff88e7dc };
const juce::Colour coralColour  { 0xffff6b6b };

juce::Font uiFont (float size, bool bold = false)
{
    return juce::Font (juce::FontOptions (size, juce::Font::plain)
                           .withStyle (bold ? "Bold" : "Regular"));
}

const juce::DynamicObject* asObject (const juce::var& value)
{
    return value.getDynamicObject();
}

juce::String propString (const juce::var& object, const char* name)
{
    const auto* dyn = asObject (object);
    return dyn != nullptr ? dyn->getProperty (name).toString() : juce::String {};
}

juce::String propString (const juce::DynamicObject& object, const char* name)
{
    return object.getProperty (name).toString();
}

double propNumber (const juce::var& object, const char* name, double fallback = 0.0)
{
    const auto* dyn = asObject (object);
    if (dyn == nullptr)
        return fallback;
    const auto value = dyn->getProperty (name);
    if (! value.isInt() && ! value.isInt64() && ! value.isDouble())
        return fallback;
    const auto number = static_cast<double> (value);
    return std::isfinite (number) ? number : fallback;
}

bool propBool (const juce::var& object, const char* name, bool fallback = false)
{
    const auto* dyn = asObject (object);
    return dyn != nullptr ? static_cast<bool> (dyn->getProperty (name)) : fallback;
}

const juce::Array<juce::var>* propArray (const juce::var& object, const char* name)
{
    const auto* dyn = asObject (object);
    return dyn != nullptr ? dyn->getProperty (name).getArray() : nullptr;
}

} // namespace

// Displays one bounded JPEG snapshot letterboxed inside its bounds. The
// engine hands out immutable frames; decoding happens here on the message
// thread at UI rate, never on an audio or network thread.
class NativeRoomView::VideoTile final : public juce::Component
{
public:
    VideoTile()  { setOpaque (true); }

    void setJpeg (const std::vector<std::uint8_t>& bytes)
    {
        if (bytes.empty())
            return;
        juce::MemoryInputStream stream (bytes.data(), static_cast<int> (bytes.size()), false);
        auto decoded = juce::JPEGImageFormat().decodeImage (stream);
        if (decoded.isValid())
        {
            image = decoded;
            repaint();
        }
    }

    void clear()
    {
        if (image.isValid())
        {
            image = {};
            repaint();
        }
    }

    // The flag shown, dimmed, while there is no picture.
    void setCountry (const juce::String& code)
    {
        const auto wanted = code.trim().toUpperCase();
        if (wanted == country)
            return;
        country = wanted;
        flag.reset();
        if (const auto svg = countryFlagSvg (country.toStdString()); ! svg.empty())
            if (const auto xml = juce::parseXML (juce::String (svg)))
                flag = juce::Drawable::createFromSVG (*xml);
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff06090d));
        if (image.isValid())
        {
            auto area = getLocalBounds().toFloat().reduced (2.0f);
            const auto scale = juce::jmin (area.getWidth() / image.getWidth(),
                                           area.getHeight() / image.getHeight());
            auto size = juce::Rectangle<float> (0, 0, image.getWidth() * scale,
                                                image.getHeight() * scale)
                            .withCentre (area.getCentre());
            g.drawImage (image, size);
        }
        else
        {
            if (flag != nullptr)
            {
                // Cover the tile; the flag artwork is a 60 x 40 canvas.
                juce::Graphics::ScopedSaveState state (g);
                const auto area = getLocalBounds().toFloat();
                const auto scale = juce::jmax (area.getWidth() / 60.0f, area.getHeight() / 40.0f);
                g.reduceClipRegion (getLocalBounds());
                flag->draw (g, 0.4f, juce::AffineTransform::scale (scale)
                                         .translated (area.getCentreX() - 30.0f * scale,
                                                      area.getCentreY() - 20.0f * scale));
            }
            g.setColour (flag != nullptr ? textColour : mutedColour);
            g.setFont (uiFont (11.0f));
            g.drawFittedText ("NO VIDEO", getLocalBounds(),
                              juce::Justification::centred, 1);
        }
    }

private:
    juce::Image image;
    juce::String country;
    std::unique_ptr<juce::Drawable> flag;
};

// ---------------------------------------------------------------------------
// Peer strip
// ---------------------------------------------------------------------------

class NativeRoomView::PeerStrip final : public juce::Component,
                                        private juce::Timer
{
public:
    PeerStrip (NativeRoomView& owner, const juce::String& id)
        : peerId (id), view (owner)
    {
        cameraTile.setOpaque (true);
        addAndMakeVisible (cameraTile);
        startTimerHz (30);

        const auto styleToggle = [] (juce::TextButton& button, juce::Colour onColour)
        {
            button.setClickingTogglesState (true);
            button.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff16202b));
            button.setColour (juce::TextButton::buttonOnColourId, onColour);
            button.setColour (juce::TextButton::textColourOffId, mutedColour);
            button.setColour (juce::TextButton::textColourOnId, juce::Colour (0xff0b1016));
        };
        styleToggle (muteButton, coralColour);
        styleToggle (soloButton, amberColour);
        muteButton.setTooltip ("Mute this peer");
        soloButton.setTooltip ("Solo this peer");
        muteButton.onClick = [this]
        {
            const auto muted = muteButton.getToggleState();
            if (isSelf)
            {
                view.setMicMuted (muted);
                return;
            }
            view.recordPeerMix (peerId, makeObjectVar ({ { "muted", muted } }));
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId }, { "muted", muted } }));
        };
        soloButton.onClick = [this]
        {
            const auto solo = soloButton.getToggleState();
            view.recordPeerMix (peerId, makeObjectVar ({ { "solo", solo } }));
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId }, { "solo", solo } }));
        };
        addAndMakeVisible (muteButton);
        addAndMakeVisible (soloButton);

        fader.setSliderStyle (juce::Slider::LinearVertical);
        fader.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        fader.setRange (0.0, 200.0, 1.0);
        fader.setValue (100.0, juce::dontSendNotification);
        fader.setDoubleClickReturnValue (true, 100.0);
        fader.setTooltip ("Peer volume (double-click for 100%)");
        fader.setColour (juce::Slider::trackColourId, limeColour.withAlpha (0.55f));
        fader.setColour (juce::Slider::backgroundColourId, juce::Colour (0xff06090d));
        fader.setColour (juce::Slider::thumbColourId, textColour);
        fader.onValueChange = [this]
        {
            const auto gain = fader.getValue() / 100.0;
            view.recordPeerMix (peerId, makeObjectVar ({ { "gain", gain } }));
            repaint();
            if (fader.isMouseButtonDown())
            {
                pendingGain = gain;
                return;
            }
            pendingGain.reset();
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId }, { "gain", gain } }));
        };
        fader.onDragEnd = [this]
        {
            if (pendingGain.has_value())
            {
                view.dispatchCommand ("room.peerMix",
                                      makeObjectVar ({ { "peerId", peerId }, { "gain", *pendingGain } }));
                pendingGain.reset();
            }
        };
        addAndMakeVisible (fader);

        panSlider.setSliderStyle (juce::Slider::LinearHorizontal);
        panSlider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        panSlider.setRange (-100.0, 100.0, 1.0);
        panSlider.setValue (0.0, juce::dontSendNotification);
        panSlider.setDoubleClickReturnValue (true, 0.0);
        panSlider.setTooltip ("Peer pan (double-click to centre)");
        panSlider.setColour (juce::Slider::trackColourId, limeColour.withAlpha (0.0f));
        panSlider.setColour (juce::Slider::backgroundColourId, juce::Colour (0xff06090d));
        panSlider.setColour (juce::Slider::thumbColourId, textColour);
        panSlider.onValueChange = [this]
        {
            const auto pan = panSlider.getValue() / 100.0;
            view.recordPeerMix (peerId, makeObjectVar ({ { "pan", pan } }));
            repaint (panLabelBounds);
            if (panSlider.isMouseButtonDown())
            {
                pendingPan = pan;
                return;
            }
            pendingPan.reset();
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId }, { "pan", pan } }));
        };
        panSlider.onDragEnd = [this]
        {
            if (pendingPan.has_value())
            {
                view.dispatchCommand ("room.peerMix",
                                      makeObjectVar ({ { "peerId", peerId }, { "pan", *pendingPan } }));
                pendingPan.reset();
            }
        };
        addAndMakeVisible (panSlider);
    }

    ~PeerStrip() override { stopTimer(); }

    void timerCallback() override
    {
        // Mid-drag values go out at the strip's 30 Hz tick so the mix follows
        // the mouse without flooding the engine; this also covers track
        // clicks that never produce a drag end.
        if (pendingGain.has_value())
        {
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId }, { "gain", *pendingGain } }));
            pendingGain.reset();
        }
        if (pendingPan.has_value())
        {
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId }, { "pan", *pendingPan } }));
            pendingPan.reset();
        }

        // Meter ballistics: instant attack, ~20 dB/s release, 1.5 s peak hold.
        const auto target = levelToMeter (targetLevel);
        displayLevel = target >= displayLevel ? target : juce::jmax (target, displayLevel - 0.012f);
        if (target >= peakHold)
        {
            peakHold = target;
            peakHoldFrames = 45;
        }
        else if (peakHoldFrames > 0)
            --peakHoldFrames;
        else
            peakHold = juce::jmax (0.0f, peakHold - 0.02f);
        repaint (meterBounds);
    }

    void paint (juce::Graphics& g) override
    {
        g.setColour (panelColour);
        g.fillRoundedRectangle (getLocalBounds().toFloat(), 8.0f);
        g.setColour (isSelf ? limeColour.withAlpha (0.35f) : lineColour);
        g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (0.5f), 8.0f, 1.0f);

        // identity
        g.setColour (textColour);
        g.setFont (uiFont (12.0f, true));
        auto identity = nameBounds;
        g.drawText (displayName, identity.removeFromTop (16).withTrimmedLeft (2),
                    juce::Justification::centredLeft, true);
        auto sub = identity;
        g.setColour (mutedColour);
        g.setFont (uiFont (9.5f));
        juce::String subText = isSelf ? "YOU" : (instrument.isNotEmpty() ? instrument.toUpperCase() : "PEER");
        if (host) subText += juce::String (juce::CharPointer_UTF8 ("  \xc2\xb7  HOST"));
        if (channelCount > 2)
            subText += juce::String (juce::CharPointer_UTF8 ("  \xc2\xb7  "))
                       + juce::String (channelCount) + "CH";
        g.drawText (subText, sub.withTrimmedLeft (2), juce::Justification::centredLeft, true);

        // meter: -60..+6 dB, green to amber at -12 dB, red above -3 dB
        auto m = meterBounds.toFloat();
        g.setColour (juce::Colour (0xff06090d));
        g.fillRoundedRectangle (m, 2.0f);
        const auto fillTop = m.getBottom() - displayLevel * m.getHeight();
        const auto amberY = m.getBottom() - dbToMeter (-12.0f) * m.getHeight();
        const auto redY = m.getBottom() - dbToMeter (-3.0f) * m.getHeight();
        const auto section = [&] (float from, float to, juce::Colour colour)
        {
            const auto top = juce::jmax (from, fillTop);
            if (top < to)
            {
                g.setColour (colour);
                g.fillRect (juce::Rectangle<float> (m.getX() + 1.0f, top, m.getWidth() - 2.0f, to - top));
            }
        };
        section (amberY, m.getBottom() - 1.0f, limeColour);
        section (redY, amberY, amberColour);
        section (m.getY() + 1.0f, redY, coralColour);
        if (peakHold > 0.01f)
        {
            const auto y = m.getBottom() - peakHold * m.getHeight();
            g.setColour (peakHold > dbToMeter (-3.0f) ? coralColour : textColour.withAlpha (0.8f));
            g.fillRect (juce::Rectangle<float> (m.getX() + 1.0f, y - 1.0f, m.getWidth() - 2.0f, 2.0f));
        }
        // 0 dB tick
        g.setColour (mutedColour.withAlpha (0.6f));
        const auto zeroY = m.getBottom() - dbToMeter (0.0f) * m.getHeight();
        g.drawHorizontalLine (static_cast<int> (zeroY), m.getX() - 3.0f, m.getX());

        // pan readout beside the pan slider
        if (! isSelf)
        {
            const auto pan = juce::roundToInt (panSlider.getValue());
            g.setColour (pan == 0 ? mutedColour : textColour);
            g.setFont (uiFont (9.5f));
            g.drawText (pan == 0 ? juce::String ("C")
                                 : (pan < 0 ? "L" : "R") + juce::String (std::abs (pan)),
                        panLabelBounds, juce::Justification::centredRight, false);
        }

        // gain readout under the fader
        if (! isSelf)
        {
            g.setColour (mutedColour);
            g.setFont (uiFont (10.0f));
            g.drawText (juce::String (juce::roundToInt (fader.getValue())) + "%", gainBounds,
                        juce::Justification::centred, false);
        }
        else
        {
            g.setColour (mutedColour);
            g.setFont (uiFont (9.0f));
            g.drawFittedText ("INPUT", gainBounds, juce::Justification::centred, 1);
        }
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (8);
        // 16:9 camera, but never more than ~40% of the strip so the fader
        // keeps a usable throw when strips are wide and short.
        cameraTile.setBounds (r.removeFromTop (juce::jmin (r.getWidth() * 9 / 16,
                                                           r.getHeight() * 2 / 5)));
        r.removeFromTop (4);
        nameBounds = r.removeFromTop (32);
        r.removeFromTop (4);
        if (! isSelf)
        {
            auto panRow = r.removeFromTop (18);
            panLabelBounds = panRow.removeFromRight (30);
            panSlider.setBounds (panRow);
            r.removeFromTop (4);
        }

        gainBounds = r.removeFromBottom (16);
        auto channel = r;
        meterBounds = channel.removeFromRight (10);
        channel.removeFromRight (6);
        if (isSelf)
        {
            // Your own strip has a meter and a mic mute: no fader or solo.
            muteButton.setBounds (channel.removeFromLeft (30).removeFromTop (26));
            meterBounds = meterBounds.withX (getLocalBounds().getCentreX() - 5);
            gainBounds = gainBounds.withX (meterBounds.getCentreX() - 30).withWidth (60);
            return;
        }
        auto buttons = channel.removeFromLeft (30);
        muteButton.setBounds (buttons.removeFromTop (26));
        buttons.removeFromTop (6);
        soloButton.setBounds (buttons.removeFromTop (26));
        fader.setBounds (channel.reduced (2, 0));
        gainBounds = gainBounds.withX (fader.getX()).withWidth (fader.getWidth());
    }

    void setInfo (const juce::String& name, const juce::String& instrumentText,
                  const juce::String& country, bool isHost, bool self)
    {
        cameraTile.setCountry (country);
        const auto changed = name != displayName || instrumentText != instrument
                          || isHost != host || self != isSelf;
        displayName = name.isNotEmpty() ? name : "Peer";
        instrument = instrumentText;
        host = isHost;
        if (self != isSelf)
        {
            isSelf = self;
            muteButton.setTooltip (isSelf ? "Mute your mic: others stop hearing you" : "Mute this peer");
            soloButton.setVisible (! isSelf);
            fader.setVisible (! isSelf);
            panSlider.setVisible (! isSelf);
            resized();
        }
        if (changed)
            repaint();
    }

    void setLevel (float linearPeak) { targetLevel = juce::jmax (0.0f, linearPeak); }

    void setChannelCount (int count)
    {
        if (count != channelCount)
        {
            channelCount = count;
            repaint();
        }
    }

    void setMicMuted (bool muted) { muteButton.setToggleState (muted, juce::dontSendNotification); }

    void setMix (bool muted, bool solo)
    {
        muteButton.setToggleState (muted, juce::dontSendNotification);
        soloButton.setToggleState (solo, juce::dontSendNotification);
    }

    void setGain (double gain0to2)
    {
        if (! fader.isMouseButtonDown())
            fader.setValue (juce::jlimit (0.0, 200.0, gain0to2 * 100.0), juce::dontSendNotification);
    }

    void setPan (double panMinus1to1)
    {
        if (! panSlider.isMouseButtonDown())
            panSlider.setValue (juce::jlimit (-100.0, 100.0, panMinus1to1 * 100.0), juce::dontSendNotification);
    }

    void setCameraJpeg (const std::vector<std::uint8_t>& jpeg)
    {
        if (! jpeg.empty())
            cameraTile.setJpeg (jpeg);
    }

    VideoTile& tile() { return cameraTile; }

    const juce::String peerId;

private:
    static float dbToMeter (float db) { return juce::jlimit (0.0f, 1.0f, (db + 60.0f) / 66.0f); }
    static float levelToMeter (float linear)
    {
        return linear <= 0.000001f ? 0.0f : dbToMeter (juce::Decibels::gainToDecibels (linear, -100.0f));
    }

    NativeRoomView& view;
    VideoTile cameraTile;
    juce::TextButton muteButton { "M" };
    juce::TextButton soloButton { "S" };
    juce::Slider fader;
    std::optional<double> pendingGain;
    juce::Slider panSlider;
    std::optional<double> pendingPan;
    juce::Rectangle<int> panLabelBounds;
    juce::String displayName { "Peer" };
    juce::String instrument;
    bool host = false;
    bool isSelf = false;
    int channelCount = 0;
    float targetLevel = 0.0f;
    float displayLevel = 0.0f;
    float peakHold = 0.0f;
    int peakHoldFrames = 0;
    juce::Rectangle<int> nameBounds, meterBounds, gainBounds;

    static juce::var makeObjectVar (std::initializer_list<std::pair<const char*, juce::var>> items)
    {
        auto* object = new juce::DynamicObject();
        for (const auto& item : items)
            object->setProperty (item.first, item.second);
        return juce::var { object };
    }
};

// ---------------------------------------------------------------------------
// Interval deck: ring + beat lane + readouts, drawn natively.
// ---------------------------------------------------------------------------

class NativeRoomView::IntervalDeck final : public juce::Component
{
public:
    void paint (juce::Graphics& g) override
    {
        g.fillAll (panelColour);
        g.setColour (lineColour);
        g.drawHorizontalLine (0, 0.0f, static_cast<float> (getWidth()));

        auto r = getLocalBounds().reduced (10, 6);
        auto ringArea = r.removeFromLeft (juce::jmin (86, r.getWidth() / 4));
        auto textArea = r;

        // ring
        auto c = ringArea.toFloat().getCentre();
        const float radius = juce::jmin (ringArea.getWidth(), ringArea.getHeight()) * 0.42f;
        juce::Path ring;
        ring.addEllipse (c.x - radius, c.y - radius, radius * 2.0f, radius * 2.0f);
        g.setColour (juce::Colour (0xff0a1016));
        g.fillPath (ring);
        g.setColour (lineColour);
        g.strokePath (ring, juce::PathStrokeType (1.0f));

        // Before the room's first interval begins, the ring counts down to
        // the shared start instead of sitting frozen on beat one.
        const auto countingIn = startsInSeconds > 0.0;
        const auto arcFraction = countingIn
            ? juce::jlimit (0.0, 1.0, 1.0 - startsInSeconds / juce::jmax (startsInSeconds, countInTotalSeconds))
            : progress;
        juce::Path arc;
        arc.addArc (c.x - radius * 0.82f, c.y - radius * 0.82f,
                    radius * 1.64f, radius * 1.64f,
                    0.0f, // 12 o'clock
                    static_cast<float> (juce::MathConstants<float>::twoPi * arcFraction),
                    true); // start a new sub-path, or JUCE joins it to (0, 0)
        g.setColour (countingIn ? cyanColour : amberColour);
        g.strokePath (arc, juce::PathStrokeType (3.0f,
            juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        g.setColour (textColour);
        g.setFont (uiFont (10.0f, true));
        g.drawFittedText (countingIn ? juce::String (static_cast<int> (std::ceil (startsInSeconds)))
                                     : juce::String (currentInterval),
                          juce::Rectangle<int> ((int) (c.x - radius), (int) (c.y - radius * 0.55f),
                                                (int) (radius * 2), (int) (radius * 1.1f)),
                          juce::Justification::centred, 1);
        g.setFont (uiFont (7.5f));
        g.setColour (mutedColour);
        g.drawFittedText (countingIn ? "START" : "LOOP", juce::Rectangle<int> ((int) c.x - 20, (int) (c.y + radius * 0.15f), 40, 12),
                          juce::Justification::centred, 1);

        // beat lane: one cell per beat of the interval
        const int beats = juce::jmax (1, beatsPerInterval);
        auto lane = r.removeFromTop (14);
        const float cellW = lane.getWidth() / static_cast<float> (beats);
        for (int i = 0; i < beats; ++i)
        {
            auto cell = juce::Rectangle<float> (lane.getX() + i * cellW + 1.0f,
                                                lane.getY() + 1.0f,
                                                juce::jmax (1.0f, cellW - 2.0f),
                                                lane.getHeight() - 2.0f);
            const float beatPos = static_cast<float> (i) / static_cast<float> (beats);
            if (countingIn)
            {
                g.setColour (juce::Colour (0xff16202b));
                g.fillRect (cell);
                continue;
            }
            g.setColour (i == currentBeat ? amberColour
                                          : (beatPos < progress ? limeColour.withAlpha (0.55f)
                                                                : juce::Colour (0xff16202b)));
            g.fillRect (cell);
        }

        // readouts
        g.setFont (uiFont (10.0f, true));
        g.setColour (textColour);
        juce::String line1 = juce::String (bpm, 1) + juce::String (juce::CharPointer_UTF8 (" BPM  ·  ")) + juce::String (beatsPerInterval) + " BPI"
                             + juce::String (juce::CharPointer_UTF8 ("  ·  ")) + juce::String (intervalSeconds, 1) + "s";
        g.drawText (line1, r.removeFromTop (16).reduced (2, 0),
                    juce::Justification::centredLeft, 1);
        g.setFont (uiFont (9.0f));
        g.setColour (mutedColour);
        if (countingIn)
        {
            g.setColour (cyanColour);
            g.drawText ("Starting in " + juce::String (static_cast<int> (std::ceil (startsInSeconds)))
                            + juce::String (juce::CharPointer_UTF8 ("\xe2\x80\xa6")),
                        r.reduced (2, 0), juce::Justification::centredLeft, 1);
            return;
        }
        g.drawText ("Interval " + juce::String (currentInterval)
                        + (pendingBpm > 0.0 ? juce::String (juce::CharPointer_UTF8 ("   → next: ")) + juce::String (pendingBpm, 0)
                                              + " BPM / " + juce::String (pendingBpi) + " BPI"
                                            : ""),
                    r.reduced (2, 0), juce::Justification::centredLeft, 1);
    }

    void update (double bpmIn, int bpiIn, double intervalSecondsIn,
                 juce::int64 intervalId, double progressIn, int beatIn,
                 double pendingBpmIn, int pendingBpiIn, double startsInSecondsIn)
    {
        // Remember the longest lead seen so the count-in arc fills from the
        // moment the deck first saw this start, whatever the server lead is.
        if (startsInSecondsIn > 0.0)
            countInTotalSeconds = startsInSeconds > 0.0 ? juce::jmax (countInTotalSeconds, startsInSecondsIn)
                                                        : startsInSecondsIn;
        startsInSeconds = juce::jmax (0.0, startsInSecondsIn);
        bpm = bpmIn; beatsPerInterval = bpiIn; intervalSeconds = intervalSecondsIn;
        currentInterval = intervalId; progress = juce::jlimit (0.0, 1.0, progressIn);
        currentBeat = beatIn;
        pendingBpm = pendingBpmIn; pendingBpi = pendingBpiIn;
        repaint();
    }

private:
    double bpm = 0.0;
    int beatsPerInterval = 16;
    double intervalSeconds = 0.0;
    juce::int64 currentInterval = 0;
    double progress = 0.0;
    int currentBeat = 0;
    double pendingBpm = 0.0;
    int pendingBpi = 0;
    double startsInSeconds = 0.0;
    double countInTotalSeconds = 0.0;
};

// ---------------------------------------------------------------------------
// var helpers (peer strips use their own static builder)
// ---------------------------------------------------------------------------

namespace
{

juce::var propVar (const juce::var& object, const char* name)
{
    const auto* dyn = asObject (object);
    return dyn != nullptr ? dyn->getProperty (name) : juce::var {};
}

juce::var makeVarObject (
    const std::initializer_list<std::pair<const char*, juce::var>>& items)
{
    auto* object = new juce::DynamicObject();
    for (const auto& item : items)
        object->setProperty (item.first, item.second);
    return juce::var { object };
}

} // namespace

// ---------------------------------------------------------------------------
// Public room list model
// ---------------------------------------------------------------------------

// Small gear-shaped toggle that opens the audio settings card.
// ---------------------------------------------------------------------------
// Look and feel: compact rounded controls on the dark room palette.
// Buttons opt into the pill style with the "chip" property, and into the
// primary/danger fills with "primary"/"danger".
// ---------------------------------------------------------------------------

class NativeRoomView::RoomLookAndFeel final : public juce::LookAndFeel_V4
{
public:
    static constexpr float corner = 7.0f;
    static constexpr float controlFont = 13.0f;

    RoomLookAndFeel()
    {
        const juce::Colour fieldColour { 0xff0e161f };
        setColour (juce::TextEditor::backgroundColourId, fieldColour);
        setColour (juce::TextEditor::textColourId, textColour);
        setColour (juce::TextEditor::highlightColourId, limeColour.withAlpha (0.25f));
        setColour (juce::TextEditor::highlightedTextColourId, textColour);
        setColour (juce::CaretComponent::caretColourId, limeColour);
        setColour (juce::TextEditor::outlineColourId, lineColour);
        setColour (juce::TextEditor::focusedOutlineColourId, limeColour.withAlpha (0.7f));
        setColour (juce::ComboBox::backgroundColourId, fieldColour);
        setColour (juce::ComboBox::textColourId, textColour);
        setColour (juce::ComboBox::outlineColourId, lineColour);
        setColour (juce::ComboBox::arrowColourId, mutedColour);
        setColour (juce::ComboBox::focusedOutlineColourId, limeColour.withAlpha (0.7f));
        setColour (juce::PopupMenu::backgroundColourId, panelColour);
        setColour (juce::PopupMenu::textColourId, textColour);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, limeColour.withAlpha (0.16f));
        setColour (juce::PopupMenu::highlightedTextColourId, limeColour);
        setColour (juce::TextButton::buttonColourId, fieldColour);
        setColour (juce::TextButton::textColourOffId, textColour);
        setColour (juce::ToggleButton::textColourId, textColour);
        setColour (juce::ToggleButton::tickColourId, limeColour);
        setColour (juce::ToggleButton::tickDisabledColourId, mutedColour);
        setColour (juce::TooltipWindow::backgroundColourId, panelColour);
        setColour (juce::TooltipWindow::textColourId, textColour);
        setColour (juce::TooltipWindow::outlineColourId, lineColour);
    }

    void fillTextEditorBackground (juce::Graphics& g, int width, int height, juce::TextEditor& editor) override
    {
        g.setColour (editor.findColour (juce::TextEditor::backgroundColourId));
        g.fillRoundedRectangle (juce::Rectangle<float> ((float) width, (float) height).reduced (0.5f), corner);
    }

    void drawTextEditorOutline (juce::Graphics& g, int width, int height, juce::TextEditor& editor) override
    {
        if (! editor.isEnabled() || editor.isReadOnly())
            return;
        const auto focused = editor.hasKeyboardFocus (true);
        g.setColour (editor.findColour (focused ? juce::TextEditor::focusedOutlineColourId
                                                : juce::TextEditor::outlineColourId));
        g.drawRoundedRectangle (juce::Rectangle<float> ((float) width, (float) height).reduced (0.5f),
                                corner, focused ? 1.4f : 1.0f);
    }

    void drawComboBox (juce::Graphics& g, int width, int height, bool,
                       int, int, int, int, juce::ComboBox& box) override
    {
        const auto bounds = juce::Rectangle<float> ((float) width, (float) height).reduced (0.5f);
        g.setColour (box.findColour (juce::ComboBox::backgroundColourId));
        g.fillRoundedRectangle (bounds, corner);
        const auto hot = box.hasKeyboardFocus (true) || box.isPopupActive();
        g.setColour (hot ? box.findColour (juce::ComboBox::focusedOutlineColourId)
                         : box.isMouseOver (true) ? lineColour.brighter (0.35f)
                                                  : box.findColour (juce::ComboBox::outlineColourId));
        g.drawRoundedRectangle (bounds, corner, 1.0f);

        // Small chevron, vertically centred.
        const auto cx = (float) width - 14.0f;
        const auto cy = (float) height * 0.5f;
        juce::Path chevron;
        chevron.startNewSubPath (cx - 4.0f, cy - 2.0f);
        chevron.lineTo (cx, cy + 2.0f);
        chevron.lineTo (cx + 4.0f, cy - 2.0f);
        g.setColour (box.findColour (juce::ComboBox::arrowColourId));
        g.strokePath (chevron, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved,
                                                     juce::PathStrokeType::rounded));
    }

    juce::Font getComboBoxFont (juce::ComboBox&) override { return uiFont (controlFont); }
    juce::Font getPopupMenuFont() override { return uiFont (controlFont); }

    void positionComboBoxText (juce::ComboBox& box, juce::Label& label) override
    {
        label.setBounds (4, 0, box.getWidth() - 28, box.getHeight());
        label.setFont (getComboBoxFont (box));
        label.setJustificationType (juce::Justification::centredLeft);
    }

    juce::Font getTextButtonFont (juce::TextButton&, int) override { return uiFont (controlFont, true); }

    void drawButtonBackground (juce::Graphics& g, juce::Button& button, const juce::Colour&,
                               bool over, bool down) override
    {
        const auto bounds = button.getLocalBounds().toFloat().reduced (0.5f);
        const auto& props = button.getProperties();
        if (props.getWithDefault ("primary", false))
        {
            auto fill = limeColour;
            if (down)
                fill = fill.darker (0.2f);
            else if (over)
                fill = fill.brighter (0.15f);
            g.setColour (fill);
            g.fillRoundedRectangle (bounds, corner);
            return;
        }

        if (button.getToggleState())
        {
            g.setColour (limeColour.withAlpha (down ? 0.26f : 0.16f));
            g.fillRoundedRectangle (bounds, corner);
            g.setColour (limeColour.withAlpha (0.75f));
            g.drawRoundedRectangle (bounds, corner, 1.0f);
            return;
        }

        const auto danger = static_cast<bool> (props.getWithDefault ("danger", false));
        const auto accent = danger ? coralColour : lineColour.brighter (0.35f);
        g.setColour (danger ? coralColour.withAlpha (down ? 0.28f : over ? 0.2f : 0.12f)
                            : juce::Colour { 0xff0e161f }.brighter (down ? 0.12f : over ? 0.07f : 0.0f));
        g.fillRoundedRectangle (bounds, corner);
        g.setColour (over || danger ? accent : lineColour);
        g.drawRoundedRectangle (bounds, corner, 1.0f);
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& button, bool, bool) override
    {
        const auto& props = button.getProperties();
        const auto colour = props.getWithDefault ("primary", false) ? bgColour
                          : props.getWithDefault ("danger", false) ? coralColour
                          : button.getToggleState() ? limeColour
                          : button.findColour (juce::TextButton::textColourOffId);
        g.setColour (colour.withMultipliedAlpha (button.isEnabled() ? 1.0f : 0.5f));
        g.setFont (getTextButtonFont (button, button.getHeight()));
        g.drawFittedText (button.getButtonText(), button.getLocalBounds().reduced (6, 0),
                          juce::Justification::centred, 1);
    }

    void drawToggleButton (juce::Graphics& g, juce::ToggleButton& button,
                           bool over, bool down) override
    {
        if (! static_cast<bool> (button.getProperties().getWithDefault ("chip", false)))
        {
            juce::LookAndFeel_V4::drawToggleButton (g, button, over, down);
            return;
        }

        const auto on = button.getToggleState();
        const auto bounds = button.getLocalBounds().toFloat().reduced (0.5f);
        const auto leftRound = ! button.isConnectedOnLeft();
        const auto rightRound = ! button.isConnectedOnRight();
        juce::Path shape;
        shape.addRoundedRectangle (bounds.getX(), bounds.getY(), bounds.getWidth(), bounds.getHeight(),
                                   corner, corner, leftRound, rightRound, leftRound, rightRound);

        g.setColour (on ? limeColour.withAlpha (down ? 0.26f : 0.16f)
                        : juce::Colour { 0xff0e161f }.brighter (over ? 0.07f : 0.0f));
        g.fillPath (shape);
        g.setColour (on ? limeColour.withAlpha (0.75f) : over ? lineColour.brighter (0.35f) : lineColour);
        g.strokePath (shape, juce::PathStrokeType (1.0f));

        g.setColour (on ? limeColour : (over ? textColour : mutedColour));
        g.setFont (uiFont (12.5f, on));
        g.drawFittedText (button.getButtonText(), button.getLocalBounds().reduced (6, 0),
                          juce::Justification::centred, 1);
    }
};

// ---------------------------------------------------------------------------
// Pop-out video wall: the stage video in its own resizable window. Closing
// only hides it, so the main view's "Video wall" button can bring it back.
// ---------------------------------------------------------------------------

class NativeRoomView::VideoWallWindow final : public juce::DocumentWindow
{
public:
    VideoWallWindow (juce::Component& content, std::function<void()> onClosed,
                     const juce::String& title = "JamJar - Video wall")
        : juce::DocumentWindow (title, bgColour,
                                juce::DocumentWindow::allButtons),
          closed (std::move (onClosed))
    {
        setUsingNativeTitleBar (true);
        setContentNonOwned (&content, false);
        setResizable (true, false);
        setResizeLimits (320, 180, 8192, 8192);
        centreWithSize (960, 540);
    }

    void closeButtonPressed() override
    {
        setVisible (false);
        if (closed)
            closed();
    }

private:
    std::function<void()> closed;
};

// ---------------------------------------------------------------------------
// Vertical divider between the centre and the chat rail: a thin line that
// lights up on hover and drags to resize the rail.
// ---------------------------------------------------------------------------

class NativeRoomView::RailDivider final : public juce::Component
{
public:
    std::function<void (int deltaX)> onDrag;
    std::function<void()> onDragEnd;

    RailDivider()
    {
        setMouseCursor (juce::MouseCursor::LeftRightResizeCursor);
        setRepaintsOnMouseActivity (true);
    }

    void paint (juce::Graphics& g) override
    {
        const auto active = isMouseOverOrDragging();
        const auto x = (float) getWidth() * 0.5f;
        g.setColour (active ? limeColour.withAlpha (0.8f) : lineColour);
        g.fillRect (juce::Rectangle<float> (x - (active ? 1.0f : 0.5f), 4.0f,
                                            active ? 2.0f : 1.0f, (float) getHeight() - 8.0f));
        // Grip dots in the middle.
        g.setColour (active ? limeColour : mutedColour.withAlpha (0.6f));
        for (int i = -1; i <= 1; ++i)
            g.fillEllipse (x - 1.5f, (float) getHeight() * 0.5f + (float) i * 7.0f - 1.5f, 3.0f, 3.0f);
    }

    void mouseDown (const juce::MouseEvent& event) override
    {
        lastScreenX = event.getScreenX();
    }

    void mouseDrag (const juce::MouseEvent& event) override
    {
        const auto delta = event.getScreenX() - lastScreenX;
        lastScreenX = event.getScreenX();
        if (delta != 0 && onDrag)
            onDrag (delta);
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        if (onDragEnd)
            onDragEnd();
    }

private:
    int lastScreenX = 0;
};

class NativeRoomView::CogButton final : public juce::Button
{
public:
    CogButton() : juce::Button ("Audio settings")
    {
        setTooltip ("Audio settings");
        setClickingTogglesState (false);
    }

    void paintButton (juce::Graphics& g, bool isOver, bool isDown) override
    {
        auto area = getLocalBounds().toFloat().reduced (1.0f);
        g.setColour (isDown ? panelColour.brighter (0.1f) : panelColour);
        g.fillRoundedRectangle (area, 6.0f);
        g.setColour (getToggleState() ? limeColour : lineColour);
        g.drawRoundedRectangle (area.reduced (0.5f), 6.0f, 1.0f);

        const auto centre = area.getCentre();
        const auto outer = juce::jmin (area.getWidth(), area.getHeight()) * 0.32f;
        const auto inner = outer * 0.72f;
        constexpr int teeth = 8;
        juce::Path gear;
        for (int i = 0; i < teeth * 4; ++i)
        {
            // Each tooth is four points: two on the tip, two at the root.
            const auto angle = juce::MathConstants<float>::twoPi * static_cast<float> (i)
                             / static_cast<float> (teeth * 4);
            const auto radius = (i % 4 == 1 || i % 4 == 2) ? outer : inner;
            const auto point = centre + juce::Point<float> (std::sin (angle), -std::cos (angle)) * radius;
            if (i == 0)
                gear.startNewSubPath (point);
            else
                gear.lineTo (point);
        }
        gear.closeSubPath();
        gear.addEllipse (juce::Rectangle<float> (outer * 0.7f, outer * 0.7f).withCentre (centre));
        gear.setUsingNonZeroWinding (false);

        const auto active = getToggleState() || isOver;
        g.setColour (active ? limeColour : textColour.withAlpha (0.85f));
        g.fillPath (gear);
    }
};

// Floating card that hosts the audio driver/device/channel pickers. The
// combo boxes stay members of NativeRoomView (their catalog and dispatch
// logic lives there); this component only frames and lays them out.
class NativeRoomView::AudioSettingsPanel final : public juce::Component
{
public:
    explicit AudioSettingsPanel (NativeRoomView& ownerIn) : owner (ownerIn)
    {
        title.setText ("Audio settings", juce::dontSendNotification);
        title.setFont (uiFont (15.0f, true));
        title.setColour (juce::Label::textColourId, textColour);
        addAndMakeVisible (title);

        closeButton.onClick = [this] { owner.setAudioSettingsVisible (false); };
        addAndMakeVisible (closeButton);

        for (auto* label : { &driverLabel, &inputLabel, &outputLabel,
                             &inputChannelsLabel, &outputChannelsLabel, &bufferSizeLabel })
        {
            label->setFont (uiFont (11.0f, true));
            label->setColour (juce::Label::textColourId, mutedColour);
            addAndMakeVisible (*label);
        }
        driverLabel.setText ("DRIVER", juce::dontSendNotification);
        outputLabel.setText ("OUTPUT DEVICE", juce::dontSendNotification);
        inputChannelsLabel.setText ("INPUT CHANNELS", juce::dontSendNotification);
        outputChannelsLabel.setText ("OUTPUT CHANNELS", juce::dontSendNotification);
        bufferSizeLabel.setText ("BUFFER SIZE", juce::dontSendNotification);

        for (auto* box : { &owner.audioTypeBox, &owner.audioInputBox, &owner.audioOutputBox,
                           &owner.audioInputChannelsBox, &owner.audioOutputChannelsBox,
                           &owner.audioBufferSizeBox })
            addAndMakeVisible (*box);
        addChildComponent (owner.audioControlPanelButton);
    }

    int preferredHeight() const
    {
        const auto rows = owner.audioTypeHasSeparateIO ? 6 : 5;
        return 52 + rows * rowHeight + 12 + (owner.audioControlPanelButton.isVisible() ? 40 : 0);
    }

    void refreshRows()
    {
        // ASIO and similar drivers expose one full-duplex device: show a
        // single "Device" picker instead of mirrored input/output menus.
        const auto separate = owner.audioTypeHasSeparateIO;
        inputLabel.setText (separate ? "INPUT DEVICE" : "DEVICE", juce::dontSendNotification);
        outputLabel.setVisible (separate);
        owner.audioOutputBox.setVisible (separate);
        resized();
    }

    void paint (juce::Graphics& g) override
    {
        auto area = getLocalBounds().toFloat();
        g.setColour (juce::Colours::black.withAlpha (0.35f));
        g.fillRoundedRectangle (area.translated (0.0f, 3.0f), 10.0f);
        area = area.reduced (0.0f, 0.0f).withTrimmedBottom (3.0f);
        g.setColour (panelColour);
        g.fillRoundedRectangle (area, 10.0f);
        g.setColour (lineColour);
        g.drawRoundedRectangle (area.reduced (0.5f), 10.0f, 1.0f);
    }

    void resized() override
    {
        auto area = getLocalBounds().withTrimmedBottom (3).reduced (14, 10);
        auto header = area.removeFromTop (30);
        closeButton.setBounds (header.removeFromRight (56).reduced (0, 2));
        title.setBounds (header);
        area.removeFromTop (8);

        const auto place = [&] (juce::Label& label, juce::ComboBox& box)
        {
            if (! box.isVisible())
                return;
            auto row = area.removeFromTop (rowHeight);
            label.setBounds (row.removeFromTop (16));
            box.setBounds (row.removeFromTop (28));
        };
        place (driverLabel, owner.audioTypeBox);
        place (inputLabel, owner.audioInputBox);
        place (outputLabel, owner.audioOutputBox);
        place (inputChannelsLabel, owner.audioInputChannelsBox);
        place (outputChannelsLabel, owner.audioOutputChannelsBox);
        place (bufferSizeLabel, owner.audioBufferSizeBox);
        if (owner.audioControlPanelButton.isVisible())
            owner.audioControlPanelButton.setBounds (area.removeFromTop (34).withTrimmedTop (4));
    }

private:
    static constexpr int rowHeight = 52;
    NativeRoomView& owner;
    juce::Label title;
    juce::TextButton closeButton { "Done" };
    juce::Label driverLabel, inputLabel, outputLabel, inputChannelsLabel, outputChannelsLabel, bufferSizeLabel;
};

class NativeRoomView::RoomListModel final : public juce::ListBoxModel
{
public:
    explicit RoomListModel (NativeRoomView& owner) : view (owner) {}

    int getNumRows() override { return static_cast<int> (rooms.size()); }

    void paintListBoxItem (int rowNumber, juce::Graphics& g,
                           int width, int height, bool isSelected) override
    {
        if (rowNumber < 0 || rowNumber >= rooms.size())
            return;

        const auto& room = rooms.getReference (rowNumber);
        g.fillAll (isSelected ? limeColour.withAlpha (0.12f)
                              : (rowNumber % 2 == 0 ? juce::Colours::transparentBlack
                                                   : panelColour));

        auto r = juce::Rectangle<int> (8, 4, width - 16, height - 8);
        g.setColour (textColour);
        g.setFont (uiFont (13.0f, true));
        // "displayName" is an optional friendly heading (e.g. a Jamulus
        // server name); "roomId" stays the address used to join.
        auto roomName = propString (room, "displayName");
        if (roomName.isEmpty()) roomName = propString (room, "roomId");
        if (roomName.isEmpty()) roomName = propString (room, "room");
        if (roomName.isEmpty()) roomName = propString (room, "id");
        if (roomName.isEmpty()) roomName = propString (room, "name");
        auto headingRow = r.removeFromTop (18);
        if ((room.getDynamicObject() != nullptr && room.getDynamicObject()->hasProperty ("pingMs")))
        {
            // Ping column, coloured like the official Jamulus client.
            const auto pingMs = propNumber (room, "pingMs", -1.0);
            auto pingArea = headingRow.removeFromRight (52);
            g.setFont (uiFont (11.0f, true));
            if (pingMs < 0.0)
            {
                g.setColour (mutedColour);
                g.drawText (juce::String (juce::CharPointer_UTF8 ("–")), pingArea,
                            juce::Justification::centredRight, 1);
            }
            else
            {
                g.setColour (pingMs < 40.0 ? juce::Colour (0xff4caf50)
                             : pingMs < 80.0 ? juce::Colour (0xffd4b62c)
                                             : juce::Colour (0xffe0574f));
                g.drawText (juce::String (juce::roundToInt (pingMs)) + " ms", pingArea,
                            juce::Justification::centredRight, 1);
            }
            g.setColour (textColour);
            g.setFont (uiFont (13.0f, true));
        }
        g.drawText (roomName, headingRow, juce::Justification::centredLeft, 1);

        if ((room.getDynamicObject() != nullptr && room.getDynamicObject()->hasProperty ("detail")))
        {
            g.setFont (uiFont (10.0f));
            g.setColour (mutedColour);
            g.drawText (propString (room, "detail"), r, juce::Justification::centredLeft, 1);
            return;
        }

        g.setFont (uiFont (10.0f));
        g.setColour (mutedColour);
        auto modeLabel = propString (room, "mode");
        if (modeLabel == "sonobus") modeLabel = "AOO / OPUS";
        if (modeLabel == "ninjam") modeLabel = "NINJAM / OGG VORBIS";
        if (modeLabel == "jamulus") modeLabel = "JAMULUS / OPUS";
        juce::String detail = propString (room, "kind") + juce::String (juce::CharPointer_UTF8 ("  ·  "))
                            + modeLabel;
        const auto peers = propNumber (room, "peerCount",
                                       propNumber (room, "peers", -1.0));
        if (peers >= 0.0)
            detail += juce::String (juce::CharPointer_UTF8 ("  ·  ")) + juce::String (static_cast<int> (peers)) + " peer"
                    + (peers == 1.0 ? "" : "s");
        const auto bpm = propNumber (room, "bpm", 0.0);
        const auto bpi = propNumber (room, "bpi", 0.0);
        if (bpm > 0.0)
            detail += juce::String (juce::CharPointer_UTF8 ("  ·  ")) + juce::String (bpm, 0) + " bpm"
                    + (bpi > 0.0 ? " / " + juce::String (bpi, 0) + " bpi" : "");
        const auto title = propString (room, "title");
        if (title.isNotEmpty())
            detail += juce::String (juce::CharPointer_UTF8 ("  —  ")) + title;
        g.drawText (detail, r, juce::Justification::centredLeft, 1);
    }

    void listBoxItemClicked (int rowNumber, const juce::MouseEvent&) override
    {
        if (rowNumber < 0 || rowNumber >= rooms.size())
            return;
        const auto& room = rooms.getReference (rowNumber);
        auto id = propString (room, "roomId");
        if (id.isEmpty()) id = propString (room, "room");
        if (id.isEmpty()) id = propString (room, "id");
        if (id.isEmpty()) id = propString (room, "name");
        if (id.isEmpty()) return;
        view.joinListedRoom (id, propString (room, "kind"), propString (room, "mode"));
    }

    juce::Array<juce::var> rooms;

private:
    NativeRoomView& view;
};

// ---------------------------------------------------------------------------
// NativeRoomView
// ---------------------------------------------------------------------------

namespace
{

const char* const kCountries[] = {
    "US — United States", "GB — United Kingdom", "CA — Canada", "AU — Australia",
    "DE — Germany", "FR — France", "NL — Netherlands", "BE — Belgium",
    "SE — Sweden", "NO — Norway", "DK — Denmark", "FI — Finland",
    "IE — Ireland", "ES — Spain", "PT — Portugal", "IT — Italy",
    "CH — Switzerland", "AT — Austria", "PL — Poland", "CZ — Czechia",
    "JP — Japan", "KR — South Korea", "CN — China", "TW — Taiwan",
    "HK — Hong Kong", "SG — Singapore", "IN — India", "ID — Indonesia",
    "MY — Malaysia", "TH — Thailand", "PH — Philippines", "VN — Vietnam",
    "NZ — New Zealand", "BR — Brazil", "AR — Argentina", "MX — Mexico",
    "CL — Chile", "CO — Colombia", "PE — Peru", "ZA — South Africa",
    "NG — Nigeria", "EG — Egypt", "IL — Israel", "TR — Turkey",
    "RU — Russia", "UA — Ukraine", "IS — Iceland", "GR — Greece"
};

// Labels read "GR - Greece" (with a long dash): the code is everything before
// the first space.
juce::String countryCodeFromLabel (const juce::String& label)
{
    const auto code = label.upToFirstOccurrenceOf (" ", false, false).toUpperCase();
    return code.length() == 2 ? code : juce::String();
}

// The first entry clears the choice.
const char* const kNoInstrument = "No instrument";
const char* const kInstruments[] = {
    "Vocals", "Guitar", "Bass", "Keys", "Piano", "Synth", "Organ", "Drums", "Percussion",
    "Violin", "Viola", "Cello", "Flute", "Clarinet", "Saxophone", "Trumpet", "Trombone",
    "Harp", "Harmonica", "Banjo", "Mandolin", "Ukulele", "Accordion", "Theremin", "Turntables"
};

juce::String instrumentFromBox (const juce::ComboBox& box)
{
    return box.getSelectedId() <= 1 ? juce::String() : box.getText().trim();
}

// Well-known public NINJAM servers, shown instantly while the live list
// (autosong.ninjam.com/serverlist.php — the same feed the official client
// uses) is fetched in the background. users/bpm/bpi are approximations used
// only until the live list arrives.
struct NinjamFallbackServer
{
    const char* addr;
    int users;
    int bpm;
    int bpi;
};

const NinjamFallbackServer kNinjamFallbackServers[] = {
    { "ninbot.com:2049", 1, 90, 12 },
    { "ninbot.com:2050", 1, 110, 16 },
    { "ninbot.com:2051", 2, 90, 16 },
    { "ninbot.com:2052", 1, 130, 32 },
    { "ninbot.com:2053", 5, 100, 16 },
    { "ninbot.com:2054", 1, 120, 16 },
    { "ninjamer.com:2049", 1, 120, 16 },
    { "ninjamer.com:2050", 1, 140, 16 },
    { "ninjamer.com:2051", 1, 110, 12 },
    { "ninjamer.com:2052", 1, 110, 8 },
    { "mutantlab.com:2049", 0, 110, 16 },
    { "musicorner.redirectme.net:2050", 0, 120, 16 },
    { "ninbot.rootsociety.nl:8001", 1, 120, 32 },
    { "ninjam.bot.nu:2049", 0, 140, 16 },
    { "getaroom-na.ninjam.com:2049", 0, 0, 0 }
};

// Jamulus genre directories, in the official client's dropdown order.
// Source: upstream jamulussoftware/jamulus src/global.h (DEFAULT_SERVER_ADDRESS
// and DIR_ADDR_*). "Any Genre 3" was replaced by "Any Genre Asia" upstream.
struct JamulusDirectory
{
    const char* label;
    const char* address;
};

const JamulusDirectory kJamulusDirectories[] = {
    { "Any Genre 1",             "anygenre1.jamulus.app:22124" },
    { "Any Genre 2",             "anygenre2.jamulus.app:22224" },
    { "Any Genre Asia",          "asia.jamulus.app:22624" },
    { "Genre Rock",              "rock.jamulus.app:22424" },
    { "Genre Jazz",              "jazz.jamulus.app:22324" },
    { "Genre Classical/Folk",    "classical.jamulus.app:22524" },
    { "Genre Choral/Barbershop", "choral.jamulus.app:22724" }
};

} // namespace

NativeRoomView::NativeRoomView (CompanionEngine& engineRef)
    : engine (engineRef)
{
    setOpaque (true);

    // Share the engine's settings store. A second PropertiesFile on the same
    // path would overwrite the engine's values, and the engine would undo ours.
    profileSettings = engine.getUserPreferences();
    jassert (profileSettings != nullptr);

    lookAndFeel = std::make_unique<RoomLookAndFeel>();
    setLookAndFeel (lookAndFeel.get());

    // --- top bar ---
    for (auto* editor : { &profileName, &roomId, &chatInput })
    {
        editor->setFont (uiFont (RoomLookAndFeel::controlFont));
        editor->setJustification (juce::Justification::centredLeft);
        editor->setIndents (10, 0);
    }
    for (auto* chip : { &intervalModeButton, &realtimeModeButton, &hangoutButton, &sonobusButton, &ninjamButton, &jamulusButton, &listedButton })
        chip->getProperties().set ("chip", true);
    // Interval/Realtime read as one segmented control.
    intervalModeButton.setConnectedEdges (juce::Button::ConnectedOnRight);
    realtimeModeButton.setConnectedEdges (juce::Button::ConnectedOnLeft);
    joinButton.getProperties().set ("primary", true);
    profileName.setTextToShowWhenEmpty ("Display name", mutedColour);
    profileName.setText (profileSettings->getValue ("profile.name"));
    profileCountry.setTextWhenNothingSelected ("Country");
    for (const auto* country : kCountries)
        profileCountry.addItem (juce::CharPointer_UTF8 (country), profileCountry.getNumItems() + 1);
    const auto savedCountry = profileSettings->getValue ("profile.country");
    for (int i = 1; i <= profileCountry.getNumItems(); ++i)
        if (countryCodeFromLabel (profileCountry.getItemText (i - 1)) == savedCountry)
            profileCountry.setSelectedId (i, juce::dontSendNotification);
    profileInstrument.setTextWhenNothingSelected ("Instrument");
    profileInstrument.addItem (kNoInstrument, 1);
    for (const auto* instrument : kInstruments)
        profileInstrument.addItem (instrument, profileInstrument.getNumItems() + 1);
    if (const auto saved = profileSettings->getValue ("profile.instrument").trim(); saved.isNotEmpty())
    {
        int savedId = 0;
        for (int i = 2; i <= profileInstrument.getNumItems(); ++i)
            if (profileInstrument.getItemText (i - 1).equalsIgnoreCase (saved))
                savedId = i;
        if (savedId == 0)
        {
            // Typed in before this was a list: keep it as a choice.
            savedId = profileInstrument.getNumItems() + 1;
            profileInstrument.addItem (saved, savedId);
        }
        profileInstrument.setSelectedId (savedId, juce::dontSendNotification);
    }
    roomId.setTextToShowWhenEmpty ("room-id", mutedColour);
    roomId.setInputRestrictions (64, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-");
    intervalModeButton.setClickingTogglesState (true);
    realtimeModeButton.setClickingTogglesState (true);
    intervalModeButton.setToggleState (true, juce::dontSendNotification);
    intervalModeButton.onClick = [this]
    {
        intervalModeButton.setToggleState (true, juce::dontSendNotification);
        realtimeModeButton.setToggleState (false, juce::dontSendNotification);
        sonobusButton.setToggleState (false, juce::dontSendNotification);
        ninjamButton.setToggleState (false, juce::dontSendNotification);
        jamulusButton.setToggleState (false, juce::dontSendNotification);
        // Hangouts are realtime-only, so choosing Interval ends hangout mode.
        hangoutButton.setToggleState (false, juce::dontSendNotification);
        roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
        refreshRoomListForMode();
    };
    realtimeModeButton.onClick = [this]
    {
        realtimeModeButton.setToggleState (true, juce::dontSendNotification);
        intervalModeButton.setToggleState (false, juce::dontSendNotification);
        sonobusButton.setToggleState (false, juce::dontSendNotification);
        ninjamButton.setToggleState (false, juce::dontSendNotification);
        jamulusButton.setToggleState (false, juce::dontSendNotification);
        // Hangouts run realtime, so a hangout stays selected here.
        roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
        refreshRoomListForMode();
    };
    hangoutButton.setClickingTogglesState (true);
    hangoutButton.setTooltip ("Hangout rooms always run realtime with a shared stream stage");
    hangoutButton.onClick = [this]
    {
        if (hangoutButton.getToggleState())
        {
            // The signalling service pairs hangout rooms with realtime mode.
            realtimeModeButton.setToggleState (true, juce::dontSendNotification);
            intervalModeButton.setToggleState (false, juce::dontSendNotification);
            sonobusButton.setToggleState (false, juce::dontSendNotification);
            ninjamButton.setToggleState (false, juce::dontSendNotification);
        jamulusButton.setToggleState (false, juce::dontSendNotification);
            roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
        }
        refreshRoomListForMode();
    };
    sonobusButton.setClickingTogglesState (true);
    sonobusButton.setTooltip ("Join a Sonobus group over AOO/Opus; Join with an empty room browses public groups");
    sonobusButton.onClick = [this]
    {
        if (sonobusButton.getToggleState())
        {
            intervalModeButton.setToggleState (false, juce::dontSendNotification);
            realtimeModeButton.setToggleState (false, juce::dontSendNotification);
            hangoutButton.setToggleState (false, juce::dontSendNotification);
            ninjamButton.setToggleState (false, juce::dontSendNotification);
        jamulusButton.setToggleState (false, juce::dontSendNotification);
            roomsHeading.setText ("SONOBUS GROUPS", juce::dontSendNotification);
        }
        else
        {
            roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
        }
        refreshRoomListForMode();
    };
    ninjamButton.setClickingTogglesState (true);
    ninjamButton.setTooltip ("Join a NINJAM server over the interval protocol (TCP + Ogg Vorbis); the room field takes host or host:port");
    ninjamButton.onClick = [this]
    {
        if (ninjamButton.getToggleState())
        {
            intervalModeButton.setToggleState (false, juce::dontSendNotification);
            realtimeModeButton.setToggleState (false, juce::dontSendNotification);
            hangoutButton.setToggleState (false, juce::dontSendNotification);
            sonobusButton.setToggleState (false, juce::dontSendNotification);
            jamulusButton.setToggleState (false, juce::dontSendNotification);
            roomsHeading.setText ("NINJAM SERVERS", juce::dontSendNotification);
        }
        else
        {
            roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
        }
        refreshRoomListForMode();
    };
    jamulusButton.setClickingTogglesState (true);
    jamulusButton.setTooltip ("Join a Jamulus server over UDP/Opus; Join with an empty room browses the public server directory");
    jamulusButton.onClick = [this]
    {
        if (jamulusButton.getToggleState())
        {
            intervalModeButton.setToggleState (false, juce::dontSendNotification);
            realtimeModeButton.setToggleState (false, juce::dontSendNotification);
            hangoutButton.setToggleState (false, juce::dontSendNotification);
            sonobusButton.setToggleState (false, juce::dontSendNotification);
            ninjamButton.setToggleState (false, juce::dontSendNotification);
            roomsHeading.setText ("JAMULUS SERVERS", juce::dontSendNotification);
        }
        else
        {
            roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
        }
        refreshRoomListForMode();
    };
    listedButton.setClickingTogglesState (true);
    listedButton.setToggleState (true, juce::dontSendNotification);
    listedButton.setTooltip ("List this room in the public directory");
    joinButton.onClick = [this] { joinOrLeave(); };
    settingsButton = std::make_unique<CogButton>();
    settingsButton->onClick = [this]
    {
        setAudioSettingsVisible (audioSettingsPanel == nullptr || ! audioSettingsPanel->isVisible());
    };
    addAndMakeVisible (*settingsButton);
    helpButton.setTooltip ("About JamJar: version " JAMJAR_VERSION_STRING);
    helpButton.onClick = [this] { showAbout(); };
    addAndMakeVisible (helpButton);
    statusLabel.setColour (juce::Label::textColourId, mutedColour);
    statusLabel.setFont (uiFont (11.0f));
    statusLabel.setJustificationType (juce::Justification::centredRight);

    for (auto* c : { static_cast<juce::Component*> (&profileName),
                     static_cast<juce::Component*> (&profileCountry),
                     static_cast<juce::Component*> (&profileInstrument),
                     static_cast<juce::Component*> (&roomId),
                     static_cast<juce::Component*> (&intervalModeButton),
                     static_cast<juce::Component*> (&realtimeModeButton),
                     static_cast<juce::Component*> (&hangoutButton),
                     static_cast<juce::Component*> (&sonobusButton),
                     static_cast<juce::Component*> (&ninjamButton),
                     static_cast<juce::Component*> (&jamulusButton),
                     static_cast<juce::Component*> (&listedButton),
                     static_cast<juce::Component*> (&joinButton),
                     static_cast<juce::Component*> (&statusLabel) })
        addAndMakeVisible (*c);

    // In a narrow window the mode chips run under the action buttons.
    settingsButton->toFront (false);
    helpButton.toFront (false);

    profileName.onTextChange = [this] { persistProfileFields(); };
    profileCountry.onChange = [this] { persistProfileFields(); };
    profileInstrument.onChange = [this] { persistProfileFields(); };

    // --- left rail ---
    roomListModel = std::make_unique<RoomListModel> (*this);
    publicRoomList.setModel (roomListModel.get());
    publicRoomList.setRowHeight (46);
    publicRoomList.setColour (juce::ListBox::backgroundColourId, juce::Colours::transparentBlack);
    publicRoomList.setColour (juce::ListBox::outlineColourId, lineColour);
    refreshRoomsButton.onClick = [this]
    {
        // Refresh the list the selected room type shows. None of these may
        // touch a session you are in (the engine keeps a Sonobus group live).
        if (sonobusButton.getToggleState())
        {
            dispatchCommand ("sonobus.public", makeVarObject (
                { { "displayName", profileName.getText().trim().isNotEmpty()
                                    ? profileName.getText().trim()
                                    : juce::String ("JamJar musician") } }));
        }
        else if (jamulusButton.getToggleState())
        {
            lastJamulusFetchMs = juce::Time::getMillisecondCounter();
            requestJamulusDirectory();
        }
        else if (ninjamButton.getToggleState())
        {
            fetchNinjamServers (false);
        }
        else
        {
            fetchPublicRooms();
        }
    };
    audioInputChannelsBox.setTooltip ("Input channel layout (physical channels on the selected device)");
    audioOutputChannelsBox.setTooltip ("Output channel layout (physical channels on the selected device)");
    audioTypeBox.onChange = [this]
    {
        repopulateAudioDevices();
        dispatchDeviceSelect ("driver");
    };
    audioInputBox.onChange = [this]
    {
        dispatchDeviceSelect ("input");
    };
    audioOutputBox.onChange = [this]
    {
        dispatchDeviceSelect ("output");
    };
    audioInputChannelsBox.onChange = [this]
    {
        dispatchDeviceSelect ("inputChannels");
    };
    audioOutputChannelsBox.onChange = [this]
    {
        dispatchDeviceSelect ("outputChannels");
    };
    audioBufferSizeBox.setTooltip ("Smaller is less delay; larger is safer against crackles");
    audioBufferSizeBox.onChange = [this] { dispatchDeviceSelect ("bufferSize"); };
    audioControlPanelButton.setTooltip ("Open the audio driver's own settings window");
    audioControlPanelButton.onClick = [this] { openDriverControlPanel(); };
    cameraToggleButton.onClick = [this]
    {
        if (cameraRunning)
        {
            dispatchCommand ("video.stop");
            cameraToggleButton.setButtonText ("Start camera");
        }
        else
        {
            const auto link = cameraBox.getSelectedId() > 0
                                  ? cameraIds[cameraBox.getSelectedId() - 1]
                                  : juce::String {};
            juce::var payload;
            if (link.isNotEmpty())
                payload = makeVarObject ({ { "cameraSymbolicLink", link } });
            const auto response = dispatchCommand ("video.start", payload);
            if (propBool (response, "ok"))
                cameraToggleButton.setButtonText ("Stop camera");
        }
    };
    micMuteButton.setTooltip ("Stop sending your mic to everyone in the room");
    micMuteButton.onClick = [this] { setMicMuted (! micMuted); };
    addAndMakeVisible (micMuteButton);
    metronomeButton.setClickingTogglesState (true);
    metronomeButton.onClick = [this]
    {
        dispatchCommand ("metronome.set",
                         makeVarObject ({ { "enabled", metronomeButton.getToggleState() } }));
    };
    // Metronome volume: the engine stores a 0..1 linear gain and persists it.
    metronomeVolume.setRange (0.0, 100.0, 1.0);
    metronomeVolume.setTextValueSuffix ("%");
    metronomeVolume.setTextBoxStyle (juce::Slider::TextBoxRight, false, 44, 20);
    metronomeVolume.setTooltip ("Metronome volume");
    metronomeVolume.setColour (juce::Slider::trackColourId, limeColour.withAlpha (0.7f));
    metronomeVolume.setColour (juce::Slider::backgroundColourId, lineColour);
    metronomeVolume.setColour (juce::Slider::thumbColourId, limeColour);
    metronomeVolume.setColour (juce::Slider::textBoxTextColourId, textColour);
    metronomeVolume.setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
    metronomeVolume.setColour (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
    metronomeVolume.onValueChange = [this]
    {
        dispatchCommand ("metronome.set",
                         makeVarObject ({ { "gain", metronomeVolume.getValue() / 100.0 } }));
    };
    addAndMakeVisible (metronomeVolume);

    monitorButton.setClickingTogglesState (true);
    monitorButton.onClick = [this]
    {
        dispatchCommand ("mix.set",
                         makeVarObject ({ { "localMonitor", monitorButton.getToggleState() } }));
    };

    roomsHeading.setText ("PUBLIC ROOMS", juce::dontSendNotification);
    cameraHeading.setText ("CAMERA", juce::dontSendNotification);
    sessionHeading.setText ("SESSION", juce::dontSendNotification);
    for (auto* heading : { &roomsHeading, &cameraHeading, &sessionHeading })
    {
        heading->setFont (uiFont (11.0f, true));
        heading->setColour (juce::Label::textColourId, mutedColour);
        addAndMakeVisible (*heading);
    }
    refreshRoomsButton.setTooltip ("Refresh the public room directory");

    {
        int itemId = 1;
        for (const auto& d : kJamulusDirectories)
            jamulusDirectoryBox.addItem (juce::String::fromUTF8 (d.label), itemId++);
    }
    jamulusDirectoryBox.setSelectedId (1, juce::dontSendNotification);
    jamulusDirectoryBox.setTooltip ("Jamulus server directory (genre)");
    jamulusDirectoryBox.onChange = [this]
    {
        if (! jamulusButton.getToggleState())
            return;
        lastJamulusSignature = "\x01";
        lastJamulusFetchMs = juce::Time::getMillisecondCounter();
        roomListModel->rooms.clear();
        publicRoomList.updateContent();
        requestJamulusDirectory();
    };
    addChildComponent (jamulusDirectoryBox);
    metronomeButton.setTooltip ("Play the room click on your output");
    monitorButton.setTooltip ("Hear your own input through your output");

    for (auto* c : { static_cast<juce::Component*> (&publicRoomList),
                     static_cast<juce::Component*> (&refreshRoomsButton),
                     static_cast<juce::Component*> (&cameraBox),
                     static_cast<juce::Component*> (&cameraToggleButton),
                     static_cast<juce::Component*> (&metronomeButton),
                     static_cast<juce::Component*> (&monitorButton) })
        addAndMakeVisible (*c);

    // --- centre: peer strips + stage ---
    peerViewport.setViewedComponent (&peerStripHost, false);
    peerViewport.setScrollBarsShown (false, true);
    peerViewport.setScrollBarThickness (8);
    addAndMakeVisible (peerViewport);

    ownedStageTile = std::make_unique<VideoTile>();
    stageTile = ownedStageTile.get();
    ownedLocalTile = std::make_unique<VideoTile>();
    localTile = ownedLocalTile.get();
    addAndMakeVisible (*localTile);

    videoWallButton.setClickingTogglesState (true);
    videoWallButton.setTooltip ("Open the video wall in its own window");
    videoWallButton.onClick = [this] { setVideoWallVisible (videoWallButton.getToggleState()); };
    addAndMakeVisible (videoWallButton);

    // --- hangout stage ---
    HangoutHost hangoutHost;
    hangoutHost.dispatch = [this] (const char* method, const juce::var& payload) { return dispatchCommand (method, payload); };
    hangoutHost.peerMix = [this] (const juce::String& id) { return peerMixState (id); };
    hangoutHost.recordPeerMix = [this] (const juce::String& id, const juce::var& patch) { recordPeerMix (id, patch); };
    // These rearrange or empty the view whose button was clicked, so they
    // run once that click has been handled.
    const auto later = [this] (void (*action) (NativeRoomView&))
    {
        juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<NativeRoomView> (this), action]
        {
            if (safe != nullptr)
                action (*safe);
        });
    };
    hangoutHost.leave = [later] { later ([] (NativeRoomView& view) { view.dispatchCommand ("room.leave"); }); };
    hangoutHost.togglePopOut = [later]
    {
        later ([] (NativeRoomView& view) { view.setHangoutPoppedOut (view.hangoutWindow == nullptr); });
    };
    hangoutHost.toggleFullScreen = [later]
    {
        later ([] (NativeRoomView& view) { view.setHangoutFullScreen (! view.hangoutFullScreen); });
    };
    hangoutView = std::make_unique<HangoutView> (engine, hangoutHost);
    hangoutView->setLookAndFeel (lookAndFeel.get());   // it may leave for its own window
    addChildComponent (*hangoutView);
    hangoutSettings = std::make_unique<HangoutSettingsPanel> (hangoutHost);
    hangoutSettings->onSelectingPlayersChanged = [this] (bool selecting) { hangoutView->setSelectingPlayers (selecting); };
    addChildComponent (*hangoutSettings);

    // --- right rail: chat ---
    chatRailWidth = profileSettings->getIntValue ("layout.chatWidth", 300);
    chatDivider = std::make_unique<RailDivider>();
    chatDivider->onDrag = [this] (int deltaX)
    {
        // Dragging left widens the chat rail.
        chatRailWidth -= deltaX;
        resized();
        repaint();
    };
    chatDivider->onDragEnd = [this]
    {
        profileSettings->setValue ("layout.chatWidth", chatRailWidth);
        profileSettings->saveIfNeeded();
    };
    addAndMakeVisible (*chatDivider);
    chatLog.setReadOnly (true);
    chatLog.setMultiLine (true);
    chatLog.setScrollbarsShown (true);
    chatLog.setFont (uiFont (12.0f));
    chatLog.setColour (juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
    chatLog.setColour (juce::TextEditor::textColourId, textColour);
    chatInput.setTextToShowWhenEmpty (juce::CharPointer_UTF8 ("Message…"), mutedColour);
    chatSendButton.onClick = [this] { sendChat(); };
    chatInput.onReturnKey = [this] { sendChat(); };
    addAndMakeVisible (chatLog);
    addAndMakeVisible (chatInput);
    addAndMakeVisible (chatSendButton);

    // --- bottom interval deck ---
    intervalDeck = std::make_unique<IntervalDeck>();
    intervalDeck->setVisible (false);
    addChildComponent (*intervalDeck);

    // Audio settings live behind the top-bar cog. Added last so the card
    // floats above the rails and stage.
    audioSettingsPanel = std::make_unique<AudioSettingsPanel> (*this);
    addChildComponent (*audioSettingsPanel);

    startTimerHz (20);
    loadProfile();
    dispatchCommand ("hardware.refresh");
    fetchPublicRooms();
}

NativeRoomView::~NativeRoomView()
{
    stopTimer();
    videoWallWindow.reset();
    if (hangoutFullScreen)
        setHangoutFullScreen (false);
    hangoutWindow.reset();
    hangoutView->setLookAndFeel (nullptr);
    hangoutView.reset();
    hangoutSettings.reset();
    setLookAndFeel (nullptr);
    if (audioSettingsPanel != nullptr)
    {
        // The card parents combo boxes owned by this view; detach them
        // before either side is destroyed.
        audioSettingsPanel->removeAllChildren();
        removeChildComponent (audioSettingsPanel.get());
    }
    peerViewport.setViewedComponent (nullptr, false);
    for (auto& strip : peerStrips)
        if (strip != nullptr)
            peerStripHost.removeChildComponent (strip.get());
    if (intervalDeck != nullptr)
        removeChildComponent (intervalDeck.get());
}

// ---------------------------------------------------------------------------
// Command plumbing
// ---------------------------------------------------------------------------

juce::var NativeRoomView::dispatchCommand (const char* method, const juce::var& payload)
{
    auto request = makeVarObject ({ { "method", method }, { "payload", payload } });
    const auto response = engine.dispatch (request);
    if (! propBool (response, "ok"))
    {
        const auto error = propString (response, "error");
        if (error.isNotEmpty())
            statusLabel.setText (error, juce::dontSendNotification);
    }
    else if (const auto* object = response.getDynamicObject();
             object != nullptr && object->hasProperty ("state"))
    {
        applyState (object->getProperty ("state"));
    }
    return response;
}

juce::var NativeRoomView::peerMixState (const juce::String& peerId) const
{
    const auto it = peerMixStates.find (peerId.toStdString());
    if (it == peerMixStates.end())
        return juce::var {};
    return it->second;
}

void NativeRoomView::recordPeerMix (const juce::String& peerId, const juce::var& patch)
{
    auto& entry = peerMixStates[peerId.toStdString()];
    if (entry.isVoid() || entry.getDynamicObject() == nullptr)
        entry = makeVarObject ({ { "muted", false }, { "solo", false }, { "gain", 1.0 } });
    if (const auto* patchObject = patch.getDynamicObject())
    {
        for (const auto& property : patchObject->getProperties())
            entry.getDynamicObject()->setProperty (property.name, property.value);
    }
}

// ---------------------------------------------------------------------------
// Profile persistence (native PropertiesFile, shared with engine prefs)
// ---------------------------------------------------------------------------

void NativeRoomView::loadProfile()
{
    // Fields were pre-populated in the constructor from the same store.
}

void NativeRoomView::saveProfile()
{
    persistProfileFields();
}

void NativeRoomView::persistProfileFields()
{
    if (profileSettings == nullptr)
        return;
    profileSettings->setValue ("profile.name", profileName.getText());
    profileSettings->setValue ("profile.country", countryCodeFromLabel (profileCountry.getText()));
    profileSettings->setValue ("profile.instrument", instrumentFromBox (profileInstrument));
    profileSettings->saveIfNeeded();
}

// ---------------------------------------------------------------------------
// Join / leave
// ---------------------------------------------------------------------------

void NativeRoomView::joinOrLeave (bool joinOnly)
{
    const auto room = propVar (lastState, "room");
    if (! joinOnly && (propBool (room, "connected") || propBool (room, "joinRequested")))
    {
        dispatchCommand ("room.leave");
        // Leaving a Sonobus group closes its connection, and with it the
        // live group list; start browsing again so the list stays up.
        if (sonobusButton.getToggleState())
            refreshRoomsButton.onClick();
        return;
    }

    const auto isSonobus = sonobusButton.getToggleState();
    const auto isNinjam = ninjamButton.getToggleState();
    const auto isJamulus = jamulusButton.getToggleState();
    const auto id = roomId.getText().trim();

    // Sonobus with no group typed browses the server's public group list
    // instead of joining — the picked group fills the room field on click.
    if (isSonobus && id.isEmpty())
    {
        dispatchCommand ("sonobus.public", makeVarObject (
            { { "displayName", profileName.getText().trim().isNotEmpty()
                                ? profileName.getText().trim()
                                : juce::String ("JamJar musician") } }));
        return;
    }

    // Jamulus with no server typed browses the public server directory
    // instead of joining — the picked server fills the room field on click.
    if (isJamulus && id.isEmpty())
    {
        requestJamulusDirectory();
        return;
    }

    if (id.isEmpty())
    {
        statusLabel.setText (isNinjam ? "Enter a NINJAM server (host or host:port) first."
                               : isJamulus ? "Enter a Jamulus server (host or host:port) first."
                                           : "Enter a room id first.",
                             juce::dontSendNotification);
        return;
    }

    const auto isHangout = hangoutButton.getToggleState();
    const auto mode = isSonobus ? "sonobus"
                                : isNinjam ? "ninjam"
                                : isJamulus ? "jamulus"
                                : ((isHangout || realtimeModeButton.getToggleState())
                                       ? "realtime" : "interval");
    auto payload = makeVarObject (
        { { "roomId", id },
          { "displayName", profileName.getText().trim().isNotEmpty()
                              ? profileName.getText().trim()
                              : juce::String ("JamJar musician") },
          { "mode", mode },
          { "kind", isHangout ? "hangout" : "jam" },
          { "listed", listedButton.getToggleState() },
          { "sonobusPublic", listedButton.getToggleState() } });

    const auto country = countryCodeFromLabel (profileCountry.getText());
    if (country.isNotEmpty())
        payload.getDynamicObject()->setProperty ("country", country);
    if (const auto instrument = instrumentFromBox (profileInstrument); instrument.isNotEmpty())
        payload.getDynamicObject()->setProperty ("instrument", instrument);

    // Lets a development build use a signalling server other than the live one.
    if (const auto url = juce::SystemStats::getEnvironmentVariable ("JAMJAR_SIGNALING_URL", {}); url.isNotEmpty())
        payload.getDynamicObject()->setProperty ("signalingUrl", url);

    dispatchCommand ("room.join", payload);
}

juce::String NativeRoomView::selectedJamulusDirectory() const
{
    const auto index = jamulusDirectoryBox.getSelectedId() - 1;
    if (index >= 0 && index < static_cast<int> (std::size (kJamulusDirectories)))
        return juce::String::fromUTF8 (kJamulusDirectories[static_cast<size_t> (index)].address);
    return juce::String::fromUTF8 (kJamulusDirectories[0].address);
}

void NativeRoomView::requestJamulusDirectory()
{
    dispatchCommand ("jamulus.directory", makeVarObject (
        { { "directory", selectedJamulusDirectory() },
          { "displayName", profileName.getText().trim().isNotEmpty()
                               ? profileName.getText().trim()
                               : juce::String ("JamJar musician") } }));
}

void NativeRoomView::joinListedRoom (const juce::String& id,
                                     const juce::String& kind,
                                     const juce::String& mode)
{
    // Picking from the list while in a session: the room you are already in
    // is a no-op; any other room switches to it. Never treat it as "Leave".
    bool switching = false;
    {
        const auto room = propVar (lastState, "room");
        if (propBool (room, "connected") || propBool (room, "joinRequested"))
        {
            const auto currentId = propString (room, "id");
            const auto currentMode = propString (room, "mode");
            const bool sameMode = currentMode == mode
                                  || (mode.isEmpty() && currentMode == "interval");
            if (sameMode && currentId.isNotEmpty()
                && (id == currentId || id.startsWith (currentId + ":")))
                return;
            dispatchCommand ("room.leave");
            switching = true;
        }
    }

    roomId.setText (id, juce::dontSendNotification);

    // Mirror the directory entry's signal path so the join payload matches
    // what the room was advertised as (hangout rooms force realtime).
    const auto isHangout = kind == "hangout";
    const auto isSonobus = mode == "sonobus";
    hangoutButton.setToggleState (isHangout, juce::dontSendNotification);
    sonobusButton.setToggleState (isSonobus, juce::dontSendNotification);
    ninjamButton.setToggleState (mode == "ninjam", juce::dontSendNotification);
    jamulusButton.setToggleState (mode == "jamulus", juce::dontSendNotification);
    roomsHeading.setText (isSonobus ? "SONOBUS GROUPS"
                          : mode == "ninjam" ? "NINJAM SERVERS"
                          : mode == "jamulus" ? "JAMULUS SERVERS"
                                             : "PUBLIC ROOMS",
                          juce::dontSendNotification);
    if (isSonobus || mode == "ninjam" || mode == "jamulus")
    {
        intervalModeButton.setToggleState (false, juce::dontSendNotification);
        realtimeModeButton.setToggleState (false, juce::dontSendNotification);
    }
    else
    {
        const auto wantRealtime = isHangout || mode == "realtime";
        realtimeModeButton.setToggleState (wantRealtime, juce::dontSendNotification);
        intervalModeButton.setToggleState (! wantRealtime, juce::dontSendNotification);
    }

    // After the leave above, lastState still says "connected" until the next
    // poll, so force the join path.
    joinOrLeave (switching);
}

const juce::Array<juce::var>* NativeRoomView::serverChatLog (const juce::var& state)
{
    const auto room = propVar (state, "room");
    const auto mode = propString (room, "mode");
    if (! (propBool (room, "connected") || propBool (room, "joinRequested")))
        return nullptr;
    if (mode == "jamulus")
        return propArray (propVar (state, "jamulus"), "chat");
    if (mode == "ninjam")
        return propArray (propVar (state, "ninjam"), "chat");
    if (mode == "sonobus")
        return propArray (propVar (state, "sonobus"), "chat");
    return nullptr;
}

void NativeRoomView::sendChat()
{
    const auto text = chatInput.getText().trim();
    if (text.isEmpty())
        return;
    const auto response = dispatchCommand ("chat.send",
                                           makeVarObject ({ { "message", text } }));
    if (propBool (response, "ok"))
    {
        chatInput.clear();
        // Server rooms echo through the engine's chat log (see applyState).
        if (serverChatLog (lastState) != nullptr)
            return;
        const auto current = chatLog.getText();
        chatLog.setText ((current.isNotEmpty() ? current + "\n" : juce::String {})
                             + "You: " + text,
                         juce::dontSendNotification);
        chatLog.moveCaretToEnd();
    }
}

// ---------------------------------------------------------------------------
// Public room directory (HTTP GET derived from the signalling URL)
// ---------------------------------------------------------------------------

void NativeRoomView::applyRoomListFilter()
{
    // The NINJAM server list and Jamulus directory are static; a late
    // directory fetch must not replace them.
    if (ninjamButton.getToggleState() || jamulusButton.getToggleState())
        return;

    const auto hangout = hangoutButton.getToggleState();
    const auto interval = intervalModeButton.getToggleState();
    const auto realtime = realtimeModeButton.getToggleState();

    juce::Array<juce::var> shown;
    for (const auto& room : directoryRooms)
    {
        const auto kind = propString (room, "kind");
        const auto mode = propString (room, "mode");
        const auto isHangout = kind == "hangout";
        const auto matches = hangout ? isHangout
                           : interval ? (! isHangout && mode == "interval")
                           : realtime ? (! isHangout && mode == "realtime")
                                      : true;
        if (matches)
            shown.add (room);
    }

    roomsHeading.setText (hangout ? "HANGOUT ROOMS"
                          : interval ? "INTERVAL ROOMS"
                          : realtime ? "REALTIME ROOMS"
                                     : "PUBLIC ROOMS",
                          juce::dontSendNotification);
    roomListModel->rooms = shown;
    publicRoomList.updateContent();
    publicRoomList.repaint();
}

void NativeRoomView::refreshRoomListForMode()
{
    // NINJAM and Jamulus "rooms" are server addresses, so the field also
    // accepts dots and a :port suffix while one of those types is selected.
    const auto serverAddressMode = ninjamButton.getToggleState()
                                || jamulusButton.getToggleState();
    roomId.setInputRestrictions (
        serverAddressMode ? 253 : 64,
        serverAddressMode
            ? "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-:"
            : "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-");

    if (jamulusButton.getToggleState())
    {
        // Jamulus "rooms" are directory-listed servers. Show whatever the
        // engine's last browse returned, then ask for a fresh list.
        roomsHeading.setText ("JAMULUS SERVERS", juce::dontSendNotification);
        lastJamulusSignature = "\x01";   // force the next state poll to redraw
        lastJamulusFetchMs = juce::Time::getMillisecondCounter();
        roomListModel->rooms.clear();
        publicRoomList.updateContent();
        requestJamulusDirectory();
        return;
    }

    if (ninjamButton.getToggleState())
    {
        // NINJAM "rooms" are server addresses. Show the well-known public
        // servers immediately, then refresh from the live server list the
        // official client uses (autosong.ninjam.com/serverlist.php).
        roomsHeading.setText ("NINJAM SERVERS", juce::dontSendNotification);
        roomListModel->rooms.clear();
        for (const auto& entry : kNinjamFallbackServers)
        {
            const auto addr = juce::String::fromUTF8 (entry.addr);
            roomListModel->rooms.add (makeVarObject (
                { { "roomId", addr },
                  { "kind", "ninjam" },
                  { "mode", "ninjam" },
                  { "peerCount", static_cast<juce::int64> (entry.users) },
                  { "bpm", static_cast<double> (entry.bpm) },
                  { "bpi", static_cast<double> (entry.bpi) } }));
        }
        publicRoomList.updateContent();
        fetchNinjamServers();
        return;
    }

    if (sonobusButton.getToggleState())
    {
        // Show Sonobus groups (filled in from engine state as they arrive).
        roomsHeading.setText ("SONOBUS GROUPS", juce::dontSendNotification);
        lastSonobusGroupSignature = "\x01";   // force the next state poll to redraw
        roomListModel->rooms.clear();
        publicRoomList.updateContent();
        dispatchCommand ("sonobus.public", makeVarObject (
            { { "displayName", profileName.getText().trim().isNotEmpty()
                                ? profileName.getText().trim()
                                : juce::String ("JamJar musician") } }));
        return;
    }

    // Show what we already have straight away, then fetch the latest.
    applyRoomListFilter();
    fetchPublicRooms (true);
}

void NativeRoomView::fetchPublicRooms (const bool quiet)
{
    const auto signaling = propString (propVar (lastState, "transport"), "signalingUrl");
    if (signaling.isEmpty() || (quiet && directoryFetchInFlight))
        return;
    directoryFetchInFlight = true;
    lastDirectoryFetchMs = juce::Time::getMillisecondCounter();

    juce::String url = signaling;
    url = url.replace ("wss://", "https://").replace ("ws://", "http://");
    while (url.endsWithChar ('/'))
        url = url.substring (0, url.length() - 1);
    url += "/rooms";

    if (! quiet)
    {
        refreshRoomsButton.setButtonText (juce::CharPointer_UTF8 ("Scanning…"));
        refreshRoomsButton.setEnabled (false);
    }

    std::thread ([safeThis = juce::Component::SafePointer<NativeRoomView> (this), url, quiet]
    {
        juce::String body;
        juce::String error;
        try
        {
            body = juce::URL (url).readEntireTextStream (false);
            if (body.isEmpty())
                error = "Directory request failed.";
        }
        catch (...)
        {
            error = "Directory request failed.";
        }

        juce::Array<juce::var> rooms;
        if (error.isEmpty())
        {
            const auto parsed = juce::JSON::parse (body);
            // The directory endpoint has shipped several envelope shapes;
            // accept the same ones the web page does.
            juce::var listVar;
            if (const auto* root = parsed.getDynamicObject())
            {
                for (const char* key : { "rooms", "data", "items" })
                {
                    listVar = root->getProperty (key);
                    if (! listVar.isVoid() && ! listVar.isUndefined()
                        && listVar.getArray() != nullptr)
                        break;
                    listVar = juce::var {};
                }
            }
            else if (parsed.isArray())
            {
                listVar = parsed;
            }

            const auto* list = listVar.getArray();
            if (list == nullptr)
                error = "Directory returned an unexpected payload.";
            else
                for (const auto& entry : *list)
                    rooms.add (entry);
        }

        juce::MessageManager::callAsync ([safeThis, rooms = std::move (rooms), error, quiet,
                                          listJson = juce::JSON::toString (juce::var (rooms), true)]
        {
            auto* self = safeThis.getComponent();
            if (self == nullptr)
                return;
            self->directoryFetchInFlight = false;
            if (error.isEmpty())
            {
                // Only touch the list when it changed, so the selection and
                // scroll position stay put between background refreshes.
                if (listJson != self->lastDirectoryBody)
                {
                    self->lastDirectoryBody = listJson;
                    self->directoryRooms = rooms;
                    if (! self->sonobusButton.getToggleState())
                        self->applyRoomListFilter();
                }
            }
            else if (! quiet)
            {
                self->statusLabel.setText (error, juce::dontSendNotification);
            }
            if (! quiet)
            {
                self->refreshRoomsButton.setButtonText ("Refresh");
                self->refreshRoomsButton.setEnabled (true);
            }
        });
    }).detach();
}

void NativeRoomView::fetchNinjamServers (const bool quiet)
{
    juce::ignoreUnused (quiet);
    if (ninjamFetchInFlight)
        return;
    ninjamFetchInFlight = true;
    lastNinjamFetchMs = juce::Time::getMillisecondCounter();

    // Same feed the official NINJAM client polls: one SERVER line per public
    // server, quoted fields for address, tempo and occupancy, END at the
    // bottom.
    std::thread ([safeThis = juce::Component::SafePointer<NativeRoomView> (this)]
    {
        juce::String body;
        try
        {
            body = juce::URL ("http://autosong.ninjam.com/serverlist.php")
                       .readEntireTextStream (false);
        }
        catch (...)
        {
            body.clear();
        }

        juce::Array<juce::var> rooms;
        auto remaining = body;
        while (remaining.isNotEmpty())
        {
            const auto nl = remaining.indexOfChar ('\n');
            const auto line = (nl < 0 ? remaining : remaining.substring (0, nl)).trim();
            remaining = nl < 0 ? juce::String() : remaining.substring (nl + 1);
            if (! line.startsWithIgnoreCase ("SERVER "))
                continue;

            // Pull the three quoted fields out in order.
            juce::String fields[3];
            auto rest = line;
            for (auto& field : fields)
            {
                rest = rest.fromFirstOccurrenceOf ("\"", false, false);
                const auto close = rest.indexOfChar ('"');
                if (close < 0)
                    break;
                field = rest.substring (0, close);
                rest = rest.substring (close + 1);
            }
            const auto addr = fields[0].trim();
            if (addr.isEmpty())
                continue;

            // Tempo looks like "120 BPM/16"; lobby-style entries have none.
            auto bpm = 0.0;
            auto bpi = 0.0;
            const auto tempo = fields[1];
            const auto bpmPos = tempo.indexOfIgnoreCase ("bpm");
            if (bpmPos > 0)
            {
                bpm = tempo.substring (0, bpmPos).trim().getDoubleValue();
                const auto slash = tempo.indexOfChar (bpmPos, '/');
                if (slash > bpmPos)
                    bpi = tempo.substring (slash + 1).trim().getDoubleValue();
            }

            // Occupancy looks like "5/6:user1,user2" or "0/5:(empty)".
            auto users = -1;
            const auto occupancy = fields[2];
            const auto slash = occupancy.indexOfChar ('/');
            if (slash > 0)
                users = occupancy.substring (0, slash).trim().getIntValue();

            rooms.add (makeVarObject (
                { { "roomId", addr },
                  { "kind", "ninjam" },
                  { "mode", "ninjam" },
                  { "peerCount", static_cast<juce::int64> (juce::jmax (0, users)) },
                  { "bpm", bpm },
                  { "bpi", bpi } }));
        }

        juce::MessageManager::callAsync ([safeThis, rooms = std::move (rooms)]
        {
            auto* self = safeThis.getComponent();
            if (self == nullptr)
                return;
            self->ninjamFetchInFlight = false;
            if (! self->ninjamButton.getToggleState() || rooms.isEmpty())
                return;
            const auto signature = juce::JSON::toString (juce::var (rooms));
            if (signature == self->lastNinjamListBody)
                return;
            self->lastNinjamListBody = signature;
            self->roomListModel->rooms = rooms;
            self->publicRoomList.updateContent();
            self->publicRoomList.repaint();
        });
    }).detach();
}

// ---------------------------------------------------------------------------
// Hardware catalogues
// ---------------------------------------------------------------------------

void NativeRoomView::repopulateAudioDevices()
{
    const auto hardware = propVar (lastState, "hardware");
    const auto catalog = propVar (hardware, "audioCatalog");
    const auto* types = propArray (catalog, "types");
    if (types == nullptr)
        return;

    // Keep it simple: the type box lists driver types; input/output boxes are
    // repopulated from the selected type's device lists.
    const auto selectedType = audioTypeBox.getText();
    audioInputBox.clear (juce::dontSendNotification);
    audioOutputBox.clear (juce::dontSendNotification);

    for (const auto& typeValue : *types)
    {
        const auto* type = typeValue.getDynamicObject();
        if (type == nullptr)
            continue;
        const auto name = type->getProperty ("name").toString();
        if (name == selectedType || selectedType.isEmpty())
        {
            audioTypeHasSeparateIO = type->getProperty ("separateInputsAndOutputs")
                                         .isBool()
                                     ? static_cast<bool> (
                                           type->getProperty ("separateInputsAndOutputs"))
                                     : true;
            if (const auto* inputs = type->getProperty ("inputs").getArray())
                for (const auto& input : *inputs)
                    audioInputBox.addItem (input.toString(), audioInputBox.getNumItems() + 1);
            if (const auto* outputs = type->getProperty ("outputs").getArray())
                for (const auto& output : *outputs)
                    audioOutputBox.addItem (output.toString(), audioOutputBox.getNumItems() + 1);
            break;
        }
    }

    updateAudioDeviceRows();
}

void NativeRoomView::updateAudioDeviceRows()
{
    if (audioSettingsPanel == nullptr)
        return;
    audioSettingsPanel->refreshRows();
    if (audioSettingsPanel->isVisible())
        resized();
}

void NativeRoomView::setAudioSettingsVisible (const bool shouldBeVisible)
{
    if (audioSettingsPanel == nullptr)
        return;
    audioSettingsPanel->refreshRows();
    audioSettingsPanel->setVisible (shouldBeVisible);
    if (settingsButton != nullptr)
        settingsButton->setToggleState (shouldBeVisible, juce::dontSendNotification);
    resized();
    if (shouldBeVisible)
        audioSettingsPanel->toFront (false);
}

void NativeRoomView::setMicMuted (const bool shouldBeMuted)
{
    dispatchCommand ("mix.set", makeVarObject ({ { "micMuted", shouldBeMuted } }));
    applyState (engine.getState());
}

void NativeRoomView::showAbout()
{
    struct AboutCard final : juce::Component
    {
        AboutCard() { setSize (220, 76); }

        void paint (juce::Graphics& g) override
        {
            auto area = getLocalBounds().reduced (12, 8);
            g.setColour (limeColour);
            g.setFont (uiFont (18.0f, true));
            g.drawText ("JamJar", area.removeFromTop (24), juce::Justification::centredLeft);
            g.setColour (textColour);
            g.setFont (uiFont (13.0f));
            g.drawText ("Version " JAMJAR_VERSION_STRING, area.removeFromTop (18), juce::Justification::centredLeft);
            g.setColour (mutedColour);
            g.setFont (uiFont (11.0f));
            g.drawText (juce::JUCEApplicationBase::isStandaloneApp() ? "Desktop app" : "Plugin",
                        area, juce::Justification::centredLeft);
        }
    };

    // Its own desktop window, so a hangout's web page cannot cover it.
    juce::CallOutBox::launchAsynchronously (std::make_unique<AboutCard>(),
                                            helpButton.getScreenBounds(), nullptr);
}

void NativeRoomView::openDriverControlPanel()
{
    // The driver's window runs its own message loop. Block our controls until
    // it returns, so the device cannot be changed or the app closed under it.
    juce::Component blocker;
    blocker.setOpaque (true);
    blocker.addToDesktop (0);
    blocker.enterModalState();
    dispatchCommand ("device.controlPanel");
}

void NativeRoomView::syncBufferSizeBox (const juce::var& audio, const juce::var& catalog)
{
    if (audioBufferSizeBox.isPopupActive())
        return;

    const auto hasPanel = propBool (catalog, "hasControlPanel");
    if (hasPanel != audioControlPanelButton.isVisible())
    {
        audioControlPanelButton.setVisible (hasPanel);
        updateAudioDeviceRows();
    }

    const auto current = static_cast<int> (propNumber (audio, "blockSize", 0.0));
    const auto rate = propNumber (audio, "sampleRate", 0.0);
    juce::Array<int> sizes;
    if (const auto* listed = propArray (catalog, "bufferSizes"))
        for (const auto& size : *listed)
            sizes.addIfNotAlreadyThere (static_cast<int> (size));
    if (current > 0)
        sizes.addIfNotAlreadyThere (current);
    sizes.sort();

    juce::String signature = juce::String (current) + "@" + juce::String (rate) + ":";
    for (const auto size : sizes)
        signature += juce::String (size) + ",";
    if (signature == bufferSizeSignature)
        return;
    bufferSizeSignature = signature;

    // The item id is the size itself.
    audioBufferSizeBox.clear (juce::dontSendNotification);
    for (const auto size : sizes)
        if (size > 0)
            audioBufferSizeBox.addItem (juce::String (size) + " samples"
                                            + (rate > 0.0 ? " (" + juce::String (size * 1000.0 / rate, 1) + " ms)"
                                                          : juce::String()),
                                        size);
    if (current > 0)
        audioBufferSizeBox.setSelectedId (current, juce::dontSendNotification);
}

void NativeRoomView::dispatchDeviceSelect (const char* changedControl)
{
    const auto type = audioTypeBox.getText();
    if (type.isEmpty())
        return;

    const auto changed = juce::String (changedControl);

    // Mirror the web page's device.select payload: a driver change resets the
    // endpoint names and both channel masks so the engine opens the new
    // route's automatic layout; an input change likewise drops the input mask
    // (and vice versa for output). Only a channel-menu pick carries masks.
    auto input = juce::String {};
    auto output = juce::String {};
    if (changed != "driver")
    {
        input = audioInputBox.getText();
        output = audioOutputBox.getText();
    }

    // Drivers without separate input/output endpoints (e.g. ASIO) require
    // both names to identify the same device. Each combo fires its own
    // change event, so mirror whichever side the user just picked instead of
    // sending a mismatched pair the engine must reject.
    if (! audioTypeHasSeparateIO && changed != "driver")
    {
        if (input.isNotEmpty())
            output = input;
        else if (output.isNotEmpty())
            input = output;
    }

    const auto selectedMask = [] (juce::ComboBox& box, const juce::StringArray& masks)
    {
        const auto id = box.getSelectedId();
        return id > 0 && id <= masks.size() ? masks[id - 1] : juce::String {};
    };

    const auto inputChannels = (changed == "driver" || changed == "input")
        ? juce::String {}
        : selectedMask (audioInputChannelsBox, audioInputChannelMasks);
    const auto outputChannels = (changed == "driver" || changed == "output")
        ? juce::String {}
        : selectedMask (audioOutputChannelsBox, audioOutputChannelMasks);

    dispatchCommand ("device.select",
                     makeVarObject ({ { "type", type },
                                      { "input", input },
                                      { "output", output },
                                      { "inputChannels", inputChannels },
                                      { "outputChannels", outputChannels },
                                      { "bufferSize", changed == "bufferSize"
                                                          ? audioBufferSizeBox.getSelectedId() : 0 } }));

    // Show the size the driver really opened, even if it refused the pick.
    bufferSizeSignature.clear();
}

void NativeRoomView::applyAudioCatalog (const juce::var& hardware)
{
    const auto catalog = propVar (hardware, "audioCatalog");
    const auto* types = propArray (catalog, "types");
    if (types == nullptr)
        return;

    juce::String signature;
    for (const auto& typeValue : *types)
        signature += propString (typeValue, "name") + "|";
    signature += propString (catalog, "selectedType") + ">"
               + propString (catalog, "selectedInput") + ">"
               + propString (catalog, "selectedOutput") + ">"
               + propString (catalog, "selectedInputChannels") + ">"
               + propString (catalog, "selectedOutputChannels") + ">"
               + juce::String (propVar (catalog, "inputChannels").getArray() != nullptr
                                   ? propVar (catalog, "inputChannels").getArray()->size() : 0)
               + "/"
               + juce::String (propVar (catalog, "outputChannels").getArray() != nullptr
                                   ? propVar (catalog, "outputChannels").getArray()->size() : 0);
    if (signature == audioCatalogSignature)
        return;
    audioCatalogSignature = signature;

    audioTypeBox.clear (juce::dontSendNotification);
    for (const auto& typeValue : *types)
    {
        const auto* type = typeValue.getDynamicObject();
        if (type == nullptr)
            continue;
        const auto name = type->getProperty ("name").toString();
        audioTypeBox.addItem (name, audioTypeBox.getNumItems() + 1);
        if (name == propString (catalog, "selectedType"))
            audioTypeBox.setSelectedId (audioTypeBox.getNumItems(), juce::dontSendNotification);
    }
    repopulateAudioDevices();

    const auto selInput = propString (catalog, "selectedInput");
    const auto selOutput = propString (catalog, "selectedOutput");
    for (int i = 1; i <= audioInputBox.getNumItems(); ++i)
        if (audioInputBox.getItemText (i - 1) == selInput)
            audioInputBox.setSelectedId (i, juce::dontSendNotification);
    for (int i = 1; i <= audioOutputBox.getNumItems(); ++i)
        if (audioOutputBox.getItemText (i - 1) == selOutput)
            audioOutputBox.setSelectedId (i, juce::dontSendNotification);

    // Channel-mask menus mirror the web page: each option carries the hex
    // mask the engine expects in device.select, labelled with the physical
    // channel names the driver reported.
    const auto populateChannels = [] (juce::ComboBox& box,
                                      juce::StringArray& masks,
                                      const juce::var& options,
                                      const juce::String& selectedMask)
    {
        box.clear (juce::dontSendNotification);
        masks.clear();
        if (const auto* array = options.getArray())
        {
            for (const auto& optionValue : *array)
            {
                const auto* option = optionValue.getDynamicObject();
                if (option == nullptr)
                    continue;
                const auto mask = option->getProperty ("id").toString();
                const auto label = option->getProperty ("name").toString();
                masks.add (mask);
                box.addItem (label.isNotEmpty() ? label : mask, box.getNumItems() + 1);
            }
        }
        for (int i = 1; i <= box.getNumItems(); ++i)
            if (masks[i - 1] == selectedMask)
                box.setSelectedId (i, juce::dontSendNotification);
    };

    populateChannels (audioInputChannelsBox, audioInputChannelMasks,
                      propVar (catalog, "inputChannels"),
                      propString (catalog, "selectedInputChannels"));
    populateChannels (audioOutputChannelsBox, audioOutputChannelMasks,
                      propVar (catalog, "outputChannels"),
                      propString (catalog, "selectedOutputChannels"));
}

void NativeRoomView::applyCameraCatalog (const juce::var& hardware)
{
    const auto devices = propVar (hardware, "cameraDevices");
    const auto* array = devices.getArray();
    if (array == nullptr)
        return;

    juce::String signature;
    for (const auto& device : *array)
        signature += propString (device, "cameraSymbolicLink") + "|";
    if (signature == cameraCatalogSignature)
        return;
    cameraCatalogSignature = signature;

    const auto selected = propString (propVar (lastState, "video"), "cameraSymbolicLink");
    cameraIds.clear();
    cameraBox.clear (juce::dontSendNotification);
    int selectId = 0;
    for (const auto& device : *array)
    {
        const auto link = propString (device, "cameraSymbolicLink");
        const auto name = propString (device, "name");
        cameraIds.add (link);
        const auto id = cameraBox.getNumItems() + 1;
        cameraBox.addItem (name.isNotEmpty() ? name : link, id);
        if (link == selected)
            selectId = id;
    }
    if (selectId > 0)
        cameraBox.setSelectedId (selectId, juce::dontSendNotification);
}

// ---------------------------------------------------------------------------
// State sync
// ---------------------------------------------------------------------------

void NativeRoomView::timerCallback()
{
    applyState (engine.getState());
    ++frameTick;

    // Keep the public room directory live: rooms appear and disappear
    // without pressing Refresh. Sonobus groups and the NINJAM server list
    // have their own browse paths.
    constexpr juce::uint32 directoryRefreshMs = 5'000;
    constexpr juce::uint32 ninjamRefreshMs = 30'000;
    constexpr juce::uint32 jamulusRefreshMs = 60'000;
    const auto nowMs = juce::Time::getMillisecondCounter();
    if (ninjamButton.getToggleState())
    {
        if (nowMs - lastNinjamFetchMs >= ninjamRefreshMs)
            fetchNinjamServers (true);
    }
    else if (jamulusButton.getToggleState())
    {
        // No background re-browse while in a server: the list is only for
        // picking one, and the pings would compete with the session.
        const auto room = propVar (lastState, "room");
        const auto inSession = propBool (room, "connected") || propBool (room, "joinRequested");
        if (! inSession && nowMs - lastJamulusFetchMs >= jamulusRefreshMs)
        {
            lastJamulusFetchMs = nowMs;
            requestJamulusDirectory();
        }
    }
    else if (! sonobusButton.getToggleState()
             && nowMs - lastDirectoryFetchMs >= directoryRefreshMs)
    {
        fetchPublicRooms (true);
    }
}

void NativeRoomView::applyState (const juce::var& state)
{
    lastState = state;

    const auto audio = propVar (state, "audio");
    audioRunning = propBool (audio, "running");

    const auto hardware = propVar (state, "hardware");
    applyAudioCatalog (hardware);
    syncBufferSizeBox (audio, propVar (hardware, "audioCatalog"));
    applyCameraCatalog (hardware);

    if (const auto muted = propBool (audio, "micMuted"); muted != micMuted)
    {
        micMuted = muted;
        micMuteButton.setButtonText (muted ? "Mic muted - click to unmute" : "Mute mic");
        micMuteButton.getProperties().set ("danger", muted);
        micMuteButton.repaint();
    }

    const auto metronome = propVar (state, "metronome");
    metronomeButton.setToggleState (propBool (metronome, "enabled"),
                                    juce::dontSendNotification);
    // Mirror the stored gain, but never fight the user mid-drag.
    if (! metronomeVolume.isMouseButtonDown() && ! propVar (metronome, "gain").isVoid())
        metronomeVolume.setValue (std::round (static_cast<double> (propVar (metronome, "gain")) * 100.0),
                                  juce::dontSendNotification);

    const auto transport = propVar (state, "transport");
    const auto room = propVar (state, "room");
    const auto video = propVar (state, "video");
    const auto chat = propVar (state, "chat");

    // The directory URL only becomes known once the engine reports its
    // signalling endpoint; fetch the public room list at that point.
    const auto signaling = propString (transport, "signalingUrl");
    if (signaling.isNotEmpty() && signaling != fetchedDirectoryUrl)
    {
        fetchedDirectoryUrl = signaling;
        fetchPublicRooms();
    }

    const auto joined = propBool (room, "connected") || propBool (room, "joinRequested");
    const auto roomModeText = propString (room, "mode");
    const auto intervalMode = roomModeText != "realtime" && roomModeText != "sonobus"
                           && roomModeText != "jamulus";

    // Status line: room id + transport detail/error.
    juce::String status = joined ? propString (room, "id") : juce::String ("Ready");
    const auto detail = propString (transport, "detail");
    const auto error = propString (transport, "error");
    if (error.isNotEmpty())
        status += juce::String (juce::CharPointer_UTF8 ("  —  ")) + error;
    else if (detail.isNotEmpty() && ! joined)
        status += juce::String (juce::CharPointer_UTF8 ("  —  ")) + detail;
    if (audioRunning && ! propBool (audio, "is48kHzCompatible"))
        status += juce::String (juce::CharPointer_UTF8 ("  —  audio requires a 48 kHz host/device rate"));
    if (statusLabel.getText() != status
        && ! statusLabel.getText().startsWith ("Enter a room"))
        statusLabel.setText (status, juce::dontSendNotification);

    // Interval deck: visible only for joined interval rooms.
    const auto showDeck = joined && intervalMode && propString (room, "id").isNotEmpty();
    if (joinButton.getButtonText() != (joined ? "Leave" : "Join"))
    {
        joinButton.setButtonText (joined ? "Leave" : "Join");
        joinButton.getProperties().set ("primary", ! joined);
        joinButton.getProperties().set ("danger", joined);
        joinButton.repaint();
    }
    if (intervalDeck->isVisible() != showDeck)
    {
        // resized() only lays the deck out while it is visible; re-run it so
        // the deck gets real bounds (and the stage gives them back on leave).
        intervalDeck->setVisible (showDeck);
        resized();
    }
    if (showDeck)
    {
        const auto bpm = propNumber (room, "bpm", 0.0);
        const auto bpi = propNumber (room, "beatsPerInterval", 0.0);
        const auto intervalSeconds = propNumber (room, "intervalDurationSeconds", 0.0);
        const auto currentInterval = static_cast<juce::int64> (
            propNumber (room, "currentInterval", 0.0));
        const auto nowMicros = propNumber (room, "nowMicros", 0.0);
        const auto startMicros = propNumber (room, "currentIntervalStartMicros", 0.0);
        auto progress = intervalSeconds > 0.0
            ? juce::jlimit (0.0, 1.0, (nowMicros - startMicros)
                                          / (intervalSeconds * 1.0e6))
            : 0.0;
        const auto currentBeat = bpi > 0.0
            ? juce::jmin (static_cast<int> (bpi) - 1,
                          static_cast<int> (progress * bpi))
            : 0;
        const auto pending = propVar (room, "pendingTiming");
        // A brand-new room's first interval starts a few seconds after
        // creation; until then the current interval's start is in the future.
        const auto startsInSeconds = startMicros > nowMicros ? (startMicros - nowMicros) / 1.0e6 : 0.0;
        intervalDeck->update (bpm, static_cast<int> (bpi), intervalSeconds,
                              currentInterval, progress, currentBeat,
                              propNumber (pending, "bpm", 0.0),
                              static_cast<int> (propNumber (pending, "bpi", 0.0)),
                              startsInSeconds);
    }

    // Camera running state mirrors the video block.
    cameraRunning = propBool (video, "running") || propBool (video, "requested");
    cameraToggleButton.setButtonText (cameraRunning ? "Stop camera" : "Start camera");
    cameraToggleButton.setClickingTogglesState (false);

    // NINJAM and Jamulus servers carry their own chat (welcome message,
    // join/leave notices, other musicians). The engine keeps that log and
    // already includes what we sent, so show it as-is while in such a room.
    {
        const auto serverChat = serverChatLog (state);
        if (serverChat != nullptr)
        {
            juce::String text;
            for (const auto& entry : *serverChat)
            {
                const auto body = propString (entry, "text");
                if (body.isEmpty())
                    continue;
                if (text.isNotEmpty())
                    text << "\n";
                if (propBool (entry, "event"))
                    text << juce::String (juce::CharPointer_UTF8 ("— ")) << body;
                else if (propString (entry, "sender").isEmpty())
                    text << body;   // server notice (e.g. a NINJAM MOTD line)
                else
                    text << propString (entry, "sender") << ": " << body;
            }
            if (text != serverChatText)
            {
                serverChatText = text;
                chatLog.setText (text, juce::dontSendNotification);
                chatLog.moveCaretToEnd();
            }
        }
        else if (serverChatText.isNotEmpty())
        {
            serverChatText.clear();
            chatLog.clear();
        }
    }

    // Chat echo of the last locally sent preview.
    const auto preview = propString (chat, "lastPreview");
    if (! preview.isEmpty() && preview != lastChatPreview)
    {
        lastChatPreview = preview;
        // sendChat already echoes; nothing further to do natively.
    }

    // Sonobus public group browsing feeds the same list box; rebuild only
    // when the directory contents or the browsing state actually change.
    const auto sonobus = propVar (state, "sonobus");
    const auto sonobusBrowsing = propBool (sonobus, "browsing");
    juce::Array<juce::var> sonobusRooms;
    juce::String sonobusSignature;
    // The client keeps watching public groups while in one, so list them
    // whether browsing or joined.
    {
        if (const auto* groups = propArray (sonobus, "publicGroups"))
        {
            for (const auto& entry : *groups)
            {
                const auto name = propString (entry, "name");
                if (name.isEmpty())
                    continue;
                const auto users = static_cast<int> (
                    propNumber (entry, "userCount", 0.0));
                sonobusRooms.add (makeVarObject (
                    { { "roomId", name },
                      { "kind", "sonobus" },
                      { "mode", "sonobus" },
                      { "peerCount", static_cast<juce::int64> (users) } }));
                sonobusSignature += name + "|" + juce::String (users) + ";";
            }
        }
    }
    if (sonobusBrowsing != lastSonobusBrowsing
        || sonobusSignature != lastSonobusGroupSignature)
    {
        lastSonobusBrowsing = sonobusBrowsing;
        lastSonobusGroupSignature = sonobusSignature;
        // Sonobus groups own the list only while the Sonobus type is
        // selected; otherwise the JamJar directory stays on screen.
        sonobusListShown = (sonobusBrowsing || ! sonobusRooms.isEmpty())
                           && sonobusButton.getToggleState();
        if (sonobusButton.getToggleState())
        {
            roomListModel->rooms = sonobusRooms;
            publicRoomList.updateContent();
        }
    }

    // Jamulus directory servers own the list while that type is selected.
    const auto jamulus = propVar (state, "jamulus");
    const auto jamulusBrowsing = propBool (jamulus, "browsing");
    juce::Array<juce::var> jamulusRooms;
    juce::String jamulusSignature;
    // The client publishes the finished list at the same moment it clears
    // "browsing", so list whatever servers are present, browsing or not.
    {
        if (const auto* servers = propArray (jamulus, "servers"))
        {
            for (const auto& entry : *servers)
            {
                const auto host = propString (entry, "host");
                if (host.isEmpty())
                    continue;
                const auto port = static_cast<int> (propNumber (entry, "port", 22124.0));
                const auto addr = host + ":" + juce::String (port);
                const auto users = static_cast<int> (
                    propNumber (entry, "userCount", -1.0));
                const auto name = propString (entry, "name");
                const auto city = propString (entry, "city");
                const auto maxClients = static_cast<int> (propNumber (entry, "maxClients", 0.0));
                const auto pingMs = propNumber (entry, "pingMs", -1.0);
                juce::String detail;
                if (users >= 0)
                    detail << users << (maxClients > 0 ? "/" + juce::String (maxClients) : juce::String())
                           << " musicians";
                if (city.isNotEmpty())
                    detail << (detail.isNotEmpty() ? juce::String (juce::CharPointer_UTF8 ("  ·  ")) : juce::String())
                           << city;
                jamulusRooms.add (makeVarObject (
                    { { "roomId", addr },
                      // The address stays in roomId for joining but is never shown.
                      { "displayName", name.isNotEmpty() ? name : juce::String ("Unnamed server") },
                      { "kind", "jamulus" },
                      { "mode", "jamulus" },
                      { "pingMs", pingMs },
                      { "detail", detail } }));
                jamulusSignature += addr + "|" + juce::String (users) + "|"
                                  + juce::String (juce::roundToInt (pingMs)) + ";";
            }
        }
    }
    if (jamulusDirectoryBox.isVisible() != jamulusButton.getToggleState())
    {
        jamulusDirectoryBox.setVisible (jamulusButton.getToggleState());
        resized();
    }
    if (jamulusBrowsing != lastJamulusBrowsing
        || jamulusSignature != lastJamulusSignature)
    {
        lastJamulusBrowsing = jamulusBrowsing;
        lastJamulusSignature = jamulusSignature;
        if (jamulusButton.getToggleState())
        {
            roomListModel->rooms = jamulusRooms;
            publicRoomList.updateContent();
            // updateContent() only redraws rows whose index or selection
            // changed; pings and musician counts arrive in place.
            publicRoomList.repaint();
        }
    }

    syncPeerStrips (room, video);
    updateStageTile (video);
    updateHangout (state);
}

// ---------------------------------------------------------------------------
// Hangout rooms
// ---------------------------------------------------------------------------

void NativeRoomView::updateHangout (const juce::var& state)
{
    if (hangoutView == nullptr)
        return;

    const auto active = HangoutView::isActive (state);
    if (active != hangoutActive)
    {
        hangoutActive = active;
        if (! active)
        {
            setHangoutFullScreen (false);
            setHangoutPoppedOut (false);
            hangoutView->close();
        }
        hangoutView->setVisible (active);
        resized();
        repaint();   // the chat panel's outline moved
    }
    if (! active)
        return;

    hangoutView->update (state, countryCodeFromLabel (profileCountry.getText()));

    const auto room = propVar (state, "room");
    const auto isOwner = propString (propVar (room, "hangout"), "ownerPeerId") == propString (room, "peerId");
    const auto ownerChanged = hangoutSettings->isVisible() != isOwner;
    hangoutSettings->setVisible (isOwner);
    if (! isOwner)
        hangoutView->setSelectingPlayers (false);
    if (hangoutSettings->update (state) || ownerChanged)
    {
        resized();
        repaint();
    }
}

void NativeRoomView::setHangoutPoppedOut (const bool shouldPopOut)
{
    if (shouldPopOut == (hangoutWindow != nullptr))
        return;

    setHangoutFullScreen (false);
    if (shouldPopOut)
    {
        removeChildComponent (hangoutView.get());
        hangoutWindow = std::make_unique<VideoWallWindow> (*hangoutView, [this]
        {
            // Closing the window brings the hangout back, once the window
            // has finished with its own close click.
            juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<NativeRoomView> (this)]
            {
                if (safe != nullptr)
                    safe->setHangoutPoppedOut (false);
            });
        }, "JamJar - Hangout");
        hangoutWindow->setVisible (true);
    }
    else
    {
        hangoutWindow.reset();
        addChildComponent (*hangoutView);
        hangoutView->setVisible (hangoutActive);
        if (audioSettingsPanel != nullptr)
            audioSettingsPanel->toFront (false);
    }
    hangoutView->setPoppedOut (shouldPopOut);
    resized();
}

void NativeRoomView::setHangoutFullScreen (const bool shouldBeFullScreen)
{
    if (hangoutFullScreen == shouldBeFullScreen)
        return;
    hangoutFullScreen = shouldBeFullScreen;
    // A DAW owns the plugin's window, so there the stage only fills the
    // editor; our own windows can take the whole screen.
    if (juce::JUCEApplicationBase::isStandaloneApp() || hangoutWindow != nullptr)
        juce::Desktop::getInstance().setKioskModeComponent (
            hangoutFullScreen ? hangoutView->getTopLevelComponent() : nullptr, false);
    hangoutView->setFullScreen (hangoutFullScreen);
    if (hangoutFullScreen)
    {
        setAudioSettingsVisible (false);
        hangoutView->toFront (false);
        setWantsKeyboardFocus (true);
        grabKeyboardFocus();
    }
    resized();
}

bool NativeRoomView::keyPressed (const juce::KeyPress& key)
{
    if (key == juce::KeyPress::escapeKey && hangoutFullScreen)
    {
        setHangoutFullScreen (false);
        return true;
    }
    return false;
}

void NativeRoomView::syncPeerStrips (const juce::var& room, const juce::var& video)
{
    juce::ignoreUnused (video);
    const auto* peers = propArray (room, "peers");

    juce::StringArray seen;
    if (peers != nullptr)
    {
        for (const auto& peerValue : *peers)
        {
            const auto peerId = propString (peerValue, "id");
            if (peerId.isEmpty())
                continue;
            seen.add (peerId);

            PeerStrip* strip = nullptr;
            for (auto& candidate : peerStrips)
                if (candidate->peerId == peerId) { strip = candidate.get(); break; }

            if (strip == nullptr)
            {
                auto created = std::make_unique<PeerStrip> (*this, peerId);
                strip = created.get();
                peerStripHost.addAndMakeVisible (*strip);
                peerStrips.push_back (std::move (created));
            }

            const auto isSelf = propBool (peerValue, "self");
            // Sonobus, NINJAM and Jamulus don't report your own country.
            auto country = propString (peerValue, "country");
            if (isSelf && country.isEmpty())
                country = countryCodeFromLabel (profileCountry.getText());
            strip->setInfo (propString (peerValue, "displayName"),
                            propString (peerValue, "instrument"),
                            country,
                            propBool (peerValue, "host"),
                            isSelf);
            // Remote strips meter what is audible now (post-fader playback);
            // your own strip meters your live input.
            strip->setLevel (static_cast<float> (isSelf
                ? propNumber (propVar (lastState, "audio"), "inputPeak", 0.0)
                : propNumber (peerValue, "level", 0.0)));
            strip->setChannelCount (static_cast<int> (propNumber (peerValue, "channels", 0)));

            if (isSelf)
                strip->setMicMuted (micMuted);
            else if (const auto mix = peerMixState (peerId); mix.getDynamicObject() != nullptr)
            {
                strip->setMix (propBool (mix, "muted", false),
                               propBool (mix, "solo", false));
                strip->setGain (propNumber (mix, "gain", 1.0));
                strip->setPan (propNumber (mix, "pan", 0.0));
            }
        }
    }

    for (int i = static_cast<int> (peerStrips.size()); --i >= 0;)
    {
        if (! seen.contains (peerStrips[static_cast<size_t> (i)]->peerId))
        {
            peerStripHost.removeChildComponent (peerStrips[static_cast<size_t> (i)].get());
            peerStrips.erase (peerStrips.begin() + i);
        }
    }

    // Drop generation tracking for peers that left.
    for (auto it = remoteVideoGenerations.begin(); it != remoteVideoGenerations.end();)
    {
        if (! seen.contains (juce::String (it->first.c_str())))
            it = remoteVideoGenerations.erase (it);
        else
            ++it;
    }

    layoutPeerStrips();
}

void NativeRoomView::layoutPeerStrips()
{
    // Two rows, each half the centre height. The top row fills first; users
    // wrap to the second row once the top one is full, then the two rows
    // share them evenly and the host scrolls horizontally.
    constexpr int minStripWidth = 150;
    constexpr int maxStripWidth = 240;
    constexpr int preferredStripWidth = 190;
    constexpr int gap = 8;
    const int count = static_cast<int> (peerStrips.size());

    const auto scrollReserve = peerViewport.getScrollBarThickness() + 2;
    const int availableW = juce::jmax (1, peerViewport.getWidth());
    const int availableH = juce::jmax (1, peerViewport.getHeight() - scrollReserve);
    const int fitColumns = juce::jmax (1, (availableW - gap) / (preferredStripWidth + gap));
    const int perRow = juce::jmax (1, juce::jmax ((count + 1) / 2, juce::jmin (count, fitColumns)));
    const int rows = count > perRow ? 2 : 1;
    const int stripWidth = juce::jlimit (minStripWidth, maxStripWidth,
                                         (availableW - gap) / perRow - gap);
    const int stripHeight = juce::jmax (200, (availableH - gap) / 2 - gap);

    peerStripHost.setSize (juce::jmax (availableW, gap + perRow * (stripWidth + gap)),
                           juce::jmax (availableH, gap + rows * (stripHeight + gap)));
    for (int i = 0; i < count; ++i)
    {
        const int row = i / perRow;
        const int column = i % perRow;
        peerStrips[static_cast<size_t> (i)]->setBounds (gap + column * (stripWidth + gap),
                                                        gap + row * (stripHeight + gap),
                                                        stripWidth, stripHeight);
    }
}

void NativeRoomView::setVideoWallVisible (const bool shouldBeVisible)
{
    if (shouldBeVisible && videoWallWindow == nullptr && stageTile != nullptr)
    {
        videoWallWindow = std::make_unique<VideoWallWindow> (*stageTile, [this]
        {
            videoWallButton.setToggleState (false, juce::dontSendNotification);
        });
    }

    if (videoWallWindow != nullptr)
    {
        videoWallWindow->setVisible (shouldBeVisible);
        if (shouldBeVisible)
        {
            videoWallWindow->toFront (true);
            // Force the next state poll to fetch the current frame.
            remoteVideoGenerations.erase (stagePeerId.toStdString());
        }
    }
    videoWallButton.setToggleState (shouldBeVisible, juce::dontSendNotification);
}

NativeRoomView::VideoTile* NativeRoomView::localPreviewTile()
{
    return localTile;
}

void NativeRoomView::updateStageTile (const juce::var& video)
{
    const auto* remoteVideos = propArray (video, "remoteVideos");
    const auto room = propVar (lastState, "room");
    const auto progress = [&]
    {
        const auto intervalSeconds = propNumber (room, "intervalDurationSeconds", 0.0);
        if (intervalSeconds <= 0.0)
            return 0.0;
        const auto nowMicros = propNumber (room, "nowMicros", 0.0);
        const auto startMicros = propNumber (room, "currentIntervalStartMicros", 0.0);
        return juce::jlimit (0.0, 1.0, (nowMicros - startMicros)
                                          / (intervalSeconds * 1.0e6));
    }();

    // Pick the stage peer: keep the current one while it still publishes,
    // otherwise take the first entry.
    juce::String stagePeer;
    juce::String stageKind;
    std::uint64_t stageGen = 0;
    int stageFrames = 0;

    if (remoteVideos != nullptr)
    {
        for (const auto& entry : *remoteVideos)
        {
            const auto peer = propString (entry, "peerId");
            if (peer == stagePeerId)
            {
                stagePeer = peer;
                stageKind = propString (entry, "kind");
                stageGen = static_cast<std::uint64_t> (propNumber (entry, "generation", 0.0));
                stageFrames = static_cast<int> (propNumber (entry, "frameCount", 0.0));
                break;
            }
        }
        if (stagePeer.isEmpty() && remoteVideos->size() > 0)
        {
            const auto& entry = remoteVideos->getReference (0);
            stagePeer = propString (entry, "peerId");
            stageKind = propString (entry, "kind");
            stageGen = static_cast<std::uint64_t> (propNumber (entry, "generation", 0.0));
            stageFrames = static_cast<int> (propNumber (entry, "frameCount", 0.0));
        }
    }

    // Local camera preview tile.
    const auto localGen = static_cast<std::uint64_t> (propNumber (video, "localPreviewGeneration", 0.0));
    if (localGen != 0 && localGen != localPreviewGeneration)
    {
        localPreviewGeneration = localGen;
        if (const auto frame = engine.getLocalCameraPreviewFrame (localGen, 0);
            frame.has_value() && localTile != nullptr)
            localTile->setJpeg (frame->jpeg);
    }
    if (localTile != nullptr)
    {
        // With the camera off, the preview shows your flag instead.
        const auto country = countryCodeFromLabel (profileCountry.getText());
        localTile->setCountry (country);
        if (localGen == 0)
        {
            localPreviewGeneration = 0;
            localTile->clear();
        }
        localTile->setVisible (localGen != 0 || country.isNotEmpty());
    }

    if (stagePeer.isEmpty())
    {
        stagePeerId.clear();
        if (stageTile != nullptr)
            stageTile->clear();
        return;
    }
    stagePeerId = stagePeer;

    // Nothing to draw while the video wall window is closed.
    if (videoWallWindow == nullptr || ! videoWallWindow->isVisible())
        return;

    auto& tracked = remoteVideoGenerations[stagePeer.toStdString()];
    const auto isInterval = stageKind == "interval";
    const auto frameIndex = isInterval && stageFrames > 0
        ? juce::jmin (stageFrames - 1,
                      static_cast<int> (progress * stageFrames))
        : 0;

    if (tracked.generation == stageGen
        && tracked.frameIndex == static_cast<std::uint32_t> (frameIndex))
        return;

    std::optional<std::vector<std::uint8_t>> jpeg;
    if (isInterval)
    {
        if (const auto frame = engine.getIntervalVideoFrame (stagePeer.toStdString(),
                                                             stageGen,
                                                             static_cast<std::uint32_t> (frameIndex));
            frame.has_value())
            jpeg = frame->jpeg;
    }
    else
    {
        if (const auto frame = engine.getRealtimeVideoFrame (stagePeer.toStdString(), stageGen);
            frame.has_value())
            jpeg = frame->jpeg;
    }

    if (jpeg.has_value() && stageTile != nullptr)
    {
        tracked.generation = stageGen;
        tracked.frameIndex = static_cast<std::uint32_t> (frameIndex);
        stageIsIntervalTake = isInterval;
        stageTile->setJpeg (*jpeg);
    }
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

void NativeRoomView::resized()
{
    auto bounds = getLocalBounds();

    // Top bar (~38px), inset from the window edge so controls don't touch
    // the title bar.
    bounds.removeFromTop (10);
    auto top = bounds.removeFromTop (36);
    {
        // 30px controls centred in the 36px bar; small gaps inside a group,
        // wider gaps between the profile, room, options and action groups.
        constexpr int controlHeight = 30;
        const auto y = top.getCentreY() - controlHeight / 2;
        int x = top.getX() + 10;
        auto place = [&] (juce::Component& c, int w, int gapAfter = 6)
        {
            c.setBounds (x, y, w, controlHeight);
            x += w + gapAfter;
        };
        // Right-anchored action group first, so Join can never end up
        // under Video wall however narrow the window gets.
        helpButton.setBounds (top.getRight() - 8 - 28, y, 28, controlHeight);
        const auto cogX = helpButton.getX() - 6 - 34;
        if (settingsButton != nullptr)
            settingsButton->setBounds (cogX, y, 34, controlHeight);
        videoWallButton.setBounds (cogX - 8 - 84, y, 84, controlHeight);
        joinButton.setBounds (videoWallButton.getX() - 8 - 64, y, 64, controlHeight);

        // Left group: the mode chips keep their size; the four text fields
        // share what is left, shrinking toward a minimum when space is tight.
        struct Field { juce::Component* c; int preferred; int minimum; int gapAfter; };
        const Field fields[] = { { &profileName, 120, 72, 6 },
                                 { &profileCountry, 150, 90, 6 },
                                 { &profileInstrument, 130, 90, 16 },
                                 { &roomId, 120, 90, 6 } };
        constexpr int chipsWidth = (60 + 16) + (70 - 1) + (74 + 8) + (70 + 6) + (70 + 6)
                                 + (64 + 6) + (70 + 16);
        int preferredTotal = 0, minimumTotal = 0, gapsTotal = 0;
        for (const auto& f : fields)
        {
            preferredTotal += f.preferred;
            minimumTotal += f.minimum;
            gapsTotal += f.gapAfter;
        }
        const int available = joinButton.getX() - 8 - x - chipsWidth - gapsTotal;
        const float shrink = preferredTotal > minimumTotal
            ? juce::jlimit (0.0f, 1.0f, static_cast<float> (preferredTotal - available)
                                            / static_cast<float> (preferredTotal - minimumTotal))
            : 0.0f;
        for (const auto& f : fields)
            place (*f.c, juce::roundToInt (f.preferred - shrink * (f.preferred - f.minimum)), f.gapAfter);

        place (listedButton, 60, 16);         // belongs to the room id
        place (intervalModeButton, 70, -1);   // segmented pair shares an edge
        place (realtimeModeButton, 74, 8);
        place (hangoutButton, 70);
        place (sonobusButton, 70);
        place (ninjamButton, 64);
        place (jamulusButton, 70, 16);

        // Status text takes whatever gap remains before Join, if any.
        const int statusWidth = joinButton.getX() - 8 - x;
        statusLabel.setVisible (statusWidth >= 40);
        statusLabel.setBounds (x, top.getY(), juce::jmax (0, statusWidth), top.getHeight());
    }

    if (audioSettingsPanel != nullptr && audioSettingsPanel->isVisible())
    {
        const auto width = juce::jmin (340, getWidth() - 16);
        audioSettingsPanel->setBounds (getWidth() - 8 - width, top.getBottom() + 4,
                                       width, audioSettingsPanel->preferredHeight());
    }
    bounds.removeFromTop (6);

    // Bottom deck (~120px, interval rooms only).
    if (intervalDeck != nullptr && intervalDeck->isVisible())
    {
        auto deckBounds = bounds.removeFromBottom (juce::jmin (130, bounds.getHeight() / 3));
        intervalDeck->setBounds (deckBounds);
        bounds.removeFromBottom (6);
    }

    // Full screen: the opaque hangout view covers everything else.
    if (hangoutFullScreen && hangoutWindow == nullptr)
        hangoutView->setBounds (getLocalBounds());

    // Right rail: chat in a framed panel, resizable from the divider.
    // The left rail keeps its own width; the chat rail may grow until the
    // centre would drop below a usable width.
    const auto leftRailWidth = juce::jmin (250, bounds.getWidth() / 5);
    const auto maxChatWidth = juce::jmax (220, bounds.getWidth() - leftRailWidth - 8 - 12 - 320);
    chatRailWidth = juce::jlimit (220, maxChatWidth, chatRailWidth);
    auto right = bounds.removeFromRight (chatRailWidth).withTrimmedRight (8);
    if (hangoutActive && hangoutSettings != nullptr && hangoutSettings->isVisible())
    {
        // The owner's stream settings sit above the chat, which keeps at
        // least enough room for a few messages.
        const auto height = juce::jmin (hangoutSettings->preferredHeight(), right.getHeight() - 140);
        hangoutSettings->setBounds (right.removeFromTop (juce::jmax (0, height)));
        right.removeFromTop (6);
    }
    chatPanelBounds = right;
    {
        auto inner = right.reduced (6);
        auto inputRow = inner.removeFromBottom (32);
        chatSendButton.setBounds (inputRow.removeFromRight (60).reduced (2, 2));
        inputRow.removeFromRight (4);
        chatInput.setBounds (inputRow.reduced (0, 2));
        inner.removeFromBottom (4);
        chatLog.setBounds (inner);
    }
    if (chatDivider != nullptr)
        chatDivider->setBounds (bounds.removeFromRight (12));
    else
        bounds.removeFromRight (12);

    // Left rail (~240px).
    auto left = bounds.removeFromLeft (leftRailWidth);
    {
        int y = left.getY() + 2;
        auto row = [&] (juce::Component& c, int h) { c.setBounds (left.getX() + 6, y, left.getWidth() - 12, h); y += h + 5; };
        auto heading = [&] (juce::Label& label)
        {
            y += 4;
            label.setBounds (left.getX() + 2, y, left.getWidth() - 8, 18);
            y += 20;
        };

        // Room directory takes the flexible top portion; the refresh
        // control sits on the heading row instead of a full-width button.
        heading (roomsHeading);
        refreshRoomsButton.setBounds (left.getRight() - 6 - 64, roomsHeading.getY() - 2, 64, 22);
        if (jamulusDirectoryBox.isVisible())
            row (jamulusDirectoryBox, 26);
        const int fixedBelow = 24 + 28 + 5 + 30 + 5 + 24 + 28 + 5 + 2 * 26 + 24 + 10 + 100;
        const int listH = juce::jmax (100, left.getBottom() - y - fixedBelow);
        publicRoomList.setBounds (left.getX() + 6, y, left.getWidth() - 12, listH);
        y += listH + 5;

        heading (cameraHeading);
        row (cameraBox, 28);
        row (cameraToggleButton, 30);

        heading (sessionHeading);
        row (micMuteButton, 28);
        row (metronomeButton, 26);
        y -= 3;
        metronomeVolume.setBounds (left.getX() + 30, y, left.getWidth() - 36, 22);
        y += 22 + 5;
        row (monitorButton, 26);
        y += 4;
        if (localTile != nullptr)
            localTile->setBounds (left.getX() + 6, y, left.getWidth() - 12,
                                  juce::jmax (60, left.getBottom() - y - 4));
    }
    bounds.removeFromLeft (8);

    // Centre: the user strips, in two rows, use the whole area. The video
    // wall lives in its own window.
    // A hangout's stage takes their place unless it has its own window.
    const auto stageInline = hangoutActive && hangoutWindow == nullptr;
    peerViewport.setVisible (! stageInline);
    peerViewport.setBounds (bounds);
    layoutPeerStrips();
    if (stageInline && ! hangoutFullScreen)
        hangoutView->setBounds (bounds);
    if (hangoutSettings != nullptr && ! hangoutActive)
        hangoutSettings->setVisible (false);
    if (hangoutView != nullptr)
        hangoutView->setCovered (stageInline && audioSettingsPanel != nullptr && audioSettingsPanel->isVisible()
                                 && audioSettingsPanel->getBounds().intersects (hangoutView->getBounds()));
}

void NativeRoomView::paint (juce::Graphics& g)
{
    g.fillAll (bgColour);

    if (! chatPanelBounds.isEmpty())
    {
        const auto panel = chatPanelBounds.toFloat().reduced (0.5f);
        g.setColour (panelColour);
        g.fillRoundedRectangle (panel, 8.0f);
        g.setColour (lineColour);
        g.drawRoundedRectangle (panel, 8.0f, 1.0f);
    }
}

} // namespace ninjam
