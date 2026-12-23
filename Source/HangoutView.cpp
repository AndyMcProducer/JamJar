#include "HangoutView.h"
#include "CountryFlags.h"

#include <juce_graphics/juce_graphics.h>
#include <juce_gui_extra/juce_gui_extra.h>

#include <algorithm>
#include <cmath>
#include <utility>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#endif

namespace ninjam
{

namespace
{

const juce::Colour hangoutPanel  { 0xff111a24 };
const juce::Colour hangoutLine   { 0xff22303d };
const juce::Colour hangoutText   { 0xffe8eef6 };
const juce::Colour hangoutMuted  { 0xff7d8b99 };
const juce::Colour hangoutLime   { 0xffc7fa4c };
const juce::Colour hangoutAmber  { 0xfff9bf5a };
const juce::Colour hangoutBlue   { 0xff5aa9ff };
const juce::Colour hangoutCoral  { 0xffff6b6b };
const juce::Colour defaultStage  { 0xff101318 };

constexpr int chatColumnWidth = 340;

juce::Font hangoutFont (float size, bool bold = false)
{
    return juce::Font (juce::FontOptions (size, juce::Font::plain)
                           .withStyle (bold ? "Bold" : "Regular"));
}

juce::var prop (const juce::var& object, const char* name)
{
    const auto* dyn = object.getDynamicObject();
    return dyn != nullptr ? dyn->getProperty (name) : juce::var {};
}

juce::String text (const juce::var& object, const char* name)   { return prop (object, name).toString(); }
bool flag (const juce::var& object, const char* name)           { return static_cast<bool> (prop (object, name)); }
juce::int64 number (const juce::var& object, const char* name)  { return static_cast<juce::int64> (prop (object, name)); }

juce::var makeFields (std::initializer_list<std::pair<const char*, juce::var>> items)
{
    auto* object = new juce::DynamicObject();
    for (const auto& item : items)
        object->setProperty (item.first, item.second);
    return juce::var { object };
}

struct Game { juce::String id, name; int maxPlayers = 8; };

// The server's games, in menu order: a new game needs no new app.
std::vector<Game> gamesOf (const juce::var& hangout)
{
    std::vector<Game> games;
    if (const auto* items = prop (hangout, "games").getArray())
        for (const auto& item : *items)
            if (const auto id = text (item, "id"), name = text (item, "name"); id.isNotEmpty() && name.isNotEmpty())
                games.push_back ({ id, name, juce::jlimit (1, 8, (int) number (item, "maxPlayers")) });
    if (games.empty())   // a server that does not give its list
        games = { { "battleships", "Battleships" }, { "three-card-stud", "3 Life 3 Card Stud" } };
    return games;
}

Game findGame (const juce::var& hangout, const juce::String& id)
{
    for (const auto& game : gamesOf (hangout))
        if (game.id == id)
            return game;
    return { id, id };
}

bool listHas (const juce::var& list, const juce::String& id)
{
    if (const auto* items = list.getArray())
        for (const auto& item : *items)
            if (item.toString() == id)
                return true;
    return false;
}

juce::Colour stageColour (const juce::String& hex)
{
    if (hex.length() == 7 && hex[0] == '#' && hex.substring (1).containsOnly ("0123456789abcdefABCDEF"))
        return juce::Colour (0xff000000u | static_cast<juce::uint32> (hex.substring (1).getHexValue32()));
    return defaultStage;
}

// Links that come from the room (a page, or the owner's tip jar) only reach
// the system browser when they are plain https links to a known site.
bool isLinkTo (const juce::String& url, std::initializer_list<const char*> domains)
{
    if (! url.startsWith ("https://") || url.length() > 2048)
        return false;
    const auto host = url.substring (8).upToFirstOccurrenceOf ("/", false, false)
                                       .upToFirstOccurrenceOf ("?", false, false)
                                       .upToFirstOccurrenceOf ("#", false, false).toLowerCase();
    if (host.isEmpty() || host.containsAnyOf ("@:\\ "))
        return false;
    for (const auto* domain : domains)
        if (host == domain || host.endsWith ("." + juce::String (domain)))
            return true;
    return false;
}

bool openExternally (const juce::String& url, std::initializer_list<const char*> domains)
{
    return isLinkTo (url, domains) && juce::URL (url).launchInDefaultBrowser();
}

juce::String originOf (const juce::String& url)
{
    const auto scheme = url.indexOf ("://");
    if (scheme < 0)
        return {};
    const auto end = url.indexOfAnyOf ("/?#", scheme + 3);
    return (end < 0 ? url : url.substring (0, end)).toLowerCase();
}

#if JUCE_WINDOWS
// WebView2 reads its extra browser arguments from the environment. The app
// sets one that accepts every camera and microphone request for its own page;
// the hangout browser shows other people's sites, so it must not inherit that.
// It asks for autoplay instead, so a shared stream starts with the room.
class ScopedBrowserArguments
{
public:
    ScopedBrowserArguments()
    {
        wchar_t buffer[2048] {};
        const auto length = GetEnvironmentVariableW (name, buffer, 2048);
        hadPrevious = length > 0 && length < 2048;
        if (hadPrevious)
            previous = buffer;
        SetEnvironmentVariableW (name, L"--autoplay-policy=no-user-gesture-required");
    }

    ~ScopedBrowserArguments()
    {
        SetEnvironmentVariableW (name, hadPrevious ? previous.c_str() : nullptr);
    }

private:
    static constexpr const wchar_t* name = L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS";
    std::wstring previous;
    bool hadPrevious = false;
};
#endif

} // namespace

// ---------------------------------------------------------------------------
// A camera picture, or the member's flag while there is none
// ---------------------------------------------------------------------------

class HangoutView::Tile final : public juce::Component
{
public:
    std::function<void()> onClick;

    // `source` names the camera: a change of source drops the old picture.
    void beginSource (const juce::String& newSource)
    {
        if (newSource == source)
            return;
        source = newSource;
        generation = 0;
        image = {};
        repaint();
    }

