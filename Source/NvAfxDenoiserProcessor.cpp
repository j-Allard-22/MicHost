// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "NvAfxDenoiserProcessor.h"
#include "NvAfxEditor.h"
#include "NvAfxLoader.h"
#include "AudioEngine.h" // michost::log

#include <numeric>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#endif

const juce::String NvAfxDenoiserProcessor::kIdentifier { "MicHost:NvAfx" };

namespace
{
    const NvAfxLoader& loader() { return NvAfxLoader::get(); }

    constexpr int frameLength = nvafxExpectedFrameSamples;

    // How long the audio thread will hold a block back for a frame that is due
    // and not yet returned, before sending it out dry. It turns a Run that
    // overshoots its 10 ms by a little - the common miss - into no miss at all,
    // and it is bounded well inside the callback's own period, which the old
    // in-callback Run was not.
    constexpr double maxWaitSeconds         = 0.004;
    constexpr double maxWaitFractionOfBlock = 0.4;

    // Process-wide so the engine can read them without knowing which slot holds
    // the node. Plain atomic operations only: the audio thread writes lateFrames.
    std::atomic<juce::int64> worstRunTicks { 0 };
    std::atomic<int> lateFrames { 0 };
    std::atomic<int> stallRequestMs { 0 };
}

double NvAfxDenoiserProcessor::takeWorstRunMs() noexcept
{
    return juce::Time::highResolutionTicksToSeconds (worstRunTicks.exchange (0, std::memory_order_relaxed)) * 1000.0;
}

int NvAfxDenoiserProcessor::takeLateFrames() noexcept
{
    return lateFrames.exchange (0, std::memory_order_relaxed);
}

void NvAfxDenoiserProcessor::stallNextFrameForTesting (int milliseconds) noexcept
{
    stallRequestMs.store (milliseconds, std::memory_order_relaxed);
}

//==============================================================================
void NvAfxDenoiserProcessor::FrameQueue::resize (int numFrames)
{
    // AbstractFifo keeps one slot empty to tell full from empty.
    fifo.setTotalSize (numFrames + 1);
    frames.setSize (numFrames + 1, frameLength);
    frames.clear();
    sequences.calloc ((size_t) numFrames + 1);
}

int NvAfxDenoiserProcessor::FrameQueue::writeSlot() const noexcept
{
    int start1, size1, start2, size2;
    fifo.prepareToWrite (1, start1, size1, start2, size2);
    return size1 > 0 ? start1 : -1;
}

int NvAfxDenoiserProcessor::FrameQueue::readSlot() const noexcept
{
    int start1, size1, start2, size2;
    fifo.prepareToRead (1, start1, size1, start2, size2);
    return size1 > 0 ? start1 : -1;
}

//==============================================================================
NvAfxDenoiserProcessor::NvAfxDenoiserProcessor()
    : juce::AudioPluginInstance (BusesProperties()
                                     .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                                     .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      juce::Thread ("NvAFX loader")
{
    // AudioPluginInstance requires HostedParameters; AudioParameter{Bool,Choice,
    // Float} qualify (they derive from HostedAudioProcessorParameter), so we
    // register them via addHostedParameter and keep raw pointers for access.
    {
        auto p = std::make_unique<juce::AudioParameterBool> (juce::ParameterID { "enabled", 1 }, "Enabled", true);
        enabledParam = p.get();
        addHostedParameter (std::move (p));
    }
    {
        auto p = std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { "effect", 1 }, "Effect",
                     juce::StringArray { "Denoiser", "Dereverb", "Dereverb + Denoiser" }, 0);
        effectParam = p.get();
        addHostedParameter (std::move (p));
    }
    {
        auto p = std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { "intensity", 1 }, "Intensity",
                     juce::NormalisableRange<float> (0.0f, 1.0f), 1.0f);
        intensityParam = p.get();
        addHostedParameter (std::move (p));
    }

    desiredEffectIndex.store (effectParam->getIndex());
    desiredIntensity.store (intensityParam->get());

    // React to effect/intensity edits (both force an off-thread model reinit,
    // matching OBS's reload-on-change behaviour); "enabled" is read live in
    // processBlock, so it needs no reinit.
    effectParam->addListener (this);
    intensityParam->addListener (this);

    wakeEvent = CreateEventW (nullptr, FALSE, FALSE, nullptr);   // auto-reset, not signalled

    // Asked of the disk, not of the SDK: constructing a node must not load it.
    status.store (NvAfxLoader::couldBeAvailable() ? Status::bypassed : Status::unavailable);
}

