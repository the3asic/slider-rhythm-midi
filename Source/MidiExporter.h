#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include "SequencerEngine.h"

namespace midiexporter {

inline bool isValidTimeSigDenominator (int den) noexcept {
    return den >= 1 && den <= 256 && (den & (den - 1)) == 0;
}

// Exports current pattern snapshot to a Standard MIDI File.
// - startTick: optional musical timeline start (e.g. host loop start) so odd-length patterns preserve exact phase;
//   emitted events are shifted cleanly to [0, totalTicks].
// - singleTrackIndex: >= 0 exports ONLY that track (bypassing live Solo/Mute interference), -1 exports all audible tracks.
inline juce::MidiFile buildMidiFile (const sliderseq::State& state,
                                     int bars = 4,
                                     double bpm = 120.0,
                                     int timeSigNumerator = 4,
                                     int timeSigDenominator = 4,
                                     double startTick = 0.0,
                                     int singleTrackIndex = -1) {
    const int clampedBars = std::clamp (bars, 1, 16);
    const int num = std::clamp (timeSigNumerator, 1, 32);
    const int den = isValidTimeSigDenominator (timeSigDenominator) ? timeSigDenominator : 4;
    // Clamp only to valid MIDI 24-bit microseconds-per-quarter range (~3.58..1000 BPM).
    const double safeBpm = std::isfinite (bpm) ? std::clamp (bpm, 4.0, 1000.0) : 120.0;
    const double safeStart = (std::isfinite (startTick) && startTick >= 0.0) ? startTick : 0.0;
    const double quartersPerBar = static_cast<double> (num) * (4.0 / static_cast<double> (den));
    const double totalTicks = static_cast<double> (clampedBars) * quartersPerBar * static_cast<double> (sliderseq::ticksPerQuarter);

    juce::MidiFile file;
    file.setTicksPerQuarterNote (sliderseq::ticksPerQuarter);

    juce::MidiMessageSequence seq;
    const int microsecondsPerQuarter = std::clamp (static_cast<int> (std::lround (60000000.0 / safeBpm)), 1, 0x00ffffff);
    seq.addEvent (juce::MidiMessage::tempoMetaEvent (microsecondsPerQuarter), 0.0);
    seq.addEvent (juce::MidiMessage::timeSignatureMetaEvent (num, den), 0.0);

    sliderseq::State exportState = state;
    if (singleTrackIndex >= 0 && singleTrackIndex < std::clamp (exportState.trackCount, 1, sliderseq::maxTracks)) {
        for (int i = 0; i < exportState.trackCount; ++i) {
            auto& tr = exportState.tracks[static_cast<size_t> (i)];
            tr.solo = (i == singleTrackIndex);
            tr.muted = (i != singleTrackIndex);
        }
    }

    // Unbounded offline rendering so dense 16-track 8-bar exports never silently truncate.
    const auto renderState = sliderseq::toRenderState (exportState, sliderseq::PlaybackMode::gen);
    sliderseq::RenderWindowContext ctx;
    ctx.barLengthTicks = quartersPerBar * static_cast<double> (sliderseq::ticksPerQuarter);
    ctx.barOriginTick = safeStart;
    ctx.hasLoopBounds = true;
    ctx.loopStartTick = safeStart;
    ctx.loopEndTick = safeStart + totalTicks;

    const auto onsets = sliderseq::renderOnsetsVector (renderState, safeStart, safeStart + totalTicks, ctx);

    std::map<std::pair<int, int>, double> activeOffTick;
    for (const auto& ev : onsets) {
        const double relTick = ev.absoluteTick - safeStart;
        const double onTick = std::clamp (relTick, 0.0, std::max (0.0, totalTicks - 1e-3));
        const auto key = std::make_pair (ev.channel, ev.note);
        if (auto it = activeOffTick.find (key); it != activeOffTick.end()) {
            const double prevOff = std::min (it->second, onTick);
            seq.addEvent (juce::MidiMessage::noteOff (ev.channel, ev.note), prevOff);
            activeOffTick.erase (it);
        }
        seq.addEvent (juce::MidiMessage::noteOn (ev.channel, ev.note, static_cast<juce::uint8> (ev.velocity)), onTick);
        // Allow trailing notes to sustain cleanly all the way to the exact clip boundary (EOT).
        activeOffTick[key] = std::min (onTick + std::max (1.0, ev.gateTicks), totalTicks);
    }
    for (const auto& [key, offTick] : activeOffTick)
        seq.addEvent (juce::MidiMessage::noteOff (key.first, key.second), offTick);

    // Explicit End-of-Track at exact requested clip length so sparse or empty clips keep exact bar length.
    seq.addEvent (juce::MidiMessage::endOfTrack(), totalTicks);
    seq.sort();
    seq.updateMatchedPairs();
    file.addTrack (seq);
    return file;
}

inline bool writeMidiFile (const sliderseq::State& state,
                           const juce::File& destination,
                           int bars = 4,
                           double bpm = 120.0,
                           int timeSigNumerator = 4,
                           int timeSigDenominator = 4,
                           double startTick = 0.0,
                           int singleTrackIndex = -1) {
    if (destination.getParentDirectory().createDirectory().failed())
        return false;

    const auto file = buildMidiFile (state, bars, bpm, timeSigNumerator, timeSigDenominator, startTick, singleTrackIndex);
    const auto tmpFile = destination.getSiblingFile (destination.getFileName() + ".tmp." + juce::Uuid().toString());
    bool wroteOk = false;
    {
        juce::FileOutputStream stream (tmpFile);
        if (stream.openedOk()
            && stream.setPosition (0)
            && ! stream.truncate().failed()
            && file.writeTo (stream)) {
            stream.flush();
            wroteOk = ! stream.getStatus().failed();
        }
    }
    if (! wroteOk) {
        tmpFile.deleteFile();
        return false;
    }

    // Atomic same-volume replacement that preserves an existing destination if the rename fails.
    bool movedOk = false;
#if JUCE_WINDOWS
    movedOk = ::MoveFileExW (tmpFile.getFullPathName().toWideCharPointer(),
                             destination.getFullPathName().toWideCharPointer(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    movedOk = (std::rename (tmpFile.getFullPathName().toRawUTF8(),
                            destination.getFullPathName().toRawUTF8()) == 0);
#endif
    if (! movedOk) {
        tmpFile.deleteFile();
        return false;
    }
    return destination.existsAsFile() && destination.getSize() > 0;
}

} // namespace midiexporter