    void clearPicture()
    {
        generation = 0;
        if (image.isValid())
        {
            image = {};
            repaint();
        }
    }

    bool needs (std::uint64_t newGeneration) const { return newGeneration != 0 && newGeneration != generation; }

    void setImage (const juce::Image& newImage, std::uint64_t newGeneration)
    {
        generation = newGeneration;
        image = newImage;
        repaint();
    }

    void setCountry (const juce::String& code)
    {
        const auto wanted = code.trim().toUpperCase();
        if (wanted == countryCode)
            return;
        countryCode = wanted;
        flagArt.reset();
        if (const auto svg = countryFlagSvg (countryCode.toStdString()); ! svg.empty())
            if (const auto xml = juce::parseXML (juce::String (svg)))
                flagArt = juce::Drawable::createFromSVG (*xml);
        repaint();
    }

    void setCaption (const juce::String& newCaption)
    {
        if (caption != newCaption)
        {
            caption = newCaption;
            repaint();
        }
    }

    void setOutline (juce::Colour colour)
    {
        if (outline != colour)
        {
            outline = colour;
            repaint();
        }
    }

    void setLive (bool isLive)
    {
        if (live != isLive)
        {
            live = isLive;
            repaint();
        }
    }

    void paint (juce::Graphics& g) override
    {
        const auto area = getLocalBounds().toFloat();
        g.setColour (juce::Colour (0xff06090d));
        g.fillRoundedRectangle (area, 6.0f);
        if (image.isValid())
        {
            const auto scale = juce::jmin (area.getWidth() / (float) image.getWidth(),
                                           area.getHeight() / (float) image.getHeight());
            g.drawImage (image, juce::Rectangle<float> ((float) image.getWidth() * scale,
                                                        (float) image.getHeight() * scale)
                                    .withCentre (area.getCentre()));
        }
        else
        {
            if (flagArt != nullptr)
            {
                const juce::Graphics::ScopedSaveState state (g);
                const auto scale = juce::jmax (area.getWidth() / 60.0f, area.getHeight() / 40.0f);
                g.reduceClipRegion (getLocalBounds());
                flagArt->draw (g, 0.35f, juce::AffineTransform::scale (scale)
                                             .translated (area.getCentreX() - 30.0f * scale,
                                                          area.getCentreY() - 20.0f * scale));
            }
            g.setColour (hangoutText);
            g.setFont (hangoutFont (juce::jlimit (11.0f, 18.0f, area.getHeight() / 14.0f)));
            g.drawFittedText (caption, getLocalBounds().reduced (8), juce::Justification::centred, 3);
        }
        if (live)
        {
            const auto badge = juce::Rectangle<float> (12.0f, 12.0f, 46.0f, 20.0f);
            g.setColour (hangoutCoral);
            g.fillRoundedRectangle (badge, 5.0f);
            g.setColour (juce::Colours::black);
            g.setFont (hangoutFont (11.0f, true));
            g.drawText ("LIVE", badge, juce::Justification::centred, false);
        }
        if (! outline.isTransparent())
        {
            g.setColour (outline);
            g.drawRoundedRectangle (area.reduced (1.5f), 6.0f, 3.0f);
        }
    }

    void mouseUp (const juce::MouseEvent& event) override
    {
        if (onClick && event.mouseWasClicked() && getLocalBounds().contains (event.getPosition()))
            onClick();
    }

private:
    juce::Image image;
    juce::String source, countryCode, caption;
    std::unique_ptr<juce::Drawable> flagArt;
    juce::Colour outline { juce::Colours::transparentBlack };
    std::uint64_t generation = 0;
    bool live = false;
};

// ---------------------------------------------------------------------------
// One member of the bottom row
// ---------------------------------------------------------------------------

class HangoutView::Square final : public juce::Component
{
public:
    Square (HangoutView& viewToUse, const juce::String& id, bool isSelf)
        : peerId (id), self (isSelf), view (viewToUse)
    {
        tile.onClick = [this] { view.memberClicked (peerId); };
        tile.setMouseCursor (juce::MouseCursor::PointingHandCursor);
        addAndMakeVisible (tile);

        volume.setSliderStyle (juce::Slider::LinearHorizontal);
        volume.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        volume.setRange (0.0, 200.0, 1.0);
        volume.setValue (100.0, juce::dontSendNotification);
        volume.setDoubleClickReturnValue (true, 100.0);
        volume.setTooltip ("Volume (double-click for 100%)");
        volume.setColour (juce::Slider::trackColourId, hangoutLime.withAlpha (0.55f));
        volume.setColour (juce::Slider::backgroundColourId, hangoutLine);
        volume.setColour (juce::Slider::thumbColourId, hangoutText);
        volume.onValueChange = [this]
        {
            const auto gain = volume.getValue() / 100.0;
            view.host.recordPeerMix (peerId, makeFields ({ { "gain", gain } }));
            view.host.dispatch ("room.peerMix", makeFields ({ { "peerId", peerId }, { "gain", gain } }));
        };
        addChildComponent (volume);
        volume.setVisible (! self);
    }

    void setInfo (const juce::String& name, float level)
    {
        if (name != displayName)
        {
            displayName = name;
            repaint();
        }
        // About 20 dB/s of fall at the view's 20 Hz refresh.
        const auto wanted = level <= 0.000001f ? 0.0f
            : juce::jlimit (0.0f, 1.0f, (juce::Decibels::gainToDecibels (level) + 60.0f) / 66.0f);
        const auto shown = juce::jmax (wanted, meter - 0.016f);
        if (std::abs (shown - meter) > 0.001f)
        {
            meter = shown;
            repaint();
        }
    }

    void setGain (double gain)
    {
        if (! volume.isMouseButtonDown())
            volume.setValue (juce::jlimit (0.0, 200.0, gain * 100.0), juce::dontSendNotification);
    }

