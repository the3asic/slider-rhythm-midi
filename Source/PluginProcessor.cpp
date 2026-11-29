#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "SafeFileIO.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <tuple>

namespace {
constexpr std::array<double, 5> kRates { 1.0 / 3.0, 0.5, 1.0, 2.0, 3.0 };
constexpr std::array<int, 5> kGrids { 12, 16, 32, 48, 64 };

inline void addNoteOnRaw (juce::MidiBuffer& buf, int channel, int note, int velocity, int sample) noexcept {
    const uint8_t bytes[3] {
        static_cast<uint8_t> (0x90u | static_cast<unsigned> (std::clamp (channel, 1, 16) - 1)),
        static_cast<uint8_t> (std::clamp (note, 0, 127)),
        static_cast<uint8_t> (std::clamp (velocity, 1, 127))
    };
    buf.addEvent (bytes, 3, sample);
}

inline void addNoteOffRaw (juce::MidiBuffer& buf, int channel, int note, int sample) noexcept {
    const uint8_t bytes[3] {
        static_cast<uint8_t> (0x80u | static_cast<unsigned> (std::clamp (channel, 1, 16) - 1)),
        static_cast<uint8_t> (std::clamp (note, 0, 127)),
        0u
    };
    buf.addEvent (bytes, 3, sample);
}

// Stable order for the upstream fields that hardware controllers can edit.
template<typename Function, typename... States>
void visitMidiControls (Function&& visit, States&... states) {
    size_t index = 0;
    for (size_t t = 0; t < sliderseq::maxTracks; ++t) {
        visit (index++, states.sequence.tracks[t].slot...);
        visit (index++, states.sequence.tracks[t].rate...);
        visit (index++, states.sequence.tracks[t].velocity...);
        visit (index++, states.sequence.tracks[t].groove...);
        visit (index++, states.sequence.tracks[t].modAmount...);
        visit (index++, states.sequence.tracks[t].muted...);
        visit (index++, states.sequence.tracks[t].modMode...);
        visit (index++, states.sequence.tracks[t].midiNote...);
        visit (index++, states.sequence.tracks[t].midiChannel...);
        for (size_t slot = 0; slot < sliderseq::slotsPerTrack; ++slot) {
            visit (index++, std::tie (states.sequence.tracks[t].patterns[slot].grid,
                                      states.sequence.tracks[t].patterns[slot].length)...);
        }
        for (size_t c = 0; c < SliderRhythmMidiProcessor::controlCount; ++c)
            visit (index++, states.bindings[t][c]...);
    }
}

constexpr std::array<int, 2> pedalCCs { 64, 66 };

bool validInteger (const juce::XmlElement& xml, const char* key, int low, int high) {
    if (! xml.hasAttribute (key)) return true;
    const auto value = xml.getStringAttribute (key).trim().toStdString();
    int number = 0;
    const auto end = value.data() + value.size();
    const auto result = std::from_chars (value.data(), end, number);
    return result.ec == std::errc {} && result.ptr == end && number >= low && number <= high;
}
} // namespace

juce::AudioProcessor::BusesProperties SliderRhythmMidiProcessor::makeBusesProperties() {
    if (juce::PluginHostType::getPluginLoadedAs() == juce::AudioProcessor::wrapperType_VST3)
        return BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true);
    return {};
}

SliderRhythmMidiProcessor::SliderRhythmMidiProcessor()
    : AudioProcessor (makeBusesProperties()),
      logicAuHost (wrapperType == wrapperType_AudioUnit && juce::PluginHostType().isLogic()) {
    audioState = makeAudioState (messageState, 0);
    outputMidi.ensureSize (kBufferBytes);
    for (auto& spare : spares) spare.buffer.ensureSize (kBufferBytes);
    refillThread->addTimeSliceClient (this);
    startTimerHz (30);
}

SliderRhythmMidiProcessor::~SliderRhythmMidiProcessor() {
    stopTimer();
    refillThread->removeTimeSliceClient (this);
}

int SliderRhythmMidiProcessor::useTimeSlice() {
    for (auto& spare : spares) {
        if (spare.needsRefill.load (std::memory_order_acquire)) {
            spare.buffer.clear();
            spare.buffer.ensureSize (kBufferBytes);
            spare.needsRefill.store (false, std::memory_order_release);
        }
    }
    return 2;
}

void SliderRhythmMidiProcessor::timerCallback() {
    if (pendingMidiDirty.exchange (false, std::memory_order_acq_rel))
        updateHostDisplay (ChangeDetails().withNonParameterStateChanged (true));
}

