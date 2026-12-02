#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace sliderseq {

constexpr int maxTracks = 16;
constexpr int slotsPerTrack = 12;
constexpr int defaultTrackSlot = 4;
constexpr int legacyDefaultTrackSlot = 1;
constexpr int ticksPerQuarter = 288;
constexpr int ticksPerBar = ticksPerQuarter * 4;

enum class ModShape : int {
    rampUp = 0,
    rampDown = 1,
    cos8 = 2,
    cos16 = 3,
    random = 4,
    count = 5
};

enum class EndZoneMode : int {
    off = 0,    // No dedicated end detent; fader stops at 1 (bottom) or activeZones (top).
    block = 1,  // Dedicated end detent: generator OFF, matching incoming MIDI BLOCKED.
    thru = 2    // Dedicated end detent: generator OFF, matching incoming MIDI PASSED THROUGH (pre-M/S).
};

enum class MidRouteMode : int {
    gen = 0,        // Middle 1..activeZones: generator ON, matching incoming MIDI BLOCKED (replace).
    genPlusThru = 1 // Middle 1..activeZones: generator ON, matching incoming MIDI PASSED THROUGH (layer).
};

enum class UnmappedRouteMode : int {
    thru = 0,   // Notes not owned by any active track pass through.
    block = 1   // Notes not owned by any active track are blocked.
};

enum class InputChannelMatch : int {
    autoLiveCh1 = 0, // Exact (ch, note) first; fallback to note-only when incoming channel is 1 (CH 1-only VST3 hosts).
    omni = 1,        // Match any incoming channel by note number (exact channel still disambiguates shared notes).
    strict = 2       // Require exact (channel, note) match on all hosts.
};

enum class SwingGrid : int {
    sixteenth = 0, // 16th-note swing: shifts 2nd & 4th 16ths ('e' and 'a') within each 8th pair (144 ticks).
    eighth = 1     // 8th-note swing: shifts offbeat 8th ('&') within each quarter beat pair (288 ticks).
};

constexpr int maxMacroZones = 8;

enum class MacroTarget : int {
    none = 0,
    velocity = 1,   // 1..127
    modAmount = 2,  // 0..100
    swing = 3,      // 0..100
    gate = 4,       // 0..7 index into kMacroGateTicks
    loopSteps = 5,  // 0 = OFF, 1..64
    rate = 6,       // 0..4 index into kStandardRates
    velScale = 7,   // 10..200 (%)
    slot = 8,       // 0..13 (clamped to track min..max slot)
    densityUp = 9,  // 0..100% unipolar Ghost + Ratchet
    densityDn = 10, // 0..100% unipolar Thinning
    humanize = 11,  // 0..100% unipolar Loose Humanize
    tighten = 12,   // 0..100% unipolar Machine Tighten
    count = 13
};

enum class MacroZonePreset : int {
    empty = 0,
    build = 1,
    roll = 2,
    densityUp = 3,
    densityDn = 4,
    humanize = 5,
    tighten = 6
};

inline constexpr std::array<double, 8> kMacroGateTicks { 12.0, 18.0, 24.0, 48.0, 72.0, 144.0, 216.0, 288.0 };
inline constexpr std::array<const char*, 8> kMacroGateShortLabels { "1/96", "1/64", "1/48", "1/24", "1/16", "1/8", "3/16", "1/4" };
inline constexpr std::array<double, 5> kStandardRates { 1.0 / 3.0, 0.5, 1.0, 2.0, 3.0 };
inline constexpr std::array<const char*, 5> kStandardRateLabels { "1/3", "1/2", "1x", "2x", "3x" };

struct MacroZone {
    int startPct = 0;                // 0..100: Macro % where this zone starts (below = deadzone)
    int endPct = 100;                // 0..100: Macro % where this zone reaches targetValue (above = holds targetValue)
    MacroTarget target = MacroTarget::none;
    int targetValue = 0;             // Unipolar single-direction destination value in native target units

    bool operator== (const MacroZone& o) const noexcept {
        return startPct == o.startPct && endPct == o.endPct
            && target == o.target && targetValue == o.targetValue;
    }
};

inline MacroTarget clampMacroTarget (int raw) noexcept {
    return static_cast<MacroTarget> (std::clamp (raw, 0, static_cast<int> (MacroTarget::count) - 1));
}

inline int macroTargetMin (MacroTarget target) noexcept {
    switch (target) {
        case MacroTarget::velocity:  return 1;
        case MacroTarget::modAmount: return 0;
        case MacroTarget::swing:     return 0;
        case MacroTarget::gate:      return 0;
        case MacroTarget::loopSteps: return 0;
        case MacroTarget::rate:      return 0;
        case MacroTarget::velScale:  return 10;
        case MacroTarget::slot:      return 0;
        case MacroTarget::densityUp:
        case MacroTarget::densityDn:
        case MacroTarget::humanize:
        case MacroTarget::tighten:   return 0;
        case MacroTarget::none:
        case MacroTarget::count:     break;
    }
    return 0;
}

inline int macroTargetMax (MacroTarget target) noexcept {
    switch (target) {
        case MacroTarget::velocity:  return 127;
        case MacroTarget::modAmount: return 100;
        case MacroTarget::swing:     return 100;
        case MacroTarget::gate:      return 7;
        case MacroTarget::loopSteps: return 64;
        case MacroTarget::rate:      return 4;
        case MacroTarget::velScale:  return 200;
        case MacroTarget::slot:      return 13;
        case MacroTarget::densityUp:
        case MacroTarget::densityDn:
        case MacroTarget::humanize:
        case MacroTarget::tighten:   return 100;
        case MacroTarget::none:
        case MacroTarget::count:     break;
    }
    return 0;
}

inline int clampMacroTargetValue (MacroTarget target, int raw) noexcept {
    return std::clamp (raw, macroTargetMin (target), macroTargetMax (target));
}

inline MacroZone sanitizeMacroZone (MacroZone z) noexcept {
    z.startPct = std::clamp (z.startPct, 0, 100);
    z.endPct = std::clamp (z.endPct, z.startPct, 100);
    z.target = clampMacroTarget (static_cast<int> (z.target));
    z.targetValue = clampMacroTargetValue (z.target, z.targetValue);
    return z;
}

inline const char* macroTargetShortLabel (MacroTarget target) noexcept {
    switch (target) {
        case MacroTarget::none:      return "NONE";
        case MacroTarget::velocity:  return "VEL";
        case MacroTarget::modAmount: return "DEPTH";
        case MacroTarget::swing:     return "SWG";
        case MacroTarget::gate:      return "GATE";
        case MacroTarget::loopSteps: return "LOOP";
        case MacroTarget::rate:      return "RATE";
        case MacroTarget::velScale:  return "VEL %";
        case MacroTarget::slot:      return "SLOT";
        case MacroTarget::densityUp: return "DENS+";
        case MacroTarget::densityDn: return "DENS-";
        case MacroTarget::humanize:  return "HUM+";
        case MacroTarget::tighten:   return "TIGHT";
        case MacroTarget::count:     break;
    }
    return "NONE";
}

inline const char* macroTargetMenuLabel (MacroTarget target) noexcept {
    switch (target) {
        case MacroTarget::none:      return "None (Unassigned)";
        case MacroTarget::velocity:  return "VEL   - Velocity (1-127)";
        case MacroTarget::modAmount: return "DEPTH - Vel Mod Depth (0-100)";
        case MacroTarget::swing:     return "SWG   - Track Swing % (0-100%)";
        case MacroTarget::gate:      return "GATE  - Gate Length (1/96-1/4)";
        case MacroTarget::loopSteps: return "LOOP  - Loop Steps (OFF / 1-64)";
        case MacroTarget::rate:      return "RATE  - Clock Division (1/3-3x)";
        case MacroTarget::velScale:  return "VEL % - Slot Vel Scale (10-200%)";
        case MacroTarget::slot:      return "SLOT  - Pattern Fader Slot";
        case MacroTarget::densityUp: return "DENS+ - Ghost & Ratchet Density";
        case MacroTarget::densityDn: return "DENS- - Musical Thinning";
        case MacroTarget::humanize:  return "HUM+  - Loose Humanize";
        case MacroTarget::tighten:   return "TIGHT - Machine Tighten";
        case MacroTarget::count:     break;
    }
    return "None";
}

inline int nearestMacroGateIndex (double gateTicks) noexcept {
    int best = 2;
    double bestDiff = 1e9;
    for (int i = 0; i < 8; ++i) {
        const double d = std::abs (gateTicks - kMacroGateTicks[static_cast<size_t> (i)]);
        if (d < bestDiff) { bestDiff = d; best = i; }
    }
    return best;
}

inline std::array<MacroZone, maxMacroZones> makeDefaultMacroZones() noexcept {
    std::array<MacroZone, maxMacroZones> zones {};
    zones[0] = { 0, 100, MacroTarget::none, 0 };
    return zones;
}

inline const char* modShapeLabel (ModShape shape) noexcept {
    switch (shape) {
        case ModShape::rampUp: return "RAMP UP";
        case ModShape::rampDown: return "RAMP DN";
        case ModShape::cos8: return "COS 8";
        case ModShape::cos16: return "COS 16";
        case ModShape::random: return "RANDOM";
        case ModShape::count: break;
    }
    return "RAMP UP";
}

inline ModShape clampModShape (int raw) noexcept {
    return static_cast<ModShape> (std::clamp (raw, 0, static_cast<int> (ModShape::count) - 1));
}

inline EndZoneMode clampEndZoneMode (int raw) noexcept {
    return static_cast<EndZoneMode> (std::clamp (raw, 0, 2));
}

inline MidRouteMode clampMidRouteMode (int raw) noexcept {
    return static_cast<MidRouteMode> (std::clamp (raw, 0, 1));
}

inline UnmappedRouteMode clampUnmappedRouteMode (int raw) noexcept {
    return static_cast<UnmappedRouteMode> (std::clamp (raw, 0, 1));
}

inline InputChannelMatch clampInputChannelMatch (int raw) noexcept {
    return static_cast<InputChannelMatch> (std::clamp (raw, 0, 2));
}

inline SwingGrid clampSwingGrid (int raw) noexcept {
    return static_cast<SwingGrid> (std::clamp (raw, 0, 1));
}

