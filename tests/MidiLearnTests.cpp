#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "StudioTheme.h"
#include "DotMatrixFont.h"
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
#include <CoreFoundation/CoreFoundation.h>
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

static double contrastRatio (juce::Colour foreground, juce::Colour background) {
    auto luminance = [] (juce::Colour colour) {
        auto linear = [] (double channel) {
            return channel <= 0.04045 ? channel / 12.92 : std::pow ((channel + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear (colour.getFloatRed()) + 0.7152 * linear (colour.getFloatGreen())
             + 0.0722 * linear (colour.getFloatBlue());
    };
    const double a = luminance (background.overlaidWith (foreground)), b = luminance (background);
    return (std::max (a, b) + 0.05) / (std::min (a, b) + 0.05);
}

static void checkDisplayContrast (const slidertheme::ThemePalette& p) {
    for (auto surface : { p.chassis, p.panelWell, p.capSurface }) {
        for (auto text : { p.ink, p.mutedInk, p.accentInk, p.cyan })
            require (contrastRatio (text, surface) >= 4.5, "Panel text contrast falls below 4.5:1");
        require (contrastRatio (p.controlBorder, surface) >= 3.0, "Control outline contrast falls below 3:1");
    }
    require (contrastRatio (p.accentInk, p.orangeTint) >= 4.5 && contrastRatio (p.cyan, p.cyanTint) >= 4.5,
             "Tinted button text contrast falls below 4.5:1");
    for (auto fill : { p.orange, p.muteRed, p.soloCyan })
        require (contrastRatio (p.onAccent, fill) >= 4.5, "Selected button text contrast falls below 4.5:1");

    const dotmatrix::DisplayStyle style { p.lcdBg, p.lcdWell, p.lcdBezel, p.lcdInnerShadow, p.lcdSquareDots, p.lcdGlowHalo };
    for (auto ink : { p.lcdAccent, p.lcdCyan, p.lcdNeutral, p.lcdWordmark }) {
        require (contrastRatio (ink, p.lcdWell) >= 4.5, "LCD ink too close to the unlit wells");
        juce::Image display (juce::Image::RGB, 32, 20, true);
        {
            juce::Graphics graphics (display);
            dotmatrix::paintDisplayPanel (graphics, display.getBounds(), dotmatrix::kFont6x12, "08", ink, style);
        }
        int legiblePixels = 0;
        for (int y = 2; y < display.getHeight() - 2; ++y)
            for (int x = 2; x < display.getWidth() - 2; ++x)
                if (contrastRatio (display.getPixelAt (x, y), p.lcdBg) >= 4.5)
                    ++legiblePixels;
        require (legiblePixels >= 24, "Rasterisation washed out the 1x dot-matrix digits");
    }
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

static void runRtAllocationRegressionTest();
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
    if (argc >= 2 && juce::String (argv[1]) == "--rt-allocation-only") {
        runRtAllocationRegressionTest();
        std::cout << "Real-time allocation checks passed\n";
        return 0;
    }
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
        slotParam->setValueNotifyingHost (sliderseq::trackSlotToNormalized (2, 12, sliderseq::EndZoneMode::block, sliderseq::EndZoneMode::thru));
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

    // Editor creation/destruction smoke test, H1 fader tick-to-click alignment, and Debug paint zero-jassert check.
    {
        auto uiProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
        auto& uiProc = *uiProcPtr;
        {
            std::unique_ptr<juce::AudioProcessorEditor> ed (uiProc.createEditor());
            require (ed != nullptr, "Failed to create editor");
            ed->setSize (1140, 680);

            // GLM L-1: Render full dark-mode snapshot to verify zero jasserts in Debug builds.
            const auto smokeImg = ed->createComponentSnapshot (ed->getLocalBounds(), true, 1.0f);
            require (smokeImg.isValid() && smokeImg.getWidth() == 1140, "Editor snapshot render failed");

            // H1: Locate Track 1 vertical 3-zone fader and verify clicking every single detent yForVal(z) selects exact slot z (0..13).
            juce::Slider* track0Fader = nullptr;
            std::function<void (juce::Component&)> findFader = [&] (juce::Component& c) {
                if (track0Fader != nullptr) return;
                if (auto* sl = dynamic_cast<juce::Slider*> (&c)) {
                    if (sl->getSliderStyle() == juce::Slider::LinearVertical) { track0Fader = sl; return; }
                }
                for (int i = 0; i < c.getNumChildComponents(); ++i)
                    findFader (*c.getChildComponent (i));
            };
            findFader (*ed);
            require (track0Fader != nullptr, "H1: Could not locate Track 0 vertical fader");

            // Adaptive vertical height verification: resizing taller must expand TrackStrip and fader height with zero dead bottom void.
            ed->setSize (1122, 804);
            const int faderHNormal = track0Fader->getHeight();
            const int stripHNormal = track0Fader->getParentComponent()->getHeight();
            ed->setSize (1122, 1040);
            const int faderHTall = track0Fader->getHeight();
            const int stripHTall = track0Fader->getParentComponent()->getHeight();
            require (stripHTall >= stripHNormal + 220, "Adaptive height: TrackStrip failed to expand vertically with window");
            require (faderHTall >= faderHNormal + 130, "Adaptive height: Fader bay failed to expand vertically with window");
            ed->setSize (1122, 804);

            const auto layout = track0Fader->getLookAndFeel().getSliderLayout (*track0Fader);
            const auto sb = layout.sliderBounds.toFloat();
            for (int z = 0; z <= 13; ++z) {
                const float prop = static_cast<float> (z) / 13.0f;
                const float clickY = sb.getBottom() - sb.getHeight() * prop;
                const float clickX = sb.getCentreX();
                const auto fakePos = juce::Point<float> (clickX, clickY);
                const auto src = juce::Desktop::getInstance().getMainMouseSource();
                juce::MouseEvent down (src, fakePos, juce::ModifierKeys::leftButtonModifier,
                                       0.0f, 0.0f, 0.0f, 0.0f, 0.0f, track0Fader, track0Fader,
                                       juce::Time::getCurrentTime(), fakePos, juce::Time::getCurrentTime(), 1, false);
                track0Fader->mouseDown (down);
                track0Fader->mouseUp (down);
                const int got = uiProc.snapshot()->sequence.tracks[0].slot;
                const auto msg = "H1: Clicking fader tick " + std::to_string (z) + " landed on slot " + std::to_string (got);
                require (got == z, msg.c_str());
            }
        }

        if (const char* dumpDir = std::getenv ("SLIDER_DUMP_UI_PNG_DIR"); dumpDir != nullptr && dumpDir[0] != '\0') {
            const auto outDir = juce::File (dumpDir);
            outDir.createDirectory();
            auto renderSnap = [&] (SliderRhythmMidiProcessor& p, bool dark, int w, int h, const char* fileName) {
                uiprefs::Settings tmp {};
                tmp.darkMode = dark;
                tmp.scalePercent = 100;
                uiprefs::save (tmp);
                std::unique_ptr<juce::AudioProcessorEditor> snapEd (p.createEditor());
                snapEd->setSize (w, h);
                auto img = snapEd->createComponentSnapshot (snapEd->getLocalBounds(), true, 2.0f);
                juce::FileOutputStream fos (outDir.getChildFile (fileName));
                if (fos.openedOk()) {
                    fos.setPosition (0);
                    fos.truncate();
                    juce::PNGImageFormat png;
                    png.writeImageToStream (img, fos);
                }
            };
            // Default fresh 4-track kit + 5-track kit (Dark default, tall adaptive Dark, Light mode)
            auto freshProcPtr = std::make_unique<SliderRhythmMidiProcessor>();
            freshProcPtr->setGlobalSwingValue (26);
            renderSnap (*freshProcPtr, true, 1122, 804, "v2-default-dark-4trk.png");
            renderSnap (*freshProcPtr, true, 1122, 1020, "v2-tall-dark-4trk.png");
            renderSnap (*freshProcPtr, false, 1122, 804, "v2-default-light-4trk.png");

            auto fiveTrackProc = std::make_unique<SliderRhythmMidiProcessor>();
            fiveTrackProc->setGlobalSwingValue (26);
            const auto banks = trackpresets::factoryBanks();
            fiveTrackProc->edit ([&banks] (auto& s) {
                s.sequence.trackCount = 5;
                s.sequence.tracks[1].slot = 8;
                s.sequence.tracks[2].slot = 12;
                s.sequence.tracks[3].slot = 13; // TOP THRU (giant cyan 'T' + 'THRU')
                auto& t4 = s.sequence.tracks[4];
                t4.name = "CLAP";
                t4.midiNote = 39;
                t4.midiChannel = 10;
                t4.slot = 0; // 0 BLOCK (giant orange '0' + 'BLK')
                trackpresets::applyToTrack (banks[4], t4);
            });
            renderSnap (*fiveTrackProc, true, 1122, 804, "v2-default-dark-5trk.png");
            renderSnap (*fiveTrackProc, false, 1122, 804, "v2-default-light-5trk.png");
        }
    }

    runAuditV2RegressionTests();
    runAuditV3RegressionTests();

    std::cout << "MIDI Learn, real-time, Mapping Presets, UI, Audit V3, and Parameter Freeze checks passed\n";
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
        auto* hidden = v3.createNewChildElement ("Track");
        hidden->setAttribute ("index", 6);
        hidden->setAttribute ("slot", 0);
        hidden->setAttribute ("groove", 25);
        hidden->setAttribute ("rate", 2.0);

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
        require (std::abs (sliderseq::grooveOffset (s2->sequence, s2->sequence.tracks[0], 144.0) - 36.0) < 1e-9
                 && std::abs (sliderseq::grooveOffset (s2->sequence, s2->sequence.tracks[1], 72.0) - 18.0) < 1e-9,
                 "Legacy mixed 8th/16th groove timing must survive project save/reload");
        require (std::abs (sliderseq::grooveOffset (s2->sequence, s2->sequence.tracks[6], 72.0) - 9.0) < 1e-9,
                 "Hidden legacy track groove and rate must survive project save/reload");
        p2->editUndoable ("Edit Swing", SliderRhythmMidiProcessor::UndoScope::singleTrack, 1, 0,
                          [] (auto& state) { state.sequence.tracks[1].groove = 50; });
        require (p2->snapshot()->sequence.tracks[1].legacyGroove == -1 && p2->undo()
                 && p2->snapshot()->sequence.tracks[1].legacyGroove == 25,
                 "Undo must restore the original legacy timing metadata");
        require (p2->redo() && p2->snapshot()->sequence.tracks[1].legacyGroove == -1 && p2->undo(),
                 "Redo must restore the edited swing timing rather than stale legacy metadata");
        p2->setHostParamValue (1, "groove", 50.0f);
        require (p2->snapshot()->sequence.tracks[1].legacyGroove == -1
                 && p2->snapshot()->sequence.tracks[0].legacyGroove == 75,
                 "Editing track swing must clear only that track's legacy timing");
        p2->setGlobalSwingValue (25);
        for (const auto& track : p2->snapshot()->sequence.tracks)
            require (track.legacyGroove == -1, "Editing global swing must clear all legacy timing");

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

    // M7, M10, L3: Small-screen 125% CFG accessibility, custom GRID popup button (including non-preset 24),
    // ThemeToggleButton hover/down ink visibility, and 4-track compact 860x540 Performance Stage zero scrollbars.
    {
        uiprefs::Settings s125;
        s125.darkMode = true;
        s125.scalePercent = 125;
        uiprefs::save (s125);
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (p->createEditor()));
        require (ed != nullptr, "Expected SliderRhythmMidiEditor");
        ed->setSize (1240, 700); // Simulated 1280px screen at 125% zoom
        juce::TextButton* cfgBtn = nullptr;
        juce::TextButton* themeBtn = nullptr;
        juce::TextButton* gridBtn = nullptr;
        juce::Slider* swingDial = nullptr;
        juce::Viewport* vp = nullptr;
        std::function<void (juce::Component&)> walk = [&] (juce::Component& c) {
            if (auto* b = dynamic_cast<juce::TextButton*> (&c)) {
                if (b->getTooltip().startsWith ("Settings:")) cfgBtn = b;
                if (b->getTooltip().startsWith ("Switch to ") || b->getTooltip().startsWith ("Switch between Dark")) themeBtn = b;
                if (gridBtn == nullptr && b->getTooltip().startsWith ("Pattern step grid size")) gridBtn = b;
            }
            if (auto* v = dynamic_cast<juce::Viewport*> (&c)) vp = v;
            if (auto* s = dynamic_cast<juce::Slider*> (&c); s && s->isRotary() && s->getTooltip().startsWith ("Global Swing"))
                swingDial = s;
            for (int i = 0; i < c.getNumChildComponents(); ++i)
                walk (*c.getChildComponent (i));
        };
        walk (*ed);
        require (cfgBtn != nullptr && themeBtn != nullptr && vp != nullptr, "UI lookup failed for CFG/Theme/Viewport");
        const auto cfgInEd = ed->getLocalArea (cfgBtn, cfgBtn->getLocalBounds());
        require (cfgInEd.getRight() <= ed->getWidth() && cfgInEd.getWidth() > 20,
                 "M7: CFG button clipped outside 1240px window at 125% zoom");
        require (gridBtn != nullptr && swingDial != nullptr, "Missing GRID button or Global SWING dial");

        // Verify non-preset grid size 24 renders accurately on custom GRID button (no ComboBox truncation!).
        p->edit ([] (auto& s) { s.sequence.tracks[0].patterns[3].grid = 24; });
        ed->setFocusedTrackIndex (0);
        require (gridBtn->getButtonText() == "24", "Custom GRID button failed to display non-preset grid 24");
        p->edit ([] (auto& s) { s.sequence.tracks[0].patterns[3].grid = 16; });
        ed->setFocusedTrackIndex (0);

        for (bool dark : { false, true }) {
            themeBtn->onClick();
            const auto palette = slidertheme::ThemePalette::forMode (dark);
            require (gridBtn->findColour (juce::TextButton::textColourOffId) == palette.ink,
                     "GRID button retained its previous text colour after a live theme change");
            const auto knob = swingDial->createComponentSnapshot (swingDial->getLocalBounds(), true, 2.0f);
            require (knob.getPixelAt (0, knob.getHeight() / 2).isTransparent()
                     && knob.getPixelAt (knob.getWidth() - 1, knob.getHeight() / 2).isTransparent(),
                     "SWING rotary arc is clipped at the side of the slider");
            checkDisplayContrast (palette);
        }

        // M10: Paint ThemeToggleButton in normal, over, and down states -> orange ink must remain visible in all 3!
        for (int state = 0; state < 3; ++state) {
            const bool over = (state == 1);
            const bool down = (state == 2);
            juce::Image img (juce::Image::ARGB, std::max (1, themeBtn->getWidth()), std::max (1, themeBtn->getHeight()), true);
            {
                juce::Graphics g (img);
                themeBtn->paintButton (g, over, down);
            }
            int orangePixels = 0;
            for (int y = 0; y < img.getHeight(); ++y)
                for (int x = 0; x < img.getWidth(); ++x) {
                    const auto px = img.getPixelAt (x, y);
                    if (px.getRed() > 150 && px.getBlue() < 90) ++orangePixels;
                }
            require (orangePixels > 20, "M10: ThemeToggleButton text obscured by background in hover/down state");
        }

        // L3: 4 tracks at 100% scale in compact 860x540 flat layout show ALL parameters & grids with ZERO scrollbars!
        ed.reset();
        uiprefs::Settings s100;
        s100.darkMode = true;
        s100.scalePercent = 100;
        uiprefs::save (s100);
        std::unique_ptr<SliderRhythmMidiEditor> ed100 (dynamic_cast<SliderRhythmMidiEditor*> (p->createEditor()));
        ed100->setSize (860, 540);
        juce::Viewport* vp100 = nullptr;
        int visibleStepGrids100 = 0;
        std::function<void (juce::Component&)> findVp = [&] (juce::Component& c) {
            if (auto* v = dynamic_cast<juce::Viewport*> (&c)) vp100 = v;
            if (auto* sg = dynamic_cast<sliderui::StepGrid*> (&c); sg && sg->isVisible() && sg->getHeight() >= 30)
                ++visibleStepGrids100;
            for (int i = 0; i < c.getNumChildComponents(); ++i)
                findVp (*c.getChildComponent (i));
        };
        findVp (*ed100);
        require (vp100 != nullptr, "L3: Missing viewport");
        require (visibleStepGrids100 == 4, "L3: All 4 tracks at 860x540 flat view must show visible horizontal step grids");
        require (! vp100->getVerticalScrollBar().isVisible() && ! vp100->getHorizontalScrollBar().isVisible(),
                 "L3: 4 tracks at 860x540 flat view must have ZERO horizontal and ZERO vertical scrollbars");
        ed100.reset();

        // Track Presets (11 factory 12-slot banks + custom save/load/delete), Stage + Inspector widths, note parser, & on-face controls.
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

            // MIDI note text formatter + parser round-trip across 0..127 and common spellings.
            for (int n = 0; n <= 127; ++n) {
                const auto combined = slidertheme::midiNoteName (n) + " " + juce::String (n);
                require (slidertheme::parseMidiNoteText (combined) == n, "Combined note format parse failed");
                require (slidertheme::parseMidiNoteText (slidertheme::midiNoteName (n)) == n, "Pitch name parse failed");
                require (slidertheme::parseMidiNoteText (juce::String (n)) == n, "Numeric note parse failed");
            }
            require (slidertheme::parseMidiNoteText ("Bb2") == 58 && slidertheme::parseMidiNoteText ("c#1") == 37,
                     "Flat/lowercase MIDI note parsing failed");
            // Partial in-place edit against current note (e.g. double-clicking number in "D1 38" -> "D1 36" -> 36).
            require (slidertheme::parseMidiNoteText ("D1 36", 38) == 36, "Partial trailing number edit failed");
            require (slidertheme::parseMidiNoteText ("C1 38", 38) == 36, "Partial leading pitch edit failed");
            require (slidertheme::parseMidiNoteText ("D1 999", 38) == 38, "Out-of-range trailing edit must preserve fallback");

            // Stage + Inspector geometry across 1, 4, 5, 6, 16 tracks and multiple window widths.
            auto pFixed = std::make_unique<SliderRhythmMidiProcessor>();
            std::unique_ptr<SliderRhythmMidiEditor> edFixed (dynamic_cast<SliderRhythmMidiEditor*> (pFixed->createEditor()));
            auto collectViewportAndStrips = [&] (juce::Viewport*& outVp, std::vector<juce::Component*>& outStrips) {
                outVp = nullptr;
                outStrips.clear();
                std::function<void (juce::Component&)> walkVp = [&] (juce::Component& c) {
                    if (auto* v = dynamic_cast<juce::Viewport*> (&c)) outVp = v;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) walkVp (*c.getChildComponent (i));
                };
                walkVp (*edFixed);
                require (outVp != nullptr && outVp->getViewedComponent() != nullptr, "Missing viewport viewed component");
                auto* content = outVp->getViewedComponent();
                for (int i = 0; i < content->getNumChildComponents(); ++i)
                    outStrips.push_back (content->getChildComponent (i));
            };

            for (int tc : { 1, 4, 5, 6, 16 }) {
                pFixed->edit ([tc] (auto& s) { s.sequence.trackCount = tc; });
                edFixed.reset (dynamic_cast<SliderRhythmMidiEditor*> (pFixed->createEditor()));
                for (int winW : { 1080, 1122, 1400 }) {
                    edFixed->setSize (winW, 804);
                    juce::Viewport* curVp = nullptr;
                    std::vector<juce::Component*> strips;
                    collectViewportAndStrips (curVp, strips);
                    require (static_cast<int> (strips.size()) == tc, "Strip count mismatch");
                    const int expectedW = (tc <= 4) ? std::min (280, (winW - 2) / tc) : 224;
                    for (auto* stComp : strips)
                        require (stComp->getWidth() == expectedW,
                                 "Track strip width at 1080..1400 must match flat layout sizing");
                    if (winW == 1122 && tc <= 5) {
                        require (! curVp->getHorizontalScrollBar().isVisible() && ! curVp->getVerticalScrollBar().isVisible(),
                                 "1-5 tracks at default 1122x804 flat layout must have zero scrollbars");
                    }
                    auto* grip = edFixed->resizableCorner.get();
                    const auto bottomTarget = edFixed->getLocalArea (curVp, curVp->getLocalBounds()).getBottom();
                    require (grip && bottomTarget <= grip->getY(),
                             "The resize grip intercepts the flat track viewport");
                    if (winW == 1122 && tc >= 6) {
                        require (curVp->getHorizontalScrollBar().isVisible(),
                                 "6+ tracks at 1122x804 must enable horizontal scrolling");
                    }
                }
            }

            // Unified physical dot-pitch bitmap font checks (Spleen 5x8, 6x12, 8x16, 12x24, 16x32).
            static_assert (dotmatrix::kDotPitch == 2.0f, "Unified physical dot pitch must be 2.0 logical px");
            for (const auto* f : { &dotmatrix::kFont5x8, &dotmatrix::kFont6x12, &dotmatrix::kFont8x16,
                                   &dotmatrix::kFont12x24, &dotmatrix::kFont16x32 }) {
                for (char ch : { '0', '4', 'T', 'A', '+', '%' }) {
                    uint32_t anyBits = 0;
                    for (int r = 0; r < f->rows; ++r) anyBits |= f->rowBits (ch, r);
                    require (anyBits != 0u, "Dot-matrix bitmap font missing expected glyph pixels");
                }
            }

            // Reflective light LCD surface & unified 4-tier silkscreen typography + 75% legibility floor checks.
            {
                const auto lightPal = slidertheme::ThemePalette::light();
                const auto darkPal = slidertheme::ThemePalette::dark();
                require (! lightPal.isDark && lightPal.lcdSquareDots && ! lightPal.lcdGlowHalo,
                         "Light palette must use reflective rounded-square LCD display style without glow");
                require (darkPal.isDark && ! darkPal.lcdSquareDots && darkPal.lcdGlowHalo,
                         "Dark palette must use emissive circular LED display style with halo");
                require (lightPal.lcdBg == lightPal.scopeBg && lightPal.lcdBg.getPerceivedBrightness() > 0.80f,
                         "Light palette dot-matrix and scope displays must share a bright reflective LCD surface");
                require (lightPal.lcdWordmark.getPerceivedBrightness() < 0.25f
                         && lightPal.lcdNeutral.getPerceivedBrightness() < 0.35f,
                         "Light reflective LCD ink colours must keep strong dark-on-light readability");

                static_assert (slidertheme::kFontMicro < slidertheme::kFontControl
                               && slidertheme::kFontControl < slidertheme::kFontValue
                               && slidertheme::kFontValue < slidertheme::kFontTitle,
                               "Silkscreen type scale must be strictly ordered across 4 tiers");
                slidertheme::StudioLookAndFeel lnf;
                lnf.setUiScale (0.75f);
                require (lnf.fontMicro().getHeight() * 0.75f >= 9.9f,
                         "Micro silkscreen font must enforce >= 10px physical legibility floor at 75% scale");
                lnf.setUiScale (1.0f);
                juce::TextButton cmdBtn ("RATE"), valueBtn ("T03");
                valueBtn.getProperties().set ("plainText", true);
                juce::ComboBox box;
                juce::Slider sld;
                juce::Label sliderLbl, plainLbl;
                sld.addAndMakeVisible (sliderLbl);
                require (std::abs (lnf.getTextButtonFont (cmdBtn, 19).getHeight() - slidertheme::kFontControl) < 0.01f
                         && std::abs (lnf.getTextButtonFont (cmdBtn, 24).getHeight() - slidertheme::kFontControl) < 0.01f,
                         "Command buttons must share one unified control font height regardless of button height");
                require (std::abs (lnf.getTextButtonFont (valueBtn, 19).getHeight() - slidertheme::kFontValue) < 0.01f
                         && std::abs (lnf.getComboBoxFont (box).getHeight() - slidertheme::kFontValue) < 0.01f
                         && std::abs (lnf.getLabelFont (sliderLbl).getHeight() - slidertheme::kFontValue) < 0.01f,
                         "Primary editable values (buttons, comboboxes, sliders) must share one unified value font height");
                require (std::abs (lnf.getLabelFont (plainLbl).getHeight() - slidertheme::kFontControl) < 0.01f
                         && std::abs (lnf.getPopupMenuFont().getHeight() - slidertheme::kFontValue) < 0.01f,
                         "Plain labels and popup menus must follow the 4-tier silkscreen scale");
            }

            // On-face flat strip controls: Title/Bank selector, centered fader rail, per-column CLR S04, NOTE/LOOP/GATE/VSCL/CHOK,
            // CLR blocked during MIDI Learn picking + Undoable!
            pFixed->edit ([] (auto& s) { s.sequence.trackCount = 4; });
            edFixed.reset (dynamic_cast<SliderRhythmMidiEditor*> (pFixed->createEditor()));
            edFixed->setSize (1122, 804);
            edFixed->setFocusedTrackIndex (0);

            juce::Viewport* chkVp = nullptr;
            std::vector<juce::Component*> chkStrips;
            collectViewportAndStrips (chkVp, chkStrips);
            require (chkStrips.size() == 4, "Expected 4 strips for on-face control check");

            juce::TextButton* titleBankBtn = nullptr;
            juce::TextButton* clrBtn = nullptr;
            juce::TextButton* learnBtn = nullptr;
            juce::TextButton* openHhChokeBtn = nullptr;
            std::function<void (juce::Component&)> findControls = [&] (juce::Component& c) {
                if (auto* b = dynamic_cast<juce::TextButton*> (&c)) {
                    if (titleBankBtn == nullptr && b->getButtonText() == "01 KICK") titleBankBtn = b;
                    if (clrBtn == nullptr && b->getButtonText() == "CLR S04") clrBtn = b;
                    if (learnBtn == nullptr && b->getButtonText() == "LEARN") learnBtn = b;
                }
                for (int i = 0; i < c.getNumChildComponents(); ++i) findControls (*c.getChildComponent (i));
            };
            findControls (*edFixed);
            std::function<void (juce::Component&)> findOpenHhChoke = [&] (juce::Component& c) {
                if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getTooltip().startsWith ("Choke targets"))
                    openHhChokeBtn = b;
                for (int i = 0; i < c.getNumChildComponents(); ++i) findOpenHhChoke (*c.getChildComponent (i));
            };
            findOpenHhChoke (*chkStrips[3]);
            require (titleBankBtn != nullptr, "Header Track Name / Bank selector button (01 KICK) missing");
            require (clrBtn != nullptr, "Per-column explicit-target CLR S04 button missing");
            require (learnBtn != nullptr && openHhChokeBtn != nullptr, "Header LEARN or Track 4 CHOK button missing");
            require (openHhChokeBtn->getButtonText() == "T03", "Open HH (Track 4) flat CHOK button must display T03");

            auto clickButton = [] (juce::Button* btn) {
                const auto center = btn->getLocalBounds().toFloat().getCentre();
                const auto src = juce::Desktop::getInstance().getMainMouseSource();
                juce::MouseEvent ev (src, center, juce::ModifierKeys::leftButtonModifier,
                                     0.0f, 0.0f, 0.0f, 0.0f, 0.0f, btn, btn,
                                     juce::Time::getCurrentTime(), center, juce::Time::getCurrentTime(), 1, false);
                juce::Component* comp = btn;
                comp->mouseDown (ev);
                comp->mouseUp (ev);
            };

            // Verify Track 0 fader rail centered at strip width / 2 AND flat formatted labels (C1 36, OFF, 1/48, 100%).
            bool sawNoteC1 = false, sawLoopOff = false, sawGate48 = false, sawVscl100 = false, faderCentered = false;
            auto* strip0 = chkStrips[0];
            std::function<void (juce::Component&)> checkStage = [&] (juce::Component& c) {
                if (auto* sl = dynamic_cast<juce::Slider*> (&c)) {
                    if (sl->getSliderStyle() == juce::Slider::LinearVertical) {
                        const int railXInStrip = sl->getX() + static_cast<int> (std::lround (
                            std::min (sl->getWidth() * 0.625f, sl->getWidth() - 22.0f)));
                        if (std::abs (railXInStrip - strip0->getWidth() / 2) <= 1)
                            faderCentered = true;
                    }
                }
                for (int i = 0; i < c.getNumChildComponents(); ++i) checkStage (*c.getChildComponent (i));
            };
            checkStage (*strip0);
            std::function<void (juce::Component&)> checkLabels = [&] (juce::Component& c) {
                if (auto* lbl = dynamic_cast<juce::Label*> (&c)) {
                    const auto txt = lbl->getText();
                    if (txt == "C1 36") sawNoteC1 = true;
                    if (txt == "OFF") sawLoopOff = true;
                    if (txt == "1/48") sawGate48 = true;
                    if (txt == "100%") sawVscl100 = true;
                }
                for (int i = 0; i < c.getNumChildComponents(); ++i) checkLabels (*c.getChildComponent (i));
            };
            checkLabels (*edFixed);
            require (faderCentered, "Track 0 fader rail must be centered horizontally at strip width / 2");
            require (sawNoteC1 && sawLoopOff && sawGate48 && sawVscl100,
                     "Inspector formatted labels (C1 36 / OFF / 1/48 / 100%) check failed");

            // Swarm 6 P0: Clicking CLR S04 while MIDI Learn is picking must NOT clear steps!
            learnBtn->onClick();
            clickButton (clrBtn);
            bool stepsPreservedDuringLearn = false;
            {
                const auto snapCheck = pFixed->snapshot();
                for (bool stepOn : snapCheck->sequence.tracks[0].patterns[3].steps)
                    if (stepOn) stepsPreservedDuringLearn = true;
            }
            require (stepsPreservedDuringLearn, "CLR S04 accidentally cleared pattern while MIDI Learn picking was active");
            learnBtn->onClick(); // Exit LEARN mode

            // Click Track 0 CLR S04 normally -> clears Slot 4 steps, AND Undo restores them cleanly!
            clickButton (clrBtn);
            bool anyStepLeft = false;
            {
                const auto snapCheck = pFixed->snapshot();
                for (bool stepOn : snapCheck->sequence.tracks[0].patterns[3].steps)
                    if (stepOn) anyStepLeft = true;
            }
            require (! anyStepLeft, "Inspector CLR S04 button did not clear active pattern steps");
            require (pFixed->undo(), "Undo after CLR S04 failed");
            bool stepsRestored = false;
            {
                const auto snapCheck = pFixed->snapshot();
                for (bool stepOn : snapCheck->sequence.tracks[0].patterns[3].steps)
                    if (stepOn) stepsRestored = true;
            }
            require (stepsRestored, "Undo after CLR S04 did not restore cleared pattern steps");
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

        // H5: With 203 user track presets on disk, Duplicate Entire Track (ID 501) duplicates Track 1 -> Track 2
        // instead of colliding with user preset #202 (now at ID 10000+).
        {
            const auto banks = trackpresets::factoryBanks();
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            proc->edit ([&] (auto& s) {
                s.sequence.trackCount = 4;
                s.sequence.tracks[0].name = "CLAP";
                trackpresets::applyToTrack (banks[4], s.sequence.tracks[0]);
            });
            for (int n = 1; n <= 203; ++n) {
                auto variant = trackpresets::captureFromTrack (proc->snapshot()->sequence.tracks[0], {},
                                                               "Variation " + std::to_string (n));
                variant.patterns = banks[0].patterns; // KICK
                require (trackpresets::saveUserBank (variant), "H5: Failed saving user track preset");
            }
            std::unique_ptr<juce::AudioProcessorEditor> ed (proc->createEditor());
            ed->setSize (1122, 804);
            juce::TextButton* titleBtn = nullptr;
            std::function<void (juce::Component&)> findTitle = [&] (juce::Component& c) {
                if (auto* b = dynamic_cast<juce::TextButton*> (&c);
                    titleBtn == nullptr && b != nullptr && b->getTooltip().startsWith ("12-slot"))
                    titleBtn = b;
                for (int i = 0; i < c.getNumChildComponents(); ++i) findTitle (*c.getChildComponent (i));
            };
            findTitle (*ed);
            require (titleBtn != nullptr, "H5: Missing Track 0 title/preset button");
            titleBtn->onClick();
            auto* modal = juce::Component::getCurrentlyModalComponent();
            require (modal != nullptr, "H5: Track preset menu did not open");
            modal->exitModalState (501); // Duplicate Into Existing Track -> Track 2 (now opens confirmation AlertWindow!)
            auto pumpModal = [] (int maxMs, const std::function<bool()>& done) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds (maxMs);
                while (std::chrono::steady_clock::now() < deadline) {
#if defined(__APPLE__)
                    CFRunLoopRunInMode (kCFRunLoopDefaultMode, 0.005, false);
#elif JUCE_WINDOWS
                    MSG msg {};
                    while (::PeekMessageW (&msg, nullptr, 0, 0, PM_REMOVE)) {
                        ::TranslateMessage (&msg);
                        ::DispatchMessageW (&msg);
                    }
                    std::this_thread::sleep_for (std::chrono::milliseconds (2));
#else
                    std::this_thread::sleep_for (std::chrono::milliseconds (2));
#endif
                    if (done()) break;
                }
            };
            // Wait for confirmation AlertWindow to appear, verify Track 1 has NOT been overwritten yet!
            juce::AlertWindow* confirmDlg = nullptr;
            pumpModal (1500, [&] {
                confirmDlg = dynamic_cast<juce::AlertWindow*> (juce::Component::getCurrentlyModalComponent());
                return confirmDlg != nullptr;
            });
            require (confirmDlg != nullptr, "H5: Duplicate Into Existing Track (501) must prompt confirmation dialog");
            require (proc->snapshot()->sequence.tracks[1].name != "CLAP",
                     "H5: Track 1 was overwritten before user confirmed overwrite dialog");
            confirmDlg->exitModalState (1); // Confirm Overwrite
            pumpModal (1500, [&] {
                return juce::Component::getCurrentlyModalComponent() == nullptr
                    && proc->snapshot()->sequence.tracks[1].name == "CLAP";
            });
            const auto after = proc->snapshot();
            require (after->sequence.tracks[0].name == "CLAP"
                     && trackpresets::bankMatchesTrack (banks[4], after->sequence.tracks[0]),
                     "H5: Duplicate menu ID 501 clobbered source track 0 with user preset");
            require (after->sequence.tracks[1].name == "CLAP"
                     && trackpresets::bankMatchesTrack (banks[4], after->sequence.tracks[1]),
                     "H5: Duplicate menu ID 501 failed to duplicate Track 0 into Track 1");
            require (proc->undo() && proc->snapshot()->sequence.tracks[1].name == "SNARE",
                     "H5: Undo after Duplicate Into Existing Track failed to restore Track 1");
            // Clean out the 203 temp presets from ScopedTestPrefsEnv dir.
            trackpresets::folder().deleteRecursively();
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

        // M2: Measure in a fresh process, excluding deferred GUI/background allocations from earlier UI tests.
        {
            juce::ChildProcess child;
            const auto exe = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName();
            require (child.start (juce::StringArray { exe, "--rt-allocation-only" }), "M2: Failed to start isolated allocation test");
            require (child.waitForProcessToFinish (30000), "M2: Isolated allocation test timed out");
            const auto output = child.readAllProcessOutput();
            if (child.getExitCode() != 0) std::cerr << output;
            require (child.getExitCode() == 0, "M2: Isolated real-time allocation check failed");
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

        // M5: 125% zoom on height-constrained windows (1240x600 & 984x600, 6 tracks) keeps CFG, horizontal scrollbar,
        // and the per-column horizontal step grid strictly inside the physical window & clickable.
        {
            uiprefs::Settings s125;
            s125.scalePercent = 125;
            require (uiprefs::save (s125), "M5: Failed to save 125% prefs");
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            proc->edit ([] (auto& s) { s.sequence.trackCount = 6; });
            std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
            require (ed != nullptr, "M5: Expected SliderRhythmMidiEditor");
            for (auto [w, h] : std::array<std::pair<int, int>, 2> { { { 1240, 600 }, { 984, 600 } } }) {
                ed->setSize (w, h);
                juce::Viewport* vp = nullptr;
                juce::TextButton* cfgBtn = nullptr;
                std::function<void (juce::Component&)> walk = [&] (juce::Component& c) {
                    if (auto* v = dynamic_cast<juce::Viewport*> (&c)) vp = v;
                    if (auto* b = dynamic_cast<juce::TextButton*> (&c); b != nullptr && b->getTooltip().startsWith ("Settings:")) cfgBtn = b;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) walk (*c.getChildComponent (i));
                };
                walk (*ed);
                require (vp != nullptr && cfgBtn != nullptr, "M5: Missing viewport or CFG");
                vp->setViewPosition (vp->getViewedComponent()->getWidth(), vp->getViewedComponent()->getHeight());
                const auto cfgInEd = ed->getLocalArea (cfgBtn, cfgBtn->getLocalBounds());
                const auto hScrollInEd = ed->getLocalArea (&vp->getHorizontalScrollBar(), vp->getHorizontalScrollBar().getLocalBounds());
                const auto vpInEd = ed->getLocalArea (vp, vp->getLocalBounds());
                require (cfgInEd.getRight() <= w && cfgInEd.getBottom() <= h, "M5: CFG clipped outside window");
                require (vp->getHorizontalScrollBar().isVisible() && hScrollInEd.getBottom() <= h,
                         "M5: Horizontal scrollbar clipped below window height");
                require (vpInEd.getBottom() <= h, "M5: Viewport extends past window bottom");
            }
            // At default 1122x804 (125% -> 1403x1005), click step 15 directly in Track 0's horizontal column grid!
            {
                ed->setSize (1403, 1005);
                sliderui::StepGrid* grid = nullptr;
                std::function<void (juce::Component&)> findGrid = [&] (juce::Component& c) {
                    if (grid == nullptr)
                        if (auto* sg = dynamic_cast<sliderui::StepGrid*> (&c); sg && sg->isVisible()) grid = sg;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findGrid (*c.getChildComponent (i));
                };
                findGrid (*ed);
                require (grid != nullptr, "M5: Missing visible per-column StepGrid at 125% zoom");
                const bool beforeStep15 = proc->snapshot()->sequence.tracks[0].patterns[3].steps[15];
                const auto pad15 = grid->padRect (15).getCentre();
                const auto src = juce::Desktop::getInstance().getMainMouseSource();
                juce::MouseEvent down (src, pad15, juce::ModifierKeys::leftButtonModifier,
                                       0.0f, 0.0f, 0.0f, 0.0f, 0.0f, grid, grid,
                                       juce::Time::getCurrentTime(), pad15, juce::Time::getCurrentTime(), 1, false);
                grid->mouseDown (down);
                grid->mouseUp (down);
                require (proc->snapshot()->sequence.tracks[0].patterns[3].steps[15] != beforeStep15,
                         "M5: Clicking last step pad in per-column grid at 125% zoom failed to toggle step 15");
            }
            uiprefs::save (uiprefs::Settings {});
        }

        // M6: Strict, overflow-safe MIDI note parser rejects malformed/out-of-range/contradictory strings.
        {
            require (slidertheme::tryParseMidiNoteText ("+36") == 36, "M6: +36 should parse as 36");
            require (slidertheme::tryParseMidiNoteText ("C-2") == 0 && slidertheme::tryParseMidiNoteText ("G8") == 127,
                     "M6: Boundary notes C-2 / G8 failed");
            require (slidertheme::tryParseMidiNoteText ("C1 36") == 36, "M6: Matching combined label C1 36 failed");
            for (const char* bad : { "128", "-1", "2147483648", "4294967296", "C200000000", "C-3",
                                     "C#", "C+1", "C1 rubbish", "C1 71", "oops", "60.5", "" }) {
                require (! slidertheme::tryParseMidiNoteText (bad).has_value(),
                         "M6: Invalid MIDI note text was erroneously accepted");
                require (slidertheme::parseMidiNoteText (bad, 42) == 42,
                         "M6: parseMidiNoteText fallback did not preserve current note");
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

        // L2: Host parameter t01_slot proportionally spans [0..1] across activeZones=4 (0 BOT, 1..4, TOP=5).
        {
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            proc->setTrackActiveZones (0, 4);
            proc->setTrackTopMode (0, sliderseq::EndZoneMode::thru);
            auto* slotParam = proc->parameters().getParameter ("t01_slot");
            require (slotParam != nullptr, "L2: Missing t01_slot param");
            const auto txt = slotParam->getText (1.0f, 32);
            require (txt == "TOP", "L2: Host slot text for activeZones=4 at 100% must be TOP");
            require (slotParam->getText (0.4f, 32) == "2", "L2: Host slot text for activeZones=4 at 40% must be 2");
            const float parsedTopNorm = slotParam->getValueForText ("TOP");
            require (std::abs (parsedTopNorm - 1.0f) < 1e-5f, "L2: Parsing TOP for activeZones=4 must map to 100% (1.0)");
            const int parsedTop = sliderseq::normalizedToTrackSlot (
                parsedTopNorm, 4, sliderseq::EndZoneMode::block, sliderseq::EndZoneMode::thru);
            require (parsedTop == 5, "L2: Parsing TOP for activeZones=4 must map back to slot 5");
        }

        // L3: DotMatrixFont never aliases non-ASCII codepoints (e.g. U+0141 'Ł') to ASCII letters ('A').
        {
            juce::Path pathA, pathNonAscii;
            dotmatrix::appendTextDots (pathA, nullptr, dotmatrix::kFont5x8, "A", 0.0f, 0.0f, 0, 0, 20, 15);
            dotmatrix::appendTextDots (pathNonAscii, nullptr, dotmatrix::kFont5x8,
                                       juce::String::charToString (0x0141), 0.0f, 0.0f, 0, 0, 20, 15);
            require (! pathA.isEmpty() && pathNonAscii.isEmpty(),
                     "L3: Non-ASCII U+0141 aliased to ASCII glyph in DotMatrixFont");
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

        // Flat UI + Horizontal Step Grid + Visual Note Picker (4x4 Drum Pads + Keyboard + RT Audition + MIDI LISTEN)
        {
            // 1. Triplet subdivision helper & strictly horizontal left-to-right grid geometry (never 4x4 / 6x8 vertical folding!).
            require (sliderui::isTripletSubdivision (12) && sliderui::isTripletSubdivision (24) && sliderui::isTripletSubdivision (48),
                     "isTripletSubdivision must classify 12, 24, and 48 as triplet grids");
            require (! sliderui::isTripletSubdivision (16) && ! sliderui::isTripletSubdivision (32) && ! sliderui::isTripletSubdivision (64),
                     "isTripletSubdivision must classify 16, 32, and 64 as straight grids");

            sliderui::StepGrid grid;
            grid.setBounds (0, 0, 212, 88);
            struct GridExpect { int gridLen; int cols; int rows; int group; };
            for (const auto ex : std::array<GridExpect, 5> {{
                { 12, 12, 1, 3 }, { 16, 16, 1, 4 }, { 32, 16, 2, 4 }, { 48, 12, 4, 3 }, { 64, 16, 4, 4 }
            }}) {
                auto tr = sliderseq::makeDefaultState().tracks[0];
                tr.patterns[3].grid = ex.gridLen;
                tr.patterns[3].subdivision = ex.gridLen;
                tr.patterns[3].length = ex.gridLen;
                grid.setPatternData (tr, 3, -1, true, slidertheme::ThemePalette::dark(), 1.0f);
                require (grid.getColumns() == ex.cols && grid.getRows() == ex.rows && grid.getBeatDiv() == ex.group,
                         "StepGrid horizontal row/col/group geometry mismatch");
                // Verify strict left-to-right x ordering within row 0 and top-to-bottom row ordering.
                for (int c = 1; c < ex.cols; ++c) {
                    const auto prev = grid.padRect (c - 1);
                    const auto cur = grid.padRect (c);
                    require (cur.getX() > prev.getX() && std::abs (cur.getY() - prev.getY()) < 0.5f,
                             "StepGrid steps within a row must run strictly left-to-right on the same row");
                }
                if (ex.rows > 1) {
                    require (grid.padRect (ex.cols).getY() > grid.padRect (0).getBottom() - 0.5f,
                             "StepGrid second row must sit below row 0");
                }
            }

            // 2. Visual Note Picker Popover: 4x4 Drum Pad layout + 2-Octave Keyboard hit-test + Undoable selection
            //    + RT-safe live audition Note On/Off when transport is STOPPED + MIDI LISTEN one-shot note capture.
            auto proc = std::make_unique<SliderRhythmMidiProcessor>();
            TestPlayHead stoppedHead;
            stoppedHead.playing = false;
            stoppedHead.bpm = 120.0;
            stoppedHead.ppq = 0.0;
            proc->setPlayHead (&stoppedHead);
            proc->prepareToPlay (48000.0, 256);

            std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
            require (ed != nullptr, "Expected editor for NotePicker test");
            // Verify cross-track horizontal band alignment: Track 0 (16 steps) and Track 2 (48 steps) share identical stepGrid Y/height!
            proc->edit ([] (auto& s) {
                s.sequence.tracks[0].slot = 4;
                s.sequence.tracks[2].slot = 12;
                s.sequence.tracks[2].patterns[11].grid = 48;
                s.sequence.tracks[2].patterns[11].subdivision = 48;
                s.sequence.tracks[2].patterns[11].length = 48;
            });
            ed->setSize (1122, 804);
            ed->setFocusedTrackIndex (0);
            std::vector<sliderui::StepGrid*> allGrids;
            std::function<void (juce::Component&)> collectGrids = [&] (juce::Component& c) {
                if (auto* sg = dynamic_cast<sliderui::StepGrid*> (&c)) allGrids.push_back (sg);
                for (int i = 0; i < c.getNumChildComponents(); ++i) collectGrids (*c.getChildComponent (i));
            };
            collectGrids (*ed);
            require (allGrids.size() == 4
                     && allGrids[0]->getY() == allGrids[2]->getY()
                     && allGrids[0]->getHeight() == allGrids[2]->getHeight(),
                     "Tracks with 16-step vs 48-step grids must keep locked horizontal band alignment");
            auto picker = ed->createNotePickerForTrack (0);
            require (picker != nullptr, "createNotePickerForTrack(0) returned null");
            picker->resized();

            // 4x4 Drum Pads: bottom-left is C1 (36), top-right is D#2 (51).
            picker->setMode (sliderui::NotePickerPopover::Mode::pads);
            require (picker->getPadBankStart() == 36, "Default Drum Pad bank for C1 (36) must start at 36");
            const auto pad0 = picker->padRectForOffset (0);
            const auto pad3 = picker->padRectForOffset (3);
            const auto pad12 = picker->padRectForOffset (12);
            const auto pad15 = picker->padRectForOffset (15);
            require (pad0.getY() > pad12.getY() && pad3.getX() > pad0.getX() && pad15.getY() < pad3.getY(),
                     "4x4 Drum Pads must put lowest row at bottom-left and highest row at top-right");
            for (int off = 0; off < 16; ++off)
                require (picker->hitTestNote (picker->padRectForOffset (off).getCentre()) == 36 + off,
                         "4x4 Drum Pad hit-test failed for offset");

            // Select Snare (38) via picker -> updates Track 0 midiNote Undoably AND fires live audition while stopped!
            picker->selectNoteFromUi (38, true);
            require (proc->snapshot()->sequence.tracks[0].midiNote == 38,
                     "NotePicker selection did not update Track 0 midiNote");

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
            require (proc->undo() && proc->snapshot()->sequence.tracks[0].midiNote == 36,
                     "Undo after NotePicker selection did not restore original Track 0 midiNote");

            // 2-Octave Keyboard mode: verify black key priority over white keys (C#1 = 37).
            picker->setMode (sliderui::NotePickerPopover::Mode::keyboard);
            require (picker->getKeyboardStartNote() == 36, "Keyboard view for C1 must start at C1 (36)");
            const auto surfTop = juce::Point<float> (8.0f + (picker->getWidth() - 16.0f) / 14.0f, 64.0f + 16.0f);
            const auto surfBottom = juce::Point<float> (8.0f + 6.0f, picker->getHeight() - 36.0f);
            require (picker->hitTestNote (surfTop) == 37, "Keyboard upper boundary between C1 and D1 must hit black key C#1 (37)");
            require (picker->hitTestNote (surfBottom) == 36, "Keyboard lower-left must hit white key C1 (36)");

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
            // P0-1: Opening real CallOutBox NotePicker with LISTEN active and destroying BOTH Editor AND Processor
            // BEFORE the queued async CallOutBox teardown executes must NOT use-after-free (verified under ASan/UBSan)!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                ed->setVisible (true);
                ed->setSize (1122, 804);
                // Click directly on Track 0's NOTE child AlignedSliderLabel (real OS hit-test target!) to open NotePickerPopover!
                sliderui::ControlSlider* noteTrigger = nullptr;
                sliderui::ControlSlider* chTrigger = nullptr;
                std::function<void (juce::Component&)> findNoteBox = [&] (juce::Component& c) {
                    if (auto* s = dynamic_cast<sliderui::ControlSlider*> (&c)) {
                        if (noteTrigger == nullptr && s->getTooltip().startsWith ("Track MIDI Note"))
                            noteTrigger = s;
                        if (chTrigger == nullptr && s->getTooltip().startsWith ("Track MIDI Channel"))
                            chTrigger = s;
                    }
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findNoteBox (*c.getChildComponent (i));
                };
                findNoteBox (*ed);
                require (noteTrigger != nullptr && chTrigger != nullptr, "P0-1: Missing Track 0 NOTE or CH box");
                {
                    // Verify real child AlignedSliderLabel has blockSingleClickEdit enabled and does NOT launch inline TextEditor on left-click!
                    auto* noteLbl = dynamic_cast<slidertheme::AlignedSliderLabel*> (noteTrigger->getComponentAt (noteTrigger->getLocalBounds().getCentre()));
                    auto* chLbl = dynamic_cast<slidertheme::AlignedSliderLabel*> (chTrigger->getComponentAt (chTrigger->getLocalBounds().getCentre()));
                    require (noteLbl != nullptr && noteLbl->blockSingleClickEdit,
                             "P0-1: NOTE child AlignedSliderLabel must block single-click inline edit so left-click opens NotePicker");
                    require (chLbl != nullptr && chLbl->blockSingleClickEdit,
                             "P0-1: CH child AlignedSliderLabel must block single-click inline edit so left-click opens Channel menu");
                    const auto cPt = noteLbl->getLocalBounds().toFloat().getCentre();
                    const auto src = juce::Desktop::getInstance().getMainMouseSource();
                    juce::MouseEvent click (src, cPt, juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                            noteLbl, noteLbl, juce::Time::getCurrentTime(), cPt, juce::Time::getCurrentTime(), 1, false);
                    // Simulate real JUCE dispatch: child Label handles event, then notifies ControlSlider listener!
                    noteLbl->mouseDown (click);
                    noteTrigger->mouseDown (click);
                    noteLbl->mouseUp (click);
                    require (! noteTrigger->isBeingEdited(), "P0-1: Single left-click on NOTE child label must NOT open inline TextEditor");
                    noteTrigger->mouseUp (click);
                }
                // Find the launched NotePickerPopover inside rootCanvas's CallOutBox and click LISTEN!
                sliderui::NotePickerPopover* livePicker = nullptr;
                juce::TextButton* listenBtn = nullptr;
                std::function<void (juce::Component&)> findPop = [&] (juce::Component& c) {
                    if (auto* np = dynamic_cast<sliderui::NotePickerPopover*> (&c)) livePicker = np;
                    if (livePicker != nullptr)
                        if (auto* tb = dynamic_cast<juce::TextButton*> (&c); tb && tb->getButtonText() == "LISTEN")
                            listenBtn = tb;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findPop (*c.getChildComponent (i));
                };
                findPop (*ed);
                require (livePicker != nullptr && listenBtn != nullptr, "P0-1: Real CallOutBox NotePickerPopover failed to open");
                listenBtn->onClick();
                require (proc->isNotePickerCaptureArmed(), "P0-1: LISTEN button did not arm processor capture");
                // Destroy editor first -> must synchronously disarm capture & detach popover!
                ed.reset();
                require (! proc->isNotePickerCaptureArmed(), "P0-1: Destroying editor must synchronously cancel LISTEN capture");
                // Destroy processor BEFORE CallOutBox async deletion runs, then pump the real JUCE message loop!
                proc.reset();
                juce::Timer::callAfterDelay (40, [] { juce::MessageManager::getInstance()->stopDispatchLoop(); });
                juce::MessageManager::getInstance()->runDispatchLoop();
            }

            // P0-2: Undoing NotePicker selection MUST only revert midiNote, preserving subsequent GATE edits;
            // clicking the already-selected note must NOT create a no-op Undo item or wipe Redo history!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                ed->setSize (1122, 804);
                auto picker = ed->createNotePickerForTrack (0);
                picker->selectNoteFromUi (38, false);
                require (proc->snapshot()->sequence.tracks[0].midiNote == 38, "P0-2: Failed setting note 38");
                // Mutate GATE independently on Track 0 (1/8 = 144 ticks).
                SliderRhythmMidiProcessor::StateOp gateOp;
                gateOp.kind = SliderRhythmMidiProcessor::OpKind::setGateTicks;
                gateOp.track = 0;
                gateOp.darg = 144.0;
                proc->applyUiOp (gateOp);
                require (std::abs (proc->snapshot()->sequence.tracks[0].gateTicks - 144.0) < 1e-6, "P0-2: Gate not applied");
                require (proc->undo(), "P0-2: Undo failed");
                require (proc->snapshot()->sequence.tracks[0].midiNote == 36, "P0-2: Undo did not revert note to 36");
                require (std::abs (proc->snapshot()->sequence.tracks[0].gateTicks - 144.0) < 1e-6,
                         "P0-2: Undoing NotePicker selection wiped subsequent GATE change!");
                require (proc->canRedo(), "P0-2: Expected redo available");
                // Clicking already-selected note 36 must NOT wipe redoStack!
                picker->selectNoteFromUi (36, false);
                require (proc->canRedo(), "P0-2: Clicking already-selected note wiped Redo history!");
            }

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

            // P1-6, P1-7, P2-6, P3-1: Double-click C2 (48) on 2-octave keyboard stays 48 (not 72!),
            // live channel/velocity update in open NotePicker, theme refresh, and per-editor isolation!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                TestPlayHead head;
                head.playing = false;
                proc->setPlayHead (&head);
                proc->prepareToPlay (48000.0, 256);
                std::unique_ptr<SliderRhythmMidiEditor> edA (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                std::unique_ptr<SliderRhythmMidiEditor> edB (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                edA->setSize (1122, 804);
                edB->setSize (1122, 804);

                auto pickerA = edA->createNotePickerForTrack (0);
                pickerA->resized();
                pickerA->setMode (sliderui::NotePickerPopover::Mode::keyboard);
                require (pickerA->getKeyboardStartNote() == 36, "P1-6 setup expected keyboard start at C1 (36)");
                // Double-click C2 (offset 12 -> MIDI 48) in keyboard view!
                const auto c2Pt = pickerA->keyboardRectForOffset (12).getCentre();
                const auto src = juce::Desktop::getInstance().getMainMouseSource();
                bool closedByDoubleClick = false;
                pickerA->onRequestClose = [&] { closedByDoubleClick = true; };
                juce::MouseEvent click1 (src, c2Pt, juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                         pickerA.get(), pickerA.get(), juce::Time::getCurrentTime(), c2Pt, juce::Time::getCurrentTime(), 1, false);
                juce::MouseEvent click2 (src, c2Pt, juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                         pickerA.get(), pickerA.get(), juce::Time::getCurrentTime(), c2Pt, juce::Time::getCurrentTime(), 2, false);
                pickerA->mouseDown (click1);
                pickerA->mouseUp (click1);
                pickerA->mouseDown (click2);
                pickerA->mouseDoubleClick (click2);
                pickerA->mouseUp (click2);
                require (closedByDoubleClick && pickerA->getSelectedNote() == 48
                         && proc->snapshot()->sequence.tracks[0].midiNote == 48
                         && pickerA->getKeyboardStartNote() == 36,
                         "P1-6: Double-clicking C2 (48) on keyboard shifted range / selected wrong note!");

                // P3-1: Editor B must remain at default 4x4 PADS despite Editor A switching to KEYBOARD!
                auto pickerB = edB->createNotePickerForTrack (0);
                require (pickerB->getMode() == sliderui::NotePickerPopover::Mode::pads,
                         "P3-1: NotePicker mode leaked across sibling editor instances!");

                // P1-7: Mutate Track 0 to CH11 & velocity 64 while pickerA is open -> audition uses live CH11/64!
                proc->edit ([] (auto& s) {
                    s.sequence.tracks[0].midiChannel = 11;
                    s.sequence.tracks[0].velocity = 64;
                });
                juce::AudioBuffer<float> audio (0, 256);
                // Drain any prior audition from double-click.
                for (int i = 0; i < 30; ++i) { juce::MidiBuffer drain; proc->processBlock (audio, drain); }
                pickerA->selectNoteFromUi (40, true, true);
                juce::MidiBuffer audBuf;
                proc->processBlock (audio, audBuf);
                bool sawLiveCh11Vel64 = false;
                for (const auto e : audBuf) {
                    const auto m = e.getMessage();
                    if (m.isNoteOn() && m.getChannel() == 11 && m.getNoteNumber() == 40 && m.getVelocity() == 64)
                        sawLiveCh11Vel64 = true;
                }
                require (sawLiveCh11Vel64, "P1-7: Open NotePicker auditioned stale channel/velocity instead of live track state!");
            }

            // P1-8, P2-1, P2-2, P2-3, P2-4, P2-5, P2-7:
            // Pinned drag slot under fader automation, MIDI Learn grid guard, engine-matched StepGrid,
            // 64-step triplet 6-row non-clipping, GATE 1/8 parse, LinearBarVertical Shift relative drag,
            // and MidiMapPanel preserving UNBIND buttons across unrelated refreshes!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                ed->setSize (1122, 804);

                // P2-4 & P2-5: Verify GATE bidirectional parse ("1/8" -> index 5) and setSliderSnapsToMousePosition(false).
                juce::Slider* gateSlider = nullptr;
                juce::Slider* noteSlider = nullptr;
                sliderui::StepGrid* t0Grid = nullptr;
                juce::TextButton* learnBtn = nullptr;
                std::function<void (juce::Component&)> findUi = [&] (juce::Component& c) {
                    if (auto* s = dynamic_cast<juce::Slider*> (&c)) {
                        if (gateSlider == nullptr && s->getTooltip().startsWith ("Generated note gate")) gateSlider = s;
                        if (noteSlider == nullptr && s->getTooltip().startsWith ("Track MIDI Note")) noteSlider = s;
                    }
                    if (t0Grid == nullptr)
                        if (auto* g = dynamic_cast<sliderui::StepGrid*> (&c)) t0Grid = g;
                    if (learnBtn == nullptr)
                        if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getButtonText() == "LEARN") learnBtn = b;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findUi (*c.getChildComponent (i));
                };
                findUi (*ed);
                require (gateSlider && noteSlider && t0Grid && learnBtn, "P2 UI lookup failed");
                require (std::lround (gateSlider->getValueFromText ("1/8")) == 5,
                         "P2-4: Typing '1/8' into GATE did not resolve to index 5 (1/8)!");
                const double prevGate = gateSlider->getValue();
                require (std::abs (gateSlider->getValueFromText ("invalid") - prevGate) < 1e-6,
                         "P2-4: Invalid text in GATE did not preserve current value!");
                require (! noteSlider->getSliderSnapsToMousePosition() && ! gateSlider->getSliderSnapsToMousePosition(),
                         "P2-5: LinearBarVertical numeric boxes must disable snap-to-mouse so Shift fine drag works!");

                // Sol Live Bug #1 regression: opening NOTE text editor auto-selects all text so typing replaces cleanly!
                noteSlider->showTextBox();
                juce::TextEditor* noteTe = nullptr;
                std::function<void (juce::Component&)> findTe = [&] (juce::Component& c) {
                    if (auto* te = dynamic_cast<juce::TextEditor*> (&c)) noteTe = te;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findTe (*c.getChildComponent (i));
                };
                findTe (*noteSlider);
                require (noteTe != nullptr && noteTe->getHighlightedText() == noteTe->getText() && noteTe->getText().isNotEmpty(),
                         "AlignedSliderLabel must select all text when editor opens");
                noteSlider->hideTextBox (true);

                // P2-1: MIDI Learn picking mode must block clicking & Space-toggling StepGrid!
                const bool s0Before = proc->snapshot()->sequence.tracks[0].patterns[3].steps[0];
                learnBtn->onClick();
                const auto p0Pt = t0Grid->padRect (0).getCentre();
                const auto src = juce::Desktop::getInstance().getMainMouseSource();
                juce::MouseEvent down0 (src, p0Pt, juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                        t0Grid, t0Grid, juce::Time::getCurrentTime(), p0Pt, juce::Time::getCurrentTime(), 1, false);
                t0Grid->mouseDown (down0);
                t0Grid->mouseUp (down0);
                t0Grid->keyPressed (juce::KeyPress (juce::KeyPress::spaceKey));
                require (proc->snapshot()->sequence.tracks[0].patterns[3].steps[0] == s0Before,
                         "P2-1: MIDI Learn picking mode still allowed flipping StepGrid step!");
                learnBtn->onClick(); // exit LEARN

                // P1-8: Start drag-painting on S04, switch Track 0 slot to S05 mid-drag, drag to step 1, release ->
                // ONLY S04 is modified, S05 is untouched, and Undo restores S04 cleanly!
                const bool s4Step0Before = proc->snapshot()->sequence.tracks[0].patterns[3].steps[0];
                const bool s4Step1Before = proc->snapshot()->sequence.tracks[0].patterns[3].steps[1];
                const bool s5Step1Before = proc->snapshot()->sequence.tracks[0].patterns[4].steps[1];
                t0Grid->mouseDown (down0);
                // Simulate fader automation jumping Track 0 from S04 to S05 mid-drag!
                proc->edit ([] (auto& s) { s.sequence.tracks[0].slot = 5; s.sequence.tracks[0].lastPatternSlot = 5; });
                ed->setFocusedTrackIndex (0); // force strip refresh mid-drag
                const auto p1Pt = t0Grid->padRect (1).getCentre();
                juce::MouseEvent drag1 (src, p1Pt, juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                        t0Grid, t0Grid, juce::Time::getCurrentTime(), p0Pt, juce::Time::getCurrentTime(), 1, false);
                t0Grid->mouseDrag (drag1);
                t0Grid->mouseUp (drag1);
                require (proc->snapshot()->sequence.tracks[0].patterns[4].steps[1] == s5Step1Before,
                         "P1-8: Mid-drag fader automation caused step drag to write into S05!");
                require (proc->snapshot()->sequence.tracks[0].patterns[3].steps[0] == ! s4Step0Before
                         && proc->snapshot()->sequence.tracks[0].patterns[3].steps[1] == ! s4Step0Before,
                         "P1-8: Pinned S04 did not receive full drag stroke");
                require (proc->undo()
                         && proc->snapshot()->sequence.tracks[0].patterns[3].steps[0] == s4Step0Before
                         && proc->snapshot()->sequence.tracks[0].patterns[3].steps[1] == s4Step1Before,
                         "P1-8: Undo after mid-drag slot change did not restore pinned S04!");

                // P2-2 & P2-3: StepGrid engine parity (DENSITY thinning, -> LOOP expansion, ROLL phase)
                // AND 64-step triplet 6-row grid strictly inside 68px compact height!
                sliderui::StepGrid testGrid;
                testGrid.setBounds (0, 0, 204, 68);
                auto tr = sliderseq::makeDefaultState().tracks[0];
                tr.patterns[3].grid = 64;
                tr.patterns[3].subdivision = 12; // 6 rows x 12 cols
                tr.patterns[3].length = 64;
                testGrid.setPatternData (tr, 3, -1, true, slidertheme::ThemePalette::dark(), 1.0f);
                require (testGrid.getRows() == 6 && testGrid.padRect (63).getBottom() <= 68.0f,
                         "P2-3: 64-step triplet 6-row grid clipped past compact 68px bottom!");

                // DENSITY- = 100%: step 0 thinned and !fires!
                tr = sliderseq::makeDefaultState().tracks[0];
                sliderseq::applyMacroZonePreset (tr, sliderseq::MacroZonePreset::densityDn);
                tr.macroValue = 100;
                testGrid.setPatternData (tr, 3, -1, true, slidertheme::ThemePalette::dark(), 1.0f);
                require (testGrid.isStepInActiveLoop (0) && testGrid.isStepThinned (0) && ! testGrid.isStepFiring (0),
                         "P2-2: DENSITY- thinning mismatch between StepGrid and SequencerEngine!");

                // -> LOOP expanding beyond LEN (LEN=4, macro -> LOOP sets loopStepsOverride=12): step 8 is in active loop!
                tr = sliderseq::makeDefaultState().tracks[0];
                tr.patterns[3].length = 4;
                tr.macroZoneCount = 1;
                tr.macroZones[0] = { 0, 100, sliderseq::MacroTarget::loopSteps, 12 };
                tr.macroValue = 100;
                testGrid.setPatternData (tr, 3, -1, true, slidertheme::ThemePalette::dark(), 1.0f);
                require (testGrid.isStepInActiveLoop (8),
                         "P2-2: Macro -> LOOP expansion past LEN must show expanded steps as active!");

                // P2-7: MidiMapPanel preserves existing UNBIND TextButton instance across unrelated parameter refreshes!
                proc->edit ([] (auto& s) {
                    s.bindings[0][SliderRhythmMidiProcessor::velocity] = {
                        1, 20, SliderRhythmMidiProcessor::BindingKind::cc,
                        SliderRhythmMidiProcessor::TriggerMode::toggle, false
                    };
                });
                slidertheme::ThemeLookAndFeel baseLnf; // Also proves standalone pluggability without StudioLookAndFeel!
                sliderui::MidiMapPanel mapPanel (*proc, baseLnf);
                mapPanel.setSize (520, 340);
                mapPanel.refreshFromProcessor();
                auto findUnbind = [&] () -> juce::TextButton* {
                    juce::TextButton* res = nullptr;
                    std::function<void (juce::Component&)> w = [&] (juce::Component& c) {
                        if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getButtonText() == "UNBIND") res = b;
                        for (int i = 0; i < c.getNumChildComponents(); ++i) w (*c.getChildComponent (i));
                    };
                    w (mapPanel);
                    return res;
                };
                auto* unbindBefore = findUnbind();
                require (unbindBefore != nullptr, "P2-7: Missing UNBIND button");
                proc->edit ([] (auto& s) { s.sequence.tracks[0].velocity = 87; });
                mapPanel.refreshFromProcessor();
                require (findUnbind() == unbindBefore,
                         "P2-7: Unrelated parameter refresh destroyed & recreated MidiMapPanel UNBIND button mid-click!");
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

            // Zero Keyboard Capture (DAW Spacebar passthrough) + Multi-Zone Macro Editor Popover + Drag-to-Bind + MappingPresets!
            {
                auto proc = std::make_unique<SliderRhythmMidiProcessor>();
                std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                ed->setVisible (true);
                ed->setSize (1122, 804);

                // Every component in the editor tree (excluding active TextEditors) must decline keyboard focus and never eat Spacebar!
                std::function<void (juce::Component&)> assertNoKeyboardCapture = [&] (juce::Component& c) {
                    if (dynamic_cast<juce::TextEditor*> (&c) == nullptr) {
                        require (! c.getWantsKeyboardFocus(),
                                 "Component unexpectedly wants keyboard focus (risks stealing DAW Spacebar)!");
                    }
                    for (int i = 0; i < c.getNumChildComponents(); ++i)
                        assertNoKeyboardCapture (*c.getChildComponent (i));
                };
                assertNoKeyboardCapture (*ed);
                require (! ed->keyPressed (juce::KeyPress (juce::KeyPress::spaceKey)),
                         "Editor must NOT consume Spacebar keyPressed!");

                // Clicking EDIT MACRO opens non-modal MacroEditorPopover inside RootCanvas with zero keyboard focus!
                juce::TextButton* editMacroBtn = nullptr;
                std::function<void (juce::Component&)> findEditMacro = [&] (juce::Component& c) {
                    if (editMacroBtn == nullptr)
                        if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getButtonText().startsWith ("EDIT MACRO"))
                            editMacroBtn = b;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findEditMacro (*c.getChildComponent (i));
                };
                findEditMacro (*ed);
                require (editMacroBtn != nullptr, "Missing EDIT MACRO button on Track 0");
                editMacroBtn->onClick();

                sliderui::MacroEditorPopover* macroPop = nullptr;
                juce::TextButton* addZoneBtn = nullptr;
                std::function<void (juce::Component&)> findMacroPop = [&] (juce::Component& c) {
                    if (auto* mp = dynamic_cast<sliderui::MacroEditorPopover*> (&c)) macroPop = mp;
                    if (macroPop != nullptr)
                        if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getButtonText().startsWith ("+ ADD ZONE"))
                            addZoneBtn = b;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findMacroPop (*c.getChildComponent (i));
                };
                findMacroPop (*ed);
                require (macroPop != nullptr && addZoneBtn != nullptr, "EDIT MACRO did not open MacroEditorPopover");
                require (! juce::ModalComponentManager::getInstance()->isModal (macroPop),
                         "MacroEditorPopover must be non-modal so Spacebar passes to DAW and drag-to-bind reaches TrackStrip!");
                assertNoKeyboardCapture (*ed);

                // Click + ADD ZONE 7 times -> caps cleanly at 8 zones!
                for (int k = 0; k < 10; ++k) addZoneBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].macroZoneCount == sliderseq::maxMacroZones,
                         "+ ADD ZONE must grow up to exactly 8 zones");

                // Simulate drag-and-drop binding from Track 0 Macro onto Track 0 VEL knob via DragAndDropTarget!
                juce::DragAndDropTarget* stripTarget = nullptr;
                juce::Component* stripComp = nullptr;
                juce::Slider* velKnob = nullptr;
                std::function<void (juce::Component&)> findStripAndVel = [&] (juce::Component& c) {
                    if (stripTarget == nullptr) {
                        if (auto* d = dynamic_cast<juce::DragAndDropTarget*> (&c)) {
                            stripTarget = d;
                            stripComp = &c;
                        }
                    }
                    if (velKnob == nullptr && stripComp != nullptr && stripComp->isParentOf (&c)) {
                        if (auto* sl = dynamic_cast<juce::Slider*> (&c); sl && sl->getTooltip().startsWith ("Track Velocity"))
                            velKnob = sl;
                    }
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findStripAndVel (*c.getChildComponent (i));
                };
                findStripAndVel (*ed);
                require (stripTarget != nullptr && stripComp != nullptr && velKnob != nullptr,
                         "TrackStrip DragAndDropTarget or VEL knob missing");
                const auto velCentre = stripComp->getLocalArea (velKnob, velKnob->getLocalBounds()).getCentre();
                juce::DragAndDropTarget::SourceDetails dropOnZ2 (
                    sliderui::MacroDragBadge::makeDragPayload (0, 1), stripComp, velCentre);
                require (stripTarget->isInterestedInDragSource (dropOnZ2), "TrackStrip rejected own-track Macro drag");
                stripTarget->itemDropped (dropOnZ2);
                require (proc->snapshot()->sequence.tracks[0].macroZones[1].target == sliderseq::MacroTarget::velocity,
                         "Dropping Macro Z2 onto VEL knob did not bind Zone 2 to VEL!");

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

                // Verify MACRO row sits directly ABOVE Hero 3-Zone Fader on Track 0, and dot-matrix SlotDisplay is sole Slot Map trigger!
                sliderui::ControlSlider* macroKnob = nullptr;
                sliderui::ControlSlider* slotFader = nullptr;
                sliderui::ControlSlider* velDial = nullptr;
                juce::Button* slotDispBtn = nullptr;
                std::function<void (juce::Component&)> findMacroAndFader = [&] (juce::Component& c) {
                    if (stripComp != nullptr && stripComp->isParentOf (&c)) {
                        if (auto* sl = dynamic_cast<sliderui::ControlSlider*> (&c)) {
                            if (macroKnob == nullptr && sl->getTooltip().startsWith ("Per-track Unipolar Performance Macro")) macroKnob = sl;
                            if (slotFader == nullptr && sl->getTooltip().startsWith ("Pattern Slot Fader")) slotFader = sl;
                            if (velDial == nullptr && sl->getTooltip().startsWith ("Track Velocity")) velDial = sl;
                        }
                        if (slotDispBtn == nullptr)
                            if (auto* b = dynamic_cast<juce::Button*> (&c); b && b->getTooltip().contains ("Slot Map"))
                                slotDispBtn = b;
                    }
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findMacroAndFader (*c.getChildComponent (i));
                };
                findMacroAndFader (*ed);
                require (macroKnob != nullptr && slotFader != nullptr && velDial != nullptr && slotDispBtn != nullptr,
                         "Missing MACRO knob, Slot fader, Velocity knob, or Dot-Matrix Slot Map trigger");
                require (macroKnob->getBottom() < slotFader->getY(),
                         "MACRO row must be positioned ABOVE the Hero 3-Zone Fader bay");

                // Clicking dot-matrix Slot Display opens non-modal fader-ordered SlotMapPopover (TOP -> S12..S01 -> 0)!
                slotDispBtn->onClick();
                sliderui::SlotMapPopover* slotPop = nullptr;
                std::function<void (juce::Component&)> findSlotPop = [&] (juce::Component& c) {
                    if (auto* sp = dynamic_cast<sliderui::SlotMapPopover*> (&c)) slotPop = sp;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findSlotPop (*c.getChildComponent (i));
                };
                findSlotPop (*ed);
                require (slotPop != nullptr, "Clicking dot-matrix Slot Display did not open SlotMapPopover");
                require (! juce::ModalComponentManager::getInstance()->isModal (slotPop),
                         "SlotMapPopover must be non-modal so Spacebar passes to DAW");
                assertNoKeyboardCapture (*ed);

                // Verify fader-direction ordering (TOP -> S12 -> ... -> S01 -> 0), end-zone toggle, step, reorder, CLR, delete & add!
                juce::TextButton* s01Btn = nullptr;
                juce::TextButton* s12Btn = nullptr;
                juce::TextButton* topToggleBtn = nullptr;
                juce::TextButton* s01NextBeatBtn = nullptr;
                juce::TextButton* s01MoveUpBtn = nullptr;
                juce::TextButton* s01ClrBtn = nullptr;
                juce::TextButton* s01DelBtn = nullptr;
                juce::TextButton* addSlotBtn = nullptr;
                std::function<void (juce::Component&)> findSlotControls = [&] (juce::Component& c) {
                    if (auto* b = dynamic_cast<juce::TextButton*> (&c)) {
                        if (b->getButtonText() == "S01") s01Btn = b;
                        if (b->getButtonText() == "S12") s12Btn = b;
                        if (b->getTooltip().startsWith ("Enable or disable the TOP")) topToggleBtn = b;
                        if (b->getTooltip().startsWith ("Clear all steps in Slot 1 ")) s01ClrBtn = b;
                        if (b->getTooltip().startsWith ("Delete Slot 1 ")) s01DelBtn = b;
                        if (b->getButtonText().startsWith ("+ ADD SLOT")) addSlotBtn = b;
                    }
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findSlotControls (*c.getChildComponent (i));
                };
                findSlotControls (*slotPop);
                require (s01Btn != nullptr && s12Btn != nullptr && topToggleBtn != nullptr
                         && s01ClrBtn != nullptr && s01DelBtn != nullptr && addSlotBtn != nullptr,
                         "SlotMapPopover missing expected fader-ordered controls");
                const auto s12InPop = slotPop->getLocalArea (s12Btn, s12Btn->getLocalBounds());
                const auto s01InPop = slotPop->getLocalArea (s01Btn, s01Btn->getLocalBounds());
                const auto topInPop = slotPop->getLocalArea (topToggleBtn, topToggleBtn->getLocalBounds());
                require (topInPop.getY() < s12InPop.getY() && s12InPop.getY() < s01InPop.getY(),
                         "SlotMapPopover must order TOP above S12 above S01 (exact fader direction)");

                // Find S01's own row buttons for Next Beat and Move Up (toward S02)
                if (auto* s01Row = s01Btn->getParentComponent()) {
                    for (int i = 0; i < s01Row->getNumChildComponents(); ++i) {
                        if (auto* b = dynamic_cast<juce::TextButton*> (s01Row->getChildComponent (i))) {
                            if (b->getTooltip().startsWith ("Next beat")) s01NextBeatBtn = b;
                            if (b->getTooltip().startsWith ("Move slot higher")) s01MoveUpBtn = b;
                        }
                    }
                }
                require (s01NextBeatBtn != nullptr && s01MoveUpBtn != nullptr,
                         "SlotMapPopover S01 row missing vector Next Beat or Move Up controls");

                // Toggle TOP end-zone OFF and back ON
                topToggleBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].topMode == sliderseq::EndZoneMode::off,
                         "SlotMapPopover TOP enable toggle did not disable TOP end-zone");
                topToggleBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].topMode == sliderseq::EndZoneMode::thru,
                         "SlotMapPopover TOP enable toggle did not re-enable TOP THRU");

                s01Btn->onClick();
                require (proc->snapshot()->sequence.tracks[0].slot == 1,
                         "SlotMapPopover S01 click did not move fader to Slot 1");
                const auto s01BeforeStep = proc->snapshot()->sequence.tracks[0].patterns[0].name;
                s01NextBeatBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].patterns[0].name != s01BeforeStep,
                         "SlotMapPopover next-beat chevron did not advance S01 beat");
                const auto s01NameBeforeSwap = proc->snapshot()->sequence.tracks[0].patterns[0].name;
                const auto s02NameBeforeSwap = proc->snapshot()->sequence.tracks[0].patterns[1].name;
                s01MoveUpBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].patterns[0].name == s02NameBeforeSwap
                         && proc->snapshot()->sequence.tracks[0].patterns[1].name == s01NameBeforeSwap,
                         "SlotMapPopover Move Up arrow did not swap S01 and S02");

                // CLR sets steps empty AND name == "Empty"; Delete reduces activeZones 12->11 (undoable); +ADD SLOT restores 12!
                s01ClrBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].patterns[0].name == "Empty",
                         "SlotMapPopover CLR must mark cleared slot name as Empty");
                s01DelBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].activeZones == 11,
                         "SlotMapPopover delete trash did not reduce activeZones 12 -> 11");
                require (proc->undo() && proc->snapshot()->sequence.tracks[0].activeZones == 12,
                         "Undo after deleting slot did not restore activeZones == 12");
                s01DelBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].activeZones == 11, "Expected 11 zones before +ADD SLOT");
                addSlotBtn->onClick();
                require (proc->snapshot()->sequence.tracks[0].activeZones == 12,
                         "SlotMapPopover + ADD SLOT did not increment activeZones back to 12");
                slotDispBtn->onClick(); // Toggle close

                // Top-level OTHER: THRU / OTHER: MUTE and BYPASS buttons on Row 2 header!
                juce::TextButton* otherBtn = nullptr;
                juce::TextButton* bypassBtn = nullptr;
                std::function<void (juce::Component&)> findHeaderToggles = [&] (juce::Component& c) {
                    if (auto* b = dynamic_cast<juce::TextButton*> (&c)) {
                        if (b->getButtonText().startsWith ("OTHER:")) otherBtn = b;
                        if (b->getButtonText() == "BYPASS") bypassBtn = b;
                    }
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findHeaderToggles (*c.getChildComponent (i));
                };
                findHeaderToggles (*ed);
                require (otherBtn != nullptr && bypassBtn != nullptr, "Missing top-level OTHER or BYPASS header buttons");
                require (proc->snapshot()->sequence.unmappedMode == sliderseq::UnmappedRouteMode::thru, "Default unmappedMode must be THRU");
                otherBtn->onClick();
                require (proc->snapshot()->sequence.unmappedMode == sliderseq::UnmappedRouteMode::block,
                         "Top-level OTHER button did not toggle unmappedMode to BLOCK/MUTE");
                otherBtn->onClick();
                require (proc->snapshot()->sequence.unmappedMode == sliderseq::UnmappedRouteMode::thru,
                         "Second click on OTHER button did not restore unmappedMode to THRU");
                bypassBtn->onClick();
                require (proc->snapshot()->playbackMode == sliderseq::PlaybackMode::thru,
                         "Top-level BYPASS button did not activate bypass");
                bypassBtn->onClick();
                require (proc->snapshot()->playbackMode == sliderseq::PlaybackMode::gen,
                         "Second click on BYPASS button did not restore active mode");

                // Stage-2 LEARN banner click-to-cancel: arm T1 Velocity, click RootCanvas banner area -> must disarm immediately!
                {
                    proc->armMidiLearn (0, SliderRhythmMidiProcessor::velocity);
                    require (proc->getLearnTarget() >= 0, "Expected Stage-2 LEARN armed");
                    auto* rootComp = ed->getChildComponent (0);
                    require (rootComp != nullptr, "Missing RootCanvas child");
                    const auto bannerPt = juce::Point<float> (static_cast<float> (rootComp->getWidth()) * 0.5f, 18.0f);
                    const auto src = juce::Desktop::getInstance().getMainMouseSource();
                    juce::MouseEvent bannerClick (src, bannerPt, juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                                  rootComp, rootComp, juce::Time::getCurrentTime(), bannerPt, juce::Time::getCurrentTime(), 1, false);
                    rootComp->mouseDown (bannerClick);
                    require (proc->getLearnTarget() == -1, "Clicking LEARN banner must cancel armed Stage-2 MIDI Learn");
                }

                // Trackpad-native wheel engine verification (discrete detent accumulator + inertial ignore + physical mouse + continuous accel)!
                {
                    uiprefs::Settings wheelPrefs;
                    wheelPrefs.verticalWheelControls = true;
                    uiprefs::save (wheelPrefs);
                    std::unique_ptr<SliderRhythmMidiEditor> wEd (dynamic_cast<SliderRhythmMidiEditor*> (proc->createEditor()));
                    wEd->setSize (1122, 804);
                    sliderui::ControlSlider* wSlot = nullptr;
                    sliderui::ControlSlider* wVel = nullptr;
                    std::function<void (juce::Component&)> findSliders = [&] (juce::Component& c) {
                        if (auto* sl = dynamic_cast<sliderui::ControlSlider*> (&c)) {
                            if (wSlot == nullptr && sl->getTooltip().startsWith ("Pattern Slot Fader")) wSlot = sl;
                            if (wVel == nullptr && sl->getTooltip().startsWith ("Track Velocity")) wVel = sl;
                        }
                        for (int i = 0; i < c.getNumChildComponents(); ++i) findSliders (*c.getChildComponent (i));
                    };
                    findSliders (*wEd);
                    require (wSlot != nullptr && wVel != nullptr, "Missing wheel test sliders");
                    const auto src = juce::Desktop::getInstance().getMainMouseSource();
                    const auto sPt = wSlot->getLocalBounds().toFloat().getCentre();
                    juce::MouseEvent sEv (src, sPt, juce::ModifierKeys {}, 0, 0, 0, 0, 0, wSlot, wSlot,
                                          juce::Time::getCurrentTime(), sPt, juce::Time::getCurrentTime(), 1, false);
                    wSlot->setValue (4.0, juce::dontSendNotification);
                    // 10 tiny 0.01 trackpad events (total 0.10 < 0.115 threshold) must NOT jump 10 slots!
                    juce::MouseWheelDetails tinySmooth { 0.0f, 0.01f, false, true, false };
                    for (int i = 0; i < 10; ++i) wSlot->mouseWheelMove (sEv, tinySmooth);
                    require (std::lround (wSlot->getValue()) == 4,
                             "Trackpad smooth sub-threshold events must not jump discrete slot fader");
                    // Crossing threshold (another 8 * 0.01 -> total 0.18 >= 0.115) advances by exactly +1 slot!
                    for (int i = 0; i < 8; ++i) wSlot->mouseWheelMove (sEv, tinySmooth);
                    require (std::lround (wSlot->getValue()) == 5,
                             "Trackpad smooth scroll crossing detent threshold must step +1 slot cleanly");
                    // Inertial coasting tail must be ignored completely!
                    juce::MouseWheelDetails inertial { 0.0f, 0.50f, false, true, true };
                    wSlot->mouseWheelMove (sEv, inertial);
                    require (std::lround (wSlot->getValue()) == 5,
                             "Trackpad inertial coasting event must produce zero slot change");
                    // Physical mouse wheel (isSmooth = false) steps exact 1 slot per notch!
                    juce::MouseWheelDetails mouseNotch { 0.0f, 0.25f, false, false, false };
                    wSlot->mouseWheelMove (sEv, mouseNotch);
                    require (std::lround (wSlot->getValue()) == 6,
                             "Physical notched mouse wheel must advance discrete slot fader by exactly 1");

                    // Continuous knob velocity acceleration check (fast swipe moves more than Shift fine mode)
                    const auto vPt = wVel->getLocalBounds().toFloat().getCentre();
                    juce::MouseEvent vEv (src, vPt, juce::ModifierKeys {}, 0, 0, 0, 0, 0, wVel, wVel,
                                          juce::Time::getCurrentTime(), vPt, juce::Time::getCurrentTime(), 1, false);
                    juce::MouseEvent vEvShift (src, vPt, juce::ModifierKeys::shiftModifier, 0, 0, 0, 0, 0, wVel, wVel,
                                               juce::Time::getCurrentTime(), vPt, juce::Time::getCurrentTime(), 1, false);
                    wVel->setValue (50.0, juce::dontSendNotification);
                    juce::MouseWheelDetails fastSmooth { 0.0f, 0.12f, false, true, false };
                    wVel->mouseWheelMove (vEv, fastSmooth);
                    const double fastGain = wVel->getValue() - 50.0;
                    wVel->setValue (50.0, juce::dontSendNotification);
                    wVel->mouseWheelMove (vEvShift, fastSmooth);
                    const double shiftGain = wVel->getValue() - 50.0;
                    require (fastGain > shiftGain && shiftGain >= 0.0,
                             "Trackpad continuous knob normal swipe must move faster than Shift fine-tune");
                    uiprefs::save (uiprefs::Settings {});
                }

                // Pluggable ThemeLookAndFeel standalone check: all popovers construct cleanly WITHOUT StudioLookAndFeel!
                slidertheme::ThemeLookAndFeel bareTheme;
                const auto factoryBanks = trackpresets::factoryBanks();
                sliderui::NotePickerPopover bareNote (*proc, bareTheme, 0);
                sliderui::MacroEditorPopover bareMacro (*proc, bareTheme, 0);
                sliderui::SlotMapPopover bareSlot (*proc, bareTheme, 0, factoryBanks);
                require (bareNote.getWidth() > 0 && bareMacro.getWidth() > 0 && bareSlot.getWidth() > 0,
                         "Popovers must instantiate cleanly with bare ThemeLookAndFeel (zero skin coupling)");
            }
        }
    }
}


