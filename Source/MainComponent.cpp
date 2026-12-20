// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "MainComponent.h"

//==============================================================================
class MainComponent::PluginWindow : public juce::DocumentWindow
{
public:
    PluginWindow (juce::AudioPluginInstance& instance,
                  juce::AudioProcessorGraph::NodeID nodeIDToUse,
                  MainComponent& ownerToUse)
        : DocumentWindow (instance.getName(),
                          ownerToUse.getLookAndFeel().findColour (juce::ResizableWindow::backgroundColourId),
                          DocumentWindow::closeButton),
          owner (ownerToUse),
          nodeID (nodeIDToUse)
    {
        setUsingNativeTitleBar (true);

        if (auto* editor = instance.createEditorIfNeeded())
            setContentOwned (editor, true);
        else
            setContentOwned (new juce::GenericAudioProcessorEditor (instance), true);

        setResizable (true, false);
        centreAroundComponent (&owner, getWidth(), getHeight());
        setVisible (true);
        toFront (true);
    }

    void closeButtonPressed() override
    {
        owner.editorWindows.removeObject (this); // deletes this
    }

    MainComponent& owner;
    const juce::AudioProcessorGraph::NodeID nodeID;
};

//==============================================================================
MainComponent::MainComponent (AudioEngine& engineToUse, [[maybe_unused]] bool ownsAutostart)
    : engine (engineToUse),
      inputSelector (engineToUse.inputDeviceManager,
                     1, 2,     // input channels: mono mic up to stereo
                     0, 0,     // no outputs on the mic-side manager
                     false, false,
                     true, false),
      outputSelector (engineToUse.outputDeviceManager,
                      0, 0,     // no inputs on the cable-side manager
                      2, 2,     // the cable is stereo
                      false, false,
                      true, false),
      monitorSelector (engineToUse.monitorDeviceManager,
                       0, 0,    // no inputs on the monitor manager
                       2, 2,    // stereo monitor output
                       false, false,
                       true, false)
{
    engine.onChainChanged = [this]
    {
        chainList.updateContent();
        chainList.repaint();
        updateButtons();
    };

    engine.onPluginRemoved = [this] (juce::AudioProcessorGraph::NodeID nodeID)
    {
        closeEditorsForNode (nodeID);
    };

    chainHeading.setText ("Plugin chain (mic -> top to bottom -> cable)", juce::dontSendNotification);
    inputHeading.setText ("Input device (your mic)", juce::dontSendNotification);
    outputHeading.setText ("Output device (CABLE Input)", juce::dontSendNotification);
    monitorHeading.setText ("Monitor output (headphones)", juce::dontSendNotification);

    for (auto* label : { &chainHeading, &inputHeading, &outputHeading, &monitorHeading })
        label->setFont (juce::Font (juce::FontOptions (15.0f)));

    addAndMakeVisible (chainHeading);
    addAndMakeVisible (chainList);
    addAndMakeVisible (autostartToggle);
    addAndMakeVisible (idleSleepToggle);
    addAndMakeVisible (idleStatusLabel);
    addAndMakeVisible (statusLabel);
    addAndMakeVisible (warningLabel);
    addAndMakeVisible (monitoringToggle);

    // Headings first, so a selector's blank margin sits over its heading rather
    // than the heading's box over the selector's first row.
    for (auto* heading : { &inputHeading, &outputHeading, &monitorHeading })
        deviceColumn.addAndMakeVisible (*heading);

    for (auto* selector : { &inputSelector, &outputSelector, &monitorSelector })
        deviceColumn.addAndMakeVisible (*selector);

    deviceColumn.onChildResized = [this] { layoutDeviceColumn(); };
    deviceViewport.setViewedComponent (&deviceColumn, false);
    deviceViewport.setScrollBarsShown (true, false);
    addAndMakeVisible (deviceViewport);
    addAndMakeVisible (monitorVolumeSlider);
    addAndMakeVisible (monitorHint);

    monitoringToggle.setToggleState (engine.isMonitoringEnabled(), juce::dontSendNotification);
    monitoringToggle.onClick = [this]
    {
        engine.setMonitoringEnabled (monitoringToggle.getToggleState());
    };

    monitorVolumeSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    monitorVolumeSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 64, 22);
    monitorVolumeSlider.setRange (0.0, 1.0, 0.01);
    monitorVolumeSlider.setValue (engine.getMonitorGain(), juce::dontSendNotification);
    monitorVolumeSlider.onValueChange = [this]
    {
        engine.setMonitorGain ((float) monitorVolumeSlider.getValue());
    };

    monitorHint.setText ("Monitor volume - use headphones; monitoring to speakers can feed back into the mic.",
                         juce::dontSendNotification);
    monitorHint.setFont (juce::Font (juce::FontOptions (12.0f)));
    monitorHint.setColour (juce::Label::textColourId, juce::Colours::grey);

    addAndMakeVisible (monitorWarningLabel);
    monitorWarningLabel.setJustificationType (juce::Justification::centredLeft);
    monitorWarningLabel.setColour (juce::Label::textColourId, juce::Colours::orangered);

    for (auto* button : { &addButton, &removeButton, &upButton, &downButton, &editorButton,
                          &managerButton, &bypassButton, &exportButton, &importButton })
        addAndMakeVisible (*button);

    addButton.onClick     = [this] { showAddPluginMenu(); };
    removeButton.onClick  = [this] { engine.removePlugin (chainList.getSelectedRow()); };
    editorButton.onClick  = [this] { openEditorForRow (chainList.getSelectedRow()); };
    managerButton.onClick = [this] { showPluginManager(); };
    exportButton.onClick  = [this] { showExportMenu(); };
    importButton.onClick  = [this] { importProfile(); };

    bypassButton.onClick = [this]
    {
        auto row = chainList.getSelectedRow();
        engine.setSlotBypassed (row, ! engine.isSlotBypassed (row));
    };

    upButton.onClick = [this]
    {
        auto row = chainList.getSelectedRow();
        engine.movePlugin (row, -1);
        chainList.selectRow (juce::jmax (0, row - 1));
    };

    downButton.onClick = [this]
    {
        auto row = chainList.getSelectedRow();
        engine.movePlugin (row, 1);
        chainList.selectRow (juce::jmin (engine.getNumPlugins() - 1, row + 1));
    };

    statusLabel.setJustificationType (juce::Justification::centredLeft);
    warningLabel.setJustificationType (juce::Justification::centredLeft);
    warningLabel.setColour (juce::Label::textColourId, juce::Colours::orange);

    // While no program is recording the cable's other end, this window is
    // closed and monitoring is off, nobody can hear the chain: the engine
    // closes the mic and the cable and uses no CPU, and opens them again the
    // moment a program starts recording. The line under the toggle says which
    // of those is true right now (AudioEngine::getIdleStatusText).
    idleSleepToggle.setToggleState (engine.isIdleSleepEnabled(), juce::dontSendNotification);
    idleSleepToggle.onClick = [this]
    {
        engine.setIdleSleepEnabled (idleSleepToggle.getToggleState());
    };

    idleStatusLabel.setFont (juce::Font (juce::FontOptions (12.0f)));
    idleStatusLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
    idleStatusLabel.setJustificationType (juce::Justification::centredLeft);
    idleStatusLabel.setMinimumHorizontalScale (0.7f);