inline int rateToIndex (double rate) noexcept {
    int best = 2;
    double bestDiff = std::abs (kStandardRates[2] - rate);
    for (int i = 0; i < 5; ++i) {
        const double diff = std::abs (kStandardRates[static_cast<size_t> (i)] - rate);
        if (diff < bestDiff) { bestDiff = diff; best = i; }
    }
    return best;
}

template <typename TrackType>
inline int defaultMacroTargetValueForTrack (MacroTarget target, const TrackType& track, float slotVelScale = 1.0f) noexcept {
    switch (target) {
        case MacroTarget::velocity:  return track.velocity >= 115 ? 55 : 127;
        case MacroTarget::modAmount: return track.modAmount >= 50 ? 0 : 80;
        case MacroTarget::swing:     return track.groove >= 50 ? 0 : 100;
        case MacroTarget::gate:      return nearestMacroGateIndex (track.gateTicks) >= 4 ? 1 : 5;
        case MacroTarget::loopSteps: return 2;
        case MacroTarget::rate:      return rateToIndex (track.rate) >= 3 ? 1 : 3;
        case MacroTarget::velScale:  return slotVelScale >= 1.25f ? 60 : 150;
        case MacroTarget::slot:      return std::clamp (track.activeZones, 1, slotsPerTrack);
        case MacroTarget::densityUp:
        case MacroTarget::densityDn:
        case MacroTarget::humanize:
        case MacroTarget::tighten:   return 100;
        case MacroTarget::none:
        case MacroTarget::count:     break;
    }
    return 0;
}

template <typename TrackType>
inline void applyMacroZonePreset (TrackType& track, MacroZonePreset preset) noexcept {
    track.macroZones = makeDefaultMacroZones();
    switch (preset) {
        case MacroZonePreset::empty:
            track.macroZoneCount = 1;
            break;
        case MacroZonePreset::build:
            track.macroZoneCount = 5;
            track.macroZones[0] = { 0,  60, MacroTarget::velocity,  127 };
            track.macroZones[1] = { 0,  50, MacroTarget::modAmount, 0 };
            track.macroZones[2] = { 40, 95, MacroTarget::loopSteps, 1 };
            track.macroZones[3] = { 82, 100, MacroTarget::rate,     3 }; // 2x
            track.macroZones[4] = { 0,  100, MacroTarget::gate,     1 }; // 1/64
            break;
        case MacroZonePreset::roll:
            track.macroZoneCount = 2;
            track.macroZones[0] = { 5,  87, MacroTarget::loopSteps, 1 };
            track.macroZones[1] = { 87, 100, MacroTarget::rate,     3 }; // 2x
            break;
        case MacroZonePreset::densityUp:
            track.macroZoneCount = 1;
            track.macroZones[0] = { 0, 100, MacroTarget::densityUp, 100 };
            break;
        case MacroZonePreset::densityDn:
            track.macroZoneCount = 1;
            track.macroZones[0] = { 0, 100, MacroTarget::densityDn, 100 };
            break;
        case MacroZonePreset::humanize:
            track.macroZoneCount = 1;
            track.macroZones[0] = { 0, 100, MacroTarget::humanize, 100 };
            break;
        case MacroZonePreset::tighten:
            track.macroZoneCount = 1;
            track.macroZones[0] = { 0, 100, MacroTarget::tighten, 100 };
            break;
    }
}

inline double evaluateMacroZoneProgress (const MacroZone& z, int macroValue) noexcept {
    const int mv = std::clamp (macroValue, 0, 100);
    if (mv <= 0) return 0.0;
    const int s = std::clamp (z.startPct, 0, 100);
    const int e = std::clamp (z.endPct, s, 100);
    if (s == e) return mv >= s ? 1.0 : 0.0;
    if (mv <= s) return 0.0;
    if (mv >= e) return 1.0;
    return static_cast<double> (mv - s) / static_cast<double> (e - s);
}

inline const char* endZoneShortLabel (EndZoneMode mode) noexcept {
    switch (mode) {
        case EndZoneMode::off: return "OFF";
        case EndZoneMode::block: return "MUTE";
        case EndZoneMode::thru: return "THRU";
    }
    return "OFF";
}

inline int trackMinSlot (EndZoneMode bottomMode) noexcept {
    return bottomMode == EndZoneMode::off ? 1 : 0;
}

inline int trackMaxSlot (int activeZones, EndZoneMode topMode) noexcept {
    const int z = std::clamp (activeZones, 1, slotsPerTrack);
    return topMode == EndZoneMode::off ? z : (z + 1);
}

inline int clampTrackSlot (int slot, int activeZones, EndZoneMode bottomMode, EndZoneMode topMode) noexcept {
    return std::clamp (slot, trackMinSlot (bottomMode), trackMaxSlot (activeZones, topMode));
}

// Single authoritative slot assignment rule shared by UI, hardware MIDI, host APVTS, and state restore.
template <typename TrackType>
inline void applyTrackSlotValue (TrackType& track, int rawSlot) noexcept {
    track.slot = clampTrackSlot (rawSlot, track.activeZones, track.bottomMode, track.topMode);
    if (isTrackGeneratingZone (track.slot, track.activeZones, track.bottomMode, track.topMode))
        track.lastPatternSlot = track.slot;
    else
        track.lastPatternSlot = std::clamp (track.lastPatternSlot, 1, std::clamp (track.activeZones, 1, slotsPerTrack));
}

// Maps normalized host parameter [0..1] proportionally across the track's active entries [minS..maxS],
// with a narrow proportional hysteresis band (~1% of travel) on adjacent boundary crossings so analog
// hardware faders mapped via DAW Remote Controls / VST3 automation never chatter between neighboring slots.
inline float trackSlotToNormalized (int slot, int activeZones, EndZoneMode bottomMode, EndZoneMode topMode) noexcept {
    const int minS = trackMinSlot (bottomMode);
    const int maxS = trackMaxSlot (activeZones, topMode);
    if (maxS <= minS)
        return 0.0f;
    const int clamped = std::clamp (slot, minS, maxS);
    return static_cast<float> (clamped - minS) / static_cast<float> (maxS - minS);
}

inline int normalizedToTrackSlot (float norm01, int activeZones, EndZoneMode bottomMode, EndZoneMode topMode) noexcept {
    const int minS = trackMinSlot (bottomMode);
    const int maxS = trackMaxSlot (activeZones, topMode);
    if (maxS <= minS)
        return minS;
    if (! std::isfinite (norm01) || norm01 <= 0.0f)
        return minS;
    if (norm01 >= 1.0f)
        return maxS;
    const double exact = static_cast<double> (minS) + static_cast<double> (norm01) * static_cast<double> (maxS - minS);
    return std::clamp (static_cast<int> (std::lround (exact)), minS, maxS);
}

inline int normalizedToTrackSlotWithHysteresis (float norm01, int currentSlot,
                                                int activeZones, EndZoneMode bottomMode, EndZoneMode topMode) noexcept {
    const int minS = trackMinSlot (bottomMode);
    const int maxS = trackMaxSlot (activeZones, topMode);
    if (maxS <= minS)
        return minS;
    if (! std::isfinite (norm01) || norm01 <= 0.0f)
        return minS;
    if (norm01 >= 1.0f)
        return maxS;
    const double clamped = std::clamp (static_cast<double> (norm01), 0.0, 1.0);
    const double span = static_cast<double> (maxS - minS);
    const double exact = static_cast<double> (minS) + clamped * span;
    const int candidate = std::clamp (static_cast<int> (std::lround (exact)), minS, maxS);
    const int clampedCur = std::clamp (currentSlot, minS, maxS);
    if (candidate == clampedCur)
        return clampedCur;
    if (std::abs (candidate - clampedCur) == 1) {
        const double boundary = (static_cast<double> (std::min (candidate, clampedCur) - minS) + 0.5) / span;
        const double hyst = std::min (0.01, 0.12 / span);
        if (candidate > clampedCur && clamped < boundary + hyst)
            return clampedCur;
        if (candidate < clampedCur && clamped > boundary - hyst)
            return clampedCur;
    }
    return candidate;
}

// Maps 7-bit hardware MIDI CC (0..127) to track slot [minS..maxS] with 1.5-CC hysteresis around step boundaries
// to prevent jittery hardware faders oscillating across zone borders (e.g. 12 <-> TOP THRU), while guaranteeing
// exact CC 0 -> minS and CC 127 -> maxS endpoint reachability.
inline int mapCcToTrackSlotWithHysteresis (int ccVal, int currentSlot, int minS, int maxS) noexcept {
    const int d2 = std::clamp (ccVal, 0, 127);
    if (maxS <= minS) return minS;
    if (d2 == 0) return minS;
    if (d2 == 127) return maxS;
    const double span = static_cast<double> (maxS - minS);
    const double exact = static_cast<double> (minS) + static_cast<double> (d2) * span / 127.0;
    const int candidate = std::clamp (static_cast<int> (std::lround (exact)), minS, maxS);
    const int clampedCur = std::clamp (currentSlot, minS, maxS);
    if (candidate == clampedCur) return clampedCur;
    // Apply hysteresis only to adjacent single-step boundary crossings (keeps fast throws responsive).
    if (std::abs (candidate - clampedCur) == 1) {
        const double boundaryCc = ((static_cast<double> (std::min (candidate, clampedCur) - minS) + 0.5) * 127.0) / span;
        constexpr double kHysteresisCc = 1.25;
        if (candidate > clampedCur && static_cast<double> (d2) < boundaryCc + kHysteresisCc)
            return clampedCur;
        if (candidate < clampedCur && static_cast<double> (d2) > boundaryCc - kHysteresisCc)
            return clampedCur;
    }
    return candidate;
}

inline bool isTrackInBottomZone (int slot, EndZoneMode bottomMode) noexcept {
    return bottomMode != EndZoneMode::off && slot <= 0;
}

inline bool isTrackInTopZone (int slot, int activeZones, EndZoneMode topMode) noexcept {
    return topMode != EndZoneMode::off && slot > std::clamp (activeZones, 1, slotsPerTrack);
}

inline bool isTrackGeneratingZone (int slot, int activeZones, EndZoneMode bottomMode, EndZoneMode topMode) noexcept {
    const int z = std::clamp (activeZones, 1, slotsPerTrack);
    return ! isTrackInBottomZone (slot, bottomMode)
        && ! isTrackInTopZone (slot, z, topMode)
        && slot >= 1 && slot <= z;
}