bool SliderRhythmMidiProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const {
    if (! layouts.getMainInputChannelSet().isDisabled())
        return false;
    const auto output = layouts.getMainOutputChannelSet();
    if (wrapperType == wrapperType_VST3)
        return output == juce::AudioChannelSet::stereo() || output.isDisabled();
    return output.isDisabled();
}

void SliderRhythmMidiProcessor::prepareToPlay (double sampleRate, int) {
    currentSampleRate = std::isfinite (sampleRate) && sampleRate >= 1.0 ? sampleRate : 44100.0;
    wasPlaying = false;
    hasExpectedTick = false;
    lastBpm = 0.0;
    pendingFlushOnNextBlock.store (true, std::memory_order_release);
    generatedNotes.store (0, std::memory_order_relaxed);
}

SliderRhythmMidiProcessor::FullAudioState SliderRhythmMidiProcessor::makeAudioState (const Snapshot& src, uint64_t seq) noexcept {
    FullAudioState out;
    out.seq = seq;
    out.sequence = sliderseq::toRenderState (src.sequence, src.playRecordedMidi);
    out.bindings = src.bindings;
    return out;
}

void SliderRhythmMidiProcessor::Mailbox::publish (const FullAudioState& state, const Revisions& revisions) noexcept {
    slots[writer] = { state, revisions };
    writer = shared.exchange (writer | 4u, std::memory_order_acq_rel) & 3u;
}

const SliderRhythmMidiProcessor::Frame* SliderRhythmMidiProcessor::Mailbox::take() noexcept {
    if ((shared.load (std::memory_order_acquire) & 4u) == 0u) return nullptr;
    reader = shared.exchange (reader, std::memory_order_acq_rel) & 3u;
    return &slots[reader];
}

void SliderRhythmMidiProcessor::drainAudioToUiLocked() {
    if (const auto* frame = audioToUi.take()) {
        visitMidiControls ([&] (size_t i, auto&& dest, const auto& value) {
            if (frame->revisions[i] > messageRevisions[i]) {
                dest = value;
                messageRevisions[i] = frame->revisions[i];
            }
        }, messageState, frame->state);
    }
}

void SliderRhythmMidiProcessor::publishFullStateLocked (const FullAudioState& before, bool restore) {
    auto next = makeAudioState (messageState, ++messageSeq);
    visitMidiControls ([&] (size_t i, const auto& prev, const auto& value) {
        if (restore || prev != value) messageRevisions[i] = { messageSeq, 0 };
    }, before, next);
    uiToAudio.publish (next, messageRevisions);
    version.fetch_add (1, std::memory_order_release);
}

void SliderRhythmMidiProcessor::publishMidiChanges() noexcept {
    if (! midiChanged) return;
    const Revision revision { audioState.seq, ++midiRevision };
    visitMidiControls ([&] (size_t i, const auto& prev, const auto& value) {
        if (prev != value) audioRevisions[i] = revision;
    }, beforeMidi, audioState);
    audioToUi.publish (audioState, audioRevisions);
    pendingMidiDirty.store (true, std::memory_order_release);
    version.fetch_add (1, std::memory_order_release);
    midiChanged = false;
}

std::shared_ptr<const SliderRhythmMidiProcessor::Snapshot> SliderRhythmMidiProcessor::snapshot() {
    std::lock_guard<std::mutex> lock (messageMutex);
    drainAudioToUiLocked();
    return std::make_shared<const Snapshot> (messageState);
}

void SliderRhythmMidiProcessor::edit (const std::function<void (Snapshot&)>& change) {
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        const auto before = makeAudioState (messageState, messageSeq);
        change (messageState);
        publishFullStateLocked (before);
    }
    updateHostDisplay (ChangeDetails().withNonParameterStateChanged (true));
}

void SliderRhythmMidiProcessor::armMidiLearn (int track, Control control) {
    if (track < 0 || track >= sliderseq::maxTracks) return;
    learnTarget.store (track * controlCount + static_cast<int> (control), std::memory_order_release);
}

void SliderRhythmMidiProcessor::flushTrackNotes (int trackIndex, int samplePos, juce::MidiBuffer&) noexcept {
    for (auto& active : activeNotes) {
        if (! active.active || active.trackIndex != trackIndex) continue;
        releaseNote (active, samplePos);
    }
}

void SliderRhythmMidiProcessor::flushAllActiveNotes (int samplePos, juce::MidiBuffer&) noexcept {
    for (auto& active : activeNotes) {
        if (! active.active) continue;
        releaseNote (active, samplePos);
    }
}