#if JUCE_WINDOWS
    if (ownsAutostart)
    {
        const juce::String runKey ("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\\MicHost");
        const auto runValue = "\""
            + juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName()
            + "\" --minimized";

        auto autostartEnabled = juce::WindowsRegistry::valueExists (runKey);

        // Self-heal a stale entry (exe moved/rebuilt elsewhere), otherwise the
        // toggle shows enabled while Windows silently fails to launch it at login.
        if (autostartEnabled && juce::WindowsRegistry::getValue (runKey) != runValue)
            juce::WindowsRegistry::setValue (runKey, runValue);

        autostartToggle.setToggleState (autostartEnabled, juce::dontSendNotification);

        autostartToggle.onClick = [this, runKey, runValue]
        {
            if (autostartToggle.getToggleState())
                juce::WindowsRegistry::setValue (runKey, runValue);
            else
                juce::WindowsRegistry::deleteValue (runKey);
        };
    }
    else
    {
        // Started with --data-dir=: the entry is the ordinary instance's.
        autostartToggle.setEnabled (false);
    }
#else
    autostartToggle.setEnabled (false);
#endif

    chainList.setRowHeight (26);
    updateButtons();
    startTimerHz (2);
    setSize (1000, 780);

    // A click inside a device selector (or keyboard focus inside one, for
    // keyboard-driven and slow dropdown picks) marks the next device change
    // as user-chosen; the watchdog must never adopt a fallback as intent.
    inputSelector.addMouseListener (this, true);
    outputSelector.addMouseListener (this, true);

    engine.selectorHasFocus = [this]
    {
        auto* focused = juce::Component::getCurrentlyFocusedComponent();

        return focused != nullptr
            && (focused == &inputSelector  || inputSelector.isParentOf (focused)
             || focused == &outputSelector || outputSelector.isParentOf (focused));
    };
}

