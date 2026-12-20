// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include <atomic>

#include "RateMatchedStage.h"

// Joins independently-clocked WASAPI endpoints. The mic (capture) and the cable
// (render) are rate-matched by inputStage; the render callback also drives the
// AudioProcessorGraph. When monitoring is active, the processed graph output is
// tapped (post-graph, at the cable clock) and fed through a SECOND independent
// stage (monitorStage) to a third, separately-clocked monitor device, so the
// user can hear the exact chain output live.
//
// Real-time rules: the audio-thread paths (capture/render/monitorRender)
// allocate nothing and take no locks; all cross-thread state is atomic. All
// allocation and prepare/start/stop happen on the message thread.
class RateMatchedBridge
{
public:
    explicit RateMatchedBridge (juce::AudioProcessor& processorToDrive);

    juce::AudioIODeviceCallback& getCaptureCallback()       noexcept { return captureCallback; }
    juce::AudioIODeviceCallback& getRenderCallback()        noexcept { return renderCallback; }
    juce::AudioIODeviceCallback& getMonitorRenderCallback() noexcept { return monitorCallback; }

    // Mic -> cable telemetry for the status bar / soak log (any thread).
    int    getRingFill()      const noexcept { return inputStage.getRingFill(); }
    int    getRingTarget()    const noexcept { return inputStage.getRingTarget(); }
    double getCorrectionPpm() const noexcept { return inputStage.getCorrectionPpm(); }
    double getDriftPpm()      const noexcept { return inputStage.getDriftPpm(); }
    int    getUnderruns()     const noexcept { return inputStage.getUnderruns(); }
    int    getOverruns()      const noexcept { return inputStage.getOverruns(); }
    bool   isRunning()        const noexcept { return inputStage.isRunning(); }

    // Longest render callback (resample + whole plugin chain + copy) since the
    // last call, in ms, then starts a new window. That callback has one cable
    // period (10 ms in shared mode) to finish; every time it runs over, JUCE
    // counts an output xrun and the cable is fed late. Soak-log telemetry.
    double takeWorstRenderMs() noexcept
    {
        return juce::Time::highResolutionTicksToSeconds (worstRenderTicks.exchange (0, std::memory_order_relaxed)) * 1000.0;
    }

    // Debug escape hatch (props key "bridgeFreezeRatio"): pins the mic->cable
    // ratio to the nominal rate quotient.
    void setFreezeRatio (bool shouldFreeze) noexcept { inputStage.setFreezeRatio (shouldFreeze); }

    // Latency added by the bridge at the fill target, in output samples.
    int getBridgeLatencySamples() const noexcept { return inputStage.getLatencySamples(); }

    // While held, the chain runs as usual and nothing leaves it: the cable and
    // the monitor get silence. The engine holds the output while it wakes the
    // chain for a listener, until the denoiser has its effect - otherwise the
    // first moments of every call would be the room, undenoised. Letting go
    // fades the first block in, so the audio does not start on a step.
    void setOutputHeld (bool shouldHold) noexcept { outputHeld.store (shouldHold, std::memory_order_relaxed); }

    // Debug escape hatch (props key "bridgeHoldOutput"): never lets go, so an
    // instance under test can run its whole chain without ever being heard.
    void setOutputPinnedSilent (bool shouldPin) noexcept { outputPinned.store (shouldPin, std::memory_order_relaxed); }

    // Debug escape hatch (props key "bridgeTestNoise"): the capture side throws
    // away what the device delivers and feeds the chain quiet white noise
    // (-40 dBFS peak) at the device's pace instead. A test instance needs it
    // because the denoiser answers a silent frame without going to the GPU,
    // and its input must never be the real microphone.
    void setTestNoise (bool shouldReplaceInput) noexcept { testNoise.store (shouldReplaceInput, std::memory_order_relaxed); }

    // Monitoring (message thread). active gates the post-graph tap; gain scales
    // the monitor output ONLY - the cable feed is never touched.
    void setMonitorActive (bool shouldBeActive) noexcept { monitorActive.store (shouldBeActive, std::memory_order_relaxed); }
    void setMonitorGain (float linearGain)      noexcept { monitorGain.store (linearGain, std::memory_order_relaxed); }