void SliderRhythmMidiProcessor::flushRemovedOrChangedTracks (const sliderseq::RenderState& before,
                                                             const sliderseq::RenderState& after,
                                                             int samplePos,
                                                             juce::MidiBuffer& outMidi) noexcept {
    bool beforeAnySolo = false, afterAnySolo = false;
    for (int i = 0; i < before.trackCount; ++i)
        if (before.tracks[static_cast<size_t> (i)].solo) { beforeAnySolo = true; break; }
    for (int i = 0; i < after.trackCount; ++i)
        if (after.tracks[static_cast<size_t> (i)].solo) { afterAnySolo = true; break; }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const bool wasAudible = sliderseq::isTrackAudible (before, i, beforeAnySolo);
        const bool nowAudible = sliderseq::isTrackAudible (after, i, afterAnySolo);
        const auto& bt = before.tracks[static_cast<size_t> (i)];
        const auto& at = after.tracks[static_cast<size_t> (i)];
        if ((wasAudible && ! nowAudible) || i >= after.trackCount
            || bt.slot != at.slot || bt.midiNote != at.midiNote || bt.midiChannel != at.midiChannel) {
            flushTrackNotes (i, samplePos, outMidi);
        }
    }
}

void SliderRhythmMidiProcessor::syncFromUi (juce::MidiBuffer& outMidi) noexcept {
    if (const auto* frame = uiToAudio.take()) {
        const auto before = audioState;
        audioState = frame->state;
        visitMidiControls ([&] (size_t i, auto&& dest, const auto& prev) {
            if (audioRevisions[i] > frame->revisions[i]) dest = prev;
            else audioRevisions[i] = frame->revisions[i];
        }, audioState, before);
        flushRemovedOrChangedTracks (before.sequence, audioState.sequence, 0, outMidi);
    }
}

void SliderRhythmMidiProcessor::applyIncomingCC (int cc, int ch, int value, int samplePos, juce::MidiBuffer& outMidi) noexcept {
    const int target = learnTarget.exchange (-1, std::memory_order_acq_rel);
    if (target >= 0) {
        if (! midiChanged) beforeMidi = audioState;
        for (auto& bindings : audioState.bindings)
            for (auto& binding : bindings)
                if (binding.cc == cc && binding.channel == ch) binding = {};
        audioState.bindings[static_cast<size_t> (target / controlCount)][static_cast<size_t> (target % controlCount)] = { cc, ch };
        midiChanged = true;
        return;
    }

    for (int t = 0; t < audioState.sequence.trackCount; ++t) {
        auto& track = audioState.sequence.tracks[static_cast<size_t> (t)];
        for (int c = 0; c < controlCount; ++c) {
            const auto& binding = audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (c)];
            if (binding.cc != cc || binding.channel != ch) continue;
            if (! midiChanged) beforeMidi = audioState;
            auto& pattern = track.patterns[static_cast<size_t> (track.slot)];
            const int oldNote = track.midiNote, oldChannel = track.midiChannel, oldSlot = track.slot;
            switch (static_cast<Control> (c)) {
                case slot:      track.slot = (value * 11 + 63) / 127; break;
                case rate:      track.rate = kRates[static_cast<size_t> ((value * 4 + 63) / 127)]; break;
                case velocity:  track.velocity = std::max (1, value); break;
                case groove:    track.groove = (value * 100 + 63) / 127; break;
                case modAmount: track.modAmount = (value * 100 + 63) / 127; break;
                case mute:      track.muted = value >= 64; break;
                case modMode:   track.modMode = (value * 2 + 63) / 127; break;
                case note:      track.midiNote = value; break;
                case channel:   track.midiChannel = 1 + (value * 15 + 63) / 127; break;
                case length:    pattern.length = 1 + (value * (pattern.grid - 1) + 63) / 127; break;
                case grid:      pattern.resize (kGrids[static_cast<size_t> ((value * 4 + 63) / 127)]); break;
                case controlCount: break;
            }
            if (track.muted || track.midiNote != oldNote || track.midiChannel != oldChannel || track.slot != oldSlot)
                flushTrackNotes (t, samplePos, outMidi);
            midiChanged = true;
        }
    }
}