MainComponent::~MainComponent()
{
    engine.onChainChanged = nullptr;
    engine.onPluginRemoved = nullptr;
    engine.selectorHasFocus = nullptr;

    // The timer must be dead before the FileChooser goes: ~FileChooser pumps the
    // system message queue while it waits for the native dialog thread, and
    // juce::Timer's own destructor does not run until after this body.
    stopTimer();
    fileChooser.reset();

    // The Manage Plugins dialog references the engine's format manager and
    // plugin list; it must die before the engine does (MainWindow is destroyed
    // before AudioEngine::shutdown in the app's shutdown sequence).
    profileReportDialog.deleteAndZero();
    pluginManagerDialog.deleteAndZero();
    editorWindows.clear();
}

void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (getLookAndFeel().findColour (juce::ResizableWindow::backgroundColourId));
}

void MainComponent::mouseDown (const juce::MouseEvent& event)
{
    for (auto* selector : { &inputSelector, &outputSelector })
        if (event.eventComponent == selector || selector->isParentOf (event.eventComponent))
            engine.noteUserDeviceInteraction();
}

void MainComponent::resized()
{
    auto area = getLocalBounds().reduced (10);

    auto bottom = area.removeFromBottom (66);
    monitorWarningLabel.setBounds (bottom.removeFromTop (22));
    warningLabel.setBounds (bottom.removeFromTop (22));
    statusLabel.setBounds (bottom);

    auto left = area.removeFromLeft (area.getWidth() / 2);

    chainHeading.setBounds (left.removeFromTop (24));

    auto controls = left.removeFromBottom (180);
    auto row1 = controls.removeFromTop (32);
    addButton.setBounds (row1.removeFromLeft (row1.getWidth() / 3).reduced (2));
    removeButton.setBounds (row1.removeFromLeft (row1.getWidth() / 2).reduced (2));
    editorButton.setBounds (row1.reduced (2));

    auto row2 = controls.removeFromTop (32);
    upButton.setBounds (row2.removeFromLeft (row2.getWidth() / 3).reduced (2));
    downButton.setBounds (row2.removeFromLeft (row2.getWidth() / 2).reduced (2));
    managerButton.setBounds (row2.reduced (2));

    auto row3 = controls.removeFromTop (32);
    bypassButton.setBounds (row3.removeFromLeft (row3.getWidth() / 3).reduced (2));
    exportButton.setBounds (row3.removeFromLeft (row3.getWidth() / 2).reduced (2));
    importButton.setBounds (row3.reduced (2));

    autostartToggle.setBounds (controls.removeFromTop (30).reduced (2));
    idleSleepToggle.setBounds (controls.removeFromTop (28).reduced (2));
    idleStatusLabel.setBounds (controls.removeFromTop (20).withTrimmedLeft (28));

    chainList.setBounds (left.reduced (2, 4));

    // Monitor controls sit in a fixed strip at the bottom of the right column;
    // the three device sections take the rest, and scroll if it is not enough.
    auto monitorControls = area.removeFromBottom (86);
    monitoringToggle.setBounds (monitorControls.removeFromTop (28).reduced (2));
    monitorVolumeSlider.setBounds (monitorControls.removeFromTop (30).reduced (2));
    monitorHint.setBounds (monitorControls.reduced (2));

    deviceViewport.setBounds (area);
    layoutDeviceColumn();
}

