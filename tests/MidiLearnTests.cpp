#include "PluginProcessor.h"
#include "PatternPresets.h"
#include <atomic>
#include <clocale>
#include <cstdlib>
#include <iostream>
#include <map>
#include <new>
#include <thread>

namespace {
thread_local bool gCountAllocations = false;
thread_local int gAllocationCount = 0;

struct TestPlayHead final : public juce::AudioPlayHead {
    double bpm = 120.0;
    double ppq = 0.0;
    bool playing = true;
    bool looping = false;
    double loopStartPpq = 0.0;
    double loopEndPpq = 4.0;

    juce::Optional<PositionInfo> getPosition() const override {
        PositionInfo info;
        info.setBpm (bpm);
        info.setPpqPosition (ppq);
        info.setIsPlaying (playing);
        info.setIsLooping (looping);
        if (looping)
            info.setLoopPoints (LoopPoints { loopStartPpq, loopEndPpq });
        return info;
    }
};
} // namespace

void* operator new (std::size_t size) {
    if (gCountAllocations) ++gAllocationCount;
    if (void* p = std::malloc (size == 0 ? 1 : size))
        return p;
    throw std::bad_alloc();
}

void operator delete (void* p) noexcept { std::free (p); }
void operator delete (void* p, std::size_t) noexcept { std::free (p); }

static void require (bool condition, const char* message) {
    if (! condition) { std::cerr << message << '\n'; std::exit (1); }
}

static void sendCC (SliderRhythmMidiProcessor& processor, int cc, int value, int channel = 1) {
    juce::AudioBuffer<float> audio (0, 512);
    juce::MidiBuffer midi;
    midi.addEvent (juce::MidiMessage::controllerEvent (channel, cc, value), 0);
    processor.processBlock (audio, midi);
}

static void trackMidiBalance (const juce::MidiBuffer& midi, std::map<std::pair<int, int>, int>& activeCount) {
    for (const auto metadata : midi) {
        const auto msg = metadata.getMessage();
        const auto key = std::make_pair (msg.getChannel(), msg.getNoteNumber());
        if (msg.isNoteOn()) {
            require (activeCount[key] == 0, "Duplicate overlapping Note On without prior Note Off");
            activeCount[key] += 1;
        } else if (msg.isNoteOff()) {
            require (activeCount[key] == 1, "Orphaned Note Off without matching active Note On");
            activeCount[key] -= 1;
        }
    }
}

static void checkXmlAndDirtyNotifications() {
    auto processor = std::make_unique<SliderRhythmMidiProcessor>();
    struct Listener final : juce::AudioProcessorListener {
        int dirty = 0;
        void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {}
        void audioProcessorChanged (juce::AudioProcessor* p, const ChangeDetails& details) override {
            if (details.nonParameterStateChanged) {
                juce::MemoryBlock state;
                p->getStateInformation (state);
                require (state.getSize() > 0, "Host could not re-enter state saving");
                ++dirty;
            }
        }
    } listener;
    processor->addListener (&listener);
    processor->edit ([] (auto& s) { s.sequence.tracks[0].name = "First track"; });
    processor->removeListener (&listener);
    require (listener.dirty == 1, "Persistent edit did not dirty the host project");
    juce::XmlElement xml ("SliderRhythmMidi");
    xml.setAttribute ("version", 2);
    auto* track = xml.createNewChildElement ("Track");
    track->setAttribute ("index", 0);
    track->setAttribute ("name", "Loaded track");
    auto restore = [&] {
        juce::MemoryBlock blob;
        processor->copyXmlToBinary (xml, blob);
        processor->setStateInformation (blob.getData(), static_cast<int> (blob.getSize()));
    };
    for (auto invalid : { "NaN", "Inf", "-Inf", "0,5", "2xyz" }) {
        track->setAttribute ("rate", invalid);
        restore();
        require (processor->snapshot()->sequence.tracks[0].name == "First track", "Invalid rate changed live state");
    }
    const std::string locale = std::setlocale (LC_NUMERIC, nullptr);
    std::setlocale (LC_NUMERIC, "de_DE.UTF-8");
    track->setAttribute ("rate", "0.5");
    restore();
    juce::MemoryBlock saved;
    processor->getStateInformation (saved);
    auto roundTrip = processor->getXmlFromBinary (saved.getData(), static_cast<int> (saved.getSize()));
    std::setlocale (LC_NUMERIC, locale.c_str());
    require (roundTrip != nullptr && roundTrip->getChildByName ("Track")->getStringAttribute ("rate") == "0.5",
             "XML lost its dot decimal separator");
    xml.createNewChildElement ("Track")->setAttribute ("index", 0);
    track->setAttribute ("name", "Duplicate");
    restore();
    require (processor->snapshot()->sequence.tracks[0].name == "Loaded track", "Duplicate index replaced project state");
}

