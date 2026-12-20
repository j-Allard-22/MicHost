// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include <JuceHeader.h>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <vector>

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
#include "NvAfxDenoiserProcessor.h"

//==============================================================================
class MainWindow : public juce::DocumentWindow
{
public:
    MainWindow (const juce::String& name, AudioEngine& engineToUse, bool startVisible, bool ownsAutostart)
        : DocumentWindow (name,
                          juce::Desktop::getInstance().getDefaultLookAndFeel()
                              .findColour (juce::ResizableWindow::backgroundColourId),
                          DocumentWindow::allButtons),
          engine (engineToUse)
    {
        setUsingNativeTitleBar (true);
        setContentOwned (new MainComponent (engine, ownsAutostart), true);
        setResizable (true, true);

        // The engine sleeps while nobody is listening - and someone looking at
        // the chain is listening, as far as it is concerned.
        engine.interfaceIsShowing = [this] { return isShowingToUser(); };

        // Below this the chain list, its buttons and the status lines start to
        // collide; MainComponent's fixed strips are sized in pixels.
        setResizeLimits (760, 560, 16384, 16384);
        centreWithSize (getWidth(), getHeight());

        // With --minimized the window must never become visible, or it
        // flashes on screen at every login before the tray hides it.
        if (startVisible)
            setVisible (true);
        else
            removeFromDesktop();    // see hideToTray()
    }

    ~MainWindow() override
    {
        engine.interfaceIsShowing = nullptr;
    }

    // On screen: this window (not minimised), or a plugin editor - those can
    // outlive it in the tray.
    bool isShowingToUser() const
    {
        if (isOnDesktop() && isVisible() && ! isMinimised())
            return true;

        if (auto* content = dynamic_cast<MainComponent*> (getContentComponent()))
            return content->hasOpenPluginWindows();

        return false;
    }

    void minimisationStateChanged (bool) override
    {
        engine.interfaceVisibilityChanged();
    }

    // Hide to tray instead of quitting; the tray menu owns the real quit.
    // Hiding is also a natural flush point for any pending plugin tweaks.
    void closeButtonPressed() override
    {
        hideToTray();
        engine.saveState();
    }

    // In the tray the window is not merely invisible: it has no native window
    // at all. JUCE 8 runs a highest-priority thread per monitor that wakes on
    // every vertical blank and posts to the message thread, for as long as any
    // native window of ours sits on that monitor - shown or not. On a 279 Hz
    // display that was ~560 wake-ups a second, all day, to repaint nothing.
    // (The tray icon is the other such window: see TrayIcon.)
    void hideToTray()
    {
        if (! isOnDesktop())
            return;

        stateWhenHidden = getWindowStateAsString();   // position, size and maximised-ness
        setVisible (false);
        removeFromDesktop();
        engine.interfaceVisibilityChanged();
    }

    void showFromTray()
    {
        if (! isOnDesktop())
        {
            addToDesktop();

            if (stateWhenHidden.isNotEmpty())
                restoreWindowStateFromString (stateWhenHidden);
        }

        setVisible (true);
        toFront (true);

        // Asleep, this is what wakes the chain. Asynchronous, so the window is
        // drawn first and the half second of opening devices comes after.
        engine.interfaceVisibilityChanged();
    }

private:
    AudioEngine& engine;
    juce::String stateWhenHidden;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainWindow)
};

