#pragma once

#include <juce_core/juce_core.h>
#include <algorithm>
#include <cstdlib>
#include "SafeFileIO.h"
#include "SequencerEngine.h"

namespace uiprefs {

constexpr int kCurrentSchemaVersion = 3;

struct Settings {
    bool darkMode = true;
    int scalePercent = 100;               // 75, 85, 100, 125
    bool verticalWheelControls = true;    // Vertical scroll wheel adjusts knobs/faders/boxes
    bool horizontalWheelControls = false; // Horizontal scroll wheel adjusts knobs/faders/boxes (default OFF for trackpad swipe)
    sliderseq::InputChannelMatch inputChannelMatch = sliderseq::InputChannelMatch::autoLiveCh1;

    bool operator== (const Settings& o) const noexcept {
        return darkMode == o.darkMode
            && scalePercent == o.scalePercent
            && verticalWheelControls == o.verticalWheelControls
            && horizontalWheelControls == o.horizontalWheelControls
            && inputChannelMatch == o.inputChannelMatch;
    }
};

inline juce::File settingsFile() {
    if (const char* overridePath = std::getenv ("SLIDER_UI_PREFS_PATH"); overridePath != nullptr && overridePath[0] != '\0')
        return juce::File (juce::String::fromUTF8 (overridePath));
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("Slider Rhythm MIDI").getChildFile ("ui_preferences.xml");
}

inline int clampScalePercent (int raw) noexcept {
    if (raw <= 80) return 75;
    if (raw <= 92) return 85;
    if (raw <= 112) return 100;
    return 125;
}

inline int64_t diskRevisionStamp (const juce::File& file = settingsFile()) {
    if (! file.existsAsFile())
        return 0;
    const int64_t mtime = file.getLastModificationTime().toMilliseconds();
    const int64_t size = file.getSize();
    return (mtime << 12) ^ size;
}

inline Settings load (const juce::File& file = settingsFile()) {
    Settings s;
    if (! file.existsAsFile())
        return s;
    const auto xml = juce::XmlDocument::parse (file);
    if (xml == nullptr || ! xml->hasTagName ("SliderRhythmUiPrefs"))
        return s;
    const int ver = xml->getIntAttribute ("version", 1);
    s.darkMode = (ver < 2 || ! xml->hasAttribute ("darkMode"))
        ? true
        : xml->getBoolAttribute ("darkMode", true);
    s.scalePercent = clampScalePercent (xml->getIntAttribute ("scalePercent", 100));
    s.verticalWheelControls = xml->getBoolAttribute ("verticalWheelControls", true);
    s.horizontalWheelControls = xml->getBoolAttribute ("horizontalWheelControls", false);
    s.inputChannelMatch = sliderseq::clampInputChannelMatch (xml->getIntAttribute ("inputChannelMatch", 0));
    return s;
}

inline bool save (const Settings& s, const juce::File& file = settingsFile()) {
    // Preserve unknown future schema version and attributes if reading a newer file.
    std::unique_ptr<juce::XmlElement> xml;
    if (file.existsAsFile()) {
        auto existing = juce::XmlDocument::parse (file);
        if (existing != nullptr && existing->hasTagName ("SliderRhythmUiPrefs"))
            xml = std::move (existing);
    }
    if (xml == nullptr)
        xml = std::make_unique<juce::XmlElement> ("SliderRhythmUiPrefs");
    const int existingVer = xml->getIntAttribute ("version", 0);
    xml->setAttribute ("version", std::max (kCurrentSchemaVersion, existingVer));
    xml->setAttribute ("darkMode", s.darkMode);
    xml->setAttribute ("scalePercent", clampScalePercent (s.scalePercent));
    xml->setAttribute ("verticalWheelControls", s.verticalWheelControls);
    xml->setAttribute ("horizontalWheelControls", s.horizontalWheelControls);
    xml->setAttribute ("inputChannelMatch", static_cast<int> (s.inputChannelMatch));
    return safeio::atomicWriteText (file, xml->toString());
}

// Field-level read-modify-write serialized across instances and processes.
// Aborts without mutating the file if the cross-process lock cannot be acquired, and returns
// the persisted state unchanged if saving fails.
template <typename MutateFn>
inline Settings updateAndSave (MutateFn&& mutate, const juce::File& file = settingsFile(), bool* savedOk = nullptr) {
    juce::InterProcessLock ipcLock ("SliderRhythmMidiUiPrefsLock");
    if (! ipcLock.enter (250)) {
        if (savedOk != nullptr) *savedOk = false;
        return load (file);
    }
    Settings latest = load (file);
    Settings candidate = latest;
    mutate (candidate);
    const bool ok = save (candidate, file);
    ipcLock.exit();
    if (savedOk != nullptr) *savedOk = ok;
    return ok ? candidate : latest;
}

} // namespace uiprefs
