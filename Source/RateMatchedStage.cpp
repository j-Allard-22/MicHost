// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "RateMatchedStage.h"

#include <cmath>

void RateMatchedStage::prepareProducer (double producerSampleRate)
{
    inputRate.store (producerSampleRate, std::memory_order_relaxed);
    resetRequest.store (true, std::memory_order_release);
    producerRunning.store (true, std::memory_order_release);
}

void RateMatchedStage::stopProducer()
{
    producerRunning.store (false, std::memory_order_release);
    resetRequest.store (true, std::memory_order_release);
}

void RateMatchedStage::prepareConsumer (double consumerSampleRate, int maxBlockSize)
{
    outputRate.store (consumerSampleRate, std::memory_order_relaxed);
    consumerBlock = maxBlockSize;

    // Worst plausible consumption per block: 96k-in vs 44.1k-out plus correction
    // headroom; 3x is comfortably above that.
    scratch.setSize (2, maxBlockSize * 3 + 32, false, false, true);

    resetRequest.store (true, std::memory_order_release);
    consumerRunning.store (true, std::memory_order_release);
}

void RateMatchedStage::stopConsumer()
{
    consumerRunning.store (false, std::memory_order_release);
}

void RateMatchedStage::push (const float* const* input, int numInputChannels, int numSamples)
{
    if (numInputChannels <= 0 || numSamples <= 0)
        return;

    if (fifo.getFreeSpace() < numSamples)
    {
        // The consumer stalled or the controller hasn't locked yet: dropping the
        // incoming block (rather than shuffling the read side, which the SPSC
        // contract forbids from this thread) keeps this branch trivially safe.
        // The consumer re-centers.
        overruns.fetch_add (1, std::memory_order_relaxed);
        resetRequest.store (true, std::memory_order_release);
        return;
    }

    // One input channel fans to both ring channels; 2+ map 1:1.
    const auto* left  = input[0];
    const auto* right = input[numInputChannels > 1 ? 1 : 0];

    int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
    fifo.prepareToWrite (numSamples, start1, size1, start2, size2);

    if (size1 > 0)
    {
        ring.copyFrom (0, start1, left,  size1);
        ring.copyFrom (1, start1, right, size1);
    }

    if (size2 > 0)
    {
        ring.copyFrom (0, start2, left + size1,  size2);
        ring.copyFrom (1, start2, right + size1, size2);
    }

    fifo.finishedWrite (size1 + size2);
}

void RateMatchedStage::resetStreamState()
{
    // Drain from the consumer side only - AbstractFifo::reset() is not safe
    // against a concurrently-writing producer.
    fifo.finishedRead (fifo.getNumReady());

    for (auto& i : interpolator)
        i.reset();

    stream = Stream::priming;
    lowWater = targetFill;
    fillLpf = targetFill;
    integrator = 0.0;
    lastCorrection = 0.0;
    secondsInAcquisition = 0.0;
    secondsAveraged = 0.0;
    driftReferenceFill = targetFill;
    driftAverage = 0.0;
    driftAtomic.store (0.0, std::memory_order_relaxed);
}

