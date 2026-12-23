#pragma once

#include "CompanionEngine.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>
#include <vector>

namespace ninjam
{

// What the hangout components need from the room view that hosts them.
struct HangoutHost
{
    std::function<juce::var (const char* method, const juce::var& payload)> dispatch;
    std::function<juce::var (const juce::String& peerId)> peerMix;
    std::function<void (const juce::String& peerId, const juce::var& patch)> recordPeerMix;
    std::function<void()> leave;
    std::function<void()> togglePopOut;
    std::function<void()> toggleFullScreen;
};

// The hangout room's main area, laid out like OHM Studio's: the shared stream
// large at the top (the owner's camera, a synced video page or a game), and a
// row of squares along the bottom, one per member, that show their cameras.
//
// Streams and games are pages served by the signalling service, shown in an
// embedded browser. That page keeps everyone on the owner's playback position.
class HangoutView final : public juce::Component
{
public:
    HangoutView (CompanionEngine& engine, HangoutHost host);
    ~HangoutView() override;

    // True while the state describes a hangout room we are in.
    static bool isActive (const juce::var& state);

    void update (const juce::var& state, const juce::String& ownCountry);
    // Leaves the stream: closes the browser so no sound or game carries on.
    void close();

    // The browser is a native window that draws over every JUCE component, so
    // it has to step aside while something floats above the stage.
    void setCovered (bool isCovered);
    void setFullScreen (bool isFullScreen);
    void setPoppedOut (bool isPoppedOut);

    // Owner only: clicking members picks who plays instead of soloing them.
    void setSelectingPlayers (bool isSelecting);

    void resized() override;
    void paint (juce::Graphics& g) override;
    void parentHierarchyChanged() override;

private:
    class Tile;
    class Square;
    class StageBrowser;

    void syncSquares (const juce::var& state);
    void updateFrames (const juce::var& video);
    void updateStage();
    void showPage (const juce::String& url, const juce::String& key);
    void closeBrowser();
    void updateBrowserVisibility();
    void memberClicked (const juce::String& peerId);
    void clearSolos();
    void openTipJar();
    void setStageMessage (const juce::String& text);

    CompanionEngine& engine;
    HangoutHost host;

    juce::Label titleLabel;
    juce::TextButton unsoloButton { "Unsolo all" };
    juce::TextButton playGameButton { "Play game" };
    juce::TextButton stopGameButton { "Stop game" };
    juce::TextButton fullScreenButton { "Full screen" };
    juce::TextButton popOutButton { "Pop out" };
    juce::TextButton leaveButton { "Leave hangout" };
    juce::TextButton tipJarButton { "$ Tip jar" };

    std::unique_ptr<Tile> stageTile;
    std::unique_ptr<StageBrowser> browser;
    juce::Component::SafePointer<juce::Component> browserTopLevel;
    std::vector<std::unique_ptr<Square>> squares;
    juce::Viewport squaresViewport;
    juce::Component squaresHost;

    juce::var hangout;
    juce::String roomId, selfId, baseUrl, country;
    juce::String pageKey;          // what the browser currently shows
    juce::String joinedGameKey;    // the game session we chose to play
    juce::String pageProblem;
    juce::Colour background { 0xff101318 };
    bool owner = false;
    bool pageWanted = false;
    bool pageHasChat = false;
    bool covered = false;
    bool fullScreen = false;
    bool selectingPlayers = false;
};

// The owner's stream settings, docked above the chat.
class HangoutSettingsPanel final : public juce::Component
{
public:
    explicit HangoutSettingsPanel (HangoutHost host);

    // Returns true when the panel's height changed and it needs a new layout.
    bool update (const juce::var& state);
    int preferredHeight() const;

    std::function<void (bool)> onSelectingPlayersChanged;

    void resized() override;
    void paint (juce::Graphics& g) override;

private:
    void startOrStop();
    void send (std::initializer_list<std::pair<const char*, juce::var>> fields);
    void sendPresentation();
    void refreshFields();
    void updateGames();
    void setSelecting (bool shouldSelect);
    juce::String chosenMode() const;
    juce::String chosenGame() const;
    std::vector<std::pair<juce::Component*, int>> visibleRows() const;

    HangoutHost host;
    juce::Label heading;
    juce::ComboBox sourceBox;
    juce::ComboBox gameBox;
    juce::TextEditor urlEditor;
    juce::TextEditor titleEditor;
    juce::ToggleButton chatToggle { "Show live chat (YouTube, Twitch, hearthis)" };
    juce::TextEditor backgroundEditor;
    juce::ToggleButton tipToggle { "Show PayPal tip jar" };
    juce::TextEditor tipEditor;
    juce::TextButton selectPlayersButton { "Select players" };
    juce::Label hint;
    juce::TextButton startButton { "Start stream" };
    juce::Label problem;

    juce::var hangout;
    juce::StringArray memberIds;
    juce::StringArray gameIds, gameNames;
    juce::String appliedSettings;
    bool active = false;
    bool selecting = false;
    int lastHeight = 0;
};

} // namespace ninjam
