// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "AudioEngine.h"
#include "PluginScanning.h"
#include "NvAfxDenoiserProcessor.h"
#include "NvAfxLoader.h"

AudioEngine::AudioEngine (juce::PropertiesFile& propertiesFile)
    : props (propertiesFile)
{
}

AudioEngine::~AudioEngine()
{
    shutdown();
}

void AudioEngine::initialise (bool startHidden)
{
    juce::addDefaultFormatsToManager (formatManager);

    // Probe plugin files in a throwaway child process so a crashing plugin
    // can't take the host down mid-scan.
    knownPlugins.setCustomScanner (std::make_unique<CustomPluginScanner>());

    if (auto xml = props.getXmlValue ("pluginList"))
        knownPlugins.recreateFromXml (*xml);

    knownPlugins.addChangeListener (this);

    using IOProc = juce::AudioProcessorGraph::AudioGraphIOProcessor;
    inputNodeID  = graph.addNode (std::make_unique<IOProc> (IOProc::audioInputNode))->nodeID;
    outputNodeID = graph.addNode (std::make_unique<IOProc> (IOProc::audioOutputNode))->nodeID;

    restoreChain();

    inputSide.desired  = props.getValue (inputSide.propsKey);
    outputSide.desired = props.getValue (outputSide.propsKey);

    auto inXml  = props.getXmlValue ("audioInputDeviceState");
    auto outXml = props.getXmlValue ("audioOutputDeviceState");
    auto monXml = props.getXmlValue ("audioMonitorDeviceState");

    // One-time migration from the pre-bridge combined-device key: split the
    // saved names across the two managers and seed the desired-device keys.
    if (auto legacy = props.getXmlValue ("audioDeviceState"))
    {
        if (inputSide.desired.isEmpty() && outputSide.desired.isEmpty())
        {
            inputSide.desired  = legacy->getStringAttribute ("audioInputDeviceName");
            outputSide.desired = legacy->getStringAttribute ("audioOutputDeviceName");
        }

        auto makeSideXml = [&legacy] (const juce::String& inputName, const juce::String& outputName)
        {
            auto xml = std::make_unique<juce::XmlElement> ("DEVICESETUP");
            xml->setAttribute ("deviceType", legacy->getStringAttribute ("deviceType"));
            xml->setAttribute ("audioInputDeviceName", inputName);
            xml->setAttribute ("audioOutputDeviceName", outputName);
            return xml;
        };

        if (inXml == nullptr)
            inXml = makeSideXml (inputSide.desired, {});

        if (outXml == nullptr)
            outXml = makeSideXml ({}, outputSide.desired);

        props.removeValue ("audioDeviceState");
        michost::log ("Migrated combined device state to split input/output state");
    }

    // Upgrade path: adopt previously saved names as the desired ones so the
    // watchdog can defend them from now on.
    if (inputSide.desired.isEmpty() && inXml != nullptr)
        inputSide.desired = inXml->getStringAttribute ("audioInputDeviceName");

    if (outputSide.desired.isEmpty() && outXml != nullptr)
        outputSide.desired = outXml->getStringAttribute ("audioOutputDeviceName");

    props.setValue (inputSide.propsKey, inputSide.desired);
    props.setValue (outputSide.propsKey, outputSide.desired);

    // Idle sleep: find out, before any device is opened, whether anything is
    // recording the cable. Starting in the tray with nobody listening is the
    // login case, and there the chain must never run at all: its first block is
    // what loads the NVIDIA SDK, and that memory cannot be given back.
    listenerWatch.onChange = [this] { triggerAsyncUpdate(); };
    outputHoldTimer.onTick = [this] { releaseOutputHoldWhenReady(); };
    listenerWatch.setRenderEndpoint (watchedOutputName());
    listenerWatch.start();

    const auto listeners = listenerWatch.pollNow();
    const bool startAsleep = startHidden
                          && isIdleSleepEnabled()
                          && ! isMonitoringEnabled()
                          && listeners.state == ListenerWatch::State::quiet;

    // Never silently fall back to default devices once the user has chosen:
    // at login the saved (USB) mic may not have enumerated yet, and "default"
    // would render the processed mic into the speakers while Discord reads
    // silence from the cable. No device + a red tray is the honest failure
    // mode; the watchdog reopens the right device the moment it appears.
    inputDeviceManager.initialise  (2, 0, inXml.get(),  /*selectDefaultDeviceOnFailure*/ inXml == nullptr);
    outputDeviceManager.initialise (0, 2, outXml.get(), /*selectDefaultDeviceOnFailure*/ outXml == nullptr);

    // Monitor is opt-in: it must never auto-grab a default output (that could
    // blast the processed mic into random speakers, or worse into the cable).
    // NOTE: selectDefaultDeviceOnFailure is only honoured inside
    // initialiseFromXML - with a null xml, AudioDeviceManager::initialise falls
    // straight through to initialiseDefault() and opens the Windows default
    // playback endpoint regardless of the flag. So on first run we still have to
    // scan device types (the selector needs them) and then close what it grabbed.
    if (monXml != nullptr)
    {
        monitorDeviceManager.initialise (0, 2, monXml.get(), /*selectDefaultDeviceOnFailure*/ false);
    }
    else
    {
        monitorDeviceManager.initialise (0, 2, nullptr, false);
        monitorDeviceManager.closeAudioDevice(); // stay silent until the user picks
    }

    // Prefer 48 kHz on first run: the GoXLR runs at a fixed 48 kHz, and
    // matching rates end-to-end avoids hidden shared-mode resampling.
    for (auto* firstRun : { inXml == nullptr ? &inputDeviceManager : nullptr,
                            outXml == nullptr ? &outputDeviceManager : nullptr })
    {
        if (firstRun != nullptr)
        {
            auto setup = firstRun->getAudioDeviceSetup();
            setup.sampleRate = 48000.0;
            firstRun->setAudioDeviceSetup (setup, true);
        }
    }

    inputDeviceManager.addChangeListener (this);
    outputDeviceManager.addChangeListener (this);

    bridge.setFreezeRatio (props.getBoolValue ("bridgeFreezeRatio", false));
    bridge.setOutputPinnedSilent (props.getBoolValue ("bridgeHoldOutput", false));
    bridge.setTestNoise (props.getBoolValue ("bridgeTestNoise", false));

    lastNeededMs = juce::Time::getMillisecondCounter();

    if (startAsleep)
    {
        // The managers were opened above only so that each knows its device and
        // setup. Closed again before a callback is attached: no audio has run
        // and the graph has not been prepared.
        lastWatchdogActionMs = lastNeededMs;
        inputDeviceManager.closeAudioDevice();
        outputDeviceManager.closeAudioDevice();
        asleep = true;
        fellAsleepMs = lastNeededMs;
        listenerWatch.setWatchingClosely (true);
    }

    inputDeviceManager.addAudioCallback (&bridge.getCaptureCallback());
    outputDeviceManager.addAudioCallback (&bridge.getRenderCallback());

    bridge.setMonitorGain (getMonitorGain());
    reconcileMonitoring(); // arms the monitor iff it was enabled and is safely routed

    rebuildConnections();
    logCurrentDeviceState ("Engine initialised");

    if (! isIdleSleepEnabled())
        michost::log ("Idle: sleep is switched off - the chain runs whether or not anything is listening");
    else if (listeners.state == ListenerWatch::State::quiet || listeners.state == ListenerWatch::State::heard)
        michost::log ("Idle: watching " + listeners.watching + " for programs recording it"
                      + (startAsleep ? " - nothing is, so starting asleep (devices closed)"
                                     : listeners.listeners.isNotEmpty() ? " - " + listeners.listeners + " is" : juce::String()));
    else
        michost::log ("Idle: staying awake - " + (listeners.detail.isNotEmpty() ? listeners.detail
                                                                                 : juce::String ("the cable's recording endpoint is not known yet")));

    updateHealth(); // the tray icon reads health right after construction
    startTimer (1000);
}

void AudioEngine::shutdown()
{
    if (hasShutDown)
        return;

    hasShutDown = true;

    stopTimer();
    outputHoldTimer.stopTimer();
    listenerWatch.stop();               // joins: after this its thread can no longer reach us
    listenerWatch.onChange = nullptr;
    cancelPendingUpdate();
    saveState();
    inputDeviceManager.removeChangeListener (this);
    outputDeviceManager.removeChangeListener (this);
    knownPlugins.removeChangeListener (this);
    inputDeviceManager.removeAudioCallback (&bridge.getCaptureCallback());
    outputDeviceManager.removeAudioCallback (&bridge.getRenderCallback());
    bridge.setMonitorActive (false);
    monitorDeviceManager.removeAudioCallback (&bridge.getMonitorRenderCallback());
    graph.clear();
    inputDeviceManager.closeAudioDevice();
    outputDeviceManager.closeAudioDevice();
    monitorDeviceManager.closeAudioDevice();
}

