#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "SafeFileIO.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr std::array<double, 5> kRates = sliderseq::kStandardRates;
constexpr std::array<int, 5> kGrids { 12, 16, 32, 48, 64 };
constexpr size_t kMidiBufferBytes = 262144;
constexpr std::array<const char*, 9> kTrackParamSuffixes {
    "slot", "mute", "solo", "velocity", "rate", "groove", "mod_amt", "loop_steps", "macro"
};

inline int rateToIndex (double rate) noexcept {
    return sliderseq::rateToIndex (rate);
}

inline bool isSafeMidiLength (int numBytes) noexcept {
    return numBytes > 0 && numBytes <= SliderRhythmMidiProcessor::kMaxSafeMidiMessageBytes;
}

inline void addNoteOnRaw (juce::MidiBuffer& buf, int channel, int note, int velocity, int sample) noexcept {
    const uint8_t bytes[3] {
        static_cast<uint8_t> (0x90u | static_cast<unsigned> (std::clamp (channel, 1, 16) - 1)),
        static_cast<uint8_t> (std::clamp (note, 0, 127)),
        static_cast<uint8_t> (std::clamp (velocity, 1, 127))
    };
    buf.addEvent (bytes, 3, sample);
}

inline void addNoteOffRaw (juce::MidiBuffer& buf, int channel, int note, int sample) noexcept {
    const uint8_t bytes[3] {
        static_cast<uint8_t> (0x80u | static_cast<unsigned> (std::clamp (channel, 1, 16) - 1)),
        static_cast<uint8_t> (std::clamp (note, 0, 127)),
        0u
    };
    buf.addEvent (bytes, 3, sample);
}

inline void addCCRaw (juce::MidiBuffer& buf, int channel, int cc, int val, int sample) noexcept {
    const uint8_t bytes[3] {
        static_cast<uint8_t> (0xb0u | static_cast<unsigned> (std::clamp (channel, 1, 16) - 1)),
        static_cast<uint8_t> (std::clamp (cc, 0, 127)),
        static_cast<uint8_t> (std::clamp (val, 0, 127))
    };
    buf.addEvent (bytes, 3, sample);
}

inline sliderseq::PlaybackMode clampPlaybackMode (int raw) noexcept {
    return static_cast<sliderseq::PlaybackMode> (std::clamp (raw, 0, 2));
}

inline size_t voiceKey (int channel, int note) noexcept {
    return static_cast<size_t> ((std::clamp (channel, 1, 16) - 1) * 128 + std::clamp (note, 0, 127));
}

inline float expectedApvtsRawValue (const juce::RangedAudioParameter* param, float plainValue) noexcept {
    if (param == nullptr) return plainValue;
    const float snapped = param->getNormalisableRange().snapToLegalValue (plainValue);
    return param->convertFrom0to1 (param->convertTo0to1 (snapped));
}

inline bool paramChanged (float a, float b) noexcept {
    return std::abs (a - b) > 1e-4f;
}

inline bool trackParamChanged (int paramIdx, float a, float b) noexcept {
    return std::abs (a - b) > (paramIdx == 0 ? 1e-6f : 1e-4f);
}

class ProportionalSlotParameter final : public juce::AudioParameterFloat {
public:
    ProportionalSlotParameter (const juce::ParameterID& id,
                               const juce::String& name,
                               const std::atomic<uint32_t>* cfgIn,
                               const juce::AudioParameterFloatAttributes& attrs)
        : juce::AudioParameterFloat (
              id, name,
              juce::NormalisableRange<float> (0.0f, 1.0f),
              sliderseq::trackSlotToNormalized (sliderseq::defaultTrackSlot, 12,
                                                sliderseq::EndZoneMode::block, sliderseq::EndZoneMode::thru),
              attrs),
          cfgAtomic (cfgIn) {}

    float getDefaultValue() const override {
        if (cfgAtomic == nullptr)
            return sliderseq::trackSlotToNormalized (sliderseq::defaultTrackSlot, 12,
                                                     sliderseq::EndZoneMode::block, sliderseq::EndZoneMode::thru);
        const uint32_t cfg = cfgAtomic->load (std::memory_order_acquire);
        const int zones = std::clamp (static_cast<int> (cfg & 0xffu), 1, sliderseq::slotsPerTrack);
        const auto topMode = sliderseq::clampEndZoneMode (static_cast<int> ((cfg >> 8) & 0xffu));
        const auto botMode = sliderseq::clampEndZoneMode (static_cast<int> ((cfg >> 16) & 0xffu));
        const int defSlot = sliderseq::clampTrackSlot (
            std::clamp (sliderseq::defaultTrackSlot, 1, zones), zones, botMode, topMode);
        return sliderseq::trackSlotToNormalized (defSlot, zones, botMode, topMode);
    }

private:
    const std::atomic<uint32_t>* cfgAtomic = nullptr;
};

inline bool isPowerOfTwoDenominator (int den) noexcept {
    return den >= 1 && den <= 256 && (den & (den - 1)) == 0;
}

inline uint64_t packWriteback (uint32_t opSeq32, float expectedRaw) noexcept {
    uint32_t rawBits = 0;
    std::memcpy (&rawBits, &expectedRaw, sizeof (uint32_t));
    return (static_cast<uint64_t> (opSeq32) << 32) | static_cast<uint64_t> (rawBits);
}

inline void unpackWriteback (uint64_t packed, uint32_t& outOpSeq32, float& outExpectedRaw) noexcept {
    outOpSeq32 = static_cast<uint32_t> (packed >> 32);
    const uint32_t rawBits = static_cast<uint32_t> (packed & 0xffffffffull);
    std::memcpy (&outExpectedRaw, &rawBits, sizeof (float));
}

inline uint32_t opSeqTo32NonZero (uint64_t seq) noexcept {
    const uint32_t lo = static_cast<uint32_t> (seq & 0xffffffffull);
    return lo == 0u ? 1u : lo;
}

template <typename TrackType>
inline float extractTrackHostParamValue (const TrackType& t, int paramIdx) noexcept {
    switch (paramIdx) {
        case 0: return sliderseq::trackSlotToNormalized (t.slot, t.activeZones, t.bottomMode, t.topMode);
        case 1: return t.muted ? 1.0f : 0.0f;
        case 2: return t.solo ? 1.0f : 0.0f;
        case 3: return static_cast<float> (t.velocity);
        case 4: return static_cast<float> (rateToIndex (t.rate));
        case 5: return static_cast<float> (t.groove);
        case 6: return static_cast<float> (t.modAmount);
        case 7: return static_cast<float> (t.loopStepsOverride);
        case 8: return static_cast<float> (t.macroValue);
        default: return 0.0f;
    }
}

inline int hostParamIndexForOp (SliderRhythmMidiProcessor::OpKind kind) noexcept {
    using K = SliderRhythmMidiProcessor::OpKind;
    switch (kind) {
        case K::setSlot: return 0;
        case K::setMuted: return 1;
        case K::setSolo: return 2;
        case K::setVelocity: return 3;
        case K::setRate: return 4;
        case K::setGroove: return 5;
        case K::setModAmount: return 6;
        case K::setLoopStepsOverride: return 7;
        case K::setMacroValue: return 8;
        default: return -1;
    }
}

inline bool opAffectsRoutingOrVoices (SliderRhythmMidiProcessor::OpKind kind) noexcept {
    using K = SliderRhythmMidiProcessor::OpKind;
    switch (kind) {
        case K::setTrackCount:
        case K::setPlaybackMode:
        case K::setUnmappedMode:
        case K::setInputChannelMatch:
        case K::setSlot:
        case K::setActiveZones:
        case K::setTopMode:
        case K::setMidMode:
        case K::setBottomMode:
        case K::setMuted:
        case K::setSolo:
        case K::setExclusiveSolo:
        case K::setMidiNote:
        case K::setMidiChannel:
            return true;
        default:
            return false;
    }
}

inline bool bindingsEqual (const SliderRhythmMidiProcessor::BindingArray& a,
                           const SliderRhythmMidiProcessor::BindingArray& b) noexcept {
    for (size_t t = 0; t < a.size(); ++t) {
        for (size_t c = 0; c < a[t].size(); ++c) {
            if (a[t][c].cc != b[t][c].cc || a[t][c].channel != b[t][c].channel
                || a[t][c].kind != b[t][c].kind || a[t][c].triggerMode != b[t][c].triggerMode)
                return false;
        }
    }
    return true;
}

inline bool isKnownRootProjectAttr (const juce::String& name) {
    return name == "version" || name == "trackCount" || name == "globalSwing" || name == "swingGrid"
        || name == "unmappedMode" || name == "inputChannelMatch" || name == "playbackMode"
        || name == "playRecordedMidi" || name == "legacyThruBypassesMuteSolo"
        || name == "padControlEnabled" || name == "noteLearnEnabled" || name == "learnTriggerMode";
}

struct ScopedApvtsTransaction final {
    std::recursive_mutex& mutex;
    uint32_t& depth;
    std::atomic<uint64_t>& writeSeq;
    bool ownsOuter = false;

    ScopedApvtsTransaction (std::recursive_mutex& m, uint32_t& d, std::atomic<uint64_t>& seq) noexcept
        : mutex (m), depth (d), writeSeq (seq) {
        mutex.lock();
        if (depth == 0u) {
            ownsOuter = true;
            writeSeq.fetch_add (1ull, std::memory_order_acq_rel); // Even -> Odd (write in progress).
        }
        ++depth;
    }

    ~ScopedApvtsTransaction() noexcept {
        --depth;
        if (ownsOuter)
            writeSeq.fetch_add (1ull, std::memory_order_release); // Odd -> Even (quiescent).
        mutex.unlock();
    }

    ScopedApvtsTransaction (const ScopedApvtsTransaction&) = delete;
    ScopedApvtsTransaction& operator= (const ScopedApvtsTransaction&) = delete;
};

inline uint16_t remapChokeMaskForMove (uint16_t mask, const std::array<int, sliderseq::maxTracks>& oldToNew) noexcept {
    uint16_t out = 0u;
    for (int oldIdx = 0; oldIdx < sliderseq::maxTracks; ++oldIdx) {
        if ((mask & static_cast<uint16_t> (1u << static_cast<unsigned> (oldIdx))) == 0u)
            continue;
        const int newIdx = oldToNew[static_cast<size_t> (oldIdx)];
        if (newIdx >= 0 && newIdx < sliderseq::maxTracks)
            out |= static_cast<uint16_t> (1u << static_cast<unsigned> (newIdx));
    }
    return out;
}
} // namespace

const char* SliderRhythmMidiProcessor::controlXmlKey (Control c) noexcept {
    switch (c) {
        case slot: return "slot";
        case rate: return "rate";
        case velocity: return "velocity";
        case groove: return "groove";
        case modAmount: return "modAmount";
        case mute: return "mute";
        case modMode: return "modMode";
        case note: return "note";
        case channel: return "channel";
        case length: return "length";
        case grid: return "grid";
        case solo: return "solo";
        case globalSwing: return "globalSwing";
        case macro: return "macro";
        case controlCount: default: return "";
    }
}

const char* SliderRhythmMidiProcessor::controlDisplayName (Control c) noexcept {
    switch (c) {
        case slot: return "Fader Slot";
        case rate: return "Rate";
        case velocity: return "Velocity";
        case groove: return "Track Swing";
        case modAmount: return "Mod Amount";
        case mute: return "Mute";
        case modMode: return "Mod Shape";
        case note: return "MIDI Note";
        case channel: return "MIDI Channel";
        case length: return "Pattern Length";
        case grid: return "Pattern Grid";
        case solo: return "Solo";
        case globalSwing: return "Global Swing";
        case macro: return "Macro";
        case controlCount: default: return "Control";
    }
}

int SliderRhythmMidiProcessor::controlFromXmlKey (const juce::String& key) noexcept {
    for (int i = 0; i < controlCount; ++i)
        if (key == controlXmlKey (static_cast<Control> (i)))
            return i;
    return -1;
}

void SliderRhythmMidiProcessor::NonRtSyncTimer::timerCallback() {
    if (owner.pendingAudioCcSyncFlag.load (std::memory_order_acquire))
        owner.syncAudioCcToApvts();
    owner.refillRecycledSpareMidiBuffers();
}

juce::AudioProcessor::BusesProperties SliderRhythmMidiProcessor::makeBusesProperties() {
    if (juce::PluginHostType::getPluginLoadedAs() == juce::AudioProcessor::wrapperType_VST3)
        return BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true);
    return {};
}

juce::String SliderRhythmMidiProcessor::paramId (int trackIndex, const char* suffix) {
    const int n = std::clamp (trackIndex, 0, sliderseq::maxTracks - 1) + 1;
    return "t" + juce::String (n).paddedLeft ('0', 2) + "_" + suffix;
}

uint32_t SliderRhythmMidiProcessor::packSlotFormat (int activeZones,
                                                    sliderseq::EndZoneMode topMode,
                                                    sliderseq::EndZoneMode bottomMode) noexcept {
    return static_cast<uint32_t> (std::clamp (activeZones, 1, sliderseq::slotsPerTrack))
         | (static_cast<uint32_t> (static_cast<int> (topMode) & 0xff) << 8)
         | (static_cast<uint32_t> (static_cast<int> (bottomMode) & 0xff) << 16);
}

SliderRhythmMidiProcessor::RoutingSnapshot SliderRhythmMidiProcessor::captureRoutingSnapshot (
    const sliderseq::RenderState& render) noexcept {
    RoutingSnapshot out;
    out.trackCount = render.trackCount;
    out.playbackMode = render.playbackMode;
    out.unmappedMode = render.unmappedMode;
    out.inputChannelMatch = render.inputChannelMatch;
    out.legacyThruBypassesMuteSolo = render.legacyThruBypassesMuteSolo;
    bool anySolo = false;
    const int cnt = std::clamp (render.trackCount, 0, sliderseq::maxTracks);
    for (int i = 0; i < cnt; ++i)
        if (render.tracks[static_cast<size_t> (i)].solo) { anySolo = true; break; }
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& tr = render.tracks[static_cast<size_t> (i)];
        auto& dst = out.tracks[static_cast<size_t> (i)];
        dst.audible = sliderseq::isTrackAudible (render, i, anySolo);
        dst.midiNote = tr.midiNote;
        dst.midiChannel = tr.midiChannel;
        dst.slot = tr.slot;
        dst.activeZones = tr.activeZones;
        dst.topMode = tr.topMode;
        dst.midMode = tr.midMode;
        dst.bottomMode = tr.bottomMode;
        dst.muted = tr.muted;
        dst.solo = tr.solo;
    }
    return out;
}

juce::AudioProcessorValueTreeState::ParameterLayout SliderRhythmMidiProcessor::createParameterLayout() {
    const uint32_t defaultCfg = packSlotFormat (12, sliderseq::EndZoneMode::thru, sliderseq::EndZoneMode::block);
    for (auto& cfg : slotFormatConfig)
        cfg.store (defaultCfg, std::memory_order_relaxed);

    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    const juce::StringArray rateNames { "1/3", "1/2", "1x", "2x", "3x" };
    auto trackPrefix = [] (int i) {
        return "T" + juce::String (i + 1).paddedLeft ('0', 2) + " ";
    };

    // Gen 1 core per-track parameters (AU versionHint = 1).
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto* cfgAtomic = &slotFormatConfig[static_cast<size_t> (i)];
        layout.add (std::make_unique<ProportionalSlotParameter> (
            juce::ParameterID { paramId (i, "slot"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Slot",
            cfgAtomic,
            juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction ([cfgAtomic] (float normVal, int) {
                    const uint32_t cfg = cfgAtomic->load (std::memory_order_acquire);
                    const int zones = std::clamp (static_cast<int> (cfg & 0xffu), 1, sliderseq::slotsPerTrack);
                    const auto topMode = sliderseq::clampEndZoneMode (static_cast<int> ((cfg >> 8) & 0xffu));
                    const auto botMode = sliderseq::clampEndZoneMode (static_cast<int> ((cfg >> 16) & 0xffu));
                    const int v = sliderseq::normalizedToTrackSlot (normVal, zones, botMode, topMode);
                    if (sliderseq::isTrackInBottomZone (v, botMode))
                        return juce::String ("0 BOT");
                    if (sliderseq::isTrackInTopZone (v, zones, topMode))
                        return juce::String ("TOP");
                    return juce::String (std::clamp (v, 1, zones));
                })
                .withValueFromStringFunction ([cfgAtomic] (const juce::String& text) {
                    const uint32_t cfg = cfgAtomic->load (std::memory_order_acquire);
                    const int zones = std::clamp (static_cast<int> (cfg & 0xffu), 1, sliderseq::slotsPerTrack);
                    const auto topMode = sliderseq::clampEndZoneMode (static_cast<int> ((cfg >> 8) & 0xffu));
                    const auto botMode = sliderseq::clampEndZoneMode (static_cast<int> ((cfg >> 16) & 0xffu));
                    const auto t = text.trim().toUpperCase();
                    if (t.endsWithChar ('%')) {
                        const float pct = t.dropLastCharacters (1).getFloatValue() * 0.01f;
                        return std::isfinite (pct) ? std::clamp (pct, 0.0f, 1.0f) : 0.0f;
                    }
                    if (t == "TOP" || t == "T" || t == "THRU" || t.startsWith ("T ") || t.startsWith ("T:"))
                        return sliderseq::trackSlotToNormalized (sliderseq::trackMaxSlot (zones, topMode), zones, botMode, topMode);
                    if (t == "BOT" || t == "EMPTY" || t.startsWith ("0 ") || t.startsWith ("0:"))
                        return sliderseq::trackSlotToNormalized (sliderseq::trackMinSlot (botMode), zones, botMode, topMode);
                    if (t.containsChar ('.')) {
                        const float fv = t.getFloatValue();
                        if (! std::isfinite (fv))
                            return 0.0f;
                        if (fv >= 0.0f && fv <= 1.0f)
                            return fv;
                        const int s = sliderseq::clampTrackSlot (static_cast<int> (std::lround (fv)), zones, botMode, topMode);
                        return sliderseq::trackSlotToNormalized (s, zones, botMode, topMode);
                    }
                    juce::String numText = t;
                    if (numText.startsWith ("SLOT"))
                        numText = numText.substring (4).trim();
                    else if (numText.startsWithChar ('S') && numText.substring (1).trim().isNotEmpty())
                        numText = numText.substring (1).trim();
                    const int s = sliderseq::clampTrackSlot (numText.getIntValue(), zones, botMode, topMode);
                    return sliderseq::trackSlotToNormalized (s, zones, botMode, topMode);
                })));
    }
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterBool> (
            juce::ParameterID { paramId (i, "mute"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Mute", false));
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterBool> (
            juce::ParameterID { paramId (i, "solo"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Solo", false));
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterInt> (
            juce::ParameterID { paramId (i, "velocity"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Velocity", 1, 127, 100));
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterChoice> (
            juce::ParameterID { paramId (i, "rate"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Rate", rateNames, 2));
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterInt> (
            juce::ParameterID { paramId (i, "groove"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Swing %", 0, 100, 100));
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterInt> (
            juce::ParameterID { paramId (i, "mod_amt"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Mod Amt", 0, 100, 0));
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterInt> (
            juce::ParameterID { paramId (i, "loop_steps"), upstreamcompat::kAuHintGen1CoreTrackParams },
            trackPrefix (i) + "Loop Steps", 0, 64, 0));

    // Gen 2 Global Swing parameter (AU versionHint = 2 so Gen 1 indices remain stable).
    layout.add (std::make_unique<juce::AudioParameterInt> (
        juce::ParameterID { globalSwingParamId(), upstreamcompat::kAuHintGen2GlobalSwing },
        "Global Swing", -100, 100, 0,
        juce::AudioParameterIntAttributes().withStringFromValueFunction ([] (int v, int) {
            if (v > 0) return "+" + juce::String (v) + "%";
            return juce::String (v) + "%";
        })));

    // Gen 3 Per-track Macro parameters (AU versionHint = 3).
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        layout.add (std::make_unique<juce::AudioParameterInt> (
            juce::ParameterID { paramId (i, "macro"), upstreamcompat::kAuHintGen3TrackMacro },
            trackPrefix (i) + "Macro", 0, 100, 0));
    return layout;
}

SliderRhythmMidiProcessor::SliderRhythmMidiProcessor()
    : AudioProcessor (makeBusesProperties()),
      isLogicAuHost (wrapperType == wrapperType_AudioUnit && juce::PluginHostType().isLogic()),
      apvts (*this, nullptr, "Parameters", createParameterLayout()) {
    globalSwingParam = apvts.getRawParameterValue (globalSwingParamId());
    lastHostGlobalSwing = globalSwingParam != nullptr ? globalSwingParam->load() : 0.0f;
    lastSnapshotGlobalSwing = lastHostGlobalSwing;

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        activeSteps[static_cast<size_t> (i)].store (-1, std::memory_order_relaxed);
        auto& ptrs = paramPtrs[static_cast<size_t> (i)];
        ptrs.slot = apvts.getRawParameterValue (paramId (i, "slot"));
        ptrs.mute = apvts.getRawParameterValue (paramId (i, "mute"));
        ptrs.solo = apvts.getRawParameterValue (paramId (i, "solo"));
        ptrs.velocity = apvts.getRawParameterValue (paramId (i, "velocity"));
        ptrs.rate = apvts.getRawParameterValue (paramId (i, "rate"));
        ptrs.groove = apvts.getRawParameterValue (paramId (i, "groove"));
        ptrs.modAmount = apvts.getRawParameterValue (paramId (i, "mod_amt"));
        ptrs.loopSteps = apvts.getRawParameterValue (paramId (i, "loop_steps"));
        ptrs.macro = apvts.getRawParameterValue (paramId (i, "macro"));

        const std::array<float, kTrackHostParamCount> initVals {
            ptrs.slot->load(), ptrs.mute->load(), ptrs.solo->load(), ptrs.velocity->load(),
            ptrs.rate->load(), ptrs.groove->load(), ptrs.modAmount->load(), ptrs.loopSteps->load(),
            ptrs.macro->load()
        };
        lastHostParamValues[static_cast<size_t> (i)] = initVals;
        lastSnapshotHostValues[static_cast<size_t> (i)] = initVals;
        messageSlotBaselineGen[static_cast<size_t> (i)] = 1ull;
        lastSyncedAudioHostSlotSeq[static_cast<size_t> (i)] = 0ull;
        messageHostSlotRecordSeq[static_cast<size_t> (i)] = 0ull;
        audioHostSlotSeq[static_cast<size_t> (i)].store (0ull, std::memory_order_relaxed);
        lastRetiredMsgSlotRecordSeq[static_cast<size_t> (i)] = 0ull;
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            audioTrackHostEpoch[static_cast<size_t> (i)][static_cast<size_t> (p)].store (0u, std::memory_order_relaxed);
            trackParamWriteback[static_cast<size_t> (i)][static_cast<size_t> (p)].store (0ull, std::memory_order_relaxed);
        }
    }
    // Load persisted global Input Channel Match preference on fresh instances before the editor opens.
    // Saved projects restore their own per-project inputChannelMatch via setStateInformation().
    messageState.sequence.inputChannelMatch = uiprefs::load().inputChannelMatch;
    updateSlotFormatConfigsLocked();
    audioState = makeAudioState (messageState, 0, 0, messageRestoreGen, false,
                                 lastSnapshotGlobalSwing, lastSnapshotHostValues,
                                 messageSlotBaselineGen, lastSyncedAudioHostSlotSeq);
    fullSyncSlots[0] = audioState;
    audioOverlay = {};
    audioOverlay.restoreGen = messageRestoreGen;
    audioRecoverySlots[0] = audioOverlay;
    rebuildControlLookupMasks();
    outputMidi.ensureSize (kMidiBufferBytes);
    compactMidi.ensureSize (kMidiBufferBytes);
    for (size_t i = 0; i < kSpareMidiPoolSize; ++i) {
        spareOutputBuffers[i].ensureSize (kSpareMidiBufferBytes);
        spareSlotNeedsRefill[i].store (0u, std::memory_order_relaxed);
    }
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr)
        nonRtSyncTimer.startTimerHz (30);
}

SliderRhythmMidiProcessor::~SliderRhythmMidiProcessor() {
    nonRtSyncTimer.stopTimer();
}

void SliderRhythmMidiProcessor::refillRecycledSpareMidiBuffers() {
    for (size_t i = 0; i < kSpareMidiPoolSize; ++i) {
        if (spareSlotNeedsRefill[i].load (std::memory_order_acquire) == 1u) {
            spareOutputBuffers[i].clear();
            spareOutputBuffers[i].ensureSize (kSpareMidiBufferBytes);
            spareSlotNeedsRefill[i].store (0u, std::memory_order_release);
        }
    }
}

void SliderRhythmMidiProcessor::notifyHostNonParameterChange() {
    updateHostDisplay (ChangeDetails().withNonParameterStateChanged (true));
}

void SliderRhythmMidiProcessor::setPadControlEnabled (bool enabled) noexcept {
    padControlEnabled.store (enabled, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        messageState.padControlEnabled = enabled;
        version.fetch_add (1, std::memory_order_release);
    }
}

void SliderRhythmMidiProcessor::setNoteLearnEnabled (bool enabled) noexcept {
    noteLearnEnabled.store (enabled, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        messageState.noteLearnEnabled = enabled;
        version.fetch_add (1, std::memory_order_release);
    }
}

void SliderRhythmMidiProcessor::setLearnTriggerMode (TriggerMode mode) noexcept {
    learnTriggerMode.store (static_cast<int> (mode), std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        messageState.learnTriggerMode = mode;
        version.fetch_add (1, std::memory_order_release);
    }
}

void SliderRhythmMidiProcessor::clearBinding (int trackIndex, Control control) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    StateOp op;
    op.kind = OpKind::setBinding;
    op.track = trackIndex;
    op.slotIndex = static_cast<int> (control);
    op.arg0 = -1;
    op.arg1 = 0;
    op.arg2 = 0;
    op.arg3 = 0;
    applyUiOp (op);
}

void SliderRhythmMidiProcessor::clearAllBindings() {
    editUndoable ("Clear All MIDI Bindings", UndoScope::bindings, 0, 0, [] (Snapshot& s) {
        s.bindings = {};
    });
}

void SliderRhythmMidiProcessor::setGlobalSwingValue (int plainValue, bool wrapGesture) {
    const int clamped = std::clamp (plainValue, -100, 100);
    auto* param = apvts.getParameter (globalSwingParamId());
    const float expectedRaw = expectedApvtsRawValue (param, static_cast<float> (clamped));

    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    globalSwingWriteback.store (0ull, std::memory_order_release);
    StateOp op;
    op.kind = OpKind::setGlobalSwing;
    op.arg0 = clamped;
    op.syncHostBaseline = (param != nullptr);
    op.hostBaselineValue = expectedRaw;
    applyUiOp (op);

    if (param != nullptr) {
        if (wrapGesture) param->beginChangeGesture();
        param->setValueNotifyingHost (param->convertTo0to1 (static_cast<float> (clamped)));
        if (wrapGesture) param->endChangeGesture();
    }

    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        if (syncApvtsToSnapshotLocked())
            publishFullStateLocked (false, true);
    }
}

void SliderRhythmMidiProcessor::syncSingleTrackSlotApvts (int trackIndex) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    auto* slotParam = apvts.getParameter (paramId (trackIndex, "slot"));
    if (slotParam == nullptr) return;

    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    float targetNorm = 0.0f;
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        syncApvtsToSnapshotLocked();
        const size_t ti = static_cast<size_t> (trackIndex);
        const auto& tr = messageState.sequence.tracks[ti];
        targetNorm = extractTrackHostParamValue (tr, 0);
        const float expectedRaw = expectedApvtsRawValue (slotParam, targetNorm);
        lastSnapshotHostValues[ti][0] = expectedRaw;
        hasPluginWritebackRaw[ti][0] = false;
        trackParamWriteback[ti][0].store (0ull, std::memory_order_release);
        pendingAudioCcApvtsDelta.dirty[ti][0] = false;
        inFlightApvtsPending.dirty[ti][0] = false;
        bumpMessageSlotBaselineLocked (ti);
        recomputePendingAudioCcFlagLocked();
        publishFullStateLocked (false, true);
    }

    const float norm = slotParam->convertTo0to1 (targetNorm);
    if (std::abs (slotParam->getValue() - norm) > 1e-6f) {
        slotParam->beginChangeGesture();
        slotParam->setValueNotifyingHost (norm);
        slotParam->endChangeGesture();
    }

    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        if (syncApvtsToSnapshotLocked())
            publishFullStateLocked (false, true);
    }
    updateHostDisplay (ChangeDetails().withParameterInfoChanged (true).withNonParameterStateChanged (true));
}

void SliderRhythmMidiProcessor::setTrackActiveZones (int trackIndex, int zones) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    StateOp op;
    op.kind = OpKind::setActiveZones;
    op.track = trackIndex;
    op.arg0 = std::clamp (zones, 1, sliderseq::slotsPerTrack);
    applyUiOp (op);
    syncSingleTrackSlotApvts (trackIndex);
}

void SliderRhythmMidiProcessor::setTrackTopMode (int trackIndex, sliderseq::EndZoneMode mode) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    StateOp op;
    op.kind = OpKind::setTopMode;
    op.track = trackIndex;
    op.arg0 = static_cast<int> (mode);
    applyUiOp (op);
    syncSingleTrackSlotApvts (trackIndex);
}

void SliderRhythmMidiProcessor::setTrackMidMode (int trackIndex, sliderseq::MidRouteMode mode) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    StateOp op;
    op.kind = OpKind::setMidMode;
    op.track = trackIndex;
    op.arg0 = static_cast<int> (mode);
    applyUiOp (op);
}

void SliderRhythmMidiProcessor::setTrackBottomMode (int trackIndex, sliderseq::EndZoneMode mode) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    StateOp op;
    op.kind = OpKind::setBottomMode;
    op.track = trackIndex;
    op.arg0 = static_cast<int> (mode);
    applyUiOp (op);
    syncSingleTrackSlotApvts (trackIndex);
}

void SliderRhythmMidiProcessor::setTrackMacroZones (
    int trackIndex,
    const std::array<sliderseq::MacroZone, sliderseq::maxMacroZones>& zones,
    int zoneCount,
    const std::string& undoDesc) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    const int clampedCount = std::clamp (zoneCount, 1, sliderseq::maxMacroZones);
    std::array<sliderseq::MacroZone, sliderseq::maxMacroZones> sanitized = sliderseq::makeDefaultMacroZones();
    for (int i = 0; i < clampedCount; ++i)
        sanitized[static_cast<size_t> (i)] = sliderseq::sanitizeMacroZone (zones[static_cast<size_t> (i)]);
    editUndoable (undoDesc, UndoScope::singleTrack, trackIndex, 0, [trackIndex, sanitized, clampedCount] (Snapshot& s) {
        auto& t = s.sequence.tracks[static_cast<size_t> (trackIndex)];
        t.macroZoneCount = clampedCount;
        t.macroZones = sanitized;
    });
}

void SliderRhythmMidiProcessor::applyTrackMacroPreset (
    int trackIndex,
    sliderseq::MacroZonePreset preset,
    const std::string& undoDesc) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    editUndoable (undoDesc, UndoScope::singleTrack, trackIndex, 0, [trackIndex, preset] (Snapshot& s) {
        sliderseq::applyMacroZonePreset (s.sequence.tracks[static_cast<size_t> (trackIndex)], preset);
    });
}

void SliderRhythmMidiProcessor::setSwingGrid (sliderseq::SwingGrid grid) {
    StateOp op;
    op.kind = OpKind::setSwingGrid;
    op.arg0 = static_cast<int> (grid);
    applyUiOp (op);
}

void SliderRhythmMidiProcessor::setInputChannelMatch (sliderseq::InputChannelMatch matchMode) {
    StateOp op;
    op.kind = OpKind::setInputChannelMatch;
    op.arg0 = static_cast<int> (matchMode);
    applyUiOp (op);
}

void SliderRhythmMidiProcessor::loadMappingPreset (const mappingpresets::Preset& preset) {
    editUndoable ("Load Mapping: " + preset.name, UndoScope::allTracksAndMapping, 0, 0, [&preset] (Snapshot& s) {
        mappingpresets::applyToState (preset, s.sequence);
        s.activeMappingPreset = preset;
    });
    const int armed = learnTarget.load (std::memory_order_acquire);
    if (armed >= 0 && (armed / controlCount) >= preset.trackCount)
        cancelMidiLearn();
}

void SliderRhythmMidiProcessor::setActiveMappingPresetBaseline (const mappingpresets::Preset& preset) {
    edit ([&preset] (Snapshot& s) {
        s.activeMappingPreset = preset;
    });
}

void SliderRhythmMidiProcessor::setHostParamValue (int trackIndex, const char* suffix, float plainValue, bool wrapGesture) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    const juce::String key (suffix);
    float effectiveValue = plainValue;
    int clampedSlot = sliderseq::defaultTrackSlot;
    if (key == "slot") {
        const auto cur = snapshot();
        const auto& t = cur->sequence.tracks[static_cast<size_t> (trackIndex)];
        clampedSlot = sliderseq::clampTrackSlot (
            static_cast<int> (std::lround (plainValue)), t.activeZones, t.bottomMode, t.topMode);
        effectiveValue = sliderseq::trackSlotToNormalized (clampedSlot, t.activeZones, t.bottomMode, t.topMode);
    }

    StateOp op;
    op.track = trackIndex;
    int paramSlotIdx = -1;
    bool mapped = true;
    if (key == "slot") { op.kind = OpKind::setSlot; op.arg0 = clampedSlot; paramSlotIdx = 0; }
    else if (key == "mute") { op.kind = OpKind::setMuted; op.barg = effectiveValue >= 0.5f; paramSlotIdx = 1; }
    else if (key == "solo") { op.kind = OpKind::setSolo; op.barg = effectiveValue >= 0.5f; paramSlotIdx = 2; }
    else if (key == "velocity") { op.kind = OpKind::setVelocity; op.arg0 = static_cast<int> (std::lround (effectiveValue)); paramSlotIdx = 3; }
    else if (key == "rate") {
        op.kind = OpKind::setRate;
        op.darg = kRates[static_cast<size_t> (std::clamp (static_cast<int> (std::lround (effectiveValue)), 0, 4))];
        paramSlotIdx = 4;
    }
    else if (key == "groove") { op.kind = OpKind::setGroove; op.arg0 = static_cast<int> (std::lround (effectiveValue)); paramSlotIdx = 5; }
    else if (key == "mod_amt") { op.kind = OpKind::setModAmount; op.arg0 = static_cast<int> (std::lround (effectiveValue)); paramSlotIdx = 6; }
    else if (key == "loop_steps") { op.kind = OpKind::setLoopStepsOverride; op.arg0 = static_cast<int> (std::lround (effectiveValue)); paramSlotIdx = 7; }
    else if (key == "macro") { op.kind = OpKind::setMacroValue; op.arg0 = static_cast<int> (std::lround (effectiveValue)); paramSlotIdx = 8; }
    else { mapped = false; }

    auto* param = apvts.getParameter (paramId (trackIndex, suffix));
    const float expectedRaw = expectedApvtsRawValue (param, effectiveValue);

    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    if (paramSlotIdx >= 0)
        trackParamWriteback[static_cast<size_t> (trackIndex)][static_cast<size_t> (paramSlotIdx)].store (0ull, std::memory_order_release);
    if (mapped) {
        op.syncHostBaseline = (param != nullptr);
        op.hostBaselineValue = expectedRaw;
        applyUiOp (op);
    } else {
        version.fetch_add (1, std::memory_order_release);
    }

    if (param != nullptr) {
        if (wrapGesture) param->beginChangeGesture();
        param->setValueNotifyingHost (param->convertTo0to1 (effectiveValue));
        if (wrapGesture) param->endChangeGesture();
    }

    if (paramSlotIdx >= 0) {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        if (syncApvtsToSnapshotLocked())
            publishFullStateLocked (false, true);
    }
}

void SliderRhythmMidiProcessor::unmuteAllTracks() {
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        setHostParamValue (i, "mute", 0.0f);
}

void SliderRhythmMidiProcessor::unsoloAllTracks() {
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        setHostParamValue (i, "solo", 0.0f);
}

void SliderRhythmMidiProcessor::soloTrackExclusive (int trackIndex) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    const auto current = snapshot();
    int soloCount = 0;
    for (int i = 0; i < current->sequence.trackCount; ++i)
        if (current->sequence.tracks[static_cast<size_t> (i)].solo) ++soloCount;
    const bool alreadyOnlySolo = current->sequence.tracks[static_cast<size_t> (trackIndex)].solo && soloCount == 1;
    if (alreadyOnlySolo) {
        setHostParamValue (trackIndex, "solo", 0.0f);
        return;
    }
    for (int i = 0; i < sliderseq::maxTracks; ++i)
        if (i != trackIndex) setHostParamValue (i, "solo", 0.0f);
    setHostParamValue (trackIndex, "mute", 0.0f);
    setHostParamValue (trackIndex, "solo", 1.0f);
}

void SliderRhythmMidiProcessor::toggleTrackSoloAdditive (int trackIndex) {
    if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return;
    const auto current = snapshot();
    const bool nextSolo = ! current->sequence.tracks[static_cast<size_t> (trackIndex)].solo;
    if (nextSolo) setHostParamValue (trackIndex, "mute", 0.0f);
    setHostParamValue (trackIndex, "solo", nextSolo ? 1.0f : 0.0f);
}

void SliderRhythmMidiProcessor::reorderTrack (int fromIndex, int toIndex) {
    const auto snap = snapshot();
    const int count = snap->sequence.trackCount;
    if (fromIndex < 0 || fromIndex >= count || toIndex < 0 || toIndex >= count || fromIndex == toIndex)
        return;
    editUndoable ("Reorder Track", UndoScope::allTracksAndMapping, fromIndex, toIndex,
                  [fromIndex, toIndex] (Snapshot& s) {
        std::array<int, sliderseq::maxTracks> oldToNew {};
        for (int i = 0; i < sliderseq::maxTracks; ++i) oldToNew[static_cast<size_t> (i)] = i;
        auto movedTrack = s.sequence.tracks[static_cast<size_t> (fromIndex)];
        auto movedBinding = s.bindings[static_cast<size_t> (fromIndex)];
        if (fromIndex < toIndex) {
            for (int i = fromIndex; i < toIndex; ++i) {
                s.sequence.tracks[static_cast<size_t> (i)] = s.sequence.tracks[static_cast<size_t> (i + 1)];
                s.bindings[static_cast<size_t> (i)] = s.bindings[static_cast<size_t> (i + 1)];
                oldToNew[static_cast<size_t> (i + 1)] = i;
            }
        } else {
            for (int i = fromIndex; i > toIndex; --i) {
                s.sequence.tracks[static_cast<size_t> (i)] = s.sequence.tracks[static_cast<size_t> (i - 1)];
                s.bindings[static_cast<size_t> (i)] = s.bindings[static_cast<size_t> (i - 1)];
                oldToNew[static_cast<size_t> (i - 1)] = i;
            }
        }
        s.sequence.tracks[static_cast<size_t> (toIndex)] = std::move (movedTrack);
        s.bindings[static_cast<size_t> (toIndex)] = movedBinding;
        oldToNew[static_cast<size_t> (fromIndex)] = toIndex;
        for (int i = 0; i < sliderseq::maxTracks; ++i) {
            auto& tr = s.sequence.tracks[static_cast<size_t> (i)];
            tr.chokeMask = remapChokeMaskForMove (tr.chokeMask, oldToNew)
                         & static_cast<uint16_t> (~(1u << static_cast<unsigned> (i)));
        }
    });
}

void SliderRhythmMidiProcessor::removeTrackAt (int trackIndex) {
    const auto snap = snapshot();
    const int count = snap->sequence.trackCount;
    if (count <= 1 || trackIndex < 0 || trackIndex >= count)
        return;
    const std::string removedName = snap->sequence.tracks[static_cast<size_t> (trackIndex)].name;
    editUndoable ("Remove Track " + removedName, UndoScope::allTracksAndMapping, trackIndex, 0,
                  [trackIndex] (Snapshot& s) {
        const int curCount = s.sequence.trackCount;
        if (curCount <= 1 || trackIndex < 0 || trackIndex >= curCount) return;
        std::array<int, sliderseq::maxTracks> oldToNew {};
        for (int i = 0; i < sliderseq::maxTracks; ++i) oldToNew[static_cast<size_t> (i)] = i;
        oldToNew[static_cast<size_t> (trackIndex)] = -1;
        for (int i = trackIndex; i < curCount - 1; ++i) {
            s.sequence.tracks[static_cast<size_t> (i)] = s.sequence.tracks[static_cast<size_t> (i + 1)];
            s.bindings[static_cast<size_t> (i)] = s.bindings[static_cast<size_t> (i + 1)];
            oldToNew[static_cast<size_t> (i + 1)] = i;
        }
        // Reset vacated trailing track slot cleanly.
        const auto defState = sliderseq::makeDefaultState();
        s.sequence.tracks[static_cast<size_t> (curCount - 1)] = defState.tracks[static_cast<size_t> (curCount - 1)];
        s.bindings[static_cast<size_t> (curCount - 1)] = {};
        s.sequence.trackCount = curCount - 1;
        for (int i = 0; i < sliderseq::maxTracks; ++i) {
            auto& tr = s.sequence.tracks[static_cast<size_t> (i)];
            tr.chokeMask = remapChokeMaskForMove (tr.chokeMask, oldToNew)
                         & static_cast<uint16_t> (~(1u << static_cast<unsigned> (i)));
        }
    });
    const int armed = learnTarget.load (std::memory_order_acquire);
    if (armed >= 0 && (armed / controlCount) >= count - 1)
        cancelMidiLearn();
}

void SliderRhythmMidiProcessor::duplicateTrackToNew (int sourceIndex) {
    const auto snap = snapshot();
    if (sourceIndex < 0 || sourceIndex >= snap->sequence.trackCount || snap->sequence.trackCount >= sliderseq::maxTracks)
        return;
    const int destIdx = snap->sequence.trackCount;
    const std::string srcName = snap->sequence.tracks[static_cast<size_t> (sourceIndex)].name;
    editUndoable ("Duplicate " + srcName + " to New Track", UndoScope::allTracksAndMapping, destIdx, 0,
                  [sourceIndex, destIdx] (Snapshot& s) {
        if (destIdx >= sliderseq::maxTracks) return;
        s.sequence.tracks[static_cast<size_t> (destIdx)] = s.sequence.tracks[static_cast<size_t> (sourceIndex)];
        s.sequence.tracks[static_cast<size_t> (destIdx)].chokeMask &= static_cast<uint16_t> (~(1u << static_cast<unsigned> (destIdx)));
        s.sequence.trackCount = destIdx + 1;
    });
}

void SliderRhythmMidiProcessor::duplicateTrackInto (int sourceIndex, int destIndex) {
    const auto snap = snapshot();
    if (sourceIndex < 0 || sourceIndex >= snap->sequence.trackCount
        || destIndex < 0 || destIndex >= snap->sequence.trackCount || sourceIndex == destIndex)
        return;
    const std::string srcName = snap->sequence.tracks[static_cast<size_t> (sourceIndex)].name;
    const std::string dstName = snap->sequence.tracks[static_cast<size_t> (destIndex)].name;
    editUndoable ("Duplicate " + srcName + " -> " + dstName, UndoScope::singleTrack, destIndex, 0,
                  [sourceIndex, destIndex] (Snapshot& s) {
        s.sequence.tracks[static_cast<size_t> (destIndex)] = s.sequence.tracks[static_cast<size_t> (sourceIndex)];
        s.sequence.tracks[static_cast<size_t> (destIndex)].chokeMask &= static_cast<uint16_t> (~(1u << static_cast<unsigned> (destIndex)));
    });
}

void SliderRhythmMidiProcessor::applyUndoScope (const Snapshot& source, UndoScope scope,
                                                int trackIdx, int slotIdx, Snapshot& dest) {
    const int t = std::clamp (trackIdx, 0, sliderseq::maxTracks - 1);
    const int s = std::clamp (slotIdx, 0, sliderseq::slotsPerTrack - 1);
    switch (scope) {
        case UndoScope::patternSlot:
            dest.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (s)] =
                source.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (s)];
            break;
        case UndoScope::singleTrack: {
            auto& dt = dest.sequence.tracks[static_cast<size_t> (t)];
            const auto& st = source.sequence.tracks[static_cast<size_t> (t)];
            // Preserve live fader/mute/solo automation while restoring structural track state & all 12 patterns.
            const int liveSlot = dt.slot;
            const bool liveMuted = dt.muted;
            const bool liveSolo = dt.solo;
            dt = st;
            dt.slot = sliderseq::clampTrackSlot (liveSlot, dt.activeZones, dt.bottomMode, dt.topMode);
            if (sliderseq::isTrackGeneratingZone (dt.slot, dt.activeZones, dt.bottomMode, dt.topMode))
                dt.lastPatternSlot = dt.slot;
            dt.muted = liveMuted;
            dt.solo = liveSolo;
            break;
        }
        case UndoScope::allTracksAndMapping:
            dest.sequence.trackCount = source.sequence.trackCount;
            dest.sequence.tracks = source.sequence.tracks;
            dest.activeMappingPreset = source.activeMappingPreset;
            dest.bindings = source.bindings;
            break;
        case UndoScope::bindings:
            dest.bindings = source.bindings;
            break;
        case UndoScope::trackMidiNote:
            dest.sequence.tracks[static_cast<size_t> (t)].midiNote =
                source.sequence.tracks[static_cast<size_t> (t)].midiNote;
            break;
    }
}

