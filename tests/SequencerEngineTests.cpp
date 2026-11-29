#include "../Source/SequencerEngine.h"
#include "../Source/DrumMaps.h"
#include "../Source/UpstreamCompatibility.h"
#include <cassert>
#include <cmath>
#include <iostream>

using namespace sliderseq;

static int countOns (const std::vector<Event>& events, int track) {
    return static_cast<int> (std::count_if (events.begin(), events.end(), [=] (const auto& e) { return e.noteOn && e.trackIndex == track; }));
}

int main() {
    auto state = makeDefaultState();
    assert (state.trackCount == 4);
    assert (state.globalSwing == 0);
    assert (state.swingGrid == SwingGrid::sixteenth);
    assert (state.tracks[0].slot == defaultTrackSlot && state.tracks[0].activeZones == 12
            && state.tracks[0].groove == 100 && state.tracks[0].modAmount == 0);
    assert (state.tracks[0].midiNote == 36 && state.tracks[1].midiNote == 38);
    assert (state.tracks[2].midiNote == 42 && state.tracks[3].midiNote == 46);

    // Default Kick (Four on floor: 0,4,8,12), Snare (Backbeat 2/4: 4,12), and Open HH (Offbeat 8ths: 2,6,10,14)
    // at 100% track swing must have ZERO timing drift across all 16TH Global Swing values (both early & late).
    for (int gs : { -100, -50, -25, 0, 25, 50, 100 }) {
        auto kit = makeDefaultState();
        kit.globalSwing = gs;
        const auto evs = render (kit, 0, ticksPerBar);
        std::vector<double> kickTicks, snareTicks, openHhTicks;
        for (const auto& e : evs) {
            if (! e.noteOn) continue;
            if (e.trackIndex == 0) kickTicks.push_back (e.absoluteTick);
            else if (e.trackIndex == 1) snareTicks.push_back (e.absoluteTick);
            else if (e.trackIndex == 3) openHhTicks.push_back (e.absoluteTick);
        }
        assert ((kickTicks == std::vector<double> { 0.0, 288.0, 576.0, 864.0 }));
        assert ((snareTicks == std::vector<double> { 288.0, 864.0 }));
        assert ((openHhTicks == std::vector<double> { 144.0, 432.0, 720.0, 1008.0 }));
    }

    // Slot 0 = EMPTY (live silent floor): emits 0 notes and does NOT choke Closed HH.
    {
        auto emptyCheck = makeDefaultState();
        emptyCheck.tracks[2].slot = 9; // Sixteenths (16 hits)
        emptyCheck.tracks[3].slot = 0; // OPEN HH pulled down to EMPTY
        const auto evs = render (emptyCheck, 0, ticksPerBar);
        assert (countOns (evs, 3) == 0);
        assert (countOns (evs, 2) == 16); // Not choked by an EMPTY Open HH track
    }

    // All twelve Open HH slots (1..12) must emit at 1x even when Closed HH is busy.
    state.tracks[2].slot = 9; // patterns[8] = Sixteenths
    const std::array<int, 12> expected { 1, 2, 2, 4, 3, 4, 3, 4, 4, 5, 7, 6 };
    for (int slot = 1; slot <= 12; ++slot) {
        state.tracks[3].slot = slot;
        const auto events = render (state, 0, ticksPerBar);
        assert (countOns (events, 3) == expected[static_cast<size_t> (slot - 1)]);
    }

    // Swing on Closed HH must not immediately choke a same-grid Open HH hit.
    state.swingGrid = SwingGrid::eighth;
    state.globalSwing = 10;
    state.tracks[2].groove = 100;
    state.tracks[3].groove = 0;
    state.tracks[3].slot = defaultTrackSlot; // Offbeat open ({2, 6, 10, 14})
    auto events = render (state, 0, ticksPerBar);
    assert (countOns (events, 3) == 4);
    assert (countOns (events, 2) == 12);
    const auto firstHalf = render (state, 0, ticksPerBar / 2.0);
    const auto secondHalf = render (state, ticksPerBar / 2.0, ticksPerBar);
    assert (countOns (firstHalf, 3) + countOns (secondHalf, 3) == 4);
    const auto afterSameGridHit = render (state, 440, 480);
    for (const auto& event : afterSameGridHit)
        assert (! (event.trackIndex == 2 && ! event.noteOn && std::abs (event.nominalTick - 432.0) < 1e-6));

    state.swingGrid = SwingGrid::sixteenth;
    state.globalSwing = 0;
    state.tracks[0].rate = 2.0;
    events = render (state, 0, ticksPerBar);
    assert (countOns (events, 0) == 8);
    state.tracks[0].rate = 1.0 / 3.0;
    events = render (state, 0, ticksPerBar);
    assert (countOns (events, 0) == 2);

    state.tracks[0].rate = 1.0;
    state.tracks[0].solo = true;
    events = render (state, 0, ticksPerBar);
    assert (countOns (events, 0) == 4 && countOns (events, 1) == 0);
    state.tracks[0].solo = false;
    state.tracks[0].muted = true;
    events = render (state, 0, ticksPerBar);
    assert (countOns (events, 0) == 0);

    state.tracks[0].muted = false;
    state.tracks[0].patterns[defaultTrackSlot - 1].length = 8;
    events = render (state, 0, ticksPerBar);
    assert (countOns (events, 0) == 4);

    state.trackCount = 16;
    state.tracks[15].patterns[defaultTrackSlot - 1].steps[0] = true;
    events = render (state, 0, ticksPerBar);
    assert (countOns (events, 15) == 1);

    auto expanded = makeDefaultState();
    expanded.trackCount = 1;
    auto& longBeat = expanded.tracks[0].patterns[defaultTrackSlot - 1];
    longBeat = makePattern ("Long beat", 16, { 0, 1 });
    longBeat.resize (64);
    longBeat.steps[63] = true;
    std::vector<double> onsets;
    for (const auto& event : render (expanded, 0, 4 * ticksPerBar + 100))
        if (event.noteOn)
            onsets.push_back (event.absoluteTick);
    assert ((onsets == std::vector<double> { 0, 72, 63 * 72, 64 * 72, 65 * 72 }));

    // Global Swing (negative=early pull, positive=late swing) x SwingGrid (16TH/8TH)
    // monotonic piecewise-linear warp across all grids.
    for (SwingGrid sg : { SwingGrid::sixteenth, SwingGrid::eighth }) {
        for (int globalSwingVal : { -100, -50, 50, 100 }) {
            for (int gridSize : { 12, 16, 32, 48, 64 }) {
                State swung;
                swung.trackCount = 1;
                swung.globalSwing = globalSwingVal;
                swung.swingGrid = sg;
                swung.tracks[0].slot = 1;
                swung.tracks[0].groove = 100;
                Pattern dense;
                dense.name = "All steps";
                dense.grid = dense.length = dense.subdivision = gridSize;
                for (int s = 0; s < gridSize; ++s) dense.steps[static_cast<size_t> (s)] = true;
                swung.tracks[0].patterns[0] = dense;
                std::vector<double> hits;
                for (const auto& event : render (swung, 0, ticksPerBar))
                    if (event.noteOn) hits.push_back (event.absoluteTick);
                assert (static_cast<int> (hits.size()) == gridSize);
                for (size_t i = 1; i < hits.size(); ++i)
                    assert (hits[i] > hits[i - 1] + 1e-6);
                if (sg == SwingGrid::sixteenth && gridSize == 16) {
                    assert (std::abs (hits[0] - 0.0) < 1e-6);
                    assert (std::abs (hits[2] - 144.0) < 1e-6);
                    if (globalSwingVal == 100) {
                        assert (std::abs (hits[1] - 108.0) < 1e-6); // late +36 (75%)
                        assert (std::abs (hits[3] - 252.0) < 1e-6);
                    } else if (globalSwingVal == -100) {
                        assert (std::abs (hits[1] - 36.0) < 1e-6);  // early -36 (25%)
                        assert (std::abs (hits[3] - 180.0) < 1e-6);
                    }
                }
                if (sg == SwingGrid::eighth && globalSwingVal == 100 && gridSize == 32) {
                    assert (std::abs (hits[4] - 216.0) < 1e-6);
                    assert (std::abs (hits[5] - 234.0) < 1e-6);
                }
                if (sg == SwingGrid::eighth && gridSize == 16) {
                    if (globalSwingVal == 100) {
                        assert (std::abs (hits[2] - 216.0) < 1e-6);
                        assert (std::abs (hits[3] - 252.0) < 1e-6);
                    } else if (globalSwingVal == -100) {
                        assert (std::abs (hits[2] - 72.0) < 1e-6);
                        assert (std::abs (hits[3] - 180.0) < 1e-6);
                    }
                }
            }
        }
    }

    // Per-track Swing % scales globalSwing cleanly for both late (+) and early (-) pull.
    {
        State scaled;
        scaled.trackCount = 3;
        scaled.swingGrid = SwingGrid::sixteenth;
        scaled.globalSwing = 100;
        for (int t = 0; t < 3; ++t) {
            scaled.tracks[static_cast<size_t> (t)].slot = 1;
            scaled.tracks[static_cast<size_t> (t)].patterns[0] = makePattern ("Off16", 16, { 1 }); // nominal 72
        }
        scaled.tracks[0].groove = 100; // +36 -> 108
        scaled.tracks[1].groove = 50;  // +18 -> 90
        scaled.tracks[2].groove = 0;   // +0  -> 72
        auto evs = render (scaled, 0, ticksPerBar);
        std::array<double, 3> times { -1.0, -1.0, -1.0 };
        for (const auto& e : evs)
            if (e.noteOn && times[static_cast<size_t> (e.trackIndex)] < 0.0)
                times[static_cast<size_t> (e.trackIndex)] = e.absoluteTick;
        assert (std::abs (times[0] - 108.0) < 1e-6);
        assert (std::abs (times[1] - 90.0) < 1e-6);
        assert (std::abs (times[2] - 72.0) < 1e-6);

        scaled.globalSwing = -100; // early pull: -36 -> 36, -18 -> 54, 0 -> 72
        evs = render (scaled, 0, ticksPerBar);
        times.fill (-1.0);
        for (const auto& e : evs)
            if (e.noteOn && times[static_cast<size_t> (e.trackIndex)] < 0.0)
                times[static_cast<size_t> (e.trackIndex)] = e.absoluteTick;
        assert (std::abs (times[0] - 36.0) < 1e-6);
        assert (std::abs (times[1] - 54.0) < 1e-6);
        assert (std::abs (times[2] - 72.0) < 1e-6);
    }

    // Host-timeline swing aligns hits across different track rates at shared nominal ticks.
    {
        State crossRate;
        crossRate.trackCount = 2;
        crossRate.swingGrid = SwingGrid::eighth;
        crossRate.globalSwing = 100;
        crossRate.tracks[0].slot = 1;
        crossRate.tracks[0].rate = 0.5;
        crossRate.tracks[0].groove = 100;
        crossRate.tracks[0].patterns[0] = makePattern ("Half", 16, { 1 }); // phase=72 -> nominal=144
        crossRate.tracks[1].slot = 1;
        crossRate.tracks[1].rate = 2.0;
        crossRate.tracks[1].groove = 100;
        crossRate.tracks[1].patterns[0] = makePattern ("Double", 16, { 4 }); // phase=288 -> nominal=144
        const auto aligned = render (crossRate, 0, ticksPerBar);
        double t0 = -1.0, t1 = -1.0;
        for (const auto& event : aligned) {
            if (event.noteOn && event.trackIndex == 0 && t0 < 0.0) t0 = event.absoluteTick;
            if (event.noteOn && event.trackIndex == 1 && t1 < 0.0) t1 = event.absoluteTick;
        }
        assert (std::abs (t0 - 216.0) < 1e-6 && std::abs (t1 - 216.0) < 1e-6);
    }

    // Unified track semantics: XO CLAP (track 3) must NOT suppress SNARE (track 2); OPEN HH (5) suppresses CLOSED HH (4).
    {
        auto xo = makeDefaultState();
        drummaps::apply (xo, drummaps::Preset::xo);
        assert (xo.trackCount == 8);
        for (int i = 2; i <= 5; ++i) xo.tracks[static_cast<size_t> (i)].slot = 1;
        xo.tracks[2].patterns[0] = makePattern ("Snare 2/4", 16, { 4, 12 });
        xo.tracks[3].patterns[0] = makePattern ("Clap 2/4", 16, { 4, 12 });
        xo.tracks[4].patterns[0] = makePattern ("CH 16ths", 16, { 0, 2, 4, 6, 8, 10, 12, 14 });
        xo.tracks[5].patterns[0] = makePattern ("OH offbeat", 16, { 2, 6, 10, 14 });
        const auto xoEvents = render (xo, 0, ticksPerBar);
        assert (countOns (xoEvents, 2) == 2);
        assert (countOns (xoEvents, 3) == 2);
        assert (countOns (xoEvents, 5) == 4);
        assert (countOns (xoEvents, 4) == 4);
    }

    // Arbitrary track chokeMask, gateTicks, modShape, velocityScale, and stepModulatedVelocity parity.
    {
        auto custom = makeDefaultState();
        drummaps::apply (custom, drummaps::Preset::drumRack16);
        assert (custom.trackCount == 16 && custom.tracks[15].midiNote == 51);
        custom.tracks[0].slot = 1;
        custom.tracks[7].slot = 1;
        custom.tracks[0].patterns[0] = makePattern ("Beat", 16, { 0, 4, 8, 12 });
        custom.tracks[7].patterns[0] = makePattern ("Choker", 16, { 4, 12 }, 0.5f);
        custom.tracks[7].chokeMask = static_cast<uint16_t> (1u << 0);
        custom.tracks[7].gateTicks = 144.0;
        custom.tracks[7].modShape = ModShape::rampDown;
        custom.tracks[7].modAmount = 0;
        custom.tracks[7].velocity = 100;
        for (int i = 1; i < 16; ++i)
            if (i != 7) custom.tracks[static_cast<size_t> (i)].muted = true;
        const auto evs = render (custom, 0, ticksPerBar);
        assert (countOns (evs, 0) == 2);
        assert (countOns (evs, 7) == 2);
        double on7 = -1.0, off7 = -1.0;
        int vel7 = 0;
        for (const auto& e : evs) {
            if (e.trackIndex == 7 && e.noteOn && on7 < 0.0) { on7 = e.absoluteTick; vel7 = e.velocity; }
            if (e.trackIndex == 7 && ! e.noteOn && off7 < 0.0) { off7 = e.absoluteTick; }
        }
        assert (vel7 == 50);
        assert (vel7 == stepModulatedVelocity (custom.tracks[7], custom.tracks[7].patterns[0], 4));
        assert (std::abs ((off7 - on7) - 144.0) < 1e-6);
    }

    // 3-Zone fader classification & pre-M/S input routing checks.
    {
        assert (trackMinSlot (EndZoneMode::off) == 1 && trackMinSlot (EndZoneMode::block) == 0 && trackMinSlot (EndZoneMode::thru) == 0);
        assert (trackMaxSlot (6, EndZoneMode::off) == 6 && trackMaxSlot (6, EndZoneMode::thru) == 7 && trackMaxSlot (6, EndZoneMode::block) == 7);
        assert (! isTrackGeneratingZone (0, 6, EndZoneMode::block, EndZoneMode::thru));
        assert (isTrackGeneratingZone (1, 6, EndZoneMode::block, EndZoneMode::thru));
        assert (isTrackGeneratingZone (6, 6, EndZoneMode::block, EndZoneMode::thru));
        assert (! isTrackGeneratingZone (7, 6, EndZoneMode::block, EndZoneMode::thru));
        assert (trackPassesInputPreMute (7, 6, EndZoneMode::block, MidRouteMode::gen, EndZoneMode::thru));
        assert (! trackPassesInputPreMute (7, 6, EndZoneMode::block, MidRouteMode::gen, EndZoneMode::block));
        assert (! trackPassesInputPreMute (3, 6, EndZoneMode::block, MidRouteMode::gen, EndZoneMode::thru));
        assert (trackPassesInputPreMute (3, 6, EndZoneMode::block, MidRouteMode::genPlusThru, EndZoneMode::thru));
        assert (! trackPassesInputPreMute (0, 6, EndZoneMode::block, MidRouteMode::gen, EndZoneMode::thru));
        assert (trackPassesInputPreMute (0, 6, EndZoneMode::thru, MidRouteMode::gen, EndZoneMode::thru));

        // Top THRU end-zone must emit 0 generated notes and not choke other tracks.
        auto topCheck = makeDefaultState();
        topCheck.tracks[2].slot = 9; // Sixteenths (16 hits)
        topCheck.tracks[3].activeZones = 6;
        topCheck.tracks[3].topMode = EndZoneMode::thru;
        topCheck.tracks[3].slot = 7; // Top THRU detent
        const auto evs = render (topCheck, 0, ticksPerBar);
        assert (countOns (evs, 3) == 0);
        assert (countOns (evs, 2) == 16);
    }

    // Per-track Macro modes: BUILD, DENSITY (thin / ghost+ratchet), ROLL, HUMAN, and direct target modes.
    {
        auto mState = makeDefaultState();
        mState.trackCount = 1;
        mState.tracks[0].slot = 1;
        mState.tracks[0].velocity = 80;
        mState.tracks[0].modAmount = 80;
        mState.tracks[0].patterns[0] = makePattern ("Eighths", 16, { 0, 2, 4, 6, 8, 10, 12, 14 });
        const int baseHits = countOns (render (mState, 0, ticksPerBar), 0);
        assert (baseHits == 8);

        // BUILD preset (5 zones): 0% unchanged, 95% shortens to 1-step & reaches 2x -> 32 hits at high velocity.
        applyMacroZonePreset (mState.tracks[0], MacroZonePreset::build);
        mState.tracks[0].macroValue = 0;
        assert (countOns (render (mState, 0, ticksPerBar), 0) == 8);
        mState.tracks[0].macroValue = 95;
        const auto buildEvs = render (mState, 0, ticksPerBar);
        assert (countOns (buildEvs, 0) == 32);
        for (const auto& e : buildEvs)
            if (e.noteOn) assert (e.velocity >= 115);

        // DENSITY- / DENSITY+ unipolar presets: 0% neutral (8 hits), DENSITY- thins (<8, >=1), DENSITY+ adds ghost+ratchet (>8).
        applyMacroZonePreset (mState.tracks[0], MacroZonePreset::densityDn);
        mState.tracks[0].macroValue = 0;
        assert (countOns (render (mState, 0, ticksPerBar), 0) == 8);
        mState.tracks[0].macroValue = 80;
        const int thinHits = countOns (render (mState, 0, ticksPerBar), 0);
        assert (thinHits >= 1 && thinHits < 8);
        applyMacroZonePreset (mState.tracks[0], MacroZonePreset::densityUp);
        mState.tracks[0].macroValue = 85;
        const int denseHits = countOns (render (mState, 0, ticksPerBar), 0);
        assert (denseHits > 8);

        // ROLL preset (2 zones with 0..5% deadzone): 0..5% neutral, 95% = 2x 1-step roll (32 hits).
        applyMacroZonePreset (mState.tracks[0], MacroZonePreset::roll);
        mState.tracks[0].macroValue = 0;
        assert (countOns (render (mState, 0, ticksPerBar), 0) == 8);
        mState.tracks[0].macroValue = 5; // inside deadzone edge
        assert (countOns (render (mState, 0, ticksPerBar), 0) == 8);
        mState.tracks[0].macroValue = 95;
        assert (countOns (render (mState, 0, ticksPerBar), 0) == 32);

        // TIGHTEN & HUMANIZE unipolar presets: 0% unchanged, 100% tightens swing to 0% or loosens humanize deterministically.
        mState.globalSwing = 80;
        mState.tracks[0].groove = 100;
        applyMacroZonePreset (mState.tracks[0], MacroZonePreset::tighten);
        mState.tracks[0].macroValue = 100;
        const auto tightEff = computeEffectiveTrack (mState.tracks[0], 16, 16);
        assert (tightEff.groove == 0 && tightEff.humanLoose == 0.0);
        applyMacroZonePreset (mState.tracks[0], MacroZonePreset::humanize);
        mState.tracks[0].macroValue = 100;
        const auto looseEff = computeEffectiveTrack (mState.tracks[0], 16, 16);
        assert (looseEff.humanLoose > 0.9);
        assert (countOns (render (mState, 0, ticksPerBar), 0) == 8);

        // Multi-zone deadzone + 8-zone + sequential chaining + SLOT / VSCL / GATE tests!
        auto& zt = mState.tracks[0];
        zt.velocity = 60;
        zt.modAmount = 10;
        zt.groove = 20;
        zt.gateTicks = 24.0;
        zt.rate = 1.0;
        zt.slot = 1;
        zt.patterns[0].velocityScale = 1.0f;
        zt.macroZoneCount = 8;
        zt.macroZones = {{
            { 20, 60, MacroTarget::velocity, 120 },  // deadzone 0..20%, ramp 60->120 across 20..60%, hold 120 above 60%
            { 60, 100, MacroTarget::velocity, 40 },  // chains from 120 down to 40 across 60..100%!
            { 10, 50, MacroTarget::modAmount, 90 },
            { 25, 75, MacroTarget::swing, 100 },
            { 30, 80, MacroTarget::gate, 6 },        // 3/16 = 216 ticks
            { 40, 80, MacroTarget::velScale, 180 },  // 1.8x
            { 50, 90, MacroTarget::slot, 5 },
            { 70, 70, MacroTarget::rate, 3 }         // step switch at 70%: instant 2x!
        }};

        // Inside deadzone (15%): velocity untouched (60), slot untouched (1), rate untouched (1.0)
        zt.macroValue = 15;
        auto e15 = computeEffectiveTrackForPattern (zt, zt.patterns[0]);
        assert (e15.velocity == 60 && e15.slot == 1 && std::abs (e15.rate - 1.0) < 1e-6);

        // Midpoint of Zone 1 (40%): velocity = 90 (halfway 60..120), rate still 1.0 (< 70%)
        zt.macroValue = 40;
        auto e40 = computeEffectiveTrackForPattern (zt, zt.patterns[0]);
        assert (e40.velocity == 90 && e40.slot == 1 && std::abs (e40.rate - 1.0) < 1e-6);

        // Peak of Zone 1 / start of Zone 2 (60%): velocity = 120
        zt.macroValue = 60;
        auto e60 = computeEffectiveTrackForPattern (zt, zt.patterns[0]);
        assert (e60.velocity == 120 && e60.modAmount == 90);

        // Step switch at 70%: rate jumps to 2x, velocity starts descending (120 -> 40, 25% = 100), slot midway (1 -> 5, 50% = 3)
        zt.macroValue = 70;
        auto e70 = computeEffectiveTrackForPattern (zt, zt.patterns[0]);
        assert (e70.velocity == 100 && std::abs (e70.rate - 2.0) < 1e-6 && e70.slot == 3);

        // Full 100%: all 8 zones held at their destinations
        zt.macroValue = 100;
        auto e100 = computeEffectiveTrackForPattern (zt, zt.patterns[0]);
        assert (e100.velocity == 40 && e100.modAmount == 90 && e100.groove == 100
                && std::abs (e100.gateTicks - 216.0) < 1e-6
                && std::abs (e100.velocityScale - 1.8f) < 1e-4f
                && e100.slot == 5 && std::abs (e100.rate - 2.0) < 1e-6);
    }

    // Regression: semantic zone preservation on activeZones / preset change (MID never spills into TOP).
    {
        // Track at MID slot 6 with 12 zones + TOP:THRU shrinks to 4 zones -> must stay MID slot 4, NOT TOP slot 5!
        assert (remapSlotForConfigChange (6, 12, EndZoneMode::block, EndZoneMode::thru, 4, EndZoneMode::block, EndZoneMode::thru) == 4);
        // Track at TOP (13) stays TOP (5) when shrinking 12 -> 4, or clamps to 4 if new TOP is OFF.
        assert (remapSlotForConfigChange (13, 12, EndZoneMode::block, EndZoneMode::thru, 4, EndZoneMode::block, EndZoneMode::thru) == 5);
        assert (remapSlotForConfigChange (13, 12, EndZoneMode::block, EndZoneMode::thru, 4, EndZoneMode::block, EndZoneMode::off) == 4);
        // Track at BOT (0) stays BOT (0) or moves to 1 if new BOT is OFF.
        assert (remapSlotForConfigChange (0, 12, EndZoneMode::block, EndZoneMode::thru, 4, EndZoneMode::thru, EndZoneMode::thru) == 0);
        assert (remapSlotForConfigChange (0, 12, EndZoneMode::block, EndZoneMode::thru, 4, EndZoneMode::off, EndZoneMode::thru) == 1);
    }

    // Regression: BUILD / ROLL on sparse Backbeat Snare ({4, 12}) anchors onto first active step instead of going silent.
    {
        auto snareBuild = makeDefaultState();
        snareBuild.trackCount = 2;
        snareBuild.tracks[0].muted = true;
        snareBuild.tracks[1].slot = defaultTrackSlot; // Backbeat 2/4: steps {4, 12} (step 0 is empty!)
        applyMacroZonePreset (snareBuild.tracks[1], MacroZonePreset::build);
        snareBuild.tracks[1].macroValue = 95; // 1-step 2x climax roll
        const auto buildSnareEvs = render (snareBuild, 0, ticksPerBar);
        assert (countOns (buildSnareEvs, 1) == 32);

        applyMacroZonePreset (snareBuild.tracks[1], MacroZonePreset::roll);
        snareBuild.tracks[1].macroZones[1].targetValue = 4; // 3x rate zone -> 48 hits/bar
        snareBuild.tracks[1].macroValue = 100;
        const auto roll3xEvs = render (snareBuild, 0, ticksPerBar);
        assert (countOns (roll3xEvs, 1) == 48);
    }

    // Regression: DENSITY thinning respects actual quarter-beat ticks on 12-grid triplet patterns.
    {
        // On a 12-step bar, stepTicks = 96, so quarter beats (288 ticks) fall on steps 0, 3, 6, 9 — NOT step 4!
        const double tripletStepTicks = static_cast<double> (ticksPerBar) / 12.0;
        const auto beat2Eval = evaluateMacroStep (true, 3, 12, tripletStepTicks, 38, -0.60);
        const auto offTripletEval = evaluateMacroStep (true, 4, 12, tripletStepTicks, 38, -0.60);
        assert (beat2Eval.fires && ! offTripletEval.fires);
    }

    // Regression: HUMAN loose mode must never shift Beat 1 at tick 0 negative and drop it.
    {
        auto humanState = makeDefaultState();
        humanState.trackCount = 1;
        humanState.tracks[0].slot = 1;
        humanState.tracks[0].patterns[0] = makePattern ("One", 16, { 0 });
        applyMacroZonePreset (humanState.tracks[0], MacroZonePreset::humanize);
        humanState.tracks[0].macroValue = 100;
        for (int noteNum = 35; noteNum <= 50; ++noteNum) {
            humanState.tracks[0].midiNote = noteNum;
            const auto evs = render (humanState, 0, ticksPerBar);
            assert (countOns (evs, 0) == 1);
            for (const auto& e : evs)
                if (e.noteOn) assert (e.absoluteTick >= 0.0);
        }
    }

    // Regression: exact 2-pass choke semantics (ratchet sub-hits, chain A->B->C, mutual cycle A<->B).
    {
        // Chain A(0) chokes B(1), B(1) chokes C(2) at beat 1 -> A fires, B suppressed, so suppressed B does NOT choke C!
        auto chain = makeDefaultState();
        chain.trackCount = 3;
        for (int i = 0; i < 3; ++i) {
            chain.tracks[static_cast<size_t> (i)].slot = 1;
            chain.tracks[static_cast<size_t> (i)].patterns[0] = makePattern ("One", 16, { 0 });
            chain.tracks[static_cast<size_t> (i)].chokeMask = 0;
        }
        chain.tracks[0].chokeMask = static_cast<uint16_t> (1u << 1);
        chain.tracks[1].chokeMask = static_cast<uint16_t> (1u << 2);
        const auto chainEvs = render (chain, 0, ticksPerBar);
        assert (countOns (chainEvs, 0) == 1 && countOns (chainEvs, 1) == 0 && countOns (chainEvs, 2) == 1);

        // Mutual choke A(0) <-> B(1): lower index A survives deterministically (both must NOT vanish!).
        auto mutual = makeDefaultState();
        mutual.trackCount = 2;
        mutual.tracks[0].slot = 1;
        mutual.tracks[1].slot = 1;
        mutual.tracks[0].patterns[0] = makePattern ("One", 16, { 0 });
        mutual.tracks[1].patterns[0] = makePattern ("One", 16, { 0 });
        mutual.tracks[0].chokeMask = static_cast<uint16_t> (1u << 1);
        mutual.tracks[1].chokeMask = static_cast<uint16_t> (1u << 0);
        const auto mutEvs = render (mutual, 0, ticksPerBar);
        assert (countOns (mutEvs, 0) == 1 && countOns (mutEvs, 1) == 0);
    }

    // Regression: single-round velocity parity (avoid premature clamp before ghost/scale multiplication).
    {
        // Velocity 127 * patternVelocityScale 1.25 * evalFactor 0.8 = 127 (NOT 102 from clamping 159 -> 127 first).
        const int v = computeFinalStepVelocity (127, ModShape::rampUp, 0, 36, 0.0, 1152.0, 1.25f, 0.8f);
        assert (v == 127);
    }

    // Standalone UpstreamCompatibility.h unit checks.
    {
        static_assert (upstreamcompat::kAuHintGen1CoreTrackParams < upstreamcompat::kAuHintGen2GlobalSwing);
        static_assert (upstreamcompat::kAuHintGen2GlobalSwing < upstreamcompat::kAuHintGen3TrackMacro);
        assert (upstreamcompat::legacyV4NormalizedSlotToV5 (1.0f) == 12);
        assert (upstreamcompat::legacyV4NormalizedSlotToV5 (0.5f) == 6);
        assert (std::abs (upstreamcompat::v5SlotToLegacyV4Normalized (6) - 0.5f) < 1e-6f);

        const auto v3Gen = upstreamcompat::migrateLegacyRouting (3, static_cast<int> (PlaybackMode::gen), false);
        assert (v3Gen.unmappedMode == UnmappedRouteMode::block && v3Gen.topMode == EndZoneMode::off && v3Gen.bottomMode == EndZoneMode::off);
        const auto v3Layer = upstreamcompat::migrateLegacyRouting (3, static_cast<int> (PlaybackMode::genPlusThru), false);
        assert (v3Layer.unmappedMode == UnmappedRouteMode::thru && v3Layer.midMode == MidRouteMode::genPlusThru && v3Layer.legacyThruBypassesMuteSolo);

        std::array<int, maxTracks> mixedGrooves {};
        mixedGrooves.fill (50);
        mixedGrooves[0] = 75; // +50 (8th swing)
        mixedGrooves[1] = 25; // -50 (16th shuffle)
        const auto gm = upstreamcompat::migrateLegacyGrooves (mixedGrooves, 4);
        assert (gm.hasMixedSigns);
        assert (gm.signedPerTrackGroove[0] == 50 && gm.signedPerTrackGroove[1] == -50);
        // Dominant is track 0 (+50); opposite-sign track 1 must stay 0% rather than flipping sign!
        assert (gm.globalSwing == 50 && gm.trackSwingPercent[0] == 100 && gm.trackSwingPercent[1] == 0);
    }

    // Legacy timing follows each pattern's local phase and rate, including mixed grids and block edges.
    for (int legacy : { 0, 25, 50, 75, 100 }) {
        for (double rate : { 1.0 / 3.0, 0.5, 1.0, 2.0, 3.0 }) {
            auto st = makeDefaultState();
            st.trackCount = 1;
            auto& tr = st.tracks[0];
            tr.slot = 1;
            tr.rate = rate;
            tr.legacyGroove = legacy;
            tr.patterns[0] = makePattern ("Legacy timing", 16, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 });
            const auto evs = render (st, 0, ticksPerBar / rate);
            assert (countOns (evs, 0) == 16);
            for (int step = 0; step < 16; ++step) {
                const double phase = step * 72.0;
                const double oldOffset = legacy < 50
                    ? (step % 2 == 1 ? 36.0 * (50 - legacy) / 50.0 : 0.0)
                    : (step % 4 == 2 ? 72.0 * (legacy - 50) / 50.0 : 0.0);
                const double expected = (phase + oldOffset) / rate;
                assert (std::any_of (evs.begin(), evs.end(), [=] (const auto& e) {
                    return e.noteOn && std::abs (e.absoluteTick - expected) < 1e-8;
                }));
                const auto sliced = render (st, expected - 1e-6, expected + 0.01);
                assert (countOns (sliced, 0) >= 1);
            }
        }
    }

    // Regression: isNearMultiple handles negative pre-roll ticks accurately, and direct Macro neutral values match track state.
    {
        assert (isNearMultiple (-1152.0, 1152.0));
        assert (! isNearMultiple (-288.0, 1152.0));
        assert (! isNearMultiple (-1.0, 1152.0));
        assert (! isNearMultiple (-7.5, 288.0));

        auto st = makeDefaultState();
        auto& t0 = st.tracks[0];
        t0.velocity = 100;
        t0.rate = 1.0;
        t0.groove = 75;
        t0.modAmount = 42;
        // Default state has 1 zone (0..100%, none), macroValue = 0: track params strictly unchanged at 0%!
        assert (t0.macroZoneCount == 1 && t0.macroZones[0].startPct == 0 && t0.macroZones[0].endPct == 100
                && t0.macroZones[0].target == MacroTarget::none && t0.macroValue == 0);
        t0.macroZones[0] = { 0, 100, MacroTarget::velocity, 127 };
        t0.macroValue = 0;
        assert (computeEffectiveTrackForPattern (t0, t0.patterns[0]).velocity == 100);
        t0.macroValue = 100;
        assert (computeEffectiveTrackForPattern (t0, t0.patterns[0]).velocity == 127);

        // Macro -> LOOP expanding past pattern length (LEN=4 -> LOOP=12) works cleanly!
        t0.patterns[0].length = 4;
        t0.loopStepsOverride = 0;
        t0.macroZones[0] = { 0, 100, MacroTarget::loopSteps, 12 };
        t0.macroValue = 100;
        assert (computeEffectiveTrackForPattern (t0, t0.patterns[0]).loopStepsOverride == 12);
    }

    // M4: Choke graph topological + source-SCC solver:
    // - Reverse chain 2 -> 1 -> 0 keeps {0, 2}
    // - 3-cycle 0 -> 1 -> 2 -> 0 keeps {0, 2}
    // - Cycle feeding outside lower-index track (1 -> 2 -> 3 -> 1 and 1 -> 0) breaks the source SCC first,
    //   keeping ONLY {1, 3} so track 1 suppresses BOTH track 0 and track 2.
    {
        auto revChain = makeDefaultState();
        revChain.trackCount = 3;
        for (int i = 0; i < 3; ++i) {
            revChain.tracks[static_cast<size_t> (i)].slot = 1;
            revChain.tracks[static_cast<size_t> (i)].patterns[0] = makePattern ("One", 16, { 0 });
            revChain.tracks[static_cast<size_t> (i)].chokeMask = 0;
        }
        revChain.tracks[2].chokeMask = static_cast<uint16_t> (1u << 1);
        revChain.tracks[1].chokeMask = static_cast<uint16_t> (1u << 0);
        const auto revEvs = render (revChain, 0, ticksPerBar);
        assert (countOns (revEvs, 2) == 1 && countOns (revEvs, 1) == 0 && countOns (revEvs, 0) == 1);

        auto cyc3 = revChain;
        cyc3.tracks[0].chokeMask = static_cast<uint16_t> (1u << 1);
        cyc3.tracks[1].chokeMask = static_cast<uint16_t> (1u << 2);
        cyc3.tracks[2].chokeMask = static_cast<uint16_t> (1u << 0);
        const auto cycEvs = render (cyc3, 0, ticksPerBar);
        assert (countOns (cycEvs, 0) == 1 && countOns (cycEvs, 1) == 0 && countOns (cycEvs, 2) == 1);

        auto cycTail = makeDefaultState();
        cycTail.trackCount = 4;
        for (int i = 0; i < 4; ++i) {
            cycTail.tracks[static_cast<size_t> (i)].slot = 1;
            cycTail.tracks[static_cast<size_t> (i)].patterns[0] = makePattern ("One", 16, { 0 });
            cycTail.tracks[static_cast<size_t> (i)].chokeMask = 0;
        }
        cycTail.tracks[1].chokeMask = static_cast<uint16_t> ((1u << 2) | (1u << 0)); // 2->3 and 2->1
        cycTail.tracks[2].chokeMask = static_cast<uint16_t> (1u << 3);               // 3->4
        cycTail.tracks[3].chokeMask = static_cast<uint16_t> (1u << 1);               // 4->2
        const auto tailEvs = render (cycTail, 0, ticksPerBar);
        assert (countOns (tailEvs, 0) == 0 && countOns (tailEvs, 1) == 1
                && countOns (tailEvs, 2) == 0 && countOns (tailEvs, 3) == 1);
    }

    // Early pull (-100) and late swing (+100) on 16TH vs 8TH base grid stay strictly symmetric around 50%.
    {
        assert (std::abs (grooveOffsetValue (+100, 100, 72.0, SwingGrid::sixteenth) - (+36.0)) < 1e-6);
        assert (std::abs (grooveOffsetValue (-100, 100, 72.0, SwingGrid::sixteenth) - (-36.0)) < 1e-6);
        assert (std::abs (grooveOffsetValue (+100, 100, 144.0, SwingGrid::sixteenth)) < 1e-6);
        assert (std::abs (grooveOffsetValue (-100, 100, 144.0, SwingGrid::sixteenth)) < 1e-6);
        assert (std::abs (grooveOffsetValue (+100, 100, 144.0, SwingGrid::eighth) - (+72.0)) < 1e-6);
        assert (std::abs (grooveOffsetValue (-100, 100, 144.0, SwingGrid::eighth) - (-72.0)) < 1e-6);
        assert (std::abs (grooveOffsetValue (+100, 100, 288.0, SwingGrid::eighth)) < 1e-6);
        assert (std::abs (grooveOffsetValue (-100, 100, 288.0, SwingGrid::eighth)) < 1e-6);
    }

    // L-5: Choke candidate window covers full ±72 swing plus opposite ∓14 HUMAN separation (up to 100 ticks),
    // with explicit positive control proving Track 0 WOULD fire without choke (both late +100 and early -100).
    {
        State boundary;
        boundary.trackCount = 2;
        boundary.swingGrid = SwingGrid::eighth;
        boundary.globalSwing = 100;
        boundary.tracks[0].slot = 1;
        boundary.tracks[0].groove = 100; // +72 swing at nominal 144 -> absolute 216
        boundary.tracks[0].chokeMask = 0;
        boundary.tracks[0].patterns[0] = makePattern ("Off8", 16, { 2 });
        boundary.tracks[1].slot = 1;
        boundary.tracks[1].groove = 0;   // 0 swing at nominal 144
        applyMacroZonePreset (boundary.tracks[1], MacroZonePreset::humanize);
        boundary.tracks[1].macroValue = 100; // up to -14 human shift -> absolute >= 130 (<= 86..100 ticks before track 0)
        boundary.tracks[1].chokeMask = 0;
        boundary.tracks[1].patterns[0] = makePattern ("Off8", 16, { 2 });
        // Positive control: without choke, Track 0 must fire inside [210, 225).
        const auto rsNoChoke = toRenderState (boundary, PlaybackMode::gen);
        const auto segNoChoke = renderOnsetsVector (rsNoChoke, 210.0, 225.0);
        bool sawTrack0Unchoked = false;
        for (const auto& ev : segNoChoke)
            if (ev.trackIndex == 0) sawTrack0Unchoked = true;
        assert (sawTrack0Unchoked);

        // With choke enabled on Track 1 -> Track 0, Track 0 is suppressed across the segment boundary.
        boundary.tracks[1].chokeMask = static_cast<uint16_t> (1u << 0);
        const auto rs = toRenderState (boundary, PlaybackMode::gen);
        const auto seg = renderOnsetsVector (rs, 210.0, 225.0);
        for (const auto& ev : seg)
            assert (ev.trackIndex != 0);
    }

    // Swarm 2 P0: HUMAN 100% in 3/4 loop [864, 1728) never shifts Beat 1 behind loopStartTick and drops it.
    {
        auto h34 = makeDefaultState();
        h34.trackCount = 1;
        h34.tracks[0].slot = 1;
        h34.tracks[0].patterns[0] = makePattern ("3/4 One", 16, { 0 });
        h34.tracks[0].patterns[0].length = 12; // 3 beats = 864 ticks
        applyMacroZonePreset (h34.tracks[0], MacroZonePreset::humanize);
        h34.tracks[0].macroValue = 100;
        RenderWindowContext ctx34;
        ctx34.barLengthTicks = 864.0;
        ctx34.barOriginTick = 0.0;
        ctx34.hasLoopBounds = true;
        ctx34.loopStartTick = 864.0;
        ctx34.loopEndTick = 1728.0;
        for (int noteNum = 35; noteNum <= 60; ++noteNum) {
            h34.tracks[0].midiNote = noteNum;
            const auto rs = toRenderState (h34, PlaybackMode::gen);
            const auto evs = renderOnsetsVector (rs, 864.0, 1728.0, ctx34);
            assert (evs.size() == 1);
            assert (evs[0].absoluteTick >= 864.0 && evs[0].absoluteTick < 1728.0);
        }
    }

    // Swarm 2 P1: HUMAN 100% on 64-step 3x dense pattern stays strictly ordered with zero step swaps.
    {
        auto denseHuman = makeDefaultState();
        denseHuman.trackCount = 1;
        denseHuman.tracks[0].slot = 1;
        denseHuman.tracks[0].rate = 3.0;
        applyMacroZonePreset (denseHuman.tracks[0], MacroZonePreset::humanize);
        denseHuman.tracks[0].macroValue = 100;
        auto& pat = denseHuman.tracks[0].patterns[0];
        pat.grid = pat.subdivision = pat.length = 64;
        pat.steps.fill (true);
        const auto evs = render (denseHuman, 0.0, ticksPerBar);
        std::vector<double> ons;
        for (const auto& e : evs)
            if (e.noteOn) ons.push_back (e.absoluteTick);
        assert (ons.size() == 192);
        for (size_t i = 1; i < ons.size(); ++i)
            assert (ons[i] > ons[i - 1] + 1e-6);
    }

    // Swarm 2 P1: Macro -> LOOP (MacroMode::loopSteps) matches manual loopStepsOverride exactly even when step 0 is empty!
    {
        auto manual = makeDefaultState();
        manual.trackCount = 1;
        manual.tracks[0].slot = 1;
        manual.tracks[0].patterns[0] = makePattern ("Backbeat", 16, { 4, 12 });
        manual.tracks[0].loopStepsOverride = 8;

        auto macroLoop = manual;
        macroLoop.tracks[0].loopStepsOverride = 0;
        macroLoop.tracks[0].macroZoneCount = 1;
        macroLoop.tracks[0].macroZones[0] = { 0, 100, MacroTarget::loopSteps, 8 };
        macroLoop.tracks[0].macroValue = 100;

        const auto evManual = render (manual, 0.0, ticksPerBar);
        const auto evMacro = render (macroLoop, 0.0, ticksPerBar);
        assert (evManual.size() == evMacro.size());
        for (size_t i = 0; i < evManual.size(); ++i) {
            assert (evManual[i].noteOn == evMacro[i].noteOn);
            assert (std::abs (evManual[i].absoluteTick - evMacro[i].absoluteTick) < 1e-6);
        }
    }

    // Swarm 2 P2: Offline render() same-tick order: Note Off of step 0 strictly precedes Note On of step 1 at tick 72.
    {
        auto leg = makeDefaultState();
        leg.trackCount = 1;
        leg.tracks[0].slot = 1;
        leg.tracks[0].gateTicks = 72.0; // exact 16th-step spacing
        leg.tracks[0].patterns[0] = makePattern ("Adjacent", 16, { 0, 1 });
        const auto evs = render (leg, 0.0, 200.0);
        assert (evs.size() == 4);
        assert (evs[0].noteOn && std::abs (evs[0].absoluteTick - 0.0) < 1e-6);
        assert (! evs[1].noteOn && std::abs (evs[1].absoluteTick - 72.0) < 1e-6);
        assert (evs[2].noteOn && std::abs (evs[2].absoluteTick - 72.0) < 1e-6);
        assert (! evs[3].noteOn && std::abs (evs[3].absoluteTick - 144.0) < 1e-6);
    }

    // Wave 1: AD2 Standard Sidestick note is 42 (not 44 RimClick) and Flexi 1 is 47;
    // UpstreamCompatibility migrateLegacyGrooves inspects all 16 tracks including hidden tracks.
    {
        auto ad2 = makeDefaultState();
        drummaps::apply (ad2, drummaps::Preset::ad2Standard);
        bool foundSidestick42 = false;
        bool foundFlexi47 = false;
        for (int i = 0; i < ad2.trackCount; ++i) {
            if (ad2.tracks[static_cast<size_t> (i)].name == "SIDESTICK")
                foundSidestick42 = (ad2.tracks[static_cast<size_t> (i)].midiNote == 42);
            if (ad2.tracks[static_cast<size_t> (i)].name == "FLEXI 1")
                foundFlexi47 = (ad2.tracks[static_cast<size_t> (i)].midiNote == 47);
        }
        assert (foundSidestick42 && foundFlexi47);

        std::array<int, maxTracks> hiddenGrooves {};
        hiddenGrooves.fill (50);
        hiddenGrooves[0] = 75; // +50 visible
        hiddenGrooves[6] = 25; // -50 hidden (> trackCount=4)
        const auto gmHidden = upstreamcompat::migrateLegacyGrooves (hiddenGrooves, 4);
        assert (gmHidden.hasMixedSigns);
        assert (gmHidden.signedPerTrackGroove[6] == -50);
    }

    std::cout << "Sequencer engine checks passed\n";
}
