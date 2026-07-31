// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include <JuceHeader.h>
#include <iostream>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #define WIN32_LEAN_AND_MEAN
 #include <windows.h>
#endif

#include "AudioEngine.h"
#include "MainComponent.h"
#include "PluginScanning.h"
#include "NvAfxLoader.h"

//==============================================================================
class MainWindow : public juce::DocumentWindow
{
public:
    MainWindow (const juce::String& name, AudioEngine& engineToUse, bool startVisible)
        : DocumentWindow (name,
                          juce::Desktop::getInstance().getDefaultLookAndFeel()
                              .findColour (juce::ResizableWindow::backgroundColourId),
                          DocumentWindow::allButtons),
          engine (engineToUse)
    {
        setUsingNativeTitleBar (true);
        setContentOwned (new MainComponent (engine), true);
        setResizable (true, true);
        centreWithSize (getWidth(), getHeight());

        // With --minimized the window must never become visible, or it
        // flashes on screen at every login before the tray hides it.
        if (startVisible)
            setVisible (true);
    }

    // Hide to tray instead of quitting; the tray menu owns the real quit.
    // Hiding is also a natural flush point for any pending plugin tweaks.
    void closeButtonPressed() override
    {
        setVisible (false);
        engine.saveState();
    }

private:
    AudioEngine& engine;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainWindow)
};