void AudioEngine::changeListenerCallback (juce::ChangeBroadcaster* source)
{
    if (source == &inputDeviceManager || source == &outputDeviceManager)
    {
        auto& side = source == &inputDeviceManager ? inputSide : outputSide;

        logCurrentDeviceState (side.isInput ? "Input device change" : "Output device change");

        // Adopt as the new desired device only when the change is
        // user-attributable: a recent click in a selector or keyboard focus
        // inside one right now - and never shortly after a watchdog action
        // (its own change messages arrive asynchronously).
        auto now = juce::Time::getMillisecondCounter();
        auto userAttributable = (now - lastUserInteractionMs < 10000)
                             || (selectorHasFocus != nullptr && selectorHasFocus());

        if (userAttributable
            && now - lastWatchdogActionMs > 2000
            && side.manager->getCurrentAudioDevice() != nullptr)
        {
            adoptSideAsDesired (side, "user selection");
        }
    }
    else if (source == &knownPlugins)
    {
        if (auto xml = knownPlugins.createXml())
            props.setValue ("pluginList", xml.get());
    }
}

void AudioEngine::accumulateXRuns (juce::AudioDeviceManager& manager, int& lastSeen, const char* label)
{
    // The device counter resets to zero whenever the device reopens; fold it
    // into a monotonic total so soak tests survive unplug/sleep cycles.
    auto current = juce::jmax (0, manager.getXRunCount());

    // A capture stream reports one discontinuity for its very first packet.
    // Waking from idle sleep starts one every time, and a day of calls must not
    // read as a day of glitches: what a stream reports in its first two seconds
    // after a wake is the baseline, not a count.
    if (timerTicks <= xrunGraceUntilTick)
    {
        lastSeen = current;
        return;
    }

    if (current < lastSeen)
        lastSeen = 0;

    if (current > lastSeen)
    {
        auto delta = current - lastSeen;
        cumulativeXRuns += delta;
        lastSeen = current;
        michost::log ("XRuns (" + juce::String (label) + "): +" + juce::String (delta)
                      + " device=" + juce::String (current)
                      + " cumulative=" + juce::String (cumulativeXRuns));
    }
}

void AudioEngine::timerCallback()
{
    ++timerTicks;

    accumulateXRuns (inputDeviceManager, lastSeenXRunsIn, "input");
    accumulateXRuns (outputDeviceManager, lastSeenXRunsOut, "output");

    // Periodic save bounds what a power cut or Task Manager kill can lose:
    // plugin parameter tweaks are only captured by getStateInformation here
    // or at clean shutdown.
    if (timerTicks % 300 == 0)
        saveState();

    // One telemetry line per minute - the soak-test deliverable.
    //   corr      what the rate controller is doing at this instant: near zero,
    //             with a brief pulse of a few hundred ppm each time the two
    //             callback grids slide a block past each other.
    //   drift     its long-run mean = the measured clock drift of this pair.
    //   underruns the ring ran dry: an audible gap on the cable.
    //   render    the slowest render callback of the minute. Past one cable
    //             period (10 ms) it is a late feed, and "XRuns (output)" counts it.
    //   nvafx     the slowest single NVIDIA denoiser frame of the minute, on its
    //             own thread: it no longer counts towards render. It has about
    //             14 ms before the frame is given up on.
    //   late      denoiser frames of the minute that were given up on and went
    //             out undenoised (10 ms each) - the GPU was busy elsewhere (a
    //             game), not this app or its plugins.
    // (Props key "debugTelemetrySeconds": a shorter period, for experiments.)
    if (timerTicks % juce::jlimit (5, 3600, props.getIntValue ("debugTelemetrySeconds", 60)) == 0 && bridge.isRunning())
    {
        const auto renderMs   = bridge.takeWorstRenderMs();
        const auto nvafxMs    = NvAfxDenoiserProcessor::takeWorstRunMs();
        const auto lateFrames = NvAfxDenoiserProcessor::takeLateFrames();

        michost::log ("Bridge: fill=" + juce::String (bridge.getRingFill())
                      + "/" + juce::String (bridge.getRingTarget())
                      + " corr=" + juce::String (bridge.getCorrectionPpm(), 1) + "ppm"
                      + " drift=" + juce::String (bridge.getDriftPpm(), 1) + "ppm"
                      + " underruns=" + juce::String (bridge.getUnderruns())
                      + " overruns=" + juce::String (bridge.getOverruns())
                      + " render=" + juce::String (renderMs, 1) + "ms"
                      + (nvafxMs > 0.0 || lateFrames > 0
                             ? " nvafx=" + juce::String (nvafxMs, 1) + "ms late=" + juce::String (lateFrames)
                             : juce::String()));
    }

    // Two ticks, not one: see idleDisabledSlots().
    ticksSinceRebuild = juce::jmin (ticksSinceRebuild + 1, 2);

    if (ticksSinceRebuild == 2)
        idleDisabledSlots();

    reconcileMonitoring();
    reconcileIdle();        // may close both devices, or open them: before the watchdog looks
    runDeviceWatchdog();
    updateHealth();
}

//==============================================================================
// Idle sleep

void AudioEngine::handleAsyncUpdate()
{
    reconcileIdle();
    updateHealth();
}

void AudioEngine::setIdleSleepEnabled (bool shouldSleepWhenUnheard)
{
    props.setValue ("idleSleep", shouldSleepWhenUnheard);
    michost::log (juce::String ("Idle: sleep switched ") + (shouldSleepWhenUnheard ? "on" : "off"));
    reconcileIdle();
    updateHealth();
}

// The render endpoint whose far end is watched: the output the user chose, not
// whatever happens to be open (nothing is, while asleep). The props key is a
// test hook - it lets an instance that renders somewhere harmless sleep and
// wake on the real cable's sessions.
juce::String AudioEngine::watchedOutputName() const
{
    return props.getValue ("debugIdleWatchOutput", outputSide.desired);
}

// How long nothing may have needed the chain before the devices are closed.
// Long enough that a program which drops and reopens its capture stream -
// changing channel, or one that only records while a key is held - finds the
// chain still running.
int AudioEngine::sleepHoldSeconds() const
{
    return juce::jlimit (5, 3600, props.getIntValue ("idleSleepHoldSeconds", 120));
}

// Why the chain has to be running right now; empty when nothing needs it.
juce::String AudioEngine::whyAwake() const
{
    if (! isIdleSleepEnabled())
        return "sleep is switched off";

    if (isMonitoringEnabled() && ! monitorEqualsOutput())
        return "monitoring is on";

    if (interfaceIsShowing != nullptr && interfaceIsShowing())
        return "the window is open";

    const auto report = listenerWatch.getReport();

    switch (report.state)
    {
        case ListenerWatch::State::heard:     return report.listeners + " is recording " + report.watching;
        case ListenerWatch::State::notACable: return report.detail;
        case ListenerWatch::State::unknown:   return report.detail.isNotEmpty() ? report.detail
                                                                                : juce::String ("the cable's recording endpoint is not known yet");
        case ListenerWatch::State::quiet:     break;
    }

    return {};
}

juce::String AudioEngine::getIdleStatusText() const
{
    if (! isIdleSleepEnabled())
        return "Runs all the time.";

    const auto report = listenerWatch.getReport();

    if (asleep)
        return "Asleep: nothing is recording " + report.watching + ".";

    const auto why = whyAwake();

    if (why.isNotEmpty())
        return report.state == ListenerWatch::State::notACable || report.state == ListenerWatch::State::unknown
                 ? "Cannot sleep: " + why + "."
                 : "Awake: " + why + ".";

    const auto idleFor = (int) ((juce::Time::getMillisecondCounter() - lastNeededMs) / 1000);

    return "Nothing is recording " + report.watching + " - sleeping in "
         + juce::String (juce::jmax (0, sleepHoldSeconds() - idleFor)) + " s.";
}

void AudioEngine::reconcileIdle()
{
    if (hasShutDown)
        return;

    listenerWatch.setRenderEndpoint (watchedOutputName());

    const auto now = juce::Time::getMillisecondCounter();
    const auto why = whyAwake();

    if (why.isNotEmpty())
    {
        lastNeededMs = now;

        if (asleep)
            wakeUp (why);
    }
    else if (! asleep && now - lastNeededMs >= (juce::uint32) sleepHoldSeconds() * 1000u)
    {
        goToSleep();
    }
}

void AudioEngine::goToSleep()
{
    michost::log ("Idle: nothing has recorded " + listenerWatch.getReport().watching + " for "
                  + juce::String (sleepHoldSeconds()) + " s, the window is closed and monitoring is off"
                    " - going to sleep (closing both devices)");

    outputHoldTimer.stopTimer();
    bridge.setOutputHeld (false);

    asleep = true;
    fellAsleepMs = juce::Time::getMillisecondCounter();

    // The device-change messages these two send arrive later; this timestamp
    // is what stops them being read as the user choosing "no device".
    lastWatchdogActionMs = fellAsleepMs;

    // Capture first, so nothing is pushing into the stage while the render side
    // (which releases the graph: every plugin, and the denoiser's worker and
    // effect) goes down.
    inputDeviceManager.closeAudioDevice();
    outputDeviceManager.closeAudioDevice();

    listenerWatch.takeWorstPollMs();
    listenerWatch.setWatchingClosely (true);
}