NvAfxDenoiserProcessor::~NvAfxDenoiserProcessor()
{
    effectParam->removeListener (this);
    intensityParam->removeListener (this);
    stopWorker();        // triggers destroyEffect() at the end of run()
    destroyEffect();     // no-op if the worker already retired it

    if (wakeEvent != nullptr)
        CloseHandle ((HANDLE) wakeEvent);
}

//==============================================================================
void NvAfxDenoiserProcessor::fillInPluginDescription (juce::PluginDescription& d) const
{
    d.name              = "NVIDIA Noise Removal";
    d.descriptiveName   = "NVIDIA Audio Effects denoiser / dereverb";
    d.pluginFormatName  = "Internal";
    d.category          = "Effect";
    d.manufacturerName  = "NVIDIA (hosted by MicHost)";
    d.version           = "1";
    d.fileOrIdentifier  = kIdentifier;   // restoreChain() keys off this
    d.uniqueId          = kUniqueId;
    d.deprecatedUid     = kUniqueId;
    d.isInstrument      = false;
    d.numInputChannels  = 2;
    d.numOutputChannels = 2;
}

//==============================================================================
const char* NvAfxDenoiserProcessor::selectorForEffectIndex (int index) const
{
    switch (index)
    {
        case 1:  return NVAFX_EFFECT_DEREVERB;
        case 2:  return NVAFX_EFFECT_DEREVERB_DENOISER;
        default: return NVAFX_EFFECT_DENOISER;
    }
}

juce::String NvAfxDenoiserProcessor::getStatusText() const
{
    switch (getStatus())
    {
        case Status::unavailable:     return "SDK unavailable - " + NvAfxLoader::describeUnavailable();
        case Status::wrongSampleRate: return "Needs 48 kHz (graph is at "
                                                 + juce::String (preparedSampleRate / 1000.0, 1) + " kHz)";
        case Status::loading:         return "Building engine… (first load can take 15-30 s)";
        case Status::ready:           return "Active";
        case Status::failed:          return "Failed - see MicHost.log";
        case Status::bypassed:        return "Idle - loads when audio next runs through it";
    }
    return {};
}

