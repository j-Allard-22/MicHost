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
    // ownsAutostart is false for an instance started with --data-dir=: the
    // login autostart entry belongs to the ordinary instance, and a second one
    // run from another folder must neither show it as its own nor "repair" it
    // to point at itself.
    MainComponent (AudioEngine& engineToUse, bool ownsAutostart);
    ~MainComponent() override;

    // A plugin editor can stay on screen after the main window has gone to the
    // tray; the engine must not sleep under it.
    bool hasOpenPluginWindows() const noexcept { return ! editorWindows.isEmpty(); }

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
    void layoutDeviceColumn();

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

    // The three device sections, stacked inside deviceViewport. A JUCE
    // AudioDeviceSelectorComponent sets its own height from the rows it is
    // showing - whatever height it is given - and changes it whenever the device
    // does (a stereo mic adds a channel list, an unset monitor has two rows
    // instead of four). So the sections cannot be given fixed slots: they are
    // stacked at the height each selector reports, and stacked again every time
    // one of them resizes itself.
    struct DeviceColumn : juce::Component
    {
        std::function<void()> onChildResized;

        void childBoundsChanged (juce::Component*) override
        {
            if (onChildResized != nullptr)
                onChildResized();
        }
    };

    AudioEngine& engine;

    juce::ListBox chainList { "chain", this };
    juce::TextButton addButton { "Add..." }, removeButton { "Remove" },
                     upButton { "Move Up" }, downButton { "Move Down" },
                     editorButton { "Open Editor" }, managerButton { "Manage Plugins..." },
                     bypassButton { "Disable" },
                     exportButton { "Export Profile..." }, importButton { "Import Profile..." };
    juce::AudioDeviceSelectorComponent inputSelector, outputSelector, monitorSelector;
    DeviceColumn deviceColumn;          // parent of the selectors and their headings
    juce::Viewport deviceViewport;      // scrolls the column when the window is too short for it
    bool layingOutDeviceColumn = false;
    juce::ToggleButton autostartToggle { "Start with Windows (minimised to tray)" };
    juce::ToggleButton idleSleepToggle { "Sleep while nothing is recording the cable" };
    juce::Label idleStatusLabel;        // what the engine is doing about that, right now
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