void MainComponent::layoutDeviceColumn()
{
    // Giving a selector its bounds makes it lay itself out and set its own
    // height, which comes straight back here through DeviceColumn.
    if (layingOutDeviceColumn)
        return;

    const juce::ScopedValueSetter<bool> scope (layingOutDeviceColumn, true);

    // The scrollbar's width is always left free, so that its appearing cannot
    // change the layout that made it appear.
    const int width = juce::jmax (0, deviceViewport.getWidth() - deviceViewport.getScrollBarThickness());
    int y = 0;

    const auto place = [&] (juce::Label& heading, juce::AudioDeviceSelectorComponent& selector)
    {
        heading.setBounds (0, y, width, 24);

        // The selector draws its first row 15 px down and leaves a row and
        // three quarter-rows blank under its last (see its resized()). Stacked
        // as they come that is 70 px of nothing per section, which does not fit
        // the window, so each is tucked up under its heading and the next
        // heading is moved up into its tail.
        const int rowHeight  = selector.getItemHeight();
        const int blankAbove = 15;
        const int blankBelow = rowHeight + 3 * (rowHeight / 4);

        selector.setBounds (2, heading.getBottom() + 4 - blankAbove, width - 4, selector.getHeight());
        y = selector.getBottom() - blankBelow + 10;    // getBottom() is the height it has just chosen
    };

    place (inputHeading, inputSelector);
    place (outputHeading, outputSelector);
    place (monitorHeading, monitorSelector);

    deviceColumn.setSize (width, y);
}

//==============================================================================
int MainComponent::getNumRows()
{
    return engine.getNumPlugins();
}

void MainComponent::paintListBoxItem (int row, juce::Graphics& g, int width, int height, bool selected)
{
    if (selected)
        g.fillAll (findColour (juce::TextEditor::highlightColourId));

    juce::String text (juce::String (row + 1) + ".  " + engine.getPluginName (row));
    auto missing  = engine.isSlotMissing (row);
    auto bypassed = engine.isSlotBypassed (row);

    if (missing)
        text << "   (missing - plugin not found, settings preserved)";
    else if (bypassed)
        text << "   (disabled)";

    if (auto* instance = engine.getPluginInstance (row))
    {
        auto latency = instance->getLatencySamples();

        if (latency > 0)
            text << "   (+" << juce::String (latency * 1000.0 / engine.getCurrentSampleRate(), 1) << " ms)";
    }

    auto colour = findColour (juce::ListBox::textColourId);
    g.setColour ((missing || bypassed) ? colour.withAlpha (0.5f) : colour);
    g.drawText (text, 8, 0, width - 12, height, juce::Justification::centredLeft);
}

void MainComponent::listBoxItemDoubleClicked (int row, const juce::MouseEvent&)
{
    // A missing slot has no editor to open, and re-finding its plugin is the only
    // thing anyone wants from it.
    if (engine.isSlotMissing (row))
        relinkRow (row);
    else
        openEditorForRow (row);
}

void MainComponent::selectedRowsChanged (int)
{
    updateButtons();
}