//==============================================================================
void NvAfxDenoiserProcessor::prepareToPlay (double sampleRate, int maximumExpectedSamplesPerBlock)
{
    stopWorker();               // defensive: never re-prepare over a live worker
    destroyEffect();
    handleReady.store (false, std::memory_order_release);

    preparedSampleRate = sampleRate;
    pipelineActive = false;

    // The 48 kHz models are the only ones we ship model paths for; at any other
    // rate we pass through with zero added latency (the app already warns on
    // non-48 kHz end-to-end).
    if (! juce::approximatelyEqual (sampleRate, 48000.0))
    {
        status.store (Status::wrongSampleRate);
        setLatencySamples (0);
        return;
    }

    // Everything is sized here; allocation is fine (message thread).
    const int blockSize      = juce::jmax (1, maximumExpectedSamplesPerBlock);
    const int latency        = latencyForBlockSize (blockSize);
    const int framesPerBlock = blockSize / frameLength + 1;

    // A frame stays in the dry ring from the block it is cut in to the block it
    // is collected in: at most (blockSize + latency) / 480 of them at once, and
    // one more slot for the frame being cut.
    const int ringFrames = latency / frameLength + framesPerBlock + 2;

    dryFrames.setSize (ringFrames, frameLength);
    dryFrames.clear();
    frameFates.calloc ((size_t) ringFrames);

    for (int i = 0; i < ringFrames; ++i)
        frameFates[i] = FrameFate::dry;

    // A full queue means the worker is several frames behind; what does not fit
    // goes out dry, so these only need room for the ordinary case and a little.
    toWorker.resize (framesPerBlock + 4);
    fromWorker.resize (framesPerBlock + 4);

    const int outputCapacity = latency + blockSize + frameLength + 16;

    outputFifo.setTotalSize (outputCapacity);
    outputRing.setSize (1, outputCapacity);
    outputRing.clear();

    // The latency is this much leading silence in the output FIFO. It is the
    // same whether or not the denoiser is active, so toggling "enabled" never
    // shifts timing (only content).
    outputFifo.finishedWrite (latency);

    partialFrame = 0;
    framesCut = 0;
    framesCollected = 0;
    previousFrameOnTime = true;
    collectedSequence.store (0, std::memory_order_release);
    flushPending.store (false, std::memory_order_release);   // everything is empty already

    waitBudgetTicks = juce::Time::secondsToHighResolutionTicks (
        juce::jmin (maxWaitSeconds, maxWaitFractionOfBlock * blockSize / sampleRate));

    pipelineActive = true;
    setLatencySamples (latency);

    // The worker starts here but builds nothing yet. Loading the SDK commits
    // several hundred MB that can never be given back, so it waits for the
    // first block that actually wants denoising (see processBlock): a slot the
    // user has disabled is suspended and never gets one, and neither does a
    // chain whose devices are closed because nobody is listening.
    effectWanted.store (false, std::memory_order_release);

    if (NvAfxLoader::couldBeAvailable() && wakeEvent != nullptr)
    {
        ResetEvent ((HANDLE) wakeEvent);
        status.store (Status::bypassed);
        startThread();
    }
    else
    {
        status.store (Status::unavailable);
    }
}

void NvAfxDenoiserProcessor::releaseResources()
{
    stopWorker();
    handleReady.store (false, std::memory_order_release);
    effectWanted.store (false, std::memory_order_release);
    status.store (NvAfxLoader::couldBeAvailable() ? Status::bypassed : Status::unavailable);
}

bool NvAfxDenoiserProcessor::hasSettled() const noexcept
{
    if (! enabledParam->get())
        return true;

    switch (getStatus())
    {
        case Status::ready:
        case Status::failed:
        case Status::unavailable:
        case Status::wrongSampleRate:   return true;
        case Status::loading:
        case Status::bypassed:          break;
    }

    return false;
}

// The delay through the node, chosen so that every frame is collected a whole
// number of blocks after the block that completed it - never in the same one,
// which would leave the worker no time at all - and at least one frame period
// (10 ms) after. With g = gcd (480, n), a frame is complete at most n - g
// samples into the input after its own last sample, so collecting it
// 480 - g + k n samples after its first is exactly k blocks later. For n = 480
// that is 480 samples: what running it inside the callback cost.
//
// It assumes the host keeps to the block size it prepared with, which the
// bridge does. Shorter blocks than that still work, but some frames then come
// due in the block that completed them and go out dry.
int NvAfxDenoiserProcessor::latencyForBlockSize (int blockSize) noexcept
{
    const int blocksPerFrame = (frameLength + blockSize - 1) / blockSize;

    return frameLength - std::gcd (frameLength, blockSize) + blocksPerFrame * blockSize;
}

