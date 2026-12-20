// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

#include "NvAfxAbi.h"

// Process-wide runtime loader for the NVIDIA Audio Effects SDK.
//
// Mirrors OBS's load path: read NVAFX_SDK_DIR, put it on the DLL search path so
// the SDK's bundled CUDA/TensorRT/cuBLAS dependencies resolve, LoadLibrary
// NVAudioEffects.dll (+ verify the NVIDIA driver's nvcuda.dll is present), and
// GetProcAddress every symbol we need. If any step fails - no NVIDIA GPU, SDK
// not installed, env var unset, driver too old - isAvailable() stays false and
// callers pass audio through untouched.
//
// Deliberately a never-freed singleton: the DLLs stay loaded for the life of
// the process. We never call FreeLibrary, which sidesteps NVIDIA's known
// TensorRT/cuBLAS unload crash (the cublasLt64_11 FreeLibrary-loop workaround)
// entirely - the OS reclaims everything at exit.
//
// Loading is the expensive part and it cannot be undone: the DLLs commit about
// 230 MB the moment they are mapped and 580 MB once an effect has been built,
// and destroying the effect gives back under 10 MB of that. So nothing may call
// get() merely to ask whether the denoiser exists - that is isInstalled(), which
// only looks at the disk. get() is for the thread that is about to build an
// effect, and for nobody else.
class NvAfxLoader
{
public:
    // Loads the SDK on first call; cached thereafter. Safe to call from any
    // thread, but never from the audio thread (it loads ~1.5 GB of DLL images)
    // and never just to find something out - see the three queries below.
    static const NvAfxLoader& get();

    // Whether the SDK is on this machine: NVAFX_SDK_DIR is set and holds
    // NVAudioEffects.dll. Loads nothing. Decided once per process.
    static bool isInstalled();

    // Whether get() has already run, i.e. the DLLs are in this process for good.
    static bool hasLoaded() noexcept;

    // The best answer available without loading anything: what the load found
    // if it has happened, otherwise whether the SDK is installed.
    static bool couldBeAvailable();

    // Why couldBeAvailable() is false, worded for the editor and the log.
    static juce::String describeUnavailable();

    bool isAvailable() const noexcept        { return available; }
    juce::String getStatusMessage() const    { return status; }
    juce::String getSdkDir() const           { return sdkDir; }

    // Absolute model path for an effect selector (NVAFX_EFFECT_*), or empty if
    // the SDK dir is unknown or the model file is missing.
    juce::String getModelPath (const char* effectSelector) const;

    // Resolved entry points - only non-null when isAvailable().
    NvAFX_CreateEffect_t  CreateEffect  = nullptr;
    NvAFX_DestroyEffect_t DestroyEffect = nullptr;
    NvAFX_SetString_t     SetString     = nullptr;
    NvAFX_SetU32_t        SetU32        = nullptr;
    NvAFX_SetFloat_t      SetFloat      = nullptr;
    NvAFX_GetU32_t        GetU32        = nullptr;
    NvAFX_Load_t          Load          = nullptr;
    NvAFX_Run_t           Run           = nullptr;

private:
    NvAfxLoader();

    void loadOrExplainFailure();
    bool resolveAllSymbols (void* afxModule);

    juce::String sdkDir;
    juce::String status { "not attempted" };
    bool available = false;

    JUCE_DECLARE_NON_COPYABLE (NvAfxLoader)
};