void SliderRhythmMidiProcessor::editUndoable (const std::string& description, UndoScope scope,
                                              int trackIdx, int slotIdx,
                                              const std::function<void (Snapshot&)>& change) {
    Snapshot beforeSnap;
    Snapshot afterSnap;
    edit ([&] (Snapshot& s) {
        beforeSnap = s;
        change (s);
    });
    afterSnap = *snapshot(); // Capture normalization performed by edit(), including legacy timing adoption.
    recordUndoTransition (description, scope, trackIdx, slotIdx, beforeSnap, afterSnap);
}

void SliderRhythmMidiProcessor::recordUndoTransition (const std::string& description, UndoScope scope,
                                                      int trackIdx, int slotIdx,
                                                      const Snapshot& before, const Snapshot& after) {
    std::lock_guard<std::mutex> lock (messageMutex);
    undoStack.push_back ({ description, scope, trackIdx, slotIdx, before, after });
    if (undoStack.size() > kMaxUndoHistory)
        undoStack.erase (undoStack.begin());
    redoStack.clear();
    version.fetch_add (1, std::memory_order_release);
}

bool SliderRhythmMidiProcessor::undo() {
    UndoEntry entry;
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        if (undoStack.empty()) return false;
        entry = std::move (undoStack.back());
        undoStack.pop_back();
    }
    edit ([&] (Snapshot& s) {
        applyUndoScope (entry.before, entry.scope, entry.trackIdx, entry.slotIdx, s);
    });
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        redoStack.push_back (std::move (entry));
        if (redoStack.size() > kMaxUndoHistory)
            redoStack.erase (redoStack.begin());
        version.fetch_add (1, std::memory_order_release);
    }
    return true;
}

bool SliderRhythmMidiProcessor::redo() {
    UndoEntry entry;
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        if (redoStack.empty()) return false;
        entry = std::move (redoStack.back());
        redoStack.pop_back();
    }
    edit ([&] (Snapshot& s) {
        applyUndoScope (entry.after, entry.scope, entry.trackIdx, entry.slotIdx, s);
    });
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        undoStack.push_back (std::move (entry));
        if (undoStack.size() > kMaxUndoHistory)
            undoStack.erase (undoStack.begin());
        version.fetch_add (1, std::memory_order_release);
    }
    return true;
}

bool SliderRhythmMidiProcessor::canUndo() const {
    std::lock_guard<std::mutex> lock (messageMutex);
    return ! undoStack.empty();
}

bool SliderRhythmMidiProcessor::canRedo() const {
    std::lock_guard<std::mutex> lock (messageMutex);
    return ! redoStack.empty();
}

std::string SliderRhythmMidiProcessor::undoDescription() const {
    std::lock_guard<std::mutex> lock (messageMutex);
    return undoStack.empty() ? std::string {} : undoStack.back().description;
}

std::string SliderRhythmMidiProcessor::redoDescription() const {
    std::lock_guard<std::mutex> lock (messageMutex);
    return redoStack.empty() ? std::string {} : redoStack.back().description;
}

bool SliderRhythmMidiProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const {
    if (! layouts.getMainInputChannelSet().isDisabled())
        return false;
    const auto output = layouts.getMainOutputChannelSet();
    if (wrapperType == wrapperType_VST3)
        return output == juce::AudioChannelSet::stereo() || output.isDisabled();
    return output.isDisabled();
}

void SliderRhythmMidiProcessor::prepareToPlay (double sampleRate, int) {
    currentSampleRate = (std::isfinite (sampleRate) && sampleRate > 0.0) ? sampleRate : 44100.0;
    wasPlaying = false;
    hasExpectedTick = false;
    hasExpectedSamplePos = false;
    lastBpm = 0.0;
    ++transportGeneration;
    // Preserve activeNotes / passedThruHoldCount / downstreamThruVoiceCount / sustainPedalDown so the first non-zero block flushes Note Offs cleanly.
    suppressedThruReleases.fill (0u);
    suppressedNotePickerReleases.fill (0u);
    discardPendingAuditionAndCapture();
    audioBypassed.store (false, std::memory_order_release);
    pendingFlushOnNextBlock.store (true, std::memory_order_release);
    generatedNotes.store (0, std::memory_order_relaxed);
    for (auto& step : activeSteps) step.store (-1, std::memory_order_relaxed);
    outputMidi.ensureSize (kMidiBufferBytes);
    compactMidi.ensureSize (kMidiBufferBytes);
    // Keep spareOutputBuffers ownership strictly with constructor + nonRtSyncTimer so concurrent prepareToPlay never races the 30 Hz refill timer.
    sparePoolCursor = 0;
    knownLargeHostMidiPtrs.fill (nullptr);
    knownLargeWriteCursor = 0;
}

void SliderRhythmMidiProcessor::releaseResources() {
    discardPendingAuditionAndCapture();
    suppressedNotePickerReleases.fill (0u);
}

SliderRhythmMidiProcessor::FullAudioState SliderRhythmMidiProcessor::makeAudioState (
    const Snapshot& src, uint64_t seq, uint64_t drainedAudioOpSeq,
    uint32_t restoreGenVal, bool bindingsTouched,
    float baselineGlobalSwing,
    const std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks>& baselineParams,
    const std::array<uint64_t, sliderseq::maxTracks>& slotBaselineGens,
    const std::array<uint64_t, sliderseq::maxTracks>& syncedAudioSlotSeqs) noexcept {
    FullAudioState out;
    out.seq = seq;
    out.audioOpSeq = drainedAudioOpSeq;
    out.restoreGen = restoreGenVal;
    out.bindingsTouchedByUi = bindingsTouched;
    const auto mode = src.playRecordedMidi ? sliderseq::PlaybackMode::thru : src.playbackMode;
    out.render = sliderseq::toRenderState (src.sequence, mode);
    out.bindings = src.bindings;
    out.hostBaselineGlobalSwing = baselineGlobalSwing;
    out.hostBaselineParams = baselineParams;
    out.slotBaselineGen = slotBaselineGens;
    out.syncedAudioHostSlotSeq = syncedAudioSlotSeqs;
    return out;
}

bool SliderRhythmMidiProcessor::isProtectedControlCc (int ccNumber) noexcept {
    return ccNumber == 64 || ccNumber == 66 || ccNumber == 120 || ccNumber == 121 || ccNumber == 123;
}

int SliderRhythmMidiProcessor::midiMessagePriorityTier (const uint8_t* data, int numBytes) noexcept {
    if (data == nullptr || numBytes != 3) return 3;
    const uint8_t status = static_cast<uint8_t> (data[0] & 0xf0u);
    const int d1 = static_cast<int> (data[1] & 0x7fu);
    const int d2 = static_cast<int> (data[2] & 0x7fu);
    if (status == 0x80u || (status == 0x90u && d2 == 0)) return 1;
    if (status == 0xb0u) {
        if (d1 == 120 || d1 == 121 || d1 == 123) return 1;
        if (d1 == 64 || d1 == 66) return d2 < 64 ? 1 : 2;
        return 3;
    }
    if (status == 0x90u && d2 > 0) return 2;
    return 3;
}

void SliderRhythmMidiProcessor::compactVst3OutputBuffer (const juce::MidiBuffer& src, juce::MidiBuffer& dst,
                                                          int numSamples, size_t maxEvents) noexcept {
    auto shouldSkipRedundantPedalRelease = [] (const uint8_t* data, int numBytes,
                                               std::array<uint8_t, 16>& sustainState,
                                               std::array<uint8_t, 16>& sostenutoState) noexcept -> bool {
        if (numBytes != 3 || (data[0] & 0xf0u) != 0xb0u) return false;
        const size_t chIdx = static_cast<size_t> (data[0] & 0x0fu);
        const int cc = static_cast<int> (data[1] & 0x7fu);
        const int val = static_cast<int> (data[2] & 0x7fu);
        if (cc == 64) {
            if (val >= 64) { sustainState[chIdx] = 2u; return false; }
            if (sustainState[chIdx] == 1u) return true;
            sustainState[chIdx] = 1u;
            return false;
        }
        if (cc == 66) {
            if (val >= 64) { sostenutoState[chIdx] = 2u; return false; }
            if (sostenutoState[chIdx] == 1u) return true;
            sostenutoState[chIdx] = 1u;
            return false;
        }
        return false;
    };

    size_t totalCount = 0;
    size_t tier1Count = 0;
    size_t tier2Count = 0;
    bool hasOversize = false;
    bool hasOutOfRange = false;
    std::array<uint8_t, 16> sustainState {};
    std::array<uint8_t, 16> sostenutoState {};
    size_t redundantPedalReleases = 0;

    for (const auto meta : src) {
        if (meta.samplePosition < 0 || meta.samplePosition >= numSamples) { hasOutOfRange = true; continue; }
        if (! isSafeMidiLength (meta.numBytes)) { hasOversize = true; continue; }
        if (shouldSkipRedundantPedalRelease (meta.data, meta.numBytes, sustainState, sostenutoState)) {
            ++redundantPedalReleases;
            continue;
        }
        const int tier = midiMessagePriorityTier (meta.data, meta.numBytes);
        ++totalCount;
        if (tier == 1) ++tier1Count;
        else if (tier == 2) ++tier2Count;
    }

    dst.clear();
    if (totalCount <= maxEvents && ! hasOversize && ! hasOutOfRange && redundantPedalReleases == 0) {
        dst.data.addArray (src.data.getRawDataPointer(), src.data.size());
        return;
    }

    const size_t tier1Limit = std::min (tier1Count, maxEvents);
    const size_t remAfterT1 = maxEvents - tier1Limit;
    const size_t tier2Limit = std::min (tier2Count, remAfterT1);
    const size_t tier3Limit = remAfterT1 - tier2Limit;

    sustainState.fill (0u);
    sostenutoState.fill (0u);
    size_t emittedT1 = 0;
    size_t emittedT2 = 0;
    size_t emittedT3 = 0;
    for (const auto meta : src) {
        if (meta.samplePosition < 0 || meta.samplePosition >= numSamples) continue;
        if (! isSafeMidiLength (meta.numBytes)) continue;
        if (shouldSkipRedundantPedalRelease (meta.data, meta.numBytes, sustainState, sostenutoState))
            continue;
        const int tier = midiMessagePriorityTier (meta.data, meta.numBytes);
        if (tier == 1) {
            if (emittedT1 < tier1Limit) { dst.addEvent (meta.data, meta.numBytes, meta.samplePosition); ++emittedT1; }
        } else if (tier == 2) {
            if (emittedT2 < tier2Limit) { dst.addEvent (meta.data, meta.numBytes, meta.samplePosition); ++emittedT2; }
        } else {
            if (emittedT3 < tier3Limit) { dst.addEvent (meta.data, meta.numBytes, meta.samplePosition); ++emittedT3; }
        }
    }
}

void SliderRhythmMidiProcessor::enqueuePendingRelease (uint8_t b0, uint8_t b1, uint8_t b2) noexcept {
    const uint8_t st = static_cast<uint8_t> (b0 & 0xf0u);
    const int ch = static_cast<int> ((b0 & 0x0fu) + 1);
    const int d1 = static_cast<int> (b1 & 0x7fu);
    const int d2 = static_cast<int> (b2 & 0x7fu);

    // Lossless per-(channel, note) deferred Note Off ledger (covers all 2048 keys without 512-entry cap).
    if (st == 0x80u || (st == 0x90u && d2 == 0)) {
        const size_t idx = voiceKey (ch, d1);
        if (pendingNoteOffCounts[idx] < 65535u) {
            ++pendingNoteOffCounts[idx];
            ++pendingNoteOffTotal;
        }
        return;
    }

    // Lossless per-channel CC64 / CC66 pedal release bitmasks.
    if (st == 0xb0u && d2 < 64) {
        const uint16_t chBit = static_cast<uint16_t> (1u << static_cast<unsigned> (ch - 1));
        if (d1 == 64) { pendingSustainReleaseMask |= chBit; return; }
        if (d1 == 66) { pendingSostenutoReleaseMask |= chBit; return; }
    }

    // Deduplicate other critical releases (e.g. CC120 / CC123 panic) by (status, data1).
    for (size_t i = 0; i < pendingReleaseCount; ++i) {
        if (pendingCriticalReleases[i].bytes[0] == b0 && pendingCriticalReleases[i].bytes[1] == b1)
            return;
    }
    if (pendingReleaseCount < kPendingReleaseCapacity) {
        pendingCriticalReleases[pendingReleaseCount++] = { { b0, b1, b2 } };
    }
}

bool SliderRhythmMidiProcessor::hasPendingReleaseForNote (int channel, int note) const noexcept {
    if (pendingNoteOffTotal == 0) return false;
    return pendingNoteOffCounts[voiceKey (channel, note)] > 0u;
}

void SliderRhythmMidiProcessor::drainPendingCriticalReleases (juce::MidiBuffer& outMidi,
                                                              size_t& criticalAndNoteCount) noexcept {
    if (pendingNoteOffTotal > 0) {
        for (size_t idx = 0; idx < pendingNoteOffCounts.size() && pendingNoteOffTotal > 0; ++idx) {
            while (pendingNoteOffCounts[idx] > 0u) {
                if (wrapperType == wrapperType_VST3 && criticalAndNoteCount >= kVst3SafeEventBudget)
                    return;
                const int ch = static_cast<int> (idx / 128u) + 1;
                const int note = static_cast<int> (idx % 128u);
                addNoteOffRaw (outMidi, ch, note, 0);
                ++criticalAndNoteCount;
                --pendingNoteOffCounts[idx];
                --pendingNoteOffTotal;
            }
        }
    }

    if (pendingSustainReleaseMask != 0u) {
        for (int chIdx = 0; chIdx < 16; ++chIdx) {
            const uint16_t bit = static_cast<uint16_t> (1u << static_cast<unsigned> (chIdx));
            if ((pendingSustainReleaseMask & bit) == 0u) continue;
            if (wrapperType == wrapperType_VST3 && criticalAndNoteCount >= kVst3SafeEventBudget)
                return;
            const uint8_t msg[3] { static_cast<uint8_t> (0xb0u | static_cast<unsigned> (chIdx)), 64u, 0u };
            outMidi.addEvent (msg, 3, 0);
            ++criticalAndNoteCount;
            pendingSustainReleaseMask = static_cast<uint16_t> (pendingSustainReleaseMask & ~bit);
        }
    }

    if (pendingSostenutoReleaseMask != 0u) {
        for (int chIdx = 0; chIdx < 16; ++chIdx) {
            const uint16_t bit = static_cast<uint16_t> (1u << static_cast<unsigned> (chIdx));
            if ((pendingSostenutoReleaseMask & bit) == 0u) continue;
            if (wrapperType == wrapperType_VST3 && criticalAndNoteCount >= kVst3SafeEventBudget)
                return;
            const uint8_t msg[3] { static_cast<uint8_t> (0xb0u | static_cast<unsigned> (chIdx)), 66u, 0u };
            outMidi.addEvent (msg, 3, 0);
            ++criticalAndNoteCount;
            pendingSostenutoReleaseMask = static_cast<uint16_t> (pendingSostenutoReleaseMask & ~bit);
        }
    }

    if (pendingReleaseCount == 0) return;
    size_t remaining = 0;
    for (size_t i = 0; i < pendingReleaseCount; ++i) {
        if (wrapperType == wrapperType_VST3 && criticalAndNoteCount >= kVst3SafeEventBudget) {
            pendingCriticalReleases[remaining++] = pendingCriticalReleases[i];
            continue;
        }
        outMidi.addEvent (pendingCriticalReleases[i].bytes, 3, 0);
        ++criticalAndNoteCount;
    }
    pendingReleaseCount = remaining;
}

void SliderRhythmMidiProcessor::compactVst3ForCommit (const juce::MidiBuffer& src, juce::MidiBuffer& dst,
                                                      int numSamples, size_t maxEvents) noexcept {
    // Shared transition classifier for CC64 / CC66: only drop consecutive duplicate releases with NO intervening press (>= 64),
    // so sequences like 0 -> 127 -> 0 always preserve the real trailing release!
    auto shouldSkipRedundantPedalRelease = [] (const uint8_t* data, int numBytes,
                                               std::array<uint8_t, 16>& sustainState,
                                               std::array<uint8_t, 16>& sostenutoState) noexcept -> bool {
        if (numBytes != 3 || (data[0] & 0xf0u) != 0xb0u) return false;
        const size_t chIdx = static_cast<size_t> (data[0] & 0x0fu);
        const int cc = static_cast<int> (data[1] & 0x7fu);
        const int val = static_cast<int> (data[2] & 0x7fu);
        if (cc == 64) {
            if (val >= 64) { sustainState[chIdx] = 2u; return false; }
            if (sustainState[chIdx] == 1u) return true;
            sustainState[chIdx] = 1u;
            return false;
        }
        if (cc == 66) {
            if (val >= 64) { sostenutoState[chIdx] = 2u; return false; }
            if (sostenutoState[chIdx] == 1u) return true;
            sostenutoState[chIdx] = 1u;
            return false;
        }
        return false;
    };

    size_t totalCount = 0;
    size_t tier1Count = 0;
    size_t tier2Count = 0;
    std::array<uint8_t, 16> sustainState {};
    std::array<uint8_t, 16> sostenutoState {};
    size_t redundantPedalReleases = 0;

    for (const auto meta : src) {
        if (meta.samplePosition < 0 || meta.samplePosition >= numSamples) continue;
        if (! isSafeMidiLength (meta.numBytes)) continue;
        if (shouldSkipRedundantPedalRelease (meta.data, meta.numBytes, sustainState, sostenutoState)) {
            ++redundantPedalReleases;
            continue;
        }
        const int tier = midiMessagePriorityTier (meta.data, meta.numBytes);
        ++totalCount;
        if (tier == 1) ++tier1Count;
        else if (tier == 2) ++tier2Count;
    }

    dst.clear();
    if (totalCount <= maxEvents && redundantPedalReleases == 0) {
        dst.data.addArray (src.data.getRawDataPointer(), src.data.size());
        return;
    }

    const size_t tier1Limit = std::min (tier1Count, maxEvents);
    const size_t remAfterT1 = maxEvents - tier1Limit;
    const size_t tier2Limit = std::min (tier2Count, remAfterT1);
    const size_t tier3Limit = remAfterT1 - tier2Limit;

    sustainState.fill (0u);
    sostenutoState.fill (0u);
    size_t emittedT1 = 0;
    size_t emittedT2 = 0;
    size_t emittedT3 = 0;

    for (const auto meta : src) {
        if (meta.samplePosition < 0 || meta.samplePosition >= numSamples) continue;
        if (! isSafeMidiLength (meta.numBytes)) continue;
        if (shouldSkipRedundantPedalRelease (meta.data, meta.numBytes, sustainState, sostenutoState))
            continue;
        const int tier = midiMessagePriorityTier (meta.data, meta.numBytes);
        if (tier == 1) {
            if (emittedT1 < tier1Limit) {
                dst.addEvent (meta.data, meta.numBytes, meta.samplePosition);
                ++emittedT1;
            } else if (meta.numBytes == 3) {
                // Any critical release that missed this block's VST3 budget is preserved for next block's sample 0.
                enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
            }
        } else if (tier == 2) {
            if (emittedT2 < tier2Limit) {
                dst.addEvent (meta.data, meta.numBytes, meta.samplePosition);
                ++emittedT2;
            } else if (meta.numBytes == 3) {
                // Reconcile ledger for any Tier-2 Note On or Pedal On dropped by budget overflow.
                const uint8_t st = static_cast<uint8_t> (meta.data[0] & 0xf0u);
                const int ch = static_cast<int> ((meta.data[0] & 0x0fu) + 1);
                const int d1 = static_cast<int> (meta.data[1] & 0x7fu);
                const int d2 = static_cast<int> (meta.data[2] & 0x7fu);
                if (st == 0x90u && d2 > 0) {
                    const size_t idx = voiceKey (ch, d1);
                    if (voiceOwner[idx] == VoiceOwner::thru && downstreamThruVoiceCount[idx] > 0u) {
                        --downstreamThruVoiceCount[idx];
                        if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
                        if (downstreamThruVoiceCount[idx] == 0u) voiceOwner[idx] = VoiceOwner::none;
                    } else if (voiceOwner[idx] == VoiceOwner::generated) {
                        for (auto& a : activeNotes) {
                            if (a.active && a.channel == ch && a.note == d1) {
                                a.active = false;
                                if (activeGeneratedNoteCount > 0) --activeGeneratedNoteCount;
                                break;
                            }
                        }
                        voiceOwner[idx] = VoiceOwner::none;
                    } else if (voiceOwner[idx] == VoiceOwner::audition && auditionVoice.active
                               && auditionVoice.channel == ch && auditionVoice.note == d1) {
                        auditionVoice.active = false;
                        auditionVoice.remainingSamples = 0;
                        voiceOwner[idx] = VoiceOwner::none;
                    }
                } else if (st == 0xb0u && d2 >= 64) {
                    if (d1 == 64) sustainPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                    else if (d1 == 66) sostenutoPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                }
            }
        } else {
            if (emittedT3 < tier3Limit) {
                dst.addEvent (meta.data, meta.numBytes, meta.samplePosition);
                ++emittedT3;
            }
        }
    }
}