    void resized() override
    {
        auto area = getLocalBounds();
        volume.setBounds (area.removeFromBottom (18));
        nameArea = area.removeFromBottom (18);
        meterArea = area.removeFromBottom (5).withTrimmedTop (2);
        tile.setBounds (area);
    }

    void paint (juce::Graphics& g) override
    {
        g.setColour (hangoutLine);
        g.fillRect (meterArea);
        g.setColour (meter > 0.86f ? hangoutCoral : hangoutLime);
        g.fillRect (meterArea.withWidth (juce::roundToInt ((float) meterArea.getWidth() * meter)));
        g.setColour (self ? hangoutLime : hangoutText);
        g.setFont (hangoutFont (11.5f, true));
        g.drawText (self ? displayName + " (you)" : displayName, nameArea, juce::Justification::centred, true);
    }

    const juce::String peerId;
    const bool self;
    Tile tile;

private:
    HangoutView& view;
    juce::Slider volume;
    juce::String displayName;
    juce::Rectangle<int> nameArea, meterArea;
    float meter = 0.0f;
};

// ---------------------------------------------------------------------------
// The embedded browser that shows synced streams and games
// ---------------------------------------------------------------------------

class HangoutView::StageBrowser final : public juce::WebBrowserComponent
{
public:
    static bool isSupported()
    {
       #if JUCE_WINDOWS
        static const auto supported = juce::WebBrowserComponent::areOptionsSupported (baseOptions());
        return supported;
       #else
        return true;
       #endif
    }

    StageBrowser (const juce::String& serverOrigin, std::function<void (bool)> onChat,
                  std::function<void (const juce::String&)> onProblem)
        : juce::WebBrowserComponent (baseOptions()
              .withNativeIntegrationEnabled()
              .withEventListener ("hangoutChat", [onChat = std::move (onChat)] (juce::var isShown)
              {
                  onChat (static_cast<bool> (isShown));
              })),
          origin (serverOrigin),
          problem (std::move (onProblem))
    {
    }

    bool pageAboutToLoad (const juce::String& url) override
    {
       #if JUCE_WINDOWS
        // Only the top page is reported here on Windows (other platforms also
        // report the players inside it): that must stay the room's server.
        return url.startsWithIgnoreCase ("about:") || originOf (url) == origin;
       #else
        juce::ignoreUnused (url);
        return true;
       #endif
    }

    void newWindowAttemptingToLoad (const juce::String& url) override
    {
        openExternally (url, { "hearthis.at", "youtube.com", "twitch.tv", "tiktok.com", "instagram.com" });
    }

    void pageFinishedLoading (const juce::String&) override { problem ({}); }

    bool pageLoadHadNetworkError (const juce::String&) override
    {
        problem ("The room's server could not show this stream.");
        return false;
    }

private:
    static Options baseOptions()
    {
        // Its own profile: WebView2 refuses to share one between browsers
        // started with different arguments.
        const auto profile = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                 .getChildFile ("JamJar").getChildFile ("hangout-browser");
        return Options {}
            .withBackend (Options::Backend::webview2)
            .withKeepPageLoadedWhenBrowserIsHidden()
            .withWinWebView2Options (Options::WinWebView2 {}
                .withUserDataFolder (profile)
                .withStatusBarDisabled()
                .withBackgroundColour (defaultStage));
    }