void AudioEngine::wakeUp (const juce::String& why)
{
    wakeStartedMs = juce::Time::getMillisecondCounter();

    michost::log ("Idle: waking after " + juce::RelativeTime::milliseconds ((juce::int64) (wakeStartedMs - fellAsleepMs)).getDescription()
                  + " asleep - " + why
                  + " (slowest listener poll " + juce::String (listenerWatch.takeWorstPollMs(), 1) + " ms)");

    asleep = false;
    lastNeededMs = wakeStartedMs;
    listenerWatch.setWatchingClosely (false);

    // Whoever just started recording must not get the first moments of the
    // chain: the denoiser builds its effect on the first block it is given and
    // lets the room through until it has it. The chain runs; the output is
    // held until releaseOutputHoldWhenReady() sees the denoiser ready.
    bridge.setOutputHeld (true);
    settledTicks = 0;

    lastWatchdogActionMs = wakeStartedMs;   // see goToSleep()

    wakeSide (outputSide);  // the render side prepares the graph, so it goes first
    outputOpenedInMs = (int) (juce::Time::getMillisecondCounter() - wakeStartedMs);
    wakeSide (inputSide);

    devicesOpenedAfterMs = (int) (juce::Time::getMillisecondCounter() - wakeStartedMs);
    lastWatchdogActionMs = juce::Time::getMillisecondCounter();
    xrunGraceUntilTick = timerTicks + 2;
    outputHoldTimer.startTimer (10);
}

void AudioEngine::wakeSide (WatchedSide& side)
{
    side.backoffSeconds = 5;
    side.nextReconcileTick = 0;
    side.loggedWaiting = false;

    const auto setup = side.manager->getAudioDeviceSetup();
    const auto last = side.isInput ? setup.inputDeviceName : setup.outputDeviceName;

    // The device that was closed, exactly as it was set up.
    if (last.isNotEmpty() && (side.desired.isEmpty() || last == side.desired))
        side.manager->restartLastAudioDevice();

    // Not back - unplugged while asleep, or it never opened this session: the
    // watchdog's own path rescans, then reopens it by name or says what it is
    // waiting for, and keeps trying from the next tick on.
    if (side.manager->getCurrentAudioDevice() == nullptr && side.desired.isNotEmpty())
        reconcileSide (side);
}

bool AudioEngine::denoisersHaveSettled() const
{
    for (auto& slot : chain)
    {
        if (slot.bypassed || slot.unloadedXml != nullptr)
            continue;

        if (auto node = graph.getNodeForId (slot.nodeID))
            if (auto* denoiser = dynamic_cast<NvAfxDenoiserProcessor*> (node->getProcessor()))
                if (! denoiser->hasSettled())
                    return false;
    }

    return true;
}

// Runs every 10 ms from wakeUp() until the output is let go.
void AudioEngine::releaseOutputHoldWhenReady()
{
    const auto waitedMs = (int) (juce::Time::getMillisecondCounter() - wakeStartedMs);

    // Nothing to wait for if the chain is not running (a device did not come
    // back: the watchdog owns that now), and no waiting for ever - a first-ever
    // load builds a TensorRT engine and can take half a minute.
    const bool running = bridge.isRunning();
    const bool settled = ! running || denoisersHaveSettled();
    const bool gaveUp  = waitedMs >= 5000;

    // A frame cut before the effect was ready still goes out undenoised one
    // block later, so "ready" has to have held for a few blocks.
    settledTicks = settled ? settledTicks + 1 : 0;

    if (! gaveUp && settledTicks < 4)
        return;

    outputHoldTimer.stopTimer();
    bridge.setOutputHeld (false);

    michost::log ("Idle: awake - audio on the cable " + juce::String (waitedMs) + " ms after the wake began (output and chain ready in "
                  + juce::String (outputOpenedInMs) + " ms, input in " + juce::String (devicesOpenedAfterMs - outputOpenedInMs) + " ms)"
                  + (! running ? " - but the chain is not running yet, see the watchdog lines"
                               : settled ? juce::String()
                                         : " - the denoiser is still loading: audio goes out undenoised until it is"));
}

// Stops running the slots the user has disabled. rebuildConnections() only
// routes around them, and the graph calls every node it holds whether or not
// anything is wired to it - a disabled RNNoise was 12 % of the render thread.
// A suspended processor is the one thing the graph skips: it clears that node's
// buffer and moves on.
//
// Deliberately late. A suspended node puts out silence, and the rewiring that
// takes a slot out of the signal path is asynchronous: suspended at the click,
// the slot would mute the whole chain until the new topology reached the audio
// thread. So this waits for the second 1 Hz tick after the last rebuild. The
// first is not enough - if the message thread was busy, that tick can already
// be queued ahead of the graph's own async update - but ticks never arrive in
// bursts, so by the second one the update has run and the audio thread, which
// adopts it on its next block, is a hundred blocks past it.
//
// The other direction is rebuildConnections()'s job, and it is not late.
void AudioEngine::idleDisabledSlots()
{
    for (auto& slot : chain)
    {
        if (! slot.bypassed || slot.unloadedXml != nullptr)
            continue;

        if (auto node = graph.getNodeForId (slot.nodeID))
        {
            if (auto* processor = node->getProcessor(); processor != nullptr && ! processor->isSuspended())
            {
                processor->suspendProcessing (true);
                michost::log ("Chain: \"" + slot.name + "\" is disabled - no longer processed");
            }
        }
    }
}

void AudioEngine::logCurrentDeviceState (const juce::String& context) const
{
    auto describe = [] (const juce::AudioDeviceManager& manager, bool isInput) -> juce::String
    {
        if (auto* device = const_cast<juce::AudioDeviceManager&> (manager).getCurrentAudioDevice())
        {
            auto setup = manager.getAudioDeviceSetup();
            return "\"" + (isInput ? setup.inputDeviceName : setup.outputDeviceName)
                 + "\" rate=" + juce::String (device->getCurrentSampleRate(), 0)
                 + " buffer=" + juce::String (device->getCurrentBufferSizeSamples());
        }

        return "(none)";
    };

    michost::log (context + ": input=" + describe (inputDeviceManager, true)
                  + " output=" + describe (outputDeviceManager, false)
                  + " monitor=" + describe (monitorDeviceManager, false)
                  + (isMonitoringEnabled() ? " (monitoring ON)" : " (monitoring off)"));
}

void AudioEngine::adoptSideAsDesired (WatchedSide& side, const juce::String& reason)
{
    auto setup = side.manager->getAudioDeviceSetup();
    auto current = side.isInput ? setup.inputDeviceName : setup.outputDeviceName;

    if (current == side.desired || current.isEmpty())
        return;

    side.desired = current;
    props.setValue (side.propsKey, side.desired);
    michost::log ("Desired " + juce::String (side.isInput ? "input" : "output")
                  + " now \"" + side.desired + "\" (" + reason + ")");
}

void AudioEngine::runDeviceWatchdog()
{
    // Asleep, both devices are closed on purpose (reconcileIdle): reopening
    // them is wakeUp()'s job and nobody else's.
    if (asleep)
        return;

    // A side with no desired name yet (true first run, until the user picks)
    // has no intent to defend - the watchdog stays inert for it.
    for (auto* side : { &inputSide, &outputSide })
        if (side->desired.isNotEmpty())
            reconcileSide (*side);
}

void AudioEngine::reconcileSide (WatchedSide& side)
{
    auto* device = side.manager->getCurrentAudioDevice();
    auto setup = side.manager->getAudioDeviceSetup();
    auto current = side.isInput ? setup.inputDeviceName : setup.outputDeviceName;

    // "Usable" excludes an open-but-dead device reporting a zero rate.
    auto usable = device != nullptr && device->getCurrentSampleRate() > 0.0;

    if (usable && current == side.desired)
    {
        side.backoffSeconds = 5;
        side.nextReconcileTick = 0; // a fresh failure episode retries immediately
        side.loggedWaiting = false;
        return;
    }

    if (timerTicks < side.nextReconcileTick)
        return;

    side.nextReconcileTick = timerTicks + side.backoffSeconds;
    side.backoffSeconds = juce::jmin (15, side.backoffSeconds + 5);

    auto* type = side.manager->getCurrentDeviceTypeObject();
    if (type == nullptr)
        return;

    type->scanForDevices();

    if (! type->getDeviceNames (side.isInput).contains (side.desired))
    {
        // The desired device is gone. If JUCE's own device-loss handling fell
        // back to something else, close it: capturing a mic the user never
        // chose (or blasting the chain out of their speakers) is worse than
        // honest silence and a red tray.
        if (device != nullptr)
        {
            michost::log ("Watchdog: closing non-desired " + juce::String (side.isInput ? "input" : "output")
                          + " \"" + current + "\" while waiting for \"" + side.desired + "\"");
            lastWatchdogActionMs = juce::Time::getMillisecondCounter();
            side.manager->closeAudioDevice();
        }

        if (! side.loggedWaiting)
        {
            michost::log ("Watchdog: waiting for " + juce::String (side.isInput ? "input" : "output")
                          + " \"" + side.desired + "\" to appear");
            side.loggedWaiting = true;
        }

        return;
    }

    auto want = setup;
    (side.isInput ? want.inputDeviceName : want.outputDeviceName) = side.desired;
    want.useDefaultInputChannels  = true;
    want.useDefaultOutputChannels = true;
    want.sampleRate = 48000.0;
    want.bufferSize = 0; // device default

    michost::log ("Watchdog: reopening " + juce::String (side.isInput ? "input" : "output")
                  + " \"" + side.desired + "\"");

    lastWatchdogActionMs = juce::Time::getMillisecondCounter();
    auto error = side.manager->setAudioDeviceSetup (want, true);

    if (error.isNotEmpty())
        michost::log ("Watchdog: reopen failed: " + error);
    else
    {
        michost::log ("Watchdog: reopen succeeded");
        side.backoffSeconds = 5;
        side.loggedWaiting = false;
    }
}

