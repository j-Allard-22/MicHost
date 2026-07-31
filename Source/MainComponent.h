// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>
#include "AudioEngine.h"

class MainComponent : public juce::Component,
                      private juce::ListBoxModel,
                      private juce::Timer
{
public:
    explicit MainComponent (AudioEngine& engineToUse);
    ~MainComponent() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;

private:
    // ListBoxModel
    int getNumRows() override;
    void paintListBoxItem (int row, juce::Graphics& g, int width, int height, bool selected) override;
    void listBoxItemDoubleClicked (int row, const juce::MouseEvent&) override;
    void selectedRowsChanged (int) override;

    void timerCallback() override;

    void showAddPluginMenu();
    void openEditorForRow (int row);
    void closeEditorsForNode (juce::AudioProcessorGraph::NodeID nodeID);
    void showPluginManager();
    void updateButtons();

    void showExportMenu();
    void confirmBundleExport();
    void runExport (bool includePluginBinaries);
    void importProfile();
    void confirmAndImport (const juce::File& source);
    void refreshAfterChainReplaced();
    void showProfileReport (const juce::String& title, const juce::StringArray& lines);
    void offerRelinkAfterScan();
    void relinkRow (int row);

    class PluginWindow;

    AudioEngine& engine;

    juce::ListBox chainList { "chain", this };
    juce::TextButton addButton { "Add..." }, removeButton { "Remove" },
                     upButton { "Move Up" }, downButton { "Move Down" },
                     editorButton { "Open Editor" }, managerButton { "Manage Plugins..." },
                     bypassButton { "Disable" },
                     exportButton { "Export Profile..." }, importButton { "Import Profile..." };
    juce::AudioDeviceSelectorComponent inputSelector, outputSelector, monitorSelector;
    juce::ToggleButton autostartToggle { "Start with Windows (minimised to tray)" };
    juce::ToggleButton monitoringToggle { "Enable monitoring" };
    juce::Slider monitorVolumeSlider;
    juce::Label chainHeading, inputHeading, outputHeading, statusLabel, warningLabel;
    juce::Label monitorHeading, monitorHint;
    // Its own line, not a slot in the warningLabel priority chain: a misrouted
    // monitor can corrupt the MAIN feed and must never be masked by another warning.
    juce::Label monitorWarningLabel;

    juce::OwnedArray<PluginWindow> editorWindows;
    juce::Component::SafePointer<juce::DialogWindow> pluginManagerDialog;
    juce::Component::SafePointer<juce::DialogWindow> profileReportDialog;

    // Must outlive its own launchAsync callback, so it cannot be a local. Its
    // destructor pumps the system message queue - see ~MainComponent.
    std::unique_ptr<juce::FileChooser> fileChooser;

    // Lets timerCallback() notice the Manage Plugins dialog closing, which is
    // when a user who just installed a missing plugin wants it re-linked.
    bool pluginManagerWasOpen = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};
