# Upstream Compatibility, Parameter Freeze Baseline & Migration Guide

This document explains the **v1.0 First Official Release Parameter Freeze Baseline**, why host automation compatibility is frozen starting from the upcoming first official release rather than carrying pre-release alpha semantics indefinitely, and how project/preset migration is isolated in `Source/UpstreamCompatibility.h` so the upstream maintainer can evaluate or selectively merge these changes.

---

## 1. Why Freeze Host Automation at the Upcoming First Official Release?

During early `0.1.0-alpha.*` development, two core per-track concepts evolved substantially as the instrument matured into a 3-zone live performance drum sequencer:

1. **Per-track Fader Slot (`tXX_slot`)**
   - **Pre-release alpha (`v1`–`v4`)**: 0..12 integer range (`0 = EMPTY`, `1..12 = rhythm slots`). There was no top end-zone detent (`TOP:THRU` / `TOP:MUTE`), and no per-track configurable `activeZones`.
   - **v1.0 Freeze Baseline (`v5`)**: Normalized `0.0..1.0` proportional range (`0%..100%` evenly spans `0 = Bottom End-Zone` when enabled, `1..N = Active Pattern Zones`, and `N+1 = Top End-Zone` when enabled, with dynamic `"0 BOT"` / `"1".."N"` / `"TOP"` text formatting).
   - **Why proportional `0.0..1.0` instead of fixed `0..12` or `0..13`?** Keeping `0..12` would break single-lane automation across `TOP:THRU`, while a fixed `0..13` integer step count leaves the upper fader travel dead whenever a track uses fewer than 12 active rhythm slots. Proportional `0.0..1.0` preserves identical step positions on default 12-slot tracks while letting hardware faders mapped via DAW controller/remote-control lanes utilize the full `0%..100%` throw for any `1..12` slot count.

2. **Global Swing (`global_swing`) & Per-Track Swing Scale (`tXX_groove`)**
   - **Pre-release alpha (`v1`–`v3`)**: Each track had an independent bipolar `0..100` groove (`50 = straight`, `>50 = 8th swing`, `<50 = 16th shuffle`) with no single global master swing.
   - **v1.0 Freeze Baseline (`v5`)**: One master bipolar `global_swing` (`-100..+100`) combined with per-track `tXX_groove` (`0..100%` scaling depth), plus a per-track `legacyGroove` value for migrated v1–v3 projects. It preserves the original pattern-local timing and rate scaling, including tracks mixing 8th swing and 16th shuffle. Changing that track’s swing, or the global swing/grid, intentionally switches the affected tracks to the new swing model.
   - **Why not keep legacy `tXX_groove` bipolar semantics?** In live performance, adjusting swing across a drum kit requires one unified macro dial while allowing individual tracks (e.g., kick = 0%, hi-hat = 100%) to follow proportionally. Keeping `tXX_groove` as `50 = straight` on new projects would conflict with the `0..100%` scale shown on the faceplate.

3. **Zero External v1.0 Contract Broken**
   - Prior tags (`v0.1.0-alpha.1` through `v0.1.0-alpha.4`) were explicitly labeled early previews with ongoing format changes.
   - Freezing the **145-parameter contract** at the upcoming first official release gives both DAW projects and future versions a clean, self-consistent automation layout with zero legacy debt or duplicate parameter lanes—while still preserving **automatic XML project migration** for every alpha project (`v1`–`v4`).

---

## 2. Frozen v1.0 Host Parameter Contract (145 Parameters)

Every parameter ID, range, interval, and AU `ParameterID` `versionHint` below is locked by an automated regression test in `tests/MidiLearnTests.cpp` (`Parameter Freeze Contract Test`).

| Parameter ID | Count | Type & Range | Default | AU `versionHint` | Semantics |
| --- | ---: | --- | ---: | :---: | --- |
| `global_swing` | 1 | `Int (-100..+100)` | `0` | `2` (`Gen 2`) | Master swing: `-100%` 16th shuffle, `0%` straight, `+100%` 8th swing |
| `t01_slot` .. `t16_slot` | 16 | `Float (0.0..1.0)` | `4/13` | `1` (`Gen 1`) | Proportional 3-zone fader position (`0%..100%` evenly spans `0` bottom, `1..N` active slots, `T` top detent) |
| `t01_rate` .. `t16_rate` | 16 | `Choice (0..4)` | `2` (`1x`) | `1` (`Gen 1`) | Clock division: `1/3`, `1/2`, `1x`, `2x`, `3x` |
| `t01_velocity` .. `t16_velocity` | 16 | `Int (1..127)` | `100` | `1` (`Gen 1`) | Track base MIDI velocity |
| `t01_groove` .. `t16_groove` | 16 | `Int (0..100)` | `100` | `1` (`Gen 1`) | Per-track Swing % scaling `global_swing` |
| `t01_mod_amt` .. `t16_mod_amt` | 16 | `Int (0..100)` | `50` | `1` (`Gen 1`) | Velocity modulation curve depth % |
| `t01_mute` .. `t16_mute` | 16 | `Bool` | `false` | `1` (`Gen 1`) | Track mute (pre-M/S: silences both generated notes & live passthrough) |
| `t01_solo` .. `t16_solo` | 16 | `Bool` | `false` | `1` (`Gen 1`) | Track solo |
| `t01_loop_steps` .. `t16_loop_steps` | 16 | `Int (0..64)` | `0` (`OFF`) | `1` (`Gen 1`) | Non-destructive loop length override (`0 = follow pattern length`) |
| `t01_macro` .. `t16_macro` | 16 | `Int (0..100)` | `0` | `3` (`Gen 3`) | Per-track Performance Macro / direct parameter target |

