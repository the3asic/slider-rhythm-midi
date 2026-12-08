#pragma once

// Comprehensive Swarm 1-8 regression suite + v1.0 145-Parameter Freeze Contract.
// Included at the bottom of tests/MidiLearnTests.cpp so it shares require(), sendCC(), TestPlayHead, and trackMidiBalance().

static void runAuditV3RegressionTests() {
    // 1. P0 Long SysEx guard (> kMaxSafeMidiMessageBytes = 16384): safely rejected without stalling or leaking in
    // Active, ALL THRU, and Bypass, while valid <= 16384-byte SysEx & surrounding notes pass intact.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.playing = false;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 256);

        // Keep test packet <= 65520 so JUCE's own test-harness MidiBuffer::addEvent doesn't wrap uint16 before processBlock.
        std::vector<uint8_t> oversizeSysex (24000u, 0x01u);
        oversizeSysex.front() = 0xf0u;
        oversizeSysex.back() = 0xf7u;
        std::vector<uint8_t> safeSysex (2048u, 0x02u);
        safeSysex.front() = 0xf0u;
        safeSysex.back() = 0xf7u;
        juce::AudioBuffer<float> audio (0, 256);

        for (int pass = 0; pass < 3; ++pass) {
            if (pass == 1) p->edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::thru; });
            else if (pass == 2) p->edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::gen; });
            juce::MidiBuffer midi;
            midi.addEvent (oversizeSysex.data(), static_cast<int> (oversizeSysex.size()), 0);
            midi.addEvent (safeSysex.data(), static_cast<int> (safeSysex.size()), 5);
            midi.addEvent (juce::MidiMessage::noteOn (1, 55, static_cast<juce::uint8> (100)), 10);
            midi.addEvent (juce::MidiMessage::noteOff (1, 55), 20);
            const auto t0 = std::chrono::steady_clock::now();
            if (pass == 2) p->processBlockBypassed (audio, midi);
            else p->processBlock (audio, midi);
            const double ms = std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - t0).count();
            require (ms < 50.0, "V3-P0: Oversized SysEx caused stall/hang in processBlock");
            bool sawNote55On = false, sawNote55Off = false, sawSafeSysex = false;
            for (const auto m : midi) {
                require (m.numBytes <= SliderRhythmMidiProcessor::kMaxSafeMidiMessageBytes,
                         "V3-P0: Oversized SysEx leaked past safety guard");
                if (m.numBytes == 2048 && m.data[0] == 0xf0u) sawSafeSysex = true;
                if (m.getMessage().getNoteNumber() == 55) {
                    if (m.getMessage().isNoteOn()) sawNote55On = true;
                    if (m.getMessage().isNoteOff()) sawNote55Off = true;
                }
            }
            require (sawNote55On && sawNote55Off && sawSafeSysex,
                     "V3-P0: Valid notes or safe 2 KB SysEx alongside oversized SysEx were lost");
        }
    }

    // 2. Swarm 1/8 P0: Multi-slot + LEN-before-GRID hardware CC FIFO overflow (>512 CCs, editor closed) recalls BOTH slots cleanly.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = 4;
            s.bindings[0][SliderRhythmMidiProcessor::slot] = { 71, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::grid] = { 72, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::length] = { 73, 1 };
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 74, 1 };
        });

        // Edit Slot 4 (grid=32, length=24): grid CC mapping {12, 16, 32, 48, 64} -> index 2 = CC ~64
        sendCC (*p, 72, 64); // grid -> 32
        sendCC (*p, 73, static_cast<int> (std::lround (23.0 * 127.0 / 31.0))); // length -> 24

        // Switch to Slot 5 (slot 5 out of 0..13 -> CC ~49) and edit Slot 5 (grid=48, length=37)
        sendCC (*p, 71, 49);
        require (p->snapshot()->sequence.tracks[0].slot == 5, "V3-2: Setup CC did not move fader to Slot 5");
        // Now push 560 velocity CCs WITHOUT opening editor or calling snapshot() so audioToUiFifo overflows!
        sendCC (*p, 72, 96);  // grid -> 48 on Slot 5
        sendCC (*p, 73, static_cast<int> (std::lround (36.0 * 127.0 / 47.0))); // length -> 37 on Slot 5
        for (int i = 0; i < 560; ++i)
            sendCC (*p, 74, 20 + (i % 90));

        juce::MemoryBlock saved;
        p->getStateInformation (saved);
        auto reloaded = std::make_unique<SliderRhythmMidiProcessor>();
        reloaded->setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        const auto relSnap = reloaded->snapshot();
        const auto& tr = relSnap->sequence.tracks[0];
        require (tr.patterns[3].grid == 32 && tr.patterns[3].length == 24,
                 "V3-2: Multi-slot FIFO overflow lost Slot 4 grid/length edits");
        require (tr.patterns[4].grid == 48 && tr.patterns[4].length == 37,
                 "V3-2: Multi-slot FIFO overflow lost Slot 5 grid/length edits");
    }

    // 3. Swarm 1 P0: Ghost MIDI Learn binding race (learn on audio thread + immediate unrelated edit() rename).
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->armMidiLearn (1, SliderRhythmMidiProcessor::velocity);
        sendCC (*p, 88, 64, 1);
        // Immediately run an unrelated bulk edit before any UI timer drains audioToUiFifo.
        p->edit ([] (auto& s) { s.sequence.tracks[0].name = "KICK LIVE"; });
        require (p->snapshot()->bindings[1][SliderRhythmMidiProcessor::velocity].cc == 88,
                 "V3-3: Unrelated edit() wiped newly learned Track 2 CC 88 binding from snapshot");
        // Verify audio engine ALSO still responds to CC 88!
        sendCC (*p, 88, 53, 1);
        require (p->snapshot()->sequence.tracks[1].velocity == 53,
                 "V3-3: Unrelated edit() wiped newly learned Track 2 CC 88 binding from audio engine");
    }

    // 4. Swarm 1 P0: Plugin CC writeback for 40 must NOT overwrite newer hardware CC 60 arriving mid-sync.
    {
        struct NewerCcListener final : public juce::AudioProcessorListener {
            SliderRhythmMidiProcessor& proc;
            bool armed = false;
            bool fired = false;
            explicit NewerCcListener (SliderRhythmMidiProcessor& pr) : proc (pr) {}
            void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {
                if (! armed || fired) return;
                fired = true;
                sendCC (proc, 75, 60, 1); // Newer hardware CC 60 arrives during plugin writeback of 40!
            }
            void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
        };

        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::velocity] = { 75, 1 };
        });
        sendCC (*p, 75, 40, 1);
        NewerCcListener listener (*p);
        p->addListener (&listener);
        listener.armed = true;
        p->syncAudioCcToApvts();
        p->removeListener (&listener);
        require (listener.fired, "V3-4: Listener did not fire during syncAudioCcToApvts");
        p->syncAudioCcToApvts();
        require (p->snapshot()->sequence.tracks[0].velocity == 60,
                 "V3-4: Stale CC 40 APVTS writeback clobbered newer hardware CC 60");
    }

    // 5. Swarm 1 P1: VST3 2,048-event budget deduplicates redundant CC64=0 releases so Kick Note Off survives.
    {
        juce::MidiBuffer src, dst;
        for (int i = 0; i < 2048; ++i)
            src.addEvent (juce::MidiMessage::controllerEvent (1, 64, 0), i % 100);
        src.addEvent (juce::MidiMessage::noteOff (10, 36), 200);
        SliderRhythmMidiProcessor::compactVst3OutputBuffer (src, dst, 256, 2048);
        int cc64Count = 0, kickOffCount = 0;
        for (const auto m : dst) {
            const auto msg = m.getMessage();
            if (msg.isController() && msg.getControllerNumber() == 64 && msg.getControllerValue() == 0) ++cc64Count;
            if (msg.isNoteOff() && msg.getChannel() == 10 && msg.getNoteNumber() == 36) ++kickOffCount;
        }
        require (cc64Count == 1 && kickOffCount == 1,
                 "V3-5: Redundant CC64=0 flood starved expiring Kick Note Off under VST3 2048 budget");
    }

    // 6. Swarm 2 P0: committedOnsets prevents rate-down beat swallow AND swing-increase duplicate triggers.
    {
        // (a) Rate-down 2x -> 1x mid-bar must NOT swallow beat 2 (tick 288)
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.playing = true;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 256);
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot; // Four on floor: 0, 288, 576, 864
            s.sequence.tracks[0].rate = 2.0;
        });
        const double ppqPerBlock = 256.0 * 120.0 / (60.0 * 48000.0);
        juce::AudioBuffer<float> audio (0, 256);
        int beat2Hits = 0;
        for (int b = 0; b < 120; ++b) {
            ph.ppq = b * ppqPerBlock;
            if (ph.ppq >= 0.6 && p->snapshot()->sequence.tracks[0].rate > 1.5)
                p->setHostParamValue (0, "rate", 2.0f); // Switch 2x -> 1x right before Beat 2 (PPQ 1.0)
            juce::MidiBuffer midi;
            p->processBlock (audio, midi);
            for (const auto m : midi) {
                if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36) {
                    const double hitPpq = ph.ppq + m.samplePosition * (120.0 / (60.0 * 48000.0));
                    if (std::abs (hitPpq - 1.0) < 0.05) ++beat2Hits;
                }
            }
            if (ph.ppq >= 1.5) break;
        }
        require (beat2Hits == 1, "V3-6a: Dropping rate 2x -> 1x mid-bar swallowed Beat 2");

        // (b) Increasing globalSwing 0 -> +80 right after nominal tick 144 fires must NOT double-trigger tick 144!
        auto pSw = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead phSw;
        phSw.bpm = 120.0;
        phSw.playing = true;
        pSw->setPlayHead (&phSw);
        pSw->prepareToPlay (48000.0, 256);
        pSw->edit ([] (auto& s) {
            s.sequence.trackCount = 1;
            s.sequence.swingGrid = sliderseq::SwingGrid::eighth;
            s.sequence.globalSwing = 0;
            s.sequence.tracks[0].slot = 1;
            s.sequence.tracks[0].groove = 100;
            s.sequence.tracks[0].patterns[0] = sliderseq::makePattern ("Off8", 16, { 2 }); // nominal tick 144 = PPQ 0.5
        });
        int off8Hits = 0;
        bool swung = false;
        for (int b = 0; b < 100; ++b) {
            phSw.ppq = b * ppqPerBlock;
            if (! swung && phSw.ppq > 0.52) {
                swung = true;
                pSw->setGlobalSwingValue (80);
            }
            juce::MidiBuffer midi;
            pSw->processBlock (audio, midi);
            for (const auto m : midi)
                if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36) ++off8Hits;
            if (phSw.ppq >= 1.2) break;
        }
        require (off8Hits == 1, "V3-6b: Increasing globalSwing mid-bar double-triggered an already-played offbeat");
    }

    // 7. Swarm 2 P0: Buffer-size invariant same-sample GEN+THRU ownership (512-sample vs 160-sample).
    {
        auto runSameSample = [] (int blockSize) -> int {
            auto p = std::make_unique<SliderRhythmMidiProcessor>();
            TestPlayHead ph;
            ph.bpm = 120.0;
            ph.playing = true;
            p->setPlayHead (&ph);
            p->prepareToPlay (48000.0, blockSize);
            p->edit ([] (auto& s) {
                s.sequence.trackCount = 1;
                s.sequence.tracks[0].slot = sliderseq::defaultTrackSlot; // Beat 1 at sample 0, Beat 2 at sample 24000
                s.sequence.tracks[0].midMode = sliderseq::MidRouteMode::genPlusThru;
                s.sequence.tracks[0].gateTicks = 72.0;
            });
            std::map<std::pair<int, int>, int> active;
            juce::AudioBuffer<float> audio (0, blockSize);
            int totalOns = 0;
            for (int cursor = 0; cursor < 30000; cursor += blockSize) {
                ph.ppq = static_cast<double> (cursor) * 120.0 / (60.0 * 48000.0);
                juce::MidiBuffer midi;
                if (cursor <= 24000 && 24000 < cursor + blockSize)
                    midi.addEvent (juce::MidiMessage::noteOn (10, 36, static_cast<juce::uint8> (115)), 24000 - cursor);
                if (cursor <= 26000 && 26000 < cursor + blockSize)
                    midi.addEvent (juce::MidiMessage::noteOff (10, 36), 26000 - cursor);
                p->processBlock (audio, midi);
                trackMidiBalance (midi, active);
                for (const auto m : midi)
                    if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 36) ++totalOns;
            }
            require (active[{ 10, 36 }] == 0, "V3-7: Active voice leaked in same-sample GEN+THRU");
            return totalOns;
        };
        const int ons512 = runSameSample (512);
        const int ons160 = runSameSample (160);
        require (ons512 == ons160 && ons512 >= 3, "V3-7: Same-sample GEN+THRU diverged across 512 vs 160 block sizes");
    }

    // 8. Swarm 2 P1: TOP:THRU -> 0:BLOCK -> TOP:THRU stale Key A release must NOT kill newly held Key B!
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.playing = false;
        p->setPlayHead (&ph);
        p->prepareToPlay (48000.0, 256);
        p->setHostParamValue (0, "slot", 13.0f); // TOP:THRU
        juce::AudioBuffer<float> audio (0, 256);

        // Press Key A on (Ch 1, Note 36)
        {
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (100)), 0);
            p->processBlock (audio, m);
        }
        // Pull fader to 0:BLOCK -> pre-flushes Key A Note Off and increments suppressedThruReleases[1,36]
        p->setHostParamValue (0, "slot", 0.0f);
        {
            juce::MidiBuffer m;
            p->processBlock (audio, m);
            bool sawPreFlush = false;
            for (const auto e : m)
                if (e.getMessage().isNoteOff() && e.getMessage().getChannel() == 1 && e.getMessage().getNoteNumber() == 36)
                    sawPreFlush = true;
            require (sawPreFlush, "V3-8: Pulling to 0:BLOCK did not pre-flush held Key A");
        }
        // Push back to TOP:THRU and press Key B BEFORE Key A's physical release arrives
        p->setHostParamValue (0, "slot", 13.0f);
        {
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (110)), 0);
            p->processBlock (audio, m);
        }
        // Now Key A's stale Note Off arrives -> must be absorbed, leaving Key B sounding!
        {
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOff (1, 36), 5);
            p->processBlock (audio, m);
            bool killedKeyB = false;
            for (const auto e : m)
                if (e.getMessage().isNoteOff() && e.getMessage().getChannel() == 1 && e.getMessage().getNoteNumber() == 36)
                    killedKeyB = true;
            require (! killedKeyB, "V3-8: Stale Key A release killed newly held Key B after TOP->0->TOP");
        }
        // Finally Key B's real Note Off arrives -> must pass through cleanly!
        {
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOff (1, 36), 5);
            p->processBlock (audio, m);
            bool sawRealOff = false;
            for (const auto e : m)
                if (e.getMessage().isNoteOff() && e.getMessage().getChannel() == 1 && e.getMessage().getNoteNumber() == 36)
                    sawRealOff = true;
            require (sawRealOff, "V3-8: Real Key B release was swallowed");
        }
    }

    // 9. Swarm 2 P1/P2: Re-Learn while holding HLD Mute, Bypass Toggle edge + non-leaking HLD Note Off, & Zero-sample block capture.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        p->prepareToPlay (48000.0, 256);
        p->setPadControlEnabled (true);
        p->setNoteLearnEnabled (true);
        p->setLearnTriggerMode (SliderRhythmMidiProcessor::TriggerMode::momentary);
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::mute] = {
                25, 1, SliderRhythmMidiProcessor::BindingKind::note, SliderRhythmMidiProcessor::TriggerMode::momentary, false
            };
            s.bindings[1][SliderRhythmMidiProcessor::mute] = {
                45, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::toggle, false
            };
        });
        juce::AudioBuffer<float> audio (0, 256);

        // Hold HLD Mute Note 25, then release during Bypass -> unmutes cleanly AND consumed Note Off does NOT leak!
        {
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOn (1, 25, static_cast<juce::uint8> (100)), 0);
            p->processBlock (audio, m);
            require (p->snapshot()->sequence.tracks[0].muted, "V3-9: HLD Mute Note On failed");

            m.clear();
            m.addEvent (juce::MidiMessage::noteOff (1, 25), 5);
            p->processBlockBypassed (audio, m);
            bool leakedHldOff = false;
            for (const auto e : m)
                if (e.getMessage().isNoteOff() && e.getMessage().getChannel() == 1 && e.getMessage().getNoteNumber() == 25)
                    leakedHldOff = true;
            require (! p->snapshot()->sequence.tracks[0].muted, "V3-9: HLD Mute Note Off during bypass failed to unmute");
            require (! leakedHldOff, "V3-9: Consumed HLD control Note Off leaked downstream during bypass");
        }

        // Bypass updates Toggle edge so holding CC45=127 during bypass does not falsely edge-trigger on resume.
        {
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::controllerEvent (1, 45, 127), 0);
            p->processBlockBypassed (audio, m);
            m.clear();
            m.addEvent (juce::MidiMessage::controllerEvent (1, 45, 127), 0);
            p->processBlock (audio, m);
            require (! p->snapshot()->sequence.tracks[1].muted,
                     "V3-9: CC45 held high across bypass falsely edge-triggered Toggle Mute on resume");
        }

        // Zero-sample block captures Note Off & CC64=0 release and delivers them on next non-zero block!
        {
            p->setHostParamValue (0, "slot", 13.0f); // TOP:THRU
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOn (1, 36, static_cast<juce::uint8> (100)), 0);
            m.addEvent (juce::MidiMessage::controllerEvent (1, 64, 127), 1);
            p->processBlock (audio, m);

            juce::AudioBuffer<float> zeroAudio (0, 0);
            juce::MidiBuffer zeroMidi;
            zeroMidi.addEvent (juce::MidiMessage::noteOff (1, 36), 0);
            zeroMidi.addEvent (juce::MidiMessage::controllerEvent (1, 64, 0), 0);
            p->processBlock (zeroAudio, zeroMidi);

            juce::MidiBuffer nextMidi;
            p->processBlock (audio, nextMidi);
            bool sawZeroOff = false, sawZeroPedal = false;
            for (const auto e : nextMidi) {
                const auto msg = e.getMessage();
                if (msg.isNoteOff() && msg.getChannel() == 1 && msg.getNoteNumber() == 36) sawZeroOff = true;
                if (msg.isController() && msg.getControllerNumber() == 64 && msg.getControllerValue() == 0) sawZeroPedal = true;
            }
            require (sawZeroOff && sawZeroPedal, "V3-9: Zero-sample callback dropped Note Off / CC64=0 release");
        }
    }

    // 10. Swarm 3 P0/P1/P2: Locale immunity, NaN rejection, v4 GEN+THRU clean MappingPreset, corrupt XML rejection,
    // future v6 preservation, invertSwingSign MappingPreset roundtrip, and nonParameterStateChanged host dirty notification.
    {
        // (a) C-locale double parsing rejects NaN/Inf/comma and parses "0.72" even under comma-decimal LC_NUMERIC if available.
        double parsed = 0.0;
        require (safeio::parseFiniteDoubleC ("0.72", parsed) && std::abs (parsed - 0.72) < 1e-9,
                 "V3-10a: parseFiniteDoubleC failed on 0.72");
        require (! safeio::parseFiniteDoubleC ("NaN", parsed) && ! safeio::parseFiniteDoubleC ("inf", parsed)
                 && ! safeio::parseFiniteDoubleC ("0,72", parsed),
                 "V3-10a: parseFiniteDoubleC accepted invalid float string");
        if (const char* oldLoc = std::setlocale (LC_NUMERIC, nullptr)) {
            const std::string savedLoc (oldLoc);
            if (std::setlocale (LC_NUMERIC, "de_DE.UTF-8") != nullptr) {
                const auto locDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                    .getChildFile ("slider-locale-test-" + juce::Uuid().toString());
                auto bank = trackpresets::factoryBanks()[0];
                bank.id.clear();
                bank.name = "Locale Test";
                const bool saved = trackpresets::saveUserBank (bank, locDir);
                const auto loaded = trackpresets::loadUserBanks (locDir);
                locDir.deleteRecursively();
                std::setlocale (LC_NUMERIC, savedLoc.c_str());
                require (saved && loaded.size() == 1
                         && std::abs (loaded[0].patterns[9].velocityScale - 0.72f) < 1e-4f,
                         "V3-10a: de_DE.UTF-8 locale broke TrackPresets 0.72 velocityScale roundtrip");
            }
        }

        // (b) v4 GEN+THRU project opens clean (MappingPreset matches migrated state, no spurious *)
        {
            juce::XmlElement v4 ("SliderRhythmMidi");
            v4.setAttribute ("version", 4);
            v4.setAttribute ("trackCount", 4);
            v4.setAttribute ("playbackMode", static_cast<int> (sliderseq::PlaybackMode::genPlusThru));
            for (int i = 0; i < 4; ++i) {
                auto* t = v4.createNewChildElement ("Track");
                t->setAttribute ("index", i);
                t->setAttribute ("slot", 1);
            }
            juce::MemoryBlock bin;
            SliderRhythmMidiProcessor::copyXmlToBinary (v4, bin);
            auto p = std::make_unique<SliderRhythmMidiProcessor>();
            p->setStateInformation (bin.getData(), static_cast<int> (bin.getSize()));
            const auto snap = p->snapshot();
            require (mappingpresets::matchesState (snap->activeMappingPreset, snap->sequence),
                     "V3-10b: v4 GEN+THRU project showed false dirty (*) MappingPreset on load");
        }

        // (c) Corrupt XML (version<=0, empty 0 tracks, duplicate track index, NaN rate/gate) rejected/sanitized cleanly.
        {
            auto p = std::make_unique<SliderRhythmMidiProcessor>();
            p->edit ([] (auto& s) { s.sequence.tracks[0].name = "SENTINEL"; s.sequence.tracks[0].midiNote = 49; });

            auto tryLoadXml = [&] (const juce::XmlElement& xml) {
                juce::MemoryBlock bin;
                SliderRhythmMidiProcessor::copyXmlToBinary (xml, bin);
                p->setStateInformation (bin.getData(), static_cast<int> (bin.getSize()));
            };

            juce::XmlElement badVer ("SliderRhythmMidi");
            badVer.setAttribute ("version", 0);
            tryLoadXml (badVer);
            require (p->snapshot()->sequence.tracks[0].name == "SENTINEL", "V3-10c: version=0 clobbered live state");

            juce::XmlElement emptyRoot ("SliderRhythmMidi");
            emptyRoot.setAttribute ("version", 5);
            tryLoadXml (emptyRoot);
            require (p->snapshot()->sequence.tracks[0].name == "SENTINEL", "V3-10c: Empty 0-track XML clobbered live state");

            juce::XmlElement dupTrack ("SliderRhythmMidi");
            dupTrack.setAttribute ("version", 5);
            dupTrack.setAttribute ("trackCount", 2);
            dupTrack.createNewChildElement ("Track")->setAttribute ("index", 0);
            dupTrack.createNewChildElement ("Track")->setAttribute ("index", 0);
            tryLoadXml (dupTrack);
            require (p->snapshot()->sequence.tracks[0].name == "SENTINEL", "V3-10c: Duplicate Track XML clobbered live state");

            // Valid v5 XML with NaN rate/gateTicks must sanitize to finite defaults (never NaN!).
            juce::XmlElement nanTrack ("SliderRhythmMidi");
            nanTrack.setAttribute ("version", 5);
            nanTrack.setAttribute ("trackCount", 1);
            auto* nt = nanTrack.createNewChildElement ("Track");
            nt->setAttribute ("index", 0);
            nt->setAttribute ("rate", "NaN");
            nt->setAttribute ("gateTicks", "inf");
            tryLoadXml (nanTrack);
            const auto sanSnap = p->snapshot();
            const auto& san = sanSnap->sequence.tracks[0];
            require (std::isfinite (san.rate) && san.rate > 0.0 && std::isfinite (san.gateTicks) && san.gateTicks >= 6.0,
                     "V3-10c: NaN/Inf rate or gateTicks leaked into live track state");
        }

        // (d) Future v6 XML preserves unknown attributes and unknown child elements across save/reload!
        {
            juce::XmlElement futureXml ("SliderRhythmMidi");
            futureXml.setAttribute ("version", 6);
            futureXml.setAttribute ("futureFlag", "keep-me-v6");
            futureXml.setAttribute ("trackCount", 1);
            futureXml.createNewChildElement ("Track")->setAttribute ("index", 0);
            auto* futureChild = futureXml.createNewChildElement ("FutureModule");
            futureChild->setAttribute ("alpha", "42");
            juce::MemoryBlock bin;
            SliderRhythmMidiProcessor::copyXmlToBinary (futureXml, bin);

            auto p = std::make_unique<SliderRhythmMidiProcessor>();
            p->setStateInformation (bin.getData(), static_cast<int> (bin.getSize()));
            juce::MemoryBlock resaved;
            p->getStateInformation (resaved);
            auto parsed = SliderRhythmMidiProcessor::getXmlFromBinary (resaved.getData(), static_cast<int> (resaved.getSize()));
            require (parsed != nullptr && parsed->getStringAttribute ("futureFlag") == "keep-me-v6",
                     "V3-10d: Future v6 root attribute was dropped on re-save");
            auto* fc = parsed->getChildByName ("FutureModule");
            require (fc != nullptr && fc->getStringAttribute ("alpha") == "42",
                     "V3-10d: Future v6 child XML element was dropped on re-save");
        }

        // (e) MappingPreset groove roundtrip + hasDiskConflict detection.
        {
            auto st = sliderseq::makeDefaultState();
            st.tracks[1].groove = 42;
            const auto mpDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                .getChildFile ("slider-mp-conflict-" + juce::Uuid().toString());
            auto preset = mappingpresets::captureFromState (st, {}, "Custom Swing Kit", false);
            require (mappingpresets::saveUserPreset (preset, mpDir), "V3-10e: Save mapping preset failed");
            require (! mappingpresets::hasDiskConflict (preset), "V3-10e: Freshly saved preset reported false conflict");
            const auto loaded = mappingpresets::loadUserPresets (mpDir);
            require (loaded.size() == 1 && loaded[0].tracks[1].groove == 42,
                     "V3-10e: per-track groove lost in MappingPresets XML roundtrip");
            // Simulate another instance modifying the preset file on disk.
            auto modified = loaded[0];
            modified.tracks[0].midiNote = 35;
            require (mappingpresets::saveUserPreset (modified, mpDir), "V3-10e: External update save failed");
            require (mappingpresets::hasDiskConflict (preset), "V3-10e: External disk edit failed to trigger conflict");
            mpDir.deleteRecursively();
        }

        // (f) Non-parameter edits fire AudioProcessorListener::audioProcessorChanged(nonParameterStateChanged == true).
        {
            struct DirtyListener final : public juce::AudioProcessorListener {
                int nonParamCount = 0;
                void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {}
                void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails& details) override {
                    if (details.nonParameterStateChanged) ++nonParamCount;
                }
            } dl;
            auto p = std::make_unique<SliderRhythmMidiProcessor>();
            p->addListener (&dl);
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setStep;
            op.track = 0;
            op.slotIndex = 3;
            op.arg0 = 2;
            op.barg = true;
            p->applyUiOp (op);
            p->edit ([] (auto& s) { s.sequence.tracks[0].name = "KICK 2"; });
            p->removeListener (&dl);
            require (dl.nonParamCount >= 2, "V3-10f: Non-parameter edits did not notify host with nonParameterStateChanged");
        }
    }

    // 11. Swarm 4/6 P1: Undo/Redo, Track Reorder/Remove/Duplicate, GestureSafeSliderAttachment mid-drag destroy,
    // MidiMapPanel PADS vs LEARN NOTES separation, and MIDI Learn concurrent track-shrink UAF safety.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        // Track reorder & remove with chokeMask remapping + Undo/Redo!
        p->edit ([] (auto& s) {
            s.sequence.trackCount = 4;
            s.sequence.tracks[3].chokeMask = static_cast<uint16_t> (1u << 2); // Open HH (3) chokes Closed HH (2)
        });
        p->reorderTrack (2, 0); // Closed HH moves 2 -> 0; Open HH stays at 3, chokeMask must update to (1 << 0)!
        require (p->snapshot()->sequence.tracks[0].name == "CLOSED HH"
                 && p->snapshot()->sequence.tracks[3].chokeMask == static_cast<uint16_t> (1u << 0),
                 "V3-11: reorderTrack failed to remap chokeMask");
        require (p->undo(), "V3-11: Undo reorderTrack failed");
        require (p->snapshot()->sequence.tracks[2].name == "CLOSED HH"
                 && p->snapshot()->sequence.tracks[3].chokeMask == static_cast<uint16_t> (1u << 2),
                 "V3-11: Undo reorderTrack did not restore original track order/chokeMask");
        require (p->redo(), "V3-11: Redo reorderTrack failed");
        require (p->snapshot()->sequence.tracks[0].name == "CLOSED HH", "V3-11: Redo reorderTrack failed");
        p->undo();

        p->duplicateTrackToNew (0);
        require (p->snapshot()->sequence.trackCount == 5 && p->snapshot()->sequence.tracks[4].name == "KICK",
                 "V3-11: duplicateTrackToNew failed");
        p->removeTrackAt (1); // Remove SNARE -> Closed HH moves 2->1, Open HH moves 3->2, chokeMask -> (1<<1)
        require (p->snapshot()->sequence.trackCount == 4
                 && p->snapshot()->sequence.tracks[1].name == "CLOSED HH"
                 && p->snapshot()->sequence.tracks[2].chokeMask == static_cast<uint16_t> (1u << 1),
                 "V3-11: removeTrackAt failed to shift tracks and remap chokeMask");
        p->undo();
        require (p->snapshot()->sequence.trackCount == 5 && p->snapshot()->sequence.tracks[1].name == "SNARE",
                 "V3-11: Undo removeTrackAt failed");

        // Pad Control OFF suppresses runtime pad firing WITHOUT losing the binding!
        p->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::mute] = {
                26, 1, SliderRhythmMidiProcessor::BindingKind::note, SliderRhythmMidiProcessor::TriggerMode::toggle, false
            };
        });
        p->setPadControlEnabled (false);
        {
            juce::AudioBuffer<float> audio (0, 256);
            juce::MidiBuffer m;
            m.addEvent (juce::MidiMessage::noteOn (1, 26, static_cast<juce::uint8> (100)), 0);
            p->processBlock (audio, m);
            require (! p->snapshot()->sequence.tracks[0].muted, "V3-11: Pad Control OFF still triggered learned pad mute");
            require (p->snapshot()->bindings[0][SliderRhythmMidiProcessor::mute].cc == 26,
                     "V3-11: Turning Pad Control OFF erased stored pad binding");
        }
        p->setPadControlEnabled (true);
        p->clearAllBindings();
        require (p->snapshot()->bindings[0][SliderRhythmMidiProcessor::mute].cc == -1, "V3-11: clearAllBindings failed");
        require (p->undo() && p->snapshot()->bindings[0][SliderRhythmMidiProcessor::mute].cc == 26,
                 "V3-11: Undo clearAllBindings failed to restore bindings");

        // GestureSafeSliderAttachment mid-drag destruction must fire endChangeGesture()!
        {
            struct GestureSpy final : public juce::AudioProcessorParameter::Listener {
                int begins = 0, ends = 0;
                void parameterValueChanged (int, float) override {}
                void parameterGestureChanged (int, bool gestureIsStarting) override {
                    if (gestureIsStarting) ++begins;
                    else ++ends;
                }
            } spy;
            auto* gParam = p->parameters().getParameter (SliderRhythmMidiProcessor::globalSwingParamId());
            require (gParam != nullptr, "V3-11: Missing global_swing param");
            gParam->addListener (&spy);
            {
                std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (p->createEditor()));
                ed->setSize (1122, 804);
                juce::Slider* swingDial = nullptr;
                std::function<void (juce::Component&)> findSwing = [&] (juce::Component& c) {
                    if (auto* s = dynamic_cast<juce::Slider*> (&c); s && s->getTooltip().startsWith ("Global Swing"))
                        swingDial = s;
                    for (int i = 0; i < c.getNumChildComponents(); ++i) findSwing (*c.getChildComponent (i));
                };
                findSwing (*ed);
                require (swingDial != nullptr, "V3-11: Missing Global Swing dial");
                const auto pt = swingDial->getLocalBounds().toFloat().getCentre();
                const auto src = juce::Desktop::getInstance().getMainMouseSource();
                juce::MouseEvent down (src, pt, juce::ModifierKeys::leftButtonModifier,
                                       0.0f, 0.0f, 0.0f, 0.0f, 0.0f, swingDial, swingDial,
                                       juce::Time::getCurrentTime(), pt, juce::Time::getCurrentTime(), 1, false);
                swingDial->mouseDown (down);
                // Intentionally destroy editor mid-drag WITHOUT mouseUp!
            }
            gParam->removeListener (&spy);
            require (spy.begins > 0 && spy.ends == spy.begins,
                     "V3-11: Destroying editor mid-drag leaked an unmatched beginChangeGesture()");
        }

        // MIDI Learn mouseDown with concurrent track-count shrink must NOT UAF!
        {
            p->edit ([] (auto& s) { s.sequence.trackCount = 4; });
            std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (p->createEditor()));
            ed->setSize (1122, 804);
            juce::TextButton* learnBtn = nullptr;
            sliderui::ControlButton* lastTrackMute = nullptr;
            std::function<void (juce::Component&)> findWidgets = [&] (juce::Component& c) {
                if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getButtonText() == "LEARN") learnBtn = b;
                if (auto* bb = dynamic_cast<sliderui::ControlButton*> (&c); bb && bb->getButtonText() == "M") lastTrackMute = bb;
                for (int i = 0; i < c.getNumChildComponents(); ++i) findWidgets (*c.getChildComponent (i));
            };
            findWidgets (*ed);
            require (learnBtn != nullptr && lastTrackMute != nullptr, "V3-11: Missing LEARN or track M button");
            learnBtn->onClick();
            // Shrink tracks on processor right before clicking M on track 4 -> async refresh must not UAF mouseDown!
            p->edit ([] (auto& s) { s.sequence.trackCount = 2; });
            const auto pt = lastTrackMute->getLocalBounds().toFloat().getCentre();
            const auto src = juce::Desktop::getInstance().getMainMouseSource();
            juce::MouseEvent ev (src, pt, juce::ModifierKeys::leftButtonModifier,
                                 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, lastTrackMute, lastTrackMute,
                                 juce::Time::getCurrentTime(), pt, juce::Time::getCurrentTime(), 1, false);
            lastTrackMute->mouseDown (ev);
            lastTrackMute->mouseUp (ev);
        }

        // MidiMapPanel overlay opens, toggles PADS / LEARN NOTES, and closes cleanly.
        {
            std::unique_ptr<SliderRhythmMidiEditor> ed (dynamic_cast<SliderRhythmMidiEditor*> (p->createEditor()));
            ed->setSize (1122, 804);
            juce::TextButton* mapBtn = nullptr;
            std::function<void (juce::Component&)> findMap = [&] (juce::Component& c) {
                if (auto* b = dynamic_cast<juce::TextButton*> (&c); b && b->getButtonText().startsWith ("MIDI MAP")) mapBtn = b;
                for (int i = 0; i < c.getNumChildComponents(); ++i) findMap (*c.getChildComponent (i));
            };
            findMap (*ed);
            require (mapBtn != nullptr, "V3-11: Missing MAP header button");
            mapBtn->onClick();
            juce::TextButton* padsBtn = nullptr;
            juce::TextButton* learnNotesBtn = nullptr;
            std::function<void (juce::Component&)> findOverlay = [&] (juce::Component& c) {
                if (auto* b = dynamic_cast<juce::TextButton*> (&c)) {
                    if (b->getButtonText().startsWith ("PADS:")) padsBtn = b;
                    if (b->getButtonText().startsWith ("LEARN NOTES:")) learnNotesBtn = b;
                }
                for (int i = 0; i < c.getNumChildComponents(); ++i) findOverlay (*c.getChildComponent (i));
            };
            findOverlay (*ed);
            require (padsBtn != nullptr && learnNotesBtn != nullptr, "V3-11: MidiMapPanel overlay controls missing");
            const bool prevPads = p->isPadControlEnabled();
            padsBtn->onClick();
            require (p->isPadControlEnabled() != prevPads, "V3-11: PADS toggle in MidiMapPanel did not update processor");
            mapBtn->onClick(); // Close overlay
        }
    }

    // 12. Scoped & phase-aligned MIDI export (singleTrackIndex ignores live Solo; startTick preserves odd-length phase).
    {
        auto st = sliderseq::makeDefaultState();
        st.trackCount = 2;
        st.tracks[0].solo = true; // Solo Track 0 (Kick)
        st.tracks[1].slot = 1;
        st.tracks[1].patterns[0] = sliderseq::makePattern ("Snare 3step", 16, { 0 });
        st.tracks[1].patterns[0].length = 3; // 3 * 72 = 216 ticks cycle
        // Export ONLY Track 1 (Snare) despite Track 0 being Solo, starting at tick 72 (mid-cycle phase)!
        const auto mf = midiexporter::buildMidiFile (st, 1, 120.0, 4, 4, 72.0, 1);
        const auto* seq = mf.getTrack (0);
        require (seq != nullptr, "V3-12: Missing exported MIDI track");
        int snareOns = 0, kickOns = 0;
        double firstSnareTick = -1.0;
        for (int i = 0; i < seq->getNumEvents(); ++i) {
            const auto& ev = *seq->getEventPointer (i);
            if (ev.message.isNoteOn()) {
                if (ev.message.getNoteNumber() == 38) {
                    if (firstSnareTick < 0.0) firstSnareTick = ev.message.getTimeStamp();
                    ++snareOns;
                }
                if (ev.message.getNoteNumber() == 36) ++kickOns;
            }
        }
        // At startTick=72, next multiple of 216 is tick 216 -> shifted relative tick = 216 - 72 = 144!
        require (kickOns == 0 && snareOns > 0 && std::abs (firstSnareTick - 144.0) < 1e-3,
                 "V3-12: Single-track phase-aligned MIDI export mismatched expected snare tick 144");
    }

    // 13. v1.0 First Official Release Parameter Freeze Contract: exact 145 IDs, ranges, and AU versionHints.
    {
        auto p = std::make_unique<SliderRhythmMidiProcessor>();
        require (p->getParameters().size() == 145, "FREEZE: Expected exactly 145 host parameters");

        auto verifyIntParam = [&] (const juce::String& id, int minV, int maxV, int expectedHint) {
            auto* rp = dynamic_cast<juce::AudioParameterInt*> (p->parameters().getParameter (id));
            require (rp != nullptr, ("FREEZE: Missing or wrong type for int parameter " + id).toRawUTF8());
            require (rp->getRange().getStart() == minV && rp->getRange().getEnd() == maxV,
                     ("FREEZE: Range mismatch for " + id).toRawUTF8());
            require (rp->getVersionHint() == expectedHint,
                     ("FREEZE: AU versionHint mismatch for " + id).toRawUTF8());
        };
        auto verifyBoolParam = [&] (const juce::String& id, int expectedHint) {
            auto* rp = dynamic_cast<juce::AudioParameterBool*> (p->parameters().getParameter (id));
            require (rp != nullptr, ("FREEZE: Missing or wrong type for bool parameter " + id).toRawUTF8());
            require (rp->getVersionHint() == expectedHint,
                     ("FREEZE: AU versionHint mismatch for " + id).toRawUTF8());
        };
        auto verifyChoiceParam = [&] (const juce::String& id, int choiceCount, int expectedHint) {
            auto* rp = dynamic_cast<juce::AudioParameterChoice*> (p->parameters().getParameter (id));
            require (rp != nullptr && rp->choices.size() == choiceCount,
                     ("FREEZE: Missing or wrong choice count for " + id).toRawUTF8());
            require (rp->getVersionHint() == expectedHint,
                     ("FREEZE: AU versionHint mismatch for " + id).toRawUTF8());
        };

        auto verifyFloatParam = [&] (const juce::String& id, float minV, float maxV, int expectedHint) {
            auto* rp = dynamic_cast<juce::AudioParameterFloat*> (p->parameters().getParameter (id));
            require (rp != nullptr, ("FREEZE: Missing float param " + id).toRawUTF8());
            const auto r = rp->getNormalisableRange();
            require (std::abs (r.start - minV) < 1e-6f && std::abs (r.end - maxV) < 1e-6f && ! rp->isDiscrete(),
                     ("FREEZE: Continuous float range altered on " + id).toRawUTF8());
            require (rp->getVersionHint() == expectedHint,
                     ("FREEZE: AU versionHint mismatch for " + id).toRawUTF8());
        };

        verifyIntParam ("global_swing", -100, 100, upstreamcompat::kAuHintGen2GlobalSwing);
        for (int t = 0; t < sliderseq::maxTracks; ++t) {
            verifyFloatParam (SliderRhythmMidiProcessor::paramId (t, "slot"), 0.0f, 1.0f, upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyChoiceParam (SliderRhythmMidiProcessor::paramId (t, "rate"), 5, upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyIntParam (SliderRhythmMidiProcessor::paramId (t, "velocity"), 1, 127, upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyIntParam (SliderRhythmMidiProcessor::paramId (t, "groove"), 0, 100, upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyIntParam (SliderRhythmMidiProcessor::paramId (t, "mod_amt"), 0, 100, upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyBoolParam (SliderRhythmMidiProcessor::paramId (t, "mute"), upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyBoolParam (SliderRhythmMidiProcessor::paramId (t, "solo"), upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyIntParam (SliderRhythmMidiProcessor::paramId (t, "loop_steps"), 0, 64, upstreamcompat::kAuHintGen1CoreTrackParams);
            verifyIntParam (SliderRhythmMidiProcessor::paramId (t, "macro"), 0, 100, upstreamcompat::kAuHintGen3TrackMacro);
        }
    }

    // 14. Zero-sample processBlock: mapped CC, TGL toggle, MIDI Learn (Active & ALL THRU), stuck-note safety, bypass isolation, 0-alloc, APVTS parity.
    {
        auto zp = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.ppq = 0.0;
        ph.playing = false;
        zp->setPlayHead (&ph);
        zp->prepareToPlay (48000.0, 512);
        zp->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::slot] = { 21, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::toggle, false };
            s.bindings[0][SliderRhythmMidiProcessor::mute] = { 22, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::toggle, false };
            s.bindings[0][SliderRhythmMidiProcessor::channel] = { 23, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::toggle, false };
            s.sequence.tracks[0].gateTicks = 288;
            s.sequence.tracks[0].slot = 4;
            s.sequence.tracks[0].muted = false;
        });

        juce::AudioBuffer<float> zeroAudio (0, 0);
        juce::AudioBuffer<float> normalAudio (0, 512);
        juce::MidiBuffer midi;

        // 14a: Mapped CC in 0-sample block updates slot and syncs APVTS with zero output and zero heap allocations.
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 21, 127), 0);
        gAllocationCount = 0;
        gCountAllocations = true;
        zp->processBlock (zeroAudio, midi);
        gCountAllocations = false;
        require (gAllocationCount == 0, "V3-14a: Zero-sample mapped CC allocated heap memory");
        require (midi.isEmpty(), "V3-14a: Zero-sample processBlock must leave MIDI output empty");
        zp->syncAudioCcToApvts();
        const int zeroSlot = zp->snapshot()->sequence.tracks[0].slot;
        auto* slotParam = dynamic_cast<juce::AudioParameterFloat*> (zp->parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "slot")));
        require (zeroSlot == 13 && slotParam != nullptr && std::abs (slotParam->get() - 1.0f) < 1e-5f,
                 "V3-14a: Zero-sample mapped slot CC failed to update snapshot and APVTS");

        // 14b: TGL mute CC in 0-sample block toggles immediately (never swallowed by updateToggleEdgeOnly).
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 22, 127), 0);
        zp->processBlock (zeroAudio, midi);
        require (midi.isEmpty() && zp->snapshot()->sequence.tracks[0].muted,
                 "V3-14b: Zero-sample TGL mute press was swallowed");
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 22, 0), 0);
        zp->processBlock (zeroAudio, midi);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 22, 127), 0);
        zp->processBlock (zeroAudio, midi);
        require (! zp->snapshot()->sequence.tracks[0].muted,
                 "V3-14b: Zero-sample TGL mute second press failed to unmute");
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 22, 0), 0);
        zp->processBlock (zeroAudio, midi);

        // 14c: Armed MIDI Learn in 0-sample block binds CC in Active mode.
        zp->armMidiLearn (1, SliderRhythmMidiProcessor::velocity);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 31, 90), 0);
        gAllocationCount = 0;
        gCountAllocations = true;
        zp->processBlock (zeroAudio, midi);
        gCountAllocations = false;
        require (gAllocationCount == 0, "V3-14c: Zero-sample MIDI Learn allocated heap memory");
        require (zp->getLearnTarget() == -1
                 && zp->snapshot()->bindings[1][SliderRhythmMidiProcessor::velocity].cc == 31,
                 "V3-14c: Zero-sample MIDI Learn failed to bind CC");

        // 14d: Armed MIDI Learn in ALL THRU 0-sample block binds TGL mute without poisoning audioToggleLastHigh.
        zp->edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::thru; s.sequence.tracks[1].muted = false; });
        zp->armMidiLearn (1, SliderRhythmMidiProcessor::mute);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 32, 127), 0);
        zp->processBlock (zeroAudio, midi);
        require (zp->getLearnTarget() == -1
                 && zp->snapshot()->bindings[1][SliderRhythmMidiProcessor::mute].cc == 32
                 && ! zp->snapshot()->sequence.tracks[1].muted,
                 "V3-14d: Zero-sample ALL THRU MIDI Learn failed");
        zp->edit ([] (auto& s) { s.playbackMode = sliderseq::PlaybackMode::gen; });
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 32, 127), 0);
        zp->processBlock (zeroAudio, midi);
        require (zp->snapshot()->sequence.tracks[1].muted,
                 "V3-14d: First press after ALL THRU zero-sample TGL Learn was swallowed by stale toggle edge");

        // 14e: Zero-sample bypass ignores mapped CCs and does NOT consume MIDI Learn.
        zp->armMidiLearn (2, SliderRhythmMidiProcessor::velocity);
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 33, 100), 0);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 21, 0), 0);
        zp->processBlockBypassed (zeroAudio, midi);
        require (midi.isEmpty() && zp->getLearnTarget() >= 0
                 && zp->snapshot()->sequence.tracks[0].slot == 13,
                 "V3-14e: Zero-sample bypass must not consume Learn or mutate mapped controls");
        zp->cancelMidiLearn();

        // 14f: Stuck-note prevention — active long-gate note muted/channel-changed in 0-sample block flushes at sample 0 of next block.
        zp->edit ([] (auto& s) {
            s.playbackMode = sliderseq::PlaybackMode::gen;
            s.sequence.tracks[0].slot = 4;
            s.sequence.tracks[0].midiChannel = 10;
            s.sequence.tracks[0].midiNote = 36;
            s.sequence.tracks[0].muted = false;
            s.sequence.tracks[0].gateTicks = 288;
        });
        std::map<std::pair<int, int>, int> balance;
        ph.playing = true;
        ph.ppq = 0.0;
        midi.clear();
        zp->processBlock (normalAudio, midi);
        trackMidiBalance (midi, balance);
        require (balance[{ 10, 36 }] == 1, "V3-14f: Expected sustained generated kick (ch 10, note 36) to be active");

        // Change track 0 MIDI channel via CC23 in a 0-sample block while (ch 10, note 36) is sounding!
        midi.clear();
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 23, 0), 0);
        gAllocationCount = 0;
        gCountAllocations = true;
        zp->processBlock (zeroAudio, midi);
        gCountAllocations = false;
        require (gAllocationCount == 0 && midi.isEmpty(),
                 "V3-14f: Zero-sample channel-change flush allocated or leaked output");
        require (zp->snapshot()->sequence.tracks[0].midiChannel == 1,
                 "V3-14f: Zero-sample channel CC did not update track channel");

        // Next non-empty block (stopped) must release the OLD (ch 10, note 36) cleanly at sample 0!
        ph.playing = false;
        midi.clear();
        zp->processBlock (normalAudio, midi);
        bool sawOldReleaseAtZero = false;
        for (const auto m : midi) {
            const auto msg = m.getMessage();
            if (msg.isNoteOff() && msg.getChannel() == 10 && msg.getNoteNumber() == 36 && m.samplePosition == 0)
                sawOldReleaseAtZero = true;
        }
        trackMidiBalance (midi, balance);
        require (sawOldReleaseAtZero && balance[{ 10, 36 }] == 0,
                 "V3-14f: Zero-sample channel change dropped Note Off for old sustained voice");
    }

    // 15. snapshot() pre-drain version ordering & host APVTS bump parity (prevents secondary-snapshot FIFO drain stale UI).
    {
        auto sp = std::make_unique<SliderRhythmMidiProcessor>();
        sp->prepareToPlay (48000.0, 256);
        sp->edit ([] (auto& s) {
            s.bindings[0][SliderRhythmMidiProcessor::note] = { 41, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::toggle, false };
        });
        const auto s0 = sp->snapshot();
        require (s0->snapshotVersion == sp->stateVersion(),
                 "V3-15: Quiescent snapshotVersion must match stateVersion");

        // Host APVTS change synced inside snapshot() advances snapshotVersion by +1 to avoid redundant redraw.
        if (auto* velP = dynamic_cast<juce::AudioParameterInt*> (sp->parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "velocity")))) {
            velP->setValueNotifyingHost (velP->convertTo0to1 (77));
        }
        const auto sHost = sp->snapshot();
        require (sHost->sequence.tracks[0].velocity == 77 && sHost->snapshotVersion == sp->stateVersion(),
                 "V3-15: Host APVTS sync inside snapshot() must keep snapshotVersion aligned with stateVersion");

        // Non-APVTS hardware op (setMidiNote) pushed after sHost: even if a second snapshot drains audioToUiFifo,
        // stateVersion() remains strictly greater than sHost->snapshotVersion so TrackStrips never stay stale.
        sendCC (*sp, 41, 60, 1);
        const auto sSecondaryDrain = sp->snapshot();
        require (sSecondaryDrain->sequence.tracks[0].midiNote == 60
                 && ! sp->hasPendingHostOrAudioChanges()
                 && sp->stateVersion() > sHost->snapshotVersion,
                 "V3-15: Secondary snapshot draining non-APVTS op must leave stateVersion > prior snapshotVersion");
    }

    // 16. Proportional host fader division across arbitrary activeZones / end-zones (zero upper dead-zone, hysteresis, 0-alloc, no sub-slot voice cutoff).
    {
        auto fp = std::make_unique<SliderRhythmMidiProcessor>();
        TestPlayHead ph;
        ph.bpm = 120.0;
        ph.ppq = 0.0;
        ph.playing = true;
        fp->setPlayHead (&ph);
        fp->prepareToPlay (48000.0, 256);

        // Configure Track 0 = 8 slots (0..8..T, 10 entries, span=9) and Track 1 = 7 slots (0..7..T, 9 entries, span=8).
        fp->setTrackActiveZones (0, 8);
        fp->setTrackActiveZones (1, 7);

        auto* p0 = fp->parameters().getParameter (SliderRhythmMidiProcessor::paramId (0, "slot"));
        auto* p1 = fp->parameters().getParameter (SliderRhythmMidiProcessor::paramId (1, "slot"));
        require (p0 != nullptr && p1 != nullptr && ! p0->isDiscrete() && ! p1->isDiscrete(),
                 "V3-16: Host slot parameters must be continuous [0..1] for smooth proportional division");

        // Default normalized value reflects current activeZones (Track 1 default slot 4 on span 8 = 0.50).
        require (std::abs (p0->getDefaultValue() - (4.0f / 9.0f)) < 1e-5f,
                 "V3-16: Track 0 (8 slots) default normalized value must be 4/9");
        require (std::abs (p1->getDefaultValue() - 0.5f) < 1e-5f,
                 "V3-16: Track 1 (7 slots) default normalized value must be 4/8 = 0.5");

        juce::AudioBuffer<float> audio (2, 256);
        juce::MidiBuffer midi;

        // Every single entry 0..9 on Track 0 and 0..8 on Track 1 is reached at its exact proportional % up to 100%.
        for (int s = 0; s <= 9; ++s) {
            const float norm = static_cast<float> (s) / 9.0f;
            p0->setValueNotifyingHost (norm);
            midi.clear();
            fp->processBlock (audio, midi);
            require (fp->snapshot()->sequence.tracks[0].slot == s,
                     "V3-16: Track 0 (8 slots) failed proportional host fader mapping");
        }
        for (int s = 0; s <= 8; ++s) {
            const float norm = static_cast<float> (s) / 8.0f;
            p1->setValueNotifyingHost (norm);
            midi.clear();
            fp->processBlock (audio, midi);
            require (fp->snapshot()->sequence.tracks[1].slot == s,
                     "V3-16: Track 1 (7 slots) failed proportional host fader mapping");
        }

        // At 80% fader throw on Track 1 (7 slots): must still be in rhythm zone (slot 6), NEVER prematurely clamped to TOP!
        p1->setValueNotifyingHost (0.76f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 6 && p1->getText (0.76f, 16) == "6",
                 "V3-16: Track 1 at 76% prematurely hit TOP instead of proportional slot 6");

        // End-zones OFF: only 3 rhythm slots (1..3, span=2) -> 0%=1, 50%=2, 100%=3.
        fp->setTrackActiveZones (2, 3);
        fp->setTrackBottomMode (2, sliderseq::EndZoneMode::off);
        fp->setTrackTopMode (2, sliderseq::EndZoneMode::off);
        auto* p2 = fp->parameters().getParameter (SliderRhythmMidiProcessor::paramId (2, "slot"));
        require (p2 != nullptr, "V3-16: Missing Track 2 slot param");
        const std::array<std::pair<float, int>, 3> threeZoneCases {{ { 0.0f, 1 }, { 0.5f, 2 }, { 1.0f, 3 } }};
        for (const auto& [norm, expectedSlot] : threeZoneCases) {
            p2->setValueNotifyingHost (norm);
            midi.clear();
            fp->processBlock (audio, midi);
            require (fp->snapshot()->sequence.tracks[2].slot == expectedSlot
                     && p2->getText (norm, 16) == juce::String (expectedSlot),
                     "V3-16: End-zones-OFF 3-slot track failed 0%/50%/100% division");
        }

        // Sub-slot analog fader movement inside the same slot must NOT cut off a sustained generated note or allocate heap memory.
        fp->edit ([] (auto& s) {
            auto& tr = s.sequence.tracks[1];
            tr.slot = 4;
            tr.gateTicks = 288.0; // Long 3/8 gate spanning multiple blocks
            tr.patterns[3].steps.fill (false);
            tr.patterns[3].steps[0] = true;
        });
        ph.ppq = 0.0;
        midi.clear();
        fp->processBlock (audio, midi);
        bool sawOnset = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn()) sawOnset = true;
        require (sawOnset, "V3-16: Expected beat-1 Note On on Track 1 Slot 4");

        // Move DAW host fader within Slot 4's proportional band (0.50 -> 0.52 -> 0.48) and across hysteresis band (0.5625 + 0.005 = 0.5675 stays 4):
        gAllocationCount = 0;
        gCountAllocations = true;
        int prematureNoteOffs = 0;
        int blockIdx = 1;
        for (float subNorm : { 0.52f, 0.48f, 0.567f }) {
            p1->setValue (subNorm);
            p1->sendValueChangedMessageToListeners (subNorm);
            midi.clear();
            ph.ppq = blockIdx * (256.0 * 120.0 / (60.0 * 48000.0));
            ++blockIdx;
            fp->processBlock (audio, midi);
            for (const auto m : midi)
                if (m.getMessage().isNoteOff()) ++prematureNoteOffs;
        }
        gCountAllocations = false;
        require (gAllocationCount == 0, "V3-16: Proportional host fader modulation allocated heap memory on audio thread");
        require (prematureNoteOffs == 0 && fp->snapshot()->sequence.tracks[1].slot == 4,
                 "V3-16: Sub-slot fader movement or hysteresis band falsely retriggered/cut off active voice");

        // Crossing past hysteresis (0.58 > 0.5725) transitions cleanly to Slot 5 and flushes the old note cleanly!
        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        midi.clear();
        ph.ppq = blockIdx * (256.0 * 120.0 / (60.0 * 48000.0));
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16: Crossing proportional boundary failed to advance Track 1 from Slot 4 to Slot 5");

        // Save/reload round-trip preserves exact activeZones, slot, and proportional APVTS value.
        juce::MemoryBlock stateBlob;
        fp->getStateInformation (stateBlob);
        auto reloaded = std::make_unique<SliderRhythmMidiProcessor>();
        reloaded->setStateInformation (stateBlob.getData(), static_cast<int> (stateBlob.getSize()));
        auto* rp1 = reloaded->parameters().getParameter (SliderRhythmMidiProcessor::paramId (1, "slot"));
        require (reloaded->snapshot()->sequence.tracks[1].activeZones == 7
                 && reloaded->snapshot()->sequence.tracks[1].slot == 5
                 && rp1 != nullptr
                 && std::abs (rp1->getValue() - (5.0f / 8.0f)) < 1e-5f,
                 "V3-16: Save/reload failed to preserve proportional APVTS value for 7-slot track");

        // 16a: Cross-thread hysteresis parity (audio 0.58 -> 0.56 before snapshot(), even when message baseline was pre-seeded at 0.56).
        // On Track 1 (7 active zones + BOT + TOP, span=8), 4<->5 midpoint is 0.5625 with hysteresis [0.5525..0.5725].
        fp->edit ([] (auto& s) {
            for (int t = 0; t < s.sequence.trackCount; ++t)
                s.sequence.tracks[static_cast<size_t> (t)].muted = (t != 1);
            auto& tr = s.sequence.tracks[1];
            tr.slot = 4;
            tr.midiChannel = 10;
            tr.midiNote = 38;
            tr.gateTicks = 12.0;
            tr.patterns[3].grid = 16;
            tr.patterns[3].subdivision = 16;
            tr.patterns[3].length = 16;
            tr.patterns[3].steps.fill (false);
            tr.patterns[3].steps[0] = true; // Slot 4 fires on step 0 (0.00 PPQ)
            tr.patterns[4].grid = 16;
            tr.patterns[4].subdivision = 16;
            tr.patterns[4].length = 16;
            tr.patterns[4].steps.fill (false);
            tr.patterns[4].steps[1] = true; // Slot 5 fires on step 1 (0.25 PPQ)
        });
        ph.playing = false;
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 4,
                 "V3-16a: Pre-seeded 0.56 inside hysteresis from Slot 4 must remain Slot 4");

        // Rapid host spike 0.56 -> 0.58 -> 0.56 across two audio blocks with NO intervening snapshot():
        gAllocationCount = 0;
        gCountAllocations = true;
        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        midi.clear();
        fp->processBlock (audio, midi);
        gCountAllocations = false;
        require (gAllocationCount == 0, "V3-16a: Cross-thread host slot hysteresis sync allocated heap memory");
        require (fp->hasPendingHostOrAudioChanges(),
                 "V3-16a: Pending audio-resolved hysteresis slot transition must be visible even when raw returned to 0.56");
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16a: Message snapshot diverged to Slot 4 after audio 0.58 -> 0.56 hysteresis transition to Slot 5");
        require (! fp->hasPendingHostOrAudioChanges(),
                 "V3-16a: Pending flag must clear once snapshot adopts audio-resolved Slot 5");

        juce::MemoryBlock hystBlob;
        fp->getStateInformation (hystBlob);
        auto hystReloaded = std::make_unique<SliderRhythmMidiProcessor>();
        hystReloaded->setStateInformation (hystBlob.getData(), static_cast<int> (hystBlob.getSize()));
        require (hystReloaded->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16a: Saved project state must persist Slot 5 after 0.58 -> 0.56 hysteresis settle");

        // An unrelated UI edit on Track 0 must NOT revert Track 1 audio playback from Slot 5 back to Slot 4!
        fp->edit ([] (auto& s) {
            s.sequence.tracks[0].patterns[0].steps[0] = ! s.sequence.tracks[0].patterns[0].steps[0];
        });
        ph.playing = true;
        ph.ppq = 0.0;
        bool sawStep0Hit = false;
        bool sawStep1Hit = false;
        const double ppqPerBlock = 256.0 * 120.0 / (60.0 * 48000.0);
        for (int b = 0; b < 32; ++b) {
            midi.clear();
            fp->processBlock (audio, midi);
            for (const auto m : midi) {
                const auto msg = m.getMessage();
                if (msg.isNoteOn() && msg.getNoteNumber() == 38) {
                    if (ph.ppq < 0.15) sawStep0Hit = true;
                    if (ph.ppq >= 0.20 && ph.ppq < 0.35) sawStep1Hit = true;
                }
            }
            ph.ppq += ppqPerBlock;
        }
        require (! sawStep0Hit && sawStep1Hit && fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16a: Unrelated UI edit reverted audio playback from Slot 5 back to Slot 4");

        // 16b: Split thread observation (0.58 on audio thread, then 0.56 observed by snapshot() before next processBlock).
        ph.playing = false;
        fp->setHostParamValue (1, "slot", 4.0f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16b: Snapshot observing 0.56 after audio 0.58 must retain Slot 5");
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16b: Subsequent audio block at 0.56 must stay on Slot 5");

        // 16c: Reverse offline direction (pre-seeded 0.56 on Slot 4, then 0.58 -> snapshot() and 0.56 -> snapshot() while idle, then processBlock).
        fp->setHostParamValue (1, "slot", 4.0f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16c: Baseline must start at Slot 4 @ 0.56");

        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        require (fp->snapshot()->sequence.tracks[1].slot == 5, "V3-16c: Offline 0.58 snapshot must advance to Slot 5");
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        require (fp->snapshot()->sequence.tracks[1].slot == 5, "V3-16c: Offline 0.56 snapshot must retain Slot 5");

        ph.playing = true;
        ph.ppq = 0.24;
        sawStep1Hit = false;
        for (int b = 0; b < 6; ++b) {
            midi.clear();
            fp->processBlock (audio, midi);
            for (const auto m : midi)
                if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 38)
                    sawStep1Hit = true;
            ph.ppq += ppqPerBlock;
        }
        require (sawStep1Hit && fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16c: Audio thread failed to adopt offline message-resolved Slot 5 when raw returned to 0.56");

        // 16d: Mapped MIDI CC slot jump immediately after host 0.58 -> 0.56 hysteresis settle must NOT be clobbered by audioHostSlotState.
        ph.playing = false;
        fp->edit ([] (auto& s) {
            s.sequence.tracks[1].slot = 4;
            s.bindings[1][SliderRhythmMidiProcessor::slot] = {
                29, 1, SliderRhythmMidiProcessor::BindingKind::cc, SliderRhythmMidiProcessor::TriggerMode::toggle, false
            };
        });
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        midi.clear();
        fp->processBlock (audio, midi);
        // Before snapshot() drains 0.58 -> 0.56 (Slot 5), send mapped CC 29 = 112 (-> Slot 7 on 0..8 range):
        sendCC (*fp, 29, 112, 1);
        require (fp->snapshot()->sequence.tracks[1].slot == 7,
                 "V3-16d: Audio-side MIDI CC slot jump was clobbered by prior host hysteresis ledger");
        fp->syncAudioCcToApvts();
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 7
                 && std::abs (p1->getValue() - (7.0f / 8.0f)) < 1e-5f,
                 "V3-16d: CC writeback after host hysteresis failed to settle Track 1 at Slot 7 (7/8)");

        // 16e: >4096 host raw updates with editor closed (zero intervening snapshots) must NEVER wrap/alias an older message record.
        ph.playing = false;
        fp->edit ([] (auto& s) {
            s.sequence.tracks[1].slot = 4;
            s.sequence.tracks[1].gateTicks = 288.0;
        });
        midi.clear();
        fp->processBlock (audio, midi);
        // Leave a message-thread record at Slot 4 / 0.56, then never call snapshot() again across >4100 raw transitions:
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16e: Expected initial Slot 4 @ 0.56 message record");

        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        midi.clear();
        fp->processBlock (audio, midi);

        juce::AudioBuffer<float> tinyAudio (2, 16);
        const double ppqPerTinyBlock = 16.0 * 120.0 / (60.0 * 48000.0);
        gAllocationCount = 0;
        gCountAllocations = true;
        for (int step = 0; step < 4092; ++step) {
            const float v = (step & 1) == 0 ? 0.561f : 0.56f;
            p1->setValue (v);
            p1->sendValueChangedMessageToListeners (v);
            midi.clear();
            fp->processBlock (tinyAudio, midi);
        }

        // Start a sustained Slot 5 note (step 1 @ 0.25 PPQ) right before crossing 4096 raw updates,
        // then cross 4096..4112 with both alternating 0.56/0.561 and unchanged blocks:
        ph.playing = true;
        ph.ppq = 0.25;
        midi.clear();
        fp->processBlock (tinyAudio, midi);
        ph.ppq += ppqPerTinyBlock;
        bool startedSlot5Voice = false;
        for (const auto m : midi)
            if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 38)
                startedSlot5Voice = true;
        require (startedSlot5Voice, "V3-16e: Expected Slot 5 sustained Note On at 0.25 PPQ before 4096 crossing");

        int wrapNoteOffs = 0;
        for (int step = 0; step < 24; ++step) {
            if ((step % 3) != 2) {
                const float v = (step & 1) == 0 ? 0.561f : 0.56f;
                p1->setValue (v);
                p1->sendValueChangedMessageToListeners (v);
            }
            midi.clear();
            fp->processBlock (tinyAudio, midi);
            ph.ppq += ppqPerTinyBlock;
            for (const auto m : midi)
                if (m.getMessage().isNoteOff() && m.getMessage().getNoteNumber() == 38)
                    ++wrapNoteOffs;
        }
        gCountAllocations = false;
        require (gAllocationCount == 0, "V3-16e: Long-running host hysteresis updates allocated heap memory");
        require (wrapNoteOffs == 0 && fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16e: Stale message slot record aliased after 4096 sequence steps and reverted Slot 5 to Slot 4");

        // 16f: Learned MIDI CC selects Slot 4 and its 0.50 writeback is acknowledged on audio thread;
        // subsequent offline host 0.58 -> snapshot() -> 0.56 -> snapshot() MUST advance resuming audio to Slot 5!
        ph.playing = false;
        midi.clear();
        fp->processBlock (audio, midi);
        sendCC (*fp, 29, 64, 1); // CC 64 -> Slot 4 on 0..8 range
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16f: Expected learned CC 64 to select Slot 4");
        fp->syncAudioCcToApvts();
        midi.clear();
        fp->processBlock (audio, midi); // Acknowledges 0.50 writeback on audio thread

        // While audio is idle, host moves 0.50 -> 0.58 -> 0.56 with a snapshot after each:
        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        require (fp->snapshot()->sequence.tracks[1].slot == 5, "V3-16f: Offline 0.58 after CC must advance snapshot to Slot 5");
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        require (fp->snapshot()->sequence.tracks[1].slot == 5, "V3-16f: Offline 0.56 after CC must retain Slot 5");

        ph.playing = true;
        ph.ppq = 0.24;
        sawStep1Hit = false;
        for (int b = 0; b < 6; ++b) {
            midi.clear();
            fp->processBlock (audio, midi);
            for (const auto m : midi)
                if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 38)
                    sawStep1Hit = true;
            ph.ppq += ppqPerBlock;
        }
        require (sawStep1Hit && fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16f: Leftover CC guard rejected post-CC offline message hysteresis and reverted Slot 5 to Slot 4");

        // 16g: Unconsumed CC writeback superseded by an immediate host move before processBlock must retire cleanly,
        // and text-to-value conversion accepts S05, SLOT 5, normalized decimals, T:THRU, and 0:MUTE.
        ph.playing = false;
        midi.clear();
        fp->processBlock (audio, midi);
        sendCC (*fp, 29, 80, 1); // CC 80 -> Slot 5 (5/8 = 0.625)
        fp->syncAudioCcToApvts(); // Stores writeback (seq, 0.625) and writes 0.625 to APVTS
        // Before processBlock consumes 0.625 writeback, host automation moves APVTS to 0.50 (Slot 4):
        p1->setValue (0.50f);
        p1->sendValueChangedMessageToListeners (0.50f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16g: Host 0.50 override must reach Slot 4");
        // Now host moves APVTS to 0.625 (Slot 5) — must NOT be swallowed as the retired 0.625 CC writeback!
        p1->setValue (0.625f);
        p1->sendValueChangedMessageToListeners (0.625f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16g: Unconsumed CC writeback was not retired when superseded and swallowed later host move to 0.625");

        require (std::abs (p1->getValueForText ("S05") - 0.625f) < 1e-5f
                 && std::abs (p1->getValueForText ("SLOT 5") - 0.625f) < 1e-5f
                 && std::abs (p1->getValueForText ("0.625") - 0.625f) < 1e-5f
                 && std::abs (p1->getValueForText ("T:THRU") - 1.0f) < 1e-5f
                 && std::abs (p1->getValueForText ("0:MUTE") - 0.0f) < 1e-5f,
                 "V3-16g: Slot parameter valueFromString failed on S05 / SLOT 5 / decimal / T:THRU / 0:MUTE");

        // 16h: Learned CC superseded by a host write before snapshot() must preserve the audio thread's live slot baseline
        // so snapshot() is observationally transparent (never reverting 0.57 back to stale Slot 4).
        ph.playing = false;
        fp->setHostParamValue (1, "slot", 4.0f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16h: Baseline must start at Slot 4");

        // Audio processes 0.58 -> 0.56 without a snapshot (settling on Slot 5), then receives learned CC 112 (Slot 7):
        p1->setValue (0.58f);
        p1->sendValueChangedMessageToListeners (0.58f);
        midi.clear();
        fp->processBlock (audio, midi);
        p1->setValue (0.56f);
        p1->sendValueChangedMessageToListeners (0.56f);
        midi.clear();
        fp->processBlock (audio, midi);
        sendCC (*fp, 29, 112, 1); // Slot 7

        // Before another audio block runs, host writes 0.57 (inside 4<->5 hysteresis [0.5525..0.5725]) and calls snapshot():
        // CC 112 is rejected because APVTS moved away from 0.56, and resolving 0.57 from audio's live Slot 7 baseline yields Slot 5!
        p1->setValue (0.57f);
        p1->sendValueChangedMessageToListeners (0.57f);
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16h: Snapshot after rejected CC lost audio hysteresis baseline and reverted 0.57 to stale Slot 4");

        ph.playing = true;
        ph.ppq = 0.24;
        sawStep1Hit = false;
        for (int b = 0; b < 6; ++b) {
            midi.clear();
            fp->processBlock (audio, midi);
            for (const auto m : midi)
                if (m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 38)
                    sawStep1Hit = true;
            ph.ppq += ppqPerBlock;
        }
        require (sawStep1Hit && fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16h: Audio playback after rejected-CC snapshot failed to play Slot 5");

        // Adjacent CC variant: start at Slot 4, learned CC 96 selects Slot 6, then host writes 0.68 (inside 5<->6 hysteresis [0.6775..0.6975]):
        // both audio-without-snapshot and snapshot-before-audio must retain Slot 6!
        ph.playing = false;
        fp->setHostParamValue (1, "slot", 4.0f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16h: Expected reset to Slot 4");
        sendCC (*fp, 29, 96, 1); // CC 96 -> Slot 6 on 0..8 range
        p1->setValue (0.68f);
        p1->sendValueChangedMessageToListeners (0.68f);
        require (fp->snapshot()->sequence.tracks[1].slot == 6,
                 "V3-16h: Adjacent rejected-CC hysteresis baseline failed to retain Slot 6 at 0.68");
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 6,
                 "V3-16h: Subsequent audio block at 0.68 must stay on Slot 6");

        // 16i: Concurrent two-thread bracketed sampling stress (prevents stale pre-spike 0.54 sample from being stamped
        // with post-spike audioSlotSeq and reverting audio playback from Slot 5 back to Slot 4).
        fp->setHostParamValue (1, "slot", 4.0f);
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 4, "V3-16i: Baseline must start at Slot 4");

        std::atomic<bool> workerDone { false };
        std::thread audioWorker ([&]() {
            juce::AudioBuffer<float> wAudio (2, 32);
            juce::MidiBuffer wMidi;
            for (int iter = 0; iter < 600; ++iter) {
                p1->setValue (0.54f);
                p1->sendValueChangedMessageToListeners (0.54f);
                wMidi.clear();
                fp->processBlock (wAudio, wMidi);
                p1->setValue (0.58f);
                p1->sendValueChangedMessageToListeners (0.58f);
                wMidi.clear();
                fp->processBlock (wAudio, wMidi);
                p1->setValue (0.56f);
                p1->sendValueChangedMessageToListeners (0.56f);
                wMidi.clear();
                fp->processBlock (wAudio, wMidi);
            }
            workerDone.store (true, std::memory_order_release);
        });

        while (! workerDone.load (std::memory_order_acquire)) {
            (void) fp->hasPendingHostOrAudioChanges();
            (void) fp->snapshot();
        }
        audioWorker.join();

        // Audio worker finished on 0.58 -> 0.56 (Slot 5). Neither an unchanged audio block nor subsequent snapshots may revert to 4!
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 5,
                 "V3-16i: Concurrent snapshot interleaved with 0.54 -> 0.58 -> 0.56 stamped a stale Slot 4 record onto latest audioSeq");
        midi.clear();
        fp->processBlock (audio, midi);
        require (fp->snapshot()->sequence.tracks[1].slot == 5 && ! fp->hasPendingHostOrAudioChanges(),
                 "V3-16i: Post-concurrency quiescent state failed to settle cleanly on Slot 5");
    }
}