static void checkMidiBoundaries() {
    auto processor = std::make_unique<SliderRhythmMidiProcessor>();
    processor->prepareToPlay (48000, 64);
    processor->edit ([] (auto& s) { s.playRecordedMidi = true; });
    juce::AudioBuffer<float> audio (0, 64);
    for (bool bypass : { false, true }) {
        juce::MidiBuffer midi;
        for (int n : { 16384, 16385 }) {
            std::vector<uint8_t> bytes (static_cast<size_t> (n), 0x41);
            bytes.front() = 0xf0;
            bytes.back() = 0xf7;
            midi.addEvent (bytes.data(), n, 4);
        }
        midi.addEvent (juce::MidiMessage::noteOn (3, 65, static_cast<uint8_t> (100)), 7);
        midi.addEvent (juce::MidiMessage::controllerEvent (3, 64, 127), 8);
        midi.addEvent (juce::MidiMessage::controllerEvent (3, 66, 127), 9);
        if (bypass) processor->processBlockBypassed (audio, midi);
        else processor->processBlock (audio, midi);
        require (midi.getNumEvents() == 4 && (*midi.begin()).numBytes == 16384
                 && (*midi.begin()).samplePosition == 4, "SysEx boundary changed adjacent events");

        juce::AudioBuffer<float> empty (0, 0);
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOff (3, 65), 0);
        processor->processBlockBypassed (empty, midi);
        require (midi.isEmpty(), "Zero-length callback produced an out-of-range event");
        processor->edit ([] (auto& s) { s.playRecordedMidi = false; });
        processor->processBlock (audio, midi);
        int offs = 0, pedalUps = 0;
        for (const auto m : midi) {
            auto msg = m.getMessage();
            require (m.samplePosition == 0 && msg.getChannel() == 3, "Flush used the wrong time or channel");
            if (msg.isNoteOff() && msg.getNoteNumber() == 65) ++offs;
            if ((msg.isControllerOfType (64) || msg.isControllerOfType (66)) && msg.getControllerValue() == 0) ++pedalUps;
        }
        require (offs == 1 && pedalUps == 2, "Returning to generate lost a note or pedal release");
        processor->edit ([] (auto& s) { s.playRecordedMidi = true; });
    }
}

static void checkConcurrentControllers() {
    auto processor = std::make_unique<SliderRhythmMidiProcessor>();
    processor->prepareToPlay (48000, 64);
    processor->armMidiLearn (1, SliderRhythmMidiProcessor::velocity);
    sendCC (*processor, 23, 0);
    std::thread controls ([&] {
        for (int i = 0; i < 600; ++i) sendCC (*processor, 23, 1 + i % 127);
        sendCC (*processor, 23, 89);
    });
    for (int i = 0; i < 30; ++i)
        processor->edit ([&] (auto& s) { s.sequence.tracks[1].name = "Track " + std::to_string (i); });
    controls.join();
    const auto state = processor->snapshot();
    require (state->sequence.tracks[1].velocity == 89 && state->sequence.tracks[1].name == "Track 29"
             && state->bindings[1][SliderRhythmMidiProcessor::velocity].cc == 23,
             "Hardware and editor edits did not survive concurrent publication");
}