void SliderRhythmMidiProcessor::commitMidiOutput (juce::MidiBuffer& dest, int numSamples) noexcept {
    juce::MidiBuffer* ready = &outputMidi;
    if (wrapperType == wrapperType_VST3 && ! outputMidi.isEmpty()) {
        // Fast check: only run compaction when event count might approach budget or pedal releases could collide.
        if (static_cast<size_t> (outputMidi.data.size()) > 9 * 64) {
            compactVst3ForCommit (outputMidi, compactMidi, numSamples, kVst3SafeEventBudget);
            ready = &compactMidi;
        }
    }

    if (ready->isEmpty()) {
        dest.clear();
        return;
    }

    const int readyBytes = ready->data.size();
    const uint8_t* destPtr = dest.data.getRawDataPointer();
    bool isKnownLargeDest = false;
    if (destPtr != nullptr) {
        for (const uint8_t* ptr : knownLargeHostMidiPtrs) {
            if (ptr == destPtr) { isKnownLargeDest = true; break; }
        }
    }

    // Fast path 1: caller's buffer already holds >= readyBytes (e.g., reused host buffer or incoming MIDI capacity) -> 0 allocs & 0 pool slots.
    if ((isKnownLargeDest && static_cast<size_t> (readyBytes) <= kSpareMidiBufferBytes)
        || (destPtr != nullptr && dest.data.size() >= readyBytes)) {
        dest.data.clearQuick();
        dest.data.addArray (ready->data.getRawDataPointer(), readyBytes);
        return;
    }

    // Fast path 2: swap in a pre-allocated 32 KB spare buffer from our 64-slot pool (zero RT heap allocation).
    if (static_cast<size_t> (readyBytes) <= kSpareMidiBufferBytes) {
        for (size_t attempt = 0; attempt < kSpareMidiPoolSize; ++attempt) {
            const size_t idx = (sparePoolCursor + attempt) % kSpareMidiPoolSize;
            if (spareSlotNeedsRefill[idx].load (std::memory_order_acquire) == 0u) {
                auto& spare = spareOutputBuffers[idx];
                spare.data.clearQuick();
                spare.data.addArray (ready->data.getRawDataPointer(), readyBytes);
                dest.swapWith (spare);
                knownLargeHostMidiPtrs[knownLargeWriteCursor] = dest.data.getRawDataPointer();
                knownLargeWriteCursor = (knownLargeWriteCursor + 1) % kKnownLargePtrCount;
                sparePoolCursor = (idx + 1) % kSpareMidiPoolSize;
                // Hand swapped-in caller buffer to non-RT timer for safe off-thread capacity refill.
                spareSlotNeedsRefill[idx].store (1u, std::memory_order_release);
                return;
            }
        }
    }

    // Bounded fallback when >64 distinct un-reused caller buffers arrive before message-thread refill: preserve lossless MIDI output.
    dest.data.clearQuick();
    dest.data.addArray (ready->data.getRawDataPointer(), readyBytes);
}

bool SliderRhythmMidiProcessor::shouldPassNoteThrough (const sliderseq::RenderState& render, int channel, int note) noexcept {
    if (render.playbackMode == sliderseq::PlaybackMode::thru)
        return true;

    const int count = std::clamp (render.trackCount, 0, sliderseq::maxTracks);
    bool anySolo = false;
    int exactOwners = 0;
    int noteOwners = 0;
    for (int i = 0; i < count; ++i) {
        const auto& t = render.tracks[static_cast<size_t> (i)];
        if (t.solo) anySolo = true;
        if (t.midiNote == note) {
            ++noteOwners;
            if (t.midiChannel == channel) ++exactOwners;
        }
    }

    const bool allowNoteFallback = (render.inputChannelMatch == sliderseq::InputChannelMatch::omni)
                                || (render.inputChannelMatch == sliderseq::InputChannelMatch::autoLiveCh1 && channel == 1);

    if (exactOwners > 0) {
        for (int i = 0; i < count; ++i) {
            const auto& t = render.tracks[static_cast<size_t> (i)];
            if (t.midiNote != note || t.midiChannel != channel) continue;
            const bool preMuteThru = sliderseq::trackPassesInputPreMute (
                t.slot, t.activeZones, t.bottomMode, t.midMode, t.topMode);
            if (preMuteThru && (render.legacyThruBypassesMuteSolo || (! t.muted && (! anySolo || t.solo))))
                return true;
        }
        return false;
    }

    if (noteOwners > 0 && allowNoteFallback) {
        for (int i = 0; i < count; ++i) {
            const auto& t = render.tracks[static_cast<size_t> (i)];
            if (t.midiNote != note) continue;
            const bool preMuteThru = sliderseq::trackPassesInputPreMute (
                t.slot, t.activeZones, t.bottomMode, t.midMode, t.topMode);
            if (preMuteThru && (render.legacyThruBypassesMuteSolo || (! t.muted && (! anySolo || t.solo))))
                return true;
        }
        return false;
    }

    return render.unmappedMode == sliderseq::UnmappedRouteMode::thru;
}

void SliderRhythmMidiProcessor::applyOpToAudio (const StateOp& op, FullAudioState& target) noexcept {
    auto& render = target.render;
    const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
    auto& track = render.tracks[static_cast<size_t> (t)];
    const int s = std::clamp (op.slotIndex, 0, sliderseq::slotsPerTrack - 1);

    switch (op.kind) {
        case OpKind::setTrackCount: render.trackCount = std::clamp (op.arg0, 1, sliderseq::maxTracks); break;
        case OpKind::setPlaybackMode: render.playbackMode = clampPlaybackMode (op.arg0); break;
        case OpKind::setUnmappedMode: render.unmappedMode = sliderseq::clampUnmappedRouteMode (op.arg0); break;
        case OpKind::setInputChannelMatch: render.inputChannelMatch = sliderseq::clampInputChannelMatch (op.arg0); break;
        case OpKind::setGlobalSwing: sliderseq::clearLegacyGrooves (render); render.globalSwing = std::clamp (op.arg0, -100, 100); break;
        case OpKind::setSwingGrid: sliderseq::clearLegacyGrooves (render); render.swingGrid = sliderseq::clampSwingGrid (op.arg0); break;
        case OpKind::setSlot:
            sliderseq::applyTrackSlotValue (track, op.arg0);
            if (op.slotBaselineGen != 0ull) {
                target.slotBaselineGen[static_cast<size_t> (t)] = op.slotBaselineGen;
                audioHostSlotCells[static_cast<size_t> (t)].clear();
            } else {
                const size_t ti = static_cast<size_t> (t);
                const uint64_t nextSlotSeq = audioHostSlotSeq[ti].load (std::memory_order_relaxed) + 1ull;
                HostSlotRecord ccRec;
                ccRec.valid = true;
                ccRec.hasRawValue = false;
                ccRec.recordSeq = nextSlotSeq;
                ccRec.baselineGen = target.slotBaselineGen[ti];
                ccRec.audioSlotSeq = nextSlotSeq;
                ccRec.resolvedSlot = track.slot;
                audioHostSlotCells[ti].publish (ccRec);
                audioHostSlotSeq[ti].store (nextSlotSeq, std::memory_order_release);
            }
            break;
        case OpKind::setActiveZones: {
            const int oldZones = track.activeZones;
            const int newZones = std::clamp (op.arg0, 1, sliderseq::slotsPerTrack);
            track.activeZones = newZones;
            const int remapped = sliderseq::remapSlotForConfigChange (
                track.slot, oldZones, track.bottomMode, track.topMode,
                newZones, track.bottomMode, track.topMode);
            sliderseq::applyTrackSlotValue (track, remapped);
            if (op.slotBaselineGen != 0ull)
                target.slotBaselineGen[static_cast<size_t> (t)] = op.slotBaselineGen;
            audioHostSlotCells[static_cast<size_t> (t)].clear();
            break;
        }
        case OpKind::setTopMode: {
            const auto oldTop = track.topMode;
            const auto newTop = sliderseq::clampEndZoneMode (op.arg0);
            track.topMode = newTop;
            const int remapped = sliderseq::remapSlotForConfigChange (
                track.slot, track.activeZones, track.bottomMode, oldTop,
                track.activeZones, track.bottomMode, newTop);
            sliderseq::applyTrackSlotValue (track, remapped);
            if (op.slotBaselineGen != 0ull)
                target.slotBaselineGen[static_cast<size_t> (t)] = op.slotBaselineGen;
            audioHostSlotCells[static_cast<size_t> (t)].clear();
            break;
        }
        case OpKind::setMidMode:
            track.midMode = sliderseq::clampMidRouteMode (op.arg0);
            break;
        case OpKind::setBottomMode: {
            const auto oldBot = track.bottomMode;
            const auto newBot = sliderseq::clampEndZoneMode (op.arg0);
            track.bottomMode = newBot;
            const int remapped = sliderseq::remapSlotForConfigChange (
                track.slot, track.activeZones, oldBot, track.topMode,
                track.activeZones, newBot, track.topMode);
            sliderseq::applyTrackSlotValue (track, remapped);
            if (op.slotBaselineGen != 0ull)
                target.slotBaselineGen[static_cast<size_t> (t)] = op.slotBaselineGen;
            audioHostSlotCells[static_cast<size_t> (t)].clear();
            break;
        }
        case OpKind::setMacroValue:
            track.macroValue = std::clamp (op.arg0, 0, 100);
            break;
        case OpKind::setRate:
            track.rate = std::isfinite (op.darg) ? kRates[static_cast<size_t> (rateToIndex (op.darg))] : 1.0;
            break;
        case OpKind::setVelocity: track.velocity = std::clamp (op.arg0, 1, 127); break;
        case OpKind::setGroove: track.legacyGroove = -1; track.groove = std::clamp (op.arg0, 0, 100); break;
        case OpKind::setModShape: track.modShape = sliderseq::clampModShape (op.arg0); break;
        case OpKind::setModAmount: track.modAmount = std::clamp (op.arg0, 0, 100); break;
        case OpKind::setLoopStepsOverride: track.loopStepsOverride = std::clamp (op.arg0, 0, 64); break;
        case OpKind::setGateTicks: track.gateTicks = safeio::safeFiniteClamp (op.darg, 6.0, 288.0, 24.0); break;
        case OpKind::setChokeMask:
            track.chokeMask = static_cast<uint16_t> (op.arg0 & 0xffff) & static_cast<uint16_t> (~(1u << static_cast<unsigned> (t)));
            break;
        case OpKind::setMuted: track.muted = op.barg; break;
        case OpKind::setSolo: track.solo = op.barg; break;
        case OpKind::setExclusiveSolo:
            for (auto& other : render.tracks) other.solo = false;
            track.solo = true;
            track.muted = false;
            break;
        case OpKind::setMidiNote: track.midiNote = std::clamp (op.arg0, 0, 127); break;
        case OpKind::setMidiChannel: track.midiChannel = std::clamp (op.arg0, 1, 16); break;
        case OpKind::setStep:
            track.patterns[static_cast<size_t> (s)].setStep (op.arg0, op.barg);
            break;
        case OpKind::setPatternLength: {
            auto& pattern = track.patterns[static_cast<size_t> (s)];
            pattern.length = std::clamp (op.arg0, 1, std::clamp (pattern.grid, 1, 64));
            break;
        }
        case OpKind::setPatternVelocityScale:
            track.patterns[static_cast<size_t> (s)].velocityScale =
                static_cast<float> (safeio::safeFiniteClamp (op.darg, 0.1, 2.0, 1.0));
            break;
        case OpKind::resizePattern:
            track.patterns[static_cast<size_t> (s)].resize (op.arg0);
            break;
        case OpKind::setPattern:
            track.patterns[static_cast<size_t> (s)] = sliderseq::sanitizeRenderPattern (op.pattern);
            break;
        case OpKind::setBinding: {
            const int ctrl = std::clamp (op.slotIndex, 0, controlCount - 1);
            const int code = std::clamp (op.arg0, -1, 127);
            const int ch = code >= 0 ? std::clamp (op.arg1, 1, 16) : 0;
            const auto kind = static_cast<BindingKind> (std::clamp (op.arg2, 0, 1));
            const auto trig = static_cast<TriggerMode> (std::clamp (op.arg3, 0, 1));
            if (code >= 0) {
                for (auto& tb : target.bindings)
                    for (auto& b : tb)
                        if (b.cc == code && b.channel == ch && b.kind == kind) b = {};
            }
            target.bindings[static_cast<size_t> (t)][static_cast<size_t> (ctrl)] = { code, ch, kind, trig, false };
            break;
        }
    }
}

void SliderRhythmMidiProcessor::applyOpToSnapshot (const StateOp& op, Snapshot& target) {
    const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
    auto& track = target.sequence.tracks[static_cast<size_t> (t)];
    const int s = std::clamp (op.slotIndex, 0, sliderseq::slotsPerTrack - 1);

    switch (op.kind) {
        case OpKind::setTrackCount: target.sequence.trackCount = std::clamp (op.arg0, 1, sliderseq::maxTracks); break;
        case OpKind::setPlaybackMode:
            target.playbackMode = clampPlaybackMode (op.arg0);
            target.playRecordedMidi = (target.playbackMode == sliderseq::PlaybackMode::thru);
            break;
        case OpKind::setUnmappedMode:
            target.sequence.unmappedMode = sliderseq::clampUnmappedRouteMode (op.arg0);
            break;
        case OpKind::setInputChannelMatch:
            target.sequence.inputChannelMatch = sliderseq::clampInputChannelMatch (op.arg0);
            break;
        case OpKind::setGlobalSwing:
            sliderseq::clearLegacyGrooves (target.sequence);
            target.sequence.globalSwing = std::clamp (op.arg0, -100, 100);
            break;
        case OpKind::setSwingGrid:
            sliderseq::clearLegacyGrooves (target.sequence);
            target.sequence.swingGrid = sliderseq::clampSwingGrid (op.arg0);
            break;
        case OpKind::setSlot:
            sliderseq::applyTrackSlotValue (track, op.arg0);
            break;
        case OpKind::setActiveZones: {
            const int oldZones = track.activeZones;
            const int newZones = std::clamp (op.arg0, 1, sliderseq::slotsPerTrack);
            track.activeZones = newZones;
            const int remapped = sliderseq::remapSlotForConfigChange (
                track.slot, oldZones, track.bottomMode, track.topMode,
                newZones, track.bottomMode, track.topMode);
            sliderseq::applyTrackSlotValue (track, remapped);
            break;
        }
        case OpKind::setTopMode: {
            const auto oldTop = track.topMode;
            const auto newTop = sliderseq::clampEndZoneMode (op.arg0);
            track.topMode = newTop;
            const int remapped = sliderseq::remapSlotForConfigChange (
                track.slot, track.activeZones, track.bottomMode, oldTop,
                track.activeZones, track.bottomMode, newTop);
            sliderseq::applyTrackSlotValue (track, remapped);
            break;
        }
        case OpKind::setMidMode:
            track.midMode = sliderseq::clampMidRouteMode (op.arg0);
            break;
        case OpKind::setBottomMode: {
            const auto oldBot = track.bottomMode;
            const auto newBot = sliderseq::clampEndZoneMode (op.arg0);
            track.bottomMode = newBot;
            const int remapped = sliderseq::remapSlotForConfigChange (
                track.slot, track.activeZones, oldBot, track.topMode,
                track.activeZones, newBot, track.topMode);
            sliderseq::applyTrackSlotValue (track, remapped);
            break;
        }
        case OpKind::setMacroValue:
            track.macroValue = std::clamp (op.arg0, 0, 100);
            break;
        case OpKind::setRate:
            track.rate = std::isfinite (op.darg) ? kRates[static_cast<size_t> (rateToIndex (op.darg))] : 1.0;
            break;
        case OpKind::setVelocity: track.velocity = std::clamp (op.arg0, 1, 127); break;
        case OpKind::setGroove: track.legacyGroove = -1; track.groove = std::clamp (op.arg0, 0, 100); break;
        case OpKind::setModShape: track.modShape = sliderseq::clampModShape (op.arg0); break;
        case OpKind::setModAmount: track.modAmount = std::clamp (op.arg0, 0, 100); break;
        case OpKind::setLoopStepsOverride: track.loopStepsOverride = std::clamp (op.arg0, 0, 64); break;
        case OpKind::setGateTicks: track.gateTicks = safeio::safeFiniteClamp (op.darg, 6.0, 288.0, 24.0); break;
        case OpKind::setChokeMask:
            track.chokeMask = static_cast<uint16_t> (op.arg0 & 0xffff) & static_cast<uint16_t> (~(1u << static_cast<unsigned> (t)));
            break;
        case OpKind::setMuted: track.muted = op.barg; break;
        case OpKind::setSolo: track.solo = op.barg; break;
        case OpKind::setExclusiveSolo:
            for (auto& other : target.sequence.tracks) other.solo = false;
            track.solo = true;
            track.muted = false;
            break;
        case OpKind::setMidiNote: track.midiNote = std::clamp (op.arg0, 0, 127); break;
        case OpKind::setMidiChannel: track.midiChannel = std::clamp (op.arg0, 1, 16); break;
        case OpKind::setStep:
            if (op.arg0 >= 0 && op.arg0 < 64)
                track.patterns[static_cast<size_t> (s)].steps[static_cast<size_t> (op.arg0)] = op.barg;
            break;
        case OpKind::setPatternLength: {
            auto& pattern = track.patterns[static_cast<size_t> (s)];
            pattern.length = std::clamp (op.arg0, 1, std::clamp (pattern.grid, 1, 64));
            break;
        }
        case OpKind::setPatternVelocityScale:
            track.patterns[static_cast<size_t> (s)].velocityScale =
                static_cast<float> (safeio::safeFiniteClamp (op.darg, 0.1, 2.0, 1.0));
            break;
        case OpKind::resizePattern:
            track.patterns[static_cast<size_t> (s)].resize (std::clamp (op.arg0, 1, 64));
            break;
        case OpKind::setPattern:
            sliderseq::applyRenderPattern (sliderseq::sanitizeRenderPattern (op.pattern),
                                           track.patterns[static_cast<size_t> (s)]);
            break;
        case OpKind::setBinding: {
            const int ctrl = std::clamp (op.slotIndex, 0, controlCount - 1);
            const int code = std::clamp (op.arg0, -1, 127);
            const int ch = code >= 0 ? std::clamp (op.arg1, 1, 16) : 0;
            const auto kind = static_cast<BindingKind> (std::clamp (op.arg2, 0, 1));
            const auto trig = static_cast<TriggerMode> (std::clamp (op.arg3, 0, 1));
            if (code >= 0) {
                for (auto& tb : target.bindings)
                    for (auto& b : tb)
                        if (b.cc == code && b.channel == ch && b.kind == kind) b = {};
            }
            target.bindings[static_cast<size_t> (t)][static_cast<size_t> (ctrl)] = { code, ch, kind, trig, false };
            break;
        }
    }
}

float SliderRhythmMidiProcessor::loadRawTrackParam (int trackIndex, int paramIdx) const noexcept {
    const auto& ptrs = paramPtrs[static_cast<size_t> (std::clamp (trackIndex, 0, sliderseq::maxTracks - 1))];
    switch (paramIdx) {
        case 0: return ptrs.slot->load (std::memory_order_relaxed);
        case 1: return ptrs.mute->load (std::memory_order_relaxed);
        case 2: return ptrs.solo->load (std::memory_order_relaxed);
        case 3: return ptrs.velocity->load (std::memory_order_relaxed);
        case 4: return ptrs.rate->load (std::memory_order_relaxed);
        case 5: return ptrs.groove->load (std::memory_order_relaxed);
        case 6: return ptrs.modAmount->load (std::memory_order_relaxed);
        case 7: return ptrs.loopSteps->load (std::memory_order_relaxed);
        case 8: return ptrs.macro->load (std::memory_order_relaxed);
        default: return 0.0f;
    }
}

void SliderRhythmMidiProcessor::bumpMessageSlotBaselineLocked (size_t trackIdx) noexcept {
    ++messageSlotBaselineGen[trackIdx];
    if (messageSlotBaselineGen[trackIdx] == 0ull)
        messageSlotBaselineGen[trackIdx] = 1ull;
    lastSyncedAudioHostSlotSeq[trackIdx] = audioHostSlotSeq[trackIdx].load (std::memory_order_acquire);
    messageHostSlotCells[trackIdx].clear();
}

bool SliderRhythmMidiProcessor::sampleAndResolveMessageHostSlotLocked (
    size_t trackIdx, float& outSampledRaw, uint64_t& outObservedAudioSeq,
    int& outResolvedSlot, bool& outHasNewerAudio, bool& outMatchesAudioRaw,
    bool& outConsistent) const noexcept {
    const auto& ptrs = paramPtrs[trackIdx];
    const auto& t = messageState.sequence.tracks[trackIdx];
    outConsistent = false;

    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t seq1 = audioHostSlotSeq[trackIdx].load (std::memory_order_acquire);
        bool hasAudioRec = false;
        HostSlotRecord audioSnap {};
        if (! pendingAudioCcApvtsDelta.dirty[trackIdx][0]
            && seq1 > lastSyncedAudioHostSlotSeq[trackIdx]) {
            const auto& audioRec = audioHostSlotCells[trackIdx].peekLatest();
            if (audioRec.valid
                && audioRec.baselineGen == messageSlotBaselineGen[trackIdx]
                && audioRec.audioSlotSeq > lastSyncedAudioHostSlotSeq[trackIdx]) {
                hasAudioRec = true;
                audioSnap = audioRec;
            }
        }

        const float v1 = ptrs.slot->load (std::memory_order_acquire);
        const uint64_t seq2 = audioHostSlotSeq[trackIdx].load (std::memory_order_acquire);
        const float v2 = ptrs.slot->load (std::memory_order_acquire);

        outSampledRaw = v2;
        outObservedAudioSeq = seq2;
        if (hasAudioRec && audioSnap.baselineGen == messageSlotBaselineGen[trackIdx]) {
            outHasNewerAudio = true;
            const int clampedAudioSlot = sliderseq::clampTrackSlot (
                audioSnap.resolvedSlot, t.activeZones, t.bottomMode, t.topMode);
            if (audioSnap.hasRawValue && ! trackParamChanged (0, v2, audioSnap.rawValue)) {
                outMatchesAudioRaw = true;
                outResolvedSlot = clampedAudioSlot;
            } else {
                outMatchesAudioRaw = false;
                outResolvedSlot = sliderseq::normalizedToTrackSlotWithHysteresis (
                    v2, clampedAudioSlot, t.activeZones, t.bottomMode, t.topMode);
            }
        } else {
            outHasNewerAudio = false;
            outMatchesAudioRaw = false;
            outResolvedSlot = sliderseq::normalizedToTrackSlotWithHysteresis (
                v2, t.slot, t.activeZones, t.bottomMode, t.topMode);
        }

        if (seq1 == seq2
            && (! hasAudioRec || audioSnap.audioSlotSeq == seq2)
            && ! trackParamChanged (0, v1, v2)) {
            outConsistent = true;
            return outHasNewerAudio;
        }
    }
    return outHasNewerAudio;
}

bool SliderRhythmMidiProcessor::isAudioHostParamStillCurrentLocked (
    int trackIndex, int paramIdx, float observedVal, uint32_t observedEpoch, float* outCurrentRaw) const noexcept {
    if (paramIdx < 0) {
        if (inFlightApvtsPending.syncGlobalSwing)
            return false;
        if (audioGlobalSwingHostEpoch.load (std::memory_order_acquire) != observedEpoch)
            return false;
        if (globalSwingParam != nullptr) {
            const float cur = globalSwingParam->load (std::memory_order_relaxed);
            const bool matchesObs = ! paramChanged (cur, observedVal);
            const bool matchesOwnWb = hasPluginWritebackGlobalRaw && ! paramChanged (cur, lastPluginWritebackGlobalRaw);
            if (! matchesObs && ! matchesOwnWb)
                return false;
            if (outCurrentRaw != nullptr) *outCurrentRaw = cur;
        } else if (outCurrentRaw != nullptr) {
            *outCurrentRaw = observedVal;
        }
        return true;
    }
    const int t = std::clamp (trackIndex, 0, sliderseq::maxTracks - 1);
    if (paramIdx >= kTrackHostParamCount) return true;
    if (inFlightApvtsPending.dirty[static_cast<size_t> (t)][static_cast<size_t> (paramIdx)])
        return false;
    if (audioTrackHostEpoch[static_cast<size_t> (t)][static_cast<size_t> (paramIdx)].load (std::memory_order_acquire) != observedEpoch)
        return false;
    const float cur = loadRawTrackParam (t, paramIdx);
    const bool matchesObs = ! trackParamChanged (paramIdx, cur, observedVal);
    const bool matchesOwnWb = hasPluginWritebackRaw[static_cast<size_t> (t)][static_cast<size_t> (paramIdx)]
                           && ! trackParamChanged (paramIdx, cur, lastPluginWritebackRaw[static_cast<size_t> (t)][static_cast<size_t> (paramIdx)]);
    if (! matchesObs && ! matchesOwnWb)
        return false;
    if (outCurrentRaw != nullptr) *outCurrentRaw = cur;
    return true;
}

void SliderRhythmMidiProcessor::recomputePendingAudioCcFlagLocked() noexcept {
    bool any = pendingAudioCcApvtsDelta.syncGlobalSwing;
    if (! any) {
        for (int i = 0; i < sliderseq::maxTracks && ! any; ++i)
            for (int p = 0; p < kTrackHostParamCount; ++p)
                if (pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)]) { any = true; break; }
    }
    hasPendingAudioCcApvtsDelta = any;
    pendingAudioCcSyncFlag.store (any, std::memory_order_release);
}

void SliderRhythmMidiProcessor::updateSlotFormatConfigsLocked() noexcept {
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& t = messageState.sequence.tracks[static_cast<size_t> (i)];
        slotFormatConfig[static_cast<size_t> (i)].store (
            packSlotFormat (t.activeZones, t.topMode, t.bottomMode), std::memory_order_release);
    }
}

