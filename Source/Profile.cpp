// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jonathan Allard

#include "Profile.h"

namespace michost::profile
{

namespace
{
    // The sentinel AudioEngine uses for the built-in NVIDIA node. Duplicated as a
    // literal rather than including NvAfxDenoiserProcessor.h, so this unit stays
    // free of engine dependencies; the two are pinned together by the profile
    // round-trip test.
    constexpr const char* nvAfxIdentifier = "MicHost:NvAfx";

    juce::PluginDescription descriptionOf (const juce::XmlElement& slotXml, bool& parsed)
    {
        juce::PluginDescription desc;
        parsed = false;

        for (auto* child : slotXml.getChildIterator())
            if (desc.loadFromXml (*child))
            {
                parsed = true;
                break;
            }

        return desc;
    }
}

juce::String bundleKeyFor (const juce::String& format, int uniqueId, int deprecatedUid)
{
    return format + "/" + juce::String::toHexString (uniqueId != 0 ? uniqueId : deprecatedUid);
}

//==============================================================================
std::unique_ptr<juce::XmlElement> buildDocument (const Payload& payload, const juce::String& appVersion)
{
    auto document = std::make_unique<juce::XmlElement> (kRootTag);

    document->setAttribute ("version", kSchemaVersion);
    document->setAttribute ("appVersion", appVersion);
    document->setAttribute ("platform", juce::SystemStats::getOperatingSystemName());
    document->setAttribute ("created", juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H:%M:%S"));

    if (payload.chain != nullptr)
        document->addChildElement (new juce::XmlElement (*payload.chain));

    auto* paths = document->createNewChildElement ("SEARCHPATHS");

    auto addPaths = [paths] (const juce::StringArray& directories, const char* format)
    {
        for (auto& directory : directories)
        {
            auto* path = paths->createNewChildElement ("PATH");
            path->setAttribute ("format", format);
            path->setAttribute ("dir", directory);
        }
    };

    addPaths (payload.searchPathsVst3, "VST3");
    addPaths (payload.searchPathsVst,  "VST");

    auto* prefs = document->createNewChildElement ("PREFS");
    prefs->setAttribute ("monitorEnabled", payload.monitorEnabled);
    prefs->setAttribute ("monitorGain", (double) payload.monitorGain);

    return document;
}

juce::StringArray describeRequiredPlugins (const juce::XmlElement& chainXml)
{
    juce::StringArray lines;
    int index = 0;

    for (auto* slotXml : chainXml.getChildWithTagNameIterator ("SLOT"))
    {
        ++index;

        bool parsed = false;
        auto desc = descriptionOf (*slotXml, parsed);

        juce::String line;
        line << juce::String (index).paddedLeft (' ', 2) << ". ";

        if (! parsed)
        {
            line << "(unreadable slot)";
        }
        else if (desc.fileOrIdentifier == nvAfxIdentifier)
        {
            line << "NVIDIA Noise Removal - built into MicHost, needs the NVIDIA Audio Effects SDK";
        }
        else
        {
            line << desc.name.paddedRight (' ', 24)
                 << desc.pluginFormatName.paddedRight (' ', 6)
                 << desc.version.paddedRight (' ', 11)
                 << desc.manufacturerName;
        }

        if (slotXml->getBoolAttribute ("bypassed", false))
            line << "   (disabled in this chain)";

        lines.add (line.trimEnd());
    }

    return lines;
}

juce::String makeManifestComment (const juce::XmlElement& chainXml, const juce::String& appVersion)
{
    juce::String body;

    body << "  MicHost profile - PORTABLE audio setup only. Carries the plugin chain, the"  << juce::newLine
         << "  monitor preferences and the plugin search folders. It does NOT carry device" << juce::newLine
         << "  selections, buffer sizes or \"start with Windows\", so importing it can never" << juce::newLine
         << "  point you at a microphone you do not have."                                  << juce::newLine
         << juce::newLine
         << "  Exported : " << juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H:%M:%S")
         << "  by MicHost " << appVersion << " (" << juce::SystemStats::getOperatingSystemName() << ")"
         << juce::newLine
         << "  Schema   : " << kSchemaVersion << juce::newLine
         << juce::newLine
         << "  Plugins this chain needs - install these before importing:" << juce::newLine;

    for (auto& line : describeRequiredPlugins (chainXml))
        body << "  " << line << juce::newLine;

    // "--" cannot appear inside an XML comment, and it must not end with "-".
    body = body.replace ("--", "- -");

    juce::String comment;
    comment << "<!--" << juce::newLine << body << "-->";
    return comment;
}

juce::String toText (const juce::XmlElement& document, const juce::String& manifestComment)
{
    juce::String text;

    text << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>" << juce::newLine;

    if (manifestComment.isNotEmpty())
        text << manifestComment << juce::newLine;

    text << document.toString (juce::XmlElement::TextFormat().withoutHeader());

    return text;
}

juce::Result writeToFile (const juce::File& destination, const juce::String& documentText)
{
    // Via a temporary sibling: a failure part-way through must never leave a
    // truncated profile where a good one used to be.
    juce::TemporaryFile temporary (destination);

    if (! temporary.getFile().replaceWithText (documentText))
        return juce::Result::fail ("Could not write to " + temporary.getFile().getFullPathName());

    if (! temporary.overwriteTargetFileWithTemporary())
        return juce::Result::fail ("Could not save " + destination.getFullPathName()
                                   + " (is it open, or read-only?)");

    return juce::Result::ok();
}

//==============================================================================
BundlePlan planBundle (const juce::XmlElement& chainXml)
{
    BundlePlan plan;

    for (auto* slotXml : chainXml.getChildWithTagNameIterator ("SLOT"))
    {
        bool parsed = false;
        auto desc = descriptionOf (*slotXml, parsed);

        if (! parsed || desc.fileOrIdentifier == nvAfxIdentifier)
            continue;   // nothing to copy for the built-in node

        const juce::File binary (desc.fileOrIdentifier);

        if (! binary.exists())
        {
            plan.skipped.add (desc.name + " - not installed here, nothing to copy");
            continue;
        }

        // The same plugin can appear twice in one chain.
        bool alreadyPlanned = false;

        for (auto& item : plan.items)
            if (item.source == binary)
                alreadyPlanned = true;

        if (alreadyPlanned)
            continue;

        BundleItem item;
        item.source        = binary;
        item.isDirectory   = binary.isDirectory();
        item.format        = desc.pluginFormatName;
        item.name          = desc.name;
        item.uniqueId      = desc.uniqueId;
        item.deprecatedUid = desc.deprecatedUid;
        item.storedName    = juce::String (desc.pluginFormatName == "VST3" ? kBundleVst3Prefix
                                                                           : kBundleVstPrefix)
                           + binary.getFileName();

        if (item.isDirectory)
            for (auto& child : binary.findChildFiles (juce::File::findFiles, true))
                item.bytes += child.getSize();
        else
            item.bytes = binary.getSize();

        plan.totalBytes += item.bytes;
        plan.items.add (item);
    }

    return plan;
}

void addBundleIndex (juce::XmlElement& document, const BundlePlan& plan)
{
    auto* bundle = document.createNewChildElement ("BUNDLE");

    for (auto& item : plan.items)
    {
        auto* binary = bundle->createNewChildElement ("BINARY");
        binary->setAttribute ("format", item.format);
        binary->setAttribute ("name", item.name);
        binary->setAttribute ("uniqueId", juce::String::toHexString (item.uniqueId));
        binary->setAttribute ("uid", juce::String::toHexString (item.deprecatedUid));
        binary->setAttribute ("entry", item.storedName);
        binary->setAttribute ("isDirectory", item.isDirectory);
        binary->setAttribute ("bytes", juce::String (item.bytes));
    }
}

juce::Result writeBundleToFile (const juce::File& destination, const juce::String& documentText,
                                const BundlePlan& plan)
{
    juce::ZipFile::Builder builder;

    builder.addEntry (std::make_unique<juce::MemoryInputStream> (documentText.toRawUTF8(),
                                                                 documentText.getNumBytesAsUTF8(), true),
                      9, kBundleXmlEntry, juce::Time::getCurrentTime());

    for (auto& item : plan.items)
    {
        if (! item.isDirectory)
        {
            builder.addFile (item.source, 9, item.storedName);
            continue;
        }

        // ZipFile::Builder does not walk directories, and a VST3 "file" is often a
        // bundle folder. Stored names are written verbatim, so they must use
        // forward slashes to be readable outside JUCE.
        for (auto& child : item.source.findChildFiles (juce::File::findFiles, true))
            builder.addFile (child, 9, item.storedName + "/"
                                       + child.getRelativePathFrom (item.source).replaceCharacter ('\\', '/'));
    }

    juce::TemporaryFile temporary (destination);

    {
        juce::FileOutputStream out (temporary.getFile());

        if (out.failedToOpen())
            return juce::Result::fail ("Could not write to " + temporary.getFile().getFullPathName());

        double progress = 0.0;

        if (! builder.writeToStream (out, &progress))
            return juce::Result::fail ("Could not write the plugin binaries into the profile.");
    }

    if (! temporary.overwriteTargetFileWithTemporary())
        return juce::Result::fail ("Could not save " + destination.getFullPathName()
                                   + " (is it open, or read-only?)");

    return juce::Result::ok();
}

//==============================================================================
namespace
{
    bool looksLikeZip (const juce::File& source)
    {
        juce::FileInputStream in (source);

        if (in.failedToOpen())
            return false;

        char magic[4] = {};
        return in.read (magic, 4) == 4
            && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4;
    }

    // Every entry is checked before a single byte is written. A bundle arrives by
    // email: one bad entry condemns the whole thing rather than being skipped.
    juce::Result validateBundleEntries (juce::ZipFile& zip)
    {
        const auto numEntries = zip.getNumEntries();

        if (numEntries <= 0)
            return juce::Result::fail ("That bundle is empty or corrupt.");

        if (numEntries > kMaxBundleEntries)
            return juce::Result::fail ("That bundle holds " + juce::String (numEntries)
                                       + " files, which is far more than a plugin bundle should.");

        juce::int64 total = 0;
        bool sawDocument = false;

        for (int i = 0; i < numEntries; ++i)
        {
            auto* entry = zip.getEntry (i);

            if (entry == nullptr)
                return juce::Result::fail ("That bundle is corrupt.");

            const auto name = entry->filename;

            if (entry->isSymbolicLink)
                return juce::Result::fail ("That bundle contains a symbolic link (\"" + name
                                           + "\"), which is not something a plugin bundle needs.");

            if (name.contains ("..") || name.contains (":")
                || name.startsWithChar ('/') || name.startsWithChar ('\\'))
                return juce::Result::fail ("That bundle contains an entry that tries to write outside "
                                           "the import folder (\"" + name + "\").");

            if (name != kBundleXmlEntry
                && ! name.startsWith (kBundleVst3Prefix) && ! name.startsWith (kBundleVstPrefix))
                return juce::Result::fail ("That bundle contains an unexpected entry (\"" + name + "\").");

            if (name == kBundleXmlEntry)
                sawDocument = true;

            total += entry->uncompressedSize;

            if (total > kMaxBundleBytes)
                return juce::Result::fail ("That bundle unpacks to more than "
                                           + juce::File::descriptionOfSizeInBytes (kMaxBundleBytes) + ".");
        }

        if (! sawDocument)
            return juce::Result::fail ("That bundle carries no profile.");

        return juce::Result::ok();
    }

    juce::String readDocumentText (const juce::File& source, juce::String& error)
    {
        if (! looksLikeZip (source))
        {
            if (source.getSize() > kMaxDocumentBytes)
            {
                error = "That file is far too large to be a MicHost profile ("
                      + juce::File::descriptionOfSizeInBytes (source.getSize()) + ").";
                return {};
            }

            return source.loadFileAsString();
        }

        juce::ZipFile zip (source);
        const auto index = zip.getIndexOfFileName (kBundleXmlEntry);

        if (index < 0)
        {
            error = "That is not a MicHost profile.";
            return {};
        }

        if (auto* entry = zip.getEntry (index))
            if (entry->uncompressedSize > kMaxDocumentBytes)
            {
                error = "That bundle's profile is implausibly large.";
                return {};
            }

        std::unique_ptr<juce::InputStream> stream (zip.createStreamForEntry (index));

        if (stream == nullptr)
        {
            error = "That bundle's profile could not be read.";
            return {};
        }

        return stream->readEntireStreamAsString();
    }
}

LoadResult loadDocument (const juce::File& source)
{
    LoadResult result;

    if (! source.existsAsFile())
    {
        result.error = "That file does not exist.";
        return result;
    }

    if (source.getSize() <= 0)
    {
        result.error = "That file is empty.";
        return result;
    }

    result.hasBundle = looksLikeZip (source);

    const auto text = readDocumentText (source, result.error);

    if (result.error.isNotEmpty())
        return result;

    juce::XmlDocument xml (text);
    auto document = xml.getDocumentElementIfTagMatches (kRootTag);

    if (document == nullptr)
    {
        auto parseError = xml.getLastParseError();

        result.error = parseError.isNotEmpty() ? "That file could not be read: " + parseError
                                               : "That is not a MicHost profile.";
        return result;
    }

    result.schemaVersion       = document->getIntAttribute ("version", 0);
    result.writtenByAppVersion = document->getStringAttribute ("appVersion");
    result.createdOn           = document->getStringAttribute ("created");
    result.platform            = document->getStringAttribute ("platform");

    if (result.schemaVersion <= 0)
    {
        result.error = "That profile carries no format version, so it cannot be read safely.";
        return result;
    }

    // Refuse a newer schema rather than best-effort parsing it: a later version
    // could change what a <SLOT> means, and quietly building the wrong chain is
    // worse than declining to build one.
    if (result.schemaVersion > kSchemaVersion)
    {
        result.error = "That profile was written by a newer MicHost (profile format "
                     + juce::String (result.schemaVersion) + ", this build understands "
                     + juce::String (kSchemaVersion) + ")"
                     + (result.writtenByAppVersion.isNotEmpty()
                            ? " - it came from MicHost " + result.writtenByAppVersion + "." : ".")
                     + " Update MicHost to import it.";
        return result;
    }

    auto* chainXml = document->getChildByName ("CHAIN");

    if (chainXml == nullptr)
    {
        result.error = "That profile carries no plugin chain.";
        return result;
    }

    result.payload.chain = std::make_unique<juce::XmlElement> (*chainXml);

    if (auto* paths = document->getChildByName ("SEARCHPATHS"))
    {
        for (auto* path : paths->getChildWithTagNameIterator ("PATH"))
        {
            auto directory = path->getStringAttribute ("dir");

            if (directory.isEmpty())
                continue;

            if (path->getStringAttribute ("format") == "VST3")
                result.payload.searchPathsVst3.addIfNotAlreadyThere (directory);
            else
                result.payload.searchPathsVst.addIfNotAlreadyThere (directory);
        }
    }

    if (auto* prefs = document->getChildByName ("PREFS"))
    {
        result.payload.monitorEnabled = prefs->getBoolAttribute ("monitorEnabled", false);
        result.payload.monitorGain    = juce::jlimit (0.0f, 1.0f,
                                                      (float) prefs->getDoubleAttribute ("monitorGain", 1.0));
    }

    if (auto* bundle = document->getChildByName ("BUNDLE"))
        for (auto* binary : bundle->getChildWithTagNameIterator ("BINARY"))
            result.bundledPluginKeys.add (bundleKeyFor (binary->getStringAttribute ("format"),
                                                        binary->getStringAttribute ("uniqueId").getHexValue32(),
                                                        binary->getStringAttribute ("uid").getHexValue32()));

    return result;
}

LoadResult loadForImport (const juce::File& source, const juce::File& stagingDir)
{
    auto result = loadDocument (source);

    if (result.error.isNotEmpty() || ! result.hasBundle)
        return result;

    juce::ZipFile zip (source);

    auto validated = validateBundleEntries (zip);

    if (validated.failed())
    {
        result.error = validated.getErrorMessage();
        return result;
    }

    stagingDir.deleteRecursively();

    if (! stagingDir.createDirectory())
    {
        result.error = "Could not prepare " + stagingDir.getFullPathName() + " to unpack the bundle.";
        return result;
    }

    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        auto extracted = zip.uncompressEntry (i, stagingDir, true);

        if (extracted.failed())
        {
            result.error = "That bundle could not be unpacked: " + extracted.getErrorMessage();
            return result;
        }
    }

    // Re-read the index from the document we already parsed, this time pairing
    // each entry with the file it was unpacked to.
    const auto text = readDocumentText (source, result.error);

    if (result.error.isNotEmpty())
        return result;

    juce::XmlDocument xml (text);

    if (auto document = xml.getDocumentElementIfTagMatches (kRootTag))
        if (auto* bundle = document->getChildByName ("BUNDLE"))
            for (auto* binary : bundle->getChildWithTagNameIterator ("BINARY"))
            {
                StagedBinary staged;
                staged.format        = binary->getStringAttribute ("format");
                staged.name          = binary->getStringAttribute ("name");
                staged.uniqueId      = binary->getStringAttribute ("uniqueId").getHexValue32();
                staged.deprecatedUid = binary->getStringAttribute ("uid").getHexValue32();
                staged.isDirectory   = binary->getBoolAttribute ("isDirectory", false);
                staged.staged        = stagingDir.getChildFile (binary->getStringAttribute ("entry"));

                if (staged.staged.exists())
                    result.binaries.add (staged);
            }

    return result;
}

//==============================================================================
bool decodeStateBlob (const juce::String& base64, juce::MemoryBlock& out, juce::String& why)
{
    out.reset();

    if (base64.isEmpty())
        return true;    // nothing was saved for this plugin - not a failure

    const auto dot = base64.indexOfChar ('.');

    if (dot <= 0)
    {
        why = "the saved settings are not in MicHost's format";
        return false;
    }

    const auto declaredSize = base64.substring (0, dot);

    // containsOnly() is what rejects "-1." before getLargeIntValue() sees it.
    if (! declaredSize.containsOnly ("0123456789"))
    {
        why = "the saved settings declare an impossible size";
        return false;
    }

    const auto bytes = declaredSize.getLargeIntValue();

    if (bytes > kMaxStateBlobBytes)
    {
        why = "the saved settings claim to be " + juce::File::descriptionOfSizeInBytes (bytes) + " long";
        return false;
    }

    if (! out.fromBase64Encoding (base64))
    {
        why = "the saved settings could not be decoded";
        return false;
    }

    return true;
}

bool vst2ChunkMatchesUid (const juce::MemoryBlock& state, int uniqueId, juce::String& why)
{
    if (uniqueId == 0 || state.getSize() == 0)
        return true;    // nothing to compare against

    // FXB/FXP layout: 'CcnK' at 0, then chunk size, fxMagic, version, and the
    // plugin's own id at offset 16, big-endian.
    if (state.getSize() < 20)
    {
        why = "the saved settings are too short to be a VST2 bank";
        return false;
    }

    auto* bytes = static_cast<const juce::uint8*> (state.getData());

    if (bytes[0] != 'C' || bytes[1] != 'c' || bytes[2] != 'n' || bytes[3] != 'K')
    {
        why = "the saved settings are not a VST2 bank";
        return false;
    }

    const auto fxId = (int) juce::ByteOrder::bigEndianInt (bytes + 16);

    if (fxId != uniqueId)
    {
        why = "the saved settings belong to a different plugin";
        return false;
    }

    return true;
}

} // namespace michost::profile
