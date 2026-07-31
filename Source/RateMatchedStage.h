// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include <atomic>

// One independently-clocked producer -> consumer resampling stage: a lock-free
// SPSC ring joined to a PI-steered fractional resampler. Extracted from
// RateMatchedBridge (behaviour-identical) so it can be instantiated twice - once
// for mic -> cable, once for cable -> monitor. The producer pushes at its clock;
// the consumer pulls at its own clock while a slow PI controller nudges the
// resample ratio to hold the ring fill at target. Steady-state ppm IS the
// measured hardware clock drift between the two endpoints.
//
// Real-time rules (identical to the old bridge): push()/pull() allocate nothing
// and take no locks; all cross-thread state is atomic; the only allocation is in
// prepareConsumer() on the message thread.
class RateMatchedStage
{
public:
    RateMatchedStage() = default;

    // Message thread. The producer is whatever device/thread calls push().
    void prepareProducer (double producerSampleRate);
    void stopProducer();

    // Message thread. The consumer is whatever device/thread calls pull();
    // maxBlockSize sizes the internal resampling scratch.
    void prepareConsumer (double consumerSampleRate, int maxBlockSize);
    void stopConsumer();

    // Producer thread. Pushes numSamples into the ring (drop-on-overflow). A
    // single input channel is fanned to both ring channels; 2+ map 1:1.
    void push (const float* const* input, int numInputChannels, int numSamples);

    // Consumer thread. Resamples numSamples into dst0/dst1 at the consumer rate.
    // Returns false while priming or on underrun (the caller should emit silence).
    bool pull (float* dst0, float* dst1, int numSamples);

    // Telemetry / control (any thread).
    int    getRingFill()       const noexcept { return fillAtomic.load (std::memory_order_relaxed); }
    int    getRingTarget()     const noexcept { return targetFill; }
    int    getLatencySamples() const noexcept { return targetFill; }
    double getCorrectionPpm()  const noexcept { return ppmAtomic.load (std::memory_order_relaxed); }
    int    getUnderruns()      const noexcept { return underruns.load (std::memory_order_relaxed); }
    int    getOverruns()       const noexcept { return overruns.load (std::memory_order_relaxed); }
    bool   isRunning()         const noexcept { return producerRunning.load (std::memory_order_relaxed)
                                                    && consumerRunning.load (std::memory_order_relaxed); }
    bool   isConsumerRunning() const noexcept { return consumerRunning.load (std::memory_order_relaxed); }
    void   setFreezeRatio (bool shouldFreeze) noexcept { freezeRatio.store (shouldFreeze, std::memory_order_relaxed); }

private:
    void resetStreamState();

    static constexpr int ringCapacity = 8192;   // frames; ~170 ms @48k of worst-case slack
    static constexpr int targetFill   = 1024;   // frames; ~21 ms cushion = 2 shared-mode periods

    juce::AbstractFifo fifo { ringCapacity };
    juce::AudioBuffer<float> ring { 2, ringCapacity };

    juce::LagrangeInterpolator interpolator[2];
    juce::AudioBuffer<float> scratch;       // contiguous staging for split FIFO reads

    // Controller state - consumer thread only.
    enum class Stream { priming, acquiring, locked };
    Stream stream = Stream::priming;
    double fillLpf = targetFill;
    double integrator = 0.0;
    double lastCorrection = 0.0;
    double blocksInAcquisition = 0.0;
    int consumerBlock = 0;

    // Cross-thread state. inputRate = producer clock, outputRate = consumer clock.
    std::atomic<double> inputRate { 0.0 }, outputRate { 0.0 };
    std::atomic<bool> producerRunning { false }, consumerRunning { false };
    std::atomic<bool> resetRequest { true };
    std::atomic<bool> freezeRatio { false };
    std::atomic<int> fillAtomic { 0 }, underruns { 0 }, overruns { 0 };
    std::atomic<double> ppmAtomic { 0.0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RateMatchedStage)
};