// Run before editor/UI activity so process-global malloc statistics cannot include deferred UI work.
static void runRtAllocationRegressionTest() {
    auto proc = std::make_unique<SliderRhythmMidiProcessor>();
    TestPlayHead head;
    head.bpm = 120.0;
    head.playing = true;
    head.ppq = 0.0;
    proc->setPlayHead (&head);
    proc->prepareToPlay (48000.0, 64);
    juce::AudioBuffer<float> audio (0, 64);

    // Let JUCE's background TimerThread finish its one-time thread startup (CallTimersMessage) and first 30 Hz post
    // (MessageQueue::messages initial capacity), after which TimerThread parks inside its 300 ms wait without pumping Cocoa/GCD.
    std::this_thread::sleep_for (std::chrono::milliseconds (50));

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
    if (afterStats.blocks_in_use != beforeStats.blocks_in_use || afterStats.size_in_use != beforeStats.size_in_use)
        std::cerr << "M2 malloc stats: blocks " << beforeStats.blocks_in_use << " -> " << afterStats.blocks_in_use
                  << ", bytes " << beforeStats.size_in_use << " -> " << afterStats.size_in_use
                  << ", callback operator new " << gAllocationCount << std::endl;
    require (afterStats.blocks_in_use == beforeStats.blocks_in_use
             && afterStats.size_in_use == beforeStats.size_in_use,
             "M2: processBlock performed malloc/realloc across 64 fresh empty + 128 reused MidiBuffers");
#endif
    require (gAllocationCount == 0, "M2: processBlock called operator new across 64 fresh empty + 128 reused MidiBuffers");
    for (int i = 0; i < 64; ++i)
        require (freshEmptyBuffers[static_cast<size_t> (i)].getNumEvents() > 0,
                 "M2: Expected generated note output in every swapped buffer");
}

#include "AuditV3Tests.h"
