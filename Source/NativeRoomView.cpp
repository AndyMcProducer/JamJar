#include "NativeRoomView.h"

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

juce::String flagEmoji (const juce::String& country)
{
    // Regional-indicator pairs need surrogate handling in JUCE strings; the
    // strip only uses this as a small badge, so the plain code is enough.
    return country.toUpperCase();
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

    void clear() { image = {}; repaint(); }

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
            g.setColour (mutedColour);
            g.setFont (uiFont (11.0f));
            g.drawFittedText ("NO VIDEO", getLocalBounds(),
                              juce::Justification::centred, 1);
        }
    }

private:
    juce::Image image;
};

// ---------------------------------------------------------------------------
// Peer strip
// ---------------------------------------------------------------------------

class NativeRoomView::PeerStrip final : public juce::Component,
                                        private juce::Timer
{
public:
    PeerStrip (NativeRoomView& owner, const juce::String& id)
        : view (owner), peerId (id)
    {
        cameraTile.setOpaque (true);
        addAndMakeVisible (cameraTile);
        startTimerHz (30);

        muteButton.setClickingTogglesState (true);
        muteButton.setButtonText ("M");
        muteButton.setTooltip ("Mute this peer");
        muteButton.onClick = [this]
        {
            const auto muted = muteButton.getToggleState();
            view.recordPeerMix (peerId, makeObjectVar ({ { "muted", muted } }));
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId },
                                                   { "muted", muted } }));
        };
        addAndMakeVisible (muteButton);

        soloButton.setClickingTogglesState (true);
        soloButton.setButtonText ("S");
        soloButton.setTooltip ("Solo this peer");
        soloButton.onClick = [this]
        {
            const auto solo = soloButton.getToggleState();
            view.recordPeerMix (peerId, makeObjectVar ({ { "solo", solo } }));
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId },
                                                   { "solo", solo } }));
        };
        addAndMakeVisible (soloButton);

        fader.setSliderStyle (juce::Slider::LinearVertical);
        fader.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        fader.setRange (0.0, 200.0, 1.0);
        fader.setValue (100.0, juce::dontSendNotification);
        fader.setTooltip ("Peer level (0-200%)");
        fader.onValueChange = [this]
        {
            const auto gain = fader.getValue() / 100.0;
            view.recordPeerMix (peerId, makeObjectVar ({ { "gain", gain } }));
            if (fader.isMouseButtonDown())
            {
                pendingGain = gain;
                return;
            }
            pendingGain.reset();
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId },
                                                   { "gain", gain } }));
        };
        fader.onDragEnd = [this]
        {
            if (pendingGain.has_value())
            {
                view.dispatchCommand ("room.peerMix",
                                      makeObjectVar ({ { "peerId", peerId },
                                                       { "gain", *pendingGain } }));
                pendingGain.reset();
            }
        };
        addAndMakeVisible (fader);
    }

    void timerCallback() override
    {
        // Covers track clicks that never produce a drag end.
        if (pendingGain.has_value() && ! fader.isMouseButtonDown())
        {
            view.dispatchCommand ("room.peerMix",
                                  makeObjectVar ({ { "peerId", peerId },
                                                   { "gain", *pendingGain } }));
            pendingGain.reset();
        }
    }

    ~PeerStrip() override { stopTimer(); }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (panelColour);
        g.setColour (lineColour);
        g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (0.5f), 8.0f, 1.0f);

        auto r = getLocalBounds().reduced (8);
        auto top = r.removeFromTop (static_cast<int> (r.getWidth() * 0.72f));
        auto info = r.removeFromTop (44);
        auto controls = r.removeFromBottom (30);

        // identity
        g.setColour (textColour);
        g.setFont (uiFont (12.0f, true));
        g.drawText (displayName, info.removeFromTop (16).reduced (2, 0),
                    juce::Justification::centredLeft, 1);
        g.setColour (mutedColour);
        g.setFont (uiFont (9.5f));
        juce::String sub = instrument.isNotEmpty() ? instrument : "REMOTE PEER";
        if (host) sub += juce::String (juce::CharPointer_UTF8 ("  ·  HOST"));
        g.drawText (sub, info.reduced (2, 0),
                    juce::Justification::centredLeft, 1);

        // level meter
        auto meter = controls.removeFromRight (6);
        g.setColour (juce::Colour (0xff06090d));
        g.fillRect (meter.toFloat());
        auto fillH = juce::jlimit (0.0f, 1.0f, level) * static_cast<float> (meter.getHeight());
        g.setColour (level > 0.85f ? coralColour : (level > 0.6f ? amberColour : limeColour));
        g.fillRect (meter.withY (meter.getBottom() - static_cast<int> (fillH))
                         .toFloat());

        // M/S + fader bounds are assigned in resized() alongside the meter.
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (8);
        auto top = r.removeFromTop (static_cast<int> (r.getWidth() * 0.72f));
        cameraTile.setBounds (top);
        r.removeFromTop (44); // identity row
        auto controls = r.removeFromBottom (30);
        controls.removeFromRight (6); // meter gutter
        auto buttons = controls.removeFromLeft (44);
        muteButton.setBounds (buttons.removeFromTop (14).reduced (1));
        soloButton.setBounds (buttons.removeFromTop (14).withY (buttons.getY() + 2).reduced (1));
        fader.setBounds (controls.reduced (4, 2));
    }

    void setInfo (const juce::String& name, const juce::String& instrumentText,
                  const juce::String& country, bool isHost)
    {
        displayName = name;
        instrument = instrumentText;
        host = isHost;
        flag = flagEmoji (country);
        repaint();
    }

    void setLevel (float peak) { level = juce::jlimit (0.0f, 1.0f, peak); repaint(); }

    void setMix (bool muted, bool solo)
    {
        muteButton.setToggleState (muted, juce::dontSendNotification);
        soloButton.setToggleState (solo, juce::dontSendNotification);
    }

    void setGain (double gain01to2)
    {
        if (! fader.isMouseButtonDown())
            fader.setValue (juce::jlimit (0.0, 200.0, gain01to2 * 100.0),
                            juce::dontSendNotification);
    }

    void setCameraJpeg (const std::vector<std::uint8_t>& jpeg)
    {
        if (! jpeg.empty())
            cameraTile.setJpeg (jpeg);
    }

    VideoTile& tile() { return cameraTile; }

    const juce::String peerId;

