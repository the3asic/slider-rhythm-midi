# Slider Rhythm MIDI

[简体中文 · 使用与构建指南](README.zh-CN.md) · [Upstream Compatibility & Parameter Freeze Guide](docs/UPSTREAM_COMPATIBILITY_MIGRATION.md)

Maintained by **Slider Rhythm Lab**.

A performance-first MIDI drum sequencer for Logic Pro, Ableton Live, Bitwig, and other AU/VST3 hosts. Ride a 3-zone fader on each drum track to morph between silence/passthrough and 12 rhythmic patterns (including fills), switch clock divisions, dial per-track multi-zone performance macros, and edit full 1–64 step grids in real time.

This plug-in generates and routes MIDI; it has no built-in sounds or audio effects. Place it before a drum instrument and use your instrument's sounds.

## Download 3asic edition

**v0.2.0-alpha.1 · 3asic edition** integrates [PR #1](https://github.com/zengyug-web/slider-rhythm-midi/pull/1), [PR #2](https://github.com/zengyug-web/slider-rhythm-midi/pull/2), and [PR #3](https://github.com/zengyug-web/slider-rhythm-midi/pull/3) by [the3asic](https://github.com/the3asic). The edition name credits their engineering, performance workflow, and studio interface contributions. The plug-in name and identity remain Slider Rhythm MIDI so existing projects can find it.

Download the prebuilt **macOS Apple Silicon AU + VST3** or **Windows x64 VST3** ZIP from the [3asic release page](https://github.com/zengyug-web/slider-rhythm-midi/releases/tag/v0.2.0-alpha.1). Extract it and close your DAW before copying the entire plug-in bundle:

- macOS AU: `~/Library/Audio/Plug-Ins/Components/`
- macOS VST3: `~/Library/Audio/Plug-Ins/VST3/`
- Windows VST3: `C:\Program Files\Common Files\VST3\`

Restart the host and rescan if needed. Both packages include English/Chinese instructions and source-commit information. The macOS build is ad-hoc signed, not notarized; the Windows build is unsigned. Windows DAW routing/recording still needs real-host testing.

**Upgrading:** back up existing DAW projects first. Saved project state is migrated, but this edition introduces the 3-zone fader and master swing automation contract; pre-release automation lanes are not guaranteed to retain their old meaning. Keep the older release available for existing productions. New projects use `BYPASS` instead of the old `LIVE GENERATE` / `PLAY RECORDED MIDI` toggle.

## Key Features

- **Flat Multi-Track UI (Dark & Light Themes, Zero Keyboard Capture)**
  - Every track column exposes direct-click `NOTE` (4×4 Drum Pad / 2-octave Keyboard picker, vertical drag to sweep, right-click to type) and `CH` (Channel 1–16 menu), Performance Macro (`EDIT MACRO`), Hero 3-zone fader + dot-matrix Slot Display (opens `SLOT MAP`), 5-segment clock division (`1/3`, `1/2`, `1×`, `2×`, `3×`), sound shaping (`VEL` / `MOD` / `DEPTH` / `SWG`), flattened beat selector, 2×3 timing/routing controls (`GATE`, `LOOP`, `CHOKE`, `VEL %`, `HUMAN`, `DELAY`), and a horizontal left-to-right velocity-bar step sequencer — with zero drawers and zero keyboard capture so DAW Spacebar transport always passes through.
  - Fits 4 tracks cleanly at `860×540` and 5 tracks at `1122×804` with zero scrollbars, plus responsive `75% / 85% / 100% / 125%` scaling and Dock-safe window sizing.
- **3-Zone Fader, Slot Map Editor & Per-Track Live MIDI Routing**
  - Configurable `1..12` active pattern zones inside `SLOT MAP` (ordered bottom-to-top to match fader travel, with live audition, beat quick-step, reorder, add/delete slots, and clear), independent Top end-zone (`THRU` / `MUTE` / `OFF`), Middle zone (`SEQ` / `SEQ+IN`), Bottom `0` end-zone (`MUTE` / `THRU` / `OFF`), top-level unmapped note policy (`OTHER: THRU` / `OTHER: MUTE`), and `MIDI Input Channel Match` (`AUTO` / `OMNI` / `STRICT`) + `Scroll Wheel & Trackpad` controls in Settings.
- **Unipolar Multi-Zone Performance Macros & Global Swing**
  - Master `Global Swing` (`-100%` early pull to `+100%` late swing on `16TH` or `8TH` base grid) with per-track `SWG%` depth.
  - Per-track unipolar `0–100%` Performance Macro with 1–8 configurable range zones (including custom deadzones) and live drag-to-bind onto `VEL`, `DEPTH`, `SWG`, `GATE`, `LOOP`, `RATE`, `VEL %`, or `SLOT`.
- **Full MIDI Learn & Inspectable MIDI Map (`LEARN` / `MIDI MAP`)**
  - Click `LEARN`, click any control, and move a hardware CC or pad (click the active orange learn banner or `CANCEL` to exit).
  - Click `MIDI MAP` to inspect all active bindings, unbind individually or clear all (Undoable), and toggle `PADS: ON/OFF` (runtime pad triggering), `LEARN NOTES: ON/OFF`, and `BTN MODE: TGL/HLD` independently.
- **Undo / Redo & Non-Destructive Track Management**
  - Built-in `UNDO` / `REDO` for step painting, `CLR Sxx`, beat/bank preset loading, track duplication, reordering, removal, and clearing bindings.
  - `MIDI 4 BARS` exports drag-and-drop `.mid` clips (1/2/4/8 bars, all audible tracks or focused track only, optional host loop-phase alignment).
- **Drum Kit Mapping Presets & Project Recall**
  - Built-in Kit Maps: GM/Logic/AD2 GM (4-track & 12-track), XLN Addictive Drums 2 Standard (12 tracks, Sidestick note 42 / Flexi 1 note 47), XLN XO (8 slots), Ableton Drum Rack (16 tracks), and custom user Kit Maps, Track Banks, and Beat Presets.
  - 145 frozen v1.0 AU/VST3 host automation parameters (see [docs/UPSTREAM_COMPATIBILITY_MIGRATION.md](docs/UPSTREAM_COMPATIBILITY_MIGRATION.md)).

## Quick Start

### Logic Pro (AU MIDI FX)
1. Create a Software Instrument track with a drum kit (Drum Machine Designer, Ultrabeat, AD2, etc.).
2. Insert **Slider Rhythm MIDI** in the **MIDI FX** slot above the instrument.
3. Press Play with `BYPASS` off (default notes 36, 38, 42, 46 on MIDI channel 10; pick a Kit Map or click `NOTE`/`CH` on any track column).
4. To capture MIDI into a region, enable `Record MIDI to Track Here` from the MIDI FX slot menu and record, or drag directly from `MIDI 4 BARS`.
5. Turn on `BYPASS` when playing back a recorded region to pass notes straight through without double triggering.

### Ableton Live (VST3)
1. Load **Slider Rhythm MIDI** (VST3) on MIDI Track 1.
2. On MIDI Track 2, load Drum Rack (or another drum instrument), set `MIDI From` to Track 1 + `Slider Rhythm MIDI`, and set Monitor to `In` (or arm Track 2).
3. Start transport with `BYPASS` off. Ableton Live's CH 1 incoming notes automatically match tracks under the default `AUTO` channel match setting.

## Build & Test from Source

Requirements: CMake 3.22+, C++20 compiler (Xcode/Clang on macOS, Visual Studio 2022 on Windows), and JUCE 9.0.2 (fetched automatically at pinned commit `72782788ce18c2d4d760b28e0921d6ffc6431102`, or pass `-DJUCE_DIR=/path/to/JUCE`).

### Using CMake Presets (Recommended)
```sh
cmake --preset upstream
cmake --build --preset upstream --parallel
ctest --preset upstream --output-on-failure
```

### Manual CMake (macOS / Windows)
```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSLIDER_BUILD_MIDI_LEARN_TESTS=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Install built bundles on macOS:
- AU MIDI FX: copy `.component` to `~/Library/Audio/Plug-Ins/Components/` and validate with `auval -v aumi SlrM Slrh`.
- VST3: copy `.vst3` to `~/Library/Audio/Plug-Ins/VST3/`.

Install on Windows (64-bit):
- Copy `Slider Rhythm MIDI.vst3` to `C:\Program Files\Common Files\VST3\`.

## Verification Status

The release process rebuilds the integrated source, runs the sequencer and processor/UI/preset tests, and checks macOS bundle signatures. See the [release notes](docs/releases/v0.2.0-alpha.1.md) for results on the final release commit. The contributor's additional sanitizer and real-host checks are recorded separately in [RELEASE_CHECKLIST.md](RELEASE_CHECKLIST.md); those are not a substitute for testing this release in your DAW. Windows real-host routing/recording and live XLN kit checks remain outstanding.

## License & Third-Party Notices

Licensed under **AGPL-3.0-only** ([LICENSE](LICENSE)). See [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) for JUCE 9.0.2 (AGPLv3), Steinberg VST3 SDK (MIT), Geist font (SIL OFL 1.1, [Assets/Fonts/Geist-OFL.txt](Assets/Fonts/Geist-OFL.txt)), and Spleen bitmap font (BSD 2-Clause, [Assets/Fonts/Spleen-BSD2.txt](Assets/Fonts/Spleen-BSD2.txt)).
