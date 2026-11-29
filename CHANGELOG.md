# Changelog

## 0.2.0-alpha.1 — 3asic edition

- Integrate PRs #1, #2, and #3 by the3asic, preserving contributor history.
- Publish macOS Apple Silicon AU/VST3 and Windows x64 VST3 preview packages under the 3asic edition name. Plug-in bundle IDs and AU/VST3 identity remain unchanged.
- Fix an integration regression where migration of mixed legacy 8th swing and 16th shuffle straightened one track; retain each legacy track’s original timing through save/reload until swing is explicitly changed.
- Run the real-time allocation regression in a fresh child process so earlier UI activity cannot contaminate process-wide macOS heap statistics; keep the same allocation assertions and buffer workload.
- Keep this release in alpha while the expanded workflow receives real-host testing; the parameter schema's v1.0 baseline below does not mean this package is a stable 1.0 release.
- Migrate saved alpha project states; old DAW automation lanes may require manual adjustment because fader/swing meanings have changed. Back up existing projects before upgrading.


### Audio Engine, Concurrency & Real-Time Safety
- Guard against oversized SysEx packets (`> 16384` bytes) to prevent JUCE 9.0.2 `uint16` iterator wrap hangs in `processBlock` and `processBlockBypassed`.
- Replace unbounded single-slot audio overflow recovery with a per-slot `AudioRecoveryOverlay` (preserving multi-slot CC edits and `LEN`-before-`GRID` edits even after 512+ closed-editor hardware CCs) and a wait-free APVTS seqlock + plugin writeback tracking to eliminate torn preset reads and stale CC rebounds.
- Eliminate real-time heap allocations across consecutive empty host `MidiBuffer`s using a 64-slot ping-pong pool of 32 KiB spare buffers refilled off-RT by a processor-owned 30 Hz timer (growing the destination buffer only if the pool is exhausted or single-block output exceeds 32 KiB), and compact VST3 output with CC64/66 release deduplication, `pendingCriticalReleases` next-block retry queue, and dropped Tier-2 voice ledger reconciliation.
- Fix sequencer timing edge cases: per-track `committedOnsets` deduplication across rate-down and swing increases, `HUMAN 100%` beat-1 preservation inside arbitrary loops (such as 3/4 `[864, 1728)`), `Macro -> LOOP` parity with manual `loopStepsOverride`, buffer-size-invariant same-sample `SEQ+IN` passthrough, `suppressedThruReleases` FIFO for stale key releases across `TOP:THRU -> 0:MUTE -> TOP:THRU`, zero-sample block Note Off/pedal capture, and 14-step fader CC hysteresis.
- Fix XLN Addictive Drums 2 Standard mapping (`SIDESTICK` MIDI note `42`, `FLEXI 1` MIDI note `47`).

### Persistence, Presets & Host Integration
- Freeze the 145-parameter v1.0 AU/VST3 automation baseline and document migration rationale in `docs/UPSTREAM_COMPATIBILITY_MIGRATION.md`.
- Enforce atomic file writes (`SafeFileIO.h`), locale-independent C-locale float parsing (fixing `de_DE.UTF-8` comma-decimal failures), `NaN`/`Inf` rejection across XML/presets, strict transactional `setStateInformation` validation, `version > 5` unknown XML attribute/child preservation, `MappingPresets` cross-instance disk conflict checks, and `updateHostDisplay(nonParameterStateChanged)` dirty notifications.

### UI & Performance Workflow
- Redesign the interface into a flat multi-track studio layout (`ThemePalette.h` / `StudioTheme.h` Dark & Light themes) with zero drawers and zero keyboard focus capture so DAW Spacebar transport always passes through; fits 4 tracks at `860×540` and 5 tracks at `1122×804` with Dock-safe window sizing (`75% / 85% / 100% / 125%`).
- Add direct-click `NOTE` (4×4 Drum Pad / 2-octave Keyboard picker, vertical drag to sweep, right-click to type) and `CH` (Channel 1–16 menu), fader-ordered `SLOT MAP` editor (with live audition, beat quick-step, reorder, add/delete slots, and independent Top/Bottom end-zone toggles), multi-zone `EDIT MACRO` popover with live drag-to-bind, Trackpad-native scroll-wheel input, and vector toolbar/control glyphs.
- Promote `OTHER: THRU/MUTE`, `BYPASS`, `MIDI 4 BARS`, and `MIDI MAP` to top-level controls, deduplicate redundant menu entries across track/pattern/settings menus, and add `UNDO` / `REDO`, non-destructive `Duplicate to New Track`, track reorder/remove with choke remapping, scoped/phase-matched `.mid` drag export, per-editor `LookAndFeel` instances, cached dot-matrix raster panels, `GestureSafeSliderAttachment`, and SafePointer-hardened MIDI Learn callbacks.

## 0.1.0-alpha.4

- Add a Windows x64 VST3 preview built with Visual Studio 2022.
- Run sequencer, MIDI Learn and preset persistence checks on Windows.
- Include bilingual Windows installation instructions. Real Windows DAW routing and recording remain unverified.

## 0.1.0-alpha.3

- Changing the step grid size now extends or shortens the pattern without changing the timing between steps.
- The LENGTH knob sets the active step count. Presets and projects save the step subdivision independently.

## 0.1.0-alpha.2

- Load factory beats and save named beat presets. Each fader slot stores its own pattern, length, and subdivision.
- Group saved presets by their source track. Earlier saves are available under Unsorted (older presets).
- Resize the plug-in window manually or fit it to the track count when adding or removing tracks or loading a drum map.
- Update the panel and controls with a TR-909-inspired palette and rotary knobs.

## 0.1.0-alpha.1

- Performance-oriented MIDI sequencer with 12 pattern slots and editable steps per track.
- AU MIDI FX for Logic Pro and VST3 MIDI output for compatible hosts.
- Up to 16 tracks, MIDI Learn, Mute/Solo, modulation, division, and groove controls.
- MIDI note map starters for GM, XLN Addictive Drums 2 Standard, XO eight slots, and editable chromatic pads.
- Recording-state transport handling for Logic Pro.