void SliderRhythmMidiProcessor::drainAudioToUiLocked() {
    auto markPendingTrackParam = [this] (int t, int pIdx, float plainVal, float observedHostVal,
                                         uint32_t hostEpoch, uint64_t opSeqVal) {
        const size_t ti = static_cast<size_t> (std::clamp (t, 0, sliderseq::maxTracks - 1));
        const size_t pi = static_cast<size_t> (pIdx);
        if (pi == 0) {
            lastSyncedAudioHostSlotSeq[ti] = audioHostSlotSeq[ti].load (std::memory_order_acquire);
            messageHostSlotCells[ti].clear();
        }
        lastSnapshotHostValues[ti][pi] = observedHostVal;
        pendingAudioCcApvtsDelta.dirty[ti][pi] = true;
        pendingAudioCcApvtsDelta.values[ti][pi] = plainVal;
        pendingAudioCcApvtsDelta.fromAudioCc[ti][pi] = true;
        pendingAudioCcApvtsDelta.audioOpSeq[ti][pi] = opSeqVal;
        pendingAudioCcApvtsDelta.observedHostVal[ti][pi] = observedHostVal;
        pendingAudioCcApvtsDelta.hostEpoch[ti][pi] = hostEpoch;
        hasPendingAudioCcApvtsDelta = true;
        pendingAudioCcSyncFlag.store (true, std::memory_order_release);
    };

    // First recover from field- & slot-granular overlay if audioToUiFifo overflowed while editor was closed.
    if ((audioRecSharedSlot.load (std::memory_order_acquire) & kDirtyBit) != 0u) {
        const uint32_t prev = audioRecSharedSlot.exchange (static_cast<uint32_t> (audioRecReaderSlot),
                                                           std::memory_order_acq_rel);
        audioRecReaderSlot = static_cast<int> (prev & 3u);
        const auto& rec = audioRecoverySlots[static_cast<size_t> (audioRecReaderSlot)];
        if (rec.audioOpSeq > lastDrainedAudioOpSeq && rec.restoreGen == messageRestoreGen) {
            if (rec.baseUiSeq >= lastRestoreSeq) {
                float verifiedRaw = 0.0f;
                if (rec.globalSwingDirty && rec.globalSwingOpSeq > lastDrainedAudioOpSeq
                    && isAudioHostParamStillCurrentLocked (-1, -1, rec.globalSwingObservedHostVal, rec.globalSwingHostEpoch, &verifiedRaw)) {
                    sliderseq::clearLegacyGrooves (messageState.sequence);
                    messageState.sequence.globalSwing = std::clamp (rec.globalSwing, -100, 100);
                    lastSnapshotGlobalSwing = verifiedRaw;
                    pendingAudioCcApvtsDelta.syncGlobalSwing = true;
                    pendingAudioCcApvtsDelta.globalSwing = static_cast<float> (messageState.sequence.globalSwing);
                    pendingAudioCcApvtsDelta.globalFromAudioCc = true;
                    pendingAudioCcApvtsDelta.globalAudioOpSeq = rec.globalSwingOpSeq;
                    pendingAudioCcApvtsDelta.globalObservedHostVal = verifiedRaw;
                    pendingAudioCcApvtsDelta.globalHostEpoch = rec.globalSwingHostEpoch;
                }

                for (int i = 0; i < sliderseq::maxTracks; ++i) {
                    const auto& ov = rec.tracks[static_cast<size_t> (i)];
                    auto& mt = messageState.sequence.tracks[static_cast<size_t> (i)];
                    const uint32_t dm = ov.dirtyMask;
                    if (dm != 0u) {
                        if ((dm & AudioRecoveryOverlay::bitSlot) != 0u && ov.hostOpSeqs[0] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 0, ov.hostObservedVals[0], ov.hostEpochs[0], &verifiedRaw)) {
                            sliderseq::applyTrackSlotValue (mt, ov.slot);
                            if (! sliderseq::isTrackGeneratingZone (mt.slot, mt.activeZones, mt.bottomMode, mt.topMode))
                                mt.lastPatternSlot = std::clamp (ov.lastPatternSlot, 1, mt.activeZones);
                            markPendingTrackParam (i, 0, extractTrackHostParamValue (mt, 0), verifiedRaw, ov.hostEpochs[0], ov.hostOpSeqs[0]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitMuted) != 0u && ov.hostOpSeqs[1] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 1, ov.hostObservedVals[1], ov.hostEpochs[1], &verifiedRaw)) {
                            mt.muted = ov.muted;
                            markPendingTrackParam (i, 1, mt.muted ? 1.0f : 0.0f, verifiedRaw, ov.hostEpochs[1], ov.hostOpSeqs[1]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitSolo) != 0u && ov.hostOpSeqs[2] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 2, ov.hostObservedVals[2], ov.hostEpochs[2], &verifiedRaw)) {
                            mt.solo = ov.solo;
                            markPendingTrackParam (i, 2, mt.solo ? 1.0f : 0.0f, verifiedRaw, ov.hostEpochs[2], ov.hostOpSeqs[2]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitVelocity) != 0u && ov.hostOpSeqs[3] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 3, ov.hostObservedVals[3], ov.hostEpochs[3], &verifiedRaw)) {
                            mt.velocity = std::clamp (ov.velocity, 1, 127);
                            markPendingTrackParam (i, 3, static_cast<float> (mt.velocity), verifiedRaw, ov.hostEpochs[3], ov.hostOpSeqs[3]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitRate) != 0u && ov.hostOpSeqs[4] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 4, ov.hostObservedVals[4], ov.hostEpochs[4], &verifiedRaw)) {
                            mt.rate = kRates[static_cast<size_t> (rateToIndex (ov.rate))];
                            markPendingTrackParam (i, 4, static_cast<float> (rateToIndex (mt.rate)), verifiedRaw, ov.hostEpochs[4], ov.hostOpSeqs[4]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitGroove) != 0u && ov.hostOpSeqs[5] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 5, ov.hostObservedVals[5], ov.hostEpochs[5], &verifiedRaw)) {
                            mt.legacyGroove = -1;
                            mt.groove = std::clamp (ov.groove, 0, 100);
                            markPendingTrackParam (i, 5, static_cast<float> (mt.groove), verifiedRaw, ov.hostEpochs[5], ov.hostOpSeqs[5]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitModAmount) != 0u && ov.hostOpSeqs[6] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 6, ov.hostObservedVals[6], ov.hostEpochs[6], &verifiedRaw)) {
                            mt.modAmount = std::clamp (ov.modAmount, 0, 100);
                            markPendingTrackParam (i, 6, static_cast<float> (mt.modAmount), verifiedRaw, ov.hostEpochs[6], ov.hostOpSeqs[6]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitLoopSteps) != 0u && ov.hostOpSeqs[7] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 7, ov.hostObservedVals[7], ov.hostEpochs[7], &verifiedRaw)) {
                            mt.loopStepsOverride = std::clamp (ov.loopStepsOverride, 0, 64);
                            markPendingTrackParam (i, 7, static_cast<float> (mt.loopStepsOverride), verifiedRaw, ov.hostEpochs[7], ov.hostOpSeqs[7]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitMacroValue) != 0u && ov.hostOpSeqs[8] > lastDrainedAudioOpSeq
                            && isAudioHostParamStillCurrentLocked (i, 8, ov.hostObservedVals[8], ov.hostEpochs[8], &verifiedRaw)) {
                            mt.macroValue = std::clamp (ov.macroValue, 0, 100);
                            markPendingTrackParam (i, 8, static_cast<float> (mt.macroValue), verifiedRaw, ov.hostEpochs[8], ov.hostOpSeqs[8]);
                        }
                        if ((dm & AudioRecoveryOverlay::bitModShape) != 0u)
                            mt.modShape = ov.modShape;
                        if ((dm & AudioRecoveryOverlay::bitMidiNote) != 0u)
                            mt.midiNote = std::clamp (ov.midiNote, 0, 127);
                        if ((dm & AudioRecoveryOverlay::bitMidiChannel) != 0u)
                            mt.midiChannel = std::clamp (ov.midiChannel, 1, 16);
                    }

                    // Per-slot atomic (grid, length) restoration: handles multi-slot edits & LEN-before-GRID accurately.
                    if (ov.patternDirtyMask != 0u) {
                        for (int s = 0; s < sliderseq::slotsPerTrack; ++s) {
                            if ((ov.patternDirtyMask & static_cast<uint16_t> (1u << static_cast<unsigned> (s))) == 0u)
                                continue;
                            if (ov.patternOpSeq[static_cast<size_t> (s)] <= lastDrainedAudioOpSeq)
                                continue;
                            auto& pat = mt.patterns[static_cast<size_t> (s)];
                            pat.grid = std::clamp (ov.patternGrid[static_cast<size_t> (s)], 1, 64);
                            pat.length = std::clamp (ov.patternLength[static_cast<size_t> (s)], 1, pat.grid);
                        }
                    }

                    if (rec.baseUiSeq >= lastBindingEditSeq) {
                        for (int ctrl = 0; ctrl < controlCount; ++ctrl) {
                            if (! ov.bindingDirty[static_cast<size_t> (ctrl)]) continue;
                            if (ov.bindingOpSeq[static_cast<size_t> (ctrl)] <= lastDrainedAudioOpSeq) continue;
                            const auto& nb = ov.bindings[static_cast<size_t> (ctrl)];
                            if (nb.cc >= 0) {
                                for (auto& tb : messageState.bindings)
                                    for (auto& b : tb)
                                        if (b.cc == nb.cc && b.channel == nb.channel && b.kind == nb.kind) b = {};
                            }
                            messageState.bindings[static_cast<size_t> (i)][static_cast<size_t> (ctrl)] = nb;
                        }
                    }
                }
            }
            lastDrainedAudioOpSeq = rec.audioOpSeq;
        }
    }

    const int ready = audioToUiFifo.getNumReady();
    if (ready > 0) {
        int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
        audioToUiFifo.prepareToRead (ready, start1, size1, start2, size2);
        auto consume = [&] (int start, int count) {
            for (int i = 0; i < count; ++i) {
                const auto& op = audioToUiOps[static_cast<size_t> (start + i)];
                if (op.seq <= lastDrainedAudioOpSeq)
                    continue;
                lastDrainedAudioOpSeq = op.seq;
                if (op.baseUiSeq < lastRestoreSeq)
                    continue;
                if (op.kind == OpKind::setBinding && op.baseUiSeq < lastBindingEditSeq)
                    continue;

                if (op.kind == OpKind::setGlobalSwing) {
                    float verifiedRaw = globalSwingParam != nullptr ? globalSwingParam->load (std::memory_order_relaxed) : 0.0f;
                    if (op.hasAudioObservedHostVal
                        && ! isAudioHostParamStillCurrentLocked (-1, -1, op.audioObservedHostVal, op.audioHostEpoch, &verifiedRaw))
                        continue;
                    applyOpToSnapshot (op, messageState);
                    lastSnapshotGlobalSwing = verifiedRaw;
                    pendingAudioCcApvtsDelta.syncGlobalSwing = true;
                    pendingAudioCcApvtsDelta.globalSwing = static_cast<float> (messageState.sequence.globalSwing);
                    pendingAudioCcApvtsDelta.globalFromAudioCc = true;
                    pendingAudioCcApvtsDelta.globalAudioOpSeq = op.seq;
                    pendingAudioCcApvtsDelta.globalObservedHostVal = verifiedRaw;
                    pendingAudioCcApvtsDelta.globalHostEpoch = op.audioHostEpoch;
                    continue;
                }

                const int pIdx = hostParamIndexForOp (op.kind);
                if (pIdx >= 0) {
                    const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
                    float verifiedRaw = loadRawTrackParam (t, pIdx);
                    if (op.hasAudioObservedHostVal
                        && ! isAudioHostParamStillCurrentLocked (t, pIdx, op.audioObservedHostVal, op.audioHostEpoch, &verifiedRaw))
                        continue;
                    applyOpToSnapshot (op, messageState);
                    const float plain = extractTrackHostParamValue (messageState.sequence.tracks[static_cast<size_t> (t)], pIdx);
                    markPendingTrackParam (t, pIdx, plain, verifiedRaw, op.audioHostEpoch, op.seq);
                    continue;
                }

                applyOpToSnapshot (op, messageState);
            }
        };
        consume (start1, size1);
        consume (start2, size2);
        audioToUiFifo.finishedRead (size1 + size2);
    }

    recomputePendingAudioCcFlagLocked();
}

void SliderRhythmMidiProcessor::mergePendingAudioCcIntoDeltaLocked (ApvtsSyncDelta& delta) {
    if (! hasPendingAudioCcApvtsDelta) return;
    if (pendingAudioCcApvtsDelta.syncGlobalSwing && ! delta.syncGlobalSwing) {
        delta.syncGlobalSwing = true;
        delta.globalSwing = static_cast<float> (messageState.sequence.globalSwing);
        delta.globalFromAudioCc = pendingAudioCcApvtsDelta.globalFromAudioCc;
        delta.globalAudioOpSeq = pendingAudioCcApvtsDelta.globalAudioOpSeq;
        delta.globalObservedHostVal = pendingAudioCcApvtsDelta.globalObservedHostVal;
        delta.globalHostEpoch = pendingAudioCcApvtsDelta.globalHostEpoch;
    }
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& t = messageState.sequence.tracks[static_cast<size_t> (i)];
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            const size_t ti = static_cast<size_t> (i);
            const size_t pi = static_cast<size_t> (p);
            if (pendingAudioCcApvtsDelta.dirty[ti][pi] && ! delta.dirty[ti][pi]) {
                delta.dirty[ti][pi] = true;
                delta.values[ti][pi] = extractTrackHostParamValue (t, p);
                delta.fromAudioCc[ti][pi] = pendingAudioCcApvtsDelta.fromAudioCc[ti][pi];
                delta.audioOpSeq[ti][pi] = pendingAudioCcApvtsDelta.audioOpSeq[ti][pi];
                delta.observedHostVal[ti][pi] = pendingAudioCcApvtsDelta.observedHostVal[ti][pi];
                delta.hostEpoch[ti][pi] = pendingAudioCcApvtsDelta.hostEpoch[ti][pi];
            }
        }
    }
    pendingAudioCcApvtsDelta = {};
    hasPendingAudioCcApvtsDelta = false;
    pendingAudioCcSyncFlag.store (false, std::memory_order_release);
}

void SliderRhythmMidiProcessor::markInFlightApvtsPendingLocked (const ApvtsSyncDelta& delta) {
    if (delta.syncGlobalSwing)
        inFlightApvtsPending.syncGlobalSwing = true;
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            if (delta.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)])
                inFlightApvtsPending.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)] = true;
        }
    }
}

SliderRhythmMidiProcessor::ApvtsSyncDelta SliderRhythmMidiProcessor::captureDirtyApvtsDeltaLocked (
    const Snapshot& before, const Snapshot& after) {
    ApvtsSyncDelta delta;
    if (after.sequence.globalSwing != before.sequence.globalSwing) {
        delta.syncGlobalSwing = true;
        delta.globalSwing = static_cast<float> (after.sequence.globalSwing);
        delta.globalFromAudioCc = false;
        pendingAudioCcApvtsDelta.syncGlobalSwing = false;
    }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& bt = before.sequence.tracks[static_cast<size_t> (i)];
        const auto& at = after.sequence.tracks[static_cast<size_t> (i)];
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            const float bv = extractTrackHostParamValue (bt, p);
            const float av = extractTrackHostParamValue (at, p);
            const bool slotLayoutChanged = (p == 0) && (at.activeZones != bt.activeZones
                                                     || at.topMode != bt.topMode
                                                     || at.bottomMode != bt.bottomMode);
            if (trackParamChanged (p, av, bv) || slotLayoutChanged) {
                delta.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)] = true;
                delta.values[static_cast<size_t> (i)][static_cast<size_t> (p)] = av;
                delta.fromAudioCc[static_cast<size_t> (i)][static_cast<size_t> (p)] = false;
                pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)] = false;
            }
        }
    }
    return delta;
}

SliderRhythmMidiProcessor::ApvtsSyncDelta SliderRhythmMidiProcessor::captureFullApvtsDeltaLocked (const Snapshot& state) {
    ApvtsSyncDelta delta;
    delta.syncGlobalSwing = true;
    delta.globalSwing = static_cast<float> (state.sequence.globalSwing);
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& t = state.sequence.tracks[static_cast<size_t> (i)];
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            delta.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)] = true;
            delta.values[static_cast<size_t> (i)][static_cast<size_t> (p)] = extractTrackHostParamValue (t, p);
        }
    }
    return delta;
}

void SliderRhythmMidiProcessor::applyApvtsSyncDelta (const ApvtsSyncDelta& delta) {
    // Always called while holding apvtsNotifyMutex (outer) and WITHOUT holding messageMutex (inner),
    // ensuring strict transaction ordering across non-RT callers while never deadlocking re-entrant host callbacks.
    if (delta.syncGlobalSwing) {
        if (auto* gParam = apvts.getParameter (globalSwingParamId())) {
            float plainToWrite = 0.0f;
            bool shouldWrite = false;
            {
                std::lock_guard<std::mutex> lock (messageMutex);
                if (inFlightApvtsPending.syncGlobalSwing) {
                    inFlightApvtsPending.syncGlobalSwing = false;
                    bool stillValid = true;
                    if (delta.globalFromAudioCc) {
                        // Re-verify host epoch right before writing so stale CC never clobbers newer host automation.
                        if (audioGlobalSwingHostEpoch.load (std::memory_order_acquire) != delta.globalHostEpoch)
                            stillValid = false;
                    }
                    if (stillValid) {
                        plainToWrite = static_cast<float> (messageState.sequence.globalSwing);
                        const float expectedRaw = expectedApvtsRawValue (gParam, plainToWrite);
                        lastSnapshotGlobalSwing = expectedRaw;
                        if (delta.globalFromAudioCc) {
                            lastPluginWritebackGlobalRaw = expectedRaw;
                            hasPluginWritebackGlobalRaw = true;
                            globalSwingWriteback.store (packWriteback (opSeqTo32NonZero (delta.globalAudioOpSeq), expectedRaw),
                                                        std::memory_order_release);
                        } else {
                            hasPluginWritebackGlobalRaw = false;
                            globalSwingWriteback.store (0ull, std::memory_order_release);
                        }
                        shouldWrite = true;
                    }
                }
            }
            if (shouldWrite) {
                const float norm = gParam->convertTo0to1 (plainToWrite);
                if (std::abs (gParam->getValue() - norm) > 1e-6f)
                    gParam->setValueNotifyingHost (norm);
            }
        } else {
            std::lock_guard<std::mutex> lock (messageMutex);
            inFlightApvtsPending.syncGlobalSwing = false;
        }
    }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const size_t ti = static_cast<size_t> (i);
        const auto& dRow = delta.dirty[ti];
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            const size_t pi = static_cast<size_t> (p);
            if (! dRow[pi]) continue;
            auto* param = apvts.getParameter (paramId (i, kTrackParamSuffixes[pi]));
            float plainToWrite = 0.0f;
            bool shouldWrite = false;
            {
                std::lock_guard<std::mutex> lock (messageMutex);
                if (inFlightApvtsPending.dirty[ti][pi]) {
                    inFlightApvtsPending.dirty[ti][pi] = false;
                    bool stillValid = (param != nullptr);
                    if (stillValid && delta.fromAudioCc[ti][pi]) {
                        if (audioTrackHostEpoch[ti][pi].load (std::memory_order_acquire) != delta.hostEpoch[ti][pi])
                            stillValid = false;
                    }
                    if (stillValid) {
                        plainToWrite = extractTrackHostParamValue (messageState.sequence.tracks[ti], p);
                        const float expectedRaw = expectedApvtsRawValue (param, plainToWrite);
                        lastSnapshotHostValues[ti][pi] = expectedRaw;
                        if (delta.fromAudioCc[ti][pi]) {
                            lastPluginWritebackRaw[ti][pi] = expectedRaw;
                            hasPluginWritebackRaw[ti][pi] = true;
                            trackParamWriteback[ti][pi].store (
                                packWriteback (opSeqTo32NonZero (delta.audioOpSeq[ti][pi]), expectedRaw),
                                std::memory_order_release);
                        } else {
                            hasPluginWritebackRaw[ti][pi] = false;
                            trackParamWriteback[ti][pi].store (0ull, std::memory_order_release);
                        }
                        shouldWrite = true;
                    }
                }
            }
            if (shouldWrite) {
                const float norm = param->convertTo0to1 (plainToWrite);
                if (std::abs (param->getValue() - norm) > 1e-6f)
                    param->setValueNotifyingHost (norm);
            }
        }
    }
}

void SliderRhythmMidiProcessor::syncAudioCcToApvts() {
    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    if (apvtsTxDepth > 1u)
        return; // Re-entrant call inside an outer edit()/setStateInformation() host callback: leave outer tx intact.

    ApvtsSyncDelta delta;
    bool needSync = false;
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        syncApvtsToSnapshotLocked();
        if (hasPendingAudioCcApvtsDelta) {
            delta = pendingAudioCcApvtsDelta;
            pendingAudioCcApvtsDelta = {};
            hasPendingAudioCcApvtsDelta = false;
            markInFlightApvtsPendingLocked (delta);
            needSync = true;
        }
        pendingAudioCcSyncFlag.store (false, std::memory_order_release);
    }
    if (! needSync) return;

    applyApvtsSyncDelta (delta);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        if (syncApvtsToSnapshotLocked())
            publishFullStateLocked (false, true);
    }
}

bool SliderRhythmMidiProcessor::hasPendingHostOrAudioChanges() const noexcept {
    if (pendingAudioCcSyncFlag.load (std::memory_order_acquire)
        || audioToUiFifo.getNumReady() > 0
        || (audioRecSharedSlot.load (std::memory_order_acquire) & kDirtyBit) != 0u)
        return true;
    std::lock_guard<std::mutex> lock (messageMutex);
    if (! inFlightApvtsPending.syncGlobalSwing && globalSwingParam != nullptr
        && paramChanged (globalSwingParam->load (std::memory_order_relaxed), lastSnapshotGlobalSwing))
        return true;
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const size_t ti = static_cast<size_t> (i);
        const auto& prev = lastSnapshotHostValues[ti];
        const auto& inFlight = inFlightApvtsPending.dirty[ti];
        if (! inFlight[0]) {
            float curSlot = 0.0f;
            uint64_t obsSeq = 0ull;
            int resolvedSlot = messageState.sequence.tracks[ti].slot;
            bool hasNewerAudio = false;
            bool matchesAudioRaw = false;
            bool consistent = false;
            sampleAndResolveMessageHostSlotLocked (
                ti, curSlot, obsSeq, resolvedSlot, hasNewerAudio, matchesAudioRaw, consistent);
            if (! consistent || trackParamChanged (0, curSlot, prev[0]))
                return true;
            if (hasNewerAudio && resolvedSlot != messageState.sequence.tracks[ti].slot)
                return true;
        }
        for (int p = 1; p < kTrackHostParamCount; ++p) {
            if (! inFlight[static_cast<size_t> (p)]
                && trackParamChanged (p, loadRawTrackParam (i, p), prev[static_cast<size_t> (p)]))
                return true;
        }
    }
    return false;
}

bool SliderRhythmMidiProcessor::syncApvtsToSnapshotLocked() {
    bool anyChanged = false;
    if (! inFlightApvtsPending.syncGlobalSwing && globalSwingParam != nullptr) {
        const float vGlobal = globalSwingParam->load (std::memory_order_relaxed);
        if (paramChanged (vGlobal, lastSnapshotGlobalSwing)) {
            sliderseq::clearLegacyGrooves (messageState.sequence);
            messageState.sequence.globalSwing = std::clamp (static_cast<int> (std::lround (vGlobal)), -100, 100);
            lastSnapshotGlobalSwing = vGlobal;
            hasPluginWritebackGlobalRaw = false;
            pendingAudioCcApvtsDelta.syncGlobalSwing = false;
            anyChanged = true;
        }
    }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const size_t ti = static_cast<size_t> (i);
        const auto& ptrs = paramPtrs[ti];
        auto& prev = lastSnapshotHostValues[ti];
        const auto& inFlight = inFlightApvtsPending.dirty[ti];
        auto& pendingRow = pendingAudioCcApvtsDelta.dirty[ti];
        auto& wbFlags = hasPluginWritebackRaw[ti];
        auto& t = messageState.sequence.tracks[ti];

        if (! inFlight[0]) {
            float vSlot = 0.0f;
            uint64_t obsAudioSeq = 0ull;
            int nextSlot = t.slot;
            bool hasNewerAudio = false;
            bool matchesAudioRaw = false;
            bool isConsistent = false;
            sampleAndResolveMessageHostSlotLocked (
                ti, vSlot, obsAudioSeq, nextSlot, hasNewerAudio, matchesAudioRaw, isConsistent);
            const bool rawMoved = trackParamChanged (0, vSlot, prev[0]);

            if (hasNewerAudio || rawMoved) {
                const bool stillQuiescent = isConsistent
                    && audioHostSlotSeq[ti].load (std::memory_order_acquire) == obsAudioSeq
                    && ! trackParamChanged (0, ptrs.slot->load (std::memory_order_acquire), vSlot);
                if (stillQuiescent) {
                    lastSyncedAudioHostSlotSeq[ti] = obsAudioSeq;
                    if (rawMoved || nextSlot != t.slot) {
                        prev[0] = vSlot;
                        wbFlags[0] = false;
                        pendingRow[0] = false;
                    }
                    if (matchesAudioRaw) {
                        messageHostSlotCells[ti].clear();
                    } else {
                        HostSlotRecord rec;
                        rec.valid = true;
                        rec.hasRawValue = true;
                        rec.recordSeq = ++messageHostSlotRecordSeq[ti];
                        rec.baselineGen = messageSlotBaselineGen[ti];
                        rec.audioSlotSeq = obsAudioSeq;
                        rec.audioOpSeq = lastDrainedAudioOpSeq;
                        rec.resolvedSlot = nextSlot;
                        rec.rawValue = vSlot;
                        messageHostSlotCells[ti].publish (rec);
                    }
                }
                if (nextSlot != t.slot) {
                    sliderseq::applyTrackSlotValue (t, nextSlot);
                    anyChanged = true;
                }
            }
        }
        if (! inFlight[1]) {
            const float vMute = ptrs.mute->load (std::memory_order_relaxed);
            if (paramChanged (vMute, prev[1])) { t.muted = vMute >= 0.5f; prev[1] = vMute; wbFlags[1] = false; pendingRow[1] = false; anyChanged = true; }
        }
        if (! inFlight[2]) {
            const float vSolo = ptrs.solo->load (std::memory_order_relaxed);
            if (paramChanged (vSolo, prev[2])) { t.solo = vSolo >= 0.5f; prev[2] = vSolo; wbFlags[2] = false; pendingRow[2] = false; anyChanged = true; }
        }
        if (! inFlight[3]) {
            const float vVel = ptrs.velocity->load (std::memory_order_relaxed);
            if (paramChanged (vVel, prev[3])) { t.velocity = std::clamp (static_cast<int> (std::lround (vVel)), 1, 127); prev[3] = vVel; wbFlags[3] = false; pendingRow[3] = false; anyChanged = true; }
        }
        if (! inFlight[4]) {
            const float vRate = ptrs.rate->load (std::memory_order_relaxed);
            if (paramChanged (vRate, prev[4])) { t.rate = kRates[static_cast<size_t> (std::clamp (static_cast<int> (std::lround (vRate)), 0, 4))]; prev[4] = vRate; wbFlags[4] = false; pendingRow[4] = false; anyChanged = true; }
        }
        if (! inFlight[5]) {
            const float vGroove = ptrs.groove->load (std::memory_order_relaxed);
            if (paramChanged (vGroove, prev[5])) { t.legacyGroove = -1; t.groove = std::clamp (static_cast<int> (std::lround (vGroove)), 0, 100); prev[5] = vGroove; wbFlags[5] = false; pendingRow[5] = false; anyChanged = true; }
        }
        if (! inFlight[6]) {
            const float vMod = ptrs.modAmount->load (std::memory_order_relaxed);
            if (paramChanged (vMod, prev[6])) { t.modAmount = std::clamp (static_cast<int> (std::lround (vMod)), 0, 100); prev[6] = vMod; wbFlags[6] = false; pendingRow[6] = false; anyChanged = true; }
        }
        if (! inFlight[7]) {
            const float vLoop = ptrs.loopSteps->load (std::memory_order_relaxed);
            if (paramChanged (vLoop, prev[7])) { t.loopStepsOverride = std::clamp (static_cast<int> (std::lround (vLoop)), 0, 64); prev[7] = vLoop; wbFlags[7] = false; pendingRow[7] = false; anyChanged = true; }
        }
        if (! inFlight[8]) {
            const float vMacro = ptrs.macro->load (std::memory_order_relaxed);
            if (paramChanged (vMacro, prev[8])) { t.macroValue = std::clamp (static_cast<int> (std::lround (vMacro)), 0, 100); prev[8] = vMacro; wbFlags[8] = false; pendingRow[8] = false; anyChanged = true; }
        }
    }
    if (anyChanged) {
        recomputePendingAudioCcFlagLocked();
        version.fetch_add (1, std::memory_order_release);
    }
    return anyChanged;
}

void SliderRhythmMidiProcessor::pullHostParamsIntoAudio (juce::MidiBuffer& outMidi) noexcept {
    // Wait-free seqlock verification: never observe half-written APVTS parameters or a newer bulk transaction
    // whose matching snapshot hasn't been consumed by syncFromUi() yet (prevents torn note+velocity on preset switch).
    const uint64_t seqBefore = apvtsWriteSeq.load (std::memory_order_acquire);
    if ((seqBefore & 1ull) != 0ull)
        return;
    if (audioState.seq < publishedBulkSeq.load (std::memory_order_acquire))
        return;

    // Acquire any message-thread hysteresis records BEFORE loading APVTS slot floats so row[0] can never predate msgRec.
    std::array<HostSlotRecord, sliderseq::maxTracks> msgSlotRecs {};
    for (size_t ti = 0; ti < sliderseq::maxTracks; ++ti)
        msgSlotRecs[ti] = messageHostSlotCells[ti].peekLatest();

    const float vGlobal = globalSwingParam != nullptr ? globalSwingParam->load (std::memory_order_relaxed) : lastHostGlobalSwing;
    std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> vals {};
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& ptrs = paramPtrs[static_cast<size_t> (i)];
        auto& row = vals[static_cast<size_t> (i)];
        row[0] = ptrs.slot->load (std::memory_order_acquire);
        row[1] = ptrs.mute->load (std::memory_order_relaxed);
        row[2] = ptrs.solo->load (std::memory_order_relaxed);
        row[3] = ptrs.velocity->load (std::memory_order_relaxed);
        row[4] = ptrs.rate->load (std::memory_order_relaxed);
        row[5] = ptrs.groove->load (std::memory_order_relaxed);
        row[6] = ptrs.modAmount->load (std::memory_order_relaxed);
        row[7] = ptrs.loopSteps->load (std::memory_order_relaxed);
        row[8] = ptrs.macro->load (std::memory_order_relaxed);
    }

    std::atomic_thread_fence (std::memory_order_acquire);
    if (apvtsWriteSeq.load (std::memory_order_acquire) != seqBefore)
        return;

    RoutingSnapshot before {};
    bool capturedBefore = false;
    bool routingChanged = false;
    bool anyChanged = false;

    if (globalSwingParam != nullptr && paramChanged (vGlobal, lastHostGlobalSwing)) {
        uint32_t wbSeq = 0u;
        float wbRaw = 0.0f;
        unpackWriteback (globalSwingWriteback.load (std::memory_order_acquire), wbSeq, wbRaw);
        lastHostGlobalSwing = vGlobal;
        if (wbSeq != 0u && wbSeq != lastConsumedGlobalWbSeq && ! paramChanged (vGlobal, wbRaw)) {
            // Our own plugin CC writeback landed: confirm without bumping host epoch or reverting newer CC.
            lastConsumedGlobalWbSeq = wbSeq;
        } else {
            if (wbSeq != 0u)
                lastConsumedGlobalWbSeq = wbSeq;
            const int targetGlobal = std::clamp (static_cast<int> (std::lround (vGlobal)), -100, 100);
            if (targetGlobal != audioState.render.globalSwing) {
                sliderseq::clearLegacyGrooves (audioState.render);
                audioState.render.globalSwing = targetGlobal;
                audioOverlay.globalSwingDirty = false;
                audioGlobalSwingHostEpoch.fetch_add (1u, std::memory_order_release);
                anyChanged = true;
            }
        }
    }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const size_t ti = static_cast<size_t> (i);
        auto& prev = lastHostParamValues[ti];
        auto& t = audioState.render.tracks[ti];
        auto& ov = audioOverlay.tracks[ti];
        const auto& row = vals[ti];

        for (int p = 0; p < kTrackHostParamCount; ++p) {
            const size_t pi = static_cast<size_t> (p);
            if (p == 0) {
                const bool rawChanged = trackParamChanged (0, row[0], prev[0]);
                const uint64_t curSlotSeq = audioHostSlotSeq[ti].load (std::memory_order_relaxed);
                const auto& msgRec = msgSlotRecs[ti];
                const bool hasValidMsg = msgRec.valid
                    && msgRec.recordSeq > lastRetiredMsgSlotRecordSeq[ti]
                    && msgRec.baselineGen == audioState.slotBaselineGen[ti]
                    && msgRec.audioSlotSeq == curSlotSeq
                    && msgRec.audioOpSeq >= lastTrackAudioCcOpSeq[ti][0];
                const int clampedMsgSlot = hasValidMsg
                    ? sliderseq::clampTrackSlot (msgRec.resolvedSlot, t.activeZones, t.bottomMode, t.topMode)
                    : t.slot;

                if (! rawChanged && (! hasValidMsg || clampedMsgSlot == t.slot)) {
                    if (hasValidMsg)
                        lastRetiredMsgSlotRecordSeq[ti] = msgRec.recordSeq;
                    continue;
                }

                prev[0] = row[0];
                if (rawChanged) {
                    uint32_t wbSeq = 0u;
                    float wbRaw = 0.0f;
                    unpackWriteback (trackParamWriteback[ti][0].load (std::memory_order_acquire), wbSeq, wbRaw);
                    if (wbSeq != 0u && wbSeq != lastConsumedTrackWbSeq[ti][0] && ! trackParamChanged (0, row[0], wbRaw)) {
                        // Our own CC writeback landed: do NOT bump host epoch and do NOT revert a newer audio CC!
                        lastConsumedTrackWbSeq[ti][0] = wbSeq;
                        continue;
                    }
                    if (wbSeq != 0u)
                        lastConsumedTrackWbSeq[ti][0] = wbSeq;
                }

                int nextSlot = t.slot;
                if (hasValidMsg && ! trackParamChanged (0, row[0], msgRec.rawValue)) {
                    nextSlot = clampedMsgSlot;
                } else {
                    const int baseSlot = hasValidMsg ? clampedMsgSlot : t.slot;
                    nextSlot = sliderseq::normalizedToTrackSlotWithHysteresis (
                        row[0], baseSlot, t.activeZones, t.bottomMode, t.topMode);
                }

                if (msgRec.valid && msgRec.recordSeq > lastRetiredMsgSlotRecordSeq[ti])
                    lastRetiredMsgSlotRecordSeq[ti] = msgRec.recordSeq;

                const uint64_t nextSlotSeq = curSlotSeq + 1ull;
                ov.dirtyMask &= ~1u;
                audioTrackHostEpoch[ti][0].fetch_add (1u, std::memory_order_release);
                HostSlotRecord audioRec;
                audioRec.valid = true;
                audioRec.hasRawValue = true;
                audioRec.recordSeq = nextSlotSeq;
                audioRec.baselineGen = audioState.slotBaselineGen[ti];
                audioRec.audioSlotSeq = nextSlotSeq;
                audioRec.resolvedSlot = nextSlot;
                audioRec.rawValue = row[0];
                audioHostSlotCells[ti].publish (audioRec);
                audioHostSlotSeq[ti].store (nextSlotSeq, std::memory_order_release);

                if (nextSlot == t.slot)
                    continue;
                if (! capturedBefore) { before = captureRoutingSnapshot (audioState.render); capturedBefore = true; }
                routingChanged = true;
                anyChanged = true;
                sliderseq::applyTrackSlotValue (t, nextSlot);
                continue;
            }

            if (! trackParamChanged (p, row[pi], prev[pi])) continue;
            prev[pi] = row[pi];

            uint32_t wbSeq = 0u;
            float wbRaw = 0.0f;
            unpackWriteback (trackParamWriteback[ti][pi].load (std::memory_order_acquire), wbSeq, wbRaw);
            if (wbSeq != 0u && wbSeq != lastConsumedTrackWbSeq[ti][pi] && ! trackParamChanged (p, row[pi], wbRaw)) {
                // Our own CC writeback landed: do NOT bump host epoch and do NOT revert a newer audio CC!
                lastConsumedTrackWbSeq[ti][pi] = wbSeq;
                continue;
            }
            if (wbSeq != 0u)
                lastConsumedTrackWbSeq[ti][pi] = wbSeq;

            const float currentAudioPlain = extractTrackHostParamValue (t, p);
            const float incomingPlain = (p == 1 || p == 2) ? (row[pi] >= 0.5f ? 1.0f : 0.0f) : std::round (row[pi]);
            if (! trackParamChanged (p, incomingPlain, currentAudioPlain))
                continue;

            if (p <= 2) {
                if (! capturedBefore) { before = captureRoutingSnapshot (audioState.render); capturedBefore = true; }
                routingChanged = true;
            }
            anyChanged = true;
            ov.dirtyMask &= ~(1u << static_cast<unsigned> (p));
            audioTrackHostEpoch[ti][pi].fetch_add (1u, std::memory_order_release);
            switch (p) {
                case 0: sliderseq::applyTrackSlotValue (t, static_cast<int> (std::lround (row[0]))); break;
                case 1: t.muted = row[1] >= 0.5f; break;
                case 2: t.solo = row[2] >= 0.5f; break;
                case 3: t.velocity = std::clamp (static_cast<int> (std::lround (row[3])), 1, 127); break;
                case 4: t.rate = kRates[static_cast<size_t> (std::clamp (static_cast<int> (std::lround (row[4])), 0, 4))]; break;
                case 5: t.legacyGroove = -1; t.groove = std::clamp (static_cast<int> (std::lround (row[5])), 0, 100); break;
                case 6: t.modAmount = std::clamp (static_cast<int> (std::lround (row[6])), 0, 100); break;
                case 7: t.loopStepsOverride = std::clamp (static_cast<int> (std::lround (row[7])), 0, 64); break;
                case 8: t.macroValue = std::clamp (static_cast<int> (std::lround (row[8])), 0, 100); break;
            }
        }
    }

    if (routingChanged)
        flushRemovedOrChangedTracks (before, audioState.render, 0, outMidi);
    if (anyChanged)
        version.fetch_add (1, std::memory_order_release);
}