//==============================================================================
void MainComponent::timerCallback()
{
    juce::String status, warning;
    double inRate = 0.0, outRate = 0.0;

    auto* inputDevice  = engine.inputDeviceManager.getCurrentAudioDevice();
    auto* outputDevice = engine.outputDeviceManager.getCurrentAudioDevice();

    if (inputDevice != nullptr)
        inRate = inputDevice->getCurrentSampleRate();

    if (outputDevice != nullptr)
        outRate = outputDevice->getCurrentSampleRate();

    if (engine.isAsleep())
    {
        // Only ever seen for the moment between this window appearing and the
        // devices reopening for it.
        status = "Asleep - both devices are closed. Waking...";
    }
    else if (inputDevice == nullptr || outputDevice == nullptr)
    {
        status = juce::String (inputDevice == nullptr ? "No input device" : "No output device")
               + " open - pick devices on the right.";
    }
    else if (outRate <= 0.0)
    {
        status = "Output device is reporting an invalid sample rate - reopening...";
    }
    else
    {
        auto buffer = outputDevice->getCurrentBufferSizeSamples();
        auto pluginLatency = engine.getTotalPluginLatencySamples();
        auto& bridge = engine.getBridge();

        status << juce::String (outRate / 1000.0, 1) << " kHz, "
               << buffer << " samples ("
               << juce::String (buffer * 1000.0 / outRate, 1) << " ms buffer)"
               << "   |   latency: bridge " << juce::String (bridge.getBridgeLatencySamples() * 1000.0 / outRate, 1)
               << " ms + plugins " << juce::String (pluginLatency * 1000.0 / outRate, 1) << " ms"
               << "   |   CPU " << juce::String (engine.outputDeviceManager.getCpuUsage() * 100.0, 1) << "%"
               << "   |   xruns " << engine.getCumulativeXRuns();

        if (bridge.isRunning())
            status << "   |   fill " << bridge.getRingFill() << "/" << bridge.getRingTarget()
                   << ", drift " << juce::String (bridge.getDriftPpm(), 1) << " ppm"
                   << ", under/over " << bridge.getUnderruns() << "/" << bridge.getOverruns();
    }

    if (engine.inputLooksLikeVirtualCable())
        warning = "Warning: the selected INPUT is a virtual-cable endpoint - that loops the cable "
                  "into itself. Select your real microphone instead.";
    else if (engine.inputEqualsOutput())
        warning = "Warning: the INPUT and OUTPUT are the same device - that captures our own "
                  "render output (feedback loop). Pick distinct input/output devices.";
    else if ((inRate > 0.0 && ! juce::exactlyEqual (inRate, 48000.0))
             || (outRate > 0.0 && ! juce::exactlyEqual (outRate, 48000.0)))
        warning = "Warning: running at " + juce::String (inRate / 1000.0, 1) + "/"
                + juce::String (outRate / 1000.0, 1)
                + " kHz - pin your mic and both CABLE endpoints to 48 kHz in mmsys.cpl "
                  "to avoid hidden resampling (see README).";

    statusLabel.setText (status, juce::dontSendNotification);
    idleStatusLabel.setText (engine.getIdleStatusText(), juce::dontSendNotification);
    idleSleepToggle.setToggleState (engine.isIdleSleepEnabled(), juce::dontSendNotification);
    warningLabel.setText (warning, juce::dontSendNotification);
    monitorWarningLabel.setText (engine.getMonitorWarning(), juce::dontSendNotification);

    // A scan rewrites the plugin list from a pool thread; importing or exporting
    // across it would race that. The dialog being open is the whole scan window.
    const bool managerOpen = pluginManagerDialog != nullptr;
    exportButton.setEnabled (! managerOpen);
    importButton.setEnabled (! managerOpen);

    // "Install it, scan for it, re-link it" is one workflow; closing the scan
    // dialog is where the user already is when the last step becomes possible.
    if (pluginManagerWasOpen && ! managerOpen)
        offerRelinkAfterScan();

    pluginManagerWasOpen = managerOpen;
}

//==============================================================================
void MainComponent::showAddPluginMenu()
{
    // Menu-item id for the native NVIDIA node. Far above any KnownPluginList
    // index (those are 1..N), so getIndexChosenByMenu() never mistakes it.
    constexpr int nvidiaItemId = 0x7FFFFF01;

    auto types = engine.knownPlugins.getTypes();

    juce::PopupMenu menu;

    juce::String nvidiaLabel ("NVIDIA Noise Removal");
    const bool nvidiaAddable = ! engine.hasNoiseSuppression();

    if (! nvidiaAddable)
        nvidiaLabel += "  (already in chain)";
    else if (! engine.isNoiseSuppressionAvailable())
        nvidiaLabel += "  (SDK not installed - adds as pass-through)";

    menu.addItem (nvidiaItemId, nvidiaLabel, nvidiaAddable);
    menu.addSeparator();

    if (types.isEmpty())
        menu.addItem (nvidiaItemId + 1, "No plugins scanned - use \"Manage Plugins...\"", false);
    else
        juce::KnownPluginList::addToMenu (menu, types, juce::KnownPluginList::sortByManufacturer);

    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&addButton),
                        [this, types, nvidiaItemId] (int result)
                        {
                            if (result == 0)
                                return;

                            if (result == nvidiaItemId)
                            {
                                juce::String error;

                                if (! engine.addNoiseSuppression (error))
                                    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                                                                            "Could not add NVIDIA Noise Removal", error);
                                return;
                            }

                            auto index = juce::KnownPluginList::getIndexChosenByMenu (types, result);

                            if (index < 0)
                                return;

                            juce::String error;

                            if (! engine.addPlugin (types.getReference (index), error))
                                juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                                                                        "Could not load plugin", error);
                        });
}

void MainComponent::openEditorForRow (int row)
{
    auto* instance = engine.getPluginInstance (row);

    if (instance == nullptr)
        return;

    auto nodeID = engine.getNodeID (row);

    for (auto* window : editorWindows)
    {
        if (window->nodeID == nodeID)
        {
            window->toFront (true);
            return;
        }
    }

    editorWindows.add (new PluginWindow (*instance, nodeID, *this));
}