//==============================================================================
void NvAfxDenoiserProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const int numCh = buffer.getNumChannels();
    const int n     = buffer.getNumSamples();

    // Inactive (wrong sample rate / not prepared): leave the buffer as the
    // caller's input - a true pass-through.
    if (! pipelineActive || numCh == 0 || n == 0)
        return;

    if (flushPending.load (std::memory_order_relaxed)
        && flushPending.exchange (false, std::memory_order_acq_rel))
        dropAudioInFlight();

    // The first block that wants denoising is what has the worker load the SDK
    // and build the effect. After that this is one relaxed load a block.
    if (enabledParam->get() && ! effectWanted.load (std::memory_order_relaxed))
    {
        effectWanted.store (true, std::memory_order_release);
        SetEvent ((HANDLE) wakeEvent);
    }

    const auto waitDeadline = juce::Time::getHighResolutionTicks() + waitBudgetTicks;
    const int  ringFrames   = dryFrames.getNumChannels();

    // Cut this block's mono input (channel 0; the mic is duplicated across
    // channels by the bridge) into frames. Each is kept dry, and queued for the
    // worker when there is a denoiser to give it to.
    const bool wantDenoise = enabledParam->get() && handleReady.load (std::memory_order_acquire);
    const float* input = buffer.getReadPointer (0);
    bool wakeWorker = false;

    for (int done = 0; done < n;)
    {
        const int slot = (int) (framesCut % ringFrames);
        const int take = juce::jmin (n - done, frameLength - partialFrame);

        juce::FloatVectorOperations::copy (dryFrames.getWritePointer (slot, partialFrame), input + done, take);
        partialFrame += take;
        done += take;

        if (partialFrame == frameLength)
        {
            auto fate = FrameFate::dry;

            if (wantDenoise)
            {
                fate = FrameFate::refused;      // the worker is so far behind that its queue is full

                if (const int queueSlot = toWorker.writeSlot(); queueSlot >= 0)
                {
                    juce::FloatVectorOperations::copy (toWorker.frames.getWritePointer (queueSlot),
                                                       dryFrames.getReadPointer (slot), frameLength);
                    toWorker.sequences[queueSlot] = framesCut;
                    toWorker.fifo.finishedWrite (1);
                    fate = FrameFate::submitted;
                    wakeWorker = true;
                }
            }

            frameFates[slot] = fate;
            partialFrame = 0;
            ++framesCut;
        }
    }

    if (wakeWorker)
        SetEvent ((HANDLE) wakeEvent);

    // Collect, in order, the frames this block's output needs. The latency
    // guarantees each was cut in an earlier block, so its dry copy is always
    // there; the denoised one replaces it if the worker has returned it.
    while (outputFifo.getNumReady() < n
           && framesCollected < framesCut
           && outputFifo.getFreeSpace() >= frameLength)
    {
        const int slot = (int) (framesCollected % ringFrames);
        const float* source = dryFrames.getReadPointer (slot);
        int resultSlot = -1;

        if (frameFates[slot] != FrameFate::dry)
        {
            if (frameFates[slot] == FrameFate::submitted)
                resultSlot = awaitResult (framesCollected, waitDeadline);

            previousFrameOnTime = resultSlot >= 0;

            if (previousFrameOnTime)
                source = fromWorker.frames.getReadPointer (resultSlot);
            else
                lateFrames.fetch_add (1, std::memory_order_relaxed);
        }

        pushMono (outputFifo, outputRing, source, frameLength);

        if (resultSlot >= 0)
            fromWorker.fifo.finishedRead (1);

        // Tells the worker this frame is past saving, so that after a stall it
        // skips straight to one that can still be heard.
        collectedSequence.store (++framesCollected, std::memory_order_release);
    }

    // Emit the delayed mono result to channel 0, underrun-guarded.
    const int toPop = juce::jmin (outputFifo.getNumReady(), n);

    if (toPop > 0)
        popMono (outputFifo, outputRing, buffer.getWritePointer (0), toPop);

    if (toPop < n)
        buffer.clear (0, toPop, n - toPop);

    // Fan the denoised mono result back out to every channel.
    for (int ch = 1; ch < numCh; ++ch)
        buffer.copyFrom (ch, 0, buffer, 0, 0, n);
}

void NvAfxDenoiserProcessor::reset()
{
    flushPending.store (true, std::memory_order_release);
}