void SliderRhythmMidiProcessor::advanceActiveNotes (int segStart, int dtSamples, bool inclusiveEnd,
                                                    juce::MidiBuffer&) noexcept {
    if (dtSamples < 0) return;
    for (auto& active : activeNotes) {
        if (! active.active) continue;
        const double offset = std::round (active.remainingSamples);
        if (offset < dtSamples || (inclusiveEnd && offset == dtSamples)) {
            releaseNote (active, segStart + static_cast<int> (std::max (0.0, offset)));
        } else {
            active.remainingSamples -= static_cast<double> (dtSamples);
        }
    }
}

void SliderRhythmMidiProcessor::renderSegment (double segStartTick, int segStartSample, int segSamples,
                                               double ticksPerSample, juce::MidiBuffer& outMidi) noexcept {
    if (segSamples <= 0) return;
    const double segEndTick = segStartTick + ticksPerSample * static_cast<double> (segSamples);
    const size_t onsetCount = sliderseq::renderOnsetsInto (
        audioState.sequence, segStartTick, segEndTick, onsetScratch.data(), onsetScratch.size());

    int cursor = 0;
    for (size_t i = 0; i < onsetCount; ++i) {
        const auto& ev = onsetScratch[i];
        const int onsetRel = std::clamp (static_cast<int> (std::lround ((ev.absoluteTick - segStartTick) / ticksPerSample)),
                                         cursor, segSamples - 1);
        advanceActiveNotes (segStartSample + cursor, onsetRel - cursor, true, outMidi);
        cursor = onsetRel;

        if (! canAppend (3) || hasThruReleases) continue;

        // Retrigger on same (channel, note): emit Note Off before Note On.
        for (auto& active : activeNotes) {
            if (active.active && active.channel == ev.channel && active.note == ev.note) {
                releaseNote (active, segStartSample + onsetRel);
            }
        }

        // Reserve a scheduler slot before emitting Note On so Note Off is never dropped.
        ActiveNote* freeSlot = nullptr;
        for (auto& slotEntry : activeNotes) {
            if (! slotEntry.active) { freeSlot = &slotEntry; break; }
        }
        if (freeSlot == nullptr || ! canAppend (3)) continue;

        addNoteOnRaw (outMidi, ev.channel, ev.note, ev.velocity, segStartSample + onsetRel);
        generatedNotes.fetch_add (1, std::memory_order_relaxed);
        freeSlot->trackIndex = ev.trackIndex;
        freeSlot->channel = ev.channel;
        freeSlot->note = ev.note;
        freeSlot->remainingSamples = std::max (1.0, ev.gateTicks / ticksPerSample);
        freeSlot->active = true;
    }

    advanceActiveNotes (segStartSample + cursor, segSamples - cursor, false, outMidi);
}

bool SliderRhythmMidiProcessor::canAppend (int bytes) const noexcept {
    constexpr int header = sizeof (int32_t) + sizeof (uint16_t);
    return bytes > 0 && bytes <= kMaxSafeMidiMessageBytes
        && outputMidi.data.size() <= byteLimit - bytes - header;
}

void SliderRhythmMidiProcessor::releaseNote (ActiveNote& active, int sample) noexcept {
    active.remainingSamples = 0;
    if (! canAppend (3)) return;
    addNoteOffRaw (outputMidi, active.channel, active.note, sample);
    active.active = false;
}

void SliderRhythmMidiProcessor::beginOutput (const juce::MidiBuffer& host) noexcept {
    readySpare = nullptr;
    byteLimit = std::min (kBufferBytes, host.data.size());
    for (size_t i = 0; i < spares.size(); ++i) {
        const auto index = (nextSpare + i) % spares.size();
        if (! spares[index].needsRefill.load (std::memory_order_acquire)) {
            readySpare = &spares[index];
            nextSpare = (index + 1) % spares.size();
            byteLimit = kBufferBytes;
            break;
        }
    }
    outputMidi.clear();
}

void SliderRhythmMidiProcessor::finishOutput (juce::MidiBuffer& host) noexcept {
    if (outputMidi.data.size() <= host.data.size()) {
        host.clear();
        host.data.addArray (outputMidi.data);
    } else {
        jassert (readySpare != nullptr);
        readySpare->buffer.clear();
        readySpare->buffer.data.addArray (outputMidi.data);
        host.swapWith (readySpare->buffer);
        readySpare->needsRefill.store (true, std::memory_order_release);
    }
    byteLimit = 0;
    readySpare = nullptr;
    publishMidiChanges();
}

void SliderRhythmMidiProcessor::queueThruFlush() noexcept {
    for (auto& holds : thruHolds) {
        holds.pendingOffs = holds.notes;
        holds.pendingPedalUps = holds.pedals;
    }
    hasThruReleases = true;
}

