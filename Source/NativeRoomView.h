#pragma once

#include "CompanionEngine.h"
#include "HangoutView.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <memory>
#include <unordered_map>
#include <vector>

namespace ninjam
{

// Native JUCE replacement for the bundled web UI. It polls
// CompanionEngine::getState() on a timer and dispatches the same narrow
// command vocabulary the page used, so no WebView is required on any
// platform. Video arrives through the engine's bounded JPEG snapshot
// providers; there is no WebCodecs path here.
class NativeRoomView final : public juce::Component,
                             private juce::Timer
{
public:
    explicit NativeRoomView (CompanionEngine& engine);
    ~NativeRoomView() override;

    void resized() override;
    void paint (juce::Graphics& g) override;
    bool keyPressed (const juce::KeyPress& key) override;

private:
    class PeerStrip;
    class VideoTile;
    class IntervalDeck;
    class RoomListModel;
    class CogButton;
    class AudioSettingsPanel;
    class RoomLookAndFeel;
    class VideoWallWindow;
    class RailDivider;

    void timerCallback() override;
    void applyState (const juce::var& state);

    juce::var dispatchCommand (const char* method, const juce::var& payload = {});
    juce::var peerMixState (const juce::String& peerId) const;
    void joinOrLeave (bool joinOnly = false);
    void joinListedRoom (const juce::String& roomIdText,
                         const juce::String& kind,
                         const juce::String& mode);
    void sendChat();
    static const juce::Array<juce::var>* serverChatLog (const juce::var& state);
    juce::String serverChatText;
    void dispatchDeviceSelect (const char* changedControl = "device");
    void setAudioSettingsVisible (bool shouldBeVisible);
    void updateAudioDeviceRows();
    // Follows the size the driver actually runs at, whoever changed it.
    void syncBufferSizeBox (const juce::var& audio, const juce::var& catalog);
    void openDriverControlPanel();
    void setMicMuted (bool shouldBeMuted);
    void showAbout();

    void loadProfile();
    void saveProfile();
    void persistProfileFields();

    // quiet: background auto-refresh; no button text change or error banner.
    void fetchPublicRooms (bool quiet = false);
    // Fetches the live NINJAM public server list (autosong.ninjam.com).
    void fetchNinjamServers (bool quiet = false);
    void requestJamulusDirectory();
    juce::String selectedJamulusDirectory() const;
    // Show the directory rooms matching the selected room type.
    void applyRoomListFilter();
    // A room type was picked: reload Sonobus groups or the JamJar directory.
    void refreshRoomListForMode();
    void repopulateAudioDevices();
    void applyAudioCatalog (const juce::var& hardware);
    void applyCameraCatalog (const juce::var& hardware);
    void syncPeerStrips (const juce::var& room, const juce::var& video);
    void updateStageTile (const juce::var& video);
    VideoTile* localPreviewTile();
    void recordPeerMix (const juce::String& peerId, const juce::var& patch);
    void setVideoWallVisible (bool shouldBeVisible);
    void layoutPeerStrips();
    void updateHangout (const juce::var& state);
    void setHangoutPoppedOut (bool shouldPopOut);
    void setHangoutFullScreen (bool shouldBeFullScreen);

    // Declared first so it is destroyed after every child that draws with it.
    std::unique_ptr<RoomLookAndFeel> lookAndFeel;

    // --- top bar ---
    juce::TextEditor profileName;
    juce::ComboBox profileCountry;
    juce::ComboBox profileInstrument;
    juce::TextEditor roomId;
    juce::ToggleButton intervalModeButton { "Interval" };
    juce::ToggleButton realtimeModeButton { "Realtime" };
    juce::ToggleButton hangoutButton { "Hangout" };
    juce::ToggleButton sonobusButton { "Sonobus" };
    juce::ToggleButton ninjamButton { "Ninjam" };
    juce::ToggleButton jamulusButton { "Jamulus" };
    juce::ToggleButton listedButton { "Public" };
    juce::TextButton joinButton { "Join" };
    juce::Label statusLabel;
    std::unique_ptr<CogButton> settingsButton;
    juce::TextButton helpButton { "?" };

    // --- left rail ---
    juce::ListBox publicRoomList;
    std::unique_ptr<RoomListModel> roomListModel;
    juce::TextButton refreshRoomsButton { "Refresh" };
    juce::ComboBox audioTypeBox;
    juce::ComboBox audioInputBox;
    juce::ComboBox audioOutputBox;
    juce::ComboBox audioInputChannelsBox;
    juce::ComboBox audioOutputChannelsBox;
    juce::ComboBox audioBufferSizeBox;
    juce::TextButton audioControlPanelButton { "Open ASIO control panel" };
    std::unique_ptr<AudioSettingsPanel> audioSettingsPanel;
    juce::Label roomsHeading;
    juce::ComboBox jamulusDirectoryBox;   // Jamulus genre directories
    juce::Label cameraHeading;
    juce::Label sessionHeading;
    juce::ComboBox cameraBox;
    juce::TextButton cameraToggleButton { "Start camera" };
    juce::TextButton micMuteButton { "Mute mic" };
    juce::ToggleButton metronomeButton { "Metronome" };
    juce::Slider metronomeVolume { juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight };
    juce::ToggleButton monitorButton { "Monitor" };

    // --- centre ---
    juce::Viewport peerViewport;
    juce::Component peerStripHost;
    std::vector<std::unique_ptr<PeerStrip>> peerStrips;
    // The tiles are owned here; the stage tile is shown in the pop-out video
    // wall window (declared after it, so the window is destroyed first).
    std::unique_ptr<VideoTile> ownedStageTile;
    std::unique_ptr<VideoTile> ownedLocalTile;
    VideoTile* stageTile = nullptr;
    VideoTile* localTile = nullptr;
    std::unique_ptr<VideoWallWindow> videoWallWindow;
    juce::TextButton videoWallButton { "Video wall" };

    // Hangout rooms replace the strips with a shared stage. The view can move
    // to its own window (declared after it, so the window goes first).
    std::unique_ptr<HangoutView> hangoutView;
    std::unique_ptr<HangoutSettingsPanel> hangoutSettings;
    std::unique_ptr<VideoWallWindow> hangoutWindow;
    bool hangoutActive = false;
    bool hangoutFullScreen = false;

    // --- right rail: chat ---
    std::unique_ptr<RailDivider> chatDivider;
    int chatRailWidth = 300;
    juce::Rectangle<int> chatPanelBounds;
    juce::TextEditor chatInput;
    juce::TextButton chatSendButton { "Send" };
    juce::TextEditor chatLog;

    // --- bottom interval deck ---
    std::unique_ptr<IntervalDeck> intervalDeck;

    // --- state mirrors ---
    CompanionEngine& engine;
    juce::PropertiesFile* profileSettings = nullptr;   // owned by the engine
    juce::var lastState;
    juce::String lastPeerSignature;
    juce::String lastChatPreview;
    juce::String audioCatalogSignature;
    juce::String bufferSizeSignature;
    juce::String cameraCatalogSignature;
    juce::String fetchedDirectoryUrl;
    juce::StringArray cameraIds;
    juce::StringArray audioInputChannelMasks;
    juce::StringArray audioOutputChannelMasks;
    bool audioRunning = false;
    bool micMuted = false;
    bool cameraRunning = false;
    bool audioTypeHasSeparateIO = true;
    int frameTick = 0;
    bool directoryFetchInFlight = false;
    juce::uint32 lastDirectoryFetchMs = 0;
    juce::String lastDirectoryBody;
    juce::Array<juce::var> directoryRooms;
    bool ninjamFetchInFlight = false;
    juce::uint32 lastNinjamFetchMs = 0;
    juce::String lastNinjamListBody;
    std::uint64_t localPreviewGeneration = 0;

    struct RemoteVideoEntry
    {
        std::uint64_t generation = 0;
        std::uint32_t frameIndex = 0;
    };
    std::unordered_map<std::string, RemoteVideoEntry> remoteVideoGenerations;
    std::unordered_map<std::string, juce::var> peerMixStates;

    juce::String stagePeerId;
    std::uint64_t stageGeneration = 0;
    std::uint32_t stageFrameIndex = 0;
    bool stageIsIntervalTake = false;
    juce::String lastSonobusGroupSignature;
    bool lastSonobusBrowsing = false;
    bool sonobusListShown = false;
    bool lastJamulusBrowsing = false;
    juce::String lastJamulusSignature;
    juce::uint32 lastJamulusFetchMs = 0;
};

} // namespace ninjam