void SliderRhythmMidiProcessor::publishFullStateLocked (bool bindingsTouched, bool markBulkRequired) {
    ++messageSeq;
    float baselineGlobal = lastSnapshotGlobalSwing;
    if (inFlightApvtsPending.syncGlobalSwing) {
        if (auto* gParam = apvts.getParameter (globalSwingParamId()))
            baselineGlobal = expectedApvtsRawValue (gParam, static_cast<float> (messageState.sequence.globalSwing));
    }
    auto baselineParams = lastSnapshotHostValues;
    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& tr = messageState.sequence.tracks[static_cast<size_t> (i)];
        for (int p = 0; p < kTrackHostParamCount; ++p) {
            if (! inFlightApvtsPending.dirty[static_cast<size_t> (i)][static_cast<size_t> (p)]) continue;
            if (auto* param = apvts.getParameter (paramId (i, kTrackParamSuffixes[static_cast<size_t> (p)])))
                baselineParams[static_cast<size_t> (i)][static_cast<size_t> (p)] =
                    expectedApvtsRawValue (param, extractTrackHostParamValue (tr, p));
        }
    }
    fullSyncSlots[static_cast<size_t> (writerSyncSlot)] = makeAudioState (
        messageState, messageSeq, lastDrainedAudioOpSeq, messageRestoreGen, bindingsTouched,
        baselineGlobal, baselineParams, messageSlotBaselineGen, lastSyncedAudioHostSlotSeq);
    const uint32_t prev = sharedSyncSlot.exchange (static_cast<uint32_t> (writerSyncSlot) | kDirtyBit,
                                                   std::memory_order_acq_rel);
    writerSyncSlot = static_cast<int> (prev & 3u);
    if (markBulkRequired)
        publishedBulkSeq.store (messageSeq, std::memory_order_release);
    version.fetch_add (1, std::memory_order_release);
}

void SliderRhythmMidiProcessor::recordOpInAudioOverlay (const StateOp& op, const BindingArray* prevBindings) noexcept {
    audioOverlay.baseUiSeq = audioState.seq;
    audioOverlay.audioOpSeq = op.seq;
    audioOverlay.restoreGen = audioState.restoreGen;
    const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
    const auto& tr = audioState.render.tracks[static_cast<size_t> (t)];
    auto& ov = audioOverlay.tracks[static_cast<size_t> (t)];

    switch (op.kind) {
        case OpKind::setGlobalSwing:
            audioOverlay.globalSwingDirty = true;
            audioOverlay.globalSwing = audioState.render.globalSwing;
            audioOverlay.globalSwingObservedHostVal = op.audioObservedHostVal;
            audioOverlay.globalSwingHostEpoch = op.audioHostEpoch;
            audioOverlay.globalSwingOpSeq = op.seq;
            break;
        case OpKind::setSlot:
            ov.dirtyMask |= AudioRecoveryOverlay::bitSlot;
            ov.slot = tr.slot;
            ov.lastPatternSlot = tr.lastPatternSlot;
            ov.hostObservedVals[0] = op.audioObservedHostVal;
            ov.hostEpochs[0] = op.audioHostEpoch;
            ov.hostOpSeqs[0] = op.seq;
            break;
        case OpKind::setMuted:
            ov.dirtyMask |= AudioRecoveryOverlay::bitMuted;
            ov.muted = tr.muted;
            ov.hostObservedVals[1] = op.audioObservedHostVal;
            ov.hostEpochs[1] = op.audioHostEpoch;
            ov.hostOpSeqs[1] = op.seq;
            break;
        case OpKind::setSolo:
            ov.dirtyMask |= AudioRecoveryOverlay::bitSolo;
            ov.solo = tr.solo;
            ov.hostObservedVals[2] = op.audioObservedHostVal;
            ov.hostEpochs[2] = op.audioHostEpoch;
            ov.hostOpSeqs[2] = op.seq;
            break;
        case OpKind::setVelocity:
            ov.dirtyMask |= AudioRecoveryOverlay::bitVelocity;
            ov.velocity = tr.velocity;
            ov.hostObservedVals[3] = op.audioObservedHostVal;
            ov.hostEpochs[3] = op.audioHostEpoch;
            ov.hostOpSeqs[3] = op.seq;
            break;
        case OpKind::setRate:
            ov.dirtyMask |= AudioRecoveryOverlay::bitRate;
            ov.rate = tr.rate;
            ov.hostObservedVals[4] = op.audioObservedHostVal;
            ov.hostEpochs[4] = op.audioHostEpoch;
            ov.hostOpSeqs[4] = op.seq;
            break;
        case OpKind::setGroove:
            ov.dirtyMask |= AudioRecoveryOverlay::bitGroove;
            ov.groove = tr.groove;
            ov.hostObservedVals[5] = op.audioObservedHostVal;
            ov.hostEpochs[5] = op.audioHostEpoch;
            ov.hostOpSeqs[5] = op.seq;
            break;
        case OpKind::setModAmount:
            ov.dirtyMask |= AudioRecoveryOverlay::bitModAmount;
            ov.modAmount = tr.modAmount;
            ov.hostObservedVals[6] = op.audioObservedHostVal;
            ov.hostEpochs[6] = op.audioHostEpoch;
            ov.hostOpSeqs[6] = op.seq;
            break;
        case OpKind::setLoopStepsOverride:
            ov.dirtyMask |= AudioRecoveryOverlay::bitLoopSteps;
            ov.loopStepsOverride = tr.loopStepsOverride;
            ov.hostObservedVals[7] = op.audioObservedHostVal;
            ov.hostEpochs[7] = op.audioHostEpoch;
            ov.hostOpSeqs[7] = op.seq;
            break;
        case OpKind::setMacroValue:
            ov.dirtyMask |= AudioRecoveryOverlay::bitMacroValue;
            ov.macroValue = tr.macroValue;
            ov.hostObservedVals[8] = op.audioObservedHostVal;
            ov.hostEpochs[8] = op.audioHostEpoch;
            ov.hostOpSeqs[8] = op.seq;
            break;
        case OpKind::setModShape:
            ov.dirtyMask |= AudioRecoveryOverlay::bitModShape;
            ov.modShape = tr.modShape;
            break;
        case OpKind::setMidiNote:
            ov.dirtyMask |= AudioRecoveryOverlay::bitMidiNote;
            ov.midiNote = tr.midiNote;
            break;
        case OpKind::setMidiChannel:
            ov.dirtyMask |= AudioRecoveryOverlay::bitMidiChannel;
            ov.midiChannel = tr.midiChannel;
            break;
        case OpKind::setPatternLength:
        case OpKind::resizePattern: {
            const int s = std::clamp (op.slotIndex, 0, sliderseq::slotsPerTrack - 1);
            const auto& pat = tr.patterns[static_cast<size_t> (s)];
            ov.patternDirtyMask |= static_cast<uint16_t> (1u << static_cast<unsigned> (s));
            ov.patternGrid[static_cast<size_t> (s)] = pat.grid;
            ov.patternLength[static_cast<size_t> (s)] = pat.length;
            ov.patternOpSeq[static_cast<size_t> (s)] = op.seq;
            break;
        }
        case OpKind::setBinding: {
            const int ctrl = std::clamp (op.slotIndex, 0, controlCount - 1);
            if (prevBindings != nullptr) {
                for (int ot = 0; ot < sliderseq::maxTracks; ++ot) {
                    for (int oc = 0; oc < controlCount; ++oc) {
                        if (ot == t && oc == ctrl) continue;
                        const auto& was = (*prevBindings)[static_cast<size_t> (ot)][static_cast<size_t> (oc)];
                        const auto& now = audioState.bindings[static_cast<size_t> (ot)][static_cast<size_t> (oc)];
                        if (was.cc != now.cc) {
                            auto& oov = audioOverlay.tracks[static_cast<size_t> (ot)];
                            oov.bindingDirty[static_cast<size_t> (oc)] = true;
                            oov.bindings[static_cast<size_t> (oc)] = now;
                            oov.bindingOpSeq[static_cast<size_t> (oc)] = op.seq;
                        }
                    }
                }
            }
            ov.bindingDirty[static_cast<size_t> (ctrl)] = true;
            ov.bindings[static_cast<size_t> (ctrl)] = audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (ctrl)];
            ov.bindingOpSeq[static_cast<size_t> (ctrl)] = op.seq;
            break;
        }
        default:
            break;
    }
}

void SliderRhythmMidiProcessor::clearSupersededOverlayField (const StateOp& op) noexcept {
    const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
    auto& ov = audioOverlay.tracks[static_cast<size_t> (t)];
    const int s = std::clamp (op.slotIndex, 0, sliderseq::slotsPerTrack - 1);
    switch (op.kind) {
        case OpKind::setGlobalSwing: audioOverlay.globalSwingDirty = false; break;
        case OpKind::setSlot:
        case OpKind::setActiveZones:
        case OpKind::setTopMode:
        case OpKind::setBottomMode: ov.dirtyMask &= ~AudioRecoveryOverlay::bitSlot; break;
        case OpKind::setMuted: ov.dirtyMask &= ~AudioRecoveryOverlay::bitMuted; break;
        case OpKind::setSolo: ov.dirtyMask &= ~AudioRecoveryOverlay::bitSolo; break;
        case OpKind::setExclusiveSolo:
            for (auto& tov : audioOverlay.tracks) tov.dirtyMask &= ~AudioRecoveryOverlay::bitSolo;
            ov.dirtyMask &= ~AudioRecoveryOverlay::bitMuted;
            break;
        case OpKind::setVelocity: ov.dirtyMask &= ~AudioRecoveryOverlay::bitVelocity; break;
        case OpKind::setRate: ov.dirtyMask &= ~AudioRecoveryOverlay::bitRate; break;
        case OpKind::setGroove: ov.dirtyMask &= ~AudioRecoveryOverlay::bitGroove; break;
        case OpKind::setModAmount: ov.dirtyMask &= ~AudioRecoveryOverlay::bitModAmount; break;
        case OpKind::setLoopStepsOverride: ov.dirtyMask &= ~AudioRecoveryOverlay::bitLoopSteps; break;
        case OpKind::setMacroValue: ov.dirtyMask &= ~AudioRecoveryOverlay::bitMacroValue; break;
        case OpKind::setModShape: ov.dirtyMask &= ~AudioRecoveryOverlay::bitModShape; break;
        case OpKind::setMidiNote: ov.dirtyMask &= ~AudioRecoveryOverlay::bitMidiNote; break;
        case OpKind::setMidiChannel: ov.dirtyMask &= ~AudioRecoveryOverlay::bitMidiChannel; break;
        case OpKind::setPatternLength:
        case OpKind::resizePattern:
        case OpKind::setPattern:
            ov.patternDirtyMask &= static_cast<uint16_t> (~(1u << static_cast<unsigned> (s)));
            break;
        case OpKind::setBinding: {
            const int ctrl = std::clamp (op.slotIndex, 0, controlCount - 1);
            ov.bindingDirty[static_cast<size_t> (ctrl)] = false;
            audioBindingOpSeq[static_cast<size_t> (t)][static_cast<size_t> (ctrl)] = 0;
            audioToggleLastHigh[static_cast<size_t> (t)][static_cast<size_t> (ctrl)] = false;
            break;
        }
        default: break;
    }
}

void SliderRhythmMidiProcessor::publishAudioRecoverySlot() noexcept {
    auto& slot = audioRecoverySlots[static_cast<size_t> (audioRecWriterSlot)];
    slot = audioOverlay;
    slot.audioOpSeq = audioOpSeq;
    slot.restoreGen = audioState.restoreGen;
    const uint32_t prev = audioRecSharedSlot.exchange (static_cast<uint32_t> (audioRecWriterSlot) | kDirtyBit,
                                                       std::memory_order_acq_rel);
    audioRecWriterSlot = static_cast<int> (prev & 3u);
}

void SliderRhythmMidiProcessor::pushAudioToUiOp (StateOp op, const BindingArray* prevBindings) noexcept {
    op.seq = ++audioOpSeq;
    op.baseUiSeq = audioState.seq;
    if (op.kind == OpKind::setGlobalSwing) {
        op.hasAudioObservedHostVal = true;
        op.audioObservedHostVal = lastHostGlobalSwing;
        op.audioHostEpoch = audioGlobalSwingHostEpoch.load (std::memory_order_relaxed);
        lastGlobalAudioCcOpSeq = op.seq;
    } else {
        const int pIdx = hostParamIndexForOp (op.kind);
        if (pIdx >= 0) {
            const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
            op.hasAudioObservedHostVal = true;
            op.audioObservedHostVal = lastHostParamValues[static_cast<size_t> (t)][static_cast<size_t> (pIdx)];
            op.audioHostEpoch = audioTrackHostEpoch[static_cast<size_t> (t)][static_cast<size_t> (pIdx)].load (std::memory_order_relaxed);
            lastTrackAudioCcOpSeq[static_cast<size_t> (t)][static_cast<size_t> (pIdx)] = op.seq;
        } else if (op.kind == OpKind::setBinding) {
            const int t = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
            const int ctrl = std::clamp (op.slotIndex, 0, controlCount - 1);
            audioBindingOpSeq[static_cast<size_t> (t)][static_cast<size_t> (ctrl)] = op.seq;
        }
    }

    recordOpInAudioOverlay (op, prevBindings);

    int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
    audioToUiFifo.prepareToWrite (1, start1, size1, start2, size2);
    if (size1 > 0) {
        audioToUiOps[static_cast<size_t> (start1)] = op;
        audioToUiFifo.finishedWrite (1);
    } else if (size2 > 0) {
        audioToUiOps[static_cast<size_t> (start2)] = op;
        audioToUiFifo.finishedWrite (1);
    } else {
        publishAudioRecoverySlot();
    }
    version.fetch_add (1, std::memory_order_release);
}

void SliderRhythmMidiProcessor::rebuildControlLookupMasks() noexcept {
    boundCcMask.fill (0u);
    boundNoteMask.fill (0u);
    const int count = std::clamp (audioState.render.trackCount, 0, sliderseq::maxTracks);
    for (int t = 0; t < count; ++t) {
        for (int ctrl = 0; ctrl < controlCount; ++ctrl) {
            const auto& b = audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (ctrl)];
            if (b.cc < 0 || b.cc >= 128) continue;
            if (b.kind == BindingKind::cc) boundCcMask[static_cast<size_t> (b.cc)] = 1u;
            else boundNoteMask[static_cast<size_t> (b.cc)] = 1u;
        }
    }
}

bool SliderRhythmMidiProcessor::isPotentialControlMessage (const uint8_t* data, int numBytes) const noexcept {
    if (numBytes != 3 || data == nullptr) return false;
    const uint8_t status = data[0] & 0xf0u;
    const uint8_t d1 = data[1] & 0x7fu;
    const size_t key = voiceKey (static_cast<int> ((data[0] & 0x0fu) + 1), d1);
    if (status == 0xb0u)
        return heldCcControlTrack[key] != 0u || learnTarget.load (std::memory_order_relaxed) >= 0 || boundCcMask[d1] != 0u;
    if (status == 0x90u || status == 0x80u) {
        if (status == 0x90u && (notePickerCaptureState.load (std::memory_order_relaxed) & kCaptureArmedBit) != 0u) return true;
        if (suppressedNotePickerReleases[key] > 0u) return true;
        if (heldNoteControlTrack[key] != 0u) return true;
        if (noteLearnEnabled.load (std::memory_order_relaxed) && learnTarget.load (std::memory_order_relaxed) >= 0)
            return true;
        if (! padControlEnabled.load (std::memory_order_relaxed)) return false;
        return boundNoteMask[d1] != 0u;
    }
    return false;
}

std::shared_ptr<const SliderRhythmMidiProcessor::Snapshot> SliderRhythmMidiProcessor::snapshot() {
    std::lock_guard<std::mutex> lock (messageMutex);
    // Capture version BEFORE draining audioToUiFifo so any op pushed after the drain advances version past snapVer.
    uint64_t snapVer = version.load (std::memory_order_acquire);
    drainAudioToUiLocked();
    if (syncApvtsToSnapshotLocked())
        ++snapVer;
    auto out = std::make_shared<Snapshot> (messageState);
    out->snapshotVersion = snapVer;
    return out;
}

void SliderRhythmMidiProcessor::edit (const std::function<void (Snapshot&)>& change) {
    ApvtsSyncDelta apvtsDelta;
    bool notifyNonParam = false;
    bool slotFormatChanged = false;
    {
        ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
        {
            std::lock_guard<std::mutex> lock (messageMutex);
            drainAudioToUiLocked();
            syncApvtsToSnapshotLocked();
            const Snapshot before = messageState;
            const bool prevRecorded = messageState.playRecordedMidi;
            const auto prevMode = messageState.playbackMode;
            change (messageState);
            const bool swingChanged = messageState.sequence.globalSwing != before.sequence.globalSwing
                                   || messageState.sequence.swingGrid != before.sequence.swingGrid;
            for (size_t i = 0; i < messageState.sequence.tracks.size(); ++i) {
                auto& track = messageState.sequence.tracks[i];
                const auto& previous = before.sequence.tracks[i];
                // An explicit metadata restore (e.g. Undo) takes precedence over adopting current swing.
                if ((swingChanged || track.groove != previous.groove)
                    && track.legacyGroove == previous.legacyGroove)
                    track.legacyGroove = -1;
                if (track.activeZones != previous.activeZones
                    || track.topMode != previous.topMode
                    || track.bottomMode != previous.bottomMode)
                    slotFormatChanged = true;
                if (track.slot != previous.slot
                    || track.activeZones != previous.activeZones
                    || track.topMode != previous.topMode
                    || track.bottomMode != previous.bottomMode)
                    bumpMessageSlotBaselineLocked (i);
            }
            if (messageState.playRecordedMidi != prevRecorded && messageState.playbackMode == prevMode)
                messageState.playbackMode = messageState.playRecordedMidi ? sliderseq::PlaybackMode::thru : sliderseq::PlaybackMode::gen;
            else
                messageState.playRecordedMidi = (messageState.playbackMode == sliderseq::PlaybackMode::thru);
            updateSlotFormatConfigsLocked();
            apvtsDelta = captureDirtyApvtsDeltaLocked (before, messageState);
            mergePendingAudioCcIntoDeltaLocked (apvtsDelta);
            markInFlightApvtsPendingLocked (apvtsDelta);
            const bool bindingsChanged = ! bindingsEqual (before.bindings, messageState.bindings);
            publishFullStateLocked (bindingsChanged, true);
            if (bindingsChanged)
                lastBindingEditSeq = messageSeq;
            notifyNonParam = true;
        }
        applyApvtsSyncDelta (apvtsDelta);
        {
            std::lock_guard<std::mutex> lock (messageMutex);
            drainAudioToUiLocked();
            if (syncApvtsToSnapshotLocked())
                publishFullStateLocked (false, true);
        }
    }
    if (notifyNonParam) {
        if (slotFormatChanged)
            updateHostDisplay (ChangeDetails().withParameterInfoChanged (true).withNonParameterStateChanged (true));
        else
            notifyHostNonParameterChange();
    }
}

void SliderRhythmMidiProcessor::applyUiOp (StateOp op) {
    int newTrackCount = -1;
    const int pIdx = hostParamIndexForOp (op.kind);
    const bool isNonParamEdit = (pIdx < 0 && op.kind != OpKind::setGlobalSwing);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        syncApvtsToSnapshotLocked();
        applyOpToSnapshot (op, messageState);
        if (op.kind == OpKind::setActiveZones || op.kind == OpKind::setTopMode || op.kind == OpKind::setBottomMode)
            updateSlotFormatConfigsLocked();

        const int tIdx = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
        if (op.kind == OpKind::setSlot || op.kind == OpKind::setActiveZones
            || op.kind == OpKind::setTopMode || op.kind == OpKind::setBottomMode) {
            bumpMessageSlotBaselineLocked (static_cast<size_t> (tIdx));
            op.slotBaselineGen = messageSlotBaselineGen[static_cast<size_t> (tIdx)];
        }
        // Update expected host baseline BEFORE deciding FIFO vs full snapshot so a folded snapshot never lags a tick behind!
        if (op.syncHostBaseline) {
            if (op.kind == OpKind::setGlobalSwing) {
                lastSnapshotGlobalSwing = op.hostBaselineValue;
                hasPluginWritebackGlobalRaw = false;
                inFlightApvtsPending.syncGlobalSwing = false;
            } else if (pIdx >= 0) {
                lastSnapshotHostValues[static_cast<size_t> (tIdx)][static_cast<size_t> (pIdx)] = op.hostBaselineValue;
                hasPluginWritebackRaw[static_cast<size_t> (tIdx)][static_cast<size_t> (pIdx)] = false;
                inFlightApvtsPending.dirty[static_cast<size_t> (tIdx)][static_cast<size_t> (pIdx)] = false;
            }
        }

        switch (op.kind) {
            case OpKind::setGlobalSwing: pendingAudioCcApvtsDelta.syncGlobalSwing = false; break;
            case OpKind::setSlot:
            case OpKind::setActiveZones:
            case OpKind::setTopMode:
            case OpKind::setBottomMode: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][0] = false; break;
            case OpKind::setMuted: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][1] = false; break;
            case OpKind::setSolo: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][2] = false; break;
            case OpKind::setExclusiveSolo:
                for (int i = 0; i < sliderseq::maxTracks; ++i) pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (i)][2] = false;
                pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][1] = false;
                break;
            case OpKind::setVelocity: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][3] = false; break;
            case OpKind::setRate: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][4] = false; break;
            case OpKind::setGroove: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][5] = false; break;
            case OpKind::setModAmount: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][6] = false; break;
            case OpKind::setLoopStepsOverride: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][7] = false; break;
            case OpKind::setMacroValue: pendingAudioCcApvtsDelta.dirty[static_cast<size_t> (tIdx)][8] = false; break;
            default: break;
        }
        recomputePendingAudioCcFlagLocked();
        if (op.kind == OpKind::setTrackCount)
            newTrackCount = messageState.sequence.trackCount;

        if ((sharedSyncSlot.load (std::memory_order_acquire) & kDirtyBit) != 0u) {
            publishFullStateLocked (op.kind == OpKind::setBinding, op.syncHostBaseline);
        } else {
            op.seq = ++messageSeq;
            int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
            uiToAudioFifo.prepareToWrite (1, start1, size1, start2, size2);
            if (size1 > 0) {
                uiToAudioOps[static_cast<size_t> (start1)] = op;
                uiToAudioFifo.finishedWrite (1);
                version.fetch_add (1, std::memory_order_release);
            } else if (size2 > 0) {
                uiToAudioOps[static_cast<size_t> (start2)] = op;
                uiToAudioFifo.finishedWrite (1);
                version.fetch_add (1, std::memory_order_release);
            } else {
                publishFullStateLocked (op.kind == OpKind::setBinding, op.syncHostBaseline);
            }
        }
        if (op.kind == OpKind::setBinding)
            lastBindingEditSeq = messageSeq;
    }
    if (newTrackCount > 0) {
        const int armed = learnTarget.load (std::memory_order_acquire);
        if (armed >= 0 && (armed / controlCount) >= newTrackCount)
            cancelMidiLearn();
    }
    if (isNonParamEdit)
        notifyHostNonParameterChange();
}

void SliderRhythmMidiProcessor::armMidiLearn (int track, Control control) {
    if (track < 0 || track >= sliderseq::maxTracks) return;
    // Enforce strict mutual exclusion with Note Picker LISTEN capture.
    cancelNotePickerCapture();
    learnTarget.store (track * controlCount + static_cast<int> (control), std::memory_order_release);
}

bool SliderRhythmMidiProcessor::canEmitNoteOnInBlock (size_t criticalAndNoteCount) const noexcept {
    if (wrapperType != wrapperType_VST3) return true;
    const size_t reserve = 48 + activeGeneratedNoteCount + activeDownstreamThruCount
                         + (auditionVoice.active ? 1u : 0u) + pendingNoteOffTotal + pendingReleaseCount;
    return (criticalAndNoteCount + reserve) < kVst3SafeEventBudget;
}

bool SliderRhythmMidiProcessor::wasOnsetCommitted (const sliderseq::OnsetEvent& ev) const noexcept {
    const int t = std::clamp (ev.trackIndex, 0, sliderseq::maxTracks - 1);
    const int64_t nomQ16 = static_cast<int64_t> (std::llround (ev.nominalTick * 16.0));
    const auto& ring = committedOnsets[static_cast<size_t> (t)];
    for (const auto& k : ring) {
        if (k.transportGen == transportGeneration && k.nominalTickQ16 == nomQ16 && k.subIndex == ev.subIndex)
            return true;
    }
    return false;
}

void SliderRhythmMidiProcessor::recordCommittedOnset (const sliderseq::OnsetEvent& ev) noexcept {
    const int t = std::clamp (ev.trackIndex, 0, sliderseq::maxTracks - 1);
    const size_t ti = static_cast<size_t> (t);
    auto& cursor = committedWriteCursor[ti];
    committedOnsets[ti][cursor] = {
        transportGeneration,
        static_cast<int64_t> (std::llround (ev.nominalTick * 16.0)),
        ev.subIndex
    };
    cursor = (cursor + 1) % committedOnsets[ti].size();
}

void SliderRhythmMidiProcessor::flushTrackNotes (int trackIndex, int samplePos, juce::MidiBuffer& outMidi) noexcept {
    for (auto& active : activeNotes) {
        if (! active.active || active.trackIndex != trackIndex) continue;
        const size_t idx = voiceKey (active.channel, active.note);
        addNoteOffRaw (outMidi, active.channel, active.note, samplePos);
        if (voiceOwner[idx] == VoiceOwner::generated)
            voiceOwner[idx] = VoiceOwner::none;
        active.active = false;
        if (activeGeneratedNoteCount > 0) --activeGeneratedNoteCount;
    }
}

void SliderRhythmMidiProcessor::flushAllActiveNotes (int samplePos, juce::MidiBuffer& outMidi) noexcept {
    if (activeGeneratedNoteCount == 0) return;
    for (auto& active : activeNotes) {
        if (! active.active) continue;
        const size_t idx = voiceKey (active.channel, active.note);
        addNoteOffRaw (outMidi, active.channel, active.note, samplePos);
        if (voiceOwner[idx] == VoiceOwner::generated)
            voiceOwner[idx] = VoiceOwner::none;
        active.active = false;
    }
    activeGeneratedNoteCount = 0;
}

void SliderRhythmMidiProcessor::flushAllPassedThruNotes (int samplePos, juce::MidiBuffer& outMidi,
                                                         bool trackSuppressedReleases) noexcept {
    if (activeDownstreamThruCount == 0) {
        for (size_t idx = 0; idx < passedThruHoldCount.size(); ++idx) {
            if (passedThruHoldCount[idx] > 0u) {
                if (trackSuppressedReleases) {
                    const uint32_t sum = static_cast<uint32_t> (suppressedThruReleases[idx]) + passedThruHoldCount[idx];
                    suppressedThruReleases[idx] = static_cast<uint16_t> (std::min<uint32_t> (sum, 65535u));
                }
                passedThruHoldCount[idx] = 0u;
            }
        }
        return;
    }
    for (int chIdx = 0; chIdx < 16; ++chIdx) {
        for (int nt = 0; nt < 128; ++nt) {
            const size_t idx = static_cast<size_t> (chIdx * 128 + nt);
            if (passedThruHoldCount[idx] > 0u || downstreamThruVoiceCount[idx] > 0u) {
                if (voiceOwner[idx] == VoiceOwner::thru) {
                    while (downstreamThruVoiceCount[idx] > 0u) {
                        addNoteOffRaw (outMidi, chIdx + 1, nt, samplePos);
                        --downstreamThruVoiceCount[idx];
                    }
                    voiceOwner[idx] = VoiceOwner::none;
                }
                if (trackSuppressedReleases && passedThruHoldCount[idx] > 0u) {
                    const uint32_t sum = static_cast<uint32_t> (suppressedThruReleases[idx]) + passedThruHoldCount[idx];
                    suppressedThruReleases[idx] = static_cast<uint16_t> (std::min<uint32_t> (sum, 65535u));
                }
                passedThruHoldCount[idx] = 0u;
                downstreamThruVoiceCount[idx] = 0u;
            }
        }
    }
    activeDownstreamThruCount = 0;
}

void SliderRhythmMidiProcessor::flushPedals (int samplePos, juce::MidiBuffer& outMidi) noexcept {
    for (int chIdx = 0; chIdx < 16; ++chIdx) {
        if (sustainPedalDown[static_cast<size_t> (chIdx)] != 0u) {
            addCCRaw (outMidi, chIdx + 1, 64, 0, samplePos);
            sustainPedalDown[static_cast<size_t> (chIdx)] = 0u;
        }
        if (sostenutoPedalDown[static_cast<size_t> (chIdx)] != 0u) {
            addCCRaw (outMidi, chIdx + 1, 66, 0, samplePos);
            sostenutoPedalDown[static_cast<size_t> (chIdx)] = 0u;
        }
    }
}

void SliderRhythmMidiProcessor::flushRemovedOrChangedTracks (const RoutingSnapshot& before,
                                                             const sliderseq::RenderState& after,
                                                             int samplePos,
                                                             juce::MidiBuffer& outMidi) noexcept {
    bool afterAnySolo = false;
    const int afterCnt = std::clamp (after.trackCount, 0, sliderseq::maxTracks);
    for (int i = 0; i < afterCnt; ++i)
        if (after.tracks[static_cast<size_t> (i)].solo) { afterAnySolo = true; break; }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& bt = before.tracks[static_cast<size_t> (i)];
        const auto& at = after.tracks[static_cast<size_t> (i)];
        const bool nowAudible = sliderseq::isTrackAudible (after, i, afterAnySolo);
        if ((bt.audible && ! nowAudible) || i >= after.trackCount
            || bt.midiNote != at.midiNote || bt.midiChannel != at.midiChannel) {
            flushTrackNotes (i, samplePos, outMidi);
        }
    }

    // Flush any live passed-through note whose owning track just switched from THRU to BLOCK/GEN or got Muted/Unsoloed.
    // Transfer upstream hold counts to suppressedThruReleases so stale Note Offs consume FIFO without killing new voices.
    if (activeDownstreamThruCount == 0)
        return;
    for (int chIdx = 0; chIdx < 16; ++chIdx) {
        for (int nt = 0; nt < 128; ++nt) {
            const size_t idx = static_cast<size_t> (chIdx * 128 + nt);
            if (passedThruHoldCount[idx] == 0u && downstreamThruVoiceCount[idx] == 0u) continue;
            if (! shouldPassNoteThrough (after, chIdx + 1, nt)) {
                if (voiceOwner[idx] == VoiceOwner::thru) {
                    while (downstreamThruVoiceCount[idx] > 0u) {
                        addNoteOffRaw (outMidi, chIdx + 1, nt, samplePos);
                        --downstreamThruVoiceCount[idx];
                        if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
                    }
                    voiceOwner[idx] = VoiceOwner::none;
                } else {
                    if (activeDownstreamThruCount >= downstreamThruVoiceCount[idx])
                        activeDownstreamThruCount -= downstreamThruVoiceCount[idx];
                    else
                        activeDownstreamThruCount = 0;
                    downstreamThruVoiceCount[idx] = 0u;
                }
                if (passedThruHoldCount[idx] > 0u) {
                    const uint32_t sum = static_cast<uint32_t> (suppressedThruReleases[idx]) + passedThruHoldCount[idx];
                    suppressedThruReleases[idx] = static_cast<uint16_t> (std::min<uint32_t> (sum, 65535u));
                    passedThruHoldCount[idx] = 0u;
                }
            }
        }
    }
}