    // Monitor telemetry (any thread).
    bool   isMonitorRunning()        const noexcept { return monitorStage.isRunning(); }
    double getMonitorCorrectionPpm() const noexcept { return monitorStage.getCorrectionPpm(); }

private:
    //==========================================================================
    struct CaptureCallback final : juce::AudioIODeviceCallback
    {
        explicit CaptureCallback (RateMatchedBridge& b) : bridge (b) {}

        void audioDeviceAboutToStart (juce::AudioIODevice* device) override { bridge.captureAboutToStart (device); }
        void audioDeviceStopped() override                                  { bridge.captureStopped(); }

        void audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels,
                                               float* const*, int, int numSamples,
                                               const juce::AudioIODeviceCallbackContext&) override
        {
            bridge.capture (inputChannelData, numInputChannels, numSamples);
        }

        RateMatchedBridge& bridge;
    };

    struct RenderCallback final : juce::AudioIODeviceCallback
    {
        explicit RenderCallback (RateMatchedBridge& b) : bridge (b) {}

        void audioDeviceAboutToStart (juce::AudioIODevice* device) override { bridge.renderAboutToStart (device); }
        void audioDeviceStopped() override                                  { bridge.renderStopped(); }

        void audioDeviceIOCallbackWithContext (const float* const*, int,
                                               float* const* outputChannelData, int numOutputChannels,
                                               int numSamples,
                                               const juce::AudioIODeviceCallbackContext&) override
        {
            bridge.render (outputChannelData, numOutputChannels, numSamples);
        }

        RateMatchedBridge& bridge;
    };

    struct MonitorCallback final : juce::AudioIODeviceCallback
    {
        explicit MonitorCallback (RateMatchedBridge& b) : bridge (b) {}

        void audioDeviceAboutToStart (juce::AudioIODevice* device) override { bridge.monitorAboutToStart (device); }
        void audioDeviceStopped() override                                  { bridge.monitorStopped(); }

        void audioDeviceIOCallbackWithContext (const float* const*, int,
                                               float* const* outputChannelData, int numOutputChannels,
                                               int numSamples,
                                               const juce::AudioIODeviceCallbackContext&) override
        {
            bridge.monitorRender (outputChannelData, numOutputChannels, numSamples);
        }

        RateMatchedBridge& bridge;
    };

    //==========================================================================
    void captureAboutToStart (juce::AudioIODevice*);
    void captureStopped();
    void capture (const float* const* inputChannelData, int numInputChannels, int numSamples);

    void renderAboutToStart (juce::AudioIODevice*);
    void renderStopped();
    void render (float* const* outputChannelData, int numOutputChannels, int numSamples);

    void monitorAboutToStart (juce::AudioIODevice*);
    void monitorStopped();
    void monitorRender (float* const* outputChannelData, int numOutputChannels, int numSamples);

    static void outputSilence (float* const* outputChannelData, int numOutputChannels, int numSamples);

    //==========================================================================
    juce::AudioProcessor& processor;

    CaptureCallback captureCallback { *this };
    RenderCallback  renderCallback  { *this };
    MonitorCallback monitorCallback { *this };

    RateMatchedStage inputStage;    // mic -> cable
    RateMatchedStage monitorStage;  // cable (post-graph) -> monitor

    juce::AudioBuffer<float> processBuffer; // graph I/O (render thread)
    juce::AudioBuffer<float> monitorBuffer; // monitor pull target (monitor thread)
    juce::MidiBuffer midi;

    int renderBlockSize = 0;
    std::atomic<bool> graphPrepared { false };
    std::atomic<bool> monitorActive { false };
    std::atomic<bool> outputHeld { false }, outputPinned { false };
    bool outputWasHeld = false;             // render thread only
    std::atomic<bool> testNoise { false };
    juce::AudioBuffer<float> noiseBuffer;   // capture thread only; sized in captureAboutToStart
    juce::uint32 noiseState = 0x4D696348;   // capture thread only
    std::atomic<float> monitorGain { 1.0f };
    std::atomic<juce::int64> worstRenderTicks { 0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RateMatchedBridge)
};