void SliderRhythmMidiProcessor::queueThruRelease (const juce::MidiMessageMetadata& m, bool passthrough) noexcept {
    if (m.numBytes != 3) return;
    auto& holds = thruHolds[m.data[0] & 15];
    const auto command = m.data[0] & 0xf0;
    const auto key = m.data[1] & 127;
    const auto value = m.data[2] & 127;
    if (command == 0x80 || (command == 0x90 && value == 0)) {
        if (holds.pendingOffs[key] < holds.notes[key]) ++holds.pendingOffs[key];
    } else if (command == 0xb0) {
        if (key == 120 || key == 123) holds.pendingOffs = holds.notes;
        if (key == 120 && passthrough) holds.pendingSoundOff = true;
        if (key == 121) holds.pendingPedalUps = holds.pedals;
        for (size_t i = 0; i < pedalCCs.size(); ++i)
            if (key == pedalCCs[i] && value < 64) holds.pendingPedalUps[i] = holds.pedals[i];
    } else {
        return;
    }
    hasThruReleases = true;
}

void SliderRhythmMidiProcessor::drainThruReleases (int sample) noexcept {
    if (! hasThruReleases) return;
    for (size_t c = 0; c < thruHolds.size(); ++c) {
        auto& holds = thruHolds[c];
        for (size_t i = 0; i < holds.notes.size(); ++i) {
            while (holds.pendingOffs[i] != 0) {
                if (! canAppend (3)) return;
                addNoteOffRaw (outputMidi, static_cast<int> (c + 1), static_cast<int> (i), sample);
                --holds.pendingOffs[i];
                --holds.notes[i];
            }
        }
        if (holds.pendingSoundOff) {
            if (! canAppend (3)) return;
            outputMidi.addEvent (juce::MidiMessage::controllerEvent (static_cast<int> (c + 1), 120, 0), sample);
            holds.pendingSoundOff = false;
        }
        for (size_t i = 0; i < pedalCCs.size(); ++i) {
            if (holds.pendingPedalUps[i]) {
                if (! canAppend (3)) return;
                outputMidi.addEvent (juce::MidiMessage::controllerEvent (static_cast<int> (c + 1), pedalCCs[i], 0), sample);
                holds.pedals[i] = holds.pendingPedalUps[i] = false;
            }
        }
    }
    hasThruReleases = false;
}

void SliderRhythmMidiProcessor::forwardMidi (const juce::MidiMessageMetadata& m, int samples) noexcept {
    if (! canAppend (m.numBytes)) {
        queueThruRelease (m, true);
        return;
    }
    if (m.numBytes == 3) {
        auto& holds = thruHolds[m.data[0] & 15];
        const auto command = m.data[0] & 0xf0;
        const auto key = m.data[1] & 127;
        const auto value = m.data[2] & 127;
        if (command == 0x90 && value != 0) {
            if (holds.notes[key] == UINT16_MAX) return;
            ++holds.notes[key];
        } else if (command == 0x80 || (command == 0x90 && value == 0)) {
            if (holds.notes[key] != 0) --holds.notes[key];
        } else if (command == 0xb0) {
            if (key == 120 || key == 123) holds.notes.fill (0);
            if (key == 121) holds.pedals.fill (false);
            for (size_t i = 0; i < pedalCCs.size(); ++i)
                if (key == pedalCCs[i]) holds.pedals[i] = value >= 64;
        }
    }
    outputMidi.addEvent (m.data, m.numBytes, std::clamp (m.samplePosition, 0, samples - 1));
}