void SliderRhythmMidiProcessor::routeIncomingMidi (const uint8_t* data, int numBytes, int samplePos,
                                                   juce::MidiBuffer& outMidi,
                                                   size_t& criticalAndNoteCount, size_t& tier3Count) noexcept {
    if (data == nullptr || ! isSafeMidiLength (numBytes))
        return;

    const bool allThru = (audioState.render.playbackMode == sliderseq::PlaybackMode::thru);
    const bool allowOther = allThru || (audioState.render.unmappedMode == sliderseq::UnmappedRouteMode::thru);
    auto emitTier3 = [&] () noexcept {
        if (wrapperType == wrapperType_VST3 && tier3Count >= kVst3SafeEventBudget)
            return;
        outMidi.addEvent (data, numBytes, samplePos);
        ++tier3Count;
    };

    if (numBytes != 3) {
        if (allowOther)
            emitTier3();
        return;
    }

    const uint8_t status = static_cast<uint8_t> (data[0] & 0xf0u);
    const int ch = static_cast<int> ((data[0] & 0x0fu) + 1);
    const int d1 = static_cast<int> (data[1] & 0x7fu);
    const int d2 = static_cast<int> (data[2] & 0x7fu);

    const bool isNoteOn = (status == 0x90u && d2 > 0);
    const bool isNoteOff = (status == 0x80u || (status == 0x90u && d2 == 0));

    if (status == 0xb0u) {
        if (d1 == 120 || d1 == 123) {
            for (int nt = 0; nt < 128; ++nt) {
                const size_t idx = voiceKey (ch, nt);
                if (activeDownstreamThruCount >= downstreamThruVoiceCount[idx])
                    activeDownstreamThruCount -= downstreamThruVoiceCount[idx];
                else
                    activeDownstreamThruCount = 0;
                passedThruHoldCount[idx] = 0u;
                downstreamThruVoiceCount[idx] = 0u;
                suppressedThruReleases[idx] = 0u;
                if (voiceOwner[idx] == VoiceOwner::thru) voiceOwner[idx] = VoiceOwner::none;
            }
            outMidi.addEvent (data, numBytes, samplePos);
            ++criticalAndNoteCount;
            return;
        }
        if (d1 == 121) {
            sustainPedalDown[static_cast<size_t> (ch - 1)] = 0u;
            sostenutoPedalDown[static_cast<size_t> (ch - 1)] = 0u;
            outMidi.addEvent (data, numBytes, samplePos);
            ++criticalAndNoteCount;
            return;
        }
        if (d1 == 64) {
            auto& held = sustainPedalDown[static_cast<size_t> (ch - 1)];
            if (d2 >= 64) {
                if (allowOther) {
                    held = 1u;
                    outMidi.addEvent (data, numBytes, samplePos);
                    ++criticalAndNoteCount;
                }
            } else if (held != 0u || allowOther) {
                held = 0u;
                outMidi.addEvent (data, numBytes, samplePos);
                ++criticalAndNoteCount;
            }
            return;
        }
        if (d1 == 66) {
            auto& held = sostenutoPedalDown[static_cast<size_t> (ch - 1)];
            if (d2 >= 64) {
                if (allowOther) {
                    held = 1u;
                    outMidi.addEvent (data, numBytes, samplePos);
                    ++criticalAndNoteCount;
                }
            } else if (held != 0u || allowOther) {
                held = 0u;
                outMidi.addEvent (data, numBytes, samplePos);
                ++criticalAndNoteCount;
            }
            return;
        }
        if (allowOther)
            emitTier3();
        return;
    }

    if (! isNoteOn && ! isNoteOff) {
        if (allowOther)
            emitTier3();
        return;
    }

    const size_t idx = voiceKey (ch, d1);
    if (isNoteOff) {
        // Consume pre-flushed stale Note Offs FIFO before touching newer live voices on the same (ch, note).
        if (suppressedThruReleases[idx] > 0u) {
            --suppressedThruReleases[idx];
            return;
        }
        if (passedThruHoldCount[idx] > 0u) {
            --passedThruHoldCount[idx];
            if (voiceOwner[idx] == VoiceOwner::thru
                && downstreamThruVoiceCount[idx] > passedThruHoldCount[idx]
                && downstreamThruVoiceCount[idx] > 0u) {
                outMidi.addEvent (data, numBytes, samplePos);
                ++criticalAndNoteCount;
                --downstreamThruVoiceCount[idx];
                if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
                if (downstreamThruVoiceCount[idx] == 0u)
                    voiceOwner[idx] = VoiceOwner::none;
            }
        }
        return;
    }

    if (! shouldPassNoteThrough (audioState.render, ch, d1))
        return;
    if (hasPendingReleaseForNote (ch, d1) || ! canEmitNoteOnInBlock (criticalAndNoteCount))
        return;

    preemptAuditionVoiceIfMatches (ch, d1, samplePos, outMidi, criticalAndNoteCount);
    for (auto& active : activeNotes) {
        if (active.active && active.channel == ch && active.note == d1) {
            addNoteOffRaw (outMidi, ch, d1, samplePos);
            ++criticalAndNoteCount;
            active.active = false;
            if (activeGeneratedNoteCount > 0) --activeGeneratedNoteCount;
        }
    }
    if (voiceOwner[idx] == VoiceOwner::thru && downstreamThruVoiceCount[idx] > 0u) {
        while (downstreamThruVoiceCount[idx] > 0u) {
            addNoteOffRaw (outMidi, ch, d1, samplePos);
            ++criticalAndNoteCount;
            --downstreamThruVoiceCount[idx];
            if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
        }
    }
    if (passedThruHoldCount[idx] < 65535u)
        ++passedThruHoldCount[idx];
    downstreamThruVoiceCount[idx] = 1u;
    ++activeDownstreamThruCount;
    voiceOwner[idx] = VoiceOwner::thru;
    outMidi.addEvent (data, numBytes, samplePos);
    ++criticalAndNoteCount;
}

void SliderRhythmMidiProcessor::routeAllThruVerbatim (const uint8_t* data, int numBytes, int samplePos,
                                                      juce::MidiBuffer& outMidi,
                                                      size_t& criticalAndNoteCount, size_t& tier3Count) noexcept {
    if (data == nullptr || ! isSafeMidiLength (numBytes))
        return;

    const int tier = midiMessagePriorityTier (data, numBytes);
    if (tier == 3 && wrapperType == wrapperType_VST3 && tier3Count >= kVst3SafeEventBudget)
        return;

    if (numBytes == 3) {
        const uint8_t status = static_cast<uint8_t> (data[0] & 0xf0u);
        const int ch = static_cast<int> ((data[0] & 0x0fu) + 1);
        const int d1 = static_cast<int> (data[1] & 0x7fu);
        const int d2 = static_cast<int> (data[2] & 0x7fu);
        if (status == 0x90u && d2 > 0) {
            const size_t idx = voiceKey (ch, d1);
            if (passedThruHoldCount[idx] < 65535u) ++passedThruHoldCount[idx];
            if (downstreamThruVoiceCount[idx] < 65535u) {
                ++downstreamThruVoiceCount[idx];
                ++activeDownstreamThruCount;
            }
            voiceOwner[idx] = VoiceOwner::thru;
        } else if (status == 0x80u || (status == 0x90u && d2 == 0)) {
            const size_t idx = voiceKey (ch, d1);
            if (suppressedThruReleases[idx] > 0u) {
                --suppressedThruReleases[idx];
            } else {
                if (passedThruHoldCount[idx] > 0u) --passedThruHoldCount[idx];
                if (downstreamThruVoiceCount[idx] > 0u) {
                    --downstreamThruVoiceCount[idx];
                    if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
                }
                if (downstreamThruVoiceCount[idx] == 0u && voiceOwner[idx] == VoiceOwner::thru)
                    voiceOwner[idx] = VoiceOwner::none;
            }
        } else if (status == 0xb0u) {
            if (d1 == 64) sustainPedalDown[static_cast<size_t> (ch - 1)] = (d2 >= 64) ? 1u : 0u;
            else if (d1 == 66) sostenutoPedalDown[static_cast<size_t> (ch - 1)] = (d2 >= 64) ? 1u : 0u;
            else if (d1 == 120 || d1 == 123) {
                for (int nt = 0; nt < 128; ++nt) {
                    const size_t idx = voiceKey (ch, nt);
                    if (activeDownstreamThruCount >= downstreamThruVoiceCount[idx])
                        activeDownstreamThruCount -= downstreamThruVoiceCount[idx];
                    else
                        activeDownstreamThruCount = 0;
                    passedThruHoldCount[idx] = 0u;
                    downstreamThruVoiceCount[idx] = 0u;
                    suppressedThruReleases[idx] = 0u;
                    if (voiceOwner[idx] == VoiceOwner::thru) voiceOwner[idx] = VoiceOwner::none;
                }
            } else if (d1 == 121) {
                sustainPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                sostenutoPedalDown[static_cast<size_t> (ch - 1)] = 0u;
            }
        }
    }

    outMidi.addEvent (data, numBytes, samplePos);
    if (tier == 3) ++tier3Count;
    else ++criticalAndNoteCount;
}

void SliderRhythmMidiProcessor::syncFromUi (juce::MidiBuffer& outMidi) noexcept {
    RoutingSnapshot before {};
    bool capturedBefore = false;
    bool routingChanged = false;
    bool bindingsChanged = false;

    if ((sharedSyncSlot.load (std::memory_order_acquire) & kDirtyBit) != 0u) {
        const uint32_t prev = sharedSyncSlot.exchange (static_cast<uint32_t> (readerSyncSlot),
                                                       std::memory_order_acq_rel);
        readerSyncSlot = static_cast<int> (prev & 3u);
        const auto& incoming = fullSyncSlots[static_cast<size_t> (readerSyncSlot)];
        if (incoming.seq >= audioState.seq) {
            if (! capturedBefore) { before = captureRoutingSnapshot (audioState.render); capturedBefore = true; }
            const bool isNewRestore = (incoming.restoreGen != audioState.restoreGen);
            std::array<int, sliderseq::maxTracks> prevSlots {};
            std::array<int, sliderseq::maxTracks> prevLastPatternSlots {};
            std::array<float, sliderseq::maxTracks> prevHostSlotVals {};
            const auto prevSlotGen = audioState.slotBaselineGen;
            for (size_t ti = 0; ti < sliderseq::maxTracks; ++ti) {
                prevSlots[ti] = audioState.render.tracks[ti].slot;
                prevLastPatternSlots[ti] = audioState.render.tracks[ti].lastPatternSlot;
                prevHostSlotVals[ti] = lastHostParamValues[ti][0];
            }

            // Preserve unacknowledged audio-side MIDI Learn bindings across ordinary UI edits (e.g. track rename).
            BindingArray preservedBindings {};
            std::array<std::array<bool, controlCount>, sliderseq::maxTracks> hasPreserved {};
            bool anyPreserved = false;
            if (! isNewRestore && ! incoming.bindingsTouchedByUi) {
                for (int t = 0; t < sliderseq::maxTracks; ++t) {
                    for (int c = 0; c < controlCount; ++c) {
                        if (audioBindingOpSeq[static_cast<size_t> (t)][static_cast<size_t> (c)] > incoming.audioOpSeq) {
                            preservedBindings[static_cast<size_t> (t)][static_cast<size_t> (c)] =
                                audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (c)];
                            hasPreserved[static_cast<size_t> (t)][static_cast<size_t> (c)] = true;
                            anyPreserved = true;
                        }
                    }
                }
            }

            audioState = incoming;

            if (isNewRestore) {
                audioOverlay = {};
                audioOverlay.baseUiSeq = audioState.seq;
                audioOverlay.restoreGen = audioState.restoreGen;
                heldNoteControlTrack.fill (0u);
                heldNoteControlKind.fill (0u);
                heldCcControlTrack.fill (0u);
                heldCcControlKind.fill (0u);
                for (auto& row : audioToggleLastHigh) row.fill (false);
                for (auto& row : audioBindingOpSeq) row.fill (0);
                lastGlobalAudioCcOpSeq = 0;
                for (auto& row : lastTrackAudioCcOpSeq) row.fill (0);
            } else {
                if (incoming.audioOpSeq >= audioOverlay.audioOpSeq) {
                    audioOverlay = {};
                    audioOverlay.baseUiSeq = audioState.seq;
                    audioOverlay.restoreGen = audioState.restoreGen;
                } else {
                    audioOverlay.baseUiSeq = audioState.seq;
                }
                if (incoming.bindingsTouchedByUi) {
                    for (auto& row : audioBindingOpSeq) row.fill (0);
                    for (auto& row : audioToggleLastHigh) row.fill (false);
                } else if (anyPreserved) {
                    for (int t = 0; t < sliderseq::maxTracks; ++t) {
                        for (int c = 0; c < controlCount; ++c) {
                            if (! hasPreserved[static_cast<size_t> (t)][static_cast<size_t> (c)]) continue;
                            const auto& nb = preservedBindings[static_cast<size_t> (t)][static_cast<size_t> (c)];
                            if (nb.cc >= 0) {
                                for (auto& tb : audioState.bindings)
                                    for (auto& b : tb)
                                        if (b.cc == nb.cc && b.channel == nb.channel && b.kind == nb.kind) b = {};
                            }
                            audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (c)] = nb;
                        }
                    }
                }
            }

            lastHostGlobalSwing = incoming.hostBaselineGlobalSwing;
            lastHostParamValues = incoming.hostBaselineParams;
            if (isNewRestore) {
                lastRetiredMsgSlotRecordSeq.fill (0ull);
                for (auto& cell : audioHostSlotCells)
                    cell.clear();
            } else {
                for (size_t ti = 0; ti < sliderseq::maxTracks; ++ti) {
                    if (incoming.slotBaselineGen[ti] != prevSlotGen[ti]) {
                        audioHostSlotCells[ti].clear();
                    } else if (lastTrackAudioCcOpSeq[ti][0] > incoming.audioOpSeq
                               || audioHostSlotSeq[ti].load (std::memory_order_acquire) > incoming.syncedAudioHostSlotSeq[ti]) {
                        auto& rt = audioState.render.tracks[ti];
                        rt.slot = sliderseq::clampTrackSlot (prevSlots[ti], rt.activeZones, rt.bottomMode, rt.topMode);
                        rt.lastPatternSlot = std::clamp (prevLastPatternSlots[ti], 1, rt.activeZones);
                        lastHostParamValues[ti][0] = prevHostSlotVals[ti];
                    }
                }
            }
            routingChanged = true;
            bindingsChanged = true;
        }
    }

    const int ready = uiToAudioFifo.getNumReady();
    if (ready > 0) {
        int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
        uiToAudioFifo.prepareToRead (ready, start1, size1, start2, size2);
        auto consume = [&] (int start, int count) {
            for (int i = 0; i < count; ++i) {
                const auto& op = uiToAudioOps[static_cast<size_t> (start + i)];
                if (op.seq > audioState.seq) {
                    if (opAffectsRoutingOrVoices (op.kind)) {
                        if (! capturedBefore) { before = captureRoutingSnapshot (audioState.render); capturedBefore = true; }
                        routingChanged = true;
                    }
                    applyOpToAudio (op, audioState);
                    audioState.seq = op.seq;
                    audioOverlay.baseUiSeq = audioState.seq;
                    clearSupersededOverlayField (op);
                    if (op.syncHostBaseline) {
                        const int tIdx = std::clamp (op.track, 0, sliderseq::maxTracks - 1);
                        auto& row = lastHostParamValues[static_cast<size_t> (tIdx)];
                        switch (op.kind) {
                            case OpKind::setGlobalSwing: lastHostGlobalSwing = op.hostBaselineValue; break;
                            case OpKind::setSlot: row[0] = op.hostBaselineValue; break;
                            case OpKind::setMuted: row[1] = op.hostBaselineValue; break;
                            case OpKind::setSolo: row[2] = op.hostBaselineValue; break;
                            case OpKind::setVelocity: row[3] = op.hostBaselineValue; break;
                            case OpKind::setRate: row[4] = op.hostBaselineValue; break;
                            case OpKind::setGroove: row[5] = op.hostBaselineValue; break;
                            case OpKind::setModAmount: row[6] = op.hostBaselineValue; break;
                            case OpKind::setLoopStepsOverride: row[7] = op.hostBaselineValue; break;
                            case OpKind::setMacroValue: row[8] = op.hostBaselineValue; break;
                            default: break;
                        }
                    }
                    if (op.kind == OpKind::setBinding || op.kind == OpKind::setTrackCount)
                        bindingsChanged = true;
                }
            }
        };
        consume (start1, size1);
        consume (start2, size2);
        uiToAudioFifo.finishedRead (size1 + size2);
    }

    if (bindingsChanged)
        rebuildControlLookupMasks();
    if (routingChanged)
        flushRemovedOrChangedTracks (before, audioState.render, 0, outMidi);
    pullHostParamsIntoAudio (outMidi);
}

void SliderRhythmMidiProcessor::updateToggleEdgeOnly (int ch, int cc, int val) noexcept {
    if (boundCcMask[static_cast<size_t> (cc)] == 0u) return;
    const bool high = val >= 64;
    const int count = std::clamp (audioState.render.trackCount, 0, sliderseq::maxTracks);
    for (int t = 0; t < count; ++t) {
        for (int ctrl : { static_cast<int> (mute), static_cast<int> (solo) }) {
            const auto& b = audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (ctrl)];
            if (b.cc == cc && b.channel == ch && b.kind == BindingKind::cc && b.triggerMode == TriggerMode::toggle)
                audioToggleLastHigh[static_cast<size_t> (t)][static_cast<size_t> (ctrl)] = high;
        }
    }
}

bool SliderRhythmMidiProcessor::applyIncomingControl (const uint8_t* data, int numBytes, int samplePos,
                                                      juce::MidiBuffer& outMidi, bool allowStateMutation) noexcept {
    if (data == nullptr || numBytes != 3) return false;
    const uint8_t status = data[0] & 0xf0u;
    const int ch = static_cast<int> ((data[0] & 0x0fu) + 1);
    const int d1 = static_cast<int> (data[1] & 0x7fu);
    const int d2 = static_cast<int> (data[2] & 0x7fu);

    const bool isCC = (status == 0xb0u);
    const bool isNoteOn = (status == 0x90u && d2 > 0);
    const bool isNoteOff = (status == 0x80u || (status == 0x90u && d2 == 0));
    if (! isCC && ! isNoteOn && ! isNoteOff) return false;

    if (isCC && isProtectedControlCc (d1))
        return false;

    // 1) ALWAYS settle active momentary HLD releases FIRST (even if MIDI Learn is armed or playback is ALL THRU),
    // so re-learning another control never steals the release of a held Mute/Solo button!
    if (isNoteOff) {
        const size_t nKey = voiceKey (ch, d1);
        if (heldNoteControlTrack[nKey] != 0u) {
            const int heldTrack = static_cast<int> (heldNoteControlTrack[nKey]) - 1;
            const uint8_t heldKind = heldNoteControlKind[nKey];
            heldNoteControlTrack[nKey] = 0u;
            heldNoteControlKind[nKey] = 0u;
            const RoutingSnapshot before = captureRoutingSnapshot (audioState.render);
            StateOp op;
            op.track = heldTrack;
            op.kind = heldKind == 1u ? OpKind::setMuted : OpKind::setSolo;
            op.barg = false;
            applyOpToAudio (op, audioState);
            pushAudioToUiOp (op);
            flushRemovedOrChangedTracks (before, audioState.render, samplePos, outMidi);
            return true;
        }
        // Consume the matching Note Off of a key whose Note On was captured by Note Picker LISTEN
        // so it never triggers an HLD Mute/Solo release or leaks an orphan Note Off downstream.
        if (suppressedNotePickerReleases[nKey] > 0u) {
            --suppressedNotePickerReleases[nKey];
            return true;
        }
    }

    if (isCC && d2 < 64) {
        const size_t cKey = voiceKey (ch, d1);
        if (heldCcControlTrack[cKey] != 0u) {
            const int heldTrack = static_cast<int> (heldCcControlTrack[cKey]) - 1;
            const uint8_t heldKind = heldCcControlKind[cKey];
            heldCcControlTrack[cKey] = 0u;
            heldCcControlKind[cKey] = 0u;
            const RoutingSnapshot before = captureRoutingSnapshot (audioState.render);
            StateOp op;
            op.track = heldTrack;
            op.kind = heldKind == 1u ? OpKind::setMuted : OpKind::setSolo;
            op.barg = false;
            applyOpToAudio (op, audioState);
            pushAudioToUiOp (op);
            flushRemovedOrChangedTracks (before, audioState.render, samplePos, outMidi);
            return true;
        }
    }

    // 1.5) Note Picker one-shot MIDI input capture (single atomic generation+armed+note CAS; consumes press+release pair).
    if (isNoteOn) {
        uint64_t cur = notePickerCaptureState.load (std::memory_order_acquire);
        while ((cur & kCaptureArmedBit) != 0u) {
            const uint64_t next = (cur & ~static_cast<uint64_t> (kCaptureArmedBit | 0xFFull))
                                | static_cast<uint64_t> (d1 & 0x7f);
            if (notePickerCaptureState.compare_exchange_weak (cur, next, std::memory_order_acq_rel)) {
                const size_t nKey = voiceKey (ch, d1);
                if (suppressedNotePickerReleases[nKey] < 255u)
                    ++suppressedNotePickerReleases[nKey];
                return true;
            }
        }
    }

    const bool noteLearnOn = noteLearnEnabled.load (std::memory_order_acquire);

    // 2) Handle active MIDI Learn arming (even in ALL THRU mode).
    int armed = learnTarget.load (std::memory_order_acquire);
    if (armed >= 0 && (isCC || (noteLearnOn && isNoteOn))) {
        const auto ctrl = static_cast<Control> (armed % controlCount);
        if (isCC || supportsNoteLearnControl (ctrl)) {
            if (learnTarget.compare_exchange_strong (armed, -1, std::memory_order_acq_rel)) {
                const BindingArray prevBindings = audioState.bindings;
                StateOp op;
                op.kind = OpKind::setBinding;
                op.track = armed / controlCount;
                op.slotIndex = static_cast<int> (ctrl);
                op.arg0 = d1;
                op.arg1 = ch;
                op.arg2 = static_cast<int> (isCC ? BindingKind::cc : BindingKind::note);
                op.arg3 = learnTriggerMode.load (std::memory_order_acquire);
                applyOpToAudio (op, audioState);
                audioToggleLastHigh[static_cast<size_t> (op.track)][static_cast<size_t> (op.slotIndex)] = false;
                rebuildControlLookupMasks();
                pushAudioToUiOp (op, &prevBindings);
                return allowStateMutation;
            }
        }
    }

    if (! allowStateMutation) {
        // Track physical CC Toggle level during ALL THRU so returning to ACTIVE never drops the first press.
        if (isCC)
            updateToggleEdgeOnly (ch, d1, d2);
        return false;
    }

    const BindingKind msgKind = isCC ? BindingKind::cc : BindingKind::note;
    if (msgKind == BindingKind::note && ! padControlEnabled.load (std::memory_order_acquire))
        return false;
    if (isNoteOff && passedThruHoldCount[voiceKey (ch, d1)] > 0u)
        return false;

    RoutingSnapshot before {};
    bool capturedBefore = false;
    bool routingChanged = false;
    bool consumed = false;

    for (int t = 0; t < audioState.render.trackCount; ++t) {
        const auto& track = audioState.render.tracks[static_cast<size_t> (t)];
        const int editPatIdx = sliderseq::resolveEditingPatternIndex (track);
        for (int ctrl = 0; ctrl < controlCount; ++ctrl) {
            const auto& binding = audioState.bindings[static_cast<size_t> (t)][static_cast<size_t> (ctrl)];
            if (binding.cc != d1 || binding.channel != ch || binding.kind != msgKind) continue;
            if (msgKind == BindingKind::note && ! supportsNoteLearnControl (static_cast<Control> (ctrl)))
                continue;
            consumed = true;

            StateOp op;
            op.track = t;
            op.slotIndex = editPatIdx;
            bool emitOp = false;

            if (msgKind == BindingKind::cc) {
                auto& lastHigh = audioToggleLastHigh[static_cast<size_t> (t)][static_cast<size_t> (ctrl)];
                switch (static_cast<Control> (ctrl)) {
                    case slot: {
                        const int minS = sliderseq::trackMinSlot (track.bottomMode);
                        const int maxS = sliderseq::trackMaxSlot (track.activeZones, track.topMode);
                        const int nextSlot = sliderseq::mapCcToTrackSlotWithHysteresis (d2, track.slot, minS, maxS);
                        if (nextSlot != track.slot) {
                            op.kind = OpKind::setSlot;
                            op.arg0 = nextSlot;
                            emitOp = true;
                        }
                        break;
                    }
                    case rate:
                        op.kind = OpKind::setRate;
                        op.darg = kRates[static_cast<size_t> (std::clamp (static_cast<int> (std::lround (d2 * 4.0 / 127.0)), 0, 4))];
                        emitOp = true;
                        break;
                    case velocity:
                        op.kind = OpKind::setVelocity;
                        op.arg0 = std::clamp (d2, 1, 127);
                        emitOp = true;
                        break;
                    case groove:
                        op.kind = OpKind::setGroove;
                        op.arg0 = static_cast<int> (std::lround (d2 * 100.0 / 127.0));
                        emitOp = true;
                        break;
                    case modAmount:
                        op.kind = OpKind::setModAmount;
                        op.arg0 = static_cast<int> (std::lround (d2 * 100.0 / 127.0));
                        emitOp = true;
                        break;
                    case mute: {
                        const bool high = d2 >= 64;
                        if (binding.triggerMode == TriggerMode::momentary) {
                            const size_t cKey = voiceKey (ch, d1);
                            heldCcControlTrack[cKey] = high ? static_cast<uint8_t> (t + 1) : 0u;
                            heldCcControlKind[cKey] = high ? 1u : 0u;
                            op.kind = OpKind::setMuted;
                            op.barg = high;
                            emitOp = true;
                        } else if (high && ! lastHigh) {
                            op.kind = OpKind::setMuted;
                            op.barg = ! track.muted;
                            emitOp = true;
                        }
                        lastHigh = high;
                        break;
                    }
                    case solo: {
                        const bool high = d2 >= 64;
                        if (binding.triggerMode == TriggerMode::momentary) {
                            const size_t cKey = voiceKey (ch, d1);
                            heldCcControlTrack[cKey] = high ? static_cast<uint8_t> (t + 1) : 0u;
                            heldCcControlKind[cKey] = high ? 2u : 0u;
                            op.kind = OpKind::setSolo;
                            op.barg = high;
                            emitOp = true;
                        } else if (high && ! lastHigh) {
                            op.kind = OpKind::setSolo;
                            op.barg = ! track.solo;
                            emitOp = true;
                        }
                        lastHigh = high;
                        break;
                    }
                    case modMode:
                        op.kind = OpKind::setModShape;
                        op.arg0 = static_cast<int> (std::lround (d2 * static_cast<double> (static_cast<int> (sliderseq::ModShape::count) - 1) / 127.0));
                        emitOp = true;
                        break;
                    case note:
                        op.kind = OpKind::setMidiNote;
                        op.arg0 = d2;
                        emitOp = true;
                        break;
                    case channel:
                        op.kind = OpKind::setMidiChannel;
                        op.arg0 = 1 + static_cast<int> (std::lround (d2 * 15.0 / 127.0));
                        emitOp = true;
                        break;
                    case length: {
                        const auto& pat = track.patterns[static_cast<size_t> (editPatIdx)];
                        op.kind = OpKind::setPatternLength;
                        op.arg0 = 1 + static_cast<int> (std::lround (d2 * (pat.grid - 1) / 127.0));
                        emitOp = true;
                        break;
                    }
                    case grid:
                        op.kind = OpKind::resizePattern;
                        op.arg0 = kGrids[static_cast<size_t> (std::clamp (static_cast<int> (std::lround (d2 * 4.0 / 127.0)), 0, 4))];
                        emitOp = true;
                        break;
                    case globalSwing:
                        op.kind = OpKind::setGlobalSwing;
                        op.arg0 = d2 == 64 ? 0 : std::clamp (static_cast<int> (std::lround (d2 * 200.0 / 127.0)) - 100, -100, 100);
                        emitOp = true;
                        break;
                    case macro:
                        op.kind = OpKind::setMacroValue;
                        op.arg0 = std::clamp (static_cast<int> (std::lround (d2 * 100.0 / 127.0)), 0, 100);
                        emitOp = true;
                        break;
                    case controlCount:
                        break;
                }
            } else {
                const size_t nKey = voiceKey (ch, d1);
                switch (static_cast<Control> (ctrl)) {
                    case mute:
                        if (binding.triggerMode == TriggerMode::momentary) {
                            op.kind = OpKind::setMuted;
                            op.barg = isNoteOn;
                            heldNoteControlTrack[nKey] = isNoteOn ? static_cast<uint8_t> (t + 1) : 0u;
                            heldNoteControlKind[nKey] = isNoteOn ? 1u : 0u;
                            emitOp = true;
                        } else if (isNoteOn) {
                            op.kind = OpKind::setMuted;
                            op.barg = ! track.muted;
                            emitOp = true;
                        }
                        break;
                    case solo:
                        if (binding.triggerMode == TriggerMode::momentary) {
                            op.kind = OpKind::setSolo;
                            op.barg = isNoteOn;
                            heldNoteControlTrack[nKey] = isNoteOn ? static_cast<uint8_t> (t + 1) : 0u;
                            heldNoteControlKind[nKey] = isNoteOn ? 2u : 0u;
                            emitOp = true;
                        } else if (isNoteOn) {
                            op.kind = OpKind::setSolo;
                            op.barg = ! track.solo;
                            emitOp = true;
                        }
                        break;
                    case slot:
                        if (isNoteOn) {
                            const int minS = sliderseq::trackMinSlot (track.bottomMode);
                            const int maxS = sliderseq::trackMaxSlot (track.activeZones, track.topMode);
                            const int span = std::max (1, maxS - minS + 1);
                            op.kind = OpKind::setSlot;
                            op.arg0 = minS + ((track.slot - minS + 1) % span);
                            emitOp = true;
                        }
                        break;
                    case rate:
                        if (isNoteOn) {
                            op.kind = OpKind::setRate;
                            op.darg = kRates[static_cast<size_t> ((rateToIndex (track.rate) + 1) % 5)];
                            emitOp = true;
                        }
                        break;
                    case modMode:
                        if (isNoteOn) {
                            op.kind = OpKind::setModShape;
                            op.arg0 = (static_cast<int> (track.modShape) + 1) % static_cast<int> (sliderseq::ModShape::count);
                            emitOp = true;
                        }
                        break;
                    default:
                        break;
                }
            }

            if (emitOp) {
                if (opAffectsRoutingOrVoices (op.kind)) {
                    if (! capturedBefore) { before = captureRoutingSnapshot (audioState.render); capturedBefore = true; }
                    routingChanged = true;
                }
                applyOpToAudio (op, audioState);
                pushAudioToUiOp (op);
            }
        }
    }

    if (routingChanged)
        flushRemovedOrChangedTracks (before, audioState.render, samplePos, outMidi);
    return consumed;
}

