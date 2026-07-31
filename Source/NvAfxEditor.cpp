// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "NvAfxEditor.h"

NvAfxEditor::NvAfxEditor (NvAfxDenoiserProcessor& p)
    : juce::AudioProcessorEditor (p), proc (p)
{
    addAndMakeVisible (enabledButton);

    effectLabel.setJustificationType (juce::Justification::centredLeft);
    addAndMakeVisible (effectLabel);
    effectBox.addItemList (proc.getEffectParam().choices, 1);
    addAndMakeVisible (effectBox);

    intensityLabel.setJustificationType (juce::Justification::centredLeft);
    addAndMakeVisible (intensityLabel);
    intensitySlider.setSliderStyle (juce::Slider::LinearHorizontal);
    intensitySlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 60, 22);
    addAndMakeVisible (intensitySlider);

    statusLabel.setJustificationType (juce::Justification::centredLeft);
    statusLabel.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
    addAndMakeVisible (statusLabel);

    // Bind after the controls exist; attachments push the current parameter
    // value into each control immediately.
    enabledAttachment   = std::make_unique<juce::ButtonParameterAttachment>   (proc.getEnabledParam(),   enabledButton);
    effectAttachment    = std::make_unique<juce::ComboBoxParameterAttachment> (proc.getEffectParam(),    effectBox);
    intensityAttachment = std::make_unique<juce::SliderParameterAttachment>   (proc.getIntensityParam(), intensitySlider);

    setSize (360, 168);
    startTimerHz (4);
    timerCallback(); // paint the initial status without waiting a tick
}

NvAfxEditor::~NvAfxEditor()
{
    stopTimer();
}

void NvAfxEditor::paint (juce::Graphics& g)
{
    g.fillAll (getLookAndFeel().findColour (juce::ResizableWindow::backgroundColourId));
}

void NvAfxEditor::resized()
{
    auto area = getLocalBounds().reduced (12);

    enabledButton.setBounds (area.removeFromTop (28));
    area.removeFromTop (8);

    auto effectRow = area.removeFromTop (28);
    effectLabel.setBounds (effectRow.removeFromLeft (80));
    effectBox.setBounds (effectRow);
    area.removeFromTop (8);

    auto intensityRow = area.removeFromTop (28);
    intensityLabel.setBounds (intensityRow.removeFromLeft (80));
    intensitySlider.setBounds (intensityRow);
    area.removeFromTop (8);

    statusLabel.setBounds (area.removeFromTop (24));
}

void NvAfxEditor::timerCallback()
{
    statusLabel.setText ("Status: " + proc.getStatusText(), juce::dontSendNotification);

    const auto colour = [s = proc.getStatus()]
    {
        switch (s)
        {
            case NvAfxDenoiserProcessor::Status::ready:           return juce::Colours::lightgreen;
            case NvAfxDenoiserProcessor::Status::loading:         return juce::Colours::khaki;
            case NvAfxDenoiserProcessor::Status::failed:
            case NvAfxDenoiserProcessor::Status::unavailable:     return juce::Colours::lightcoral;
            case NvAfxDenoiserProcessor::Status::wrongSampleRate: return juce::Colours::orange;
            case NvAfxDenoiserProcessor::Status::bypassed:        return juce::Colours::lightgrey;
        }
        return juce::Colours::lightgrey;
    }();

    statusLabel.setColour (juce::Label::textColourId, colour);

    // Intensity changes force a model reload, so disable the slider while a
    // (re)build is in flight to make the reinit cost visible.
    intensitySlider.setEnabled (proc.getStatus() != NvAfxDenoiserProcessor::Status::loading);
}