template<typename Sample>
void SliderRhythmMidiProcessor::renderBlock (juce::AudioBuffer<Sample>& audio, juce::MidiBuffer& midi) {
    audio.clear();
    const int numSamples = audio.getNumSamples();
    if (numSamples == 0) {
        // Keep byteLimit == 0 so releaseNote() preserves active voices for sample 0 of the next non-empty block.
        byteLimit = 0;
        readySpare = nullptr;
        syncFromUi (outputMidi);
        const bool passthrough = wasThru || audioState.sequence.playRecordedMidi;
        for (const auto m : midi) {
            if (m.numBytes == 3 && (m.data[0] & 0xf0u) == 0xb0u)
                applyIncomingCC (m.data[1] & 127, 1 + (m.data[0] & 15), m.data[2] & 127, 0, outputMidi);
            queueThruRelease (m, passthrough);
        }
        publishMidiChanges();
        midi.clear();
        return;
    }
    beginOutput (midi);
    syncFromUi (outputMidi);
    const auto* playhead = getPlayHead();
    const auto position = playhead != nullptr ? playhead->getPosition() : juce::Optional<juce::AudioPlayHead::PositionInfo> {};
    const bool playing = position && (position->getIsPlaying() || (logicAuHost && position->getIsRecording()));
    const double bpm = position ? position->getBpm().orFallback (0.0) : 0.0;
    const double ppq = position ? position->getPpqPosition().orFallback (0.0) : 0.0;
    const bool valid = position && position->getPpqPosition() && std::isfinite (ppq)
        && std::abs (ppq) < 1e12 && bpm > 0.0 && bpm <= 10000.0;
    hostPlaying.store (playing, std::memory_order_relaxed);
    hostRecording.store (position && position->getIsRecording(), std::memory_order_relaxed);
    hostPositionAvailable.store (valid, std::memory_order_relaxed);

    const bool thru = audioState.sequence.playRecordedMidi;
    if (pendingFlushOnNextBlock.exchange (false) || (wasThru && ! thru) || (wasPlaying && ! playing)) {
        queueThruFlush();
        flushAllActiveNotes (0, outputMidi);
    }
    drainThruReleases (0);
    wasThru = thru;
    wasPlaying = playing;
    auto handleControl = [&] (const juce::MidiMessageMetadata& m) {
        if (m.numBytes == 3 && (m.data[0] & 0xf0u) == 0xb0u)
            applyIncomingCC (m.data[1] & 127, 1 + (m.data[0] & 15), m.data[2] & 127,
                             std::clamp (m.samplePosition, 0, numSamples - 1), outputMidi);
    };
    if (thru || ! playing || ! valid) {
        flushAllActiveNotes (0, outputMidi);
        for (const auto m : midi) {
            handleControl (m);
            if (thru) forwardMidi (m, numSamples);
        }
        hasExpectedTick = false;
        finishOutput (midi);
        return;
    }

    const double ticksPerSample = bpm * sliderseq::ticksPerQuarter / (60.0 * currentSampleRate);
    if (lastBpm > 0.0 && bpm != lastBpm)
        for (auto& note : activeNotes)
            if (note.active) note.remainingSamples *= lastBpm / bpm;
    lastBpm = bpm;
    const auto loop = position->getLoopPoints();
    const double loopStart = loop ? loop->ppqStart * sliderseq::ticksPerQuarter : 0.0;
    const double loopEnd = loop ? loop->ppqEnd * sliderseq::ticksPerQuarter : 0.0;
    const bool looping = position->getIsLooping() && std::isfinite (loopStart) && std::isfinite (loopEnd)
                      && loopEnd - loopStart >= ticksPerSample;
    double tick = ppq * sliderseq::ticksPerQuarter;
    if (hasExpectedTick && std::abs (tick - expectedNextTick) > std::max (2.0, ticksPerSample * 4.0))
        flushAllActiveNotes (0, outputMidi);

    int sample = 0;
    auto renderTo = [&] (int end) {
        while (sample < end) {
            int count = std::min (256, end - sample);
            const bool reachesSeam = looping && tick < loopEnd && tick + count * ticksPerSample >= loopEnd;
            if (reachesSeam)
                count = std::clamp (static_cast<int> (std::ceil ((loopEnd - tick) / ticksPerSample)), 1, count);
            renderSegment (tick, sample, count, ticksPerSample, outputMidi);
            sample += count;
            tick += count * ticksPerSample;
            if (reachesSeam) tick = loopStart + std::max (0.0, tick - loopEnd);
        }
    };
    for (const auto m : midi) {
        if (m.numBytes != 3 || (m.data[0] & 0xf0u) != 0xb0u) continue;
        renderTo (std::clamp (m.samplePosition, 0, numSamples - 1));
        handleControl (m);
    }
    renderTo (numSamples);
    hasExpectedTick = true;
    expectedNextTick = tick;
    finishOutput (midi);
}

template<typename Sample>
void SliderRhythmMidiProcessor::renderBypassed (juce::AudioBuffer<Sample>& audio, juce::MidiBuffer& midi) {
    audio.clear();
    const int samples = audio.getNumSamples();
    if (samples == 0) {
        byteLimit = 0;
        readySpare = nullptr;
        for (const auto m : midi) queueThruRelease (m, true);
        midi.clear();
        return;
    }
    beginOutput (midi);
    if (pendingFlushOnNextBlock.exchange (false)) queueThruFlush();
    drainThruReleases (0);
    flushAllActiveNotes (0, outputMidi);
    for (const auto m : midi) forwardMidi (m, samples);
    wasThru = true;
    wasPlaying = hasExpectedTick = false;
    finishOutput (midi);
}