    const juce::String origin;
    std::function<void (const juce::String&)> problem;
};

// ---------------------------------------------------------------------------
// HangoutView
// ---------------------------------------------------------------------------

HangoutView::HangoutView (CompanionEngine& engineToUse, HangoutHost hostToUse)
    : engine (engineToUse), host (std::move (hostToUse))
{
    setOpaque (true);

    titleLabel.setFont (hangoutFont (18.0f, true));
    titleLabel.setColour (juce::Label::textColourId, hangoutText);
    titleLabel.setMinimumHorizontalScale (1.0f);
    addAndMakeVisible (titleLabel);

    stageTile = std::make_unique<Tile>();
    addAndMakeVisible (*stageTile);

    squaresViewport.setViewedComponent (&squaresHost, false);
    squaresViewport.setScrollBarsShown (false, true);
    squaresViewport.setScrollBarThickness (6);
    addAndMakeVisible (squaresViewport);

    for (auto* button : { &unsoloButton, &playGameButton, &stopGameButton, &tipJarButton })
        addChildComponent (button);
    for (auto* button : { &fullScreenButton, &popOutButton, &leaveButton })
        addAndMakeVisible (button);
    playGameButton.getProperties().set ("primary", true);
    stopGameButton.getProperties().set ("danger", true);
    leaveButton.getProperties().set ("danger", true);

    unsoloButton.onClick = [this] { clearSolos(); };
    playGameButton.onClick = [this]
    {
        joinedGameKey = text (hangout, "streamGame");
        updateStage();
    };
    stopGameButton.onClick = [this]
    {
        closeBrowser();
        host.dispatch ("room.hangoutSettings", makeFields ({ { "streamMode", "webcam" },
                                                             { "streamGame", "" },
                                                             { "streamActive", false } }));
    };
    tipJarButton.onClick = [this] { openTipJar(); };
    fullScreenButton.onClick = [this] { host.toggleFullScreen(); };
    popOutButton.onClick = [this] { host.togglePopOut(); };
    leaveButton.onClick = [this] { host.leave(); };
}

HangoutView::~HangoutView()
{
    browser.reset();
    squaresViewport.setViewedComponent (nullptr, false);
}

bool HangoutView::isActive (const juce::var& state)
{
    const auto room = prop (state, "room");
    return text (room, "kind") == "hangout" && flag (room, "connected")
        && prop (room, "hangout").getDynamicObject() != nullptr;
}

void HangoutView::update (const juce::var& state, const juce::String& ownCountry)
{
    const auto room = prop (state, "room");
    hangout = prop (room, "hangout");
    roomId = text (room, "id");
    selfId = text (room, "peerId");
    country = ownCountry;
    owner = selfId.isNotEmpty() && text (hangout, "ownerPeerId") == selfId;

    auto url = text (prop (state, "transport"), "signalingUrl").trim();
    url = url.startsWithIgnoreCase ("wss://") ? "https://" + url.substring (6)
        : url.startsWithIgnoreCase ("ws://")  ? "http://" + url.substring (5)
                                              : juce::String {};
    baseUrl = url.trimCharactersAtEnd ("/");

    // The browser belongs to the window it was made in, so moving the view
    // to or from its pop-out window needs a new one.
    if (browser != nullptr && browserTopLevel != getTopLevelComponent())
        closeBrowser();

    if (const auto colour = stageColour (text (hangout, "streamBg")); colour != background)
    {
        background = colour;
        repaint();
    }

    syncSquares (state);
    updateStage();
    updateFrames (prop (state, "video"));
}

void HangoutView::close()
{
    closeBrowser();
    hangout = juce::var {};
    joinedGameKey.clear();
    selectingPlayers = false;
    squares.clear();
    stageTile->beginSource ({});
}

void HangoutView::setCovered (bool isCovered)
{
    if (covered != isCovered)
    {
        covered = isCovered;
        updateBrowserVisibility();
    }
}

void HangoutView::setFullScreen (bool isFullScreen)
{
    fullScreen = isFullScreen;
    fullScreenButton.setButtonText (fullScreen ? "Exit full screen" : "Full screen");
    resized();
}

void HangoutView::setPoppedOut (bool isPoppedOut)
{
    popOutButton.setButtonText (isPoppedOut ? "Pop in" : "Pop out");
}

void HangoutView::setSelectingPlayers (bool isSelecting)
{
    selectingPlayers = isSelecting;
}

void HangoutView::parentHierarchyChanged()
{
    updateBrowserVisibility();
}

void HangoutView::setStageMessage (const juce::String& message)
{
    stageTile->setCaption (message);
}

void HangoutView::updateStage()
{
    const auto mode = text (hangout, "streamMode");
    const auto game = text (hangout, "streamGame");
    const auto active = flag (hangout, "streamActive");
    const auto ownerId = text (hangout, "ownerPeerId");
    const auto urlActive = active && mode == "url";
    const auto gameActive = active && mode == "game" && game.isNotEmpty();
    const auto players = prop (hangout, "gamePlayers");
    const auto selected = players.getArray() == nullptr || players.getArray()->isEmpty()
                       || listHas (players, selfId);

    // Starting a game opens its lobby for the owner straight away; everyone
    // else chooses when to go in with "Play game".
    if (! gameActive)
        joinedGameKey.clear();
    else if (owner)
        joinedGameKey = game;
    const auto playing = gameActive && selected && joinedGameKey == game;

    const auto streamTitle = text (hangout, "streamTitle");
    titleLabel.setText (streamTitle.isNotEmpty() ? streamTitle : roomId, juce::dontSendNotification);

    auto anySolo = false;
    for (const auto& square : squares)
        anySolo = anySolo || flag (host.peerMix (square->peerId), "solo");

    auto headerChanged = false;
    const auto show = [&headerChanged] (juce::Component& c, bool visible)
    {
        headerChanged = headerChanged || c.isVisible() != visible;
        c.setVisible (visible);
    };
    show (unsoloButton, anySolo);
    show (playGameButton, gameActive && selected && ! playing);
    show (stopGameButton, gameActive && owner);
    show (tipJarButton, flag (hangout, "tipJarEnabled") && text (hangout, "tipJarUrl").isNotEmpty());
    // Moving windows reloads the page. A stream picks up where the room is,
    // but a game would lose its place.
    popOutButton.setEnabled (! playing);
    popOutButton.setTooltip (playing ? "Not available while you are playing a game" : juce::String {});

    const auto query = "?room=" + juce::URL::addEscapeChars (roomId, true)
                     + "&peer=" + juce::URL::addEscapeChars (selfId, true);
    if (urlActive)
        showPage (baseUrl + "/hangout/player" + query,
                  "url\n" + text (hangout, "streamUrl") + (flag (hangout, "streamChat") ? "\nchat" : ""));
    else if (playing)
        showPage (baseUrl + "/hangout/game" + query + "&game=" + juce::URL::addEscapeChars (game, true),
                  "game\n" + game);
    else if (browser != nullptr || pageWanted)
        closeBrowser();

    const auto webcam = active && mode == "webcam";
    stageTile->beginSource (webcam ? ownerId : juce::String {});
    stageTile->setLive (webcam);
    if (pageWanted)
        setStageMessage (pageProblem.isNotEmpty() ? pageProblem : juce::String ("Loading..."));
    else if (gameActive)
        setStageMessage (findGame (hangout, game).name + (selected ? " is ready. Click Play game to join."
                                                     : " is running. You are not selected to play."));
    else if (webcam)
        setStageMessage (owner ? "Waiting for your camera..." : "Waiting for the owner's camera...");
    else
        setStageMessage (owner ? "No stream running. Choose a source and press Start."
                               : "No stream running");
    updateBrowserVisibility();
    if (headerChanged)
        resized();
}

void HangoutView::showPage (const juce::String& url, const juce::String& key)
{
    pageWanted = true;
    if (key == pageKey || ! isShowing())
        return;
    pageKey = key;
    pageProblem.clear();
    if (pageHasChat)
    {
        pageHasChat = false;
        resized();
    }

    if (baseUrl.isEmpty())
    {
        pageProblem = "The room's server address is not known.";
        return;
    }

   #if JUCE_WINDOWS
    const ScopedBrowserArguments arguments;
   #endif
    if (! StageBrowser::isSupported())
    {
        pageProblem = "Install the Microsoft Edge WebView2 Runtime to watch streams and play games.";
        return;
    }

    if (browser == nullptr)
    {
        browser = std::make_unique<StageBrowser> (originOf (baseUrl),
            [safe = juce::Component::SafePointer<HangoutView> (this)] (bool isShown)
            {
                if (safe != nullptr && safe->pageHasChat != isShown)
                {
                    safe->pageHasChat = isShown;
                    safe->resized();
                }
            },
            [safe = juce::Component::SafePointer<HangoutView> (this)] (const juce::String& message)
            {
                if (safe != nullptr)
                    safe->pageProblem = message;
            });
        browserTopLevel = getTopLevelComponent();
        addAndMakeVisible (*browser);
        resized();
    }
    browser->goToURL (url);
}

void HangoutView::closeBrowser()
{
    browser.reset();
    browserTopLevel = nullptr;
    pageKey.clear();
    pageProblem.clear();
    pageWanted = false;
    if (std::exchange (pageHasChat, false))
        resized();
}

void HangoutView::updateBrowserVisibility()
{
    if (browser != nullptr)
        browser->setVisible (pageWanted && pageProblem.isEmpty() && ! covered);
}

void HangoutView::syncSquares (const juce::var& state)
{
    const auto room = prop (state, "room");
    struct Member { juce::String id, name, country; bool self; float level; };
    std::vector<Member> members;
    const auto inputPeak = static_cast<float> (static_cast<double> (
        prop (prop (state, "audio"), "inputPeak")));
    if (const auto* peers = prop (room, "peers").getArray())
        for (const auto& peer : *peers)
            if (const auto id = text (peer, "id"); id.isNotEmpty())
            {
                const auto self = flag (peer, "self") || id == selfId;
                members.push_back ({ id, text (peer, "displayName"),
                                     self && text (peer, "country").isEmpty() ? country : text (peer, "country"),
                                     self,
                                     self ? inputPeak
                                          : static_cast<float> (static_cast<double> (prop (peer, "level"))) });
            }
    std::stable_partition (members.begin(), members.end(), [] (const Member& m) { return m.self; });

    auto same = members.size() == squares.size();
    for (size_t i = 0; same && i < members.size(); ++i)
        same = squares[i]->peerId == members[i].id && squares[i]->self == members[i].self;
    if (! same)
    {
        // Keep the squares of members who stay, so their pictures don't blink.
        std::vector<std::unique_ptr<Square>> next;
        for (const auto& member : members)
        {
            const auto existing = std::find_if (squares.begin(), squares.end(), [&member] (const auto& s)
            {
                return s != nullptr && s->peerId == member.id && s->self == member.self;
            });
            if (existing != squares.end())
                next.push_back (std::move (*existing));
            else
            {
                next.push_back (std::make_unique<Square> (*this, member.id, member.self));
                squaresHost.addAndMakeVisible (*next.back());
            }
        }
        squares = std::move (next);
        resized();
    }

    const auto players = prop (hangout, "gamePlayers");
    const auto everyonePlays = players.getArray() == nullptr || players.getArray()->isEmpty();
    for (size_t i = 0; i < members.size(); ++i)
    {
        auto& square = *squares[i];
        const auto mix = host.peerMix (square.peerId);
        square.setInfo (members[i].name.isNotEmpty() ? members[i].name : juce::String ("Musician"), members[i].level);
        square.setGain (mix.getDynamicObject() != nullptr && ! prop (mix, "gain").isVoid()
                            ? static_cast<double> (prop (mix, "gain")) : 1.0);
        square.tile.setCountry (members[i].country);
        square.tile.setOutline (selectingPlayers
                                    ? (everyonePlays || listHas (players, square.peerId) ? hangoutBlue
                                                                                         : juce::Colours::transparentBlack)
                                    : (flag (mix, "solo") ? hangoutAmber : juce::Colours::transparentBlack));
    }
}

void HangoutView::updateFrames (const juce::var& video)
{
    // Decode each new picture once, even when the stage shows it as well.
    const auto deliver = [this] (const juce::String& peerId, std::uint64_t generation, auto&& fetch)
    {
        Tile* targets[2] {};
        for (const auto& square : squares)
            if (square->peerId == peerId)
                targets[0] = &square->tile;
        if (! pageWanted && flag (hangout, "streamActive") && text (hangout, "streamMode") == "webcam"
            && text (hangout, "ownerPeerId") == peerId)
            targets[1] = stageTile.get();

        if (generation == 0)
        {
            for (auto* tile : targets)
                if (tile != nullptr)
                    tile->clearPicture();
            return;
        }
        if (std::none_of (std::begin (targets), std::end (targets),
                          [generation] (const Tile* tile) { return tile != nullptr && tile->needs (generation); }))
            return;
        const auto frame = fetch();
        if (! frame.has_value() || frame->jpeg.empty())
            return;
        juce::MemoryInputStream stream (frame->jpeg.data(), frame->jpeg.size(), false);
        const auto image = juce::JPEGImageFormat().decodeImage (stream);
        if (image.isValid())
            for (auto* tile : targets)
                if (tile != nullptr)
                    tile->setImage (image, generation);
    };

    const auto localGeneration = static_cast<std::uint64_t> (number (video, "localPreviewGeneration"));
    deliver (selfId, localGeneration, [&] { return engine.getLocalCameraPreviewFrame (localGeneration, 0); });

    juce::StringArray withVideo { selfId };
    if (const auto* remotes = prop (video, "remoteVideos").getArray())
        for (const auto& remote : *remotes)
        {
            if (text (remote, "kind") != "realtime")
                continue;
            const auto id = text (remote, "peerId");
            const auto generation = static_cast<std::uint64_t> (number (remote, "generation"));
            withVideo.add (id);
            deliver (id, generation, [&] { return engine.getRealtimeVideoFrame (id.toStdString(), generation); });
        }
    for (const auto& square : squares)
        if (! withVideo.contains (square->peerId))
            square->tile.clearPicture();
}

void HangoutView::memberClicked (const juce::String& peerId)
{
    // A command refreshes the state, which may remove the very square being
    // clicked; act once its mouse callback has finished.
    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<HangoutView> (this), peerId]
    {
        if (safe == nullptr || safe->hangout.getDynamicObject() == nullptr)
            return;
        auto& view = *safe;

        if (! view.selectingPlayers)
        {
            if (peerId == view.selfId)
                return;
            const auto solo = ! flag (view.host.peerMix (peerId), "solo");
            view.host.recordPeerMix (peerId, makeFields ({ { "solo", solo } }));
            view.host.dispatch ("room.peerMix", makeFields ({ { "peerId", peerId }, { "solo", solo } }));
            return;
        }

        if (! view.owner || peerId == view.selfId)
            return;   // the owner always plays
        juce::Array<juce::var> players;
        if (const auto* current = prop (view.hangout, "gamePlayers").getArray())
            players = *current;
        if (players.contains (juce::var (peerId)))
            players.removeAllInstancesOf (juce::var (peerId));
        else if (players.size() < findGame (view.hangout, text (view.hangout, "streamGame")).maxPlayers)
            players.add (peerId);
        view.host.dispatch ("room.hangoutSettings", makeFields ({ { "gamePlayers", players } }));
    });
}