bool RateMatchedStage::pull (float* dst0, float* dst1, int numSamples)
{
    auto inRate  = inputRate.load (std::memory_order_relaxed);
    auto outRate = outputRate.load (std::memory_order_relaxed);

    if (numSamples <= 0 || inRate <= 0.0 || outRate <= 0.0
        || ! producerRunning.load (std::memory_order_acquire)
        || numSamples > consumerBlock)
        return false;

    if (resetRequest.exchange (false, std::memory_order_acq_rel))
        resetStreamState();

    const auto fill = fifo.getNumReady();
    fillAtomic.store (fill, std::memory_order_relaxed);

    if (stream == Stream::priming)
    {
        if (fill < targetFill)
            return false; // stay silent until the cushion exists

        stream = Stream::acquiring;
        secondsInAcquisition = 0.0;
        lowWater = fill;
        fillLpf = fill;
        driftReferenceFill = fill;   // frames skipped by a gap are not drift
    }

    // --- Controller: low-water mark of the fill -> smoothing -> PI -> ratio ---
    //
    // The regulated quantity is the low-water mark of the fill as seen at pull
    // time, not its mean. Both endpoints run in blocks, so when the producer's
    // push lands close to the consumer's pull, timing jitter decides pull by
    // pull whether that block has arrived yet and the fill flips between two
    // levels a whole block apart. Holding the MEAN at target would park the
    // lower level one block under it - a single late block short of empty.
    // Holding the lower level at target keeps the full cushion at every phase,
    // at the price of up to one block of extra latency while that lasts.
    const auto blockSeconds = numSamples / outRate;

    if (fill < lowWater)
        lowWater = fill;
    else
        lowWater += juce::jmin (1.0, blockSeconds / lowWaterReleaseSeconds) * (fill - lowWater);

    fillLpf += juce::jmin (1.0, blockSeconds / fillSmoothingSeconds) * (lowWater - fillLpf);

    const auto error = (fillLpf - targetFill) / (double) targetFill;

    // Gains from the design constants in the header. Acquisition is the same
    // loop run faster: it sheds the surplus left by priming and lets the
    // integrator find a large drift in seconds instead of minutes.
    const auto acquiring = stream == Stream::acquiring;
    const auto plantGain = inRate / (double) targetFill;
    const auto settle    = acquiring ? settleSecondsAcquiring : settleSecondsLocked;
    const auto damping   = acquiring ? dampingRatioAcquiring  : dampingRatioLocked;
    const auto kp = 1.0 / (plantGain * settle);
    const auto kiPerSecond = 1.0 / (4.0 * damping * damping * plantGain * settle * settle);

    integrator = juce::jlimit (-1.0e-3, 1.0e-3,
                               integrator + kiPerSecond * blockSeconds
                                              * juce::jlimit (-integratorErrorLimit, integratorErrorLimit, error));

    auto correction = juce::jlimit (-5.0e-3, 5.0e-3, kp * error + integrator);

    // Slew limit so the controller can never produce audible pitch wobble.
    const auto maxSlew = maxSlewPerSecond * blockSeconds;
    correction = lastCorrection + juce::jlimit (-maxSlew, maxSlew, correction - lastCorrection);
    lastCorrection = correction;

    if (acquiring)
    {
        secondsInAcquisition += blockSeconds;

        if (secondsInAcquisition > acquisitionSeconds)
            stream = Stream::locked;
    }

    auto ratio = (inRate / outRate) * (1.0 + correction);

    if (freezeRatio.load (std::memory_order_relaxed))
        ratio = inRate / outRate;

    ppmAtomic.store (correction * 1.0e6, std::memory_order_relaxed);

    // --- Pull resampled frames through the interpolators ---
    const auto neededInput = (int) std::ceil (numSamples * ratio) + 8;

    if (neededInput > scratch.getNumSamples())
        return false; // config drifted past allocation; silence beats UB

    if (fill < neededInput)
    {
        // Underrun: emit silence and rebuild the cushion before resuming.
        underruns.fetch_add (1, std::memory_order_relaxed);
        stream = Stream::priming;
        return false;
    }

    int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
    fifo.prepareToRead (neededInput, start1, size1, start2, size2);

    for (int ch = 0; ch < 2; ++ch)
    {
        if (size1 > 0) scratch.copyFrom (ch, 0, ring, ch, start1, size1);
        if (size2 > 0) scratch.copyFrom (ch, size1, ring, ch, start2, size2);
    }

    // Identical state + identical (ratio, counts) per channel means both
    // interpolators consume the same number of input samples.
    const auto consumed  = interpolator[0].process (ratio, scratch.getReadPointer (0), dst0, numSamples);
    const auto consumedR = interpolator[1].process (ratio, scratch.getReadPointer (1), dst1, numSamples);
    jassertquiet (consumed == consumedR);

    fifo.finishedRead (juce::jmin (consumed, size1 + size2));

    // Clock drift. The ring obeys d(fill)/dt = inRate * (drift - correction), so
    // drift = correction + d(fill)/dt / inRate: the correction alone would count
    // every frame of surplus being bled off (after priming, after a stall) as
    // drift. Averaged as a plain running mean at first, so it converges as fast
    // as the data allows, then over 30 minutes so it can follow the slow thermal
    // wander of real oscillators. It still moves in steps of one block per
    // elapsed time - the fill only reveals drift a block at a time - so give it
    // tens of minutes before reading it to the ppm.
    const auto appliedCorrection = ratio / (inRate / outRate) - 1.0;
    const auto observedDrift = appliedCorrection + (fillLpf - driftReferenceFill) / (inRate * blockSeconds);
    driftReferenceFill = fillLpf;

    secondsAveraged += blockSeconds;
    driftAverage += (observedDrift - driftAverage)
                      * juce::jmax (blockSeconds / secondsAveraged, blockSeconds / driftAveragingSeconds);

    // Published only once locked. While acquiring, the loop is moving the fill
    // on purpose and the smoothed fill trails the real one by a second or two,
    // so the two terms above have not cancelled yet: a few seconds after a start
    // this read hundreds of ppm of nothing. It keeps the last locked value
    // through a re-acquire, and reads 0 until the first lock.
    if (stream == Stream::locked)
        driftAtomic.store (driftAverage * 1.0e6, std::memory_order_relaxed);

    return true;
}