void SliderRhythmMidiProcessor::processBlock (juce::AudioBuffer<float>& audio, juce::MidiBuffer& midi) { renderBlock (audio, midi); }
void SliderRhythmMidiProcessor::processBlock (juce::AudioBuffer<double>& audio, juce::MidiBuffer& midi) { renderBlock (audio, midi); }
void SliderRhythmMidiProcessor::processBlockBypassed (juce::AudioBuffer<float>& audio, juce::MidiBuffer& midi) { renderBypassed (audio, midi); }
void SliderRhythmMidiProcessor::processBlockBypassed (juce::AudioBuffer<double>& audio, juce::MidiBuffer& midi) { renderBypassed (audio, midi); }

void SliderRhythmMidiProcessor::getStateInformation (juce::MemoryBlock& destination) {
    const auto current = snapshot();
    juce::XmlElement root ("SliderRhythmMidi");
    root.setAttribute ("version", 2);
    root.setAttribute ("trackCount", current->sequence.trackCount);
    root.setAttribute ("playRecordedMidi", current->playRecordedMidi);
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& track = current->sequence.tracks[static_cast<size_t> (i)];
        auto* element = root.createNewChildElement ("Track");
        element->setAttribute ("index", i);
        element->setAttribute ("name", track.name);
        element->setAttribute ("slot", track.slot);
        element->setAttribute ("rate", track.rate);
        element->setAttribute ("note", track.midiNote);
        element->setAttribute ("channel", track.midiChannel);
        element->setAttribute ("velocity", track.velocity);
        element->setAttribute ("groove", track.groove);
        element->setAttribute ("modMode", track.modMode);
        element->setAttribute ("modAmount", track.modAmount);
        element->setAttribute ("muted", track.muted);
        element->setAttribute ("solo", track.solo);
        for (int slotIdx = 0; slotIdx < sliderseq::slotsPerTrack; ++slotIdx) {
            const auto& pattern = track.patterns[static_cast<size_t> (slotIdx)];
            auto* child = element->createNewChildElement ("Pattern");
            child->setAttribute ("slot", slotIdx);
            child->setAttribute ("name", pattern.name);
            child->setAttribute ("grid", pattern.grid);
            child->setAttribute ("subdivision", pattern.subdivision);
            child->setAttribute ("length", pattern.length);
            juce::String steps;
            for (int step = 0; step < 64; ++step) steps += pattern.steps[static_cast<size_t> (step)] ? "1" : "0";
            child->setAttribute ("steps", steps);
        }
        for (int ctrl = 0; ctrl < controlCount; ++ctrl) {
            const auto& binding = current->bindings[static_cast<size_t> (i)][static_cast<size_t> (ctrl)];
            if (binding.cc < 0) continue;
            auto* child = element->createNewChildElement ("Binding");
            child->setAttribute ("control", ctrl);
            child->setAttribute ("cc", binding.cc);
            child->setAttribute ("channel", binding.channel);
        }
    }
    copyXmlToBinary (root, destination);
}

