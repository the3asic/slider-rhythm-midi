# Release Verification Checklist

## 3asic edition integration verification

Release: **v0.2.0-alpha.1**, codename **3asic版 / 3asic edition**. Final integrated release checks and limitations are recorded in [docs/releases/v0.2.0-alpha.1.md](docs/releases/v0.2.0-alpha.1.md).

The checked items below were supplied by the PR contributor for their branch. They are retained as contributor-reported evidence and are not claims that every check was repeated on this release commit.

## Contributor-reported Automated Engineering Gates
- [x] Clean C++20 release builds with `-Wall -Wextra` / `/W4` (0 warnings) on the `upstream` preset.
- [x] `SliderRhythmSequencerTests` and `SliderRhythmMidiLearnTests` pass 100% (including v1.0 145-parameter freeze contract, RT zero-allocation, concurrency, MIDI lifecycle, persistence, and UI/Undo checks).
- [x] AddressSanitizer + UndefinedBehaviorSanitizer (`ASan`/`UBSan`) and ThreadSanitizer (`TSan`) pass with 0 findings.
- [x] Steinberg VST3 `validator` passes 47/47 on built `.vst3` bundle, and `auval -v aumi SlrM Slrh` passes on built `.component` bundle.
- [x] `codesign --verify --deep --strict` passes on macOS `.component` and `.vst3` bundles, with `THIRD-PARTY-NOTICES.txt`, `Geist-OFL.txt`, and `Spleen-BSD2.txt` embedded in `Contents/Resources/licenses/` (and `LICENSE` packaged at the repository root and Windows ZIP root).
- [x] Visual UI contrast, Retina 2×, compact `860×540` 4-track layout, `1122×804` 5-track flat layout, `SLOT MAP` / `NOTE` / `EDIT MACRO` popovers, and 0 px resize-grip overlap verified via headless render harness.
- [x] Document v1.0 parameter freeze baseline and upstream migration path in `docs/UPSTREAM_COMPATIBILITY_MIGRATION.md`.

## Contributor-reported Real-Host Verification
- [x] Standalone (macOS Apple Silicon): direct-click `NOTE` Drum Pad / Keyboard picker, `CH` menu, `SLOT MAP` (fader order + add/delete slots + end-zone toggles), `EDIT MACRO` drag-to-bind, `LEARN` banner cancel, `MIDI MAP`, and deduplicated menus.
- [x] Logic Pro 13 (macOS Apple Silicon): AU MIDI FX generation, 1080p Dock-safe sizing (`100%` initial & `125%` reopen), Spacebar passthrough across popovers and inline editors, `EDIT MACRO` drag-to-bind, and live audio output.
- [x] Ableton Live 12 (macOS Apple Silicon): VST3 MIDI routing to instrument track, direct `NOTE` picker and right-click inline edit + Spacebar passthrough, and live audio output.
- [x] Bitwig Studio 6 (macOS Apple Silicon): VST3 MIDI generation, `SLOT MAP`, `NOTE` picker, Spacebar passthrough, and live audio output.
- [ ] Ableton Live (Windows x64): VST3 MIDI output routing to Drum Rack, `AUTO` Ch 1 live auditioning, automation recall, and drag-and-drop `.mid` clip export.
- [ ] XLN Addictive Drums 2 & XLN XO: verify note numbers against live kit triggers in a real DAW session.
- [ ] Signed/notarized macOS & Authenticode-signed Windows release distribution setup (if shipping outside ad-hoc previews).