int main() {
    juce::ScopedJuceInitialiser_GUI juce;
    checkXmlAndDirtyNotifications();
    checkMidiBoundaries();
    checkConcurrentControllers();
    auto processorOwner = std::make_unique<SliderRhythmMidiProcessor>();
    auto& processor = *processorOwner;
    require (processor.getProgramName (0).isNotEmpty(), "Default program name must be non-empty for VST3 validation");
    require (processor.isMidiEffect() && processor.acceptsMidi() && processor.producesMidi(),
        "Processor must report MIDI effect input/output capabilities");
    {
        juce::AudioProcessor::BusesLayout emptyLayout;
        require (processor.isBusesLayoutSupported (emptyLayout), "Empty 0/0 bus layout should be supported for non-VST3");
        juce::AudioProcessor::BusesLayout stereoInLayout;
        stereoInLayout.inputBuses.add (juce::AudioChannelSet::stereo());
        require (! processor.isBusesLayoutSupported (stereoInLayout), "Audio input buses must be rejected");
    }
    processor.prepareToPlay (44100.0, 512);

    processor.armMidiLearn (1, SliderRhythmMidiProcessor::slot);
    sendCC (processor, 21, 64);
    require (processor.snapshot()->bindings[1][SliderRhythmMidiProcessor::slot].cc == 21, "Track 2 did not learn CC 21");
    require (processor.snapshot()->sequence.tracks[0].slot == 0, "Track 1 changed during Track 2 learn");
    sendCC (processor, 21, 127);
    require (processor.snapshot()->sequence.tracks[1].slot == 11, "Track 2 fader did not respond");
    require (processor.snapshot()->sequence.tracks[0].slot == 0, "Track 1 responded to Track 2 CC");

    processor.armMidiLearn (2, SliderRhythmMidiProcessor::velocity);
    sendCC (processor, 22, 0, 2);
    sendCC (processor, 22, 96, 2);
    require (processor.snapshot()->sequence.tracks[2].velocity == 96, "Track 3 velocity did not respond");
    require (processor.snapshot()->sequence.tracks[0].velocity == 100, "Track 1 responded to Track 3 CC");

    // Reusing the same physical CC moves ownership to the newly learned track.
    processor.armMidiLearn (2, SliderRhythmMidiProcessor::slot);
    sendCC (processor, 21, 0);
    require (processor.snapshot()->bindings[1][SliderRhythmMidiProcessor::slot].cc == -1, "Old Track 2 CC binding remains");
    sendCC (processor, 21, 0);
    require (processor.snapshot()->sequence.tracks[2].slot == 0, "CC did not move to Track 3");
    require (processor.snapshot()->sequence.tracks[1].slot == 11, "CC still changed Track 2");

    // Learning must also work while passing recorded MIDI through.
    processor.edit ([] (auto& state) { state.playRecordedMidi = true; });
    processor.armMidiLearn (3, SliderRhythmMidiProcessor::slot);
    sendCC (processor, 23, 64);
    require (processor.snapshot()->bindings[3][SliderRhythmMidiProcessor::slot].cc == 23, "Track 4 learn failed in recorded mode");
    const auto directory = juce::File::getSpecialLocation (juce::File::tempDirectory)
        .getChildFile ("slider-pattern-test-" + juce::Uuid().toString());
    auto beat = sliderseq::makePattern ("My fill", 16, { 0 });
    beat.resize (64);
    beat.steps[63] = true;
    beat.length = 55;
    require (patternpresets::save (beat, directory), "Could not save preset");
    const auto beats = patternpresets::load (directory);
    const auto kickFolder = patternpresets::trackFolder ("KICK", 0, directory);
    const auto snareFolder = patternpresets::trackFolder ("SNARE", 1, directory);
    require (patternpresets::save (beat, kickFolder) && kickFolder.getParentDirectory() == directory,
        "Could not save to the track directory");
    require (patternpresets::load (kickFolder).size() == 1
        && patternpresets::load (snareFolder).empty()
        && patternpresets::load (directory).size() == 1,
        "Track and legacy presets should load independently");
    directory.deleteRecursively();
    require (beats.size() == 1 && beats[0].name == beat.name
        && beats[0].grid == 64 && beats[0].length == 55 && beats[0].subdivision == 16 && beats[0].steps == beat.steps,
        "Preset round trip lost pattern data");

    processor.edit ([&] (auto& state) { state.sequence.tracks[1].patterns[4] = beats[0]; });
    juce::MemoryBlock projectState;
    processor.getStateInformation (projectState);
    auto reopenedOwner = std::make_unique<SliderRhythmMidiProcessor>();
    auto& reopened = *reopenedOwner;
    reopened.setStateInformation (projectState.getData(), static_cast<int> (projectState.getSize()));
    const auto restored = reopened.snapshot()->sequence.tracks[1].patterns[4];
    require (restored.name == beat.name && restored.grid == beat.grid
        && restored.length == beat.length && restored.subdivision == 16 && restored.steps == beat.steps,
        "Project state lost the loaded slot");

    // Real-time zero-allocation test under heavy load (16 tracks, 64th notes, rate=3, CC flood, 4096-sample blocks).
    {
        auto rtOwner = std::make_unique<SliderRhythmMidiProcessor>();
        auto& rtProc = *rtOwner;
        TestPlayHead playHead;
        rtProc.setPlayHead (&playHead);
        rtProc.prepareToPlay (48000.0, 4096);
        rtProc.edit ([] (auto& s) {
            s.sequence.trackCount = 16;
            for (int t = 0; t < 16; ++t) {
                s.sequence.tracks[static_cast<size_t> (t)].rate = 3.0;
                auto& p = s.sequence.tracks[static_cast<size_t> (t)].patterns[0];
                p.grid = p.length = p.subdivision = 64;
                p.steps.fill (true);
            }
            s.bindings[0][SliderRhythmMidiProcessor::slot] = { 10, 1 };
            s.bindings[1][SliderRhythmMidiProcessor::velocity] = { 11, 1 };
        });

        juce::AudioBuffer<float> audio (2, 4096);
        juce::MidiBuffer hostMidi;
        hostMidi.ensureSize (32768);
        const uint8_t ccA[3] { 0xb0, 10, 64 };
        const uint8_t ccB[3] { 0xb0, 11, 100 };

        // Warm-up block to swap buffers with host MidiBuffer.
        playHead.ppq = 0.0;
        rtProc.processBlock (audio, hostMidi);

        gAllocationCount = 0;
        gCountAllocations = true;
        for (int b = 1; b <= 8; ++b) {
            hostMidi.clear();
            hostMidi.addEvent (ccA, 3, 12);
            hostMidi.addEvent (ccB, 3, 250);
            playHead.ppq = b * (4096.0 * 120.0 / (60.0 * 48000.0));
            rtProc.processBlock (audio, hostMidi);
        }
        gCountAllocations = false;
        require (gAllocationCount == 0, "processBlock allocated memory on the audio thread");
    }

    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead transport;
        p->setPlayHead (&transport);
        p->prepareToPlay (48000, 64);
        juce::AudioBuffer<float> audio (0, 64);
        std::array<juce::MidiBuffer, 64> fresh;
        gAllocationCount = 0;
        gCountAllocations = true;
        for (size_t i = 0; i < fresh.size(); ++i) {
            transport.ppq = static_cast<double> (i);
            p->processBlock (audio, fresh[i]);
        }
        gCountAllocations = false;
        require (gAllocationCount == 0, "Fresh caller buffers triggered operator new in the callback");
        for (const auto& block : fresh) require (! block.isEmpty(), "A fresh host buffer lost its downbeat");
        p->setPlayHead (nullptr);
    }

    // Note-Off exact pairing test across mute, note/channel changes, slot switch, 3-beat loop wrap, seek, and bypass.
    {
        auto noteOwner = std::make_unique<SliderRhythmMidiProcessor>();
        auto& noteProc = *noteOwner;
        TestPlayHead playHead;
        playHead.bpm = 120.0;
        playHead.looping = true;
        playHead.loopStartPpq = 0.0;
        playHead.loopEndPpq = 3.0; // 3-beat loop
        noteProc.setPlayHead (&playHead);
        noteProc.prepareToPlay (48000.0, 512);
        noteProc.edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::mute] = { 30, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::note] = { 31, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::channel] = { 32, 1 };
            s.bindings[3][SliderRhythmMidiProcessor::slot] = { 33, 1 };
        });

        std::map<std::pair<int, int>, int> activeCount;
        juce::MidiBuffer midi;
        midi.ensureSize (32768);
        const std::array<int, 7> blockSizes { 37, 128, 256, 512, 64, 193, 333 };
        double ppq = 0.0;

        for (int iter = 0; iter < 400; ++iter) {
            const int n = blockSizes[static_cast<size_t> (iter % blockSizes.size())];
            juce::AudioBuffer<float> audio (0, n);
            midi.clear();
            if (iter == 10) midi.addEvent (juce::MidiMessage::controllerEvent (1, 31, 60), n / 2); // change kick note mid-gate
            if (iter == 25) midi.addEvent (juce::MidiMessage::controllerEvent (1, 32, 20), n / 2); // change kick channel
            if (iter == 40) midi.addEvent (juce::MidiMessage::controllerEvent (1, 30, 127), 5);    // mute kick mid-note
            if (iter == 55) midi.addEvent (juce::MidiMessage::controllerEvent (1, 30, 0), 5);      // unmute kick
            if (iter == 70) midi.addEvent (juce::MidiMessage::controllerEvent (1, 33, 100), 10);   // switch Open HH slot
            if (iter == 120) playHead.bpm = 90.0;                                                   // tempo drop mid-gate
            if (iter == 160) ppq = 1.75;                                                            // sudden seek jump

            playHead.ppq = ppq;
            noteProc.processBlock (audio, midi);
            trackMidiBalance (midi, activeCount);

            const double curPpqPerSample = playHead.bpm / (60.0 * 48000.0);
            ppq += n * curPpqPerSample;
            while (ppq >= playHead.loopEndPpq) ppq -= (playHead.loopEndPpq - playHead.loopStartPpq);
        }

        // Bypass must emit owned Note Offs BEFORE any passthrough Note On at sample 0.
        {
            juce::AudioBuffer<float> audio (0, 256);
            midi.clear();
            midi.addEvent (juce::MidiMessage::noteOn (10, 60, static_cast<juce::uint8> (100)), 0);
            noteProc.processBlockBypassed (audio, midi);
            bool seenPassthrough = false;
            for (const auto metadata : midi) {
                const auto msg = metadata.getMessage();
                if (msg.isNoteOn() && msg.getNoteNumber() == 60 && msg.getChannel() == 10) {
                    seenPassthrough = true;
                    continue;
                }
                if (msg.isNoteOff()) {
                    require (! seenPassthrough, "Bypass Note Off must precede passthrough Note On at sample 0");
                    const auto key = std::make_pair (msg.getChannel(), msg.getNoteNumber());
                    require (activeCount[key] == 1, "Bypass emitted unexpected Note Off");
                    activeCount[key] -= 1;
                }
            }
            require (seenPassthrough, "Bypass must preserve incoming passthrough MIDI");
            for (const auto& [key, count] : activeCount)
                require (count == 0, "Stuck note remained after bypass flush");
        }
    }

    // Each editor owns its styles and leaves transport shortcuts with the host.
    {
        auto uiOwner = std::make_unique<SliderRhythmMidiProcessor>();
        auto& uiProc = *uiOwner;
        std::unique_ptr<juce::AudioProcessorEditor> ed (uiProc.createEditor());
        require (ed != nullptr, "Failed to create editor");
        std::unique_ptr<juce::AudioProcessorEditor> second (uiProc.createEditor());
        require (&ed->getLookAndFeel() != &second->getLookAndFeel(), "Editors shared their styles");
        require (! ed->getWantsKeyboardFocus(), "Editor captured host keyboard focus");
        std::function<void (juce::Component&)> checkFocus = [&] (juce::Component& c) {
            require (! c.getWantsKeyboardFocus(), "A control captured host keyboard focus");
            for (auto* child : c.getChildren()) checkFocus (*child);
        };
        checkFocus (*ed);
    }

    // F1: Retain deferred CC120 (All Sound Off) across zero-sample and full-buffer thru/bypass callbacks,
    // without synthesizing CC120 for CC123 or leaking CC120 in LIVE GENERATE mode.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 512);
        p->edit ([] (auto& s) { s.playRecordedMidi = true; });
        juce::AudioBuffer<float> audio (0, 512);
        juce::AudioBuffer<float> zeroAudio (0, 0);
        juce::MidiBuffer midi;

        // 1a: Thru mode with sustained key already released (holds.notes == 0) + 0-sample CC120 -> next block emits CC120 at sample 0.
        midi.addEvent (juce::MidiMessage::noteOn (1, 60, static_cast<uint8_t> (100)), 0);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 1);
        midi.addEvent (juce::MidiMessage::noteOff (1, 60), 2);
        p->processBlock (audio, midi);

        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 120, 0), 0);
        p->processBlock (zeroAudio, midi);
        require (midi.isEmpty(), "F1: Zero-sample block must clear output");

        midi.clear();
        p->processBlock (audio, midi);
        bool sawCc120 = false;
        for (const auto m : midi)
            if (m.getMessage().isControllerOfType (120) && m.getMessage().getChannel() == 1 && m.samplePosition == 0)
                sawCc120 = true;
        require (sawCc120, "F1: Deferred CC120 in thru zero-sample block was dropped when holds.notes was empty");

        // 1b: Held key + CC120 in 0-sample block emits Note Off before CC120 (no uint16_t underflow).
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOn (1, 62, static_cast<uint8_t> (100)), 0);
        p->processBlock (audio, midi);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 120, 0), 0);
        p->processBlock (zeroAudio, midi);
        midi.clear();
        p->processBlock (audio, midi);
        int noteOffOrder = -1, cc120Order = -1, ord = 0;
        for (const auto m : midi) {
            if (m.getMessage().isNoteOff() && m.getMessage().getNoteNumber() == 62) noteOffOrder = ord;
            if (m.getMessage().isControllerOfType (120)) cc120Order = ord;
            ++ord;
        }
        require (noteOffOrder >= 0 && cc120Order > noteOffOrder, "F1: Expected Note Off before deferred CC120");

        // 1c: Bypass zero-sample CC120 is retained and emitted at sample 0 of next bypassed block.
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (2, 120, 0), 0);
        p->processBlockBypassed (zeroAudio, midi);
        midi.clear();
        p->processBlockBypassed (audio, midi);
        bool sawBypassCc120 = false;
        for (const auto m : midi)
            if (m.getMessage().isControllerOfType (120) && m.getMessage().getChannel() == 2 && m.samplePosition == 0)
                sawBypassCc120 = true;
        require (sawBypassCc120, "F1: Deferred CC120 in bypassed zero-sample block was dropped");

        // 1d: Full 32 KiB output buffer overflow defers CC120 to sample 0 of next block.
        std::vector<uint8_t> syxA (16384, 0x11);
        syxA.front() = 0xf0; syxA.back() = 0xf7;
        std::vector<uint8_t> syxB (16370, 0x22);
        syxB.front() = 0xf0; syxB.back() = 0xf7;
        midi.clear();
        midi.addEvent (syxA.data(), static_cast<int> (syxA.size()), 0);
        midi.addEvent (syxB.data(), static_cast<int> (syxB.size()), 1);
        midi.addEvent (juce::MidiMessage::controllerEvent (3, 120, 0), 2);
        p->processBlock (audio, midi);
        midi.clear();
        p->processBlock (audio, midi);
        bool sawOverflowCc120 = false;
        for (const auto m : midi)
            if (m.getMessage().isControllerOfType (120) && m.getMessage().getChannel() == 3 && m.samplePosition == 0)
                sawOverflowCc120 = true;
        require (sawOverflowCc120, "F1: Deferred CC120 after full 32 KiB buffer overflow was dropped");

        // 1e: CC123 (All Notes Off) does not synthesize CC120.
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOn (4, 64, static_cast<uint8_t> (100)), 0);
        p->processBlock (audio, midi);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (4, 123, 0), 0);
        p->processBlock (zeroAudio, midi);
        midi.clear();
        p->processBlock (audio, midi);
        bool sawCc123NoteOff = false, sawSpuriousCc120 = false;
        for (const auto m : midi) {
            if (m.getMessage().isNoteOff() && m.getMessage().getChannel() == 4 && m.getMessage().getNoteNumber() == 64)
                sawCc123NoteOff = true;
            if (m.getMessage().isControllerOfType (120)) sawSpuriousCc120 = true;
        }
        require (sawCc123NoteOff && ! sawSpuriousCc120, "F1: CC123 must emit Note Off without synthesizing CC120");

        // 1f: LIVE GENERATE mode (not thru, wasThru == false) does not leak incoming CC120 from a zero-sample block.
        p->edit ([] (auto& s) { s.playRecordedMidi = false; });
        midi.clear();
        p->processBlock (audio, midi); // establish wasThru = false
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (5, 120, 0), 0);
        p->processBlock (zeroAudio, midi);
        midi.clear();
        p->processBlock (audio, midi);
        for (const auto m : midi)
            require (! m.getMessage().isControllerOfType (120), "F1: LIVE GENERATE zero-sample block must not forward CC120");
    }

    // F2: Zero-sample processBlock preserves mapped CCs and MIDI Learn without stuck notes or heap allocations.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.ppq = 0.0;
        ph.playing = false;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 512);
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::slot] = { 21, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 22, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::channel] = { 23, 1 };
            s.sequence.tracks[0].slot = 0;
            s.sequence.tracks[0].velocity = 80;
            s.sequence.tracks[0].midiChannel = 10;
            s.sequence.tracks[0].midiNote = 36;
        });

        juce::AudioBuffer<float> zeroAudio (0, 0);
        juce::AudioBuffer<float> audio (0, 512);
        juce::MidiBuffer midi;

        // 2a: Mapped slot CC in 0-sample block updates slot with 0 heap allocations.
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 21, 127), 0);
        gAllocationCount = 0;
        gCountAllocations = true;
        p->processBlock (zeroAudio, midi);
        gCountAllocations = false;
        require (gAllocationCount == 0 && midi.isEmpty() && p->snapshot()->sequence.tracks[0].slot == 11,
                 "F2: Zero-sample mapped CC failed or allocated");

        // 2b: Armed MIDI Learn in 0-sample block binds CC and clears learnTarget.
        p->armMidiLearn (1, SliderRhythmMidiProcessor::velocity);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 31, 90), 0);
        gAllocationCount = 0;
        gCountAllocations = true;
        p->processBlock (zeroAudio, midi);
        gCountAllocations = false;
        require (gAllocationCount == 0 && p->getLearnTarget() == -1
                 && p->snapshot()->bindings[1][SliderRhythmMidiProcessor::velocity].cc == 31,
                 "F2: Zero-sample MIDI Learn failed or allocated");

        // 2c: UI edit followed by 0-sample CC on same field lets MIDI win (same UI-before-MIDI order as normal block).
        p->edit ([] (auto& s) { s.sequence.tracks[0].velocity = 50; });
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 22, 120), 0);
        p->processBlock (zeroAudio, midi);
        midi.clear();
        p->processBlock (audio, midi);
        require (p->snapshot()->sequence.tracks[0].velocity == 120,
                 "F2: Zero-sample CC lost to prior UI edit");

        // 2d: Zero-sample bypass ignores mapped CC and does not consume MIDI Learn.
        p->armMidiLearn (2, SliderRhythmMidiProcessor::velocity);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 32, 100), 0);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 21, 0), 0);
        p->processBlockBypassed (zeroAudio, midi);
        require (midi.isEmpty() && p->getLearnTarget() >= 0 && p->snapshot()->sequence.tracks[0].slot == 11,
                 "F2: Zero-sample bypass must not consume Learn or apply mapped CCs");
        p->cancelMidiLearn();

        // 2e: Stuck-note prevention — active generated note whose channel changes during 0-sample block releases old (ch, note) at sample 0 of next block.
        p->edit ([] (auto& s) {
            s.sequence.tracks[0].slot = 3;
            s.sequence.tracks[0].midiChannel = 10;
            s.sequence.tracks[0].midiNote = 36;
            s.sequence.tracks[0].muted = false;
        });
        std::map<std::pair<int, int>, int> balance;
        ph.playing = true;
        ph.ppq = 0.0;
        midi.clear();
        p->processBlock (audio, midi);
        trackMidiBalance (midi, balance);
        require (balance[{ 10, 36 }] == 1, "F2: Expected active generated note (ch 10, note 36)");

        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 23, 0), 0);
        p->processBlock (zeroAudio, midi);
        require (midi.isEmpty() && p->snapshot()->sequence.tracks[0].midiChannel == 1,
                 "F2: Zero-sample channel CC failed");

        ph.playing = false;
        midi.clear();
        p->processBlock (audio, midi);
        bool sawOldNoteOffAtZero = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOff() && m.getMessage().getChannel() == 10 && m.getMessage().getNoteNumber() == 36 && m.samplePosition == 0)
                sawOldNoteOffAtZero = true;
        trackMidiBalance (midi, balance);
        require (sawOldNoteOffAtZero && balance[{ 10, 36 }] == 0,
                 "F2: Zero-sample channel change leaked stuck voice");
    }

    // F3: Hardware CC arriving mid-rebuildStrips() must still trigger a subsequent refresh on strip 0.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 512);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 4;
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 40, 1 };
            s.sequence.tracks[0].velocity = 100;
        });
        std::unique_ptr<juce::AudioProcessorEditor> ed (p->createEditor());
        require (ed != nullptr, "F3: Failed to create editor");

        juce::Viewport* vp = nullptr;
        juce::TextButton* addTrackBtn = nullptr;
        juce::TextButton* learnBtn = nullptr;
        std::function<void (juce::Component&)> findUi = [&] (juce::Component& c) {
            if (auto* v = dynamic_cast<juce::Viewport*> (&c)) vp = v;
            if (auto* b = dynamic_cast<juce::TextButton*> (&c)) {
                if (b->getButtonText() == "+ TRACK") addTrackBtn = b;
                if (b->getButtonText() == "MIDI LEARN") learnBtn = b;
            }
            for (auto* child : c.getChildren()) findUi (*child);
        };
        findUi (*ed);
        require (vp != nullptr && vp->getViewedComponent() != nullptr && addTrackBtn != nullptr && learnBtn != nullptr,
                 "F3: Could not locate editor Viewport/+ TRACK/MIDI LEARN controls");

        auto* content = vp->getViewedComponent();
        require (content->getNumChildComponents() >= 1, "F3: Expected initial strip 0 before rebuild");
        content->getChildComponent (0)->setComponentID ("pre-rebuild-strip-0");

        struct MidRebuildInjector final : juce::ComponentListener {
            SliderRhythmMidiProcessor& proc;
            bool injected = false;
            explicit MidRebuildInjector (SliderRhythmMidiProcessor& pr) : proc (pr) {}
            void componentChildrenChanged (juce::Component& parent) override {
                if (! injected && parent.getNumChildComponents() == 1
                    && parent.getChildComponent (0)->getComponentID() != "pre-rebuild-strip-0") {
                    injected = true;
                    sendCC (proc, 40, 89, 1);
                }
            }
        } injector (*p);

        content->addComponentListener (&injector);
        addTrackBtn->onClick();
        content->removeComponentListener (&injector);
        require (injector.injected, "F3: Expected mid-rebuild CC injection after strip 0 construction");

        // Trigger two synchronous timerCallback() ticks via learnBtn toggle (restoring non-learn state).
        learnBtn->onClick();
        learnBtn->onClick();

        require (content->getNumChildComponents() >= 1, "F3: Missing rebuilt strip 0");
        juce::Slider* velSlider = nullptr;
        std::function<void (juce::Component&)> findVel = [&] (juce::Component& c) {
            if (auto* sl = dynamic_cast<juce::Slider*> (&c))
                if (std::abs (sl->getMinimum() - 1.0) < 1e-6 && std::abs (sl->getMaximum() - 127.0) < 1e-6)
                    velSlider = sl;
            for (auto* child : c.getChildren()) findVel (*child);
        };
        findVel (*content->getChildComponent (0));
        require (velSlider != nullptr && std::lround (velSlider->getValue()) == 89,
                 "F3: Strip 0 remained stale after hardware CC arrived during rebuildStrips()");
    }

    std::cout << "MIDI Learn, real-time, and Note-Off checks passed\n";
}
