#pragma once

#include <juce_core/juce_core.h>
#include "SafeFileIO.h"
#include "SequencerEngine.h"

namespace patternpresets {

inline juce::File folder() {
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("Slider Rhythm MIDI").getChildFile ("Pattern Presets");
}

inline juce::File trackFolder (const juce::String& trackName, int trackIndex,
                               const juce::File& directory = folder()) {
    const juce::String fallback = "TRACK " + juce::String (trackIndex + 1);
    return safeio::safeChildFolder (directory, trackName, fallback);
}

inline std::vector<sliderseq::Pattern> load (const juce::File& directory = folder()) {
    std::vector<sliderseq::Pattern> presets;
    for (const auto& file : directory.findChildFiles (juce::File::findFiles, false, "*.xml")) {
        const auto xml = juce::XmlDocument::parse (file);
        if (xml == nullptr || ! xml->hasTagName ("SliderRhythmPattern"))
            continue;

        const int version = xml->getIntAttribute ("version");
        if (version != 1 && version != 2 && version != 3)
            continue;
        const int grid = xml->getIntAttribute ("grid");
        const int length = xml->getIntAttribute ("length");
        const auto steps = xml->getStringAttribute ("steps");
        const auto name = xml->getStringAttribute ("name");
        const int subdivision = xml->getIntAttribute ("subdivision", grid);
        double parsedVelScale = 1.0;
        if (xml->hasAttribute ("velocityScale")) {
            if (! safeio::parseFiniteDoubleC (xml->getStringAttribute ("velocityScale"), parsedVelScale))
                continue;
        }
        const float velocityScale = static_cast<float> (std::clamp (parsedVelScale, 0.1, 2.0));
        if (grid < 1 || grid > 64 || length < 1 || length > (version == 1 ? 16 : grid)
            || subdivision < 1 || subdivision > 64
            || steps.length() != 64 || ! steps.containsOnly ("01") || name.isEmpty())
            continue;

        sliderseq::Pattern preset { name.toStdString(), grid,
            version == 1 ? sliderseq::legacyStepCount (grid, length) : length, {}, subdivision, velocityScale };
        for (int i = 0; i < steps.length(); ++i)
            preset.steps[static_cast<size_t> (i)] = steps[i] == '1';
        presets.push_back (std::move (preset));
    }
    std::sort (presets.begin(), presets.end(), [] (const auto& a, const auto& b) {
        return juce::String (a.name).compareNatural (juce::String (b.name)) < 0;
    });
    return presets;
}

inline bool save (const sliderseq::Pattern& preset, const juce::File& directory = folder()) {
    if (directory.createDirectory().failed())
        return false;

    const juce::String uid = juce::Uuid().toString();
    juce::XmlElement xml ("SliderRhythmPattern");
    xml.setAttribute ("version", 3);
    xml.setAttribute ("id", "user:" + uid);
    xml.setAttribute ("subdivision", std::clamp (preset.subdivision, 1, 64));
    xml.setAttribute ("name", juce::String (preset.name));
    xml.setAttribute ("grid", std::clamp (preset.grid, 1, 64));
    xml.setAttribute ("length", std::clamp (preset.length, 1, std::clamp (preset.grid, 1, 64)));
    xml.setAttribute ("velocityScale", static_cast<double> (safeio::safeFiniteClampFloat (preset.velocityScale, 0.1f, 2.0f, 1.0f)));
    juce::String steps;
    for (const auto enabled : preset.steps)
        steps += enabled ? "1" : "0";
    xml.setAttribute ("steps", steps);
    return safeio::atomicWriteText (directory.getChildFile (uid + ".xml"), xml.toString());
}

} // namespace patternpresets