void HangoutView::clearSolos()
{
    juce::StringArray ids;
    for (const auto& square : squares)
        if (flag (host.peerMix (square->peerId), "solo"))
            ids.add (square->peerId);
    for (const auto& id : ids)
    {
        host.recordPeerMix (id, makeFields ({ { "solo", false } }));
        host.dispatch ("room.peerMix", makeFields ({ { "peerId", id }, { "solo", false } }));
    }
}

void HangoutView::openTipJar()
{
    openExternally (text (hangout, "tipJarUrl"), { "paypal.com", "paypal.me" });
}

void HangoutView::resized()
{
    auto area = getLocalBounds();
    auto header = area.removeFromTop (46).reduced (8, 7);

    // Right-aligned, in OHM Studio's order.
    const auto place = [&header] (juce::TextButton& button, int width)
    {
        if (button.isVisible())
        {
            button.setBounds (header.removeFromRight (width));
            header.removeFromRight (6);
        }
    };
    place (tipJarButton, 84);
    place (leaveButton, 112);
    place (popOutButton, 72);
    place (fullScreenButton, fullScreen ? 116 : 92);
    place (playGameButton, 90);
    place (stopGameButton, 90);
    place (unsoloButton, 90);
    titleLabel.setBounds (header);

    // Member row
    const auto stripHeight = fullScreen ? juce::jlimit (130, 230, getHeight() * 22 / 100) : 142;
    auto strip = area.removeFromBottom (stripHeight).reduced (10, 4);
    area.removeFromBottom (4);
    squaresViewport.setBounds (strip);
    const auto squareHeight = strip.getHeight() - squaresViewport.getScrollBarThickness();
    const auto squareWidth = juce::jmax (96, (squareHeight - 41) * 16 / 9);
    const auto count = static_cast<int> (squares.size());
    const auto rowWidth = juce::jmax (0, count * (squareWidth + 8) - 8);
    squaresHost.setSize (juce::jmax (rowWidth, strip.getWidth()), squareHeight);
    auto x = juce::jmax (0, (strip.getWidth() - rowWidth) / 2);
    for (const auto& square : squares)
    {
        square->setBounds (x, 0, squareWidth, squareHeight);
        x += squareWidth + 8;
    }

    // 16:9 stage; a page with a live chat gets a column beside the video.
    const auto margin = fullScreen ? 0 : 10;
    const auto space = area.reduced (margin, 0);
    const auto chat = pageHasChat ? juce::jmin (chatColumnWidth, space.getWidth() * 2 / 5) : 0;
    const auto videoWidth = juce::jmax (0, juce::jmin (space.getWidth() - chat, space.getHeight() * 16 / 9));
    // In a narrow window the chat column would leave a very low video, so the
    // stage keeps its full height and the player letterboxes itself.
    const auto stageWidth = videoWidth + chat;
    const auto stage = juce::Rectangle<int> (stageWidth, juce::jmin (space.getHeight(), stageWidth * 9 / 16))
                           .withCentre (space.getCentre());
    stageTile->setBounds (stage);
    if (browser != nullptr)
        browser->setBounds (stage);
}

