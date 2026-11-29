#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "MappingPresets.h"
#include "MidiExporter.h"
#include "PatternPresets.h"
#include "SafeFileIO.h"
#include "TrackPresets.h"
#include "UiPreferences.h"
#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#endif
#if JUCE_WINDOWS
#include <windows.h>
#endif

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

struct TestFailure final : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

static void require (bool condition, const char* message) {
    if (! condition)
        throw TestFailure (message);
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

struct ScopedTestPrefsEnv final {
    juce::File tempFile;
    juce::File tempTrackPresetsDir;
    ScopedTestPrefsEnv()
        : tempFile (juce::File::getSpecialLocation (juce::File::tempDirectory)
                        .getChildFile ("slider-rhythm-test-uiprefs-" + juce::Uuid().toString() + ".xml")),
          tempTrackPresetsDir (juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("slider-rhythm-test-trackpresets-" + juce::Uuid().toString())) {
        const auto p = tempFile.getFullPathName().toStdString();
        const auto tp = tempTrackPresetsDir.getFullPathName().toStdString();
#if JUCE_WINDOWS
        _putenv_s ("SLIDER_UI_PREFS_PATH", p.c_str());
        _putenv_s ("SLIDER_TRACK_PRESETS_DIR", tp.c_str());
#else
        setenv ("SLIDER_UI_PREFS_PATH", p.c_str(), 1);
        setenv ("SLIDER_TRACK_PRESETS_DIR", tp.c_str(), 1);
#endif
    }
    ~ScopedTestPrefsEnv() {
#if JUCE_WINDOWS
        _putenv_s ("SLIDER_UI_PREFS_PATH", "");
        _putenv_s ("SLIDER_TRACK_PRESETS_DIR", "");
#else
        unsetenv ("SLIDER_UI_PREFS_PATH");
        unsetenv ("SLIDER_TRACK_PRESETS_DIR");
#endif
        tempFile.deleteFile();
        tempTrackPresetsDir.deleteRecursively();
    }
};

static void checkEditorBindings() {
    auto p = std::make_unique<SliderRhythmMidiProcessor>();
    std::unique_ptr<juce::AudioProcessorEditor> editor (p->createEditor());
    juce::Slider* fader = nullptr;
    juce::Slider* swing = nullptr;
    juce::ComboBox* kitMenu = nullptr;
    auto kits = mappingpresets::factoryPresets();
    std::function<void (juce::Component&)> find = [&] (juce::Component& c) {
        if (auto* slider = dynamic_cast<juce::Slider*> (&c)) {
            if (fader == nullptr && slider->getSliderStyle() == juce::Slider::LinearVertical) fader = slider;
            if (slider->getTooltip() == "Global Swing") swing = slider;
        }
        if (auto* box = dynamic_cast<juce::ComboBox*> (&c); box != nullptr && box->getItemText (0) == juce::String (kits[0].name))
            kitMenu = box;
        for (auto* child : c.getChildren()) find (*child);
    };
    find (*editor);
    require (fader && swing && kitMenu, "Editor is missing a performance control");
    require (kitMenu->getNumItems() == 6, "Factory kit menu is incomplete");
    for (int i = 0; i < kitMenu->getNumItems(); ++i)
        require (kitMenu->getItemText (i) == juce::String (kits[static_cast<size_t> (i)].name), "Factory kit label mismatch");
    swing->setValue (-23, juce::sendNotificationSync);
    require (p->snapshot()->sequence.globalSwing == -23, "Swing control did not update global swing");
    auto* param = p->parameters().getRawParameterValue ("t01_slot");
    require (param && fader->getMinimum() == 0 && fader->getMaximum() == 13, "Fader range is incomplete");
    juce::TextButton* step = nullptr;
    for (auto* child : fader->getParentComponent()->getChildren())
        if (auto* button = dynamic_cast<juce::TextButton*> (child); button && button->getButtonText().isEmpty()) {
            step = button;
            break;
        }
    require (step && step->onClick, "Could not locate the first pattern step");
    fader->setValue (12, juce::sendNotificationSync);
    for (int endpoint : { 13, 0 }) {
        fader->setValue (endpoint, juce::sendNotificationSync);
        require (param->load() == endpoint, "The fader did not write its host parameter");
        const auto before = p->snapshot()->sequence.tracks[0].patterns[11];
        step->onClick();
        const auto after = p->snapshot();
        require (after->sequence.tracks[0].slot == endpoint && after->sequence.tracks[0].patterns[11].steps[0] != before.steps[0],
                 "Editing at a fader endpoint did not address the last musical slot");
    }
    kitMenu->setSelectedId (6, juce::sendNotificationSync);
    require (p->snapshot()->sequence.trackCount == 16 && p->snapshot()->activeMappingPreset.id == kits[5].id,
             "Kit menu did not load the selected mapping preset");
}

static void runAuditV2RegressionTests();
static void runAuditV3RegressionTests();

int main (int argc, char** argv) {
    if (argc >= 2 && std::string (argv[1]) == "--hold-uiprefs-lock") {
        juce::InterProcessLock holder ("SliderRhythmMidiUiPrefsLock");
        if (! holder.enter (2000)) return 2;
        std::cout << "HOLDING\n" << std::flush;
        const juce::File sentinel = (argc >= 3) ? juce::File (argv[2]) : juce::File {};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds (5000);
        while (std::chrono::steady_clock::now() < deadline) {
            if (sentinel != juce::File {} && ! sentinel.existsAsFile())
                break;
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
        }
        holder.exit();
        return 0;
    }
    try {
    juce::ScopedJuceInitialiser_GUI juce;
    ScopedTestPrefsEnv isolatedPrefs;
    auto processorPtr = std::make_unique<SliderRhythmMidiProcessor>();
    auto& processor = *processorPtr;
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

    // Slot CC maps 0..127 -> minSlot..maxSlot (default TOP=THRU, BOT=BLOCK -> 0..13 for 12 zones, default slot=4).
    processor.armMidiLearn (1, SliderRhythmMidiProcessor::slot);
    sendCC (processor, 21, 64);
    require (processor.snapshot()->bindings[1][SliderRhythmMidiProcessor::slot].cc == 21, "Track 2 did not learn CC 21");
    require (processor.snapshot()->sequence.tracks[0].slot == sliderseq::defaultTrackSlot, "Track 1 changed during Track 2 learn");
    sendCC (processor, 21, 127);
    require (processor.snapshot()->sequence.tracks[1].slot == 13, "Track 2 fader did not reach TOP THRU detent (13)");
    sendCC (processor, 21, 0);
    require (processor.snapshot()->sequence.tracks[1].slot == 0, "Track 2 CC 0 did not reach 0 BLOCK floor");
    require (processor.snapshot()->sequence.tracks[0].slot == sliderseq::defaultTrackSlot, "Track 1 responded to Track 2 CC");

    // Configurable per-track activeZones + TOP/BOT end-zone modes scale CC throw dynamically.
    processor.setTrackActiveZones (1, 4);
    sendCC (processor, 21, 127);
    require (processor.snapshot()->sequence.tracks[1].slot == 5, "Track 2 with 4 zones + TOP:THRU must map CC 127 to slot 5 (TOP)");
    processor.setTrackTopMode (1, sliderseq::EndZoneMode::off);
    require (processor.snapshot()->sequence.tracks[1].slot == 4, "Disabling TOP detent must clamp slot to activeZones (4)");
    sendCC (processor, 21, 127);
    require (processor.snapshot()->sequence.tracks[1].slot == 4, "Track 2 with 4 zones + TOP:OFF must map CC 127 to slot 4");
    sendCC (processor, 21, 0);
    require (processor.snapshot()->sequence.tracks[1].slot == 0, "Track 2 with 4 zones + BOT:BLOCK must map CC 0 to 0");
    processor.setTrackBottomMode (1, sliderseq::EndZoneMode::off);
    require (processor.snapshot()->sequence.tracks[1].slot == 1, "Disabling BOT detent must clamp slot to 1");
    processor.setTrackTopMode (1, sliderseq::EndZoneMode::thru);
    processor.setTrackBottomMode (1, sliderseq::EndZoneMode::block);
    processor.setTrackActiveZones (1, 12);
    sendCC (processor, 21, 127);
    require (processor.snapshot()->sequence.tracks[1].slot == 13, "Track 2 restored to 12 zones + TOP:THRU must reach 13");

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
    require (processor.snapshot()->sequence.tracks[2].slot == 0, "CC did not move to Track 3 bottom zone");
    require (processor.snapshot()->sequence.tracks[1].slot == 13, "CC still changed Track 2");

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
    auto reopenedPtr = std::make_unique<SliderRhythmMidiProcessor>();
    auto& reopened = *reopenedPtr;
    reopened.setStateInformation (projectState.getData(), static_cast<int> (projectState.getSize()));
    const auto restored = reopened.snapshot()->sequence.tracks[1].patterns[4];
    require (restored.name == beat.name && restored.grid == beat.grid
        && restored.length == beat.length && restored.subdivision == 16 && restored.steps == beat.steps,
        "Project state lost the loaded slot");

    // Real-time zero-allocation test under heavy load (16 tracks, 64th notes, rate=3, CC flood, 4096-sample blocks).
    {
        auto rtProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& rtProc = *rtProcPtr;
        TestPlayHead playHead;
        rtProc.setPlayHead (&playHead);
        rtProc.prepareToPlay (48000.0, 4096);
        rtProc.edit ([] (auto& s) {
            s.sequence.trackCount = 16;
            s.sequence.globalSwing = 35;
            for (int t = 0; t < 16; ++t) {
                s.sequence.tracks[static_cast<size_t> (t)].slot = 1;
                s.sequence.tracks[static_cast<size_t> (t)].rate = 3.0;
                auto& p = s.sequence.tracks[static_cast<size_t> (t)].patterns[0];
                p.grid = p.length = p.subdivision = 64;
                p.steps.fill (true);
            }
            s.bindings[0][SliderRhythmMidiProcessor::slot] = { 10, 1 };
            s.bindings[1][SliderRhythmMidiProcessor::velocity] = { 11, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::globalSwing] = { 12, 1 };
        });

        juce::AudioBuffer<float> audio (2, 4096);
        juce::MidiBuffer hostMidi;
        hostMidi.ensureSize (32768);
        const uint8_t ccA[3] { 0xb0, 10, 64 };
        const uint8_t ccB[3] { 0xb0, 11, 100 };
        const uint8_t ccG[3] { 0xb0, 12, 90 };

        playHead.ppq = 0.0;
        rtProc.processBlock (audio, hostMidi);

        gAllocationCount = 0;
        gCountAllocations = true;
        for (int b = 1; b <= 8; ++b) {
            hostMidi.clear();
            hostMidi.addEvent (ccA, 3, 12);
            hostMidi.addEvent (ccB, 3, 250);
            hostMidi.addEvent (ccG, 3, 500);
            playHead.ppq = b * (4096.0 * 120.0 / (60.0 * 48000.0));
            rtProc.processBlock (audio, hostMidi);
        }
        gCountAllocations = false;
        require (gAllocationCount == 0, "processBlock allocated memory on the audio thread");
    }

    // Note-Off exact pairing test across EMPTY floor slam, mute, note/channel changes, slot switch, 3-beat loop wrap, seek, and bypass.
    {
        auto noteProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& noteProc = *noteProcPtr;
        TestPlayHead playHead;
        playHead.bpm = 120.0;
        playHead.looping = true;
        playHead.loopStartPpq = 0.0;
        playHead.loopEndPpq = 3.0;
        noteProc.setPlayHead (&playHead);
        noteProc.prepareToPlay (48000.0, 512);
        noteProc.edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::mute] = { 30, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::momentary, false };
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
            if (iter == 10) midi.addEvent (juce::MidiMessage::controllerEvent (1, 31, 60), n / 2);
            if (iter == 25) midi.addEvent (juce::MidiMessage::controllerEvent (1, 32, 20), n / 2);
            if (iter == 40) midi.addEvent (juce::MidiMessage::controllerEvent (1, 30, 127), 5);
            if (iter == 55) midi.addEvent (juce::MidiMessage::controllerEvent (1, 30, 0), 5);
            if (iter == 70) midi.addEvent (juce::MidiMessage::controllerEvent (1, 33, 0), 10);   // slam Open HH fader to EMPTY mid-gate
            if (iter == 85) midi.addEvent (juce::MidiMessage::controllerEvent (1, 33, 100), 10); // bring Open HH back up
            if (iter == 120) playHead.bpm = 90.0;
            if (iter == 160) ppq = 1.75;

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

    // v2 -> v4 project state migration check: legacy slot 0->1, groove 75 -> globalSwing +50, modMode, Open HH gate/choke, Fill velocityScale.
    {
        juce::XmlElement legacyRoot ("SliderRhythmMidi");
        legacyRoot.setAttribute ("version", 2);
        legacyRoot.setAttribute ("trackCount", 4);
        for (int i = 0; i < 4; ++i) {
            auto* t = legacyRoot.createNewChildElement ("Track");
            t->setAttribute ("index", i);
            t->setAttribute ("slot", i); // legacy 0..3 -> v4 1..4
            t->setAttribute ("groove", i == 0 ? 75 : 50); // legacy groove 75 -> globalSwing +50, track 0 = 100%, others 0%
            t->setAttribute ("modMode", i == 0 ? 1 : (i == 2 ? 1 : 0));
            auto* p = t->createNewChildElement ("Pattern");
            p->setAttribute ("slot", 10);
            p->setAttribute ("name", "Legacy Fill");
            p->setAttribute ("grid", 16);
            p->setAttribute ("subdivision", 16);
            p->setAttribute ("length", 16);
            p->setAttribute ("steps", juce::String::repeatedString ("0", 64));
        }
        juce::MemoryBlock legacyBin;
        SliderRhythmMidiProcessor::copyXmlToBinary (legacyRoot, legacyBin);
        auto migratedPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& migrated = *migratedPtr;
        migrated.setStateInformation (legacyBin.getData(), static_cast<int> (legacyBin.getSize()));
        const auto snap = migrated.snapshot();
        require (snap->sequence.tracks[0].slot == 1 && snap->sequence.tracks[1].slot == 2, "v2 -> v4 slot shift failed");
        require (snap->sequence.tracks[0].activeZones == 12, "v2 -> v4 activeZones default failed");
        require (snap->sequence.globalSwing == 50, "v2 -> v4 globalSwing migration failed");
        require (snap->sequence.tracks[0].groove == 100 && snap->sequence.tracks[1].groove == 0, "v2 -> v4 per-track swing % migration failed");
        require (snap->sequence.tracks[0].modShape == sliderseq::ModShape::rampDown, "v2 track 0 modMode migration failed");
        require (snap->sequence.tracks[2].modShape == sliderseq::ModShape::cos16, "v2 track 2 modMode migration failed");
        require (std::abs (snap->sequence.tracks[3].gateTicks - 144.0) < 1e-6, "v2 Open HH gate migration failed");
        require (snap->sequence.tracks[3].chokeMask == (1u << 2), "v2 Open HH chokeMask migration failed");
        require (std::abs (snap->sequence.tracks[0].patterns[10].velocityScale - 0.72f) < 1e-4f, "v2 Fill velocityScale migration failed");
        require (snap->sequence.unmappedMode == sliderseq::UnmappedRouteMode::block
                 && snap->sequence.tracks[0].topMode == sliderseq::EndZoneMode::off
                 && snap->sequence.tracks[0].bottomMode == sliderseq::EndZoneMode::off,
                 "v2 legacy GEN routing migration failed");
    }

    // APVTS 145 host parameters check (1 global_swing + 16x9 per-track including Macro): exact count, zero-alloc modulation.
    {
        auto apvtsProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& apvtsProc = *apvtsProcPtr;
        require (apvtsProc.getParameters().size() == 145, "Expected 145 exposed host parameters (1 global + 16 tracks x 9)");
        TestPlayHead playHead;
        apvtsProc.setPlayHead (&playHead);
        apvtsProc.prepareToPlay (48000.0, 512);

        auto* globalSwingParam = apvtsProc.parameters().getParameter (SliderRhythmMidiProcessor::globalSwingParamId());
        auto* loopParam = apvtsProc.parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "loop_steps"));
        auto* slotParam = apvtsProc.parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "slot"));
        auto* muteParam = apvtsProc.parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "mute"));
        auto* velParam = apvtsProc.parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "velocity"));
        auto* macroParam = apvtsProc.parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "macro"));
        require (globalSwingParam && loopParam && slotParam && muteParam && velParam && macroParam, "Missing expected host parameter IDs");

        globalSwingParam->setValueNotifyingHost (globalSwingParam->convertTo0to1 (34.0f));
        loopParam->setValueNotifyingHost (loopParam->convertTo0to1 (4.0f));
        slotParam->setValueNotifyingHost (slotParam->convertTo0to1 (2.0f));
        velParam->setValueNotifyingHost (velParam->convertTo0to1 (77.0f));
        macroParam->setValueNotifyingHost (macroParam->convertTo0to1 (55.0f));

        juce::AudioBuffer<float> audio (2, 512);
        juce::MidiBuffer hostMidi;
        hostMidi.ensureSize (32768);
        apvtsProc.processBlock (audio, hostMidi);

        gAllocationCount = 0;
        gCountAllocations = true;
        for (int b = 1; b <= 6; ++b) {
            const float vNorm = velParam->convertTo0to1 (static_cast<float> (60 + b * 5));
            velParam->setValue (vNorm);
            velParam->sendValueChangedMessageToListeners (vNorm);
            const float gNorm = globalSwingParam->convertTo0to1 (static_cast<float> (-20 + b * 10));
            globalSwingParam->setValue (gNorm);
            globalSwingParam->sendValueChangedMessageToListeners (gNorm);
            const float mNorm = b == 3 ? 1.0f : 0.0f;
            muteParam->setValue (mNorm);
            muteParam->sendValueChangedMessageToListeners (mNorm);
            const float macNorm = macroParam->convertTo0to1 (static_cast<float> (10 * b));
            macroParam->setValue (macNorm);
            macroParam->sendValueChangedMessageToListeners (macNorm);
            hostMidi.clear();
            playHead.ppq = b * (512.0 * 120.0 / (60.0 * 48000.0));
            apvtsProc.processBlock (audio, hostMidi);
        }
        gCountAllocations = false;
        require (gAllocationCount == 0, "Host parameter modulation caused audio-thread heap allocation");

        const auto snap = apvtsProc.snapshot();
        require (snap->sequence.globalSwing == 40, "Global Swing host param did not sync to snapshot");
        require (snap->sequence.tracks[0].loopStepsOverride == 4, "Loop Steps override did not sync to snapshot");
        require (snap->sequence.tracks[0].slot == 2, "Host Slot parameter did not sync to snapshot");
        require (snap->sequence.tracks[0].macroValue == 60, "Host Macro parameter did not sync to snapshot");
        require (snap->sequence.tracks[0].patterns[0].length == 16 && snap->sequence.tracks[0].patterns[1].length == 16,
                 "Non-destructive Loop Steps override must not overwrite stored pattern lengths");

        // Save/restore round trip preserves globalSwing, activeZones, 3-zone routing, multi-zone Macro zones + deadzones, slot, and Loop Steps.
        apvtsProc.setTrackActiveZones (0, 6);
        apvtsProc.setTrackTopMode (0, sliderseq::EndZoneMode::block);
        apvtsProc.setTrackMidMode (0, sliderseq::MidRouteMode::genPlusThru);
        apvtsProc.setTrackBottomMode (0, sliderseq::EndZoneMode::thru);
        std::array<sliderseq::MacroZone, sliderseq::maxMacroZones> customZones = sliderseq::makeDefaultMacroZones();
        customZones[0] = { 15, 65, sliderseq::MacroTarget::velocity, 127 };
        customZones[1] = { 40, 90, sliderseq::MacroTarget::loopSteps, 4 };
        customZones[2] = { 75, 100, sliderseq::MacroTarget::slot, 5 };
        apvtsProc.setTrackMacroZones (0, customZones, 3, "Set Custom Zones");
        juce::MemoryBlock saved;
        apvtsProc.getStateInformation (saved);
        auto reloadedPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& reloaded = *reloadedPtr;
        reloaded.setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        const auto rs = reloaded.snapshot();
        require (rs->sequence.globalSwing == 40, "Reloaded state lost Global Swing");
        require (rs->sequence.tracks[0].activeZones == 6, "Reloaded state lost activeZones");
        require (rs->sequence.tracks[0].topMode == sliderseq::EndZoneMode::block, "Reloaded state lost topMode");
        require (rs->sequence.tracks[0].midMode == sliderseq::MidRouteMode::genPlusThru, "Reloaded state lost midMode");
        require (rs->sequence.tracks[0].bottomMode == sliderseq::EndZoneMode::thru, "Reloaded state lost bottomMode");
        require (rs->sequence.tracks[0].macroZoneCount == 3
                 && rs->sequence.tracks[0].macroZones[0] == customZones[0]
                 && rs->sequence.tracks[0].macroZones[1] == customZones[1]
                 && rs->sequence.tracks[0].macroZones[2] == customZones[2],
                 "Reloaded state lost custom multi-zone Macro zones/deadzones");
        require (rs->sequence.tracks[0].macroValue == 60, "Reloaded state lost macroValue");
        require (rs->sequence.tracks[0].loopStepsOverride == 4, "Reloaded state lost Loop Steps");
        require (rs->sequence.tracks[0].slot == 2, "Reloaded state lost host Slot");
    }

    // Per-track 3-zone MIDI routing (TOP/MID/0), Ableton Ch 1 smart matching, unmapped note policy, and THRU pre-M/S + zero stuck notes.
    {
        auto routeProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& routeProc = *routeProcPtr;
        TestPlayHead playHead;
        routeProc.setPlayHead (&playHead);
        routeProc.prepareToPlay (48000.0, 512);

        auto sendNoteAndCollect = [&] (int ch, int nt, bool isOn, bool& sawNoteOn, bool& sawNoteOff, int targetNote = -1) {
            juce::AudioBuffer<float> audio (2, 512);
            juce::MidiBuffer midi;
            if (isOn) midi.addEvent (juce::MidiMessage::noteOn (ch, nt, static_cast<juce::uint8> (100)), 10);
            else midi.addEvent (juce::MidiMessage::noteOff (ch, nt), 10);
            playHead.playing = false; // Auditioning / routing works even while stopped
            routeProc.processBlock (audio, midi);
            sawNoteOn = sawNoteOff = false;
            const int checkNt = targetNote >= 0 ? targetNote : nt;
            for (const auto m : midi) {
                const auto msg = m.getMessage();
                if (msg.getNoteNumber() == checkNt) {
                    if (msg.isNoteOn()) sawNoteOn = true;
                    if (msg.isNoteOff()) sawNoteOff = true;
                }
            }
        };

        bool on = false, off = false;
        // Track 0 owns Kick (Note 36, Ch 10). Default: slot=1, TOP=THRU, MID=GEN, BOT=BLOCK, unmapped=THRU.
        // 1) In MID=GEN, incoming Ableton Ch 1 Note 36 must be BLOCKED (replaced by generator).
        sendNoteAndCollect (1, 36, true, on, off);
        require (! on, "MID:GEN must block incoming Kick Note 36 (even arriving on Ableton Ch 1)");
        // 2) Unmapped Note 55 (Crash) passes through when unmappedMode == THRU, blocked when unmappedMode == BLOCK.
        sendNoteAndCollect (1, 55, true, on, off);
        require (on, "Unmapped Note 55 must pass through when unmappedMode == THRU");
        sendNoteAndCollect (1, 55, false, on, off);
        require (off, "Unmapped Note 55 Note Off must pass through");
        {
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setUnmappedMode;
            op.arg0 = static_cast<int> (sliderseq::UnmappedRouteMode::block);
            routeProc.applyUiOp (op);
        }
        sendNoteAndCollect (1, 55, true, on, off);
        require (! on, "Unmapped Note 55 must be blocked when unmappedMode == BLOCK");

        // 3) Push Track 0 to TOP (slot = 13, TOP:THRU): Ableton Ch 1 Note 36 passes through!
        routeProc.setHostParamValue (0, "slot", 13.0f);
        sendNoteAndCollect (1, 36, true, on, off);
        require (on, "TOP:THRU must pass incoming Ch 1 Kick Note 36 through");

        // 4) THRU is BEFORE M/S: muting Track 0 mid-held-note must flush Note Off immediately AND block subsequent Note On!
        routeProc.setHostParamValue (0, "mute", 1.0f);
        {
            juce::AudioBuffer<float> audio (2, 512);
            juce::MidiBuffer midi;
            routeProc.processBlock (audio, midi);
            bool flushedOff = false;
            for (const auto m : midi)
                if (m.getMessage().isNoteOff() && m.getMessage().getNoteNumber() == 36 && m.getMessage().getChannel() == 1)
                    flushedOff = true;
            require (flushedOff, "Muting a THRU track mid-note must emit immediate Note Off (zero stuck notes)");
        }
        // Release the previously held key (its Note Off was already pre-flushed on mute -> must NOT emit duplicate Note Off).
        sendNoteAndCollect (1, 36, false, on, off);
        require (! off, "Releasing an already-flushed muted key must not emit a duplicate Note Off");
        sendNoteAndCollect (1, 36, true, on, off);
        require (! on, "Muted track must block THRU input (THRU is pre-M/S)");

        // Unmute Track 0, Solo Track 1: Track 0 THRU must be blocked by Track 1 Solo (pre-M/S).
        routeProc.setHostParamValue (0, "mute", 0.0f);
        routeProc.soloTrackExclusive (1);
        sendNoteAndCollect (1, 36, true, on, off);
        require (! on, "Non-soloed track must block THRU input when another track is soloed (THRU is pre-M/S)");
        routeProc.unsoloAllTracks();

        // 5) Pull Track 0 to 0 (BOT:BLOCK) -> blocked; switch BOT to THRU -> passes through!
        routeProc.setHostParamValue (0, "slot", 0.0f);
        sendNoteAndCollect (1, 36, true, on, off);
        require (! on, "0:BLOCK must block incoming Kick Note 36");
        routeProc.setTrackBottomMode (0, sliderseq::EndZoneMode::thru);
        sendNoteAndCollect (1, 36, true, on, off);
        require (on, "0:THRU must pass incoming Kick Note 36");
        sendNoteAndCollect (1, 36, false, on, off);
        require (off, "0:THRU Note Off must pass through");

        // 6) MID:GEN+THRU passes incoming Kick Note 36 in middle zone!
        routeProc.setHostParamValue (0, "slot", 1.0f);
        routeProc.setTrackMidMode (0, sliderseq::MidRouteMode::genPlusThru);
        sendNoteAndCollect (1, 36, true, on, off);
        require (on, "MID:GEN+THRU must pass incoming Kick Note 36");
        sendNoteAndCollect (1, 36, false, on, off);
        require (off, "MID:GEN+THRU Note Off must pass");
    }

    // Mapping Preset dirty (*) detection, load/revert, and user XML round trip + UiPreferences round trip.
    {
        auto mpProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& mpProc = *mpProcPtr;
        const auto factories = mappingpresets::factoryPresets();
        require (factories.size() == 6, "Expected 6 factory mapping presets");
        const auto& drumRack = factories.back();
        mpProc.loadMappingPreset (drumRack);
        require (mappingpresets::matchesState (mpProc.snapshot()->activeMappingPreset, mpProc.snapshot()->sequence),
                 "Freshly loaded Mapping Preset must match state cleanly (not dirty)");

        // Mutate PAD 3 MIDI note -> must become dirty (*).
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setMidiNote;
        op.track = 2;
        op.arg0 = 0;
        mpProc.applyUiOp (op);
        require (! mappingpresets::matchesState (mpProc.snapshot()->activeMappingPreset, mpProc.snapshot()->sequence),
                 "Modified MIDI note must mark Mapping Preset dirty (*)");

        // Save custom preset XML to temp dir & reload.
        const auto mpDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getChildFile ("slider-mapping-test-" + juce::Uuid().toString());
        auto customMp = mappingpresets::captureFromState (mpProc.snapshot()->sequence, {}, "My Live 16", false);
        require (mappingpresets::saveUserPreset (customMp, mpDir), "Failed to save user mapping preset");
        const auto loadedUsers = mappingpresets::loadUserPresets (mpDir);
        require (loadedUsers.size() == 1 && loadedUsers[0].name == "My Live 16" && loadedUsers[0].tracks[2].midiNote == 0,
                 "Reloaded user mapping preset mismatch");
        mpDir.deleteRecursively();

        // UiPreferences XML round trip (vertical/horizontal wheel toggles, darkMode, scalePercent).
        const auto prefFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getChildFile ("slider-uiprefs-test-" + juce::Uuid().toString() + ".xml");
        uiprefs::Settings prefs { true, 85, false, true };
        require (uiprefs::save (prefs, prefFile), "Failed to save UI preferences");
        const auto readPrefs = uiprefs::load (prefFile);
        prefFile.deleteFile();
        require (readPrefs.darkMode == true && readPrefs.scalePercent == 85
                 && readPrefs.verticalWheelControls == false && readPrefs.horizontalWheelControls == true,
                 "UI preferences round trip mismatch");
    }

    // Workflow tests: Toggle vs Momentary CC, optional Note On Learn switch, 3-state GEN/GEN+THRU/THRU,
    // playhead active step, Ableton-style exclusive/additive solo + UNMUTE/UNSOLO ALL, and .mid export round trip.
    {
        auto wfProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& wfProc = *wfProcPtr;
        TestPlayHead playHead;
        wfProc.setPlayHead (&playHead);
        wfProc.prepareToPlay (48000.0, 512);

        wfProc.setLearnTriggerMode (SliderRhythmMidiProcessor::TriggerMode::toggle);
        wfProc.armMidiLearn (0, SliderRhythmMidiProcessor::mute);
        sendCC (wfProc, 40, 127);
        sendCC (wfProc, 40, 127);
        require (wfProc.snapshot()->sequence.tracks[0].muted, "Toggle CC 127 should mute track");
        sendCC (wfProc, 40, 0);
        require (wfProc.snapshot()->sequence.tracks[0].muted, "Toggle CC 0 release must NOT unmute track");
        sendCC (wfProc, 40, 127);
        require (! wfProc.snapshot()->sequence.tracks[0].muted, "Second Toggle CC 127 should unmute track");

        wfProc.setNoteLearnEnabled (false);
        wfProc.armMidiLearn (1, SliderRhythmMidiProcessor::solo);
        {
            juce::AudioBuffer<float> audio (0, 256);
            juce::MidiBuffer midi;
            midi.addEvent (juce::MidiMessage::noteOn (1, 24, static_cast<juce::uint8> (100)), 0);
            wfProc.processBlock (audio, midi);
        }
        require (wfProc.getLearnTarget() >= 0, "Note On must be ignored during Learn while Note Learn toggle is OFF");

        wfProc.setNoteLearnEnabled (true);
        {
            juce::AudioBuffer<float> audio (0, 256);
            juce::MidiBuffer midi;
            midi.addEvent (juce::MidiMessage::noteOn (1, 24, static_cast<juce::uint8> (100)), 0);
            wfProc.processBlock (audio, midi);
        }
        require (wfProc.snapshot()->bindings[1][SliderRhythmMidiProcessor::solo].cc == 24
                 && wfProc.snapshot()->bindings[1][SliderRhythmMidiProcessor::solo].kind == SliderRhythmMidiProcessor::BindingKind::note,
                 "Note On Learn failed when Note Learn toggle is ON");

        // Per-track routing + Note Learn: learned Note 24 consumed while unmapped live Note 60 passes through.
        wfProc.edit ([] (auto& s) {
            s.playbackMode = sliderseq::PlaybackMode::gen;
            s.sequence.unmappedMode = sliderseq::UnmappedRouteMode::thru;
        });
        {
            juce::AudioBuffer<float> audio (0, 256);
            juce::MidiBuffer midi;
            midi.addEvent (juce::MidiMessage::noteOn (1, 24, static_cast<juce::uint8> (100)), 0);
            midi.addEvent (juce::MidiMessage::noteOn (1, 60, static_cast<juce::uint8> (90)), 10);
            playHead.ppq = 0.0;
            wfProc.processBlock (audio, midi);
            bool sawControlNote = false, sawLiveNote = false;
            for (const auto m : midi) {
                const auto msg = m.getMessage();
                if (msg.isNoteOn() && msg.getNoteNumber() == 24 && msg.getChannel() == 1) sawControlNote = true;
                if (msg.isNoteOn() && msg.getNoteNumber() == 60 && msg.getChannel() == 1) sawLiveNote = true;
            }
            require (! sawControlNote, "Learned Note control must be consumed and not leak to drum kit");
            require (sawLiveNote, "Unmapped live note must pass through when unmappedMode == THRU");
            require (wfProc.snapshot()->sequence.tracks[1].solo, "Learned Note On should toggle Solo");
            require (wfProc.getActiveStep (0) == 0, "Playhead active step should report step 0 at PPQ 0");
        }

        wfProc.unsoloAllTracks();
        wfProc.soloTrackExclusive (0);
        require (wfProc.snapshot()->sequence.tracks[0].solo && ! wfProc.snapshot()->sequence.tracks[1].solo, "Exclusive solo failed");
        wfProc.toggleTrackSoloAdditive (2);
        require (wfProc.snapshot()->sequence.tracks[0].solo && wfProc.snapshot()->sequence.tracks[2].solo, "Additive solo failed");
        wfProc.unsoloAllTracks();
        require (! wfProc.snapshot()->sequence.tracks[0].solo && ! wfProc.snapshot()->sequence.tracks[2].solo, "UNSOLO ALL failed");
        wfProc.setHostParamValue (0, "mute", 1.0f);
        wfProc.unmuteAllTracks();
        require (! wfProc.snapshot()->sequence.tracks[0].muted, "UNMUTE ALL failed");

        const auto midFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getChildFile ("slider-export-test-" + juce::Uuid().toString() + ".mid");
        require (midiexporter::writeMidiFile (sliderseq::makeDefaultState(), midFile, 2, 128.0), "Failed to write exported MIDI file");
        juce::FileInputStream inStream (midFile);
        juce::MidiFile parsed;
        require (inStream.openedOk() && parsed.readFrom (inStream), "Failed to parse exported MIDI file");
        require (parsed.getNumTracks() == 1 && parsed.getTimeFormat() == sliderseq::ticksPerQuarter, "Exported MIDI header mismatch");
        int noteOns = 0, noteOffs = 0;
        const auto* trackSeq = parsed.getTrack (0);
        for (int i = 0; i < trackSeq->getNumEvents(); ++i) {
            const auto& msg = trackSeq->getEventPointer (i)->message;
            if (msg.isNoteOn()) ++noteOns;
            if (msg.isNoteOff()) ++noteOffs;
        }
        require (noteOns == 28 && noteOffs == 28, "2-bar default export must contain 28 matched Note On/Off pairs");
        midFile.deleteFile();
    }

    // === Pi Astra 6.2 Max Audit Regression Tests ===

    // CRITICAL #1: CC-only edits (without editor open) must survive getStateInformation -> setStateInformation!
    {
        auto ccSaveProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& ccSaveProc = *ccSaveProcPtr;
        ccSaveProc.prepareToPlay (48000.0, 512);
        ccSaveProc.edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 50, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::slot] = { 51, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::macro] = { 52, 1 };
        });
        sendCC (ccSaveProc, 50, 42);  // Velocity -> 42
        sendCC (ccSaveProc, 51, 127); // Slot -> 13 (TOP THRU)
        sendCC (ccSaveProc, 52, 90);  // Macro -> ~71

        juce::MemoryBlock saved;
        ccSaveProc.getStateInformation (saved);

        auto ccReloadedPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& ccReloaded = *ccReloadedPtr;
        ccReloaded.setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        const auto rs = ccReloaded.snapshot();
        require (rs->sequence.tracks[0].velocity == 42, "CRITICAL #1: CC-edited velocity lost on save/reload");
        require (rs->sequence.tracks[0].slot == 13, "CRITICAL #1: CC-edited slot lost on save/reload");
        require (rs->sequence.tracks[0].macroValue == static_cast<int> (std::lround (90.0 * 100.0 / 127.0)),
                 "CRITICAL #1: CC-edited macroValue lost on save/reload");
    }

    // CRITICAL #2: >256 MIDI messages in a single block AND SysEx > 3 bytes must NEVER be dropped!
    {
        auto floodProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& floodProc = *floodProcPtr;
        floodProc.prepareToPlay (48000.0, 512);
        floodProc.edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::thru; });

        juce::AudioBuffer<float> audio (2, 512);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::noteOn (1, 60, static_cast<juce::uint8> (100)), 0);
        for (int i = 1; i <= 260; ++i)
            midi.addEvent (juce::MidiMessage::controllerEvent (1, 74, i % 128), std::min (500, i));
        midi.addEvent (juce::MidiMessage::noteOff (1, 60), 505);
        const uint8_t sysexPayload[8] { 0x7e, 0x7f, 0x06, 0x01, 0x11, 0x22, 0x33, 0x44 };
        midi.addEvent (juce::MidiMessage::createSysExMessage (sysexPayload, 8), 510);

        floodProc.processBlock (audio, midi);
        bool sawNoteOff = false, sawFullSysex = false;
        int ccCount = 0;
        for (const auto m : midi) {
            const auto msg = m.getMessage();
            if (msg.isNoteOff() && msg.getNoteNumber() == 60) sawNoteOff = true;
            if (msg.isController() && msg.getControllerNumber() == 74) ++ccCount;
            if (msg.isSysEx() && msg.getRawDataSize() == 10 && msg.getSysExDataSize() == 8) sawFullSysex = true;
        }
        require (ccCount == 260, "CRITICAL #2: Events past 256 in a single block were truncated");
        require (sawNoteOff, "CRITICAL #2: Note Off #262 was dropped by 256-entry scratch cap");
        require (sawFullSysex, "CRITICAL #2: SysEx message (>3 bytes) was dropped");
    }

    // CRITICAL #3: Bypassed Note On -> un-bypass into MID:GEN -> Note Off must STILL pass through (zero stuck notes),
    // and entering bypass must NOT flush an externally passed-through live note!
    {
        auto bpProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& bpProc = *bpProcPtr;
        TestPlayHead playHead;
        playHead.playing = false;
        bpProc.setPlayHead (&playHead);
        bpProc.prepareToPlay (48000.0, 512);

        juce::AudioBuffer<float> audio (2, 512);
        juce::MidiBuffer midi;
        // 1) Bypassed: incoming Kick Note On (Ch 1, Note 36) passes through host bypass.
        midi.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (100)), 10);
        bpProc.processBlockBypassed (audio, midi);

        // 2) Un-bypass while Track 0 is in MID:GEN (normally blocks Note 36 Note On): matching Note Off MUST pass!
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOff (1, 36), 20);
        bpProc.processBlock (audio, midi);
        bool sawOff = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOff() && m.getMessage().getNoteNumber() == 36 && m.getMessage().getChannel() == 1)
                sawOff = true;
        require (sawOff, "CRITICAL #3: Note Off for a note started during bypass was swallowed after un-bypassing");

        // 3) Active TOP:THRU passes Note On -> enter bypass -> live thru note must NOT be killed by bypass flush!
        bpProc.setHostParamValue (0, "slot", 13.0f);
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (100)), 5);
        bpProc.processBlock (audio, midi);
        midi.clear();
        bpProc.processBlockBypassed (audio, midi);
        bool killedThru = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOff() && m.getMessage().getNoteNumber() == 36 && m.getMessage().getChannel() == 1)
                killedThru = true;
        require (! killedThru, "CRITICAL #3: Entering bypass must not kill externally passed-through live notes");
    }

    // CRITICAL #4: Sustain pedal (CC64) release & All Notes Off (CC123) must pass even under OTHER:BLK!
    {
        auto pedProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& pedProc = *pedProcPtr;
        pedProc.prepareToPlay (48000.0, 512);
        juce::AudioBuffer<float> audio (2, 512);
        juce::MidiBuffer midi;

        // Press Sustain pedal while OTHER:THRU
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 0);
        pedProc.processBlock (audio, midi);

        // Switch to OTHER:BLK
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setUnmappedMode;
        op.arg0 = static_cast<int> (sliderseq::UnmappedRouteMode::block);
        pedProc.applyUiOp (op);

        // Release Sustain (CC64=0) + send CC123 (All Notes Off) -> BOTH must pass through!
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 0), 10);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 123, 0), 20);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 74, 64), 30); // Non-pedal CC still blocked under OTHER:BLK
        pedProc.processBlock (audio, midi);
        bool sawPedalUp = false, sawPanic = false, sawBlockedCc = false;
        for (const auto m : midi) {
            const auto msg = m.getMessage();
            if (msg.isController() && msg.getControllerNumber() == 64 && msg.getControllerValue() == 0) sawPedalUp = true;
            if (msg.isController() && msg.getControllerNumber() == 123) sawPanic = true;
            if (msg.isController() && msg.getControllerNumber() == 74) sawBlockedCc = true;
        }
        require (sawPedalUp, "CRITICAL #4: Sustain pedal release (CC64=0) was swallowed under OTHER:BLK");
        require (sawPanic, "CRITICAL #4: All Notes Off (CC123) was swallowed under OTHER:BLK");
        require (! sawBlockedCc, "Non-pedal unmapped CC74 should remain blocked under OTHER:BLK");
    }

    // HIGH #1, #2, #6, #7, #15 & 64-bit Double Precision Processing:
    // - 125 BPM / 48 kHz / 512-sample contiguous blocks must NOT double-trigger Kick at tick 576
    // - Loop boundary wrap at exact block end must not skip beat 1
    // - Invalid BPM (0 / NaN) must not crash or leak notes
    // - InputChannelMatch: autoLiveCh1 vs strict vs omni
    {
        auto edgeProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& edgeProc = *edgeProcPtr;
        require (edgeProc.supportsDoublePrecisionProcessing(), "Processor must support 64-bit double precision");
        TestPlayHead playHead;
        playHead.bpm = 125.0;
        playHead.playing = true;
        edgeProc.setPlayHead (&playHead);
        edgeProc.prepareToPlay (48000.0, 512);
        edgeProc.edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot; // Four on floor: 0, 288, 576, 864
        });

        int kickOns = 0;
        const double ppqPerBlock = 512.0 * 125.0 / (60.0 * 48000.0);
        juce::AudioBuffer<double> audioD (2, 512);
        juce::MidiBuffer midi;
        for (int b = 0; b < 180; ++b) { // > 4 beats at 125 BPM
            playHead.ppq = b * ppqPerBlock;
            midi.clear();
            edgeProc.processBlock (audioD, midi);
            for (const auto m : midi)
                if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36)
                    ++kickOns;
            if (playHead.ppq + ppqPerBlock >= 4.0) break;
        }
        require (kickOns == 4, "HIGH #6: 125 BPM / 48 kHz / 512-sample blocks must emit exactly 4 kicks per bar (no double trigger)");

        // Invalid BPM = NaN must not crash and MUST flush any active generated note cleanly with Note Off.
        playHead.bpm = 125.0;
        playHead.ppq = 0.0;
        midi.clear();
        edgeProc.processBlock (audioD, midi); // Starts Beat 1 kick (gate = 24 ticks > 1 block at 125 BPM / 48 kHz)
        bool sawActiveKickBeforeNan = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36)
                sawActiveKickBeforeNan = true;
        require (sawActiveKickBeforeNan, "HIGH #6 setup: Expected active kick before NaN BPM test");
        playHead.bpm = std::numeric_limits<double>::quiet_NaN();
        midi.clear();
        edgeProc.processBlock (audioD, midi);
        bool sawNanFlushOff = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOff() && m.getMessage().getNoteNumber() == 36)
                sawNanFlushOff = true;
        require (sawNanFlushOff, "HIGH #6: NaN BPM failed to emit Note Off for active note");

        // InputChannelMatch strict vs autoLiveCh1:
        auto chProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& chProc = *chProcPtr;
        TestPlayHead chPh;
        chPh.playing = false;
        chProc.setPlayHead (&chPh);
        chProc.prepareToPlay (48000.0, 512);
        // Track 0 is Ch 10 Note 36, MID:GEN. Under default autoLiveCh1: Ch 1 Note 36 is blocked, Ch 2 Note 36 passes (unmapped=THRU).
        juce::AudioBuffer<float> audioF (2, 512);
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (100)), 0);
        midi.addEvent (juce::MidiMessage::noteOn (2, 36, static_cast<juce::uint8> (100)), 10);
        chProc.processBlock (audioF, midi);
        bool sawCh1 = false, sawCh2 = false;
        for (const auto m : midi) {
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36) {
                if (m.getMessage().getChannel() == 1) sawCh1 = true;
                if (m.getMessage().getChannel() == 2) sawCh2 = true;
            }
        }
        require (! sawCh1 && sawCh2, "HIGH #15: autoLiveCh1 must match Ch 1 to Track 0 (Ch 10) while leaving Ch 2 unmapped");

        // Under strict: Ch 1 Note 36 must NOT match Track 0 (Ch 10) and passes through as unmapped!
        chProc.setInputChannelMatch (sliderseq::InputChannelMatch::strict);
        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (100)), 0);
        chProc.processBlock (audioF, midi);
        sawCh1 = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getChannel() == 1 && m.getMessage().getNoteNumber() == 36)
                sawCh1 = true;
        require (sawCh1, "HIGH #15: strict channel match must not route Ch 1 Note 36 to Ch 10 Track 0");
    }

    // HIGH #14 & MEDIUM #10: Dense 16-track 64th 3x 8-bar MIDI export must NOT truncate at 16,384 events,
    // and sparse export must emit explicit End-of-Track at exact requested bar length.
    {
        auto dense = sliderseq::makeDefaultState();
        dense.trackCount = 16;
        for (int t = 0; t < 16; ++t) {
            auto& tr = dense.tracks[static_cast<size_t> (t)];
            tr.slot = 1;
            tr.rate = 3.0;
            tr.chokeMask = 0;
            tr.midiNote = 36 + t;
            tr.patterns[0].grid = tr.patterns[0].length = tr.patterns[0].subdivision = 64;
            tr.patterns[0].steps.fill (true);
        }
        const auto denseFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getChildFile ("slider-dense-export-" + juce::Uuid().toString() + ".mid");
        require (midiexporter::writeMidiFile (dense, denseFile, 8, 120.0, 4, 4), "Dense 8-bar export failed");
        juce::FileInputStream inDense (denseFile);
        juce::MidiFile parsedDense;
        require (inDense.openedOk() && parsedDense.readFrom (inDense), "Failed to parse dense MIDI file");
        int denseOns = 0;
        for (int i = 0; i < parsedDense.getTrack (0)->getNumEvents(); ++i)
            if (parsedDense.getTrack (0)->getEventPointer (i)->message.isNoteOn()) ++denseOns;
        denseFile.deleteFile();
        require (denseOns == 24576, "HIGH #14: Dense 16-track 64th 3x 8-bar export must emit all 24,576 onsets (no truncation)");

        // Sparse 4-bar 3/4 export: explicit End-of-Track at 4 * 3 * 288 = 3456 ticks.
        auto sparse = sliderseq::makeDefaultState();
        sparse.trackCount = 1;
        sparse.tracks[0].patterns[0] = sliderseq::makePattern ("One", 16, { 0 });
        const auto sparseFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getChildFile ("slider-sparse-34-" + juce::Uuid().toString() + ".mid");
        require (midiexporter::writeMidiFile (sparse, sparseFile, 4, 120.0, 3, 4), "Sparse 3/4 export failed");
        juce::FileInputStream inSparse (sparseFile);
        juce::MidiFile parsedSparse;
        require (inSparse.openedOk() && parsedSparse.readFrom (inSparse), "Failed to parse sparse MIDI file");
        const double lastTs = parsedSparse.getTrack (0)->getEndTime();
        sparseFile.deleteFile();
        require (std::abs (lastTs - 3456.0) < 1.0, "MEDIUM #10: Exported 4-bar 3/4 MIDI clip must preserve exact 3456-tick End-of-Track");
    }

    // MEDIUM #4: Note Learn rejects non-note controls (e.g. macro) and HLD Note Off releases Mute even after disabling Note Learn!
    {
        auto nlProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& nlProc = *nlProcPtr;
        nlProc.prepareToPlay (48000.0, 512);
        nlProc.setNoteLearnEnabled (true);
        nlProc.armMidiLearn (0, SliderRhythmMidiProcessor::macro);
        {
            juce::AudioBuffer<float> audio (0, 256);
            juce::MidiBuffer midi;
            midi.addEvent (juce::MidiMessage::noteOn (1, 48, static_cast<juce::uint8> (100)), 0);
            nlProc.processBlock (audio, midi);
        }
        require (nlProc.getLearnTarget() >= 0, "MEDIUM #4: Macro must NOT bind to Note On during Note Learn");

        // Bind Mute in HLD mode to Note 25, hold it down, turn NOTE learn OFF, then release Note 25 -> must unmute!
        nlProc.setLearnTriggerMode (SliderRhythmMidiProcessor::TriggerMode::momentary);
        nlProc.armMidiLearn (0, SliderRhythmMidiProcessor::mute);
        {
            juce::AudioBuffer<float> audio (0, 256);
            juce::MidiBuffer midi;
            midi.addEvent (juce::MidiMessage::noteOn (1, 25, static_cast<juce::uint8> (100)), 0);
            nlProc.processBlock (audio, midi); // Learn
            midi.clear();
            midi.addEvent (juce::MidiMessage::noteOn (1, 25, static_cast<juce::uint8> (100)), 0);
            nlProc.processBlock (audio, midi); // Hold -> Mute ON
            require (nlProc.snapshot()->sequence.tracks[0].muted, "HLD Note On should mute Track 0");

            nlProc.setNoteLearnEnabled (false);
            midi.clear();
            midi.addEvent (juce::MidiMessage::noteOff (1, 25), 0);
            nlProc.processBlock (audio, midi); // Release -> must unmute even though noteLearnEnabled is now false!
            require (! nlProc.snapshot()->sequence.tracks[0].muted, "MEDIUM #4: HLD Note Off must release Mute even after Note Learn toggle is turned OFF");

            // L3: HLD Note Off arriving while in ALL THRU must still release Mute cleanly.
            nlProc.setNoteLearnEnabled (true);
            midi.clear();
            midi.addEvent (juce::MidiMessage::noteOn (1, 25, static_cast<juce::uint8> (100)), 0);
            nlProc.processBlock (audio, midi);
            require (nlProc.snapshot()->sequence.tracks[0].muted, "HLD Note On should re-mute Track 0");

            nlProc.edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::thru; });
            midi.clear();
            midi.addEvent (juce::MidiMessage::noteOff (1, 25), 0);
            nlProc.processBlock (audio, midi);
            nlProc.edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::gen; });
            require (! nlProc.snapshot()->sequence.tracks[0].muted, "L3: HLD Note Off during ALL THRU must release Mute");

            // L4: MIDI Learn must refuse sustain/sostenuto/panic CCs (64, 66, 120, 121, 123).
            nlProc.armMidiLearn (0, SliderRhythmMidiProcessor::velocity);
            midi.clear();
            midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 0);
            midi.addEvent (juce::MidiMessage::controllerEvent (1, 123, 0), 1);
            nlProc.processBlock (audio, midi);
            require (nlProc.getLearnTarget() >= 0, "L4: MIDI Learn must ignore sustain/panic CCs");
            nlProc.cancelMidiLearn();
        }
    }

    // C1: DAW Loop playback must continue firing on every loop pass (8 passes of 4-beat loop = 32 Kick hits) and after Bypass.
    {
        auto loopProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& loopProc = *loopProcPtr;
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.looping = true;
        ph.loopStartPpq = 0.0;
        ph.loopEndPpq = 4.0;
        loopProc.setPlayHead (&ph);
        loopProc.prepareToPlay (48000.0, 512);
        loopProc.edit ([] (auto& s) { s.sequence.trackCount = 1; s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot; });

        const double ppqPerBlock = 512.0 * ph.bpm / (60.0 * 48000.0);
        int kickOns = 0;
        double ppq = 0.0;
        const int blocksFor8Bars = static_cast<int> (std::ceil (32.0 / ppqPerBlock));
        juce::AudioBuffer<float> audio (0, 512);
        juce::MidiBuffer midi;
        for (int b = 0; b < blocksFor8Bars; ++b) {
            ph.ppq = ppq;
            midi.clear();
            loopProc.processBlock (audio, midi);
            for (const auto meta : midi)
                if (meta.getMessage().isNoteOn() && meta.getMessage().getNoteNumber() == 36) ++kickOns;
            ppq += ppqPerBlock;
            while (ppq >= ph.loopEndPpq) ppq -= (ph.loopEndPpq - ph.loopStartPpq);
        }
        const auto loopMsg = "C1: 8 passes of 4-beat loop should emit exactly 32 Kick notes, got " + std::to_string (kickOns);
        require (kickOns == 32, loopMsg.c_str());

        // Bypass for one full 4-beat loop pass, then return to ACTIVE and verify Kick resumes immediately.
        const int blocksFor1Bar = static_cast<int> (std::ceil (4.0 / ppqPerBlock));
        for (int b = 0; b < blocksFor1Bar; ++b) {
            ph.ppq = ppq;
            midi.clear();
            loopProc.processBlockBypassed (audio, midi);
            ppq += ppqPerBlock;
            while (ppq >= ph.loopEndPpq) ppq -= (ph.loopEndPpq - ph.loopStartPpq);
        }
        int resumedKickOns = 0;
        for (int b = 0; b < blocksFor1Bar * 2; ++b) {
            ph.ppq = ppq;
            midi.clear();
            loopProc.processBlock (audio, midi);
            for (const auto meta : midi)
                if (meta.getMessage().isNoteOn() && meta.getMessage().getNoteNumber() == 36) ++resumedKickOns;
            ppq += ppqPerBlock;
            while (ppq >= ph.loopEndPpq) ppq -= (ph.loopEndPpq - ph.loopStartPpq);
        }
        require (resumedKickOns >= 7 && resumedKickOns <= 9, "C1: Loop playback must resume emitting notes immediately after Bypass");
    }

    // M1: Audio thread preempting during edit() / setStateInformation() APVTS sync must NOT roll back edited parameters.
    {
        struct PreemptListener final : public juce::AudioProcessorListener {
            SliderRhythmMidiProcessor& proc;
            TestPlayHead& ph;
            bool armed = false;
            bool fired = false;
            int observedVel = -1;
            PreemptListener (SliderRhythmMidiProcessor& p, TestPlayHead& head) : proc (p), ph (head) {}
            void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {
                if (! armed || fired) return;
                fired = true;
                juce::AudioBuffer<float> a (0, 256);
                juce::MidiBuffer m;
                ph.ppq = 0.0;
                proc.processBlock (a, m);
                for (const auto meta : m)
                    if (meta.getMessage().isNoteOn() && meta.getMessage().getNoteNumber() == 36) {
                        observedVel = meta.getMessage().getVelocity();
                        break;
                    }
            }
            void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
        };

        auto raceProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& raceProc = *raceProcPtr;
        TestPlayHead ph;
        ph.bpm = 120.0;
        raceProc.setPlayHead (&ph);
        raceProc.prepareToPlay (48000.0, 256);
        raceProc.edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot;
            s.sequence.tracks[0].modAmount = 0;
            s.sequence.tracks[0].velocity = 100;
        });
        PreemptListener listener (raceProc, ph);
        raceProc.addListener (&listener);
        listener.armed = true;
        raceProc.edit ([] (auto& s) { s.sequence.tracks[0].velocity = 40; });
        raceProc.removeListener (&listener);
        require (listener.fired && listener.observedVel == 40, "M1: Audio block during edit() APVTS sync rolled back velocity to stale value");
    }

    // M2: Heavy 16-track 64th 3x density across 4096-sample blocks with choke must match unbounded renderOnsetsVector exactly.
    {
        auto denseProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& denseProc = *denseProcPtr;
        TestPlayHead ph;
        ph.bpm = 120.0;
        denseProc.setPlayHead (&ph);
        denseProc.prepareToPlay (48000.0, 4096);
        denseProc.edit ([] (auto& s) {
            s.sequence.trackCount = sliderseq::maxTracks;
            for (int i = 0; i < sliderseq::maxTracks; ++i) {
                auto& t = s.sequence.tracks[static_cast<size_t> (i)];
                t.slot = 1;
                t.rate = 3.0;
                t.midiNote = 36 + i;
                t.midiChannel = 10;
                t.chokeMask = (i == 3) ? static_cast<uint16_t> (1u << 2) : 0u;
                auto& pat = t.patterns[0];
                pat.grid = pat.subdivision = pat.length = 64;
                pat.steps.fill (true);
            }
        });
        const auto snap = denseProc.snapshot();
        const auto renderSt = sliderseq::toRenderState (snap->sequence, sliderseq::PlaybackMode::gen);
        const double ppqPerBlock = 4096.0 * ph.bpm / (60.0 * 48000.0);
        const int blocks = 4;
        const double endTick = blocks * ppqPerBlock * sliderseq::ticksPerQuarter;
        const auto expected = sliderseq::renderOnsetsVector (renderSt, 0.0, endTick);

        struct RtOnset { int sample; int channel; int note; int velocity; };
        std::vector<RtOnset> rtOns;
        juce::AudioBuffer<float> audio (0, 4096);
        juce::MidiBuffer midi;
        for (int b = 0; b < blocks; ++b) {
            ph.ppq = b * ppqPerBlock;
            midi.clear();
            denseProc.processBlock (audio, midi);
            for (const auto meta : midi)
                if (meta.getMessage().isNoteOn())
                    rtOns.push_back ({ b * 4096 + meta.samplePosition,
                                       meta.getMessage().getChannel(),
                                       meta.getMessage().getNoteNumber(),
                                       static_cast<int> (meta.getMessage().getVelocity()) });
        }
        require (rtOns.size() == expected.size(),
                 "M2: Dense 16-track 64th 3x 4096-sample blocks truncated onsets vs renderOnsetsVector");
        const double samplesPerTick = (60.0 * 48000.0) / (ph.bpm * sliderseq::ticksPerQuarter);
        for (size_t i = 0; i < expected.size(); ++i) {
            const int expSample = static_cast<int> (std::floor (expected[i].absoluteTick * samplesPerTick));
            require (rtOns[i].channel == expected[i].channel
                     && rtOns[i].note == expected[i].note
                     && rtOns[i].velocity == expected[i].velocity
                     && std::abs (rtOns[i].sample - expSample) <= 1,
                     "M2: Event-by-event mismatch between real-time processBlock and offline renderOnsetsVector");
        }
    }

    // M3: Binding Macro zones keeps base track velocity & rate untouched at macroValue=0% (unipolar single-direction!).
    {
        auto macroDirectProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& macroDirectProc = *macroDirectProcPtr;
        auto zones = sliderseq::makeDefaultMacroZones();
        zones[0] = { 20, 80, sliderseq::MacroTarget::velocity, 127 };
        zones[1] = { 50, 100, sliderseq::MacroTarget::rate, 3 };
        macroDirectProc.setTrackMacroZones (0, zones, 2, "Bind VEL & RATE");
        {
            const auto s = macroDirectProc.snapshot();
            const auto eff = sliderseq::computeEffectiveTrackForPattern (s->sequence.tracks[0], s->sequence.tracks[0].patterns[0]);
            require (eff.velocity == 100, "M3: Unipolar Macro at 0% must preserve base track velocity");
            require (std::abs (eff.rate - 1.0) < 1e-6, "M3: Unipolar Macro at 0% must preserve base track rate");
        }
        require (macroDirectProc.undo(), "M3: setTrackMacroZones must be Undoable");
        require (macroDirectProc.snapshot()->sequence.tracks[0].macroZoneCount == 1
                 && macroDirectProc.snapshot()->sequence.tracks[0].macroZones[0].target == sliderseq::MacroTarget::none,
                 "M3: Undo did not restore default 1-zone empty Macro");
        require (macroDirectProc.redo() && macroDirectProc.snapshot()->sequence.tracks[0].macroZoneCount == 2,
                 "M3: Redo did not restore 2-zone Macro");
    }

    checkEditorBindings();

    runAuditV2RegressionTests();
    runAuditV3RegressionTests();

    std::cout << "MIDI Learn, real-time, mapping presets, project migration, and parameter contract checks passed\n";
    return 0;
    } catch (const TestFailure& err) {
        std::cerr << err.what() << '\n';
        return 1;
    } catch (const std::exception& err) {
        std::cerr << "Unhandled exception: " << err.what() << '\n';
        return 1;
    }
}