**Total**: `1 + 16 × 9 = 145` parameters.

### Rules for Future Releases (v1.1+)
- **Never** rename, remove, or change the normalized meaning of any of the 145 IDs above.
- Any newly added host parameter must use a **new unique ID** and a strictly higher `versionHint` (`>= 4`) so existing AU/Logic Pro and VST3 automation curves remain intact.
- Saved XML states store explicit `<Parameters>` synced from the authoritative snapshot alongside structured `<Track>` elements, and preserve unknown future attributes/children (`version > 5`) across save/reload cycles.

---

## 3. Project & Preset XML Migration Matrix

All legacy compatibility logic is isolated in `Source/UpstreamCompatibility.h` so it can be audited, updated, or toggled independently of core sequencer code:

| Saved Schema Version | Automatic Migration Behavior on Load |
| --- | --- |
| **`v1` / `v2`** | Legacy 0-based `slot` shifted `+1` (`0..11 -> 1..12`); legacy `modMode` mapped to `ModShape`; default Open HH gate (`144` ticks) & Closed HH choke (`1 << 2`) applied; fill slots `10..12` default `velocityScale = 0.72`; legacy `GEN` vs `GEN+THRU` routing mapped cleanly; mixed-sign per-track grooves migrated to `globalSwing + groove% + exact per-track legacyGroove timing` across all 16 tracks (including hidden tracks). |
| **`v3`** | Shifts legacy 0-based `slot` (`0..11 -> 1..12`), applies `v3` groove migration (including opposite-sign hidden tracks via per-track `legacyGroove`), and sets `legacyThruBypassesMuteSolo` for `GEN+THRU` sessions so muted tracks keep passing live notes exactly as before. |
| **`v4`** | Sparse tracks omitting `slot` fall back to `legacyDefaultTrackSlot` (`1`, not `4`). Legacy `GEN` / `GEN+THRU` routing translates to per-track `topMode` / `midMode` / `bottomMode` + `unmappedMode`, and `<MappingPreset>` inherits the migrated routing baseline so opening a v4 project never shows a false dirty `*` indicator. |
| **`v5` (Current)** | Full 3-zone routing, `globalSwing`, optional per-track `legacyGroove`, `activeZones`, `macroMode` / `macroValue`, `padControlEnabled` / `noteLearnEnabled`, strict structural validation (rejects `version <= 0`, empty root with 0 tracks, duplicate track/pattern indices, missing `steps`, and `NaN`/`Inf` numeric attributes without clobbering live state). |
| **`v6+` (Future)** | Unknown root attributes and unknown child XML elements are captured into `Snapshot::preservedFutureXml` and emitted verbatim on re-save, preventing data loss when downgrading. |

---

## 4. Guidance for Upstream Maintainer Integration

If the upstream repository (`Slider Rhythm Lab`) wants to evaluate or merge these changes:

- **Brand & Bundle Identity Separation**: `CMakeLists.txt` and `CMakePresets.json` separate identity cleanly via CMake cache variables (`SLIDER_COMPANY_NAME`, `SLIDER_BUNDLE_ID`, `SLIDER_PLUGIN_MANUFACTURER_CODE`, `SLIDER_PLUGIN_CODE`, `SLIDER_PRODUCT_NAME`), defaulting to `Slider Rhythm Lab` / `Slrh` / `SlrM` / `Slider Rhythm MIDI`.
- **Decision Point for Upstream**:
  - **Option A (Recommended for v1.0)**: Adopt the v1.0 145-parameter freeze baseline documented above. All existing `v1`–`v4` DAW project files migrate automatically on open, while DAW automation tracks start cleanly with the proportional 3-zone fader (`0.0..1.0`) and master `global_swing` (`-100..+100`).
  - **Option B (If an external user base already relies on `v0.1.0-alpha.4` automation lanes)**: Keep `tXX_slot` normalized to `0..12` via the helpers already provided in `upstreamcompat::legacyV4NormalizedSlotToV5()` / `v5SlotToLegacyV4Normalized()` and expose the top zone as a separate Gen-4 boolean parameter. All real-time audio safety, MIDI lifecycle, persistence, Undo/Redo, and UI architecture improvements remain 100% independent of this choice.
