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
// (10 ms) MONO frames. The mic is mono (fanned to both channels by
// RateMatchedBridge), so we denoise channel 0 with one effect handle and copy
// the result to every channel.
//
// NvAFX_Run is a blocking call into a GPU that is shared with whatever else is
// drawing, and it does not have a worst case: measured in the running chain it
// took 8-11 ms at least once a minute on an idle desktop, against the 10 ms the
// render callback has for the whole chain. So the audio thread never calls it.
// processBlock cuts the input into frames and hands each to the worker thread;
// one frame period later it collects the result, and if the GPU has not
// answered by then that frame goes out undenoised instead - 10 ms of the room
// leaking through, where the old in-callback Run made the whole chain late.
// The collection is timed so that at the usual 480-sample block this costs no
// latency over running in the callback: 480 samples, as before.
//
// Real-time contract (RateMatchedBridge): processBlock allocates nothing and
// takes no locks; all NvAFX calls happen on the worker thread.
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

    // False while an effect that is switched on has yet to be built - from
    // prepareToPlay until the worker has it (or has failed to get it). Audio
    // passes through undenoised for that long, which is what the engine holds
    // the cable silent for when it wakes the chain for a listener.
    bool hasSettled() const noexcept;

    // Longest single NvAFX_Run (one 10 ms frame on the GPU) since the last call,
    // in ms, across every instance; 0 if none ran.
    static double takeWorstRunMs() noexcept;

    // Frames since the last call that should have been denoised but went out
    // dry because the GPU had not returned them in time, across every instance.
    // Read it against takeWorstRunMs(): a few after a long Run is a GPU stall
    // being absorbed; a steady count means the GPU cannot keep up at all.
    static int takeLateFrames() noexcept;

    // Self-test hook: the worker sleeps this long before its next frame, once,
    // which is what a stalled GPU looks like from the audio thread.
    static void stallNextFrameForTesting (int milliseconds) noexcept;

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

    // Drops the audio still in flight through the node (up to its latency), so
    // that a node which has not been processed for a while - a disabled slot is
    // suspended - starts again with silence, not with 10 ms of whatever was
    // passing when it stopped. Safe from any thread: it only raises a flag that
    // the next processBlock acts on.
    void reset() override;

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

    // Worker thread: every NvAFX call is made here, starting with the one that
    // loads the SDK into the process. It does the slow NvAFX_CreateEffect /
    // NvAFX_Load (first load builds a TensorRT engine, ~15-30 s) and any later
    // reinit at normal priority, and between those it runs the frames the audio
    // thread hands it, at time-critical priority. One thread for both means Run
    // and DestroyEffect can never overlap. It builds nothing until the audio
    // thread has had a block that wants denoising.
    void run() override;

    void stopWorker();
    void requestReinit();
    void buildEffect();      // worker-thread only
    void destroyEffect();    // worker-thread / dtor only
    void serviceFrames();    // worker-thread only

    const char* selectorForEffectIndex (int index) const;

    //==============================================================================
    // A single-producer single-consumer queue of whole frames, each tagged with
    // its sequence number. A slot belongs to the producer until finishedWrite
    // and to the consumer until finishedRead, so NvAFX_Run can read and write
    // the slots in place.
    struct FrameQueue
    {
        void resize (int numFrames);
        int writeSlot() const noexcept;   // -1 when full
        int readSlot() const noexcept;    // -1 when empty

        juce::AbstractFifo fifo { 1 };
        juce::AudioBuffer<float> frames;  // one channel per slot
        juce::HeapBlock<juce::int64> sequences;
    };

    static int latencyForBlockSize (int blockSize) noexcept;
    int awaitResult (juce::int64 sequence, juce::int64 deadlineTicks) noexcept;
    void dropAudioInFlight() noexcept;        // audio thread only

    static void pushMono (juce::AbstractFifo&, juce::AudioBuffer<float>&, const float* src, int n);
    static void popMono  (juce::AbstractFifo&, const juce::AudioBuffer<float>&, float* dst, int n);

    // What became of a frame when it was cut, read back when it is collected.
    enum class FrameFate : char { dry, submitted, refused };

    // Audio-thread state. Frame f is cut from input samples [480 f, 480 f + 480)
    // and kept here undenoised until it has been collected: that copy is what
    // goes out when denoising is off, unavailable or late.
    bool pipelineActive = false;
    juce::AudioBuffer<float> dryFrames;       // one channel per frame, a ring
    juce::HeapBlock<FrameFate> frameFates;    // parallel to dryFrames
    int partialFrame = 0;                     // samples of the frame being cut
    juce::int64 framesCut = 0, framesCollected = 0;
    bool previousFrameOnTime = true;
    juce::int64 waitBudgetTicks = 0;

    juce::AbstractFifo outputFifo { 1 };      // collected samples awaiting output
    juce::AudioBuffer<float> outputRing;

    // Audio thread -> worker -> audio thread.
    FrameQueue toWorker, fromWorker;
    std::atomic<juce::int64> collectedSequence { 0 };  // frames below this are past saving
    void* wakeEvent = nullptr;                // Win32 auto-reset event: SetEvent takes no lock
    std::atomic<bool> flushPending { false }; // reset() -> the next processBlock

    double preparedSampleRate = 0.0;

    // Parameters (owned by the base AudioProcessor after addParameter).
    juce::AudioParameterBool*   enabledParam   = nullptr;
    juce::AudioParameterChoice* effectParam    = nullptr;
    juce::AudioParameterFloat*  intensityParam = nullptr;

    //==============================================================================
    // Cross-thread state.
    std::atomic<Status> status { Status::unavailable };

    // Effect handle: created, run and destroyed on the worker only. The audio
    // thread never sees it - handleReady just tells it whether a frame is worth
    // handing over.
    NvAFX_Handle handle = nullptr;
    std::atomic<bool> handleReady { false };
    std::atomic<bool> reinitRequested { false };
    std::atomic<bool> effectWanted { false };   // a block has wanted denoising since prepareToPlay
    std::atomic<int>  desiredEffectIndex { 0 };
    std::atomic<float> desiredIntensity { 1.0f };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NvAfxDenoiserProcessor)
};