// Silences everything cut but not yet heard, and nothing else. The counters and
// both FIFOs' positions stay as they are, so the delay through the node does
// not move: the next `latency` samples out are silence, then the input again.
// A frame the worker was given keeps its sequence number but is collected as
// (silent) dry audio; its answer, if it comes, is discarded by awaitResult as
// the answer to a frame already given up on.
//
// Runs on the audio thread, at the top of a block: all of this is that thread's
// own state. No allocation, no lock.
void NvAfxDenoiserProcessor::dropAudioInFlight() noexcept
{
    dryFrames.clear();
    outputRing.clear();

    for (int i = 0; i < dryFrames.getNumChannels(); ++i)
        frameFates[i] = FrameFate::dry;
}

// The worker's answer to frame `sequence`: its slot in fromWorker (the caller
// releases it once copied), or -1 if it is not coming in time.
//
// A frame that is due but not back yet is waited for, spinning, until the
// block's deadline - but only if the frame before it was on time. Once the
// worker has fallen behind, every frame it returns is late by about as much
// until it catches up, and holding each block back for them would spend the
// callback's margin on nothing.
int NvAfxDenoiserProcessor::awaitResult (juce::int64 sequence, juce::int64 deadlineTicks) noexcept
{
    for (;;)
    {
        for (int slot; (slot = fromWorker.readSlot()) >= 0;)
        {
            const auto returned = fromWorker.sequences[slot];

            if (returned == sequence)
                return slot;

            if (returned > sequence)
                return -1;                      // the worker skipped this frame

            fromWorker.fifo.finishedRead (1);   // the answer to a frame already given up on
        }

        if (! previousFrameOnTime
            || ! handleReady.load (std::memory_order_acquire)
            || juce::Time::getHighResolutionTicks() >= deadlineTicks)
            return -1;

        YieldProcessor();
    }
}

//==============================================================================
void NvAfxDenoiserProcessor::pushMono (juce::AbstractFifo& fifo, juce::AudioBuffer<float>& ring,
                                       const float* src, int n)
{
    const auto scope = fifo.write (n);
    if (scope.blockSize1 > 0)
        juce::FloatVectorOperations::copy (ring.getWritePointer (0, scope.startIndex1), src, scope.blockSize1);
    if (scope.blockSize2 > 0)
        juce::FloatVectorOperations::copy (ring.getWritePointer (0, scope.startIndex2), src + scope.blockSize1, scope.blockSize2);
}

void NvAfxDenoiserProcessor::popMono (juce::AbstractFifo& fifo, const juce::AudioBuffer<float>& ring,
                                      float* dst, int n)
{
    const auto scope = fifo.read (n);
    if (scope.blockSize1 > 0)
        juce::FloatVectorOperations::copy (dst, ring.getReadPointer (0, scope.startIndex1), scope.blockSize1);
    if (scope.blockSize2 > 0)
        juce::FloatVectorOperations::copy (dst + scope.blockSize1, ring.getReadPointer (0, scope.startIndex2), scope.blockSize2);
}

//==============================================================================
// Worker thread
void NvAfxDenoiserProcessor::run()
{
    // A reinit asked for before this thread existed (restoring the saved state
    // sets the parameters) is covered by the first build, which reads the same
    // desired values; without this the model was loaded twice at every start.
    reinitRequested.store (false);

    // Nothing is built until the audio thread has had a block that wants
    // denoising (effectWanted). Until then a changed effect or intensity only
    // changes what that first build will read.
    bool buildAttempted = false;

    // From here on this thread is part of the audio path: a frame handed over
    // is due back one frame period later. (Not Thread::setPriority - on Windows
    // JUCE 8.0.14 passes it the Thread object where the handle should go - and
    // not startRealtimeThread, which moves the whole process to the realtime
    // class.)
    const auto setFramePriority = [] (bool servingFrames)
    {
        SetThreadPriority (GetCurrentThread(), servingFrames ? THREAD_PRIORITY_TIME_CRITICAL
                                                             : THREAD_PRIORITY_NORMAL);
    };

    setFramePriority (true);

    while (! threadShouldExit())
    {
        // Set by the audio thread for a frame, requestReinit() and stopWorker().
        WaitForSingleObject ((HANDLE) wakeEvent, INFINITE);

        if (threadShouldExit())
            break;

        const bool reinit = reinitRequested.exchange (false);

        if (effectWanted.load (std::memory_order_acquire) && (reinit || ! buildAttempted))
        {
            buildAttempted = true;

            setFramePriority (false);       // slow: the first one also loads the SDK
            destroyEffect();
            status.store (Status::loading);
            buildEffect();
            setFramePriority (true);
        }

        serviceFrames();
    }

    destroyEffect();
}