void SliderRhythmMidiProcessor::handleZeroSampleBlock (const juce::MidiBuffer& midi, bool bypassed) noexcept {
    // Capture mapped CC/Learn state changes (when not bypassed), critical Note Offs, pedal releases, panic CCs,
    // and HLD control releases in 0-sample host callbacks, deferring any resulting tier-1 releases to sample 0
    // of the next non-zero block without leaking stuck voices or leaving output events in a 0-sample buffer.
    outputMidi.clear();
    if (! bypassed) {
        size_t ignoredAuditionCount = 0;
        if (pendingFlushOnNextBlock.exchange (false, std::memory_order_acq_rel)) {
            flushAllActiveNotes (0, outputMidi);
            flushAuditionVoice (0, outputMidi, &ignoredAuditionCount);
            flushAllPassedThruNotes (0, outputMidi, false);
            flushPedals (0, outputMidi);
        }
        syncFromUi (outputMidi);
        allThruActive.store (audioState.render.playbackMode == sliderseq::PlaybackMode::thru, std::memory_order_release);
    }
    const bool allThru = audioState.render.playbackMode == sliderseq::PlaybackMode::thru;

    for (const auto meta : midi) {
        if (meta.numBytes != 3 || meta.data == nullptr) continue;
        if (! bypassed && applyIncomingControl (meta.data, 3, 0, outputMidi, ! allThru))
            continue;

        const uint8_t status = static_cast<uint8_t> (meta.data[0] & 0xf0u);
        const int ch = static_cast<int> ((meta.data[0] & 0x0fu) + 1);
        const int d1 = static_cast<int> (meta.data[1] & 0x7fu);
        const int d2 = static_cast<int> (meta.data[2] & 0x7fu);
        const size_t idx = voiceKey (ch, d1);

        if (status == 0x80u || (status == 0x90u && d2 == 0)) {
            if (bypassed && heldNoteControlTrack[idx] != 0u) {
                const int heldTrack = static_cast<int> (heldNoteControlTrack[idx]) - 1;
                const uint8_t heldKind = heldNoteControlKind[idx];
                heldNoteControlTrack[idx] = 0u;
                heldNoteControlKind[idx] = 0u;
                StateOp op;
                op.track = heldTrack;
                op.kind = heldKind == 1u ? OpKind::setMuted : OpKind::setSolo;
                op.barg = false;
                applyOpToAudio (op, audioState);
                pushAudioToUiOp (op);
                continue;
            }
            if (bypassed && suppressedNotePickerReleases[idx] > 0u) {
                --suppressedNotePickerReleases[idx];
                continue;
            }
            if (suppressedThruReleases[idx] > 0u) {
                --suppressedThruReleases[idx];
                continue;
            }
            if (passedThruHoldCount[idx] > 0u) {
                --passedThruHoldCount[idx];
                if (voiceOwner[idx] == VoiceOwner::thru
                    && downstreamThruVoiceCount[idx] > passedThruHoldCount[idx]
                    && downstreamThruVoiceCount[idx] > 0u) {
                    --downstreamThruVoiceCount[idx];
                    if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
                    if (downstreamThruVoiceCount[idx] == 0u) voiceOwner[idx] = VoiceOwner::none;
                    enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
                }
            } else if (bypassed) {
                enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
            }
        } else if (status == 0xb0u) {
            if (bypassed && d2 < 64 && heldCcControlTrack[idx] != 0u) {
                const int heldTrack = static_cast<int> (heldCcControlTrack[idx]) - 1;
                const uint8_t heldKind = heldCcControlKind[idx];
                heldCcControlTrack[idx] = 0u;
                heldCcControlKind[idx] = 0u;
                StateOp op;
                op.track = heldTrack;
                op.kind = heldKind == 1u ? OpKind::setMuted : OpKind::setSolo;
                op.barg = false;
                applyOpToAudio (op, audioState);
                pushAudioToUiOp (op);
                continue;
            }
            if (bypassed)
                updateToggleEdgeOnly (ch, d1, d2);
            if (d1 == 64 && d2 < 64 && sustainPedalDown[static_cast<size_t> (ch - 1)] != 0u) {
                sustainPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
            } else if (d1 == 66 && d2 < 64 && sostenutoPedalDown[static_cast<size_t> (ch - 1)] != 0u) {
                sostenutoPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
            } else if (d1 == 120 || d1 == 123) {
                for (int nt = 0; nt < 128; ++nt) {
                    const size_t k = voiceKey (ch, nt);
                    if (activeDownstreamThruCount >= downstreamThruVoiceCount[k])
                        activeDownstreamThruCount -= downstreamThruVoiceCount[k];
                    else
                        activeDownstreamThruCount = 0;
                    passedThruHoldCount[k] = 0u;
                    downstreamThruVoiceCount[k] = 0u;
                    suppressedThruReleases[k] = 0u;
                    if (voiceOwner[k] == VoiceOwner::thru) voiceOwner[k] = VoiceOwner::none;
                }
                enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
            } else if (d1 == 121) {
                sustainPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                sostenutoPedalDown[static_cast<size_t> (ch - 1)] = 0u;
                enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
            }
        }
    }

    // Transfer any tier-1 Note Off / pedal releases emitted during syncFromUi / applyIncomingControl into lossless queues.
    for (const auto meta : outputMidi) {
        if (meta.numBytes == 3 && meta.data != nullptr) {
            jassert (midiMessagePriorityTier (meta.data, 3) == 1);
            enqueuePendingRelease (meta.data[0], meta.data[1], meta.data[2]);
        }
    }
    outputMidi.clear();
}

void SliderRhythmMidiProcessor::updateActiveSteps (double tick, bool playing) noexcept {
    if (! playing || audioState.render.playbackMode == sliderseq::PlaybackMode::thru) {
        for (auto& step : activeSteps) step.store (-1, std::memory_order_relaxed);
        return;
    }
    const int count = std::clamp (audioState.render.trackCount, 0, sliderseq::maxTracks);

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        if (i >= count) {
            activeSteps[static_cast<size_t> (i)].store (-1, std::memory_order_relaxed);
            continue;
        }
        const auto& track = audioState.render.tracks[static_cast<size_t> (i)];
        const int effSlot = sliderseq::resolveEffectiveTrackSlot (track);
        if (! sliderseq::isTrackGeneratingZone (effSlot, track.activeZones, track.bottomMode, track.topMode)) {
            activeSteps[static_cast<size_t> (i)].store (-1, std::memory_order_relaxed);
            continue;
        }
        const int patIdx = std::clamp (effSlot - 1, 0, sliderseq::slotsPerTrack - 1);
        const auto& pat = track.patterns[static_cast<size_t> (patIdx)];
        const auto eff = sliderseq::computeEffectiveTrackForPattern (track, pat);
        if (eff.rate <= 0.0) {
            activeSteps[static_cast<size_t> (i)].store (-1, std::memory_order_relaxed);
            continue;
        }
        const int baseLen = sliderseq::effectivePatternLength (pat.length, pat.grid, track.loopStepsOverride);
        const int activeLen = sliderseq::effectivePatternLength (pat.length, pat.grid, eff.loopStepsOverride);
        const double stepTicks = pat.stepTicks();
        const double period = activeLen * stepTicks;
        if (period <= 0.0) {
            activeSteps[static_cast<size_t> (i)].store (-1, std::memory_order_relaxed);
            continue;
        }
        double phase = std::fmod (tick * eff.rate, period);
        if (phase < 0.0) phase += period;
        const int loopStep = std::clamp (static_cast<int> (std::floor (phase / stepTicks)), 0, activeLen - 1);
        const int step = sliderseq::resolveEffectiveSourceStep (loopStep, baseLen, activeLen, eff);
        activeSteps[static_cast<size_t> (i)].store (step, std::memory_order_relaxed);
    }
}

void SliderRhythmMidiProcessor::advanceActiveNotes (int segStart, int dtSamples, bool inclusiveEnd,
                                                    juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount) noexcept {
    if (dtSamples < 0 || activeGeneratedNoteCount == 0) return;
    for (auto& active : activeNotes) {
        if (! active.active) continue;
        const int64_t roundedRem = static_cast<int64_t> (std::floor (active.remainingSamples + 0.5));
        const bool due = inclusiveEnd ? (roundedRem <= static_cast<int64_t> (dtSamples))
                                      : (roundedRem < static_cast<int64_t> (dtSamples));
        if (due) {
            const int offset = static_cast<int> (std::clamp<int64_t> (
                roundedRem, 0, static_cast<int64_t> (std::max (0, dtSamples - (inclusiveEnd ? 0 : 1)))));
            const size_t idx = voiceKey (active.channel, active.note);
            addNoteOffRaw (outMidi, active.channel, active.note, segStart + offset);
            ++criticalAndNoteCount;
            if (voiceOwner[idx] == VoiceOwner::generated)
                voiceOwner[idx] = VoiceOwner::none;
            active.active = false;
            if (activeGeneratedNoteCount > 0) --activeGeneratedNoteCount;
        } else {
            active.remainingSamples -= static_cast<double> (dtSamples);
        }
    }
}

void SliderRhythmMidiProcessor::drainPassthroughUntil (
    int limitSampleExclusive, int spanStartSample, int& cursor,
    juce::MidiBufferIterator& midiIt, const juce::MidiBufferIterator& midiEnd, int numSamples,
    juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount, size_t& tier3Count) noexcept {
    while (midiIt != midiEnd) {
        const auto meta = *midiIt;
        const int pos = std::clamp (meta.samplePosition, 0, numSamples - 1);
        if (pos >= limitSampleExclusive)
            break;
        const int rel = std::max (cursor, pos - spanStartSample);
        if (rel > cursor) {
            advanceActiveNotes (spanStartSample + cursor, rel - cursor, true, outMidi, criticalAndNoteCount);
            cursor = rel;
        } else {
            advanceActiveNotes (spanStartSample + cursor, 0, true, outMidi, criticalAndNoteCount);
        }
        routeIncomingMidi (meta.data, meta.numBytes, pos, outMidi, criticalAndNoteCount, tier3Count);
        ++midiIt;
    }
}

void SliderRhythmMidiProcessor::renderMusicalPiece (
    double pieceStartTick, double pieceEndTick, double pieceElapsedTicks,
    const sliderseq::RenderWindowContext& windowCtx,
    int spanStartSample, int spanSamples, int& cursor, double ticksPerSample,
    juce::MidiBufferIterator& midiIt, const juce::MidiBufferIterator& midiEnd, int numSamples,
    juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount, size_t& tier3Count, int splitDepth) noexcept {
    if (spanSamples <= 0 || pieceEndTick <= pieceStartTick) return;
    bool truncated = false;
    const size_t onsetCount = sliderseq::renderOnsetsInto (
        audioState.render, pieceStartTick, pieceEndTick, onsetScratch.data(), onsetScratch.size(), &truncated, windowCtx);
    if (truncated && (pieceEndTick - pieceStartTick) > 1e-6 && splitDepth < 12) {
        const double midTick = 0.5 * (pieceStartTick + pieceEndTick);
        renderMusicalPiece (pieceStartTick, midTick, pieceElapsedTicks, windowCtx,
                            spanStartSample, spanSamples, cursor, ticksPerSample,
                            midiIt, midiEnd, numSamples, outMidi, criticalAndNoteCount, tier3Count, splitDepth + 1);
        renderMusicalPiece (midTick, pieceEndTick, pieceElapsedTicks + (midTick - pieceStartTick), windowCtx,
                            spanStartSample, spanSamples, cursor, ticksPerSample,
                            midiIt, midiEnd, numSamples, outMidi, criticalAndNoteCount, tier3Count, splitDepth + 1);
        return;
    }

    const int spanLimit = spanStartSample + spanSamples;
    for (size_t i = 0; i < onsetCount; ++i) {
        const auto& ev = onsetScratch[i];
        if (wasOnsetCommitted (ev)) continue;

        const double onsetElapsedTicks = pieceElapsedTicks + (ev.absoluteTick - pieceStartTick);
        const int onsetRel = std::clamp (
            static_cast<int> (std::floor (onsetElapsedTicks / ticksPerSample + 1e-9)),
            cursor, spanSamples - 1);
        const int onsetAbsSample = spanStartSample + onsetRel;

        // Unified same-sample ordering across block starts and mid-block spans:
        // drain all non-control incoming MIDI at pos <= onsetAbsSample (strictly < nextSample) BEFORE emitting onset.
        drainPassthroughUntil (std::min (onsetAbsSample + 1, spanLimit), spanStartSample, cursor,
                               midiIt, midiEnd, numSamples, outMidi, criticalAndNoteCount, tier3Count);

        if (onsetRel > cursor) {
            advanceActiveNotes (spanStartSample + cursor, onsetRel - cursor, true, outMidi, criticalAndNoteCount);
            cursor = onsetRel;
        } else {
            advanceActiveNotes (spanStartSample + cursor, 0, true, outMidi, criticalAndNoteCount);
        }

        if (hasPendingReleaseForNote (ev.channel, ev.note) || ! canEmitNoteOnInBlock (criticalAndNoteCount))
            continue;

        const size_t idx = voiceKey (ev.channel, ev.note);
        preemptAuditionVoiceIfMatches (ev.channel, ev.note, onsetAbsSample, outMidi, criticalAndNoteCount);
        for (auto& active : activeNotes) {
            if (active.active && active.channel == ev.channel && active.note == ev.note) {
                addNoteOffRaw (outMidi, active.channel, active.note, onsetAbsSample);
                ++criticalAndNoteCount;
                active.active = false;
                if (activeGeneratedNoteCount > 0) --activeGeneratedNoteCount;
            }
        }
        if (voiceOwner[idx] == VoiceOwner::thru) {
            while (downstreamThruVoiceCount[idx] > 0u) {
                addNoteOffRaw (outMidi, ev.channel, ev.note, onsetAbsSample);
                ++criticalAndNoteCount;
                --downstreamThruVoiceCount[idx];
                if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
            }
        }

        ActiveNote* freeSlot = nullptr;
        for (auto& slotEntry : activeNotes) {
            if (! slotEntry.active) { freeSlot = &slotEntry; break; }
        }
        if (freeSlot == nullptr) continue;

        addNoteOnRaw (outMidi, ev.channel, ev.note, ev.velocity, onsetAbsSample);
        ++criticalAndNoteCount;
        recordCommittedOnset (ev);
        generatedNotes.fetch_add (1, std::memory_order_relaxed);
        voiceOwner[idx] = VoiceOwner::generated;
        freeSlot->trackIndex = ev.trackIndex;
        freeSlot->channel = ev.channel;
        freeSlot->note = ev.note;
        freeSlot->remainingSamples = std::max (1.0, ev.gateTicks / ticksPerSample);
        freeSlot->active = true;
        ++activeGeneratedNoteCount;
    }
}

void SliderRhythmMidiProcessor::discardPendingAuditionAndCapture() noexcept {
    // Drain all pending audition hits and disarm any pending Note Picker LISTEN capture.
    const int avail = auditionFifo.getNumReady();
    if (avail > 0) {
        const auto scope = auditionFifo.read (avail);
        juce::ignoreUnused (scope);
    }
    pendingAuditionOverflow.store (0u, std::memory_order_release);
    cancelNotePickerCapture();
}

void SliderRhythmMidiProcessor::flushAuditionVoice (int samplePos, juce::MidiBuffer& outMidi,
                                                    size_t* criticalAndNoteCount) noexcept {
    if (! auditionVoice.active) return;
    const size_t idx = voiceKey (auditionVoice.channel, auditionVoice.note);
    if (voiceOwner[idx] == VoiceOwner::audition) {
        addNoteOffRaw (outMidi, auditionVoice.channel, auditionVoice.note, samplePos);
        if (criticalAndNoteCount != nullptr) ++(*criticalAndNoteCount);
        voiceOwner[idx] = VoiceOwner::none;
    }
    auditionVoice.active = false;
    auditionVoice.remainingSamples = 0;
}

void SliderRhythmMidiProcessor::preemptAuditionVoiceIfMatches (int ch, int note, int samplePos,
                                                               juce::MidiBuffer& outMidi,
                                                               size_t& criticalAndNoteCount) noexcept {
    if (! auditionVoice.active || auditionVoice.channel != ch || auditionVoice.note != note)
        return;
    flushAuditionVoice (samplePos, outMidi, &criticalAndNoteCount);
}

void SliderRhythmMidiProcessor::beginAuditionBlock (int numSamples, juce::MidiBuffer& outMidi,
                                                    size_t& criticalAndNoteCount) noexcept {
    if (numSamples <= 0) return;

    // Pop at most one queued audition preview hit per audio block so rapid consecutive clicks trigger audibly in order.
    uint32_t packed = 0u;
    if (auditionFifo.getNumReady() > 0) {
        const auto scope = auditionFifo.read (1);
        if (scope.blockSize1 > 0)
            packed = auditionQueue[static_cast<size_t> (scope.startIndex1)];
    } else {
        packed = pendingAuditionOverflow.exchange (0u, std::memory_order_acq_rel);
    }
    if ((packed & (1u << 24)) == 0u) return;

    const int ch = std::clamp (static_cast<int> ((packed >> 16) & 0x1fu), 1, 16);
    const int n = std::clamp (static_cast<int> ((packed >> 8) & 0x7fu), 0, 127);
    const int v = std::clamp (static_cast<int> (packed & 0x7fu), 1, 127);

    // End any previous audition note at sample 0 BEFORE emitting the new Note On (prevents old Note Off truncating new Note On!).
    if (auditionVoice.active)
        flushAuditionVoice (0, outMidi, &criticalAndNoteCount);

    if (hasPendingReleaseForNote (ch, n) || ! canEmitNoteOnInBlock (criticalAndNoteCount))
        return;

    const size_t idx = voiceKey (ch, n);
    // Cleanly preempt any sounding sequencer or thru voice on the exact same (channel, note) before re-triggering.
    if (voiceOwner[idx] == VoiceOwner::generated) {
        for (auto& active : activeNotes) {
            if (active.active && active.channel == ch && active.note == n) {
                addNoteOffRaw (outMidi, ch, n, 0);
                ++criticalAndNoteCount;
                active.active = false;
                if (activeGeneratedNoteCount > 0) --activeGeneratedNoteCount;
            }
        }
        voiceOwner[idx] = VoiceOwner::none;
    } else if (voiceOwner[idx] == VoiceOwner::thru) {
        while (downstreamThruVoiceCount[idx] > 0u) {
            addNoteOffRaw (outMidi, ch, n, 0);
            ++criticalAndNoteCount;
            --downstreamThruVoiceCount[idx];
            if (activeDownstreamThruCount > 0) --activeDownstreamThruCount;
        }
        voiceOwner[idx] = VoiceOwner::none;
    }

    addNoteOnRaw (outMidi, ch, n, v, 0);
    ++criticalAndNoteCount;
    const double sr = (std::isfinite (currentSampleRate) && currentSampleRate >= 8000.0) ? currentSampleRate : 44100.0;
    const int gateSamples = std::max (64, static_cast<int> (std::lround (sr * 0.12)));
    auditionVoice = { true, ch, n, gateSamples };
    voiceOwner[idx] = VoiceOwner::audition;
}

void SliderRhythmMidiProcessor::finishAuditionBlock (int numSamples, juce::MidiBuffer& outMidi,
                                                     size_t& criticalAndNoteCount) noexcept {
    if (numSamples <= 0 || ! auditionVoice.active) return;
    const size_t idx = voiceKey (auditionVoice.channel, auditionVoice.note);
    if (voiceOwner[idx] != VoiceOwner::audition) {
        auditionVoice.active = false;
        auditionVoice.remainingSamples = 0;
        return;
    }
    if (auditionVoice.remainingSamples < numSamples) {
        const int offPos = std::clamp (auditionVoice.remainingSamples, 0, numSamples - 1);
        addNoteOffRaw (outMidi, auditionVoice.channel, auditionVoice.note, offPos);
        ++criticalAndNoteCount;
        voiceOwner[idx] = VoiceOwner::none;
        auditionVoice.active = false;
        auditionVoice.remainingSamples = 0;
    } else {
        auditionVoice.remainingSamples -= numSamples;
    }
}

template<typename Sample>
void SliderRhythmMidiProcessor::renderBlock (juce::AudioBuffer<Sample>& audio, juce::MidiBuffer& midi) {
    audio.clear();
    const int numSamples = audio.getNumSamples();
    outputMidi.clear();
    size_t criticalAndNoteCount = 0;
    size_t tier3Count = 0;

    audioBypassed.store (false, std::memory_order_release);
    if (numSamples <= 0) {
        handleZeroSampleBlock (midi, false);
        midi.clear();
        return;
    }

    drainPendingCriticalReleases (outputMidi, criticalAndNoteCount);

    if (pendingFlushOnNextBlock.exchange (false, std::memory_order_acq_rel)) {
        flushAllActiveNotes (0, outputMidi);
        flushAuditionVoice (0, outputMidi, &criticalAndNoteCount);
        flushAllPassedThruNotes (0, outputMidi, false);
        flushPedals (0, outputMidi);
    }

    syncFromUi (outputMidi);
    allThruActive.store (audioState.render.playbackMode == sliderseq::PlaybackMode::thru, std::memory_order_release);

    const auto* playhead = getPlayHead();
    const auto position = playhead != nullptr ? playhead->getPosition() : juce::Optional<juce::AudioPlayHead::PositionInfo> {};
    const bool playing = position && (position->getIsPlaying() || (isLogicAuHost && position->getIsRecording()));
    const bool validTempo = position && position->getBpm() && std::isfinite (*position->getBpm()) && *position->getBpm() > 0.0;
    const bool validPpq = position && position->getPpqPosition() && std::isfinite (*position->getPpqPosition());
    hostPlaying.store (playing, std::memory_order_relaxed);
    hostRecording.store (position && position->getIsRecording(), std::memory_order_relaxed);
    hostPositionAvailable.store (validTempo && validPpq, std::memory_order_relaxed);
    if (validTempo)
        lastKnownBpm.store (*position->getBpm(), std::memory_order_relaxed);

    int timeSigNum = lastTimeSigNum.load (std::memory_order_relaxed);
    int timeSigDen = lastTimeSigDen.load (std::memory_order_relaxed);
    if (position && position->getTimeSignature()) {
        const auto ts = *position->getTimeSignature();
        if (ts.numerator > 0 && isPowerOfTwoDenominator (ts.denominator)) {
            timeSigNum = ts.numerator;
            timeSigDen = ts.denominator;
            lastTimeSigNum.store (timeSigNum, std::memory_order_relaxed);
            lastTimeSigDen.store (timeSigDen, std::memory_order_relaxed);
        }
    }

    if (audioState.render.playbackMode == sliderseq::PlaybackMode::thru) {
        flushAllActiveNotes (0, outputMidi);
        flushAuditionVoice (0, outputMidi, &criticalAndNoteCount);
        // Discard stale queued preview hits in ALL THRU (but preserve LISTEN capture so user can still pick notes!).
        const int staleAud = auditionFifo.getNumReady();
        if (staleAud > 0) { const auto sc = auditionFifo.read (staleAud); juce::ignoreUnused (sc); }
        pendingAuditionOverflow.store (0u, std::memory_order_release);
        if (wasPlaying)
            ++transportGeneration;
        for (const auto metadata : midi) {
            const int pos = std::clamp (metadata.samplePosition, 0, numSamples - 1);
            const bool consumedHeldControl = applyIncomingControl (metadata.data, metadata.numBytes, pos, outputMidi, false);
            if (! consumedHeldControl)
                routeAllThruVerbatim (metadata.data, metadata.numBytes, pos, outputMidi, criticalAndNoteCount, tier3Count);
        }
        wasPlaying = false;
        hasExpectedTick = false;
        hasExpectedSamplePos = false;
        updateActiveSteps (0.0, false);
        commitMidiOutput (midi, numSamples);
        return;
    }

    if (! playing || ! validTempo || ! validPpq || ! std::isfinite (currentSampleRate) || currentSampleRate <= 0.0) {
        flushAllActiveNotes (0, outputMidi);
        if (wasPlaying) {
            flushAllPassedThruNotes (0, outputMidi, true);
            flushPedals (0, outputMidi);
            ++transportGeneration;
        }
        beginAuditionBlock (numSamples, outputMidi, criticalAndNoteCount);
        for (const auto metadata : midi) {
            const int pos = std::clamp (metadata.samplePosition, 0, numSamples - 1);
            const bool consumed = applyIncomingControl (metadata.data, metadata.numBytes, pos, outputMidi, true);
            if (! consumed)
                routeIncomingMidi (metadata.data, metadata.numBytes, pos, outputMidi, criticalAndNoteCount, tier3Count);
        }
        wasPlaying = false;
        hasExpectedTick = false;
        hasExpectedSamplePos = false;
        finishAuditionBlock (numSamples, outputMidi, criticalAndNoteCount);
        updateActiveSteps (0.0, false);
        commitMidiOutput (midi, numSamples);
        return;
    }

    const double bpm = *position->getBpm();
    const double rawStartTick = *position->getPpqPosition() * sliderseq::ticksPerQuarter;

    if (lastBpm > 0.0 && std::abs (bpm - lastBpm) > 1e-6) {
        const double scale = lastBpm / bpm;
        for (auto& active : activeNotes)
            if (active.active) active.remainingSamples = std::max (1.0, active.remainingSamples * scale);
    }
    lastBpm = bpm;

    const double ticksPerSample = bpm * sliderseq::ticksPerQuarter / (60.0 * currentSampleRate);
    const bool looping = position->getIsLooping() && position->getLoopPoints().hasValue();
    const double loopStartTick = looping ? position->getLoopPoints()->ppqStart * sliderseq::ticksPerQuarter : 0.0;
    const double loopEndTick = looping ? position->getLoopPoints()->ppqEnd * sliderseq::ticksPerQuarter : 0.0;
    const bool validLoop = looping && std::isfinite (loopStartTick) && std::isfinite (loopEndTick) && loopEndTick > loopStartTick;
    lastHasValidLoop.store (validLoop, std::memory_order_relaxed);
    if (validLoop)
        lastLoopStartTick.store (loopStartTick, std::memory_order_relaxed);

    sliderseq::RenderWindowContext windowCtx;
    windowCtx.barLengthTicks = static_cast<double> (timeSigNum) * (4.0 / static_cast<double> (timeSigDen))
                             * static_cast<double> (sliderseq::ticksPerQuarter);
    if (position->getPpqPositionOfLastBarStart() && std::isfinite (*position->getPpqPositionOfLastBarStart()))
        windowCtx.barOriginTick = *position->getPpqPositionOfLastBarStart() * static_cast<double> (sliderseq::ticksPerQuarter);
    windowCtx.hasLoopBounds = validLoop;
    windowCtx.loopStartTick = loopStartTick;
    windowCtx.loopEndTick = loopEndTick;

    const bool hasSamplePos = position->getTimeInSamples().hasValue();
    const int64_t curSamplePos = hasSamplePos ? *position->getTimeInSamples() : 0;
    const bool exactContiguousSamples = hasSamplePos && hasExpectedSamplePos && (curSamplePos == expectedNextSamplePos);

    double effectiveStartTick = rawStartTick;
    if (! hasExpectedTick) {
        ++transportGeneration;
    } else {
        const double tolerance = std::max (2.0, ticksPerSample * 4.0);
        const bool normalStep = std::abs (rawStartTick - expectedNextTick) <= tolerance;
        const bool seamWrap = validLoop
            && std::abs (rawStartTick - loopStartTick) <= tolerance
            && std::abs (expectedNextTick - loopEndTick) <= tolerance;
        if (normalStep && (exactContiguousSamples || std::abs (rawStartTick - expectedNextTick) <= 0.25)) {
            // Stitch exact contiguous edge so tiny host float jitter (e.g. 288.0 -> 288.05) never skips a beat.
            effectiveStartTick = expectedNextTick;
        } else if (seamWrap) {
            effectiveStartTick = loopStartTick;
            ++transportGeneration;
        } else if (! normalStep) {
            flushAllActiveNotes (0, outputMidi);
            flushAllPassedThruNotes (0, outputMidi, true);
            flushPedals (0, outputMidi);
            ++transportGeneration;
        }
    }
    wasPlaying = true;
    beginAuditionBlock (numSamples, outputMidi, criticalAndNoteCount);

    auto it = midi.begin();
    const auto endIt = midi.end();

    int curSample = 0;
    double curTick = effectiveStartTick;

    while (curSample < numSamples) {
        advanceActiveNotes (curSample, 0, true, outputMidi, criticalAndNoteCount);

        while (it != endIt && std::clamp ((*it).samplePosition, 0, numSamples - 1) <= curSample) {
            const auto meta = *it;
            const int pos = std::clamp (meta.samplePosition, 0, numSamples - 1);
            const bool consumed = applyIncomingControl (meta.data, meta.numBytes, pos, outputMidi, true);
            if (! consumed)
                routeIncomingMidi (meta.data, meta.numBytes, pos, outputMidi, criticalAndNoteCount, tier3Count);
            ++it;
        }

        if (audioState.render.playbackMode == sliderseq::PlaybackMode::thru) {
            allThruActive.store (true, std::memory_order_release);
            flushAllActiveNotes (curSample, outputMidi);
            flushAuditionVoice (curSample, outputMidi, &criticalAndNoteCount);
            const int staleAud = auditionFifo.getNumReady();
            if (staleAud > 0) { const auto sc = auditionFifo.read (staleAud); juce::ignoreUnused (sc); }
            pendingAuditionOverflow.store (0u, std::memory_order_release);
            ++transportGeneration;
            while (it != endIt) {
                const auto meta = *it;
                const int pos = std::clamp (meta.samplePosition, 0, numSamples - 1);
                const bool consumedHeldControl = applyIncomingControl (meta.data, meta.numBytes, pos, outputMidi, false);
                if (! consumedHeldControl)
                    routeAllThruVerbatim (meta.data, meta.numBytes, pos, outputMidi, criticalAndNoteCount, tier3Count);
                ++it;
            }
            wasPlaying = false;
            hasExpectedTick = false;
            hasExpectedSamplePos = false;
            updateActiveSteps (0.0, false);
            commitMidiOutput (midi, numSamples);
            return;
        }

        int nextSample = numSamples;
        auto scan = it;
        while (scan != endIt) {
            const auto meta = *scan;
            const int pos = std::clamp (meta.samplePosition, 0, numSamples - 1);
            if (isPotentialControlMessage (meta.data, meta.numBytes)) {
                nextSample = std::min (nextSample, pos);
                break;
            }
            ++scan;
        }

        if (validLoop && curTick >= loopEndTick - 1e-9) {
            const double loopLen = loopEndTick - loopStartTick;
            curTick = loopStartTick + std::fmod (std::max (0.0, curTick - loopEndTick), loopLen);
            ++transportGeneration;
        }

        const int spanStartSample = curSample;
        const int spanSamples = nextSample - curSample;
        const double spanTicks = ticksPerSample * static_cast<double> (spanSamples);
        int cursor = 0;

        if (validLoop && curTick < loopEndTick && (curTick + spanTicks) >= loopEndTick - 1e-9) {
            const double loopLen = loopEndTick - loopStartTick;
            double remainingSpanTicks = spanTicks;
            double elapsedTicks = 0.0;

            const double ticksToEnd = std::max (0.0, loopEndTick - curTick);
            if (ticksToEnd > 1e-9) {
                renderMusicalPiece (curTick, loopEndTick, elapsedTicks, windowCtx,
                                    spanStartSample, spanSamples, cursor, ticksPerSample,
                                    it, endIt, numSamples, outputMidi, criticalAndNoteCount, tier3Count);
                elapsedTicks += ticksToEnd;
                remainingSpanTicks = std::max (0.0, remainingSpanTicks - ticksToEnd);
            }
            curTick = loopStartTick;
            ++transportGeneration;

            if (remainingSpanTicks > 1e-9 && loopLen > 1e-9) {
                const int maxPieces = (loopLen < ticksPerSample * 2.0)
                    ? std::min (8, std::max (2, spanSamples + 2))
                    : (loopLen < ticksPerSample * 8.0)
                        ? std::min (16, std::max (2, spanSamples + 2))
                        : std::max (64, spanSamples + 8);
                const double totalPasses = std::floor (remainingSpanTicks / loopLen);
                if (totalPasses > static_cast<double> (maxPieces - 1)) {
                    const double skipPasses = totalPasses - static_cast<double> (maxPieces - 1);
                    const double skippedTicks = skipPasses * loopLen;
                    elapsedTicks += skippedTicks;
                    remainingSpanTicks = std::max (0.0, remainingSpanTicks - skippedTicks);
                    ++transportGeneration;
                }

                int piecesRendered = 0;
                while (remainingSpanTicks > 1e-9 && piecesRendered < maxPieces) {
                    const double chunkTicks = std::min (remainingSpanTicks, loopLen);
                    renderMusicalPiece (curTick, curTick + chunkTicks, elapsedTicks, windowCtx,
                                        spanStartSample, spanSamples, cursor, ticksPerSample,
                                        it, endIt, numSamples, outputMidi, criticalAndNoteCount, tier3Count);
                    elapsedTicks += chunkTicks;
                    remainingSpanTicks = std::max (0.0, remainingSpanTicks - chunkTicks);
                    curTick += chunkTicks;
                    ++piecesRendered;
                    if (curTick >= loopEndTick - 1e-9) {
                        curTick = loopStartTick;
                        ++transportGeneration;
                    }
                }
                if (remainingSpanTicks > 1e-9) {
                    curTick = loopStartTick + std::fmod (std::max (0.0, (curTick - loopStartTick) + remainingSpanTicks), loopLen);
                    ++transportGeneration;
                }
            }
        } else {
            const double segEndTick = curTick + spanTicks;
            renderMusicalPiece (curTick, segEndTick, 0.0, windowCtx,
                                spanStartSample, spanSamples, cursor, ticksPerSample,
                                it, endIt, numSamples, outputMidi, criticalAndNoteCount, tier3Count);
            curTick = segEndTick;
        }

        drainPassthroughUntil (nextSample, spanStartSample, cursor, it, endIt, numSamples,
                               outputMidi, criticalAndNoteCount, tier3Count);
        advanceActiveNotes (spanStartSample + cursor, spanSamples - cursor, false, outputMidi, criticalAndNoteCount);
        curSample = nextSample;
    }

    while (it != endIt) {
        const auto meta = *it;
        const int pos = std::clamp (meta.samplePosition, 0, numSamples - 1);
        const bool consumed = applyIncomingControl (meta.data, meta.numBytes, pos, outputMidi, true);
        if (! consumed)
            routeIncomingMidi (meta.data, meta.numBytes, pos, outputMidi, criticalAndNoteCount, tier3Count);
        ++it;
    }

    expectedNextTick = curTick;
    hasExpectedTick = true;
    if (hasSamplePos) {
        expectedNextSamplePos = curSamplePos + static_cast<int64_t> (numSamples);
        hasExpectedSamplePos = true;
    } else {
        hasExpectedSamplePos = false;
    }
    finishAuditionBlock (numSamples, outputMidi, criticalAndNoteCount);
    updateActiveSteps (effectiveStartTick, true);
    commitMidiOutput (midi, numSamples);
}