// Preserves semantic zone (TOP stays TOP, BOT stays BOT, MID stays 1..newZones and never spills into TOP)
// whenever activeZones, topMode, or bottomMode changes or a Mapping Preset is loaded.
inline int remapSlotForConfigChange (int oldSlot,
                                     int oldZones, EndZoneMode oldBottom, EndZoneMode oldTop,
                                     int newZones, EndZoneMode newBottom, EndZoneMode newTop) noexcept {
    const int nz = std::clamp (newZones, 1, slotsPerTrack);
    if (isTrackInTopZone (oldSlot, oldZones, oldTop))
        return newTop != EndZoneMode::off ? (nz + 1) : nz;
    if (isTrackInBottomZone (oldSlot, oldBottom))
        return newBottom != EndZoneMode::off ? 0 : 1;
    return std::clamp (oldSlot, 1, nz);
}

// Pre-M/S track input routing: returns true if incoming notes owned by this track pass through.
inline bool trackPassesInputPreMute (int slot, int activeZones,
                                     EndZoneMode bottomMode, MidRouteMode midMode, EndZoneMode topMode) noexcept {
    if (isTrackInBottomZone (slot, bottomMode)) return bottomMode == EndZoneMode::thru;
    if (isTrackInTopZone (slot, activeZones, topMode)) return topMode == EndZoneMode::thru;
    return midMode == MidRouteMode::genPlusThru;
}

inline ModShape legacyModShape (int trackIndex, int legacyModMode) noexcept {
    const int mode = std::clamp (legacyModMode, 0, 2);
    if (mode == 2) return ModShape::random;
    if (trackIndex < 2) return mode == 0 ? ModShape::rampUp : ModShape::rampDown;
    return mode == 0 ? ModShape::cos8 : ModShape::cos16;
}

struct Pattern {
    std::string name;
    int grid = 16;
    int length = 16;
    std::array<bool, 64> steps {};
    int subdivision = 16; // Steps per four quarter notes, independent of pattern length.
    float velocityScale = 1.0f;

    double stepTicks() const { return static_cast<double> (ticksPerBar) / subdivision; }

    void resize (int stepsInGrid) { grid = length = stepsInGrid; }
};

struct Track {
    std::string name = "TRACK";
    std::array<Pattern, slotsPerTrack> patterns {};
    int slot = defaultTrackSlot;            // 0 = bottom end-zone (if bottomMode != off), 1..activeZones = pattern, activeZones+1 = top end-zone (if topMode != off).
    int lastPatternSlot = defaultTrackSlot; // 1..activeZones: persistent editing target when fader sits in TOP or 0 end-zone.
    int activeZones = 12;    // 1..12 configurable fader partition count.
    EndZoneMode topMode = EndZoneMode::thru;
    MidRouteMode midMode = MidRouteMode::gen;
    EndZoneMode bottomMode = EndZoneMode::block;
    int macroZoneCount = 1;  // 1..maxMacroZones (default 1 zone: 0..100%)
    std::array<MacroZone, maxMacroZones> macroZones = makeDefaultMacroZones();
    int macroValue = 0;      // Unipolar 0..100% (0 = idle)
    double rate = 1.0;
    int midiNote = 36;
    int midiChannel = 10;
    int velocity = 100;
    int legacyGroove = -1; // Pre-v4 0..100 timing; -1 uses current global swing.
    int groove = 100;        // Per-track Swing % (0..100, default 100% so Global Swing applies directly; 0% opts out).
    ModShape modShape = ModShape::rampUp;
    int modAmount = 0;       // Per-track Velocity Mod depth (0..100, default OFF).
    int loopStepsOverride = 0; // 0 = use active pattern length, 1..64 = non-destructive loop step cap.
    double gateTicks = 24.0;
    uint16_t chokeMask = 0;  // Bit j set => this track suppresses track j when hitting the same nominal tick.
    bool muted = false;
    bool solo = false;
};

struct State {
    std::array<Track, maxTracks> tracks {};
    int trackCount = 4;
    int globalSwing = 0; // Bipolar -100..+100: negative = early pull, 0 = straight, positive = late swing.
    SwingGrid swingGrid = SwingGrid::sixteenth;
    UnmappedRouteMode unmappedMode = UnmappedRouteMode::thru;
    InputChannelMatch inputChannelMatch = InputChannelMatch::autoLiveCh1;
    bool legacyThruBypassesMuteSolo = false; // Preserves pre-v5 GEN+THRU input forwarding semantics across re-saves.
};

struct Event {
    double absoluteTick = 0.0;
    double nominalTick = 0.0;
    int trackIndex = 0;
    int channel = 10;
    int note = 36;
    int velocity = 0;
    bool noteOn = false;
};

struct RenderPattern {
    int grid = 16;
    int length = 16;
    int subdivision = 16;
    uint64_t stepsMask = 0;
    float velocityScale = 1.0f;

    double stepTicks() const noexcept { return static_cast<double> (ticksPerBar) / subdivision; }

    bool step (int index) const noexcept {
        return index >= 0 && index < 64 && ((stepsMask >> static_cast<unsigned> (index)) & 1ull) != 0ull;
    }

    void setStep (int index, bool enabled) noexcept {
        if (index < 0 || index >= 64) return;
        const uint64_t bit = 1ull << static_cast<unsigned> (index);
        if (enabled) stepsMask |= bit;
        else stepsMask &= ~bit;
    }

    void resize (int stepsInGrid) noexcept {
        grid = length = std::clamp (stepsInGrid, 1, 64);
    }
};

struct RenderTrack {
    std::array<RenderPattern, slotsPerTrack> patterns {};
    int slot = defaultTrackSlot;
    int lastPatternSlot = defaultTrackSlot;
    int activeZones = 12;
    EndZoneMode topMode = EndZoneMode::thru;
    MidRouteMode midMode = MidRouteMode::gen;
    EndZoneMode bottomMode = EndZoneMode::block;
    int macroZoneCount = 1;
    std::array<MacroZone, maxMacroZones> macroZones = makeDefaultMacroZones();
    int macroValue = 0;
    double rate = 1.0;
    int midiNote = 36;
    int midiChannel = 10;
    int velocity = 100;
    int legacyGroove = -1; // Pre-v4 0..100 timing; -1 uses current global swing.
    int groove = 100;
    ModShape modShape = ModShape::rampUp;
    int modAmount = 0;
    int loopStepsOverride = 0;
    double gateTicks = 24.0;
    uint16_t chokeMask = 0;
    bool muted = false;
    bool solo = false;
};

enum class PlaybackMode : int {
    gen = 0,          // Active (per-track 3-zone routing + unmappedMode).
    genPlusThru = 1,  // Legacy v1-v3 compatibility value (migrated on load).
    thru = 2          // Master bypass (ALL THRU: generator off, all incoming MIDI passed through).
};

struct RenderState {
    std::array<RenderTrack, maxTracks> tracks {};
    int trackCount = 4;
    int globalSwing = 0;
    SwingGrid swingGrid = SwingGrid::sixteenth;
    PlaybackMode playbackMode = PlaybackMode::gen;
    UnmappedRouteMode unmappedMode = UnmappedRouteMode::thru;
    InputChannelMatch inputChannelMatch = InputChannelMatch::autoLiveCh1;
    bool legacyThruBypassesMuteSolo = false;
};

struct OnsetEvent {
    double absoluteTick = 0.0;
    double nominalTick = 0.0;
    double gateTicks = 24.0;
    int64_t cycle = 0;
    int trackIndex = 0;
    int stepIndex = 0;
    int subIndex = 0;
    int channel = 10;
    int note = 36;
    int velocity = 100;
};

template <typename TrackType>
inline int resolveEditingPatternIndex (const TrackType& track) noexcept {
    const int maxZ = std::clamp (track.activeZones, 1, slotsPerTrack);
    if (isTrackGeneratingZone (track.slot, maxZ, track.bottomMode, track.topMode))
        return std::clamp (track.slot - 1, 0, maxZ - 1);
    return std::clamp (track.lastPatternSlot - 1, 0, maxZ - 1);
}

inline RenderPattern toRenderPattern (const Pattern& pattern) noexcept {
    RenderPattern out;
    out.grid = std::clamp (pattern.grid, 1, 64);
    out.subdivision = std::clamp (pattern.subdivision, 1, 64);
    out.length = std::clamp (pattern.length, 1, out.grid);
    out.velocityScale = std::isfinite (pattern.velocityScale)
        ? std::clamp (pattern.velocityScale, 0.1f, 2.0f) : 1.0f;
    uint64_t mask = 0;
    for (int i = 0; i < 64; ++i)
        if (pattern.steps[static_cast<size_t> (i)]) mask |= (1ull << static_cast<unsigned> (i));
    out.stepsMask = mask;
    return out;
}

inline RenderTrack toRenderTrack (const Track& track) noexcept {
    RenderTrack out;
    out.activeZones = std::clamp (track.activeZones, 1, slotsPerTrack);
    out.topMode = track.topMode;
    out.midMode = track.midMode;
    out.bottomMode = track.bottomMode;
    out.macroZoneCount = std::clamp (track.macroZoneCount, 1, maxMacroZones);
    for (int z = 0; z < maxMacroZones; ++z)
        out.macroZones[static_cast<size_t> (z)] = sanitizeMacroZone (track.macroZones[static_cast<size_t> (z)]);
    out.macroValue = std::clamp (track.macroValue, 0, 100);
    out.slot = clampTrackSlot (track.slot, out.activeZones, out.bottomMode, out.topMode);
    out.lastPatternSlot = isTrackGeneratingZone (out.slot, out.activeZones, out.bottomMode, out.topMode)
        ? out.slot : std::clamp (track.lastPatternSlot, 1, out.activeZones);
    out.rate = (std::isfinite (track.rate) && track.rate > 0.0) ? track.rate : 1.0;
    out.midiNote = std::clamp (track.midiNote, 0, 127);
    out.midiChannel = std::clamp (track.midiChannel, 1, 16);
    out.velocity = std::clamp (track.velocity, 1, 127);
    out.legacyGroove = std::clamp (track.legacyGroove, -1, 100);
    out.groove = std::clamp (track.groove, 0, 100);
    out.modShape = track.modShape;
    out.modAmount = std::clamp (track.modAmount, 0, 100);
    out.loopStepsOverride = std::clamp (track.loopStepsOverride, 0, 64);
    out.gateTicks = std::isfinite (track.gateTicks) ? std::clamp (track.gateTicks, 6.0, 288.0) : 24.0;
    out.chokeMask = track.chokeMask;
    out.muted = track.muted;
    out.solo = track.solo;
    for (size_t i = 0; i < slotsPerTrack; ++i)
        out.patterns[i] = toRenderPattern (track.patterns[i]);
    return out;
}

