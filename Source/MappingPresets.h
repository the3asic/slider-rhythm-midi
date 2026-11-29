#pragma once

#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>
#include "DrumMaps.h"
#include "SafeFileIO.h"
#include "SequencerEngine.h"

namespace mappingpresets {

constexpr int kCurrentFormatVersion = 2;

struct TrackMapping {
    std::string name = "TRACK";
    int midiNote = 36;
    int midiChannel = 10;
    sliderseq::ModShape modShape = sliderseq::ModShape::rampUp;
    double gateTicks = 24.0;
    uint16_t chokeMask = 0;
    int activeZones = 12;
    int groove = 100;
    sliderseq::EndZoneMode topMode = sliderseq::EndZoneMode::thru;
    sliderseq::MidRouteMode midMode = sliderseq::MidRouteMode::gen;
    sliderseq::EndZoneMode bottomMode = sliderseq::EndZoneMode::block;
    int macroZoneCount = 1;
    std::array<sliderseq::MacroZone, sliderseq::maxMacroZones> macroZones = sliderseq::makeDefaultMacroZones();

    bool operator== (const TrackMapping& o) const noexcept {
        if (name != o.name
            || midiNote != o.midiNote
            || midiChannel != o.midiChannel
            || modShape != o.modShape
            || std::abs (gateTicks - o.gateTicks) >= 1e-4
            || chokeMask != o.chokeMask
            || activeZones != o.activeZones
            || groove != o.groove
            || topMode != o.topMode
            || midMode != o.midMode
            || bottomMode != o.bottomMode
            || macroZoneCount != o.macroZoneCount)
            return false;
        const int cnt = std::clamp (macroZoneCount, 1, sliderseq::maxMacroZones);
        for (int z = 0; z < cnt; ++z)
            if (! (macroZones[static_cast<size_t> (z)] == o.macroZones[static_cast<size_t> (z)]))
                return false;
        return true;
    }
};

struct Preset {
    std::string id;       // Stable identifier ("factory:gm", "user:<uuid>", etc.)
    std::string name;     // Display name
    bool isFactory = false;
    int trackCount = 4;
    std::array<TrackMapping, sliderseq::maxTracks> tracks {};
    juce::File file;      // Populated lazily for user presets
    uint64_t diskContentHash = 0; // FNV-1a hash of the XML loaded/saved for conflict detection
};

inline juce::File folder() {
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("Slider Rhythm MIDI").getChildFile ("Mapping Presets");
}

inline Preset captureFromState (const sliderseq::State& state, std::string id, std::string name, bool isFactory = false) {
    Preset p;
    p.id = std::move (id);
    p.name = std::move (name);
    p.isFactory = isFactory;
    p.trackCount = std::clamp (state.trackCount, 1, sliderseq::maxTracks);
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& t = state.tracks[static_cast<size_t> (i)];
        p.tracks[static_cast<size_t> (i)] = {
            t.name, t.midiNote, t.midiChannel, t.modShape,
            safeio::safeFiniteClamp (t.gateTicks, 6.0, 288.0, 24.0),
            t.chokeMask, t.activeZones, t.groove,
            t.topMode, t.midMode, t.bottomMode,
            std::clamp (t.macroZoneCount, 1, sliderseq::maxMacroZones), t.macroZones
        };
    }
    return p;
}

inline void applyToState (const Preset& preset, sliderseq::State& state) {
    state.trackCount = std::clamp (preset.trackCount, 1, sliderseq::maxTracks);
    // Apply across all 16 tracks consistently so expanding trackCount later preserves full preset mapping.
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& m = preset.tracks[static_cast<size_t> (i)];
        auto& t = state.tracks[static_cast<size_t> (i)];
        const int oldZones = t.activeZones;
        const auto oldBot = t.bottomMode;
        const auto oldTop = t.topMode;
        const int oldSlot = t.slot;

        t.name = m.name;
        t.midiNote = std::clamp (m.midiNote, 0, 127);
        t.midiChannel = std::clamp (m.midiChannel, 1, 16);
        t.modShape = m.modShape;
        t.gateTicks = safeio::safeFiniteClamp (m.gateTicks, 6.0, 288.0, 24.0);
        t.chokeMask = static_cast<uint16_t> (m.chokeMask & ~(1u << static_cast<unsigned> (i)));
        t.activeZones = std::clamp (m.activeZones, 1, sliderseq::slotsPerTrack);
        t.topMode = m.topMode;
        t.midMode = m.midMode;
        t.bottomMode = m.bottomMode;
        t.groove = std::clamp (m.groove, 0, 100);
        t.macroZoneCount = std::clamp (m.macroZoneCount, 1, sliderseq::maxMacroZones);
        for (int z = 0; z < sliderseq::maxMacroZones; ++z)
            t.macroZones[static_cast<size_t> (z)] = sliderseq::sanitizeMacroZone (m.macroZones[static_cast<size_t> (z)]);
        // Preserve semantic TOP / MID / BOT position when applying a preset with different zone counts.
        t.slot = sliderseq::remapSlotForConfigChange (oldSlot, oldZones, oldBot, oldTop,
                                                      t.activeZones, t.bottomMode, t.topMode);
        if (sliderseq::isTrackGeneratingZone (t.slot, t.activeZones, t.bottomMode, t.topMode))
            t.lastPatternSlot = t.slot;
        else
            t.lastPatternSlot = std::clamp (t.lastPatternSlot, 1, t.activeZones);
    }
}

