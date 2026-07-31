// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "NvAfxDenoiserProcessor.h"
#include "NvAfxEditor.h"
#include "NvAfxLoader.h"
#include "AudioEngine.h" // michost::log

const juce::String NvAfxDenoiserProcessor::kIdentifier { "MicHost:NvAfx" };

namespace
{
    const NvAfxLoader& loader() { return NvAfxLoader::get(); }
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

    status.store (loader().isAvailable() ? Status::bypassed : Status::unavailable);
}

NvAfxDenoiserProcessor::~NvAfxDenoiserProcessor()
{
    effectParam->removeListener (this);
    intensityParam->removeListener (this);
    stopThread (4000);   // triggers destroyEffect() at the end of run()
    destroyEffect();     // no-op if the worker already retired it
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
        case Status::unavailable:     return "SDK unavailable - " + loader().getStatusMessage();
        case Status::wrongSampleRate: return "Needs 48 kHz (graph is at "
                                                 + juce::String (preparedSampleRate / 1000.0, 1) + " kHz)";
        case Status::loading:         return "Building engine… (first load can take 15-30 s)";
        case Status::ready:           return "Active";
        case Status::failed:          return "Failed - see MicHost.log";
        case Status::bypassed:        return "Idle";
    }
    return {};
}

//==============================================================================
void NvAfxDenoiserProcessor::prepareToPlay (double sampleRate, int maximumExpectedSamplesPerBlock)
{
    stopThread (4000);          // defensive: never re-prepare over a live worker
    destroyEffect();
    handleReady.store (false, std::memory_order_release);

    preparedSampleRate = sampleRate;

    // The 48 kHz models are the only ones we ship model paths for; at any other
    // rate we pass through with zero added latency (the app already warns on
    // non-48 kHz end-to-end).
    if (! juce::approximatelyEqual (sampleRate, 48000.0))
    {
        status.store (Status::wrongSampleRate);
        setLatencySamples (0);
        inputRing.setSize (0, 0);   // marks the delay path as inactive
        return;
    }

    // FIFOs hold at most one host block plus a partial frame; the constant
    // 480-sample latency comes from priming the output side with a frame of
    // silence. Sized generously; allocation here is fine (message thread).
    const int cap = maximumExpectedSamplesPerBlock + 2 * nvafxExpectedFrameSamples + 16;

    inputFifo.setTotalSize (cap);
    outputFifo.setTotalSize (cap);
    inputRing.setSize (1, cap);
    outputRing.setSize (1, cap);
    inputRing.clear();
    outputRing.clear();
    inputFifo.reset();
    outputFifo.reset();
    frameIn.clear();
    frameOut.clear();

    primeLatency();
    setLatencySamples (nvafxExpectedFrameSamples);

    if (loader().isAvailable())
    {
        status.store (Status::loading);
        startThread();          // run() builds the effect off the audio thread
    }
    else
    {
        status.store (Status::unavailable);
    }
}

void NvAfxDenoiserProcessor::releaseResources()
{
    stopThread (4000);
    handleReady.store (false, std::memory_order_release);
    status.store (loader().isAvailable() ? Status::bypassed : Status::unavailable);
}

void NvAfxDenoiserProcessor::primeLatency()
{
    // One frame of leading silence in the output FIFO => steady 480-sample delay
    // whether or not the denoiser is active, so toggling "enabled" never shifts
    // timing (only content).
    frameOut.clear();
    pushMono (outputFifo, outputRing, frameOut.getReadPointer (0), nvafxExpectedFrameSamples);
}

//==============================================================================
void NvAfxDenoiserProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const int numCh = buffer.getNumChannels();
    const int n     = buffer.getNumSamples();

    // Inactive delay path (wrong sample rate / not prepared): leave the buffer
    // as the caller's input - a true pass-through.
    if (inputRing.getNumSamples() == 0 || numCh == 0 || n == 0)
        return;

    // Accumulate this block's mono input (channel 0; the mic is duplicated
    // across channels by the bridge).
    if (inputFifo.getFreeSpace() >= n)
        pushMono (inputFifo, inputRing, buffer.getReadPointer (0), n);

    const bool wantDenoise = enabledParam->get();

    // Guard the handle against a concurrent worker retire without blocking the
    // audio thread: the worker sets handleReady=false then spin-waits on this
    // flag before calling NvAFX_DestroyEffect (see destroyEffect()).
    processingGuard.store (true, std::memory_order_release);
    const bool canRun = wantDenoise && handleReady.load (std::memory_order_acquire)
                        && loader().Run != nullptr;

    while (inputFifo.getNumReady() >= nvafxExpectedFrameSamples)
    {
        popMono (inputFifo, inputRing, frameIn.getWritePointer (0), nvafxExpectedFrameSamples);

        bool produced = false;

        if (canRun)
        {
            const float* in[1]  { frameIn.getReadPointer (0) };
            float*       out[1] { frameOut.getWritePointer (0) };

            if (loader().Run (handle, in, out,
                              (unsigned) nvafxExpectedFrameSamples, 1) == NVAFX_STATUS_SUCCESS)
                produced = true;
            else
                handleReady.store (false, std::memory_order_release); // stop hammering a broken handle
        }

        if (! produced)
            juce::FloatVectorOperations::copy (frameOut.getWritePointer (0),
                                               frameIn.getReadPointer (0), nvafxExpectedFrameSamples);

        if (outputFifo.getFreeSpace() >= nvafxExpectedFrameSamples)
            pushMono (outputFifo, outputRing, frameOut.getReadPointer (0), nvafxExpectedFrameSamples);
    }

    processingGuard.store (false, std::memory_order_release);

    // Emit the delayed mono result to channel 0, underrun-guarded.
    const int ready = outputFifo.getNumReady();
    const int toPop = juce::jmin (ready, n);

    if (toPop > 0)
        popMono (outputFifo, outputRing, buffer.getWritePointer (0), toPop);

    if (toPop < n)
        buffer.clear (0, toPop, n - toPop);

    // Fan the denoised mono result back out to every channel.
    for (int ch = 1; ch < numCh; ++ch)
        buffer.copyFrom (ch, 0, buffer, 0, 0, n);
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
    if (loader().isAvailable())
        buildEffect();              // initial (slow) build

    while (! threadShouldExit())
    {
        wait (-1);                  // sleep until requestReinit()/stopThread()

        if (threadShouldExit())
            break;

        if (reinitRequested.exchange (false))
        {
            destroyEffect();
            status.store (Status::loading);
            buildEffect();
        }
    }

    destroyEffect();
}

void NvAfxDenoiserProcessor::requestReinit()
{
    reinitRequested.store (true, std::memory_order_relaxed);
    notify();                       // wakes run(); harmless if not started yet
}

void NvAfxDenoiserProcessor::buildEffect()
{
    auto& l = loader();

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
                  + " intensity=" + juce::String (desiredIntensity.load(), 2));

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

    // Stop the audio thread from entering Run with this handle, then wait for
    // any in-flight Run to finish (RCU-style retire; the worker may block, the
    // audio thread never does).
    handleReady.store (false, std::memory_order_release);

    while (processingGuard.load (std::memory_order_acquire))
        juce::Thread::sleep (0);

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