static void runAuditV2RegressionTests() {
    // H1: Same-pitch live Note On + generated Note On in MID:GEN+THRU stay strictly chronological and balanced.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot; // Kick beat 1 at sample 0
            s.sequence.tracks[0].midMode = sliderseq::MidRouteMode::genPlusThru;
            s.sequence.tracks[0].gateTicks = 144.0; // long gate (> 80 samples)
        });
        std::map<std::pair<int, int>, int> active;
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::noteOn (10, 36, static_cast<juce::uint8> (110)), 80);
        ph.ppq = 0.0;
        p->processBlock (audio, midi);
        trackMidiBalance (midi, active);

        std::vector<std::tuple<int, bool>> seq;
        for (const auto m : midi)
            if (m.getMessage().isNoteOnOrOff() && m.getMessage().getNoteNumber() == 36)
                seq.emplace_back (m.samplePosition, m.getMessage().isNoteOn());
        require (seq.size() == 3
                 && std::get<0> (seq[0]) == 0 && std::get<1> (seq[0]) == true
                 && std::get<0> (seq[1]) == 80 && std::get<1> (seq[1]) == false
                 && std::get<0> (seq[2]) == 80 && std::get<1> (seq[2]) == true,
                 "H1: Expected chronological On@0 -> Off@80 -> On@80 for same-pitch generated + live Note On");

        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOff (10, 36), 10);
        ph.ppq = 256.0 * 120.0 / (60.0 * 48000.0);
        p->processBlock (audio, midi);
        trackMidiBalance (midi, active);
        require (active[{ 10, 36 }] == 0, "H1: Live Note Off in following block was dropped");
    }

    // H2: Multi-wrap short loops have zero cumulative rounding drift, exact gate duration, and bounded sub-sample cost.
    {
        // (a) 10.5-sample loop over 128 samples -> exact onset samples {0, 10, 21, 31, 42, 52, ...}
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.looping = true;
        const double ppqPerSample = ph.bpm / (60.0 * 48000.0);
        ph.loopStartPpq = 0.0;
        ph.loopEndPpq = 10.5 * ppqPerSample;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 128);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = 1;
            s.sequence.tracks[0].patterns[0] = sliderseq::makePattern ("One", 16, { 0 });
        });
        juce::AudioBuffer<float> audio (0, 128);
        juce::MidiBuffer midi;
        ph.ppq = 0.0;
        p->processBlock (audio, midi);
        std::vector<int> onSamples;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36)
                onSamples.push_back (m.samplePosition);
        require (onSamples.size() >= 6
                 && onSamples[0] == 0 && onSamples[1] == 10 && onSamples[2] == 21
                 && onSamples[3] == 31 && onSamples[4] == 42 && onSamples[5] == 52,
                 "H2: Multi-wrap 10.5-sample loop accumulated rounding drift");

        // (b) Nominal 2,000-sample gate across 1-sample blocks with 2.5-sample loop -> Note Off at sample 2,000 (not 1,668!)
        auto pGate = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead phGate;
        phGate.bpm = 120.0;
        phGate.looping = true;
        const double ticksPerSample = phGate.bpm * sliderseq::ticksPerQuarter / (60.0 * 48000.0);
        phGate.loopStartPpq = 0.0;
        phGate.loopEndPpq = 2.5 * ppqPerSample;
        pGate->setPlayHead (&phGate);
        pGate->prepareToPlay (48000.0, 1);
        pGate->edit ([ticksPerSample] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = 1;
            s.sequence.tracks[0].gateTicks = 2000.0 * ticksPerSample; // ~24 ticks = exactly 2,000 samples at 120 BPM / 48 kHz
            s.sequence.tracks[0].patterns[0] = sliderseq::makePattern ("One", 16, { 0 });
        });
        // Trigger Note On at sample 0, then clear step 0 (without seeking) so the 2,000-sample gate rings undisturbed
        // across ~800 wraps of the 2.5-sample loop in 1-sample blocks.
        juce::AudioBuffer<float> a1 (0, 1);
        juce::MidiBuffer m1;
        phGate.ppq = 0.0;
        pGate->processBlock (a1, m1);
        bool sawInitialOn = false;
        for (const auto m : m1)
            if (m.getMessage().isNoteOn()) sawInitialOn = true;
        require (sawInitialOn, "H2: Expected initial Note On at sample 0");

        SliderRhythmMidiProcessor::StateOp clearStep;
        clearStep.kind = SliderRhythmMidiProcessor::OpKind::setStep;
        clearStep.track = 0;
        clearStep.slotIndex = 0;
        clearStep.arg0 = 0;
        clearStep.barg = false;
        pGate->applyUiOp (clearStep);

        double curPpq = ppqPerSample;
        int offAtSample = -1;
        for (int s = 1; s <= 2100; ++s) {
            phGate.ppq = curPpq;
            m1.clear();
            pGate->processBlock (a1, m1);
            for (const auto m : m1)
                if (m.getMessage().isNoteOff() && offAtSample < 0)
                    offAtSample = s;
            curPpq += ppqPerSample;
            while (curPpq >= phGate.loopEndPpq) curPpq -= (phGate.loopEndPpq - phGate.loopStartPpq);
        }
        const auto gateMsg = "H2: Short loop altered 2,000-sample gate, Note Off landed at sample " + std::to_string (offAtSample);
        require (offAtSample == 2000, gateMsg.c_str());

        // (c) Degenerate 0.125-sample sub-sample loop over 128 samples must stay bounded well under real-time deadline.
        auto pSub = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead phSub;
        phSub.bpm = 120.0;
        phSub.looping = true;
        phSub.loopStartPpq = 0.0;
        phSub.loopEndPpq = 0.125 * ppqPerSample;
        pSub->setPlayHead (&phSub);
        pSub->prepareToPlay (48000.0, 128);
        juce::AudioBuffer<float> a128 (0, 128);
        juce::MidiBuffer m128;
        const auto t0 = std::chrono::steady_clock::now();
        pSub->processBlock (a128, m128);
        const auto elapsedMs = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
        require (elapsedMs < 5.0, "H2: Sub-sample degenerate loop exceeded real-time budget");
    }

    // H3: VST3 2,048-event compaction preserves all Tier-1 Note Offs even under 2,048 earlier poly-aftertouch messages.
    {
        juce::MidiBuffer src, dst;
        for (int i = 0; i < 2048; ++i)
            src.addEvent (juce::MidiMessage::aftertouchChange (1, 60, i % 128), i % 100);
        src.addEvent (juce::MidiMessage::noteOff (10, 36), 200);
        src.addEvent (juce::MidiMessage::noteOff (10, 42), 201);
        SliderRhythmMidiProcessor::compactVst3OutputBuffer (src, dst, 256, 2048);
        int total = 0, noteOffs = 0;
        for (const auto m : dst) {
            ++total;
            if (m.getMessage().isNoteOff()) ++noteOffs;
        }
        require (total == 2048 && noteOffs == 2, "H3: VST3 compaction dropped expiring Note Offs under dense poly-aftertouch");
    }

    // H4: Re-entrant host callback modifying APVTS during edit() or setHostParamValue() must NOT be hidden from snapshot/save.
    {
        struct ReentrantHostListener final : public juce::AudioProcessorListener {
            SliderRhythmMidiProcessor& proc;
            bool armed = false;
            bool fired = false;
            explicit ReentrantHostListener (SliderRhythmMidiProcessor& pr) : proc (pr) {}
            void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {
                if (! armed || fired) return;
                fired = true;
                if (auto* vp = proc.parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "velocity")))
                    vp->setValueNotifyingHost (vp->convertTo0to1 (77.0f));
            }
            void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
        };

        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        ReentrantHostListener listener (*p);
        p->addListener (&listener);
        listener.armed = true;
        p->edit ([] (auto& s) { s.sequence.tracks[0].velocity = 40; });
        p->removeListener (&listener);
        require (listener.fired, "H4: Re-entrant listener did not fire during edit()");
        require (p->snapshot()->sequence.tracks[0].velocity == 77, "H4: Snapshot missed re-entrant host value 77 after edit()");
        require (! p->hasPendingHostOrAudioChanges(), "H4: Snapshot should already be synced with 77");

        juce::MemoryBlock saved;
        p->getStateInformation (saved);
        auto p2 = std::make_unique<SliderRhythmMidiProcessor>();
        p2->setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        require (p2->snapshot()->sequence.tracks[0].velocity == 77, "H4: Saved state lost re-entrant host value 77");

        // Same check on single-param setHostParamValue:
        listener.fired = false;
        p->addListener (&listener);
        p->setHostParamValue (0, "velocity", 40.0f);
        p->removeListener (&listener);
        require (listener.fired && p->snapshot()->sequence.tracks[0].velocity == 77,
                 "H4: setHostParamValue hid re-entrant host value 77");
    }

    // H5: Hardware CC followed immediately by unrelated edit() (e.g. rename) must NOT rebound to old APVTS velocity on next block.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot;
            s.sequence.tracks[0].modAmount = 0;
            s.sequence.tracks[0].velocity = 100;
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 70, 1 };
        });
        ph.playing = false;
        sendCC (*p, 70, 40, 1); // Audio CC changes velocity 100 -> 40 while APVTS is still 100
        p->edit ([] (auto& s) { s.sequence.tracks[0].name = "KICK RENAMED"; }); // Unrelated bulk edit

        ph.playing = true;
        ph.ppq = 0.0;
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        p->processBlock (audio, midi);
        int playedVel = -1;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36)
                playedVel = m.getMessage().getVelocity();
        require (playedVel == 40, "H5: Unrelated edit() after hardware CC caused next block to rebound to stale velocity 100");
    }

    // H6: 520 learned velocity CCs with editor closed (overflowing 512-entry audioToUiFifo) must retain final value 12, not older FIFO value 3.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 71, 1 };
        });
        for (int i = 1; i <= 520; ++i) {
            const int v = (i == 520) ? 12 : ((i % 5) + 1);
            sendCC (*p, 71, v, 1);
        }
        require (p->snapshot()->sequence.tracks[0].velocity == 12, "H6: Overflow recovery replayed stale FIFO ops over final velocity 12");
        juce::MemoryBlock saved;
        p->getStateInformation (saved);
        auto pReload = std::make_unique<SliderRhythmMidiProcessor>();
        pReload->setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        require (pReload->snapshot()->sequence.tracks[0].velocity == 12, "H6: Saved project lost final overflow velocity 12");
    }

    // H7 / GLM H-1: ACTIVE -> ALL THRU -> return inside DAW loop (or seek back to beat 0) must emit all 4 kicks immediately.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.looping = true;
        ph.loopStartPpq = 0.0;
        ph.loopEndPpq = 4.0;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 512);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot;
        });
        const double ppqPerBlock = 512.0 * 120.0 / (60.0 * 48000.0);
        const int blocksFor2Bars = static_cast<int> (std::lround (8.0 / ppqPerBlock)); // Exact 375 blocks = 8.0 beats
        const int blocksPerBar = static_cast<int> (std::ceil (4.0 / ppqPerBlock));
        juce::AudioBuffer<float> audio (0, 512);
        juce::MidiBuffer midi;
        double ppq = 0.0;

        auto runBlocks = [&] (int count) {
            int kicks = 0;
            for (int b = 0; b < count; ++b) {
                ph.ppq = ppq;
                midi.clear();
                p->processBlock (audio, midi);
                for (const auto m : midi)
                    if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36) ++kicks;
                ppq += ppqPerBlock;
                while (ppq >= ph.loopEndPpq) ppq -= (ph.loopEndPpq - ph.loopStartPpq);
            }
            return kicks;
        };

        require (runBlocks (blocksFor2Bars) == 8, "H7: Initial 2 loop passes should emit 8 kicks");
        SliderRhythmMidiProcessor::StateOp thruOp;
        thruOp.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
        thruOp.arg0 = static_cast<int> (sliderseq::PlaybackMode::thru);
        p->applyUiOp (thruOp);
        require (runBlocks (226) == 0, "H7: ALL THRU must emit 0 generated kicks");

        SliderRhythmMidiProcessor::StateOp activeOp;
        activeOp.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
        activeOp.arg0 = static_cast<int> (sliderseq::PlaybackMode::gen);
        p->applyUiOp (activeOp);
        const int resumed = runBlocks (blocksPerBar);
        require (resumed == 4, "H7: Returning from ALL THRU inside DAW loop dropped kicks");

        // Also test explicit seek back to beat 0 during ALL THRU -> immediate Beat 1 kick on return!
        p->applyUiOp (thruOp);
        runBlocks (1);
        ppq = 0.0;
        p->applyUiOp (activeOp);
        ph.ppq = 0.0;
        midi.clear();
        p->processBlock (audio, midi);
        bool sawBeat1 = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36 && m.samplePosition == 0)
                sawBeat1 = true;
        require (sawBeat1, "H7: Seeking to beat 0 during ALL THRU then returning to ACTIVE dropped Beat 1");
    }

    // M1: Multi-field edit() and setStateInformation() must NEVER expose torn (old note 36 + new vel 40) state mid-sync.
    {
        struct AtomicCheckListener final : public juce::AudioProcessorListener {
            SliderRhythmMidiProcessor& proc;
            TestPlayHead& ph;
            bool armed = false;
            bool fired = false;
            int obsNote = -1, obsVel = -1;
            AtomicCheckListener (SliderRhythmMidiProcessor& pr, TestPlayHead& head) : proc (pr), ph (head) {}
            void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {
                if (! armed || fired) return;
                fired = true;
                juce::AudioBuffer<float> a (0, 256);
                juce::MidiBuffer m;
                ph.ppq = 0.0;
                proc.processBlock (a, m);
                for (const auto meta : m)
                    if (meta.getMessage().isNoteOn()) {
                        obsNote = meta.getMessage().getNoteNumber();
                        obsVel = meta.getMessage().getVelocity();
                        break;
                    }
            }
            void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
        };

        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot;
            s.sequence.tracks[0].modAmount = 0;
            s.sequence.tracks[0].midiNote = 36;
            s.sequence.tracks[0].velocity = 100;
        });

        AtomicCheckListener listener (*p, ph);
        p->addListener (&listener);
        listener.armed = true;
        p->edit ([] (auto& s) {
            s.sequence.tracks[0].midiNote = 50;
            s.sequence.tracks[0].velocity = 40;
        });
        p->removeListener (&listener);
        require (listener.fired && listener.obsNote == 50 && listener.obsVel == 40,
                 "M1: edit() exposed torn (old note + new velocity) state to audio thread");

        juce::MemoryBlock stateB;
        p->getStateInformation (stateB);

        // Reset back to (36, 100), then restore (50, 40) via setStateInformation while preempting on first param callback.
        p->edit ([] (auto& s) {
            s.sequence.tracks[0].midiNote = 36;
            s.sequence.tracks[0].velocity = 100;
        });
        listener.fired = false;
        listener.obsNote = listener.obsVel = -1;
        p->addListener (&listener);
        p->setStateInformation (stateB.getData(), static_cast<int> (stateB.getSize()));
        p->removeListener (&listener);
        require (listener.fired && listener.obsNote == 50 && listener.obsVel == 40,
                 "M1: setStateInformation() exposed torn state to audio thread");
    }

    // M2: Releasing a held HLD Note-Learn Mute pad during host Bypass must unmute cleanly.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->setNoteLearnEnabled (true);
        p->setLearnTriggerMode (SliderRhythmMidiProcessor::TriggerMode::momentary);
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::mute] = {
                25, 1, SliderRhythmMidiProcessor::BindingKind::note, SliderRhythmMidiProcessor::TriggerMode::momentary, false
            };
        });
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::noteOn (1, 25, static_cast<juce::uint8> (100)), 0);
        p->processBlock (audio, midi);
        require (p->snapshot()->sequence.tracks[0].muted, "M2: HLD Note On failed to mute");

        midi.clear();
        midi.addEvent (juce::MidiMessage::noteOff (1, 25), 5);
        p->processBlockBypassed (audio, midi);
        require (! p->snapshot()->sequence.tracks[0].muted, "M2: Releasing HLD Note during host Bypass left track muted");
    }

    // M3: Legacy saved bindings to CC 64 / 66 / 120 / 121 / 123 must be stripped on load and never swallow pedals/panic.
    {
        juce::XmlElement xml ("SliderRhythmMidi");
        xml.setAttribute ("version", 5);
        xml.setAttribute ("trackCount", 4);
        auto* tr = xml.createNewChildElement ("Track");
        tr->setAttribute ("index", 0);
        tr->setAttribute ("slot", 4);
        auto* b64 = tr->createNewChildElement ("Binding");
        b64->setAttribute ("control", static_cast<int> (SliderRhythmMidiProcessor::velocity));
        b64->setAttribute ("cc", 64);
        b64->setAttribute ("channel", 1);
        b64->setAttribute ("kind", 0);
        auto* b123 = tr->createNewChildElement ("Binding");
        b123->setAttribute ("control", static_cast<int> (SliderRhythmMidiProcessor::mute));
        b123->setAttribute ("cc", 123);
        b123->setAttribute ("channel", 1);
        b123->setAttribute ("kind", 0);

        juce::MemoryBlock bin;
        SliderRhythmMidiProcessor::copyXmlToBinary (xml, bin);
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->setStateInformation (bin.getData(), static_cast<int> (bin.getSize()));
        require (p->snapshot()->bindings[0][SliderRhythmMidiProcessor::velocity].cc == -1
                 && p->snapshot()->bindings[0][SliderRhythmMidiProcessor::mute].cc == -1,
                 "M3: Protected CC 64/123 bindings must be dropped during state load");

        // Even if injected directly in memory, CC 64 and CC 123 must still pass through unconsumed.
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 64, 1 };
        });
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 0);
        p->processBlock (audio, midi);
        bool saw64 = false;
        for (const auto m : midi)
            if (m.getMessage().isController() && m.getMessage().getControllerNumber() == 64) saw64 = true;
        require (saw64, "M3: Protected CC 64 was swallowed by binding");
    }

    // M6 & L1: Legacy v3 mixed-sign grooves + v4 GEN+THRU mute-bypass + sparse v4 missing slot fallback to 1.
    {
        juce::XmlElement v3 ("SliderRhythmMidi");
        v3.setAttribute ("version", 3);
        v3.setAttribute ("trackCount", 2);
        v3.setAttribute ("playbackMode", static_cast<int> (sliderseq::PlaybackMode::genPlusThru));
        auto* t0 = v3.createNewChildElement ("Track");
        t0->setAttribute ("index", 0);
        t0->setAttribute ("slot", 0);
        t0->setAttribute ("groove", 75); // +50 8th swing
        t0->setAttribute ("muted", true);
        auto* t1 = v3.createNewChildElement ("Track");
        t1->setAttribute ("index", 1);
        t1->setAttribute ("slot", 0);
        t1->setAttribute ("groove", 25); // -50 16th shuffle

        juce::MemoryBlock bin;
        SliderRhythmMidiProcessor::copyXmlToBinary (v3, bin);
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->setStateInformation (bin.getData(), static_cast<int> (bin.getSize()));
        juce::MemoryBlock resaved;
        p->getStateInformation (resaved);
        auto p2 = std::make_unique<SliderRhythmMidiProcessor>();
        p2->setStateInformation (resaved.getData(), static_cast<int> (resaved.getSize()));
        const auto s2 = p2->snapshot();
        require (s2->sequence.globalSwing == 50
                 && s2->sequence.swingGrid == sliderseq::SwingGrid::eighth
                 && s2->sequence.tracks[0].groove == 100,
                 "M6: Legacy v3 swing did not migrate cleanly to swingGrid + globalSwing across re-save");
        require (s2->sequence.legacyThruBypassesMuteSolo, "M6: Legacy GEN+THRU mute/solo bypass flag was not preserved");

        // Muted Track 0 still passes live Kick input through because legacyThruBypassesMuteSolo == true.
        p2->prepareToPlay (48000.0, 256);
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::noteOn (10, 36, static_cast<juce::uint8> (100)), 0);
        p2->processBlock (audio, midi);
        bool sawThru = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36) sawThru = true;
        require (sawThru, "M6: Legacy GEN+THRU muted track dropped passthrough note");

        // L1: Sparse v4 XML omitting slot falls back to legacyDefaultTrackSlot (1), not 4.
        juce::XmlElement sparseV4 ("SliderRhythmMidi");
        sparseV4.setAttribute ("version", 4);
        sparseV4.setAttribute ("trackCount", 1);
        auto* st0 = sparseV4.createNewChildElement ("Track");
        st0->setAttribute ("index", 0);
        juce::MemoryBlock sparseBin;
        SliderRhythmMidiProcessor::copyXmlToBinary (sparseV4, sparseBin);
        auto pSparse = std::make_unique<SliderRhythmMidiProcessor>();
        pSparse->setStateInformation (sparseBin.getData(), static_cast<int> (sparseBin.getSize()));
        require (pSparse->snapshot()->sequence.tracks[0].slot == 1, "L1: Sparse v4 missing slot should default to 1");
    }

    // M9: Persisted Strict channel match takes effect on fresh processor BEFORE opening any editor.
    {
        uiprefs::Settings strictPrefs;
        strictPrefs.inputChannelMatch = sliderseq::InputChannelMatch::strict;
        require (uiprefs::save (strictPrefs), "M9: Failed to write temp prefs");
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        require (p->snapshot()->sequence.inputChannelMatch == sliderseq::InputChannelMatch::strict,
                 "M9: Persisted Strict inputChannelMatch did not apply before opening editor");
        // Restore default prefs for subsequent checks.
        uiprefs::save (uiprefs::Settings {});
    }

    // M12: ALL THRU passes overlapping same-pitch Note Ons/Offs and unpaired Note Offs 100% verbatim.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::thru; });
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::noteOn (1, 60, static_cast<juce::uint8> (100)), 0);
        midi.addEvent (juce::MidiMessage::noteOn (1, 60, static_cast<juce::uint8> (90)), 10);
        midi.addEvent (juce::MidiMessage::noteOff (1, 60), 20);
        midi.addEvent (juce::MidiMessage::noteOff (1, 60), 30);
        midi.addEvent (juce::MidiMessage::noteOff (1, 64), 40); // Unpaired standalone Note Off
        p->processBlock (audio, midi);
        int ons60 = 0, offs60 = 0, offs64 = 0;
        for (const auto m : midi) {
            const auto msg = m.getMessage();
            if (msg.getNoteNumber() == 60 && msg.isNoteOn()) ++ons60;
            if (msg.getNoteNumber() == 60 && msg.isNoteOff()) ++offs60;
            if (msg.getNoteNumber() == 64 && msg.isNoteOff()) ++offs64;
        }
        require (ons60 == 2 && offs60 == 2 && offs64 == 1,
                 "M12: ALL THRU altered overlapping Note On/Off sequence or dropped unpaired Note Off");
    }

    // M13: MIDI exporter supports all power-of-two denominators including 3/32 (4 bars = 432 ticks).
    {
        auto st = sliderseq::makeDefaultState();
        st.trackCount = 1;
        const auto f = midiexporter::buildMidiFile (st, 4, 120.0, 3, 32);
        const auto* seq = f.getTrack (0);
        require (seq != nullptr && std::abs (seq->getEndTime() - 432.0) < 1.0,
                 "M13: 4-bar 3/32 export length should be 432 ticks, not 3/4");
        bool saw332 = false;
        for (int i = 0; i < seq->getNumEvents(); ++i) {
            const auto& msg = seq->getEventPointer (i)->message;
            if (msg.isTimeSignatureMetaEvent()) {
                int num = 0, den = 0;
                msg.getTimeSignatureInfo (num, den);
                if (num == 3 && den == 32) saw332 = true;
            }
        }
        require (saw332, "M13: Exported MIDI missing 3/32 time signature meta event");
    }

    // M14: CC123 (All Notes Off) must NOT clear Sustain/Sostenuto pedal state so subsequent CC64=0 passes under OTHER:BLK.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        juce::AudioBuffer<float> audio (0, 256);
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 0);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 123, 0), 5);
        p->processBlock (audio, midi);

        SliderRhythmMidiProcessor::StateOp blk;
        blk.kind = SliderRhythmMidiProcessor::OpKind::setUnmappedMode;
        blk.arg0 = static_cast<int> (sliderseq::UnmappedRouteMode::block);
        p->applyUiOp (blk);

        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 0), 10);
        p->processBlock (audio, midi);
        bool sawRelease = false;
        for (const auto m : midi)
            if (m.getMessage().isController() && m.getMessage().getControllerNumber() == 64 && m.getMessage().getControllerValue() == 0)
                sawRelease = true;
        require (sawRelease, "M14: CC123 cleared Sustain pedal tracking and caused CC64=0 release to be dropped under OTHER:BLK");
    }

    {
        // Factory and user track banks.
        {
            const auto factories = trackpresets::factoryBanks();
            require (factories.size() == 11, "Expected 11 factory 12-slot track banks");
            for (const auto& bank : factories) {
                require (! bank.name.empty() && bank.isFactory, "Factory track bank metadata invalid");
                bool slot4HasStep = false;
                for (bool on : bank.patterns[3].steps)
                    if (on) { slot4HasStep = true; break; }
                require (slot4HasStep, "Factory track bank Slot 4 starter groove must have active steps");
                for (size_t s = 9; s < sliderseq::slotsPerTrack; ++s)
                    require (std::abs (bank.patterns[s].velocityScale - 0.72f) < 1e-3f,
                             "Factory track bank fill slots 10-12 must default to 0.72 velocityScale");
            }

            // applyToTrack replaces all 12 patterns while preserving MIDI note, channel, name, routing, and zones.
            auto st = sliderseq::makeDefaultState();
            auto& t0 = st.tracks[0];
            t0.name = "MY CLAP";
            t0.midiNote = 39;
            t0.midiChannel = 7;
            t0.activeZones = 8;
            t0.topMode = sliderseq::EndZoneMode::block;
            t0.chokeMask = static_cast<uint16_t> (1u << 2);
            trackpresets::applyToTrack (factories[4], t0); // CLAP bank
            require (t0.name == "MY CLAP" && t0.midiNote == 39 && t0.midiChannel == 7
                     && t0.activeZones == 8 && t0.topMode == sliderseq::EndZoneMode::block
                     && t0.chokeMask == (1u << 2),
                     "applyToTrack must preserve MIDI note, channel, name, zones, routing, and choke");
            require (trackpresets::identifyTrackBankLabel (t0, factories, {}) == "CLAP",
                     "identifyTrackBankLabel failed to detect CLAP bank");

            // Mutating a step switches label to CUSTOM; clearing all slots yields EMPTY.
            t0.patterns[0].steps[0] = ! t0.patterns[0].steps[0];
            require (trackpresets::identifyTrackBankLabel (t0, factories, {}) == "CUSTOM",
                     "Modified bank must identify as CUSTOM");

            // User Track Preset save / load / identify / delete round-trip.
            const auto tmpDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                .getChildFile ("slider-trackbank-test-" + juce::Uuid().toString());
            auto userBank = trackpresets::captureFromTrack (t0, {}, "My Techno Clap", false);
            require (trackpresets::saveUserBank (userBank, tmpDir), "Failed to save user track bank");
            const auto loadedUsers = trackpresets::loadUserBanks (tmpDir);
            require (loadedUsers.size() == 1 && loadedUsers[0].name == "My Techno Clap",
                     "Failed to reload user track bank");
            require (trackpresets::identifyTrackBankLabel (t0, factories, loadedUsers) == "My Techno Clap",
                     "identifyTrackBankLabel failed to match saved user track bank");
            require (trackpresets::deleteUserBank (loadedUsers[0]), "Failed to delete user track bank");
            require (trackpresets::loadUserBanks (tmpDir).empty(), "Deleted user track bank still present");
            tmpDir.deleteRecursively();

            for (auto& pat : t0.patterns) pat.steps.fill (false);
            require (trackpresets::identifyTrackBankLabel (t0, factories, {}) == "EMPTY",
                     "All-empty track must identify as EMPTY");

        }

        // =========================================================================
        // Re-audit hardening regressions (H1..H5, M1..M10, L1..L6)
        // =========================================================================

        // H1: In-flight audio block filling audioToUiFifo (>= 512 CC70 events) during edit() (CLAP preset) or
        // setStateInformation() (project restore) must NEVER overwrite newer patterns, note, or removed bindings.
        {
            struct BarrierPlayHead final : public juce::AudioPlayHead {
                mutable std::mutex mtx;
                mutable std::condition_variable cv;
                mutable bool entered = false;
                mutable bool release = false;
                juce::Optional<PositionInfo> getPosition() const override {
                    {
                        std::unique_lock<std::mutex> lk (mtx);
                        entered = true;
                        cv.notify_all();
                        cv.wait (lk, [this] { return release; });
                    }
                    PositionInfo info;
                    info.setIsPlaying (false);
                    info.setPpqPosition (0.0);
                    info.setBpm (120.0);
                    return info;
                }
            };

            const auto banks = trackpresets::factoryBanks();
            for (int count : { 1, 511, 512, 520 }) {
                for (bool restoring : { false, true }) {
                    auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                    proc->prepareToPlay (48000.0, 512);
                    proc->edit ([] (auto& s) {
                        s.sequence.trackCount = 1;
                        s.sequence.tracks[0].midiNote = 36;
                        s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 70, 1 };
                    });

                    auto change = [&] (auto& s) {
                        auto& t = s.sequence.tracks[0];
                        t.name = "Program B";
                        t.midiNote = 50;
                        trackpresets::applyToTrack (banks[4], t); // CLAP
                    };
                    juce::MemoryBlock restoredXml;
                    if (restoring) {
                        auto src = std::make_unique<SliderRhythmMidiProcessor>();
                        src->edit (change);
                        src->getStateInformation (restoredXml);
                    }

                    juce::MidiBuffer midi;
                    for (int i = 0; i < count; ++i)
                        midi.addEvent (juce::MidiMessage::controllerEvent (1, 70, 40 + (i % 2)), 0);
                    juce::AudioBuffer<float> audio (0, 512);
                    BarrierPlayHead barrier;
                    proc->setPlayHead (&barrier);

                    std::thread audioThread ([&] { proc->processBlock (audio, midi); });
                    {
                        std::unique_lock<std::mutex> lk (barrier.mtx);
                        barrier.cv.wait (lk, [&] { return barrier.entered; });
                    }
                    if (restoring)
                        proc->setStateInformation (restoredXml.getData(), static_cast<int> (restoredXml.getSize()));
                    else
                        proc->edit (change);
                    {
                        std::lock_guard<std::mutex> lk (barrier.mtx);
                        barrier.release = true;
                        barrier.cv.notify_all();
                    }
                    audioThread.join();
                    proc->setPlayHead (nullptr);

                    juce::MemoryBlock saved;
                    proc->getStateInformation (saved);
                    auto reopened = std::make_unique<SliderRhythmMidiProcessor>();
                    reopened->setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
                    const auto snap = reopened->snapshot();
                    const auto& t = snap->sequence.tracks[0];
                    require (t.name == "Program B", "H1: Track name lost after FIFO overflow");
                    require (t.midiNote == 50, "H1: Track MIDI note overwritten by stale audio recovery");
                    require (trackpresets::identifyTrackBankLabel (t, banks, {}) == "CLAP",
                             "H1: Track 12-slot bank overwritten by stale audio recovery");
                    if (restoring) {
                        require (snap->bindings[0][SliderRhythmMidiProcessor::velocity].cc == -1,
                                 "H1: Restored cleared binding was resurrected by stale audio recovery");
                    }
                }
            }
        }

        // H2: Newer host APVTS automation wins over older audio CC on BOTH syncAudioCcToApvts() and getStateInformation(),
        // while newer audio CC AFTER host automation still wins and persists.
        {
            for (int count : { 1, 520 }) {
                for (bool editorDrain : { false, true }) {
                    auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                    TestPlayHead head;
                    head.bpm = 120.0;
                    head.playing = false;
                    proc->setPlayHead (&head);
                    proc->prepareToPlay (48000.0, 64);
                    proc->edit ([] (auto& s) {
                        s.sequence.trackCount = 1;
                        s.sequence.tracks[0].modAmount = 0;
                        s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 70, 1 };
                    });
                    juce::AudioBuffer<float> audio (0, 64);
                    for (int j = 0; j < count; ++j) {
                        juce::MidiBuffer ccBuf;
                        ccBuf.addEvent (juce::MidiMessage::controllerEvent (1, 70, 40), 0);
                        proc->processBlock (audio, ccBuf);
                    }
                    auto* velParam = proc->parameters().getParameter ("t01_velocity");
                    velParam->setValueNotifyingHost (velParam->convertTo0to1 (77.0f));

                    auto playBeat = [&] (double ppqVal) -> int {
                        head.playing = true;
                        head.ppq = ppqVal;
                        juce::MidiBuffer buf;
                        proc->processBlock (audio, buf);
                        for (const auto e : buf)
                            if (const auto m = e.getMessage(); m.isNoteOn()) return m.getVelocity();
                        return -1;
                    };
                    require (playBeat (0.0) == 77, "H2: First beat should play host-automated velocity 77");
                    if (editorDrain) proc->syncAudioCcToApvts();
                    juce::MemoryBlock bytes;
                    proc->getStateInformation (bytes);
                    auto reloaded = std::make_unique<SliderRhythmMidiProcessor>();
                    reloaded->setStateInformation (bytes.getData(), static_cast<int> (bytes.getSize()));
                    require (static_cast<int> (std::lround (proc->parameters().getRawParameterValue ("t01_velocity")->load())) == 77,
                             "H2: APVTS velocity was reverted to stale CC 40");
                    require (reloaded->snapshot()->sequence.tracks[0].velocity == 77,
                             "H2: Saved state velocity was reverted to stale CC 40");
                    require (playBeat (1.0) == 77, "H2: Next beat velocity was reverted to stale CC 40");

                    // Reverse causal direction: CC after host automation must win and persist.
                    {
                        head.playing = false;
                        juce::MidiBuffer ccBuf;
                        ccBuf.addEvent (juce::MidiMessage::controllerEvent (1, 70, 45), 0);
                        proc->processBlock (audio, ccBuf);
                    }
                    proc->syncAudioCcToApvts();
                    juce::MemoryBlock bytes2;
                    proc->getStateInformation (bytes2);
                    auto reloaded2 = std::make_unique<SliderRhythmMidiProcessor>();
                    reloaded2->setStateInformation (bytes2.getData(), static_cast<int> (bytes2.getSize()));
                    require (reloaded2->snapshot()->sequence.tracks[0].velocity == 45,
                             "H2 reverse: Newer CC after host automation did not persist");
                }
            }
        }

        // H3: Two overlapping same-pitch Note Ons in ALL THRU or Host Bypass returning to ACTIVE emit BOTH Note Offs.
        {
            for (bool bypass : { false, true }) {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                proc->prepareToPlay (48000.0, 64);
                SliderRhythmMidiProcessor::StateOp mode;
                mode.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
                mode.arg0 = static_cast<int> (sliderseq::PlaybackMode::thru);
                if (! bypass) proc->applyUiOp (mode);

                juce::AudioBuffer<float> audio (0, 64);
                juce::MidiBuffer ons, offs;
                for (int pos : { 1, 8 }) {
                    ons.addEvent (juce::MidiMessage::noteOn (1, 61, static_cast<juce::uint8> (100)), pos);
                    offs.addEvent (juce::MidiMessage::noteOff (1, 61), pos);
                }
                if (bypass) proc->processBlockBypassed (audio, ons);
                else proc->processBlock (audio, ons);

                mode.arg0 = static_cast<int> (sliderseq::PlaybackMode::gen);
                if (! bypass) proc->applyUiOp (mode);
                proc->processBlock (audio, offs);
                require (ons.getNumEvents() == 2 && offs.getNumEvents() == 2,
                         "H3: Overlapping same-pitch Note Ons across ALL THRU/Bypass -> ACTIVE dropped a Note Off");
            }
        }

        // H4: Re-entrant snapshot() & getStateInformation() inside host parameter listener during bulk edit() /
        // setStateInformation() must see the complete new state (50/40/8), never half-written APVTS (50/40/0).
        {
            struct SaveInCallbackListener final : public juce::AudioProcessorListener {
                SliderRhythmMidiProcessor& proc;
                bool fired = false;
                int note = -1, vel = -1, loop = -1;
                juce::MemoryBlock saved;
                explicit SaveInCallbackListener (SliderRhythmMidiProcessor& p) : proc (p) {}
                void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
                void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {
                    if (fired) return;
                    fired = true;
                    const auto snap = proc.snapshot();
                    const auto& t = snap->sequence.tracks[0];
                    note = t.midiNote;
                    vel = t.velocity;
                    loop = t.loopStepsOverride;
                    proc.getStateInformation (saved);
                }
            };

            auto applyNewState = [] (SliderRhythmMidiProcessor::Snapshot& s) {
                auto& t = s.sequence.tracks[0];
                t.midiNote = 50;
                t.velocity = 40;
                t.loopStepsOverride = 8;
            };
            auto src = std::make_unique<SliderRhythmMidiProcessor>();
            src->edit (applyNewState);
            juce::MemoryBlock targetBytes;
            src->getStateInformation (targetBytes);

            for (bool restore : { false, true }) {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                SaveInCallbackListener listener (*proc);
                proc->addListener (&listener);
                if (restore) proc->setStateInformation (targetBytes.getData(), static_cast<int> (targetBytes.getSize()));
                else proc->edit (applyNewState);
                proc->removeListener (&listener);

                require (listener.fired, "H4: Host parameter listener did not fire");
                require (listener.note == 50 && listener.vel == 40 && listener.loop == 8,
                         "H4: Re-entrant snapshot() inside param callback saw torn state");
                auto reopened = std::make_unique<SliderRhythmMidiProcessor>();
                reopened->setStateInformation (listener.saved.getData(), static_cast<int> (listener.saved.getSize()));
                const auto rs = reopened->snapshot();
                require (rs->sequence.tracks[0].midiNote == 50
                         && rs->sequence.tracks[0].velocity == 40
                         && rs->sequence.tracks[0].loopStepsOverride == 8,
                         "H4: Re-entrant getStateInformation() inside param callback saved torn state");
            }
        }

        // M1: Short loops (0.99 / 1.00 / 1.01 / 10.5 samples) on 16 dense 64-step 3x DENSITY=100 tracks stay well
        // within the 2.67 ms 128-sample @ 48 kHz real-time budget (relaxed automatically under Debug / ASan / TSan).
        {
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            TestPlayHead head;
            head.bpm = 120.0;
            head.playing = true;
            head.looping = true;
            proc->setPlayHead (&head);
            proc->prepareToPlay (48000.0, 128);
            proc->edit ([] (auto& s) {
                s.sequence.trackCount = 16;
                for (int i = 0; i < 16; ++i) {
                    auto& t = s.sequence.tracks[static_cast<size_t> (i)];
                    t.midiNote = 36 + i;
                    t.rate = 3.0;
                    t.chokeMask = (i == 3) ? static_cast<uint16_t> (1u << 2) : 0u;
                    sliderseq::applyMacroZonePreset (t, sliderseq::MacroZonePreset::densityUp);
                    t.macroValue = 100;
                    auto& pat = t.patterns[3];
                    pat.grid = pat.subdivision = pat.length = 64;
                    pat.steps.fill (true);
                }
            });
            juce::AudioBuffer<float> audio (0, 128);
            juce::MidiBuffer midi;
            midi.ensureSize (65536);
            for (double loopSamples : { 0.99, 1.0, 1.01, 10.5 }) {
                head.loopStartPpq = 0.0;
                head.loopEndPpq = loopSamples / 24000.0;
                std::vector<double> ms;
                for (int block = 0; block < 12; ++block) {
                    head.ppq = std::fmod (block * 128.0, loopSamples) / 24000.0;
                    midi.clear();
                    const auto t0 = std::chrono::steady_clock::now();
                    proc->processBlock (audio, midi);
                    const double elapsed = std::chrono::duration<double, std::milli> (
                        std::chrono::steady_clock::now() - t0).count();
                    if (block >= 2) ms.push_back (elapsed);
                }
                std::sort (ms.begin(), ms.end());
#if defined(__has_feature)
#define SLIDER_HAS_SAN (__has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(undefined_behavior_sanitizer))
#else
#define SLIDER_HAS_SAN 0
#endif
#if defined(DEBUG) || defined(_DEBUG) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || SLIDER_HAS_SAN
                constexpr double kShortLoopBudgetMs = 45.0;
#else
                constexpr double kShortLoopBudgetMs = 2.67;
#endif
                require (ms[ms.size() / 2] < kShortLoopBudgetMs, "M1: Short-loop audio callback breached real-time budget");
            }
        }

        // M2 + Astra P1-9: 64 consecutive fresh unreserved empty caller MidiBuffers (past block 33!) AND
        // 128 reused host MidiBuffer blocks produce ZERO heap allocations during processBlock!
        {
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            TestPlayHead head;
            head.bpm = 120.0;
            head.playing = true;
            head.ppq = 0.0;
            proc->setPlayHead (&head);
            proc->prepareToPlay (48000.0, 64);
            juce::AudioBuffer<float> audio (0, 64);

            std::array<juce::MidiBuffer, 64> freshEmptyBuffers;
            for (auto& b : freshEmptyBuffers)
                require (b.data.getRawDataPointer() == nullptr, "M2 test setup expected empty MidiBuffer");

            gAllocationCount = 0;
#if defined(__APPLE__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__) && ! SLIDER_HAS_SAN
            malloc_statistics_t beforeStats {}, afterStats {};
            malloc_zone_statistics (nullptr, &beforeStats);
#endif
            gCountAllocations = true;
            for (int i = 0; i < 64; ++i) {
                head.ppq = static_cast<double> (i) * 1.0; // Every beat fires Kick!
                proc->processBlock (audio, freshEmptyBuffers[static_cast<size_t> (i)]);
            }
            // Also verify 128 consecutive blocks reusing a single host MidiBuffer!
            auto& reusedHostBuf = freshEmptyBuffers[0];
            for (int i = 0; i < 128; ++i) {
                head.ppq = static_cast<double> (64 + i) * 1.0;
                proc->processBlock (audio, reusedHostBuf);
            }
            gCountAllocations = false;
#if defined(__APPLE__) && ! defined(__SANITIZE_ADDRESS__) && ! defined(__SANITIZE_THREAD__) && ! SLIDER_HAS_SAN
            malloc_zone_statistics (nullptr, &afterStats);
            require (afterStats.blocks_in_use == beforeStats.blocks_in_use
                     && afterStats.size_in_use == beforeStats.size_in_use,
                     "M2: processBlock performed malloc/realloc across 64 fresh empty + 128 reused MidiBuffers");
#endif
            require (gAllocationCount == 0, "M2: processBlock called operator new across 64 fresh empty + 128 reused MidiBuffers");
            for (int i = 0; i < 64; ++i)
                require (freshEmptyBuffers[static_cast<size_t> (i)].getNumEvents() > 0,
                         "M2: Expected generated note output in every swapped buffer");
        }

        // M3: Momentary (HLD) CC Mute released during ALL THRU or Host Bypass cleanly unmutes on return to ACTIVE.
        {
            for (bool bypass : { false, true }) {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                proc->prepareToPlay (48000.0, 64);
                proc->edit ([] (auto& s) {
                    s.bindings[0][SliderRhythmMidiProcessor::mute] = {
                        71, 1, SliderRhythmMidiProcessor::BindingKind::cc,
                        SliderRhythmMidiProcessor::TriggerMode::momentary, false
                    };
                });
                juce::AudioBuffer<float> audio (0, 64);
                auto sendCcBlock = [&] (int val, bool useBypass) {
                    juce::MidiBuffer buf;
                    buf.addEvent (juce::MidiMessage::controllerEvent (1, 71, val), 0);
                    if (useBypass) proc->processBlockBypassed (audio, buf);
                    else proc->processBlock (audio, buf);
                };
                sendCcBlock (127, false);
                require (proc->snapshot()->sequence.tracks[0].muted, "M3: Momentary CC 127 should mute track");
                SliderRhythmMidiProcessor::StateOp mode;
                mode.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
                mode.arg0 = static_cast<int> (sliderseq::PlaybackMode::thru);
                if (! bypass) proc->applyUiOp (mode);
                sendCcBlock (0, bypass);
                mode.arg0 = static_cast<int> (sliderseq::PlaybackMode::gen);
                if (! bypass) proc->applyUiOp (mode);
                juce::MidiBuffer flushBuf;
                proc->processBlock (audio, flushBuf);
                require (! proc->snapshot()->sequence.tracks[0].muted,
                         "M3: Momentary CC Mute released during ALL THRU/Bypass stayed stuck muted");
            }
        }

        // M7: Malformed / incomplete / duplicate-slot / NaN / future-version user Track Preset XMLs are rejected.
        {
            const auto badDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                .getChildFile ("slider-trackpresets-m7-" + juce::Uuid().toString());
            badDir.createDirectory();
            const auto clapBank = trackpresets::factoryBanks()[4];
            auto goodBank = clapBank;
            goodBank.id.clear();
            goodBank.name = "Valid Bank";
            require (trackpresets::saveUserBank (goodBank, badDir), "M7: Failed to save baseline valid bank");

            auto writeMutated = [&] (const juce::String& fileName, const std::function<void (juce::XmlElement&)>& fn) {
                auto xml = juce::XmlDocument::parse (goodBank.file);
                require (xml != nullptr, "M7: Could not parse baseline XML");
                fn (*xml);
                require (badDir.getChildFile (fileName).replaceWithText (xml->toString()), "M7: Failed writing mutated XML");
            };
            writeMutated ("empty-patterns.xml", [] (juce::XmlElement& x) { x.deleteAllChildElementsWithTagName ("Pattern"); });
            writeMutated ("dup-slot.xml", [] (juce::XmlElement& x) {
                if (auto* p = x.getChildByName ("Pattern"))
                    if (auto* p2 = p->getNextElementWithTagName ("Pattern"))
                        p2->setAttribute ("slot", 0);
            });
            writeMutated ("nan-vel.xml", [] (juce::XmlElement& x) {
                if (auto* p = x.getChildByName ("Pattern")) p->setAttribute ("velocityScale", "NaN");
            });
            writeMutated ("future-v2.xml", [] (juce::XmlElement& x) { x.setAttribute ("version", 2); });

            const auto loaded = trackpresets::loadUserBanks (badDir);
            badDir.deleteRecursively();
            require (loaded.size() == 1 && loaded[0].name == "Valid Bank",
                     "M7: Corrupt or future-version Track Preset XML was loaded into user banks");
        }

        // M10: Power-of-two time-signature denominators > 64 (e.g. 3/128, 3/256) accepted by processor & MIDI exporter.
        {
            const auto st = sliderseq::makeDefaultState();
            const auto file128 = midiexporter::buildMidiFile (st, 4, 120.0, 3, 128);
            const auto* seq = file128.getTrack (0);
            int num = 0, den = 0;
            for (int i = 0; i < seq->getNumEvents(); ++i)
                if (seq->getEventPointer (i)->message.isTimeSignatureMetaEvent())
                    seq->getEventPointer (i)->message.getTimeSignatureInfo (num, den);
            require (num == 3 && den == 128 && std::abs (seq->getEndTime() - 108.0) < 1e-6,
                     "M10: MIDI exporter failed on 3/128 time signature");

            struct TsPlayHead final : public juce::AudioPlayHead {
                juce::Optional<PositionInfo> getPosition() const override {
                    PositionInfo p;
                    p.setIsPlaying (false);
                    p.setBpm (120.0);
                    p.setPpqPosition (0.0);
                    p.setTimeSignature (TimeSignature { 3, 128 });
                    return p;
                }
            } tsHead;
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            proc->setPlayHead (&tsHead);
            proc->prepareToPlay (48000.0, 64);
            juce::AudioBuffer<float> audio (0, 64);
            juce::MidiBuffer midi;
            proc->processBlock (audio, midi);
            require (proc->getLastTimeSigNumerator() == 3 && proc->getLastTimeSigDenominator() == 128,
                     "M10: Processor ignored valid 3/128 host time signature");
        }

        // L1: UiPreferences v2 explicit darkMode=false preserved, failed save does not mutate result, and held lock aborts cleanly.
        {
            const auto v2File = juce::File::getSpecialLocation (juce::File::tempDirectory)
                .getChildFile ("slider-uiprefs-v2-" + juce::Uuid().toString() + ".xml");
            require (v2File.replaceWithText ("<SliderRhythmUiPrefs version=\"2\" darkMode=\"0\" scalePercent=\"85\"/>"),
                     "L1: Failed writing v2 prefs");
            const auto v2Loaded = uiprefs::load (v2File);
            require (v2Loaded.darkMode == false && v2Loaded.scalePercent == 85,
                     "L1: v2 explicit darkMode=0 was overwritten to dark");

            // Cross-process held InterProcessLock must abort updateAndSave without writing (Windows CRLF + sentinel safe).
            {
                const auto sentinelFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
                    .getChildFile ("slider-lock-sentinel-" + juce::Uuid().toString() + ".tmp");
                require (sentinelFile.replaceWithText ("hold"), "L1: Failed creating lock sentinel");
                juce::ChildProcess lockHolder;
                const auto exe = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName();
                require (lockHolder.start (juce::StringArray { exe, "--hold-uiprefs-lock", sentinelFile.getFullPathName() }),
                         "L1: Failed starting cross-process lock holder");
                std::string output;
                char ch = 0;
                while (output.size() < 128 && lockHolder.readProcessOutput (&ch, 1) == 1) {
                    output.push_back (ch);
                    if (output.find ("HOLDING") != std::string::npos && ch == '\n')
                        break;
                }
                require (output.find ("HOLDING") != std::string::npos && lockHolder.isRunning(),
                         "L1: Cross-process lock holder did not signal HOLDING while still running");
                bool ok = true;
                const auto res = uiprefs::updateAndSave ([] (auto& s) { s.scalePercent = 125; }, v2File, &ok);
                sentinelFile.deleteFile();
                lockHolder.waitForProcessToFinish (2500);
                require (! ok && res.scalePercent == 85 && uiprefs::load (v2File).scalePercent == 85,
                         "L1: updateAndSave mutated prefs despite cross-process held InterProcessLock");
            }

            // Non-writable path (directory used as file path) must fail and return unchanged settings.
            const auto dirAsFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
                .getChildFile ("slider-uiprefs-dir-" + juce::Uuid().toString());
            dirAsFile.createDirectory();
            bool savedOk = true;
            const auto failedRes = uiprefs::updateAndSave ([] (auto& s) { s.scalePercent = 125; }, dirAsFile, &savedOk);
            require (! savedOk && failedRes.scalePercent == 100,
                     "L1: Failed save returned mutated scalePercent instead of persisted value");
            dirAsFile.deleteRecursively();
            v2File.deleteFile();
        }

        // L2: Host parameter t01_slot formats "TOP" when activeZones == 4 and value == 5 (with topMode != off).
        {
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            proc->setTrackActiveZones (0, 4);
            proc->setTrackTopMode (0, sliderseq::EndZoneMode::thru);
            auto* slotParam = proc->parameters().getParameter ("t01_slot");
            require (slotParam != nullptr, "L2: Missing t01_slot param");
            const auto txt = slotParam->getText (slotParam->convertTo0to1 (5.0f), 32);
            require (txt == "TOP", "L2: Host slot text for activeZones=4, value=5 must be TOP");
            const int parsedTop = static_cast<int> (std::lround (slotParam->convertFrom0to1 (slotParam->getValueForText ("TOP"))));
            require (parsedTop == 5, "L2: Parsing TOP for activeZones=4 must map back to 5");
        }

        // L6: Fractional gate duration (24 ticks @ 48 kHz, 119.952 BPM ≈ 2000.8 samples) expires at the exact same
        // global sample index (2001) across block sizes 4096, 2001, 2000, 128, 37, and 1.
        {
            int expectedOffSample = -1;
            for (int blockSize : { 4096, 2001, 2000, 128, 37, 1 }) {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                TestPlayHead head;
                head.bpm = 119.952;
                head.playing = true;
                proc->setPlayHead (&head);
                proc->prepareToPlay (48000.0, blockSize);
                proc->edit ([] (auto& s) {
                    s.sequence.trackCount = 1;
                    s.sequence.tracks[0].slot = 1;
                    s.sequence.tracks[0].gateTicks = 24.0;
                    s.sequence.tracks[0].patterns[0] = sliderseq::makePattern ("One", 16, { 0 });
                });

                int offSample = -1;
                juce::AudioBuffer<float> audio (0, blockSize);
                for (int sampleCursor = 0; sampleCursor < 4096 && offSample < 0; sampleCursor += blockSize) {
                    head.ppq = static_cast<double> (sampleCursor) * head.bpm / (60.0 * 48000.0);
                    juce::MidiBuffer midi;
                    proc->processBlock (audio, midi);
                    for (const auto e : midi) {
                        if (e.getMessage().isNoteOff()) {
                            offSample = sampleCursor + e.samplePosition;
                            break;
                        }
                    }
                }
                require (offSample == 2001, "L6: Fractional gate Note Off did not land on exact sample 2001");
                if (expectedOffSample < 0) expectedOffSample = offSample;
                require (offSample == expectedOffSample, "L6: Fractional gate Note Off varied across block sizes");
            }
        }

        // Audition and one-shot note capture while stopped.
        {
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            TestPlayHead stoppedHead;
            stoppedHead.playing = false;
            stoppedHead.bpm = 120.0;
            stoppedHead.ppq = 0.0;
            proc->setPlayHead (&stoppedHead);
            proc->prepareToPlay (48000.0, 256);

            proc->triggerAuditionNote (10, 38, 100);
            juce::AudioBuffer<float> audio (0, 256);
            int auditionOns = 0, auditionOffs = 0;
            for (int blk = 0; blk < 40; ++blk) {
                juce::MidiBuffer buf;
                proc->processBlock (audio, buf);
                for (const auto e : buf) {
                    const auto m = e.getMessage();
                    if (m.isNoteOn() && m.getNoteNumber() == 38 && m.getChannel() == 10) ++auditionOns;
                    if (m.isNoteOff() && m.getNoteNumber() == 38 && m.getChannel() == 10) ++auditionOffs;
                }
            }
            require (auditionOns == 1 && auditionOffs == 1,
                     "Live NotePicker audition must emit exactly one balanced Note On + Note Off while stopped");
            // MIDI Input LISTEN capture: arm -> feed incoming Note On (49 Crash) -> captured once!
            const uint32_t tok = proc->armNotePickerCapture();
            require (proc->isNotePickerCaptureArmed (tok), "armNotePickerCapture did not arm capture");
            {
                juce::MidiBuffer inMidi;
                inMidi.addEvent (juce::MidiMessage::noteOn (1, 49, static_cast<uint8_t> (100)), 0);
                proc->processBlock (audio, inMidi);
            }
            require (! proc->isNotePickerCaptureArmed (tok), "Incoming Note On must auto-disarm NotePicker capture");
            const auto polled = proc->pollNotePickerCapture (tok);
            require (polled.capturedNote == 49 && ! polled.stillArmed, "pollNotePickerCapture must return captured note 49");
            require (proc->pollNotePickerCapture (tok).capturedNote == -1, "pollNotePickerCapture must return -1 after consumption");
        }

        // =========================================================================
        // Astra Audit Regressions (P0-1..P0-5, P1-1..P1-9, P2-1..P2-7, P3-1..P3-2)
        // =========================================================================
        {
            // P0-3: VST3 CC64 / CC66 compaction MUST preserve 0 -> 127 -> 0 trailing release when >576 bytes!
            {
                juce::AudioProcessor::setTypeOfNextNewPlugin (juce::AudioProcessor::wrapperType_VST3);
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                juce::AudioProcessor::setTypeOfNextNewPlugin (juce::AudioProcessor::wrapperType_Undefined);
                proc->prepareToPlay (48000.0, 256);
                SliderRhythmMidiProcessor::StateOp thruOp;
                thruOp.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
                thruOp.arg0 = static_cast<int> (sliderseq::PlaybackMode::thru);
                proc->applyUiOp (thruOp);

                juce::AudioBuffer<float> audio (0, 256);
                juce::MidiBuffer buf;
                buf.addEvent (juce::MidiMessage::controllerEvent (1, 64, 0), 0);
                buf.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 10);
                buf.addEvent (juce::MidiMessage::controllerEvent (1, 64, 0), 20);
                buf.addEvent (juce::MidiMessage::controllerEvent (1, 66, 0), 1);
                buf.addEvent (juce::MidiMessage::controllerEvent (1, 66, 127), 11);
                buf.addEvent (juce::MidiMessage::controllerEvent (1, 66, 0), 21);
                for (int i = 0; i < 70; ++i)
                    buf.addEvent (juce::MidiMessage::controllerEvent (1, 1, i % 128), 30 + i);
                proc->processBlock (audio, buf);

                int lastCc64 = -1, lastCc66 = -1;
                for (const auto e : buf) {
                    const auto m = e.getMessage();
                    if (m.isController() && m.getChannel() == 1) {
                        if (m.getControllerNumber() == 64) lastCc64 = m.getControllerValue();
                        if (m.getControllerNumber() == 66) lastCc66 = m.getControllerValue();
                    }
                }
                require (lastCc64 == 0 && lastCc66 == 0,
                         "P0-3: VST3 pedal compaction dropped trailing CC64/CC66=0 release after 0->127->0!");
            }

            // P0-4: Zero-sample block receiving 513 distinct Note Offs must lose ZERO Note Offs!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                proc->prepareToPlay (48000.0, 64);
                SliderRhythmMidiProcessor::StateOp thruOp;
                thruOp.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
                thruOp.arg0 = static_cast<int> (sliderseq::PlaybackMode::thru);
                proc->applyUiOp (thruOp);

                juce::AudioBuffer<float> audio64 (0, 64);
                juce::MidiBuffer ons;
                for (int k = 0; k < 513; ++k)
                    ons.addEvent (juce::MidiMessage::noteOn (1 + (k / 128), k % 128, static_cast<uint8_t> (90)), 0);
                proc->processBlock (audio64, ons);

                juce::AudioBuffer<float> audio0 (0, 0);
                juce::MidiBuffer offs;
                for (int k = 0; k < 513; ++k)
                    offs.addEvent (juce::MidiMessage::noteOff (1 + (k / 128), k % 128), 0);
                proc->processBlock (audio0, offs);

                juce::MidiBuffer drainBuf;
                proc->processBlock (audio64, drainBuf);
                int offCount = 0;
                for (const auto e : drainBuf)
                    if (e.getMessage().isNoteOff()) ++offCount;
                require (offCount == 513, "P0-4: Zero-sample block dropped 513th Note Off!");
            }

            // P1-1 & P1-2: Audition Note Off must NEVER cut off subsequent +THRU note on same (ch,note),
            // and rapid consecutive audition clicks must emit old Note Off at sample 0 BEFORE new Note On (no mid-block cutoff)!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                TestPlayHead head;
                head.playing = false;
                proc->setPlayHead (&head);
                proc->prepareToPlay (48000.0, 256);
                proc->edit ([] (auto& s) {
                    s.sequence.tracks[0].midiChannel = 10;
                    s.sequence.tracks[0].midiNote = 36;
                    s.sequence.tracks[0].midMode = sliderseq::MidRouteMode::genPlusThru;
                });

                juce::AudioBuffer<float> audio (0, 256);
                // P1-1: Start audition on CH10/36, then within 120ms send held +THRU Note On on CH10/36.
                proc->triggerAuditionNote (10, 36, 100);
                {
                    juce::MidiBuffer b;
                    proc->processBlock (audio, b);
                }
                {
                    juce::MidiBuffer b;
                    b.addEvent (juce::MidiMessage::noteOn (10, 36, static_cast<uint8_t> (110)), 20);
                    proc->processBlock (audio, b);
                }
                // Advance 40 blocks (> 200ms) while user still holds +THRU key: ZERO rogue Note Offs allowed!
                int rogueOffs = 0;
                for (int blk = 0; blk < 40; ++blk) {
                    juce::MidiBuffer b;
                    proc->processBlock (audio, b);
                    for (const auto e : b)
                        if (e.getMessage().isNoteOff() && e.getMessage().getNoteNumber() == 36) ++rogueOffs;
                }
                require (rogueOffs == 0, "P1-1: Expiring audition voice cut off active +THRU note on same (ch,note)!");
                // Release held +THRU key cleanly.
                {
                    juce::MidiBuffer b;
                    b.addEvent (juce::MidiMessage::noteOff (10, 36), 0);
                    proc->processBlock (audio, b);
                }

                // P1-2: Start audition on CH10/38 (gate = 5760 samples @ 48 kHz = 22.5 blocks of 256).
                // Advance 22 blocks (128 samples left), then click audition again -> block 23 MUST NOT emit Note Off at sample 128!
                proc->triggerAuditionNote (10, 38, 100);
                for (int blk = 0; blk < 22; ++blk) {
                    juce::MidiBuffer b;
                    proc->processBlock (audio, b);
                }
                proc->triggerAuditionNote (10, 38, 100);
                {
                    juce::MidiBuffer b;
                    proc->processBlock (audio, b);
                    int offPos = -1, onPos = -1, offCount = 0;
                    for (const auto e : b) {
                        const auto m = e.getMessage();
                        if (m.getNoteNumber() != 38) continue;
                        if (m.isNoteOff()) { offPos = e.samplePosition; ++offCount; }
                        if (m.isNoteOn()) onPos = e.samplePosition;
                    }
                    require (offCount == 1 && offPos == 0 && onPos == 0,
                             "P1-2: Rapid audition re-trigger must end old note at sample 0 before new Note On, with no mid-block Note Off!");
                }
            }

            // P1-3 & P1-4 & P1-5: Mutual exclusion between LEARN & LISTEN, HLD Mute Note Off safety, and bypass discard!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                TestPlayHead head;
                head.playing = false;
                proc->setPlayHead (&head);
                proc->prepareToPlay (48000.0, 256);

                // Mutual exclusion: LEARN -> LISTEN clears LEARN; LISTEN -> LEARN clears LISTEN.
                proc->armMidiLearn (0, SliderRhythmMidiProcessor::mute);
                const uint32_t tok1 = proc->armNotePickerCapture();
                require (proc->getLearnTarget() == -1 && proc->isNotePickerCaptureArmed (tok1),
                         "P1-4: armNotePickerCapture must disarm active MIDI Learn");
                proc->armMidiLearn (0, SliderRhythmMidiProcessor::mute);
                require (! proc->isNotePickerCaptureArmed (tok1),
                         "P1-4: armMidiLearn must disarm active NotePicker LISTEN");
                proc->cancelMidiLearn();

                // HLD Mute safety: bind Note 55 as HLD Mute, mute track 0, arm LISTEN, send Note On 55 + Note Off 55!
                proc->setPadControlEnabled (true);
                proc->edit ([] (auto& s) {
                    s.sequence.unmappedMode = sliderseq::UnmappedRouteMode::block;
                    s.sequence.tracks[0].muted = true;
                    s.bindings[0][SliderRhythmMidiProcessor::mute] = {
                        1, 55, SliderRhythmMidiProcessor::BindingKind::note,
                        SliderRhythmMidiProcessor::TriggerMode::momentary, false
                    };
                });
                const uint32_t tok2 = proc->armNotePickerCapture();
                juce::AudioBuffer<float> audio (0, 256);
                {
                    juce::MidiBuffer b;
                    b.addEvent (juce::MidiMessage::noteOn (1, 55, static_cast<uint8_t> (100)), 0);
                    b.addEvent (juce::MidiMessage::noteOff (1, 55), 32);
                    proc->processBlock (audio, b);
                    require (b.isEmpty(), "P1-4: LISTEN-captured key press/release must not leak downstream");
                }
                const auto p2 = proc->pollNotePickerCapture (tok2);
                require (p2.capturedNote == 55, "P1-4: LISTEN failed to capture Note 55");
                require (proc->snapshot()->sequence.tracks[0].muted,
                         "P1-4: Releasing LISTEN-captured key falsely cleared HLD Mute on Track 0!");

                // P1-5: Bypass discards queued audition & LISTEN capture so resuming processBlock emits ZERO stale hits.
                {
                    juce::MidiBuffer b;
                    proc->processBlockBypassed (audio, b);
                    proc->triggerAuditionNote (10, 40, 100);
                    const uint32_t tokBypass = proc->armNotePickerCapture();
                    proc->processBlockBypassed (audio, b);
                    require (! proc->isNotePickerCaptureArmed (tokBypass), "P1-5: Bypass must disarm LISTEN capture");
                    juce::MidiBuffer resume;
                    proc->processBlock (audio, resume);
                    require (resume.isEmpty(), "P1-5: Audition queued during bypass fired upon resuming processBlock!");
                }
            }

            // Fresh instance defaults: 16TH grid, globalSwing = 0 (OFF), modAmount = 0 (OFF), per-track groove = 100%.
            {
                auto fresh = std::make_unique<SliderRhythmMidiProcessor>();
                const auto snap = fresh->snapshot();
                require (snap->sequence.globalSwing == 0, "Default globalSwing must be 0 (OFF)");
                require (snap->sequence.swingGrid == sliderseq::SwingGrid::sixteenth, "Default swingGrid must be 16TH");
                for (int t = 0; t < sliderseq::maxTracks; ++t) {
                    require (snap->sequence.tracks[static_cast<size_t> (t)].modAmount == 0
                             && snap->sequence.tracks[static_cast<size_t> (t)].groove == 100,
                             "Every track default modAmount must be 0 (OFF) and groove (Swing %) must be 100%");
                    auto* modP = dynamic_cast<juce::AudioParameterInt*> (fresh->parameters().getParameter (SliderRhythmMidiProcessor::paramId (t, "mod_amt")));
                    auto* grvP = dynamic_cast<juce::AudioParameterInt*> (fresh->parameters().getParameter (SliderRhythmMidiProcessor::paramId (t, "groove")));
                    require (modP != nullptr && modP->get() == 0 && grvP != nullptr && grvP->get() == 100,
                             "APVTS default mod_amt must be 0 and groove must be 100");
                }
                // Verify setSwingGrid + negative globalSwing XML save/restore round-trip.
                fresh->setSwingGrid (sliderseq::SwingGrid::eighth);
                fresh->setGlobalSwingValue (-32);
                juce::MemoryBlock saved;
                fresh->getStateInformation (saved);
                auto reloaded = std::make_unique<SliderRhythmMidiProcessor>();
                reloaded->setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
                const auto rel = reloaded->snapshot();
                require (rel->sequence.swingGrid == sliderseq::SwingGrid::eighth && rel->sequence.globalSwing == -32,
                         "swingGrid + negative globalSwing failed XML round-trip");
            }

            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                auto zones = sliderseq::makeDefaultMacroZones();
                zones[1].target = sliderseq::MacroTarget::velocity;
                proc->setTrackMacroZones (0, zones, 8);
                // MappingPresets capture/matches/apply preserves 8-zone custom Macro layout!
                const auto preSnap = proc->snapshot();
                const auto captured = mappingpresets::captureFromState (preSnap->sequence, "macro_rt", "Macro Test", false);
                require (mappingpresets::matchesState (captured, preSnap->sequence),
                         "MappingPresets::matchesState failed for multi-zone Macro");
                auto freshState = sliderseq::makeDefaultState();
                mappingpresets::applyToState (captured, freshState);
                require (freshState.tracks[0].macroZoneCount == 8
                         && freshState.tracks[0].macroZones[1].target == sliderseq::MacroTarget::velocity,
                         "MappingPresets::applyToState lost multi-zone Macro config");

            }
        }
    }
}

#include "AuditV3Tests.h"