//==============================================================================
class TrayIcon : public juce::SystemTrayIconComponent,
                 private juce::Timer
{
public:
    TrayIcon (MainWindow& windowToControl, AudioEngine& engineToUse)
        : window (windowToControl), engine (engineToUse)
    {
        // This component is a real (never shown) native window: the tray icon's
        // messages are delivered to it, so it has to exist. Parked where no
        // monitor is, it stops counting as a window on one, and JUCE's
        // per-monitor vblank thread can stop when the main window hides - see
        // MainWindow::hideToTray(). Nothing is ever drawn in it, and the menu
        // opens at the mouse, not here.
        setBounds (-32000, -32000, 1, 1);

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
    // wrong device/rate/feedback, red = no device open, grey-blue = asleep
    // (devices closed on purpose: nothing is recording the cable).
    void refresh (bool force)
    {
        auto health = engine.getHealth();
        auto tooltip = engine.getHealthText();

        if (force || health != lastHealth)
        {
            auto colour = health == AudioEngine::Health::ok       ? juce::Colours::mediumseagreen
                        : health == AudioEngine::Health::degraded ? juce::Colours::orange
                        : health == AudioEngine::Health::asleep   ? juce::Colours::lightsteelblue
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
        window.showFromTray();
    }

    MainWindow& window;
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
    //
    // --data-dir=<folder> is the fourth: an instance with its own settings and
    // log, for trying a build or a chain beside the one that is in use. It is
    // outside the single-instance handshake altogether, and it never touches
    // the login autostart entry (MainComponent).
    bool moreThanOneInstanceAllowed() override
    {
        return getCommandLineParameters().contains ("--list-devices")
            || getCommandLineParameters().contains ("--nvafx-selftest")
            || getCommandLineParameters().contains ("--data-dir=")
            || getCommandLineParameters().contains ("--" + juce::String (scannerProcessUID) + ":");
    }

    // The folder given with --data-dir=, or an invalid File for the normal
    // %APPDATA%\MicHost. Read from the parsed arguments, so a quoted path with
    // spaces arrives whole.
    static juce::File dataDirOverride()
    {
        for (auto& argument : getCommandLineParameterArray())
            if (argument.startsWith ("--data-dir="))
                return juce::File::getCurrentWorkingDirectory()
                           .getChildFile (argument.fromFirstOccurrenceOf ("=", false, false).unquoted());

        return {};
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

        const auto dataDir = dataDirOverride();
        const auto welcome = "MicHost " + getApplicationVersion() + " starting";

        if (dataDir != juce::File())
        {
            dataDir.createDirectory();
            fileLogger = std::make_unique<juce::FileLogger> (dataDir.getChildFile ("MicHost.log"), welcome, 128 * 1024);
        }
        else
        {
            fileLogger.reset (juce::FileLogger::createDefaultAppLogger ("MicHost", "MicHost.log", welcome, 128 * 1024));
        }

        juce::Logger::setCurrentLogger (fileLogger.get());
        michost::log ("Launched (command line: \"" + commandLine + "\")");

        juce::PropertiesFile::Options options;
        options.applicationName = "MicHost";
        options.filenameSuffix = ".settings";
        options.folderName = "MicHost";
        options.osxLibrarySubFolder = "Application Support";
        options.millisecondsBeforeSaving = 2000;
        options.storageFormat = juce::PropertiesFile::storeAsXML;

        juce::PropertiesFile* settings = nullptr;

        if (dataDir != juce::File())
        {
            ownSettings = std::make_unique<juce::PropertiesFile> (dataDir.getChildFile ("MicHost.settings"), options);
            settings = ownSettings.get();
        }
        else
        {
            appProperties.setStorageParameters (options);
            settings = appProperties.getUserSettings();
        }

        auto startMinimised = commandLine.contains ("--minimized")
                           || commandLine.contains ("--minimised");

        engine = std::make_unique<AudioEngine> (*settings);
        engine->initialise (startMinimised);

        mainWindow = std::make_unique<MainWindow> (getApplicationName(), *engine, ! startMinimised,
                                                   /*ownsAutostart*/ dataDir == juce::File());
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
        ownSettings.reset();         // saves, if anything is pending

        if (fileLogger != nullptr)
        {
            michost::log ("Shut down cleanly");
            juce::Logger::setCurrentLogger (nullptr);
            fileLogger.reset();
        }
    }

    // Reached three ways: the tray menu's Quit, a WM_QUIT posted to the message
    // thread, and - from inside the window procedure of any JUCE window we own,
    // the tray icon's included - the WM_QUERYENDSESSION Windows sends when the
    // PC shuts down or the user logs off.
    //
    // For the third, quit() alone is not enough. It only posts a message, and
    // the teardown runs when the message loop gets to it. Windows does not wait
    // for that: it terminates the process as soon as its windows have answered
    // the query and the WM_ENDSESSION that follows, and JUCE answers both at
    // once (it leaves the second to DefWindowProc). Every PC shutdown ended
    // MicHost that way - plugins never released, devices never closed, up to
    // five minutes of plugin changes unsaved, no "Shut down cleanly" in the log.
    //
    // What Windows does wait for is the answer to the query (5 seconds for a
    // program with no window on screen), so at a session end the whole teardown
    // happens here, before that answer is given. The window whose procedure we
    // are in may be destroyed by it; JUCE touches nothing of the peer after
    // this call returns.
    //
    // quit() must still follow: JUCE answers the query with "has a quit been
    // posted?", and FALSE would veto the shutdown. So a shutdown that the user
    // then cancels has closed MicHost all the same - as it always has.
    void systemRequestedQuit() override
    {
        if (! quitRequested)
        {
            quitRequested = true;

            const auto sessionEnd = calledForSessionEnd();
            michost::log (sessionEnd ? "Windows is ending the session - shutting down before answering"
                                     : "Quit requested");

            // First what must not be lost, in case anything after it is slow
            // or the process does not live to see it.
            if (engine != nullptr)
                engine->saveState();

            if (sessionEnd)
            {
                answerPendingSentMessages();
                shutdown();     // JUCE calls it again on the way out: nothing is left for it to do
            }
        }

        quit();
    }

    // Our other windows may have the same query waiting for them, and a window
    // destroyed with a query still unanswered counts as having answered FALSE -
    // a veto. So before the teardown destroys any, each gets to answer what has
    // already been sent to it. (Sent messages only: nothing posted is taken off
    // the queue. The other JUCE windows come back through systemRequestedQuit(),
    // which by now only calls quit().)
    static void answerPendingSentMessages()
    {
       #if JUCE_WINDOWS
        MSG message;
        PeekMessageW (&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
       #endif
    }

    // True when systemRequestedQuit() was reached from the end-of-session query:
    // the message thread is inside a message that another thread sent it (the
    // query is the only such message that leads there), or Windows says the
    // session is ending.
    static bool calledForSessionEnd()
    {
       #if JUCE_WINDOWS
        return InSendMessageEx (nullptr) != ISMEX_NOSEND
            || GetSystemMetrics (SM_SHUTTINGDOWN) != 0;
       #else
        return false;
       #endif
    }

    void anotherInstanceStarted (const juce::String& commandLine) override
    {
        michost::log ("Another instance started (\"" + commandLine + "\")");

        // A duplicate autostart launch must not pop the hidden window.
        if (commandLine.contains ("--minimized") || commandLine.contains ("--minimised"))
            return;

        if (mainWindow != nullptr)
            mainWindow->showFromTray();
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
    // (so it needs no audio devices and sidesteps the tray/window). It then
    // drives the graph node itself the way the render callback does (see
    // nvAfxNodeSelfTest). Writes to stdout and MicHost-nvafx-selftest.txt, then
    // exits (0 = PASS, 1 = FAIL).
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

        // First, while the SDK is still out of this process: a node that never
        // wants denoising must leave it out. That is the whole of the lazy
        // loading - a disabled slot (suspended: no blocks at all), a node
        // switched off in its own editor, an intensity changed while it is off.
        const bool installed = NvAfxLoader::isInstalled();
        bool stayedOut = false;

        {
            NvAfxDenoiserProcessor idle;
            juce::AudioBuffer<float> block (2, nvafxExpectedFrameSamples);
            juce::MidiBuffer midi;

            idle.getEnabledParam() = false;
            idle.setPlayConfigDetails (2, 2, 48000.0, nvafxExpectedFrameSamples);
            idle.prepareToPlay (48000.0, nvafxExpectedFrameSamples);

            for (int i = 0; i < 30; ++i)
            {
                block.clear();
                idle.processBlock (block, midi);

                if (i == 10)
                    idle.getIntensityParam() = 0.5f;    // asks the worker for a reinit

                juce::Thread::sleep (5);
            }

            idle.releaseResources();
            stayedOut = ! NvAfxLoader::hasLoaded();
        }

        auto& loader = NvAfxLoader::get();

        juce::String report;
        report << "NVIDIA Audio Effects SDK self-test" << juce::newLine
               << "NVAFX_SDK_DIR : "
               << juce::SystemStats::getEnvironmentVariable ("NVAFX_SDK_DIR", "(not set)") << juce::newLine
               << "Lazy load     : " << (stayedOut ? "the SDK stayed out of the process while the node was switched off"
                                                   : "FAILED - a node that was switched off loaded the SDK")
               << (installed ? "" : " (it is not installed)") << juce::newLine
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

            // What the timing run below fed the effect and got back, frame by
            // frame: the reference the node's output is compared against.
            std::vector<float> referenceIn, referenceOut;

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

                    // How long a frame takes at the pace the audio callback asks
                    // for them: one every 10 ms, 5 s worth. The node gives a
                    // frame one 10 ms period (and up to 4 ms of grace) before it
                    // goes out undenoised, and the GPU is shared - so run this
                    // again with a game on screen to see what the denoiser costs
                    // then. Informational: it does not change PASS/FAIL.
                    if (pass)
                    {
                        constexpr int numFrames = 500;
                        constexpr double budgetMs = 10.0;

                        std::vector<double> runMs;
                        runMs.reserve ((size_t) numFrames);

                        // Quiet noise, not silence: a silent frame returns almost
                        // at once and would flatter the numbers.
                        juce::Random random (0x4D696348);

                        const auto begin = juce::Time::getMillisecondCounterHiRes();

                        for (int i = 0; i < numFrames; ++i)
                        {
                            for (auto& sample : in)
                                sample = (random.nextFloat() - 0.5f) * 0.02f;

                            const auto due = begin + i * budgetMs;

                            if (const auto early = due - juce::Time::getMillisecondCounterHiRes(); early > 1.5)
                                juce::Thread::sleep ((int) (early - 1.0));

                            while (juce::Time::getMillisecondCounterHiRes() < due) {}

                            const auto t = juce::Time::getMillisecondCounterHiRes();
                            loader.Run (handle, inPtr, outPtr, frame, channels == 0 ? 1u : channels);
                            runMs.push_back (juce::Time::getMillisecondCounterHiRes() - t);

                            referenceIn.insert  (referenceIn.end(),  in.begin(),  in.end());
                            referenceOut.insert (referenceOut.end(), out.begin(), out.end());
                        }

                        std::sort (runMs.begin(), runMs.end());

                        // sorted, so everything past the first frame over budget is over too
                        const auto overBudget = (int) (runMs.end() - std::upper_bound (runMs.begin(), runMs.end(), budgetMs));

                        report << "Run timing    : median " << juce::String (runMs[runMs.size() / 2], 2)
                               << " ms, 90th pct " << juce::String (runMs[runMs.size() * 90 / 100], 2)
                               << " ms, 99th pct " << juce::String (runMs[runMs.size() * 99 / 100], 2)
                               << " ms, worst " << juce::String (runMs.back(), 2)
                               << " ms  (" << numFrames << " frames at real-time pace)" << juce::newLine
                               << "                " << overBudget << " of " << numFrames
                               << " frames took longer than the " << juce::String (budgetMs, 0)
                               << " ms a frame has before it is late" << juce::newLine;
                    }
                }

                loader.DestroyEffect (handle);
            }
            else
            {
                report << "CreateEffect  : FAILED" << juce::newLine;
            }

            if (pass)
                pass = nvAfxNodeSelfTest (report, referenceIn, referenceOut) && stayedOut;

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

    // The second half of the self-test: the graph node, driven block by block
    // the way the render callback drives it.
    //   dry path  with the denoiser switched off the node must be a pure delay
    //             of exactly the latency it reports, at any block size. This is
    //             what every late frame falls back to.
    //   reset     what a re-enabled slot is sent: one latency of silence, then
    //             the input again at the same delay - with the denoiser off,
    //             and (at the end) with a frame still out with the worker.
    //   denoise   at the real 480-sample block and real-time pace, the node's
    //             output must be the frames a direct NvAFX_Run produced from the
    //             same input, in order, one block later.
    //   stalls    a GPU that goes away for 12 ms should cost nothing; one that
    //             goes away for 60 ms must cost only undenoised frames, and
    //             denoising must resume. No block may wait on it for long.
    // Block times are reported, not judged: this thread is not an audio thread.
    bool nvAfxNodeSelfTest (juce::String& report, const std::vector<float>& referenceIn,
                            const std::vector<float>& referenceOut)
    {
        using Node = NvAfxDenoiserProcessor;
        constexpr int frame = nvafxExpectedFrameSamples;

        Node node;
        juce::MidiBuffer midi;
        juce::Random random (0x6E6F6465);

        const auto prepare = [&node] (int blockSize)
        {
            node.setPlayConfigDetails (2, 2, 48000.0, blockSize);
            node.prepareToPlay (48000.0, blockSize);

            // Let the worker finish building before anything prepares the node
            // again: that stops the worker, and it must not be stopped inside
            // NvAFX_Load.
            for (int i = 0; i < 3000 && node.getStatus() == Node::Status::loading; ++i)
                juce::Thread::sleep (20);
        };

        report << juce::newLine << "Through the graph node:" << juce::newLine;

        //----------------------------------------------------------------------
        bool dryPathExact = true;
        juce::String dryPathSizes;

        node.getEnabledParam() = false;

        const auto checkDryPath = [&] (int blockSize, bool mixedSizes)
        {
            prepare (blockSize);

            const auto latency = (size_t) node.getLatencySamples();
            juce::AudioBuffer<float> block (2, blockSize);
            std::vector<float> fed, got;
            bool exact = true;

            for (int i = 0; i < 400; ++i)
            {
                const int n = mixedSizes ? 1 + random.nextInt (blockSize) : blockSize;
                juce::AudioBuffer<float> view (block.getArrayOfWritePointers(), 2, n);

                for (int s = 0; s < n; ++s)
                {
                    view.setSample (0, s, random.nextFloat() - 0.5f);
                    view.setSample (1, s, 1.0f);    // must come back as a copy of channel 0
                }

                fed.insert (fed.end(), view.getReadPointer (0), view.getReadPointer (0) + n);
                node.processBlock (view, midi);
                got.insert (got.end(), view.getReadPointer (0), view.getReadPointer (0) + n);

                exact = exact && std::equal (view.getReadPointer (0), view.getReadPointer (0) + n,
                                             view.getReadPointer (1));
            }

            for (size_t i = 0; i < got.size() && exact; ++i)
                exact = got[i] == (i < latency ? 0.0f : fed[i - latency]);

            dryPathSizes << (dryPathSizes.isEmpty() ? "" : ", ")
                         << (mixedSizes ? "mixed up to " : "") << blockSize
                         << " (" << (int) latency << (exact ? ")" : " WRONG)");
            dryPathExact = dryPathExact && exact;
        };

        for (const int blockSize : { 480, 128, 441, 960 })
            checkDryPath (blockSize, false);

        checkDryPath (480, true);

        report << "Dry path      : " << (dryPathExact ? "exact delay" : "FAILED")
               << " at block " << dryPathSizes << "  [block size (delay in samples)]" << juce::newLine;

        //----------------------------------------------------------------------
        // reset() is what the engine sends a disabled (suspended) slot before
        // wiring it back in. It must drop what was in flight and nothing else:
        // one latency of silence, then the input again at the same delay.
        bool resetClean = true;

        for (const int blockSize : { 480, 128 })
        {
            prepare (blockSize);

            const auto latency = (size_t) node.getLatencySamples();
            juce::AudioBuffer<float> block (2, blockSize);
            std::vector<float> fed, got;

            for (int i = 0; i < 200; ++i)
            {
                if (i == 100)
                {
                    node.reset();
                    fed.clear();
                    got.clear();
                }

                for (int s = 0; s < blockSize; ++s)
                {
                    block.setSample (0, s, random.nextFloat() - 0.5f);
                    block.setSample (1, s, block.getSample (0, s));
                }

                fed.insert (fed.end(), block.getReadPointer (0), block.getReadPointer (0) + blockSize);
                node.processBlock (block, midi);
                got.insert (got.end(), block.getReadPointer (0), block.getReadPointer (0) + blockSize);
            }

            for (size_t i = 0; i < got.size() && resetClean; ++i)
                resetClean = got[i] == (i < latency ? 0.0f : fed[i - latency]);
        }

        report << "Reset         : " << (resetClean ? "silence for one latency, then the input at the same delay"
                                                    : "FAILED") << juce::newLine;

        //----------------------------------------------------------------------
        node.getEnabledParam() = true;
        prepare (frame);

        // The effect is built when the first block that wants denoising
        // arrives, not before. That block goes out undenoised - the model never
        // sees it - so one silent block here leaves the node exactly where the
        // comparison below expects it: a fresh model, and nothing but silence
        // in flight.
        {
            juce::AudioBuffer<float> first (2, frame);
            first.clear();
            node.processBlock (first, midi);

            for (int i = 0; i < 3000 && ! node.hasSettled(); ++i)
                juce::Thread::sleep (20);
        }

        if (node.getStatus() != Node::Status::ready)
        {
            report << "Denoise       : FAILED - " << node.getStatusText() << juce::newLine;
            return false;
        }

        Node::takeLateFrames();     // start both counts from here
        Node::takeWorstRunMs();

        juce::AudioBuffer<float> block (2, frame);
        std::vector<float> fed, got, noise ((size_t) frame);
        int blocksRun = 0;
        const auto begin = juce::Time::getMillisecondCounterHiRes();

        // One block at the pace the device asks for them. Returns how long
        // processBlock took, in ms. nullptr feeds silence.
        const auto runBlock = [&] (const float* source)
        {
            const auto due = begin + blocksRun++ * 10.0;

            if (const auto early = due - juce::Time::getMillisecondCounterHiRes(); early > 1.5)
                juce::Thread::sleep ((int) (early - 1.0));

            while (juce::Time::getMillisecondCounterHiRes() < due) {}

            for (int ch = 0; ch < 2; ++ch)
            {
                if (source != nullptr)
                    block.copyFrom (ch, 0, source, frame);
                else
                    block.clear (ch, 0, frame);
            }

            fed.insert (fed.end(), block.getReadPointer (0), block.getReadPointer (0) + frame);

            const auto start = juce::Time::getMillisecondCounterHiRes();
            node.processBlock (block, midi);
            const auto took = juce::Time::getMillisecondCounterHiRes() - start;

            got.insert (got.end(), block.getReadPointer (0), block.getReadPointer (0) + frame);
            return took;
        };

        const auto runNoiseBlock = [&]
        {
            for (auto& sample : noise)
                sample = (random.nextFloat() - 0.5f) * 0.02f;

            return runBlock (noise.data());
        };

        // The frame fed in block b comes out in block b + 1, undenoised if it
        // is bit-for-bit what went in.
        const auto wentOutDry = [&] (size_t fedBlock)
        {
            const auto* in = fed.data() + fedBlock * (size_t) frame;
            return std::equal (in, in + frame, got.data() + (fedBlock + 1) * (size_t) frame);
        };

        const int numReference = (int) referenceOut.size() / frame;
        double slowestBlock = 0.0;

        runBlock (nullptr);     // the silent frame the reference run began with

        for (int i = 0; i < numReference; ++i)
            slowestBlock = juce::jmax (slowestBlock, runBlock (referenceIn.data() + (size_t) (i * frame)));

        runBlock (nullptr);     // brings the last reference frame out

        // Compared up to the first late frame only: after one, the worker may
        // have skipped frames, and the model's state is no longer the
        // reference's.
        int identical = 0;
        float largestDifference = 0.0f;
        bool comparable = true, denoiseOk = true;

        for (int i = 0; i < numReference && comparable; ++i)
        {
            if (wentOutDry ((size_t) i + 1))
            {
                comparable = false;
                break;
            }

            const auto* out       = got.data() + (size_t) ((i + 2) * frame);
            const auto* reference = referenceOut.data() + (size_t) (i * frame);
            float difference = 0.0f;

            for (int s = 0; s < frame; ++s)
                difference = juce::jmax (difference, std::abs (out[s] - reference[s]));

            largestDifference = juce::jmax (largestDifference, difference);

            if (difference > 1.0e-4f)
                denoiseOk = false;
            else
                ++identical;
        }

        const auto lateInDenoise = Node::takeLateFrames();

        report << "Denoise       : " << (denoiseOk ? "" : "FAILED - ")
               << identical << " of " << numReference << " frames match a direct NvAFX_Run"
               << " (largest difference " << juce::String (largestDifference, 7) << "), "
               << lateInDenoise << " late; slowest block " << juce::String (slowestBlock, 2)
               << " ms, slowest Run " << juce::String (Node::takeWorstRunMs(), 2) << " ms" << juce::newLine;

        if (! comparable)
            report << "                (compared up to the first late frame only)" << juce::newLine;

        //----------------------------------------------------------------------
        for (int i = 0; i < 20; ++i)
            runNoiseBlock();

        Node::takeLateFrames();

        slowestBlock = 0.0;
        Node::stallNextFrameForTesting (12);

        for (int i = 0; i < 10; ++i)
            slowestBlock = juce::jmax (slowestBlock, runNoiseBlock());

        const auto lateInShortStall = Node::takeLateFrames();

        report << "12 ms stall   : " << (lateInShortStall == 0 ? "absorbed, 0 late"
                                                               : juce::String (lateInShortStall) + " late")
               << "; slowest block " << juce::String (slowestBlock, 2) << " ms" << juce::newLine;

        slowestBlock = 0.0;
        const auto firstStalledBlock = (size_t) blocksRun;
        Node::stallNextFrameForTesting (60);

        for (int i = 0; i < 40; ++i)
            slowestBlock = juce::jmax (slowestBlock, runNoiseBlock());

        const auto lateInLongStall = Node::takeLateFrames();
        const auto lastBlock = (size_t) blocksRun - 1;      // its frame has not come out yet
        int dryFrames = 0;
        bool resumed = true;

        for (auto b = firstStalledBlock; b < lastBlock; ++b)
        {
            const auto dry = wentOutDry (b);
            dryFrames += dry ? 1 : 0;

            if (b + 10 >= lastBlock)
                resumed = resumed && ! dry;
        }

        const auto allFinite = std::all_of (got.begin(), got.end(), [] (float v) { return std::isfinite (v); });
        const auto stallOk   = dryFrames > 0 && resumed && allFinite;

        report << "60 ms stall   : " << (stallOk ? "" : "FAILED - ")
               << dryFrames << " frames went out undenoised (" << lateInLongStall << " counted late), denoising "
               << (resumed ? "resumed" : "did NOT resume") << (allFinite ? "" : ", output not finite")
               << "; slowest block " << juce::String (slowestBlock, 2) << " ms" << juce::newLine;

        //----------------------------------------------------------------------
        // The same reset with the denoiser running and a frame out with the
        // worker: that frame must come out as silence too, whether or not its
        // answer has arrived, and denoising must carry on from the next one.
        // (How many of the later frames are on time is the GPU's business, as
        // in the stall tests: reported, not judged.)
        for (int i = 0; i < 10; ++i)
            runNoiseBlock();

        Node::takeLateFrames();
        node.reset();

        const auto firstBlockAfterReset = (size_t) blocksRun;

        for (int i = 0; i < 20; ++i)
            runNoiseBlock();

        const auto* afterReset = got.data() + firstBlockAfterReset * (size_t) frame;
        const auto silentFirst = std::all_of (afterReset, afterReset + frame, [] (float v) { return v == 0.0f; });
        int denoisedAfter = 0;

        for (auto b = firstBlockAfterReset; b + 1 < (size_t) blocksRun; ++b)
            denoisedAfter += wentOutDry (b) ? 0 : 1;

        const auto lateAfterReset = Node::takeLateFrames();
        const auto liveResetOk = silentFirst && denoisedAfter > 0;

        report << "Reset, live   : " << (liveResetOk ? "" : "FAILED - ")
               << (silentFirst ? "the frame in flight went out silent" : "the frame in flight was NOT silenced")
               << ", then " << denoisedAfter << " of 19 denoised, " << lateAfterReset << " late" << juce::newLine;

        node.releaseResources();

        return dryPathExact && resetClean && denoiseOk && stallOk && liveResetOk;
    }

    juce::ApplicationProperties appProperties;
    std::unique_ptr<juce::PropertiesFile> ownSettings;   // --data-dir= only; else appProperties owns the file
    std::unique_ptr<juce::FileLogger> fileLogger;
    std::unique_ptr<PluginScannerSubprocess> storedScannerSubprocess;
    std::unique_ptr<AudioEngine> engine;
    std::unique_ptr<MainWindow> mainWindow;
    std::unique_ptr<TrayIcon> trayIcon;
    bool quitRequested = false;     // systemRequestedQuit() has done its part; later calls only quit()
};

//==============================================================================
START_JUCE_APPLICATION (MicHostApplication)
