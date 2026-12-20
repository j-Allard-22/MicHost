// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include <optional>
#include <utility>

#include "ListenerWatch.h"
#include "Profile.h"
#include "RateMatchedBridge.h"

namespace michost
{
    // All diagnostic lines carry a wall-clock stamp so soak-test logs can be
    // correlated with what the user heard (FileLogger itself doesn't stamp).
    inline void log (const juce::String& message)
    {
        juce::Logger::writeToLog (juce::Time::getCurrentTime()
                                      .formatted ("%Y-%m-%d %H:%M:%S ") + message);
    }
}

// Owns the audio devices, the processor graph (mic in -> serial plugin chain
// -> cable out) and chain persistence. The mic and the cable are two
// independently-clocked WASAPI endpoints, so they live on two separate
// AudioDeviceManagers joined by a RateMatchedBridge that fans out mono mics,
// rate-matches the clocks and drives the graph from the render side.
// All chain mutations must happen on the message thread; AudioProcessorGraph
// makes topology changes safe against the running audio thread.
class AudioEngine : private juce::ChangeListener,
                    private juce::Timer,
                    private juce::AsyncUpdater
{
public:
    explicit AudioEngine (juce::PropertiesFile& propertiesFile);
    ~AudioEngine() override;

    // startHidden: the app is starting in the tray (login autostart). If nobody
    // is recording the cable either, the engine starts asleep - see below.
    void initialise (bool startHidden = false);
    void shutdown();

    juce::AudioDeviceManager inputDeviceManager, outputDeviceManager;

    // Optional third output: hears the processed chain live on a separately-
    // clocked device (headphones). Non-critical - a lost monitor never degrades
    // health or touches the mic->cable feed.
    juce::AudioDeviceManager monitorDeviceManager;

    juce::AudioPluginFormatManager formatManager;
    juce::KnownPluginList knownPlugins;

    int getNumPlugins() const noexcept { return (int) chain.size(); }
    juce::AudioPluginInstance* getPluginInstance (int index) const;
    juce::String getPluginName (int index) const;
    juce::AudioProcessorGraph::NodeID getNodeID (int index) const;

    // A slot whose plugin could not be instantiated (uninstalled / file moved).
    // Its saved description and state are preserved and re-written on save, so
    // nothing is lost if the plugin comes back later.
    bool isSlotMissing (int index) const;

    // Reversibly disable a plugin: it stays in the graph (state + editor intact)
    // but is routed around, exactly like a missing slot, until re-enabled.
    bool isSlotBypassed (int index) const;
    void setSlotBypassed (int index, bool shouldBypass);

    bool addPlugin (const juce::PluginDescription& desc, juce::String& errorMessage);
    void removePlugin (int index);
    void movePlugin (int index, int delta);

    // NVIDIA Audio Effects denoiser - a native node, not a scanned plugin. It
    // rides the same chain/graph/persistence paths as a plugin (it is an
    // AudioPluginInstance), so only these three helpers and one restoreChain()
    // branch are bespoke.
    bool addNoiseSuppression (juce::String& errorMessage);
    bool isNoiseSuppressionAvailable() const; // SDK DLL / models / GPU present
    bool hasNoiseSuppression() const;         // already somewhere in the chain

    int getTotalPluginLatencySamples() const;

    // The render-side (cable) rate: the rate the graph runs at.
    double getCurrentSampleRate() const;

    const RateMatchedBridge& getBridge() const noexcept { return bridge; }

    // True when the selected input device looks like a virtual-cable endpoint,
    // which would feed the cable back into itself.
    bool inputLooksLikeVirtualCable() const;

    // True when the input and output devices are the same endpoint (capturing
    // what we render) - a feedback loop the name-match above can miss.
    bool inputEqualsOutput() const;

    // Audio monitoring: hear the processed chain output on monitorDeviceManager's
    // device. Enabling attaches the monitor render callback (and starts the tap);
    // gain scales the monitor output only, never the cable feed. Both persist.
    void setMonitoringEnabled (bool shouldMonitor);
    bool isMonitoringEnabled() const { return props.getBoolValue ("monitorEnabled", false); }
    void setMonitorGain (float linearGain);
    float getMonitorGain() const { return (float) props.getDoubleValue ("monitorGain", 1.0); }

    // Monitor-routing hazards. Monitoring can silently corrupt the MAIN feed by
    // looping processed audio back into the captured mic, so these are checked
    // before arming and surfaced in the UI and the tray.
    bool monitorEqualsOutput() const;            // two render clients on one endpoint = doubled cable feed
    bool monitorLooksLikeVirtualCable() const;   // monitoring into a cable instead of headphones
    bool monitorSharesHardwareWithInput() const; // e.g. GoXLR "Sample" -> "Chat Mic" internal loopback

    // Single source of truth for the monitor warning (empty = no problem), used
    // by both the UI warning line and updateHealth().
    juce::String getMonitorWarning() const;

    // Total xruns across both devices and across device reopens (each raw
    // counter resets to zero on reopen, useless for soak tests by itself).
    int getCumulativeXRuns() const noexcept { return cumulativeXRuns; }

    // At-a-glance state for the tray icon. "degraded" = running but on the
    // wrong device, at the wrong rate, or capturing from a virtual cable.
    // "asleep" = devices closed on purpose because nobody is listening.
    enum class Health { ok, degraded, noDevice, asleep };
    Health getHealth() const noexcept { return health; }
    juce::String getHealthText() const { return healthText; }

    //==========================================================================
    // Idle sleep. Everything the chain produces goes into a virtual cable, and
    // the only way out of a cable is for a program to record its other end. So
    // while none does - and the window is closed, and monitoring is off -
    // there is nobody to hear the chain, and the engine closes both devices:
    // no audio threads, no plugins, no denoiser, and the mic is not open. It
    // opens them again the moment a program starts recording the cable.
    //
    // On by default; only ever applies when the output is a plain virtual cable
    // (ListenerWatch decides, and every doubt keeps the engine awake).
    bool isIdleSleepEnabled() const { return props.getBoolValue ("idleSleep", true); }
    void setIdleSleepEnabled (bool shouldSleepWhenUnheard);
    bool isAsleep() const noexcept { return asleep; }

    // One line for the UI: asleep, or why awake, or when it will sleep.
    juce::String getIdleStatusText() const;

    // Supplied by the UI: true while the main window or a plugin editor is on
    // screen. Someone looking at the chain needs it running (meters, analysers).
    std::function<bool()> interfaceIsShowing;

    // Called by the UI when that changes, so that opening the window does not
    // wait for the next 1 Hz tick to wake the chain.
    void interfaceVisibilityChanged() { triggerAsyncUpdate(); }

    // Called by the UI when the user touches a device selector; device-setup
    // changes shortly after are adopted as the new *desired* devices. Changes
    // with any other cause (login race, unplug, fallback) never are.
    void noteUserDeviceInteraction() noexcept { lastUserInteractionMs = juce::Time::getMillisecondCounter(); }

    // Supplied by the UI: true while keyboard focus is inside a device
    // selector. Covers keyboard-driven and slow dropdown selections that the
    // mouse-timestamp window would miss.
    std::function<bool()> selectorHasFocus;

    void saveState();
    juce::File getDeadMansPedalFile() const;
    juce::PropertiesFile& getProperties() noexcept { return props; }

    //==========================================================================
    // Profile export / import. A profile is the portable half of the settings -
    // the chain and its plugin states, the plugin search folders, the monitor
    // prefs - and never the device selections, so importing one can only change
    // what the audio passes through, not where it comes from or goes to.
    // All of this is message-thread only.

    // Per-slot outcomes plus ready-to-show lines (also written to the log).
    struct ProfileSummary
    {
        int slots = 0, loaded = 0, relinked = 0, missing = 0;
        juce::StringArray lines;
        juce::File backup;   // the pre-import backup, when one was written
    };

    // What an import WOULD do, worked out without touching the graph.
    struct ProfilePreview
    {
        int slots = 0, willLoad = 0, willRelink = 0, willMiss = 0;
        juce::StringArray lines;
        juce::String writtenByAppVersion, createdOn;
    };

    juce::Result exportProfile (const juce::File& destination, bool includePluginBinaries) const;

    // The "install these" list for the current chain, worded as the exported
    // profile's own manifest words it.
    juce::StringArray exportedChainSummary() const;

    // What bundling the current chain's binaries would copy - so the confirm can
    // name every file before the user agrees to redistribute it.
    michost::profile::BundlePlan planBundleForCurrentChain() const;
    juce::Result previewProfile (const juce::File& source, ProfilePreview&) const;
    juce::Result importProfile (const juce::File& source, ProfileSummary&);

    // Re-attempt resolution for slots being held as "missing" - after the user has
    // installed and scanned the plugin. Returns how many came back.
    int  getNumMissingSlots() const;
    int  relinkMissingSlots (ProfileSummary&);
    bool relinkSlot (int index, juce::String& detail);

    // The current chain, written to a timestamped profile in %APPDATA%\MicHost.
    // Returns {} if it could not be written. Import always calls this first.
    juce::File writeChainBackup();

    std::function<void()> onChainChanged;                                     // message thread
    std::function<void (juce::AudioProcessorGraph::NodeID)> onPluginRemoved;  // called BEFORE the node dies

private:
    struct Slot
    {
        juce::AudioProcessorGraph::NodeID nodeID;
        juce::String name;
        std::unique_ptr<juce::XmlElement> unloadedXml; // non-null = missing plugin; holds the saved SLOT verbatim
        bool bypassed = false;                         // user-disabled: kept in the graph, routed around, then suspended
    };

    // What became of one slot when it was built from XML. Drives the restore log
    // and the profile-import report; `detail` is user-facing.
    struct SlotOutcome
    {
        enum class Kind { loaded, internalNode, relinked, missing, unparseable, graphRejected };

        Kind kind = Kind::missing;
        juce::String name, detail;
    };

    // Per-side watchdog bookkeeping (input side and output side reconcile
    // independently - the mic can vanish while the cable stays up).
    struct WatchedSide
    {
        juce::AudioDeviceManager* manager;
        juce::String propsKey;      // desired-name persistence key
        juce::String desired;
        bool isInput;
        int nextReconcileTick = 0, backoffSeconds = 5;
        bool loggedWaiting = false;
    };

    void changeListenerCallback (juce::ChangeBroadcaster* source) override;
    void timerCallback() override;
    void handleAsyncUpdate() override;   // the listener watch or the UI reported a change

    // Idle sleep - all message thread. reconcileIdle() is the single owner of
    // the asleep state: nothing else closes the devices to save CPU or opens
    // them for a listener.
    void reconcileIdle();
    juce::String whyAwake() const;       // empty when nothing needs the chain
    juce::String watchedOutputName() const;
    int  sleepHoldSeconds() const;
    void goToSleep();
    void wakeUp (const juce::String& why);
    void wakeSide (WatchedSide&);
    void releaseOutputHoldWhenReady();
    bool denoisersHaveSettled() const;

    void logCurrentDeviceState (const juce::String& context) const;
    void adoptSideAsDesired (WatchedSide& side, const juce::String& reason);
    void runDeviceWatchdog();
    void reconcileSide (WatchedSide& side);
    void reconcileMonitoring();   // owns the armed state; self-heals on device change
    void updateHealth();
    void accumulateXRuns (juce::AudioDeviceManager& manager, int& lastSeen, const char* label);
    void rebuildConnections();
    void idleDisabledSlots();     // suspends disabled slots once the rewiring around them is live
    void restoreChain();
    void saveChain();

    // THE single chain serialiser - saveChain() and the profile exporter share it,
    // so a profile's <SLOT> is byte-identical to the one written into the settings.
    std::unique_ptr<juce::XmlElement> createChainXml() const;

    // THE single slot builder - restoreChain() and the profile importer share it.
    // Adds the node to the graph on success; never touches `chain`, the graph
    // connections or the properties file.
    std::pair<Slot, SlotOutcome> makeSlotFromXml (const juce::XmlElement& slotXml,
                                                  juce::AudioProcessorGraph::UpdateKind);

    // A locally-scanned plugin carrying the same portable identity as `saved`
    // (format + uniqueId, falling back to deprecatedUid) but possibly a different
    // path. Never matches on paths or identifier strings - see the .cpp.
    std::optional<juce::PluginDescription> findLocalMatch (const juce::PluginDescription& saved) const;

    // Resolution order: NvAfx sentinel -> the saved description verbatim ->
    // findLocalMatch(). Fills `resolved` + `outcome`; null when nothing resolved.
    std::unique_ptr<juce::AudioPluginInstance> resolveInstance (const juce::PluginDescription& saved,
                                                                juce::PluginDescription& resolved,
                                                                SlotOutcome& outcome);

    // Restores a saved state blob onto a live instance. False (with `why` filled)
    // only when a blob was present but rejected - an absent blob is not a failure.
    // `verifyIdentity` additionally checks that the blob really belongs to this
    // plugin; it is set only when the plugin was relinked from a different path,
    // i.e. exactly when the blob might have come from something else.
    bool applySlotState (juce::AudioPluginInstance& instance,
                         const juce::PluginDescription& resolved,
                         const juce::String& base64, bool verifyIdentity, juce::String& why);

    juce::String describeMissingPlugin (const juce::PluginDescription& saved,
                                        const juce::String& formatManagerError) const;
    static juce::String describeOutcome (const SlotOutcome&);

    // Profile plumbing.
    michost::profile::Payload currentProfilePayload() const;
    void teardownChain();          // closes editors, removes every live node (async), clears `chain`
    void mergeSearchPaths (const juce::StringArray& vst3, const juce::StringArray& vst, ProfileSummary&);
    void applyProfilePrefs (bool monitorEnabled, float monitorGain);
    void noteResolvedPlugin (int chainIndex, const SlotOutcome&);   // teaches the Add menu
    bool rebuildSlotInPlace (int index, SlotOutcome& outcome);      // no rebuild/save tail
    void pruneChainBackups (int keepNewest);
    void installBundledBinaries (const michost::profile::LoadResult&, ProfileSummary&);
    juce::File importStagingDirectory() const;

    double preferredSampleRate() const;
    int preferredBlockSize() const;

    juce::PropertiesFile& props;
    juce::AudioProcessorGraph graph;
    RateMatchedBridge bridge { graph };
    juce::AudioProcessorGraph::NodeID inputNodeID, outputNodeID;
    std::vector<Slot> chain;
    bool hasShutDown = false;

    int lastSeenXRunsIn = 0, lastSeenXRunsOut = 0, cumulativeXRuns = 0, timerTicks = 0;
    int ticksSinceRebuild = 0;   // 1 Hz ticks since rebuildConnections(), capped at 2
    bool monitorArmed = false;   // monitor callback attached + tap running

    // Idle sleep.
    struct TickTimer final : juce::Timer
    {
        std::function<void()> onTick;
        void timerCallback() override { if (onTick != nullptr) onTick(); }
    };

    ListenerWatch listenerWatch;
    TickTimer outputHoldTimer;          // runs only while a wake is holding the output
    bool asleep = false;
    juce::uint32 lastNeededMs = 0;      // when something last needed the chain running
    juce::uint32 fellAsleepMs = 0, wakeStartedMs = 0;
    int devicesOpenedAfterMs = 0, outputOpenedInMs = 0, settledTicks = 0;
    int xrunGraceUntilTick = -1;        // see accumulateXRuns()

    WatchedSide inputSide  { &inputDeviceManager,  "desiredInputDevice",  {}, true };
    WatchedSide outputSide { &outputDeviceManager, "desiredOutputDevice", {}, false };
    juce::uint32 lastUserInteractionMs = 0;

    // Change messages arrive asynchronously, so a bool guard around the
    // watchdog's own setAudioDeviceSetup call would always be false again by
    // delivery time; suppress adoption by timestamp instead.
    juce::uint32 lastWatchdogActionMs = 0;

    Health health = Health::noDevice;
    juce::String healthText;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AudioEngine)
};