inline RenderState toRenderState (const State& state, PlaybackMode playbackMode) noexcept {
    RenderState out;
    out.trackCount = std::clamp (state.trackCount, 1, maxTracks);
    out.globalSwing = std::clamp (state.globalSwing, -100, 100);
    out.swingGrid = state.swingGrid;
    out.playbackMode = playbackMode;
    out.unmappedMode = state.unmappedMode;
    out.inputChannelMatch = state.inputChannelMatch;
    out.legacyThruBypassesMuteSolo = state.legacyThruBypassesMuteSolo;
    for (size_t i = 0; i < maxTracks; ++i)
        out.tracks[i] = toRenderTrack (state.tracks[i]);
    return out;
}

inline void applyRenderPattern (const RenderPattern& src, Pattern& dst) noexcept {
    dst.grid = std::clamp (src.grid, 1, 64);
    dst.subdivision = std::clamp (src.subdivision, 1, 64);
    dst.length = std::clamp (src.length, 1, dst.grid);
    dst.velocityScale = std::isfinite (src.velocityScale)
        ? std::clamp (src.velocityScale, 0.1f, 2.0f) : 1.0f;
    for (int i = 0; i < 64; ++i)
        dst.steps[static_cast<size_t> (i)] = src.step (i);
}

inline RenderPattern sanitizeRenderPattern (const RenderPattern& src) noexcept {
    RenderPattern out = src;
    out.grid = std::clamp (src.grid, 1, 64);
    out.subdivision = std::clamp (src.subdivision, 1, 64);
    out.length = std::clamp (src.length, 1, out.grid);
    out.velocityScale = std::isfinite (src.velocityScale)
        ? std::clamp (src.velocityScale, 0.1f, 2.0f) : 1.0f;
    return out;
}

inline int legacyStepCount (int grid, int length) {
    return std::clamp ((length * grid + 15) / 16, 1, grid);
}

inline Pattern makePattern (std::string name, int grid, std::initializer_list<int> steps, float velocityScale = 1.0f) {
    Pattern result;
    result.name = std::move (name);
    result.grid = result.length = result.subdivision = grid;
    result.velocityScale = velocityScale;
    for (auto step : steps)
        if (step >= 0 && step < grid && step < 64) result.steps[static_cast<size_t> (step)] = true;
    return result;
}

inline State makeDefaultState() {
    State state;
    state.globalSwing = 0;
    state.swingGrid = SwingGrid::sixteenth;
    state.unmappedMode = UnmappedRouteMode::thru;
    state.inputChannelMatch = InputChannelMatch::autoLiveCh1;
    const std::array<const char*, 4> names { "KICK", "SNARE", "CLOSED HH", "OPEN HH" };
    const std::array<int, 4> notes { 36, 38, 42, 46 }; // Standard C1-B2 GM drum note range.
    for (int i = 0; i < maxTracks; ++i) {
        auto& track = state.tracks[static_cast<size_t> (i)];
        track.name = i < 4 ? names[static_cast<size_t> (i)] : "TRACK " + std::to_string (i + 1);
        track.slot = defaultTrackSlot;
        track.lastPatternSlot = defaultTrackSlot;
        track.activeZones = 12;
        track.topMode = EndZoneMode::thru;
        track.midMode = MidRouteMode::gen;
        track.bottomMode = EndZoneMode::block;
        track.macroZoneCount = 1;
        track.macroZones = makeDefaultMacroZones();
        track.macroValue = 0;
        track.groove = 100;
        track.modAmount = 0;
        track.midiNote = i < 4 ? notes[static_cast<size_t> (i)] : 48 + i - 4;
        track.modShape = i < 2 ? ModShape::rampUp : ModShape::cos8;
        track.gateTicks = i == 3 ? 144.0 : 24.0;
        track.chokeMask = i == 3 ? static_cast<uint16_t> (1u << 2) : 0u;
        for (int slot = 0; slot < slotsPerTrack; ++slot)
            track.patterns[static_cast<size_t> (slot)] = makePattern (slot >= 9 ? "Fill" : "Empty", 16, {}, slot >= 9 ? 0.72f : 1.0f);
    }
    // Energy progression per voice: Slots 1..3 sparse -> Slot 4 (default) core groove -> Slots 5..9 dense/syncopated -> Slots 10..12 fills.
    auto& kick = state.tracks[0].patterns;
    kick = { makePattern ("One",16,{0}), makePattern ("One and three",16,{0,8}),
             makePattern ("Two-step",16,{0,10}), makePattern ("Four on floor",16,{0,4,8,12}),
             makePattern ("Four plus push",16,{0,4,8,12,14}), makePattern ("Offbeat",16,{2,6,10,14}),
             makePattern ("Break A",16,{0,7,10}), makePattern ("Break B",16,{0,6,11,14}),
             makePattern ("Triplet",12,{0,6,7,9}), makePattern ("Fill double",16,{0,4,8,12,14,15},0.72f),
             makePattern ("Fill syncopated",16,{0,4,8,10,12,14,15},0.72f), makePattern ("Fill triplet",12,{0,3,6,9,10,11},0.72f) };
    auto& snare = state.tracks[1].patterns;
    snare = { makePattern ("Beat four",16,{12}), makePattern ("Beat two",16,{4}),
              makePattern ("Half time",16,{8}), makePattern ("Backbeat 2/4",16,{4,12}),
              makePattern ("Backbeat plus tail",16,{4,12,15}), makePattern ("Syncopated",16,{4,11}),
              makePattern ("Break response",16,{4,10,12}), makePattern ("Triplet accent",12,{3,8,9}),
              makePattern ("Break variation",16,{4,11,13}), makePattern ("Fill double",16,{4,12,14,15},0.72f),
              makePattern ("Fill roll",32,{8,24,25,26,27,28,29,30,31},0.72f), makePattern ("Fill triplet",12,{3,9,10,11},0.72f) };
    auto& hat = state.tracks[2].patterns;
    hat = { makePattern ("Quarters",16,{0,4,8,12}), makePattern ("Offbeat eighths",16,{2,6,10,14}),
            makePattern ("Triplet pairs",12,{0,1,2,6,7,8}), makePattern ("Eighths",16,{0,2,4,6,8,10,12,14}),
            makePattern ("Broken sixteenths",16,{0,2,3,6,8,10,11,14}), makePattern ("Shifted eighths",16,{0,3,4,7,8,11,12,15}),
            makePattern ("Tail rush",16,{0,2,4,6,8,10,12,13,14,15}), makePattern ("Eighth triplets",12,{0,1,2,3,4,5,6,7,8,9,10,11}),
            makePattern ("Sixteenths",16,{0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15}), makePattern ("Fill 32nds",32,{0,4,8,12,16,20,24,25,26,27,28,29,30,31},0.72f),
            makePattern ("Fill 64ths",64,{0,8,16,24,32,40,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63},0.72f),
            makePattern ("Fill triplets",48,{0,6,12,18,24,30,36,37,38,39,40,41,42,43,44,45,46,47},0.72f) };
    auto& open = state.tracks[3].patterns;
    open = { makePattern ("End only",16,{14}), makePattern ("Alternate offbeat",16,{2,10}),
             makePattern ("Second half",16,{10,14}), makePattern ("Offbeat open",16,{2,6,10,14}),
             makePattern ("First three offbeats",16,{2,6,10}), makePattern ("Each beat",16,{0,4,8,12}),
             makePattern ("Broken open",16,{2,9,14}), makePattern ("Syncopated 16ths",16,{3,7,11,15}),
             makePattern ("Triplet open",12,{1,4,7,10}), makePattern ("Fill double",16,{2,6,10,12,14},0.72f),
             makePattern ("Fill 16ths",16,{2,6,10,12,13,14,15},0.72f), makePattern ("Fill triplet",12,{1,4,7,9,10,11},0.72f) };
    return state;
}

// Monotonic piecewise-linear host-timeline groove warp (bipolar early/late):
// - globalSwing (-100..+100) scaled by trackSwingPercent (0..100).
// - Positive (+1..+100): delays offbeats (50% -> 75%, late swing).
// - Negative (-100..-1): pulls offbeats earlier (50% -> 25%, early pull).
// - SwingGrid::sixteenth (default): 144-tick pairs (shifts 'e' & 'a'; beats 1,2,3,4 and '&' stay strictly anchored).
// - SwingGrid::eighth: 288-tick pairs (shifts '&'; beats 1,2,3,4 stay strictly anchored).
inline double grooveOffsetValue (int globalSwing, int trackSwingPercent, double hostTick,
                                 SwingGrid grid = SwingGrid::sixteenth) noexcept {
    const double effective = (std::clamp (globalSwing, -100, 100) / 100.0)
                           * (std::clamp (trackSwingPercent, 0, 100) / 100.0);
    if (std::abs (effective) < 1e-9) return 0.0;
    const double pairTicks = (grid == SwingGrid::eighth) ? 288.0 : 144.0;
    const double half = pairTicks * 0.5;
    const double midRatio = 0.5 + 0.25 * effective;
    double x = std::fmod (hostTick, pairTicks);
    if (x < 0.0) x += pairTicks;
    const double warped = x < half
        ? x * (2.0 * midRatio)
        : midRatio * pairTicks + (x - half) * (2.0 * (1.0 - midRatio));
    return warped - x;
}

inline double legacyGrooveOffset (int groove, double phaseTick) noexcept {
    if (groove == 50) return 0.0;
    const auto rounded = static_cast<int64_t> (std::llround (phaseTick));
    if (groove < 50)
        return rounded % 144 == 72 ? 36.0 * (50 - groove) / 50.0 : 0.0;
    return rounded % 288 == 144 ? 72.0 * (groove - 50) / 50.0 : 0.0;
}

inline double legacyGrooveBound (int groove, double rate) noexcept {
    return (groove < 50 ? 36.0 : 72.0) * std::abs (groove - 50) / (50.0 * rate);
}

