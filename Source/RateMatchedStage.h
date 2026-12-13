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
// resample ratio to hold the ring's low-water mark at target.
//
// Two numbers come out of it, and they are not the same thing:
//   - getCorrectionPpm(): what the controller is doing right now. Both ends
//     run in ~10 ms blocks, so the fill seen at pull time moves in whole-block
//     steps whenever the two callback grids slide past each other; each step
//     is bled off with a short, gentle pulse of correction. Between pulses it
//     sits near zero.
//   - getDriftPpm(): the long-run mean of that correction (less whatever went
//     into changing the fill), which IS the measured hardware clock drift
//     between the two endpoints.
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
    double getDriftPpm()       const noexcept { return driftAtomic.load (std::memory_order_relaxed); }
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

    // Controller design, in seconds rather than per-block gains so the loop
    // behaves the same at any block size. With error = (fill - target) / target
    // the ring is an integrator, d(error)/dt = plantGain * (drift - correction),
    // plantGain = inputRate / target. A PI controller on it has
    //     natural frequency^2 = plantGain * ki,   2 * damping * wn = plantGain * kp
    // so kp = 1 / (plantGain * settle) and ki = 1 / (4 * damping^2 * plantGain * settle^2).
    //
    // The damping ratio is the number that matters. The original gains
    // (kp 1e-3, ki 1e-5 per 10 ms block) worked out to a damping ratio of 0.11,
    // and the PI zero they put at 1 rad/s was cancelled exactly by the 1 s fill
    // smoother's pole - leaving a bare double integrator with no phase margin.
    // On any real pair of clocks it rang at its 29 s natural period for ever,
    // pinned against the integrator clamp: +/-1000 ppm of correction and
    // +/-220 frames of fill, which is what emptied the ring. Keep both damping
    // ratios above 1 and fillSmoothingSeconds well under the settle times.
    static constexpr double settleSecondsLocked    = 10.0;   // proportional time constant once locked
    static constexpr double dampingRatioLocked     = 2.0;    // under 5 % undershoot after a block step
    static constexpr double settleSecondsAcquiring = 4.0;    // the same loop, faster, while (re)acquiring
    static constexpr double dampingRatioAcquiring  = 1.5;
    static constexpr double acquisitionSeconds     = 30.0;
    static constexpr double integratorErrorLimit   = 0.1;    // error fed to the integrator is clamped: no wind-up
                                                             // while a whole-block step or a stall is bled off
    static constexpr double fillSmoothingSeconds   = 1.0;
    static constexpr double lowWaterReleaseSeconds = 2.0;
    static constexpr double maxSlewPerSecond       = 2.5e-3; // 2500 ppm/s: no audible pitch wobble
    static constexpr double driftAveragingSeconds  = 1800.0;

    juce::AbstractFifo fifo { ringCapacity };
    juce::AudioBuffer<float> ring { 2, ringCapacity };

    juce::LagrangeInterpolator interpolator[2];
    juce::AudioBuffer<float> scratch;       // contiguous staging for split FIFO reads

    // Controller state - consumer thread only.
    enum class Stream { priming, acquiring, locked };
    Stream stream = Stream::priming;
    double lowWater = targetFill;   // fill envelope: follows dips at once, recovers slowly
    double fillLpf = targetFill;    // smoothed lowWater - the regulated quantity
    double integrator = 0.0;
    double lastCorrection = 0.0;
    double secondsInAcquisition = 0.0;
    double secondsAveraged = 0.0;           // drift estimate: time averaged over,
    double driftReferenceFill = targetFill; //   fillLpf at the previous pull,
    double driftAverage = 0.0;              //   and the running mean itself
    int consumerBlock = 0;

    // Cross-thread state. inputRate = producer clock, outputRate = consumer clock.
    std::atomic<double> inputRate { 0.0 }, outputRate { 0.0 };
    std::atomic<bool> producerRunning { false }, consumerRunning { false };
    std::atomic<bool> resetRequest { true };
    std::atomic<bool> freezeRatio { false };
    std::atomic<int> fillAtomic { 0 }, underruns { 0 }, overruns { 0 };
    std::atomic<double> ppmAtomic { 0.0 }, driftAtomic { 0.0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RateMatchedStage)
};
