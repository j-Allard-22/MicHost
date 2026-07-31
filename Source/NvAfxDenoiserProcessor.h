// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include <atomic>

#include "NvAfxAbi.h"

// A graph node that runs the NVIDIA Audio Effects denoiser/dereverb on the mic.
//
// It is a juce::AudioPluginInstance (not a plain AudioProcessor) so it rides
// MicHost's existing plugin machinery unchanged: getPluginInstance() finds it,
// the chain row shows its name + latency, PluginWindow gives it an editor, and
// saveChain() serialises its getPluginDescription() + state. The only bespoke
// engine code is one branch in AudioEngine::restoreChain() that recognises
// kIdentifier and constructs this directly instead of via the format manager.
//
// Audio model (see NvAfxAbi.h): the 48 kHz models process fixed 480-sample
// (10 ms) MONO frames. The host block size varies, so processBlock buffers
// through an input/output FIFO pair and reports a constant 480-sample latency.
// The mic is mono (fanned to both channels by RateMatchedBridge), so we denoise
// channel 0 with one effect handle and copy the result to every channel.
//
// Real-time contract (RateMatchedBridge): processBlock allocates nothing and
// takes no locks; all NvAFX setup happens in prepareToPlay / on a worker thread.
class NvAfxDenoiserProcessor : public juce::AudioPluginInstance,
                               private juce::AudioProcessorParameter::Listener,
                               private juce::Thread
{
public:
    // Sentinel written into the saved <SLOT> PluginDescription; restoreChain()
    // keys off it. Also a fixed uniqueId so restores match.
    static const juce::String kIdentifier;
    static constexpr int kUniqueId = 0x4E564158; // 'NVAX'

    NvAfxDenoiserProcessor();
    ~NvAfxDenoiserProcessor() override;

    // What the loader/handle is currently doing - surfaced to the editor.
    enum class Status { unavailable, wrongSampleRate, loading, ready, failed, bypassed };
    Status getStatus() const noexcept { return status.load (std::memory_order_relaxed); }
    juce::String getStatusText() const;

    // For the custom editor (NvAfxEditor). Valid for the processor's lifetime.
    juce::AudioParameterBool&   getEnabledParam()   noexcept { return *enabledParam; }
    juce::AudioParameterChoice& getEffectParam()    noexcept { return *effectParam; }
    juce::AudioParameterFloat&  getIntensityParam() noexcept { return *intensityParam; }

    //==============================================================================
    // AudioPluginInstance
    void fillInPluginDescription (juce::PluginDescription&) const override;

    // AudioProcessor
    const juce::String getName() const override { return "NVIDIA Noise Removal"; }

    void prepareToPlay (double sampleRate, int maximumExpectedSamplesPerBlock) override;
    void releaseResources() override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }

    juce::AudioProcessorEditor* createEditor() override; // custom editor (Stage 5); nullptr => generic
    bool hasEditor() const override;

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;

private:
    //==============================================================================
    // Parameter listener (intensity/effect changes trigger an off-thread reinit).
    void parameterValueChanged (int parameterIndex, float newValue) override;
    void parameterGestureChanged (int, bool) override {}

    // Worker thread: does the slow NvAFX_CreateEffect / NvAFX_Load (first load
    // builds a TensorRT engine, ~15-30 s) and any later reinit, off the audio
    // and message threads.
    void run() override;

    void requestReinit();
    void buildEffect();      // worker-thread only
    void destroyEffect();    // worker-thread / dtor only

    const char* selectorForEffectIndex (int index) const;

    //==============================================================================
    // Fixed-block FIFO plumbing (mono). Sized in prepareToPlay.
    void primeLatency();
    static void pushMono (juce::AbstractFifo&, juce::AudioBuffer<float>&, const float* src, int n);
    static void popMono  (juce::AbstractFifo&, const juce::AudioBuffer<float>&, float* dst, int n);

    juce::AbstractFifo inputFifo { 1 }, outputFifo { 1 };
    juce::AudioBuffer<float> inputRing, outputRing;
    juce::AudioBuffer<float> frameIn { 1, nvafxExpectedFrameSamples };
    juce::AudioBuffer<float> frameOut { 1, nvafxExpectedFrameSamples };

    double preparedSampleRate = 0.0;

    // Parameters (owned by the base AudioProcessor after addParameter).
    juce::AudioParameterBool*   enabledParam   = nullptr;
    juce::AudioParameterChoice* effectParam    = nullptr;
    juce::AudioParameterFloat*  intensityParam = nullptr;

    //==============================================================================
    // Cross-thread state.
    std::atomic<Status> status { Status::unavailable };

    // Effect handle + the config it was built with. Written by the worker,
    // read by the audio thread; publication is via handleReady.
    NvAFX_Handle handle = nullptr;         // worker owns lifetime
    std::atomic<bool> handleReady { false };  // true => audio thread may call Run
    std::atomic<bool> processingGuard { false }; // audio thread inside the Run region
    std::atomic<bool> reinitRequested { false };
    std::atomic<int>  desiredEffectIndex { 0 };
    std::atomic<float> desiredIntensity { 1.0f };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NvAfxDenoiserProcessor)
};