void AudioEngine::updateHealth()
{
    auto previous = health;
    juce::String text;

    auto* inputDevice  = inputDeviceManager.getCurrentAudioDevice();
    auto* outputDevice = outputDeviceManager.getCurrentAudioDevice();

    if (asleep)
    {
        // No devices, and that is the point - not the red "no device" state.
        health = Health::asleep;
        text = "asleep - nothing is recording " + listenerWatch.getReport().watching
             + ". Wakes when a program does.";
    }
    else if (inputDevice == nullptr || outputDevice == nullptr)
    {
        health = Health::noDevice;
        auto& missingSide = inputDevice == nullptr ? inputSide : outputSide;
        text = juce::String (inputDevice == nullptr ? "No input device" : "No output device")
             + (missingSide.desired.isNotEmpty() ? " - waiting for \"" + missingSide.desired + "\""
                                                 : " - open MicHost and pick devices");
    }
    else
    {
        auto inSetup  = inputDeviceManager.getAudioDeviceSetup();
        auto outSetup = outputDeviceManager.getAudioDeviceSetup();
        auto inRate   = inputDevice->getCurrentSampleRate();
        auto outRate  = outputDevice->getCurrentSampleRate();

        auto offDesired = (inputSide.desired.isNotEmpty()  && inSetup.inputDeviceName   != inputSide.desired)
                       || (outputSide.desired.isNotEmpty() && outSetup.outputDeviceName != outputSide.desired);

        if (offDesired)
        {
            health = Health::degraded;
            text = "Wrong device: on \"" + inSetup.inputDeviceName + "\" -> \"" + outSetup.outputDeviceName + "\"";
        }
        else if (inputLooksLikeVirtualCable())
        {
            health = Health::degraded;
            text = "Input is a virtual cable - feedback loop";
        }
        else if (inputEqualsOutput())
        {
            health = Health::degraded;
            text = "Input and output are the same device - feedback loop";
        }
        else if (getMonitorWarning().isNotEmpty())
        {
            // A misrouted monitor can loop back into the captured mic and reach
            // the far end as doubled audio, so it degrades health even though a
            // merely ABSENT monitor never does.
            health = Health::degraded;
            text = "Monitor routing problem - open MicHost for details";
        }
        else if (! juce::exactlyEqual (inRate, 48000.0) || ! juce::exactlyEqual (outRate, 48000.0))
        {
            health = Health::degraded;
            text = "Rates " + juce::String (inRate / 1000.0, 1) + "/"
                 + juce::String (outRate / 1000.0, 1) + " kHz (want 48/48)";
        }
        else
        {
            health = Health::ok;
            text = inSetup.inputDeviceName + " -> " + outSetup.outputDeviceName
                 + ", 48 kHz, drift " + juce::String (bridge.getDriftPpm(), 0) + " ppm"
                 + ", xruns " + juce::String (cumulativeXRuns);
        }
    }

    healthText = "MicHost: " + text;

    if (health != previous)
        michost::log ("Health: " + juce::String (health == Health::ok ? "OK"
                                  : health == Health::degraded ? "DEGRADED"
                                  : health == Health::asleep ? "ASLEEP" : "NO DEVICE")
                      + " - " + text);
}

void AudioEngine::rebuildConnections()
{
    // Async updates coalesce all the removals/re-adds below into a single
    // render-sequence publication, so the audio thread never sees the
    // half-disconnected intermediate topology (which is an audible dropout).
    constexpr auto async = juce::AudioProcessorGraph::UpdateKind::async;

    // A slot that was disabled long enough to be suspended (idleDisabledSlots)
    // and is enabled again is woken here, before it is wired in: it is still
    // outside the signal path, so there is nothing to hear. reset() makes it
    // drop whatever it was holding when it stopped - an old compressor
    // envelope, a filter's state, the denoiser's last 10 ms - so it starts from
    // silence, as it did when disabled slots were still being run.
    for (auto& slot : chain)
    {
        if (slot.bypassed || slot.unloadedXml != nullptr)
            continue;

        if (auto node = graph.getNodeForId (slot.nodeID))
        {
            if (auto* processor = node->getProcessor(); processor != nullptr && processor->isSuspended())
            {
                processor->reset();
                processor->suspendProcessing (false);
                michost::log ("Chain: \"" + slot.name + "\" is enabled - processing again");
            }
        }
    }

    ticksSinceRebuild = 0;   // holds idleDisabledSlots() off until this rewiring is live

    for (auto& connection : graph.getConnections())
        graph.removeConnection (connection, async);

    // The bridge always presents two channels to the graph (mono mics are
    // fanned out in RateMatchedBridge::capture), so wiring is straight 2-ch.
    auto connectPair = [this, async] (juce::AudioProcessorGraph::NodeID source,
                                      juce::AudioProcessorGraph::NodeID destination)
    {
        for (int ch = 0; ch < 2; ++ch)
            graph.addConnection ({ { source, ch }, { destination, ch } }, async);
    };

    auto previous = inputNodeID;

    for (auto& slot : chain)
    {
        if (slot.unloadedXml != nullptr || slot.bypassed) // missing OR user-disabled: route around it
            continue;

        connectPair (previous, slot.nodeID);
        previous = slot.nodeID;
    }

    connectPair (previous, outputNodeID);
}

juce::AudioPluginInstance* AudioEngine::getPluginInstance (int index) const
{
    if (! juce::isPositiveAndBelow (index, (int) chain.size()))
        return nullptr;

    if (auto node = graph.getNodeForId (chain[(size_t) index].nodeID))
        return dynamic_cast<juce::AudioPluginInstance*> (node->getProcessor());

    return nullptr;
}

juce::String AudioEngine::getPluginName (int index) const
{
    if (! juce::isPositiveAndBelow (index, (int) chain.size()))
        return {};

    return chain[(size_t) index].name;
}

juce::AudioProcessorGraph::NodeID AudioEngine::getNodeID (int index) const
{
    if (! juce::isPositiveAndBelow (index, (int) chain.size()))
        return {};

    return chain[(size_t) index].nodeID;
}

bool AudioEngine::addPlugin (const juce::PluginDescription& desc, juce::String& errorMessage)
{
    auto instance = formatManager.createPluginInstance (desc, preferredSampleRate(),
                                                        preferredBlockSize(), errorMessage);
    if (instance == nullptr)
        return false;

    auto node = graph.addNode (std::move (instance));
    if (node == nullptr)
    {
        errorMessage = "The graph could not accept the plugin.";
        return false;
    }

    chain.push_back ({ node->nodeID, desc.name, nullptr });
    rebuildConnections();
    saveChain();

    if (onChainChanged)
        onChainChanged();

    return true;
}

bool AudioEngine::addNoiseSuppression (juce::String& errorMessage)
{
    if (hasNoiseSuppression())
    {
        errorMessage = "NVIDIA Noise Removal is already in the chain.";
        return false;
    }

    auto node = graph.addNode (std::make_unique<NvAfxDenoiserProcessor>());
    if (node == nullptr)
    {
        errorMessage = "The graph could not accept the node.";
        return false;
    }

    // Added even when the SDK is absent: the node preserves its slot and passes
    // audio through until the redistributable is installed (matches how a
    // missing plugin's slot is kept).
    chain.push_back ({ node->nodeID, "NVIDIA Noise Removal", nullptr });
    rebuildConnections();
    saveChain();

    if (onChainChanged)
        onChainChanged();

    return true;
}

bool AudioEngine::isNoiseSuppressionAvailable() const
{
    // Asked of the disk: this is for a menu label, and must not load the SDK.
    return NvAfxLoader::couldBeAvailable();
}

bool AudioEngine::hasNoiseSuppression() const
{
    for (auto& slot : chain)
        if (auto node = graph.getNodeForId (slot.nodeID))
            if (dynamic_cast<NvAfxDenoiserProcessor*> (node->getProcessor()) != nullptr)
                return true;

    return false;
}

bool AudioEngine::isSlotMissing (int index) const
{
    return juce::isPositiveAndBelow (index, (int) chain.size())
        && chain[(size_t) index].unloadedXml != nullptr;
}

