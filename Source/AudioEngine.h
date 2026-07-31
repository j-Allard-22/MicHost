// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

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
                    private juce::Timer
{
public:
    explicit AudioEngine (juce::PropertiesFile& propertiesFile);
    ~AudioEngine() override;

    void initialise();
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
    enum class Health { ok, degraded, noDevice };
    Health getHealth() const noexcept { return health; }
    juce::String getHealthText() const { return healthText; }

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

    std::function<void()> onChainChanged;                                     // message thread
    std::function<void (juce::AudioProcessorGraph::NodeID)> onPluginRemoved;  // called BEFORE the node dies

private:
    struct Slot
    {
        juce::AudioProcessorGraph::NodeID nodeID;
        juce::String name;
        std::unique_ptr<juce::XmlElement> unloadedXml; // non-null = missing plugin; holds the saved SLOT verbatim
        bool bypassed = false;                         // user-disabled: kept in the graph but routed around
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
    void logCurrentDeviceState (const juce::String& context) const;
    void adoptSideAsDesired (WatchedSide& side, const juce::String& reason);
    void runDeviceWatchdog();
    void reconcileSide (WatchedSide& side);
    void reconcileMonitoring();   // owns the armed state; self-heals on device change
    void updateHealth();
    void accumulateXRuns (juce::AudioDeviceManager& manager, int& lastSeen, const char* label);
    void rebuildConnections();
    void restoreChain();
    void saveChain();
    double preferredSampleRate() const;
    int preferredBlockSize() const;

    juce::PropertiesFile& props;
    juce::AudioProcessorGraph graph;
    RateMatchedBridge bridge { graph };
    juce::AudioProcessorGraph::NodeID inputNodeID, outputNodeID;
    std::vector<Slot> chain;
    bool hasShutDown = false;

    int lastSeenXRunsIn = 0, lastSeenXRunsOut = 0, cumulativeXRuns = 0, timerTicks = 0;
    bool monitorArmed = false;   // monitor callback attached + tap running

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