private:
    NativeRoomView& view;
    VideoTile cameraTile;
    juce::ToggleButton muteButton;
    juce::ToggleButton soloButton;
    juce::Slider fader;
    std::optional<double> pendingGain;
    juce::String displayName { "Peer" };
    juce::String instrument;
    juce::String flag;
    bool host = false;
    float level = 0.0f;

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

        juce::Path arc;
        arc.addArc (c.x - radius * 0.82f, c.y - radius * 0.82f,
                    radius * 1.64f, radius * 1.64f,
                    juce::MathConstants<float>::halfPi,
                    juce::MathConstants<float>::halfPi
                        + static_cast<float> (juce::MathConstants<float>::twoPi * progress));
        g.setColour (amberColour);
        g.strokePath (arc, juce::PathStrokeType (3.0f,
            juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        g.setColour (textColour);
        g.setFont (uiFont (10.0f, true));
        g.drawFittedText (juce::String (currentInterval),
                          juce::Rectangle<int> ((int) (c.x - radius), (int) (c.y - radius * 0.55f),
                                                (int) (radius * 2), (int) (radius * 1.1f)),
                          juce::Justification::centred, 1);
        g.setFont (uiFont (7.5f));
        g.setColour (mutedColour);
        g.drawFittedText ("LOOP", juce::Rectangle<int> ((int) c.x - 20, (int) (c.y + radius * 0.15f), 40, 12),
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
        g.drawText ("Interval " + juce::String (currentInterval)
                        + (pendingBpm > 0.0 ? juce::String (juce::CharPointer_UTF8 ("   → next: ")) + juce::String (pendingBpm, 0)
                                              + " BPM / " + juce::String (pendingBpi) + " BPI"
                                            : ""),
                    r.reduced (2, 0), juce::Justification::centredLeft, 1);
    }

    void update (double bpmIn, int bpiIn, double intervalSecondsIn,
                 juce::int64 intervalId, double progressIn, int beatIn,
                 double pendingBpmIn, int pendingBpiIn)
    {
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
        auto roomName = propString (room, "roomId");
        if (roomName.isEmpty()) roomName = propString (room, "room");
        if (roomName.isEmpty()) roomName = propString (room, "id");
        if (roomName.isEmpty()) roomName = propString (room, "name");
        g.drawText (roomName, r.removeFromTop (18), juce::Justification::centredLeft, 1);

        g.setFont (uiFont (10.0f));
        g.setColour (mutedColour);
        juce::String detail = propString (room, "kind") + juce::String (juce::CharPointer_UTF8 ("  ·  "))
                            + propString (room, "mode");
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

juce::String countryCodeFromLabel (const juce::String& label)
{
    const auto open = label.lastIndexOfChar ('(');
    const auto close = label.lastIndexOfChar (')');
    if (open >= 0 && close > open)
        return label.substring (open + 1, close).toUpperCase();
    if (label.length() == 2)
        return label.toUpperCase();
    return {};
}

} // namespace

NativeRoomView::NativeRoomView (CompanionEngine& engineRef)
    : engine (engineRef)
{
    setOpaque (true);

    juce::PropertiesFile::Options profileOptions;
    profileOptions.applicationName = "JamJar";
    profileOptions.filenameSuffix = ".settings";
    profileOptions.folderName = "JamJar";
    profileOptions.osxLibrarySubFolder = "Application Support";
    profileOptions.storageFormat = juce::PropertiesFile::storeAsXML;
    profileSettings = std::make_unique<juce::PropertiesFile> (profileOptions);

    // --- top bar ---
    profileName.setTextToShowWhenEmpty ("Display name", mutedColour);
    profileName.setText (profileSettings->getValue ("profile.name"));
    for (const auto* country : kCountries)
        profileCountry.addItem (juce::CharPointer_UTF8 (country), profileCountry.getNumItems() + 1);
    const auto savedCountry = profileSettings->getValue ("profile.country");
    for (int i = 1; i <= profileCountry.getNumItems(); ++i)
        if (countryCodeFromLabel (profileCountry.getItemText (i)) == savedCountry)
            profileCountry.setSelectedId (i, juce::dontSendNotification);
    profileInstrument.setTextToShowWhenEmpty ("Instrument", mutedColour);
    profileInstrument.setText (profileSettings->getValue ("profile.instrument"));
    roomId.setTextToShowWhenEmpty ("room-id", mutedColour);
    roomId.setInputRestrictions (64, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-");
    intervalModeButton.setClickingTogglesState (true);
    realtimeModeButton.setClickingTogglesState (true);
    intervalModeButton.setToggleState (true, juce::dontSendNotification);
    intervalModeButton.onClick = [this]
    {
        intervalModeButton.setToggleState (true, juce::dontSendNotification);
        realtimeModeButton.setToggleState (false, juce::dontSendNotification);
    };
    realtimeModeButton.onClick = [this]
    {
        realtimeModeButton.setToggleState (true, juce::dontSendNotification);
        intervalModeButton.setToggleState (false, juce::dontSendNotification);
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
        }
    };
    listedButton.setClickingTogglesState (true);
    listedButton.setToggleState (true, juce::dontSendNotification);
    listedButton.setTooltip ("List this room in the public directory");
    joinButton.onClick = [this] { joinOrLeave(); };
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
                     static_cast<juce::Component*> (&listedButton),
                     static_cast<juce::Component*> (&joinButton),
                     static_cast<juce::Component*> (&statusLabel) })
        addAndMakeVisible (*c);

    profileName.onTextChange = [this] { persistProfileFields(); };
    profileCountry.onChange = [this] { persistProfileFields(); };
    profileInstrument.onTextChange = [this] { persistProfileFields(); };

    // --- left rail ---
    roomListModel = std::make_unique<RoomListModel> (*this);
    publicRoomList.setModel (roomListModel.get());
    publicRoomList.setRowHeight (46);
    publicRoomList.setColour (juce::ListBox::backgroundColourId, juce::Colours::transparentBlack);
    publicRoomList.setColour (juce::ListBox::outlineColourId, lineColour);
    refreshRoomsButton.onClick = [this] { fetchPublicRooms(); };
    audioTypeBox.onChange = [this] { repopulateAudioDevices(); };
    audioInputBox.onChange = [this]
    {
        dispatchDeviceSelect();
    };
    audioOutputBox.onChange = [this]
    {
        dispatchDeviceSelect();
    };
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
    metronomeButton.setClickingTogglesState (true);
    metronomeButton.onClick = [this]
    {
        dispatchCommand ("metronome.set",
                         makeVarObject ({ { "enabled", metronomeButton.getToggleState() } }));
    };
    monitorButton.setClickingTogglesState (true);
    monitorButton.onClick = [this]
    {
        dispatchCommand ("mix.set",
                         makeVarObject ({ { "localMonitor", monitorButton.getToggleState() } }));
    };

    for (auto* c : { static_cast<juce::Component*> (&publicRoomList),
                     static_cast<juce::Component*> (&refreshRoomsButton),
                     static_cast<juce::Component*> (&audioTypeBox),
                     static_cast<juce::Component*> (&audioInputBox),
                     static_cast<juce::Component*> (&audioOutputBox),
                     static_cast<juce::Component*> (&cameraBox),
                     static_cast<juce::Component*> (&cameraToggleButton),
                     static_cast<juce::Component*> (&metronomeButton),
                     static_cast<juce::Component*> (&monitorButton) })
        addAndMakeVisible (*c);

    // --- centre: peer strips + stage ---
    peerViewport.setViewedComponent (&peerStripHost, false);
    peerViewport.setScrollBarsShown (true, false);
    peerViewport.setScrollBarThickness (8);
    addAndMakeVisible (peerViewport);

    stageTile = new VideoTile();
    stageTile->setOpaque (true);
    addAndMakeVisible (*stageTile);
    localTile = new VideoTile();
    localTile->setOpaque (true);
    addAndMakeVisible (*localTile);

    // --- right rail: chat ---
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

    startTimerHz (20);
    loadProfile();
    dispatchCommand ("hardware.refresh");
    fetchPublicRooms();
}