bool AudioEngine::isSlotBypassed (int index) const
{
    return juce::isPositiveAndBelow (index, (int) chain.size())
        && chain[(size_t) index].bypassed;
}

void AudioEngine::setSlotBypassed (int index, bool shouldBypass)
{
    if (! juce::isPositiveAndBelow (index, (int) chain.size()))
        return;

    auto& slot = chain[(size_t) index];

    if (slot.bypassed == shouldBypass)
        return;

    slot.bypassed = shouldBypass;
    rebuildConnections();   // re-wires the chain, routing around the disabled slot
    saveChain();

    if (onChainChanged)
        onChainChanged();
}

void AudioEngine::removePlugin (int index)
{
    if (! juce::isPositiveAndBelow (index, (int) chain.size()))
        return;

    auto& slot = chain[(size_t) index];

    if (slot.unloadedXml == nullptr)
    {
        // Editor windows hold a pointer into the node's processor; close them first.
        if (onPluginRemoved)
            onPluginRemoved (slot.nodeID);

        graph.removeNode (slot.nodeID, juce::AudioProcessorGraph::UpdateKind::async);
    }

    chain.erase (chain.begin() + index);
    rebuildConnections();
    saveChain();

    if (onChainChanged)
        onChainChanged();
}

void AudioEngine::movePlugin (int index, int delta)
{
    auto target = index + delta;

    if (! juce::isPositiveAndBelow (index, (int) chain.size())
        || ! juce::isPositiveAndBelow (target, (int) chain.size()))
        return;

    std::swap (chain[(size_t) index], chain[(size_t) target]);
    rebuildConnections();
    saveChain();

    if (onChainChanged)
        onChainChanged();
}

int AudioEngine::getTotalPluginLatencySamples() const
{
    int total = 0;

    for (int i = 0; i < getNumPlugins(); ++i)
    {
        // A disabled slot is disconnected by rebuildConnections(), so it adds no
        // real latency even though the processor still reports its own.
        if (chain[(size_t) i].bypassed)
            continue;

        if (auto* instance = getPluginInstance (i))
            total += instance->getLatencySamples();
    }

    return total;
}

double AudioEngine::getCurrentSampleRate() const
{
    if (auto* device = const_cast<juce::AudioDeviceManager&> (outputDeviceManager).getCurrentAudioDevice())
        return device->getCurrentSampleRate();

    return 48000.0;
}

bool AudioEngine::inputLooksLikeVirtualCable() const
{
    auto name = inputDeviceManager.getAudioDeviceSetup().inputDeviceName;

    // Broad on purpose: capturing from any virtual-cable endpoint while we
    // render into one is a feedback loop. NVIDIA Broadcast's virtual mic is a
    // legitimate input and matches none of these.
    return name.containsIgnoreCase ("CABLE")               // VB-Cable, CABLE-A/B, 16ch
        || name.containsIgnoreCase ("VB-Audio")
        || name.containsIgnoreCase ("Voicemeeter")
        || name.containsIgnoreCase ("Virtual Audio Cable"); // VAC "Line 1 (Virtual Audio Cable)"
}

bool AudioEngine::inputEqualsOutput() const
{
    auto in  = inputDeviceManager.getAudioDeviceSetup().inputDeviceName;
    auto out = outputDeviceManager.getAudioDeviceSetup().outputDeviceName;

    // Same device on both sides means we capture our own render output.
    return in.isNotEmpty() && out.isNotEmpty() && in.equalsIgnoreCase (out);
}

void AudioEngine::setMonitoringEnabled (bool shouldMonitor)
{
    auto monitorName = monitorDeviceManager.getAudioDeviceSetup().outputDeviceName;

    props.setValue ("monitorEnabled", shouldMonitor);
    michost::log (juce::String ("Monitoring ") + (shouldMonitor ? "requested" : "turned off")
                  + " (monitor device: \"" + (monitorName.isEmpty() ? juce::String ("none") : monitorName) + "\")");

    if (shouldMonitor && monitorEqualsOutput())
        michost::log ("Monitoring NOT armed: monitor device equals the output device - that would "
                      "send the processed chain to the cable twice");

    reconcileMonitoring();
    updateHealth();
}

void AudioEngine::reconcileMonitoring()
{
    // Single owner of the armed state. Re-evaluated every timer tick as well as
    // on user action, so correcting the monitor device after a refusal arms it
    // without needing the toggle to be clicked again.
    //
    // Refuse to arm into the cable: Windows shared mode accepts two render
    // clients on one endpoint and SUMS them, so the far end would hear the
    // processed chain twice, ~21 ms apart.
    const bool wantArmed = isMonitoringEnabled() && ! monitorEqualsOutput();

    if (wantArmed == monitorArmed)
        return;

    if (wantArmed)
    {
        monitorDeviceManager.addAudioCallback (&bridge.getMonitorRenderCallback());
        bridge.setMonitorActive (true);
        michost::log ("Monitoring armed (monitor device: \""
                      + monitorDeviceManager.getAudioDeviceSetup().outputDeviceName + "\")");
    }
    else
    {
        bridge.setMonitorActive (false);
        monitorDeviceManager.removeAudioCallback (&bridge.getMonitorRenderCallback());
        michost::log ("Monitoring disarmed");
    }

    monitorArmed = wantArmed;
}

void AudioEngine::setMonitorGain (float linearGain)
{
    bridge.setMonitorGain (linearGain);
    props.setValue ("monitorGain", (double) linearGain);
}

bool AudioEngine::monitorEqualsOutput() const
{
    auto mon = monitorDeviceManager.getAudioDeviceSetup().outputDeviceName;
    auto out = outputDeviceManager.getAudioDeviceSetup().outputDeviceName;

    // Same endpoint on both = the shared-mode mixer sums our two render streams.
    return mon.isNotEmpty() && out.isNotEmpty() && mon.equalsIgnoreCase (out);
}

bool AudioEngine::monitorLooksLikeVirtualCable() const
{
    // Routing the monitor into a virtual cable loops the processed audio back
    // instead of letting the user hear it. Matches the same endpoints as
    // inputLooksLikeVirtualCable(), on the monitor output.
    auto name = monitorDeviceManager.getAudioDeviceSetup().outputDeviceName;

    return name.isNotEmpty()
        && (name.containsIgnoreCase ("CABLE")
            || name.containsIgnoreCase ("VB-Audio")
            || name.containsIgnoreCase ("Voicemeeter")
            || name.containsIgnoreCase ("Virtual Audio Cable"));
}

bool AudioEngine::monitorSharesHardwareWithInput() const
{
    // Windows endpoint names are "<channel> (<hardware>)", e.g.
    // "Chat Mic (3- TC-HELICON GoXLR Mini)" and "Sample (3- TC-HELICON GoXLR Mini)".
    // Two endpoints sharing the hardware part are channels of the SAME physical
    // device, whose internal mixer can route our monitor straight back into the
    // captured mic - an inaudible-to-us loop that reaches the far end as doubled
    // audio. Name-matching a cable can never catch this case.
    auto hardwarePartOf = [] (const juce::String& endpointName) -> juce::String
    {
        auto open  = endpointName.lastIndexOfChar ('(');
        auto close = endpointName.lastIndexOfChar (')');

        if (open < 0 || close <= open)
            return {};

        return endpointName.substring (open + 1, close).trim();
    };

    auto mon = hardwarePartOf (monitorDeviceManager.getAudioDeviceSetup().outputDeviceName);
    auto in  = hardwarePartOf (inputDeviceManager.getAudioDeviceSetup().inputDeviceName);

    return mon.isNotEmpty() && in.isNotEmpty() && mon.equalsIgnoreCase (in);
}

juce::String AudioEngine::getMonitorWarning() const
{
    if (! isMonitoringEnabled())
        return {};

    if (monitorEqualsOutput())
        return "Monitoring is NOT running: the monitor device is the same as the output device, "
               "which would send the processed chain to the cable twice. Pick your headphones.";

    if (monitorLooksLikeVirtualCable())
        return "Monitor output is a virtual-cable endpoint - you will not hear the chain and it "
               "loops back into the cable. Pick your headphones/speakers instead.";

    if (monitorSharesHardwareWithInput())
        return "Monitor output and your mic are the same hardware - if its mixer routes the monitor "
               "back into the mic, the far end hears doubled/echoed audio. Use a separate headphone "
               "output, or check that device's routing.";

    return {};
}

std::unique_ptr<juce::XmlElement> AudioEngine::createChainXml() const
{
    auto chainXml = std::make_unique<juce::XmlElement> ("CHAIN");

    for (int i = 0; i < getNumPlugins(); ++i)
    {
        // A missing plugin's saved description + state are written back verbatim
        // (in position), so its settings survive until the plugin reappears.
        if (auto& unloaded = chain[(size_t) i].unloadedXml)
        {
            // Re-emit verbatim, but stamp the (possibly just-toggled) bypass flag
            // so disabling a missing slot survives a restart.
            auto* copy = new juce::XmlElement (*unloaded);
            copy->setAttribute ("bypassed", chain[(size_t) i].bypassed);
            chainXml->addChildElement (copy);
            continue;
        }

        auto* instance = getPluginInstance (i);
        if (instance == nullptr)
            continue;

        auto* slot = chainXml->createNewChildElement ("SLOT");
        slot->setAttribute ("bypassed", chain[(size_t) i].bypassed);
        slot->addChildElement (instance->getPluginDescription().createXml().release());

        juce::MemoryBlock state;
        instance->getStateInformation (state);
        slot->setAttribute ("state", state.toBase64Encoding());
    }

    return chainXml;
}