inline bool matchesState (const Preset& preset, const sliderseq::State& state) noexcept {
    if (preset.trackCount != state.trackCount)
        return false;
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& m = preset.tracks[static_cast<size_t> (i)];
        const auto& t = state.tracks[static_cast<size_t> (i)];
        const TrackMapping cur {
            t.name, t.midiNote, t.midiChannel, t.modShape,
            safeio::safeFiniteClamp (t.gateTicks, 6.0, 288.0, 24.0),
            t.chokeMask, t.activeZones, t.groove,
            t.topMode, t.midMode, t.bottomMode,
            std::clamp (t.macroZoneCount, 1, sliderseq::maxMacroZones), t.macroZones
        };
        if (! (cur == m))
            return false;
    }
    return true;
}

inline Preset makeFactoryPreset (const char* id, const char* name, drummaps::Preset dm) {
    auto state = sliderseq::makeDefaultState();
    drummaps::apply (state, dm);
    return captureFromState (state, id, name, true);
}

inline Preset makeDefaultKitPreset() {
    return captureFromState (sliderseq::makeDefaultState(), "factory:default4", "Default 4-Piece Kit", true);
}

inline std::vector<Preset> factoryPresets() {
    return {
        makeDefaultKitPreset(),
        makeFactoryPreset ("factory:gm", "GM (Logic / AD2 GM)", drummaps::Preset::gm),
        makeFactoryPreset ("factory:chromatic", "Chromatic 12 Pads", drummaps::Preset::chromatic),
        makeFactoryPreset ("factory:ad2", "XLN Addictive Drums 2", drummaps::Preset::ad2Standard),
        makeFactoryPreset ("factory:xo", "XLN XO (8 Slots)", drummaps::Preset::xo),
        makeFactoryPreset ("factory:drumrack16", "Ableton Drum Rack / Bitwig (16 Pads)", drummaps::Preset::drumRack16)
    };
}