void SliderRhythmMidiProcessor::setStateInformation (const void* data, int size) {
    const auto xml = getXmlFromBinary (data, size);
    if (! xml || ! xml->hasTagName ("SliderRhythmMidi")) return;
    if (! validInteger (*xml, "version", 1, 2)
        || ! validInteger (*xml, "trackCount", 1, sliderseq::maxTracks)) return;
    std::array<bool, sliderseq::maxTracks> seenTracks {};
    Snapshot restored;
    restored.sequence.trackCount = std::clamp (xml->getIntAttribute ("trackCount", 4), 1, sliderseq::maxTracks);
    restored.playRecordedMidi = xml->getBoolAttribute ("playRecordedMidi", false);
    for (auto* element : xml->getChildIterator()) {
        if (! element->hasTagName ("Track")) continue;
        const int index = element->getIntAttribute ("index", -1);
        if (index < 0 || ! validInteger (*element, "index", 0, sliderseq::maxTracks - 1)
            || seenTracks[static_cast<size_t> (index)]) return;
        seenTracks[static_cast<size_t> (index)] = true;
        std::array<bool, sliderseq::slotsPerTrack> seenPatterns {};
        std::array<bool, controlCount> seenBindings {};
        if (! validInteger (*element, "slot", 0, 11) || ! validInteger (*element, "note", 0, 127)
            || ! validInteger (*element, "channel", 1, 16) || ! validInteger (*element, "velocity", 1, 127)
            || ! validInteger (*element, "groove", 0, 100) || ! validInteger (*element, "modMode", 0, 2)
            || ! validInteger (*element, "modAmount", 0, 100)) return;
        auto& track = restored.sequence.tracks[static_cast<size_t> (index)];
        track.name = element->getStringAttribute ("name", track.name).toStdString();
        track.slot = std::clamp (element->getIntAttribute ("slot", track.slot), 0, 11);
        double requestedRate = 1.0;
        if (element->hasAttribute ("rate")
            && ! safeio::parseFiniteDoubleC (element->getStringAttribute ("rate"), requestedRate)) return;
        track.rate = *std::min_element (kRates.begin(), kRates.end(), [=] (double a, double b) {
            return std::abs (a - requestedRate) < std::abs (b - requestedRate);
        });
        track.midiNote = std::clamp (element->getIntAttribute ("note", track.midiNote), 0, 127);
        track.midiChannel = std::clamp (element->getIntAttribute ("channel", track.midiChannel), 1, 16);
        track.velocity = std::clamp (element->getIntAttribute ("velocity", track.velocity), 1, 127);
        track.groove = std::clamp (element->getIntAttribute ("groove", track.groove), 0, 100);
        track.modMode = std::clamp (element->getIntAttribute ("modMode", track.modMode), 0, 2);
        track.modAmount = std::clamp (element->getIntAttribute ("modAmount", track.modAmount), 0, 100);
        track.muted = element->getBoolAttribute ("muted", false);
        track.solo = element->getBoolAttribute ("solo", false);
        for (auto* child : element->getChildIterator()) {
            if (child->hasTagName ("Pattern")) {
                const int slotIdx = child->getIntAttribute ("slot", -1);
                if (slotIdx < 0 || ! validInteger (*child, "slot", 0, sliderseq::slotsPerTrack - 1)
                    || seenPatterns[static_cast<size_t> (slotIdx)]) return;
                seenPatterns[static_cast<size_t> (slotIdx)] = true;
                auto& pattern = track.patterns[static_cast<size_t> (slotIdx)];
                if (! validInteger (*child, "grid", 1, 64) || ! validInteger (*child, "subdivision", 1, 64)
                    || ! validInteger (*child, "length", 1, child->hasAttribute ("subdivision") ? child->getIntAttribute ("grid", 16) : 16)) return;
                pattern.name = child->getStringAttribute ("name", pattern.name).toStdString();
                pattern.grid = std::clamp (child->getIntAttribute ("grid", 16), 1, 64);
                pattern.subdivision = std::clamp (child->getIntAttribute ("subdivision", pattern.grid), 1, 64);
                const int savedLength = child->getIntAttribute ("length", 16);
                pattern.length = child->hasAttribute ("subdivision")
                    ? std::clamp (savedLength, 1, pattern.grid)
                    : sliderseq::legacyStepCount (pattern.grid, std::clamp (savedLength, 1, 16));
                const auto steps = child->getStringAttribute ("steps");
                if (steps.isEmpty() || steps.length() > 64 || ! steps.containsOnly ("01")) return;
                for (int step = 0; step < 64; ++step)
                    pattern.steps[static_cast<size_t> (step)] = step < steps.length() && steps[step] == '1';
            } else if (child->hasTagName ("Binding")) {
                const int ctrl = child->getIntAttribute ("control", -1);
                if (ctrl < 0 || ! validInteger (*child, "control", 0, controlCount - 1)
                    || ! validInteger (*child, "cc", -1, 127) || ! validInteger (*child, "channel", 0, 16)
                    || seenBindings[static_cast<size_t> (ctrl)]) return;
                seenBindings[static_cast<size_t> (ctrl)] = true;
                auto& binding = restored.bindings[static_cast<size_t> (index)][static_cast<size_t> (ctrl)];
                binding.cc = std::clamp (child->getIntAttribute ("cc", -1), -1, 127);
                binding.channel = std::clamp (child->getIntAttribute ("channel", 0), 0, 16);
            }
        }
    }
    if (std::none_of (seenTracks.begin(), seenTracks.end(), [] (bool seen) { return seen; })) return;
    std::lock_guard<std::mutex> lock (messageMutex);
    messageState = std::move (restored);
    publishFullStateLocked ({}, true);
    pendingFlushOnNextBlock.store (true, std::memory_order_release);
}

juce::AudioProcessorEditor* SliderRhythmMidiProcessor::createEditor() { return new SliderRhythmMidiEditor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new SliderRhythmMidiProcessor(); }