void MainComponent::closeEditorsForNode (juce::AudioProcessorGraph::NodeID nodeID)
{
    for (int i = editorWindows.size(); --i >= 0;)
        if (editorWindows.getUnchecked (i)->nodeID == nodeID)
            editorWindows.remove (i);
}

void MainComponent::showPluginManager()
{
    if (pluginManagerDialog != nullptr)
    {
        pluginManagerDialog->toFront (true);
        return;
    }

    auto* list = new juce::PluginListComponent (engine.formatManager,
                                                engine.knownPlugins,
                                                engine.getDeadMansPedalFile(),
                                                &engine.getProperties(),
                                                true);
    list->setSize (680, 450);

    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned (list);
    options.dialogTitle = "Manage Plugins";
    options.dialogBackgroundColour = getLookAndFeel().findColour (juce::ResizableWindow::backgroundColourId);
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = true;
    options.resizable = true;

    pluginManagerDialog = options.launchAsync();
}

//==============================================================================
void MainComponent::showExportMenu()
{
    enum { settingsOnlyId = 1, withBinariesId = 2 };

    juce::PopupMenu menu;
    menu.addItem (settingsOnlyId, "Settings only  (the chain and its settings)");
    menu.addItem (withBinariesId, "Settings + plugin binaries  (a much larger file)");

    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&exportButton),
                        [safeThis = juce::Component::SafePointer<MainComponent> (this)] (int result)
                        {
                            if (safeThis == nullptr || result == 0)
                                return;

                            if (result == settingsOnlyId)
                                safeThis->runExport (false);
                            else
                                safeThis->confirmBundleExport();
                        });
}

void MainComponent::confirmBundleExport()
{
    auto plan = engine.planBundleForCurrentChain();

    if (plan.items.isEmpty())
    {
        juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::InfoIcon,
                                                "Nothing to bundle",
                                                "None of this chain's plugins are files MicHost can copy.");
        return;
    }

    juce::String body;
    body << "This copies " << plan.items.size() << " plugin binaries ("
         << juce::File::descriptionOfSizeInBytes (plan.totalBytes) << ") into the profile:"
         << juce::newLine << juce::newLine;

    for (auto& item : plan.items)
        body << "   " << item.name << "  -  " << item.source.getFullPathName() << juce::newLine;

    if (! plan.skipped.isEmpty())
        body << juce::newLine << "Not included: " << plan.skipped.joinIntoString ("; ") << juce::newLine;

    body << juce::newLine
         << "Three things this cannot fix:" << juce::newLine
         << "  - Most plugin licences forbid passing the binaries on. This notice is" << juce::newLine
         << "    disclosure, not permission - the decision is yours." << juce::newLine
         << "  - Licensed plugins are usually tied to a machine, so a copy may run in" << juce::newLine
         << "    demo mode or refuse to load on the other end." << juce::newLine
         << "  - Only the plugin file is copied, not any presets or data folders" << juce::newLine
         << "    sitting beside it, so some plugins will arrive incomplete.";

    juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                      .withIconType (juce::MessageBoxIconType::WarningIcon)
                                      .withTitle ("Include the plugin binaries?")
                                      .withMessage (body)
                                      .withButton ("Include them")
                                      .withButton ("Cancel")
                                      .withAssociatedComponent (this),
                                  [safeThis = juce::Component::SafePointer<MainComponent> (this)] (int chosen)
                                  {
                                      if (safeThis != nullptr && chosen == 1)
                                          safeThis->runExport (true);
                                  });
}