// Unified track mapping XML parser used by both disk user presets and project state restore.
// Accepts optional legacy route defaults (so migrated v4 GEN+THRU baselines preserve their migrated routing).
inline void parseTrackMappingElement (const juce::XmlElement& elem, int idx, int formatVersion, TrackMapping& m,
                                      sliderseq::EndZoneMode fallbackTop = sliderseq::EndZoneMode::thru,
                                      sliderseq::MidRouteMode fallbackMid = sliderseq::MidRouteMode::gen,
                                      sliderseq::EndZoneMode fallbackBottom = sliderseq::EndZoneMode::block) {
    m.name = elem.getStringAttribute ("name", "TRACK").toStdString();
    m.midiNote = std::clamp (elem.getIntAttribute ("note", 36), 0, 127);
    m.midiChannel = std::clamp (elem.getIntAttribute ("channel", 10), 1, 16);
    m.modShape = sliderseq::clampModShape (elem.getIntAttribute ("modShape", 0));
    m.gateTicks = safeio::parseFiniteDoubleAttr (elem, "gateTicks", 24.0, 6.0, 288.0);
    m.chokeMask = static_cast<uint16_t> (elem.getIntAttribute ("chokeMask", 0) & 0xffff)
                & static_cast<uint16_t> (~(1u << static_cast<unsigned> (idx)));
    m.activeZones = std::clamp (elem.getIntAttribute ("activeZones", 12), 1, sliderseq::slotsPerTrack);
    m.groove = std::clamp (elem.getIntAttribute ("groove", 100), 0, 100);
    // Version 1 presets predate TOP/MID/0 routing: use supplied legacy fallback (defaults to TOP=OFF).
    const int defaultTop = formatVersion < 2
        ? static_cast<int> (sliderseq::EndZoneMode::off)
        : static_cast<int> (fallbackTop);
    m.topMode = elem.hasAttribute ("topMode")
        ? sliderseq::clampEndZoneMode (elem.getIntAttribute ("topMode", defaultTop))
        : static_cast<sliderseq::EndZoneMode> (defaultTop);
    m.midMode = elem.hasAttribute ("midMode")
        ? sliderseq::clampMidRouteMode (elem.getIntAttribute ("midMode", static_cast<int> (fallbackMid)))
        : fallbackMid;
    m.bottomMode = elem.hasAttribute ("bottomMode")
        ? sliderseq::clampEndZoneMode (elem.getIntAttribute ("bottomMode", static_cast<int> (fallbackBottom)))
        : fallbackBottom;
    m.macroZoneCount = 1;
    m.macroZones = sliderseq::makeDefaultMacroZones();
    int parsedZones = 0;
    for (auto* zEl : elem.getChildIterator()) {
        if (! zEl->hasTagName ("MacroZone")) continue;
        const int zIdx = zEl->getIntAttribute ("index", parsedZones);
        if (zIdx < 0 || zIdx >= sliderseq::maxMacroZones) continue;
        sliderseq::MacroZone z;
        z.startPct = zEl->getIntAttribute ("start", 0);
        z.endPct = zEl->getIntAttribute ("end", 100);
        z.target = sliderseq::clampMacroTarget (zEl->getIntAttribute ("target", 0));
        z.targetValue = zEl->getIntAttribute ("value", 0);
        m.macroZones[static_cast<size_t> (zIdx)] = sliderseq::sanitizeMacroZone (z);
        parsedZones = std::max (parsedZones, zIdx + 1);
    }
    if (parsedZones > 0)
        m.macroZoneCount = std::clamp (elem.getIntAttribute ("macroZoneCount", parsedZones), 1, sliderseq::maxMacroZones);
}

inline void writeTrackMappingElement (juce::XmlElement& elem, int idx, const TrackMapping& m) {
    elem.setAttribute ("index", idx);
    elem.setAttribute ("name", juce::String (m.name));
    elem.setAttribute ("note", std::clamp (m.midiNote, 0, 127));
    elem.setAttribute ("channel", std::clamp (m.midiChannel, 1, 16));
    elem.setAttribute ("modShape", static_cast<int> (m.modShape));
    elem.setAttribute ("gateTicks", safeio::safeFiniteClamp (m.gateTicks, 6.0, 288.0, 24.0));
    elem.setAttribute ("chokeMask", static_cast<int> (m.chokeMask & static_cast<uint16_t> (~(1u << static_cast<unsigned> (idx)))));
    elem.setAttribute ("activeZones", std::clamp (m.activeZones, 1, sliderseq::slotsPerTrack));
    elem.setAttribute ("groove", std::clamp (m.groove, 0, 100));
    elem.setAttribute ("topMode", static_cast<int> (m.topMode));
    elem.setAttribute ("midMode", static_cast<int> (m.midMode));
    elem.setAttribute ("bottomMode", static_cast<int> (m.bottomMode));
    const int zCount = std::clamp (m.macroZoneCount, 1, sliderseq::maxMacroZones);
    elem.setAttribute ("macroZoneCount", zCount);
    for (int z = 0; z < zCount; ++z) {
        const auto mz = sliderseq::sanitizeMacroZone (m.macroZones[static_cast<size_t> (z)]);
        auto* zEl = elem.createNewChildElement ("MacroZone");
        zEl->setAttribute ("index", z);
        zEl->setAttribute ("start", mz.startPct);
        zEl->setAttribute ("end", mz.endPct);
        zEl->setAttribute ("target", static_cast<int> (mz.target));
        zEl->setAttribute ("value", mz.targetValue);
    }
}

