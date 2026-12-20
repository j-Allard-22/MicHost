// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "NvAfxLoader.h"
#include "AudioEngine.h" // michost::log

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace
{
    // Env var the SDK redistributable installer sets, e.g.
    // C:\Program Files\NVIDIA Corporation\NVIDIA Audio Effects SDK
    constexpr const char* sdkDirEnvVar = "NVAFX_SDK_DIR";

    std::atomic<bool> sdkHasLoaded { false };

    // What can be known about the SDK from the disk alone. The environment of a
    // running process does not change, so this is worked out once.
    struct Installation
    {
        juce::String dir, problem;   // problem is empty when the SDK is there
    };

    const Installation& installation()
    {
        static const Installation found = []
        {
            Installation i;
            i.dir = juce::SystemStats::getEnvironmentVariable (sdkDirEnvVar, {}).trim();

            if (i.dir.isEmpty())
                i.problem = "NVAFX_SDK_DIR is not set (install the NVIDIA Audio Effects SDK redistributable)";
            else if (! juce::File (i.dir).isDirectory())
                i.problem = "NVAFX_SDK_DIR points at a missing folder: " + i.dir;
            else if (! juce::File (i.dir).getChildFile ("NVAudioEffects.dll").existsAsFile())
                i.problem = "NVAudioEffects.dll is not in " + i.dir;

            return i;
        }();

        return found;
    }
}

const NvAfxLoader& NvAfxLoader::get()
{
    // Never-freed: the DLLs must outlive every effect handle, and not calling
    // FreeLibrary avoids the NVIDIA cuBLAS/TensorRT unload crash. Leaked on
    // purpose; reclaimed by the OS at process exit.
    static NvAfxLoader* instance = new NvAfxLoader();
    return *instance;
}

bool NvAfxLoader::isInstalled()
{
    return installation().problem.isEmpty();
}

bool NvAfxLoader::hasLoaded() noexcept
{
    return sdkHasLoaded.load (std::memory_order_acquire);
}

bool NvAfxLoader::couldBeAvailable()
{
    return hasLoaded() ? get().isAvailable() : isInstalled();
}

juce::String NvAfxLoader::describeUnavailable()
{
    return hasLoaded() ? get().getStatusMessage() : installation().problem;
}

NvAfxLoader::NvAfxLoader()
{
    const auto start = juce::Time::getMillisecondCounterHiRes();
    loadOrExplainFailure();
    const auto tookMs = juce::roundToInt (juce::Time::getMillisecondCounterHiRes() - start);

    if (available)
        michost::log ("NvAFX: SDK loaded from " + sdkDir + " in " + juce::String (tookMs) + " ms");
    else
        michost::log ("NvAFX: unavailable - " + status);

    sdkHasLoaded.store (true, std::memory_order_release);
}

void NvAfxLoader::loadOrExplainFailure()
{
#if ! JUCE_WINDOWS
    status = "NVIDIA Audio Effects SDK is Windows-only";
    return;
#else
    sdkDir = juce::SystemStats::getEnvironmentVariable (sdkDirEnvVar, {}).trim();

    if (sdkDir.isEmpty())
    {
        status = "NVAFX_SDK_DIR is not set (install the NVIDIA Audio Effects SDK redistributable)";
        return;
    }

    if (! juce::File (sdkDir).isDirectory())
    {
        status = "NVAFX_SDK_DIR points at a missing folder: " + sdkDir;
        return;
    }

    // Put the SDK dir on the DLL search path so NVAudioEffects.dll's bundled
    // CUDA/TensorRT/cuBLAS dependencies resolve, then restore it afterwards.
    SetDllDirectoryA (sdkDir.toRawUTF8());
    auto* afxModule = LoadLibraryA ("NVAudioEffects.dll");
    auto* cudaModule = LoadLibraryA ("nvcuda.dll"); // NVIDIA display-driver CUDA runtime
    SetDllDirectoryA (nullptr);

    if (cudaModule == nullptr)
    {
        status = "nvcuda.dll not found - no NVIDIA GPU/driver, or driver too old";
        return;
    }

    if (afxModule == nullptr)
    {
        status = "NVAudioEffects.dll failed to load from " + sdkDir
               + " (missing SDK/CUDA/TensorRT dependencies?)";
        return;
    }

    if (! resolveAllSymbols (afxModule))
        return; // status already set

    available = true;
    status = "ready";
#endif
}

bool NvAfxLoader::resolveAllSymbols ([[maybe_unused]] void* afxModule)
{
#if JUCE_WINDOWS
    juce::String missing;

    auto resolve = [&] (auto& fnPtr, const char* symbol)
    {
        using FnType = std::remove_reference_t<decltype (fnPtr)>;
        fnPtr = reinterpret_cast<FnType> (GetProcAddress ((HMODULE) afxModule, symbol));

        if (fnPtr == nullptr && missing.isEmpty())
            missing = symbol;
    };

    resolve (CreateEffect,  "NvAFX_CreateEffect");
    resolve (DestroyEffect, "NvAFX_DestroyEffect");
    resolve (SetString,     "NvAFX_SetString");
    resolve (SetU32,        "NvAFX_SetU32");
    resolve (SetFloat,      "NvAFX_SetFloat");
    resolve (GetU32,        "NvAFX_GetU32");
    resolve (Load,          "NvAFX_Load");
    resolve (Run,           "NvAFX_Run");

    if (missing.isNotEmpty())
    {
        status = "NVAudioEffects.dll is missing symbol " + missing + " (SDK too old?)";
        return false;
    }

    return true;
#else
    return false;
#endif
}

juce::String NvAfxLoader::getModelPath (const char* effectSelector) const
{
    if (sdkDir.isEmpty())
        return {};

    juce::String suffix;

    if (juce::String (effectSelector) == NVAFX_EFFECT_DENOISER)
        suffix = NVAFX_MODEL_DENOISER;
    else if (juce::String (effectSelector) == NVAFX_EFFECT_DEREVERB)
        suffix = NVAFX_MODEL_DEREVERB;
    else if (juce::String (effectSelector) == NVAFX_EFFECT_DEREVERB_DENOISER)
        suffix = NVAFX_MODEL_DEREVERB_DENOISER;
    else
        return {};

    // suffix is a Windows relative path ("\\models\\...trtpkg"); keep the native
    // separators the SDK expects and just concatenate (default install path
    // contains spaces - passed through verbatim to NvAFX_SetString later).
    auto path = sdkDir + suffix;

    if (! juce::File (path).existsAsFile())
        return {};

    return path;
}