void MainComponent::runExport (bool includePluginBinaries)
{
    auto suggested = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
                         .getChildFile (juce::String ("MicHost-chain") + michost::profile::kFileSuffix);

    // Never reset the chooser from inside its own callback - overwrite it here,
    // at the start of the next use, instead.
    fileChooser = std::make_unique<juce::FileChooser> ("Export MicHost profile", suggested,
                                                       michost::profile::kFileWildcard);

    fileChooser->launchAsync (juce::FileBrowserComponent::saveMode
                                  | juce::FileBrowserComponent::canSelectFiles
                                  | juce::FileBrowserComponent::warnAboutOverwriting,
                              [safeThis = juce::Component::SafePointer<MainComponent> (this),
                               includePluginBinaries]
                              (const juce::FileChooser& chooser)
                              {
                                  if (safeThis == nullptr)
                                      return;

                                  auto destination = chooser.getResult();

                                  if (destination == juce::File())
                                      return;   // cancelled

                                  if (destination.getFileExtension().isEmpty())
                                      destination = destination.withFileExtension (michost::profile::kFileSuffix);

                                  auto result = safeThis->engine.exportProfile (destination, includePluginBinaries);

                                  if (! result.wasOk())
                                  {
                                      juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                                                                              "Could not export the profile",
                                                                              result.getErrorMessage());
                                      return;
                                  }

                                  juce::StringArray lines;
                                  lines.add ("Saved to " + destination.getFullPathName());
                                  lines.add ("");
                                  lines.add ("It carries the chain, each plugin's settings, your plugin");
                                  lines.add ("search folders and the monitor preferences - but no device");
                                  lines.add ("selections, so importing it cannot change anyone's mic.");
                                  lines.add ("");
                                  lines.add ("Whoever imports it needs these plugins installed:");

                                  auto payloadChain = safeThis->engine.exportedChainSummary();
                                  for (auto& line : payloadChain)
                                      lines.add ("   " + line);

                                  safeThis->showProfileReport ("Profile exported", lines);
                              });
}

void MainComponent::importProfile()
{
    fileChooser = std::make_unique<juce::FileChooser> ("Import MicHost profile",
                                                       juce::File::getSpecialLocation (juce::File::userDocumentsDirectory),
                                                       michost::profile::kFileWildcard);

    fileChooser->launchAsync (juce::FileBrowserComponent::openMode
                                  | juce::FileBrowserComponent::canSelectFiles,
                              [safeThis = juce::Component::SafePointer<MainComponent> (this)]
                              (const juce::FileChooser& chooser)
                              {
                                  if (safeThis == nullptr)
                                      return;

                                  auto source = chooser.getResult();

                                  if (source == juce::File())
                                      return;   // cancelled

                                  safeThis->confirmAndImport (source);
                              });
}

void MainComponent::confirmAndImport (const juce::File& source)
{
    // Work out what the import WOULD do before anything is torn down, so the
    // user is answering a real question rather than a hypothetical one.
    AudioEngine::ProfilePreview preview;
    auto parsed = engine.previewProfile (source, preview);

    if (! parsed.wasOk())
    {
        juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                                                "Could not read that profile", parsed.getErrorMessage());
        return;
    }

    juce::String body;
    body << source.getFileName();

    if (preview.writtenByAppVersion.isNotEmpty())
        body << "  -  written by MicHost " << preview.writtenByAppVersion;

    if (preview.createdOn.isNotEmpty())
        body << " on " << preview.createdOn;

    body << juce::newLine << juce::newLine
         << preview.slots << " slots:  " << preview.willLoad << " load here, "
         << preview.willRelink << " need re-linking, " << preview.willMiss << " missing"
         << juce::newLine << juce::newLine
         << preview.lines.joinIntoString ("\n")
         << juce::newLine << juce::newLine;

    if (preview.slots == 0)
        body << "This profile has an EMPTY chain: importing it removes all "
             << engine.getNumPlugins() << " of your plugins." << juce::newLine;
    else
        body << "Your current " << engine.getNumPlugins()
             << "-plugin chain will be replaced." << juce::newLine;

    body << "A backup of it is saved first, and importing that backup undoes this."
         << juce::newLine << juce::newLine
         << "Your microphone, cable and monitor devices are not touched.";

    juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                      .withIconType (juce::MessageBoxIconType::QuestionIcon)
                                      .withTitle ("Import this profile?")
                                      .withMessage (body)
                                      .withButton ("Import")
                                      .withButton ("Cancel")
                                      .withAssociatedComponent (this),
                                  [safeThis = juce::Component::SafePointer<MainComponent> (this), source]
                                  (int chosen)
                                  {
                                      if (safeThis == nullptr || chosen != 1)
                                          return;

                                      AudioEngine::ProfileSummary summary;
                                      auto result = safeThis->engine.importProfile (source, summary);

                                      if (! result.wasOk())
                                      {
                                          juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                                                                                  "Could not import that profile",
                                                                                  result.getErrorMessage());
                                          return;
                                      }

                                      safeThis->refreshAfterChainReplaced();

                                      juce::StringArray lines;
                                      lines.add (juce::String (summary.slots) + " slots:  "
                                                 + juce::String (summary.loaded) + " loaded, "
                                                 + juce::String (summary.relinked) + " re-linked, "
                                                 + juce::String (summary.missing) + " missing");
                                      lines.add ("");
                                      lines.addArray (summary.lines);

                                      if (summary.missing > 0)
                                      {
                                          lines.add ("");
                                          lines.add ("Missing plugins keep their slot and their settings. Install them,");
                                          lines.add ("scan with \"Manage Plugins...\", and MicHost will offer to re-link.");
                                      }

                                      safeThis->showProfileReport ("Profile imported", lines);
                                  });
}