inline std::vector<Preset> loadUserPresets (const juce::File& directory = folder()) {
    std::vector<Preset> out;
    if (! directory.isDirectory()) return out;
    for (const auto& file : directory.findChildFiles (juce::File::findFiles, false, "*.xml")) {
        const auto text = file.loadFileAsString();
        const auto xml = juce::XmlDocument::parse (text);
        if (xml == nullptr || ! xml->hasTagName ("SliderRhythmMappingPreset"))
            continue;
        const int formatVer = xml->getIntAttribute ("version", 0);
        // Reject corrupt (<= 0) and unsupported future (> kCurrentFormatVersion) preset schemas.
        if (formatVer < 1 || formatVer > kCurrentFormatVersion) continue;
        const auto name = xml->getStringAttribute ("name").trim();
        if (name.isEmpty()) continue;

        Preset p = makeDefaultKitPreset();
        p.isFactory = false;
        p.file = file;
        p.diskContentHash = safeio::fnv1a64 (text.toStdString());
        p.id = xml->getStringAttribute ("id", "user:" + file.getFileNameWithoutExtension()).toStdString();
        p.name = name.toStdString();
        p.trackCount = std::clamp (xml->getIntAttribute ("trackCount", 4), 1, sliderseq::maxTracks);

        std::array<bool, sliderseq::maxTracks> seenIdx {};
        bool duplicateIdx = false;
        for (auto* elem : xml->getChildIterator()) {
            if (! elem->hasTagName ("Track")) continue;
            const int idx = elem->getIntAttribute ("index", -1);
            if (idx < 0 || idx >= sliderseq::maxTracks) continue;
            if (seenIdx[static_cast<size_t> (idx)]) { duplicateIdx = true; break; }
            seenIdx[static_cast<size_t> (idx)] = true;
            parseTrackMappingElement (*elem, idx, formatVer, p.tracks[static_cast<size_t> (idx)]);
        }
        if (duplicateIdx) continue;
        out.push_back (std::move (p));
    }
    std::sort (out.begin(), out.end(), [] (const Preset& a, const Preset& b) {
        return juce::String (a.name).compareNatural (juce::String (b.name)) < 0;
    });
    return out;
}

// Lazily re-associates a restored user Mapping Preset with its on-disk XML file by stable ID (with hash).
inline juce::File findUserPresetFileById (const std::string& presetId, const juce::File& directory = folder(),
                                          uint64_t* outDiskHash = nullptr) {
    if (presetId.empty() || ! directory.isDirectory()) return {};
    for (const auto& p : loadUserPresets (directory)) {
        if (p.id == presetId && p.file.existsAsFile()) {
            if (outDiskHash != nullptr) *outDiskHash = p.diskContentHash;
            return p.file;
        }
    }
    return {};
}

inline bool hasDiskConflict (const Preset& preset) {
    if (preset.isFactory || preset.diskContentHash == 0 || ! preset.file.existsAsFile())
        return false;
    const uint64_t liveHash = safeio::fnv1a64 (preset.file.loadFileAsString().toStdString());
    return liveHash != preset.diskContentHash;
}

inline std::vector<Preset> allPresets (const juce::File& userDir = folder()) {
    auto list = factoryPresets();
    auto user = loadUserPresets (userDir);
    list.insert (list.end(), std::make_move_iterator (user.begin()), std::make_move_iterator (user.end()));
    return list;
}

inline bool saveUserPreset (Preset& preset, const juce::File& directory = folder()) {
    if (directory.createDirectory().failed())
        return false;
    if (preset.id.empty() || preset.isFactory) {
        const auto uid = juce::Uuid().toString();
        preset.id = "user:" + uid.toStdString();
        preset.isFactory = false;
        preset.file = directory.getChildFile (uid + ".xml");
    } else if (preset.file == juce::File {}) {
        const auto safeStem = safeio::sanitizePathSegment (juce::String (preset.name), juce::Uuid().toString());
        preset.file = directory.getChildFile (safeStem + ".xml");
    }

    juce::XmlElement root ("SliderRhythmMappingPreset");
    root.setAttribute ("version", kCurrentFormatVersion);
    root.setAttribute ("id", juce::String (preset.id));
    root.setAttribute ("name", juce::String (preset.name));
    root.setAttribute ("trackCount", std::clamp (preset.trackCount, 1, sliderseq::maxTracks));
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        auto* elem = root.createNewChildElement ("Track");
        writeTrackMappingElement (*elem, i, preset.tracks[static_cast<size_t> (i)]);
    }
    const auto xmlStr = root.toString();
    if (! safeio::atomicWriteText (preset.file, xmlStr))
        return false;
    preset.diskContentHash = safeio::fnv1a64 (xmlStr.toStdString());
    return true;
}

inline bool deleteUserPreset (const Preset& preset) {
    if (preset.isFactory || ! preset.file.existsAsFile())
        return false;
    return preset.file.moveToTrash();
}

} // namespace mappingpresets
