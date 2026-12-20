// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "ListenerWatch.h"

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <mmdeviceapi.h>
 #include <audiopolicy.h>
 #include <propidl.h>
 #include <wrl/client.h>

 #include <vector>
#endif

namespace
{
#if JUCE_WINDOWS
    using Microsoft::WRL::ComPtr;

    // PKEY_Device_FriendlyName and PKEY_DeviceInterface_FriendlyName, spelled
    // out so this file does not need <initguid.h> ordering games with JUCE.
    // The first is the endpoint's own name - what JUCE calls the device; the
    // second names the adapter, which a cable's two ends share.
    const PROPERTYKEY keyEndpointName { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
    const PROPERTYKEY keyAdapterName  { { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } }, 2 };

    juce::String property (IMMDevice& device, const PROPERTYKEY& key)
    {
        ComPtr<IPropertyStore> store;
        juce::String result;

        if (SUCCEEDED (device.OpenPropertyStore (STGM_READ, &store)))
        {
            PROPVARIANT value;
            PropVariantInit (&value);

            if (SUCCEEDED (store->GetValue (key, &value)) && value.vt == VT_LPWSTR && value.pwszVal != nullptr)
                result = juce::String (value.pwszVal);

            PropVariantClear (&value);
        }

        return result;
    }

    std::vector<ComPtr<IMMDevice>> activeEndpoints (IMMDeviceEnumerator& enumerator, EDataFlow flow)
    {
        std::vector<ComPtr<IMMDevice>> result;
        ComPtr<IMMDeviceCollection> collection;
        UINT count = 0;

        if (SUCCEEDED (enumerator.EnumAudioEndpoints (flow, DEVICE_STATE_ACTIVE, &collection))
            && SUCCEEDED (collection->GetCount (&count)))
        {
            for (UINT i = 0; i < count; ++i)
            {
                ComPtr<IMMDevice> device;

                if (SUCCEEDED (collection->Item (i, &device)))
                    result.push_back (device);
            }
        }

        return result;
    }

    juce::String processName (DWORD pid)
    {
        if (pid == 0)
            return "Windows";

        juce::String name ("pid " + juce::String ((int) pid));

        if (HANDLE process = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid))
        {
            wchar_t path[MAX_PATH];
            DWORD length = MAX_PATH;

            if (QueryFullProcessImageNameW (process, 0, path, &length))
                name = juce::File (juce::String (path, (size_t) length)).getFileName();

            CloseHandle (process);
        }

        return name;
    }

    // A cable's only way out is its capture endpoint. That is not true of the
    // things that merely resemble one: Voicemeeter's virtual inputs are mixed
    // on to hardware by Voicemeeter itself, with no capture session anywhere,
    // and a hardware output is heard by ear. Only the plain cables qualify -
    // VB-CABLE ("VB-Audio Virtual Cable", "VB-Audio Cable A", "Hi-Fi Cable")
    // and Virtual Audio Cable.
    bool looksLikePlainCable (const juce::String& endpointName, const juce::String& adapterName)
    {
        const auto both = endpointName + " " + adapterName;

        return both.containsIgnoreCase ("cable") && ! both.containsIgnoreCase ("voicemeeter");
    }

    // The COM side, owned by the watch thread from first use to last.
    class SessionPoller
    {
    public:
        ListenerWatch::Report poll (const juce::String& renderEndpoint)
        {
            const auto now = juce::Time::getMillisecondCounter();

            // Endpoints come and go (a cable reinstalled, a device unplugged, a
            // driver still starting at login), so the pairing is worked out
            // again every so often - sooner while it has not been found - and
            // at once after anything fails.
            const auto goodFor = resolved.state == ListenerWatch::State::unknown ? 2000u : 15000u;

            if (renderEndpoint != resolvedFor || now - resolvedAtMs > goodFor)
            {
                resolve (renderEndpoint);
                resolvedFor = renderEndpoint;
                resolvedAtMs = now;
            }

            if (resolved.state != ListenerWatch::State::quiet)
                return resolved;

            auto result = resolved;
            juce::StringArray listeners;

            for (auto& manager : managers)
            {
                ComPtr<IAudioSessionEnumerator> sessions;
                int count = 0;

                if (FAILED (manager->GetSessionEnumerator (&sessions)) || FAILED (sessions->GetCount (&count)))
                    return failed ("the sessions on " + resolved.watching + " could not be read");

                for (int i = 0; i < count; ++i)
                {
                    ComPtr<IAudioSessionControl> control;
                    ComPtr<IAudioSessionControl2> control2;
                    AudioSessionState state = AudioSessionStateInactive;
                    DWORD pid = 0;

                    if (FAILED (sessions->GetSession (i, &control)) || FAILED (control->GetState (&state)))
                        return failed ("a session on " + resolved.watching + " could not be read");

                    if (state != AudioSessionStateActive)
                        continue;

                    // Our own stream there would be the feedback misrouting the
                    // engine already warns about; it is not a listener.
                    if (SUCCEEDED (control.As (&control2)) && SUCCEEDED (control2->GetProcessId (&pid))
                        && pid == GetCurrentProcessId())
                        continue;

                    listeners.addIfNotAlreadyThere (processName (pid));
                }
            }

            if (! listeners.isEmpty())
            {
                result.state = ListenerWatch::State::heard;
                result.listeners = listeners.joinIntoString (", ");
            }

            return result;
        }

    private:
        ListenerWatch::Report failed (const juce::String& why)
        {
            resolvedFor = {};   // resolve again on the next poll
            managers.clear();

            ListenerWatch::Report r;
            r.detail = why;
            return r;
        }

        void resolve (const juce::String& renderEndpoint)
        {
            managers.clear();
            resolved = {};

            if (renderEndpoint.isEmpty())
            {
                resolved.detail = "no output device has been chosen";
                return;
            }

            if (enumerator == nullptr
                && FAILED (CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                             __uuidof (IMMDeviceEnumerator), (void**) enumerator.GetAddressOf())))
            {
                resolved.detail = "the Windows device enumerator is not available";
                return;
            }

            juce::String adapter;

            for (auto& device : activeEndpoints (*enumerator.Get(), eRender))
                if (property (*device.Get(), keyEndpointName) == renderEndpoint)
                    adapter = property (*device.Get(), keyAdapterName);

            if (adapter.isEmpty())
            {
                // Absent, or one of two endpoints with the same name (JUCE
                // numbers those and Windows does not).
                resolved.detail = "\"" + renderEndpoint + "\" was not found among the playback devices";
                return;
            }

            if (! looksLikePlainCable (renderEndpoint, adapter))
            {
                resolved.state = ListenerWatch::State::notACable;
                resolved.detail = "\"" + renderEndpoint + "\" is not a virtual cable";
                return;
            }

            juce::StringArray names;

            for (auto& device : activeEndpoints (*enumerator.Get(), eCapture))
            {
                if (! property (*device.Get(), keyAdapterName).equalsIgnoreCase (adapter))
                    continue;

                ComPtr<IAudioSessionManager2> manager;

                if (FAILED (device->Activate (__uuidof (IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                              (void**) manager.GetAddressOf())))
                {
                    managers.clear();
                    resolved.detail = "the sessions on \"" + adapter + "\" could not be opened";
                    return;
                }

                managers.push_back (manager);
                names.add (property (*device.Get(), keyEndpointName));
            }

            if (managers.empty())
            {
                resolved.state = ListenerWatch::State::notACable;
                resolved.detail = "\"" + adapter + "\" has no recording endpoint to watch";
                return;
            }

            resolved.state = ListenerWatch::State::quiet;
            resolved.watching = names.joinIntoString (", ");
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        std::vector<ComPtr<IAudioSessionManager2>> managers;
        ListenerWatch::Report resolved;     // state is quiet when there is something to poll
        juce::String resolvedFor;
        juce::uint32 resolvedAtMs = 0;
    };
#endif
}