template<typename Sample>
void SliderRhythmMidiProcessor::renderBypassed (juce::AudioBuffer<Sample>& audio, juce::MidiBuffer& midi) {
    audio.clear();
    audioBypassed.store (true, std::memory_order_release);
    discardPendingAuditionAndCapture();
    const int numSamples = audio.getNumSamples();
    if (numSamples <= 0) {
        handleZeroSampleBlock (midi, true);
        midi.clear();
        return;
    }
    outputMidi.clear();
    size_t criticalAndNoteCount = 0;
    size_t tier3Count = 0;

    drainPendingCriticalReleases (outputMidi, criticalAndNoteCount);

    if (pendingFlushOnNextBlock.exchange (false, std::memory_order_acq_rel)) {
        flushAllPassedThruNotes (0, outputMidi, false);
        flushPedals (0, outputMidi);
    }

    // Flush ONLY generated/audition notes on bypass entry; keep live passed-through notes sounding and
    // continue tracking Note On/Off, pedals, Toggle physical edges, and held HLD Mute/Solo releases during bypass.
    flushAllActiveNotes (0, outputMidi);
    flushAuditionVoice (0, outputMidi, &criticalAndNoteCount);
    for (const auto metadata : midi) {
        const int pos = std::clamp (metadata.samplePosition, 0, numSamples - 1);
        bool consumedHeldControl = false;
        if (metadata.numBytes == 3) {
            const uint8_t status = static_cast<uint8_t> (metadata.data[0] & 0xf0u);
            const int ch = static_cast<int> ((metadata.data[0] & 0x0fu) + 1);
            const int d1 = static_cast<int> (metadata.data[1] & 0x7fu);
            const int d2 = static_cast<int> (metadata.data[2] & 0x7fu);
            if (status == 0x80u || (status == 0x90u && d2 == 0)) {
                const size_t nKey = voiceKey (ch, d1);
                if (heldNoteControlTrack[nKey] != 0u) {
                    const int heldTrack = static_cast<int> (heldNoteControlTrack[nKey]) - 1;
                    const uint8_t heldKind = heldNoteControlKind[nKey];
                    heldNoteControlTrack[nKey] = 0u;
                    heldNoteControlKind[nKey] = 0u;
                    StateOp op;
                    op.track = heldTrack;
                    op.kind = heldKind == 1u ? OpKind::setMuted : OpKind::setSolo;
                    op.barg = false;
                    applyOpToAudio (op, audioState);
                    pushAudioToUiOp (op);
                    // This Note On was consumed as an HLD control (never passed downstream), so do NOT leak its Note Off.
                    consumedHeldControl = true;
                } else if (suppressedNotePickerReleases[nKey] > 0u) {
                    --suppressedNotePickerReleases[nKey];
                    consumedHeldControl = true;
                }
            } else if (status == 0xb0u) {
                updateToggleEdgeOnly (ch, d1, d2);
                if (d2 < 64) {
                    const size_t cKey = voiceKey (ch, d1);
                    if (heldCcControlTrack[cKey] != 0u) {
                        const int heldTrack = static_cast<int> (heldCcControlTrack[cKey]) - 1;
                        const uint8_t heldKind = heldCcControlKind[cKey];
                        heldCcControlTrack[cKey] = 0u;
                        heldCcControlKind[cKey] = 0u;
                        StateOp op;
                        op.track = heldTrack;
                        op.kind = heldKind == 1u ? OpKind::setMuted : OpKind::setSolo;
                        op.barg = false;
                        applyOpToAudio (op, audioState);
                        pushAudioToUiOp (op);
                    }
                }
            }
        }
        if (! consumedHeldControl)
            routeAllThruVerbatim (metadata.data, metadata.numBytes, pos, outputMidi, criticalAndNoteCount, tier3Count);
    }
    if (wasPlaying)
        ++transportGeneration;
    wasPlaying = false;
    hasExpectedTick = false;
    hasExpectedSamplePos = false;
    updateActiveSteps (0.0, false);
    commitMidiOutput (midi, numSamples);
}

void SliderRhythmMidiProcessor::processBlock (juce::AudioBuffer<float>& audio, juce::MidiBuffer& midi) { renderBlock (audio, midi); }
void SliderRhythmMidiProcessor::processBlock (juce::AudioBuffer<double>& audio, juce::MidiBuffer& midi) { renderBlock (audio, midi); }
void SliderRhythmMidiProcessor::processBlockBypassed (juce::AudioBuffer<float>& audio, juce::MidiBuffer& midi) { renderBypassed (audio, midi); }
void SliderRhythmMidiProcessor::processBlockBypassed (juce::AudioBuffer<double>& audio, juce::MidiBuffer& midi) { renderBypassed (audio, midi); }

void SliderRhythmMidiProcessor::getStateInformation (juce::MemoryBlock& destination) {
    // Merge all pending audio CC edits and host params into ONE authoritative snapshot before serializing both XML & APVTS.
    syncAudioCcToApvts();
    const auto current = snapshot();

    const int writeVersion = (current->preservedFutureXml != nullptr)
        ? std::max (kCurrentProjectVersion, current->preservedFutureXml->sourceVersion)
        : kCurrentProjectVersion;

    juce::XmlElement root ("SliderRhythmMidi");
    root.setAttribute ("version", writeVersion);
    root.setAttribute ("trackCount", current->sequence.trackCount);
    root.setAttribute ("globalSwing", current->sequence.globalSwing);
    root.setAttribute ("swingGrid", static_cast<int> (current->sequence.swingGrid));
    root.setAttribute ("unmappedMode", static_cast<int> (current->sequence.unmappedMode));
    root.setAttribute ("inputChannelMatch", static_cast<int> (current->sequence.inputChannelMatch));
    root.setAttribute ("playbackMode", static_cast<int> (current->playbackMode));
    root.setAttribute ("playRecordedMidi", current->playbackMode == sliderseq::PlaybackMode::thru);
    if (current->sequence.legacyThruBypassesMuteSolo)
        root.setAttribute ("legacyThruBypassesMuteSolo", true);
    root.setAttribute ("padControlEnabled", current->padControlEnabled);
    root.setAttribute ("noteLearnEnabled", current->noteLearnEnabled);
    root.setAttribute ("learnTriggerMode", static_cast<int> (current->learnTriggerMode));

    if (current->preservedFutureXml != nullptr) {
        for (const auto& [k, v] : current->preservedFutureXml->rootAttrs)
            if (! root.hasAttribute (k))
                root.setAttribute (juce::String (k), juce::String (v));
    }

    {
        const auto& mp = current->activeMappingPreset;
        auto* mpEl = root.createNewChildElement ("MappingPreset");
        mpEl->setAttribute ("version", mappingpresets::kCurrentFormatVersion);
        mpEl->setAttribute ("id", juce::String (mp.id));
        mpEl->setAttribute ("name", juce::String (mp.name));
        mpEl->setAttribute ("isFactory", mp.isFactory);
        mpEl->setAttribute ("trackCount", mp.trackCount);
        for (int i = 0; i < sliderseq::maxTracks; ++i) {
            auto* tEl = mpEl->createNewChildElement ("Track");
            mappingpresets::writeTrackMappingElement (*tEl, i, mp.tracks[static_cast<size_t> (i)]);
        }
    }

    // ALWAYS serialize <Parameters> directly from the same authoritative `current` snapshot so
    // <Parameters> and <Track> are guaranteed 100% consistent even under concurrent host automation or activeZones < 12.
    if (auto paramsXml = apvts.copyState().createXml()) {
        auto setParamAttr = [&] (const juce::String& id, float plain) {
            for (auto* child : paramsXml->getChildIterator()) {
                if (child->hasTagName ("PARAM") && child->getStringAttribute ("id") == id) {
                    child->setAttribute ("value", static_cast<double> (plain));
                    return;
                }
            }
            auto* added = paramsXml->createNewChildElement ("PARAM");
            added->setAttribute ("id", id);
            added->setAttribute ("value", static_cast<double> (plain));
        };
        setParamAttr (globalSwingParamId(), static_cast<float> (current->sequence.globalSwing));
        for (int i = 0; i < sliderseq::maxTracks; ++i) {
            const auto& tr = current->sequence.tracks[static_cast<size_t> (i)];
            for (int p = 0; p < kTrackHostParamCount; ++p)
                setParamAttr (paramId (i, kTrackParamSuffixes[static_cast<size_t> (p)]), extractTrackHostParamValue (tr, p));
        }
        root.addChildElement (paramsXml.release());
    }

    for (int i = 0; i < sliderseq::maxTracks; ++i) {
        const auto& track = current->sequence.tracks[static_cast<size_t> (i)];
        auto* element = root.createNewChildElement ("Track");
        element->setAttribute ("index", i);
        element->setAttribute ("name", track.name);
        element->setAttribute ("slot", track.slot);
        element->setAttribute ("lastPatternSlot", track.lastPatternSlot);
        element->setAttribute ("activeZones", track.activeZones);
        element->setAttribute ("topMode", static_cast<int> (track.topMode));
        element->setAttribute ("midMode", static_cast<int> (track.midMode));
        element->setAttribute ("bottomMode", static_cast<int> (track.bottomMode));
        const int mzCount = std::clamp (track.macroZoneCount, 1, sliderseq::maxMacroZones);
        element->setAttribute ("macroZoneCount", mzCount);
        element->setAttribute ("macroValue", track.macroValue);
        element->setAttribute ("rate", track.rate);
        element->setAttribute ("note", track.midiNote);
        element->setAttribute ("channel", track.midiChannel);
        element->setAttribute ("velocity", track.velocity);
        element->setAttribute ("groove", track.groove);
        if (track.legacyGroove >= 0)
            element->setAttribute ("legacyGroove", track.legacyGroove);
        element->setAttribute ("modShape", static_cast<int> (track.modShape));
        element->setAttribute ("modAmount", track.modAmount);
        element->setAttribute ("loopStepsOverride", track.loopStepsOverride);
        element->setAttribute ("gateTicks", safeio::safeFiniteClamp (track.gateTicks, 6.0, 288.0, 24.0));
        element->setAttribute ("chokeMask", static_cast<int> (track.chokeMask));
        element->setAttribute ("muted", track.muted);
        element->setAttribute ("solo", track.solo);
        for (int z = 0; z < mzCount; ++z) {
            const auto mz = sliderseq::sanitizeMacroZone (track.macroZones[static_cast<size_t> (z)]);
            auto* zEl = element->createNewChildElement ("MacroZone");
            zEl->setAttribute ("index", z);
            zEl->setAttribute ("start", mz.startPct);
            zEl->setAttribute ("end", mz.endPct);
            zEl->setAttribute ("target", static_cast<int> (mz.target));
            zEl->setAttribute ("value", mz.targetValue);
        }
        for (int slotIdx = 0; slotIdx < sliderseq::slotsPerTrack; ++slotIdx) {
            const auto& pattern = track.patterns[static_cast<size_t> (slotIdx)];
            auto* child = element->createNewChildElement ("Pattern");
            child->setAttribute ("slot", slotIdx);
            child->setAttribute ("name", pattern.name);
            child->setAttribute ("grid", pattern.grid);
            child->setAttribute ("subdivision", pattern.subdivision);
            child->setAttribute ("length", pattern.length);
            child->setAttribute ("velocityScale", static_cast<double> (safeio::safeFiniteClampFloat (pattern.velocityScale, 0.1f, 2.0f, 1.0f)));
            juce::String steps;
            for (int step = 0; step < 64; ++step) steps += pattern.steps[static_cast<size_t> (step)] ? "1" : "0";
            child->setAttribute ("steps", steps);
        }
        for (int ctrl = 0; ctrl < controlCount; ++ctrl) {
            const auto& binding = current->bindings[static_cast<size_t> (i)][static_cast<size_t> (ctrl)];
            if (binding.cc < 0 || binding.channel < 1) continue;
            auto* child = element->createNewChildElement ("Binding");
            child->setAttribute ("control", ctrl);
            child->setAttribute ("controlKey", controlXmlKey (static_cast<Control> (ctrl)));
            child->setAttribute ("cc", binding.cc);
            child->setAttribute ("channel", binding.channel);
            child->setAttribute ("kind", static_cast<int> (binding.kind));
            child->setAttribute ("triggerMode", static_cast<int> (binding.triggerMode));
        }
    }

    if (current->preservedFutureXml != nullptr) {
        for (const auto& childXmlStr : current->preservedFutureXml->extraChildren) {
            if (auto parsed = juce::XmlDocument::parse (juce::String (childXmlStr)))
                root.addChildElement (parsed.release());
        }
    }

    copyXmlToBinary (root, destination);
}

void SliderRhythmMidiProcessor::setStateInformation (const void* data, int size) {
    const auto xml = getXmlFromBinary (data, size);
    if (! xml || ! xml->hasTagName ("SliderRhythmMidi")) return;

    const int savedVersion = xml->hasAttribute ("version") ? xml->getIntAttribute ("version", 0) : 1;
    if (savedVersion <= 0)
        return; // Reject corrupt negative/zero version without touching live state.

    const int rawPlaybackMode = xml->hasAttribute ("playbackMode")
        ? xml->getIntAttribute ("playbackMode", 0)
        : (xml->getBoolAttribute ("playRecordedMidi", false) ? 2 : 0);
    const auto routeMig = upstreamcompat::migrateLegacyRouting (
        savedVersion, rawPlaybackMode, xml->getBoolAttribute ("playRecordedMidi", false));

    Snapshot restored;
    restored.sequence.trackCount = std::clamp (xml->getIntAttribute ("trackCount", 4), 1, sliderseq::maxTracks);
    restored.sequence.globalSwing = std::clamp (xml->getIntAttribute ("globalSwing", 0), -100, 100);
    restored.sequence.swingGrid = sliderseq::clampSwingGrid (
        xml->getIntAttribute ("swingGrid", static_cast<int> (sliderseq::SwingGrid::sixteenth)));
    restored.sequence.unmappedMode = xml->hasAttribute ("unmappedMode")
        ? sliderseq::clampUnmappedRouteMode (xml->getIntAttribute ("unmappedMode", 0))
        : routeMig.unmappedMode;
    restored.sequence.inputChannelMatch = sliderseq::clampInputChannelMatch (
        xml->getIntAttribute ("inputChannelMatch", static_cast<int> (sliderseq::InputChannelMatch::autoLiveCh1)));
    restored.sequence.legacyThruBypassesMuteSolo = savedVersion < 5
        ? routeMig.legacyThruBypassesMuteSolo
        : xml->getBoolAttribute ("legacyThruBypassesMuteSolo", false);
    restored.playbackMode = routeMig.playbackMode;
    restored.playRecordedMidi = (restored.playbackMode == sliderseq::PlaybackMode::thru);
    restored.noteLearnEnabled = xml->getBoolAttribute ("noteLearnEnabled", false);
    // Preserve backwards compatibility for projects saved before padControlEnabled existed:
    // if padControlEnabled is absent, default true so learned pads remain usable.
    restored.padControlEnabled = xml->hasAttribute ("padControlEnabled")
        ? xml->getBoolAttribute ("padControlEnabled", true)
        : true;
    restored.learnTriggerMode = static_cast<TriggerMode> (std::clamp (xml->getIntAttribute ("learnTriggerMode", 0), 0, 1));
    if (savedVersion < 5) {
        for (auto& tr : restored.sequence.tracks) {
            tr.topMode = routeMig.topMode;
            tr.midMode = routeMig.midMode;
            tr.bottomMode = routeMig.bottomMode;
            tr.modAmount = 50;
        }
        for (auto& mt : restored.activeMappingPreset.tracks) {
            mt.topMode = routeMig.topMode;
            mt.midMode = routeMig.midMode;
            mt.bottomMode = routeMig.bottomMode;
        }
    }

    // Preserve unknown attributes and children when opening a future schema version (> kCurrentProjectVersion).
    std::shared_ptr<UnknownXmlExtras> futureExtras;
    if (savedVersion > kCurrentProjectVersion) {
        futureExtras = std::make_shared<UnknownXmlExtras>();
        futureExtras->sourceVersion = savedVersion;
        for (int a = 0; a < xml->getNumAttributes(); ++a) {
            const auto attrName = xml->getAttributeName (a);
            if (! isKnownRootProjectAttr (attrName))
                futureExtras->rootAttrs.emplace_back (attrName.toStdString(), xml->getAttributeValue (a).toStdString());
        }
    }

    std::array<int, sliderseq::maxTracks> legacyGrooves {};
    legacyGrooves.fill (50);
    std::array<bool, sliderseq::maxTracks> seenTrack {};
    int validTrackCount = 0;

    for (auto* element : xml->getChildIterator()) {
        if (element->hasTagName ("MappingPreset")) {
            auto mp = mappingpresets::makeDefaultKitPreset();
            const int mpVer = element->getIntAttribute ("version", savedVersion < 5 ? 1 : mappingpresets::kCurrentFormatVersion);
            mp.id = element->getStringAttribute ("id", "factory:default4").toStdString();
            mp.name = element->getStringAttribute ("name", "Default 4-Piece Kit").toStdString();
            mp.isFactory = element->getBoolAttribute ("isFactory", true);
            mp.trackCount = std::clamp (element->getIntAttribute ("trackCount", 4), 1, sliderseq::maxTracks);
            // Pass migrated legacy routing defaults for pre-v5 projects so v4 GEN+THRU baselines open clean & Revert safely.
            const auto fbTop = savedVersion < 5 ? routeMig.topMode : sliderseq::EndZoneMode::thru;
            const auto fbMid = savedVersion < 5 ? routeMig.midMode : sliderseq::MidRouteMode::gen;
            const auto fbBot = savedVersion < 5 ? routeMig.bottomMode : sliderseq::EndZoneMode::block;
            if (savedVersion < 5) {
                for (auto& mt : mp.tracks) {
                    mt.topMode = fbTop;
                    mt.midMode = fbMid;
                    mt.bottomMode = fbBot;
                }
            }
            for (auto* tEl : element->getChildIterator()) {
                if (! tEl->hasTagName ("Track")) continue;
                const int idx = tEl->getIntAttribute ("index", -1);
                if (idx < 0 || idx >= sliderseq::maxTracks) continue;
                mappingpresets::parseTrackMappingElement (*tEl, idx, mpVer, mp.tracks[static_cast<size_t> (idx)],
                                                          fbTop, fbMid, fbBot);
            }
            // Do NOT scan user preset directory on disk during setStateInformation(); disk re-association is lazy in the UI.
            restored.activeMappingPreset = std::move (mp);
            continue;
        }
        if (element->hasTagName ("Parameters"))
            continue;
        if (! element->hasTagName ("Track")) {
            if (futureExtras != nullptr)
                futureExtras->extraChildren.push_back (element->toString().toStdString());
            continue;
        }

        const int index = element->getIntAttribute ("index", -1);
        if (index < 0 || index >= sliderseq::maxTracks)
            return; // Corrupt out-of-range track index: abort restore cleanly.
        if (seenTrack[static_cast<size_t> (index)])
            return; // Corrupt duplicate track index: abort restore cleanly.
        seenTrack[static_cast<size_t> (index)] = true;
        ++validTrackCount;

        auto& track = restored.sequence.tracks[static_cast<size_t> (index)];
        track.name = element->getStringAttribute ("name", track.name).toStdString();
        track.activeZones = std::clamp (element->getIntAttribute ("activeZones", 12), 1, sliderseq::slotsPerTrack);

        if (savedVersion < 5) {
            track.topMode = routeMig.topMode;
            track.midMode = routeMig.midMode;
            track.bottomMode = routeMig.bottomMode;
            track.macroZoneCount = 1;
            track.macroZones = sliderseq::makeDefaultMacroZones();
            track.macroValue = 0;
        } else {
            track.topMode = sliderseq::clampEndZoneMode (element->getIntAttribute ("topMode", static_cast<int> (sliderseq::EndZoneMode::thru)));
            track.midMode = sliderseq::clampMidRouteMode (element->getIntAttribute ("midMode", static_cast<int> (sliderseq::MidRouteMode::gen)));
            track.bottomMode = sliderseq::clampEndZoneMode (element->getIntAttribute ("bottomMode", static_cast<int> (sliderseq::EndZoneMode::block)));
            track.macroZoneCount = 1;
            track.macroZones = sliderseq::makeDefaultMacroZones();
        }

        if (savedVersion < 4) {
            const int legacySlot = std::clamp (element->getIntAttribute ("slot", 0), 0, 11);
            track.slot = legacySlot + 1;
        } else {
            track.slot = sliderseq::clampTrackSlot (element->getIntAttribute ("slot", sliderseq::legacyDefaultTrackSlot),
                                                    track.activeZones, track.bottomMode, track.topMode);
        }
        track.lastPatternSlot = sliderseq::isTrackGeneratingZone (track.slot, track.activeZones, track.bottomMode, track.topMode)
            ? track.slot
            : std::clamp (element->getIntAttribute ("lastPatternSlot", sliderseq::legacyDefaultTrackSlot), 1, track.activeZones);

        const double requestedRate = safeio::parseFiniteDoubleAttr (*element, "rate", 1.0, 0.1, 10.0);
        track.rate = *std::min_element (kRates.begin(), kRates.end(), [=] (double a, double b) {
            return std::abs (a - requestedRate) < std::abs (b - requestedRate);
        });
        track.midiNote = std::clamp (element->getIntAttribute ("note", track.midiNote), 0, 127);
        track.midiChannel = std::clamp (element->getIntAttribute ("channel", track.midiChannel), 1, 16);
        track.velocity = std::clamp (element->getIntAttribute ("velocity", track.velocity), 1, 127);
        if (savedVersion < 4) {
            legacyGrooves[static_cast<size_t> (index)] = std::clamp (element->getIntAttribute ("groove", 50), 0, 100);
        } else {
            track.groove = std::clamp (element->getIntAttribute ("groove", 100), 0, 100);
            track.legacyGroove = std::clamp (element->getIntAttribute ("legacyGroove", -1), -1, 100);
        }
        if (element->hasAttribute ("modShape"))
            track.modShape = sliderseq::clampModShape (element->getIntAttribute ("modShape", 0));
        else if (element->hasAttribute ("modMode") || savedVersion < 3)
            track.modShape = sliderseq::legacyModShape (index, element->getIntAttribute ("modMode", 0));
        const int defaultModAmt = (savedVersion < 5) ? 50 : 0;
        track.modAmount = std::clamp (element->getIntAttribute ("modAmount", defaultModAmt), 0, 100);
        track.loopStepsOverride = std::clamp (element->getIntAttribute ("loopStepsOverride", 0), 0, 64);
        if (savedVersion >= 5)
            track.macroValue = std::clamp (element->getIntAttribute ("macroValue", 0), 0, 100);
        if (element->hasAttribute ("gateTicks"))
            track.gateTicks = safeio::parseFiniteDoubleAttr (*element, "gateTicks", track.gateTicks, 6.0, 288.0);
        if (element->hasAttribute ("chokeMask"))
            track.chokeMask = static_cast<uint16_t> (element->getIntAttribute ("chokeMask", 0) & 0xffff)
                            & static_cast<uint16_t> (~(1u << static_cast<unsigned> (index)));
        track.muted = element->getBoolAttribute ("muted", false);
        track.solo = element->getBoolAttribute ("solo", false);

        std::array<bool, sliderseq::slotsPerTrack> seenSlot {};
        int parsedMacroZones = 0;
        for (auto* child : element->getChildIterator()) {
            if (child->hasTagName ("MacroZone")) {
                const int zIdx = child->getIntAttribute ("index", parsedMacroZones);
                if (zIdx >= 0 && zIdx < sliderseq::maxMacroZones) {
                    sliderseq::MacroZone mz;
                    mz.startPct = child->getIntAttribute ("start", 0);
                    mz.endPct = child->getIntAttribute ("end", 100);
                    mz.target = sliderseq::clampMacroTarget (child->getIntAttribute ("target", 0));
                    mz.targetValue = child->getIntAttribute ("value", 0);
                    track.macroZones[static_cast<size_t> (zIdx)] = sliderseq::sanitizeMacroZone (mz);
                    parsedMacroZones = std::max (parsedMacroZones, zIdx + 1);
                }
                continue;
            }
            if (child->hasTagName ("Pattern")) {
                const int slotIdx = child->getIntAttribute ("slot", -1);
                if (slotIdx < 0 || slotIdx >= sliderseq::slotsPerTrack) return;
                if (seenSlot[static_cast<size_t> (slotIdx)]) return; // Corrupt duplicate pattern slot.
                seenSlot[static_cast<size_t> (slotIdx)] = true;
                if (! child->hasAttribute ("steps"))
                    return; // Corrupt truncated Pattern element missing steps bitmap: abort restore cleanly.
                auto& pattern = track.patterns[static_cast<size_t> (slotIdx)];
                pattern.name = child->getStringAttribute ("name", pattern.name).toStdString();
                pattern.grid = std::clamp (child->getIntAttribute ("grid", 16), 1, 64);
                pattern.subdivision = std::clamp (child->getIntAttribute ("subdivision", pattern.grid), 1, 64);
                const int savedLength = child->getIntAttribute ("length", 16);
                pattern.length = child->hasAttribute ("subdivision")
                    ? std::clamp (savedLength, 1, pattern.grid)
                    : sliderseq::legacyStepCount (pattern.grid, std::clamp (savedLength, 1, 16));
                if (child->hasAttribute ("velocityScale"))
                    pattern.velocityScale = static_cast<float> (safeio::parseFiniteDoubleAttr (*child, "velocityScale", 1.0, 0.1, 2.0));
                else
                    pattern.velocityScale = (savedVersion < 3 && slotIdx >= 9) ? 0.72f : 1.0f;
                const auto steps = child->getStringAttribute ("steps");
                for (int step = 0; step < 64; ++step)
                    pattern.steps[static_cast<size_t> (step)] = step < steps.length() && steps[step] == '1';
            } else if (child->hasTagName ("Binding")) {
                int ctrl = child->hasAttribute ("controlKey")
                    ? controlFromXmlKey (child->getStringAttribute ("controlKey"))
                    : -1;
                if (ctrl < 0)
                    ctrl = child->getIntAttribute ("control", -1);
                if (ctrl < 0 || ctrl >= controlCount) continue;
                const int ccCode = child->getIntAttribute ("cc", -1);
                const int ch = child->getIntAttribute ("channel", 0);
                if (ccCode < 0 || ccCode > 127 || ch < 1 || ch > 16) continue;
                const auto kind = static_cast<BindingKind> (std::clamp (child->getIntAttribute ("kind", 0), 0, 1));
                if (kind == BindingKind::cc && isProtectedControlCc (ccCode))
                    continue;
                const int defaultTrigger = child->hasAttribute ("triggerMode") ? 0 : static_cast<int> (TriggerMode::momentary);
                const auto trig = static_cast<TriggerMode> (std::clamp (child->getIntAttribute ("triggerMode", defaultTrigger), 0, 1));
                // Enforce MIDI Learn uniqueness on restore so one input can never drive two controls simultaneously.
                for (auto& tb : restored.bindings)
                    for (auto& b : tb)
                        if (b.cc == ccCode && b.channel == ch && b.kind == kind) b = {};
                restored.bindings[static_cast<size_t> (index)][static_cast<size_t> (ctrl)] = { ccCode, ch, kind, trig, false };
            }
        }
        if (parsedMacroZones > 0)
            track.macroZoneCount = std::clamp (element->getIntAttribute ("macroZoneCount", parsedMacroZones), 1, sliderseq::maxMacroZones);
    }

    if (validTrackCount == 0)
        return; // Empty root element with zero <Track> children: refuse to overwrite live state.

    if (savedVersion < 4) {
        const auto gm = upstreamcompat::migrateLegacyGrooves (legacyGrooves, restored.sequence.trackCount);
        restored.sequence.swingGrid = gm.globalSwing > 0 ? sliderseq::SwingGrid::eighth : sliderseq::SwingGrid::sixteenth;
        restored.sequence.globalSwing = std::abs (gm.globalSwing);
        for (int i = 0; i < sliderseq::maxTracks; ++i) {
            auto& track = restored.sequence.tracks[static_cast<size_t> (i)];
            track.groove = gm.trackSwingPercent[static_cast<size_t> (i)];
            track.legacyGroove = legacyGrooves[static_cast<size_t> (i)];
        }
    }

    restored.preservedFutureXml = std::move (futureExtras);

    // Transactional commit: only after full validation succeeds do we cancel learn, update atomics, and publish.
    cancelMidiLearn();
    padControlEnabled.store (restored.padControlEnabled, std::memory_order_release);
    noteLearnEnabled.store (restored.noteLearnEnabled, std::memory_order_release);
    learnTriggerMode.store (static_cast<int> (restored.learnTriggerMode), std::memory_order_release);

    ApvtsSyncDelta fullDelta;
    ScopedApvtsTransaction tx (apvtsNotifyMutex, apvtsTxDepth, apvtsWriteSeq);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        pendingAudioCcApvtsDelta = {};
        hasPendingAudioCcApvtsDelta = false;
        pendingAudioCcSyncFlag.store (false, std::memory_order_release);
        hasPluginWritebackGlobalRaw = false;
        for (auto& row : hasPluginWritebackRaw) row.fill (false);
        undoStack.clear();
        redoStack.clear();
        messageState = std::move (restored);
        ++messageRestoreGen;
        for (size_t i = 0; i < sliderseq::maxTracks; ++i)
            bumpMessageSlotBaselineLocked (i);
        updateSlotFormatConfigsLocked();
        fullDelta = captureFullApvtsDeltaLocked (messageState);
        markInFlightApvtsPendingLocked (fullDelta);
        publishFullStateLocked (true, true);
        lastRestoreSeq = messageSeq;
        lastBindingEditSeq = messageSeq;
    }
    applyApvtsSyncDelta (fullDelta);
    {
        std::lock_guard<std::mutex> lock (messageMutex);
        drainAudioToUiLocked();
        if (syncApvtsToSnapshotLocked())
            publishFullStateLocked (false, true);
    }
    updateHostDisplay (ChangeDetails().withParameterInfoChanged (true).withNonParameterStateChanged (true));
}

juce::AudioProcessorEditor* SliderRhythmMidiProcessor::createEditor() { return new SliderRhythmMidiEditor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new SliderRhythmMidiProcessor(); }
