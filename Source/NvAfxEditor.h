// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include "NvAfxDenoiserProcessor.h"

// Small editor for the NVIDIA node: an enable toggle, an effect selector, an
// intensity slider, and a live status line the generic editor can't show
// (Building engine… / SDK unavailable / wrong sample rate / failed). Controls
// bind to the processor's parameters via the RangedAudioParameter attachments,
// so edits flow through the same reinit path as programmatic changes.
class NvAfxEditor : public juce::AudioProcessorEditor,
                    private juce::Timer
{
public:
    explicit NvAfxEditor (NvAfxDenoiserProcessor&);
    ~NvAfxEditor() override;

    void resized() override;
    void paint (juce::Graphics&) override;

private:
    void timerCallback() override;

    NvAfxDenoiserProcessor& proc;

    juce::ToggleButton enabledButton { "Enabled" };
    juce::ComboBox     effectBox;
    juce::Slider       intensitySlider;
    juce::Label        effectLabel { {}, "Effect" };
    juce::Label        intensityLabel { {}, "Intensity" };
    juce::Label        statusLabel;

    std::unique_ptr<juce::ButtonParameterAttachment>   enabledAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> effectAttachment;
    std::unique_ptr<juce::SliderParameterAttachment>   intensityAttachment;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NvAfxEditor)
};
