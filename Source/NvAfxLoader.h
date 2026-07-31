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
class NvAfxLoader
{
public:
    // Loads on first call; cached thereafter. Safe to call from any thread
    // (first call should be off the audio thread - it hits the filesystem).
    static const NvAfxLoader& get();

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