template<typename Sequence>
inline void clearLegacyGrooves (Sequence& sequence) noexcept {
    for (auto& track : sequence.tracks) track.legacyGroove = -1;
}

inline double grooveOffset (const State& state, const Track& track, double phaseTick) noexcept {
    if (track.legacyGroove >= 0)
        return legacyGrooveOffset (track.legacyGroove, phaseTick) / track.rate;
    return grooveOffsetValue (state.globalSwing, track.groove, phaseTick, state.swingGrid);
}

inline double accentValue (ModShape modShape, int modAmount, int midiNote, double phaseTick, double period) noexcept {
    const auto amount = std::clamp (modAmount / 100.0, 0.0, 1.0);
    double shape = 1.0;
    switch (modShape) {
        case ModShape::rampUp:
            shape = period > 0.0 ? phaseTick / period : 1.0;
            break;
        case ModShape::rampDown:
            shape = period > 0.0 ? 1.0 - phaseTick / period : 1.0;
            break;
        case ModShape::cos8:
            shape = (1.0 + std::cos (2.0 * 3.141592653589793 * phaseTick / 288.0)) * 0.5;
            break;
        case ModShape::cos16:
            shape = (1.0 + std::cos (2.0 * 3.141592653589793 * phaseTick / 144.0)) * 0.5;
            break;
        case ModShape::random: {
            const auto seed = static_cast<uint32_t> (std::llround (phaseTick) * 1103515245u + midiNote * 12345u);
            shape = ((seed ^ (seed >> 13)) & 0xffffu) / 65535.0;
            break;
        }
        case ModShape::count:
            break;
    }
    return 1.0 - amount + amount * (0.35 + 0.65 * shape);
}

inline double accent (const Track& track, double phaseTick, double period) {
    return accentValue (track.modShape, track.modAmount, track.midiNote, phaseTick, period);
}

inline int effectivePatternLength (int patternLength, int patternGrid, int loopStepsOverride) noexcept {
    const int clampedGrid = std::clamp (patternGrid, 1, 64);
    if (loopStepsOverride > 0)
        return std::clamp (loopStepsOverride, 1, clampedGrid);
    return std::clamp (patternLength, 1, clampedGrid);
}

inline double deterministicUnitHash (uint32_t a, uint32_t b, uint32_t c) noexcept {
    uint32_t x = a * 747796405u + b * 2891336453u + c * 277803737u + 1234567u;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return static_cast<double> (x & 0x00ffffffu) / static_cast<double> (0x01000000u);
}

struct EffectiveTrackParams {
    int velocity = 100;
    int groove = 100;
    int modAmount = 0;
    int loopStepsOverride = 0;
    int rollStepOffset = 0;    // Anchors Macro-shortened windows onto the first active step if [0..len) is silent.
    bool macroShortened = false;
    double rate = 1.0;
    double gateTicks = 24.0;
    float velocityScale = 1.0f;
    int slot = defaultTrackSlot;
    double densityDelta = 0.0; // -1..+1
    double humanLoose = 0.0;   // 0..1
};

struct RenderWindowContext {
    double barLengthTicks = static_cast<double> (ticksPerBar);
    double barOriginTick = 0.0;
    bool hasLoopBounds = false;
    double loopStartTick = 0.0;
    double loopEndTick = 0.0;
};

template <typename PatternType>
inline bool patternStepActive (const PatternType& pat, int idx) noexcept {
    if (idx < 0 || idx >= 64) return false;
    if constexpr (std::is_same_v<PatternType, RenderPattern>)
        return pat.step (idx);
    else
        return pat.steps[static_cast<size_t> (idx)];
}

template <typename TrackType>
inline std::array<int, maxMacroZones> sortedMacroZoneOrder (const TrackType& track, int& outCount) noexcept {
    outCount = std::clamp (track.macroZoneCount, 1, maxMacroZones);
    std::array<int, maxMacroZones> order {};
    for (int i = 0; i < outCount; ++i) order[static_cast<size_t> (i)] = i;
    // Insertion sort by (startPct, index) — deterministic, zero allocations, <= 8 elements.
    for (int i = 1; i < outCount; ++i) {
        const int key = order[static_cast<size_t> (i)];
        const int keyStart = track.macroZones[static_cast<size_t> (key)].startPct;
        int j = i - 1;
        while (j >= 0) {
            const int prev = order[static_cast<size_t> (j)];
            const int prevStart = track.macroZones[static_cast<size_t> (prev)].startPct;
            if (prevStart > keyStart || (prevStart == keyStart && prev > key)) {
                order[static_cast<size_t> (j + 1)] = prev;
                --j;
            } else {
                break;
            }
        }
        order[static_cast<size_t> (j + 1)] = key;
    }
    return order;
}

template <typename TrackType>
inline int resolveEffectiveTrackSlot (const TrackType& track) noexcept {
    int effSlot = clampTrackSlot (track.slot, track.activeZones, track.bottomMode, track.topMode);
    const int mv = std::clamp (track.macroValue, 0, 100);
    if (mv <= 0) return effSlot;
    int count = 0;
    const auto order = sortedMacroZoneOrder (track, count);
    double curSlot = static_cast<double> (effSlot);
    for (int i = 0; i < count; ++i) {
        const auto& z = track.macroZones[static_cast<size_t> (order[static_cast<size_t> (i)])];
        if (z.target != MacroTarget::slot) continue;
        const double t = evaluateMacroZoneProgress (z, mv);
        if (t <= 0.0) continue;
        const int dst = clampTrackSlot (z.targetValue, track.activeZones, track.bottomMode, track.topMode);
        curSlot = curSlot + (static_cast<double> (dst) - curSlot) * t;
    }
    return clampTrackSlot (static_cast<int> (std::lround (curSlot)), track.activeZones, track.bottomMode, track.topMode);
}

template <typename TrackType, typename PatternType>
inline EffectiveTrackParams computeEffectiveTrackForPattern (const TrackType& track, const PatternType& pattern) noexcept {
    EffectiveTrackParams eff;
    eff.velocity = std::clamp (track.velocity, 1, 127);
    eff.groove = std::clamp (track.groove, 0, 100);
    eff.modAmount = std::clamp (track.modAmount, 0, 100);
    eff.loopStepsOverride = std::clamp (track.loopStepsOverride, 0, 64);
    eff.rate = track.rate;
    eff.gateTicks = std::clamp (track.gateTicks, 6.0, 288.0);
    eff.velocityScale = std::isfinite (pattern.velocityScale)
        ? std::clamp (pattern.velocityScale, 0.1f, 2.0f) : 1.0f;
    eff.slot = resolveEffectiveTrackSlot (track);

    const int mv = std::clamp (track.macroValue, 0, 100);
    const int baseLen = effectivePatternLength (pattern.length, pattern.grid, track.loopStepsOverride);
    bool macroShortened = false;

    if (mv > 0) {
        int count = 0;
        const auto order = sortedMacroZoneOrder (track, count);
        double curVel = static_cast<double> (eff.velocity);
        double curGroove = static_cast<double> (eff.groove);
        double curMod = static_cast<double> (eff.modAmount);
        double curGate = eff.gateTicks;
        double curRateIdx = static_cast<double> (rateToIndex (eff.rate));
        double curVelScalePct = static_cast<double> (eff.velocityScale) * 100.0;
        double curLoopLen = static_cast<double> (baseLen);
        bool loopTouched = false;
        bool rateTouched = false;

        for (int i = 0; i < count; ++i) {
            const auto& z = track.macroZones[static_cast<size_t> (order[static_cast<size_t> (i)])];
            if (z.target == MacroTarget::none) continue;
            const double t = evaluateMacroZoneProgress (z, mv);
            if (t <= 0.0) continue;

            switch (z.target) {
                case MacroTarget::velocity: {
                    const double dst = static_cast<double> (std::clamp (z.targetValue, 1, 127));
                    curVel += (dst - curVel) * t;
                    break;
                }
                case MacroTarget::modAmount: {
                    const double dst = static_cast<double> (std::clamp (z.targetValue, 0, 100));
                    curMod += (dst - curMod) * t;
                    break;
                }
                case MacroTarget::swing: {
                    const double dst = static_cast<double> (std::clamp (z.targetValue, 0, 100));
                    curGroove += (dst - curGroove) * t;
                    break;
                }
                case MacroTarget::gate: {
                    const int gIdx = std::clamp (z.targetValue, 0, 7);
                    const double dst = kMacroGateTicks[static_cast<size_t> (gIdx)];
                    curGate += (dst - curGate) * t;
                    break;
                }
                case MacroTarget::loopSteps: {
                    const int patLen = std::clamp (pattern.length, 1, std::clamp (pattern.grid, 1, 64));
                    const int dstSteps = z.targetValue <= 0
                        ? patLen
                        : std::clamp (z.targetValue, 1, std::clamp (pattern.grid, 1, 64));
                    curLoopLen += (static_cast<double> (dstSteps) - curLoopLen) * t;
                    loopTouched = true;
                    break;
                }
                case MacroTarget::rate: {
                    const double dstIdx = static_cast<double> (std::clamp (z.targetValue, 0, 4));
                    curRateIdx += (dstIdx - curRateIdx) * t;
                    rateTouched = true;
                    break;
                }
                case MacroTarget::velScale: {
                    const double dstPct = static_cast<double> (std::clamp (z.targetValue, 10, 200));
                    curVelScalePct += (dstPct - curVelScalePct) * t;
                    break;
                }
                case MacroTarget::slot:
                    break; // Resolved via resolveEffectiveTrackSlot() before pattern lookup.
                case MacroTarget::densityUp: {
                    const double amt = (std::clamp (z.targetValue, 0, 100) / 100.0) * t;
                    eff.densityDelta = std::clamp (eff.densityDelta + amt, -1.0, 1.0);
                    break;
                }
                case MacroTarget::densityDn: {
                    const double amt = (std::clamp (z.targetValue, 0, 100) / 100.0) * t;
                    eff.densityDelta = std::clamp (eff.densityDelta - amt, -1.0, 1.0);
                    break;
                }
                case MacroTarget::humanize: {
                    const double h = (std::clamp (z.targetValue, 0, 100) / 100.0) * t;
                    if (h >= 0.02) {
                        curGroove += (100.0 - curGroove) * (0.70 * h);
                        curMod += (100.0 - curMod) * (0.50 * h);
                        eff.humanLoose = std::max (eff.humanLoose, h);
                    }
                    break;
                }
                case MacroTarget::tighten: {
                    const double tight = (std::clamp (z.targetValue, 0, 100) / 100.0) * t;
                    if (tight >= 0.02) {
                        curGroove *= (1.0 - tight);
                        curMod *= (1.0 - 0.85 * tight);
                        curGate *= (1.0 - 0.50 * tight);
                    }
                    break;
                }
                case MacroTarget::none:
                case MacroTarget::count:
                    break;
            }
        }

        eff.velocity = std::clamp (static_cast<int> (std::lround (curVel)), 1, 127);
        eff.groove = std::clamp (static_cast<int> (std::lround (curGroove)), 0, 100);
        eff.modAmount = std::clamp (static_cast<int> (std::lround (curMod)), 0, 100);
        eff.gateTicks = std::clamp (curGate, 6.0, 288.0);
        eff.velocityScale = std::clamp (static_cast<float> (curVelScalePct / 100.0), 0.1f, 2.0f);
        if (rateTouched)
            eff.rate = kStandardRates[static_cast<size_t> (std::clamp (static_cast<int> (std::lround (curRateIdx)), 0, 4))];
        if (loopTouched) {
            const int nextLoop = std::clamp (static_cast<int> (std::lround (curLoopLen)), 1, std::clamp (pattern.grid, 1, 64));
            if (nextLoop != baseLen || track.loopStepsOverride > 0) {
                eff.loopStepsOverride = nextLoop;
                macroShortened = (nextLoop < baseLen);
            }
        }
    }

    // Ensure Macro loop tightening never drops into dead silence on backbeat patterns (e.g., Snare active only on steps 4 & 12):
    // if the shortened slice [0, activeLen) has no active steps, anchor it on the first active step in the pattern.
    eff.macroShortened = macroShortened;
    if (macroShortened && eff.loopStepsOverride > 0) {
        const int effLen = effectivePatternLength (pattern.length, pattern.grid, eff.loopStepsOverride);
        bool hasHitInSlice = false;
        for (int s = 0; s < effLen; ++s) {
            if (patternStepActive (pattern, s)) { hasHitInSlice = true; break; }
        }
        if (! hasHitInSlice) {
            for (int s = effLen; s < baseLen; ++s) {
                if (patternStepActive (pattern, s)) { eff.rollStepOffset = s; break; }
            }
        }
    }
    return eff;
}