void AudioEngine::saveChain()
{
    props.setValue ("chain", createChainXml().get());
}

std::optional<juce::PluginDescription> AudioEngine::findLocalMatch (const juce::PluginDescription& saved) const
{
    // The saved path is machine-local, so it cannot be the key. Neither can
    // PluginDescription::createIdentifierString()/isDuplicateOf() - despite the
    // former's doc comment promising machine-independence, both hash
    // fileOrIdentifier. The portable identity is format + uniqueId.
    juce::AudioPluginFormat* format = nullptr;

    for (auto* candidate : formatManager.getFormats())
        if (candidate->getName() == saved.pluginFormatName)
            format = candidate;

    if (format == nullptr)
        return {};

    auto matchesId = [&saved] (const juce::PluginDescription& local)
    {
        return (saved.uniqueId != 0 && local.uniqueId == saved.uniqueId)
            || (saved.deprecatedUid != 0 && local.deprecatedUid == saved.deprecatedUid);
    };

    std::optional<juce::PluginDescription> fallback;

    for (auto& local : knownPlugins.getTypesForFormat (*format))
    {
        // The saved path has already been tried and failed; skip it.
        if (local.fileOrIdentifier == saved.fileOrIdentifier || ! matchesId (local))
            continue;

        // A VST3 bundle can hold several classes and is resolved by name AND uid,
        // so prefer a candidate that also matches by name when there is a choice.
        if (local.name == saved.name)
            return local;

        if (! fallback.has_value())
            fallback = local;
    }

    return fallback;
}

juce::String AudioEngine::describeMissingPlugin (const juce::PluginDescription& saved,
                                                 const juce::String& formatManagerError) const
{
    // createPluginInstance answers "No compatible plug-in format exists for this
    // plug-in" for a path that simply is not there, because findFormatForDescription
    // gates on fileMightContainThisPluginType -> File::exists(). Say what actually
    // happened instead of repeating that.
    bool formatIsHosted = false;

    for (auto* format : formatManager.getFormats())
        if (format->getName() == saved.pluginFormatName)
            formatIsHosted = true;

    if (! formatIsHosted)
        return saved.pluginFormatName + " plugins are not supported by this build of MicHost";

    if (! formatManager.doesPluginStillExist (saved))
        return "not installed here (looked for " + saved.fileOrIdentifier + ")";

    return formatManagerError;
}

std::unique_ptr<juce::AudioPluginInstance> AudioEngine::resolveInstance (const juce::PluginDescription& saved,
                                                                        juce::PluginDescription& resolved,
                                                                        SlotOutcome& outcome)
{
    resolved = saved;

    // Our native NVIDIA node is saved with a sentinel identifier (it has no real
    // plugin format to instantiate from); construct it directly rather than
    // handing the description to the format manager (which would fail and demote
    // it to a "missing" slot).
    if (saved.fileOrIdentifier == NvAfxDenoiserProcessor::kIdentifier)
    {
        outcome.kind = SlotOutcome::Kind::internalNode;
        outcome.name = "NVIDIA Noise Removal";
        outcome.detail = NvAfxLoader::couldBeAvailable()    // a question for the disk: restoring must not load the SDK
                            ? "built into MicHost"
                            : "built into MicHost (NVIDIA SDK not available here - passes audio through)";

        return std::make_unique<NvAfxDenoiserProcessor>();
    }

    juce::String error;

    if (auto instance = formatManager.createPluginInstance (saved, preferredSampleRate(),
                                                            preferredBlockSize(), error))
    {
        outcome.kind = SlotOutcome::Kind::loaded;
        outcome.name = saved.name;
        outcome.detail = saved.fileOrIdentifier;
        return instance;
    }

    // The saved path did not resolve - look for the same plugin elsewhere on THIS
    // machine before giving up. This is what makes a chain survive both an import
    // from another machine and a plugin being moved on this one.
    if (auto local = findLocalMatch (saved))
    {
        juce::String relinkError;

        if (auto instance = formatManager.createPluginInstance (*local, preferredSampleRate(),
                                                                 preferredBlockSize(), relinkError))
        {
            resolved = *local;
            outcome.kind = SlotOutcome::Kind::relinked;
            outcome.name = local->name;
            outcome.detail = saved.fileOrIdentifier + " -> " + local->fileOrIdentifier;

            if (saved.version.isNotEmpty() && local->version != saved.version)
                outcome.detail += " (version " + saved.version + " -> " + local->version
                                + " - check its settings)";

            return instance;
        }

        error = relinkError;
    }

    outcome.kind = SlotOutcome::Kind::missing;
    outcome.name = saved.name;
    outcome.detail = describeMissingPlugin (saved, error);
    return nullptr;
}

bool AudioEngine::applySlotState (juce::AudioPluginInstance& instance,
                                  const juce::PluginDescription& resolved,
                                  const juce::String& base64, bool verifyIdentity, juce::String& why)
{
    juce::MemoryBlock state;

    if (! michost::profile::decodeStateBlob (base64, state, why))
        return false;

    if (state.getSize() == 0)
        return true;   // nothing was saved for this plugin

    // Only when the plugin came from somewhere other than the path the settings
    // were saved against. VST2 state is an FXB chunk whose loader checks the magic
    // but not the plugin id, so mismatched bytes would be handed to the plugin's
    // own parser; a same-path load cannot be mismatched and is left alone.
    if (verifyIdentity && resolved.pluginFormatName == "VST"
        && ! michost::profile::vst2ChunkMatchesUid (state, resolved.uniqueId, why))
        return false;

    instance.setStateInformation (state.getData(), (int) state.getSize());
    return true;
}

std::pair<AudioEngine::Slot, AudioEngine::SlotOutcome>
AudioEngine::makeSlotFromXml (const juce::XmlElement& slotXml,
                              juce::AudioProcessorGraph::UpdateKind updateKind)
{
    SlotOutcome outcome;

    // Defaults false for older configs written before the bypass feature.
    const bool bypassed = slotXml.getBoolAttribute ("bypassed", false);

    juce::PluginDescription saved;
    bool parsed = false;

    for (auto* child : slotXml.getChildIterator())
        if (saved.loadFromXml (*child))
        {
            parsed = true;
            break;
        }

    if (! parsed)
    {
        // Unparseable slot: keep it as data rather than dropping it.
        outcome.kind = SlotOutcome::Kind::unparseable;
        outcome.name = "Unknown plugin";
        outcome.detail = "the saved slot carries no readable plugin description";

        return { Slot { {}, outcome.name, std::make_unique<juce::XmlElement> (slotXml), bypassed },
                 std::move (outcome) };
    }

    juce::PluginDescription resolved;
    auto instance = resolveInstance (saved, resolved, outcome);

    if (instance == nullptr)
        return { Slot { {}, outcome.name, std::make_unique<juce::XmlElement> (slotXml), bypassed },
                 std::move (outcome) };

    juce::String why;
    const bool relinked = outcome.kind == SlotOutcome::Kind::relinked;

    if (! applySlotState (*instance, resolved, slotXml.getStringAttribute ("state"), relinked, why))
        outcome.detail += " - loaded with DEFAULT settings: " + why;

    auto name = outcome.name;

    if (auto node = graph.addNode (std::move (instance), std::nullopt, updateKind))
    {
        // A slot that arrives disabled is never wired in, so unlike a slot the
        // user disables while it is playing (idleDisabledSlots) it can be
        // suspended on the spot. It then never gets a single block - which for
        // the NVIDIA node is what keeps the SDK out of the process.
        if (bypassed)
            node->getProcessor()->suspendProcessing (true);

        return { Slot { node->nodeID, name, nullptr, bypassed }, std::move (outcome) };
    }

    outcome.kind = SlotOutcome::Kind::graphRejected;
    outcome.detail = "the graph could not accept the plugin";
    return { Slot {}, std::move (outcome) };
}

juce::String AudioEngine::describeOutcome (const SlotOutcome& outcome)
{
    auto label = [&outcome]() -> const char*
    {
        switch (outcome.kind)
        {
            case SlotOutcome::Kind::loaded:        return "ok      ";
            case SlotOutcome::Kind::internalNode:  return "ok      ";
            case SlotOutcome::Kind::relinked:      return "relinked";
            case SlotOutcome::Kind::missing:       return "MISSING ";
            case SlotOutcome::Kind::unparseable:   return "UNKNOWN ";
            case SlotOutcome::Kind::graphRejected: return "REJECTED";
        }

        return "?       ";
    }();

    return juce::String (label) + "  " + outcome.name + "  -  " + outcome.detail;
}