void HangoutView::paint (juce::Graphics& g)
{
    g.fillAll (background);
}

// ---------------------------------------------------------------------------
// HangoutSettingsPanel
// ---------------------------------------------------------------------------

HangoutSettingsPanel::HangoutSettingsPanel (HangoutHost hostToUse)
    : host (std::move (hostToUse))
{
    heading.setText ("STREAM SETTINGS", juce::dontSendNotification);
    heading.setFont (hangoutFont (11.0f, true));
    heading.setColour (juce::Label::textColourId, hangoutMuted);

    sourceBox.addItem ("Webcam", 1);
    sourceBox.addItem ("Live stream", 2);
    sourceBox.addItem ("Games", 3);
    sourceBox.setSelectedId (1, juce::dontSendNotification);
    sourceBox.setTooltip ("Stream source");
    sourceBox.onChange = [this]
    {
        if (chosenMode() != "game")
            setSelecting (false);
        refreshFields();
    };
    gameBox.setTooltip ("Game");
    gameBox.onChange = [this] { refreshFields(); };
    updateGames();

    const auto prepare = [] (juce::TextEditor& editor, const char* placeholder, int limit)
    {
        editor.setFont (hangoutFont (13.0f));
        editor.setJustification (juce::Justification::centredLeft);
        editor.setIndents (8, 0);
        editor.setTextToShowWhenEmpty (placeholder, hangoutMuted);
        editor.setInputRestrictions (limit);
    };
    prepare (urlEditor, "YouTube, Twitch, hearthis.at, video or RTMP link", 2048);
    prepare (titleEditor, "Stream title (optional)", 120);
    prepare (backgroundEditor, "Background #rrggbb", 7);
    prepare (tipEditor, "https://paypal.me/yourname", 512);
    // These can change while the stream runs, without restarting it.
    for (auto* editor : { &titleEditor, &backgroundEditor, &tipEditor })
    {
        editor->onReturnKey = [this] { sendPresentation(); };
        editor->onFocusLost = [this] { sendPresentation(); };
    }
    urlEditor.onReturnKey = [this] { if (! active) startOrStop(); };
    chatToggle.setToggleState (true, juce::dontSendNotification);
    chatToggle.onClick = [this] { sendPresentation(); };
    tipToggle.onClick = [this] { sendPresentation(); };

    selectPlayersButton.onClick = [this]
    {
        if (selecting)
        {
            setSelecting (false);
            refreshFields();
            return;
        }
        // Begin with a full table: the owner, then the first who joined.
        const auto current = prop (hangout, "gamePlayers");
        if (current.getArray() == nullptr || current.getArray()->isEmpty())
        {
            juce::Array<juce::var> players;
            const auto ownerId = text (hangout, "ownerPeerId");
            const auto maxPlayers = findGame (hangout, chosenGame()).maxPlayers;
            players.add (ownerId);
            for (const auto& id : memberIds)
                if (id != ownerId && players.size() < maxPlayers)
                    players.add (id);
            send ({ { "streamGame", chosenGame() }, { "gamePlayers", players } });
        }
        setSelecting (true);
        refreshFields();
    };
    startButton.getProperties().set ("primary", true);
    startButton.onClick = [this] { startOrStop(); };

    for (auto* label : { &hint, &problem })
    {
        label->setFont (hangoutFont (11.5f));
        label->setJustificationType (juce::Justification::topLeft);
        label->setMinimumHorizontalScale (1.0f);
    }
    hint.setColour (juce::Label::textColourId, hangoutMuted);
    problem.setColour (juce::Label::textColourId, hangoutCoral);

    for (auto* c : std::initializer_list<juce::Component*> { &heading, &sourceBox, &gameBox, &urlEditor, &titleEditor,
                                                              &chatToggle, &backgroundEditor, &tipToggle, &tipEditor,
                                                              &selectPlayersButton, &hint, &startButton, &problem })
        addChildComponent (c);
    refreshFields();
}

