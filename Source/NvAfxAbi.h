// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

// Minimal, self-authored ABI for the NVIDIA Audio Effects SDK (NvAFX), i.e. the
// engine behind "NVIDIA Noise Removal" in NVIDIA Broadcast / OBS. We declare
// only the handful of symbols, enums and string constants we actually call and
// resolve them at runtime with GetProcAddress (see NvAfxLoader). This mirrors
// OBS's plugins/nv-filters/nvafx-load.h so that:
//   * nothing from NVIDIA's SDK is committed or redistributed (the Maxine
//     licence forbids that; only interface facts live here), and
//   * MicHost always compiles, with or without the SDK installed - the node
//     degrades to pass-through when the DLL/models/GPU are absent.
//
// The runtime DLL + .trtpkg models come from the NVIDIA Broadcast Audio Effects
// SDK *redistributable* the user installs separately; its installer sets the
// NVAFX_SDK_DIR environment variable that we read to find everything.
//
// x64-only note: MicHost builds x64, where there is a single calling
// convention, so the function-pointer typedefs need no __cdecl/__stdcall macro.
//
// !!! VALIDATE ON FIRST REAL RUN !!!
// These strings/enums are reconstructed from public sources, not from the
// installed header (the SDK is not present on the dev machine). If the SDK is
// installed, cross-check every constant below against
//   %NVAFX_SDK_DIR%\..\include\nvAudioEffects.h
// NvAfxLoader logs each resolved symbol and NvAfxDenoiserProcessor logs the
// queried frame size / channel count, so a wrong constant shows up immediately
// (e.g. num_samples_per_frame != 480 => the sample-rate param name is wrong).

//==============================================================================
// Core types
using NvAFX_Handle            = void*;
using NvAFX_EffectSelector    = const char*;
using NvAFX_ParameterSelector = const char*;

// Status codes. Only NVAFX_STATUS_SUCCESS (0) is load-bearing for us; the rest
// are logged verbatim to aid diagnosis.
enum NvAFX_Status
{
    NVAFX_STATUS_SUCCESS                 = 0,
    NVAFX_STATUS_FAILED                  = 1,
    NVAFX_STATUS_INVALID_HANDLE          = 2,
    NVAFX_STATUS_INVALID_PARAM           = 3,
    NVAFX_STATUS_IMMUTABLE_PARAM         = 4,
    NVAFX_STATUS_INSUFFICIENT_DATA       = 5,
    NVAFX_STATUS_EFFECT_NOT_AVAILABLE    = 6,
    NVAFX_STATUS_OUTPUT_BUFFER_TOO_SMALL = 7,
    NVAFX_STATUS_MODEL_LOAD_FAILED       = 8,
    NVAFX_STATUS_32_SERVER_ERROR         = 9,
    NVAFX_STATUS_GPU_UNSUPPORTED         = 10,
    NVAFX_STATUS_UNABLE_TO_INIT          = 11
};

//==============================================================================
// Effect selectors (passed to NvAFX_CreateEffect) and their model files
// (relative to NVAFX_SDK_DIR). The models are the 48 kHz variants; MicHost runs
// the whole graph at 48 kHz, so no resampling is needed.
#define NVAFX_EFFECT_DENOISER            "denoiser"
#define NVAFX_EFFECT_DEREVERB            "dereverb"
#define NVAFX_EFFECT_DEREVERB_DENOISER   "dereverb_denoiser"

#define NVAFX_MODEL_DENOISER             "\\models\\denoiser_48k.trtpkg"
#define NVAFX_MODEL_DEREVERB             "\\models\\dereverb_48k.trtpkg"
#define NVAFX_MODEL_DEREVERB_DENOISER    "\\models\\dereverb_denoiser_48k.trtpkg"

//==============================================================================
// Parameter selectors. We set the model path + intensity + sample rate and
// query frame size + channel count. Both the legacy single-rate parameter and
// the newer input/output split are declared; NvAfxDenoiserProcessor sets all
// three so it works across SDK generations (an unknown param just returns
// INVALID_PARAM, which we tolerate).
#define NVAFX_PARAM_MODEL_PATH            "model_path"
#define NVAFX_PARAM_INTENSITY_RATIO       "intensity_ratio"
#define NVAFX_PARAM_SAMPLE_RATE           "sample_rate"
#define NVAFX_PARAM_INPUT_SAMPLE_RATE     "input_sample_rate"
#define NVAFX_PARAM_OUTPUT_SAMPLE_RATE    "output_sample_rate"
#define NVAFX_PARAM_NUM_SAMPLES_PER_FRAME "num_samples_per_frame"
#define NVAFX_PARAM_NUM_CHANNELS          "num_channels"
#define NVAFX_PARAM_NUM_STREAMS           "num_streams"

//==============================================================================
// Function-pointer typedefs. Names match the exported symbols we pass to
// GetProcAddress ("NvAFX_CreateEffect", etc.).
using NvAFX_CreateEffect_t  = NvAFX_Status (*) (NvAFX_EffectSelector code, NvAFX_Handle* effect);
using NvAFX_DestroyEffect_t = NvAFX_Status (*) (NvAFX_Handle effect);
using NvAFX_SetString_t     = NvAFX_Status (*) (NvAFX_Handle effect, NvAFX_ParameterSelector param, const char* val);
using NvAFX_SetU32_t        = NvAFX_Status (*) (NvAFX_Handle effect, NvAFX_ParameterSelector param, unsigned int val);
using NvAFX_SetFloat_t      = NvAFX_Status (*) (NvAFX_Handle effect, NvAFX_ParameterSelector param, float val);
using NvAFX_GetU32_t        = NvAFX_Status (*) (NvAFX_Handle effect, NvAFX_ParameterSelector param, unsigned int* val);
using NvAFX_Load_t          = NvAFX_Status (*) (NvAFX_Handle effect);
using NvAFX_Run_t           = NvAFX_Status (*) (NvAFX_Handle effect, const float** input, float** output,
                                                unsigned int num_samples, unsigned int num_channels);

// The fixed algorithmic frame the 48 kHz models process: 480 samples = 10 ms.
// We assert the SDK reports this at load time rather than trusting the constant.
static constexpr int nvafxExpectedFrameSamples = 480;