void AudioEngine::restoreChain()
{
    auto chainXml = props.getXmlValue ("chain");
    if (chainXml == nullptr)
        return;

    for (auto* slotXml : chainXml->getChildWithTagNameIterator ("SLOT"))
    {
        auto [slot, outcome] = makeSlotFromXml (*slotXml, juce::AudioProcessorGraph::UpdateKind::sync);

        // A plugin that loaded from its own saved path is the boring case; log
        // everything else, since it is what a soak-test reader wants to see.
        if (outcome.kind != SlotOutcome::Kind::loaded && outcome.kind != SlotOutcome::Kind::internalNode)
            michost::log ("Restore: " + describeOutcome (outcome));

        if (outcome.kind == SlotOutcome::Kind::graphRejected)
            continue;

        chain.push_back (std::move (slot));
    }
}

void AudioEngine::saveState()
{
    saveChain();

    if (auto xml = inputDeviceManager.createStateXml())
        props.setValue ("audioInputDeviceState", xml.get());

    if (auto xml = outputDeviceManager.createStateXml())
        props.setValue ("audioOutputDeviceState", xml.get());

    if (auto xml = monitorDeviceManager.createStateXml())
        props.setValue ("audioMonitorDeviceState", xml.get());

    if (auto xml = knownPlugins.createXml())
        props.setValue ("pluginList", xml.get());

    props.saveIfNeeded();
}

double AudioEngine::preferredSampleRate() const
{
    return getCurrentSampleRate();
}

int AudioEngine::preferredBlockSize() const
{
    if (auto* device = const_cast<juce::AudioDeviceManager&> (outputDeviceManager).getCurrentAudioDevice())
        return device->getCurrentBufferSizeSamples();

    return 512;
}

juce::File AudioEngine::getDeadMansPedalFile() const
{
    return props.getFile().getSiblingFile ("plugin-scan-crash.txt");
}

//==============================================================================
// Profile export / import.

michost::profile::Payload AudioEngine::currentProfilePayload() const
{
    michost::profile::Payload payload;

    payload.chain          = createChainXml();
    payload.monitorEnabled = isMonitoringEnabled();
    payload.monitorGain    = getMonitorGain();

    for (auto* format : formatManager.getFormats())
    {
        const auto name = format->getName();

        if (name != "VST3" && name != "VST")
            continue;

        auto& target = name == "VST3" ? payload.searchPathsVst3 : payload.searchPathsVst;
        auto paths = juce::PluginListComponent::getLastSearchPath (const_cast<juce::PropertiesFile&> (props),
                                                                   *format);

        for (int i = 0; i < paths.getNumPaths(); ++i)
            target.addIfNotAlreadyThere (paths[i].getFullPathName());
    }

    return payload;
}

michost::profile::BundlePlan AudioEngine::planBundleForCurrentChain() const
{
    auto chainXml = createChainXml();
    return michost::profile::planBundle (*chainXml);
}

juce::Result AudioEngine::exportProfile (const juce::File& destination, bool includePluginBinaries) const
{
    auto payload = currentProfilePayload();
    auto document = michost::profile::buildDocument (payload, MICHOST_VERSION);

    michost::profile::BundlePlan plan;

    if (includePluginBinaries)
    {
        plan = michost::profile::planBundle (*payload.chain);
        michost::profile::addBundleIndex (*document, plan);
    }

    auto text = michost::profile::toText (*document,
                                          michost::profile::makeManifestComment (*payload.chain,
                                                                                 MICHOST_VERSION));

    auto result = includePluginBinaries
                    ? michost::profile::writeBundleToFile (destination, text, plan)
                    : michost::profile::writeToFile (destination, text);

    michost::log (result.wasOk()
                    ? "Exported profile to " + destination.getFullPathName()
                      + (includePluginBinaries ? " (with " + juce::String (plan.items.size())
                                                 + " plugin binaries)" : "")
                    : "Profile export failed: " + result.getErrorMessage());
    return result;
}

juce::StringArray AudioEngine::exportedChainSummary() const
{
    auto chainXml = createChainXml();
    return michost::profile::describeRequiredPlugins (*chainXml);
}

juce::Result AudioEngine::previewProfile (const juce::File& source, ProfilePreview& preview) const
{
    // Document only: a preview must not unpack anything or write to disk.
    auto loaded = michost::profile::loadDocument (source);

    if (loaded.error.isNotEmpty())
        return juce::Result::fail (loaded.error);

    preview.writtenByAppVersion = loaded.writtenByAppVersion;
    preview.createdOn           = loaded.createdOn;

    int index = 0;

    for (auto* slotXml : loaded.payload.chain->getChildWithTagNameIterator ("SLOT"))
    {
        ++index;
        ++preview.slots;

        juce::PluginDescription saved;
        bool parsed = false;

        for (auto* child : slotXml->getChildIterator())
            if (saved.loadFromXml (*child))
            {
                parsed = true;
                break;
            }

        juce::String line;
        line << juce::String (index).paddedLeft (' ', 2) << ". ";

        if (! parsed)
        {
            ++preview.willMiss;
            line << "UNKNOWN   this slot carries no readable plugin description";
        }
        else if (saved.fileOrIdentifier == NvAfxDenoiserProcessor::kIdentifier)
        {
            ++preview.willLoad;
            line << "ok        NVIDIA Noise Removal";

            if (! NvAfxLoader::couldBeAvailable())
                line << "  (NVIDIA SDK not installed here - it will pass audio through)";
        }
        else if (formatManager.doesPluginStillExist (saved))
        {
            ++preview.willLoad;
            line << "ok        " << saved.name;
        }
        else if (auto local = findLocalMatch (saved))
        {
            ++preview.willRelink;
            line << "relink    " << saved.name << "  ->  " << local->fileOrIdentifier;
        }
        else if (loaded.bundledPluginKeys.contains (michost::profile::bundleKeyFor (saved.pluginFormatName,
                                                                                    saved.uniqueId,
                                                                                    saved.deprecatedUid)))
        {
            ++preview.willLoad;
            line << "install   " << saved.name << "  (comes with this profile)";
        }
        else
        {
            ++preview.willMiss;
            line << "MISSING   " << saved.name << " (" << saved.pluginFormatName;

            if (saved.manufacturerName.isNotEmpty())
                line << ", " << saved.manufacturerName;

            line << ") - " << describeMissingPlugin (saved, "could not be loaded");
        }

        if (slotXml->getBoolAttribute ("bypassed", false))
            line << "   [disabled]";

        preview.lines.add (line);
    }

    return juce::Result::ok();
}

void AudioEngine::teardownChain()
{
    for (auto& slot : chain)
    {
        if (slot.unloadedXml != nullptr)
            continue;

        // Editor windows hold a pointer into the node's processor; close them
        // first, exactly as removePlugin() does.
        if (onPluginRemoved)
            onPluginRemoved (slot.nodeID);

        graph.removeNode (slot.nodeID, juce::AudioProcessorGraph::UpdateKind::async);
    }

    chain.clear();
}

void AudioEngine::mergeSearchPaths (const juce::StringArray& vst3, const juce::StringArray& vst,
                                    ProfileSummary& summary)
{
    for (auto* format : formatManager.getFormats())
    {
        const auto name = format->getName();

        if (name != "VST3" && name != "VST")
            continue;

        const auto& incoming = name == "VST3" ? vst3 : vst;

        if (incoming.isEmpty())
            continue;

        auto paths = juce::PluginListComponent::getLastSearchPath (props, *format);
        int added = 0, skipped = 0;

        for (auto& directory : incoming)
        {
            // Folders from the exporting machine mostly do not exist here, and
            // adding them would only fill the scan dialog with dead entries.
            const juce::File folder (directory);

            if (! folder.isDirectory())
            {
                ++skipped;
                continue;
            }

            const auto before = paths.getNumPaths();
            paths.addIfNotAlreadyThere (folder);

            if (paths.getNumPaths() > before)
                ++added;
        }

        if (added > 0)
            juce::PluginListComponent::setLastSearchPath (props, *format, paths);

        if (added > 0 || skipped > 0)
            summary.lines.add ("        " + name + " scan folders: " + juce::String (added) + " added, "
                               + juce::String (skipped) + " skipped (not present on this machine)");
    }
}

void AudioEngine::applyProfilePrefs (bool monitorEnabled, float monitorGain)
{
    // A profile is untrusted input and setMonitorGain() does not clamp, so an
    // out-of-range value would go straight to the monitor output the next time
    // monitoring arms.
    setMonitorGain (juce::jlimit (0.0f, 1.0f, monitorGain));
    setMonitoringEnabled (monitorEnabled);   // still refuses to arm unsafely
}

void AudioEngine::noteResolvedPlugin (int chainIndex, const SlotOutcome& outcome)
{
    if (outcome.kind != SlotOutcome::Kind::loaded && outcome.kind != SlotOutcome::Kind::relinked)
        return;

    // So the "Add..." menu offers what the profile brought in, without a rescan.
    if (auto* instance = getPluginInstance (chainIndex))
        knownPlugins.addType (instance->getPluginDescription());
}

juce::File AudioEngine::importStagingDirectory() const
{
    return props.getFile().getSiblingFile ("import-staging");
}