juce::String HangoutSettingsPanel::chosenMode() const
{
    return sourceBox.getSelectedId() == 2 ? "url" : sourceBox.getSelectedId() == 3 ? "game" : "webcam";
}

juce::String HangoutSettingsPanel::chosenGame() const
{
    return gameIds[juce::jmax (0, gameBox.getSelectedItemIndex())];
}

// Rebuilds the menu when the server's games change, keeping the choice.
void HangoutSettingsPanel::updateGames()
{
    juce::StringArray ids, names;
    for (const auto& game : gamesOf (hangout))
    {
        ids.add (game.id);
        names.add (game.name);
    }
    if (ids == gameIds && names == gameNames)
        return;
    const auto chosen = chosenGame();
    gameIds = ids;
    gameNames = names;
    gameBox.clear (juce::dontSendNotification);
    gameBox.addItemList (names, 1);
    gameBox.setSelectedItemIndex (juce::jmax (0, ids.indexOf (chosen)), juce::dontSendNotification);
}

void HangoutSettingsPanel::send (std::initializer_list<std::pair<const char*, juce::var>> fields)
{
    host.dispatch ("room.hangoutSettings", makeFields (fields));
}

void HangoutSettingsPanel::setSelecting (bool shouldSelect)
{
    if (selecting == shouldSelect)
        return;
    selecting = shouldSelect;
    if (onSelectingPlayersChanged)
        onSelectingPlayersChanged (selecting);
}

void HangoutSettingsPanel::sendPresentation()
{
    if (! active || chosenMode() != "url")
        return;   // Start sends them all
    const auto title = titleEditor.getText().trim();
    const auto colour = backgroundEditor.getText().trim();
    const auto tip = tipEditor.getText().trim();
    if (title == text (hangout, "streamTitle") && colour.equalsIgnoreCase (text (hangout, "streamBg"))
        && tip == text (hangout, "tipJarUrl")
        && chatToggle.getToggleState() == flag (hangout, "streamChat")
        && tipToggle.getToggleState() == flag (hangout, "tipJarEnabled"))
        return;
    send ({ { "streamTitle", title }, { "streamBg", colour }, { "streamChat", chatToggle.getToggleState() },
            { "tipJarEnabled", tipToggle.getToggleState() }, { "tipJarUrl", tip } });
}

void HangoutSettingsPanel::startOrStop()
{
    setSelecting (false);
    if (active)
    {
        // Stopping a game returns the room to its idle state and clears its
        // player list; a stopped stream keeps its link, ready to start again.
        if (text (hangout, "streamMode") == "game")
            send ({ { "streamMode", "webcam" }, { "streamGame", "" }, { "streamActive", false } });
        else
            send ({ { "streamActive", false } });
        return;
    }

    const auto mode = chosenMode();
    if (mode == "url")
    {
        if (urlEditor.getText().trim().isEmpty())
        {
            problem.setText ("Enter a stream link first.", juce::dontSendNotification);
            refreshFields();
            return;
        }
        const auto colour = backgroundEditor.getText().trim();
        send ({ { "streamMode", mode }, { "streamUrl", urlEditor.getText().trim() },
                { "streamTitle", titleEditor.getText().trim() },
                { "streamBg", colour.isNotEmpty() ? colour : juce::String ("#101318") },
                { "streamChat", chatToggle.getToggleState() },
                { "tipJarEnabled", tipToggle.getToggleState() }, { "tipJarUrl", tipEditor.getText().trim() },
                { "streamGame", "" }, { "streamActive", true } });
    }
    else if (mode == "game")
        send ({ { "streamMode", mode }, { "streamGame", chosenGame() }, { "streamActive", true } });
    else
        send ({ { "streamMode", mode }, { "streamGame", "" }, { "streamActive", true } });
}