NativeRoomView::~NativeRoomView()
{
    stopTimer();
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
    profileSettings->setValue ("profile.instrument", profileInstrument.getText());
    profileSettings->saveIfNeeded();
}

// ---------------------------------------------------------------------------
// Join / leave
// ---------------------------------------------------------------------------

void NativeRoomView::joinOrLeave()
{
    const auto room = propVar (lastState, "room");
    if (propBool (room, "connected") || propBool (room, "joinRequested"))
    {
        dispatchCommand ("room.leave");
        return;
    }

    const auto id = roomId.getText().trim();
    if (id.isEmpty())
    {
        statusLabel.setText ("Enter a room id first.", juce::dontSendNotification);
        return;
    }

    const auto isHangout = hangoutButton.getToggleState();
    const auto mode = (isHangout || realtimeModeButton.getToggleState())
                          ? "realtime"
                          : "interval";
    auto payload = makeVarObject (
        { { "roomId", id },
          { "displayName", profileName.getText().trim().isNotEmpty()
                              ? profileName.getText().trim()
                              : juce::String ("JamJar musician") },
          { "mode", mode },
          { "kind", isHangout ? "hangout" : "jam" },
          { "listed", listedButton.getToggleState() } });

    const auto country = countryCodeFromLabel (profileCountry.getText());
    if (country.isNotEmpty())
        payload.getDynamicObject()->setProperty ("country", country);
    if (profileInstrument.getText().trim().isNotEmpty())
        payload.getDynamicObject()->setProperty ("instrument",
                                                  profileInstrument.getText().trim());

    dispatchCommand ("room.join", payload);
}

