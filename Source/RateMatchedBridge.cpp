// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "RateMatchedBridge.h"

RateMatchedBridge::RateMatchedBridge (juce::AudioProcessor& processorToDrive)
    : processor (processorToDrive)
{
}

//==============================================================================
// Capture side (mic device thread) - the mic -> cable producer.

void RateMatchedBridge::captureAboutToStart (juce::AudioIODevice* device)
{
    inputStage.prepareProducer (device->getCurrentSampleRate());
}

void RateMatchedBridge::captureStopped()
{
    inputStage.stopProducer();
}

void RateMatchedBridge::capture (const float* const* inputChannelData, int numInputChannels, int numSamples)
{
    inputStage.push (inputChannelData, numInputChannels, numSamples);
}

//==============================================================================
// Render side (cable device thread; drives the plugin graph and is the monitor
// stage's producer).

void RateMatchedBridge::renderAboutToStart (juce::AudioIODevice* device)
{
    auto rate = device->getCurrentSampleRate();
    renderBlockSize = device->getCurrentBufferSizeSamples();

    processBuffer.setSize (2, renderBlockSize, false, false, true);

    // JUCE starts devices from the message thread, so preparing the graph here
    // is the same pattern AudioProcessorPlayer uses.
    processor.setPlayConfigDetails (2, 2, rate, renderBlockSize);
    processor.prepareToPlay (rate, renderBlockSize);
    graphPrepared.store (true, std::memory_order_release);

    inputStage.prepareConsumer (rate, renderBlockSize); // mic -> cable consumer
    monitorStage.prepareProducer (rate);                // the cable clock feeds the monitor
}

void RateMatchedBridge::renderStopped()
{
    if (graphPrepared.exchange (false))
        processor.releaseResources();

    inputStage.stopConsumer();
    monitorStage.stopProducer();
}

void RateMatchedBridge::outputSilence (float* const* outputChannelData, int numOutputChannels, int numSamples)
{
    for (int ch = 0; ch < numOutputChannels; ++ch)
        if (outputChannelData[ch] != nullptr)
            juce::FloatVectorOperations::clear (outputChannelData[ch], numSamples);
}

void RateMatchedBridge::render (float* const* outputChannelData, int numOutputChannels, int numSamples)
{
    // Times the whole callback for takeWorstRenderMs(). Single writer (this
    // thread); a reading that races the 1 Hz reset is lost, which is harmless.
    struct WorstTimeRecorder
    {
        std::atomic<juce::int64>& worst;
        const juce::int64 start = juce::Time::getHighResolutionTicks();

        ~WorstTimeRecorder()
        {
            const auto elapsed = juce::Time::getHighResolutionTicks() - start;

            if (elapsed > worst.load (std::memory_order_relaxed))
                worst.store (elapsed, std::memory_order_relaxed);
        }
    } recorder { worstRenderTicks };

    outputSilence (outputChannelData, numOutputChannels, numSamples);

    if (numSamples <= 0 || numSamples > processBuffer.getNumSamples())
        return;

    // Resample the mic stream to the cable clock. Priming/underrun -> silence.
    if (! inputStage.pull (processBuffer.getWritePointer (0),
                           processBuffer.getWritePointer (1), numSamples))
        return;

    // --- Plugin chain ---
    if (graphPrepared.load (std::memory_order_acquire))
    {
        juce::AudioBuffer<float> view (processBuffer.getArrayOfWritePointers(), 2, numSamples);
        midi.clear();
        processor.processBlock (view, midi);
    }

    // --- Monitor tap: the processed output, at the cable clock, feeds the
    //     monitor stage's producer. Gated on the consumer actually running, so
    //     an armed-but-deviceless monitor doesn't churn the ring and burn an
    //     overrun every block (which would make monitor telemetry meaningless).
    if (monitorActive.load (std::memory_order_relaxed) && monitorStage.isConsumerRunning())
        monitorStage.push (processBuffer.getArrayOfReadPointers(), 2, numSamples);

    // --- Cable output ---
    for (int ch = 0; ch < numOutputChannels; ++ch)
        if (outputChannelData[ch] != nullptr)
            juce::FloatVectorOperations::copy (outputChannelData[ch],
                                               processBuffer.getReadPointer (juce::jmin (ch, 1)),
                                               numSamples);
}

//==============================================================================
// Monitor side (monitor device thread; separately clocked) - the monitor -> ears
// consumer of the tapped, already-processed stream.

void RateMatchedBridge::monitorAboutToStart (juce::AudioIODevice* device)
{
    monitorBuffer.setSize (2, device->getCurrentBufferSizeSamples(), false, false, true);
    monitorStage.prepareConsumer (device->getCurrentSampleRate(), device->getCurrentBufferSizeSamples());
}

void RateMatchedBridge::monitorStopped()
{
    monitorStage.stopConsumer();
}

void RateMatchedBridge::monitorRender (float* const* outputChannelData, int numOutputChannels, int numSamples)
{
    outputSilence (outputChannelData, numOutputChannels, numSamples);

    if (numSamples <= 0 || numSamples > monitorBuffer.getNumSamples())
        return;

    if (! monitorStage.pull (monitorBuffer.getWritePointer (0),
                             monitorBuffer.getWritePointer (1), numSamples))
        return; // priming / underrun: leave silence

    const auto gain = monitorGain.load (std::memory_order_relaxed);

    for (int ch = 0; ch < numOutputChannels; ++ch)
        if (outputChannelData[ch] != nullptr)
            juce::FloatVectorOperations::copyWithMultiply (outputChannelData[ch],
                                                           monitorBuffer.getReadPointer (juce::jmin (ch, 1)),
                                                           gain, numSamples);
}