void MainComponent::refreshAfterChainReplaced()
{
    // updateContent() alone would leave the old selection behind, with buttons
    // enabled against a row that no longer exists.
    chainList.deselectAllRows();
    chainList.updateContent();
    chainList.repaint();
    updateButtons();
}

void MainComponent::showProfileReport (const juce::String& title, const juce::StringArray& lines)
{
    if (profileReportDialog != nullptr)
        profileReportDialog.deleteAndZero();

    auto* text = new juce::TextEditor();
    text->setMultiLine (true, false);
    text->setReadOnly (true);
    text->setScrollbarsShown (true);
    text->setCaretVisible (false);
    text->setFont (juce::Font (juce::FontOptions (juce::Font::getDefaultMonospacedFontName(), 13.0f,
                                                  juce::Font::plain)));
    text->setText (lines.joinIntoString ("\n"), false);
    text->setSize (720, 420);

    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned (text);
    options.dialogTitle = title;
    options.dialogBackgroundColour = getLookAndFeel().findColour (juce::ResizableWindow::backgroundColourId);
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = true;
    options.resizable = true;

    profileReportDialog = options.launchAsync();
}

void MainComponent::offerRelinkAfterScan()
{
    const auto missing = engine.getNumMissingSlots();

    if (missing <= 0)
        return;

    juce::AlertWindow::showAsync (juce::MessageBoxOptions()
                                      .withIconType (juce::MessageBoxIconType::QuestionIcon)
                                      .withTitle ("Re-link missing plugins?")
                                      .withMessage (juce::String (missing) + " slot(s) in your chain are still "
                                                    "waiting for their plugin.\n\nLook for them again now?")
                                      .withButton ("Re-link")
                                      .withButton ("Not now")
                                      .withAssociatedComponent (this),
                                  [safeThis = juce::Component::SafePointer<MainComponent> (this)] (int chosen)
                                  {
                                      if (safeThis == nullptr || chosen != 1)
                                          return;

                                      AudioEngine::ProfileSummary summary;
                                      const auto recovered = safeThis->engine.relinkMissingSlots (summary);

                                      safeThis->refreshAfterChainReplaced();

                                      juce::StringArray lines;
                                      lines.add (juce::String (recovered) + " of " + juce::String (summary.slots)
                                                 + " missing slot(s) came back with their settings.");
                                      lines.add ("");
                                      lines.addArray (summary.lines);

                                      safeThis->showProfileReport ("Re-link", lines);
                                  });
}

void MainComponent::relinkRow (int row)
{
    juce::String detail;

    if (engine.relinkSlot (row, detail))
    {
        refreshAfterChainReplaced();
        chainList.selectRow (row);
        return;
    }

    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::InfoIcon,
                                            "Still missing",
                                            "MicHost could not find this plugin:\n\n" + detail
                                            + "\n\nInstall it, then scan for it with \"Manage Plugins...\".");
}

void MainComponent::updateButtons()
{
    auto row = chainList.getSelectedRow();
    auto haveSelection = juce::isPositiveAndBelow (row, engine.getNumPlugins());

    removeButton.setEnabled (haveSelection);
    editorButton.setEnabled (haveSelection && engine.getPluginInstance (row) != nullptr);
    upButton.setEnabled (haveSelection && row > 0);
    downButton.setEnabled (haveSelection && row < engine.getNumPlugins() - 1);

    // A missing slot has no live node to disable/enable; otherwise the button
    // label tracks the selected row's current state.
    auto canBypass = haveSelection && engine.getPluginInstance (row) != nullptr;
    bypassButton.setEnabled (canBypass);
    bypassButton.setButtonText (canBypass && engine.isSlotBypassed (row) ? "Enable" : "Disable");
}