inline int resolveEffectiveSourceStep (int step, int baseLen, int activeLen, const EffectiveTrackParams& eff) noexcept {
    if (eff.macroShortened)
        return (step + eff.rollStepOffset) % std::max (1, baseLen);
    return step % std::max (1, activeLen);
}

template <typename TrackType>
inline EffectiveTrackParams computeEffectiveTrack (const TrackType& track, int patternLength, int patternGrid) noexcept {
    const int patIdx = resolveEditingPatternIndex (track);
    const auto& pat = track.patterns[static_cast<size_t> (patIdx)];
    if (pat.length == patternLength && pat.grid == patternGrid)
        return computeEffectiveTrackForPattern (track, pat);
    RenderPattern stub;
    stub.length = std::clamp (patternLength, 1, 64);
    stub.grid = std::clamp (patternGrid, 1, 64);
    stub.subdivision = stub.grid;
    return computeEffectiveTrackForPattern (track, stub);
}

struct MacroStepEval {
    bool fires = false;
    bool isGhost = false;
    bool isThinned = false;
    int ratchetCount = 1; // 1 = normal, 2 or 3 = subdivided ratchet burst.
    float velocityFactor = 1.0f;
};

inline bool isNearMultiple (double value, double divisor) noexcept {
    if (divisor <= 0.0) return false;
    double r = std::fmod (value, divisor);
    if (r < 0.0) r += divisor;
    return r < 1e-4 || std::abs (r - divisor) < 1e-4;
}

inline MacroStepEval evaluateMacroStep (bool baseStepActive, int stepIndex, int activeLen,
                                        double stepTicks, int midiNote, double densityDelta) noexcept {
    MacroStepEval out;
    if (std::abs (densityDelta) < 0.02) {
        out.fires = baseStepActive;
        return out;
    }
    const double h = deterministicUnitHash (static_cast<uint32_t> (stepIndex + 1),
                                            static_cast<uint32_t> (midiNote + 17),
                                            static_cast<uint32_t> (activeLen + 31));
    const double tickInBar = static_cast<double> (stepIndex) * stepTicks;
    const bool onQuarterBeat = isNearMultiple (tickInBar, static_cast<double> (ticksPerQuarter));
    const bool onEighthBeat = isNearMultiple (tickInBar, static_cast<double> (ticksPerQuarter) * 0.5);

    if (densityDelta < 0.0) {
        if (! baseStepActive) return out;
        // Grid-agnostic musical thinning priority based on actual quarter/eighth beat position:
        // works accurately across 12 (triplets), 16, 32, 48, and 64 grids.
        double priority = 0.0;
        if (stepIndex == 0) priority = 0.99;
        else if (onQuarterBeat) priority = 0.78 + 0.16 * h;
        else if (onEighthBeat) priority = 0.45 + 0.28 * h;
        else priority = 0.05 + 0.36 * h;
        if ((-densityDelta) > priority) {
            out.fires = false;
            out.isThinned = true;
            return out;
        }
        out.fires = true;
        return out;
    }

    // Positive densityDelta: deterministic ghost notes on empty steps & ratchets on active steps.
    if (baseStepActive) {
        out.fires = true;
        if (densityDelta > 0.55) {
            const double rHash = deterministicUnitHash (static_cast<uint32_t> (stepIndex + 97),
                                                        static_cast<uint32_t> (midiNote + 5), 73u);
            const double ratchetProb = (densityDelta - 0.55) / 0.45;
            if (rHash < ratchetProb * 0.65)
                out.ratchetCount = (densityDelta > 0.82 && rHash < ratchetProb * 0.30) ? 3 : 2;
        }
        return out;
    }

    const double baseThresh = onEighthBeat ? (0.06 + 0.48 * h) : (0.16 + 0.72 * h);
    if (densityDelta >= baseThresh) {
        out.fires = true;
        out.isGhost = true;
        const double depth = std::clamp ((densityDelta - baseThresh) / std::max (0.15, 1.0 - baseThresh), 0.0, 1.0);
        out.velocityFactor = static_cast<float> (0.38 + 0.42 * depth);
    }
    return out;
}

// Single authoritative velocity calculation (one round, one clamp) shared by engine, tests, and VelocityModScope.
inline int computeFinalStepVelocity (int effectiveVelocity, ModShape modShape, int effectiveModAmount,
                                     int midiNote, double phaseTick, double period,
                                     float patternVelocityScale, float evalVelocityFactor,
                                     float ratchetFade = 1.0f, double humanVelMul = 1.0) noexcept {
    return std::clamp (static_cast<int> (std::lround (
        effectiveVelocity
        * accentValue (modShape, effectiveModAmount, midiNote, phaseTick, period)
        * std::clamp (patternVelocityScale, 0.1f, 2.0f)
        * evalVelocityFactor * ratchetFade * humanVelMul)), 1, 127);
}

inline int stepModulatedVelocity (const Track& track, const Pattern& pattern, int stepIndex) noexcept {
    const auto eff = computeEffectiveTrackForPattern (track, pattern);
    const int baseLen = effectivePatternLength (pattern.length, pattern.grid, track.loopStepsOverride);
    const int activeLen = effectivePatternLength (pattern.length, pattern.grid, eff.loopStepsOverride);
    const double stepTicks = pattern.stepTicks();
    const double period = std::max (1.0, activeLen * stepTicks);
    const int clampedStep = std::clamp (stepIndex, 0, std::max (0, activeLen - 1));
    const int srcStep = resolveEffectiveSourceStep (clampedStep, baseLen, activeLen, eff);
    const double phase = clampedStep * stepTicks;
    const auto stepEval = evaluateMacroStep (pattern.steps[static_cast<size_t> (srcStep)],
                                             clampedStep, activeLen, stepTicks, track.midiNote, eff.densityDelta);
    return computeFinalStepVelocity (eff.velocity, track.modShape, eff.modAmount, track.midiNote,
                                     phase, period, eff.velocityScale, stepEval.velocityFactor);
}

template <typename Sequence>
inline bool isTrackAudible (const Sequence& state, int index, bool anySolo) noexcept {
    if (index < 0 || index >= std::clamp (state.trackCount, 0, maxTracks)) return false;
    const auto& track = state.tracks[static_cast<size_t> (index)];
    const int effSlot = resolveEffectiveTrackSlot (track);
    return isTrackGeneratingZone (effSlot, track.activeZones, track.bottomMode, track.topMode)
        && ! track.muted && (! anySolo || track.solo);
}

inline bool isTrackUnmutedForRouting (const RenderState& state, int index, bool anySolo) noexcept {
    if (index < 0 || index >= std::clamp (state.trackCount, 0, maxTracks)) return false;
    const auto& track = state.tracks[static_cast<size_t> (index)];
    return ! track.muted && (! anySolo || track.solo);
}