//==============================================================================
ListenerWatch::ListenerWatch() : juce::Thread ("Listener watch") {}

ListenerWatch::~ListenerWatch()
{
    stop();
}

void ListenerWatch::start()
{
    if (! isThreadRunning())
        startThread();
}

void ListenerWatch::stop()
{
    signalThreadShouldExit();
    notify();
    stopThread (3000);
}

void ListenerWatch::setRenderEndpoint (const juce::String& endpointName)
{
    {
        const juce::ScopedLock sl (lock);

        if (renderEndpoint == endpointName)
            return;

        renderEndpoint = endpointName;
        report = {};    // unknown until the next poll says otherwise
    }

    notify();
}

void ListenerWatch::setWatchingClosely (bool shouldWatchClosely)
{
    if (watchingClosely.exchange (shouldWatchClosely) != shouldWatchClosely)
        notify();
}

ListenerWatch::Report ListenerWatch::getReport() const
{
    const juce::ScopedLock sl (lock);
    return report;
}

ListenerWatch::Report ListenerWatch::pollNow (int timeoutMs)
{
    const auto wanted = ++pollsRequested;
    const auto deadline = juce::Time::getMillisecondCounter() + (juce::uint32) timeoutMs;

    notify();

    while (pollsAnswered.load() < wanted)
    {
        const auto now = juce::Time::getMillisecondCounter();

        if (! isThreadRunning() || now >= deadline)
            return {};      // unknown: the caller stays awake

        answered.wait ((int) (deadline - now));
    }

    return getReport();
}

double ListenerWatch::takeWorstPollMs() noexcept
{
    return worstPollMs.exchange (0.0);
}

void ListenerWatch::run()
{
#if JUCE_WINDOWS
    const auto comInitialised = SUCCEEDED (CoInitializeEx (nullptr, COINIT_MULTITHREADED));

    {
        SessionPoller poller;   // releases its COM objects before CoUninitialize

        while (! threadShouldExit())
        {
            // A poll answers every request made before it started.
            const auto answering = pollsRequested.load();

            juce::String endpoint;

            {
                const juce::ScopedLock sl (lock);
                endpoint = renderEndpoint;
            }

            const auto start = juce::Time::getMillisecondCounterHiRes();
            auto latest = poller.poll (endpoint);
            const auto tookMs = juce::Time::getMillisecondCounterHiRes() - start;

            if (tookMs > worstPollMs.load())
                worstPollMs.store (tookMs);

            bool changed = false;

            {
                const juce::ScopedLock sl (lock);

                // The endpoint was changed while this poll was out: its answer
                // is about the old one. The change has already woken us.
                if (endpoint == renderEndpoint)
                {
                    changed = ! (latest == report);
                    report = std::move (latest);
                    pollsAnswered.store (answering);
                }
            }

            answered.signal();

            if (changed && onChange != nullptr)
                onChange();

            if (pollsAnswered.load() < pollsRequested.load())
                continue;   // asked again while polling

            wait (watchingClosely.load() ? 250 : 1000);
        }
    }

    if (comInitialised)
        CoUninitialize();
#else
    // Nothing to watch on other platforms: the report stays unknown, which
    // keeps the engine awake.
    pollsAnswered.store (pollsRequested.load());
    answered.signal();
#endif
}