void NativeRoomView::joinListedRoom (const juce::String& id,
                                     const juce::String& kind,
                                     const juce::String& mode)
{
    roomId.setText (id, juce::dontSendNotification);

    // Mirror the directory entry's signal path so the join payload matches
    // what the room was advertised as (hangout rooms force realtime).
    const auto isHangout = kind == "hangout";
    hangoutButton.setToggleState (isHangout, juce::dontSendNotification);
    const auto wantRealtime = isHangout || mode == "realtime";
    realtimeModeButton.setToggleState (wantRealtime, juce::dontSendNotification);
    intervalModeButton.setToggleState (! wantRealtime, juce::dontSendNotification);

    joinOrLeave();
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

void NativeRoomView::fetchPublicRooms()
{
    const auto signaling = propString (propVar (lastState, "transport"), "signalingUrl");
    if (signaling.isEmpty())
        return;

    juce::String url = signaling;
    url = url.replace ("wss://", "https://").replace ("ws://", "http://");
    while (url.endsWithChar ('/'))
        url = url.substring (0, url.length() - 1);
    url += "/rooms";

    refreshRoomsButton.setButtonText (juce::CharPointer_UTF8 ("Scanning…"));
    refreshRoomsButton.setEnabled (false);

    std::thread ([this, url]
    {
        juce::String body;
        juce::String error;
        try
        {
            body = juce::URL (url).readEntireTextStream();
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

        juce::MessageManager::callAsync ([this, rooms = std::move (rooms), error]
        {
            if (error.isEmpty())
            {
                roomListModel->rooms = rooms;
                publicRoomList.updateContent();
                refreshRoomsButton.setButtonText ("Refresh");
            }
            else
            {
                statusLabel.setText (error, juce::dontSendNotification);
                refreshRoomsButton.setButtonText ("Refresh");
            }
            refreshRoomsButton.setEnabled (true);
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
}

void NativeRoomView::dispatchDeviceSelect()
{
    const auto type = audioTypeBox.getText();
    auto input = audioInputBox.getText();
    auto output = audioOutputBox.getText();
    if (type.isEmpty())
        return;

    // Drivers without separate input/output endpoints (e.g. ASIO) require
    // both names to identify the same device. Each combo fires its own
    // change event, so mirror whichever side the user just picked instead of
    // sending a mismatched pair the engine must reject.
    if (! audioTypeHasSeparateIO)
    {
        if (input.isNotEmpty())
            output = input;
        else if (output.isNotEmpty())
            input = output;
    }

    dispatchCommand ("device.select",
                     makeVarObject ({ { "type", type },
                                      { "input", input },
                                      { "output", output } }));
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
               + propString (catalog, "selectedOutput");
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
        if (audioInputBox.getItemText (i) == selInput)
            audioInputBox.setSelectedId (i, juce::dontSendNotification);
    for (int i = 1; i <= audioOutputBox.getNumItems(); ++i)
        if (audioOutputBox.getItemText (i) == selOutput)
            audioOutputBox.setSelectedId (i, juce::dontSendNotification);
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
}

void NativeRoomView::applyState (const juce::var& state)
{
    lastState = state;

    const auto audio = propVar (state, "audio");
    audioRunning = propBool (audio, "running");

    const auto hardware = propVar (state, "hardware");
    applyAudioCatalog (hardware);
    applyCameraCatalog (hardware);

    const auto metronome = propVar (state, "metronome");
    metronomeButton.setToggleState (propBool (metronome, "enabled"),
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
    const auto intervalMode = propString (room, "mode") != "realtime";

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
    intervalDeck->setVisible (showDeck);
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
        intervalDeck->update (bpm, static_cast<int> (bpi), intervalSeconds,
                              currentInterval, progress, currentBeat,
                              propNumber (pending, "bpm", 0.0),
                              static_cast<int> (propNumber (pending, "bpi", 0.0)));
    }

    // Camera running state mirrors the video block.
    cameraRunning = propBool (video, "running") || propBool (video, "requested");
    cameraToggleButton.setButtonText (cameraRunning ? "Stop camera" : "Start camera");
    cameraToggleButton.setClickingTogglesState (false);

    // Chat echo of the last locally sent preview.
    const auto preview = propString (chat, "lastPreview");
    if (! preview.isEmpty() && preview != lastChatPreview)
    {
        lastChatPreview = preview;
        // sendChat already echoes; nothing further to do natively.
    }

    syncPeerStrips (room, video);
    updateStageTile (video);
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

            strip->setInfo (propString (peerValue, "displayName"),
                            propString (peerValue, "instrument"),
                            propString (peerValue, "country"),
                            propBool (peerValue, "host"));
            strip->setLevel (static_cast<float> (propNumber (peerValue, "intervalPeak", 0.0)));

            if (const auto mix = peerMixState (peerId); mix.getDynamicObject() != nullptr)
            {
                strip->setMix (propBool (mix, "muted", false),
                               propBool (mix, "solo", false));
                strip->setGain (propNumber (mix, "gain", 1.0));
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

    // Lay strips out horizontally inside the host component.
    constexpr int stripWidth = 190;
    constexpr int stripHeight = 190;
    const int count = static_cast<int> (peerStrips.size());
    peerStripHost.setSize (juce::jmax (1, count) * stripWidth + 8,
                           stripHeight + 8);
    for (int i = 0; i < count; ++i)
        peerStrips[static_cast<size_t> (i)]->setBounds (4 + i * stripWidth, 4,
                                                        stripWidth - 8, stripHeight);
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
        localTile->setVisible (localGen != 0);

    if (stagePeer.isEmpty())
    {
        stagePeerId.clear();
        if (stageTile != nullptr)
            stageTile->clear();
        return;
    }
    stagePeerId = stagePeer;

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

    // Top bar (~38px).
    auto top = bounds.removeFromTop (38);
    {
        int x = top.getX() + 8;
        auto place = [&] (juce::Component& c, int w)
        {
            c.setBounds (x, top.getY(), w, top.getHeight());
            x += w + 6;
        };
        place (profileName, 130);
        place (profileCountry, 170);
        place (profileInstrument, 120);
        place (roomId, 110);
        place (intervalModeButton, 74);
        place (realtimeModeButton, 78);
        place (hangoutButton, 70);
        place (listedButton, 62);
        place (joinButton, 56);
        statusLabel.setBounds (x + 8, top.getY(),
                               juce::jmax (40, top.getRight() - x - 16),
                               top.getHeight());
    }
    bounds.removeFromTop (6);

    // Bottom deck (~120px, interval rooms only).
    if (intervalDeck != nullptr && intervalDeck->isVisible())
    {
        auto deckBounds = bounds.removeFromBottom (juce::jmin (130, bounds.getHeight() / 3));
        intervalDeck->setBounds (deckBounds);
        bounds.removeFromBottom (6);
    }

    // Right rail: chat (~280px).
    auto right = bounds.removeFromRight (juce::jmin (300, bounds.getWidth() / 4));
    {
        auto inputRow = right.removeFromBottom (30);
        chatSendButton.setBounds (inputRow.removeFromRight (56).reduced (2, 4));
        chatInput.setBounds (inputRow.reduced (2, 4));
        chatLog.setBounds (right.reduced (6));
    }
    bounds.removeFromRight (8);

    // Left rail (~240px).
    auto left = bounds.removeFromLeft (juce::jmin (250, bounds.getWidth() / 5));
    {
        int y = left.getY() + 4;
        auto row = [&] (juce::Component& c, int h) { c.setBounds (left.getX() + 6, y, left.getWidth() - 12, h); y += h + 5; };
        // Room list takes the flexible top portion.
        const int listH = juce::jmax (120, left.getHeight() / 2 - 40);
        publicRoomList.setBounds (left.getX() + 6, y, left.getWidth() - 12, listH);
        y += listH + 5;
        row (refreshRoomsButton, 26);
        row (audioTypeBox, 26);
        row (audioInputBox, 26);
        row (audioOutputBox, 26);
        row (cameraBox, 26);
        row (cameraToggleButton, 28);
        row (metronomeButton, 26);
        row (monitorButton, 26);
        if (localTile != nullptr)
            localTile->setBounds (left.getX() + 6, y, left.getWidth() - 12,
                                  juce::jmax (60, left.getBottom() - y - 4));
    }
    bounds.removeFromLeft (8);

    // Centre: peer strips top, stage below.
    const int stripAreaH = juce::jmin (210, bounds.getHeight() / 2);
    peerViewport.setBounds (bounds.getX(), bounds.getY(), bounds.getWidth(), stripAreaH);
    auto stage = bounds.withY (bounds.getY() + stripAreaH + 6)
                     .withHeight (bounds.getHeight() - stripAreaH - 6);

    if (stageTile != nullptr)
        stageTile->setBounds (stage);
}

void NativeRoomView::paint (juce::Graphics& g)
{
    g.fillAll (bgColour);
}

} // namespace ninjam