void NvAfxDenoiserProcessor::stopWorker()
{
    signalThreadShouldExit();

    if (wakeEvent != nullptr)
        SetEvent ((HANDLE) wakeEvent);

    stopThread (4000);
}

void NvAfxDenoiserProcessor::requestReinit()
{
    reinitRequested.store (true);

    if (wakeEvent != nullptr)
        SetEvent ((HANDLE) wakeEvent);  // wakes run(); harmless if not started yet
}

void NvAfxDenoiserProcessor::serviceFrames()
{
    for (int in; ! threadShouldExit() && ! reinitRequested.load() && (in = toWorker.readSlot()) >= 0;)
    {
        const auto sequence = toWorker.sequences[in];
        const int  out      = fromWorker.writeSlot();

        // Run only what can still be heard: not a frame the audio thread has
        // already sent out dry (after a stall that is every frame queued during
        // it), and not one there is no room to return.
        if (out >= 0
            && handleReady.load (std::memory_order_acquire)
            && sequence >= collectedSequence.load (std::memory_order_acquire))
        {
            if (stallRequestMs.load (std::memory_order_relaxed) > 0)
                juce::Thread::sleep (stallRequestMs.exchange (0, std::memory_order_relaxed));

            const float* input[1]  { toWorker.frames.getReadPointer (in) };
            float*       output[1] { fromWorker.frames.getWritePointer (out) };

            const auto runStart  = juce::Time::getHighResolutionTicks();
            const auto runStatus = loader().Run (handle, input, output, (unsigned) frameLength, 1);
            const auto runTicks  = juce::Time::getHighResolutionTicks() - runStart;

            if (runTicks > worstRunTicks.load (std::memory_order_relaxed))
                worstRunTicks.store (runTicks, std::memory_order_relaxed);

            if (runStatus == NVAFX_STATUS_SUCCESS)
            {
                fromWorker.sequences[out] = sequence;
                fromWorker.fifo.finishedWrite (1);
            }
            else
            {
                // Stop hammering a broken handle; the audio thread passes the
                // mic through dry from here on.
                handleReady.store (false, std::memory_order_release);
                status.store (Status::failed);
                michost::log ("NvAFX: Run failed (status " + juce::String ((int) runStatus)
                              + ") - passing audio through undenoised");
            }
        }

        toWorker.fifo.finishedRead (1);
    }
}