bool HangoutSettingsPanel::update (const juce::var& state)
{
    const auto room = prop (state, "room");
    hangout = prop (room, "hangout");
    active = flag (hangout, "streamActive");

    memberIds.clear();
    if (const auto* peers = prop (room, "peers").getArray())
        for (const auto& peer : *peers)
            memberIds.add (text (peer, "id"));

    // Take the room's settings over only when they change, so the periodic
    // refresh never overwrites what the owner is typing.
    updateGames();
    juce::String settings;
    settings << text (room, "id");
    for (const auto* key : { "ownerPeerId", "streamMode", "streamUrl", "streamTitle", "streamGame", "streamBg",
                             "tipJarUrl", "streamActive", "streamChat", "tipJarEnabled" })
        settings << "\n" << text (hangout, key);
    if (settings != appliedSettings)
    {
        appliedSettings = settings;
        const auto mode = text (hangout, "streamMode");
        sourceBox.setSelectedId (mode == "url" ? 2 : mode == "game" ? 3 : 1, juce::dontSendNotification);
        if (const auto game = text (hangout, "streamGame"); game.isNotEmpty())
            gameBox.setSelectedItemIndex (gameIds.indexOf (game), juce::dontSendNotification);
        urlEditor.setText (text (hangout, "streamUrl"), false);
        titleEditor.setText (text (hangout, "streamTitle"), false);
        backgroundEditor.setText (text (hangout, "streamBg"), false);
        tipEditor.setText (text (hangout, "tipJarUrl"), false);
        chatToggle.setToggleState (flag (hangout, "streamChat"), juce::dontSendNotification);
        tipToggle.setToggleState (flag (hangout, "tipJarEnabled"), juce::dontSendNotification);
        problem.setText ({}, juce::dontSendNotification);
    }
    if (const auto error = text (prop (state, "transport"), "error"); error.isNotEmpty())
        problem.setText (error, juce::dontSendNotification);

    refreshFields();
    const auto height = preferredHeight();
    const auto changed = height != lastHeight;
    lastHeight = height;
    return changed;
}

void HangoutSettingsPanel::refreshFields()
{
    const auto mode = chosenMode();
    const auto isUrl = mode == "url", isGame = mode == "game";
    const auto maxPlayers = findGame (hangout, chosenGame()).maxPlayers;
    const auto choosePlayers = isGame && memberIds.size() > maxPlayers;

    heading.setVisible (true);
    sourceBox.setVisible (true);
    startButton.setVisible (true);
    for (auto* c : std::initializer_list<juce::Component*> { &urlEditor, &titleEditor, &chatToggle, &backgroundEditor,
                                                              &tipToggle })
        c->setVisible (isUrl);
    tipEditor.setVisible (isUrl && tipToggle.getToggleState());
    gameBox.setVisible (isGame);
    hint.setVisible (isGame);
    selectPlayersButton.setVisible (choosePlayers);
    problem.setVisible (problem.getText().isNotEmpty());

    // The source is fixed while it runs: stop first, then change it.
    sourceBox.setEnabled (! active);
    gameBox.setEnabled (! active);
    urlEditor.setEnabled (! active);

    if (isGame)
    {
        const auto* players = prop (hangout, "gamePlayers").getArray();
        const auto count = players != nullptr && ! players->isEmpty() ? players->size() : memberIds.size();
        selectPlayersButton.setButtonText ((selecting ? "Done selecting (" : "Select players (")
                                           + juce::String (count) + "/" + juce::String (maxPlayers) + ")");
        hint.setText (choosePlayers
                          ? (selecting ? juce::String ("Click members below the stage. Blue outlines are playing.")
                                       : "Choose up to " + juce::String (maxPlayers) + " players before starting this game.")
                          : juce::String ("Everyone in the hangout can play. Start alone and add bots, or wait for others."),
                      juce::dontSendNotification);
    }
    startButton.setButtonText (active ? (isGame ? "Stop game" : "Stop stream")
                                      : (isGame ? "Start game" : "Start stream"));
    startButton.getProperties().set ("primary", ! active);
    startButton.getProperties().set ("danger", active);
    if (getWidth() > 0)
        resized();
}

std::vector<std::pair<juce::Component*, int>> HangoutSettingsPanel::visibleRows() const
{
    auto& self = const_cast<HangoutSettingsPanel&> (*this);
    std::vector<std::pair<juce::Component*, int>> rows {
        { &self.heading, 16 }, { &self.sourceBox, 28 }, { &self.gameBox, 28 }, { &self.urlEditor, 28 },
        { &self.titleEditor, 28 }, { &self.chatToggle, 24 }, { &self.backgroundEditor, 28 }, { &self.tipToggle, 24 },
        { &self.tipEditor, 28 }, { &self.selectPlayersButton, 28 }, { &self.hint, 32 },
        { &self.startButton, 30 }, { &self.problem, 32 } };
    rows.erase (std::remove_if (rows.begin(), rows.end(), [] (const auto& row) { return ! row.first->isVisible(); }),
                rows.end());
    return rows;
}

int HangoutSettingsPanel::preferredHeight() const
{
    auto height = 16;
    for (const auto& row : visibleRows())
        height += row.second + 5;
    return height;
}

void HangoutSettingsPanel::resized()
{
    auto area = getLocalBounds().reduced (8);
    for (const auto& row : visibleRows())
    {
        row.first->setBounds (area.removeFromTop (row.second));
        area.removeFromTop (5);
    }
}

void HangoutSettingsPanel::paint (juce::Graphics& g)
{
    const auto area = getLocalBounds().toFloat().reduced (0.5f);
    g.setColour (hangoutPanel);
    g.fillRoundedRectangle (area, 8.0f);
    g.setColour (hangoutLine);
    g.drawRoundedRectangle (area, 8.0f, 1.0f);
}

} // namespace ninjam