//==============================================================================
class TrayIcon : public juce::SystemTrayIconComponent,
                 private juce::Timer
{
public:
    TrayIcon (juce::DocumentWindow& windowToControl, AudioEngine& engineToUse)
        : window (windowToControl), engine (engineToUse)
    {
        refresh (true);
        startTimer (1000);
    }

    void mouseDown (const juce::MouseEvent& event) override
    {
        if (event.mods.isPopupMenu())
        {
            juce::PopupMenu menu;
            menu.addItem ("Show MicHost", [this] { showWindow(); });
            menu.addItem ("About MicHost...", []
            {
                juce::AlertWindow::showMessageBoxAsync (
                    juce::MessageBoxIconType::InfoIcon,
                    "MicHost " + juce::JUCEApplication::getInstance()->getApplicationVersion(),
                    "A minimal mic -> VST chain -> virtual cable host.\n\n"
                    "Free software under the GNU AGPLv3; built on JUCE.\n"
                    "Provided WITHOUT ANY WARRANTY.\n\n"
                    "Corresponding source (AGPLv3):\n"
                    "https://github.com/j-Allard-22/MicHost");
            });
            menu.addSeparator();
            menu.addItem ("Quit", [] { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
            menu.showMenuAsync (juce::PopupMenu::Options()); // pops at the mouse position
        }
        else
        {
            showWindow();
        }
    }

private:
    void timerCallback() override
    {
        refresh (false);
    }

    // The tray is the only always-visible surface, so it carries the health
    // signal: green = processing on the chosen devices, amber = running but
    // wrong device/rate/feedback, red = no device open.
    void refresh (bool force)
    {
        auto health = engine.getHealth();
        auto tooltip = engine.getHealthText();

        if (force || health != lastHealth)
        {
            auto colour = health == AudioEngine::Health::ok       ? juce::Colours::mediumseagreen
                        : health == AudioEngine::Health::degraded ? juce::Colours::orange
                                                                  : juce::Colours::indianred;

            juce::Image icon (juce::Image::ARGB, 64, 64, true);

            {
                juce::Graphics g (icon);
                g.setColour (colour);
                g.fillEllipse (4.0f, 4.0f, 56.0f, 56.0f);
                g.setColour (juce::Colours::black);
                g.setFont (juce::Font (juce::FontOptions (40.0f)));
                g.drawText ("M", icon.getBounds(), juce::Justification::centred);
            }

            setIconImage (icon, icon);
            lastHealth = health;
        }

        if (force || tooltip != lastTooltip)
        {
            setIconTooltip (tooltip.substring (0, 120)); // Windows tray tooltip limit
            lastTooltip = tooltip;
        }
    }

    void showWindow()
    {
        window.setVisible (true);
        window.toFront (true);
    }

    juce::DocumentWindow& window;
    AudioEngine& engine;
    AudioEngine::Health lastHealth = AudioEngine::Health::noDevice;
    juce::String lastTooltip;
};

//==============================================================================
class MicHostApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override    { return "MicHost"; }
    const juce::String getApplicationVersion() override { return MICHOST_VERSION; } // single-sourced from CMake project VERSION
    // Single instance for the tray app, but the secondary processes must be
    // allowed through (otherwise JUCE forwards their command line to the running
    // instance and they exit silently): the --list-devices and --nvafx-selftest
    // diagnostics, and the plugin-scanner worker this exe respawns as.
    bool moreThanOneInstanceAllowed() override
    {
        return getCommandLineParameters().contains ("--list-devices")
            || getCommandLineParameters().contains ("--nvafx-selftest")
            || getCommandLineParameters().contains ("--" + juce::String (scannerProcessUID) + ":");
    }

    void initialise (const juce::String& commandLine) override
    {
        // Scanner-worker check must come first: a worker instance must never
        // create the properties file, engine, window, tray icon or logger.
        auto scannerSubprocess = std::make_unique<PluginScannerSubprocess>();

        if (scannerSubprocess->initialiseFromCommandLine (commandLine, scannerProcessUID))
        {
            storedScannerSubprocess = std::move (scannerSubprocess);
            return;
        }

        scannerSubprocess = nullptr;

        // A worker whose pipe never connected must not fall through and boot
        // a second full tray instance (it bypasses the single-instance gate).
        if (commandLine.contains ("--" + juce::String (scannerProcessUID) + ":"))
        {
            setApplicationReturnValue (1);
            quit();
            return;
        }

        if (commandLine.contains ("--list-devices"))
        {
            listDevicesAndQuit();
            return;
        }

        if (commandLine.contains ("--nvafx-selftest"))
        {
            nvAfxSelfTestAndQuit();
            return;
        }

        fileLogger.reset (juce::FileLogger::createDefaultAppLogger (
            "MicHost", "MicHost.log",
            "MicHost " + getApplicationVersion() + " starting", 128 * 1024));
        juce::Logger::setCurrentLogger (fileLogger.get());
        michost::log ("Launched (command line: \"" + commandLine + "\")");

        juce::PropertiesFile::Options options;
        options.applicationName = "MicHost";
        options.filenameSuffix = ".settings";
        options.folderName = "MicHost";
        options.osxLibrarySubFolder = "Application Support";
        options.millisecondsBeforeSaving = 2000;
        options.storageFormat = juce::PropertiesFile::storeAsXML;
        appProperties.setStorageParameters (options);

        engine = std::make_unique<AudioEngine> (*appProperties.getUserSettings());
        engine->initialise();

        auto startMinimised = commandLine.contains ("--minimized")
                           || commandLine.contains ("--minimised");

        mainWindow = std::make_unique<MainWindow> (getApplicationName(), *engine, ! startMinimised);
        trayIcon = std::make_unique<TrayIcon> (*mainWindow, *engine);
    }

    void shutdown() override
    {
        trayIcon.reset();
        mainWindow.reset();          // closes plugin editor windows before the graph dies

        if (engine != nullptr)
            engine->shutdown();

        engine.reset();
        appProperties.closeFiles();

        if (fileLogger != nullptr)
        {
            michost::log ("Shut down cleanly");
            juce::Logger::setCurrentLogger (nullptr);
            fileLogger.reset();
        }
    }

    void systemRequestedQuit() override
    {
        quit();
    }

    void anotherInstanceStarted (const juce::String& commandLine) override
    {
        michost::log ("Another instance started (\"" + commandLine + "\")");

        // A duplicate autostart launch must not pop the hidden window.
        if (commandLine.contains ("--minimized") || commandLine.contains ("--minimised"))
            return;

        if (mainWindow != nullptr)
        {
            mainWindow->setVisible (true);
            mainWindow->toFront (true);
        }
    }

private:
    // Diagnostic mode: "MicHost --list-devices" writes all capture/render device
    // names to stdout and MicHost-devices.txt, then exits. Lets the pipe be
    // verified without the GUI.
    void listDevicesAndQuit()
    {
#if JUCE_WINDOWS
        // GUI-subsystem app: stdout already works when piped/redirected (the
        // shell passes handles), but prints nothing on an interactive console
        // unless we attach to the parent's console. Only attach when stdout
        // has no valid handle, so the piped case keeps working.
        auto stdoutHandle = GetStdHandle (STD_OUTPUT_HANDLE);

        if (stdoutHandle == nullptr || stdoutHandle == INVALID_HANDLE_VALUE)
        {
            if (AttachConsole (ATTACH_PARENT_PROCESS))
            {
                FILE* reopened = nullptr;
                freopen_s (&reopened, "CONOUT$", "w", stdout);
            }
        }
#endif

        juce::String report;
        juce::AudioDeviceManager manager;

        for (auto* type : manager.getAvailableDeviceTypes())
        {
            type->scanForDevices();

            report << "== " << type->getTypeName() << " ==" << juce::newLine
                   << "-- capture --" << juce::newLine;

            for (auto& name : type->getDeviceNames (true))
                report << "  " << name << juce::newLine;

            report << "-- render --" << juce::newLine;

            for (auto& name : type->getDeviceNames (false))
                report << "  " << name << juce::newLine;
        }

        std::cout << report << std::flush;

        juce::File::getCurrentWorkingDirectory()
            .getChildFile ("MicHost-devices.txt")
            .replaceWithText (report);

        setApplicationReturnValue (0);
        quit();
    }

    // Diagnostic mode: "MicHost --nvafx-selftest" loads the NVIDIA Audio Effects
    // SDK, builds the 48 kHz denoiser (timing the first-load TensorRT engine
    // build), runs one silent 480-sample frame on the GPU, and reports the
    // queried frame size / channel count - an end-to-end check that the SDK,
    // driver and models are wired correctly, without launching the full app
    // (so it needs no audio devices and sidesteps the tray/window). Writes to
    // stdout and MicHost-nvafx-selftest.txt, then exits (0 = PASS, 1 = FAIL).
    void nvAfxSelfTestAndQuit()
    {
#if JUCE_WINDOWS
        auto stdoutHandle = GetStdHandle (STD_OUTPUT_HANDLE);

        if (stdoutHandle == nullptr || stdoutHandle == INVALID_HANDLE_VALUE)
        {
            if (AttachConsole (ATTACH_PARENT_PROCESS))
            {
                FILE* reopened = nullptr;
                freopen_s (&reopened, "CONOUT$", "w", stdout);
            }
        }
#endif

        auto& loader = NvAfxLoader::get();

        juce::String report;
        report << "NVIDIA Audio Effects SDK self-test" << juce::newLine
               << "NVAFX_SDK_DIR : "
               << juce::SystemStats::getEnvironmentVariable ("NVAFX_SDK_DIR", "(not set)") << juce::newLine
               << "SDK status    : " << loader.getStatusMessage() << juce::newLine;

        bool pass = false;

        if (! loader.isAvailable())
        {
            report << juce::newLine
                   << "FAIL: SDK not available. If it is installed, the likeliest cause is that"    << juce::newLine
                   << "      NVAFX_SDK_DIR was set by the installer but this process did not inherit" << juce::newLine
                   << "      it - launch from a new shell or after a reboot."                         << juce::newLine;
        }
        else
        {
            const char* selector = NVAFX_EFFECT_DENOISER;
            const auto  model    = loader.getModelPath (selector);

            report << juce::newLine
                   << "Effect        : " << selector << juce::newLine
                   << "Model         : " << (model.isEmpty() ? juce::String ("MISSING") : model) << juce::newLine;

            NvAFX_Handle handle = nullptr;

            if (model.isNotEmpty()
                && loader.CreateEffect (selector, &handle) == NVAFX_STATUS_SUCCESS
                && handle != nullptr)
            {
                loader.SetString (handle, NVAFX_PARAM_MODEL_PATH, model.toRawUTF8());
                loader.SetU32   (handle, NVAFX_PARAM_INPUT_SAMPLE_RATE,  48000);
                loader.SetU32   (handle, NVAFX_PARAM_OUTPUT_SAMPLE_RATE, 48000);
                loader.SetU32   (handle, NVAFX_PARAM_SAMPLE_RATE,        48000);
                loader.SetFloat (handle, NVAFX_PARAM_INTENSITY_RATIO, 1.0f);

                const auto t0         = juce::Time::getMillisecondCounterHiRes();
                const auto loadStatus = loader.Load (handle);
                const auto loadMs     = juce::Time::getMillisecondCounterHiRes() - t0;

                report << "Load          : " << (loadStatus == NVAFX_STATUS_SUCCESS ? "OK" : "FAILED")
                       << "  (" << juce::String (loadMs, 0) << " ms - first run builds the TensorRT engine)"
                       << juce::newLine;

                if (loadStatus == NVAFX_STATUS_SUCCESS)
                {
                    unsigned frame = 0, channels = 0;
                    loader.GetU32 (handle, NVAFX_PARAM_NUM_SAMPLES_PER_FRAME, &frame);
                    loader.GetU32 (handle, NVAFX_PARAM_NUM_CHANNELS,          &channels);

                    std::vector<float> in  ((size_t) juce::jmax (1u, frame), 0.0f);
                    std::vector<float> out ((size_t) juce::jmax (1u, frame), 0.0f);
                    const float* inPtr[1]  { in.data() };
                    float*       outPtr[1] { out.data() };
                    const auto runStatus = loader.Run (handle, inPtr, outPtr, frame,
                                                       channels == 0 ? 1u : channels);

                    report << "Frame size    : " << (int) frame
                           << (frame == (unsigned) nvafxExpectedFrameSamples
                                   ? "  (expected 480) OK" : "  UNEXPECTED (expected 480)")
                           << juce::newLine
                           << "Channels      : " << (int) channels << juce::newLine
                           << "Run (silence) : " << (runStatus == NVAFX_STATUS_SUCCESS ? "OK" : "FAILED")
                           << juce::newLine;

                    pass = (frame == (unsigned) nvafxExpectedFrameSamples)
                        && runStatus == NVAFX_STATUS_SUCCESS;
                }

                loader.DestroyEffect (handle);
            }
            else
            {
                report << "CreateEffect  : FAILED" << juce::newLine;
            }

            // The other exposed effects: confirm their 48 kHz models exist
            // (no full load, to keep the self-test quick).
            report << juce::newLine << "Other models  :" << juce::newLine;

            for (auto* other : { NVAFX_EFFECT_DEREVERB, NVAFX_EFFECT_DEREVERB_DENOISER })
                report << "  " << juce::String (other).paddedRight (' ', 18)
                       << (loader.getModelPath (other).isNotEmpty() ? "found" : "MISSING") << juce::newLine;
        }

        report << juce::newLine << "RESULT: " << (pass ? "PASS" : "FAIL") << juce::newLine;

        std::cout << report << std::flush;

        juce::File::getCurrentWorkingDirectory()
            .getChildFile ("MicHost-nvafx-selftest.txt")
            .replaceWithText (report);

        setApplicationReturnValue (pass ? 0 : 1);
        quit();
    }

    juce::ApplicationProperties appProperties;
    std::unique_ptr<juce::FileLogger> fileLogger;
    std::unique_ptr<PluginScannerSubprocess> storedScannerSubprocess;
    std::unique_ptr<AudioEngine> engine;
    std::unique_ptr<MainWindow> mainWindow;
    std::unique_ptr<TrayIcon> trayIcon;
};

//==============================================================================
START_JUCE_APPLICATION (MicHostApplication)