namespace detail {
// Resolves sub-hit choke deterministically in track index order (0..N-1) at matching nominalTick:
// - Ratchets participate at their exact nominalTick.
// - Lower trackIndex breaks mutual choke cycles so mutually choking tracks never both vanish.
// - If A suppresses B and B suppresses C at the same tick, suppressed B does NOT suppress C.
inline size_t applyChokePass (const RenderState& state, OnsetEvent* events, size_t count) noexcept {
    if (count <= 1) return count;
    // Sort by (nominalTick, trackIndex) so all events at the same nominal tick are contiguous and ordered 0..N-1.
    std::sort (events, events + count, [] (const OnsetEvent& a, const OnsetEvent& b) noexcept {
        if (std::abs (a.nominalTick - b.nominalTick) > 1e-4) return a.nominalTick < b.nominalTick;
        if (a.trackIndex != b.trackIndex) return a.trackIndex < b.trackIndex;
        return a.subIndex < b.subIndex;
    });

    size_t writeIdx = 0;
    size_t groupStart = 0;
    while (groupStart < count) {
        size_t groupEnd = groupStart + 1;
        while (groupEnd < count && std::abs (events[groupEnd].nominalTick - events[groupStart].nominalTick) <= 1e-4)
            ++groupEnd;

        uint16_t presentTracks = 0u;
        for (size_t i = groupStart; i < groupEnd; ++i)
            presentTracks |= static_cast<uint16_t> (1u << static_cast<unsigned> (events[i].trackIndex));

        // Build effective directed choke edges among present tracks; break mutual 2-cycles in favor of lower trackIndex.
        std::array<uint16_t, maxTracks> effChoke {};
        for (int a = 0; a < maxTracks; ++a) {
            const uint16_t aBit = static_cast<uint16_t> (1u << static_cast<unsigned> (a));
            if ((presentTracks & aBit) == 0u) continue;
            uint16_t mask = state.tracks[static_cast<size_t> (a)].chokeMask & presentTracks & static_cast<uint16_t> (~aBit);
            for (int b = 0; b < maxTracks; ++b) {
                const uint16_t bBit = static_cast<uint16_t> (1u << static_cast<unsigned> (b));
                if ((mask & bBit) == 0u) continue;
                const bool mutual = (state.tracks[static_cast<size_t> (b)].chokeMask & aBit) != 0u;
                if (mutual && b < a)
                    mask &= static_cast<uint16_t> (~bBit);
            }
            effChoke[static_cast<size_t> (a)] = mask;
        }

        // Order-independent topological elimination: unchoked roots survive first and suppress their targets
        // (so a suppressed intermediate track never suppresses downstream tracks regardless of track numbering).
        // When only cycles and their downstream tails remain, break ONLY a source strongly connected component
        // (never an outside node suppressed by a cycle) by lowest trackIndex.
        uint16_t undecided = presentTracks;
        uint16_t suppressedMask = 0u;
        while (undecided != 0u) {
            int chosen = -1;
            for (int t = 0; t < maxTracks; ++t) {
                const uint16_t tBit = static_cast<uint16_t> (1u << static_cast<unsigned> (t));
                if ((undecided & tBit) == 0u) continue;
                bool hasIncoming = false;
                for (int other = 0; other < maxTracks; ++other) {
                    const uint16_t oBit = static_cast<uint16_t> (1u << static_cast<unsigned> (other));
                    if ((undecided & oBit) == 0u) continue;
                    if ((effChoke[static_cast<size_t> (other)] & tBit) != 0u) {
                        hasIncoming = true;
                        break;
                    }
                }
                if (! hasIncoming) { chosen = t; break; }
            }
            if (chosen < 0) {
                std::array<uint16_t, maxTracks> reach {};
                for (int t = 0; t < maxTracks; ++t) {
                    const uint16_t tBit = static_cast<uint16_t> (1u << static_cast<unsigned> (t));
                    if ((undecided & tBit) != 0u)
                        reach[static_cast<size_t> (t)] = static_cast<uint16_t> (tBit | (effChoke[static_cast<size_t> (t)] & undecided));
                }
                for (int k = 0; k < maxTracks; ++k) {
                    const uint16_t kBit = static_cast<uint16_t> (1u << static_cast<unsigned> (k));
                    if ((undecided & kBit) == 0u) continue;
                    const uint16_t rk = reach[static_cast<size_t> (k)];
                    for (int i = 0; i < maxTracks; ++i) {
                        if ((reach[static_cast<size_t> (i)] & kBit) != 0u)
                            reach[static_cast<size_t> (i)] |= rk;
                    }
                }
                for (int t = 0; t < maxTracks; ++t) {
                    const uint16_t tBit = static_cast<uint16_t> (1u << static_cast<unsigned> (t));
                    if ((undecided & tBit) == 0u) continue;
                    bool inSourceScc = true;
                    for (int p = 0; p < maxTracks; ++p) {
                        const uint16_t pBit = static_cast<uint16_t> (1u << static_cast<unsigned> (p));
                        if ((undecided & pBit) == 0u) continue;
                        if ((reach[static_cast<size_t> (p)] & tBit) != 0u && (reach[static_cast<size_t> (t)] & pBit) == 0u) {
                            inSourceScc = false;
                            break;
                        }
                    }
                    if (inSourceScc) { chosen = t; break; }
                }
                if (chosen < 0) {
                    for (int t = 0; t < maxTracks; ++t) {
                        if ((undecided & static_cast<uint16_t> (1u << static_cast<unsigned> (t))) != 0u) {
                            chosen = t;
                            break;
                        }
                    }
                }
            }
            const uint16_t cBit = static_cast<uint16_t> (1u << static_cast<unsigned> (chosen));
            undecided &= static_cast<uint16_t> (~cBit);
            const uint16_t killed = effChoke[static_cast<size_t> (chosen)] & undecided;
            suppressedMask |= killed;
            undecided &= static_cast<uint16_t> (~killed);
        }

        for (size_t i = groupStart; i < groupEnd; ++i) {
            const uint16_t bit = static_cast<uint16_t> (1u << static_cast<unsigned> (events[i].trackIndex));
            if ((suppressedMask & bit) == 0u)
                events[writeIdx++] = events[i];
        }
        groupStart = groupEnd;
    }
    return writeIdx;
}

template <typename EmitFn>
inline void collectCandidateOnsets (const RenderState& state, double startTick, double endTick,
                                    bool expandWindowForChoke, const RenderWindowContext& ctx, EmitFn&& emit) noexcept {
    const int count = std::clamp (state.trackCount, 0, maxTracks);
    const uint16_t activeTrackBits = count >= 16 ? 0xffffu : static_cast<uint16_t> ((1u << static_cast<unsigned> (count)) - 1u);
    const double safeBarLen = (std::isfinite (ctx.barLengthTicks) && ctx.barLengthTicks > 1.0)
        ? ctx.barLengthTicks : static_cast<double> (ticksPerBar);
    const double safeBarOrigin = std::isfinite (ctx.barOriginTick) ? ctx.barOriginTick : 0.0;
    const bool validLoop = ctx.hasLoopBounds && std::isfinite (ctx.loopStartTick) && std::isfinite (ctx.loopEndTick)
                        && ctx.loopEndTick > ctx.loopStartTick + 1e-6;
    bool anySolo = false;
    uint16_t chokeParticipantMask = 0u;
    for (int i = 0; i < count; ++i) {
        const auto& tr = state.tracks[static_cast<size_t> (i)];
        if (tr.solo) anySolo = true;
        if (expandWindowForChoke) {
            const uint16_t targets = tr.chokeMask & activeTrackBits & static_cast<uint16_t> (~(1u << static_cast<unsigned> (i)));
            if (targets != 0u)
                chokeParticipantMask |= static_cast<uint16_t> ((1u << static_cast<unsigned> (i)) | targets);
        }
    }

    // Compute tight exact timing-shift envelope across choke participants (sum of max swing + 2x max human
    // covers opposite-direction shifts like ±72 swing vs ∓14 human, while collapsing to ~0 when straight).
    const double maxSwingTicks = (state.swingGrid == SwingGrid::eighth) ? 72.0 : 36.0;
    double maxChokeShift = 0.0;
    if (expandWindowForChoke && chokeParticipantMask != 0u) {
        double maxSwingBound = 0.0;
        double maxHumanBound = 0.0;
        for (int i = 0; i < count; ++i) {
            if ((chokeParticipantMask & static_cast<uint16_t> (1u << static_cast<unsigned> (i))) == 0u) continue;
            const auto& tr = state.tracks[static_cast<size_t> (i)];
            const int effSlot = resolveEffectiveTrackSlot (tr);
            if (! isTrackGeneratingZone (effSlot, tr.activeZones, tr.bottomMode, tr.topMode)
                || tr.muted || (anySolo && ! tr.solo)) continue;
            const int maxZone = std::clamp (tr.activeZones, 1, slotsPerTrack);
            const auto& pat = tr.patterns[static_cast<size_t> (std::clamp (effSlot - 1, 0, maxZone - 1))];
            const auto eff = computeEffectiveTrackForPattern (tr, pat);
            const double swingBound = tr.legacyGroove >= 0 ? legacyGrooveBound (tr.legacyGroove, eff.rate) : (state.globalSwing != 0)
                ? (maxSwingTicks * (std::abs (state.globalSwing) / 100.0) * (eff.groove / 100.0))
                : 0.0;
            const double humanBound = eff.humanLoose > 0.0 ? (14.0 * eff.humanLoose) : 0.0;
            maxSwingBound = std::max (maxSwingBound, swingBound);
            maxHumanBound = std::max (maxHumanBound, humanBound);
        }
        maxChokeShift = maxSwingBound + 2.0 * maxHumanBound + 1e-3;
    }

    for (int index = 0; index < count; ++index) {
        const auto& track = state.tracks[static_cast<size_t> (index)];
        const int effSlot = resolveEffectiveTrackSlot (track);
        if (! isTrackGeneratingZone (effSlot, track.activeZones, track.bottomMode, track.topMode)
            || track.muted || (anySolo && ! track.solo)) continue;
        const int maxZone = std::clamp (track.activeZones, 1, slotsPerTrack);
        const int patternIdx = std::clamp (effSlot - 1, 0, maxZone - 1);
        const auto& pattern = track.patterns[static_cast<size_t> (patternIdx)];
        if (pattern.grid < 1 || pattern.grid > 64 || pattern.length < 1 || pattern.length > pattern.grid
            || pattern.subdivision < 1 || pattern.subdivision > 64) continue;

        const auto eff = computeEffectiveTrackForPattern (track, pattern);
        if (eff.rate <= 0.0) continue;
        const int baseLen = effectivePatternLength (pattern.length, pattern.grid, track.loopStepsOverride);
        const int activeLen = effectivePatternLength (pattern.length, pattern.grid, eff.loopStepsOverride);
        const double stepTicks = pattern.stepTicks();
        const double period = activeLen * stepTicks;
        const double nominalStepSpacing = stepTicks / eff.rate;
        const double maxHumanShiftTicks = std::min (14.0, nominalStepSpacing * 0.42);
        const bool inChoke = expandWindowForChoke
            && ((chokeParticipantMask & static_cast<uint16_t> (1u << static_cast<unsigned> (index))) != 0u);
        const double filterStart = inChoke ? (startTick - maxChokeShift) : startTick;
        const double filterEnd = inChoke ? (endTick + maxChokeShift) : endTick;
        const double trackShift = (track.legacyGroove >= 0 ? legacyGrooveBound (track.legacyGroove, eff.rate) : (state.globalSwing != 0)
                                    ? (maxSwingTicks * (std::abs (state.globalSwing) / 100.0) * (eff.groove / 100.0))
                                    : 0.0)
                                + (eff.humanLoose > 0.0 ? (maxHumanShiftTicks * eff.humanLoose) : 0.0)
                                + 1e-3;

        for (int step = 0; step < activeLen; ++step) {
            const int srcStep = resolveEffectiveSourceStep (step, baseLen, activeLen, eff);
            const auto eval = evaluateMacroStep (pattern.step (srcStep), step, activeLen, stepTicks,
                                                 track.midiNote, eff.densityDelta);
            if (! eval.fires) continue;
            const double phase = step * stepTicks;
            const auto firstCycle = static_cast<int64_t> (std::floor (((filterStart - trackShift) * eff.rate - phase) / period));
            const auto lastCycle = static_cast<int64_t> (std::ceil (((filterEnd + trackShift) * eff.rate - phase) / period));
            for (auto cycle = firstCycle; cycle <= lastCycle; ++cycle) {
                const double baseNominal = (cycle * period + phase) / eff.rate;

                double humanShift = 0.0;
                double humanVelMul = 1.0;
                if (eff.humanLoose > 0.0) {
                    const double hTime = deterministicUnitHash (static_cast<uint32_t> (cycle + 4096),
                                                                static_cast<uint32_t> (step + 1),
                                                                static_cast<uint32_t> (track.midiNote + 101));
                    const double hVel = deterministicUnitHash (static_cast<uint32_t> (cycle + 8192),
                                                               static_cast<uint32_t> (step + 13),
                                                               static_cast<uint32_t> (track.midiNote + 211));
                    humanShift = (hTime * 2.0 - 1.0) * maxHumanShiftTicks * eff.humanLoose;
                    // Never pull host bar downbeats (respecting actual time signature, e.g. 3/4, 5/8, 4/4) or
                    // loop-start hits backwards across a bar/loop boundary, avoiding silent loop downbeats.
                    const bool atBarDownbeat = isNearMultiple (baseNominal - safeBarOrigin, safeBarLen)
                                            || isNearMultiple (baseNominal, static_cast<double> (ticksPerBar));
                    const bool atLoopStart = validLoop && std::abs (baseNominal - ctx.loopStartTick) <= 1e-3;
                    if ((atBarDownbeat || atLoopStart) && humanShift < 0.0)
                        humanShift = -humanShift * 0.5;
                    humanVelMul = 1.0 + (hVel * 2.0 - 1.0) * 0.18 * eff.humanLoose;
                }

                const int subCount = std::clamp (eval.ratchetCount, 1, 3);
                const double subStepTicks = nominalStepSpacing / static_cast<double> (subCount);
                for (int r = 0; r < subCount; ++r) {
                    const double nominal = baseNominal + r * subStepTicks;
                    const double swingOffset = track.legacyGroove >= 0
                        ? legacyGrooveOffset (track.legacyGroove, phase) / eff.rate
                        : grooveOffsetValue (state.globalSwing, eff.groove, nominal, state.swingGrid);
                    double on = nominal + swingOffset
                              + (r == 0 ? humanShift : humanShift * 0.5);
                    // Preserve loop ownership: hits nominally inside [loopStart, loopEnd) stay inside that loop,
                    // while hits nominally outside never intrude across the loop seam.
                    if (validLoop && eff.humanLoose > 0.0) {
                        const bool nomInLoop = (nominal >= ctx.loopStartTick - 1e-6 && nominal < ctx.loopEndTick - 1e-6);
                        if (nomInLoop)
                            on = std::clamp (on, ctx.loopStartTick, std::max (ctx.loopStartTick, ctx.loopEndTick - 1e-4));
                        else if (nominal < ctx.loopStartTick && on >= ctx.loopStartTick)
                            continue;
                        else if (nominal >= ctx.loopEndTick && on < ctx.loopEndTick)
                            continue;
                    }
                    if (on < filterStart || on >= filterEnd) continue;
                    const double rawGate = std::min (eff.gateTicks / eff.rate, 288.0);
                    const double gate = subCount > 1 ? std::max (4.0, std::min (rawGate, subStepTicks * 0.72)) : rawGate;
                    const float ratchetFade = subCount > 1 ? (1.0f - 0.14f * static_cast<float> (r)) : 1.0f;
                    const int velocity = computeFinalStepVelocity (
                        eff.velocity, track.modShape, eff.modAmount, track.midiNote,
                        phase, period, eff.velocityScale, eval.velocityFactor, ratchetFade, humanVelMul);
                    emit (OnsetEvent { on, nominal, gate, cycle, index, step, r, track.midiChannel, track.midiNote, velocity });
                }
            }
        }
    }
}
} // namespace detail