void NvAfxDenoiserProcessor::buildEffect()
{
    const auto start = juce::Time::getMillisecondCounterHiRes();
    auto& l = loader();     // the first call in the process loads the SDK, here on the worker

    if (! l.isAvailable())
    {
        status.store (Status::unavailable);
        return;
    }

    const char* selector = selectorForEffectIndex (desiredEffectIndex.load());
    const auto  model     = l.getModelPath (selector);

    if (model.isEmpty())
    {
        michost::log (juce::String ("NvAFX: model file missing for effect \"") + selector + "\"");
        status.store (Status::failed);
        return;
    }

    NvAFX_Handle h = nullptr;

    if (l.CreateEffect (selector, &h) != NVAFX_STATUS_SUCCESS || h == nullptr)
    {
        michost::log (juce::String ("NvAFX: CreateEffect failed for \"") + selector + "\"");
        status.store (Status::failed);
        return;
    }

    l.SetString (h, NVAFX_PARAM_MODEL_PATH, model.toRawUTF8());

    // Set every sample-rate spelling so we work across SDK generations; unknown
    // params just return INVALID_PARAM, which we ignore here.
    l.SetU32 (h, NVAFX_PARAM_INPUT_SAMPLE_RATE,  48000);
    l.SetU32 (h, NVAFX_PARAM_OUTPUT_SAMPLE_RATE, 48000);
    l.SetU32 (h, NVAFX_PARAM_SAMPLE_RATE,        48000);
    l.SetFloat (h, NVAFX_PARAM_INTENSITY_RATIO, desiredIntensity.load());

    // Slow: first load builds/caches a TensorRT engine.
    if (l.Load (h) != NVAFX_STATUS_SUCCESS)
    {
        michost::log (juce::String ("NvAFX: Load failed for \"") + selector
                      + "\" (model: " + model + ")");
        l.DestroyEffect (h);
        status.store (Status::failed);
        return;
    }

    unsigned frameSamples = 0, channels = 0;
    l.GetU32 (h, NVAFX_PARAM_NUM_SAMPLES_PER_FRAME, &frameSamples);
    l.GetU32 (h, NVAFX_PARAM_NUM_CHANNELS,          &channels);
    michost::log ("NvAFX: loaded \"" + juce::String (selector)
                  + "\" frameSamples=" + juce::String (frameSamples)
                  + " channels=" + juce::String (channels)
                  + " intensity=" + juce::String (desiredIntensity.load(), 2)
                  + " in " + juce::String (juce::roundToInt (juce::Time::getMillisecondCounterHiRes() - start)) + " ms");

    if ((int) frameSamples != nvafxExpectedFrameSamples)
    {
        // Our fixed-block pipeline assumes 480; a different frame size would
        // corrupt audio, so bail to pass-through instead. (Wrong sample-rate
        // param name is the likely cause - see NvAfxAbi.h.)
        michost::log ("NvAFX: unexpected frame size " + juce::String (frameSamples)
                      + " (expected 480) - staying in pass-through");
        l.DestroyEffect (h);
        status.store (Status::failed);
        return;
    }

    handle = h;
    handleReady.store (true, std::memory_order_release);
    status.store (Status::ready);
}

void NvAfxDenoiserProcessor::destroyEffect()
{
    if (handle == nullptr)
        return;

    // Run happens on this same thread (or, for the destructor's call, the
    // worker has already stopped), so nothing can be inside it now. The audio
    // thread only needs telling that frames are no longer worth queueing.
    handleReady.store (false, std::memory_order_release);

    if (loader().DestroyEffect != nullptr)
        loader().DestroyEffect (handle);

    handle = nullptr;
}

//==============================================================================
void NvAfxDenoiserProcessor::parameterValueChanged (int parameterIndex, float)
{
    if (effectParam == nullptr || intensityParam == nullptr)
        return;

    if (parameterIndex == effectParam->getParameterIndex()
        || parameterIndex == intensityParam->getParameterIndex())
    {
        desiredEffectIndex.store (effectParam->getIndex());
        desiredIntensity.store (intensityParam->get());
        requestReinit();
    }
}

//==============================================================================
juce::AudioProcessorEditor* NvAfxDenoiserProcessor::createEditor()
{
    return new NvAfxEditor (*this);
}

bool NvAfxDenoiserProcessor::hasEditor() const
{
    return true;
}

//==============================================================================
void NvAfxDenoiserProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    juce::XmlElement xml ("NVAFX");
    xml.setAttribute ("enabled",   enabledParam->get());
    xml.setAttribute ("effect",    effectParam->getIndex());
    xml.setAttribute ("intensity", (double) intensityParam->get());
    copyXmlToBinary (xml, destData);
}

void NvAfxDenoiserProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
    {
        if (xml->hasTagName ("NVAFX"))
        {
            *enabledParam   = xml->getBoolAttribute ("enabled", true);
            *effectParam    = xml->getIntAttribute ("effect", 0);
            *intensityParam = (float) xml->getDoubleAttribute ("intensity", 1.0);
        }
    }
}
