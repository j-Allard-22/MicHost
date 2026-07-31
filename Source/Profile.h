// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#pragma once

#include <JuceHeader.h>

// The ".michost" profile file: the PORTABLE half of MicHost's settings - the
// plugin chain with each plugin's saved state, the plugin search folders and the
// monitor prefs. Deliberately NOT the device selections, buffer sizes or the
// autostart entry: those name hardware that exists only on the machine that
// exported them, so importing them would leave someone capturing from a mic they
// do not own.
//
// This unit knows nothing about the engine, the graph, the UI or the properties
// file - it only builds, validates, writes and reads the document. The <CHAIN>
// element is carried verbatim: a profile's <SLOT> is byte-identical to the one
// AudioEngine writes into MicHost.settings, so there is exactly one serialiser
// (AudioEngine::createChainXml) and one parser (AudioEngine::makeSlotFromXml).
//
// Everything read here is untrusted input - a profile arrives by email and may
// have been hand-edited - so sizes are capped and every state blob is validated
// before it reaches JUCE (see decodeStateBlob).
namespace michost::profile
{
    inline constexpr int         kSchemaVersion = 1;
    inline constexpr const char* kRootTag       = "MICHOSTPROFILE";
    inline constexpr const char* kFileSuffix    = ".michost";
    inline constexpr const char* kFileWildcard  = "*.michost";

    // Both caps sit far above anything MicHost writes (a real 9-plugin chain is
    // ~14 KB) and exist only so a malformed file cannot be read into memory
    // unbounded.
    inline constexpr juce::int64 kMaxDocumentBytes  = 8 * 1024 * 1024;
    inline constexpr juce::int64 kMaxStateBlobBytes = 64 * 1024 * 1024;

    // A profile that bundles plugin binaries is a zip holding the same document
    // plus the binaries; one extension either way, told apart by content.
    inline constexpr const char* kBundleXmlEntry   = "profile.xml";
    inline constexpr const char* kBundleVst3Prefix = "binaries/VST3/";
    inline constexpr const char* kBundleVstPrefix  = "binaries/VST/";
    inline constexpr juce::int64 kMaxBundleBytes   = 512LL * 1024 * 1024;
    inline constexpr int         kMaxBundleEntries = 5000;

    struct Payload
    {
        std::unique_ptr<juce::XmlElement> chain;    // <CHAIN>, with <SLOT> children
        juce::StringArray searchPathsVst3, searchPathsVst;
        bool  monitorEnabled = false;
        float monitorGain    = 1.0f;
    };

    //==========================================================================
    // Write side.

    std::unique_ptr<juce::XmlElement> buildDocument (const Payload&, const juce::String& appVersion);

    // A human-readable "what you need to install" block, XML-comment-safe, meant
    // to be spliced above the document: XmlElement cannot hold comments, and
    // XmlDocument skips them on the way back in, so it is regenerated per export.
    juce::String makeManifestComment (const juce::XmlElement& chainXml, const juce::String& appVersion);

    juce::String toText (const juce::XmlElement& document, const juce::String& manifestComment);

    // Writes via a TemporaryFile so a failure can never truncate an existing profile.
    juce::Result writeToFile (const juce::File& destination, const juce::String& documentText);

    // One line per chain slot: "TDR Nova   VST   2.2.2.0   Tokyo Dawn Labs".
    juce::StringArray describeRequiredPlugins (const juce::XmlElement& chainXml);

    //==========================================================================
    // Optional binary bundle. Opt-in at export, because copying third-party
    // plugin binaries is a licensing decision that is the user's to make, not
    // ours to assume.

    struct BundleItem
    {
        juce::File source;        // the plugin file, or a VST3 bundle directory
        juce::String storedName;  // zip entry name (the folder prefix, when a directory)
        bool isDirectory = false;
        juce::int64 bytes = 0;
        juce::String format, name;
        int uniqueId = 0, deprecatedUid = 0;
    };

    struct BundlePlan
    {
        juce::Array<BundleItem> items;
        juce::StringArray skipped;      // human-readable reasons, shown in the confirm
        juce::int64 totalBytes = 0;
    };

    // "VST3/66155f87" - the portable identity as one string, for asking "is this
    // plugin in the bundle?" without going anywhere near a path.
    juce::String bundleKeyFor (const juce::String& format, int uniqueId, int deprecatedUid);

    // Works out what a bundle would carry, from the chain alone. Never includes
    // the built-in NVIDIA node (nothing to copy) or a missing slot (nothing there).
    BundlePlan planBundle (const juce::XmlElement& chainXml);

    void addBundleIndex (juce::XmlElement& document, const BundlePlan&);

    juce::Result writeBundleToFile (const juce::File& destination,
                                    const juce::String& documentText, const BundlePlan&);

    //==========================================================================
    // Read side.

    // One bundled binary, already extracted into the staging directory.
    struct StagedBinary
    {
        juce::String format, name;
        int uniqueId = 0, deprecatedUid = 0;
        juce::File staged;
        bool isDirectory = false;
    };

    struct LoadResult
    {
        juce::String error;          // non-empty => nothing else in here is valid
        int schemaVersion = 0;
        juce::String writtenByAppVersion, createdOn, platform;
        Payload payload;

        bool hasBundle = false;
        juce::Array<StagedBinary> binaries;   // only filled by loadForImport()
        juce::StringArray bundledPluginKeys;  // "VST3/0x66155f87" - for the preview
    };

    // Reads the document only: a plain profile, or the profile.xml inside a
    // bundle. Extracts nothing, writes nothing - safe for the import preview.
    LoadResult loadDocument (const juce::File& source);

    // As above, plus validated extraction of a bundle into `stagingDir`. Every
    // entry is checked before a single byte is written (see the .cpp): a rejected
    // entry fails the whole bundle rather than being skipped.
    LoadResult loadForImport (const juce::File& source, const juce::File& stagingDir);

    //==========================================================================
    // Guards for untrusted state blobs.

    // Decodes a saved state blob. An absent blob is success with an empty result.
    // MemoryBlock::fromBase64Encoding reads the "<decimal>." size prefix and calls
    // setSize() on it with no validation whatsoever, so a hand-edited "-1." is an
    // 18-exabyte allocation request: the prefix is checked here first.
    bool decodeStateBlob (const juce::String& base64, juce::MemoryBlock& out, juce::String& why);

    // True when a VST2 FXB/FXP chunk actually belongs to the plugin we are about to
    // feed it to. JUCE's loadFromFXBFile checks the chunk magic but never the fxID,
    // so a blob from a different plugin goes straight into its chunk parser.
    bool vst2ChunkMatchesUid (const juce::MemoryBlock& state, int uniqueId, juce::String& why);
}