inline size_t renderOnsetsInto (const RenderState& state, double startTick, double endTick,
                                OnsetEvent* out, size_t capacity, bool* truncated = nullptr,
                                const RenderWindowContext& ctx = {}) noexcept {
    if (truncated != nullptr) *truncated = false;
    if (out == nullptr || capacity == 0 || endTick <= startTick) return 0;

    const int count = std::clamp (state.trackCount, 0, maxTracks);
    bool anyChoke = false;
    for (int i = 0; i < count; ++i)
        if (state.tracks[static_cast<size_t> (i)].chokeMask != 0u) { anyChoke = true; break; }

    size_t countOut = 0;
    detail::collectCandidateOnsets (state, startTick, endTick, anyChoke, ctx, [&] (const OnsetEvent& ev) noexcept {
        if (countOut < capacity) {
            out[countOut++] = ev;
        } else if (truncated != nullptr) {
            *truncated = true;
        }
    });

    if (anyChoke && countOut > 0) {
        countOut = detail::applyChokePass (state, out, countOut);
        size_t filtered = 0;
        for (size_t i = 0; i < countOut; ++i) {
            if (out[i].absoluteTick >= startTick && out[i].absoluteTick < endTick)
                out[filtered++] = out[i];
        }
        countOut = filtered;
    }

    std::sort (out, out + countOut, [] (const OnsetEvent& a, const OnsetEvent& b) noexcept {
        if (a.absoluteTick != b.absoluteTick) return a.absoluteTick < b.absoluteTick;
        if (a.trackIndex != b.trackIndex) return a.trackIndex < b.trackIndex;
        if (a.note != b.note) return a.note < b.note;
        return a.subIndex < b.subIndex;
    });
    return countOut;
}

// Unbounded offline onset collector for MIDI file export and offline verification (never truncates).
inline std::vector<OnsetEvent> renderOnsetsVector (const RenderState& state, double startTick, double endTick,
                                                   const RenderWindowContext& ctx = {}) {
    std::vector<OnsetEvent> out;
    if (endTick <= startTick) return out;

    const int count = std::clamp (state.trackCount, 0, maxTracks);
    bool anyChoke = false;
    for (int i = 0; i < count; ++i)
        if (state.tracks[static_cast<size_t> (i)].chokeMask != 0u) { anyChoke = true; break; }

    detail::collectCandidateOnsets (state, startTick, endTick, anyChoke, ctx, [&] (const OnsetEvent& ev) {
        out.push_back (ev);
    });

    if (anyChoke && ! out.empty()) {
        const size_t kept = detail::applyChokePass (state, out.data(), out.size());
        out.resize (kept);
        out.erase (std::remove_if (out.begin(), out.end(), [startTick, endTick] (const OnsetEvent& ev) noexcept {
            return ev.absoluteTick < startTick || ev.absoluteTick >= endTick;
        }), out.end());
    }

    std::sort (out.begin(), out.end(), [] (const OnsetEvent& a, const OnsetEvent& b) noexcept {
        if (a.absoluteTick != b.absoluteTick) return a.absoluteTick < b.absoluteTick;
        if (a.trackIndex != b.trackIndex) return a.trackIndex < b.trackIndex;
        if (a.note != b.note) return a.note < b.note;
        return a.subIndex < b.subIndex;
    });
    return out;
}

// Offline renderer using the exact same onset + same-note retrigger Note-Off lifecycle as real-time & MidiExporter.
inline std::vector<Event> render (const State& state, double startTick, double endTick,
                                  const RenderWindowContext& ctx = {}) {
    std::vector<Event> events;
    if (endTick <= startTick) return events;

    const auto renderState = toRenderState (state, PlaybackMode::gen);
    const double lookbackStart = std::max (0.0, startTick - 360.0);
    const auto onsets = renderOnsetsVector (renderState, lookbackStart, endTick, ctx);

    struct ActiveVoice { double offTick = 0.0; double nominalTick = 0.0; int trackIndex = 0; };
    std::map<std::pair<int, int>, ActiveVoice> active;

    auto flushExpiredBefore = [&] (double upToTick) {
        for (auto it = active.begin(); it != active.end(); ) {
            if (it->second.offTick <= upToTick) {
                if (it->second.offTick >= startTick && it->second.offTick < endTick)
                    events.push_back ({ it->second.offTick, it->second.nominalTick, it->second.trackIndex,
                                        it->first.first, it->first.second, 0, false });
                it = active.erase (it);
            } else {
                ++it;
            }
        }
    };

    for (const auto& ev : onsets) {
        flushExpiredBefore (ev.absoluteTick);
        const auto key = std::make_pair (ev.channel, ev.note);
        if (auto it = active.find (key); it != active.end()) {
            const double prevOff = std::min (it->second.offTick, ev.absoluteTick);
            if (prevOff >= startTick && prevOff < endTick)
                events.push_back ({ prevOff, it->second.nominalTick, it->second.trackIndex, key.first, key.second, 0, false });
            active.erase (it);
        }
        if (ev.absoluteTick >= startTick && ev.absoluteTick < endTick)
            events.push_back ({ ev.absoluteTick, ev.nominalTick, ev.trackIndex, ev.channel, ev.note, ev.velocity, true });
        active[key] = { ev.absoluteTick + std::max (1.0, ev.gateTicks), ev.nominalTick, ev.trackIndex };
    }

    flushExpiredBefore (endTick);

    // Preserve exact chronological insertion order for same-tick pairs (e.g. On A -> Off A -> On B).
    std::stable_sort (events.begin(), events.end(), [] (const auto& a, const auto& b) {
        return a.absoluteTick < b.absoluteTick;
    });
    return events;
}

} // namespace sliderseq