void AudioEngine::installBundledBinaries (const michost::profile::LoadResult& loaded, ProfileSummary& summary)
{
    if (loaded.binaries.isEmpty())
        return;

    // The per-user VST3 folder is already on JUCE's default search path and needs
    // no administrator rights, unlike C:\Program Files\Common Files\VST3.
    const auto vst3Dir = juce::File::getSpecialLocation (juce::File::windowsLocalAppData)
                             .getChildFile ("Programs").getChildFile ("Common").getChildFile ("VST3");
    const auto vstDir  = props.getFile().getSiblingFile ("VstPlugins");

    int installed = 0;

    for (auto& staged : loaded.binaries)
    {
        // Already installed here? Then nothing needs copying - which also means
        // nothing needs redistributing.
        juce::PluginDescription probe;
        probe.pluginFormatName = staged.format;
        probe.name             = staged.name;
        probe.uniqueId         = staged.uniqueId;
        probe.deprecatedUid    = staged.deprecatedUid;

        if (auto local = findLocalMatch (probe))
            if (formatManager.doesPluginStillExist (*local))
            {
                summary.lines.add ("        " + staged.name + " - already installed here, not copied");
                continue;
            }

        const auto targetDir = staged.format == "VST3" ? vst3Dir : vstDir;
        const auto target    = targetDir.getChildFile (staged.staged.getFileName());

        if (! targetDir.createDirectory()
            || ! (staged.isDirectory ? staged.staged.copyDirectoryTo (target)
                                     : staged.staged.copyFileTo (target)))
        {
            summary.lines.add ("        " + staged.name + " - could NOT be installed into "
                               + targetDir.getFullPathName() + "; install it by hand");
            continue;
        }

        ++installed;

        // Teach the local plugin list about what we just installed, so the chain's
        // own slot resolves it by identity a moment from now. This probes the
        // plugin in-process, exactly as restoring a chain already does.
        michost::log ("Import: probing installed plugin " + target.getFullPathName());

        int found = 0;

        for (auto* format : formatManager.getFormats())
        {
            if (format->getName() != staged.format)
                continue;

            juce::OwnedArray<juce::PluginDescription> types;
            format->findAllTypesForFile (types, target.getFullPathName());

            for (auto* type : types)
            {
                knownPlugins.addType (*type);
                ++found;
            }
        }

        summary.lines.add ("        " + staged.name + " - installed to " + target.getFullPathName()
                           + (found > 0 ? juce::String()
                                        : juce::String (" (scan it with \"Manage Plugins...\" if it does not appear)")));
    }

    if (installed > 0)
        mergeSearchPaths ({ vst3Dir.getFullPathName() }, { vstDir.getFullPathName() }, summary);
}

juce::Result AudioEngine::importProfile (const juce::File& source, ProfileSummary& summary)
{
    const auto staging = importStagingDirectory();
    auto loaded = michost::profile::loadForImport (source, staging);

    if (loaded.error.isNotEmpty())
    {
        staging.deleteRecursively();
        michost::log ("Profile import refused (" + source.getFileName() + "): " + loaded.error);
        return juce::Result::fail (loaded.error);
    }

    const auto startMs = juce::Time::getMillisecondCounterHiRes();

    michost::log ("Importing profile \"" + source.getFileName() + "\" (written by MicHost "
                  + (loaded.writtenByAppVersion.isEmpty() ? juce::String ("?") : loaded.writtenByAppVersion)
                  + " on " + loaded.createdOn + ")");

    // Always undoable: the current chain goes to a timestamped profile, flushed to
    // disk BEFORE anything is torn down. A failure here is worth reporting but not
    // worth refusing the import over.
    summary.backup = writeChainBackup();

    summary.lines.add (summary.backup != juce::File()
                           ? "        your previous chain was saved to " + summary.backup.getFileName()
                           : "        WARNING: the pre-import backup could not be written");

    mergeSearchPaths (loaded.payload.searchPathsVst3, loaded.payload.searchPathsVst, summary);

    // Before the chain is rebuilt, so a bundled plugin is on disk and in the
    // plugin list by the time its slot looks for it.
    installBundledBinaries (loaded, summary);

    teardownChain();

    for (auto* slotXml : loaded.payload.chain->getChildWithTagNameIterator ("SLOT"))
    {
        // Async throughout: the whole import is one message-thread call, so the
        // audio thread sees a single topology swap rather than one per slot.
        auto [slot, outcome] = makeSlotFromXml (*slotXml, juce::AudioProcessorGraph::UpdateKind::async);

        ++summary.slots;

        switch (outcome.kind)
        {
            case SlotOutcome::Kind::loaded:
            case SlotOutcome::Kind::internalNode:  ++summary.loaded;   break;
            case SlotOutcome::Kind::relinked:      ++summary.relinked; break;
            case SlotOutcome::Kind::missing:
            case SlotOutcome::Kind::unparseable:
            case SlotOutcome::Kind::graphRejected: ++summary.missing;  break;
        }

        summary.lines.add (describeOutcome (outcome));
        michost::log ("Import: " + describeOutcome (outcome));

        if (outcome.kind == SlotOutcome::Kind::graphRejected)
            continue;

        chain.push_back (std::move (slot));
        noteResolvedPlugin ((int) chain.size() - 1, outcome);
    }

    applyProfilePrefs (loaded.payload.monitorEnabled, loaded.payload.monitorGain);

    rebuildConnections();
    saveChain();
    props.saveIfNeeded();

    if (onChainChanged)
        onChainChanged();

    staging.deleteRecursively();

    michost::log ("Import finished: " + juce::String (summary.slots) + " slots, "
                  + juce::String (summary.loaded) + " loaded, " + juce::String (summary.relinked)
                  + " relinked, " + juce::String (summary.missing) + " missing, in "
                  + juce::String (juce::Time::getMillisecondCounterHiRes() - startMs, 0) + " ms");

    return juce::Result::ok();
}

int AudioEngine::getNumMissingSlots() const
{
    int total = 0;

    for (auto& slot : chain)
        if (slot.unloadedXml != nullptr)
            ++total;

    return total;
}

bool AudioEngine::rebuildSlotInPlace (int index, SlotOutcome& outcome)
{
    if (! juce::isPositiveAndBelow (index, (int) chain.size()))
        return false;

    auto& slot = chain[(size_t) index];

    if (slot.unloadedXml == nullptr)
    {
        outcome.name = slot.name;
        outcome.detail = "already loaded";
        return false;
    }

    auto [rebuilt, result] = makeSlotFromXml (*slot.unloadedXml,
                                              juce::AudioProcessorGraph::UpdateKind::async);
    outcome = std::move (result);

    if (outcome.kind != SlotOutcome::Kind::loaded
        && outcome.kind != SlotOutcome::Kind::internalNode
        && outcome.kind != SlotOutcome::Kind::relinked)
        return false;

    chain[(size_t) index] = std::move (rebuilt);
    noteResolvedPlugin (index, outcome);
    michost::log ("Relink: " + describeOutcome (outcome));
    return true;
}

bool AudioEngine::relinkSlot (int index, juce::String& detail)
{
    SlotOutcome outcome;
    const bool relinked = rebuildSlotInPlace (index, outcome);

    detail = outcome.detail;

    if (! relinked)
        return false;

    rebuildConnections();
    saveChain();

    if (onChainChanged)
        onChainChanged();

    return true;
}

int AudioEngine::relinkMissingSlots (ProfileSummary& summary)
{
    int recovered = 0;

    for (int i = 0; i < (int) chain.size(); ++i)
    {
        if (chain[(size_t) i].unloadedXml == nullptr)
            continue;

        SlotOutcome outcome;

        if (rebuildSlotInPlace (i, outcome))
            ++recovered;

        ++summary.slots;
        summary.lines.add (describeOutcome (outcome));
    }

    if (recovered > 0)
    {
        rebuildConnections();
        saveChain();

        if (onChainChanged)
            onChainChanged();
    }

    summary.loaded = recovered;
    summary.missing = summary.slots - recovered;
    return recovered;
}

juce::File AudioEngine::writeChainBackup()
{
    auto payload = currentProfilePayload();
    auto document = michost::profile::buildDocument (payload, MICHOST_VERSION);

    auto destination = props.getFile().getSiblingFile (
        "backup-" + juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S")
        + michost::profile::kFileSuffix);

    auto text = michost::profile::toText (*document,
                                          michost::profile::makeManifestComment (*payload.chain,
                                                                                 MICHOST_VERSION));

    if (! michost::profile::writeToFile (destination, text).wasOk())
        return {};

    pruneChainBackups (10);
    return destination;
}

void AudioEngine::pruneChainBackups (int keepNewest)
{
    auto backups = props.getFile().getParentDirectory()
                       .findChildFiles (juce::File::findFiles, false,
                                        juce::String ("backup-*") + michost::profile::kFileSuffix);

    if (backups.size() <= keepNewest)
        return;

    // Names are timestamped, so lexical order is chronological order.
    backups.sort();

    for (int i = 0; i < backups.size() - keepNewest; ++i)
        backups[i].deleteFile();
}
