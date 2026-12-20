// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include <atomic>

// Answers one question, off the message thread: is any other program recording
// from the far end of the virtual cable MicHost renders into?
//
// A virtual cable is a render endpoint ("CABLE Input") and a capture endpoint
// ("CABLE Output") on one adapter. Whatever wants the processed mic - Discord,
// a game's voice chat, OBS - opens a capture stream on the second, and Windows
// lists that stream as an active audio session there. No active session from
// another process means nobody can hear what MicHost renders, and the engine
// uses that to close its devices (AudioEngine::reconcileIdle).
//
// Every doubt is resolved towards "someone may be listening": an output that
// is not recognisably a virtual cable, an endpoint that cannot be found, a COM
// call that fails. Being awake for nobody costs CPU; being asleep for somebody
// costs them the mic.
//
// It polls. A poll is one snapshot of the endpoint's sessions and costs about
// half a millisecond of this thread, four times a second while the engine is
// asleep and once a second while it is awake.
class ListenerWatch : private juce::Thread
{
public:
    enum class State
    {
        unknown,     // not determined (yet), or something failed: treat as heard
        notACable,   // the output is not a virtual cable: there is nothing to watch
        quiet,       // a cable, and nobody else is recording it
        heard        // a cable, and at least one other process is recording it
    };

    struct Report
    {
        State state = State::unknown;
        juce::String watching;    // the capture endpoint(s), e.g. CABLE Output (VB-Audio Virtual Cable)
        juce::String listeners;   // who is recording, e.g. Discord.exe - empty unless heard
        juce::String detail;      // why, when unknown or notACable

        bool operator== (const Report& other) const
        {
            return state == other.state && watching == other.watching
                && listeners == other.listeners && detail == other.detail;
        }
    };

    ListenerWatch();
    ~ListenerWatch() override;

    void start();
    void stop();

    // The render endpoint MicHost feeds, by the name JUCE's WASAPI device list
    // gives it. Cheap to call with the same name again.
    void setRenderEndpoint (const juce::String& endpointName);

    // Polls four times a second instead of once: for while the engine is asleep
    // and a listener appearing is what it is waiting for.
    void setWatchingClosely (bool shouldWatchClosely);

    Report getReport() const;

    // Polls now and waits for the answer (bounded). For the one decision that
    // cannot wait for the next poll: whether to open the devices at startup.
    Report pollNow (int timeoutMs = 1500);

    // What the slowest poll since the last call cost, in ms.
    double takeWorstPollMs() noexcept;

    // Called on the watch thread whenever the report changes.
    std::function<void()> onChange;

private:
    void run() override;

    mutable juce::CriticalSection lock;
    juce::String renderEndpoint;    // guarded by lock
    Report report;                  // guarded by lock

    std::atomic<bool> watchingClosely { false };
    std::atomic<int> pollsRequested { 0 }, pollsAnswered { 0 };
    std::atomic<double> worstPollMs { 0.0 };
    juce::WaitableEvent answered;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ListenerWatch)
};
